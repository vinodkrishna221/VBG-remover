# VBG-remover — SAM3 BG Studio

[![Platform: Windows x64](https://img.shields.io/badge/platform-Windows%20x64-0078D6?style=flat-square)](https://github.com/vinodkrishna221/VBG-remover/releases)
[![Language: Pure C11](https://img.shields.io/badge/C-ISO%20C11-A8B9CC?style=flat-square)](#architecture)
[![GPU: Direct3D 11 + DirectML](https://img.shields.io/badge/GPU-Direct3D%2011%20%7C%20DirectML-22D3EE?style=flat-square)](docs/SAM3_ONNX_SPEC.md)
[![License: MIT](https://img.shields.io/badge/license-MIT-10B981?style=flat-square)](LICENSE)
[![Build & Test](https://github.com/vinodkrishna221/VBG-remover/actions/workflows/ci.yml/badge.svg)](https://github.com/vinodkrishna221/VBG-remover/actions/workflows/ci.yml)

**VBG-remover** is the open-source distribution of **SAM3 BG Studio** (`sam3bg_studio.exe`) — a pure ISO C11, GPU-accelerated Windows desktop application for AI video background removal, multi-object tracking, and studio-grade compositing powered by **Segment Anything Model 3 (SAM 3)**, **DirectML**, **Direct3D 11 HLSL**, and **FFmpeg**.

Zero Python runtime, zero Electron, zero CUDA Toolkit install required — engineered to run within a strict **6 GB VRAM / 16 GB System RAM** budget.

---

## Key Features

- **Pure C11 Native Studio (`SDL3` + `Nuklear` + `Direct3D 11`)**: High-DPI obsidian dark NLE interface built strictly to [`DESIGN_SYSTEM.md`](DESIGN_SYSTEM.md) with live DXGI VRAM telemetry (`IDXGIAdapter3`).
- **Open-Vocabulary SAM 3 Segmentation & Tracking**:
  - **Text Prompts** via a client-side pure C11 Byte-Level BPE tokenizer (`s3_tokenizer.c`) reading `tokenizer.json`.
  - **Visual Refinement Tools**: Positive (`+`) and negative (`-`) point pins plus bounding-box prompts.
  - **Multi-Object Management**: Up to 16 independent tracked subjects with per-object color overlays and enable/disable toggles.
  - **Bidirectional Adaptive Tracking**: Forward, backward, or full-clip tracking (`1x` exact or `2x`/`4x`/`6x` adaptive keyframes with pyramid Lucas-Kanade optical-flow logit propagation).
  - **6 GB VRAM Budget Discipline**: FP16 ONNX Runtime DirectML execution (`OrtIoBinding` GPU-resident tensors) and bounded memory bank.
- **Real-Time D3D11 HLSL Compositing & Edge Refinement**:
  - **5 Background Modes**: Transparent Alpha (screen-space checkerboard), Solid / Chroma Color, Background Blur / Bokeh (+ Desaturate & Dim), Image / Video Replacement (`Cover`, `Contain`, `Stretch`, looping video), and Invert (Erase Object).
  - **Edge Pipeline**: Fast RGB-guided edge filter (`guided_filter.hlsl`), morphological grow/shrink, Gaussian feathering, color despill, temporal mask smoothing, and optional Tier-2 **ViTMatte** AI hair matting on export (`s3_matting.c`).
  - **4 Viewport Inspection Modes (`M`)**: Composite Preview, Alpha Matte (B&W), Subject Overlay Tint, and interactive Before/After Split Wipe.
- **Universal Video Decode, Cache & Arbitrary Export**:
  - **PTS-Canonical VFR/CFR Indexer (`s3_video_dec.c`)**: Handles variable-frame-rate recordings, display rotation matrices, HDR-to-SDR tone mapping, and a 512 MB decoded-frame LRU cache.
  - **LZ4 Disk Mask Cache (`s3_mask_cache.c`)**: Compresses canonical segmentation tiles into CRC32-verified `.s3m` files backed by a 256 MB RAM LRU cache.
  - **12 Export Formats (`s3_video_enc.c`)**: H.264 / HEVC / AV1 (NVENC with CPU fallbacks), Apple ProRes 4444 (True Alpha) & 422 HQ, WebM VP9 (Alpha), FFV1 Lossless (Alpha), PNG & OpenEXR RGBA sequences, Animated WebP/GIF, and Stacked RGB + Luma Matte MP4.
  - **Arbitrary Resolution, Aspect & FPS**: Match Source, 480p–8K, Vertical 9:16, Square 1:1, or custom dimensions/rational FPS with `Fit`, `Fill`, `Stretch`, and `Pad` modes plus Audio Keep/BG/Mix/Mute controls.
- **Project Persistence & Crash Forensics**:
  - Portable `.s3bg` JSON project files (`cJSON`) and background sequential export queue.
  - Built-in crash reporter (`s3_crash.c`) generating `.dmp` minidumps and PDB-symbolized `.txt` reports.

---

## Quick Start (Prebuilt Release Binary)

### 1. Download & Extract
Download the latest **`VBG-remover-v*-win64-portable.zip`** from the [Releases](https://github.com/vinodkrishna221/VBG-remover/releases) page, verify its SHA-256 hash against `SHA256SUMS.txt`, and extract it to any folder.

```powershell
# Optional: verify archive integrity in PowerShell
Get-FileHash .\VBG-remover-v1.0.0-win64-portable.zip -Algorithm SHA256
```

### 2. Download AI Model Weights
AI model weights (~2 GB) are hosted on Hugging Face and downloaded separately via the included zero-dependency Python helper (`tools/setup_models.py`, Python 3.10+ standard library only):

```powershell
# Download SAM 3 FP16 ONNX models + CLIP tokenizer + optional ViTMatte hair-matting weights
python .\tools\setup_models.py --with-matting

# Or skip ViTMatte / exemplar decoder to save space:
python .\tools\setup_models.py --core-only
```

Weights are saved into `models\sam3_fp16\` and verified against `manifest.json`.

### 3. Launch SAM3 BG Studio
Run `sam3bg_studio.exe` (or drag and drop any video or `.s3bg` project file onto the window).

---

## System Requirements

- **OS:** Windows 10 or Windows 11 (x64)
- **GPU:** DirectX 12 / DirectML-compatible GPU (6 GB+ VRAM recommended, e.g., NVIDIA RTX 3050/4050 or newer; NVENC optional for hardware video export)
- **RAM:** 16 GB system memory recommended for 4K/8K timelines
- **Model Setup:** Python 3.10+ (only required once to run `tools/setup_models.py`; runtime is 100% native C11)

---

## Keyboard Shortcuts

| Shortcut | Action |
| :--- | :--- |
| `Space` | Play / Pause timeline preview |
| `Left` / `Right` | Step `-1` / `+1` frame |
| `Shift + Left` / `Shift + Right` | Step `-10` / `+10` frames |
| `M` | Cycle viewport view mode (Composite -> Alpha -> Overlay -> Split Wipe) |
| `F` | Fit video to viewport |
| `1` | Zoom to 100% (1:1 pixel) |
| `I` / `O` | Set Export In / Out trim points |
| `T` | Track active object across clip from current frame |
| `Ctrl + Z` | Undo last point prompt on current frame |
| `Ctrl + S` | Save `.s3bg` project |
| `Ctrl + E` | Open Export modal |

---

## Building from Source (Windows x64)

### Prerequisites
- Visual Studio 2022 (or Visual Studio Build Tools with Desktop C++ / MSVC & Windows SDK)
- CMake `>= 3.24`
- PowerShell & `curl.exe` / `tar` (built into Windows 10/11)
- Python `>= 3.10` (for downloading AI model weights)

### Build Steps

```powershell
git clone https://github.com/vinodkrishna221/VBG-remover.git
cd VBG-remover

# 1. Download & unpack third_party SDKs (FFmpeg, SDL3, ONNX Runtime DirectML, DirectML, Nuklear, cJSON, LZ4)
.\tools\bootstrap_deps.ps1

# 2. Configure & compile Release build (auto-detects Visual Studio 2022/2026)
cmake -B build -A x64
cmake --build build --config Release --parallel

# 3. Run unit & video pipeline tests
$env:PATH = "$PWD\third_party\ffmpeg\bin;$env:PATH"
ctest --test-dir build -C Release --output-on-failure

# 4. Download SAM 3 FP16 ONNX model weights
python .\tools\setup_models.py --with-matting

# 5. Launch the app
.\build\Release\sam3bg_studio.exe
```

### Packaging a Portable Release

```powershell
.\tools\package_release.ps1 -Version "1.0.0"
```

This generates `dist\VBG-remover-v1.0.0-win64-portable.zip`, `dist\VBG-remover-v1.0.0-win64-symbols.zip`, and `dist\SHA256SUMS.txt`.

---

## Architecture & Documentation

```text
VBG-remover/
├── CMakeLists.txt              # Pure C11 build definition (sam3bg_core, sam3bg_studio, tests)
├── DESIGN_SYSTEM.md            # UI color, typography, spatial grid & gizmo contract
├── docs/
│   ├── ARCHITECTURE.md         # 4-lane threading, 6 GB VRAM budget, .s3bg schema & crash reporter
│   ├── SAM3_ONNX_SPEC.md       # SAM 3 modular ONNX graphs, DirectML IoBinding & BPE tokenizer
│   ├── VIDEO_PIPELINE.md       # VFR PTS indexer, LZ4 mask cache & HLSL compositing passes
│   └── EXPORT_MATRIX.md        # 12 export codecs, arbitrary WxH/FPS & pre-flight checks
├── shaders/                    # Direct3D 11 HLSL shaders (guided_filter, bg_composite, overlay_gizmo)
├── src/
│   ├── core/                   # Static library sam3bg_core (engine, ORT, FFmpeg, LZ4 cache, crash)
│   └── gui/                    # SDL3 + D3D11 + Nuklear studio GUI
├── tests/                      # CTest suites (test_core, test_video)
└── tools/                      # bootstrap_deps.ps1, setup_models.py, package_release.ps1
```

---

## License & Third-Party Notices

- Original source code in this repository is licensed under the **[MIT License](LICENSE)**.
- Portable binary releases bundle third-party libraries (including FFmpeg 9.1 under **GNU GPLv3**, SDL3 under **zlib**, ONNX Runtime under **MIT**, DirectML under **Microsoft Software License Terms**, Nuklear under **Public Domain/MIT**, cJSON under **MIT**, and LZ4 under **BSD 2-Clause**).
- SAM 3 ONNX weights and CLIP/ViTMatte weights downloaded via `tools/setup_models.py` remain governed by their respective upstream licenses (including the Meta SAM License).

See **[THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md)** for complete details.
