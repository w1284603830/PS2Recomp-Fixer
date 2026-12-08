// Host/VM functions PCSX2's GS calls, provided by the port instead of the rest of PCSX2 (docs/GS_PCSX2.md, phase 1).
// Most are empty: no OSD, no dumps, no video capture, no texture replacement yet. PCSX2 is GPL-3; so is this file.
#include "pcsx2gs_host.h"

#include "Config.h"
#include "Counters.h"
#include "GS.h"
#include "GS/GS.h"
#include "GS/GSCapture.h"
#include "GS/GSDump.h"
#include "GS/GSPng.h"
#include "GS/Renderers/HW/GSTextureReplacements.h"
#include "GSDumpReplayer.h"
#include "Host.h"
#include "ImGui/FullscreenUI.h"
#include "ImGui/ImGuiManager.h"
#include "Memory.h"
#include "MemoryTypes.h"
#include "MTGS.h"
#include "PerformanceMetrics.h"
#include "R5900.h"
#include "VMManager.h"
#include "common/CrashHandler.h"
#include "common/Image.h"
#include "imgui.h"
#include "imgui_internal.h" // the sidebar items: NavCursorVisible, item flags
#include "imgui_freetype.h"

#include <algorithm>
#include <cfloat>
#include <cmath>
#include <filesystem>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#define WIN32_LEAN_AND_MEAN
#include <Windows.h>

namespace
{
    WindowInfo g_window;
    double g_verticalFrequency = 59.94;

    // On-screen text (set_osd), drawn by ImGuiManager::RenderOSD on the GS thread.
    std::mutex g_osdMutex;
    std::string g_osdTop;
    std::string g_osdBottom;
    uint32_t g_osdTopRgba = 0;
    float g_osdTopAlpha = 1.0f;
    ImFont *g_osdFont = nullptr;
    ImFont *g_boldFont = nullptr; // sidebar headings (menu table version 5); null = the OSD font

    std::string g_textureSerial; // SetTextureFolder: the pack folder's name
    std::string g_gameTitle;

    // In-game menu (set_menu / menu_input): drawn by RenderOSD on the GS thread, input applied in NewFrame.
    std::mutex g_menuMutex;
    Pcsx2GsMenuFn g_menuDraw = nullptr;
    void *g_menuUser = nullptr;
    Pcsx2GsMenuInput g_menuInput{};
    float g_menuWheel = 0.0f;

