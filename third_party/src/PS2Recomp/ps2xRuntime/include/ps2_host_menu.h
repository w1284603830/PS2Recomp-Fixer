#ifndef PS2_HOST_MENU_H
#define PS2_HOST_MENU_H

// [Fixer] In-game menu of a PC port (generic host service, off until the runner calls enable()).
//
// Hold Escape for 0.75 s, or 1P's controller START for 1 s, to open it over the game. It is drawn by the PCSX2 GS
// (pcsx2gs_api.h set_menu): a rail that slides in from the left with a page beside it (menu table version 5 or
// newer; an older pcsx2gs.dll gets one centered panel per page). The CPU raster cannot draw it, so the menu stays
// off there. Pages:
//   - Display: window / borderless (/ exclusive fullscreen when the port supports it), window size, internal
//     resolution (this run only).
//   - Sound and controllers: master volume, rumble, the attached controllers, 1P / 2P devices, swapping the first two
//     controllers, button art. A row is shown only when the port gave its hook.
//   - Diagnostics: the performance line, this PC, the diagnostics package (ps2_host_report.h).
//   - Exit, with a confirmation; and "return to game".
// A short Escape press still reaches the game once, as the button Escape is mapped to, and a short press of 1P's START
// as START; both when the key / button is let go. While the menu is open, and after it closes until the keys and
// buttons used in it are let go, the game gets a released pad. The game keeps running: the menu does not pause it.
// The F2 cheat panel and the F3 trainer panel share the GS menu slot: the menu does not open over them, and one of
// them opened over the menu closes it.
//
// Texts are English. A port translates them with Hooks::text (English text -> its own, UTF-8); the GS draws CJK text
// with the system's CJK font.
//
// Test hook (hidden runs, never packaged): PS2_HOST_MENU_TEST="seconds:action[:value];..." with actions esc_down,
// esc_up, start_down, start_up, page (main / display / controllers / report / exit), scale (1..8), window (WxH), mode
// (window / borderless / exclusive), volume (0..100), rumble (0 / 1), p1 (auto / gamepad / keyboard), p2 (gamepad /
// keyboard / off), glyphs (auto / ps / xbox), swap, overlay (0 / 1), export, back, close and exit. DOD_PAD_SCRIPT's
// PADSTART presses 1P's controller START through the same path as a real controller (ps2_pad.cpp).

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <utility>
#include <vector>

namespace ps2_host_menu
{
    // 1P / 2P devices (Hooks::setPlayers).
    enum Device : int
    {
        DeviceAuto = 0,     // 1P only: the first controller when one is attached, else the keyboard
        DeviceGamepad = 1,
        DeviceKeyboard = 2,
        DeviceOff = 3,      // 2P only
    };

    struct Hooks
    {
        // Persists a setting the menu changed; empty = this session only. Keys: window ("WxH"), fullscreen ("0" / "1"),
        // fullscreen_mode ("borderless" / "exclusive"), volume ("0".."100"), rumble ("0" / "1"), p1_device / p2_device
        // (auto / gamepad / keyboard / off), button_glyphs (auto / ps / xbox), perf_overlay ("0" / "1").
        std::function<void(const std::string &key, const std::string &value)> save;

        // Display. The mode the game started in: 0 window, 1 borderless fullscreen, 2 exclusive fullscreen. Window and
        // borderless switch at once; exclusive fullscreen is offered only when the port supports it (it is chosen when
        // the GS opens): it applies at the next start, and the window goes borderless until then. The choice is saved
        // as fullscreen and, with exclusiveFullscreen, fullscreen_mode.
        int displayMode = 0;
        bool exclusiveFullscreen = false;
        // Window sizes offered (the ones that fit the monitor are shown); empty = 640x480 ... 3840x2160.
        std::vector<std::pair<int, int>> windowSizes;
        // Internal resolution multipliers offered: 1..maxScale (at most 8; 0 leaves the row out).
        int maxScale = 6;

        // Master volume, 0..100, applied while it changes; empty = no volume row.
        std::function<void(int percent)> setVolume;
        int volume = 100;
        // Controller rumble on / off; empty = no rumble row.
        std::function<void(bool on)> setRumble;
        bool rumble = true;
        // 1P / 2P devices (Device values); empty = no device rows (the base's pad reads 1P from the first controller,
        // else the keyboard, and 2P from the second controller).
        std::function<void(int p1, int p2)> setPlayers;
        int p1 = DeviceAuto;
        int p2 = DeviceGamepad;
        // Who plays on what now, for the controller list: 0 keyboard, 1 first controller, 2 second controller, -1
        // nothing. Empty = 1P on the first controller, 2P on the second.
        std::function<void(int &p1Source, int &p2Source)> playerSources;
        // Controller-specific button art: mode 0 auto / 1 PlayStation / 2 Xbox; glyphApplied() is the art shown now
        // (1 PlayStation, 2 Xbox). Empty setGlyphMode = no row.
        std::function<void(int mode)> setGlyphMode;
        std::function<int()> glyphMode;
        std::function<int()> glyphApplied;
        // Extra lines at the end of the controllers page (the port's key list, two-player notes); '\n' separates lines.
        std::string controllersNote;

        // Leaves the game; empty = close the window as the user would (WM_CLOSE: the normal shutdown).
        std::function<void()> exit;
        // The port's settings file next to the EXE, put in the diagnostics package ("" = none).
        std::string settingsFile;

        // Look: the rail cap's title and sub-title, and the colors in PCSX2GS_THEME_* order (R in the low byte);
        // empty theme = the GS's neutral dark set.
        std::string title = "Menu";
        std::string subtitle;
        std::vector<uint32_t> theme;
        // Translations: English text as the menu writes it -> the port's text (UTF-8). Texts not listed stay English.
        std::map<std::string, std::string> text;
    };

    // Window thread, before the host loop: turns the menu on (once).
    void enable(const Hooks &hooks);
    bool enabled();
    // Any thread: the menu is open, or was just closed and the keys / buttons used in it are still held (the game
    // gets a released pad).
    bool isOpen();
    // Any thread: the menu holds the GS menu slot (open, including its slide-out).
    bool isShowing();
    // Window thread, once per host frame, before the F2 / F3 panels and the pad poll: Escape / START holds, requests,
    // the menu's input.
    void hostTick();
    // ps2_pad.cpp (window thread): the menu owns the Escape key (its hold opens the menu); a short press is handed back
    // once through takeEscapeTap() for the game's own mapping.
    bool escapeOwned();
    bool takeEscapeTap();
    // ps2_pad.cpp (window thread): the menu owns 1P's controller START (its hold opens the menu); a short press is
    // handed back once through takeStartTap().
    bool startOwned();
    bool takeStartTap();
    // ps2_pad.cpp (window thread), every poll: 1P's controller this frame as PCSX2GS_PAD_* bits held (the menu's
    // navigation; 0 when 1P plays on the keyboard), and whether its START is held.
    void setHostPad(uint32_t padBits, bool start);
}

#endif // PS2_HOST_MENU_H
