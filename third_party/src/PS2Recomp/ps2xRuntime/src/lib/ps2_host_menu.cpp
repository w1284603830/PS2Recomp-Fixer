// [Fixer] In-game menu: see include/ps2_host_menu.h. Taken from the in-game menus of the Ultraman, Dawn of Dreams and
// Onimusha 3 ports (one menu with their pages; the game-specific texts, settings files and looks stay in the ports).
#include "ps2_host_menu.h"

#include "dod_gamepad.h"
#include "gs/dod_pcsx2_gs.h"
#include "gs/pcsx2gs_api.h"
#include "ps2_cheats.h"
#include "ps2_host_report.h"
#include "ps2_trainer.h"

#include <raylib.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
// Only this from user32 (windows.h clashes with raylib's names), as ps2_pad.cpp.
extern "C" __declspec(dllimport) int __stdcall PostMessageW(void *window, unsigned int message, unsigned long long wparam,
                                                            long long lparam);
#endif

namespace ps2_host_menu
{
    namespace
    {
        enum Page : int { PageMain = 0, PageDisplay = 1, PageControllers = 2, PageExit = 3, PageReport = 4 };
        enum Mode : int { ModeWindow = 0, ModeBorderless = 1, ModeExclusive = 2 };

        // What the pages show: written on the window thread, copied by the draw callback (GS thread).
        struct State
        {
            bool hidden = false;
            int liveMode = ModeWindow, savedMode = ModeWindow;
            int windowW = 0, windowH = 0;
            int scale = 1;
            std::vector<std::pair<int, int>> sizes;
            std::vector<DodGamepadInfo> pads;
            int p1 = DeviceAuto, p2 = DeviceGamepad;
            int p1Source = 1, p2Source = 2;
            int volume = 100;
            bool rumble = true;
            int glyphMode = 0, glyphApplied = 0;
        };

        // What the user chose: set by the draw callback (or the test hook), applied on the window thread.
        struct Request
        {
            int scale = 0;
            int mode = -1;
            int windowW = 0, windowH = 0;
            int volume = -1;
            int rumble = -1;
            int p1 = -1, p2 = -1;
            int glyphs = -1;
            bool swap = false;
            int overlay = -1;
            bool exportReport = false;
            bool close = false;
            bool exit = false;
        };

        // Slide timing (seconds on the steady clock; the draw callback runs on the GS thread).
        constexpr double kSlideSeconds = 0.22;
        std::atomic<double> g_openedAt{0.0};
        std::atomic<double> g_closingAt{-1.0};
        std::atomic<double> g_pageAt{0.0};

        double clockSeconds()
        {
            return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
        }

        float easeOut(double elapsed)
        {
            const double t = std::clamp(elapsed / kSlideSeconds, 0.0, 1.0);
            return static_cast<float>(1.0 - (1.0 - t) * (1.0 - t) * (1.0 - t));
        }

        std::atomic<bool> g_enabled{false};
        std::atomic<bool> g_open{false};
        std::atomic<bool> g_guard{false}; // closed, but the keys / buttons used in it are still held
        std::atomic<int> g_page{PageMain};
        std::atomic<uint32_t> g_pad{0u};
        std::atomic<bool> g_padStart{false};
        Hooks g_hooks; // set once by enable(), before the GS thread draws; read-only afterwards
        std::mutex g_lock;
        State g_state;
        Request g_request;

        // Window thread.
        int g_liveMode = ModeWindow, g_savedMode = ModeWindow;
        int g_p1 = DeviceAuto, g_p2 = DeviceGamepad;
        int g_volume = 100;
        bool g_volumeUnsaved = false; // the slider moved: saved when the menu closes
        bool g_rumble = true;

        // Escape: held for kEscHoldSeconds opens the menu; a shorter press is handed back to the game.
        constexpr double kEscHoldSeconds = 0.75;
        double g_escDownAt = -1.0;
        bool g_escConsumed = false; // this press opened or closed the menu (or an F2 / F3 panel): ignored until released
        bool g_escTap = false;
        bool g_prevEsc = false;
        // 1P's controller START: held for kStartHoldSeconds opens the menu; a shorter press goes to the game.
        constexpr double kStartHoldSeconds = 1.0;
        double g_startDownAt = -1.0;
        bool g_startConsumed = false;
        bool g_startTap = false;
        bool g_prevStart = false;
        uint32_t g_prevPad = 0u;
        bool g_testEscDown = false, g_testStartDown = false;

        // UTF-8 spelled out as bytes: the runtime is not compiled with /utf-8, and a literal would take the code page's.
        constexpr const char *kTimes = "\xC3\x97";     // multiplication sign
        constexpr const char *kDot = "\xC2\xB7";       // middle dot
        constexpr const char *kDash = "\xE2\x80\x94";  // em dash

        // The port's translation of an English text.
        const char *tr(const char *english)
        {
            const auto it = g_hooks.text.find(english);
            return it == g_hooks.text.end() ? english : it->second.c_str();
        }

        // tr(text) with an ImGui id suffix ("##...") that keeps the widget's identity whatever the translation.
        std::string label(const char *english, const char *id)
        {
            return std::string(tr(english)) + "##" + id;
        }