    int UiBeginWindow(const char *title, int *open, float width, float height)
    {
        // Text and window follow the window's size (sized for ~900 lines; never larger than the screen).
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float scale = std::clamp(display.y / 900.0f, 0.7f, 1.8f);
        ImGui::GetStyle().FontScaleMain = scale;
        width = std::min(width * scale, display.x - 24.0f);
        height = std::min(height * scale, display.y - 24.0f);
        ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_Appearing);
        ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        bool keep = open ? *open != 0 : true;
        const bool visible = ImGui::Begin(title, open ? &keep : nullptr, ImGuiWindowFlags_NoCollapse);
        if (open)
            *open = keep ? 1 : 0;
        return visible ? 1 : 0;
    }
    int g_sidebarPops = 0; // style vars begin_sidebar left pushed for the next end_window
    void UiEndWindow()
    {
        ImGui::End();
        if (g_sidebarPops > 0)
        {
            ImGui::PopStyleVar(g_sidebarPops);
            g_sidebarPops = 0;
        }
    }
    int UiBeginTabBar(const char *id) { return ImGui::BeginTabBar(id) ? 1 : 0; }
    void UiEndTabBar() { ImGui::EndTabBar(); }
    int UiBeginTab(const char *label) { return ImGui::BeginTabItem(label) ? 1 : 0; }
    void UiEndTab() { ImGui::EndTabItem(); }
    void UiText(const char *text) { ImGui::TextUnformatted(text ? text : ""); }
    void UiTextWrapped(const char *text) { ImGui::TextWrapped("%s", text ? text : ""); }
    // Theme of the sidebar menus (push_theme, version 5): a neutral dark set until a port pushes its own colors.
    ImU32 g_theme[PCSX2GS_THEME_COUNT] = {
        IM_COL32(222, 224, 228, 255), IM_COL32(170, 174, 182, 255), IM_COL32(20, 22, 28, 255), IM_COL32(80, 84, 94, 255),
        IM_COL32(70, 120, 210, 255), IM_COL32(40, 70, 140, 255), IM_COL32(28, 30, 36, 255), IM_COL32(12, 13, 16, 255),
        IM_COL32(36, 38, 46, 255), IM_COL32(64, 68, 80, 255), IM_COL32(236, 238, 242, 255), IM_COL32(140, 146, 158, 255),
        IM_COL32(90, 170, 255, 255)};
    int g_themePushed = 0;

    // Inside a theme (the sidebar pages, fixed width) secondary text wraps instead of running past the panel's edge.
    void UiTextDisabled(const char *text)
    {
        if (g_themePushed > 0)
        {
            ImGui::PushStyleColor(ImGuiCol_Text, ImGui::GetStyleColorVec4(ImGuiCol_TextDisabled));
            ImGui::TextWrapped("%s", text ? text : "");
            ImGui::PopStyleColor();
        }
        else
            ImGui::TextDisabled("%s", text ? text : "");
    }
    void UiTextColored(uint32_t rgba, const char *text)
    {
        ImGui::PushStyleColor(ImGuiCol_Text, ImGui::ColorConvertU32ToFloat4(rgba));
        ImGui::TextUnformatted(text ? text : "");
        ImGui::PopStyleColor();
    }
    void UiHeading(const char *text)
    {
        ImGui::PushFont(nullptr, ImGui::GetStyle().FontSizeBase * 1.35f);
        ImGui::TextUnformatted(text ? text : "");
        ImGui::PopFont();
    }
    int UiCheckbox(const char *label, int *value)
    {
        bool checked = value && *value != 0;
        const bool changed = ImGui::Checkbox(label, &checked);
        if (value)
            *value = checked ? 1 : 0;
        return changed ? 1 : 0;
    }
    int UiButton(const char *label) { return ImGui::Button(label) ? 1 : 0; }
    void UiSameLine() { ImGui::SameLine(); }
    void UiSeparator() { ImGui::Separator(); }
    void UiSpacing() { ImGui::Spacing(); }
    int UiBeginChild(const char *id, float width, float height)
    {
        return ImGui::BeginChild(id, ImVec2(width, height), ImGuiChildFlags_Borders) ? 1 : 0;
    }
    void UiEndChild() { ImGui::EndChild(); }
    void UiPushId(int id) { ImGui::PushID(id); }
    void UiPopId() { ImGui::PopID(); }
    int UiCombo(const char *label, int *current, const char *const *items, int count)
    {
        int value = current ? *current : 0;
        const bool changed = ImGui::Combo(label, &value, items, count);
        if (current)
            *current = value;
        return changed ? 1 : 0;
    }
    int UiRadio(const char *label, int active) { return ImGui::RadioButton(label, active != 0) ? 1 : 0; }
    int UiSmallButton(const char *label) { return ImGui::SmallButton(label) ? 1 : 0; }
    void UiSeparatorText(const char *text) { ImGui::SeparatorText(text ? text : ""); }
    void UiIndent() { ImGui::Indent(); }
    void UiUnindent() { ImGui::Unindent(); }
    void UiSetNextWidth(float width)
    {
        if (width > 0.0f)
            ImGui::SetNextItemWidth(width * ImGui::GetStyle().FontScaleMain);
    }
    void UiBeginDisabled(int disabled) { ImGui::BeginDisabled(disabled != 0); }
    void UiEndDisabled() { ImGui::EndDisabled(); }

    // [DoD] A panel docked at the left or right edge (the F2 cheat menu): sized as UiBeginWindow (the window's height
    // decides the scale, whatever the resolution, DPI or fullscreen mode), placed 2 % in from the edge and centered
    // vertically when it appears; the user may still move it.
    int UiBeginPanel(const char *title, int *open, float width, float height, uint32_t flags)
    {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float scale = std::clamp(display.y / 900.0f, 0.7f, 1.8f);
        ImGui::GetStyle().FontScaleMain = scale;
        width = std::min(width * scale, display.x - 24.0f);
        height = std::min(height * scale, display.y - 24.0f);
        const bool left = (flags & PCSX2GS_PANEL_LEFT) != 0;
        const float margin = std::max(12.0f, display.x * 0.02f);
        ImGui::SetNextWindowSize(ImVec2(width, height), ImGuiCond_Appearing);
        if (flags & PCSX2GS_PANEL_CENTER)
            ImGui::SetNextWindowPos(ImVec2(display.x * 0.5f, display.y * 0.5f), ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
        else
            ImGui::SetNextWindowPos(ImVec2(left ? margin : display.x - margin, display.y * 0.5f), ImGuiCond_Appearing,
                                    ImVec2(left ? 0.0f : 1.0f, 0.5f));
        if (flags & PCSX2GS_PANEL_FOCUS)
            ImGui::SetNextWindowFocus();
        bool keep = open ? *open != 0 : true;
        const bool visible = ImGui::Begin(title, open ? &keep : nullptr, ImGuiWindowFlags_NoCollapse);
        if (open)
            *open = keep ? 1 : 0;
        return visible ? 1 : 0;
    }
    void UiTooltip(const char *text)
    {
        if (text && *text && ImGui::IsItemHovered(ImGuiHoveredFlags_DelayShort | ImGuiHoveredFlags_ForTooltip) &&
            ImGui::BeginTooltip())
        {
            ImGui::PushTextWrapPos(ImGui::GetFontSize() * 30.0f);
            ImGui::TextUnformatted(text);
            ImGui::PopTextWrapPos();
            ImGui::EndTooltip();
        }
    }

    // Version 4.
    int UiButtonWide(const char *label, float height)
    {
        const float h = height > 0.0f ? height * ImGui::GetStyle().FontScaleMain : 0.0f;
        return ImGui::Button(label, ImVec2(-FLT_MIN, h)) ? 1 : 0;
    }

    // Version 5: sidebar menus (ps2_host_menu.cpp). Colors come from push_theme (g_theme above); sizes are 900-line
    // units like UiBeginWindow. Taken from the in-game menus of the Ultraman, Dawn of Dreams and Onimusha 3 ports.
    float g_sidebarAlpha = 1.0f;
    bool g_sidebarFirst = false; // the next item is the panel's first: its default focus

    float MenuScale()
    {
        return std::clamp(ImGui::GetIO().DisplaySize.y / 900.0f, 0.7f, 1.8f);
    }

    ImU32 Faded(ImU32 color, float alpha)
    {
        const ImU32 a = static_cast<ImU32>(((color >> IM_COL32_A_SHIFT) & 0xFFu) * std::clamp(alpha, 0.0f, 1.0f));
        return (color & ~IM_COL32_A_MASK) | (a << IM_COL32_A_SHIFT);
    }

    ImU32 Theme(int slot)
    {
        return Faded(g_theme[slot], g_sidebarAlpha);
    }

    ImFont *BoldFont()
    {
        return g_boldFont ? g_boldFont : ImGui::GetFont();
    }

    void UiPushTheme(const uint32_t *colors, int count)
    {
        for (int i = 0; colors && i < std::min(count, static_cast<int>(PCSX2GS_THEME_COUNT)); ++i)
            g_theme[i] = colors[i];
        if (g_themePushed > 0) // a push without its pop: start over instead of growing ImGui's color stack
            ImGui::PopStyleColor(g_themePushed);
        ImGui::PushStyleColor(ImGuiCol_Text, g_theme[PCSX2GS_THEME_INK]);
        ImGui::PushStyleColor(ImGuiCol_TextDisabled, g_theme[PCSX2GS_THEME_INK_DIM]);
        ImGui::PushStyleColor(ImGuiCol_Separator, g_theme[PCSX2GS_THEME_HAIR]);
        ImGui::PushStyleColor(ImGuiCol_ScrollbarBg, IM_COL32(0, 0, 0, 0));
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrab, g_theme[PCSX2GS_THEME_HAIR]);
        ImGui::PushStyleColor(ImGuiCol_ScrollbarGrabHovered, g_theme[PCSX2GS_THEME_INK_DIM]);
        ImGui::PushStyleColor(ImGuiCol_NavCursor, IM_COL32(0, 0, 0, 0)); // rail items and segments draw their own ring
        ImGui::PushStyleColor(ImGuiCol_FrameBg, g_theme[PCSX2GS_THEME_RAISED]);
        ImGui::PushStyleColor(ImGuiCol_FrameBgHovered, g_theme[PCSX2GS_THEME_HAIR]);
        ImGui::PushStyleColor(ImGuiCol_FrameBgActive, g_theme[PCSX2GS_THEME_HAIR]);
        ImGui::PushStyleColor(ImGuiCol_SliderGrab, g_theme[PCSX2GS_THEME_ACCENT]);
        ImGui::PushStyleColor(ImGuiCol_SliderGrabActive, g_theme[PCSX2GS_THEME_FOCUS]);
        g_themePushed = 12;
    }

    void UiPopTheme()
    {
        if (g_themePushed > 0)
            ImGui::PopStyleColor(g_themePushed);
        g_themePushed = 0;
    }

    void UiDim(float alpha)
    {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        ImGui::GetBackgroundDrawList()->AddRectFilled(ImVec2(0, 0), display,
                                                      IM_COL32(0, 0, 0, static_cast<int>(255 * std::clamp(alpha, 0.0f, 1.0f))));
    }

    int UiBeginSidebar(const char *id, float x, float width, uint32_t style, float alpha, int focus)
    {
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float scale = MenuScale();
        ImGui::GetStyle().FontScaleMain = scale;
        const float w = std::min(width * scale, display.x);
        ImGui::SetNextWindowPos(ImVec2(x * scale, 0.0f), ImGuiCond_Always);
        ImGui::SetNextWindowSize(ImVec2(w, display.y), ImGuiCond_Always);
        if (focus)
            ImGui::SetNextWindowFocus();
        g_sidebarAlpha = std::clamp(alpha, 0.0f, 1.0f);
        g_sidebarFirst = true;
        ImGui::PushStyleVar(ImGuiStyleVar_WindowPadding, ImVec2(26.0f * scale, 22.0f * scale));
        ImGui::PushStyleVar(ImGuiStyleVar_WindowBorderSize, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_WindowRounding, 0.0f);
        ImGui::PushStyleVar(ImGuiStyleVar_Alpha, g_sidebarAlpha);
        ImGui::PushStyleVar(ImGuiStyleVar_ItemSpacing, ImVec2(10.0f * scale, 10.0f * scale));
        const ImGuiWindowFlags flags = ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoResize | ImGuiWindowFlags_NoMove |
                                       ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoSavedSettings |
                                       ImGuiWindowFlags_NoBackground;
        const bool visible = ImGui::Begin(id, nullptr, flags);
        ImGui::PopStyleVar(3); // padding, border and rounding are taken at Begin; alpha and spacing stay for the items
        g_sidebarPops = 2;     // UiEndWindow pops them
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 a = ImGui::GetWindowPos();
        const ImVec2 b(a.x + ImGui::GetWindowSize().x, a.y + ImGui::GetWindowSize().y);
        if (style == PCSX2GS_SIDEBAR_RAIL)
        {
            dl->AddRectFilledMultiColor(a, b, Theme(PCSX2GS_THEME_RAIL_TOP), Theme(PCSX2GS_THEME_RAIL_TOP),
                                        Theme(PCSX2GS_THEME_RAIL_BOTTOM), Theme(PCSX2GS_THEME_RAIL_BOTTOM));
            dl->AddRectFilled(ImVec2(b.x - 5.0f * scale, a.y), b, Theme(PCSX2GS_THEME_ACCENT));
        }
        else
        {
            dl->AddRectFilledMultiColor(a, b, Theme(PCSX2GS_THEME_GROUND_TOP), Theme(PCSX2GS_THEME_GROUND_TOP),
                                        Theme(PCSX2GS_THEME_GROUND_BOTTOM), Theme(PCSX2GS_THEME_GROUND_BOTTOM));
            dl->AddRectFilled(ImVec2(b.x - 1.0f * scale, a.y), b, Theme(PCSX2GS_THEME_HAIR));
        }
        return visible ? 1 : 0;
    }

    void UiRailCap(const char *title, const char *subtitle)
    {
        const float scale = MenuScale();
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 a = ImGui::GetWindowPos();
        const float w = ImGui::GetWindowSize().x - 5.0f * scale;
        const float h = 118.0f * scale;
        dl->AddRectFilledMultiColor(a, ImVec2(a.x + w, a.y + h), Theme(PCSX2GS_THEME_GROUND_TOP), Theme(PCSX2GS_THEME_GROUND_TOP),
                                    Theme(PCSX2GS_THEME_GROUND_BOTTOM), Theme(PCSX2GS_THEME_GROUND_BOTTOM));
        dl->AddRectFilled(ImVec2(a.x, a.y + h - 4.0f * scale), ImVec2(a.x + w + 5.0f * scale, a.y + h), Theme(PCSX2GS_THEME_ACCENT));
        const float pad = 26.0f * scale;
        // Text wider than the cap gets smaller (down to 60 %) instead of running past the rail's edge.
        const auto fitted = [&](ImFont *font, float size, const char *text) {
            const float width = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text).x;
            const float room = w - 2.0f * pad;
            return width > room && width > 0.0f ? std::max(size * 0.6f, size * room / width) : size;
        };
        const char *t = title ? title : "";
        dl->AddText(BoldFont(), fitted(BoldFont(), 26.0f * scale, t), ImVec2(a.x + pad, a.y + 30.0f * scale), Theme(PCSX2GS_THEME_INK), t);
        if (subtitle && *subtitle)
            dl->AddText(ImGui::GetFont(), fitted(ImGui::GetFont(), 12.0f * scale, subtitle), ImVec2(a.x + pad, a.y + 66.0f * scale),
                        Theme(PCSX2GS_THEME_INK_DIM), subtitle);
        ImGui::SetCursorScreenPos(ImVec2(a.x + pad, a.y + h + 22.0f * scale));
    }

    // A button-sized invisible item that takes keyboard / controller navigation; the caller paints it.
    // focused: the panel's current item; ring: it is shown for keyboard / controller navigation (not the mouse).
    bool NavItem(const char *id, ImVec2 size, bool &hovered, bool &focused, bool &ring)
    {
        const bool clicked = ImGui::InvisibleButton(id, size, ImGuiButtonFlags_EnableNav);
        if (g_sidebarFirst)
        {
            ImGui::SetItemDefaultFocus(); // a panel that appears with the focus starts on its first item
            g_sidebarFirst = false;
        }
        hovered = ImGui::IsItemHovered();
        focused = ImGui::IsItemFocused();
        ring = focused && ImGui::GetCurrentContext()->NavCursorVisible;
        return clicked;
    }

    int UiRailItem(const char *label, const char *sublabel, int selected)
    {
        const float scale = MenuScale();
        const ImVec2 start = ImGui::GetCursorScreenPos();
        const float right = ImGui::GetWindowPos().x + ImGui::GetWindowSize().x - 5.0f * scale;
        const ImVec2 size(right - start.x, 56.0f * scale);
        bool hovered = false, focused = false, ring = false;
        const bool clicked = NavItem(label, size, hovered, focused, ring);
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 a(start.x - 12.0f * scale, start.y), b(right, start.y + size.y);
        const bool band = selected || focused;
        if (band)
            dl->AddRectFilled(a, b, Theme(PCSX2GS_THEME_ACCENT), size.y * 0.5f, ImDrawFlags_RoundCornersLeft);
        else if (hovered)
            dl->AddRectFilled(a, b, Faded(Theme(PCSX2GS_THEME_RAIL_INK), 0.10f), size.y * 0.5f, ImDrawFlags_RoundCornersLeft);
        if (ring && !selected)
            dl->AddRect(ImVec2(a.x + 1, a.y + 1), ImVec2(b.x - 1, b.y - 1), Theme(PCSX2GS_THEME_FOCUS), size.y * 0.5f,
                        2.0f * scale, ImDrawFlags_RoundCornersLeft);
        const ImU32 ink = band ? Theme(PCSX2GS_THEME_INK) : Theme(PCSX2GS_THEME_RAIL_INK);
        const ImU32 soft = band ? Faded(Theme(PCSX2GS_THEME_INK), 0.8f) : Theme(PCSX2GS_THEME_RAIL_INK_SOFT);
        const char *end = ImGui::FindRenderedTextEnd(label);
        dl->AddText(BoldFont(), 18.0f * scale, ImVec2(start.x + 10.0f * scale, start.y + 8.0f * scale), ink, label, end);
        if (sublabel && *sublabel)
            dl->AddText(ImGui::GetFont(), 11.0f * scale, ImVec2(start.x + 10.0f * scale, start.y + 33.0f * scale), soft, sublabel);
        return clicked ? 1 : 0;
    }

    void UiRailBottom(int count)
    {
        const float scale = MenuScale();
        const float bottom = ImGui::GetWindowPos().y + ImGui::GetWindowSize().y - 26.0f * scale;
        const float y = bottom - count * (56.0f * scale + ImGui::GetStyle().ItemSpacing.y);
        if (y > ImGui::GetCursorScreenPos().y)
            ImGui::SetCursorScreenPos(ImVec2(ImGui::GetCursorScreenPos().x, y));
    }

    void BoldText(const char *text, float size, ImU32 color)
    {
        ImGui::PushFont(BoldFont(), size);
        ImGui::PushStyleColor(ImGuiCol_Text, color);
        ImGui::TextUnformatted(text ? text : "");
        ImGui::PopStyleColor();
        ImGui::PopFont();
    }

    void UiPageTitle(const char *text)
    {
        ImGui::Dummy(ImVec2(0.0f, 18.0f * MenuScale()));
        BoldText(text, 30.0f, Theme(PCSX2GS_THEME_INK));
        ImGui::Dummy(ImVec2(0.0f, 6.0f * MenuScale()));
    }

    void UiSection(const char *text)
    {
        ImGui::Dummy(ImVec2(0.0f, 8.0f * MenuScale()));
        BoldText(text, 17.0f, Theme(PCSX2GS_THEME_INK));
    }

    int UiSegment(const char *label, int selected)
    {
        const float scale = MenuScale();
        const char *end = ImGui::FindRenderedTextEnd(label);
        const float fontSize = 15.0f * scale;
        const ImVec2 text = ImGui::GetFont()->CalcTextSizeA(fontSize, FLT_MAX, 0.0f, label, end);
        const ImVec2 size(std::max(76.0f * scale, text.x + 36.0f * scale), 40.0f * scale);
        const ImVec2 a = ImGui::GetCursorScreenPos();
        bool hovered = false, focused = false, ring = false;
        const bool clicked = NavItem(label, size, hovered, focused, ring);
        const bool disabled = (ImGui::GetItemFlags() & ImGuiItemFlags_Disabled) != 0;
        const float fade = disabled ? 0.45f : 1.0f;
        ImDrawList *dl = ImGui::GetWindowDrawList();
        const ImVec2 b(a.x + size.x, a.y + size.y);
        if (selected)
            dl->AddRectFilledMultiColor(a, b, Faded(Theme(PCSX2GS_THEME_ACCENT), fade), Faded(Theme(PCSX2GS_THEME_ACCENT), fade),
                                        Faded(Theme(PCSX2GS_THEME_ACCENT_DEEP), fade), Faded(Theme(PCSX2GS_THEME_ACCENT_DEEP), fade));
        else
        {
            dl->AddRectFilled(a, b, Faded(hovered ? Theme(PCSX2GS_THEME_HAIR) : Theme(PCSX2GS_THEME_RAISED), fade), 3.0f * scale);
            dl->AddRect(a, b, Faded(Theme(PCSX2GS_THEME_HAIR), fade), 3.0f * scale, 1.0f * scale);
        }
        if (ring)
            dl->AddRect(ImVec2(a.x - 3.0f * scale, a.y - 3.0f * scale), ImVec2(b.x + 3.0f * scale, b.y + 3.0f * scale),
                        Theme(PCSX2GS_THEME_FOCUS), 4.0f * scale, 2.0f * scale);
        dl->AddText(ImGui::GetFont(), fontSize, ImVec2(a.x + (size.x - text.x) * 0.5f, a.y + (size.y - text.y) * 0.5f),
                    Faded(Theme(PCSX2GS_THEME_INK), fade), label, end);
        return clicked && !disabled ? 1 : 0;
    }

    // Version 6: sliders without text entry. Inside a theme the focus ring is the theme's (the theme hides ImGui's).
    template <typename T, typename Draw>
    int Slider(T *value, T minimum, T maximum, Draw draw)
    {
        if (!value || !(minimum <= maximum))
            return 0;
        const bool themed = g_themePushed > 0;
        if (themed)
            ImGui::PushStyleColor(ImGuiCol_NavCursor, g_theme[PCSX2GS_THEME_FOCUS]);
        const bool changed = draw();
        if (themed)
            ImGui::PopStyleColor();
        *value = std::clamp(*value, minimum, maximum);
        return changed ? 1 : 0;
    }

    int UiSliderInt(const char *label, int *value, int minimum, int maximum)
    {
        return Slider(value, minimum, maximum, [&] {
            return ImGui::SliderInt(label, value, minimum, maximum, "%d", ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput);
        });
    }

    int UiSliderFloat(const char *label, float *value, float minimum, float maximum)
    {
        return Slider(value, minimum, maximum, [&] {
            return ImGui::SliderFloat(label, value, minimum, maximum, "%.2f",
                                      ImGuiSliderFlags_AlwaysClamp | ImGuiSliderFlags_NoInput);
        });
    }

    // Version 7: HUD text at normalized image coordinates, kept 6 px inside the image.
    float HudTextSize()
    {
        return MenuScale() * 20.0f;
    }

    void UiOverlayText(float x, float y, uint32_t rgba, const char *text)
    {
        if (!text || !*text || !std::isfinite(x) || !std::isfinite(y))
            return;
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float size = HudTextSize();
        ImFont *font = ImGui::GetFont();
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        const ImVec2 p(std::clamp(x * display.x, 6.0f, std::max(6.0f, display.x - extent.x - 6.0f)),
                       std::clamp(y * display.y, 6.0f, std::max(6.0f, display.y - extent.y - 6.0f)));
        ImDrawList *draw = ImGui::GetForegroundDrawList();
        draw->AddRectFilled(ImVec2(p.x - 5.0f, p.y - 3.0f), ImVec2(p.x + extent.x + 5.0f, p.y + extent.y + 3.0f),
                            IM_COL32(12, 16, 20, 200), 3.0f);
        draw->AddText(font, size, p, rgba, text);
    }

    void UiOverlayMark(float x, float y, float scale, uint32_t rgba, const char *text)
    {
        if (!text || !*text || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(scale))
            return;
        const ImVec2 display = ImGui::GetIO().DisplaySize;
        const float size = HudTextSize() * std::clamp(scale, 1.0f, 6.0f);
        const float edge = std::max(1.0f, size / 24.0f);
        ImFont *font = ImGui::GetFont();
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text);
        const ImVec2 p(std::clamp(x * display.x - extent.x * 0.5f, 6.0f, std::max(6.0f, display.x - extent.x - 6.0f)),
                       std::clamp(y * display.y - extent.y, 6.0f, std::max(6.0f, display.y - extent.y - 6.0f)));
        ImDrawList *draw = ImGui::GetForegroundDrawList();
        for (int i = -1; i <= 1; ++i)
            for (int j = -1; j <= 1; ++j)
                if (i != 0 || j != 0)
                    draw->AddText(font, size, ImVec2(p.x + i * edge, p.y + j * edge), IM_COL32(12, 16, 20, 230), text);
        draw->AddText(font, size, p, rgba, text);
    }

    const Pcsx2GsUi g_ui = {7u, UiBeginWindow, UiEndWindow, UiBeginTabBar, UiEndTabBar, UiBeginTab, UiEndTab, UiText,
                            UiTextWrapped, UiTextDisabled, UiTextColored, UiHeading, UiCheckbox, UiButton, UiSameLine,
                            UiSeparator, UiSpacing, UiBeginChild, UiEndChild, UiPushId, UiPopId, UiCombo, UiRadio,
                            UiSmallButton, UiSeparatorText, UiIndent, UiUnindent, UiSetNextWidth, UiBeginDisabled,
                            UiEndDisabled, UiBeginPanel, UiTooltip, UiButtonWide, UiPushTheme, UiPopTheme, UiDim,
                            UiBeginSidebar, UiRailCap, UiRailItem, UiRailBottom, UiPageTitle, UiSection, UiSegment,
                            UiSliderInt, UiSliderFloat, UiOverlayText, UiOverlayMark};

    // The menu's look: ImGui's dark style with the launcher's red.
    void ApplyMenuStyle()
    {
        ImGui::StyleColorsDark();
        ImGuiStyle &style = ImGui::GetStyle();
        style.WindowRounding = 4.0f;
        style.FrameRounding = 3.0f;
        style.TabRounding = 3.0f;
        style.WindowPadding = ImVec2(16.0f, 14.0f);
        style.ItemSpacing = ImVec2(10.0f, 8.0f);
        ImVec4 *colors = style.Colors;
        const ImVec4 red(0.79f, 0.12f, 0.09f, 1.0f), redHot(0.89f, 0.20f, 0.16f, 1.0f), redDark(0.45f, 0.07f, 0.05f, 1.0f);
        colors[ImGuiCol_WindowBg] = ImVec4(0.07f, 0.07f, 0.08f, 0.94f);
        colors[ImGuiCol_TitleBg] = colors[ImGuiCol_TitleBgCollapsed] = ImVec4(0.12f, 0.06f, 0.05f, 1.0f);
        colors[ImGuiCol_TitleBgActive] = redDark;
        colors[ImGuiCol_Tab] = ImVec4(0.18f, 0.10f, 0.09f, 1.0f);
        colors[ImGuiCol_TabHovered] = redHot;
        colors[ImGuiCol_TabSelected] = red;
        colors[ImGuiCol_Button] = ImVec4(0.30f, 0.31f, 0.33f, 1.0f);
        colors[ImGuiCol_ButtonHovered] = redHot;
        colors[ImGuiCol_ButtonActive] = red;
        colors[ImGuiCol_CheckMark] = redHot;
        colors[ImGuiCol_FrameBg] = ImVec4(0.14f, 0.14f, 0.16f, 1.0f);
        colors[ImGuiCol_FrameBgHovered] = ImVec4(0.24f, 0.12f, 0.11f, 1.0f);
        colors[ImGuiCol_Header] = ImVec4(0.30f, 0.09f, 0.07f, 1.0f);
        colors[ImGuiCol_HeaderHovered] = redHot;
        colors[ImGuiCol_NavCursor] = ImVec4(0.91f, 0.75f, 0.16f, 1.0f);
    }

    // The latest menu input as ImGui events (ImGui drops the ones that repeat the current state).
    void ApplyMenuInput()
    {
        Pcsx2GsMenuInput input;
        float wheel;
        bool active;
        {
            std::lock_guard<std::mutex> lock(g_menuMutex);
            input = g_menuInput;
            wheel = g_menuWheel;
            g_menuWheel = 0.0f;
            active = g_menuDraw != nullptr;
        }
        ImGuiIO &io = ImGui::GetIO();
        if (!active)
            input = Pcsx2GsMenuInput{-FLT_MAX, -FLT_MAX};
        io.AddMousePosEvent(input.mouse_x, input.mouse_y);
        for (int button = 0; button < 3; ++button)
            io.AddMouseButtonEvent(button, (input.mouse_buttons >> button) & 1u);
        if (wheel != 0.0f)
            io.AddMouseWheelEvent(0.0f, wheel);
        const auto key = [&](ImGuiKey imguiKey, uint32_t bits, uint32_t bit) { io.AddKeyEvent(imguiKey, (bits & bit) != 0u); };
        key(ImGuiKey_UpArrow, input.keys, PCSX2GS_KEY_UP);
        key(ImGuiKey_DownArrow, input.keys, PCSX2GS_KEY_DOWN);
        key(ImGuiKey_LeftArrow, input.keys, PCSX2GS_KEY_LEFT);
        key(ImGuiKey_RightArrow, input.keys, PCSX2GS_KEY_RIGHT);
        key(ImGuiKey_Enter, input.keys, PCSX2GS_KEY_ENTER);
        key(ImGuiKey_Space, input.keys, PCSX2GS_KEY_SPACE);
        key(ImGuiKey_Escape, input.keys, PCSX2GS_KEY_ESCAPE);
        key(ImGuiKey_Tab, input.keys, PCSX2GS_KEY_TAB);
        key(ImGuiMod_Shift, input.keys, PCSX2GS_KEY_SHIFT);
        key(ImGuiMod_Ctrl, input.keys, PCSX2GS_KEY_CTRL);
        key(ImGuiKey_GamepadDpadUp, input.pad, PCSX2GS_PAD_UP);
        key(ImGuiKey_GamepadDpadDown, input.pad, PCSX2GS_PAD_DOWN);
        key(ImGuiKey_GamepadDpadLeft, input.pad, PCSX2GS_PAD_LEFT);
        key(ImGuiKey_GamepadDpadRight, input.pad, PCSX2GS_PAD_RIGHT);
        key(ImGuiKey_GamepadFaceDown, input.pad, PCSX2GS_PAD_ACCEPT);
        key(ImGuiKey_GamepadFaceRight, input.pad, PCSX2GS_PAD_BACK);
        key(ImGuiKey_GamepadL1, input.pad, PCSX2GS_PAD_L1);
        key(ImGuiKey_GamepadR1, input.pad, PCSX2GS_PAD_R1);
    }
}

