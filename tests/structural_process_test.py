"""Crash a native structural publisher and resolve only from surviving journals."""
from itertools import product
from pathlib import Path
import subprocess
import sys
import tempfile


def case(directory, publisher, operation, boundary):
    def run(action, expected=0):
        result = subprocess.run([sys.argv[1], directory, publisher, operation, action],
                                capture_output=True, text=True, timeout=30)
        if result.returncode != expected:
            raise AssertionError((publisher, operation, boundary, action,
                                  result.returncode, result.stdout, result.stderr))

    run("seed")
    run("marked")
    run(boundary, 0 if boundary == "publish" else 91)
    if boundary == "registered":
        run("busy")
    if boundary == "readable":
        run("fail")
    if boundary in ("registered", "prepared"):
        run("abort")
    elif boundary in ("resolved", "publish"):
        run("finished")
    else:
        run("recover")
    run("reuse")


for dimensions in product(("main", "sibling"), ("birth", "merge"),
                          ("registered", "prepared", "readable", "protected",
                           "resolved", "publish")):
    with tempfile.TemporaryDirectory(prefix="gyldan-structural-") as location:
        case(Path(location), *dimensions)


def deletion_case(location, action):
    def deletion(step):
        return subprocess.check_output(
            [sys.argv[1], location, "main", "birth", step], text=True, timeout=30
        ).strip()

    deletion("seed")
    identity = deletion(action)
    retry = deletion("resume-deletion")
    assert identity and retry and (identity == retry) == (action == "uncertain-deletion")
    assert deletion("resume-deletion") == retry


for failure in ("uncertain-deletion", "cleaned-deletion"):
    with tempfile.TemporaryDirectory(prefix="gyldan-uncertain-") as location:
        deletion_case(location, failure)


for observation in ("observe-clean", "observe-retain"):
    with tempfile.TemporaryDirectory(prefix="gyldan-observer-") as location:
        subprocess.run([sys.argv[1], location, "main", "birth", observation],
                       check=True, timeout=30)
