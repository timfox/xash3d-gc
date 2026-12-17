# Snow cover (winter variants of any map)

`ref/gx/r_gx_snow.c` lays snow over a map at draw time, the way a GameCube game
of the period would: no new map data, no per-vertex work, a few TEV stages.

## Turning it on

Put these in a session cfg (or type them in the console):

```
r_snow 1            // amount, 0 = off (default), 0.5 = a light dusting
r_snow_fade 24      // how far down the sides the snow fades, in units
r_snow_color "232 238 248"
r_snow_res 256      // snow line map: 256 (128 KiB) or 128 (32 KiB) texels across
r_snow_props 1      // props and brush entities too
r_snow_peak 1       // brightest the lit snow gets (1, 0.875 or 0.75); under 1 gives glints headroom but warm light then reads cream
r_snow_shade 0.25    // lift snow in shade toward the light (0 off, .125/.25/.375/.5; one TEV stage): shaded streets read as grey slush without it
r_snow_debug 1      // log each model's snow decision once (first 48 models); 2 also draws the snowpack flat red
r_snowfall 400      // falling flakes around the camera, 0 = none (default), up to 768
r_snowfall_wind "10 4"  // their drift, x y units a second
r_snowglint 128     // sparkles on the lying snow, most a frame, 0 = none (default), up to 256
r_snowglint_sun "0.4 0.3 0.87"  // where the glints' light comes from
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
* **Right up to the walls.** Next to a tall wall the snow line takes the roof's
  height (so the wall itself is not white top to bottom), which used to leave
  the street a bare strip one cell wide at the wall's foot and narrow alleys
  bare. Each column also keeps a ground line, the lowest line of its 3x3
  neighbours plus half the fade and 8 units, and any world pixel at or under
  it takes cover too: the street is white right to the wall and the snow
  drifts a little way up its foot.
* **Props and brush entities** are not in the snow line (it is built from the
  world only). Their line is the higher of the column's and their own top, so
  an outdoor crate is capped and the same crate under a roof is not.
* **Small props get a lid.** On a prop the fade is at most a quarter of its
  height (never under 2 units or one height step), so an 8-15 unit present, a
  snowball or a turkey gets a snowy top instead of going white all over.
* **Baked map props** (the prop pack: env_models without a targetname, such as
  dod_kalt's Sherman) take the snow stages in the prop-pack draw, by their
  world box: one cap at the prop's highest point fading down (the Sherman's
  turret top), and `r_snow_prop_normals 1` (on by default) also snows faces
  within about 25 degrees of up at any height, from the pack's vertex normals,
  so the Sherman's deck and fenders are white and its sides stay dark (Dolphin
  2026-12-16). A value of 0.55-0.95 sets the lowest up-component; 0 turns it
  off. The old 0.55-0.85 ramp washed the sides pale (smoothed normals).
* **Vehicles and other studio props** draw on the CPU studio path while they take
  snow (the display-list fast path has no snow stages), so a tank's hull and
  turret are capped.
* **Never on:** flags (any model with `flag` in its name), players, film soldiers and other characters (a Bip01, pelvis or spine bone; a tank with many track bones still gets snow),
  attachments (`MOVETYPE_FOLLOW`), see-through entities, water and `$envmap`
  materials, the view model, particles and sprites.

## How it is drawn

Three planar texgens from the vertex position (GX_TG_POS):

| texgen | texture | what |
| --- | --- | --- |
| x, y over the map | snow line, IA8 N x N, TEXMAP5 | alpha: the column's snow line; intensity: its ground line |
| z over the tops' range | ramp, I8 256 x 4, TEXMAP6 | the pixel's own height in the same 8-bit scale |
| x, y skewed by z | grain, I8 64 x 64, TEXMAP7 | breaks up the fade edge; the skew stands in for triplanar on walls |

Coverage is built in TEVREG1 alpha: `line - margin - z`, scaled up by 2..256 in
x4/x2 stages so the fade spans `r_snow_fade` units, inverted and multiplied by
the grain. The snow colour is lit by the surface's own light (lightmap page on
the world, vertex light on CPU studios, the light grid on DL props and brush
entities) and lerped over the lit colour. On the world, the ground cover runs
beside it in TEVREG1's colour (`ground line - z`, the same scaling, times the
grain) and the two are added before the lerp; alpha passes through, so masked
textures keep their holes. World batches add 8-10 stages after their material
stages; a material that would pass 16 stages or 8 texgens is left without snow.
Brush entities get a blended second pass of their faces at equal depth.

Texture matrices TEXMTX3/5/9, konst colours K2 (snow colour) and K3 (margin,
entity top, amount) are the snow's.

## Limits

* 8 bits of height over the tops' range: about 4 units a step on a typical DoD
  map; a step is the smallest fade the snow can show.
* One snow line per column: an overhang thinner than the fade gets a little
  snow on its underside. The ground line works by height alone, so a floor
  indoors at street level within one cell of an outside wall takes it too (a
  little snow just inside a door).
* Brush entities used as roofs are not in the snow line.

## Memory

The snow line map takes 128 KiB at 256 or 32 KiB at 128, plus 5 KiB of ramp
and grain on the heap. It goes in the world-array spill when the spill keeps
64 KiB free after it (it dies with the map and is built again on the next),
else on the MEM1 heap when 48 KiB stays free after it, else at a smaller size,
else snow stays off for that map with `snow off: heap free ..., spill free ...`
in the log. The build line says where it went and what was left. A dod_kalt
film capture had only 82 KiB of heap at the first snowy frame, so the heap is
the last resort. `r_snow 0` drops the map. The wall dilation works in place.

## Falling snow (`r_snowfall`)

`r_snowfall N` fills a box that rides with the camera (448 units each way
across, 320 over the eye, 192 under it) with about N flakes. They hold no state
and take no memory (a dod_kalt capture had 41 KiB of heap): the box is cut into
columns on a grid that drifts with `r_snowfall_wind`, one flake to a column,
its place, fall speed and sway hashed from the column and its height from the
time, so a capture repeats frame for frame. A flake draws only while it is above
its column's snow line in a column under the sky, so nothing falls inside a
building, under a roof or through an arcade; it fades in and out at the box's
top, bottom and edge, and none draws nearer than 16 units to the lens. Small
blended soft dots (a six-sided fan on the white texture, faded to nothing
at the rim) in the snow colour, drawn after the
Christmas lights in the effects pass. It needs `r_snow` on (it reads the snow
line); `snowfall N flakes in the box, M drawn` is logged once.

## Snow glints (`r_snowglint`)

Tiny four-rayed white stars on lying snow, the SSX3 kind. Lit snow clipped
to white in sunlight left them nothing to add, so the snow's light stops at
`r_snow_peak` below 1 (one more TEV stage, taken only when the material has
one to spare). It is 1 by default: at 0.875 dod_kalt's warm sun turned the snow
cream. At 1 the glints show where the snow is not blown out (shade, dusk). A fixed scatter of ice
facets is hashed from a 20-unit world grid (so a glint stays put on the
ground), each with its own tilt of up to ~25 degrees. A facet flashes only when
it mirrors `r_snowglint_sun` into the lens, so glints come and go as the camera
moves, with a slow twinkle on top. They sit on the snow line within 360 units
of the camera, only in columns under the sky whose roof and ground lines agree
(open snow, not beside a wall). No heap and no state; `snow glints drew N` is
logged once.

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
