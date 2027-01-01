"""Exercise abrupt process exit around a private candidate Journal commit.

No power failure, torn write or Shared model recovery is simulated. Inputs
are generated in fresh directories and the only imported file is a journal.
"""

import argparse
import hashlib
from pathlib import Path
import shutil
import subprocess
from tempfile import TemporaryDirectory


def run_child(binary, cwd, mode, operations, expected=0):
    result = subprocess.run(
        [binary, mode, str(operations)], cwd=cwd, check=False,
        stdin=subprocess.DEVNULL, stdout=subprocess.PIPE, text=True,
    )
    if result.returncode != expected:
        raise RuntimeError(f"{mode} exited {result.returncode}, expected {expected}")
    return result.stdout


def digest(path):
    checksum = hashlib.sha256()
    with path.open("rb") as stream:
        for block in iter(lambda: stream.read(65536), b""):
            checksum.update(block)
    return checksum.digest()


def exercise(binary, operations, mode, exit_code):
    with TemporaryDirectory(prefix="gyldan-range-crash-") as root:
        cwd = Path(root)
        marker = run_child(binary, cwd, mode, operations, exit_code)
        prefix = f"{mode} {operations} "
        if not marker.startswith(prefix) or marker.count("\n") != 1 or not marker.endswith("\n"):
            raise RuntimeError(f"missing {mode} boundary marker: {marker!r}")
        name = marker[len(prefix):-1]
        # Resolve the marker against actual directory entries, never as a path.
        sources = [p for p in (cwd / "writer").iterdir() if p.name == name]
        if len(sources) != 1 or sources[0].is_symlink() or not sources[0].is_file():
            raise RuntimeError("writer did not identify one journal")
        isolated = cwd / "journal-only"
        isolated.mkdir()
        journal = isolated / name
        shutil.copyfile(sources[0], journal)
        original = digest(sources[0])
        if digest(journal) != original:
            raise RuntimeError("journal copy differs from writer input")

        expected = f"{operations} {operations} 1" if mode == "postcommit" else "0 0 0"
        for step, output in [
            ("exhaust", "scratch-full\n"),
            (f"verify-{mode}", f"verified {expected}\n"),
            (f"verify-{mode}", f"verified {expected}\n"),
        ]:
            observed = run_child(binary, isolated, step, operations)
            if observed != output:
                raise RuntimeError(f"{step} returned {observed!r}, expected {output!r}")
            if list(isolated.iterdir()) != [journal] or digest(journal) != original:
                raise RuntimeError(f"{step} changed journal-only input")
        print(f"{mode}: staged={operations} exit={exit_code} scratch-full "
              f"verified twice (rows decisions commits)={expected}", flush=True)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("executable", type=Path, help="candidate transaction ranges test executable")
    parser.add_argument("--operations", type=int, default=65535,
                        help="operations per case, 32768 to 16777216 (default 65535)")
    args = parser.parse_args()
    if not 32768 <= args.operations <= 16777216:
        parser.error("--operations must be between 32768 and 16777216")
    binary = args.executable.resolve(strict=True)
    for mode, exit_code in (("precommit", 73), ("postcommit", 74)):
        exercise(binary, args.operations, mode, exit_code)


if __name__ == "__main__":
    main()
