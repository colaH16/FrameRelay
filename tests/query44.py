"""AC-169, AC-173. The oneVPL query modes fail before any GPU or runtime work.

python tests/query44.py              source checks, any system
python tests/query44.py FrameRelay.exe   the same, then runs the program (Windows)
"""
from pathlib import Path
import re
import subprocess
import sys
import unittest

ROOT = Path(__file__).resolve().parents[1]
WINDOWS = ROOT / "windows"
EXE = None
MODES = {"vpl422": "10\t422", "vpl420": "10\t420", "vpl420-8": "8\t420"}
COLUMNS = "index\tscene\tbytes\tkey\tdue_us\tbegin_us\tdone_us"
# Only the removed implementation needs these names.
FORBIDDEN = ("libmfx", "mfxvideo", "mfxinitialize", "driverstorepathforvpl")


def code(path):
    """Source without comments. Good enough for the token checks below."""
    text = path.read_text(encoding="utf-8")
    return re.sub(r"//[^\n]*", "", re.sub(r"/\*.*?\*/", "", text, flags=re.S))


def sender_files():
    """Every C++ file that the FrameRelay target compiles or includes."""
    cmake = re.sub(r"#[^\n]*", "", (ROOT / "CMakeLists.txt").read_text(encoding="utf-8"))
    target = re.search(r"add_executable\(FrameRelay\s([^)]*)\)", cmake)
    pending = [ROOT / name for name in target[1].split() if name.endswith(".cpp")]
    found = set()
    while pending:
        path = pending.pop().resolve()
        if path in found:
            continue
        found.add(path)
        for name in re.findall(r'^\s*#\s*include\s*"([^"]+)"', code(path), re.M):
            local = [p for p in (path.parent / name, WINDOWS / name) if p.is_file()]
            pending += local[:1]
    return found


class Source(unittest.TestCase):
    def ordered(self, text, *parts):
        at = -1
        for part in parts:
            following = text.find(part, at + 1)
            self.assertGreater(following, at, part)
            at = following

    def test_implementation_is_not_built(self):
        files = sender_files()
        self.assertIn((WINDOWS / "compression_main.cpp").resolve(), files)
        self.assertIn((WINDOWS / "compression_run.cpp").resolve(), files)
        for path in sorted(files):
            with self.subTest(path=path.name):
                self.assertNotIn("vpl", path.relative_to(ROOT).as_posix().lower())
                text = code(path).lower()
                for token in FORBIDDEN + ("query_vpl", "vpl_mark", "query_supported"):
                    self.assertNotIn(token, text)

    def test_command_is_refused_first(self):
        text = code(WINDOWS / "compression_main.cpp")
        body = text[text.index("int compression_main("):]
        self.ordered(body, "parse_test(", "if(is_query(o.mode)) return report(o,\"query_disabled\"",
                     "LoadLibraryExW(", "run(o)")

    def test_harness_is_closed_too(self):
        text = code(WINDOWS / "compression_run.cpp")
        body = text[text.index("int run(const Options& options)"):]
        self.ordered(body, 'if (is_query(options.mode)) fail("query_disabled")',
                     "const Apartment apartment", "Gpu gpu(")


class Program(unittest.TestCase):
    def setUp(self):
        if EXE is None:
            self.skipTest("no executable given")

    def run_probe(self, *args):
        return subprocess.run([str(EXE), "--compression-test", *args], stdin=subprocess.DEVNULL,
                              stdout=subprocess.PIPE, stderr=subprocess.PIPE, timeout=30)

    def test_queries_are_disabled(self):
        # Adapter 31 rarely exists. The answer must not depend on it.
        for adapter in ("0", "31"):
            for mode, request in MODES.items():
                with self.subTest(mode=mode, adapter=adapter):
                    result = self.run_probe(mode, "hdr", "10", adapter)
                    self.assertEqual(result.returncode, 1)
                    self.assertEqual(result.stderr, b"")
                    self.assertEqual(result.stdout.decode("ascii").splitlines(), [
                        "# fr41\t1", "# status\tquery_disabled", "# mode\t" + mode, "# hdr\t1",
                        "# adapter\t" + adapter, "# vendor_device\t0\t0", "# query_only\t1",
                        "# timed_test\t0", "# requested_depth_chroma\t" + request,
                        "# query_attempted\t0", "# query_support\tunknown",
                        "# diagnostics_valid\t0", COLUMNS])

    def test_invalid_queries_stay_invalid(self):
        for args in (("vpl", "hdr", "10", "0"), ("vpl422", "sdr", "10", "0"),
                     ("vpl420", "hdr", "180", "0"), ("vpl420", "hdr", "10", "0", "--mft", "0"),
                     ("vpl420-8", "hdr", "10", "0", "600", "20")):
            with self.subTest(args=args):
                result = self.run_probe(*args)
                self.assertEqual((result.returncode, result.stdout, result.stderr), (2, b"", b""))

    def test_no_runtime_names_in_binary(self):
        data = EXE.read_bytes().lower()
        for token in FORBIDDEN:
            for encoding in ("ascii", "utf-16-le"):
                with self.subTest(token=token, encoding=encoding):
                    self.assertNotIn(token.encode(encoding), data)


if __name__ == "__main__":
    if len(sys.argv) > 1 and not sys.argv[1].startswith("-"):
        EXE = Path(sys.argv.pop(1)).resolve()
        if sys.platform != "win32":
            sys.exit("The executable check needs Windows. Omit the path for source checks.")
        if not EXE.is_file():
            sys.exit("Executable not found.")
    unittest.main()
