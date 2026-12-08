#pragma once
// The raylib calls ps2_host_menu.cpp makes, declared for the menu fixture (host_menu_tests.cpp defines them and records
// what the menu did). Key codes are raylib's.
enum
{
    KEY_SPACE = 32, KEY_ESCAPE = 256, KEY_ENTER = 257, KEY_TAB = 258, KEY_RIGHT = 262, KEY_LEFT = 263, KEY_DOWN = 264,
    KEY_UP = 265, KEY_KP_ENTER = 335, KEY_LEFT_SHIFT = 340, KEY_RIGHT_SHIFT = 344
};
enum
{
    FLAG_WINDOW_HIDDEN = 0x00000080,
    FLAG_BORDERLESS_WINDOWED_MODE = 0x00008000
};
struct Vector2
{
    float x;
    float y;
};
bool IsWindowState(unsigned int flag);
void ToggleBorderlessWindowed();
bool IsWindowFullscreen();
int GetScreenWidth();
int GetScreenHeight();
int GetCurrentMonitor();
int GetMonitorWidth(int monitor);
int GetMonitorHeight(int monitor);
Vector2 GetMonitorPosition(int monitor);
void SetWindowSize(int width, int height);
void SetWindowPosition(int x, int y);
double GetTime();
bool IsKeyDown(int key);
bool IsWindowFocused();
float GetMouseWheelMove();
void *GetWindowHandle();
