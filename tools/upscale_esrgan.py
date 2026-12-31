#!/usr/bin/env python3
"""Batch neural super-resolution for DOOM walls, flats, and sprites using realesrgan-ncnn-vulkan.

Preserves seamless wrapping via toroidal padding for flats and tiling walls,
prevents dark alpha fringes via RGB edge dilation before & after upscaling,
and restores crisp anti-aliased silhouettes on sprites and masked walls.
"""

import argparse
import json
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path
from typing import Dict, List, Set, Tuple

import numpy as np
from PIL import Image, ImageFilter


NON_TILING_PREFIXES = (
    "BIGDOOR",
    "DOOR1",
    "DOOR3",
    "EXITDOOR",
    "EXITSIGN",
    "SW1",
    "SW2",
    "COMPSTA",
    "COMPUTE",
    "PLANET",
    "AASTINKY",
)


def is_tiling_wall(name: str) -> bool:
    u = name.upper()
    if u.startswith("SKY"):
        return True
    return not any(u.startswith(p) for p in NON_TILING_PREFIXES)


def dilate_alpha_rgb(rgba: np.ndarray, passes: int = 4) -> np.ndarray:
    """Propagate opaque RGB values into alpha==0 pixels to prevent dark halos."""
    out = rgba.copy().astype(np.float32)
    mask = out[:, :, 3] > 0
    if mask.all() or not mask.any():
        return rgba
    h, w = mask.shape
    for _ in range(passes):
        acc = np.zeros((h, w, 3), dtype=np.float32)
        cnt = np.zeros((h, w), dtype=np.float32)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                if dx == 0 and dy == 0:
                    continue
                sm = np.roll(np.roll(mask, dy, axis=0), dx, axis=1)
                sc = np.roll(np.roll(out[:, :, :3], dy, axis=0), dx, axis=1)
                if dy == -1:
                    sm[-1, :] = False
                elif dy == 1:
                    sm[0, :] = False
                if dx == -1:
                    sm[:, -1] = False
                elif dx == 1:
                    sm[:, 0] = False
                acc[sm] += sc[sm]
                cnt[sm] += 1.0
        fill = (~mask) & (cnt > 0)
        if not fill.any():
            break
        out[fill, :3] = acc[fill] / cnt[fill, None]
        mask[fill] = True
    res = rgba.copy()
    res[:, :, :3] = np.clip(out[:, :, :3], 0, 255).astype(np.uint8)
    return res


def pad_rgb(rgb: np.ndarray, pad_x: int, pad_y: int, wrap_x: bool, wrap_y: bool) -> np.ndarray:
    h, w, _ = rgb.shape
    # Handle textures smaller than pad size cleanly by repeating
    arr = rgb
    if pad_x > 0:
        mode_x = "wrap" if wrap_x else "edge"
        arr = np.pad(arr, ((0, 0), (pad_x, pad_x), (0, 0)), mode=mode_x)
    if pad_y > 0:
        mode_y = "wrap" if wrap_y else "edge"
        arr = np.pad(arr, ((pad_y, pad_y), (0, 0), (0, 0)), mode=mode_y)
    return arr


def upscale_alpha_crisp(alpha_u8: np.ndarray, target_w: int, target_h: int) -> np.ndarray:
    """Upscale alpha smoothly with tightened edge ramp to preserve sharp silhouettes."""
    up = np.array(
        Image.fromarray(alpha_u8, mode="L").resize((target_w, target_h), Image.LANCZOS),
        dtype=np.float32,
    ) / 255.0
    # Smoothstep tighten around 0.45 so edges are crisp without harsh jaggies
    t = np.clip((up - 0.30) / 0.30, 0.0, 1.0)
    crisp = t * t * (3.0 - 2.0 * t)
    return np.clip(np.round(crisp * 255.0), 0, 255).astype(np.uint8)


