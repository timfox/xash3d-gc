"""Audio telemetry counters start from zero on every backend init."""
import re
from pathlib import Path

SRC = Path(__file__).resolve().parents[1] / "engine/platform/gamecube/snddma_gamecube.c"


def body(name):
	text = SRC.read_text()
	start = re.search(rf"^static qboolean {name}\( void \)\n\{{", text, re.M).start()
	return text[start:text.index("\n}\n", start)]


def test_real_init_clears_ring_resets():
	assert "gc_audio_ring_resets = 0;" in body("GCube_RealAudioInit")


def test_null_init_clears_ring_resets():
	assert "gc_audio_ring_resets = 0;" in body("GCube_NullAudioInit")
