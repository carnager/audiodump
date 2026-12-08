#!/usr/bin/env python3
# cyanrip as the reference: rips the image fixtures with both, and checks that
# audiodump gives the same decoded audio (MD5 of the PCM), the same data track
# bytes, the same EAC CRC and AccurateRip checksums, the same .cue, and a log
# that matches cyanrip's line for line once what must differ is left out
# (versions, dates, tags, and lines cyanrip writes for features audiodump drops).
#
# Usage: compare_cyanrip.py <audiodump> <cyanrip> <fixtures-dir> [scenario...]

import hashlib
import os
import re
import shutil
import subprocess
import sys
import tempfile
from pathlib import Path

AD = sys.argv[1]
CR = sys.argv[2]
FIX = Path(sys.argv[3])
ONLY = set(sys.argv[4:])

fails = 0


def fail(msg):
    global fails
    print("FAIL:", msg)
    fails += 1


def run(cmd, env=None):
    r = subprocess.run([str(c) for c in cmd], stdout=subprocess.PIPE,
                       stderr=subprocess.STDOUT, timeout=120, env=env)
    return r.returncode, r.stdout.decode(errors="replace")


def pcm_md5(path):
    r = subprocess.run(["ffmpeg", "-v", "error", "-i", str(path), "-f", "s16le", "-"],
                       stdout=subprocess.PIPE, check=True)
    return hashlib.md5(r.stdout).hexdigest()


def strip_metadata_blocks(lines):
    out, skip = [], False
    for l in lines:
        if l == "  Metadata:":
            skip = True
            continue
        if skip:
            if l.startswith("    "):
                continue
            skip = False
        out.append(l)
    return out


# Lines of the header that differ by design: names and versions, features
# audiodump drops (AcoustID, the log's FUN512), and the date
DROP = re.compile(r"^(cyanrip |audiodump |AcoustID|Log FUN512|Ripping finished at"
                  r"|AcoustID: )")


def norm_log(text, out):
    text = text.replace(str(out) + "/", "")
    lines = [l for l in text.splitlines() if not DROP.match(l)]
    return strip_metadata_blocks(lines)


def norm_cue(text):
    return [l for l in text.splitlines() if not l.startswith("REM COMMENT ")]


def checksums(text):
    keys = ("EAC CRC32:", "Accurip v1:", "Accurip v2:", "Accurip 450:", "CRC32:",
            "Frames:", "Samples:", "Start LSN:", "End LSN:", "Pregap LSN:")
    return [l.strip() for l in text.splitlines() if l.strip().startswith(keys)]


def compare(name, img, offset=0, cr_extra=(), ad_extra=()):
    if ONLY and name not in ONLY:
        return
    cr_out, ad_out = WORK / f"cr_{name}", WORK / f"ad_{name}"
    ec, log = run([CR, "-d", WORK / img, "-N", "-A", "-U", "-s", offset, "-P", "0",
                   "-o", "flac", "-D", cr_out, "-F", "{track}", "-L", "log",
                   "-M", "sheet", *cr_extra])
    if ec != 0:
        fail(f"{name}: cyanrip exited with {ec}\n{log}")
        return
    ec, log = run([AD, "rip", "-d", WORK / img, "-A", "-C", "-s", offset, "-P", "0",
                   "-n", "{track}", *ad_extra, ad_out])
    if ec != 0:
        fail(f"{name}: audiodump exited with {ec}\n{log}")
        return

    cr_files = sorted(p.name for p in cr_out.iterdir() if p.suffix in (".flac", ".bin"))
    ad_files = sorted(p.name for p in ad_out.iterdir() if p.suffix in (".flac", ".bin"))
    if cr_files != ad_files:
        fail(f"{name}: files {ad_files} != cyanrip's {cr_files}")
        return

    for f in cr_files:
        if f.endswith(".flac"):
            a, b = pcm_md5(ad_out / f), pcm_md5(cr_out / f)
            if a != b:
                fail(f"{name}: {f} PCM {a} != cyanrip's {b}")
        elif (ad_out / f).read_bytes() != (cr_out / f).read_bytes():
            fail(f"{name}: {f} differs from cyanrip's")

    cr_log = (cr_out / "log.log").read_text()
    ad_log = (ad_out / "rip.log").read_text()
    if checksums(cr_log) != checksums(ad_log):
        fail(f"{name}: checksums differ:\n  cyanrip:   {checksums(cr_log)}\n"
             f"  audiodump: {checksums(ad_log)}")

    a, b = norm_log(ad_log, ad_out), norm_log(cr_log, cr_out)
    if a != b:
        import difflib
        fail(f"{name}: log differs from cyanrip's:\n" +
             "\n".join(difflib.unified_diff(b, a, "cyanrip", "audiodump", lineterm="")))

    a, b = norm_cue((ad_out / "rip.cue").read_text()), norm_cue((cr_out / "sheet.cue").read_text())
    if a != b:
        fail(f"{name}: CUE sheet differs from cyanrip's:\n  cyanrip:   {b}\n  audiodump: {a}")
    else:
        print(f"{name}: same audio, checksums, log and CUE sheet as cyanrip")


with tempfile.TemporaryDirectory() as tmpdir:
    WORK = Path(tmpdir)
    os.environ["AUDIODUMP_CONFIG_DIR"] = str(WORK / "config")

    # libcdio pairs .cue and .bin files by basename, so stage a copy per sheet
    for f in FIX.glob("*.cue"):
        shutil.copy(f, WORK)
    shutil.copy(FIX / "cdda.nrg", WORK)
    for name in ("basic", "pregap", "preemph"):
        shutil.copy(FIX / "cdda.bin", WORK / f"{name}.bin")
    for name in ("mixed", "trailing"):
        shutil.copy(FIX / f"{name}.bin", WORK / f"{name}.bin")

    compare("basic", "basic.cue")
    # Offsets: positive, negative, and larger than a frame (588 samples)
    compare("offset48", "basic.cue", 48)
    compare("offset-48", "basic.cue", -48)
    compare("offset700", "basic.cue", 700)
    compare("offset-1300", "basic.cue", -1300)
    compare("pregap", "pregap.cue")
    compare("pregap_offset", "pregap.cue", 6)
    compare("pregap_track", "pregap.cue", 0, ("-p", "1=track", "-p", "2=track"),
            ("-p", "1=track", "-p", "2=track"))
    compare("pregap_drop", "pregap.cue", 0, ("-p", "2=drop"), ("-p", "2=drop"))
    compare("pregap_merge", "pregap.cue", 0, ("-p", "2=merge"), ("-p", "2=merge"))
    compare("preemph", "preemph.cue")
    compare("preemph_off", "preemph.cue", 0, ("-W",), ("-W",))
    compare("mixed", "mixed.cue")
    # (cyanrip spins forever on a leading data track with a negative offset)
    compare("mixed_offset", "mixed.cue", 30)
    compare("trailing", "trailing.cue")
    compare("trailing_merge", "trailing.cue", 0, ("-p", "3=merge"), ("-p", "3=merge"))
    compare("nrg", "cdda.nrg")
    compare("repeat", "basic.cue", 0, ("-Z", "2"), ("-Z", "2"))

if fails:
    print(f"{fails} check(s) failed")
    sys.exit(1)
print("all match cyanrip")
