#!/usr/bin/env python3
"""
Provision and verify SAM 3 FP16 ONNX models, CLIP-BPE tokenizer.json,
and optional ViTMatte hair-matting weights into models/sam3_fp16/.
"""
import argparse
import hashlib
import json
import os
import sys
import urllib.request
from pathlib import Path

HF_SAM3_REPO = "https://huggingface.co/krauthaufen/sam3-onnx-fp16/resolve/main"
HF_CLIP_TOKENIZER_URL = (
    "https://huggingface.co/openai/clip-vit-large-patch14/resolve/main/tokenizer.json"
)
HF_VITMATTE_URL = (
    "https://huggingface.co/Xenova/vitmatte-small-composition-1k/resolve/main/onnx/model.onnx"
)

REQUIRED_SAM3_FILES = [
    "LICENSE",
    "sam3_image_encoder.onnx",
    "sam3_image_encoder.onnx.data",
    "sam3_image_encoder_inst.onnx",
    "sam3_inst_decoder.onnx",
    "sam3_decoder_static.onnx",
    "sam3_decoder_static.onnx.data",
    "sam3_decoder_exemplar.onnx",
    "sam3_decoder_exemplar.onnx.data",
    "sam3_language_encoder.onnx",
    "sam3_language_encoder.onnx.data",
]


def download_resumable(url: str, dest: Path) -> None:
    dest.parent.mkdir(parents=True, exist_ok=True)
    part = dest.with_suffix(dest.suffix + ".part")

    req_head = urllib.request.Request(url, method="HEAD", headers={"User-Agent": "SAM3BGStudio/1.0"})
    expected_size = None
    try:
        with urllib.request.urlopen(req_head, timeout=30) as resp:
            cl = resp.headers.get("Content-Length")
            if cl:
                expected_size = int(cl)
    except Exception:
        pass

    if dest.exists() and (expected_size is None or dest.stat().st_size == expected_size):
        print(f"[skip] {dest.name} ({dest.stat().st_size:,} bytes)")
        return

    existing = part.stat().st_size if part.exists() else 0
    headers = {"User-Agent": "SAM3BGStudio/1.0"}
    mode = "wb"
    if existing > 0 and expected_size and existing < expected_size:
        headers["Range"] = f"bytes={existing}-"
        mode = "ab"
        print(f"[resume] {dest.name} from {existing:,} / {expected_size:,} bytes")
    else:
        existing = 0
        print(f"[download] {url} -> {dest}")

    req = urllib.request.Request(url, headers=headers)
    with urllib.request.urlopen(req, timeout=120) as resp:
        total = expected_size or int(resp.headers.get("Content-Length", "0") or 0)
        done = existing
        chunk_size = 4 * 1024 * 1024
        with open(part, mode) as f:
            while True:
                buf = resp.read(chunk_size)
                if not buf:
                    break
                f.write(buf)
                done += len(buf)
                if total > 0:
                    pct = (done * 100.0) / total
                    print(f"\r  {dest.name}: {done // (1024 * 1024)} / {total // (1024 * 1024)} MB ({pct:.1f}%)", end="", flush=True)
        print()

    if expected_size and part.stat().st_size != expected_size:
        raise RuntimeError(f"Incomplete download for {dest.name}: got {part.stat().st_size}, expected {expected_size}")
    part.replace(dest)


def write_manifest(models_dir: Path) -> None:
    manifest = {"files": {}}
    for p in sorted(models_dir.iterdir()):
        if p.is_file() and p.name != "manifest.json" and not p.name.endswith(".part"):
            h = hashlib.sha256()
            with open(p, "rb") as f:
                while chunk := f.read(8 * 1024 * 1024):
                    h.update(chunk)
            manifest["files"][p.name] = {"bytes": p.stat().st_size, "sha256": h.hexdigest()}
    (models_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    print(f"[ok] Wrote {models_dir / 'manifest.json'}")


def verify_models(models_dir: Path) -> int:
    missing = [name for name in REQUIRED_SAM3_FILES + ["tokenizer.json"] if not (models_dir / name).is_file()]
    if missing:
        print("[missing]", ", ".join(missing))
        return 1
    print(f"[ok] All {len(REQUIRED_SAM3_FILES) + 1} required SAM 3 ONNX + tokenizer files present in {models_dir}")
    return 0


def main() -> int:
    parser = argparse.ArgumentParser(description="Setup SAM 3 FP16 ONNX models")
    parser.add_argument(
        "--models-dir",
        type=Path,
        default=Path(__file__).resolve().parent.parent / "models" / "sam3_fp16",
    )
    parser.add_argument("--core-only", action="store_true", help="Skip exemplar decoder to save ~65 MB")
    parser.add_argument("--with-matting", action="store_true", help="Also download ViTMatte-small ONNX")
    parser.add_argument("--verify-only", action="store_true", help="Check model files without downloading")
    args = parser.parse_args()

    if args.verify_only:
        return verify_models(args.models_dir)

    files = list(REQUIRED_SAM3_FILES)
    if args.core_only:
        files = [f for f in files if "exemplar" not in f]

    for fname in files:
        download_resumable(f"{HF_SAM3_REPO}/{fname}", args.models_dir / fname)

    download_resumable(HF_CLIP_TOKENIZER_URL, args.models_dir / "tokenizer.json")
    if args.with_matting:
        download_resumable(HF_VITMATTE_URL, args.models_dir / "vitmatte_small.onnx")

    write_manifest(args.models_dir)
    return verify_models(args.models_dir)


if __name__ == "__main__":
    sys.exit(main())
