# Arbitrary Resolution, FPS & Format Export Matrix

> **Applies to:** `src/core/s3_video_enc.c`, `src/gui/ui_export_modal.c`, `src/cli/main_cli.c`

---

## 1. Arbitrary Resolution & Aspect-Ratio Engine

Users can export to **Match Source** OR **any arbitrary `Width x Height`** (presets from 360p to 8K UHD, vertical `1080x1920`, square `1080x1080`, ultrawide `3440x1440`, or any custom integer dimensions).

### Aspect Scaling Modes (when target aspect ratio != source aspect ratio)
1. **Fit (Letterbox / Pillarbox):** Scales proportionally inside target `W x H`, filling remaining bars with transparency (for alpha formats) or user-selected pad color.
2. **Fill (Center Crop):** Scales proportionally to cover target `W x H` completely and crops overflow cleanly.
3. **Stretch:** Non-uniform scale directly to exact `W x H`.
4. **Pad / Center (1:1 pixel):** Keeps original scale centered (crops if smaller, pads if larger).

### Codec Alignment Guards
- Codecs using `yuv420p` / `nv12` (H.264, HEVC, AV1, VP9) require **even dimensions** (`W % 2 == 0`, `H % 2 == 0`).
- If user enters an odd custom dimension (e.g., `1081 x 1921`) with a 4:2:0 codec:
  - UI displays a live validation indicator (`Auto-aligning to even dimensions: 1080x1920` or `pad +1px`) rather than silently failing FFmpeg `avcodec_open2`.
  - RGBA image sequences / ProRes 4444 support odd dimensions where container permits.

---

## 2. Arbitrary FPS & VFR-to-CFR Resampling Engine

Export supports:
- **Match Source FPS** (uses exact median CFR or preserves timestamps for VFR-compatible MP4/MKV)
- **Standard Broadcast / Cinema Presets:** `23.976` (`24000/1001`), `24`, `25`, `29.97` (`30000/1001`), `30`, `50`, `59.94` (`60000/1001`), `60`, `120`
- **Custom Rational or Decimal FPS:** Any valid rate (`1..240` fps, e.g., `15`, `48`, `90`, `144`, or explicit fraction `num/den`).

### Resampling Strategies
1. **Duplicate / Drop Frame (`fps` filter — Default, Fast):** Snaps canonical VFR/source PTS timestamps accurately to target CFR grid (`AV_ROUND_NEAR_INF`).
2. **Frame Blending (`tblend` / weighted temporal mix):** Smooths down-sampling (e.g., `60 -> 24 fps`) or low-rate upsampling without ghosting artifacts.
3. **Motion-Compensated Interpolation (Optional `minterpolate`):** High-quality smooth upsampling (e.g., `24 -> 60 fps`) flagged with CPU-time warning for long clips.

---

## 3. Supported Export Formats & Codecs

### A. True Alpha / Transparent Video & Sequence Formats
| Preset Name | Container | Video Codec | Pixel Format | Audio Support | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **Apple ProRes 4444 (Alpha)** | `.mov` | `prores_ks` (`-profile:v 4444`) | `yuva444p10le` | PCM 24-bit (`pcm_s24le`) / AAC | Industry NLE standard (Resolve, Premiere, AE, FCP) |
| **WebM VP9 (Alpha)** | `.webm` | `libvpx-vp9` | `yuva420p` | Opus (`libopus`) | Web/browser native transparent video |
| **FFV1 Lossless (Alpha)** | `.mkv` | `ffv1` | `bgra` / `yuva444p` | FLAC / PCM | Bit-exact archival lossless transparency |
| **PNG Image Sequence (RGBA)** | Folder / `%06d.png` | `png` | `rgba` / `rgba64be` | Separate `.wav` optional | Frame-by-frame lossless RGBA |
| **OpenEXR Sequence (RGBA)** | Folder / `%06d.exr` | `exr` | `gbrapf32le` | Separate `.wav` optional | VFX linear/float pipeline |
| **Animated WebP / GIF (Alpha)** | `.webp` / `.gif` | `libwebp_anim` / `gif` | `bgra` / `pal8` | None | Social stickers & loops (palettegen/paletteuse for crisp GIF) |
| **Stacked / Side-by-Side Matte** | `.mp4` / `.mov` | `h264_nvenc` / `hevc_nvenc` | `yuv420p` | AAC | Top=RGB, Bottom=Luma Alpha (2x height); plays everywhere at GPU NVENC speed |

### B. Standard Composite Formats (Solid / Chroma / Blur / Custom BG / Invert)
| Preset Name | Container | Video Codec | Hardware Acceleration | Pixel Format | Notes |
| :--- | :--- | :--- | :--- | :--- | :--- |
| **MP4 H.264 (Fast GPU)** | `.mp4` | `h264_nvenc` (fallback `libx264`) | RTX 4050 NVENC | `nv12` / `yuv420p` | Universal compatibility (`movflags +faststart`) |
| **MP4 HEVC / H.265** | `.mp4` / `.mov` | `hevc_nvenc` (fallback `libx265`) | RTX 4050 NVENC | `p010le` / `yuv420p` | 8-bit & 10-bit high efficiency |
| **MP4 / MKV AV1** | `.mp4` / `.mkv` | `av1_nvenc` (fallback `libsvtav1`) | RTX 4050 Ada/NVENC* | `yuv420p` / `yuv420p10le` | *Auto-probes `av1_nvenc` support at runtime; falls back to `libsvtav1` cleanly if unavailable on driver/GPU |
| **Apple ProRes 422 HQ** | `.mov` | `prores_ks` (`-profile:v 3`) | CPU (`threads=auto`) | `yuv422p10le` | High-bitrate editing mezzanine |

---

## 4. Rate Control & Quality Presets

Every codec exposes unified quality controls in GUI & CLI:
- **Quality Mode:** `CRF / CQP` (Constant Quality, default `CQ 18` for NVENC / `CRF 18` for x264) OR `Target Bitrate (Mbps)` (`CBR` / `VBR 2-pass`).
- **Speed Preset:** `Fast (Draft)`, `Balanced (Default)`, `High Quality (Slow)`.
- **Pre-Flight Check:** Before starting export, `s3_video_enc.c` verifies:
  1. Available disk space >= estimated output size (`bitrate * duration * 1.25` or heuristic for lossless/ProRes).
  2. Valid pixel format + codec + container combination (rejects impossible pairs like ProRes inside `.mp4` or H.264 with Alpha).
  3. Tracking coverage check: warns if frames in export range are still untracked (offers **Auto-Track Missing Frames Before Export** or **Export As-Is**).
