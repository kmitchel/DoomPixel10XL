#!/usr/bin/env python3
"""Remaster DOOM Episode 1 walls, flats, and sprites on slaveone-arch (RTX 3050 6GB).

Uses /home/kmitchel/projects/ssx_remaster/engine.py (read-only import, never modified):
  - Tier 1 (Hero doors/consoles): Qwen-Image 2.1 Turbo (qwen21_only)
  - Tier 2 (Walls & seamless flats): SD 1.5 + ControlNet Canny + circular Conv2d/VAE (sd15_only)
  - Tier 3 (Sprites & weapons + masked walls): 4xNomosWebPhoto_RealPLKSR SR (sr_only) + crisp SR alpha

Handles DOOM 0..255 alpha natively (never clamps to PS2 0..128 alpha).
"""

from __future__ import annotations

import argparse
import json
import sys
import tempfile
import time
from pathlib import Path
from typing import Dict, List, Set, Tuple

import numpy as np
from PIL import Image

SSX_ROOT = "/home/kmitchel/projects/ssx_remaster"
if SSX_ROOT not in sys.path:
    sys.path.insert(0, SSX_ROOT)

from engine import DEFAULT_MODELS, RemasterEngine, RemasterJob, dilate_cutout_rgb


AI_HERO_WALLS = {
    "STARTAN2", "BROWN1", "BROWN96", "BROWNGRN", "STONE",
    "STARG3", "TEKWALL1", "BIGDOOR2", "SKY1",
}
AI_HERO_FLATS = {"FLOOR4_8", "NUKAGE1", "NUKAGE2", "NUKAGE3", "F_SKY1"}

TIER1_QWEN_WALLS = {
    "BIGDOOR1", "BIGDOOR4", "DOOR1", "DOOR3", "EXITDOOR", "EXITSIGN",
    "COMPTALL", "COMPSTA1", "COMPSTA2", "COMPUTE1", "COMPUTE2", "COMPUTE3",
    "PLANET1", "SW1COMP", "SW2COMP", "SW1EXIT", "SW2EXIT",
}

NON_TILING_PREFIXES = (
    "BIGDOOR", "DOOR1", "DOOR3", "EXITDOOR", "EXITSIGN",
    "SW1", "SW2", "COMPSTA", "COMPUTE", "PLANET", "AASTINKY",
)

NEG_PROMPT = (
    "blurry, watercolor, cartoon, anime, oil painting, plastic, lowres, jpeg artifacts, "
    "oversaturated, perspective distortion, harsh directional cast shadows, text, watermark, signature, border"
)


def is_tiling_wall(name: str) -> bool:
    u = name.upper()
    return not any(u.startswith(p) for p in NON_TILING_PREFIXES)


