# Variants: soldiers' looks, texture variants and mirrored maps

Three ways to get many different-looking shots out of the same soldiers and the same maps, each sized
against the GameCube's memory (MEM1 is the tight one: about 24 MiB, most of it static; ARAM holds the
world textures and display lists).

| Variant | Where | Runtime memory | Disc |
|---|---|---|---|
| A man's own face, helmet and uniform shade | dod-gc `DodFilm_ActorLook`, engine `R_StudioApplyLookTint` | none (body groups the model already has, a light multiply) | none |
| Texture variants (other roofs on one street) | `maps/<map>.tvr`, `r_texvariant`, `scripts/texture_variants_goldsrc.py` | ARAM only: each made texture's CMPR chain in the map's pack (128x128 ~11 KiB, 256x256 ~43 KiB), streamed into MEM1 like any world texture; up to 64 swaps | the made textures |
| Mirrored maps (`_mx`, `_my`, `_mxy`) | `scripts/mirror_bsp_goldsrc.py`, worldspawn `"_mirror"` | none: a new map like any other | one more map's BSP and packs |

## 1. Looks: no two soldiers alike, the same man the same in every shot

The retail player models already carry heads and helmets as body groups (`Dod_PlayerBodyValue`: us-inf 5
heads x 3 helmets, axis-inf 6 heads, brit-inf 4, paras 7 and 2). A film actor's or grunt's body group used
to come from his slot number, so slot 3 had the same face in every shot. Now:

* `DodFilm_ActorLook` (dod-gc `src/dod_film.c`, host-tested) hashes the actor's name with the cast's
  `looks <seed>` line (or takes `actor ... look <n>`). From it come the head and helmet, and a uniform shade:
  `rendercolor` about 0.88-1.07 bright and a little warmer (khaki, sun-faded) or cooler (grey-green, new issue).
* The engine multiplies the studio light colour by `rendercolor / 128` for entities tagged as film actors
  with `kRenderNormal` (`ref/gx/r_studio.c R_StudioApplyLookTint`; the lean emitter in `cl_frame.c` now
  copies `rendercolor`). Any other entity keeps GoldSrc's rule that `rendercolor` means nothing in normal
  render mode. `r_looks 0` turns the shade off. No texture is copied, so it costs no memory.
* The film plan (film-gc `actors.looks_seed`) writes one seed per episode, so a man keeps his face from shot
  to shot; `"looks": N` on an episode re-rolls everyone, and `"face": N` on an actor pins a named character.

Not done: different uniform textures (extra skin families). A second skin family duplicates the 256x256 body
skins in the studio window (192 KiB) and the measured capture heap has no room for that; tinting gives most
of the variety for nothing. Insignia and kit pieces need model work (new body groups).

## 2. Texture variants: one street with other roofs

`maps/<map>.tvr` sits beside the BSP and holds named variants:

```
variant market
make roof01~r from roof01 hue 25 sat 1.1 bright 0.9    // recolour into the pack (builder only)
make brick~k from kalt:brick2                           // borrow a texture from another WAD
swap roof01 roof01~r box -1200 -400 -64 -200 900 600   // only world chunks whose centre is in the box
swap wall5 wall5b                                       // everywhere; any texture in the map or its pack
variant ruined
swap wall5 rubble_wall
```

* Build: `scripts/build-gamecube-disc.py` runs the `make` lines for every map that has a `.tvr`
  (`wt_apply_texture_variants`), appending the textures to `media/wt_<map>.gct` and staging the `.tvr` in
  `maps/`. `scripts/texture_variants_goldsrc.py` does the same by hand on an already staged pack.
* Run: `r_texvariant market` (set it in the session cfg before the map loads, or any time after). The world
  display lists draw a swapped batch as material `n_mats + swap`, so it sorts and binds like any material.
  With `r_texvariant ""` (the default) the map draws exactly as before. Log lines:
  `texture variant market on <map>: N swap(s), M on this map's textures` and one `swap -> <tex> bound` per swap.
* Limits: 64 swaps a variant and `n_mats + swaps <= 512`; a box tests chunk centres (chunks are cut per PVS
  cluster, so a box picks whole blocks of a street, not single faces); the CapFaces fallback path (no world
  DL for the map) ignores variants.

## 3. Mirrored maps

`python3 scripts/mirror_bsp_goldsrc.py maps/dod_charlie.bsp --axis x` writes `dod_charlie_mx.bsp`
(`--axis y` `_my`, `--axis xy` `_mxy`, the half turn). It is an ordinary map afterwards: the disc build
bakes its world DL, texture pack and prop pack, so the engine needs no switch and no memory.

* Geometry, boxes, planes, faces: mirrored with qbsp's plane form kept (a plane turned round swaps its node
  and clipnode children and its faces' sides) and every edge loop reversed, so hulls, the BSP tree and
  front faces are exactly as before (host test: 2000 random points land in the same leaf and hull contents).
* Texture vectors are mirrored with the vertices, so every vertex keeps its texture and lightmap coordinates
  and the lighting and visibility lumps are reused byte for byte. Textures are mirror images (a sign reads
  backwards).
* Entities: origins mirror, yaws turn (x: `180 - yaw`, y: `-yaw`), roll negates, pitch stays; studio props are
  not mirror-reversed themselves. worldspawn gets `"_mirror" "x"`, and the GX sky box draws mirrored the same
  way so the sun in the sky stays over the mirrored light and shadows.
* Film: `python3 -m tools.film.mirror <plan> --axis x` (film-gc) mirrors an already planned film's cameras,
  casts and effects onto the mirrored map; a fresh plan on `dod_charlie_mx` needs nothing.
* Not handled: rotating doors turn the other way round; side files keyed by map name (overviews, briefing
  text, bot waypoints, film-gc map areas) are made for the new name by their own tools.
