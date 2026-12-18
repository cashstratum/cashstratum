#!/usr/bin/env python3
"""proxy_vrolling_e2e.py -- black-box check of SV1 version rolling through the
CashStratum proxy modes.

A fake SV1 upstream (127.0.0.1) and a raw-socket miner sit on either side of a
real daemon started in proxy mode. The upstream records every line it
receives and validates every submitted share's header hash itself, so "the
upstream accepted it" means the upstream-side hash, built from exactly the
bytes the proxy forwarded, met difficulty 1. A share that reaches the upstream
without its version bits fails that check.

What is covered:
  * mining.configure is the first line on a fresh upstream connection, and
    the grant (upstream mask AND local mask) is honoured for every reply
    shape: granted, narrower, refused, error, null, true without a mask, bad
    hex, no reply, and a reply that only arrives after authorisation.
  * the configure reply a miner gets (before or after subscribe) carries the
    grant, and "version-rolling": false when the grant is zero.
  * submits with bits outside the grant are rejected locally and never
    reach the upstream; rolled shares inside it reach the upstream with six
    params, plain shares with five.
  * an upstream mining.set_version_mask is relayed to configured miners only,
    and takes effect on the next submit.
  * the same behaviour under -u and under a binary named csproxy.
  * shares credited locally == shares the upstream accepted.

Real share work: the daemon recomputes every header hash and refuses
anything below difficulty 1, about 2^32 double-SHA256 tries per share.
The job is fixed, the extranonce1 is the upstream's constant (nonce2length 4
against a 4 byte extranonce2 leaves no per-client bytes), so the solutions
are the same on every run. They are carried in FIXTURES below, produced by
testing/vroll_search.c, and verified with hashlib before any daemon starts.
`--print-search` prints the commands that regenerate them.

"Credited locally" is counted two ways that must agree: the miner's own
accepted replies, and the daemon log's "Accepted client" lines.

Stdlib only. Linux (the daemon needs epoll). Usage:
    proxy_vrolling_e2e.py --daemon /path/to/built/daemon [--only NAME ...]
Exit status is non-zero if any assertion fails.
"""

import argparse
import atexit
import hashlib
import json
import os
import shutil
import signal
import socket
import struct
import subprocess
import sys
import tempfile
import threading
import time

# ---------------------------------------------------------------------------
# The fixed job and its precomputed solutions
# ---------------------------------------------------------------------------

PREVHASH = bytes.fromhex("b9778c08465c523e4a59571a995a404caa1fc50c6b30a421e1e9d21dd2c1f1c3")
COINB1 = "01000000010000000000000000000000000000000000000000000000000000000000000000ffffffff1003a08601"
EXTRANONCE1 = "a1b2c3d4"
NONCE2_SIZE = 4
COINB2 = "00000000ffffffff0100f2052a010000001976a914000102030405060708090a0b0c0d0e0f1011121388ac00000000"
JOB_VERSION = 0x20000000
JOB_NBITS = "1803a30c"
JOB_NTIME = "6b000000"
JOB_ID = "e2ejob1"
DIFF1_TARGET = 0xFFFF << 208

# name -> (version bits, nonce2, nonce). Bits 0 means a plain share.
FIXTURES = {
    "U1": (0x00000000, "00000001", "b805aaf3"),
    "U2": (0x00000000, "00000100", "3604837b"),
    "R1": (0x00006000, "00000201", "277ddd09"),
    "R2": (0x00ffe000, "00000301", "299bb3ef"),
    "R3": (0x00200000, "00000401", "ffeddfbf"),
    "R4": (0x00018000, "00000503", "7d16424a"),
}

LOCAL_MASK = 0x1FFFE000
NARROW = 0x00FFE000
OUT_OF_GRANT = 0x10000000      # inside the local mask, outside NARROW
OUT_OF_LOCAL = 0x00000001      # outside every mask
USER = "e2e.worker"


def sha256d(b):
    return hashlib.sha256(hashlib.sha256(b).digest()).digest()


def header_hash(nonce2_hex, ntime_hex, nonce_hex, bits):
    """Header hash for the fixed job, extranonce1 included in the coinbase."""
    coinbase = bytes.fromhex(COINB1 + EXTRANONCE1 + nonce2_hex + COINB2)
    merkle = sha256d(coinbase)
    ver = JOB_VERSION | bits
    header = (struct.pack("<I", ver) + PREVHASH + merkle +
              struct.pack("<I", int(ntime_hex, 16)) +
              struct.pack("<I", int(JOB_NBITS, 16)) +
              struct.pack("<I", int(nonce_hex, 16)))
    return sha256d(header)


def meets_diff1(h):
    return int.from_bytes(h, "little") <= DIFF1_TARGET


def stratum_prevhash():
    """Prevhash as stratum sends it: each 4 byte group reversed."""
    return b"".join(PREVHASH[i:i + 4][::-1] for i in range(0, 32, 4)).hex()