        const char *deviceKey(int device)
        {
            switch (device)
            {
            case DeviceGamepad: return "gamepad";
            case DeviceKeyboard: return "keyboard";
            case DeviceOff: return "off";
            default: return "auto";
            }
        }

        const char *modeName(int mode)
        {
            return mode == ModeExclusive ? tr("Exclusive fullscreen") : mode == ModeBorderless ? tr("Borderless fullscreen")
                                                                                                : tr("Window");
        }

        const char *familyName(int family)
        {
            return family == 1 ? tr("PlayStation layout") : family == 2 ? tr("Xbox layout") : family == 3 ? tr("Nintendo layout")
                                                                                                           : tr("Controller");
        }

        const char *sourceName(int source)
        {
            switch (source)
            {
            case 0: return tr("Keyboard");
            case 1: return tr("First controller");
            case 2: return tr("Second controller");
            default: return tr("Nothing (no controller available)");
            }
        }

        void save(const char *key, const std::string &value)
        {
            if (g_hooks.save)
                g_hooks.save(key, value);
        }

        template <typename Change>
        void request(Change change)
        {
            std::lock_guard<std::mutex> lock(g_lock);
            change(g_request);
        }

        void setPage(int page)
        {
            g_page.store(page);
            g_pageAt.store(clockSeconds());
        }

        // Each line of text (separated by '\n') as its own secondary line.
        void lines(const Pcsx2GsUi *ui, const std::string &text)
        {
            size_t at = 0;
            while (at < text.size())
            {
                const size_t end = std::min(text.find('\n', at), text.size());
                ui->text_disabled(text.substr(at, end - at).c_str());
                at = end + 1;
            }
        }

        // ---------------------------------------------------------------- drawing (GS thread)
        // The pages use the sidebar widgets of menu table version 5; an older table gets radio buttons and plain
        // headings in a centered panel (drawCentered).

        bool sidebarUi(const Pcsx2GsUi *ui) { return ui->version >= 5u && ui->begin_sidebar; }

        bool seg(const Pcsx2GsUi *ui, const std::string &text, bool selected)
        {
            if (sidebarUi(ui))
                return ui->segment(text.c_str(), selected ? 1 : 0) != 0;
            return ui->radio(text.c_str(), selected ? 1 : 0) != 0;
        }

        void pageTitle(const Pcsx2GsUi *ui, const char *text)
        {
            if (sidebarUi(ui))
                ui->page_title(text);
        }

        void section(const Pcsx2GsUi *ui, const char *text)
        {
            if (sidebarUi(ui))
                ui->section(text);
            else
                ui->separator_text(text);
        }

        void pageDisplay(const Pcsx2GsUi *ui, const State &s)
        {
            pageTitle(ui, tr("Display"));
            section(ui, tr("Display mode"));
            ui->begin_disabled(s.hidden);
            const int lastMode = g_hooks.exclusiveFullscreen ? ModeExclusive : ModeBorderless;
            for (int mode = ModeWindow; mode <= lastMode; ++mode)
            {
                if (mode != ModeWindow)
                    ui->same_line();
                const std::string id = "mode" + std::to_string(mode);
                if (seg(ui, std::string(modeName(mode)) + "##" + id, s.savedMode == mode) && s.savedMode != mode)
                    request([mode](Request &r) { r.mode = mode; });
            }
            ui->end_disabled();
            std::string now = std::string(tr("Now:")) + " " + modeName(s.liveMode);
            if (s.liveMode == ModeWindow)
                now += " " + std::to_string(s.windowW) + " " + kTimes + " " + std::to_string(s.windowH);
            ui->text_disabled(now.c_str());
            if (s.hidden)
                ui->text_disabled(tr("A hidden test window cannot change its display mode."));
            else if (s.savedMode != s.liveMode)
                ui->text_disabled((std::string(tr("At the next start:")) + " " + modeName(s.savedMode)).c_str());

            section(ui, tr("Window size"));
            ui->begin_disabled(s.liveMode != ModeWindow);
            for (size_t i = 0; i < s.sizes.size(); ++i)
            {
                const auto [w, h] = s.sizes[i];
                const bool current = w == s.windowW && h == s.windowH;
                if (i % 3 != 0)
                    ui->same_line();
                const std::string text = std::to_string(w) + " " + kTimes + " " + std::to_string(h) + "##size" + std::to_string(i);
                if (seg(ui, text, current && s.liveMode == ModeWindow) && !current)
                    request([w = w, h = h](Request &r) { r.windowW = w; r.windowH = h; });
            }
            ui->end_disabled();
            if (s.liveMode != ModeWindow)
                ui->text_disabled(tr("Fullscreen uses the monitor's resolution; sizes apply in a window."));

            const int maxScale = std::clamp(g_hooks.maxScale, 0, 8);
            if (maxScale > 0)
            {
                section(ui, tr("Internal resolution"));
                for (int n = 1; n <= maxScale; ++n)
                {
                    if (n != 1)
                        ui->same_line();
                    if (seg(ui, std::to_string(n) + kTimes + "##scale" + std::to_string(n), s.scale == n) && s.scale != n)
                        request([n](Request &r) { r.scale = n; });
                }
                ui->text_disabled((std::string(tr("Now:")) + " " + std::to_string(s.scale) + kTimes).c_str());
                ui->text_disabled(tr("Higher is sharper and needs a faster graphics card. Applies now, for this run only."));
            }
        }

