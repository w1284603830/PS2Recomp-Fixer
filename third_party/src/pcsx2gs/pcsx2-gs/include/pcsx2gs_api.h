// C interface of pcsx2gs.dll: PCSX2's GS (hardware renderer) as the port's GS back end (docs/GS_PCSX2.md, phase 2).
// urban.exe loads the DLL at run time (LoadLibrary + pcsx2gs_get_api), so it starts without it and its own ImGui
// never meets the copy inside the DLL. Every call except pcsx2gs_get_api must come from one thread (the GS thread).
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PCSX2GS_API_VERSION 4u

typedef struct Pcsx2GsOpenParams
{
    void *hwnd;             // window to render into (a child of the game window)
    uint32_t width;         // its client size
    uint32_t height;
    float scale;            // internal resolution multiplier (1 = native)
    const char *resources;  // folder holding PCSX2's "shaders/" (UTF-8)
    const char *cache;      // shader cache folder (UTF-8)
    uint32_t vsync;         // 0 = present without waiting, 1 = wait for the monitor (FIFO), 2 = mailbox
    uint32_t stretch;       // 1 = fill the window, 0 = keep the 4:3 aspect (black bars)
    // Image options, "key=value" separated by ';' (unknown keys are ignored; missing ones keep PCSX2's defaults):
    //   fxaa=0/1, texture_filtering=0 nearest / 1 forced bilinear / 2 as the PS2 / 3 forced except sprites,
    //   trilinear=-1 auto / 0 off / 1 as the PS2 / 2 forced, anisotropy=0/2/4/8/16,
    //   cas=0 off / 1 sharpen / 2 sharpen and resize, cas_sharpness=0..100,
    //   shadeboost=0/1, brightness/contrast/saturation/gamma=0..100 (50 = unchanged),
    //   tv_shader=0 none / 1 scanlines / 2 diagonal / 3 triangular / 4 wave / 5 Lottes CRT / 6 4xRGSS / 7 NxAGSS,
    //   present_filter=0 off / 1 smooth / 2 sharp, dithering=0 off / 1 scaled / 2 unscaled / 3 force 32 bit,
    //   blending=0..5 (minimum ... maximum),
    //   texture_dir=<folder holding replacements/> (HD textures, PCSX2's names and formats: PNG, DDS),
    //   texture_precache=0/1 (load all of them at start instead of as the game uses them)
    //   game_id=<id>, game_revision=<revision>, particle_edges_profile=<reviewed id|off>
    //   Particle edges default off; all three identities must match. HPO alone never selects a profile.
    const char *options;
} Pcsx2GsOpenParams;

// Privileged registers at a vsync, in the order of the PS2 map (0x12000000 + 0x10 * i): PMODE, SMODE1, SMODE2, SRFSH,
// SYNCH1, SYNCH2, SYNCV, DISPFB1, DISPLAY1, DISPFB2, DISPLAY2, EXTBUF, EXTDATA, EXTWRITE, BGCOLOR; then CSR, IMR,
// BUSDIR, SIGLBLID (0x12001000, 1010, 1040, 1080).
typedef struct Pcsx2GsPrivRegs
{
    uint64_t regset1[15];
    uint64_t csr;
    uint64_t imr;
    uint64_t busdir;
    uint64_t siglblid;
} Pcsx2GsPrivRegs;

