#!/usr/bin/env python3
"""Build a GLES3 HD + PBR texture pack from WAD references and AI-generated hero albedo PNGs.

Outputs under <out_dir>:
  walls/<NAME>.png        (4x WAD size capped at 512px max dimension, RGBA/RGB PNG)
  walls/<NAME>_n.png      (50% linear res tangent-space normal map RGB PNG)
  walls/<NAME>_orm.png    (50% linear res packed R=AO, G=Roughness, B=Metallic, A=Emissive RGBA PNG)
  flats/<NAME>.png        (256x256 RGB PNG)
  flats/<NAME>_n.png      (128x128 normal map RGB PNG)
  flats/<NAME>_orm.png    (128x128 packed ORM RGBA PNG)
  pack_manifest.json      (stats, sources, dimensions)
"""

import argparse
import json
import sys
from pathlib import Path
from typing import Dict, Set, Tuple

import numpy as np
from PIL import Image, ImageFilter
from scipy.ndimage import gaussian_filter


# Non-tiling walls: do NOT apply horizontal wrap cross-fade.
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

METAL_KEYWORDS = (
    "METAL",
    "STAR",
    "DOOR",
    "SHAWN",
    "SUPPORT",
    "PLAT",
    "PIPE",
    "TEK",
    "COMP",
    "GRAY",
    "FLAT20",
    "FLAT22",
    "FLAT23",
    "FLOOR0_",
    "FLOOR4_8",
    "FLOOR5_1",
    "CEIL5_1",
    "STEP",
)
LIQUID_KEYWORDS = ("NUKAGE", "LAVA", "SLIME", "BLOOD", "FWATER", "SLADRIP")
EMISSIVE_KEYWORDS = ("TLITE", "LITE", "COMP", "COMPUTE", "EXITSIGN", "SW2", "FIRE", "NUKAGE")


def is_tiling_wall(name: str) -> bool:
    u = name.upper()
    if u.startswith("SKY"):
        return True
    for p in NON_TILING_PREFIXES:
        if u.startswith(p):
            return False
    return True


def dilate_alpha_rgb(rgba: np.ndarray, passes: int = 4) -> np.ndarray:
    """Propagate RGB values from opaque pixels into alpha==0 pixels to prevent dark fringes."""
    out = rgba.copy().astype(np.float32)
    mask = out[:, :, 3] > 0
    if mask.all() or not mask.any():
        return rgba
    for _ in range(passes):
        new_rgb = out[:, :, :3].copy()
        new_mask = mask.copy()
        h, w = mask.shape
        acc = np.zeros((h, w, 3), dtype=np.float32)
        cnt = np.zeros((h, w), dtype=np.float32)
        for dy in (-1, 0, 1):
            for dx in (-1, 0, 1):
                if dx == 0 and dy == 0:
                    continue
                sm = np.roll(np.roll(mask, dy, axis=0), dx, axis=1)
                sc = np.roll(np.roll(out[:, :, :3], dy, axis=0), dx, axis=1)
                # zero out wrapped borders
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
        new_rgb[fill] = acc[fill] / cnt[fill, None]
        new_mask[fill] = True
        out[:, :, :3] = new_rgb
        mask = new_mask
    res = rgba.copy()
    res[:, :, :3] = np.clip(out[:, :, :3], 0, 255).astype(np.uint8)
    return res


def harmonize_color(ai_rgb: np.ndarray, ref_rgb: np.ndarray, ref_alpha: np.ndarray | None = None, strength: float = 0.55) -> np.ndarray:
    """Gently harmonize AI texture mean & std per channel toward WAD reference."""
    ai_f = ai_rgb.astype(np.float32)
    ref_f = ref_rgb.astype(np.float32)
    if ref_alpha is not None:
        valid = ref_alpha > 127
        if valid.sum() < 16:
            return ai_rgb
        ref_mean = ref_f[valid].mean(axis=0)
        ref_std = ref_f[valid].std(axis=0) + 1e-3
    else:
        ref_mean = ref_f.mean(axis=(0, 1))
        ref_std = ref_f.std(axis=(0, 1)) + 1e-3

    ai_mean = ai_f.mean(axis=(0, 1))
    ai_std = ai_f.std(axis=(0, 1)) + 1e-3
    # Soft gain clamping so we never wash out or blow out contrast
    gain = np.clip(ref_std / ai_std, 0.72, 1.38)
    shifted = (ai_f - ai_mean) * (1.0 + (gain - 1.0) * strength) + (ai_mean * (1.0 - strength) + ref_mean * strength)
    return np.clip(shifted, 0, 255).astype(np.uint8)