void pcsx2gs::SetMenu(Pcsx2GsMenuFn draw, void *user)
{
    std::lock_guard<std::mutex> lock(g_menuMutex);
    g_menuDraw = draw;
    g_menuUser = user;
}

void pcsx2gs::MenuInput(const Pcsx2GsMenuInput *input)
{
    if (!input)
        return;
    std::lock_guard<std::mutex> lock(g_menuMutex);
    g_menuWheel += input->wheel;
    g_menuInput = *input;
}

void pcsx2gs::SetOsd(const char *top, uint32_t topRgba, float topAlpha, const char *bottom)
{
    std::lock_guard<std::mutex> lock(g_osdMutex);
    g_osdTop = top ? top : "";
    g_osdBottom = bottom ? bottom : "";
    g_osdTopRgba = topRgba;
    g_osdTopAlpha = std::clamp(topAlpha, 0.0f, 1.0f);
}

void pcsx2gs::SetRenderWindow(const WindowInfo &window)
{
    g_window = window;
}

void pcsx2gs::SetFolders(const std::string &resources, const std::string &cache)
{
    EmuFolders::Resources = resources;
    EmuFolders::Cache = cache;
}

void pcsx2gs::SetTextureFolder(const std::string &folder)
{
    std::filesystem::path path(folder);
    while (!path.empty() && !path.has_filename())
    {
        const auto parent = path.parent_path();
        if (parent == path) { path.clear(); break; } // a filesystem root has no pack basename
        path = parent;
    }
    if (path.filename() == "replacements")
        path = path.parent_path();
    EmuFolders::Textures = path.parent_path().string();
    g_textureSerial = path.filename().string();
}

