# SAM3 BG Studio — System Architecture Specification

> **Status:** Approved Design Specification (Phase 0)  
> **Target OS:** Windows 10/11 x64 (MSVC 19.44+ / C11 Standard)  
> **Target Hardware Baseline:** 16 GB System RAM, NVIDIA RTX 4050 (6 GB VRAM), Windows SDK `10.0.26100.0`

---

## 1. Design Philosophy & Hard Constraints

1. **Pure C11 End-to-End:** All runtime components (`lib_sam3bg` core engine, UI, D3D11 renderer, BPE tokenizer, ONNX Runtime wrapper, FFmpeg pipeline, CLI) are written strictly in ISO **C11** (`/std:c11`) with zero runtime Python, C++, or Electron dependencies.
2. **6 GB VRAM Budget Discipline:**
   - SAM 3 executes exclusively in **FP16** via ONNX Runtime C API (`onnxruntime_c_api.h`) using the **DirectML Execution Provider** (`DML`), keeping baseline model weights at ~2.4–3.5 GB VRAM.
   - Video tracking **memory bank** is hard-capped (`SAM3_MAX_MEMORY_BANK = 7`, configurable down to `3` in Low-VRAM Mode) to stay well below the 6,141 MiB ceiling even with active D3D11 textures and NVENC sessions.
   - Optional AI Hair Matting (`vitmatte`) and NVENC export **never** hold active memory concurrently with the SAM 3 memory bank during inference: inference sessions release/purge transient encoder buffers before launching high-VRAM export passes if total VRAM exceeds 4.8 GB.
3. **16 GB RAM Streaming Discipline:**
   - Uncompressed 4K/8K RGBA frames are **never** accumulated in memory across the clip.
   - Decoded preview frames live in a fixed-budget **LRU Ring Cache** (default max `512 MB` RAM).
   - Generated object masks are stored at canonical tracking resolution as **LZ4-compressed 8-bit/16-bit tiles on disk** under `<cache_dir>/<project_id>/masks/`, backed by a `256 MB` RAM LRU cache.
4. **Shared Core Library (`lib_sam3bg`):** Both the interactive desktop GUI (`sam3bg_studio.exe`) and the headless batch CLI (`sam3bg_cli.exe`) link against the exact same static library `sam3bg_core.lib`.

---

## 2. Module & Directory Layout