FIXTURE_BY_SHARE = {}


def load_fixtures():
    """Check every fixture meets difficulty 1 for the version it claims."""
    bad = []
    for name, fx in FIXTURES.items():
        if fx is None:
            bad.append(name + " (missing)")
            continue
        bits, n2, nonce = fx
        if not meets_diff1(header_hash(n2, JOB_NTIME, nonce, bits)):
            bad.append(name)
        FIXTURE_BY_SHARE[(n2, nonce)] = (name, bits)
    return bad


def print_search_commands():
    print("Regenerate a fixture with (from a built tree, cc -O3 -pthread):")
    base = ("vroll_search --version %08x --prevhash %s --coinbase-prefix %s%s "
            "--coinbase-suffix %s --nonce2len %d --ntime %s --nbits %s --threads N"
            % (JOB_VERSION, PREVHASH.hex(), COINB1, EXTRANONCE1, COINB2,
               NONCE2_SIZE, JOB_NTIME, JOB_NBITS))
    for name, fx in FIXTURES.items():
        bits = fx[0] if fx else 0
        print("  %s: %s --vbits %08x --nonce2 <unused start>" % (name, base, bits))


# ---------------------------------------------------------------------------
# Result reporting
# ---------------------------------------------------------------------------

RESULTS = []


def check(ref, name, ok, detail=""):
    RESULTS.append(bool(ok))
    print("%s  [%s] %s%s" % ("PASS" if ok else "FAIL", ref, name,
                             (" -- " + detail) if detail else ""), flush=True)
    return ok


# ---------------------------------------------------------------------------
# Fake upstream
# ---------------------------------------------------------------------------

