# Cinematic camera

Keyframed camera paths for cut scenes, short films and documentary capture.
A shot is a `.cam` text file under the game's `cine/` folder. While a shot
plays, the path owns the view (eye, angles, field of view), the HUD and the
weapon are hidden, and game time is locked to the film frame rate so every
rendered frame is exactly one film frame, however slowly the machine or
emulator renders it.

Code: `engine/client/cine_path.c` (path parsing and sampling, pure C, host
tested by `tests/test_cine_path.py`) and `engine/client/cl_cine.c` (console
commands, time lock, frame stamp). The view is applied in `V_RenderView`
(`cl_view.c`) and, on the GameCube CapFaces/WorldDL route, in
`GC_RenderNewGameWorldFrames` (`vid_gamecube.c`), after every probe aim.

## `.cam` format

```
cam 1
# t     x      y      z    pitch  yaw  roll  fov  mode
key 0    -1200  -3000  -150  -4     80   0     70   smooth
key 4    -1100  -2400  -120  -6     85   0     70   smooth
key 8    -900   -1800  -40   -10    95   0     60   hold
key 10   300    1200   250   20     -90  0     75
```

- `t` seconds, increasing. The last key's time is the shot length.
- `pitch yaw roll` in degrees, engine convention (positive pitch looks down).
  Angles are unwrapped key to key, so 350 → 10 turns 20 degrees.
- `fov` horizontal, 1..170.
- `mode` applies to the segment that starts at this key:
  `smooth` (default) is a Catmull-Rom style curve through the neighbouring
  keys that eases in at the first key and out at the last; `linear` is
  constant speed; `hold` (or `cut`) stays on this key until the next one.
- At most 64 keys a shot (2.3 KiB of BSS on the Cube).

### Lens: focus and depth of field

```
key 0  -600 -2200 40  2 80 0  22  smooth focus=380 blur=10
key 3  -580 -2180 40  2 82 0  22  focus=1400          # pull to the tree line
key 5  -560 -2160 40  2 84 0  22  hold focus=0         # autofocus from here
```

- `focus=<units>` is the distance that is sharp; `focus=0` focuses on the
  middle of the frame: five traces from the lens a little apart
  (`cine_autofocus`, the nearest but one), eased in about 0.2 s. Dolphin
  returns no depth to `GX_PeekZ`, so the renderer's readback is only the
  fallback.
- `blur=<px>` is the blur circle, in 640-wide pixels, of something at
  infinity. 0 turns the depth of field off. A long lens wants more: about
  4 at 70 degrees, 8 to 12 at 25 degrees or less.
- Both are optional and carry over from the previous key. Between two keys
  focus is pulled in dioptres (1/distance) with an ease in and out, which is
  how a focus puller turns the ring; a `hold` key holds it.
- A shot whose keys name neither uses `cine_dof_blur` (default 0) with
  autofocus, so a session cfg can give every shot a lens.

The GameCube renderer (`ref/gx/r_gx_dof.c`) copies the frame once at half
size and lays blurred copies over it at the distances where the blur circle
reaches each of a few sizes, using the depth test, behind and in front of the
focus. `r_dof 0` turns it off, `r_dof_debug 1` tints each layer (blue behind,
orange in front), `r_dof_debug 2` logs the focus every 30 frames. The log's
first `dof focus=` line names the focus, the blur and the layer count.

### Distance haze

`r_haze "start end r g b"` (units, 0..255; `""` = off) fogs the world, brush
entities and soldiers alike from `start` to full colour at `end`, so the far
side of a field greys out like air. Sprites and particles draw after it
without haze (an additive flash pushed toward a grey would glow). A MOHAA map's
own far plane wins over it. For example `r_haze "900 14000 148 152 150"`.

A shot can roll its own haze with keys, like MOHAA's scripted `$world farplane`
changes: `haze=<start>,<end>` or `haze=<start>,<end>,<r>,<g>,<b>` (colour
defaults to 150 156 160), `haze=off` to clear. It carries over to later keys
like the lens, eases between two hazy keys that are not `hold`, and wins over
`r_haze` while the shot plays (the engine writes it to `cine_haze` each frame).

```
key 0  -600 -2200 40  2 80 0  40  smooth haze=3000,16000
key 6  -560 -2160 40  2 84 0  40  haze=300,2400,170,172,168   # fog rolls in
key 9  -540 -2140 40  2 86 0  40  hold
```

## Console

| Command / cvar | |
|---|---|
| `cine_play <name> [preroll]` | play `cine/<name>.cam`; starts when the world is up, after `preroll` seconds held on key 0 |
| `cine_stop` | hand the view back |
| `cine_mark [t] [mode]` | print a key for the current view and append it to `cine/marks.cam`: fly the map in noclip, mark, then set times |
| `cine_info` | shot, clock, frame |
| `cine_fps 30` | game time step while a shot plays (0 = real time) |
| `cine_hud 0` / `cine_viewmodel 0` | draw the HUD / weapon during a shot |
| `cine_stamp 1` | draw the frame stamp |
| `cine_capture 0` | desktop builds: write `cine/<name>/fNNNNN.tga` every frame |
| `cine_onend ""` | console text when a shot ends, e.g. `cine_play shot02` to chain shots |
| `cine_dof_blur 0` | depth of field for shots whose keys set no lens (px at infinity, autofocus) |
| `cine_focus` / `cine_blur` | the playing shot's lens, set every frame for the renderer |
| `cine_haze` | the playing shot's haze= keys ("start end r g b", "off", "" = none), set every frame |
| `r_dof 1` / `r_haze ""` | GameCube: depth of field on/off; distance haze, see above |

The log prints `CINE START <name> ...` and `CINE DONE <name> frames=N` for
capture scripts.

## Frame stamp

Dolphin's DumpFrames writes every frame the console shows, which on a slow
frame means the same picture twice, or none. While a shot plays the engine
draws a 20-cell strip along the top-left edge (each cell 1/80 of the screen
width, square): cell 0 white, cells 1..17 the frame number LSB first, cell
18 even parity, cell 19 black. The assembler in dod-gc
(`tools/film/`) reads it, keeps one image per frame number, fills a missed
number with the previous image, and crops the strip away with the letterbox.
Preroll frames carry no stamp and are dropped.

## Film actors' feet (GameCube)

Film actors (dod-gc's tagged props) get their feet put on the ground after
the bones are set up (`ref/gx/r_studio.c`, `R_GXFilmGround`):

- Flat floor: a foot or toe that a pose fade or a retargeted clip puts
  under the floor bends its knee until it is back on it (`-gcnofootik` off).
- Uneven ground: each foot traces hull 0 for its own ground (a hill, a bank,
  a step, rubble). A planted foot over falling ground lowers the hips to it,
  eased at 48 units a second and at most 14 units (under half the leg
  height), and the uphill leg folds to stand on its higher ground.
  `r_film_footslope 0` (settable from a session cfg on a disc boot) or
  `-gcnofootslope` keeps the flat floor. The traces pass `PM_WORLD_MESH`, so
  on converted MOHAA maps they also hit the LOD terrain in the `.mcol` mesh
  (other point traces still skip it).
