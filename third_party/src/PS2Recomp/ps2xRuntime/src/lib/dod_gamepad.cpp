#include "dod_gamepad.h"
#include "ps2_stick_map.h"
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <utility>

#if defined(_WIN32)
#define WIN32_LEAN_AND_MEAN
#define NOMINMAX
#include <windows.h>
#define SDL_MAIN_HANDLED
#include "../../../../SDL2-2.30.9/include/SDL.h"

namespace {
// Reuse the shipped SDL 2.30.9. Loading is optional so a missing dependency
// cannot prevent keyboard input or the existing raylib fallback from booting.
struct Api {
    HMODULE dll = nullptr;
#define API(name) decltype(&SDL_##name) name = nullptr
    API(SetHint); API(InitSubSystem); API(QuitSubSystem); API(GetVersion);
    API(GetError); API(PumpEvents); API(NumJoysticks); API(IsGameController);
    API(GameControllerOpen); API(GameControllerClose); API(GameControllerUpdate);
    API(GameControllerGetAttached); API(GameControllerGetButton); API(GameControllerGetAxis);
    API(GameControllerName); API(GameControllerRumble); API(GameControllerHasRumble);
    API(GameControllerEventState); API(JoystickEventState);
    API(JoystickGetDeviceInstanceID); API(GameControllerGetJoystick); API(JoystickInstanceID);
    // [Fixer] dodGamepadDescribe (optional: without them it lists nothing).
    API(GameControllerNameForIndex); API(GameControllerTypeForIndex); API(LockJoysticks); API(UnlockJoysticks);
#undef API
} api;
struct Controller {
    SDL_GameController *pad = nullptr;
    SDL_JoystickID instanceId = -1;
    bool rumbleAvailable = false, failureLogged = false;
    uint64_t lastOutput = 0;
    uint16_t lastMotors = 0;
    std::atomic<uint64_t> request{0}; // monotonic milliseconds : large : small
};
Controller pads[2];
bool attempted = false, ready = false, enabled = true;
bool squareStick = true;
uint64_t nextScan = 0;
uint64_t nowMs() {
    return static_cast<uint64_t>(std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now().time_since_epoch()).count());
}
bool initialize() {
    if (attempted) return ready;
    attempted = true;
    squareStick = ps2stick::squareMappingEnabled();
    wchar_t filename[32768];
    const DWORD n = GetModuleFileNameW(nullptr, filename, 32768);
    if (!n || n >= 32768) return false;
    const std::wstring exe(filename, n);
    const auto slash = exe.find_last_of(L"\\/");
    if (slash == std::wstring::npos) return false;
    api.dll = LoadLibraryW((exe.substr(0, slash + 1) + L"SDL2.dll").c_str());
    if (!api.dll) {
        std::fprintf(stderr, "[gamepad] SDL2.dll unavailable; raylib/keyboard fallback\n");
        return false;
    }
#define LOAD(name) api.name = reinterpret_cast<decltype(api.name)>(GetProcAddress(api.dll, "SDL_" #name)); if (!api.name) return false
    LOAD(SetHint); LOAD(InitSubSystem); LOAD(QuitSubSystem); LOAD(GetVersion);
    LOAD(GetError); LOAD(PumpEvents); LOAD(NumJoysticks); LOAD(IsGameController);
    LOAD(GameControllerOpen); LOAD(GameControllerClose); LOAD(GameControllerUpdate);
    LOAD(GameControllerGetAttached); LOAD(GameControllerGetButton); LOAD(GameControllerGetAxis);
    LOAD(GameControllerName); LOAD(GameControllerRumble); LOAD(GameControllerHasRumble);
    LOAD(GameControllerEventState); LOAD(JoystickEventState);
#undef LOAD
#define LOAD_OPTIONAL_SDL(name) api.name = reinterpret_cast<decltype(api.name)>(GetProcAddress(api.dll, "SDL_" #name))
    LOAD_OPTIONAL_SDL(JoystickGetDeviceInstanceID);
    LOAD_OPTIONAL_SDL(GameControllerGetJoystick);
    LOAD_OPTIONAL_SDL(JoystickInstanceID);
    LOAD_OPTIONAL_SDL(GameControllerNameForIndex);
    LOAD_OPTIONAL_SDL(GameControllerTypeForIndex);
    LOAD_OPTIONAL_SDL(LockJoysticks);
    LOAD_OPTIONAL_SDL(UnlockJoysticks);
#undef LOAD_OPTIONAL_SDL
    SDL_version version{}; api.GetVersion(&version);
    if (version.major != 2 || SDL_VERSIONNUM(version.major, version.minor, version.patch) < SDL_VERSIONNUM(2, 0, 18)) {
        std::fprintf(stderr, "[gamepad] SDL 2.0.18+ required; using fallback\n");
        return false;
    }
    api.SetHint(SDL_HINT_JOYSTICK_HIDAPI, "1");
    api.SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4, "1");
    api.SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5, "1");
    // Sony Bluetooth needs enhanced reports for motor output (also used by Oni3).
    api.SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS4_RUMBLE, enabled ? "1" : "0");
    api.SetHint(SDL_HINT_JOYSTICK_HIDAPI_PS5_RUMBLE, enabled ? "1" : "0");
    // SDL has no window here (raylib owns it). Focus is gated explicitly below.
    api.SetHint(SDL_HINT_JOYSTICK_ALLOW_BACKGROUND_EVENTS, "1");
    if (api.InitSubSystem(SDL_INIT_GAMECONTROLLER) != 0) {
        std::fprintf(stderr, "[gamepad] SDL init failed: %s\n", api.GetError());
        return false;
    }
    api.GameControllerEventState(SDL_IGNORE);
    api.JoystickEventState(SDL_IGNORE);
    ready = true;
    std::fprintf(stderr, "[gamepad] SDL %u.%u.%u ready; rumble=%d; controllers=%d\n",
                 version.major, version.minor, version.patch, enabled, api.NumJoysticks());
    return true;
}
void closePad(Controller &c) {
    if (c.pad) {
        if (c.rumbleAvailable) api.GameControllerRumble(c.pad, 0, 0, 0);
        api.GameControllerClose(c.pad);
        c.pad = nullptr;
    }
    c.instanceId = -1;
    c.failureLogged = false;
    c.request.store(0, std::memory_order_release);
    c.lastMotors = 0; c.lastOutput = 0; c.rumbleAvailable = false;
}
void motors(Controller &c, bool focused, uint64_t now) {
    const uint64_t r = c.request.load(std::memory_order_acquire);
    const uint64_t published = r >> 16;
    const uint64_t age = now >= published ? now - published : 0;
    const uint16_t value = enabled && focused && r && age < 750 ? static_cast<uint16_t>(r) : 0;
    if (!focused) c.request.store(0, std::memory_order_release);
    if (!c.rumbleAvailable || (value == c.lastMotors && (!value || now - c.lastOutput < 100))) return;
    // Large PS2 motor: variable low frequency. Small motor: binary high frequency.
    const int result = api.GameControllerRumble(c.pad, static_cast<Uint16>((value >> 8) * 257u),
                                               (value & 1u) ? 65535u : 0u, value ? 250u : 0u);
    if (result != 0 && !c.failureLogged) {
        c.failureLogged = true;
        std::fprintf(stderr, "[gamepad] rumble failed: %s\n", api.GetError());
    }
    c.lastMotors = value; c.lastOutput = now;
}
// [Fixer] Button layout family for a menu's button art. Pads without a known type (generic X-input pads, many
// third-party controllers) report SDL_CONTROLLER_TYPE_UNKNOWN; SDL maps them to the A/B/X/Y positions, so they count
// as the Xbox layout.
int familyOfType(SDL_GameControllerType type) {
    switch (type) {
    case SDL_CONTROLLER_TYPE_PS3: case SDL_CONTROLLER_TYPE_PS4: case SDL_CONTROLLER_TYPE_PS5: return 1;
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_PRO: case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_LEFT:
    case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_RIGHT: case SDL_CONTROLLER_TYPE_NINTENDO_SWITCH_JOYCON_PAIR: return 3;
    default: return 2;
    }
}
// SDL's device-index calls race its hot-plug thread unless the joystick list is locked.
struct JoystickLock {
    JoystickLock() { if (api.LockJoysticks) api.LockJoysticks(); }
    ~JoystickLock() { if (api.UnlockJoysticks) api.UnlockJoysticks(); }
    JoystickLock(const JoystickLock &) = delete;
    JoystickLock &operator=(const JoystickLock &) = delete;
};
}

