"""Real Shared processes; subprocess/timeout scaffolding stays outside the library."""
from pathlib import Path
import os
import queue
import shutil
import signal
import stat
import subprocess
import sys
import tempfile
import threading

EXE = str(Path(sys.argv[1]).resolve())
OPTIONS = ({"creationflags": subprocess.CREATE_NO_WINDOW} if os.name == "nt"
           else {"start_new_session": True})


def spawn(action, at):
    return subprocess.Popen([EXE, action, str(at)], stdin=subprocess.PIPE,
                            stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                            text=True, **OPTIONS)


def kill(proc):
    if proc.poll() is None:
        if os.name == "posix":
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except ProcessLookupError:
                pass
        else:
            proc.kill()


def finish(proc, command=None, expected=0):
    try:
        out, err = proc.communicate(command, timeout=45)
    except subprocess.TimeoutExpired:
        kill(proc)
        out, err = proc.communicate(timeout=10)
        raise AssertionError(("native Shared process timed out", out, err))
    assert proc.returncode == expected, (proc.args, proc.returncode, out, err)
    return out


def run(action, at):
    return finish(spawn(action, at))


def ready(proc):
    lines = queue.Queue()
    thread = threading.Thread(target=lambda: lines.put(proc.stdout.readline()), daemon=True)
    thread.start()
    try:
        line = lines.get(timeout=45)
    except queue.Empty:
        kill(proc)
        raise AssertionError("native Shared writer did not become ready")
    assert line.strip() == "held", ("unexpected writer handshake", line)


def remove_readonly(function, path, _error):
    os.chmod(path, stat.S_IREAD | stat.S_IWRITE | stat.S_IEXEC)
    function(path)


temp = tempfile.mkdtemp(prefix="gyldan-shared-process-")
holder = None
try:
    at = Path(temp)
    # Existing directory is fixture setup, not SHR-19 durability evidence.
    (at / ".gyldan").mkdir()
    run("seed", at)
    holder = spawn("hold", at)
    ready(holder)
    assert "independent" in run("probe", at)
    finish(holder, "release\n")
    holder = None
    run("verify", at)
    if os.name == "posix":
        run("fork", at)
    else:
        print("POSIX fork case is not available; Windows process cases completed")
    for abrupt in (False, True):
        case = at / f"mapping-{abrupt}"
        (case / ".gyldan").mkdir(parents=True)
        holder = spawn("hold-mapping", case)
        ready(holder)
        run("probe-mapping", case)
        if abrupt:
            kill(holder)
            holder.communicate(timeout=10)
            assert holder.returncode != 0
        else:
            finish(holder, "release\n")
        holder = None
        run("verify-mapping", case)
    for race in ("close", "held"):
        case = at / ("delete-" + race)
        (case / ".gyldan").mkdir(parents=True)
        run("seed", case)
        holder = spawn("delete-" + race, case)
        ready(holder)
        if race == "close":
            run("delete-busy", case)
        else:
            finish(spawn("delete-crash", case), expected=91)
            run("delete-waiting", case)
        finish(holder, "release\n")
        holder = None
        if race == "held":
            run("delete-drained", case)
    for crash in ("crash", "crash-removing"):
        case = at / ("delete-" + crash)
        (case / ".gyldan").mkdir(parents=True)
        run("seed", case)
        finish(spawn("delete-" + crash, case), expected=91)
        run("delete-drained", case)
        run("delete-drained", case)
    case = at / "merge-deleted"
    (case / ".gyldan").mkdir(parents=True)
    run("seed", case)
    finish(spawn("merge-crash", case), expected=91)
    run("merge-recover", case)
    case = at / "migration-reservation"
    (case / ".gyldan").mkdir(parents=True)
    run("seed", case)
    holder = spawn("hold-migration", case)
    ready(holder)
    run("probe-migration", case)
    finish(holder, "release\n")
    holder = None
    run("verify-migration", case)
    for boundary in ("built", "durable", "visible"):
        case = at / ("crash-" + boundary)
        (case / ".gyldan").mkdir(parents=True)
        run("seed", case)
        finish(spawn("crash-" + boundary, case), expected=91)
        run("verify-crash-" + boundary, case)
    for prefix in ("", "overlay-"):
        for boundary in ("built", "durable"):
            case = at / (prefix + "birth-" + boundary)
            (case / ".gyldan").mkdir(parents=True)
            run("seed", case)
            finish(spawn(prefix + "crash-birth-" + boundary, case), expected=91)
            run(prefix + "verify-crash-birth-" + boundary, case)
        for boundary in ("clean", "built", "durable", "visible"):
            case = at / (prefix + "warm-" + boundary)
            (case / ".gyldan").mkdir(parents=True)
            run("seed", case)
            holder = spawn(prefix + "resume-warm-after-" + boundary, case)
            ready(holder)
            if boundary == "clean":
                run(prefix + "write-foreign", case)
            else:
                finish(spawn(prefix + "crash-" + boundary, case), expected=91)
            finish(holder, "release\n")
            holder = None
            run(prefix + "verify-warm-reopen", case)
finally:
    if holder is not None:
        kill(holder)
        holder.communicate(timeout=10)
    target = Path(temp).resolve()
    assert target.parent == Path(tempfile.gettempdir()).resolve()
    assert target.name.startswith("gyldan-shared-process-")
    shutil.rmtree(target, onerror=remove_readonly)

print("Native Shared process exclusion, migration reservations, independent units, "
      "inherited lifetime, abrupt commit recovery and warm writer handoffs passed")
