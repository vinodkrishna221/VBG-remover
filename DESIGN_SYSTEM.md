# SAM3 BG Studio — Desktop Design System (`DESIGN_SYSTEM.md`)

> **Target Renderer:** Nuklear (Pure C11) + Direct3D 11 (`ui_theme.c` & `shaders/overlay_gizmo.hlsl`)  
> **Aesthetic Direction:** Neutral Precision Dark NLE Studio — low-glare obsidian surfaces so subject edges, transparency checkerboards, and color spill remain perceptually accurate under long editing sessions.

---

## 1. Color Tokens (Exact RGBA Values)

### 1.1 Studio Surface Hierarchy
| Token | Hex | RGBA (`0–255`) | Usage |
| :--- | :--- | :--- | :--- |
| `COLOR_BG_OBSIDIAN` | `#0B0D10` | `11, 13, 16, 255` | Root window & viewport stage backdrop |
| `COLOR_BG_PANEL` | `#13171D` | `19, 23, 29, 255` | Left/Right inspectors, top bar, timeline dock |
| `COLOR_BG_CARD` | `#1B2129` | `27, 33, 41, 255` | Section cards, track lanes, modal backgrounds |
| `COLOR_BG_INPUT` | `#0F1318` | `15, 19, 24, 255` | Text prompt box, numeric WxH/FPS inputs, combos |
| `COLOR_BG_HOVER` | `#242C37` | `36, 44, 55, 255` | Interactive hover state |
| `COLOR_BG_ACTIVE` | `#2D3746` | `45, 55, 70, 255` | Pressed / selected list item |
| `COLOR_BORDER_SUBTLE` | `#252D38` | `37, 45, 56, 255` | 1px panel dividers & card outlines |
| `COLOR_BORDER_FOCUS` | `#22D3EE` | `34, 211, 238, 255` | Active input / focused canvas gizmo |

### 1.2 Typography & Semantic Accents
| Token | Hex | RGBA (`0–255`) | Usage |
| :--- | :--- | :--- | :--- |
| `COLOR_TEXT_PRIMARY` | `#F1F5F9` | `241, 245, 249, 255` | Primary labels, headings, active controls |
| `COLOR_TEXT_SECONDARY` | `#94A3B8` | `148, 163, 184, 255` | Sub-labels, units (`px`, `fps`, `dB`), hints |
| `COLOR_TEXT_MUTED` | `#64748B` | `100, 116, 139, 255` | Disabled labels, timeline ruler minor ticks |
| `COLOR_ACCENT_CYAN` | `#22D3EE` | `34, 211, 238, 255` | Primary CTA (`Track Clip`, `Export`), active tab |
| `COLOR_ACCENT_CYAN_HOVER` | `#67E8F9` | `103, 232, 249, 255` | Primary CTA hover |
| `COLOR_SEMANTIC_POS` | `#10B981` | `16, 185, 129, 255` | Positive click prompt pin (+), Ready/Pass status |
| `COLOR_SEMANTIC_NEG` | `#EF4444` | `239, 68, 68, 255` | Negative click prompt pin (-), Error/Cancel |
| `COLOR_SEMANTIC_WARN` | `#F59E0B` | `245, 158, 11, 255` | VRAM warning (> 5.0 GB), VFR notice, untracked gap |
| `COLOR_PLAYHEAD` | `#F43F5E` | `244, 63, 94, 255` | Timeline playhead line & diamond handle |

### 1.3 Viewport Alpha Checkerboard & Object Mask Palette
- **Transparency Checkerboard (Screen-Space `16×16 px` constant size regardless of zoom):**
  - Tile A: `#181C22` | Tile B: `#212730`
- **Multi-Object ID Overlay Colors (`object_id 1..8`, `35%` fill alpha + `100%` 2px contour):**
  1. `#22D3EE` (Cyan)
  2. `#A78BFA` (Violet)
  3. `#34D399` (Mint)
  4. `#FB923C` (Orange)
  5. `#F472B6` (Pink)
  6. `#FACC15` (Yellow)
  7. `#60A5FA` (Sky Blue)
  8. `#F87171` (Coral)

---

## 2. Typography & Tabular Numeric Rules

Font loading via `nk_font_atlas` at runtime DPI scale (`SDL_GetWindowDisplayScale`):
- **Primary UI Font:** `C:\Windows\Fonts\segoeui.ttf` (fallback: Nuklear embedded ProggyClean scaled)
  - `FONT_H1`: `15 px` SemiBold (Modal titles, Panel headers)
  - `FONT_BODY`: `13 px` Regular (Button labels, control titles, dropdowns)
  - `FONT_CAPTION`: `11 px` Regular (Hints, shortcut badges, helper text)