void dodConfigureGamepad(bool rumbleEnabled) { enabled = rumbleEnabled; }
bool dodGamepadRumbleEnabled() { return enabled; }
int dodGamepadDescribe(DodGamepadInfo *out, int max) {
    if (!ready || !out || max <= 0 || !api.GameControllerNameForIndex || !api.GameControllerTypeForIndex) return 0;
    const JoystickLock lock;
    int n = 0;
    for (int i = 0, count = api.NumJoysticks(); i < count && n < max; ++i) {
        if (!api.IsGameController(i)) continue;
        DodGamepadInfo &info = out[n++];
        const char *name = api.GameControllerNameForIndex(i);
        std::snprintf(info.name, sizeof(info.name), "%s", name ? name : "?");
        info.family = familyOfType(api.GameControllerTypeForIndex(i));
        const SDL_JoystickID id = api.JoystickGetDeviceInstanceID ? api.JoystickGetDeviceInstanceID(i) : -1;
        info.slot = id < 0 ? -1 : id == pads[0].instanceId ? 0 : id == pads[1].instanceId ? 1 : -1;
    }
    return n;
}
bool dodGamepadSwap() {
    if (!ready || !pads[0].pad || !pads[1].pad) return false;
    if (!api.GameControllerGetAttached(pads[0].pad) || !api.GameControllerGetAttached(pads[1].pad)) return false;
    // Stop both motors first: a request belongs to its port, not to the controller that moves away from it.
    for (auto &c : pads) {
        if (c.rumbleAvailable && c.lastMotors) api.GameControllerRumble(c.pad, 0, 0, 0);
        c.request.store(0, std::memory_order_release);
        c.lastMotors = 0; c.lastOutput = 0; c.failureLogged = false;
    }
    std::swap(pads[0].pad, pads[1].pad);
    std::swap(pads[0].instanceId, pads[1].instanceId);
    std::swap(pads[0].rumbleAvailable, pads[1].rumbleAvailable);
    std::fprintf(stderr, "[gamepad] swapped: port 0 instance=%d, port 1 instance=%d\n",
                 static_cast<int>(pads[0].instanceId), static_cast<int>(pads[1].instanceId));
    return true;
}
void dodRequestPadRumble(int port, uint8_t large, uint8_t small) {
    if (port < 0 || port >= 2) return;
    auto &request = pads[port].request;
    const auto value = (nowMs() << 16) | (uint64_t(large) << 8) | (small & 1u);
    const auto old = request.exchange(value, std::memory_order_acq_rel);
    static const bool trace = std::getenv("DOD_PAD_TRACE") != nullptr;
    static std::atomic<unsigned> logged[2]{};
    if (trace && static_cast<uint16_t>(old) != static_cast<uint16_t>(value) &&
        logged[port].fetch_add(1, std::memory_order_relaxed) < 128)
        std::fprintf(stderr, "[gamepad] port=%d guest motors large=%u small=%u\n", port, large, small & 1u);
}
bool dodGamepadBackendReady() { return ready; }

