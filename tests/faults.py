#!/usr/bin/env python3
# Fault injection: audiodump's AUDIODUMP_FAULTS wraps the drive's read
# function, so a rip of an image meets read errors and bad data the way it
# would on a scratched disc. Checks that retries notice and fix what can be
# fixed, that the log says so, that a sector that never reads is counted and
# logged as an error, and that a stopped rip leaves no half-written file.
#
# Usage: faults.py <audiodump> <fixtures-dir>

import os
import re
import shutil
import signal
import subprocess
import sys
import tempfile
import time
from pathlib import Path

AD = sys.argv[1]
FIX = Path(sys.argv[2])
fails = 0


def fail(msg):
    global fails
    print("FAIL:", msg)
    fails += 1


def rip(work, out, faults="", extra=(), timeout=120):
    env = dict(os.environ)
    if faults:
        env["AUDIODUMP_FAULTS"] = faults
    r = subprocess.run([AD, "rip", "-q", "-d", work / "basic.cue", "-A", "-C", "-s", "0",
                        "-n", "{track}", *extra, work / out],
                       stdout=subprocess.PIPE, stderr=subprocess.STDOUT, env=env, timeout=timeout)
    return r.returncode, (work / out / "rip.log").read_text()


def stat(log, name):
    m = re.search(rf"^  {name}:\s+(\d+)", log, re.M)
    return int(m.group(1)) if m else 0


def crcs(log):
    return re.findall(r"EAC CRC32:\s+(\S+)", log)


with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    os.environ["AUDIODUMP_CONFIG_DIR"] = str(work / "config")
    shutil.copy(FIX / "basic.cue", work)
    shutil.copy(FIX / "cdda.bin", work / "basic.bin")

    ec, clean = rip(work, "clean")
    if ec != 0:
        fail(f"clean rip exited with {ec}")
    good = crcs(clean)

    # A sector that fails three times, then reads: paranoia rereads it and
    # the audio comes out right
    ec, log = rip(work, "retry", "fail@200x3")
    if ec != 0 or crcs(log) != good:
        fail(f"transient read errors: exit {ec}, CRCs {crcs(log)} != {good}")
    elif stat(log, "READERR") == 0:
        fail("transient read errors: the log shows no READERR")
    else:
        print(f"transient read errors: noticed ({stat(log, 'READERR')} READERR), audio intact")

    # A sector that reads wrong twice: verification catches and repairs it
    ec, log = rip(work, "flip", "flip@200x2")
    fixups = sum(stat(log, k) for k in ("FIXUP_EDGE", "FIXUP_ATOM", "FIXUP_DROPPED",
                                         "FIXUP_DUPED", "SCRATCH", "REPAIR"))
    if ec != 0 or crcs(log) != good:
        fail(f"bad data: exit {ec}, CRCs {crcs(log)} != {good}")
    elif fixups == 0:
        fail("bad data: the log shows no fixups")
    else:
        print(f"bad data: repaired ({fixups} fixups), audio intact")

    # A sector that never reads: paranoia gives up on it and skips it. As in
    # cyanrip, only what libcdio reports counts as a ripping error, so the
    # log says it with the paranoia counts
    ec, log = rip(work, "dead", "fail@200")
    if ec != 0:
        fail(f"unreadable sector: exit {ec}")
    elif stat(log, "SKIP") == 0 or stat(log, "READERR") == 0:
        fail("unreadable sector: the log shows no SKIP or no READERR")
    elif crcs(log)[0] == good[0] or crcs(log)[1] != good[1]:
        fail(f"unreadable sector: CRCs {crcs(log)}, good {good}: only track 1 should differ")
    else:
        print(f"unreadable sector: skipped ({stat(log, 'SKIP')} SKIP, "
              f"{stat(log, 'READERR')} READERR in the log)")

    # A read that fails at the bad sector itself is what libcdio reports:
    # with paranoia off, every read starts where the last ended
    ec, log = rip(work, "dead0", "fail@200x2", ("-P", "0", "-r", "5"))
    m = re.search(r"^Ripping errors: (\d+)", log, re.M)
    if not m or int(m.group(1)) == 0 or "Unable to access sector 200" not in log:
        fail("reported read error: not counted or not logged")
    elif "Track 1 ripped and encoded with errors." not in log:
        fail("reported read error: track 1 isn't marked as ripped with errors")
    else:
        print(f"reported read error: logged, {m.group(1)} errors counted")

    # Stop during track 2 of a slow drive: track 1 stays, track 2's file goes
    env = dict(os.environ, AUDIODUMP_FAULTS="slow=20")
    out = work / "stop"
    p = subprocess.Popen([AD, "rip", "-d", work / "basic.cue", "-A", "-C", "-s", "0",
                          "-n", "{track}", out], stdout=subprocess.PIPE,
                         stderr=subprocess.STDOUT, env=env)
    for line in p.stdout:
        if line.startswith(b"Track 1 ripped and encoded"):
            break
    time.sleep(0.5)
    p.send_signal(signal.SIGINT)
    p.stdout.read()
    ec = p.wait(timeout=60)
    log = (out / "rip.log").read_text() if (out / "rip.log").exists() else ""
    if ec != 3:
        fail(f"stop: exit {ec}, expected 3")
    elif (out / "2.flac").exists():
        fail("stop: the unfinished 2.flac was left behind")
    elif not (out / "1.flac").exists():
        fail("stop: the finished 1.flac was removed")
    elif "Stopping, ripping incomplete!" not in log or 'Removed the unfinished' not in log:
        fail("stop: the log doesn't say the rip stopped")
    else:
        print("stop: finished track kept, unfinished file removed, log says so")

if fails:
    print(f"{fails} check(s) failed")
    sys.exit(1)
print("all fault checks pass")