void pcsx2gs::SetVerticalFrequency(double hz)
{
    g_verticalFrequency = hz;
}

void pcsx2gs::SetGameTitle(const std::string &title)
{
    g_gameTitle = title;
}

// --- configuration and emulator state the GS reads ---
Pcsx2Config EmuConfig;
bool FMVstarted = false;
alignas(16) cpuRegistersPack _cpuRegistersPack;
alignas(__pagealignsize) u8 eeHw[Ps2MemSize::Hardware];

namespace EmuFolders
{
    std::string Cache;
    std::string Logs;
    std::string Resources;
    std::string Snapshots;
    std::string Textures;
    std::string Videos;
}

Pcsx2Config::Pcsx2Config()
{
    bitset = 0;
}

Pcsx2Config::PadOptions::PadOptions()
{
    bitset = 0;
}

double GetVerticalFrequency()
{
    return g_verticalFrequency;
}

const char *ReportVideoMode()
{
    return "NTSC";
}

const char *ReportInterlaceMode()
{
    return "Progressive";
}

// The software renderer's JIT code lives in PCSX2's code reservation; here only that part (64 MB) exists.
u8 *SysMemory::GetCodePtr(size_t offset)
{
    static u8 *base = static_cast<u8 *>(
        VirtualAlloc(nullptr, HostMemoryMap::SWrecSize, MEM_RESERVE | MEM_COMMIT, PAGE_EXECUTE_READWRITE));
    if (!base || offset < HostMemoryMap::SWrecOffset || offset > HostMemoryMap::SWrecOffset + HostMemoryMap::SWrecSize)
        return nullptr;
    return base + (offset - HostMemoryMap::SWrecOffset);
}