def build_prompt(name: str, is_flat: bool = False) -> str:
    u = name.upper()
    base_suffix = ", flat orthographic PBR albedo texture, crisp industrial micro-detail, even diffuse lighting, no cast shadows, no perspective"
    if is_flat:
        if any(k in u for k in ("TLITE", "LITE")):
            return "top-down industrial riveted steel ceiling panel with recessed glowing fluorescent diffuser light grid" + base_suffix
        if any(k in u for k in ("FLAT20", "FLAT22", "FLAT23", "STEP")):
            return "top-down brushed silver-steel industrial platform elevator floor plate with beveled edges and corner bolts" + base_suffix
        if any(k in u for k in ("CEIL",)):
            return "top-down weathered industrial concrete and steel ceiling coffer tiles with beveled dark seams and grime" + base_suffix
        if any(k in u for k in ("MFLR", "DEM1", "FLAT5", "FLOOR6", "FLOOR7")):
            return "top-down weathered dark stone and industrial concrete bunker floor slabs with grit, cracks, and subtle wear" + base_suffix
        if any(k in u for k in ("CONS",)):
            return "top-down industrial sci-fi deck console hatch plating with dark seams and metal rivets" + base_suffix
        return "top-down dark industrial gunmetal deck plating and modular floor tiles with subtle wear, oil grime, and rivets" + base_suffix

    if any(u.startswith(p) for p in ("BIGDOOR", "DOOR1", "DOOR3")):
        return "front-on heavy reinforced sci-fi armored blast door, brushed steel plates, interlocking seams, rivets, subtle industrial grease and wear" + base_suffix
    if u.startswith("EXITDOOR"):
        return "front-on heavy industrial steel exit airlock door with weathered yellow-and-black diagonal hazard chevron stripes and rivets" + base_suffix
    if u.startswith("EXITSIGN"):
        return "front-on crisp retro sci-fi illuminated exit sign metal panel" + base_suffix
    if any(u.startswith(p) for p in ("COMPTALL", "COMPSTA", "COMPUTE", "PLANET")):
        return "front-on dark steel industrial mainframe computer console rack, glowing green amber and blue CRT monitors, indicator LEDs, louvers, cables" + base_suffix
    if any(u.startswith(p) for p in ("TEK",)):
        return "front-on dense charcoal sci-fi machinery wall with braided cables, hydraulic pipes, circuit conduits, bolts, and tiny LEDs" + base_suffix
    if any(u.startswith(p) for p in ("STARTAN", "STARGR", "STARG")):
        return "front-on modular riveted sci-fi military armor metal wall panels, brushed painted steel, beveled seams, light grime and scratches" + base_suffix
    if any(u.startswith(p) for p in ("BROWN", "BRN", "PIPE")):
        return "front-on weathered bronze-brown riveted industrial bulkhead panels, steel ribs, rust patina, oil streaks, industrial pipes" + base_suffix
    if any(u.startswith(p) for p in ("STONE", "GRAY", "STEP")):
        return "front-on rough-hewn weathered concrete masonry blocks and architectural stone panels, deep mortar joints, pitting, subtle damp staining" + base_suffix
    if any(u.startswith(p) for p in ("METAL", "SUPPORT", "SHAWN", "DOORTRAK", "DOORSTOP", "PLAT")):
        return "front-on heavy gunmetal and brushed steel industrial hull plating, structural girders, recessed tracks, hex bolts, subtle oil wear" + base_suffix
    if any(u.startswith(p) for p in ("SLAD", "NUKE")):
        return "front-on corroded green-grey industrial corrugated steel wall with weathered seams and radioactive toxic slime streaks" + base_suffix
    if any(u.startswith(p) for p in ("SW1", "SW2")):
        return "front-on industrial steel wall panel featuring a recessed mechanical control switch box, rivets, beveled housing, and indicator light" + base_suffix
    if u.startswith("LITE"):
        return "front-on recessed industrial fluorescent wall light strip inside a dark riveted steel frame" + base_suffix
    return "front-on weathered sci-fi industrial metal and concrete bunker wall panel, crisp rivets, seams, subtle wear" + base_suffix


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


def upscale_doom_alpha_sr(
    engine: RemasterEngine,
    alpha_u8: np.ndarray,
    target_size: Tuple[int, int],
    seamless_h: bool = False,
    seamless_v: bool = False,
    crisp_gain: float = 1.45,
) -> np.ndarray:
    """SR-upscale DOOM 0..255 alpha via 4xNomos + smoothstep crisp edge ramp."""
    if int(alpha_u8.min()) == 255:
        return np.full((target_size[1], target_size[0]), 255, dtype=np.uint8)
    a_rgb = np.stack([alpha_u8, alpha_u8, alpha_u8], axis=-1)
    sr_rgb = engine.sr.upscale_chain(
        a_rgb,
        model_path=DEFAULT_MODELS["sr_nomos"],
        target_size=target_size,
        stage2_model_path=None,
        seamless_h=seamless_h,
        seamless_v=seamless_v,
        border_pad=16,
        tile_size=640,
    )
    g = sr_rgb.astype(np.float32).mean(axis=2) / 255.0
    t = np.clip((g - 0.5) * crisp_gain + 0.5, 0.0, 1.0)
    crisp = 0.5 * t + 0.5 * (t * t * (3.0 - 2.0 * t))
    out = np.clip(np.rint(crisp * 255.0), 0, 255).astype(np.uint8)
    out = np.where(out < 12, 0, np.where(out > 243, 255, out))
    return out


