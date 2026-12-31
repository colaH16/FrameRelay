# Verify a Windows test build

Use a reviewed checkout and a trusted GitHub CLI signed in to github.com. Start with the expected main commit and version from the approved build, and the run, attempt and artifact IDs from the Windows sender workflow. Download the original artifact ZIP into a new directory. Do not repack it.

~~~sh
gh api "repos/colaH16/FrameRelay/actions/artifacts/$artifact/zip" > artifact.zip
python3 -B windows/verify_artifact.py artifact.zip --commit "$commit" --run-id "$run" \
  --attempt "$attempt" --artifact-id "$artifact" --version 0.1.38 --build 44
~~~

The verifier reads the run, artifact metadata and the exact attempt's build log from GitHub. It expects a completed successful main build, a single FrameRelay.exe, the expected x64 label, and matching byte counts and SHA-256 values. It never starts or extracts the sender. Save the JSON receipt separately. Before copying a file, compare the EXE hash again with that receipt.

A nonzero exit, missing logs, an expired artifact or any mismatch stops distribution. A match establishes consistency with CI. It makes no statement about malware classification or publisher signing. Public CI retains no [private debugging symbols](private-symbols.md).