// --- Host ---
std::string_view Host::TranslateToStringView(const std::string_view context, const std::string_view msg)
{
    return msg;
}

std::string Host::TranslateToString(const std::string_view context, const std::string_view msg)
{
    return std::string(msg);
}

void Host::AddKeyedOSDMessage(std::string key, std::string message, float duration)
{
    std::fprintf(stderr, "[pcsx2-gs] %s\n", message.c_str());
}

void Host::AddIconOSDMessage(std::string key, const char *icon, const std::string_view message, float duration)
{
    std::fprintf(stderr, "[pcsx2-gs] %.*s\n", static_cast<int>(message.size()), message.data());
}

void Host::ReportErrorAsync(const std::string_view title, const std::string_view message)
{
    std::fprintf(stderr, "[pcsx2-gs] %.*s: %.*s\n", static_cast<int>(title.size()), title.data(), static_cast<int>(message.size()),
                 message.data());
}

void Host::RunOnCPUThread(std::function<void()> function, bool block)
{
    function();
}

bool Host::GetBaseBoolSettingValue(const char *section, const char *key, bool default_value)
{
    return default_value;
}

// [DoD] exclusive_fullscreen=1 (Bridge.cpp): DXGI exclusive fullscreen in the desktop's own mode of the monitor the
// window is on, so the display's resolution and refresh rate never change.
bool g_dodExclusiveFullscreen = false;