```text
sam3-bg-studio/
├── CMakeLists.txt
├── DESIGN_SYSTEM.md
├── docs/
│   ├── ARCHITECTURE.md
│   ├── SAM3_ONNX_SPEC.md
│   ├── VIDEO_PIPELINE.md
│   └── EXPORT_MATRIX.md
├── tools/
│   ├── bootstrap_deps.ps1       # Downloads FFmpeg shared dev, SDL3 VC dev, ORT DirectML NuGet
│   └── setup_models.py          # Offline helper to fetch/verify or export SAM 3 FP16 ONNX + tokenizer
├── third_party/                 # Populated by bootstrap_deps.ps1 + vendored C11 headers
│   ├── nuklear/                 # nuklear.h + nuklear_d3d11_sdl3.h
│   ├── cjson/                   # cJSON.h / cJSON.c
│   ├── lz4/                     # lz4.h / lz4.c
│   ├── ffmpeg/                  # Prebuilt FFmpeg 8.x shared dev (include, lib, bin)
│   ├── sdl3/                    # Prebuilt SDL3 VC dev (include, lib, bin)
│   └── onnxruntime-dml/         # Prebuilt ORT DirectML C SDK (include, lib, bin)
├── shaders/                     # HLSL shaders (compiled or runtime D3DCompile)
│   ├── bg_composite.hlsl        # Checkerboard, BG swap, blur/bokeh, desaturate, invert
│   ├── guided_filter.hlsl       # Fast box/RGB-guided edge filter & color despill
│   └── overlay_gizmo.hlsl       # Mask tint, contour highlight, prompt markers
├── src/
│   ├── core/                    # Static library: sam3bg_core
│   │   ├── s3_types.h           # Core structs, error codes, arena allocators
│   │   ├── s3_log.c/.h          # Thread-safe structured logger + 64-line crash ring buffer
│   │   ├── s3_crash.c/.h        # SEH/CRT/Signal crash handler -> .dmp minidump + .txt report
│   │   ├── s3_project.c/.h      # .s3bg JSON project save/load + mask cache index
│   │   ├── s3_tokenizer.c/.h    # Pure C11 BPE tokenizer reading tokenizer.json (32 tokens)
│   │   ├── s3_sam3_ort.c/.h     # ONNX Runtime C API wrapper + DML EP + memory bank
│   │   ├── s3_matting.c/.h      # Trimap generator + optional ViTMatte ONNX refiner
│   │   ├── s3_mask_cache.c/.h   # LZ4 disk cache + LRU RAM mask cache + RLE helpers
│   │   ├── s3_video_dec.c/.h    # libav* demux/decode, VFR PTS index table, D3D11VA/CPU
│   │   ├── s3_video_enc.c/.h    # libav* / libavfilter export pipeline (NVENC, ProRes, VP9, Seq)
│   │   ├── s3_audio.c/.h        # libswresample audio extract, stream-copy, mix, mute
│   │   └── s3_engine.c/.h       # Worker thread pool, async job queue, progress/cancel hooks
│   ├── gui/                     # Desktop executable: sam3bg_studio.exe
│   │   ├── main_gui.c           # SDL3 event loop, DPI handling, main window lifecycle
│   │   ├── d3d11_ctx.c/.h       # D3D11 device/swapchain, GPU texture pool, shader pipeline
│   │   ├── nk_sdl3_d3d11.c/.h   # Nuklear input/draw glue for SDL3 + D3D11
│   │   ├── ui_theme.c/.h        # Exact implementation of DESIGN_SYSTEM.md tokens
│   │   ├── ui_viewport.c/.h     # Live zoom/pan canvas, point/box/brush prompt interaction
│   │   ├── ui_panels.c/.h       # Left (Prompts/Objects), Right (BG/Edge/Audio), Top/Timeline
│   │   ├── ui_export_modal.c/.h # Custom WxH/FPS/codec/alpha presets & batch export queue
│   │   └── win_dialogs.c/.h     # Native Win32 IFileOpenDialog / IFileSaveDialog wrappers
└── tests/                       # CTest unit & integration tests (tokenizer, mask cache, VFR, crash)
```

---

## 3. Concurrency & Threading Model

The engine splits work across **4 isolated threading lanes** communicating via lock-free/mutex ring queues and atomic cancellation flags:

1. **UI & D3D11 Render Thread (Main Thread):**
   - Runs at display refresh rate (`60–144 Hz` via `DXGI_SWAP_EFFECT_FLIP_DISCARD`, VSync adaptive).
   - Never performs blocking disk I/O, FFmpeg demuxing, or ONNX inference directly.
   - Uploads current frame RGB + mask alpha textures into D3D11 SRVs and executes the HLSL edge-refinement + background compositing pass in `< 2 ms`.
2. **Decode & Scrubbing Worker Thread:**
   - Serves interactive scrubbing requests by binary-searching the pre-indexed PTS frame table (`s3_frame_index_t`) and decoding from the nearest preceding keyframe (`O(1)` sequential / `O(log N)` binary search on stream PTS map).
   - Maintains a `512 MB` LRU decoded-frame cache for instant forward/backward shuttle playback and populates LRU backward-window slices during reverse tracking so `O(GOP^2)` redundant re-decoding is eliminated.
3. **SAM 3 Inference & Tracking Worker Thread:**
   - Owns the exclusive `OrtSession*` instances (`sam3_image_encoder_inst`, `sam3_language_encoder`, `sam3_decoder_static`, `sam3_inst_decoder`) with DirectML `OrtIoBinding` + explicit `SynchronizeBoundInputs`/`SynchronizeBoundOutputs`.
   - Runs bidirectional adaptive tracking (`s3_sam3_track_object_ex`, configurable `track_stride = 1, 2, 4, 6` with default `4`) using overlapped frame prefetch & async LZ4 mask writing, running full SAM 3 inference at keyframes and 3-level pyramid Lucas-Kanade optical-flow logit warping on intermediate frames (with automatic mid-span bisection on rapid motion/IoU drops).
   - Defers optional `s3_matting_create()` until export requests AI hair matting so VRAM remains dedicated to SAM 3 during tracking.
