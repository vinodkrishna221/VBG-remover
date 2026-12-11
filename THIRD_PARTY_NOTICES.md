# Third-Party Software & Model Notices

**VBG-remover (SAM3 BG Studio)** integrates or downloads the following third-party libraries and model assets. All rights and terms remain with their respective copyright holders.

## 1. Runtime & Build Dependencies (`tools/bootstrap_deps.ps1`)

| Component | Version | License | Upstream Source |
| :--- | :--- | :--- | :--- |
| **FFmpeg (GyanD Full Shared Build)** | 9.1 | GNU GPLv3 (contains GPLv3 components) | https://github.com/GyanD/codexffmpeg |
| **SDL3** | 3.4.22 | zlib License | https://github.com/libsdl-org/SDL |
| **Microsoft ONNX Runtime (DirectML)** | 1.24.4 | MIT License | https://github.com/microsoft/onnxruntime |
| **Microsoft DirectML** | 1.15.4 | Microsoft Software License Terms (MIT headers) | https://www.nuget.org/packages/Microsoft.AI.DirectML |
| **Nuklear** | 4.12.8 | Public Domain / MIT | https://github.com/Immediate-Mode-UI/Nuklear |
| **cJSON** | 1.7.19 | MIT License | https://github.com/DaveGamble/cJSON |
| **LZ4** | 1.10.0 | BSD 2-Clause License | https://github.com/lz4/lz4 |

### Binary Distribution Notice (FFmpeg GPLv3)
Prebuilt portable release archives bundle the FFmpeg 9.1 full-shared runtime DLLs (`avcodec-63.dll`, `avdevice-63.dll`, `avfilter-12.dll`, `avformat-63.dll`, `avutil-61.dll`, `swresample-7.dll`, `swscale-10.dll`), which are distributed under the GNU General Public License v3.0 (`COPYING.FFmpeg-GPLv3.txt` in portable releases). Complete source code for VBG-remover is available at https://github.com/vinodkrishna221/VBG-remover.

## 2. AI Model Weights (`tools/setup_models.py`, Downloaded Separately)

Model weights are **not** bundled inside this repository or portable release binaries. When you run `tools/setup_models.py`, weights are downloaded directly from Hugging Face under their respective licenses:

| Model Asset | License | Upstream Repository |
| :--- | :--- | :--- |
| **SAM 3 FP16 ONNX Subgraphs** | Meta SAM License (Nov 19, 2025) | https://huggingface.co/krauthaufen/sam3-onnx-fp16 |
| **CLIP ViT-Large-Patch14 Tokenizer (`tokenizer.json`)** | MIT License | https://huggingface.co/openai/clip-vit-large-patch14 |
| **ViTMatte-Small ONNX (`vitmatte_small.onnx`, optional)** | Apache-2.0 / HuggingFace Xenova export | https://huggingface.co/Xenova/vitmatte-small-composition-1k |
