// The production in-game menu (ps2_host_menu.cpp) against recording stubs: raylib (stubs/host_menu/raylib.h), the
// PCSX2 GS front end, the report service, the controllers and the F2 / F3 panels. A fake Pcsx2GsUi table records what
// the menu draws and reports a click on chosen labels, so the pages are driven as a user would.
#include "ps2_host_menu.h"

#include "dod_gamepad.h"
#include "gs/dod_pcsx2_gs.h"
#include "gs/pcsx2gs_api.h"
#include "ps2_cheats.h"
#include "ps2_host_report.h"
#include "ps2_trainer.h"
#include <raylib.h>

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <set>
#include <string>
#include <thread>
#include <vector>

#define CHECK(condition) do { if (!(condition)) { \
    std::fprintf(stderr, "line %d: %s\n", __LINE__, #condition); dumpLog(); return 1; } } while (false)

namespace
{
    double g_now = 0.0;
    bool g_esc = false, g_hidden = false, g_borderless = false, g_active = true, g_cheats = false, g_trainer = false;
    int g_screenW = 1280, g_screenH = 960, g_scale = 2, g_pads = 0;
    std::vector<std::string> g_log; // what the menu did to the host
    std::vector<std::string> g_ui;  // what the menu drew in the last draw()
    std::set<std::string> g_click;  // labels that report a click in the next draw()
    int g_sliderSet = -1;           // the value a slider reports in the next draw()
    void (*g_draw)(const Pcsx2GsUi *, void *) = nullptr;

    void note(const std::string &line) { g_log.push_back(line); }

    void dumpLog()
    {
        for (const std::string &line : g_log)
            std::fprintf(stderr, "  log: %s\n", line.c_str());
        for (const std::string &line : g_ui)
            std::fprintf(stderr, "  ui: %s\n", line.c_str());
    }

    bool logged(const std::string &line) { return std::find(g_log.begin(), g_log.end(), line) != g_log.end(); }
    bool drew(const std::string &line) { return std::find(g_ui.begin(), g_ui.end(), line) != g_ui.end(); }
    size_t count(const std::string &line) { return static_cast<size_t>(std::count(g_log.begin(), g_log.end(), line)); }
}

// ---------------------------------------------------------------- host stubs
bool IsWindowState(unsigned int flag)
{
    return (flag == FLAG_WINDOW_HIDDEN && g_hidden) || (flag == FLAG_BORDERLESS_WINDOWED_MODE && g_borderless);
}
void ToggleBorderlessWindowed() { g_borderless = !g_borderless; note("ToggleBorderlessWindowed"); }
bool IsWindowFullscreen() { return false; }
int GetScreenWidth() { return g_screenW; }
int GetScreenHeight() { return g_screenH; }
int GetCurrentMonitor() { return 0; }
int GetMonitorWidth(int) { return 1920; }
int GetMonitorHeight(int) { return 1080; }
Vector2 GetMonitorPosition(int) { return Vector2{0.0f, 0.0f}; }
void SetWindowSize(int w, int h)
{
    g_screenW = w;
    g_screenH = h;
    note("SetWindowSize " + std::to_string(w) + "x" + std::to_string(h));
}
void SetWindowPosition(int, int) {}
double GetTime() { return g_now; }
bool IsKeyDown(int key) { return key == KEY_ESCAPE && g_esc; }
bool IsWindowFocused() { return true; }
float GetMouseWheelMove() { return 0.0f; }
void *GetWindowHandle() { return nullptr; }

namespace dodpcsx2
{
    bool active() { return g_active; }
    int scale() { return g_scale; }
    void setScale(int scale)
    {
        g_scale = scale;
        note("setScale " + std::to_string(scale));
    }
    void setMenu(void (*draw)(const ::Pcsx2GsUi *, void *), void *)
    {
        g_draw = draw;
        note(draw ? "setMenu draw" : "setMenu null");
    }
    void menuInput(uint32_t, uint32_t, float) {}
}

namespace ps2_host_report
{
    bool g_overlay = false;
    void setOverlay(bool on)
    {
        g_overlay = on;
        note(std::string("overlay ") + (on ? "1" : "0"));
    }
    bool overlay() { return g_overlay; }
    void hostTick() {}
    std::string lastSample() { return "30 fps"; }
    std::string hostSummary() { return "CPU: test\nGPU: test"; }
    void exportDiagnostics(const std::string &settingsFile) { note("export " + settingsFile); }
    std::string exportStatus() { return ""; }
}

int dodGamepadDescribe(DodGamepadInfo *out, int max)
{
    const int n = std::min(g_pads, max);
    for (int i = 0; i < n; ++i)
    {
        std::snprintf(out[i].name, sizeof(out[i].name), "Pad %d", i);
        out[i].family = i + 1;
        out[i].slot = i < 2 ? i : -1;
    }
    return n;
}
bool dodGamepadSwap()
{
    note("swap");
    return g_pads >= 2;
}
bool ps2CheatsMenuOpen() { return g_cheats; }
bool ps2TrainerMenuOpen() { return g_trainer; }

// ---------------------------------------------------------------- a recording UI table
namespace ui
{
    int clicked(const std::string &kind, const char *text)
    {
        const std::string label = text ? text : "";
        g_ui.push_back(kind + ":" + label);
        return g_click.count(label) ? 1 : 0;
    }
    void shown(const std::string &kind, const char *text) { g_ui.push_back(kind + ":" + (text ? text : "")); }

    int beginWindow(const char *title, int *, float, float)
    {
        shown("window", title);
        return 1;
    }
    void endWindow() { g_ui.push_back("end"); }
    int beginTabBar(const char *) { return 1; }
    void endTabBar() {}
    int beginTab(const char *) { return 1; }
    void endTab() {}
    void text(const char *t) { shown("text", t); }
    void textWrapped(const char *t) { shown("text", t); }
    void textDisabled(const char *t) { shown("dim", t); }
    void textColored(uint32_t, const char *t) { shown("text", t); }
    void heading(const char *t) { shown("heading", t); }
    int checkbox(const char *label, int *) { return clicked("checkbox", label); }
    int button(const char *label) { return clicked("button", label); }
    void sameLine() {}
    void separator() {}
    void spacing() {}
    int beginChild(const char *, float, float) { return 1; }
    void endChild() {}
    void pushId(int) {}
    void popId() {}
    int combo(const char *label, int *, const char *const *, int) { return clicked("combo", label); }
    int radio(const char *label, int) { return clicked("radio", label); }
    int smallButton(const char *label) { return clicked("button", label); }
    void separatorText(const char *t) { shown("section", t); }
    void indent() {}
    void unindent() {}
    void setNextWidth(float) {}
    void beginDisabled(int) {}
    void endDisabled() {}
    uint32_t g_panelFlags = 0;
    int beginPanel(const char *title, int *, float, float, uint32_t flags)
    {
        g_panelFlags = flags;
        shown("panel", title);
        return 1;
    }
    void tooltip(const char *) {}
    int buttonWide(const char *label, float) { return clicked("button", label); }
    void pushTheme(const uint32_t *, int) { g_ui.push_back("push_theme"); }
    void popTheme() { g_ui.push_back("pop_theme"); }
    void dim(float) {}
    int beginSidebar(const char *id, float, float, uint32_t, float, int) { shown("sidebar", id); return 1; }
    void railCap(const char *title, const char *) { shown("cap", title); }
    int railItem(const char *label, const char *, int) { return clicked("rail", label); }
    void railBottom(int) {}
    void pageTitle(const char *t) { shown("page", t); }
    void section(const char *t) { shown("section", t); }
    int segment(const char *label, int) { return clicked("seg", label); }
    int sliderInt(const char *label, int *value, int, int)
    {
        shown("slider", label);
        if (g_sliderSet < 0)
            return 0;
        *value = g_sliderSet;
        return 1;
    }
    int sliderFloat(const char *label, float *, float, float) { shown("slider", label); return 0; }
    void overlayText(float, float, uint32_t, const char *) {}
    void overlayMark(float, float, float, uint32_t, const char *) {}

    // The table as a pcsx2gs.dll of that version has it: newer fields are null.
    Pcsx2GsUi table(uint32_t version)
    {
        Pcsx2GsUi t{};
        t.version = version;
        t.begin_window = beginWindow; t.end_window = endWindow; t.begin_tab_bar = beginTabBar; t.end_tab_bar = endTabBar;
        t.begin_tab = beginTab; t.end_tab = endTab; t.text = text; t.text_wrapped = textWrapped;
        t.text_disabled = textDisabled; t.text_colored = textColored; t.heading = heading; t.checkbox = checkbox;
        t.button = button; t.same_line = sameLine; t.separator = separator; t.spacing = spacing;
        t.begin_child = beginChild; t.end_child = endChild; t.push_id = pushId; t.pop_id = popId;
        t.combo = combo; t.radio = radio; t.small_button = smallButton; t.separator_text = separatorText;
        t.indent = indent; t.unindent = unindent; t.set_next_width = setNextWidth; t.begin_disabled = beginDisabled;
        t.end_disabled = endDisabled;
        if (version >= 3u) { t.begin_panel = beginPanel; t.tooltip = tooltip; }
        if (version >= 4u) t.button_wide = buttonWide;
        if (version >= 5u)
        {
            t.push_theme = pushTheme; t.pop_theme = popTheme; t.dim = dim; t.begin_sidebar = beginSidebar;
            t.rail_cap = railCap; t.rail_item = railItem; t.rail_bottom = railBottom; t.page_title = pageTitle;
            t.section = section; t.segment = segment;
        }
        if (version >= 6u) { t.slider_int = sliderInt; t.slider_float = sliderFloat; }
        if (version >= 7u) { t.overlay_text = overlayText; t.overlay_mark = overlayMark; }
        return t;
    }
}

namespace
{
    // One host frame at time t (the menu's tick, as ps2_runtime.cpp calls it).
    void tick(double t)
    {
        g_now = t;
        ps2_host_menu::hostTick();
    }

    // Draws the menu once with the table, clicking the given labels; then one host frame applies what was chosen.
    void draw(const Pcsx2GsUi &table, std::set<std::string> clicks = {}, int slider = -1)
    {
        g_ui.clear();
        g_click = std::move(clicks);
        g_sliderSet = slider;
        if (g_draw)
            g_draw(&table, nullptr);
        g_click.clear();
        g_sliderSet = -1;
        tick(g_now + 0.016);
    }

    // Holds Escape from t for the menu's 0.75 s and lets it go.
    void openWithEscape(double t)
    {
        g_esc = true;
        tick(t);
        tick(t + 0.8);
        g_esc = false;
        tick(t + 0.85);
    }

    // The slide-out lasts 0.22 s on the steady clock.
    void waitSlide() { std::this_thread::sleep_for(std::chrono::milliseconds(260)); }

    ps2_host_menu::Hooks recordingHooks()
    {
        ps2_host_menu::Hooks hooks;
        hooks.save = [](const std::string &key, const std::string &value) { note("save " + key + "=" + value); };
        hooks.exit = [] { note("exit"); };
        hooks.settingsFile = "game.ini";
        return hooks;
    }

    const std::string kTimes = "\xC3\x97";

    int neutral()
    {
        g_esc = true;
        for (double t = 0.0; t < 2.0; t += 0.1)
            tick(t);
        CHECK(!ps2_host_menu::enabled() && !ps2_host_menu::escapeOwned() && !ps2_host_menu::startOwned());
        CHECK(!ps2_host_menu::isOpen() && g_log.empty() && !g_draw);
        return 0;
    }

    int cpuRaster()
    {
        g_active = false;
        ps2_host_menu::enable(recordingHooks());
        g_esc = true;
        for (double t = 0.0; t < 2.0; t += 0.1)
            tick(t);
        CHECK(ps2_host_menu::enabled() && !ps2_host_menu::escapeOwned() && !ps2_host_menu::startOwned());
        CHECK(!ps2_host_menu::isOpen() && !g_draw);
        return 0;
    }

    int escape()
    {
        ps2_host_menu::enable(recordingHooks());
        CHECK(ps2_host_menu::escapeOwned());
        // A short press goes to the game once, when it is let go.
        g_esc = true;
        tick(0.0);
        tick(0.5);
        CHECK(!ps2_host_menu::takeEscapeTap());
        g_esc = false;
        tick(0.6);
        CHECK(ps2_host_menu::takeEscapeTap() && !ps2_host_menu::takeEscapeTap() && !ps2_host_menu::isOpen());
        // A hold opens the menu at 0.75 s.
        g_esc = true;
        tick(1.0);
        tick(1.7);
        CHECK(!ps2_host_menu::isOpen() && !g_draw);
        tick(1.76);
        CHECK(ps2_host_menu::isOpen() && ps2_host_menu::isShowing() && g_draw && logged("setMenu draw"));
        tick(2.0); // still the press that opened it
        CHECK(ps2_host_menu::isShowing());
        g_esc = false;
        tick(2.1);
        CHECK(!ps2_host_menu::takeEscapeTap());
        // A new press on the main page closes it after the slide.
        g_esc = true;
        tick(2.2);
        CHECK(ps2_host_menu::isShowing());
        waitSlide();
        tick(2.3);
        CHECK(!ps2_host_menu::isShowing() && logged("setMenu null"));
        CHECK(ps2_host_menu::isOpen()); // Escape is still held: the game stays released
        g_esc = false;
        tick(2.4);
        CHECK(!ps2_host_menu::isOpen() && !ps2_host_menu::takeEscapeTap());
        return 0;
    }

    int start()
    {
        ps2_host_menu::enable(recordingHooks());
        CHECK(ps2_host_menu::startOwned());
        ps2_host_menu::setHostPad(0u, true);
        tick(0.0);
        tick(0.5);
        ps2_host_menu::setHostPad(0u, false);
        tick(0.6);
        CHECK(ps2_host_menu::takeStartTap() && !ps2_host_menu::takeStartTap() && !ps2_host_menu::isOpen());
        ps2_host_menu::setHostPad(0u, true);
        tick(1.0);
        tick(1.9);
        CHECK(!ps2_host_menu::isOpen());
        tick(2.01);
        CHECK(ps2_host_menu::isShowing());
        ps2_host_menu::setHostPad(0u, false);
        tick(2.1);
        // B / circle goes back one page; on the main page it closes the menu.
        const Pcsx2GsUi table = ui::table(7u);
        draw(table, {"Display"});
        draw(table);
        CHECK(drew("page:Display"));
        ps2_host_menu::setHostPad(PCSX2GS_PAD_BACK, false);
        tick(2.2);
        ps2_host_menu::setHostPad(0u, false);
        tick(2.3);
        draw(table);
        CHECK(!drew("page:Display") && ps2_host_menu::isShowing());
        ps2_host_menu::setHostPad(0u, true); // START closes it
        tick(2.4);
        waitSlide();
        ps2_host_menu::setHostPad(0u, false);
        tick(2.5);
        tick(2.6);
        CHECK(!ps2_host_menu::isShowing() && !ps2_host_menu::isOpen() && !ps2_host_menu::takeStartTap());
        return 0;
    }

    int sidebar()
    {
        ps2_host_menu::Hooks hooks = recordingHooks();
        hooks.setVolume = [](int percent) { note("volume " + std::to_string(percent)); };
        hooks.setRumble = [](bool on) { note(std::string("rumble ") + (on ? "1" : "0")); };
        hooks.title = "Test";
        hooks.text = {{"Display", "Screen"}};
        ps2_host_menu::enable(hooks);
        g_pads = 2;
        openWithEscape(0.0);
        const Pcsx2GsUi table = ui::table(7u);
        draw(table);
        CHECK(drew("cap:Test") && drew("rail:Screen") && drew("rail:Sound and controllers") && drew("rail:Diagnostics"));
        CHECK(drew("rail:Exit game") && drew("rail:Return to game") && drew("push_theme") && drew("pop_theme"));

        // Display: the port's translation, window / borderless only, sizes that fit 1920 x 1080, scale 1..6.
        draw(table, {"Screen"});
        draw(table);
        CHECK(drew("page:Screen") && drew("seg:Window##mode0") && drew("seg:Borderless fullscreen##mode1"));
        CHECK(!drew("seg:Exclusive fullscreen##mode2"));
        CHECK(drew("seg:1920 " + kTimes + " 1080##size6") && !drew("seg:1920 " + kTimes + " 1440##size7"));
        CHECK(drew("seg:6" + kTimes + "##scale6") && !drew("seg:7" + kTimes + "##scale7"));
        CHECK(drew("dim:Now: Window 1280 " + kTimes + " 960"));
        draw(table, {"3" + kTimes + "##scale3"});
        CHECK(logged("setScale 3"));
        draw(table, {"1280 " + kTimes + " 720##size3"});
        CHECK(logged("SetWindowSize 1280x720") && logged("save window=1280x720"));
        draw(table, {"Borderless fullscreen##mode1"});
        CHECK(logged("ToggleBorderlessWindowed") && logged("save fullscreen=1") && g_borderless);
        CHECK(!std::any_of(g_log.begin(), g_log.end(), [](const std::string &l) { return l.rfind("save fullscreen_mode", 0) == 0; }));

        // Sound and controllers: volume (saved when the menu closes), rumble, the attached controllers, swap.
        draw(table, {"Sound and controllers"});
        draw(table, {}, 40);
        CHECK(drew("slider:##volume") && logged("volume 40") && !logged("save volume=40"));
        CHECK(drew("text:1. Pad 0 \xC2\xB7 PlayStation layout \xE2\x80\x94 1P"));
        CHECK(drew("text:2. Pad 1 \xC2\xB7 Xbox layout \xE2\x80\x94 2P"));
        CHECK(!drew("section:1P uses") && !drew("section:Button art")); // no hooks, no rows
        draw(table, {"Off##rumble0"});
        CHECK(logged("rumble 0") && logged("save rumble=0"));
        draw(table, {"Swap the first and second controllers##swap"});
        CHECK(logged("swap"));

        // Diagnostics.
        draw(table, {"Diagnostics"});
        draw(table, {"Show##overlay1"});
        CHECK(logged("overlay 1") && logged("save perf_overlay=1"));
        draw(table, {"Export diagnostics package##export"});
        CHECK(logged("export game.ini") && drew("dim:CPU: test") && drew("dim:GPU: test") && drew("text:30 fps"));

        // Exit: cancel first, then confirm.
        draw(table, {"Exit game"});
        draw(table, {"Cancel##exitcancel"});
        draw(table);
        CHECK(!drew("page:Exit game") && !logged("exit"));
        draw(table, {"Exit game"});
        draw(table, {"Exit game##exitconfirm"});
        CHECK(logged("save volume=40") && logged("exit") && logged("setMenu null") && !ps2_host_menu::isShowing());
        return 0;
    }

    int centered()
    {
        ps2_host_menu::Hooks hooks = recordingHooks();
        hooks.setVolume = [](int percent) { note("volume " + std::to_string(percent)); };
        ps2_host_menu::enable(hooks);
        openWithEscape(0.0);
        // A version 3 table (an older pcsx2gs.dll): centered panels and radio buttons; no newer field is called (they
        // are null here, so calling one would crash the test).
        const Pcsx2GsUi table = ui::table(3u);
        draw(table);
        CHECK(drew("panel:Menu###ps2menu_page0") && (ui::g_panelFlags & PCSX2GS_PANEL_CENTER));
        CHECK(drew("button:Display") && drew("button:Sound and controllers") && drew("button:Return to game"));
        draw(table, {"Display"});
        draw(table);
        CHECK(drew("panel:Display###ps2menu_page1") && drew("radio:Window##mode0") && drew("button:Back##back"));
        draw(table, {"Back##back"});
        draw(table, {"Sound and controllers"});
        draw(table, {"50%##volume"});
        CHECK(drew("radio:50%##volume") && logged("volume 50"));
        draw(table, {"Back##back"});
        draw(table, {"Return to game"});
        waitSlide();
        tick(g_now + 0.1);
        CHECK(!ps2_host_menu::isShowing() && logged("save volume=50"));
        return 0;
    }

    int yield()
    {
        ps2_host_menu::enable(recordingHooks());
        openWithEscape(0.0);
        CHECK(ps2_host_menu::isShowing());
        // The F2 panel opened over the menu (its tick runs after the menu's): the menu gives the slot away.
        g_cheats = true;
        tick(1.0);
        CHECK(!ps2_host_menu::isShowing() && !logged("setMenu null"));
        // While a panel is shown, Escape is the panel's: no menu, no tap.
        g_esc = true;
        tick(1.1);
        tick(2.5);
        g_esc = false;
        tick(2.6);
        CHECK(!ps2_host_menu::isShowing() && !ps2_host_menu::takeEscapeTap() && count("setMenu draw") == 1);
        g_cheats = false;
        g_trainer = true; // the F3 panel likewise
        g_esc = true;
        tick(3.0);
        tick(4.0);
        g_esc = false;
        tick(4.1);
        CHECK(count("setMenu draw") == 1);
        g_trainer = false;
        openWithEscape(5.0);
        CHECK(ps2_host_menu::isShowing() && count("setMenu draw") == 2);
        return 0;
    }

    // PS2_HOST_MENU_TEST (set by the Python test) drives every action.
    int script()
    {
        ps2_host_menu::Hooks hooks = recordingHooks();
        hooks.setVolume = [](int percent) { note("volume " + std::to_string(percent)); };
        hooks.setRumble = [](bool on) { note(std::string("rumble ") + (on ? "1" : "0")); };
        hooks.setPlayers = [](int p1, int p2) { note("players " + std::to_string(p1) + " " + std::to_string(p2)); };
        hooks.setGlyphMode = [](int mode) { note("glyphs " + std::to_string(mode)); };
        ps2_host_menu::enable(hooks);
        g_pads = 2;
        for (int i = 0; i <= 44; ++i)
            tick(i * 0.05);
        const std::vector<std::string> expected = {
            "setMenu draw", "SetWindowSize 1024x768", "save window=1024x768", "save fullscreen=1",
            "ToggleBorderlessWindowed", "setScale 3", "rumble 0", "save rumble=0", "volume 55", "overlay 1",
            "save perf_overlay=1", "export game.ini", "swap", "glyphs 2", "save button_glyphs=xbox", "players 0 3",
            "save p2_device=off", "setMenu null", "save volume=55", "exit"};
        CHECK(g_log == expected);
        return 0;
    }

    int hidden()
    {
        g_hidden = true;
        ps2_host_menu::enable(recordingHooks());
        openWithEscape(0.0);
        const Pcsx2GsUi table = ui::table(7u);
        draw(table, {"Display"});
        draw(table, {"Borderless fullscreen##mode1"});
        CHECK(!logged("ToggleBorderlessWindowed") && !logged("save fullscreen=1"));
        CHECK(drew("dim:A hidden test window cannot change its display mode."));
        return 0;
    }

    int exclusive()
    {
        ps2_host_menu::Hooks hooks = recordingHooks();
        hooks.exclusiveFullscreen = true;
        hooks.maxScale = 0;
        ps2_host_menu::enable(hooks);
        openWithEscape(0.0);
        const Pcsx2GsUi table = ui::table(7u);
        draw(table, {"Display"});
        draw(table, {"Exclusive fullscreen##mode2"});
        CHECK(logged("save fullscreen=1") && logged("save fullscreen_mode=exclusive") && logged("ToggleBorderlessWindowed"));
        draw(table);
        CHECK(drew("dim:At the next start: Exclusive fullscreen") && drew("dim:Now: Borderless fullscreen"));
        CHECK(!drew("section:Internal resolution")); // maxScale 0 leaves the row out
        draw(table, {"Window##mode0"});
        CHECK(logged("save fullscreen_mode=borderless") && !g_borderless);
        return 0;
    }

    int noExclusive()
    {
        ps2_host_menu::enable(recordingHooks()); // PS2_HOST_MENU_TEST asks for exclusive: not offered, ignored
        for (int i = 0; i <= 30; ++i)
            tick(i * 0.05);
        CHECK(logged("setMenu draw") && !logged("save fullscreen=1") && !logged("ToggleBorderlessWindowed"));
        return 0;
    }
}

int main(int argc, char **argv)
{
    const std::string mode = argc == 2 ? argv[1] : "";
    if (mode == "neutral") return neutral();
    if (mode == "cpu-raster") return cpuRaster();
    if (mode == "escape") return escape();
    if (mode == "start") return start();
    if (mode == "sidebar") return sidebar();
    if (mode == "centered") return centered();
    if (mode == "yield") return yield();
    if (mode == "script") return script();
    if (mode == "hidden") return hidden();
    if (mode == "exclusive") return exclusive();
    if (mode == "no-exclusive") return noExclusive();
    std::fprintf(stderr, "unknown mode %s\n", mode.c_str());
    return 2;
}