// In-game menu: a small immediate-mode UI on top of the image, drawn with the DLL's own ImGui. The draw callback set
// with set_menu runs on the GS thread at every present and builds the menu with these calls (UTF-8 strings; the bool
// results say "clicked" / "changed" / "open"). Mods will draw their panels with the same table. Fields are only ever
// appended: check version before calling one that a newer table added (the F2 cheat menu needs 3, the host menu
// ps2_host_menu.cpp draws its sidebar with 5 and falls back to centered panels below that).
typedef struct Pcsx2GsUi
{
    uint32_t version;
    int (*begin_window)(const char *title, int *open, float width, float height); // centered the first time
    void (*end_window)(void);
    int (*begin_tab_bar)(const char *id);
    void (*end_tab_bar)(void);
    int (*begin_tab)(const char *label);
    void (*end_tab)(void);
    void (*text)(const char *text);
    void (*text_wrapped)(const char *text);
    void (*text_disabled)(const char *text);
    void (*text_colored)(uint32_t rgba, const char *text); // R in the low byte
    void (*heading)(const char *text);                     // larger text for titles
    int (*checkbox)(const char *label, int *value);
    int (*button)(const char *label);
    void (*same_line)(void);
    void (*separator)(void);
    void (*spacing)(void);
    int (*begin_child)(const char *id, float width, float height); // scrolling area (0 = fill)
    void (*end_child)(void);
    void (*push_id)(int id);
    void (*pop_id)(void);
    // version 2
    int (*combo)(const char *label, int *current, const char *const *items, int count); // "##id" hides the label
    int (*radio)(const char *label, int active);
    int (*small_button)(const char *label);
    void (*separator_text)(const char *text);
    void (*indent)(void);
    void (*unindent)(void);
    void (*set_next_width)(float width); // width of the next item (0 = default)
    void (*begin_disabled)(int disabled);
    void (*end_disabled)(void);
    // version 3
    // A panel at the left (flags PCSX2GS_PANEL_LEFT) or right edge, vertically centered; sized like begin_window
    // (scaled with the image height, never larger than the image); PCSX2GS_PANEL_FOCUS gives it the keyboard /
    // controller focus when it appears, so it can be used without the mouse. end_window closes it.
    int (*begin_panel)(const char *title, int *open, float width, float height, uint32_t flags);
    // Hover help for the item just drawn (wrapped, ~30 characters per line).
    void (*tooltip)(const char *text);
    // version 4
    // A button as wide as the window; height in the same 900-line units as begin_window (0 = the usual height).
    int (*button_wide)(const char *label, float height);
    // version 5: sidebar menus in the port's own look. Sizes are 900-line units (scaled with the image height).
    // Colors for the following calls (PCSX2GS_THEME_* order, R in the low byte) until pop_theme; colors = NULL keeps
    // the current set (the DLL's neutral dark one until a port pushes its own).
    void (*push_theme)(const uint32_t *colors, int count);
    void (*pop_theme)(void);
    // Darkens the image behind the menu (0..1); once per frame, before the panels.
    void (*dim)(float alpha);
    // A full-height panel from x (negative while it slides in) and width wide: no title bar, fixed. style
    // PCSX2GS_SIDEBAR_RAIL draws the rail gradient with the accent line on its right edge, _CONTENT the ground
    // gradient with a hairline edge; alpha fades it; focus gives it the keyboard / controller focus. end_window closes.
    int (*begin_sidebar)(const char *id, float x, float width, uint32_t style, float alpha, int focus);
    // The rail's cap: a title and a small sub-title on the ground color, the accent line under it.
    void (*rail_cap)(const char *title, const char *subtitle);
    // A rail entry (a label over a small sub-label); the selected or focused one gets the accent band from the edge.
    int (*rail_item)(const char *label, const char *sublabel, int selected);
    // Moves the following rail items to the bottom of the rail, leaving room for count of them.
    void (*rail_bottom)(int count);
    // A page title and a section heading (bold).
    void (*page_title)(const char *text);
    void (*section)(const char *text);
    // A segment button: raised with a hairline frame, the accent fill when selected, the focus ring when focused.
    int (*segment)(const char *label, int selected);
    // version 6: bounded sliders without text entry (the value is clamped to minimum..maximum; 0 = unchanged).
    int (*slider_int)(const char *label, int *value, int minimum, int maximum);
    int (*slider_float)(const char *label, float *value, float minimum, float maximum);
    // version 7: HUD text that takes no input, drawn over everything at normalized image coordinates (0..1) and kept
    // inside the image. overlay_text: a line on a dark box, x,y its top left. overlay_mark: outlined text, scale times
    // the HUD text size (1..6), x,y the bottom centre of the mark.
    void (*overlay_text)(float x, float y, uint32_t rgba, const char *text);
    void (*overlay_mark)(float x, float y, float scale, uint32_t rgba, const char *text);
} Pcsx2GsUi;

enum
{
    PCSX2GS_PANEL_LEFT = 1u << 0,
    PCSX2GS_PANEL_FOCUS = 1u << 1,
    PCSX2GS_PANEL_CENTER = 1u << 2, // version 4: centered instead of at an edge (a modal-style menu)
};

// begin_sidebar styles and push_theme color slots (version 5).
enum
{
    PCSX2GS_SIDEBAR_RAIL = 0u,
    PCSX2GS_SIDEBAR_CONTENT = 1u,
};
enum
{
    PCSX2GS_THEME_RAIL_TOP, PCSX2GS_THEME_RAIL_BOTTOM,     // rail gradient
    PCSX2GS_THEME_RAIL_INK, PCSX2GS_THEME_RAIL_INK_SOFT,   // text on the rail, its sub-labels
    PCSX2GS_THEME_ACCENT, PCSX2GS_THEME_ACCENT_DEEP,       // selection band / fill (top, bottom), the rail's edge line
    PCSX2GS_THEME_GROUND_TOP, PCSX2GS_THEME_GROUND_BOTTOM, // content gradient, the rail's cap
    PCSX2GS_THEME_RAISED, PCSX2GS_THEME_HAIR,              // segment and slider ground, hairlines and frames
    PCSX2GS_THEME_INK, PCSX2GS_THEME_INK_DIM,              // text, secondary text
    PCSX2GS_THEME_FOCUS,                                   // keyboard / controller focus ring
    PCSX2GS_THEME_COUNT
};

typedef void (*Pcsx2GsMenuFn)(const Pcsx2GsUi *ui, void *user);

