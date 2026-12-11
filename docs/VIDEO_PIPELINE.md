# Arbitrary Video Decode, Cache & Edge-Refinement Pipeline

> **Applies to:** `src/core/s3_video_dec.c`, `src/core/s3_mask_cache.c`, `src/core/s3_audio.c`, `shaders/guided_filter.hlsl`, `shaders/bg_composite.hlsl`

---

## 1. Universal Input Format & Any-Resolution / Any-FPS Support

Using linked FFmpeg 8.x C libraries (`libavformat`, `libavcodec`, `libswscale`, `libavfilter`):

1. **Container & Codec Agnostic Open (`s3_video_dec_open`):**
   - Opens any container supported by FFmpeg (`MP4`, `MOV`, `MKV`, `WebM`, `AVI`, `MXF`, `TS/M2TS`, `FLV`, `GIF`, `APNG`, image sequences like `%06d.png` / `.exr`).
   - Supports H.264, HEVC/H.265, AV1, VP8/VP9, ProRes (including 4444), DNxHR, MJPEG, Raw/FFV1, 8-bit/10-bit/12-bit, YUV 4:2:0 / 4:2:2 / 4:4:4 / RGBA.
   - **Hardware Acceleration:** Attempts `AV_HWDEVICE_TYPE_D3D11VA` decode first; if unsupported (e.g., 10-bit 4:2:2 ProRes or exotic codecs), seamlessly falls back to multi-threaded CPU decode (`AVCodecContext->thread_count = 0`).
2. **Colorspace & HDR Normalization:**
   - Reads `AVFrame->color_primaries`, `color_trc`, `colorspace`, and `color_range`.
   - Standard SDR (`BT.709` / `BT.601`, limited or full range) converts cleanly to linear/sRGB `RGBA8` (or `RGBA16F` for 10-bit+ precision) via `libswscale` (`sws_setColorspaceDetails`).
   - HDR inputs (`SMPTE 2084 PQ` / `HLG`, `BT.2020`) automatically route through a lightweight `zscale` / `tonemap` filter graph (Hable/Mobius) for accurate SDR preview & SDR export, while preserving full 10-bit tone fidelity when exporting 10-bit HEVC/ProRes!
3. **Orientation / Display Matrix:**
   - Reads `AV_PKT_DATA_DISPLAYMATRIX` (e.g., iPhone portrait clips stored rotated 90°/180°/270°). Applies automatic rotation/transpose at decode time so UI preview, SAM 3 inference, and export coordinates always agree.

---

## 2. PTS-Canonical VFR / CFR Frame Indexing

Mobile phone recordings and screen captures are frequently **Variable Frame Rate (VFR)**, where assuming `frame_idx = time * fps` causes massive audio/mask desync.

On clip load, `s3_video_dec.c` performs a fast **packet-header scan** (demuxing packets without decoding pixels — takes `< 250 ms` for a 10-minute clip):
- Builds `s3_frame_index_t`: an array of `{ int64_t pts_us; int64_t dts_us; int64_t duration_us; uint8_t is_keyframe; }` sorted in display PTS order.
- Computes:
  - `frame_count` = exact number of video frames in stream
  - `min_delta_us`, `max_delta_us`, `median_fps_num/den`
  - `is_vfr` = `true` if frame deltas vary by `> 2%`
- **Frame Seeking (`s3_video_dec_seek_frame(idx)`):**
  - Looks up `pts_us = index[idx].pts_us` and resolves stream PTS via `O(1)` sequential prediction / `O(log N)` binary search on `pts_map`.
  - If `idx` is within `<= 12` frames forward of current decoder position, decodes sequentially without flushing.
  - Otherwise seeks to nearest preceding keyframe (`av_seek_frame(..., AVSEEK_FLAG_BACKWARD)`) and decodes forward cleanly until `frame->pts == pts_us`, caching the decoded backward-window frames (`[idx - (lru_cap - 1) .. idx]`) into the LRU cache to prevent `O(GOP^2)` reverse re-decoding during backward tracking.
- **Decode LRU Cache (`512 MB` budget):**
  - Stores recently decoded full-res `RGBA8` frames keyed by `frame_idx`. At 1080p (`~8 MB/frame`), caches ~60 frames for zero-stutter backward/forward scrubbing; at 4K (`~33 MB/frame`), caches ~15 frames.

---

## 3. Decoupled Mask Storage & LZ4 Disk Cache (`s3_mask_cache.c`)

To support 4K/8K clips cleanly within 16 GB RAM:

