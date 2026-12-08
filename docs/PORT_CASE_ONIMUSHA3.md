# Port case: Onimusha 3 (reference)

[繁體中文](PORT_CASE_ONIMUSHA3.zh-TW.md)

The Onimusha 3 port was built on an earlier version of this base. In December 2026 its tree was compared with the base,
file by file. The generic parts were taken into the base ([IMPROVEMENTS.md](../IMPROVEMENTS.md) sections 36 and 37).
This page lists what stayed in the port: fixes that match one game's draws, addresses or data. None of it is in the
base. It is kept here as worked examples for ports that show the same symptoms.

Conventions: addresses are the game's (EE RAM and guest PCs); texture sizes are in texels; "native" is 1x internal
resolution; HPO is PCSX2's half-pixel offset setting.

## 1. Graphics (PCSX2 GS, Direct3D 11)

Most of these sit behind one switch that the port's runner sets (`Oni3Plugins::graphicsCorrections`, off in the DLL
by default); the room 919 fix is part of the widescreen code. They change only the draws they match; everything else
keeps upstream PCSX2's behaviour.

| Symptom | Cause | The port's fix | For other ports |
|---|---|---|---|
| Dark slanted outlines around smoke and mist at higher internal resolutions (the Honnoji gatekeeper's smoke, Nobunaga's red mist) | Rotated effect billboards are independent four-vertex strips, not GS sprites. Their UV rectangle names one tile of a larger repeating atlas (UV 0,0..128,64 in a 256x512 atlas). Upscaled, bilinear samples at the edge read the next tile | An adaptation of PCSX2 PR 14187 (an edge clamp per primitive). Each quad and its tile are checked, then the existing region-clamp sampler runs once for the whole batch, clamped at the last interior texel (Nobunaga's 192..256 tile has a separator row at 255 inside the drawn extent). Only 4-bit 64 / 128-texel effect tiles in 256x512 and 256x1024 atlases. No draw splitting, no UV change. The clamp is a separate shader variant; `tfx_standard.fx` keeps the unchanged source, so ordinary draws keep their compiled-shader cache | This base's opt-in place for this class of fix is a particle-edge profile ([PARTICLE_EDGE_PROFILES.md](PARTICLE_EDGE_PROFILES.md)). The tile sizes and atlas shapes are this game's |
| Thin lines at the edge of the Maku portal map's glow | The glow's 1..64 UV rectangle repeats at the border of its 64x64 texture, and fractional samples at higher resolutions reach that border | That full-texture glow (drawn at HUD depth) is admitted to the same clamp. Text and menu atlases and render targets are not | As above |
| Regular black seams across the menu background and its red borders | The tiled UI maps 33 texels over 32 native pixels (65 over 64, and so on). Native nearest sampling never reaches the last, transparent texel; the extra subpixels at higher resolutions do | The first and last native texels are kept with PCSX2's nearest-sprite rounding, on the local-texture path, HD replacements included. Bilinear particles, render-target copies and shuffles are left alone | The ratio (n + 1 texels over n pixels) is the thing to look for in another game's UI |
| The HP / spirit bar steps where the body meets its extensions; the same on Jacques's HUD | The extensions and end caps come from another part of the atlas whose rows do not line up with the body's, and rounding per sprite moves them further. Jacques's HUD body is three pieces with other texel-per-line ratios | In that one draw, matched by its complete layout: no rounding; each extension takes its lines from a plain column of the body; the caps are moved onto the same lines; the lower cap is split in two (one more sprite) | Game data |
| A line along the top and left edges of every upscaled field (solid on the fog-coloured fields of rooms 0x072 and 0x703); a lit top row while fading into a cutscene | The full-screen post passes (glow from a down-sampled copy, the previous field blended back, a colour look-up drawn as 224 one-line triangle pairs) and integer opaque fills (the cutscene bars) take native HPO's half-pixel shift, which leaves (scale - 1) / 2 internal pixels uncovered at the top and left | These draws get `NativeWTexOffset`'s alignment instead: geometry on internal pixel centres with the matching texture offset. The test: every vertex on a whole native pixel, and together the draws cover the picture. Translucent fills qualify only when they cover the whole picture; menu panels stay as they were | May hold for other games with HPO Native; checked on this game only |
| A shadow stretched across the ground | The game projects a 128x128 alpha mask well beyond its UV rectangle, and the edge texel is clear on purpose. PCSX2 PR 13521's scale-dependent minimum moves the clamp into the silhouette (PCSX2 issue 14578) | The normal inclusive texel-centre clamp for this subtractive, depth-tested shadow pass only | Follow PCSX2 issue 14578 upstream |
| Room 919 at 16:9: the presentation switches every 2 fields while Ranmaru's animated scanlines play | The widescreen code takes an untextured full-frame sprite at depth 0 for a clear that starts a new 2D scene. That scanline batch sometimes has a full-frame bounding box, but it is a translucent effect over the scene | The clear test also requires blending off, so a blended overlay keeps the scene underneath | Applies to any widescreen code that detects scene starts this way |
| Stale pixels at the corners of HUD counters and at translucent effect edges at 4x | With HPO Native the geometry moves by half a native pixel, not half an internal pixel. The old margin of one pixel around a feedback copy misses its last column and row, which then sample old contents of a pooled render target | The margin becomes max(1, ceil(scale x 0.5)) with HPO Native | Possibly generic; not taken until seen in another game |
| A wrong texel at the start of a later slice of a clamped 2:1 downsample | A slice starting at x = 32 reads from 63.5, not 64 | For clamped sprite textures the half-texel footprint is kept until the scissor adjustment | As above |
| A field cropped or scaled wrongly on screen | A field can fill only the upper part of a full-height backing texture | `CopyDisplayRect`: the display copy takes an explicit crop and UV scale, independent of the streamed quads of the game's draws | Bound to the atlas shader variant in this port; it would have to be split out first |

## 2. Presentation and input

- **CG present latch.** During the PC CG movies the port keeps the original start-of-VBlank presentation and audio
  cadence. In gameplay the game flips `DISPFB` in its VBlank callback, so the port presents after that flip, at VBlank
  end. A per-field latch makes sure a CG boundary that falls between start and end cannot present the same field twice.
  The base's generic part is `FieldPresentation` (`ps2_presentation_policy.h`): presenting at VBlank start or end, and
  the hand-off to a movie. The latch is this port's wiring around its own movie path.
- **Late pad reader.** `oni3ReadLateHostPad` reads the host pad with its own acknowledgement, so a SIO2 handshake does
  not use up a short press that the game's own reader, called later from a hook, still has to see. The base's pad reader
  already keeps configuration queries from acknowledging input; a second reader is needed only when a port reads the
  pad from a native hook.

## 3. A native body for a hot guest function (0x283260)

FUN_00283260 runs every frame over 48 records of 64 bytes at `a0 + 0x1F20`, with bit masks at `a0 + 0x2CC8` and
`a0 + 0x2CCC`: for each record it counts down the byte at +0x25 (unless 0 or 0xFF), then either flags the record (+0x0F
= 1) or clears it (+0x0F, the word at +0x04 and bytes +0x00..+0x03). It makes no calls and returns 1.

- At boot the port points the dispatch slots of the entry and of every resume PC at a wrapper that runs a native body
  and falls back to the generated function when the body declines (not plain RAM, unaligned, unexpected registers on a
  resume). The body leaves exactly the state the generated function leaves at every exit and asks the scheduler at the
  same guest PCs on the same iteration, so a stop can be resumed by either.
- Switches: `ONI3_NATIVE=0` turns every takeover off; `ONI3_SLOTS48_REFERENCE=1` runs the generated code for this
  function; `ONI3_SLOTS48_COMPARE=1` runs the generated code on the real state (only it meets the real scheduler) and
  replays the same call with the native body on a shadow copy, stopping where the real run stopped. Registers and the
  memory it touched must match, or the game stops with an error.
- In the base: the takeover is `PS2Runtime::replaceFunction` plus the function's own body, and `PS2X_REQUIRED_HOOKS`
  (section 36) is the build-time check that hand-edited files still match. The compare mode depends on the function's
  resume points, so it stays per function.

## 4. Game features

- **Enemy catalog and controls.** The game's table at 0x4BE120 has 53 entries, unused slots included. The PC version's
  list skips 0x12 and 0x2C, so the table cannot be indexed as a compact list of names. Records and guest writes stay on the EE
  thread; the UI receives copies that do not change.
- **Trainer (F3).** The Issen flash hint repeats the tests of the game's Issen judge at 0x175780 without calling the
  enemy's own judge callback, which can change the player's state. The attack clip's flags at +0xB4 hold the window, one
  bit per difficulty; the range depends on the character, and the player must stand in the half circle in front of the
  enemy. The head position goes through the game's world-to-screen matrix (512x224), which already holds the current
  4:3 or 16:9 projection. Type-2 motion objects use direct frames (0x2F79E0).
- **Cheats (F2).** A tab with the performance line and the diagnostics package. The panel only publishes a request; the
  window thread saves the port's settings file.
- **Widescreen (16:9).** Projected geometry is narrowed by 0.75 and 2D is left alone. Puzzles (global mode 10) keep the
  native projection, because the projected pieces would slide away from their slots on the 2D board. The trigger
  handler at 0x3D0180 selects the puzzle camera just before it sets mode 10, so that span counts as the puzzle too.
  `ONI3_WIDE_PUZZLE=legacy` gives the old behaviour for A/B runs.
- **In-game menu.** The generic part is now `ps2_host_menu` (section 37). The F3 trainer gives the GS menu slot to it.
  The port's `pcsx2gs.dll` numbers the menu table's versions 4-7 differently from this base, so the port's DLL and this
  base's runtime must not be mixed.

## 5. Host settings the port chose

| Setting | The port's value | In the base |
|---|---|---|
| Fields the game may run ahead of the GS thread | 1 (`ONI3_GS_QUEUE=2` for the old depth): each queued field is input latency once Present is held to the display rate | `PS2_GS_MAX_FIELDS`, default 2 |
| DXGI maximum frame latency | 1 (`ONI3_DXGI_LATENCY=default` for A/B runs) | Set through `HostTuning`; the default is the port's choice |
| Direct3D 11 cannot open | A message box with the game's title | Falls back to the CPU raster |

## 6. Already in the base, or taken from this port

- Section 36: `dodGamepadDescribe`, `dodGamepadSwap`, `dodGamepadRumbleEnabled`, the IPU segment hash, the
  required-hooks check, and the crash handler that calls the earlier terminate handler.
- Section 37: the in-game menu.
- Already in the base before the comparison: the host CPU check, the GS-wait pacing, the 1 ms host pump with the
  asynchronous GS, the texture-readback fail-safe, shader compile timing, the padded MPEG parser input, the output
  resampler, the fallback to the CPU raster, the IOP event-flag and synchronous-IRX fixes, `ui_preload.txt`, the VIF1
  V4-32 fast path, the GIF arbiter's skip over PACKED tags, and kzvu's SSE4.1 copies.