// Input for the menu, sent by the game window while it is open (any thread; the latest one is used at the next
// frame). Mouse in client pixels; keys and buttons are "held" bits.
typedef struct Pcsx2GsMenuInput
{
    float mouse_x;
    float mouse_y;
    uint32_t mouse_buttons; // bit 0 left, 1 right, 2 middle
    float wheel;            // notches since the last input (positive = up)
    uint32_t keys;          // PCSX2GS_KEY_* bits held
    uint32_t pad;           // PCSX2GS_PAD_* bits held (any controller)
} Pcsx2GsMenuInput;

enum
{
    PCSX2GS_KEY_UP = 1u << 0, PCSX2GS_KEY_DOWN = 1u << 1, PCSX2GS_KEY_LEFT = 1u << 2, PCSX2GS_KEY_RIGHT = 1u << 3,
    PCSX2GS_KEY_ENTER = 1u << 4, PCSX2GS_KEY_SPACE = 1u << 5, PCSX2GS_KEY_ESCAPE = 1u << 6, PCSX2GS_KEY_TAB = 1u << 7,
    PCSX2GS_KEY_SHIFT = 1u << 8, PCSX2GS_KEY_CTRL = 1u << 9,
    PCSX2GS_PAD_UP = 1u << 0, PCSX2GS_PAD_DOWN = 1u << 1, PCSX2GS_PAD_LEFT = 1u << 2, PCSX2GS_PAD_RIGHT = 1u << 3,
    PCSX2GS_PAD_ACCEPT = 1u << 4, PCSX2GS_PAD_BACK = 1u << 5, PCSX2GS_PAD_L1 = 1u << 6, PCSX2GS_PAD_R1 = 1u << 7,
};

typedef struct Pcsx2GsApi
{
    uint32_t version;
    // Creates the device and the renderer (DX11). Returns 0 on failure.
    int (*open)(const Pcsx2GsOpenParams *params);
    void (*close)(void);
    // GIF data in stream order (all paths merged), whole qwords; a tag may continue in the next call.
    void (*gif)(const uint8_t *data, uint32_t qwc);
    // End of a field: copies the registers into the GS's register block, composes the output and presents.
    void (*vsync)(const Pcsx2GsPrivRegs *regs);
    // GS reset (CSR.RESET).
    void (*reset)(void);
    // Local -> host transfer started by TRXDIR = 1 (already sent through gif): reads the next qwc qwords.
    void (*read_fifo)(uint8_t *dst, uint32_t qwc);
    // The window's client size changed.
    void (*resize)(uint32_t width, uint32_t height);
    // Internal resolution multiplier.
    void (*set_scale)(float scale);
    // Replaces the GS local memory (4 MB, the GS's own layout) and drops what the renderer derived from it (a save
    // state was loaded). The GS registers are reset too; games send them again with their next draws.
    void (*load_vram)(const uint8_t *data, uint32_t size);
    // Copies the GS local memory (4 MB) into dst, after writing back what only the GPU has (render targets): for a
    // save state. Returns the bytes copied.
    uint32_t (*save_vram)(uint8_t *dst, uint32_t size);
    // Reads a local -> host transfer's area as it is now (draws flushed, render targets written back), without the
    // GS's own transfer state: for reads the port serves from a cache. Returns the bytes written to dst.
    uint32_t (*read_local)(uint8_t *dst, uint32_t size, uint64_t bitbltbuf, uint64_t trxpos, uint64_t trxreg);
    // On-screen text drawn over the image at each present (UTF-8; NULL or "" = none): top = a message box at the top
    // left (top_rgba = its background color, R in the low byte; top_alpha fades it), bottom = a line at the bottom left
    // (the FPS counter). Unlike the other calls, any thread may call it.
    void (*set_osd)(const char *top, uint32_t top_rgba, float top_alpha, const char *bottom);
    // Debug: writes the image the GS shows now (internal resolution, before window scaling) as a 24-bit .bmp, or
    // an opaque PNG when path ends in .png (a DLL with pcsx2gs_dod_capture).
    int (*snapshot)(const char *path);
    // In-game menu: draw = NULL hides it. Any thread.
    void (*set_menu)(Pcsx2GsMenuFn draw, void *user);
    void (*menu_input)(const Pcsx2GsMenuInput *input);
} Pcsx2GsApi;

typedef const Pcsx2GsApi *(*Pcsx2GsGetApiFn)(uint32_t version);

// [DoD] Separate export (diagnostics, the F8 capture; the table above stays the same): into dir, the draw table
// (dod_draws.tsv + dod_draws_summary.txt), each frame's output and, without PCSX2GS_DOD_CAPTURE_LIGHT, PCSX2's
// per-draw info of the next `frames` frames (1-8), started at the next vsync; images as PNG. Any thread.
#define PCSX2GS_DOD_CAPTURE_LIGHT 1u
// A/B: first half baseline, last half forced off (4..8 draw frames; host requests 8).
// A disabled/unqualified profile stays off in both. Inspect nonempty frames and applied draws.
// Adjacent frames can differ in animation/RT contents; this is not frozen-state replay.
#define PCSX2GS_DOD_CAPTURE_AB 2u
typedef void (*Pcsx2GsDodCaptureFn)(const char *dir, uint32_t frames, uint32_t flags);

#ifdef __cplusplus
}
#endif
