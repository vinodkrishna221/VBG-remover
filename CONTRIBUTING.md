# Contributing to VBG-remover (SAM3 BG Studio)

Thank you for contributing! Please review the architectural and design specifications before submitting changes.

## Prerequisites & Rules

1. **Specifications First:** Read [`docs/ARCHITECTURE.md`](docs/ARCHITECTURE.md), [`docs/SAM3_ONNX_SPEC.md`](docs/SAM3_ONNX_SPEC.md), [`docs/VIDEO_PIPELINE.md`](docs/VIDEO_PIPELINE.md), [`docs/EXPORT_MATRIX.md`](docs/EXPORT_MATRIX.md), and [`DESIGN_SYSTEM.md`](DESIGN_SYSTEM.md) before modifying core subsystems or UI layout/tokens.
2. **Pure ISO C11:** All files under `src/` and `tests/` must compile cleanly under MSVC `/std:c11 /W4 /utf-8` with zero C++ or runtime Python dependencies.
3. **VRAM & RAM Discipline:** Keep memory usage bounded within the 6 GB VRAM / 16 GB RAM targets documented in `docs/ARCHITECTURE.md`. Never accumulate uncompressed full-resolution frames across an entire clip.

## Building & Testing Locally (Windows x64)

```powershell
# 1. Bootstrap third-party C SDKs (FFmpeg, SDL3, ONNX Runtime DirectML, Nuklear, cJSON, LZ4)
.\tools\bootstrap_deps.ps1

# 2. Configure & build Release (auto-detects Visual Studio 2022/2026)
cmake -B build -A x64
cmake --build build --config Release

# 3. Run unit & integration tests (ensure third_party\ffmpeg\bin is in PATH for full video export test)
$env:PATH = "$PWD\third_party\ffmpeg\bin;$env:PATH"
ctest --test-dir build -C Release --output-on-failure
```

## Pull Request Checklist

- [ ] Code adheres to C11 (`/W4`) with no new compiler warnings.
- [ ] UI changes strictly match color, spacing, and typography tokens in `DESIGN_SYSTEM.md`.
- [ ] `ctest --test-dir build -C Release --output-on-failure` passes without skipped assertions caused by regressions.
- [ ] Documentation (`docs/`, `README.md`, `CHANGELOG.md`) is updated if behavior or formats change.