        void pageControllers(const Pcsx2GsUi *ui, const State &s)
        {
            pageTitle(ui, g_hooks.setVolume ? tr("Sound and controllers") : tr("Controllers"));
            if (g_hooks.setVolume)
            {
                section(ui, tr("Volume"));
                if (ui->version >= 6u && ui->slider_int)
                {
                    int volume = s.volume;
                    ui->set_next_width(360.0f);
                    if (ui->slider_int("##volume", &volume, 0, 100) && volume != s.volume)
                        request([volume](Request &r) { r.volume = volume; });
                }
                else
                {
                    for (int v = 0; v <= 100; v += 25)
                    {
                        if (v != 0)
                            ui->same_line();
                        if (seg(ui, std::to_string(v) + "%##volume", s.volume == v) && s.volume != v)
                            request([v](Request &r) { r.volume = v; });
                    }
                }
            }
            if (g_hooks.setRumble)
            {
                section(ui, tr("Rumble"));
                if (seg(ui, label("On", "rumble1"), s.rumble) && !s.rumble)
                    request([](Request &r) { r.rumble = 1; });
                ui->same_line();
                if (seg(ui, label("Off", "rumble0"), !s.rumble) && s.rumble)
                    request([](Request &r) { r.rumble = 0; });
            }

            section(ui, tr("Attached controllers"));
            if (s.pads.empty())
                ui->text_disabled(tr("No controller found (one plugged in is found by itself)."));
            for (size_t i = 0; i < s.pads.size(); ++i)
            {
                const DodGamepadInfo &pad = s.pads[i];
                const int source = pad.slot + 1;
                const char *role = pad.slot < 0 ? nullptr : s.p1Source == source ? "1P" : s.p2Source == source ? "2P" : nullptr;
                const std::string line = std::to_string(i + 1) + ". " + pad.name + " " + kDot + " " + familyName(pad.family) +
                                         " " + kDash + " " + (role ? role : tr("Not used"));
                if (role)
                    ui->text(line.c_str());
                else
                    ui->text_disabled(line.c_str());
            }

            if (g_hooks.setPlayers)
            {
                section(ui, tr("1P uses"));
                if (seg(ui, label("Auto", "p1auto"), s.p1 == DeviceAuto) && s.p1 != DeviceAuto)
                    request([](Request &r) { r.p1 = DeviceAuto; });
                ui->same_line();
                if (seg(ui, label("Controller", "p1pad"), s.p1 == DeviceGamepad) && s.p1 != DeviceGamepad)
                    request([](Request &r) { r.p1 = DeviceGamepad; });
                ui->same_line();
                if (seg(ui, label("Keyboard", "p1keys"), s.p1 == DeviceKeyboard) && s.p1 != DeviceKeyboard)
                    request([](Request &r) { r.p1 = DeviceKeyboard; });
                ui->text_disabled((std::string(tr("Now:")) + " " + sourceName(s.p1Source)).c_str());

                section(ui, tr("2P uses"));
                if (seg(ui, label("Controller", "p2pad"), s.p2 == DeviceGamepad) && s.p2 != DeviceGamepad)
                    request([](Request &r) { r.p2 = DeviceGamepad; });
                ui->same_line();
                if (seg(ui, label("Keyboard", "p2keys"), s.p2 == DeviceKeyboard) && s.p2 != DeviceKeyboard)
                    request([](Request &r) { r.p2 = DeviceKeyboard; });
                ui->same_line();
                if (seg(ui, label("Not used", "p2off"), s.p2 == DeviceOff) && s.p2 != DeviceOff)
                    request([](Request &r) { r.p2 = DeviceOff; });
                ui->text_disabled((std::string(tr("Now:")) + " " +
                                   (s.p2 == DeviceOff ? tr("Not used") : sourceName(s.p2Source))).c_str());
            }

            if (g_hooks.setGlyphMode)
            {
                section(ui, tr("Button art"));
                static const char *const kModes[] = {"Auto", "PlayStation", "Xbox"};
                for (int mode = 0; mode < 3; ++mode)
                {
                    if (mode != 0)
                        ui->same_line();
                    if (seg(ui, label(kModes[mode], kModes[mode]), s.glyphMode == mode) && s.glyphMode != mode)
                        request([mode](Request &r) { r.glyphs = mode; });
                }
                if (s.glyphApplied == 1 || s.glyphApplied == 2)
                    ui->text_disabled((std::string(tr("Now:")) + " " + tr(kModes[s.glyphApplied])).c_str());
            }

            const bool two = std::count_if(s.pads.begin(), s.pads.end(), [](const DodGamepadInfo &p) { return p.slot >= 0; }) >= 2;
            ui->spacing();
            ui->begin_disabled(!two);
            if (seg(ui, label("Swap the first and second controllers", "swap"), false))
                request([](Request &r) { r.swap = true; });
            ui->end_disabled();
            ui->spacing();
            lines(ui, g_hooks.controllersNote);
            ui->text_disabled(tr("Hold Esc for 0.75 s, or 1P's controller START for 1 s, to open this menu."));
        }