namespace
{
    std::string DesktopFullscreenMode()
    {
        MONITORINFOEXW info{};
        info.cbSize = sizeof(info);
        DEVMODEW mode{};
        mode.dmSize = sizeof(mode);
        const HMONITOR monitor = MonitorFromWindow(static_cast<HWND>(g_window.window_handle), MONITOR_DEFAULTTOPRIMARY);
        if (!GetMonitorInfoW(monitor, &info) || !EnumDisplaySettingsW(info.szDevice, ENUM_CURRENT_SETTINGS, &mode))
            return {};
        char text[64];
        std::snprintf(text, sizeof(text), "%lu x %lu @ %lu hz", mode.dmPelsWidth, mode.dmPelsHeight, mode.dmDisplayFrequency);
        std::fprintf(stderr, "[fullscreen] exclusive in the desktop mode %s\n", text);
        return text;
    }
}

std::string Host::GetStringSettingValue(const char *section, const char *key, const char *default_value)
{
    if (g_dodExclusiveFullscreen && std::strcmp(section, "EmuCore/GS") == 0 && std::strcmp(key, "FullscreenMode") == 0)
        return DesktopFullscreenMode();
    return default_value ? default_value : "";
}

std::optional<WindowInfo> Host::AcquireRenderWindow(bool recreate_window)
{
    return g_window;
}

void Host::BeginPresentFrame()
{
}

void Host::ReleaseRenderWindow()
{
}

bool Host::IsFullscreen()
{
    return g_dodExclusiveFullscreen;
}

void Host::SetFullscreen(bool enabled)
{
}

// --- VM / GS thread ---
bool VMManager::HasValidVM()
{
    return true;
}

// The texture replacement folder is <EmuFolders::Textures>/<serial>/replacements; with SetTextureFolder the serial is
// the name of the folder given (a pack folder named anything, e.g. kept beside PCSX2's own).
std::string VMManager::GetDiscSerial()
{
    return g_textureSerial; // pack namespace; no fabricated disc identity
}

std::string VMManager::GetTitle(bool prefer_en)
{
    return g_gameTitle.empty() ? std::string("PS2Recomp port") : g_gameTitle;
}

u32 VMManager::GetDiscCRC()
{
    return 0u;
}

const std::vector<u32> &VMManager::Internal::GetSoftwareRendererProcessorList()
{
    static const std::vector<u32> none;
    return none;
}

void MTGS::WaitGS(bool syncRegs, bool weakWait, bool isMTVU)
{
}

void MTGS::RunOnGSThread(AsyncCallType func)
{
    func();
}

void MTGS::ApplySettings()
{
}

void MTGS::ToggleSoftwareRendering()
{
}

bool GSDumpReplayer::IsReplayingDump()
{
    return false;
}

bool GSDumpReplayer::IsRunner()
{
    return false;
}

void GSDumpReplayer::RenderUI()
{
}

void GSDumpReplayer::UpdateGSStats()
{
}

void CrashHandler::WriteDumpForCaller()
{
}

// --- performance metrics ---
void PerformanceMetrics::Update(bool gs_register_write, bool fb_blit, bool is_skipping_present)
{
}