def run_single(
    engine: RemasterEngine,
    src_path: Path,
    dst_path: Path,
    mode: str,
    target_size: Tuple[int, int],
    prompt: str,
    seamless_h: bool,
    seamless_v: bool,
    has_cutout: bool,
    denoise: float,
    steps: int,
    cfg: float,
    control_strength: float,
    anchor_strength: float,
    diff_max_dim: int,
    alpha_crisp_gain: float,
    tmp_dir: Path,
) -> dict:
    with Image.open(src_path) as im:
        rgba = np.array(im.convert("RGBA"), dtype=np.uint8)
    rgb = rgba[:, :, :3]
    alpha = rgba[:, :, 3]
    if has_cutout or int(alpha.min()) < 250:
        rgb_dil, _ = dilate_cutout_rgb(rgb, alpha, alpha_thresh=16, iters=32)
        has_cutout = True
    else:
        rgb_dil = rgb

    # Feed opaque dilated RGB into engine.process() so PS2 0..128 alpha clamping never triggers
    in_rgb_path = tmp_dir / f"in_{dst_path.stem}.png"
    out_rgb_path = tmp_dir / f"out_{dst_path.stem}.png"
    Image.fromarray(rgb_dil, mode="RGB").save(in_rgb_path)

    job = RemasterJob(
        input_path=str(in_rgb_path),
        output_path=str(out_rgb_path),
        mode=mode,
        sr_model="nomos",
        sr_model_stage2=None,
        pre_sr=True if mode != "sr_only" else False,
        sr_alpha=False,
        prompt=prompt,
        negative_prompt=NEG_PROMPT,
        seamless_h=seamless_h,
        seamless_v=seamless_v,
        denoise=denoise,
        steps=steps,
        cfg=cfg,
        control_strength=control_strength,
        control_end=0.85,
        ps2_exposure_lift=False,
        anchor_strength=anchor_strength,
        detail_gain=1.0,
        target_w=target_size[0],
        target_h=target_size[1],
        diff_max_dim=diff_max_dim,
        sr_tile_size=640,
        seed=19931210,
    )
    meta = engine.process(job)

    with Image.open(out_rgb_path) as im:
        rgb_out = np.array(im.convert("RGB"), dtype=np.uint8)

    dst_path.parent.mkdir(parents=True, exist_ok=True)
    if has_cutout:
        alpha_out = upscale_doom_alpha_sr(
            engine, alpha, target_size,
            seamless_h=seamless_h, seamless_v=seamless_v,
            crisp_gain=alpha_crisp_gain,
        )
        rgba_out = np.dstack([rgb_out, alpha_out])
        # Final clean dilation pass into zero-alpha void
        rgb_final, _ = dilate_cutout_rgb(rgba_out[:, :, :3], alpha_out, alpha_thresh=16, iters=6)
        rgba_out[:, :, :3] = rgb_final
        Image.fromarray(rgba_out, mode="RGBA").save(dst_path, optimize=True)
        meta["out_alpha_range"] = [int(alpha_out.min()), int(alpha_out.max())]
    else:
        Image.fromarray(rgb_out, mode="RGB").save(dst_path, optimize=True)
        meta["out_alpha_range"] = [255, 255]

    in_rgb_path.unlink(missing_ok=True)
    out_rgb_path.unlink(missing_ok=True)
    return meta