        // Performance line, this PC, diagnostics package (ps2_host_report.h).
        void pageReport(const Pcsx2GsUi *ui)
        {
            pageTitle(ui, tr("Diagnostics"));
            section(ui, tr("Performance line"));
            const bool on = ps2_host_report::overlay();
            if (seg(ui, label("Show", "overlay1"), on) && !on)
                request([](Request &r) { r.overlay = 1; });
            ui->same_line();
            if (seg(ui, label("Hide", "overlay0"), !on) && on)
                request([](Request &r) { r.overlay = 0; });
            ui->text_disabled(tr("Frame rate, EE / GS load and render scale at the bottom left, updated every second."));
            const std::string last = ps2_host_report::lastSample();
            if (!last.empty())
                ui->text(last.c_str());

            section(ui, tr("This PC"));
            lines(ui, ps2_host_report::hostSummary());

            section(ui, tr("Diagnostics package"));
            if (seg(ui, label("Export diagnostics package", "export"), false))
                request([](Request &r) { r.exportReport = true; });
            const std::string status = ps2_host_report::exportStatus();
            ui->text_disabled(status.empty() ? tr("Saved to the logs folder: logs, settings, graphics and crash information; no saves.")
                                             : status.c_str());
        }

        void pageExit(const Pcsx2GsUi *ui)
        {
            pageTitle(ui, tr("Exit game"));
            if (sidebarUi(ui))
                ui->text(tr("Exit the game?"));
            else
                ui->heading(tr("Exit the game?"));
            ui->text_disabled(tr("Progress that was not saved will be lost."));
            ui->spacing();
            // Cancel first: the default focus never exits by a stray Enter / A.
            if (seg(ui, label("Cancel", "exitcancel"), false))
                setPage(PageMain);
            ui->same_line();
            if (seg(ui, label("Exit game", "exitconfirm"), true))
                request([](Request &r) { r.exit = true; });
        }

        State copyState()
        {
            std::lock_guard<std::mutex> lock(g_lock);
            return g_state;
        }

        void drawPage(const Pcsx2GsUi *ui, int page, const State &s)
        {
            switch (page)
            {
            case PageDisplay: pageDisplay(ui, s); break;
            case PageControllers: pageControllers(ui, s); break;
            case PageReport: pageReport(ui); break;
            default: pageExit(ui); break;
            }
        }

        const char *controllersTitle()
        {
            return g_hooks.setVolume ? tr("Sound and controllers") : tr("Controllers");
        }

        // Menu tables before version 5 (an older pcsx2gs.dll): one centered panel per page.
        void drawCentered(const Pcsx2GsUi *ui)
        {
            const State s = copyState();
            const int page = std::clamp(g_page.load(), 0, 4);
            static const float kSizes[][2] = {{420.0f, 380.0f}, {640.0f, 560.0f}, {640.0f, 640.0f}, {440.0f, 220.0f},
                                              {620.0f, 440.0f}};
            const char *titles[] = {g_hooks.title.c_str(), tr("Display"), controllersTitle(), tr("Exit game"), tr("Diagnostics")};
            const std::string title = std::string(titles[page]) + "###ps2menu_page" + std::to_string(page);
            int open = 1;
            const bool visible = ui->version >= 3u && ui->begin_panel
                                     ? ui->begin_panel(title.c_str(), &open, kSizes[page][0], kSizes[page][1],
                                                       PCSX2GS_PANEL_CENTER | PCSX2GS_PANEL_FOCUS) != 0
                                     : ui->begin_window(title.c_str(), &open, kSizes[page][0], kSizes[page][1]) != 0;
            if (visible)
            {
                if (page == PageMain)
                {
                    ui->text_disabled(tr("The game keeps running; it gets no input while the menu is open."));
                    if (ui->button(tr("Display"))) setPage(PageDisplay);
                    if (ui->button(controllersTitle())) setPage(PageControllers);
                    if (ui->button(tr("Diagnostics"))) setPage(PageReport);
                    if (ui->button(tr("Exit game"))) setPage(PageExit);
                    ui->separator();
                    if (ui->button(tr("Return to game"))) request([](Request &r) { r.close = true; });
                }
                else
                {
                    drawPage(ui, page, s);
                    ui->separator();
                    if (ui->button(label("Back", "back").c_str()))
                        setPage(PageMain);
                }
            }
            ui->end_window();
            if (!open)
                request([](Request &r) { r.close = true; });
        }