def run_esrgan_dir(
    exe: Path,
    in_dir: Path,
    out_dir: Path,
    model: str,
    scale: int,
    gpu_id: int,
    tile_size: int = 0,
) -> None:
    out_dir.mkdir(parents=True, exist_ok=True)
    cmd = [
        str(exe),
        "-i",
        str(in_dir),
        "-o",
        str(out_dir),
        "-n",
        model,
        "-s",
        str(scale),
        "-g",
        str(gpu_id),
        "-f",
        "png",
    ]
    if tile_size > 0:
        cmd.extend(["-t", str(tile_size)])
    print(f"Running: {' '.join(cmd)}")
    proc = subprocess.run(cmd, cwd=str(exe.parent), capture_output=False)
    if proc.returncode != 0:
        raise RuntimeError(f"realesrgan-ncnn-vulkan exited with code {proc.returncode}")


def target_wall_size(orig_w: int, orig_h: int, max_dim: int = 512) -> Tuple[int, int]:
    tw, th = orig_w * 4, orig_h * 4
    m = max(tw, th)
    if m > max_dim:
        s = max_dim / float(m)
        tw = max(16, int(round(tw * s)))
        th = max(16, int(round(th * s)))
    return tw, th


def target_sprite_size(orig_w: int, orig_h: int, max_dim: int = 256) -> Tuple[int, int]:
    m = max(orig_w, orig_h)
    scale = 3 if m <= 64 else 2
    tw, th = orig_w * scale, orig_h * scale
    if max(tw, th) > max_dim:
        s = max_dim / float(max(tw, th))
        tw = max(4, int(round(tw * s)))
        th = max(4, int(round(th * s)))
    return tw, th