def make_seamless_axis(arr: np.ndarray, axis: int, blend_px: int) -> np.ndarray:
    """Cosine-feathered toroidal cross-fade along one axis (0=vertical, 1=horizontal)."""
    n = arr.shape[axis]
    b = min(blend_px, n // 4)
    if b < 2:
        return arr
    # Roll by half so the original seam moves to the center, then blend a clean copy?
    # Better: classic mirrored/half-roll overlap blend keeping image framing centered.
    f = arr.astype(np.float32)
    half = n // 2
    rolled = np.roll(f, half, axis=axis)
    # Build smooth weight: 1 near edges (use rolled seamlessly), 0 in center (keep original hero framing)
    idx = np.arange(n, dtype=np.float32)
    dist_edge = np.minimum(idx, n - 1 - idx)
    t = np.clip(dist_edge / float(b), 0.0, 1.0)
    # cosine ramp: 1 at edge, 0 at dist >= b
    w = 0.5 * (1.0 + np.cos(np.pi * t))
    if axis == 0:
        w = w[:, None, None]
    else:
        w = w[None, :, None]
    # Blend only a subtle seam transition between edge and wrapped edge
    out = f * (1.0 - w * 0.5) + rolled * (w * 0.5)
    # Enforce exact boundary continuity on the outermost pair via half-mean
    if axis == 0:
        edge_avg = 0.5 * (out[0] + out[-1])
        out[0] = edge_avg
        out[-1] = edge_avg
    else:
        edge_avg = 0.5 * (out[:, 0] + out[:, -1])
        out[:, 0] = edge_avg
        out[:, -1] = edge_avg
    return np.clip(out, 0, 255).astype(np.uint8)


def make_seamless_flat(rgb: np.ndarray, blend_px: int = 16) -> np.ndarray:
    out = make_seamless_axis(rgb, axis=1, blend_px=blend_px)
    out = make_seamless_axis(out, axis=0, blend_px=blend_px)
    return out


def synthesize_nukage_frame(base_rgb: np.ndarray, phase: float) -> np.ndarray:
    """Create a seamlessly looping swirled animation frame from NUKAGE1."""
    h, w, _ = base_rgb.shape
    yy, xx = np.mgrid[0:h, 0:w].astype(np.float32)
    amp = 7.5
    dx = amp * np.sin(2.0 * np.pi * (yy / h + phase)) + 3.0 * np.cos(2.0 * np.pi * (xx / w * 2.0 - phase))
    dy = amp * np.cos(2.0 * np.pi * (xx / w + phase)) + 3.0 * np.sin(2.0 * np.pi * (yy / h * 2.0 + phase))
    sx = np.mod(np.floor(xx + dx).astype(np.int32), w)
    sy = np.mod(np.floor(yy + dy).astype(np.int32), h)
    warped = base_rgb[sy, sx].astype(np.float32)
    # Subtle animated brightness pulse on toxic green veins
    lum = warped[:, :, 1] / 255.0
    pulse = 1.0 + 0.08 * np.sin(2.0 * np.pi * phase + lum * 4.0)
    warped[:, :, 1] = np.clip(warped[:, :, 1] * pulse, 0, 255)
    return warped.astype(np.uint8)


def upscale_wad_fallback(img: Image.Image, target_w: int, target_h: int) -> Image.Image:
    """Multi-scale edge-preserving 4x upscale for non-hero textures."""
    if img.mode == "RGBA":
        arr = np.array(img)
        rgb = Image.fromarray(dilate_alpha_rgb(arr)[:, :, :3], mode="RGB")
        alpha = Image.fromarray(arr[:, :, 3], mode="L")
        up_rgb = rgb.resize((target_w, target_h), Image.BICUBIC)
        up_rgb = up_rgb.filter(ImageFilter.UnsharpMask(radius=1.1, percent=135, threshold=3))
        # Keep crisp alpha cutout for grates/fences
        up_alpha = alpha.resize((target_w, target_h), Image.BICUBIC)
        a_np = np.where(np.array(up_alpha) >= 120, 255, 0).astype(np.uint8)
        out = np.dstack([np.array(up_rgb), a_np])
        return Image.fromarray(dilate_alpha_rgb(out, passes=3), mode="RGBA")
    else:
        up = img.resize((target_w, target_h), Image.BICUBIC)
        up = up.filter(ImageFilter.UnsharpMask(radius=1.1, percent=135, threshold=3))
        return up


def target_wall_size(orig_w: int, orig_h: int, max_dim: int = 512) -> Tuple[int, int]:
    tw, th = orig_w * 4, orig_h * 4
    m = max(tw, th)
    if m > max_dim:
        scale = max_dim / float(m)
        tw = max(16, int(round(tw * scale)))
        th = max(16, int(round(th * scale)))
    return tw, th


def synthesize_normal_and_orm(
    name: str, rgb: np.ndarray, out_w: int, out_h: int, wrap_x: bool, wrap_y: bool, strength: float = 2.6
) -> Tuple[Image.Image, Image.Image]:
    """Generate tangent-space normal map RGB8 and packed ORM RGBA8 (AO, Roughness, Metallic, Emissive)."""
    u = name.upper()
    # Resize albedo to PBR map resolution (50% linear res)
    small = np.array(
        Image.fromarray(rgb, mode="RGB").resize((out_w, out_h), Image.LANCZOS),
        dtype=np.float32,
    ) / 255.0

    # 3-octave multi-scale heightfield: fine micro-grain + medium bevels + macro panel/brick depth
    lum = 0.299 * small[:, :, 0] + 0.587 * small[:, :, 1] + 0.114 * small[:, :, 2]
    mode_x = "wrap" if wrap_x else "nearest"
    mode_y = "wrap" if wrap_y else "nearest"
    blur_fine = gaussian_filter(lum, sigma=0.65, mode=(mode_y, mode_x))
    blur_mid = gaussian_filter(lum, sigma=1.8, mode=(mode_y, mode_x))
    blur_macro = gaussian_filter(lum, sigma=4.0, mode=(mode_y, mode_x))

    def shift(a: np.ndarray, dy: int, dx: int) -> np.ndarray:
        res = a
        if dy != 0:
            if wrap_y:
                res = np.roll(res, dy, axis=0)
            else:
                res = np.roll(res, dy, axis=0)
                if dy > 0:
                    res[:dy, :] = a[0:1, :]
                else:
                    res[dy:, :] = a[-1:, :]
        tmp = res
        if dx != 0:
            if wrap_x:
                res = np.roll(tmp, dx, axis=1)
            else:
                res = np.roll(tmp, dx, axis=1)
                if dx > 0:
                    res[:, :dx] = tmp[:, 0:1]
                else:
                    res[:, dx:] = tmp[:, -1:]
        return res

    def scharr_grad(field: np.ndarray) -> Tuple[np.ndarray, np.ndarray]:
        tl = shift(field, 1, 1)
        tc = shift(field, 1, 0)
        tr = shift(field, 1, -1)
        ml = shift(field, 0, 1)
        mr = shift(field, 0, -1)
        bl = shift(field, -1, 1)
        bc = shift(field, -1, 0)
        br = shift(field, -1, -1)
        gx_f = ((3.0 * tr + 10.0 * mr + 3.0 * br) - (3.0 * tl + 10.0 * ml + 3.0 * bl)) / 16.0
        gy_f = ((3.0 * bl + 10.0 * bc + 3.0 * br) - (3.0 * tl + 10.0 * tc + 3.0 * tr)) / 16.0
        return gx_f, gy_f

    gx1, gy1 = scharr_grad(lum)
    gx2, gy2 = scharr_grad(blur_fine)
    gx3, gy3 = scharr_grad(blur_mid)
    gx = 0.42 * gx1 + 0.34 * gx2 + 0.24 * gx3
    gy = 0.42 * gy1 + 0.34 * gy2 + 0.24 * gy3

    nx = -gx * strength
    ny = gy * strength
    nz = np.ones_like(nx)
    inv_len = 1.0 / np.sqrt(nx * nx + ny * ny + nz * nz + 1e-8)
    n_rgb = np.stack(
        [
            (nx * inv_len * 0.5 + 0.5) * 255.0,
            (ny * inv_len * 0.5 + 0.5) * 255.0,
            (nz * inv_len * 0.5 + 0.5) * 255.0,
        ],
        axis=2,
    )
    normal_img = Image.fromarray(np.clip(n_rgb, 0, 255).astype(np.uint8), mode="RGB")

    # Sharper multi-scale crevice AO (drives both ambient occlusion and parallax bump offset)
    concavity_mid = blur_mid - lum
    concavity_macro = blur_macro - blur_fine
    ao = np.clip(1.0 - concavity_mid * 1.65 - concavity_macro * 0.85, 0.28, 1.0)

    # Material heuristics for Roughness, Metallic, Emissive
    is_liquid = any(k in u for k in LIQUID_KEYWORDS)
    is_metal = any(k in u for k in METAL_KEYWORDS)
    has_emissive = any(k in u for k in EMISSIVE_KEYWORDS)

    if is_liquid:
        rough = np.full_like(lum, 0.16)
        metal = np.full_like(lum, 0.05)
    elif is_metal:
        rough = np.clip(0.32 + (1.0 - lum) * 0.25, 0.22, 0.70)
        metal = np.clip(0.55 + lum * 0.22, 0.30, 0.85)
    else:
        rough = np.clip(0.74 + (1.0 - lum) * 0.18, 0.55, 0.96)
        metal = np.zeros_like(lum)

    emissive = np.zeros_like(lum)
    if has_emissive:
        r, g, b = small[:, :, 0], small[:, :, 1], small[:, :, 2]
        sat = np.maximum(np.maximum(r, g), b) - np.minimum(np.minimum(r, g), b)
        if "NUKAGE" in u or "SLADRIP" in u:
            mask = np.clip((g - 0.30) * 2.2, 0.0, 1.0) * np.clip((g - r * 0.75) * 2.5, 0.0, 1.0)
            emissive = np.maximum(mask, 0.18)
        elif "LAVA" in u or "FIRE" in u:
            emissive = np.clip((r - 0.38) * 2.2, 0.0, 1.0)
        elif "TLITE" in u or "LITE" in u or "EXITSIGN" in u:
            emissive = np.clip((lum - 0.62) * 3.0, 0.0, 1.0)
        elif "COMP" in u or "COMPUTE" in u or "SW2" in u:
            # Glowing CRTs, buttons, green/red/blue LEDs
            bright_col = np.clip((sat - 0.22) * 2.6, 0.0, 1.0) * np.clip((lum - 0.25) * 2.0, 0.0, 1.0)
            very_bright = np.clip((lum - 0.72) * 3.2, 0.0, 1.0)
            emissive = np.maximum(bright_col, very_bright)

    orm = np.stack(
        [
            ao * 255.0,
            rough * 255.0,
            metal * 255.0,
            emissive * 255.0,
        ],
        axis=2,
    )
    orm_img = Image.fromarray(np.clip(orm, 0, 255).astype(np.uint8), mode="RGBA")
    return normal_img, orm_img


def dir_size_bytes(path: Path) -> int:
    return sum(f.stat().st_size for f in path.rglob("*") if f.is_file())


def main() -> int:
    parser = argparse.ArgumentParser(description="Build GLES3 HD+PBR texture pack")
    parser.add_argument("--refs", type=Path, required=True, help="Output dir from extract_wad_textures.py")
    parser.add_argument("--ai-raw", type=Path, required=False, help="Dir containing walls/ and flats/ AI hero PNGs")
    parser.add_argument("--esrgan", type=Path, required=False, help="Dir containing Real-ESRGAN or diffusion walls/, flats/, sprites/ PNGs")
    parser.add_argument("--no-grit", action="store_true", help="Skip raw WAD high-pass grit blend (use for diffusion outputs like SD1.5/Qwen2.1)")
    parser.add_argument("--source-label", type=str, default="esrgan", help="Manifest source label for --esrgan inputs")
    parser.add_argument("--out", type=Path, required=True, help="Destination texpack dir")
    parser.add_argument("--max-wall-dim", type=int, default=512)
    parser.add_argument("--flat-size", type=int, default=256)
    parser.add_argument("--only-missing", action="store_true")
    args = parser.parse_args()

    manifest = json.loads((args.refs / "manifest.json").read_text(encoding="utf-8"))
    out_walls = args.out / "walls"
    out_flats = args.out / "flats"
    out_sprites = args.out / "sprites"
    out_walls.mkdir(parents=True, exist_ok=True)
    out_flats.mkdir(parents=True, exist_ok=True)

    ai_walls: Dict[str, Path] = {}
    ai_flats: Dict[str, Path] = {}
    if args.ai_raw and args.ai_raw.exists():
        for p in (args.ai_raw / "walls").glob("*.*") if (args.ai_raw / "walls").exists() else []:
            if p.suffix.lower() in (".png", ".jpg", ".jpeg", ".webp"):
                ai_walls[p.stem.upper()] = p
        for p in (args.ai_raw / "flats").glob("*.*") if (args.ai_raw / "flats").exists() else []:
            if p.suffix.lower() in (".png", ".jpg", ".jpeg", ".webp"):
                ai_flats[p.stem.upper()] = p

    esr_walls: Dict[str, Path] = {}
    esr_flats: Dict[str, Path] = {}
    esr_sprites: Dict[str, Path] = {}
    if args.esrgan and args.esrgan.exists():
        for p in (args.esrgan / "walls").glob("*.png") if (args.esrgan / "walls").exists() else []:
            esr_walls[p.stem.upper()] = p
        for p in (args.esrgan / "flats").glob("*.png") if (args.esrgan / "flats").exists() else []:
            esr_flats[p.stem.upper()] = p
        for p in (args.esrgan / "sprites").glob("*.png") if (args.esrgan / "sprites").exists() else []:
            esr_sprites[p.stem.upper()] = p

    pack_manifest = {
        "ai_walls": [],
        "ai_flats": [],
        "esrgan_walls": 0,
        "esrgan_flats": 0,
        "esrgan_sprites": 0,
        "upscaled_walls": 0,
        "upscaled_flats": 0,
        "walls": {},
        "flats": {},
        "sprites": {},
    }

    # --- Process Walls ---
    for name, info in sorted(manifest["walls"].items()):
        ref_path = args.refs / "walls" / f"{name}.png"
        if not ref_path.exists():
            continue
        is_sky = name.upper().startswith("SKY")
        if is_sky:
            tw, th = 1024, 512
        else:
            tw, th = target_wall_size(info["width"], info["height"], max_dim=args.max_wall_dim)

        dst_albedo = out_walls / f"{name}.png"
        dst_n = out_walls / f"{name}_n.png"
        dst_orm = out_walls / f"{name}_orm.png"

        ref_img = Image.open(ref_path).convert("RGBA")
        ref_arr = np.array(ref_img)
        has_trans = bool(info.get("has_transparency", False))
        tiling = is_tiling_wall(name)

        use_ai = name.upper() in ai_walls and (is_sky or not has_trans)
        use_esrgan = (not use_ai) and (name.upper() in esr_walls)
        source_tag = "wad_4x"
        if use_ai:
            ai_img = Image.open(ai_walls[name.upper()]).convert("RGB")
            ai_resized = np.array(ai_img.resize((tw, th), Image.LANCZOS))
            if not is_sky:
                ref_rgb_r = np.array(ref_img.convert("RGB").resize((tw, th), Image.NEAREST))
                ai_resized = harmonize_color(ai_resized, ref_rgb_r, strength=0.45)
            else:
                ref_rgb_r = np.array(ref_img.convert("RGB").resize((tw, th), Image.NEAREST))
                ref_a_r = np.array(ref_img.getchannel("A").resize((tw, th), Image.NEAREST))
                ai_resized = harmonize_color(ai_resized, ref_rgb_r, ref_alpha=ref_a_r, strength=0.20)
            if tiling:
                ai_resized = make_seamless_axis(ai_resized, axis=1, blend_px=max(12, tw // 16))
            final_img = Image.fromarray(ai_resized, mode="RGB")
            rgb_for_pbr = ai_resized
            pack_manifest["ai_walls"].append(name)
            source_tag = "ai"
        elif use_esrgan:
            esr_img = Image.open(esr_walls[name.upper()])
            if has_trans:
                esr_img = esr_img.convert("RGBA")
                if esr_img.size != (tw, th):
                    esr_img = esr_img.resize((tw, th), Image.LANCZOS)
                final_img = Image.fromarray(dilate_alpha_rgb(np.array(esr_img), passes=2), mode="RGBA")
                rgb_for_pbr = np.array(final_img)[:, :, :3]
            else:
                esr_img = esr_img.convert("RGB")
                if esr_img.size != (tw, th):
                    esr_img = esr_img.resize((tw, th), Image.LANCZOS)
                if args.no_grit:
                    final_img = esr_img
                else:
                    # Subtle high-frequency grit recovery from original WAD prevents waxy smoothing
                    ref_rgb_r = ref_img.convert("RGB").resize((tw, th), Image.BICUBIC)
                    hp = np.array(ref_rgb_r, dtype=np.float32) - np.array(
                        ref_rgb_r.filter(ImageFilter.GaussianBlur(2.0)), dtype=np.float32
                    )
                    blended = np.clip(np.array(esr_img, dtype=np.float32) + hp * 0.35, 0, 255).astype(np.uint8)
                    final_img = Image.fromarray(blended, mode="RGB").filter(
                        ImageFilter.UnsharpMask(radius=0.9, percent=70, threshold=2)
                    )
                rgb_for_pbr = np.array(final_img)
            pack_manifest["esrgan_walls"] += 1
            source_tag = args.source_label
        else:
            if has_trans:
                final_img = upscale_wad_fallback(ref_img, tw, th)
                rgb_for_pbr = np.array(final_img)[:, :, :3]
            else:
                final_img = upscale_wad_fallback(ref_img.convert("RGB"), tw, th)
                rgb_for_pbr = np.array(final_img)
            pack_manifest["upscaled_walls"] += 1

        final_img.save(dst_albedo, optimize=True)
        if not is_sky:
            pw = max(32, tw // 2)
            ph = max(32, th // 2)
            norm_img, orm_img = synthesize_normal_and_orm(
                name, rgb_for_pbr, pw, ph, wrap_x=tiling, wrap_y=False,
                strength=3.1 if use_ai else (2.8 if use_esrgan else 2.2)
            )
            norm_img.save(dst_n, optimize=True)
            orm_img.save(dst_orm, optimize=True)

        pack_manifest["walls"][name] = {
            "width": tw,
            "height": th,
            "orig_width": info["width"],
            "orig_height": info["height"],
            "source": source_tag,
            "has_transparency": has_trans,
        }

    # --- Process Flats ---
    nukage_ai_base: np.ndarray | None = None
    if "NUKAGE1" in ai_flats:
        nuk_img = Image.open(ai_flats["NUKAGE1"]).convert("RGB").resize((args.flat_size, args.flat_size), Image.LANCZOS)
        nuk_arr = np.array(nuk_img)
        ref_nuk = np.array(Image.open(args.refs / "flats" / "NUKAGE1.png").convert("RGB").resize((args.flat_size, args.flat_size), Image.NEAREST))
        nuk_arr = harmonize_color(nuk_arr, ref_nuk, strength=0.35)
        nukage_ai_base = make_seamless_flat(nuk_arr, blend_px=20)

    for name in sorted(manifest["flats"].keys()):
        if name.upper() == "F_SKY1":
            continue
        ref_path = args.refs / "flats" / f"{name}.png"
        if not ref_path.exists():
            continue
        fs = args.flat_size
        dst_albedo = out_flats / f"{name}.png"
        dst_n = out_flats / f"{name}_n.png"
        dst_orm = out_flats / f"{name}_orm.png"

        ref_img = Image.open(ref_path).convert("RGB")
        use_ai = False
        use_esrgan = False
        source_tag = "wad_4x"
        if name.upper() in ("NUKAGE1", "NUKAGE2", "NUKAGE3") and nukage_ai_base is not None:
            phase_map = {"NUKAGE1": 0.0, "NUKAGE2": 1.0 / 3.0, "NUKAGE3": 2.0 / 3.0}
            arr = synthesize_nukage_frame(nukage_ai_base, phase_map[name.upper()])
            final_img = Image.fromarray(arr, mode="RGB")
            use_ai = True
            source_tag = "ai"
        elif name.upper() in ai_flats:
            ai_img = Image.open(ai_flats[name.upper()]).convert("RGB")
            arr = np.array(ai_img.resize((fs, fs), Image.LANCZOS))
            ref_r = np.array(ref_img.resize((fs, fs), Image.NEAREST))
            arr = harmonize_color(arr, ref_r, strength=0.45)
            arr = make_seamless_flat(arr, blend_px=18)
            final_img = Image.fromarray(arr, mode="RGB")
            use_ai = True
            source_tag = "ai"
        elif name.upper() in esr_flats:
            esr_img = Image.open(esr_flats[name.upper()]).convert("RGB")
            if esr_img.size != (fs, fs):
                esr_img = esr_img.resize((fs, fs), Image.LANCZOS)
            if args.no_grit:
                final_img = esr_img
            else:
                ref_rgb_r = ref_img.resize((fs, fs), Image.BICUBIC)
                hp = np.array(ref_rgb_r, dtype=np.float32) - np.array(
                    ref_rgb_r.filter(ImageFilter.GaussianBlur(2.0)), dtype=np.float32
                )
                arr = np.clip(np.array(esr_img, dtype=np.float32) + hp * 0.35, 0, 255).astype(np.uint8)
                final_img = Image.fromarray(arr, mode="RGB").filter(
                    ImageFilter.UnsharpMask(radius=0.9, percent=70, threshold=2)
                )
            arr = np.array(final_img)
            use_esrgan = True
            source_tag = args.source_label
        else:
            final_img = upscale_wad_fallback(ref_img, fs, fs)
            arr = np.array(final_img)

        if use_ai:
            pack_manifest["ai_flats"].append(name)
        elif use_esrgan:
            pack_manifest["esrgan_flats"] += 1
        else:
            pack_manifest["upscaled_flats"] += 1

        final_img.save(dst_albedo, optimize=True)
        pfs = max(32, fs // 2)
        norm_img, orm_img = synthesize_normal_and_orm(
            name, arr, pfs, pfs, wrap_x=True, wrap_y=True,
            strength=3.0 if use_ai else (2.6 if use_esrgan else 2.0)
        )
        norm_img.save(dst_n, optimize=True)
        orm_img.save(dst_orm, optimize=True)
        pack_manifest["flats"][name] = {
            "width": fs,
            "height": fs,
            "source": source_tag,
        }

    # --- Process Sprites (from Real-ESRGAN if present) ---
    if esr_sprites and "sprites" in manifest:
        out_sprites.mkdir(parents=True, exist_ok=True)
        for name, info in sorted(manifest["sprites"].items()):
            fname = info.get("file", f"{name}.png")
            stem_u = Path(fname).stem.upper()
            src_p = esr_sprites.get(stem_u)
            if not src_p:
                continue
            sp_img = Image.open(src_p).convert("RGBA")
            sp_img.save(out_sprites / fname, optimize=True)
            pack_manifest["esrgan_sprites"] += 1
            pack_manifest["sprites"][name] = {
                "width": sp_img.width,
                "height": sp_img.height,
                "orig_width": info["width"],
                "orig_height": info["height"],
                "source": "esrgan",
            }

    total_bytes = dir_size_bytes(args.out)
    pack_manifest["total_bytes"] = total_bytes
    (args.out / "pack_manifest.json").write_text(json.dumps(pack_manifest, indent=2), encoding="utf-8")
    print(
        f"Built texpack -> {args.out}: "
        f"AI walls={len(pack_manifest['ai_walls'])}, ESRGAN walls={pack_manifest['esrgan_walls']}, "
        f"WAD walls={pack_manifest['upscaled_walls']}, "
        f"AI flats={len(pack_manifest['ai_flats'])}, ESRGAN flats={pack_manifest['esrgan_flats']}, "
        f"WAD flats={pack_manifest['upscaled_flats']}, "
        f"ESRGAN sprites={pack_manifest['esrgan_sprites']}, "
        f"total size={total_bytes / (1024 * 1024):.2f} MiB"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