class FakeUpstream(object):
    """One listener. Connection N (0-based, in accept order) behaves per
    modes[min(N, len(modes) - 1)]:
      grant:<hex>   answer configure with that mask
      refuse        {"version-rolling": false}
      error         JSON-RPC error
      null          result null
      nomask        {"version-rolling": true} with no mask
      badhex        {"version-rolling": true, "version-rolling.mask": "zz"}
      silent        never answer configure
      late:<hex>    hold the configure reply and send it right before the
                    authorize reply, after the proxy's wait has expired
      none          not a stratum upstream that knows configure: answer it
                    with an "unknown method" error
    """

    def __init__(self, port, modes, coalesce=False):
        self.coalesce = coalesce
        self.port = port
        self.modes = modes
        self.lines = []          # (conn, monotonic time, parsed or raw)
        self.submits = []        # dicts, one per mining.submit
        self.conns = {}
        self.nconn = 0
        self.lock = threading.Lock()
        self.stop = False
        self.sock = socket.socket()
        self.sock.setsockopt(socket.SOL_SOCKET, socket.SO_REUSEADDR, 1)
        self.sock.bind(("127.0.0.1", port))
        self.sock.listen(16)
        threading.Thread(target=self._accept, daemon=True).start()

    def _accept(self):
        while not self.stop:
            try:
                c, _ = self.sock.accept()
            except OSError:
                return
            with self.lock:
                idx = self.nconn
                self.nconn += 1
                self.conns[idx] = c
            threading.Thread(target=self._serve, args=(c, idx), daemon=True).start()

    def close(self):
        self.stop = True
        try:
            self.sock.close()
        except OSError:
            pass
        for c in list(self.conns.values()):
            try:
                c.close()
            except OSError:
                pass

    def mode(self, idx):
        return self.modes[min(idx, len(self.modes) - 1)]

    def send(self, idx, obj):
        c = self.conns.get(idx)
        if not c:
            return
        try:
            c.sendall((json.dumps(obj) + "\n").encode())
        except OSError:
            pass

    def drop(self, idx):
        c = self.conns.pop(idx, None)
        if c:
            try:
                c.shutdown(socket.SHUT_RDWR)
            except OSError:
                pass
            c.close()

    def push_mask(self, hexmask):
        for idx in list(self.conns):
            self.send(idx, {"id": None, "method": "mining.set_version_mask", "params": [hexmask]})

    def _configure_reply(self, idx, rid):
        m = self.mode(idx)
        if m.startswith("grant:") or m.startswith("late:"):
            mask = m.split(":", 1)[1]
            return {"id": rid, "result": {"version-rolling": True, "version-rolling.mask": mask}, "error": None}
        if m == "refuse":
            return {"id": rid, "result": {"version-rolling": False}, "error": None}
        if m == "error":
            return {"id": rid, "result": None, "error": [20, "version rolling unsupported", None]}
        if m == "none":
            return {"id": rid, "result": None, "error": [20, "Unknown method", None]}
        if m == "null":
            return {"id": rid, "result": None, "error": None}
        if m == "nomask":
            return {"id": rid, "result": {"version-rolling": True}, "error": None}
        if m == "badhex":
            return {"id": rid, "result": {"version-rolling": True, "version-rolling.mask": "zz"}, "error": None}
        return None

    def _serve(self, c, idx):
        buf = b""
        held = None
        while not self.stop:
            try:
                data = c.recv(65536)
            except OSError:
                return
            if not data:
                return
            buf += data
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                if not raw.strip():
                    continue
                try:
                    msg = json.loads(raw)
                except ValueError:
                    msg = raw.decode(errors="replace")
                with self.lock:
                    self.lines.append((idx, time.monotonic(), msg))
                if not isinstance(msg, dict):
                    continue
                method, rid = msg.get("method"), msg.get("id")
                if method == "mining.configure":
                    mode = self.mode(idx)
                    if mode == "silent":
                        continue
                    if mode.startswith("late:"):
                        held = self._configure_reply(idx, rid)
                        continue
                    self.send(idx, self._configure_reply(idx, rid))
                elif method == "mining.subscribe":
                    self.send(idx, {"id": rid, "error": None, "result": [
                        [["mining.set_difficulty", "sub1"], ["mining.notify", "sub1"]],
                        EXTRANONCE1, NONCE2_SIZE]})
                elif method == "mining.authorize":
                    if held is not None:
                        self.send(idx, held)
                        held = None
                        time.sleep(0.05)
                    frames = [{"id": rid, "result": True, "error": None},
                              {"id": None, "method": "mining.set_difficulty", "params": [1]},
                              {"id": None, "method": "mining.notify", "params": [
                                  JOB_ID, stratum_prevhash(), COINB1, COINB2, [],
                                  "%08x" % JOB_VERSION, JOB_NBITS, JOB_NTIME, True]}]
                    if self.coalesce:
                        # authorize reply, difficulty and job in one write
                        c.sendall("".join(json.dumps(f) + "\n" for f in frames).encode())
                    else:
                        # Paced so each frame is its own TCP segment; the
                        # daemon only drains data it has already read when
                        # the next upstream event arrives, see "coalesce".
                        for f in frames:
                            self.send(idx, f)
                            time.sleep(0.05)
                elif method == "mining.submit":
                    self._submit(idx, msg)

    def _submit(self, idx, msg):
        p = msg.get("params", [])
        rec = {"conn": idx, "nparams": len(p), "params": p, "accepted": False}
        try:
            bits = int(p[5], 16) if len(p) > 5 else 0
            h = header_hash(p[2], p[3], p[4], bits)
            rec["accepted"] = p[1] == JOB_ID and meets_diff1(h)
            rec["bits"] = bits
        except (ValueError, IndexError, TypeError):
            pass
        with self.lock:
            self.submits.append(rec)
        if rec["accepted"]:
            self.send(idx, {"id": msg.get("id"), "result": True, "error": None})
        else:
            self.send(idx, {"id": msg.get("id"), "result": False, "error": [23, "Low difficulty share", None]})

    def methods(self, conn=None):
        with self.lock:
            return [(i, m.get("method")) for i, _, m in self.lines
                    if isinstance(m, dict) and (conn is None or i == conn)]

    def first_line(self, conn=0):
        with self.lock:
            for i, _, m in self.lines:
                if i == conn:
                    return m
        return None

    def wait(self, pred, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            if pred():
                return True
            time.sleep(0.1)
        return pred()

    def accepted_count(self):
        with self.lock:
            return sum(1 for s in self.submits if s["accepted"])


# ---------------------------------------------------------------------------
# Raw-socket miner
# ---------------------------------------------------------------------------

class Miner(object):
    def __init__(self, port):
        self.sock = socket.create_connection(("127.0.0.1", port), timeout=5)
        self.msgs = []
        self.lock = threading.Lock()
        self.nid = 0
        self.alive = True
        self.enonce1 = None
        self.nonce2size = None
        self.job = None
        self.accepts = 0
        threading.Thread(target=self._read, daemon=True).start()

    def _read(self):
        buf = b""
        while self.alive:
            try:
                data = self.sock.recv(65536)
            except OSError:
                return
            if not data:
                return
            buf += data
            while b"\n" in buf:
                raw, buf = buf.split(b"\n", 1)
                try:
                    msg = json.loads(raw)
                except ValueError:
                    continue
                with self.lock:
                    self.msgs.append(msg)

    def close(self):
        self.alive = False
        try:
            self.sock.close()
        except OSError:
            pass

    def call(self, method, params, timeout=8):
        self.nid += 1
        rid = self.nid
        try:
            self.sock.sendall((json.dumps({"id": rid, "method": method, "params": params}) + "\n").encode())
        except OSError:
            return None
        return self.reply(rid, timeout)

    def reply(self, rid, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            with self.lock:
                for m in self.msgs:
                    if m.get("id") == rid and "method" not in m:
                        return m
            time.sleep(0.05)
        return None

    def wait_msg(self, method, timeout):
        end = time.monotonic() + timeout
        while time.monotonic() < end:
            with self.lock:
                for m in self.msgs:
                    if m.get("method") == method:
                        return m
            time.sleep(0.05)
        return None

    def all(self, method):
        with self.lock:
            return [m for m in self.msgs if m.get("method") == method]

    def configure(self):
        return self.call("mining.configure", [["version-rolling"],
                         {"version-rolling.mask": "ffffffff", "version-rolling.min-bit-count": 2}])

    def subscribe(self):
        r = self.call("mining.subscribe", ["e2e-miner/1"])
        res = r.get("result") if r else None
        if isinstance(res, list) and len(res) >= 3:
            self.enonce1, self.nonce2size = res[1], res[2]
        return r

    def authorize(self):
        r = self.call("mining.authorize", [USER, "x"])
        n = self.wait_msg("mining.notify", 10)
        if n:
            self.job = n["params"]
        return r

    def submit(self, fixture, bits=None):
        """Submit a fixture's nonce2/nonce. bits overrides the fixture's bits
        (used to send out-of-grant bits, which are refused before any work
        is checked). bits == 0 sends five params."""
        fbits, n2, nonce = FIXTURES[fixture]
        b = fbits if bits is None else bits
        params = [USER, self.job[0], n2, self.job[7], nonce]
        if b:
            params.append("%08x" % b)
        r = self.call("mining.submit", params)
        ok = bool(r and r.get("result") is True)
        self.accepts += ok
        err = ""
        if r and r.get("error"):
            e = r["error"]
            err = e[1] if isinstance(e, list) and len(e) > 1 else str(e)
        elif not ok:
            err = "no error text; reply=%s" % (json.dumps(r) if r else "none (timeout)")
        return ok, err


# ---------------------------------------------------------------------------
# Daemon harness
# ---------------------------------------------------------------------------

CLEANUP = []


def kill_all():
    for fn in reversed(CLEANUP):
        try:
            fn()
        except Exception:
            pass
    CLEANUP.clear()


atexit.register(kill_all)


def free_port(used):
    import random
    for _ in range(200):
        p = random.randint(2000, 3900)
        if p in used:
            continue
        s = socket.socket()
        try:
            s.bind(("127.0.0.1", p))
        except OSError:
            continue
        finally:
            s.close()
        used.add(p)
        return p
    raise RuntimeError("no free port below 4000")


USED_PORTS = set()


class Scenario(object):
    def __init__(self, daemon, modes, flags=("-p",), link_name=None, version_mask=None, tag="s", coalesce=False):
        self.workdir = tempfile.mkdtemp(prefix="vroll-%s-" % tag)
        self.up_port = free_port(USED_PORTS)
        self.miner_port = free_port(USED_PORTS)
        self.upstream = FakeUpstream(self.up_port, modes, coalesce)
        self.name = "vr%d" % self.miner_port
        logdir = os.path.join(self.workdir, "logs")
        sockdir = os.path.join(self.workdir, "sock") + "/"
        os.makedirs(logdir)
        os.makedirs(sockdir)
        conf = {
            "proxy": [{"url": "127.0.0.1:%d" % self.up_port, "auth": USER, "pass": "x"}],
            "serverurl": ["127.0.0.1:%d" % self.miner_port],
            "mindiff": 1, "startdiff": 1, "maxdiff": 1,
            "nonce2length": NONCE2_SIZE,
            "update_interval": 30,
            "logdir": logdir,
        }
        if version_mask is not None:
            conf["version_mask"] = version_mask
        self.conf_path = os.path.join(self.workdir, "proxy.conf")
        with open(self.conf_path, "w") as f:
            json.dump(conf, f)
        binary = daemon
        if link_name:
            binary = os.path.join(self.workdir, link_name)
            os.symlink(os.path.abspath(daemon), binary)
        self.logfile = os.path.join(logdir, self.name + ".log")
        self.out = open(os.path.join(self.workdir, "stdout.log"), "w")
        argv = [binary] + list(flags) + ["-c", self.conf_path, "-s", sockdir,
                                          "-n", self.name, "-l", "7", "-L"]
        self.proc = subprocess.Popen(argv, cwd=self.workdir, stdout=self.out,
                                     stderr=subprocess.STDOUT, start_new_session=True)
        CLEANUP.append(self.stop)
        self.miners = []

    def stop(self):
        for m in self.miners:
            m.close()
        self.miners = []
        if self.proc and self.proc.poll() is None:
            try:
                os.killpg(self.proc.pid, signal.SIGTERM)
                self.proc.wait(timeout=8)
            except Exception:
                try:
                    os.killpg(self.proc.pid, signal.SIGKILL)
                except Exception:
                    pass
        self.upstream.close()

    def log(self):
        out = ""
        for p in (self.logfile, os.path.join(self.workdir, "stdout.log")):
            try:
                with open(p, errors="replace") as f:
                    out += f.read()
            except OSError:
                pass
        return out

    def credited(self):
        return self.log().count("Accepted client ")

    def alive(self):
        return self.proc.poll() is None

    def ready(self, timeout=40):
        """Wait until the upstream saw the authorize and the daemon serves."""
        up = self.upstream
        if not up.wait(lambda: any(m == "mining.authorize" for _, m in up.methods()), timeout):
            return False
        time.sleep(1.5)
        return True

    def miner(self, configure=None, retries=15):
        """Connect, optionally configure first ('before') or after subscribe
        ('after'), subscribe and authorize. Returns (miner, configure reply)."""
        for _ in range(retries):
            m = Miner(self.miner_port)
            cfg = None
            try:
                if configure == "before":
                    cfg = m.configure()
                sub = m.subscribe()
                if not sub or not sub.get("result"):
                    raise RuntimeError("subscribe failed: %r" % (sub,))
                if configure == "after":
                    cfg = m.configure()
                auth = m.authorize()
                if not (auth and auth.get("result") is True and m.job):
                    raise RuntimeError("authorize failed: %r" % (auth,))
                self.miners.append(m)
                return m, cfg
            except Exception as exc:
                self.last_error = "%s: %s" % (type(exc).__name__, exc)
                m.close()
                time.sleep(1)
        if getattr(self, "last_error", None):
            print("      last miner error: %s" % self.last_error)
            tail = [l for l in self.log().splitlines() if "no sdata" not in l and "Pool:" not in l and "Json found" not in l and l.strip()][22:70]
            for l in tail:
                print("      daemon: %s" % l[:220])
        return None, None


def cfg_mask(reply):
    """(version-rolling flag, mask string) from a configure reply."""
    res = (reply or {}).get("result") or {}
    return res.get("version-rolling"), res.get("version-rolling.mask")


def upstream_param_shape(up):
    """Every upstream submit must carry the bits of the share the fixture
    represents: 6 params for a rolled share, 5 for a plain one."""
    wrong = []
    with up.lock:
        for s in up.submits:
            p = s["params"]
            key = (p[2][-8:], p[4]) if len(p) >= 5 else None
            fx = FIXTURE_BY_SHARE.get(key)
            if not fx:
                continue
            _, bits = fx
            want = 6 if bits else 5
            if s["nparams"] != want or (bits and int(p[5], 16) != bits):
                wrong.append((fx[0], s["nparams"]))
    return wrong


def end_to_end(ref, sc):
    """credited locally == miner accept replies == upstream accepted."""
    up = sc.upstream
    time.sleep(1.0)
    accepted_local_by_miner = sum(m.accepts for m in sc.miners)
    credited = sc.credited()
    upstream_ok = up.accepted_count()
    check(ref, "shares credited locally == shares the upstream accepted",
          credited == upstream_ok == accepted_local_by_miner,
          "daemon log credited=%d, miner accept replies=%d, upstream accepted=%d, upstream submits=%d"
          % (credited, accepted_local_by_miner, upstream_ok, len(up.submits)))
    wrong = upstream_param_shape(up)
    check(ref, "upstream never received a share stripped of its version bits", not wrong,
          "mis-shaped upstream submits: %r" % (wrong,) if wrong else
          "%d upstream submits, all correctly shaped" % len(up.submits))


def first_line_is_configure(ref, up, local_hex="1fffe000"):
    first = up.first_line(0)
    ok = (isinstance(first, dict) and first.get("method") == "mining.configure" and
          first.get("params", [None])[0] == ["version-rolling"] and
          isinstance(first["params"][1], dict) and
          first["params"][1].get("version-rolling.mask") == local_hex and
          first.get("id") not in (0, 42))
    check(ref, "first upstream line is mining.configure with the local mask and its own id",
          ok, "first line: %s" % (json.dumps(first)[:200] if first is not None else "none"))
    ms = [m for i, m in up.methods(0)]
    order_ok = ("mining.subscribe" in ms and "mining.authorize" in ms and
                ms.index("mining.configure") < ms.index("mining.subscribe") < ms.index("mining.authorize")
                if "mining.configure" in ms else False)
    check(ref, "configure precedes subscribe and authorize on the same connection",
          order_ok, "upstream methods in order: %s" % ms)


# ---------------------------------------------------------------------------
# Scenarios
# ---------------------------------------------------------------------------

def run_grant_full(daemon):
    sc = Scenario(daemon, ["grant:1fffe000"], tag="full")
    up = sc.upstream
    try:
        if not check("setup", "daemon starts and authorises upstream", sc.ready() and sc.alive()):
            return
        first_line_is_configure("negotiate", up)

        # Configure before subscribe, then plain and rolled shares.
        a, cfg = sc.miner("before")
        if not check("setup", "miner A connects", a is not None):
            return
        check("setup", "fixture preconditions (extranonce1 / extranonce2 size)",
              a.enonce1 == EXTRANONCE1 and a.nonce2size == NONCE2_SIZE,
              "enonce1=%s nonce2size=%s" % (a.enonce1, a.nonce2size))
        flag, mask = cfg_mask(cfg)
        check("miner-mask", "configure before subscribe: reply mask equals the grant 1fffe000",
              flag is True and mask == "1fffe000", "reply=%s" % json.dumps(cfg))
        ok, err = a.submit("U1")
        check("forward", "plain share accepted", ok, err)
        ok, err = a.submit("R1")
        check("forward", "rolled share inside the grant accepted", ok, err)
        n = len(up.submits)
        ok, err = a.submit("R1", bits=OUT_OF_LOCAL)
        check("miner-mask", "bits outside every mask rejected as an invalid version mask",
              (not ok) and "version mask" in err.lower(), "error=%r" % err)
        time.sleep(0.5)
        check("miner-mask", "the rejected share was not forwarded upstream", len(up.submits) == n,
              "upstream submits %d -> %d" % (n, len(up.submits)))
        a.close()
        time.sleep(1.0)

        # Configure after subscribe.
        b, cfg = sc.miner("after")
        if check("setup", "miner B connects", b is not None):
            flag, mask = cfg_mask(cfg)
            check("miner-mask", "configure after subscribe: reply mask equals the bound grant 1fffe000",
                  flag is True and mask == "1fffe000", "reply=%s" % json.dumps(cfg))
            ok, err = b.submit("R2")
            check("forward", "rolled share accepted after configure-after-subscribe", ok, err)
            b.close()
            time.sleep(1.0)

        # A miner that never configures.
        c, _ = sc.miner(None)
        if check("setup", "miner C (never configures) connects", c is not None):
            ok, err = c.submit("U2")
            check("forward", "never-configured miner: plain share accepted", ok, err)
            ok, err = c.submit("R3")
            check("forward", "never-configured miner: rolled share inside the grant accepted", ok, err)
        end_to_end("end-to-end", sc)
    finally:
        sc.stop()


def run_grant_narrow(daemon, flags, link_name, label, tag):
    sc = Scenario(daemon, ["grant:00ffe000"], flags=flags, link_name=link_name, tag=tag)
    up = sc.upstream
    try:
        if not check("setup", "%s: daemon starts and authorises upstream" % label,
                     sc.ready() and sc.alive()):
            return
        first_line_is_configure("negotiate", up) if label == "-p narrower grant" else None
        a, cfg = sc.miner("before")
        if not check("setup", "%s: miner A connects" % label, a is not None):
            return
        flag, mask = cfg_mask(cfg)
        check("miner-mask", "%s: configure reply mask is the grant 00ffe000, not the local mask" % label,
              flag is True and mask == "00ffe000", "reply=%s" % json.dumps(cfg))
        ok, err = a.submit("R1")
        check("forward", "%s: rolled share inside the grant accepted" % label, ok, err)
        n = len(up.submits)
        ok, err = a.submit("R1", bits=OUT_OF_GRANT)
        check("miner-mask", "%s: bits inside the local mask but outside the grant rejected as an invalid version mask" % label,
              (not ok) and "version mask" in err.lower(), "error=%r" % err)
        time.sleep(0.5)
        check("miner-mask", "%s: the out-of-grant share was not forwarded upstream" % label,
              len(up.submits) == n, "upstream submits %d -> %d" % (n, len(up.submits)))
        a.close()
        time.sleep(1.0)

        b, _ = sc.miner(None)
        if check("setup", "%s: miner B (never configures) connects" % label, b is not None):
            ok, err = b.submit("R1", bits=OUT_OF_GRANT)
            check("miner-mask", "%s: never-configured miner's out-of-grant bits rejected" % label,
                  (not ok) and "version mask" in err.lower(), "error=%r" % err)
            ok, err = b.submit("R2")
            check("forward", "%s: never-configured miner's in-grant rolled share accepted" % label, ok, err)
        end_to_end("end-to-end", sc)
    finally:
        sc.stop()


def run_zero_grant(daemon, mode, label, extra_conn=False, wait_bound=None):
    sc = Scenario(daemon, [mode], tag="z-" + label.split()[0])
    up = sc.upstream
    try:
        t0 = time.monotonic()
        started = sc.ready(timeout=60)
        if not check("negotiate", "%s: proxy still subscribes and authorises" % label, started and sc.alive()):
            return
        first_line_is_configure("negotiate", up)
        if wait_bound:
            cfg_t = next((t for i, t, m in up.lines if isinstance(m, dict) and m.get("method") == "mining.configure"), None)
            sub_t = next((t for i, t, m in up.lines if isinstance(m, dict) and m.get("method") == "mining.subscribe"), None)
            check("negotiate", "%s: wait for the reply is bounded (<= %.1f s)" % (label, wait_bound),
                  cfg_t is not None and sub_t is not None and sub_t - cfg_t <= wait_bound,
                  "configure to subscribe: %.1f s" % ((sub_t - cfg_t) if cfg_t and sub_t else -1))
        a, cfg = sc.miner("before")
        if not check("setup", "%s: miner connects and gets work" % label, a is not None):
            return
        flag, mask = cfg_mask(cfg)
        mask_zero = mask in (None, "00000000", "0")
        check("miner-mask", "%s: configure reply is \"version-rolling\": false" % label,
              flag is False and mask_zero, "reply=%s" % json.dumps(cfg))
        n = len(up.submits)
        ok, err = a.submit("R1")
        check("miner-mask", "%s: rolled share rejected as an invalid version mask (grant 0)" % label,
              (not ok) and "version mask" in err.lower(), "error=%r" % err)
        time.sleep(0.5)
        check("miner-mask", "%s: rejected rolled share not forwarded" % label, len(up.submits) == n,
              "upstream submits %d -> %d" % (n, len(up.submits)))
        ok, err = a.submit("U1")
        check("forward", "%s: plain share accepted and forwarded" % label, ok, err)
        a.close()
        time.sleep(1.0)
        if extra_conn:
            b, _ = sc.miner(None)
            if check("setup", "%s: miner that never configures connects" % label, b is not None):
                ok, err = b.submit("R2")
                check("miner-mask", "%s: never-configured miner with bits rejected (grant 0)" % label,
                      (not ok) and "version mask" in err.lower(), "error=%r" % err)
        end_to_end("end-to-end", sc)
    finally:
        sc.stop()


def run_late_reply(daemon):
    label = "late configure reply"
    sc = Scenario(daemon, ["late:1fffe000"], tag="late")
    up = sc.upstream
    try:
        started = sc.ready(timeout=60)
        if not check("negotiate", "%s: authorisation still succeeds" % label, started and sc.alive()):
            return
        first_line_is_configure("negotiate", up)
        a, cfg = sc.miner("before")
        if not check("setup", "%s: miner connects and gets work" % label, a is not None):
            return
        flag, mask = cfg_mask(cfg)
        check("negotiate", "%s: a late grant is ignored (grant stays 0)" % label,
              flag is False, "reply=%s" % json.dumps(cfg))
        ok, err = a.submit("U1")
        check("forward", "%s: plain share accepted and forwarded" % label, ok, err)
        end_to_end("end-to-end", sc)
    finally:
        sc.stop()


def run_coalesced(daemon, mode, label, tag):
    """Authorize reply, set_difficulty and notify arrive in one TCP write, as
    many pools send them; the miner must still get work."""
    sc = Scenario(daemon, [mode], tag=tag, coalesce=True)
    try:
        started = sc.ready(timeout=60)
        if not check("setup", "%s: daemon authorises upstream" % label, started and sc.alive()):
            return
        a, _ = sc.miner("before")
        check("setup", "%s: miner gets work when the job arrives in the same write as the authorize reply" % label,
              a is not None)
    finally:
        sc.stop()


def run_push(daemon):
    sc = Scenario(daemon, ["grant:1fffe000"], tag="push")
    up = sc.upstream
    try:
        if not check("setup", "push: daemon starts and authorises upstream", sc.ready() and sc.alive()):
            return
        a, cfg = sc.miner("before")
        if not check("setup", "push: configured miner connects", a is not None):
            return
        ok, err = a.submit("R1")
        check("forward", "push: rolled share accepted before the push", ok, err)
        up.push_mask("00ffe000")
        m = a.wait_msg("mining.set_version_mask", 6)
        check("mid-session", "upstream mining.set_version_mask reaches the configured miner with the new value",
              bool(m) and m.get("params") == ["00ffe000"], "got=%s" % json.dumps(m))
        ok, err = a.submit("R2", bits=OUT_OF_GRANT)
        check("mid-session", "after the push, out-of-grant bits are rejected as an invalid version mask",
              (not ok) and "version mask" in err.lower(), "error=%r" % err)
        ok, err = a.submit("R2")
        check("mid-session", "after the push, in-grant rolled share is still accepted", ok, err)
        up.push_mask("00000000")
        time.sleep(1.5)
        got = [x.get("params") for x in a.all("mining.set_version_mask")]
        check("mid-session", "a push to 00000000 is relayed too", ["00000000"] in got, "relayed=%s" % got)
        ok, err = a.submit("R3")
        check("mid-session", "after a push to 00000000, rolled shares are rejected",
              (not ok) and "version mask" in err.lower(), "error=%r" % err)
        a.close()
        time.sleep(1.0)

        # A miner that never configured gets no set_version_mask.
        b, _ = sc.miner(None)
        if check("setup", "push: never-configured miner connects", b is not None):
            up.push_mask("00ffe000")
            time.sleep(2.5)
            check("mid-session", "a miner that never configured receives no mining.set_version_mask",
                  not b.all("mining.set_version_mask"),
                  "received=%s" % b.all("mining.set_version_mask"))
            ok, err = b.submit("R4", bits=OUT_OF_GRANT)
            check("mid-session", "the never-configured miner's out-of-grant bits are rejected too",
                  (not ok) and "version mask" in err.lower(), "error=%r" % err)
        end_to_end("end-to-end", sc)
    finally:
        sc.stop()


def run_reconnect_narrow(daemon):
    """Upstream drops the connection and grants less on the reconnect."""
    sc = Scenario(daemon, ["grant:1fffe000", "grant:00ffe000"], tag="recon")
    up = sc.upstream
    try:
        if not check("setup", "reconnect: daemon starts and authorises upstream", sc.ready() and sc.alive()):
            return
        a, cfg = sc.miner("before")
        if not check("setup", "reconnect: configured miner connects", a is not None):
            return
        flag, mask = cfg_mask(cfg)
        check("miner-mask", "reconnect: initial configure reply is the first grant 1fffe000",
              mask == "1fffe000", "reply=%s" % json.dumps(cfg))
        up.drop(0)
        again = up.wait(lambda: up.nconn >= 2 and any(m == "mining.authorize" for i, m in up.methods(1)), 45)
        check("mid-session", "reconnect: the proxy reconnects and negotiates again", again,
              "connections=%d" % up.nconn)
        m = a.wait_msg("mining.set_version_mask", 10)
        check("mid-session", "reconnect: the narrower grant reaches the connected miner with no restart",
              bool(m) and m.get("params") == ["00ffe000"], "got=%s; miner alive=%s" % (json.dumps(m), a.alive))
        ok, err = a.submit("R1", bits=OUT_OF_GRANT)
        check("mid-session", "reconnect: out-of-grant bits rejected after the reconnect",
              (not ok) and "version mask" in err.lower(), "error=%r" % err)
    finally:
        sc.stop()


# Scenarios that probe upstream behaviour outside this change; run by name.
OPT_IN = {"coalesce", "coalesce-late"}

SCENARIOS = [
    ("grant-full", lambda d: run_grant_full(d)),
    ("grant-narrow", lambda d: run_grant_narrow(d, ("-p",), None, "-p narrower grant", "narrow")),
    ("userproxy", lambda d: run_grant_narrow(d, ("-u",), None, "-u narrower grant", "user")),
    ("csproxy", lambda d: run_grant_narrow(d, (), "csproxy", "csproxy-named binary narrower grant", "cspx")),
    ("refuse", lambda d: run_zero_grant(d, "refuse", "refused (false)", extra_conn=True)),
    ("error", lambda d: run_zero_grant(d, "error", "error reply")),
    ("null", lambda d: run_zero_grant(d, "null", "null result")),
    ("nomask", lambda d: run_zero_grant(d, "nomask", "true without a mask")),
    ("badhex", lambda d: run_zero_grant(d, "badhex", "unparseable mask")),
    ("silent", lambda d: run_zero_grant(d, "silent", "no reply", wait_bound=6.5)),
    ("late", run_late_reply),
    ("coalesce", lambda d: run_coalesced(d, "grant:1fffe000", "coalesced upstream writes", "coal")),
    ("coalesce-late", lambda d: run_coalesced(d, "late:1fffe000", "coalesced writes with a late configure reply", "coall")),
    ("push", run_push),
    ("reconnect", run_reconnect_narrow),
]


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    ap.add_argument("--daemon", help="path to the built daemon binary")
    ap.add_argument("--only", nargs="*", help="run only these scenarios")
    ap.add_argument("--list", action="store_true", help="list scenario names")
    ap.add_argument("--print-search", action="store_true", help="print fixture regeneration commands")
    args = ap.parse_args()
    if args.list:
        print("\n".join(n for n, _ in SCENARIOS))
        return 0
    if args.print_search:
        print_search_commands()
        return 0
    if not args.daemon or not os.access(args.daemon, os.X_OK):
        print("--daemon must name an executable daemon binary", file=sys.stderr)
        return 2
    bad = load_fixtures()
    if not check("setup", "all share fixtures meet difficulty 1 for the fixed job", not bad,
                 ("bad fixtures: %s; see --print-search" % bad) if bad else ""):
        return 2
    try:
        for name, fn in SCENARIOS:
            if args.only and name not in args.only:
                continue
            if not args.only and name in OPT_IN:
                continue
            print("--- scenario: %s" % name, flush=True)
            try:
                fn(os.path.abspath(args.daemon))
            except Exception as exc:
                check("setup", "scenario %s ran to completion" % name, False, "%s: %s" % (type(exc).__name__, exc))
            kill_all()
    finally:
        kill_all()
    passed = sum(RESULTS)
    print("%d/%d assertions passed" % (passed, len(RESULTS)))
    return 0 if passed == len(RESULTS) else 1


if __name__ == "__main__":
    sys.exit(main())
