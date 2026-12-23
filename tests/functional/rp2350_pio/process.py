# SPDX-License-Identifier: GPL-2.0-or-later
"""Check how a QEMU process ended and what it printed."""
import re
import signal
import subprocess


def finish(process, log):
    """Reap the child and reject unexpected exits, kills and diagnostics."""
    before = process.poll()
    killed = False
    if before is None:
        process.terminate()
    try:
        process.wait(timeout=2)
    except subprocess.TimeoutExpired:
        killed = True
        process.kill()
        process.wait(timeout=2)
    log.flush()
    log.seek(0)
    diagnostic = log.read()
    warning = (r"==\d+==WARNING: ASan doesn't fully support makecontext/swapcontext "
               r"functions and may produce false positives in some cases!")
    unexpected = [line for line in diagnostic.splitlines()
                  if line.strip() and not re.fullmatch(warning, line)]
    errors = []
    if before is not None:
        errors.append(f"child exited before intentional termination: {before}")
    if killed:
        errors.append("child required kill after termination timeout")
    if process.returncode not in (0, -signal.SIGTERM):
        errors.append(f"unexpected child return code: {process.returncode}")
    if unexpected:
        errors.append("unapproved child diagnostics: " + unexpected[0])
    return {"host_status": "FAIL" if errors else "PASS", "host_errors": errors,
            "exit_before_termination": before, "returncode": process.returncode,
            "kill_used": killed, "qemu_log": diagnostic}
