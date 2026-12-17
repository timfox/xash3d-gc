#!/usr/bin/env python3
"""Texture variants for a GoldSrc map: other textures on some surfaces, layered over the map's own.

A map's variants live in maps/<map>.tvr beside its BSP. The engine reads the "swap" lines of the block that
r_texvariant names (ref/gx/r_gx_worlddl.c R_GXTexVarUpdate); this tool runs the "make" lines at disc build
time, adding the new textures to the map's world texture pack (media/wt_<map>.gct). Nothing of the map is
replaced: with r_texvariant "" it draws as built.

    // maps/dod_charlie.tvr
    variant market
    make roof01~r from roof01 hue 25 sat 1.1 bright 0.9     // a redder roof, recoloured from the map's own
    make wall5~w from wall5 bright 1.15 sat 0.6               // limewashed walls
    make brick~k from kalt:brick2                              // a texture of another WAD (dod_kalt.wad)
    make roof~f from image:tex/roof_flux.png size 128         // a picture (painted or image-generated)
    swap roof01 roof01~r box -1200 -400 -64 -200 900 600      // only on this street (chunk centres in the box)
    swap wall5 wall5~w                                        // everywhere
    variant ruined
    swap wall5 rubble_wall                                    // any texture already in the map or the pack

Names are at most 15 characters (the pack's and the BSP's limit). Every made texture costs its CMPR chain in
ARAM (a 128x128 texture with mips is about 11 KiB; 256x256 about 43 KiB), streamed to MEM1 only when drawn
like every world texture, and one material slot per swap line (the world DL's table holds 512).

    python3 scripts/texture_variants_goldsrc.py --tvr maps/dod_charlie.tvr --pack media/wt_dod_charlie.gct \
        --bsp maps/dod_charlie.bsp --wads dod/ [--out media/wt_dod_charlie.gct]

scripts/build-gamecube-disc.py calls extend_pack() itself for every map that has a .tvr.
"""
from __future__ import annotations

import argparse
import colorsys
import importlib.util
import re
import struct
import sys
from pathlib import Path

HERE = Path(__file__).resolve().parent
GC_WT_MAGIC = b"GCWT"
GC_WT_ENTRY = struct.Struct(">16sHHBBHI")
GC_WT_MAX_TEXTURES = 512	# mod_bmodel.c
NAME_MAX = 15


class Make:
	def __init__(self, name: str, source: str, wad: str | None, hue: float, sat: float, bright: float, line: int):
		self.name, self.source, self.wad = name, source, wad
		self.hue, self.sat, self.bright, self.line = hue, sat, bright, line


def parse_tvr(text: str) -> tuple[dict[str, list[str]], list[Make]]:
	"""The variants (name -> swap lines) and every make line of a .tvr. Raises ValueError on a bad line."""
	variants: dict[str, list[str]] = {}
	makes: list[Make] = []
	current = None
	for lineno, raw in enumerate(text.splitlines(), 1):
		line = raw.split("//", 1)[0].strip()
		if not line:
			continue
		w = line.split()
		if w[0] == "variant":
			if len(w) != 2:
				raise ValueError(f"line {lineno}: variant needs one name")
			current = w[1]
			variants.setdefault(current, [])
			continue
		if w[0] == "swap":
			if current is None:
				raise ValueError(f"line {lineno}: swap before any variant")
			if not (len(w) == 3 or (len(w) == 10 and w[3] == "box")):
				raise ValueError(f"line {lineno}: swap <from> <to> [box x0 y0 z0 x1 y1 z1]")
			for name in w[1:3]:
				if len(name) > NAME_MAX:
					raise ValueError(f"line {lineno}: {name} is longer than {NAME_MAX} characters")
			if len(w) == 10:
				[float(v) for v in w[4:10]]
			variants[current].append(line)
			continue
		if w[0] == "make":
			if len(w) < 4 or w[2] != "from":
				raise ValueError(f"line {lineno}: make <name> from [<wad>:]<texture> [hue deg] [sat x] [bright x]")
			name = w[1].lower()
			if len(name) > NAME_MAX:
				raise ValueError(f"line {lineno}: {name} is longer than {NAME_MAX} characters")
			if w[3].lower().startswith("image:"):
				wad, source = "image", w[3][6:]	# a picture (a generated texture): path relative to the .tvr
			else:
				wad, _, source = w[3].lower().rpartition(":")
			opts = {"hue": 0.0, "sat": 1.0, "bright": 1.0, "size": 0.0}
			rest = w[4:]
			if len(rest) % 2:
				raise ValueError(f"line {lineno}: options come in pairs (hue 20 sat 0.8 bright 1.1)")
			for k, v in zip(rest[::2], rest[1::2]):
				if k not in opts:
					raise ValueError(f"line {lineno}: unknown option {k}")
				opts[k] = float(v)
			mk = Make(name, source, wad or None, opts["hue"], opts["sat"], opts["bright"], lineno)
			mk.size = int(opts["size"])
			if mk.size and (mk.size < 16 or mk.size > 512 or mk.size & (mk.size - 1)):
				raise ValueError(f"line {lineno}: size is a power of two from 16 to 512")
			makes.append(mk)
			continue
		raise ValueError(f"line {lineno}: not understood: {line}")
	return variants, makes