- **Canonical Mask Resolution:** Masks are stored at tracking output resolution (up to `1008 x H_scaled` aspect-preserving, e.g., `1008 x 567` for 16:9 4K — only **571 KB uncompressed** per frame!).
- **Multi-Object Bitplane + Soft Probability Packing:**
  - Each tracked object `object_id` (`1..16`) writes an 8-bit soft mask tile (`0..255`).
  - Compressed on background thread with **LZ4 (`LZ4_compress_default`)**. Because segmentation masks are mostly flat `0` and `255` regions, LZ4 achieves **15x–40x compression** (~15–35 KB per frame!). A 10-minute 30fps clip (18,000 frames) uses only **~350–600 MB** of disk cache instead of 400+ GB of raw 4K alpha!
- **Disk Cache File Layout (`<cache_dir>/masks_obj_<id>.s3m`):**
  - Append-friendly indexed container or chunked block files (`256` frames per chunk) with frame offset table + CRC32 integrity tag so partial tracking results survive crashes cleanly.
- **RAM LRU Mask Cache & I/O Throughput:** Fixed `256 MB` cap (~450 canonical frames), 256-entry table-accelerated CRC32 verification, `256 KB` buffered `setvbuf` streams, cached `data_end_off`, and batched `fflush` every 16 writes (flushed cleanly on reads and teardown).

---

## 4. Real-Time D3D11 HLSL Compositing & Edge Refinement

When rendering frame `N` in the viewport — or during headless export via `s3_gpu_comp.c` (`S3GpuComp`, bypassing the slow CPU Guided Filter whenever AI Hair Matting is disabled and a D3D11 GPU is available) — the D3D11 pipeline runs ultra-fast HLSL passes (plus direct CFR frame-rate bypass in `s3_video_enc.c` when input/output FPS match so zero frames are dropped at EOF):

1. **Pass 1 — Guided Upscale & Edge Refinement (`guided_filter.hlsl`):**
   - Takes full-resolution source RGB texture `I` and canonical low-res mask texture `M`.
   - Applies bilinear upscale + **Fast RGB-Guided Filter** (`radius = guided_radius`, `eps = guided_eps`): transfers sharp high-frequency edge boundaries from full-res `I` onto the upscaled mask `M`, eliminating staircase/blocky artifacts on 4K/8K footage!
   - Applies **Morphological Erode/Dilate** (`-10..+10 px`) and **Edge Feather** (`0..25 px` separable Gaussian).
   - Applies **Temporal Mask EMA Smoothing** across `[N-1, N, N+1]` (guided by pixel luma delta so static edges stabilize without ghosting moving limbs).
2. **Pass 2 — Color Despill (`guided_filter.hlsl`):**
   - Suppresses unwanted color bleed (green/blue/ambient background fringe) on semi-transparent boundary pixels (`0.02 < alpha < 0.98`) using opponent-channel clamping controlled by `despill_strength`.
3. **Pass 3 — Background Composite (`bg_composite.hlsl`):**
   - Supports all 6 studio modes in real time:
     - **Transparent Alpha:** Renders crisp dark/light alpha checkerboard in viewport; outputs un-premultiplied or premultiplied `RGBA` directly on export.
     - **Solid / Chroma Key:** Composites foreground over any selected RGB hex color (default `#00FF00` / `#0000FF` / custom).
     - **Blur / Bokeh + Desaturate:** Separable two-pass weighted bokeh blur (`0..64 px`) + luma desaturation (`0..100%`) + dim (`0..100%`) on the inverse background region.
     - **Custom Image / Video Background:** Decodes/uploads replacement background frame (`Fit / Cover / Stretch / Pad`, loop/hold-last-frame) and alpha-blends foreground cleanly.
     - **Invert Mode:** Flips `alpha = 1.0 - alpha` (useful for removing a selected foreground object cleanly or previewing negative mattes).

---

## 5. Audio Pipeline (`s3_audio.c`)

- Probes all audio streams in source clip (and optional background replacement video).
- **Audio Modes:**
  1. `keep_source`: Remuxes original compressed audio packets directly (`AVCodecParameters` stream-copy) whenever container permits AND playback speed/trim hasn't altered timing; automatically re-encodes via `libswresample` -> AAC/Opus/PCM when container requires (e.g., WebM requires Opus/Vorbis, MOV ProRes uses PCM `pcm_s24le`).
  2. `use_bg_audio`: Uses audio from replacement background video (looped/trimmed to match primary duration).
  3. `mix_both`: `libavfilter amix` + per-track dB gain sliders (`source_gain_db`, `bg_gain_db`).
  4. `mute`: Omits audio stream cleanly (mandatory for GIF/PNG/EXR sequences).