void PerformanceMetrics::OnGPUPresent(float gpu_time, u64 vs_invocations, u64 ps_invocations)
{
}

void PerformanceMetrics::SetGSSWThreadCount(u32 count)
{
}

void PerformanceMetrics::SetGSSWThread(u32 index, Threading::ThreadHandle thread)
{
}

PerformanceMetrics::InternalFPSMethod PerformanceMetrics::GetInternalFPSMethod()
{
    return InternalFPSMethod::None;
}

void PerformanceMetrics::StartSavingMetrics(u32 seconds)
{
}

bool PerformanceMetrics::IsSavingMetrics()
{
    return false;
}

void PerformanceMetrics::DumpSavedMetrics()
{
}

// --- ImGui: the devices draw ImGui's lists at every present, so a context and a frame must exist. No OSD yet: the
// lists stay empty (ImGuiManager.cpp of PCSX2 also loads its fonts, styles and the OSD, left out here).
bool ImGuiManager::Initialize()
{
    if (!ImGui::GetCurrentContext())
    {
        ImGui::CreateContext();
        ImGuiIO &io = ImGui::GetIO();
        io.IniFilename = nullptr;
        io.BackendFlags |= ImGuiBackendFlags_RendererHasVtxOffset | ImGuiBackendFlags_RendererHasTextures |
                           ImGuiBackendFlags_HasGamepad;
        io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard | ImGuiConfigFlags_NavEnableGamepad;
        ApplyMenuStyle();
        io.DisplayFramebufferScale = ImVec2(1, 1);
        // The OSD font: PCSX2's Roboto when resources/fonts has it, else ImGui's built-in one.
        const std::string roboto = EmuFolders::Resources + "/fonts/Roboto-Regular.ttf";
        g_osdFont = GetFileAttributesA(roboto.c_str()) != INVALID_FILE_ATTRIBUTES ? io.Fonts->AddFontFromFileTTF(roboto.c_str(), 20.0f) : nullptr;
        if (!g_osdFont)
            g_osdFont = io.Fonts->AddFontDefault();
        // [DoD] Chinese / Japanese text (the F2 cheat menu): the first CJK font Windows has, merged into the one above
        // (glyphs are loaded when first drawn). Without any, those characters show as boxes.
        wchar_t windows[MAX_PATH] = {};
        if (GetWindowsDirectoryW(windows, MAX_PATH))
        {
            static const wchar_t *const kCjkFonts[] = {L"msyh.ttc", L"msjh.ttc", L"simhei.ttf", L"simsun.ttc", L"meiryo.ttc", L"msgothic.ttc"};
            for (const wchar_t *name : kCjkFonts)
            {
                const std::filesystem::path path = std::filesystem::path(windows) / L"Fonts" / name;
                std::error_code ec;
                if (!std::filesystem::exists(path, ec))
                    continue;
                ImFontConfig config;
                config.MergeMode = true;
                const std::u8string utf8 = path.u8string();
                if (io.Fonts->AddFontFromFileTTF(reinterpret_cast<const char *>(utf8.c_str()), 20.0f, &config))
                    break;
            }
            // Bold headings of the sidebar menus: the system's bold YaHei / JhengHei (Latin and CJK), else SimHei; none
            // of them = the OSD font above.
            static const wchar_t *const kBoldFonts[] = {L"msyhbd.ttc", L"msjhbd.ttc", L"simhei.ttf"};
            for (const wchar_t *name : kBoldFonts)
            {
                const std::filesystem::path path = std::filesystem::path(windows) / L"Fonts" / name;
                std::error_code ec;
                if (!std::filesystem::exists(path, ec))
                    continue;
                const std::u8string utf8 = path.u8string();
                if ((g_boldFont = io.Fonts->AddFontFromFileTTF(reinterpret_cast<const char *>(utf8.c_str()), 20.0f)))
                    break;
            }
        }
    }
    WindowResized();
    NewFrame();
    return true;
}

void ImGuiManager::Shutdown(bool clear_state)
{
    if (ImGui::GetCurrentContext())
        ImGui::DestroyContext();
}

void ImGuiManager::WindowResized()
{
    if (ImGui::GetCurrentContext())
        ImGui::GetIO().DisplaySize = ImVec2(static_cast<float>(std::max(1u, g_window.surface_width)),
                                            static_cast<float>(std::max(1u, g_window.surface_height)));
}

void ImGuiManager::RequestScaleUpdate()
{
}

void ImGuiManager::ReloadFonts()
{
}

void ImGuiManager::NewFrame()
{
    ImGui::GetIO().DeltaTime = 1.0f / 60.0f;
    ApplyMenuInput();
    ImGui::NewFrame();
}

void ImGuiManager::SkipFrame()
{
    ImGui::EndFrame();
    NewFrame();
}

// The port's overlays (the host loop draws them with raylib under its own GS): a message box at the top left
// (save-state messages, notes) and the F3 FPS line at the bottom left, sized like the raylib ones.
void ImGuiManager::RenderOSD()
{
    Pcsx2GsMenuFn menu;
    void *menuUser;
    {
        std::lock_guard<std::mutex> lock(g_menuMutex);
        menu = g_menuDraw;
        menuUser = g_menuUser;
    }
    if (menu)
        menu(&g_ui, menuUser);

    std::string top, bottom;
    uint32_t topRgba;
    float topAlpha;
    {
        std::lock_guard<std::mutex> lock(g_osdMutex);
        top = g_osdTop;
        bottom = g_osdBottom;
        topRgba = g_osdTopRgba;
        topAlpha = g_osdTopAlpha;
    }
    if ((top.empty() || topAlpha <= 0.0f) && bottom.empty())
        return;
    ImDrawList *list = ImGui::GetForegroundDrawList();
    ImFont *font = g_osdFont ? g_osdFont : ImGui::GetFont();
    const float height = ImGui::GetIO().DisplaySize.y;
    const float size = std::max(16.0f, std::floor(height / 36.0f));
    const auto box = [&](const std::string &text, float x, float y, ImU32 background, ImU32 foreground)
    {
        const ImVec2 extent = font->CalcTextSizeA(size, FLT_MAX, 0.0f, text.c_str());
        list->AddRectFilled(ImVec2(x - 8.0f, y - 6.0f), ImVec2(x + extent.x + 8.0f, y + extent.y + 6.0f), background);
        list->AddText(font, size, ImVec2(x, y), foreground, text.c_str());
    };
    if (!top.empty() && topAlpha > 0.0f)
    {
        const auto channel = [&](int shift) { return static_cast<int>((topRgba >> shift) & 0xFFu); };
        const int alpha = static_cast<int>(channel(24) * topAlpha);
        box(top, 24.0f, 20.0f, IM_COL32(channel(0), channel(8), channel(16), alpha),
            IM_COL32(255, 255, 255, static_cast<int>(255 * topAlpha)));
    }
    if (!bottom.empty())
        box(bottom, 16.0f, height - size - 20.0f, IM_COL32(0, 0, 0, 153), IM_COL32(255, 255, 255, 255));
}

void FullscreenUI::Render()
{
}