def recolor_palette(palette: bytes, hue: float, sat: float, bright: float, keep_last: bool) -> bytes:
	"""Turn every colour of a 256-colour palette: hue in degrees, saturation and brightness as factors.
	A cut-out texture's index 255 (its transparent blue) is left alone."""
	out = bytearray(palette)
	for i in range(256):
		if keep_last and i == 255:
			continue
		r, g, b = (c / 255.0 for c in palette[3 * i:3 * i + 3])
		h, s, v = colorsys.rgb_to_hsv(r, g, b)
		h = (h + hue / 360.0) % 1.0
		s = min(1.0, max(0.0, s * sat))
		v = min(1.0, max(0.0, v * bright))
		r, g, b = colorsys.hsv_to_rgb(h, s, v)
		out[3 * i:3 * i + 3] = bytes(int(round(c * 255.0)) for c in (r, g, b))
	return bytes(out)


def read_pack(data: bytes) -> tuple[list[tuple], bytes]:
	if data[:4] != GC_WT_MAGIC:
		raise ValueError("not a GCWT world texture pack")
	count, blob_len = struct.unpack_from(">II", data, 4)
	entries = [GC_WT_ENTRY.unpack_from(data, 12 + i * GC_WT_ENTRY.size) for i in range(count)]
	first = 12 + count * GC_WT_ENTRY.size
	first += -first & 31
	return entries, data[first:first + blob_len]


def write_pack(entries: list[tuple], blob: bytes) -> bytes:
	head = GC_WT_MAGIC + struct.pack(">II", len(entries), len(blob))
	table = b"".join(GC_WT_ENTRY.pack(*e) for e in entries)
	pad = bytes(-(len(head) + len(table)) & 31)
	return head + table + pad + blob


def _disc_module():
	"""scripts/build-gamecube-disc.py (its CMPR encoder and miptex reader), loaded once."""
	mod = sys.modules.get("gc_build_disc")
	if mod is None:
		spec = importlib.util.spec_from_file_location("gc_build_disc", HERE / "build-gamecube-disc.py")
		mod = importlib.util.module_from_spec(spec)
		sys.modules["gc_build_disc"] = mod
		spec.loader.exec_module(mod)
	return mod


def bsp_miptex(bsp: bytes) -> dict:
	"""name -> (data, offset) of every miptex embedded in a BSP's texture lump."""
	off, _ = struct.unpack_from("<ii", bsp, 4 + 2 * 8)
	count = struct.unpack_from("<i", bsp, off)[0]
	found = {}
	for o in struct.unpack_from(f"<{count}i", bsp, off + 4):
		if o < 0:
			continue
		name = bsp[off + o:off + o + 16].split(b"\0")[0].decode("latin-1").lower()
		found.setdefault(name, (bsp, off + o))
	return found


def image_miptex(path: Path, size: int = 0):
	"""A picture (PNG, JPEG: a painted or generated texture) as an indexed texture like a WAD's:
	(name, w, h, pixels, palette). Square power-of-two sides, at most 256 unless size says otherwise."""
	from PIL import Image

	img = Image.open(path).convert("RGB")
	if not size:
		side = min(img.width, img.height, 256)
		size = 1 << (side.bit_length() - 1)
	img = img.resize((size, size), Image.Resampling.LANCZOS)
	q = img.quantize(colors=255, method=Image.Quantize.MEDIANCUT, dither=Image.Dither.NONE)
	pal = bytes(q.getpalette()[:768]).ljust(768, b"\0")
	return path.stem.lower(), size, size, q.tobytes(), pal


