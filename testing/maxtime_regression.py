#!/usr/bin/env python3
"""maxtime_regression.py -- the node's maxtime, or a 600 s fallback, caps share ntime,
observed against a live regtest pool.

A node states the latest block time it accepts as "maxtime" in
getblocktemplate. A block stamped later is rejected as time-too-new and its
reward is lost, so the pool must not credit a share past it. When the node
states no maxtime, the pool caps the roll at a fixed 600 s past the template
time instead. BCHN on regtest sends no maxtime yet, so this script supplies it:

  proxy   A JSON-RPC forwarder between the pool and bitcoind that adds a
          fixed "maxtime" to every getblocktemplate result and passes
          everything else through unchanged.

  probe   A raw stratum V1 client (no hashing). With --maxtime, on the pool
          behind the proxy:
            * ntime = maxtime + 1 is rejected as "Ntime out of range";
            * ntime = maxtime gets a reply that is not an ntime reject.
          With --roll N, on a pool whose node states no maxtime, the same two
          checks at the job's ntime + N and one past it.

The proxy's maxtime is fixed for the run and further out than the 600 s
fallback, so the share at maxtime shows the node's limit is honoured past the
fallback rather than clipped to it. A found block is submitted inside 7000 s
or maxtime, whichever reaches further; that path can't be reached
here, because the pool floors regtest's network difficulty at 1, so an
unhashed share never qualifies as a block.

Stdlib only. probe exits 0 when every check passed, 1 otherwise, printing one
PASS/FAIL line per check.
"""

import argparse
import json
import os
import re
import socket
import socketserver
import sys
import time
import urllib.error
import urllib.request

failures = 0


def check(desc, ok):
    global failures
    if not ok:
        failures += 1
    print("%s: %s" % ("PASS" if ok else "FAIL", desc), flush=True)


# ---------------------------------------------------------------------------
# proxy
# ---------------------------------------------------------------------------
class Forwarder(socketserver.StreamRequestHandler):
    """One HTTP request per connection, as the pool's RPC client sends."""

    def handle(self):
        head = b""
        while b"\r\n\r\n" not in head and b"\n\n" not in head:
            chunk = self.request.recv(4096)
            if not chunk:
                return
            head += chunk
        sep = b"\r\n\r\n" if b"\r\n\r\n" in head else b"\n\n"
        headers, body = head.split(sep, 1)
        text = headers.decode("latin-1")
        m = re.search(r"(?im)^content-length:\s*(\d+)", text)
        length = int(m.group(1)) if m else 0
        while len(body) < length:
            chunk = self.request.recv(65536)
            if not chunk:
                return
            body += chunk
        auth = re.search(r"(?im)^authorization:\s*(.+?)\s*$", text)

        req = urllib.request.Request(self.server.upstream, data=body[:length],
                                     headers={"Content-Type": "application/json"})
        if auth:
            req.add_header("Authorization", auth.group(1))
        try:
            with urllib.request.urlopen(req, timeout=60) as resp:
                status, payload = resp.status, resp.read()
        except urllib.error.HTTPError as e:
            status, payload = e.code, e.read()
        except OSError:
            return

        try:
            method = json.loads(body[:length]).get("method")
        except ValueError:
            method = None
        if status == 200 and method == "getblocktemplate":
            doc = json.loads(payload)
            if isinstance(doc.get("result"), dict):
                doc["result"]["maxtime"] = self.server.maxtime
                payload = json.dumps(doc).encode()
                print("getblocktemplate curtime %s maxtime %d"
                      % (doc["result"].get("curtime"), self.server.maxtime), flush=True)
        reason = "OK" if status == 200 else "Error"
        # The pool reads the body as one line, so keep it on one.
        payload = payload.replace(b"\n", b"") + b"\n"
        self.request.sendall(b"HTTP/1.1 %d %s\r\nContent-Type: application/json\r\n"
                             b"Content-Length: %d\r\nConnection: close\r\n\r\n"
                             % (status, reason.encode(), len(payload)) + payload)


class ThreadedServer(socketserver.ThreadingMixIn, socketserver.TCPServer):
    allow_reuse_address = True
    daemon_threads = True


def run_proxy(args):
    server = ThreadedServer(("127.0.0.1", args.listen_port), Forwarder)
    server.upstream = "http://127.0.0.1:%d/" % args.rpc_port
    server.maxtime = args.maxtime
    print("maxtime proxy on 127.0.0.1:%d -> 127.0.0.1:%d, maxtime %d"
          % (args.listen_port, args.rpc_port, args.maxtime), flush=True)
    server.serve_forever()