        void drawSidebar(const Pcsx2GsUi *ui)
        {
            const State s = copyState();
            const double now = clockSeconds();
            const double closingAt = g_closingAt.load();
            const bool closing = closingAt >= 0.0;
            const float shown = closing ? 1.0f - easeOut(now - closingAt) : easeOut(now - g_openedAt.load());
            const int page = g_page.load();
            const float pageShown = page == PageMain ? 0.0f : easeOut(now - g_pageAt.load());
            constexpr float kRail = 300.0f, kPage = 560.0f;

            ui->push_theme(g_hooks.theme.empty() ? nullptr : g_hooks.theme.data(), static_cast<int>(g_hooks.theme.size()));
            ui->dim(0.5f * shown);
            const float railX = -kRail * (1.0f - shown);
            if (ui->begin_sidebar("##ps2menu_rail", railX, kRail, PCSX2GS_SIDEBAR_RAIL, 1.0f, page == PageMain && !closing))
            {
                ui->rail_cap(g_hooks.title.c_str(), g_hooks.subtitle.c_str());
                if (ui->rail_item(tr("Display"), "", page == PageDisplay))
                    setPage(PageDisplay);
                if (ui->rail_item(controllersTitle(), "", page == PageControllers))
                    setPage(PageControllers);
                if (ui->rail_item(tr("Diagnostics"), "", page == PageReport))
                    setPage(PageReport);
                if (ui->rail_item(tr("Exit game"), "", page == PageExit))
                    setPage(PageExit);
                ui->rail_bottom(1);
                if (ui->rail_item(tr("Return to game"), "", 0))
                    request([](Request &r) { r.close = true; });
            }
            ui->end_window();
            if (page != PageMain)
            {
                // The page slides out from behind the rail's edge and fades in.
                const float x = railX + kRail - 48.0f * (1.0f - pageShown);
                if (ui->begin_sidebar("##ps2menu_page", x, kPage, PCSX2GS_SIDEBAR_CONTENT, pageShown * shown, !closing))
                    drawPage(ui, page, s);
                ui->end_window();
            }
            ui->pop_theme();
        }

        void draw(const Pcsx2GsUi *ui, void *)
        {
            if (!ui)
                return;
            if (sidebarUi(ui))
                drawSidebar(ui);
            else
                drawCentered(ui);
        }

        // ---------------------------------------------------------------- window thread

        void openMenu(const char *by)
        {
            {
                std::lock_guard<std::mutex> lock(g_lock);
                g_request = Request{};
            }
            g_page.store(PageMain);
            g_openedAt.store(clockSeconds());
            g_closingAt.store(-1.0);
            g_open.store(true);
            dodpcsx2::setMenu(draw, nullptr);
            std::fprintf(stderr, "[menu] open (%s)\n", by);
        }

        // Slides out first; finishClose() hides it once the slide is over (hostTick).
        void closeMenu()
        {
            if (g_closingAt.load() < 0.0)
                g_closingAt.store(clockSeconds());
        }

        void flushSaves()
        {
            if (g_volumeUnsaved)
            {
                save("volume", std::to_string(g_volume));
                g_volumeUnsaved = false;
            }
        }

        // releaseSlot: false when an F2 / F3 panel took the GS menu slot (it must keep its draw callback).
        void finishClose(bool releaseSlot = true)
        {
            g_guard.store(true);
            g_open.store(false);
            g_closingAt.store(-1.0);
            if (releaseSlot)
            {
                dodpcsx2::setMenu(nullptr, nullptr);
                dodpcsx2::menuInput(0u, 0u, 0.0f); // nothing held when it opens again
            }
            flushSaves();
            std::fprintf(stderr, "[menu] closed%s\n", releaseSlot ? "" : " (a host panel took the GS menu)");
        }

        void back()
        {
            if (g_page.load() == PageMain)
                closeMenu();
            else
                setPage(PageMain);
        }

        bool borderless() { return IsWindowState(FLAG_BORDERLESS_WINDOWED_MODE); }

        void refreshState()
        {
            State s;
            s.hidden = IsWindowState(FLAG_WINDOW_HIDDEN);
            s.liveMode = g_liveMode;
            s.savedMode = g_savedMode;
            s.windowW = GetScreenWidth();
            s.windowH = GetScreenHeight();
            s.scale = dodpcsx2::scale();
            const int monitor = GetCurrentMonitor();
            const int mw = GetMonitorWidth(monitor), mh = GetMonitorHeight(monitor);
            static const std::vector<std::pair<int, int>> kSizes = {{640, 480}, {800, 600}, {1024, 768}, {1280, 720},
                                                                    {1280, 960}, {1600, 900}, {1920, 1080}, {1920, 1440},
                                                                    {2560, 1440}, {3840, 2160}};
            for (const auto &size : g_hooks.windowSizes.empty() ? kSizes : g_hooks.windowSizes)
                if (size.first >= 320 && size.second >= 240 && (mw <= 0 || mh <= 0 || (size.first <= mw && size.second <= mh)))
                    s.sizes.push_back(size);
            DodGamepadInfo pads[8];
            const int count = dodGamepadDescribe(pads, 8);
            s.pads.assign(pads, pads + std::clamp(count, 0, 8));
            if (g_hooks.playerSources)
                g_hooks.playerSources(s.p1Source, s.p2Source);
            s.p1 = g_p1;
            s.p2 = g_p2;
            s.volume = g_volume;
            s.rumble = g_rumble;
            s.glyphMode = g_hooks.glyphMode ? g_hooks.glyphMode() : 0;
            s.glyphApplied = g_hooks.glyphApplied ? g_hooks.glyphApplied() : 0;
            std::lock_guard<std::mutex> lock(g_lock);
            g_state = std::move(s);
        }

