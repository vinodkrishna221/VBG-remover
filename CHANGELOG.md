# Changelog

All notable changes to **VBG-remover (SAM3 BG Studio)** will be documented in this file.

The format is based on [Keep a Changelog](https://keepachangelog.com/en/1.1.0/),
and this project adheres to [Semantic Versioning](https://semver.org/spec/v2.0.0.html).

## [1.0.0] - 2026-12-11

### Added
- **Pure C11 Core & Desktop Studio (`sam3bg_studio.exe`)**: Zero-Python, zero-Electron Windows x64 application built on SDL3, Nuklear, and Direct3D 11 following `DESIGN_SYSTEM.md`.
- **SAM 3 Open-Vocabulary Segmentation & Tracking (`s3_sam3_ort.c`, `s3_tokenizer.c`)**:
  - Client-side Byte-Level BPE tokenizer reading `tokenizer.json` directly in C11.
  - DirectML GPU inference (`OrtIoBinding` synchronization) with text prompts, positive/negative point pins, and bounding-box prompts.
  - Bidirectional adaptive video tracking (`s3_sam3_track_object_ex`) with configurable keyframe strides (`1x`, `2x`, `4x`, `6x`) and pyramid Lucas-Kanade optical-flow propagation.
  - 6 GB VRAM budget discipline with live DXGI memory telemetry (`IDXGIAdapter3`) and bounded memory bank.
- **Real-Time D3D11 HLSL Compositing (`shaders/`, `d3d11_ctx.c`, `s3_gpu_comp.c`)**:
  - RGB-guided edge filter, morphological grow/shrink, Gaussian edge feather, temporal smoothing, and color despill.
  - Background modes: Transparent Alpha Checkerboard, Solid / Chroma Key, Blur / Bokeh + Desaturate + Dim, Custom Image / Video Replacement (`Cover` / `Contain` / `Stretch`, video loop), and Invert (Erase Object).
  - Viewport inspection modes: Composite, Alpha Matte, Overlay Tint, and interactive Before/After Split Wipe.
- **Optional Tier-2 AI Hair Matting (`s3_matting.c`)**: 3-class trimap generation + optional `vitmatte_small.onnx` boundary refinement during export.
- **Universal Video Decode, Cache & Export (`s3_video_dec.c`, `s3_mask_cache.c`, `s3_video_enc.c`, `s3_audio.c`)**:
  - PTS-canonical VFR/CFR frame indexer with 512 MB decoded-frame LRU cache.
  - LZ4-compressed `.s3m` disk mask cache with CRC32 integrity verification and 256 MB RAM LRU cache.
  - Arbitrary resolution, aspect mode (`Fit`/`Fill`/`Stretch`/`Pad`), FPS resampling, and 12 export formats (H.264/HEVC/AV1 NVENC + CPU fallbacks, Apple ProRes 4444/422 HQ, WebM VP9 Alpha, FFV1 Lossless Alpha, PNG/OpenEXR RGBA sequences, Animated WebP/GIF, Stacked RGB+Matte).
  - `.s3bg` JSON project persistence and background export job queue.
- **Crash Forensics & Tests (`s3_crash.c`, `tests/`)**: Automated `.dmp` minidump + PDB-symbolized `.txt` crash reports; `test_core` and `test_video` CTest suites.
- **Provisioning & Release Tooling (`tools/`)**: Automated dependency bootstrap (`tools/bootstrap_deps.ps1`), resumable SAM 3 + ViTMatte model setup with SHA-256 manifest (`tools/setup_models.py`), and portable release packager (`tools/package_release.ps1`).
