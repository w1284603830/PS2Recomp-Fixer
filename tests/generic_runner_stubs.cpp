#include "Common.h"
#include "ps2_host_cpu.h"
#include "ps2_host_os.h"
namespace ps2host
{
    bool cpuMeetsBaseline(std::string *) { return true; }
    void installCrashHandler() {}
}
bool dodKzvuInstall(PS2Runtime &, const char *) { return true; }
void dodConfigureGamepad(bool) {}
void dodRequestPadRumble(int, uint8_t, uint8_t) {}
bool dodPeekHostPadInput(int, uint8_t *, size_t) { return false; }
bool dodReadHostPadInputForPoll(int, uint8_t *, size_t) { return false; }
namespace ps2x::iop
{
    void (*g_dodPadRumbleOutput)(int, uint8_t, uint8_t) = nullptr;
    bool (*g_dodPadPollStateProvider)(int, uint8_t *) = nullptr;
    bool (*g_dodPadStateProvider)(int, uint8_t *) = nullptr;
}
namespace ps2_stubs { void setGsGParamAddress(uint32_t) {} }
namespace dodpcsx2 { void configure(const char *, int, int, const char *) {} }
#include "ps2_host_menu.h"
#include "ps2_host_report.h"
#include <cstdio>
namespace ps2_host_report
{
    void setOverlay(bool on) { std::fprintf(stderr, "[test-report] overlay=%d\n", on ? 1 : 0); }
}
namespace ps2_host_menu
{
    // Records what the runner hands the menu, then saves two settings the way the Display and Sound pages do.
    void enable(const Hooks &hooks)
    {
        std::fprintf(stderr, "[test-menu] enable display=%d volume=%d rumble=%d settings=%s title=%s setVolume=%d setRumble=%d\n",
                     hooks.displayMode, hooks.volume, hooks.rumble ? 1 : 0, hooks.settingsFile.c_str(),
                     hooks.title.c_str(), hooks.setVolume ? 1 : 0, hooks.setRumble ? 1 : 0);
        if (hooks.save)
        {
            hooks.save("window", "800x600");
            hooks.save("volume", "40");
        }
    }
}