4. **Export Pipeline Worker Thread(s):**
   - Pulls sequential source frames + cached masks (+ optional replacement background video frames), uses headless `S3GpuComp` D3D11 HLSL offscreen compositing + aspect scaling by default (falling back to CPU Guided Filter + slabbed memory only when AI hair matting or no D3D11 adapter is selected), bypasses `libavfilter` FPS graph on matching CFR inputs to preserve exact frame counts, and encodes audio + video via `libavcodec` / `libavformat`.
   - Supports a multi-job **Export Queue** processed sequentially so VRAM stays strictly within 6 GB.

---

## 4. `.s3bg` Project Persistence Format

Saved as UTF-8 JSON (via `cJSON`) next to an optional portable or cache-linked mask directory:

```json
{
  "schema_version": 1,
  "project_id": "a94f2c8e-...",
  "source": {
    "path": "D:/clips/sample.mp4",
    "width": 3840,
    "height": 2160,
    "frame_count": 1800,
    "nominal_fps_num": 60000,
    "nominal_fps_den": 1001,
    "is_vfr": true,
    "duration_us": 30030000
  },
  "objects": [
    {
      "object_id": 1,
      "name": "Lead Speaker",
      "color_hex": "#22D3EE",
      "enabled": true,
      "prompts": [
        { "frame_idx": 0, "type": "text", "text": "person" },
        { "frame_idx": 142, "type": "point", "x": 0.482, "y": 0.311, "label": 1 }
      ]
    }
  ],
  "background": {
    "mode": "transparent",
    "solid_color": "#00FF00",
    "blur_radius": 24.0,
    "desaturate": 0.0,
    "invert_mask": false,
    "media_path": "",
    "media_fit": "cover",
    "media_loop": true
  },
  "edge_refinement": {
    "guided_radius": 4,
    "guided_eps": 0.001,
    "erode_dilate_px": 0.0,
    "feather_px": 1.5,
    "despill_strength": 0.35,
    "temporal_smooth": 0.25,
    "ai_hair_matting": false,
    "track_stride": 4
  },
  "audio": {
    "mode": "keep_source",
    "source_gain_db": 0.0,
    "bg_gain_db": -12.0
  },
  "mask_cache_dir": "./.s3bg_cache/a94f2c8e"
}
```

---

## 5. Crash Reporting & Forensic Diagnostics (`s3_crash.c`)

- **Handlers Installed at Startup (`s3_crash_install`):**
  1. Win32 `SetUnhandledExceptionFilter` (catches `ACCESS_VIOLATION`, `STACK_OVERFLOW`, `ILLEGAL_INSTRUCTION`, `INT_DIVIDE_BY_ZERO`, and native driver/DirectML/FFmpeg faults on any thread).
  2. CRT `_set_purecall_handler` + `_set_invalid_parameter_handler`.
  3. C signal handlers (`SIGABRT`, `SIGSEGV`, `SIGFPE`, `SIGILL`).
- **Artifacts Generated Under `<exe_dir>\crash_reports\` (fallback `%LOCALAPPDATA%\SAM3BGStudio\crash_reports\`):**
  1. `crash_<YYYYMMDD_HHMMSS>_<pid>.dmp` — Full Win32 minidump via `DbgHelp.dll` (`MiniDumpWriteDump`).
  2. `crash_<YYYYMMDD_HHMMSS>_<pid>.txt` — Human-readable diagnostic report containing exception code & fault address, CPU registers, `StackWalk64` call stack with PDB symbol + line resolution (`SymFromAddr`/`SymGetLineFromAddr64`), OS/RAM/DXGI VRAM telemetry, active video/frame/task context, and the last 64 `s3_log` ring-buffer lines.
- **User Notification:** Displays a native Windows error dialog pointing to the exact `.txt` and `.dmp` file paths unless suppressed in automated tests.
