#!/usr/bin/env python3
"""Extract wall textures, flats, and metadata from any DOOM IWAD.

Outputs:
  <out_dir>/walls/<NAME>.png       (exact-size RGBA PNG, true alpha cutouts)
  <out_dir>/flats/<NAME>.png       (64x64 RGB PNG)
  <out_dir>/refs_4x/walls/<NAME>.png  (4x nearest-neighbor RGB/RGBA PNG for AI ref)
  <out_dir>/refs_4x/flats/<NAME>.png  (256x256 nearest-neighbor RGB PNG for AI ref)
  <out_dir>/manifest.json          (dimensions, masked flag, category metadata)
"""

import argparse
import json
import os
import struct
import sys
from pathlib import Path
from typing import Dict, List, Tuple

import numpy as np
from PIL import Image


def parse_wad(wad_path: Path):
    data = wad_path.read_bytes()
    magic, num_lumps, dir_ofs = struct.unpack_from("<4sII", data, 0)
    if magic not in (b"IWAD", b"PWAD"):
        raise ValueError(f"Unsupported WAD magic: {magic!r}")
    lumps: List[Tuple[str, int, int]] = []
    for i in range(num_lumps):
        pos, size, raw_name = struct.unpack_from("<II8s", data, dir_ofs + i * 16)
        name = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="ignore").upper()
        lumps.append((name, pos, size))
    return data, lumps


def find_lump(lumps: List[Tuple[str, int, int]], name: str) -> int:
    name_u = name.upper()
    for i in range(len(lumps) - 1, -1, -1):
        if lumps[i][0] == name_u:
            return i
    return -1


def find_marker(lumps: List[Tuple[str, int, int]], names: Tuple[str, ...]) -> int:
    names_u = {n.upper() for n in names}
    for i, (n, _, _) in enumerate(lumps):
        if n in names_u:
            return i
    return -1


def decode_palette(data: bytes, lumps: List[Tuple[str, int, int]]) -> np.ndarray:
    idx = find_lump(lumps, "PLAYPAL")
    if idx < 0:
        raise ValueError("PLAYPAL lump not found")
    _, pos, size = lumps[idx]
    if size < 768:
        raise ValueError("PLAYPAL too small")
    return np.frombuffer(data[pos : pos + 768], dtype=np.uint8).reshape((256, 3)).copy()


def decode_patch(
    data: bytes, pos: int, size: int, pal: np.ndarray
) -> Tuple[np.ndarray, int, int]:
    """Decode a DOOM column-post picture lump into an RGBA uint8 array (H, W, 4)."""
    if size < 8:
        return np.zeros((1, 1, 4), dtype=np.uint8), 0, 0
    width, height, left_ofs, top_ofs = struct.unpack_from("<HHhh", data, pos)
    if width == 0 or height == 0 or width > 4096 or height > 4096:
        return np.zeros((1, 1, 4), dtype=np.uint8), 0, 0
    rgba = np.zeros((height, width, 4), dtype=np.uint8)
    col_offsets = struct.unpack_from(f"<{width}I", data, pos + 8)
    for x, col_ofs in enumerate(col_offsets):
        cur = pos + col_ofs
        prev_delta = 0
        limit = pos + size
        while cur < limit:
            topdelta = data[cur]
            if topdelta == 0xFF:
                break
            if topdelta <= prev_delta and prev_delta > 0:
                y = prev_delta + topdelta
            else:
                y = topdelta
            prev_delta = y
            if cur + 2 > limit:
                break
            length = data[cur + 1]
            # cur + 2 is unused pad byte
            px_start = cur + 3
            px_end = px_start + length
            if px_end > limit:
                break
            for i in range(length):
                py = y + i
                if 0 <= py < height:
                    pidx = data[px_start + i]
                    rgba[py, x, :3] = pal[pidx]
                    rgba[py, x, 3] = 255
            cur = px_end + 1  # skip trailing pad byte
    return rgba, left_ofs, top_ofs


def parse_pnames(data: bytes, lumps: List[Tuple[str, int, int]]) -> List[str]:
    idx = find_lump(lumps, "PNAMES")
    if idx < 0:
        return []
    _, pos, _ = lumps[idx]
    count = struct.unpack_from("<I", data, pos)[0]
    names = []
    for i in range(count):
        raw = data[pos + 4 + i * 8 : pos + 4 + (i + 1) * 8]
        names.append(raw.split(b"\x00", 1)[0].decode("ascii", errors="ignore").upper())
    return names