        // Window <-> borderless at once (raylib; the GS child window follows the client area). Exclusive fullscreen is
        // chosen when the GS opens: it is saved for the next start only, and a game started in it keeps it.
        void setMode(int mode)
        {
            if (mode == ModeExclusive && !g_hooks.exclusiveFullscreen)
                return;
            if (IsWindowState(FLAG_WINDOW_HIDDEN))
            {
                std::fprintf(stderr, "[menu] the display mode cannot change in a hidden run\n");
                return;
            }
            g_savedMode = mode;
            save("fullscreen", mode == ModeWindow ? "0" : "1");
            if (g_hooks.exclusiveFullscreen)
                save("fullscreen_mode", mode == ModeExclusive ? "exclusive" : "borderless");
            if (g_liveMode != ModeExclusive)
            {
                const bool wantBorderless = mode != ModeWindow;
                if (wantBorderless != borderless())
                    ToggleBorderlessWindowed();
                g_liveMode = borderless() ? ModeBorderless : ModeWindow;
            }
            static const char *const kNames[] = {"window", "borderless", "exclusive"};
            std::fprintf(stderr, "[menu] display mode %s (saved), now %s\n", kNames[mode], kNames[g_liveMode]);
        }

        void setWindowSize(int w, int h)
        {
            if (g_liveMode != ModeWindow || borderless() || IsWindowFullscreen() || w < 320 || h < 240)
                return;
            SetWindowSize(w, h);
            const int monitor = GetCurrentMonitor();
            const Vector2 origin = GetMonitorPosition(monitor);
            SetWindowPosition(static_cast<int>(origin.x) + std::max(0, (GetMonitorWidth(monitor) - w) / 2),
                              static_cast<int>(origin.y) + std::max(0, (GetMonitorHeight(monitor) - h) / 2));
            save("window", std::to_string(w) + "x" + std::to_string(h));
            std::fprintf(stderr, "[menu] window %dx%d\n", w, h);
        }

        void exitGame()
        {
            std::fprintf(stderr, "[menu] exit\n");
            std::fflush(nullptr);
            finishClose();
            if (g_hooks.exit)
                g_hooks.exit();
            else
            {
#if defined(_WIN32)
                // Close the window as the user would (WM_CLOSE): the normal shutdown stops the GS thread first.
                PostMessageW(GetWindowHandle(), 0x0010u /* WM_CLOSE */, 0u, 0);
#endif
            }
        }

        void applyRequests()
        {
            Request r;
            {
                std::lock_guard<std::mutex> lock(g_lock);
                r = g_request;
                g_request = Request{};
            }
            if (r.scale > 0 && g_hooks.maxScale > 0)
            {
                const int scale = std::clamp(r.scale, 1, std::clamp(g_hooks.maxScale, 1, 8));
                dodpcsx2::setScale(scale);
                std::fprintf(stderr, "[menu] internal resolution %dx (this run only)\n", scale);
            }
            if (r.mode >= ModeWindow && r.mode <= ModeExclusive)
                setMode(r.mode);
            if (r.windowW > 0 && r.windowH > 0)
                setWindowSize(r.windowW, r.windowH);
            if (r.volume >= 0 && g_hooks.setVolume)
            {
                g_volume = std::clamp(r.volume, 0, 100);
                g_hooks.setVolume(g_volume);
                g_volumeUnsaved = true;
            }
            if (r.rumble >= 0 && g_hooks.setRumble)
            {
                g_rumble = r.rumble != 0;
                g_hooks.setRumble(g_rumble);
                save("rumble", g_rumble ? "1" : "0");
                std::fprintf(stderr, "[menu] rumble %s\n", g_rumble ? "on" : "off");
            }
            if ((r.p1 >= 0 || r.p2 >= 0) && g_hooks.setPlayers)
            {
                if (r.p1 >= DeviceAuto && r.p1 <= DeviceKeyboard)
                    g_p1 = r.p1;
                if (r.p2 >= DeviceGamepad && r.p2 <= DeviceOff)
                    g_p2 = r.p2;
                g_hooks.setPlayers(g_p1, g_p2);
                if (r.p1 >= 0)
                    save("p1_device", deviceKey(g_p1));
                if (r.p2 >= 0)
                    save("p2_device", deviceKey(g_p2));
                std::fprintf(stderr, "[menu] players: 1P %s, 2P %s\n", deviceKey(g_p1), deviceKey(g_p2));
            }
            if (r.glyphs >= 0 && r.glyphs <= 2 && g_hooks.setGlyphMode)
            {
                g_hooks.setGlyphMode(r.glyphs);
                static const char *const kGlyphs[] = {"auto", "ps", "xbox"};
                save("button_glyphs", kGlyphs[r.glyphs]);
                std::fprintf(stderr, "[menu] button art %s\n", kGlyphs[r.glyphs]);
            }
            if (r.swap)
                std::fprintf(stderr, "[menu] swap controllers: %s\n", dodGamepadSwap() ? "done" : "needs two controllers");
            if (r.overlay >= 0)
            {
                ps2_host_report::setOverlay(r.overlay == 1);
                save("perf_overlay", r.overlay == 1 ? "1" : "0");
            }
            if (r.exportReport)
            {
                ps2_host_report::exportDiagnostics(g_hooks.settingsFile);
                std::fprintf(stderr, "[menu] diagnostics package requested\n");
            }
            if (r.close)
                closeMenu();
            if (r.exit)
                exitGame();
        }

