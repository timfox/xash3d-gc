from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def test_gamecube_console_line_table_fits_the_boot_heap():
	src = (ROOT / "engine/client/console.c").read_text()
	gc = src.index("#if XASH_GAMECUBE\n// the line table is one boot allocation")
	block = src[gc:src.index("#else", gc)]
	assert "#define CON_MAXLINES\t512\t" in block
