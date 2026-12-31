"""AC-172. Check that a private FrameRelay.pdb belongs to one exact FrameRelay.exe.

LLVM reads both formats. Expected hashes come from a record made right after the link.
Exit codes: 0 match, 1 mismatch, 2 not checked. Paths and tool output are never printed.
"""
import argparse
import hashlib
import os
import re
import subprocess
import sys

PDB_NAME = "FrameRelay.pdb"
GUID = r"\{([0-9A-Fa-f]{8}(?:-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12})\}"


class CheckError(Exception):
    """The message must not contain a path or tool output."""


class Parser(argparse.ArgumentParser):
    def error(self, message):  # The original message can quote a path.
        self.exit(2, "not checked: invalid arguments, see --help\n")


def sha256_text(value):
    if not re.fullmatch(r"[0-9A-Fa-f]{64}", value):
        raise argparse.ArgumentTypeError("invalid SHA-256")
    return value.lower()


def sha256_file(path):
    digest = hashlib.sha256()
    with open(path, "rb") as file:
        for block in iter(lambda: file.read(1 << 20), b""):
            digest.update(block)
    return digest.hexdigest()


def run_tool(folder, name, *args):
    tool = os.path.join(os.path.abspath(folder), name + (".exe" if os.name == "nt" else ""))
    try:
        done = subprocess.run([tool, *args], stdin=subprocess.DEVNULL, stdout=subprocess.PIPE,
                              stderr=subprocess.PIPE, timeout=120)
    except (OSError, subprocess.SubprocessError):
        raise CheckError(f"{name} could not run or timed out") from None
    if done.returncode:
        raise CheckError(f"{name} failed")
    return done.stdout.decode("utf-8", "replace")


def field(text, label, pattern):
    """Value of a line that must appear exactly once."""
    lines = re.findall(rf"^[ \t]*{re.escape(label)}:[ \t]*(.*?)[ \t\r]*$", text, re.MULTILINE)
    match = re.fullmatch(pattern, lines[0]) if len(lines) == 1 else None
    if not match:
        raise CheckError(f"missing, repeated or unsupported field {label}")
    return match.group(1)


def exe_identity(folder, path):
    text = run_tool(folder, "llvm-readobj", "--coff-debug-directory", os.path.abspath(path))
    if field(text, "PDBFileName", "(.*)") != PDB_NAME:
        raise CheckError("the EXE does not name exactly " + PDB_NAME)
    return field(text, "PDBGUID", GUID).upper(), int(field(text, "PDBAge", "([0-9]+)"))


def pdb_identity(folder, path):
    text = run_tool(folder, "llvm-pdbutil", "dump", "--summary", os.path.abspath(path))
    if field(text, "Is stripped", "(true|false)") != "false":
        raise CheckError("the PDB is stripped")
    return field(text, "GUID", GUID).upper(), int(field(text, "Age", "([0-9]+)"))


def main(argv=None):
    parser = Parser(description="Compare a private EXE and PDB with each other and with recorded hashes.",
                    allow_abbrev=False)
    parser.add_argument("exe")
    parser.add_argument("pdb")
    parser.add_argument("--exe-sha256", type=sha256_text, required=True, help="recorded hash of the EXE")
    parser.add_argument("--pdb-sha256", type=sha256_text, required=True, help="recorded hash of the PDB")
    parser.add_argument("--llvm-bin", required=True, help="folder with llvm-readobj and llvm-pdbutil")
    args = parser.parse_args(argv)
    try:
        wrong = [name for name, path, expected in (("EXE SHA-256", args.exe, args.exe_sha256),
                                                   ("PDB SHA-256", args.pdb, args.pdb_sha256))
                 if sha256_file(path) != expected]
        if not wrong:  # Files that fail the record are not parsed.
            exe, pdb = exe_identity(args.llvm_bin, args.exe), pdb_identity(args.llvm_bin, args.pdb)
            wrong = [name for name, a, b in zip(("GUID", "Age"), exe, pdb) if a != b]
    except CheckError as error:
        print(f"not checked: {error}", file=sys.stderr)
        return 2
    except OSError:
        print("not checked: an input file could not be read", file=sys.stderr)
        return 2
    if wrong:
        print("mismatch: " + ", ".join(wrong), file=sys.stderr)
        return 1
    print(f"match\nGUID {exe[0]}\nAge {exe[1]}\nEXE SHA-256 {args.exe_sha256}\nPDB SHA-256 {args.pdb_sha256}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