def main() -> int:
    parser = argparse.ArgumentParser(description="Remaster DOOM Episode 1 assets on slaveone-arch")
    parser.add_argument("--refs", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--pilot", action="store_true", help="Run only 5 representative pilot assets")
    parser.add_argument("--resume", action="store_true", help="Skip already-existing outputs")
    parser.add_argument("--tier", choices=["all", "sprites", "sd15", "qwen"], default="all")
    parser.add_argument("--sd15-denoise", type=float, default=0.38)
    parser.add_argument("--sd15-control", type=float, default=0.76)
    parser.add_argument("--sd15-anchor", type=float, default=0.88)
    parser.add_argument("--qwen-anchor", type=float, default=0.82)
    args = parser.parse_args()

    manifest = json.loads((args.refs / "manifest.json").read_text(encoding="utf-8"))

    # Build grouped task lists (grouped by backend to minimize 6GB VRAM model swaps!)
    sprite_tasks: List[dict] = []
    sd15_tasks: List[dict] = []
    qwen_tasks: List[dict] = []

    pilot_walls = {"STARTAN3", "DOOR1", "COMPTALL"}
    pilot_flats = {"FLOOR5_1"}
    pilot_sprites = {"TROOA1"}

    # Sprites (Tier 3: 4xNomosWebPhoto SR + crisp SR alpha)
    for name, info in sorted(manifest.get("sprites", {}).items()):
        if args.pilot and name.upper() not in pilot_sprites:
            continue
        fname = info.get("file", f"{name}.png")
        src = args.refs / "sprites" / fname
        if not src.exists():
            continue
        tw, th = target_sprite_size(info["width"], info["height"], max_dim=256)
        if tw < 4 or th < 4:
            continue
        sprite_tasks.append({
            "kind": "sprite", "name": name, "src": src, "dst": args.out / "sprites" / fname,
            "mode": "sr_only", "size": (tw, th), "prompt": "",
            "seamless_h": False, "seamless_v": False, "cutout": True,
            "denoise": 0.0, "steps": 0, "cfg": 1.0, "ctrl": 0.0, "anchor": 0.0, "diff_max": 256,
        })

    # Walls
    for name, info in sorted(manifest.get("walls", {}).items()):
        u = name.upper()
        if u in AI_HERO_WALLS:
            continue
        if args.pilot and u not in pilot_walls:
            continue
        src = args.refs / "walls" / f"{name}.png"
        if not src.exists():
            continue
        tw, th = target_wall_size(info["width"], info["height"], max_dim=512)
        has_trans = bool(info.get("has_transparency", False))
        tiling = is_tiling_wall(u)
        prompt = build_prompt(u, is_flat=False)

        if has_trans:
            # Masked fences/grates -> exact SR cutouts
            sprite_tasks.append({
                "kind": "wall_masked", "name": name, "src": src, "dst": args.out / "walls" / f"{name}.png",
                "mode": "sr_only", "size": (tw, th), "prompt": "",
                "seamless_h": tiling, "seamless_v": False, "cutout": True,
                "denoise": 0.0, "steps": 0, "cfg": 1.0, "ctrl": 0.0, "anchor": 0.0, "diff_max": 512,
            })
        elif u in TIER1_QWEN_WALLS:
            qwen_tasks.append({
                "kind": "wall_qwen", "name": name, "src": src, "dst": args.out / "walls" / f"{name}.png",
                "mode": "qwen21_only", "size": (tw, th), "prompt": prompt,
                "seamless_h": False, "seamless_v": False, "cutout": False,
                "denoise": 0.45, "steps": 8, "cfg": 1.0, "ctrl": 0.0, "anchor": args.qwen_anchor, "diff_max": 512,
            })
        else:
            sd15_tasks.append({
                "kind": "wall_sd15", "name": name, "src": src, "dst": args.out / "walls" / f"{name}.png",
                "mode": "sd15_only", "size": (tw, th), "prompt": prompt,
                "seamless_h": tiling, "seamless_v": False, "cutout": False,
                "denoise": args.sd15_denoise, "steps": 20, "cfg": 6.5, "ctrl": args.sd15_control,
                "anchor": args.sd15_anchor, "diff_max": 512,
            })

    # Flats (Tier 2: SD 1.5 circular H+V seamless diffusion)
    for name in sorted(manifest.get("flats", {}).keys()):
        u = name.upper()
        if u in AI_HERO_FLATS:
            continue
        if args.pilot and u not in pilot_flats:
            continue
        src = args.refs / "flats" / f"{name}.png"
        if not src.exists():
            continue
        sd15_tasks.append({
            "kind": "flat_sd15", "name": name, "src": src, "dst": args.out / "flats" / f"{name}.png",
            "mode": "sd15_only", "size": (256, 256), "prompt": build_prompt(u, is_flat=True),
            "seamless_h": True, "seamless_v": True, "cutout": False,
            "denoise": args.sd15_denoise, "steps": 20, "cfg": 6.5, "ctrl": args.sd15_control,
            "anchor": args.sd15_anchor, "diff_max": 512,
        })

    selected: List[Tuple[str, List[dict]]] = []
    if args.tier in ("all", "sprites"):
        selected.append(("sprites/sr_only", sprite_tasks))
    if args.tier in ("all", "sd15"):
        selected.append(("sd15_only", sd15_tasks))
    if args.tier in ("all", "qwen"):
        selected.append(("qwen21_only", qwen_tasks))

    engine = RemasterEngine()
    with tempfile.TemporaryDirectory(prefix="doom_s1_") as tmp_s:
        tmp_dir = Path(tmp_s)
        t_start = time.perf_counter()
        total_done = 0
        total_skip = 0
        total_err = 0

        for label, tasks in selected:
            print(f"\n=== Group: {label} ({len(tasks)} items) ===", flush=True)
            for idx, task in enumerate(tasks, 1):
                dst: Path = task["dst"]
                if args.resume and dst.exists() and dst.stat().st_size > 0:
                    total_skip += 1
                    continue
                try:
                    meta = run_single(
                        engine, task["src"], dst,
                        mode=task["mode"],
                        target_size=task["size"],
                        prompt=task["prompt"],
                        seamless_h=task["seamless_h"],
                        seamless_v=task["seamless_v"],
                        has_cutout=task["cutout"],
                        denoise=task["denoise"],
                        steps=task["steps"],
                        cfg=task["cfg"],
                        control_strength=task["ctrl"],
                        anchor_strength=task["anchor"],
                        diff_max_dim=task["diff_max"],
                        alpha_crisp_gain=1.45,
                        tmp_dir=tmp_dir,
                    )
                    total_done += 1
                    if task["mode"] != "sr_only" or idx % 25 == 0 or idx == len(tasks) or args.pilot:
                        print(
                            f"  [{idx}/{len(tasks)}] {task['kind']} {task['name']} "
                            f"{meta['orig_size']}->{meta['target_size']} "
                            f"alpha={meta['out_alpha_range']} "
                            f"t={meta['time_total_s']:.2f}s vram={meta['peak_vram_mb']:.0f}MB",
                            flush=True,
                        )
                except Exception as e:
                    total_err += 1
                    print(f"  [ERR] {task['kind']} {task['name']}: {e}", flush=True)

        elapsed = time.perf_counter() - t_start
        print(
            f"\nFinished in {elapsed:.1f}s: done={total_done}, skipped={total_skip}, errors={total_err}",
            flush=True,
        )
    return 0 if total_err == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
