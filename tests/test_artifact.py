import hashlib
import io
import struct
import sys
import unittest
import zipfile
from pathlib import Path

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "windows"))
from verify_artifact import REPO, verify


class TestReceipt(unittest.TestCase):
    def setUp(self):
        commit = "a" * 40
        self.opts = dict(commit=commit, run_id=5, attempt=2, artifact_id=6, version="0.1.38", build=44)
        repo = dict(id=77, full_name=REPO)
        self.run = dict(repository=repo, head_repository=repo, head_sha=commit, id=5,
                        run_attempt=2, run_number=9, event="push", head_branch="main",
                        path=".github/workflows/windows.yml", status="completed", conclusion="success")
        self.item = dict(id=6, name="FrameRelay-Windows-x64-v0.1.38-build44-run9-attempt2",
                         expired=False, workflow_run=dict(repository_id=77, head_repository_id=77,
                         head_branch="main", head_sha=commit, id=5))
        self.pack()

    def pack(self, name="FrameRelay.exe", extra=False, protocols="7/6/5/4/3"):
        version, build = self.opts["version"], self.opts["build"]
        data = b"MZ".ljust(60, b"\0") + struct.pack("<I", 64) + b"PE\0\0\x64\x86"
        data += f"FrameRelay  {version}  ·  Build {build}  ·  Protocol {protocols}".encode("utf-16le")
        out = io.BytesIO()
        with zipfile.ZipFile(out, "w") as archive:
            archive.writestr(name, data)
            if extra:
                archive.writestr("extra", b"")
        self.raw = out.getvalue()
        digest = hashlib.sha256(self.raw).hexdigest()
        self.item.update(digest="sha256:" + digest, size_in_bytes=len(self.raw))
        self.exe = hashlib.sha256(data).hexdigest()
        self.log = (f"sender\tRecord artifact identity\t2026-12-31Z FR-ARTIFACT {REPO} "
                    f"{'a'*40} 5 2 6 {version} {build} {len(data)} {self.exe} {digest} symbols=unretained\n")

    def test_protocol8(self):
        self.opts.update(version="0.1.39", build=45)
        self.item["name"] = "FrameRelay-Windows-x64-v0.1.39-build45-run9-attempt2"
        self.pack()
        with self.assertRaises(ValueError):
            verify(self.raw, self.run, self.item, self.log, **self.opts)
        self.pack(protocols="8/7/6/5/4/3")
        receipt = verify(self.raw, self.run, self.item, self.log, **self.opts)
        self.assertEqual(receipt["exe_sha256"], self.exe)

    def test_identity(self):
        args = [self.raw, self.run, self.item, self.log]
        self.assertEqual(verify(*args, **self.opts)["exe_sha256"], self.exe)
        for idx, alternate in [(0, self.raw + b"x"), (1, dict(self.run, event="pull_request")),
                               (1, dict(self.run, run_attempt=3)), (1, dict(self.run, conclusion="failure")),
                               (2, dict(self.item, id=7)), (2, dict(self.item, expired=True)),
                               (3, self.log.replace(self.exe, "0"*64)), (3, ""), (3, self.log*2)]:
            bad = list(args)
            bad[idx] = alternate
            with self.assertRaises(ValueError):
                verify(*bad, **self.opts)

    def test_members(self):
        for opts in [dict(name="../FrameRelay.exe"), dict(extra=True)]:
            self.pack(**opts)
            with self.assertRaises(ValueError):
                verify(self.raw, self.run, self.item, self.log, **self.opts)


if __name__ == "__main__":
    unittest.main()
