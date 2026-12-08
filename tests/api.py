#!/usr/bin/env python3
# The API against a daemon reading disc images instead of drives: the
# drives and their discs, the token, a rip queued behind another, a rip
# stopped halfway that keeps its finished tracks, one that finishes, and the
# events telling all of it.
#
# Usage: api.py <audiodump> <fixtures-dir>

import json
import os
import shutil
import signal
import socket
import subprocess
import sys
import tempfile
import threading
import time
import urllib.error
import urllib.request
from pathlib import Path

AD = sys.argv[1]
FIX = Path(sys.argv[2])
fails = 0


def fail(msg):
    global fails
    print("FAIL:", msg)
    fails += 1


def check(cond, msg):
    if not cond:
        fail(msg)
    return cond


def free_port():
    s = socket.socket()
    s.bind(("127.0.0.1", 0))
    port = s.getsockname()[1]
    s.close()
    return port


class Api:
    def __init__(self, base, token):
        self.base, self.token = base, token

    def call(self, method, path, body=None, token=True):
        data = json.dumps(body).encode() if body is not None else None
        req = urllib.request.Request(self.base + path, data=data, method=method)
        if token:
            req.add_header("Authorization", f"Bearer {self.token if token is True else token}")
        if data:
            req.add_header("Content-Type", "application/json")
        try:
            with urllib.request.urlopen(req, timeout=60) as r:
                return r.status, json.loads(r.read() or b"null")
        except urllib.error.HTTPError as e:
            return e.code, json.loads(e.read() or b"null")


class Events(threading.Thread):
    """Collects what /events sends"""

    def __init__(self, base, token):
        super().__init__(daemon=True)
        self.base, self.token, self.events = base, token, []
        self.ready = threading.Event()

    def run(self):
        req = urllib.request.Request(self.base + "/events")
        req.add_header("Authorization", f"Bearer {self.token}")
        with urllib.request.urlopen(req, timeout=300) as r:
            self.ready.set()
            kind = None
            for raw in r:
                line = raw.decode().rstrip("\n")
                if line.startswith("event: "):
                    kind = line[7:]
                elif line.startswith("data: ") and kind:
                    self.events.append((time.time(), kind, json.loads(line[6:])))
                    kind = None

    def of(self, kind, rip=None):
        return [e for t, k, e in self.events if k == kind and (rip is None or e.get("id") == rip)]


def wait_for(api, rip, states, timeout=120):
    deadline = time.time() + timeout
    while time.time() < deadline:
        st, j = api.call("GET", f"/rips/{rip}")
        if j and j.get("state") in states:
            return j
        time.sleep(0.1)
    raise TimeoutError(f"rip {rip} never got to {states}")


