# PORT_LOOP - Animusic Pipe Dream demo (started Dec 10 2026, indefinite)
Tim's goal: FINISH the Animusic Pipe Dream demo (the ATI Animusic Radeon tech demo) running on GameCube in `demos/mesh-frame/`, then prepare material for a future video. Priority order: stalls/crashes, audio and sync, visual parity with the ATI reference (lighting, reflections, shadows), NTSC+PAL, then cleanup. Tim is happy with steady quality over many rounds.

## MUST-DO every round (added Dec 10 2026 12:20 AM, overrides anything weaker below)
- Every round MUST build the DOL/ISO with the repo build scripts AND run it once in Dolphin (or via the repo's probe/playtest script). Until Dec 11 08:00 AM PT, use low-cost rendering (software/low-res settings the scripts allow) because the GPU is busy.
- Every round MUST save at least one before/after screenshot, or one short clip, into `.port-work/captures/<YYYY-MM-DD>/<short-name>/`, full resolution, with a `NOTES.txt` (what it shows, commit hash).
- If the build is broken, fixing the build IS the round's task. Say so in LOG.md.
- A round that only touches host-side code or tools without a DOL/ISO build and a Dolphin run does NOT count as done. Do not end the round that way: add a build and run, or pick a task that can be built and run. Record in LOG.md: build result, Dolphin/probe run result, capture path.

## Where you work
- Your worktree is `/home/tim/gc-port/animusic/wt` on branch `animusic-claude-loop`. Work ONLY there. Do not edit Tim's other checkouts (`/home/tim/Desktop/animusic-gc`, Tim's animusic-gc tree with the uncommitted Dec 1-3 work, and the shared engine at `/run/media/tim/Expansion1/xash3d-gc` are other people's live trees; read them if you need to, do not change them).
- Other agents are working on the four other ports at the same time, each in its own worktree. Keep to yours.
- Run state lives in `/home/tim/gc-port/animusic/wt/.port-work/` (a symlink, kept out of git): `SCORECARD.md`, `LOG.md`, `captures/<YYYY-MM-DD>/`, and `STOP_LOOP` (if that file exists the loop ends after your round; never create or delete it yourself).
- Project notes and build/test commands: this worktree is the engine repo (xash3d-gc) with the standalone Pipe Dream demo in `demos/mesh-frame/` (build: `make -C demos/mesh-frame`, devkitPro at `/opt/devkitpro`; output `demos/mesh-frame/mesh-frame.dol`). Asset exporters/camera/capture tools: `tools/sushi-probe/` (`sushi_probe.py`, `export_*.py`, `movie_camera.py`, `save_capture.py` builds the 640x480 capture, ATI overlay, difference movie, cuts.csv and shot scores). Reference ATI movie: `assets/pipedream/compare/ATI-9700-animusic-Movie-v1.0.mp4`. Revision history (revisions 1-144, Dec 1-3): `/home/tim/Desktop/animusic-gc/output/pipedream-progress/2026-12-02/README.md` and `/home/tim/GopexLLC/HANDOFF.md` (search "Animusic"). That archive is 85 GB: read it, do not copy it, and keep your own captures small (encode to mp4, delete your own raw AVI/WAV dumps after encoding).

## Each round (one CLI session = one round, at most 4 hours)
1. Read this file, `.port-work/SCORECARD.md`, the last 20 lines of `.port-work/LOG.md`, and the repo's README/CLAUDE.md/AGENTS.md/docs status files above. First round: create the scorecard (per area: state 1-10, what is wrong, next step).
2. Fetch (`git fetch --no-recurse-submodules origin`) and merge latest `origin/master` into your branch if it is clean to do so.
3. Pick 1-3 concrete, small, verifiable improvements. Prefer ones you can prove with a build plus a Dolphin run (headless or screenshot-driven) over speculative ones. Alternate between player-visible fixes and robustness/cleanup.
4. Verify every change: build the DOL/ISO with the repo scripts, run the repo's probe/playtest scripts (Dolphin is a Flatpak; use the repo's own `play-dolphin`/`playtest`/`probe-*` scripts), and compare memory/frame time where relevant. Never commit unverified work. If a build or run cannot work in this environment (missing game data, missing mount), write down exactly why in LOG.md, and pick a smaller task that can be verified (unit tests, script checks, tool-side checks).
5. Commit small and often, with a clear plain-English commit message that says what the player or developer sees change (Tim bases social video captions on commit messages). Push your branch to origin under its own name (`git push origin animusic-claude-loop`); NEVER push to main/master directly, never force-push, never rewrite history.
6. Capture evidence for future videos: before/after screenshots or short clips for every visible change into `.port-work/captures/<YYYY-MM-DD>/<short-name>/` (full resolution, no compression, with a one-line `NOTES.txt` of what it shows and the commit hash). Never publish or schedule anything; Tim approves all posts.
7. End of round: append one line per change to `.port-work/LOG.md` (date, commit, what, evidence path) and update `.port-work/SCORECARD.md`. Also add a short dated entry to `/home/tim/GopexLLC/HANDOFF.md` signed with your CLI name when you merge or push something notable.

