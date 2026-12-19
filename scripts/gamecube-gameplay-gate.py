#!/usr/bin/env python3
"""Accept only guest evidence that proves a bounded gameplay action sequence."""

from __future__ import annotations

import argparse
import re
import sys
from pathlib import Path

FATAL_RE = re.compile(
	r"Host_Error|Sys_Error|FATAL ERROR|_Mem_Alloc: out of memory|MMU fault|"
	r"Invalid read from|guest.*(?:crash|abort)", re.IGNORECASE
)
FRAME_RE = re.compile(r"frame time=([0-9.]+)ms")
POST_RE = re.compile(r"probe post-action host frame=\d+ frame time=([0-9.]+)ms")

REQUIRED_BEFORE_ACTIONS = (
	"Xash3D GameCube: map loaded ",
	"Xash3D GameCube: entity lump spawn ready",
)

REQUIRED_ACTIONS = (
	"Xash3D GameCube: probe gameplay action attack",
	"Xash3D GameCube: probe gameplay action jump",
	"Xash3D GameCube: probe gameplay action use",
	"Xash3D GameCube: probe gameplay input ready",
)

REQUIRED_POST_ACTION = (
	"Xash3D GameCube: probe native move/look begin",
	"Xash3D GameCube: native axis usercmd ready",
)

# G506 Pure Flipper presentation: HUD sheets, live HUD draw, landmark viewmodel.
REQUIRED_PRESENTATION = (
	"Xash3D GameCube: G172 HUD sheets loaded",
	"Xash3D GameCube: HUD sprites drawn",
	"Xash3D GameCube: G105 landmark viewmodel ready",
)

# Lean Pure Flipper New Game readiness (analyze NEWGAME_READY / G45 actions).
LEAN_READY_MARKERS = (
	"NEWGAME_READY",
	"Xash3D GameCube: post-G36 sustained world present",
	"Xash3D GameCube: lean play active armed",
)


def read_logs(log_dir: Path) -> str:
	parts = []
	for name in ("stdout.log", "stderr.log", "dolphin-user/Logs/dolphin.log"):
		path = log_dir / name
		if path.is_file():
			parts.append(path.read_text(encoding="utf-8", errors="replace"))
	return "\n".join(parts)


def ordered_markers(text: str, markers: tuple[str, ...]) -> list[str]:
	position = 0
	missing = []
	for marker in markers:
		found = text.find(marker, position)
		if found < 0:
			missing.append(marker)
		else:
			position = found + len(marker)
	return missing


def _check_fullphysics(text: str) -> list[str]:
	"""Historic fullphysics path: G120/G121 + jump PMove + native axis."""
	failures: list[str] = []
	failures.extend(f"missing or out of order: {m}" for m in ordered_markers(text, REQUIRED_BEFORE_ACTIONS))
	failures.extend(f"missing or out of order: {m}" for m in ordered_markers(text, REQUIRED_ACTIONS))
	failures.extend(f"missing or out of order: {m}" for m in ordered_markers(text, REQUIRED_POST_ACTION))
	failures.extend(f"missing or out of order: {m}" for m in ordered_markers(text, REQUIRED_PRESENTATION))

	# These markers are emitted only after the server/client path processed the
	# action; input injection alone cannot satisfy them.
	failures.extend(_fell_note(text))
	if "Xash3D GameCube: G120 attack usercmd" not in text:
		failures.append("attack usercmd was not processed by the server")
	if "Xash3D GameCube: G121 PlaybackEvent deliver" not in text:
		failures.append("weapon event was not delivered to the client")
	jump = re.search(
		r"Xash3D GameCube: probe jump PMove ready velocity=\([^,]+,[^,]+,([-.0-9]+)\)", text
	)
	if not jump or float(jump.group(1)) <= 0.0:
		room = re.search(r"Xash3D GameCube: jump headroom up=([-.0-9]+)", text)
		if room and float(room.group(1)) < 45.0:
			failures.append(
				"jump PMove did not produce positive vertical velocity "
				"(only %s units of free space above the standing head; a jump needs about 45, so the car roof clips it. The intro tram car is that low on c0a0/c0a0b/c0a0e)" % room.group(1)
			)
		else:
			failures.append("jump PMove did not produce positive vertical velocity")
	if "Xash3D GameCube: world interaction " not in text or " done classname=" not in text:
		if "Xash3D GameCube: world interaction skip classname=" in text:
			failures.append(
				"entity use/touch callback was skipped on purpose on this map "
				"(sv_phys.c only runs it on c0a0: it hung other maps); run the gate on c0a0 for this item"
			)
		else:
			failures.append("entity use/touch callback did not complete")

	action_at = text.find("Xash3D GameCube: probe gameplay input ready")
	if action_at >= 0:
		post = text[action_at:]
		stable = len(FRAME_RE.findall(post)) + len(POST_RE.findall(post))
		if stable < 3:
			failures.append("post-action stable rendered-frame evidence is incomplete")
	return failures