with tempfile.TemporaryDirectory() as tmp:
    work = Path(tmp)
    cfg = work / "config"
    cfg.mkdir()
    shutil.copy(FIX / "basic.cue", work)
    shutil.copy(FIX / "cdda.bin", work / "basic.bin")
    shutil.copy(FIX / "mixed.cue", work)
    shutil.copy(FIX / "mixed.bin", work)
    port = free_port()
    (cfg / "audiodump.conf").write_text(
        f"address = 127.0.0.1:{port}\n"
        f"folder = {work}/rips\n"
        "pattern = {album}/{track}\n"
        f"drives = {work}/basic.cue, {work}/mixed.cue\n"
        "udev = no\n")

    env = dict(os.environ, AUDIODUMP_CONFIG_DIR=str(cfg),
               # Slow enough to be stopped halfway
               AUDIODUMP_FAULTS="slow=3",
               # No network: AccurateRip and the cover are asked for nowhere
               AUDIODUMP_AR_URL="http://127.0.0.1:9", AUDIODUMP_CAA_URL="http://127.0.0.1:9",
               AUDIODUMP_MB_URL="http://127.0.0.1:9")
    log = open(work / "daemon.log", "w+")
    daemon = subprocess.Popen([AD, "serve"], stdout=log, stderr=subprocess.STDOUT, env=env)
    base = f"http://127.0.0.1:{port}/api/v1"
    try:
        deadline = time.time() + 20
        while time.time() < deadline:
            if (cfg / "token").exists():
                try:
                    socket.create_connection(("127.0.0.1", port), 0.2).close()
                    break
                except OSError:
                    pass
            time.sleep(0.05)
        token = (cfg / "token").read_text().strip()
        check(oct((cfg / "token").stat().st_mode & 0o777) == "0o600", "the token isn't private")
        api = Api(base, token)

        # The token
        st, j = api.call("GET", "/drives", token=False)
        check(st == 401, f"no token: {st}")
        st, j = api.call("GET", "/drives", token="wrong")
        check(st == 401, f"a wrong token: {st}")

        ev = Events(base, token)
        ev.start()
        ev.ready.wait(10)

        # The drives and their discs
        st, j = api.call("GET", "/drives")
        ids = [d["id"] for d in j["drives"]]
        if check(st == 200 and ids == ["basic", "mixed"], f"drives: {st} {ids}"):
            basic = j["drives"][0]
            check(basic["disc"] and basic["disc"]["discid"], "the disc has no disc ID")
            check(len(basic["disc"]["tracks"]) == 2, "basic: not 2 tracks")
            check(basic["offset"] == 0 and basic["busy"] is False, f"basic: {basic}")
            print("drives: listed, with their discs")
        st, j = api.call("GET", "/drives/nope")
        check(st == 404, f"an unknown drive: {st}")
        time.sleep(0.3)
        check(len(ev.of("disc")) == 2, f"/events didn't start with the discs: {ev.of('disc')}")

        # Requests that are wrong
        for body, want in (({}, 400), ({"drive": "nope"}, 404),
                           ({"drive": "basic", "release": "x"}, 400),
                           ({"drive": "basic", "medium": 1}, 400),
                           ({"drive": "basic", "folder": "relative"}, 400),
                           ({"drive": "basic", "pregap": {"2": "eat"}}, 400)):
            st, j = api.call("POST", "/rips", body)
            check(st == want, f"POST /rips {body}: {st}, wanted {want}: {j}")
        st, j = api.call("POST", "/drives/basic/eject")
        check(st == 409, f"ejecting an image: {st}")
        st, j = api.call("GET", "/drives/basic/fit")
        check(st == 400, f"fit without a release: {st}")

        # A rip, and a second for the same drive, which waits
        st, first = api.call("POST", "/rips", {"drive": "basic", "folder": str(work / "a"),
                                               "pregap": {"2": "default"}})
        check(st == 201 and first["state"] in ("queued", "reading"), f"POST /rips: {st} {first}")
        st, second = api.call("POST", "/rips", {"drive": "basic", "folder": str(work / "b")})
        check(st == 201 and second["state"] == "queued", f"a second rip doesn't wait: {second}")
        # And one on another drive, side by side
        st, other = api.call("POST", "/rips", {"drive": "mixed", "folder": str(work / "m")})
        check(st == 201, f"a rip on the other drive: {st} {other}")

        # Stop the first halfway, in track 2
        deadline = time.time() + 60
        while time.time() < deadline:
            st, j = api.call("GET", f"/rips/{first['id']}")
            if j["track"] == 2 and j["tracks"][1]["progress"]["done"] > 100:
                break
            time.sleep(0.05)
        st, j = api.call("GET", "/drives/basic")
        check(j["busy"] and j["job"] == first["id"] and j["queue"] == [second["id"]],
              f"the drive while ripping: {j}")
        st, j = api.call("DELETE", f"/rips/{first['id']}")
        check(st == 202, f"DELETE a running rip: {st}")
        j = wait_for(api, first["id"], ("stopped", "done", "failed"))
        if check(j["state"] == "stopped", f"the stopped rip: {j['state']} {j.get('error')}"):
            t1, t2 = j["tracks"]
            check(t1["state"] == "done" and Path(t1["file"]).exists(), f"track 1: {t1}")
            check(t2["state"] == "incomplete" and t2["file"] is None, f"track 2: {t2}")
            check(not (work / "a" / "Unknown disc (ONPX)" / "2.flac").exists(),
                  "the unfinished 2.flac was left behind")
            check(t1["file"] in j["files"] and j["log"] in j["files"], f"files: {j['files']}")
            check("Stopping, ripping incomplete!" in Path(j["log"]).read_text(),
                  "the log doesn't say it stopped")
            print("stop: finished track kept and listed, unfinished file removed")

        # The second then runs, and finishes
        j = wait_for(api, second["id"], ("done", "failed", "stopped"))
        if check(j["state"] == "done", f"the second rip: {j['state']} {j.get('error')}"):
            check(all(t["state"] == "done" for t in j["tracks"]), f"tracks: {j['tracks']}")
            check(all(Path(f).exists() for f in j["files"]), "a listed file is missing")
            check(any(f.endswith(".cue") for f in j["files"]), "no .cue")
            check(j["tracks"][0]["checksums"]["eac_crc32"] == "77C2791A",
                  f"track 1's CRC: {j['tracks'][0]['checksums']}")
            check(j["skips"] == 0 and j["tracks"][0]["skips"] == 0, f"skips: {j['skips']}")
            check(j["tracks"][0]["accurip"]["status"] in ("error", "not_found"),
                  f"AccurateRip, offline: {j['tracks'][0]['accurip']}")
            print("rip: queued, then done, files and checksums listed")

        j = wait_for(api, other["id"], ("done", "failed", "stopped"))
        check(j["state"] == "done", f"the other drive's rip: {j['state']} {j.get('error')}")
        check(any(t["data"] for t in j["tracks"]), "mixed: the data track isn't listed")

        # A target that exists is refused before reading
        st, again = api.call("POST", "/rips", {"drive": "basic", "folder": str(work / "b")})
        j = wait_for(api, again["id"], ("done", "failed", "stopped"))
        check(j["state"] == "failed" and j["error"], f"ripping over a rip: {j['state']}")

        # A queued rip can be dropped
        st, r1 = api.call("POST", "/rips", {"drive": "basic", "folder": str(work / "c")})
        st, r2 = api.call("POST", "/rips", {"drive": "basic", "folder": str(work / "d")})
        st, j = api.call("DELETE", f"/rips/{r2['id']}")
        check(st == 200 and j["state"] == "stopped", f"DELETE a queued rip: {st} {j['state']}")
        api.call("DELETE", f"/rips/{r1['id']}")
        wait_for(api, r1["id"], ("done", "failed", "stopped"))
        check(not (work / "d").exists(), "the dropped rip wrote something")

        # Offline: MusicBrainz and AccurateRip can't be reached, which is said
        st, j = api.call("GET", "/drives/basic/releases")
        check(st == 502 and "MusicBrainz" in j["error"], f"releases offline: {st} {j}")
        st, j = api.call("GET", "/drives/basic/fit?release=8c4249aa-4abf-4d42-9d4e-dd106419cfaa")
        check(st == 502, f"fit offline: {st} {j}")
        st, off = api.call("POST", "/drives/basic/offset")
        check(st == 201 and off["kind"] == "offset", f"POST offset: {st} {off}")
        j = wait_for(api, off["id"], ("done", "failed", "stopped"))
        check(j["state"] == "failed" and j["error"], f"offset offline: {j}")

        st, j = api.call("GET", "/rips")
        check(st == 200 and len(j["rips"]) == 7, f"GET /rips: {len(j['rips'])}")

        # Events: rip state changes, and progress no more than twice a second
        time.sleep(0.5)
        states = [e["state"] for e in ev.of("rip", first["id"])]
        check(states[0] in ("queued", "reading") and states[-1] == "stopped",
              f"rip events of the stopped rip: {states}")
        states = [e["state"] for e in ev.of("rip", second["id"])]
        check(states[0] == "queued" and "reading" in states and states[-1] == "done",
              f"rip events of the second rip: {states}")
        prog = [(t, e) for t, k, e in ev.events if k == "progress" and e["id"] == second["id"]]
        check(len(prog) >= 3, f"few progress events: {len(prog)}")
        # Each pass of a track may end with one more, at once
        close = [b for a, b in zip(prog, prog[1:])
                 if b[0] - a[0] < 0.45 and b[1]["done"] != b[1]["total"]]
        check(not close, f"progress more than twice a second: {len(close)} times")
        print(f"events: {len(ev.events)} sent, progress throttled")
    finally:
        daemon.send_signal(signal.SIGTERM)
        try:
            ec = daemon.wait(timeout=30)
            check(ec == 0, f"the daemon exited with {ec}")
        except subprocess.TimeoutExpired:
            daemon.kill()
            fail("the daemon didn't stop on SIGTERM")
        if fails:
            log.seek(0)
            print("daemon log:\n" + log.read())

if fails:
    print(f"{fails} check(s) failed")
    sys.exit(1)
print("all API checks pass")
