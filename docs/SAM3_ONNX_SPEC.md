# SAM 3 ONNX C API & 6 GB VRAM Inference Specification

> **Applies to:** `src/core/s3_sam3_ort.c`, `src/core/s3_tokenizer.c`, `src/core/s3_matting.c`, `tools/setup_models.py`

---

## 1. Execution Runtime & Provider Policy

- **SDK:** Official Microsoft `Microsoft.ML.OnnxRuntime.DirectML` C/C++ package (`onnxruntime_c_api.h`, `dml_provider_factory.h`).
- **Execution Provider Order:**
  1. **DirectML EP (`OrtSessionOptionsAppendExecutionProvider_DML`, device_id = 0):** Primary GPU backend on Windows — runs natively on the NVIDIA RTX 4050 via DirectX 12 without requiring a standalone CUDA Toolkit installation.
  2. **Optional CUDA EP (`--backend cuda`):** Dynamically loaded if user installs CUDA/cuDNN and drops in `onnxruntime_providers_cuda.dll`.
  3. **CPU Fallback:** Enabled automatically for lightweight ops (`Shape`, `NonZero`, tiny scalar heads) and emergency low-VRAM fallback.
- **Session Options for Low Overhead & VRAM Safety:**
  - `SetSessionGraphOptimizationLevel(ORT_ENABLE_ALL)`
  - `DisableMemPattern()` on DirectML (required by DML EP)
  - `SetSessionExecutionMode(ORT_SEQUENTIAL)` (required by DML EP)
  - `AddSessionConfigEntry("optimization.enable_gelu_approximation", "1")`
  - `AddSessionConfigEntry("optimization.enable_cast_chain_elimination", "1")`
  - `AddSessionConfigEntry("session.disable_prepacking", "0")`
  - `AddFreeDimensionOverrideByName("B", 1)` on `sam3_inst_decoder`
  - **Synchronized 3-Output `OrtIoBinding`:** Interactive visual tracking requests only `{ inst_embed, inst_feat_s0, inst_feat_s1 }` (skipping the unused 6 FPN/positional tensors) and keeps them resident on `"DML"` memory into `sam3_inst_decoder`, re-binding inputs/outputs and calling `SynchronizeBoundInputs` + `SynchronizeBoundOutputs` on every run to prevent DirectML cross-session async GPU races.
  - **Persistent Preprocessing & Smart Decoder Gating:** Reuses a single `SwsContext` (`SWS_FAST_BILINEAR`), pinned `img_in_tensor` (`chw_u8_buf`), 4096-entry sigmoid LUT, and gates `sam3_decoder_static` calls behind confidence/area-drift checks (`last_best_iou < 0.60f` or `3x` area change) rather than running both decoders on every frame.
  - **Overlapped Pipeline & Adaptive Keyframe Flow (`track_stride`):** Runs video decode/luma extraction on a background prefetch ring and LZ4 mask cache compression on an async writer thread, combining full SAM 3 keyframes (with ROI MAD cut detection + auto-bisection on `IoU < 0.62`) with bidirectional 3-level pyramid Lucas-Kanade optical-flow logit warping on intermediate frames.

---

## 2. SAM 3 Modular ONNX Subgraphs

SAM 3 splits open-vocabulary video concept segmentation and tracking into four decoupled ONNX graphs stored under `models/sam3_fp16/`:

| Subgraph File | Precision | Typical Input Tensors | Output Tensors | Run Frequency |
| :--- | :--- | :--- | :--- | :--- |
| `sam3_language_encoder.onnx` | FP16 | `input_ids [1, 32]` (`int64`), `attention_mask [1, 32]` (`int64`) | `text_features [1, 32, D]`, `text_mask [1, 32]` | Once per text prompt edit |
| `sam3_image_encoder.onnx` | FP16 | `pixel_values [1, 3, 1008, 1008]` (`float16`, ImageNet normalized) | Multi-scale FPN `vision_features_*`, `pos_encodings_*` | Once per video frame |
| `sam3_decoder.onnx` | FP16 | `vision_features`, `text_features`, `point_coords [1, N, 2]`, `point_labels [1, N]`, `box_coords [1, M, 4]` | `pred_masks [1, K, 252, 252]`, `pred_boxes [1, K, 4]`, `iou_scores [1, K]`, `presence_logits [1, K]`, `obj_tokens` | Keyframes & prompt updates |
| `sam3_memory_attention.onnx` | FP16 | Current `vision_features`, rolling memory bank `mem_keys/mem_vals [M_bank, ...]` | Conditioned `memory_features` -> fed to `sam3_decoder` / mask head | Each propagated video frame |

> **Preprocessing Contract:** Every source video frame (of ANY resolution `W x H`) is letterboxed proportionally into `1008 x 1008` with zero-padding, converted from RGB8 to planar NCHW `float16` normalized with `mean=[0.485, 0.456, 0.406]`, `std=[0.229, 0.224, 0.225]`. Normalized user prompt coordinates `[0..1]` are mapped through the exact same letterbox transform (`scale`, `pad_x`, `pad_y`) before inference, and output masks are un-letterboxed back to source aspect before disk caching.