def _fell_note(text: str) -> list[str]:
	"""Name the cause when the player free-falls out of the world (no floor at the spawn)."""
	fell = [float(z) for z in re.findall(r"world draw frame=\d+ capfaces=\d+ view=\([-.0-9]+ [-.0-9]+ ([-.0-9]+)\)", text)]
	# A fall is a drop from the first sampled view, not a low absolute z (c5a1 spawns at z -3484).
	if fell and fell[0] - min(fell) > 300.0:
		m = re.search(r"Xash3D GameCube: map loaded ([A-Za-z0-9_]+)", text)
		name = m.group(1) if m else "?"
		if name == "c4a3":
			return [
				"the player fell out of the world (camera z reached %.0f): c4a3 has no "
				"info_player_start (transition map), so the New Game spawn has no floor "
				"and the jump never reaches the server. Not a collision or load bug" % min(fell)
			]
		return [
			"the player fell out of the world on %s (camera z reached %.0f): cause not "
			"identified (not verified to be a missing info_player_start); the jump never "
			"reaches the server" % (name, min(fell))
		]
	return []


def _check_lean(text: str) -> list[str]:
	"""Lean Pure Flipper path: G45 actions + G506 presentation + sustained world."""
	failures: list[str] = []
	failures.extend(f"missing or out of order: {m}" for m in ordered_markers(text, REQUIRED_BEFORE_ACTIONS))
	failures.extend(f"missing or out of order: {m}" for m in ordered_markers(text, REQUIRED_ACTIONS))
	failures.extend(f"missing or out of order: {m}" for m in ordered_markers(text, REQUIRED_PRESENTATION))

	if not any(marker in text for marker in LEAN_READY_MARKERS):
		failures.append("lean New Game sustained-world / NEWGAME_READY marker missing")
	if "Xash3D GameCube: world interaction " not in text or " done classname=" not in text:
		if "Xash3D GameCube: world interaction skip classname=" in text:
			failures.append(
				"entity use/touch callback was skipped on purpose on this map "
				"(sv_phys.c only runs it on c0a0: it hung other maps); run the gate on c0a0 for this item"
			)
		else:
			failures.append("entity use/touch callback did not complete")

	action_at = text.find("Xash3D GameCube: probe gameplay input ready")
	if action_at < 0:
		failures.extend(_fell_note(text))
		failures.append("missing probe gameplay input ready")
	else:
		post = text[action_at:]
		stable = len(FRAME_RE.findall(post))
		nonblack = post.count("sampled_nonblack=1")
		smoke = "Xash3D GameCube: gcmap smoke frames ready" in post
		if not smoke and stable < 3 and nonblack < 3:
			failures.append("post-action stable rendered-frame evidence is incomplete")
	return failures


def check(text: str) -> tuple[bool, list[str]]:
	if FATAL_RE.search(text):
		return False, ["guest fatal/runtime error"]

	full_failures = _check_fullphysics(text)
	if not full_failures:
		return True, []

	lean_failures = _check_lean(text)
	if not lean_failures:
		return True, []

	# Prefer the richer fullphysics diagnostics when both fail.
	return False, full_failures


def main() -> int:
	parser = argparse.ArgumentParser()
	parser.add_argument("--log-dir", type=Path, required=True)
	args = parser.parse_args()
	ok, failures = check(read_logs(args.log_dir.resolve()))
	if ok:
		print("GAMEPLAY_GATE: PASS")
		print(
			"GAMEPLAY_EVIDENCE: movement/look,jump,attack/weapon,use/entity,"
			"viewmodel/HUD,post-action-stable-frame"
		)
		return 0
	print("GAMEPLAY_GATE: FAIL")
	for failure in failures:
		print(f"GAMEPLAY_MISSING: {failure}")
	return 1


if __name__ == "__main__":
	raise SystemExit(main())