const ImFontLoader *ImGuiFreeType::GetFontLoader()
{
    return nullptr;
}

// --- GS dumps, video capture, PNG snapshots (left out) ---
std::unique_ptr<GSDumpBase> GSDumpBase::CreateUncompressedDump(const std::string &fn, const std::string &serial, u32 crc, u32 screenshot_width,
                                                               u32 screenshot_height, const u32 *screenshot_pixels, const freezeData &fd,
                                                               const GSPrivRegSet *regs)
{
    return nullptr;
}

std::unique_ptr<GSDumpBase> GSDumpBase::CreateXzDump(const std::string &fn, const std::string &serial, u32 crc, u32 screenshot_width,
                                                     u32 screenshot_height, const u32 *screenshot_pixels, const freezeData &fd,
                                                     const GSPrivRegSet *regs)
{
    return nullptr;
}

std::unique_ptr<GSDumpBase> GSDumpBase::CreateZstDump(const std::string &fn, const std::string &serial, u32 crc, u32 screenshot_width,
                                                      u32 screenshot_height, const u32 *screenshot_pixels, const freezeData &fd,
                                                      const GSPrivRegSet *regs)
{
    return nullptr;
}

void GSDumpBase::ReadFIFO(u32 size)
{
}

void GSDumpBase::Transfer(int index, const u8 *mem, size_t size)
{
}

bool GSDumpBase::VSync(int field, bool last, const GSPrivRegSet *regs)
{
    return false;
}

bool GSCapture::BeginCapture(float fps, GSVector2i recommendedResolution, float aspect, std::string filename)
{
    return false;
}

bool GSCapture::DeliverVideoFrame(GSTexture *stex)
{
    return false;
}

void GSCapture::EndCapture()
{
}

bool GSCapture::IsCapturing()
{
    return false;
}

bool GSCapture::IsCapturingVideo()
{
    return false;
}

GSVector2i GSCapture::GetSize()
{
    return GSVector2i(0, 0);
}

std::string GSCapture::GetNextCaptureFileName()
{
    return {};
}

void GSCapture::Flush()
{
}

// [DoD] PCSX2's draw dumps (Bridge.cpp dump_dir) save through here: a 32-bit BMP (BGRA, the alpha kept in the
// fourth byte) beside the requested name, whatever its extension; R8I one channel as grey. g_dodDumpPng (the F8
// capture, Bridge.cpp): a PNG instead (WIC), opaque unless the format keeps the alpha, about a quarter of the size.
bool g_dodDumpPng = false;

bool GSPng::Save(GSPng::Format fmt, const std::string &file, const u8 *image, int w, int h, int pitch, int compression, bool rb_swapped)
{
    if (!image || w <= 0 || h <= 0 || pitch <= 0 ||
        static_cast<size_t>(pitch) < static_cast<size_t>(w) * (fmt == R8I_PNG ? 1u : 4u))
        return false;
    std::string name = file;
    const size_t dot = name.find_last_of('.');
    if (dot != std::string::npos && name.find_first_of("/\\", dot) == std::string::npos)
        name.resize(dot);
    if (g_dodDumpPng)
    {
        std::vector<u8> rgba(static_cast<size_t>(w) * 4u * static_cast<size_t>(h));
        for (int y = 0; y < h; ++y)
        {
            const u8 *src = image + static_cast<size_t>(y) * static_cast<size_t>(pitch);
            u8 *d = &rgba[static_cast<size_t>(y) * static_cast<size_t>(w) * 4u];
            for (int x = 0; x < w; ++x, d += 4)
            {
                if (fmt == R8I_PNG)
                {
                    d[0] = d[1] = d[2] = src[x];
                    d[3] = 255;
                    continue;
                }
                const u8 *s = src + static_cast<size_t>(x) * 4u;
                d[0] = rb_swapped ? s[2] : s[0];
                d[1] = s[1];
                d[2] = rb_swapped ? s[0] : s[2];
                d[3] = fmt == RGBA_PNG ? s[3] : 255;
            }
        }
        const bool rgbSaved = GSTextureReplacements::SavePNGImage(name + ".png", static_cast<u32>(w), static_cast<u32>(h),
            rgba.data(), static_cast<u32>(w) * 4u);
        if (fmt != RGB_A_PNG) return rgbSaved;
        for (int y = 0; y < h; ++y) for (int x = 0; x < w; ++x)
        {
            const u8 alpha = image[static_cast<size_t>(y) * pitch + static_cast<size_t>(x) * 4u + 3u];
            u8* dst = &rgba[(static_cast<size_t>(y) * w + x) * 4u];
            dst[0] = dst[1] = dst[2] = alpha; dst[3] = 255;
        }
        const bool alphaSaved = GSTextureReplacements::SavePNGImage(name + "_alpha.png", static_cast<u32>(w),
            static_cast<u32>(h), rgba.data(), static_cast<u32>(w) * 4u);
        return rgbSaved && alphaSaved;
    }
    name += ".bmp";
    FILE *f = std::fopen(name.c_str(), "wb");
    if (!f)
        return false;
    const u32 rowBytes = static_cast<u32>(w) * 4u;
    const u32 dataBytes = rowBytes * static_cast<u32>(h);
    u8 header[54] = {'B', 'M'};
    const auto put32 = [&](int at, u32 v) { std::memcpy(header + at, &v, 4); };
    put32(2, 54u + dataBytes);
    put32(10, 54u);
    put32(14, 40u);
    put32(18, static_cast<u32>(w));
    put32(22, static_cast<u32>(-h)); // top-down
    header[26] = 1;
    header[28] = 32;
    put32(34, dataBytes);
    std::fwrite(header, 1, sizeof(header), f);
    std::vector<u8> row(rowBytes);
    for (int y = 0; y < h; ++y)
    {
        const u8 *src = image + static_cast<size_t>(y) * static_cast<size_t>(pitch);
        for (int x = 0; x < w; ++x)
        {
            u8 *d = &row[static_cast<size_t>(x) * 4u];
            if (fmt == R8I_PNG)
            {
                d[0] = d[1] = d[2] = src[x];
                d[3] = 255;
                continue;
            }
            const u8 *s = src + static_cast<size_t>(x) * 4u;
            d[0] = rb_swapped ? s[0] : s[2];
            d[1] = s[1];
            d[2] = rb_swapped ? s[2] : s[0];
            d[3] = s[3];
        }
        std::fwrite(row.data(), 1, rowBytes, f);
    }
    std::fclose(f);
    return true;
}

RGBA8Image::RGBA8Image() = default;

RGBA8Image::RGBA8Image(RGBA8Image &&move)
    : Image(move)
{
}

bool RGBA8Image::SaveToFile(const char *filename, u8 quality) const
{
    return false;
}

// [DoD] GSTextureReplacements' loader threads run below normal priority: three of them decoding HD textures must not
// take CPU time from the game's EE / GS / IOP threads.
void pcsx2gsDodLowerThreadPriority()
{
    SetThreadPriority(GetCurrentThread(), THREAD_PRIORITY_BELOW_NORMAL);
}
