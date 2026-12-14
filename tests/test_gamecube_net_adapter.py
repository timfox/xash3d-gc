"""Host test for the EXI adapter ID table used by the GameCube network code."""
import shutil
import subprocess
import tempfile
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

PROGRAM = r'''
#include <assert.h>
#include <string.h>
#include "platform/gamecube/net_adapter.h"
int main( void )
{
	assert( !strcmp( GC_NetAdapterName( 0x04020200u ), "BROADBAND ADAPTER" ));
	assert( !strcmp( GC_NetAdapterName( 0x03000000u ), "WIZNET W5500/W6100" ));
	assert( !strcmp( GC_NetAdapterName( 0xFA050000u ), "ENC28J60" ));
	assert( !GC_NetAdapterName( 0 ));
	assert( !GC_NetAdapterName( 0xFFFFFFFFu ));
	return 0;
}
'''


@unittest.skipUnless(shutil.which("cc"), "needs a host C compiler")
class NetAdapterTest(unittest.TestCase):
    def test_ids(self):
        with tempfile.TemporaryDirectory() as tmp:
            src = Path(tmp) / "t.c"
            exe = Path(tmp) / "t"
            src.write_text(PROGRAM)
            subprocess.run(["cc", "-Wall", "-Werror", "-I", str(ROOT / "engine"), str(src), "-o", str(exe)], check=True)
            subprocess.run([str(exe)], check=True)


if __name__ == "__main__":
    unittest.main()