---

## 3. Pure C11 Client-Side BPE Tokenizer (`s3_tokenizer.c`)

Because string tokenization cannot run inside ONNX graphs:
1. On model load, `s3_tokenizer.c` parses `models/sam3_fp16/tokenizer.json` using `cJSON`.
2. Implements Hugging Face Byte-Level BPE:
   - Lowercase / whitespace normalization + UTF-8 byte-to-unicode mapping table (`256` entries).
   - Regex-equivalent pre-tokenization split (`'s|'t|'re|'ve|'m|'ll|'d`, letters, digits, punctuation).
   - Greedy adjacent-pair BPE merge loop ranked by the `merges` hash map (`Fnv1a` open-addressing hash table in C11).
   - Token ID lookup (`vocab`) -> wrapped with `<|startoftext|>` (`bos_id`) and `<|endoftext|>` (`eos_id`), padded/truncated to fixed `SAM3_MAX_TOKENS = 32`.
3. Outputs `int64_t input_ids[32]` and `int64_t attention_mask[32]` ready for `OrtCreateTensorWithDataAsOrtValue`.

---

## 4. 6 GB VRAM Memory Bank & Tracking State Machine

Native PyTorch SAM 3 video tracking leaks/spikes past 6–8 GB VRAM when retaining unbounded frame memory. `s3_sam3_ort.c` prevents OOMs with strict buffer reuse:

1. **Fixed Ring Memory Bank (`M_bank <= 7`):**
   - Stores encoded memory embeddings (`mem_feat`, `mem_pos`, `obj_ptr`) for:
     - **Anchor Keyframe (slot 0):** Always pinned (the frame where the user gave explicit text/point/box prompts).
     - **Recent 6 Frames (slots 1..6):** Sliding FIFO window of recent tracked frames (`stride = 1` or `2` frames).
   - Pre-allocated GPU/pinned buffers are overwritten **in-place** per frame so DirectML never fragments VRAM across 10,000+ frames.
2. **Bidirectional Propagation:**
   - Suppose user places prompts on middle frame `F_k`:
     - Pass 1 initializes memory bank at `F_k` and propagates forward `F_k -> F_{N-1}`.
     - Pass 2 resets memory bank to the pinned `F_k` anchor and propagates backward `F_k -> F_0`.
   - If user adds a correction click at frame `F_c`:
     - `F_c` becomes a new pinned anchor keyframe; tracking re-propagates forward from `F_c` until the next anchor keyframe (or clip end) without discarding clean segments before `F_c`.
3. **VRAM Pressure Guard:**
   - Before starting tracking, query DXGI `IDXGIAdapter3::QueryVideoMemoryInfo` for current process VRAM budget and usage.
   - If available VRAM budget drops below `768 MB`, automatically shrink `M_bank` from `7` to `4` (or `3`) and flush idle D3D11 staging textures.

---

## 5. Optional Tier-2 AI Hair Matting (`s3_matting.c`)

When **AI Hair Matting** is enabled in Edge Refinement (for fine hair, translucent veil, or fur):
1. Generate a **3-class Trimap** from the upscaled SAM 3 mask probability `P`:
   - Definite Background (`0.0`): `P < 0.05` after morphological erosion of width `R_trimap`
   - Definite Foreground (`1.0`): `P > 0.95` after morphological erosion of width `R_trimap`
   - Unknown Band (`0.5`): Band of thickness `2 * R_trimap` along object contours
2. If Unknown Band area > 0, crop tight tile(s) (`512x512` padded/tiled if 4K) containing unknown boundary pixels and run `vitmatte_small_fp16.onnx` (or `modnet_fp16.onnx` fallback) via ORT DirectML.
3. Blend predicted soft alpha strictly inside the Unknown Band (`0.5` region) so interior solidity from SAM 3 is never eroded.
4. **VRAM Isolation:** During full export, if total VRAM > `4.5 GB`, pause/unload `sam3_image_encoder.onnx` (since masks are already cached on disk!) before loading `vitmatte_small_fp16.onnx`.

---

## 6. Model Provisioning & Verification (`tools/setup_models.py`)

Because SAM 3 weights are large (~1.5–3.0 GB) and Meta's base checkpoint may require Hugging Face authentication:
- `tools/setup_models.py` runs once outside the app runtime during setup:
  1. Checks `models/sam3_fp16/` for required ONNX subgraphs + `tokenizer.json` + SHA-256 manifest.
  2. Supports downloading pre-exported FP16 ONNX models (e.g., `wkentaro/sam3-onnx` / `vietanhdev/segment-anything-3-onnx-models` or custom mirror URL) OR exporting directly from a local PyTorch SAM 3 checkpoint (`--export-from-pt`) with `onnxslim` + FP16 conversion.
  3. Downloads optional `vitmatte_small_fp16.onnx` for Tier-2 hair matting.
  4. On first launch, `sam3bg_studio.exe` validates model presence & input/output tensor metadata, surfacing a clear setup status banner if models are not yet placed in `models/sam3_fp16/`.