        uint32_t menuKeys()
        {
            if (!IsWindowFocused())
                return 0u;
            uint32_t keys = 0u;
            const auto key = [&](int raylibKey, uint32_t bit) { if (IsKeyDown(raylibKey)) keys |= bit; };
            key(KEY_UP, PCSX2GS_KEY_UP);
            key(KEY_DOWN, PCSX2GS_KEY_DOWN);
            key(KEY_LEFT, PCSX2GS_KEY_LEFT);
            key(KEY_RIGHT, PCSX2GS_KEY_RIGHT);
            key(KEY_ENTER, PCSX2GS_KEY_ENTER);
            key(KEY_KP_ENTER, PCSX2GS_KEY_ENTER);
            key(KEY_SPACE, PCSX2GS_KEY_SPACE);
            key(KEY_TAB, PCSX2GS_KEY_TAB);
            key(KEY_LEFT_SHIFT, PCSX2GS_KEY_SHIFT);
            key(KEY_RIGHT_SHIFT, PCSX2GS_KEY_SHIFT);
            return keys; // Escape is the menu's own "back", not ImGui's
        }

        // PS2_HOST_MENU_TEST (see the header): scripted menu use for hidden tests.
        struct TestStep
        {
            double at = 0.0;
            std::string action, value;
            bool done = false;
        };

        std::vector<TestStep> parseTest()
        {
            std::vector<TestStep> steps;
            const char *v = std::getenv("PS2_HOST_MENU_TEST");
            const std::string text = v ? v : "";
            size_t at = 0;
            while (at < text.size())
            {
                const size_t end = std::min(text.find(';', at), text.size());
                const std::string item = text.substr(at, end - at);
                at = end + 1;
                const size_t c1 = item.find(':');
                if (c1 == std::string::npos)
                    continue;
                TestStep step;
                step.at = std::atof(item.substr(0, c1).c_str());
                const size_t c2 = item.find(':', c1 + 1);
                step.action = item.substr(c1 + 1, c2 == std::string::npos ? std::string::npos : c2 - c1 - 1);
                if (c2 != std::string::npos)
                    step.value = item.substr(c2 + 1);
                steps.push_back(step);
            }
            return steps;
        }

        void runTest()
        {
            static std::vector<TestStep> steps = parseTest();
            const double now = GetTime();
            for (TestStep &step : steps)
            {
                if (step.done || now < step.at)
                    continue;
                step.done = true;
                std::fprintf(stderr, "[menu] test t=%.2f %s %s\n", now, step.action.c_str(), step.value.c_str());
                const std::string &a = step.action, &v = step.value;
                const int n = std::atoi(v.c_str());
                if (a == "esc_down")
                    g_testEscDown = true;
                else if (a == "esc_up")
                    g_testEscDown = false;
                else if (a == "start_down")
                    g_testStartDown = true;
                else if (a == "start_up")
                    g_testStartDown = false;
                else if (a == "page")
                    setPage(v == "display" ? PageDisplay : v == "controllers" ? PageControllers : v == "exit" ? PageExit
                            : v == "report" ? PageReport : PageMain);
                else if (a == "scale")
                    request([n](Request &r) { r.scale = n; });
                else if (a == "window")
                {
                    int w = 0, h = 0;
                    if (std::sscanf(v.c_str(), "%dx%d", &w, &h) == 2)
                        request([w, h](Request &r) { r.windowW = w; r.windowH = h; });
                }
                else if (a == "mode")
                    request([m = v == "exclusive" ? 2 : v == "borderless" ? 1 : 0](Request &r) { r.mode = m; });
                else if (a == "volume")
                    request([n](Request &r) { r.volume = std::clamp(n, 0, 100); });
                else if (a == "rumble")
                    request([on = v == "1"](Request &r) { r.rumble = on ? 1 : 0; });
                else if (a == "p1")
                    request([d = v == "gamepad" ? 1 : v == "keyboard" ? 2 : 0](Request &r) { r.p1 = d; });
                else if (a == "p2")
                    request([d = v == "keyboard" ? 2 : v == "off" ? 3 : 1](Request &r) { r.p2 = d; });
                else if (a == "glyphs")
                    request([g = v == "ps" ? 1 : v == "xbox" ? 2 : 0](Request &r) { r.glyphs = g; });
                else if (a == "swap")
                    request([](Request &r) { r.swap = true; });
                else if (a == "overlay")
                    request([on = v == "1"](Request &r) { r.overlay = on ? 1 : 0; });
                else if (a == "export")
                    request([](Request &r) { r.exportReport = true; });
                else if (a == "back")
                    back();
                else if (a == "close")
                    request([](Request &r) { r.close = true; });
                else if (a == "exit")
                    request([](Request &r) { r.exit = true; });
                else
                    std::fprintf(stderr, "[menu] test: unknown action %s\n", a.c_str());
            }
        }

        // The menu draws through the PCSX2 GS only (not with the CPU raster).
        bool usable() { return g_enabled.load(std::memory_order_relaxed) && dodpcsx2::active(); }

