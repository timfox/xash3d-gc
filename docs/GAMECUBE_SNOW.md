# Snow cover (winter variants of any map)

`ref/gx/r_gx_snow.c` lays snow over a map at draw time, the way a GameCube game
of the period would: no new map data, no per-vertex work, a few TEV stages.

## Turning it on

Put these in a session cfg (or type them in the console):

```
r_snow 1            // amount, 0 = off (default), 0.5 = a light dusting
r_snow_fade 24      // how far down the sides the snow fades, in units
r_snow_color "232 238 248"
r_snow_res 256      // snow line map: 256 (64 KiB) or 128 (16 KiB) texels across
r_snow_props 1      // props and brush entities too
r_snow_debug 1      // log per-entity decisions (first 16)
```

The first frame with `r_snow` on builds the map's snow line (log line
`snow line <map> 256x256 cell=... z=... open=... covered=... in N ms`).

## Where snow lands

* **Only where the sky sees it.** For every column of the map a walk goes down
  hull 0 from above the map, through the sky brushes and the open air under
  them, to the first thing a flake would land on. That height is the column's
  snow line. Air that is not under the sky (inside a house, a tunnel, a
  bunker) marks its column covered, so floors there stay bare.
* **On the top, fading down.** Each pixel compares its own height with its
  column's snow line in the TEV: at the line it is white, below it the snow
  fades out over `r_snow_fade` units. A wall, a crate or a sandbag gets a white
  cap that runs a little way down its sides; the underside of a thick roof
  gets none.
* **Props and brush entities** are not in the snow line (it is built from the
  world only). Their line is the higher of the column's and their own top, so
  an outdoor crate is capped and the same crate under a roof is not.
* **Never on:** players, film soldiers (studio models with 16+ bones),
  attachments (`MOVETYPE_FOLLOW`), see-through entities, water and `$envmap`
  materials, the view model, particles and sprites.

## How it is drawn

Three planar texgens from the vertex position (GX_TG_POS):

| texgen | texture | what |
| --- | --- | --- |
| x, y over the map | snow line, I8 N x N, TEXMAP5 | height of the column's snow line |
| z over the tops' range | ramp, I8 256 x 4, TEXMAP6 | the pixel's own height in the same 8-bit scale |
| x, y skewed by z | grain, I8 64 x 64, TEXMAP7 | breaks up the fade edge; the skew stands in for triplanar on walls |

Coverage is built in TEVREG1 alpha: `line - margin - z`, scaled up by 2..256 in
x4/x2 stages so the fade spans `r_snow_fade` units, inverted and multiplied by
the grain. The snow colour is lit by the surface's own light (lightmap page on
the world, vertex light on CPU studios, the light grid on DL props and brush
entities) and lerped over the lit colour; alpha passes through, so masked
textures keep their holes. World batches add 7-9 stages after their material
stages; a material that would pass 16 stages or 8 texgens is left without snow.
Brush entities get a blended second pass of their faces at equal depth.

Texture matrices TEXMTX3/5/9, konst colours K2 (snow colour) and K3 (margin,
entity top, amount) are the snow's.

## Limits

* 8 bits of height over the tops' range: about 4 units a step on a typical DoD
  map; a step is the smallest fade the snow can show.
* One snow line per column: an overhang thinner than the fade gets a little
  snow on its underside, and the ground within one cell of a tall wall takes
  some of the wall's line (reads like the snow shadow beside a building).
* Brush entities used as roofs are not in the snow line.

## Memory

The snow line map takes 64 KiB at 256 or 16 KiB at 128, plus 5 KiB of ramp
and grain on the heap. It goes in the world-array spill when the spill keeps
64 KiB free after it (it dies with the map and is built again on the next),
else on the MEM1 heap when 48 KiB stays free after it, else at a smaller size,
else snow stays off for that map with `snow off: heap free ..., spill free ...`
in the log. The build line says where it went and what was left. A dod_kalt
film capture had only 82 KiB of heap at the first snowy frame, so the heap is
the last resort. `r_snow 0` drops the map. The wall dilation works in place.

## Snowpack model (`r_snow 2`)

`r_snow 2` keeps the snow cover above and adds one studio model per map,
`maps/<map>_snow.mdl`: a walkable blanket of snow a couple of units deep over
every surface the sky reaches, with soft lumps and drifts against walls,
tapering to nothing at roof edges, drops and doorways. It is made offline
from the BSP by film-gc `tools/film/snowpack.py` (the same sky walk as the
snow line, a metaball/SDF depth field, a decimated mesh cut into body parts of
at most 1000 vertices, and one fullbright skin with the map's lightmaps baked
in). The client links it at the world origin every frame; it has no
collision, so boots sink into it. A map without the file logs
`snowpack: no maps/<map>_snow.mdl` once and draws the cover only. The model's
size is reported by the tool (about 130 KiB at the default 3000 vertices and a
128x128 skin); the load line logs the heap before and after.