- **Monospace Telemetry Font:** `C:\Windows\Fonts\cascadiamono.ttf` (fallback: `consola.ttf`)
  - `FONT_MONO_TIME`: `13 px` Regular — used strictly for timecodes (`00:01:14:22`), frame numbers (`142 / 1800`), resolutions (`3840x2160`), FPS (`59.94`), and GPU VRAM meter (`3.1 / 6.0 GB`).

---

## 3. Spatial Grid & Studio Window Architecture

Minimum window size: `1280 × 760` (Default launch: `1600 × 940`, maximized-friendly). Base grid unit = **`4 px`**.

```text
+----------------------------------------------------------------------------------+
| TOP STUDIO BAR (44px): [Open] [Save] | Clip Meta + VFR Badge | VRAM Meter | [Export] |
+------------------+--------------------------------------------+------------------+
| LEFT INSPECTOR   | CENTER D3D11 VIEWPORT (Fluid)              | RIGHT INSPECTOR  |
| (300px fixed)    |                                            | (320px fixed)    |
|                  |  +--------------------------------------+  |                  |
| - Text Prompt    |  |   Real-time Composited Video Canvas  |  | - Background     |
| - Prompt Tools:  |  |   (Zoom / Pan / Checkerboard /       |  |   Mode Selector  |
|   [+Pt][-Pt][Box]|  |    Click Pins / Box / Contour HUD)   |  | - Color / Blur / |
| - Object List    |  +--------------------------------------+  |   Media Picker   |
|   (IDs, Invert,  |                                            | - Edge Matting:  |
|    Delete)       |  [Fit] [100%] [Mask Overlay] [Split Wipe]  |   Guided/Feather |
| - Track Controls:|                                            |   Despill/AI Mat |
|   [< Track]      |                                            | - Audio Mix      |
|   [Track All >]  |                                            |                  |
+------------------+--------------------------------------------+------------------+
| BOTTOM TIMELINE & QUEUE DOCK (152px):                                            |
| - Transport: [|<] [<1] [Play/Pause] [1>] [>|]  Timecode: 00:00:04:22  Frame: 142 |
| - Scrubber Ruler + Green Tracked Range Bar + Diamond Prompt Keyframe Markers     |
| - Collapsible Export Queue Status Strip (active render progress, ETA, cancel)    |
+----------------------------------------------------------------------------------+
```

---

## 4. Nuklear Widget & Spacing Tokens (`ui_theme.c`)

- **Panel Padding:** `10 px` outer margin, `8 px` vertical row spacing, `6 px` horizontal control gap.
- **Corner Radius:** `4 px` for buttons/inputs/cards, `99 px` (pill) for status badges (`VFR`, `NVENC`, `TRACKED`).
- **Borders:** `1 px` `COLOR_BORDER_SUBTLE` on cards and inputs; `1.5 px` `COLOR_ACCENT_CYAN` on focused text box or active tool button.
- **Control Heights:**
  - Standard Button / Input / Combo: `28 px`
  - Primary CTA Button (`Track`, `Start Export`): `32 px`, fill `COLOR_ACCENT_CYAN`, text `#061318` Bold
  - Slider Track Height: `6 px`, knob `14 px` circle (`COLOR_ACCENT_CYAN`)
  - Toggle Switch / Checkbox: `16 × 16 px`, check fill `COLOR_ACCENT_CYAN`

---

## 5. Interactive Viewport Gizmos & Keyboard Contract

- **Prompt Tool Modes (Left Inspector + Toolbar):**
  - `Point (+) / (-)`: Left-click adds positive pin (`#10B981` circle, `8 px` + white `1.5 px` ring); Right-click adds negative pin (`#EF4444` circle with `-` glyph). Hover shows `1px` crosshair guides.
  - `Bounding Box`: Click-drag renders dashed `#22D3EE` rectangle with corner handles (`6×6 px`).
  - `Mask View Toggle (M)`: Cycles `Composite Preview` -> `Alpha Matte (B&W)` -> `Subject Overlay Tint` -> `Before/After Split Wipe` (draggable vertical divider!).
- **Keyboard Shortcuts (Always responsive when text input isn't focused):**
  - `Space`: Play / Pause real-time preview
  - `Left` / `Right`: Step `-1` / `+1` exact frame
  - `Shift + Left` / `Shift + Right`: Step `-10` / `+10` frames
  - `I` / `O`: Set Export In / Out trim points on timeline
  - `T`: Run SAM 3 Track from active frame
  - `M`: Cycle Viewport Display Mode (Composite / Alpha / Overlay / Split)
  - `F` / `1`: Fit viewport / Zoom `100%`
  - `Ctrl + Z` / `Ctrl + Y`: Undo / Redo prompt edits on active frame
  - `Ctrl + S`: Save `.s3bg` project
  - `Ctrl + E`: Open Arbitrary Resolution/FPS/Format Export Modal