def parse_texture_lump(
    data: bytes, lumps: List[Tuple[str, int, int]], lump_name: str
) -> List[dict]:
    idx = find_lump(lumps, lump_name)
    if idx < 0:
        return []
    _, base, _ = lumps[idx]
    count = struct.unpack_from("<I", data, base)[0]
    offsets = struct.unpack_from(f"<{count}I", data, base + 4)
    textures = []
    for ofs in offsets:
        cur = base + ofs
        raw_name, masked, width, height, _obsolete, patch_count = struct.unpack_from(
            "<8sIHHII"[0:9] if False else "<8sIHHIH", data, cur
        )
        tname = raw_name.split(b"\x00", 1)[0].decode("ascii", errors="ignore").upper()
        patches = []
        p_cur = cur + 22
        for _ in range(patch_count):
            ox, oy, pidx, _stepdir, _colormap = struct.unpack_from("<hhhhh", data, p_cur)
            patches.append((ox, oy, pidx))
            p_cur += 10
        textures.append(
            {
                "name": tname,
                "width": int(width),
                "height": int(height),
                "masked_flag": bool(masked),
                "patches": patches,
            }
        )
    return textures


def extract_wad(wad_path: Path, out_dir: Path, write_refs_4x: bool = True) -> dict:
    data, lumps = parse_wad(wad_path)
    pal = decode_palette(data, lumps)
    pnames = parse_pnames(data, lumps)

    # Index patch lumps by name (last occurrence wins, matching W_CheckNumForName)
    lump_map: Dict[str, Tuple[int, int]] = {}
    for name, pos, size in lumps:
        if size > 0:
            lump_map[name] = (pos, size)

    patch_cache: Dict[int, np.ndarray] = {}

    def get_patch(pidx: int) -> np.ndarray | None:
        if pidx in patch_cache:
            return patch_cache[pidx]
        if pidx < 0 or pidx >= len(pnames):
            return None
        pname = pnames[pidx]
        entry = lump_map.get(pname)
        if entry is None:
            return None
        arr, _, _ = decode_patch(data, entry[0], entry[1], pal)
        patch_cache[pidx] = arr
        return arr

    walls_dir = out_dir / "walls"
    flats_dir = out_dir / "flats"
    walls_dir.mkdir(parents=True, exist_ok=True)
    flats_dir.mkdir(parents=True, exist_ok=True)

    refs_walls_dir = out_dir / "refs_4x" / "walls"
    refs_flats_dir = out_dir / "refs_4x" / "flats"
    if write_refs_4x:
        refs_walls_dir.mkdir(parents=True, exist_ok=True)
        refs_flats_dir.mkdir(parents=True, exist_ok=True)

    manifest = {
        "wad": str(wad_path),
        "walls": {},
        "flats": {},
    }

    tex_defs = parse_texture_lump(data, lumps, "TEXTURE1") + parse_texture_lump(
        data, lumps, "TEXTURE2"
    )
    seen_walls = set()
    for tdef in tex_defs:
        tname = tdef["name"]
        if not tname or tname in seen_walls:
            continue
        seen_walls.add(tname)
        w, h = tdef["width"], tdef["height"]
        if w <= 0 or h <= 0:
            continue
        canvas = np.zeros((h, w, 4), dtype=np.uint8)
        for ox, oy, pidx in tdef["patches"]:
            patch = get_patch(pidx)
            if patch is None:
                continue
            ph, pw, _ = patch.shape
            # DOOM ignores patch leftoffset/topoffset inside texture composition
            dst_x0 = max(0, ox)
            dst_y0 = max(0, oy)
            dst_x1 = min(w, ox + pw)
            dst_y1 = min(h, oy + ph)
            if dst_x1 <= dst_x0 or dst_y1 <= dst_y0:
                continue
            src_x0 = dst_x0 - ox
            src_y0 = dst_y0 - oy
            src_x1 = src_x0 + (dst_x1 - dst_x0)
            src_y1 = src_y0 + (dst_y1 - dst_y0)
            sub_src = patch[src_y0:src_y1, src_x0:src_x1]
            alpha = sub_src[:, :, 3] > 0
            sub_dst = canvas[dst_y0:dst_y1, dst_x0:dst_x1]
            sub_dst[alpha] = sub_src[alpha]

        has_transparency = bool(np.any(canvas[:, :, 3] == 0))
        img = Image.fromarray(canvas, mode="RGBA")
        img.save(walls_dir / f"{tname}.png", optimize=True)
        if write_refs_4x:
            scale = 4
            rw, rh = w * scale, h * scale
            if max(rw, rh) > 1024:
                factor = 1024 / max(rw, rh)
                rw = max(1, int(round(rw * factor)))
                rh = max(1, int(round(rh * factor)))
            ref = img.resize((rw, rh), Image.NEAREST)
            ref.save(refs_walls_dir / f"{tname}.png")

        manifest["walls"][tname] = {
            "width": w,
            "height": h,
            "has_transparency": has_transparency,
            "masked_flag": tdef["masked_flag"],
        }

    # Flats
    f_start = find_marker(lumps, ("F_START", "FF_START"))
    f_end = find_marker(lumps, ("F_END", "FF_END"))
    if f_start >= 0 and f_end > f_start:
        seen_flats = set()
        for name, pos, size in lumps[f_start + 1 : f_end]:
            if size != 4096 or not name or name in seen_flats:
                continue
            seen_flats.add(name)
            idx_arr = np.frombuffer(data[pos : pos + 4096], dtype=np.uint8).reshape((64, 64))
            rgb = pal[idx_arr]
            img = Image.fromarray(rgb, mode="RGB")
            img.save(flats_dir / f"{name}.png", optimize=True)
            if write_refs_4x:
                ref = img.resize((256, 256), Image.NEAREST)
                ref.save(refs_flats_dir / f"{name}.png")
            manifest["flats"][name] = {"width": 64, "height": 64}

    # Sprites (S_START..S_END / SS_START..SS_END)
    manifest["sprites"] = {}
    sprites_dir = out_dir / "sprites"
    s_start = find_marker(lumps, ("S_START", "SS_START"))
    s_end = find_marker(lumps, ("S_END", "SS_END"))
    if s_start >= 0 and s_end > s_start:
        sprites_dir.mkdir(parents=True, exist_ok=True)
        seen_sprites = set()
        for name, pos, size in lumps[s_start + 1 : s_end]:
            if size < 8 or not name or name in seen_sprites:
                continue
            seen_sprites.add(name)
            rgba, left_ofs, top_ofs = decode_patch(data, pos, size, pal)
            h, w, _ = rgba.shape
            if w <= 0 or h <= 0:
                continue
            safe = name.replace("/", "_").replace("\\", "_").replace(":", "_")
            Image.fromarray(rgba, mode="RGBA").save(sprites_dir / f"{safe}.png", optimize=True)
            manifest["sprites"][name] = {
                "file": f"{safe}.png",
                "width": int(w),
                "height": int(h),
                "left_offset": int(left_ofs),
                "top_offset": int(top_ofs),
            }

    (out_dir / "manifest.json").write_text(json.dumps(manifest, indent=2), encoding="utf-8")
    return manifest


def main() -> int:
    parser = argparse.ArgumentParser(description="Extract DOOM IWAD textures, flats, and sprites")
    parser.add_argument(
        "--wad",
        type=Path,
        default=Path("app/src/main/assets/wads/doom1.wad"),
        help="Path to IWAD file",
    )
    parser.add_argument(
        "--out",
        type=Path,
        required=True,
        help="Output directory for extracted PNGs and manifest.json",
    )
    parser.add_argument(
        "--no-refs",
        action="store_true",
        help="Skip writing 4x nearest-neighbor reference PNGs",
    )
    args = parser.parse_args()
    manifest = extract_wad(args.wad, args.out, write_refs_4x=not args.no_refs)
    print(
        f"Extracted {len(manifest['walls'])} walls, {len(manifest['flats'])} flats, "
        f"and {len(manifest.get('sprites', {}))} sprites -> {args.out}"
    )
    return 0


if __name__ == "__main__":
    sys.exit(main())
