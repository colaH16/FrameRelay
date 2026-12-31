"""AC-172. Exercise the symbol check with simulated LLVM output. No LLVM or real PDB is needed."""
import contextlib
import hashlib
import io
from pathlib import Path
import subprocess
import sys
import tempfile
import unittest
from unittest import mock

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "windows"))
import verify_symbols  # noqa: E402

GUID = "{01234567-89AB-CDEF-0123-456789ABCDEF}"
OTHER = "{01234567-89AB-CDEF-0123-456789ABCDEE}"
SECRET = "private-user-folder"


def readobj(guid=GUID, age=1, name="FrameRelay.pdb"):
    return (f"File: C:\\{SECRET}\\FrameRelay.exe\nFormat: COFF-x86-64\nDebugDirectory [\n  DebugEntry {{\n"
            f"    Type: CodeView (0x2)\n    PDBInfo {{\n      PDBSignature: 0x53445352\n      PDBGUID: {guid}\n"
            f"      PDBAge: {age}\n      PDBFileName: {name}\n    }}\n  }}\n"
            "  DebugEntry {\n    Type: POGO (0xD)\n  }\n]\n")


def pdbutil(guid=GUID, age=1, stripped="false"):
    return (f"  Block Size: 4096\n  Signature: 1\n  Age: {age}\n  GUID: {guid}\n"
            f"  Has Debug Info: true\n  Is stripped: {stripped}\n")


class TestSymbols(unittest.TestCase):
    def setUp(self):
        folder = tempfile.TemporaryDirectory()
        self.addCleanup(folder.cleanup)
        self.folder = Path(folder.name) / SECRET
        self.folder.mkdir()
        self.exe, self.pdb = self.folder / "FrameRelay.exe", self.folder / "FrameRelay.pdb"
        self.exe.write_bytes(b"exe")
        self.pdb.write_bytes(b"pdb")
        self.hashes = [hashlib.sha256(data).hexdigest() for data in (b"exe", b"pdb")]

    def check(self, code, text, exe=None, pdb=None, hashes=None, argv=None, result=0, error=None):
        """Run main, compare the exit code and message, and look for leaked paths."""
        def run(command, **_):
            if error:
                raise error
            output = (exe or readobj()) if "llvm-readobj" in Path(command[0]).name else (pdb or pdbutil())
            return subprocess.CompletedProcess(command, result, output.replace("\n", "\r\n").encode(),
                                               f"error: {command[-1]}".encode())
        a, b = hashes or self.hashes
        argv = argv or [str(self.exe), str(self.pdb), "--exe-sha256", a, "--pdb-sha256", b,
                        "--llvm-bin", str(self.folder)]
        out, err = io.StringIO(), io.StringIO()
        with mock.patch.object(verify_symbols.subprocess, "run", side_effect=run) as tool, \
                contextlib.redirect_stdout(out), contextlib.redirect_stderr(err):
            try:
                actual = verify_symbols.main(argv)
            except SystemExit as stop:
                actual = stop.code
        everything = out.getvalue() + err.getvalue()
        self.assertEqual(actual, code, everything)
        self.assertIn(text, everything)
        self.assertNotIn(SECRET, everything)
        self.assertEqual(out.getvalue().startswith("match\n"), code == 0)
        return tool

    def test_match(self):
        self.check(0, f"GUID {GUID[1:-1]}\nAge 1\n")
        self.check(0, "match", pdb=pdbutil(GUID.lower()), hashes=[h.upper() for h in self.hashes])

    def test_identity_mismatch(self):
        self.check(1, "mismatch: GUID\n", pdb=pdbutil(OTHER))
        self.check(1, "mismatch: Age\n", pdb=pdbutil(age=2))
        self.check(1, "mismatch: GUID, Age\n", exe=readobj(OTHER, 3))

    def test_hash_mismatch_is_not_parsed(self):
        a, b = self.hashes
        for hashes, text in (((b, b), "mismatch: EXE SHA-256\n"), ((a, a), "mismatch: PDB SHA-256\n"),
                             ((b, a), "mismatch: EXE SHA-256, PDB SHA-256\n")):
            self.check(1, text, hashes=hashes).assert_not_called()

    def test_embedded_path(self):
        for name in (f"C:\\{SECRET}\\FrameRelay.pdb", f"/{SECRET}/FrameRelay.pdb", "Other.pdb"):
            self.check(2, "does not name exactly", exe=readobj(name=name))

    def test_unusable_output(self):
        for exe in ("File: x\n", readobj() * 2, readobj("(01 23 45)"), readobj(age="x")):
            self.check(2, "not checked", exe=exe)
        for pdb in ("Summary\n", pdbutil() * 2, pdbutil("{0}"), pdbutil(age=-1)):
            self.check(2, "not checked", pdb=pdb)
        self.check(2, "stripped", pdb=pdbutil(stripped="true"))

    def test_tool_failures(self):
        self.check(2, "llvm-readobj failed", result=1)
        for error in (FileNotFoundError(2, "missing", str(self.folder)),
                      subprocess.TimeoutExpired([str(self.folder)], 120)):
            self.check(2, "could not run or timed out", error=error)

    def test_bad_input(self):
        self.check(2, "invalid arguments", argv=[str(self.exe), str(self.pdb), str(self.folder)])
        self.check(2, "invalid arguments", hashes=(SECRET, self.hashes[1]))
        self.pdb.unlink()
        self.check(2, "could not be read")


if __name__ == "__main__":
    unittest.main()