# ---------------------------------------------------------------------------
# probe
# ---------------------------------------------------------------------------
class Stratum(object):
    """Minimal newline-delimited JSON-RPC client."""

    def __init__(self, host, port, timeout):
        self.sock = socket.create_connection((host, port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.buf = b""
        self.next_id = 1
        self.replies = {}
        self.diff = None
        self.job = None
        self.nonce2_size = 8

    def close(self):
        try:
            self.sock.close()
        except OSError:
            pass

    def request(self, method, params):
        rid = self.next_id
        self.next_id += 1
        self.sock.sendall((json.dumps({"id": rid, "method": method, "params": params})
                           + "\n").encode())
        return rid

    def _line(self):
        while b"\n" not in self.buf:
            try:
                chunk = self.sock.recv(4096)
            except socket.timeout:
                return None
            if not chunk:
                return None
            self.buf += chunk
        line, self.buf = self.buf.split(b"\n", 1)
        return line.strip()

    def pump(self):
        line = self._line()
        if line is None:
            return False
        if not line:
            return True
        try:
            msg = json.loads(line.decode("utf-8", "replace"))
        except ValueError:
            return True
        method = msg.get("method")
        params = msg.get("params") or []
        if method == "mining.set_difficulty" and params:
            self.diff = params[0]
        elif method == "mining.notify" and len(params) >= 8:
            self.job = (params[0], params[7])
        elif msg.get("id") is not None:
            self.replies[msg["id"]] = msg
        return True

    def wait_reply(self, rid, timeout):
        deadline = time.time() + timeout
        while rid not in self.replies and time.time() < deadline:
            if not self.pump():
                break
        return self.replies.get(rid)

    def wait_job(self, timeout):
        deadline = time.time() + timeout
        while (self.job is None or self.diff is None) and time.time() < deadline:
            if not self.pump():
                break
        return self.job is not None


def reject_text(reply):
    err = (reply or {}).get("error")
    if isinstance(err, list) and len(err) > 1:
        return str(err[1])
    return str(err or "")


def run_probe(args):
    cli = Stratum(args.host, args.port, 10.0)
    sub = cli.wait_reply(cli.request("mining.subscribe", ["maxtime-probe"]), 10)
    if sub and isinstance(sub.get("result"), list) and len(sub["result"]) >= 3:
        cli.nonce2_size = int(sub["result"][2])
    auth = cli.wait_reply(cli.request("mining.authorize", [args.user, "x"]), 10)
    check("probe is authorised", bool(auth and auth.get("result") is True))
    check("probe received a job", cli.wait_job(30))
    if cli.job is None:
        return 1
    job_id, job_ntime_hex = cli.job
    job_ntime = int(job_ntime_hex, 16)
    if args.maxtime is not None:
        maxtime, what = args.maxtime, "maxtime"
        print("job %s ntime %d, maxtime %d (maxtime - job ntime = %d s)"
              % (job_id, job_ntime, maxtime, maxtime - job_ntime), flush=True)
        check("maxtime is further ahead of the job time than the 600 s fallback "
              "(job %d, maxtime %d)" % (job_ntime, maxtime),
              job_ntime + 600 < maxtime)
    else:
        maxtime, what = job_ntime + args.roll, "job ntime + %d" % args.roll
        print("job %s ntime %d, no node maxtime, limit %d"
              % (job_id, job_ntime, maxtime), flush=True)

    def submit(ntime):
        params = [args.user, job_id, os.urandom(cli.nonce2_size).hex(), "%08x" % ntime,
                  os.urandom(4).hex()]
        return cli.wait_reply(cli.request("mining.submit", params), 10)

    # One past maxtime: rejected for its ntime
    reasons = []
    for _ in range(args.over):
        reasons.append(reject_text(submit(maxtime + 1)))
    over = sum(1 for r in reasons if r == "Ntime out of range")
    check("ntime %s + 1 rejected as 'Ntime out of range' (%d/%d; replies %s)"
          % (what, over, args.over, sorted(set(reasons))), over == args.over)

    # At maxtime: answered, and either accepted or rejected for something other
    # than its ntime. No reply at all is a failure, not a pass.
    reply = submit(maxtime)
    reason = reject_text(reply)
    answered = reply is not None and (reply.get("result") is True or bool(reason))
    check("ntime at %s answered and not rejected for ntime (reply %s)"
          % (what, "none" if reply is None else "'%s'" % (reason or reply.get("result"))),
          answered and reason != "Ntime out of range")
    cli.close()
    return 0 if failures == 0 else 1


def main():
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sp = ap.add_subparsers(dest="mode", required=True)
    p = sp.add_parser("proxy")
    p.add_argument("--listen-port", type=int, required=True)
    p.add_argument("--rpc-port", type=int, required=True)
    p.add_argument("--maxtime", type=int, required=True)
    p = sp.add_parser("probe")
    p.add_argument("--host", default="127.0.0.1")
    p.add_argument("--port", type=int, required=True)
    p.add_argument("--user", required=True)
    g = p.add_mutually_exclusive_group(required=True)
    g.add_argument("--maxtime", type=int, help="the limit the proxy states")
    g.add_argument("--roll", type=int, help="the pool's fallback roll past the job ntime")
    p.add_argument("--over", type=int, default=12, help="submissions one past the limit")
    args = ap.parse_args()
    if args.mode == "proxy":
        run_proxy(args)
        return 0
    return run_probe(args)


if __name__ == "__main__":
    sys.exit(main())