        // The F2 cheat panel or the F3 trainer panel holds the GS menu slot.
        bool panelOpen() { return ps2CheatsMenuOpen() || ps2TrainerMenuOpen(); }
    }

    void enable(const Hooks &hooks)
    {
        if (g_enabled.load())
            return;
        g_hooks = hooks;
        g_liveMode = g_savedMode = std::clamp(hooks.displayMode, 0, hooks.exclusiveFullscreen ? 2 : 1);
        g_p1 = std::clamp(hooks.p1, 0, 2);
        g_p2 = std::clamp(hooks.p2, 1, 3);
        g_volume = std::clamp(hooks.volume, 0, 100);
        g_rumble = hooks.rumble;
        g_enabled.store(true);
        refreshState();
        std::fprintf(stderr, "[menu] in-game menu: hold Esc for %.2f s or 1P's controller START for %.2f s\n",
                     kEscHoldSeconds, kStartHoldSeconds);
    }

    bool enabled() { return g_enabled.load(); }
    bool isOpen() { return g_open.load(std::memory_order_relaxed) || g_guard.load(std::memory_order_relaxed); }
    bool isShowing() { return g_open.load(std::memory_order_relaxed); }
    bool escapeOwned() { return usable(); }
    bool startOwned() { return usable(); }

    bool takeEscapeTap()
    {
        const bool tap = g_escTap;
        g_escTap = false;
        return tap;
    }

    bool takeStartTap()
    {
        const bool tap = g_startTap;
        g_startTap = false;
        return tap;
    }

    void setHostPad(uint32_t padBits, bool start)
    {
        g_pad.store(padBits, std::memory_order_relaxed);
        g_padStart.store(start, std::memory_order_relaxed);
    }

    void hostTick()
    {
        if (!usable())
            return;
        runTest();
        const double now = GetTime();
        const bool esc = (IsWindowFocused() && IsKeyDown(KEY_ESCAPE)) || g_testEscDown;
        const bool start = g_padStart.load(std::memory_order_relaxed) || g_testStartDown;
        const uint32_t pad = g_pad.load(std::memory_order_relaxed);
        const bool panel = panelOpen();
        // An F2 / F3 panel opened over the menu took the GS menu slot (their ticks run after this one): the menu gives way.
        if (g_open.load() && panel)
            finishClose(false);
        if (!g_open.load())
        {
            // While an F2 / F3 panel is shown its Escape closes it: that press neither opens the menu nor reaches the game.
            if (esc)
            {
                if (g_escDownAt < 0.0)
                {
                    g_escDownAt = now;
                    g_escConsumed = panel;
                }
                if (!g_escConsumed && !panel && now - g_escDownAt >= kEscHoldSeconds)
                {
                    g_escConsumed = true;
                    openMenu("Esc");
                }
            }
            else
            {
                if (g_escDownAt >= 0.0 && !g_escConsumed)
                    g_escTap = true; // a short press: the game's own Escape button
                g_escDownAt = -1.0;
                g_escConsumed = false;
            }
            if (start)
            {
                if (g_startDownAt < 0.0)
                {
                    g_startDownAt = now;
                    g_startConsumed = panel;
                }
                if (!g_startConsumed && !panel && !g_open.load() && now - g_startDownAt >= kStartHoldSeconds)
                {
                    g_startConsumed = true;
                    openMenu("START");
                }
            }
            else
            {
                if (g_startDownAt >= 0.0 && !g_startConsumed)
                    g_startTap = true; // a short press: the game's START
                g_startDownAt = -1.0;
                g_startConsumed = false;
            }
        }
        else
        {
            // Escape or B / circle goes back one page, START closes the menu; the hold that opened the menu counts only
            // once released.
            if (!esc)
            {
                g_escConsumed = false;
                g_escDownAt = -1.0;
            }
            else if (!g_prevEsc && !g_escConsumed)
            {
                g_escConsumed = true;
                back();
            }
            if (!start)
            {
                g_startConsumed = false;
                g_startDownAt = -1.0;
            }
            else if (!g_prevStart && !g_startConsumed)
            {
                g_startConsumed = true;
                closeMenu();
            }
            if ((pad & PCSX2GS_PAD_BACK) && !(g_prevPad & PCSX2GS_PAD_BACK))
                back();
        }
        // After closing, the game stays released until the keys and buttons used in the menu are let go.
        if (g_guard.load() && !g_open.load() && !esc && !start && pad == 0u && menuKeys() == 0u)
            g_guard.store(false);
        g_prevEsc = esc;
        g_prevStart = start;
        g_prevPad = pad;
        applyRequests();
        // The pages' state (controllers via SDL, window, scale), after this frame's choices: only while they can be seen.
        if (g_open.load())
            refreshState();
        if (g_open.load() && g_closingAt.load() >= 0.0 && clockSeconds() - g_closingAt.load() >= kSlideSeconds)
            finishClose();
        if (g_open.load() && g_closingAt.load() < 0.0)
            dodpcsx2::menuInput(menuKeys(), pad & ~static_cast<uint32_t>(PCSX2GS_PAD_BACK), GetMouseWheelMove());
    }
}
