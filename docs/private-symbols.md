# Private symbols for crash analysis

A PDB is useful only with the exact EXE from the same link. This procedure makes both in one private local build and checks them.

**Public CI builds: symbols not retained.** A local rebuild never supplies symbols for a CI EXE, even from the same commit. Symbols of earlier builds cannot be recovered. The oneVPL query stays disabled. Any later oneVPL hardware test needs separate approval and must use an EXE whose own PDB passed this check.

## Keep private

- Never commit, attach or upload the PDB, the build folder or the build log. A PDB contains source paths and names. Do not use an online symbol server.
- Use a folder outside the repository that is not synchronized or shared.
- The EXE may contain only the name `FrameRelay.pdb`, not a path. The check rejects anything else.

## Build and record

Requirements: MSVC, CMake, PowerShell 7 (pwsh), Python 3.8 or later, and an existing LLVM installation with `llvm-readobj` and `llvm-pdbutil` from the same version. Some LLVM packages omit `llvm-pdbutil`. Normal builds and CI do not need LLVM.

Run this in PowerShell from the repository. Choose the three folders yourself. `$private` must be new for every build.

~~~powershell
$private = 'PRIVATE_FOLDER'
$record = 'SEPARATE_RECORD_FOLDER'
$llvm = 'LLVM_BIN_FOLDER'

cmake -S . -B "$private\build" -A x64 -DFR_RELEASE_BUILD=ON -DFR_PRIVATE_SYMBOLS=ON
if ($LASTEXITCODE -ne 0) { throw 'Configure failed' }
cmake --build "$private\build" --config Release --target FrameRelay
if ($LASTEXITCODE -ne 0) { throw 'Build failed' }

# Record the hashes right after the link, before copying or using the files.
$out = "$private\build\Release"
$hashes = [ordered]@{
  exe = (Get-FileHash "$out\FrameRelay.exe" -Algorithm SHA256 -ErrorAction Stop).Hash
  pdb = (Get-FileHash "$out\FrameRelay.pdb" -Algorithm SHA256 -ErrorAction Stop).Hash
}
$hashes | ConvertTo-Json | Out-File "$record\symbols.json" -Encoding utf8 -NoClobber -ErrorAction Stop
~~~

Keep the record apart from the EXE and PDB, with the commit and build number. Hashes calculated later from the stored files prove nothing about the original build.

## Check

Run this after the build, and again on the stored files before a test or a crash analysis. Set `$out` to the folder with the files.

~~~powershell
$hashes = Get-Content "$record\symbols.json" -Raw | ConvertFrom-Json
python -B windows/verify_symbols.py "$out\FrameRelay.exe" "$out\FrameRelay.pdb" `
  --exe-sha256 $hashes.exe --pdb-sha256 $hashes.pdb --llvm-bin $llvm
$LASTEXITCODE
~~~

| Exit code | Meaning |
| --- | --- |
| 0 | GUID, Age and both recorded hashes match |
| 1 | At least one value differs. Do not use the pair |
| 2 | Not checked, for example a missing tool, unreadable file, embedded path or stripped PDB. Do not use the pair |

The check prints no paths and no LLVM output. A match shows that the files belong together and equal the record. It does not show that the EXE is safe or signed, or what caused a crash.

`python tests/test_symbols.py` tests the check with simulated LLVM output. It does not replace a check of a real build.
