#include "ps2_input_readers.h"
#include "ps2_host_menu.h"
#include "gs/pcsx2gs_api.h"
#include "runtime/ps2_pad.h"
#include <raylib.h> // stubs/input: key and button codes
#include <algorithm>
#include <array>
#include <atomic>
#include <cassert>
#include <cstdint>
#include <cstring>
#include <deque>
#include <string>
#include <thread>
#include <vector>
static bool pad=false,menu=false,trainer=false;static int heldKey=0;
static std::deque<int> keys;
static bool secondSdl=false, secondRaylib=false;
static uint8_t secondButtons=0xff;
static int padButton=-1; // the one raylib button held on 1P's controller
bool IsWindowFocused(){return true;} bool IsGamepadAvailable(int port){return port ? secondRaylib : pad;}
bool IsGamepadButtonDown(int port,int b){return port==0&&pad&&b==padButton;}float GetGamepadAxisMovement(int,int){return 0;}
// The in-game menu as ps2_pad.cpp sees it (ps2_host_menu.cpp has its own fixture, host_menu_tests.cpp).
static bool menuOwns=false,menuOpen=false,escTap=false,startTap=false,menuStart=false;static uint32_t menuPad=0;
namespace ps2_host_menu{
 bool isOpen(){return menuOpen;} bool escapeOwned(){return menuOwns;} bool startOwned(){return menuOwns;}
 bool takeEscapeTap(){bool t=escTap;escTap=false;return t;} bool takeStartTap(){bool t=startTap;startTap=false;return t;}
 void setHostPad(uint32_t bits,bool start){menuPad=bits;menuStart=start;}
}
bool IsKeyDown(int key){return key==heldKey;}int GetKeyPressed(){if(keys.empty())return 0;int k=keys.front();keys.pop_front();return k;}
double GetTime(){return 100;}
void *GetWindowHandle(){return nullptr;}
bool dodPollGamepadPort(int port, uint8_t* data, bool){
 if(port!=1 || !secondSdl)return false;
 data[3]=secondButtons;data[6]=41;return true;
}
bool dodGamepadBackendReady(){return false;}
bool ps2CheatsMenuOpen(){return menu;}void ps2CheatsSetHostPad(uint16_t,bool){}
bool ps2TrainerMenuOpen(){return trainer;}void ps2TrainerSetHostPad(uint16_t,bool){}
void dodPollHostPadInput();bool dodReadHostPadInputForPoll(uint8_t*,size_t);
static uint16_t buttons(const std::array<uint8_t,32>& b){return b[2]|uint16_t(b[3])<<8;}
int main(int argc,char**argv){
 assert(argc==2);std::string mode=argv[1];ps2input::resetSession();
 auto a=ps2input::registerReader(),b=ps2input::registerReader();assert(a&&b&&a!=b);
 std::array<uint8_t,32> packet{};
 if(mode=="ports"){
  auto force = [](const char* value){
#ifdef _WIN32
   assert(_putenv_s("PS2_PAD2_CONNECTED",value)==0);
#else
   assert(setenv("PS2_PAD2_CONNECTED",value,1)==0);
#endif
  };
  force("");
  PSPadBackend backend;
  packet.fill(0x9c); auto untouched=packet;
  assert(!backend.readState(1,0,packet.data(),32) && packet==untouched);
  assert(!backend.readState(-1,0,packet.data(),32) && !dodPeekHostPadInput(2,packet.data(),32));
  force("1");
  assert(dodPeekHostPadInput(1,packet.data(),32) && buttons(packet)==0xffff && packet[6]==128);
  force("10");
  assert(!dodReadHostPadInputForPoll(1,packet.data(),32));
  keys.push_back(88);secondSdl=true;secondButtons=0xdf;dodPollHostPadInput();
  secondButtons=0xff;dodPollHostPadInput();
  assert(dodPeekHostPadInput(1,packet.data(),32) && buttons(packet)==0xdfff && packet[6]==41);
  assert(dodReadHostPadInputForPoll(packet.data(),32) && buttons(packet)==0xbfff);
  assert(backend.readState(1,0,packet.data(),32) && buttons(packet)==0xdfff);
  dodPollHostPadInput();
  assert(dodReadHostPadInputForPoll(1,packet.data(),32) && buttons(packet)==0xffff);
  secondSdl=false;dodPollHostPadInput();
  assert(!dodPeekHostPadInput(1,packet.data(),32));
  secondRaylib=true;dodPollHostPadInput();
  assert(dodPeekHostPadInput(1,packet.data(),32) && buttons(packet)==0xffff);
  secondRaylib=false;force("");
 }else if(mode=="readers"){
  keys.push_back(88);dodPollHostPadInput(); // short down/up, no held key
  assert(dodReadHostPadInputForPoll(packet.data(),packet.size())&&!(buttons(packet)&0x4000));
  dodPollHostPadInput(); // SIO2 has already acknowledged, reader A and B have not
  assert(ps2input::readLatest(a,packet.data(),packet.size())&&!(buttons(packet)&0x4000));
  assert(ps2input::readLatest(a,packet.data(),packet.size())&&buttons(packet)==0xffff);
  assert(ps2input::readLatest(b,packet.data(),packet.size())&&!(buttons(packet)&0x4000));
  heldKey=88;dodPollHostPadInput();
  for(int i=0;i<3;++i)assert(ps2input::readLatest(a,packet.data(),packet.size())&&!(buttons(packet)&0x4000));
  heldKey=0;dodPollHostPadInput();assert(ps2input::readLatest(a,packet.data(),packet.size())&&buttons(packet)==0xffff);
 }else if(mode=="capture"){
  keys.push_back(88);dodPollHostPadInput();menu=true; // menu opens before next host publish
  assert(ps2input::readLatest(a,packet.data(),packet.size())&&buttons(packet)==0xffff);
  for(int i=4;i<8;++i)assert(packet[i]==128);
  assert(dodReadHostPadInputForPoll(packet.data(),32)&&buttons(packet)==0xffff);
  menu=false;assert(dodReadHostPadInputForPoll(packet.data(),32)&&buttons(packet)==0xffff);
  assert(ps2input::readLatest(b,packet.data(),packet.size())&&buttons(packet)==0xffff);
  keys.push_back(88);dodPollHostPadInput();pad=true;dodPollHostPadInput();
  assert(ps2input::readLatest(a,packet.data(),packet.size())&&buttons(packet)==0xffff);
  pad=false;dodPollHostPadInput();assert(ps2input::readLatest(b,packet.data(),packet.size())&&buttons(packet)==0xffff);
 }else if(mode=="trainer-capture"){ // the optional F3 panel captures input exactly like the F2 menu
  keys.push_back(88);dodPollHostPadInput();trainer=true;
  assert(ps2input::readLatest(a,packet.data(),packet.size())&&buttons(packet)==0xffff);
  for(int i=4;i<8;++i)assert(packet[i]==128);
  assert(dodReadHostPadInputForPoll(packet.data(),32)&&buttons(packet)==0xffff);
  heldKey=88;dodPollHostPadInput();assert(dodReadHostPadInputForPoll(packet.data(),32)&&buttons(packet)==0xffff);
  trainer=false;heldKey=0;dodPollHostPadInput();
  assert(ps2input::readLatest(b,packet.data(),packet.size())&&buttons(packet)==0xffff);
 }else if(mode=="reset"){
  keys.push_back(88);dodPollHostPadInput();packet.fill(0xa5);auto untouched=packet;
  assert(!ps2input::readLatest(a,nullptr,32));assert(!ps2input::readLatest(a,packet.data(),31));assert(packet==untouched);
  assert(ps2input::readLatest(a,packet.data(),32)&&!(buttons(packet)&0x4000)); // invalid reads did not consume
  ps2input::resetSession();packet=untouched;assert(!ps2input::readLatest(a,packet.data(),32)&&packet==untouched);
  auto c=ps2input::registerReader();assert(c&&c!=a&&c!=b);
  assert(!ps2input::unregisterReader(a));assert(ps2input::readLatest(c,packet.data(),32)&&buttons(packet)==0xffff);
  assert(ps2input::unregisterReader(c));assert(!ps2input::unregisterReader(c));
 }else if(mode=="capacity"){
  for(int i=0;i<6;++i)assert(ps2input::registerReader());assert(!ps2input::registerReader());
  assert(ps2input::unregisterReader(a));assert(ps2input::registerReader());
 }else if(mode=="threads"){
  std::atomic<bool> go{false};std::thread reader([&]{while(!go.load()){} for(int i=0;i<5000;++i){std::array<uint8_t,32> p{};assert(ps2input::readLatest(a,p.data(),32));}});
  go=true;for(int i=0;i<5000;++i)dodPollHostPadInput();reader.join();
 }else if(mode=="menu-escape"){ // keyboard: the menu owns Escape (circle's second key); a tap comes back as circle
  menuOwns=true;heldKey=KEY_ESCAPE;keys.push_back(KEY_ESCAPE);dodPollHostPadInput();
  assert(ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xffff);
  heldKey=0;escTap=true;dodPollHostPadInput();
  assert(ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xdfff); // one circle press
  dodPollHostPadInput();assert(ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xffff);
  heldKey=67;dodPollHostPadInput(); // circle's own key still works
  assert(ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xdfff);
  heldKey=0;dodPollHostPadInput();
  menuOwns=false;heldKey=KEY_ESCAPE;dodPollHostPadInput(); // menu off: Escape is circle again
  assert(ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xdfff);
 }else if(mode=="menu-start"){ // controller: the menu owns START and gets the navigation bits
  menuOwns=true;pad=true;padButton=GAMEPAD_BUTTON_MIDDLE_RIGHT;dodPollHostPadInput();
  assert(menuStart&&menuPad==0u&&ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xffff);
  padButton=GAMEPAD_BUTTON_RIGHT_FACE_RIGHT;dodPollHostPadInput();
  assert(!menuStart&&menuPad==PCSX2GS_PAD_BACK&&ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xdfff);
  padButton=GAMEPAD_BUTTON_RIGHT_FACE_DOWN;dodPollHostPadInput();
  assert(menuPad==PCSX2GS_PAD_ACCEPT&&ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xbfff);
  padButton=-1;startTap=true;dodPollHostPadInput(); // a short START press: one START for the game
  assert(menuPad==0u&&ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xfff7);
  dodPollHostPadInput();assert(ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xffff);
  menuOwns=false;padButton=GAMEPAD_BUTTON_MIDDLE_RIGHT;dodPollHostPadInput(); // menu off: START is the game's
  assert(menuStart&&ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xfff7);
 }else if(mode=="menu-open"){ // an open in-game menu captures input like the F2 / F3 panels
  keys.push_back(88);dodPollHostPadInput();menuOpen=true;
  assert(ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xffff);
  heldKey=88;dodPollHostPadInput();assert(dodReadHostPadInputForPoll(packet.data(),32)&&buttons(packet)==0xffff);
  for(int i=4;i<8;++i)assert(packet[i]==128);
  menuOpen=false;heldKey=0;dodPollHostPadInput();
  assert(ps2input::readLatest(b,packet.data(),32)&&buttons(packet)==0xffff);
 }else if(mode=="padstart-owned"){ // DOD_PAD_SCRIPT PADSTART: the controller's START, through the menu's hold
  menuOwns=true;dodPollHostPadInput();
  assert(menuStart&&ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xffff);
 }else if(mode=="padstart-free"){
  dodPollHostPadInput();
  assert(menuStart&&ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xfff7);
 }else if(mode=="boot-neutral"){
  dodPollHostPadInput();assert(ps2input::readLatest(a,packet.data(),32)&&buttons(packet)==0xffff);
 }else if(mode=="boot-explicit"){
  dodPollHostPadInput();assert(ps2input::readLatest(a,packet.data(),32)&&!(buttons(packet)&0x0008));
 }else return 2;
}