static void updateControllers(uint64_t now) {
    api.PumpEvents();
    api.GameControllerUpdate();
    for (auto &c : pads) {
        if (c.pad && !api.GameControllerGetAttached(c.pad)) {
            closePad(c);
            nextScan = 0;
        }
    }
    if ((pads[0].pad && pads[1].pad) || now < nextScan) return;
    nextScan = now + 500;
    for (int i = 0, count = api.NumJoysticks(); i < count; ++i) {
        if (!api.IsGameController(i)) continue;
        auto id = api.JoystickGetDeviceInstanceID ? api.JoystickGetDeviceInstanceID(i) : -1;
        if (id >= 0 && (id == pads[0].instanceId || id == pads[1].instanceId)) continue;
        SDL_GameController *candidate = api.GameControllerOpen(i);
        if (!candidate) continue;
        if (api.GameControllerGetJoystick && api.JoystickInstanceID)
            if (auto *joystick = api.GameControllerGetJoystick(candidate)) {
                const auto openedId = api.JoystickInstanceID(joystick);
                if (openedId >= 0) id = openedId;
            }
        // SDL2 also returns a reference to the same controller handle when reopened.
        if (candidate == pads[0].pad || candidate == pads[1].pad ||
            (id >= 0 && (id == pads[0].instanceId || id == pads[1].instanceId))) {
            api.GameControllerClose(candidate);
            continue;
        }
        const int port = pads[0].pad ? 1 : 0;
        auto &c = pads[port];
        c.pad = candidate;
        c.instanceId = id;
        c.request.store(0, std::memory_order_release);
        c.rumbleAvailable = api.GameControllerHasRumble(candidate) == SDL_TRUE;
        std::fprintf(stderr, "[gamepad] port=%d connected: %s; rumble=%d\n", port, api.GameControllerName(candidate), c.rumbleAvailable);
        if (pads[0].pad && pads[1].pad) break;
    }
}

