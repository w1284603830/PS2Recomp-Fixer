#pragma once
#include <cstdint>

// SDL is owned exclusively by the host/window thread. The IOP only publishes
// motor requests; it never waits for USB/Bluetooth I/O.
void dodConfigureGamepad(bool rumbleEnabled);
// [Fixer] The rumble switch dodConfigureGamepad last set (true until then). Window thread.
bool dodGamepadRumbleEnabled();
void dodRequestPadRumble(int port, uint8_t large, uint8_t small);
bool dodPollGamepadPort(int port, uint8_t *data32, bool focused);
bool dodPollGamepad(uint8_t *data32, bool focused);
bool dodGamepadBackendReady();
void dodShutdownGamepad();

// [Fixer] Attached game controllers, for a host menu or a diagnostics line. Window thread.
struct DodGamepadInfo
{
    char name[96];
    int family; // 1 PlayStation layout, 2 Xbox (A/B/X/Y) layout, 3 Nintendo layout
    int slot;   // 0 = drives port 1, 1 = drives port 2, -1 = attached but not in use
};
// Fills at most max entries and returns how many; 0 before SDL is ready or without SDL2.dll.
int dodGamepadDescribe(DodGamepadInfo *out, int max);
// Swaps the controllers of port 1 and port 2. False unless both are attached. Window thread.
bool dodGamepadSwap();