def main() -> int:
    parser = argparse.ArgumentParser(description="Batch neural upscale DOOM assets via Real-ESRGAN Vulkan")
    parser.add_argument("--exe", type=Path, required=True, help="Path to realesrgan-ncnn-vulkan.exe")
    parser.add_argument("--refs", type=Path, required=True, help="Output dir from extract_wad_textures.py")
    parser.add_argument("--out", type=Path, required=True, help="Output dir for upscaled PNGs")
    parser.add_argument("--ai-raw", type=Path, default=None, help="Skip textures already present in ai-raw")
    parser.add_argument("--model", type=str, default="realesrgan-x4plus")
    parser.add_argument("--sprite-model", type=str, default="realesrgan-x4plus")
    parser.add_argument("--gpu", type=int, default=0)
    parser.add_argument("--skip-walls", action="store_true")
    parser.add_argument("--skip-flats", action="store_true")
    parser.add_argument("--skip-sprites", action="store_true")
    parser.add_argument("--max-wall-dim", type=int, default=512)
    parser.add_argument("--flat-size", type=int, default=256)
    parser.add_argument("--max-sprite-dim", type=int, default=256)
    args = parser.parse_args()

    manifest = json.loads((args.refs / "manifest.json").read_text(encoding="utf-8"))

    ai_walls: Set[str] = set()
    ai_flats: Set[str] = set()
    if args.ai_raw and args.ai_raw.exists():
        wdir = args.ai_raw / "walls"
        fdir = args.ai_raw / "flats"
        if wdir.exists():
            ai_walls = {p.stem.upper() for p in wdir.iterdir() if p.is_file()}
        if fdir.exists():
            ai_flats = {p.stem.upper() for p in fdir.iterdir() if p.is_file()}
            if "NUKAGE1" in ai_flats:
                ai_flats.update({"NUKAGE2", "NUKAGE3"})

    with tempfile.TemporaryDirectory(prefix="doom_esrgan_") as tmp_root:
        tmp = Path(tmp_root)

        # ---------------- 1. WALLS ----------------
        if not args.skip_walls:
            in_dir = tmp / "walls_in"
            raw_out = tmp / "walls_raw"
            in_dir.mkdir(parents=True)
            final_walls = args.out / "walls"
            final_walls.mkdir(parents=True, exist_ok=True)
            wall_meta: Dict[str, dict] = {}
            for name, info in sorted(manifest["walls"].items()):
                u = name.upper()
                if u in ai_walls:
                    continue
                src_path = args.refs / "walls" / f"{name}.png"
                if not src_path.exists():
                    continue
                img = Image.open(src_path).convert("RGBA")
                arr = np.array(img)
                has_trans = bool(info.get("has_transparency", False))
                rgb = dilate_alpha_rgb(arr, passes=4)[:, :, :3] if has_trans else arr[:, :, :3]
                tiling = is_tiling_wall(name)
                pad = 16
                padded = pad_rgb(rgb, pad, pad, wrap_x=tiling, wrap_y=False)
                Image.fromarray(padded, mode="RGB").save(in_dir / f"{name}.png")
                wall_meta[name] = {
                    "orig_w": info["width"],
                    "orig_h": info["height"],
                    "pad": pad,
                    "has_trans": has_trans,
                    "alpha": arr[:, :, 3] if has_trans else None,
                }
            if wall_meta:
                print(f"[Walls] Upscaling {len(wall_meta)} textures with {args.model}...")
                run_esrgan_dir(args.exe, in_dir, raw_out, args.model, scale=4, gpu_id=args.gpu)
                for name, meta in wall_meta.items():
                    p = raw_out / f"{name}.png"
                    if not p.exists():
                        continue
                    up = np.array(Image.open(p).convert("RGB"))
                    cp = meta["pad"] * 4
                    cropped = up[cp : cp + meta["orig_h"] * 4, cp : cp + meta["orig_w"] * 4]
                    tw, th = target_wall_size(meta["orig_w"], meta["orig_h"], args.max_wall_dim)
                    rgb_img = Image.fromarray(cropped, mode="RGB")
                    if rgb_img.size != (tw, th):
                        rgb_img = rgb_img.resize((tw, th), Image.LANCZOS)
                    if meta["has_trans"] and meta["alpha"] is not None:
                        a_up = upscale_alpha_crisp(meta["alpha"], tw, th)
                        rgba_out = np.dstack([np.array(rgb_img), a_up])
                        rgba_out = dilate_alpha_rgb(rgba_out, passes=3)
                        Image.fromarray(rgba_out, mode="RGBA").save(final_walls / f"{name}.png", optimize=True)
                    else:
                        rgb_img.save(final_walls / f"{name}.png", optimize=True)
                print(f"[Walls] Saved {len(wall_meta)} neural-upscaled walls -> {final_walls}")

        # ---------------- 2. FLATS ----------------
        if not args.skip_flats:
            in_dir = tmp / "flats_in"
            raw_out = tmp / "flats_raw"
            in_dir.mkdir(parents=True)
            final_flats = args.out / "flats"
            final_flats.mkdir(parents=True, exist_ok=True)
            flat_names: List[str] = []
            pad = 16
            for name in sorted(manifest["flats"].keys()):
                u = name.upper()
                if u == "F_SKY1" or u in ai_flats:
                    continue
                src_path = args.refs / "flats" / f"{name}.png"
                if not src_path.exists():
                    continue
                arr = np.array(Image.open(src_path).convert("RGB"))
                padded = pad_rgb(arr, pad, pad, wrap_x=True, wrap_y=True)
                Image.fromarray(padded, mode="RGB").save(in_dir / f"{name}.png")
                flat_names.append(name)
            if flat_names:
                print(f"[Flats] Upscaling {len(flat_names)} seamless flats with {args.model}...")
                run_esrgan_dir(args.exe, in_dir, raw_out, args.model, scale=4, gpu_id=args.gpu)
                cp = pad * 4
                for name in flat_names:
                    p = raw_out / f"{name}.png"
                    if not p.exists():
                        continue
                    up = np.array(Image.open(p).convert("RGB"))
                    cropped = up[cp : cp + 256, cp : cp + 256]
                    img_out = Image.fromarray(cropped, mode="RGB")
                    if img_out.size != (args.flat_size, args.flat_size):
                        img_out = img_out.resize((args.flat_size, args.flat_size), Image.LANCZOS)
                    img_out.save(final_flats / f"{name}.png", optimize=True)
                print(f"[Flats] Saved {len(flat_names)} seamless neural-upscaled flats -> {final_flats}")

        # ---------------- 3. SPRITES ----------------
        if not args.skip_sprites and "sprites" in manifest:
            in_dir = tmp / "sprites_in"
            raw_out = tmp / "sprites_raw"
            in_dir.mkdir(parents=True)
            final_sprites = args.out / "sprites"
            final_sprites.mkdir(parents=True, exist_ok=True)
            sprite_meta: Dict[str, dict] = {}
            dilated_map: Dict[str, np.ndarray] = {}
            pad = 8
            for name, info in sorted(manifest["sprites"].items()):
                fname = info.get("file", f"{name}.png")
                src_path = args.refs / "sprites" / fname
                if not src_path.exists():
                    continue
                arr = np.array(Image.open(src_path).convert("RGBA"))
                h, w, _ = arr.shape
                if w < 2 or h < 2:
                    continue
                dilated = dilate_alpha_rgb(arr, passes=4)
                dilated_map[fname] = dilated[:, :, :3]
                padded = pad_rgb(dilated[:, :, :3], pad, pad, wrap_x=False, wrap_y=False)
                Image.fromarray(padded, mode="RGB").save(in_dir / fname)
                sprite_meta[fname] = {
                    "orig_w": w,
                    "orig_h": h,
                    "pad": pad,
                    "alpha": arr[:, :, 3],
                }
            if sprite_meta:
                print(f"[Sprites] Upscaling {len(sprite_meta)} sprites with {args.sprite_model}...")
                run_esrgan_dir(args.exe, in_dir, raw_out, args.sprite_model, scale=4, gpu_id=args.gpu)
                for fname, meta in sprite_meta.items():
                    p = raw_out / fname
                    if not p.exists():
                        continue
                    up = np.array(Image.open(p).convert("RGB"))
                    cp = meta["pad"] * 4
                    cropped = up[cp : cp + meta["orig_h"] * 4, cp : cp + meta["orig_w"] * 4]
                    tw, th = target_sprite_size(meta["orig_w"], meta["orig_h"], args.max_sprite_dim)
                    rgb_img = Image.fromarray(cropped, mode="RGB")
                    if rgb_img.size != (tw, th):
                        rgb_img = rgb_img.resize((tw, th), Image.LANCZOS)
                    # Recover crisp classic DOOM shading detail over neural output
                    ref_rgb = Image.fromarray(dilated_map[fname], mode="RGB").resize((tw, th), Image.BICUBIC)
                    ref_f = np.array(ref_rgb, dtype=np.float32)
                    blur_ref = np.array(ref_rgb.filter(ImageFilter.GaussianBlur(1.8)), dtype=np.float32)
                    hp = ref_f - blur_ref
                    blended = np.clip(np.array(rgb_img, dtype=np.float32) + hp * 0.50, 0, 255).astype(np.uint8)
                    rgb_img = Image.fromarray(blended, mode="RGB").filter(
                        ImageFilter.UnsharpMask(radius=0.9, percent=80, threshold=2)
                    )
                    a_up = upscale_alpha_crisp(meta["alpha"], tw, th)
                    rgba_out = np.dstack([np.array(rgb_img), a_up])
                    rgba_out = dilate_alpha_rgb(rgba_out, passes=3)
                    Image.fromarray(rgba_out, mode="RGBA").save(final_sprites / fname, optimize=True)
                print(f"[Sprites] Saved {len(sprite_meta)} neural-upscaled sprites -> {final_sprites}")

    return 0


if __name__ == "__main__":
    sys.exit(main())