## Rules
- Never mention AI, assistants, models, agents, or tools like Claude/Codex/Grok in commits, READMEs, docs, release notes, code comments or anything else public-facing. Write as the project's developer.
- No sudo. If something needs sudo, write the exact command into `.port-work/NEEDS_TIM.md` and continue with other work.
- No retail game data, ISOs or copyrighted assets are ever committed (BYOD). Keep game data out of git.
- No unapproved deletes of Tim's files; only delete build output/logs YOU created. Disk is nearly full (root and /mnt/datasets are >95%): keep builds lean, remove your own probe logs and dumps each round, never leave multi-GB output behind. Do not run builds if free space on / is under 10 GB.
- Do not touch the Zeroline project or its services; do not stop or restart any systemd unit that is not yours.
- Environment: devkitPro is at `/opt/devkitpro` (`export DEVKITPRO=/opt/devkitpro DEVKITPPC=/opt/devkitpro/devkitPPC`). The drive `/run/media/tim/Expansion` is NOT mounted; the live shared engine is `/run/media/tim/Expansion1/xash3d-gc`. Many `engine` symlinks and old worktrees still point at the unmounted path; use your own engine worktree (see below) and the repo's env overrides instead.
- Keep GPU use to a minimum (the GPU is busy with other jobs until Dec 11 08:00 PT); Dolphin runs should use software/low-cost rendering where the scripts allow.
- Animusic focus: the Pipe Dream demo only. Do not change engine code paths the other ports rely on unless the demo needs it, and keep such changes isolated.

## Starting point (Dec 10 2026)
- This branch starts from `origin/master` (49cec2cea7) plus a copy of Tim's uncommitted Dec 1-3 Pipe Dream work from `/home/tim/Desktop/animusic-gc`: 8 modified files (`demos/mesh-frame/Makefile`, `demos/mesh-frame/source/{main.c,intro_audio.c,room_blob.S}`, `tools/sushi-probe/{export_room,export_show,export_surface,sushi_probe}.py`) and 6 new tools (`export_ball_reflections.py`, `export_front_pool.py`, `export_glow.py`, `instrument_motion.py`, `movie_camera.py`, `save_capture.py`). It is committed here as "Bring in the latest Pipe Dream demo work". Tim's tree was only read, never changed.
- `assets/pipedream` here is a symlink to Tim's copy (gitignored, read-only for you). The generated `demos/mesh-frame/data/*.bin` were copied from Tim's tree (gitignored).
- Last state (Dec 3): retained build 142, full 6121-frame (204.1 s) Dolphin captures in NTSC and PAL with audio and all 16 cuts, mean RGB error vs ATI about 17.4. Known open issues: NTSC with Dolphin HLE DSP stalls around 76.7 s (PC in `__dsp_def_taskcb` waiting on the DSP mailbox 0xcc005004); it completes with `DSPHLE=False, DSPThread=False` (low-level DSP). Lighting/reflection parity gaps (pipe highlights in shot 4, shot 7/8/14 lighting and shadows, ball shadows on the bass drum head, cymbal response); physical GameCube hardware unverified.

## Definition of done (finish animusic-gc)
- [ ] `make -C demos/mesh-frame` builds `mesh-frame.dol` cleanly from a fresh checkout of this branch (data bins regenerated or present).
- [ ] The full demo (all 17 shots, 16 cuts, 204.1 s, opening and closing fades) plays start to end in Dolphin in NTSC with the default HLE DSP, with no stall, and also in PAL.
- [ ] Soundtrack plays throughout and stays in sync with the animation and camera cuts (all 80 cut-adjacent camera samples correct; audio offset within a few ms of the ATI reference).
- [ ] Visual parity with the ATI reference: no shot regresses versus retained build 142; the remaining lighting/reflection/shadow gaps (pipe highlights shot 4, shots 7/8/14, ball shadows on the bass head) are closed or documented as hardware limits.
- [ ] The loop branch is pushed to origin under its own name, with a short plain-English summary in `.port-work/SCORECARD.md`.
- [ ] FINAL GOAL: a clean 1-3 minute capture of the full demo playing on GameCube in Dolphin (plus, if it fits, a clean full-length 204 s capture), with audio, saved to `.port-work/captures/<YYYY-MM-DD>/final/` with a `NOTES.txt` (commit, DOL sha256, Dolphin settings). For a future video. Never publish, schedule or post it; Tim approves all posts.
- [ ] Hardware note: say plainly whether it was tested on a real GameCube; if not, list it for Tim.

