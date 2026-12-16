"""printf's float bignums must survive an exhausted heap."""
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_float_formatting_has_a_reserve_when_the_heap_is_full():
	stack = (ROOT / "scripts/waifulib/gamecube_ogc_stack.py").read_text()
	mem = (ROOT / "engine/platform/gamecube/mem_gamecube.c").read_text()
	assert "-Wl,--wrap=_calloc_r" in stack
	body = mem.split("void *__wrap__calloc_r(", 1)[1].split("\n}\n", 1)[0]
	# only _Balloc may get reserve blocks: anything else could free() them
	assert "(uintptr_t)_Balloc" in body
	assert "from >= 0x100" in body
