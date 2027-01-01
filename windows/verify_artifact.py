"""Check an untouched Windows Actions ZIP against GitHub. Never execute or extract it."""
import argparse
import hashlib
import io
import json
import re
import stat
import struct
import subprocess
import zipfile
from pathlib import Path

REPO = "colaH16/FrameRelay"
LIMIT = 64 * 1024 * 1024


def require(ok, message):
    if not ok:
        raise ValueError(message)


def verify(raw, run, artifact, log, *, commit, run_id, attempt, artifact_id, version, build):
    require(re.fullmatch(r"[a-f0-9]{40}", commit) and re.fullmatch(r"\d+\.\d+\.\d+", version)
            and min(run_id, attempt, artifact_id, build) > 0, "Invalid expected identity")
    require(run["id"] == run_id and run["run_attempt"] == attempt and
            run["path"] == ".github/workflows/windows.yml" and
            run["repository"]["full_name"] == run["head_repository"]["full_name"] == REPO and
            run["event"] in ("push", "workflow_dispatch") and run["head_branch"] == "main" and
            run["head_sha"] == commit and run["status"] == "completed" and
            run["conclusion"] == "success", "Wrong or unsuccessful run")
    source = artifact["workflow_run"]
    name = f"FrameRelay-Windows-x64-v{version}-build{build}-run{run['run_number']}-attempt{attempt}"
    require(artifact["id"] == artifact_id and artifact["name"] == name and
            artifact["expired"] is False and source["id"] == run_id and
            source["repository_id"] == source["head_repository_id"] == run["repository"]["id"]
            and source["head_sha"] == commit and source["head_branch"] == "main", "Wrong artifact")
    digest = hashlib.sha256(raw).hexdigest()
    require(artifact["size_in_bytes"] == len(raw) <= LIMIT and
            artifact["digest"] == "sha256:" + digest, "ZIP size or hash mismatch")
    with zipfile.ZipFile(io.BytesIO(raw)) as archive:
        require(len(archive.infolist()) == 1, "Expected a single EXE")
        entry = archive.infolist()[0]
        require(entry.orig_filename == entry.filename == "FrameRelay.exe" and
                stat.S_IFMT(entry.external_attr >> 16) in (0, stat.S_IFREG) and
                not entry.flag_bits & 1 and 0 < entry.file_size <= LIMIT, "Invalid EXE entry")
        data = archive.read(entry)
    require(data.startswith(b"MZ") and len(data) >= 64, "No DOS header")
    pe = struct.unpack_from("<I", data, 60)[0]
    protocols = "8/7/6/5/4/3" if build >= 45 else "7/6/5/4/3"
    label = f"FrameRelay  {version}  ·  Build {build}  ·  Protocol {protocols}"
    require(data[pe:pe + 6] == b"PE\0\0\x64\x86" and label.encode("utf-16le") in data,
            "Wrong architecture or sender label")
    exe = hashlib.sha256(data).hexdigest()
    expected = (f"FR-ARTIFACT {REPO} {commit} {run_id} {attempt} {artifact_id} "
                f"{version} {build} {len(data)} {exe} {digest} symbols=unretained")
    # gh run view --log prefixes every line with job, step and UTC timestamp.
    records = re.findall(r"^sender\tRecord artifact identity\t\S+ (FR-ARTIFACT .+)$",
                         log, re.MULTILINE)
    require(records == [expected], "Missing, ambiguous or inconsistent build receipt")
    return dict(repository=REPO, commit=commit, run=run_id, attempt=attempt, artifact=artifact_id,
                version=version, build=build, zip_bytes=len(raw), zip_sha256=digest,
                exe_bytes=len(data), exe_sha256=exe, symbols="unretained")


def main():
    cli = argparse.ArgumentParser(description=__doc__)
    cli.add_argument("archive", type=Path)
    for name in ("run_id", "attempt", "artifact_id", "build"):
        cli.add_argument("--" + name.replace("_", "-"), type=int, required=True)
    cli.add_argument("--commit", required=True)
    cli.add_argument("--version", required=True)
    args = vars(cli.parse_args())
    path = args.pop("archive")
    run_id, attempt = args["run_id"], args["attempt"]

    def gh(*command):
        return subprocess.check_output(["gh", *command], timeout=90, encoding="utf-8", errors="replace")

    def api(endpoint):
        return json.loads(gh("api", "--hostname", "github.com", f"repos/{REPO}/actions/{endpoint}"))

    require(path.stat().st_size <= LIMIT, "Oversize archive")
    run = api(f"runs/{run_id}/attempts/{attempt}")
    item = api(f"artifacts/{args['artifact_id']}")
    log = gh("run", "view", str(run_id), "--repo", "github.com/" + REPO,
             "--attempt", str(attempt), "--log")
    print(json.dumps(verify(path.read_bytes(), run, item, log, **args), indent=2))


if __name__ == "__main__":
    try:
        main()
    except (ValueError, KeyError, OSError, TypeError, subprocess.SubprocessError,
            zipfile.BadZipFile, RuntimeError) as exc:
        raise SystemExit(f"Verification failed: {exc}") from exc