bool dodPollGamepad(uint8_t *data, bool focused) {
    return dodPollGamepadPort(0, data, focused);
}
bool dodPollGamepadPort(int port, uint8_t *data, bool focused) {
    if (port < 0 || port >= 2 || !data || !initialize()) return false;
    const uint64_t now = nowMs();
    updateControllers(now);
    auto &c = pads[port];
    auto *pad = c.pad;
    if (!pad) return false;
    motors(c, focused, now);
    if (!focused) return true; // retain controller priority, publish neutral input
    uint16_t buttons = 0xFFFFu;
    const struct { SDL_GameControllerButton button; uint16_t mask; } bindings[] = {
        {SDL_CONTROLLER_BUTTON_A,0x4000}, {SDL_CONTROLLER_BUTTON_B,0x2000},
        {SDL_CONTROLLER_BUTTON_X,0x8000}, {SDL_CONTROLLER_BUTTON_Y,0x1000},
        {SDL_CONTROLLER_BUTTON_BACK,1}, {SDL_CONTROLLER_BUTTON_START,8},
        {SDL_CONTROLLER_BUTTON_LEFTSTICK,2}, {SDL_CONTROLLER_BUTTON_RIGHTSTICK,4},
        {SDL_CONTROLLER_BUTTON_LEFTSHOULDER,0x400}, {SDL_CONTROLLER_BUTTON_RIGHTSHOULDER,0x800},
        {SDL_CONTROLLER_BUTTON_DPAD_UP,0x10}, {SDL_CONTROLLER_BUTTON_DPAD_DOWN,0x40},
        {SDL_CONTROLLER_BUTTON_DPAD_LEFT,0x80}, {SDL_CONTROLLER_BUTTON_DPAD_RIGHT,0x20}
    };
    for (const auto &b : bindings) if (api.GameControllerGetButton(pad, b.button)) buttons &= ~b.mask;
    if (api.GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERLEFT) > 8192) buttons &= ~0x100u;
    if (api.GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_TRIGGERRIGHT) > 8192) buttons &= ~0x200u;
    data[2] = static_cast<uint8_t>(buttons); data[3] = static_cast<uint8_t>(buttons >> 8);
    const int rx = api.GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTX);
    const int ry = api.GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_RIGHTY);
    const int lx = api.GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTX);
    const int ly = api.GameControllerGetAxis(pad, SDL_CONTROLLER_AXIS_LEFTY);
    ps2stick::mapPair(rx, ry, data[4], data[5], squareStick);
    ps2stick::mapPair(lx, ly, data[6], data[7], squareStick);
    return true;
}
void dodShutdownGamepad() {
    for (auto &c : pads) closePad(c);
    nextScan = 0;
    attempted = false;
    if (ready) api.QuitSubSystem(SDL_INIT_GAMECONTROLLER);
    ready = false;
    if (api.dll) { FreeLibrary(api.dll); api.dll = nullptr; }
}
#else
void dodConfigureGamepad(bool) {}
bool dodGamepadRumbleEnabled() { return false; }
int dodGamepadDescribe(DodGamepadInfo *, int) { return 0; }
bool dodGamepadSwap() { return false; }
void dodRequestPadRumble(int, uint8_t, uint8_t) {}
bool dodPollGamepad(uint8_t *, bool) { return false; }
bool dodPollGamepadPort(int, uint8_t *, bool) { return false; }
bool dodGamepadBackendReady() { return false; }
void dodShutdownGamepad() {}
#endif
