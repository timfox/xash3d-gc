"""Host test: the saved-settings blob round-trips and rejects damage."""
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

ROOT = Path(__file__).resolve().parents[1]
GC = ROOT / "engine/platform/gamecube"


class SettingsBlobTests(unittest.TestCase):
    def test_blob(self):
        compiler = shutil.which("cc")
        if not compiler:
            self.skipTest("host C compiler unavailable")
        with tempfile.TemporaryDirectory() as tmp:
            binary = Path(tmp) / "settings_blob"
            subprocess.run(
                [compiler, "-std=c99", "-Wall", "-Wextra", "-Werror", "-fsanitize=address,undefined", "-I", str(GC),
                 str(GC / "settings_blob.c"), str(ROOT / "tests/fixtures/gamecube_settings_blob_test.c"),
                 "-o", str(binary)],
                check=True,
            )
            result = subprocess.run([str(binary)], check=True, capture_output=True, text=True)
            self.assertIn("settings blob ok", result.stdout)


if __name__ == "__main__":
    unittest.main()


def test_card_work_area_outlives_the_mount():
	"""libogc keeps a card that needs formatting attached to the work area."""
	src = (Path(__file__).resolve().parents[1] / "engine/platform/gamecube/card_gamecube.c").read_text()
	mount = src[src.index("static gc_card_status_t GC_CardMountEx"):src.index("static gc_card_status_t GC_CardMount( void )")]
	broken = mount.index("ret == CARD_ERROR_BROKEN || ret == CARD_ERROR_ENCODING )\n\t{")
	assert broken < mount.index("GC_CardUnmount();", broken) < mount.index("return GC_CARD_NEEDS_FORMAT", broken)
	fmt = src[src.index("static void GC_CardFormat_f"):src.index("void GC_CardInit( void )")]
	assert fmt.index("GC_CardMountEx( true )") < fmt.index("CARD_Format(") < fmt.index("GC_CardUnmount();\n\tst =")


def test_saved_settings_load_between_configs_and_command_line():
	"""Saved settings replace config.cfg values, and an explicit +set still wins."""
	src = (Path(__file__).resolve().parents[1] / "engine/common/host.c").read_text()
	load = src.index("GC_CardStartupLoad();")
	assert src.index('Cbuf_AddText( "exec config.cfg\\n" );') < load < src.index("Cbuf_ExecStuffCmds();\t// execute stuffcmds (commandline)")


def test_options_close_saves_to_the_memory_card():
    from pathlib import Path
    root = Path(__file__).resolve().parents[1]
    host = (root / "engine/common/host.c").read_text()
    card = (root / "engine/platform/gamecube/card_gamecube.c").read_text()
    assert 'Cmd_AddRestrictedCommand( "host_writeconfig", GC_CardWriteConfig_f' in host
    save = card[card.index("static gc_card_status_t GC_CardSave( void )"):card.index("static gc_card_status_t GC_CardLoad( void )")]
    assert save.index("if( gc_card_unchanged )") < save.index("CARD_Write(")
