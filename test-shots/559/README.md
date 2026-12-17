# PR 559 test shots

Commit: 31cf0fbee5 ("GameCube: read out-of-table entities when flushing a delta packet").
Build: `scripts/build-gamecube.sh --game-profile=halflife1` (DOL in a retail-layout ISO), run in Dolphin
on ceres with the chapter-sweep autopilot (`scripts/gamecube-chapter-sweep.sh`), frames taken from
Dolphin's own frame dump (DumpFrames), scaled from 640x528 to 640x480.

| File | Map | Ride | Notes |
|---|---|---|---|
| c1a2-elevator.png | c1a2 (start of the Office Complex route) | ride-20261216-174716-sweep, dump frame 1000 | Run reached c1a2 → c1a2a → c1a2b → c1a2c → c1a2b in 10 min: no fatal, no Host_Error, no freeze, 0 CL_FlushEntityPacket / bad-delta lines. |
| c1a2-corridor.png | c1a2 route, about 1.5 min in (c1a2a/c1a2b) | ride-20261216-174716-sweep, dump frame 1950 | Same ride. |
| c4a3-nihilanth-chamber.png | c4a3 | ride-20261216-181104-sweep, dump frame 3500 | No fatal or Host_Error. Dolphin exited after about 4 min, before any c5a1 transition; heap free was about 5 KB with 1201 FileSystem alloc failures. |