def extend_pack(pack: bytes, tvr_text: str, mips: dict, wads_by_name: dict | None = None,
		encode=None, read_miptex=None, texgamma: bool = True, log=print, base: Path | None = None) -> bytes:
	"""Add every make line's texture to a GCWT pack. mips maps texture name -> (data, offset) of a miptex
	(the BSP's and its WADs'); wads_by_name maps a WAD stem ("dod_kalt" or "kalt") to such a dict.
	A made texture whose name is already in the pack is replaced (the .tvr was edited)."""
	_, makes = parse_tvr(tvr_text)
	if not makes:
		return pack
	if encode is None or read_miptex is None:
		disc = _disc_module()
		encode = encode or disc.wt_encode
		read_miptex = read_miptex or disc.wt_read_miptex
	entries, blob = read_pack(pack)
	made = {m.name for m in makes}
	keep = [e for e in entries if e[0].split(b"\0")[0].decode("latin-1").lower() not in made]
	if len(keep) != len(entries):
		# rebuild the blob without the old made textures
		new_blob = bytearray()
		rebuilt = []
		order = sorted(range(len(entries)), key=lambda i: entries[i][6])
		ends = {}
		for n, i in enumerate(order):
			ends[i] = entries[order[n + 1]][6] if n + 1 < len(order) else len(blob)
		for i, e in enumerate(entries):
			if e not in keep:
				continue
			body = blob[e[6]:ends[i]]
			rebuilt.append(e[:6] + (len(new_blob),))
			new_blob += body
			new_blob += bytes(-len(new_blob) & 31)
		entries, blob = rebuilt, bytes(new_blob)
	blob = bytearray(blob)
	for m in makes:
		if m.wad == "image":
			picture = (base or Path(".")) / m.source
			if not picture.is_file():
				raise ValueError(f"line {m.line}: no picture {picture}")
			_, w, h, pixels, palette = image_miptex(picture, m.size)
			palette = recolor_palette(palette, m.hue, m.sat, m.bright, False)
			# a picture is already in display colours: no GoldSrc texture gamma on it
			tw, th, levels, body = encode(w, h, pixels, palette, False, False)
			if len(entries) >= GC_WT_MAX_TEXTURES:
				raise ValueError(f"the pack already holds {GC_WT_MAX_TEXTURES} textures (mod_bmodel.c GC_WT_MAX_TEXTURES)")
			entries.append((m.name.encode("latin-1"), tw, th, levels, 0, 0, len(blob)))
			blob += body
			blob += bytes(-len(blob) & 31)
			log(f"  texture variant: {m.name} from picture {picture.name} {tw}x{th} ({len(body)} bytes of ARAM)")
			continue
		pool = mips
		if m.wad:
			pool = (wads_by_name or {}).get(m.wad) or (wads_by_name or {}).get("dod_" + m.wad)
			if pool is None:
				raise ValueError(f"line {m.line}: no WAD {m.wad} (looked for {m.wad}.wad and dod_{m.wad}.wad)")
		mip = read_miptex(*pool[m.source]) if m.source in pool else None
		if mip is None and not m.wad:
			# a BSP that names a WAD texture keeps no pixels of it: take them from the WADs
			for tex in (wads_by_name or {}).values():
				if m.source in tex:
					mip = read_miptex(*tex[m.source])
					if mip is not None:
						break
		if mip is None and m.source not in pool:
			raise ValueError(f"line {m.line}: no texture {m.source}" + (f" in {m.wad}" if m.wad else " in the map"))
		if mip is None:
			raise ValueError(f"line {m.line}: {m.source} has no pixels to copy")
		_, w, h, pixels, palette = mip
		alpha = m.source.startswith("{")
		palette = recolor_palette(palette, m.hue, m.sat, m.bright, alpha)
		tw, th, levels, body = encode(w, h, pixels, palette, alpha, texgamma and not alpha)
		if len(entries) >= GC_WT_MAX_TEXTURES:
			raise ValueError(f"the pack already holds {GC_WT_MAX_TEXTURES} textures (mod_bmodel.c GC_WT_MAX_TEXTURES)")
		entries.append((m.name.encode("latin-1"), tw, th, levels, 1 if alpha else 0, 0, len(blob)))
		blob += body
		blob += bytes(-len(blob) & 31)
		log(f"  texture variant: {m.name} from {(m.wad + ':') if m.wad else ''}{m.source} {tw}x{th} "
			f"({len(body)} bytes of ARAM)")
	return write_pack(entries, bytes(blob))


def wad_miptex(path: Path) -> dict:
	data = path.read_bytes()
	if data[:4] not in (b"WAD3", b"WAD2"):
		return {}
	count, table = struct.unpack_from("<ii", data, 4)
	found = {}
	for i in range(count):
		pos, _disk, _size, kind, comp, _pad, raw = struct.unpack_from("<iiibbh16s", data, table + i * 32)
		if kind == 0x43 and not comp:
			found.setdefault(raw.split(b"\0")[0].decode("latin-1").lower(), (data, pos))
	return found


def main(argv=None) -> int:
	ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
	ap.add_argument("--tvr", type=Path, required=True)
	ap.add_argument("--pack", type=Path, required=True, help="the map's media/wt_<map>.gct")
	ap.add_argument("--bsp", type=Path, required=True)
	ap.add_argument("--wads", type=Path, action="append", default=[], help="a directory of WADs (repeatable)")
	ap.add_argument("--out", type=Path, help="default: rewrite --pack")
	ap.add_argument("--check", action="store_true", help="only parse the .tvr")
	args = ap.parse_args(argv)
	text = args.tvr.read_text(encoding="latin-1")
	variants, makes = parse_tvr(text)
	print(f"{args.tvr.name}: {len(variants)} variant(s) ({', '.join(variants)}), {len(makes)} made texture(s)")
	if args.check:
		return 0
	mips = bsp_miptex(args.bsp.read_bytes())
	wads = {}
	for root in args.wads:
		for wad in sorted(root.glob("*.wad")):
			tex = wad_miptex(wad)
			wads[wad.stem.lower()] = tex
			for k, v in tex.items():
				mips.setdefault(k, v)
	out = extend_pack(args.pack.read_bytes(), text, mips, wads, base=args.tvr.parent)
	(args.out or args.pack).write_bytes(out)
	print(f"wrote {args.out or args.pack} ({len(out)} bytes)")
	return 0


if __name__ == "__main__":
	sys.exit(main())
