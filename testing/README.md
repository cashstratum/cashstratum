# Testing Tools

This folder contains tools for testing CashStratum functionality.

## minerd

A CPU miner for testing pool connectivity and mining operations.

### Usage
```bash
./minerd -a sha256d -o stratum+tcp://localhost:3333 -u username.worker -p x --coinbase-addr=<BCH_ADDRESS>
```

### Options
- `-a sha256d` - Use SHA256d algorithm (for Bitcoin Cash)
- `-o` - Pool URL (stratum+tcp://host:port)
- `-u` - Username.workername
- `-p` - Password (usually 'x' for most pools)
- `--coinbase-addr` - BCH address for solo mining

### Example for Testing
```bash
# For regtest
./minerd -a sha256d -o stratum+tcp://localhost:3333 -u alice.test -p x --coinbase-addr=bchreg:qqugw9vuyndj3wd8ewuxll8zs29j96mh3v93fxhygd

# For mainnet
./minerd -a sha256d -o stratum+tcp://localhost:3333 -u alice.rig1 -p x
```

### Notes
- This is a pre-compiled binary (64-bit Linux)
- Only depends on standard system libraries
- No need to recompile unless changing architectures
- Mainly used for testing, not efficient for actual mining

## regtest-e2e.sh

End-to-end regtest verification of CashStratum's solo (`-B`) per-address payout
feature. It spins up a throwaway BCHN `bitcoind -regtest` node, builds and
drives `src/ckpool -B` against it with `testing/minerd`, and asserts every
auth/payout scenario against the plan's acceptance matrix.

### Running it
- **Linux only.** `src/ckpool` links `<sys/epoll.h>` and does not build on
  macOS/BSD, and `testing/minerd` is a pre-compiled 64-bit Linux ELF binary.
  Run it on the Ubuntu pool server, never on a Mac dev box.
- Build CashStratum first: `./autogen.sh && ./configure && make` in the repo root
  (the script's prerequisite check fails fast with a clear message if
  `src/ckpool` or `src/ckpmsg` aren't built yet).
- Also requires `bitcoind`/`bitcoin-cli` (BCHN) and `jq` in `PATH`.
- `TMPDIR` controls where the throwaway regtest workdir is created
  (`mktemp -d "${TMPDIR:-/tmp}/cashstratum-e2e.XXXXXX"`); set it if `/tmp` is
  constrained. On failure the workdir is preserved for inspection instead of
  being cleaned up; the last 40 lines of cashstratum's log are printed too.
- `E2E_MINE_TIMEOUT` overrides the per-block mining ceiling (auto-scaled from
  core count otherwise) if a box needs more time to solve regtest blocks.

### Exit codes
- `0` — every assertion passed.
- `1` — at least one assertion FAILed.
- `2` — missing prerequisites; nothing was started.

### Scenario 25 — a daemonised (`-D`) start keeps its log file
Starts a separate `ckpool -B -D` instance on port 3352 whose btcd points at
`127.0.0.1:1`, where nothing listens. It asserts that the start returns 0,
that `<sockdir>main.pid` names a running process, and that the log file gains
a btcd connection failure line. Only the process that keeps running after the
fork logs those lines. The daemon is then stopped by the pid in that file.
It needs no node, so `./testing/regtest-e2e.sh --daemonise-only` runs it on
its own with only `jq` and a built `src/ckpool`.

### Scenario 8's sensitivity guard
Scenario 8 (`scenario_8_per_user_round_independence`) proves the pool-wide
per-solve reset with a **behavioural clause** (the finder's post-solve
residual stays at or under a ceiling derived from its own winning share) and
a separate **sensitivity guard** (at least two solves were logged this run,
and the run's total solve diff strictly exceeds the post-solve residual —
proof the reset actually discarded accumulated diff rather than there being
nothing to discard). The guard is reported with its own `[e2e] scenario8:
sensitivity guard met/not met — …` log line and never counts as a failed
assertion: it used to be baked into the same `check` as the behavioural
clause via a fixed `total > ceiling * 3` multiplier, which depended on the
CPU miner's hashrate and went red on fast, many-core hardware for reasons
unrelated to the pool. Splitting it out keeps the guard purely count- and
ratio-based instead of hashrate-based.

### Scenarios 11-14 — difficulty-policy regression (share-inflation fix)
`SECURITY-share-inflation.md` (`e3bb64f5`) closed a share-inflation hole in
`src/stratifier.c`: the accept predicate, the password difficulty parser and
the `mindiff_overrides` worker-segment match. Scenarios 1-10 above never
exercised any of it — they only prove ACCEPTED shares are credited, on a pool
with `maxdiff: 0` (unlimited) and no overrides. Scenarios 11-14 close that gap
against a **second, separate `ckpool -B` instance**
(`write_diffpolicy_conf` / `start_diffpolicy_pool`) with its own port,
sockdir and logdir, configured `mindiff: 2, startdiff: 8, maxdiff: 4096`, and
`mindiff_overrides: { mrr: 1000000, s9: 1, nicehash: 500000,
miningrigrentals: 1000000 }` — deliberately isolated so none of it perturbs
scenarios 1-10's shared conf or scenario 8's hashrate-sensitive guard.

- **Scenario 11 (accept predicate)** — authorises a fresh address, submits
  one syntactically valid but unmined share (a random nonce is already below
  any assigned difficulty >= 1, so no hashing is needed to prove a reject),
  and asserts the wire reply is not a success and carries "Above target", the
  user's cumulative `shares` stayed at 0, the pool log shows
  `Rejected client ... high diff` and no `Accepted client`, and the sharelog
  record has `result:false`, `errn:5`, `sdiff < diff`. The wire error's
  numeric code is logged, not asserted: `share_err_codes[]` in
  `src/libckpool.h` is never indexed by its literal array name in
  `src/stratifier.c`, only through the `SHARE_ERR_CODE()` macro (called
  from `sshare_process_sv1()`), so the assertion is deferred until an
  actual pool run confirms the value (23 for `SE_HIGH_DIFF`) on the wire.
- **Scenario 12 (password diff parser)** — a table of `mining.authorize`
  passwords (`d=`, `diff=`, separator anchoring, `worker_id=`/`pwd=` false
  positives, `d=0`/negative, mindiff/maxdiff clamps, and two NiceHash rental
  rows) asserting the first `mining.set_difficulty` observed after authorise.
- **Scenario 13 (`mindiff_overrides` worker-segment match)** — worker-suffix
  overrides (`mrr`, `s9`), a non-configured suffix, no separator at all, an
  address whose TEXT happens to contain a configured key (must NOT match —
  only the worker segment is checked), and the NiceHash rental floor
  overriding/skipping the loop entirely.
- **Scenario 14 (`mining.suggest_difficulty`)** — with an ordinary password
  (`x`), `suggest_diff()` in `src/stratifier.c` clamps a suggestion to
  `[mindiff, maxdiff]`: a huge suggestion lands on `maxdiff`, a share below it
  is still rejected by the accept predicate, and `suggest_difficulty(0)`
  clamps up to the pool's `mindiff` on a fresh connection.
- **Scenario 17 (a `d=` password pins the difficulty)** — `d=64` followed by
  `mining.suggest_difficulty(4096)` and one unmined submit. Asserts the
  connection starts at 64, no `mining.set_difficulty` follows the suggestion,
  the submit gets a well-formed JSON-RPC reply, the sharelog record has
  `diff: 64`, and the pool log carries exactly one
  `ignored suggest_difficulty` NOTICE for that client.
- **Scenario 18 (password difficulty notices)** — maps each probe to its
  client id through the unique worker name in the `Authorised client` log
  line, then asserts: `d=10M` yields exactly one fixed-text
  `ignored password difficulty token` NOTICE, never echoes the password, and
  leaves the client on `startdiff`; `d=64` yields one `(pinned)` notice;
  `d=1` is applied as `mindiff` and logged as `(pinned, requested 1)`; the
  plain password `x` logs no password-difficulty line.
- **Scenario 19 (a second authorize keeps the pin)** — the pool accepts one
  `mining.authorize` per connection. After `d=64`, a second authorize with
  `x` sent after the first reply (`--reauth-password`) gets no success reply
  and no `mining.set_difficulty`, the connection stays up, and its difficulty
  is still 64.

The pin's vardiff behaviour (a pinned client is never retargeted) cannot be
observed on regtest, where the network difficulty clamps vardiff to 1; it is
covered by the `test/password_diff.c` unit test instead.

Scenarios 11-14 and 17-19 drive `testing/stratum_diffprobe.py`, a dependency-free stdlib-only
stratum V1 client (not `minerd`, which only ever submits shares that meet the
difficulty it was told):

```bash
python3 testing/stratum_diffprobe.py --port 3336 --user bchreg:qz... \
    --password 'd=64' --useragent NiceHashMiner/1.0 --suggest 100000 --submit
```

It subscribes, authorises, waits for the first `mining.notify` and every
`mining.set_difficulty`, optionally sends a second `mining.authorize` on the same connection after the first reply, optionally sends `mining.suggest_difficulty` and
records the next difficulty push, optionally submits one share for the
recorded job with a random nonce, and prints a single JSON object on stdout
(`set_difficulty`, `diff_after_auth`, `set_difficulty_after_suggest`, `diff_after_reauth`, `reauth_result`, `connected`, `submit_reply`, `suggest_reply_difficulty`,
`authorize_result`, plus `enonce1`/`nonce2_size`/`job_id`/`ntime`). Every
socket read is bounded (`--timeout`, default 10s) and it never retries a
submit — after 120s/180s of continuous invalid shares `src/stratifier.c`
reconnects or drops the client, so a probe that looped on rejects would
just get disconnected.

Like scenarios 1-10, this only ever runs on Linux (`src/ckpool` needs
`epoll(7)`); on macOS the available proof is static:
`bash -n testing/regtest-e2e.sh`, `python3 -m py_compile
testing/stratum_diffprobe.py`, `python3 testing/stratum_diffprobe.py --help`,
and `shellcheck -S warning testing/regtest-e2e.sh`.

To run just these four scenarios in isolation, comment out the
`scenario_1_...` through `scenario_10_...` calls in `main()` (and, if
`bitcoind`/`ckpool` startup time matters, `write_ckpool_conf`/`start_ckpool`
too — those start the FIRST pool instance, which scenarios 11-14 never talk
to). `start_bitcoind` and `mature_chain_and_addresses` must stay: they bring
up the shared regtest node and wallet that `bch_wallet getnewaddress` (used
throughout scenarios 11-14) depends on, and `write_diffpolicy_conf` /
`start_diffpolicy_pool` must run before them.

### Scenario 15 — reject counters and disconnect reasons

Runs `testing/reject_stats_regression.py` against the same difficulty-policy
pool as scenarios 11-14. It speaks raw stratum V1 (no hashing; a random nonce
is always below the assigned difficulty) and then reads what the pool
publishes: `<logdir>/users/<address>` and the main log's `Dropped client` lines.

- **Reject counters.** Five low-diff submits raise `rejectedcount`,
  `rejects.lowdiff` and `rejected` (by 5 x the assigned difficulty) on both the
  worker entry and the user object, with `lastrejectreason == "Above target"`.
  Replaying a low-diff share counts as a second `lowdiff` (the duplicate check
  only runs for shares that meet the target). One each of bad ntime, unknown
  job id, short params and wrong workername then raise their own bucket by
  exactly 1. The reject worker and user show all eight reject keys and all
  seven buckets, with the never-hit `stale` bucket at 0.
- **Disconnect reasons.** A client that authorises, submits one low-diff
  share (so the pool stores the user) and closes cleanly is logged as
  `Dropped client ... reason=peer_eof ... age=<s>` and the worker shows
  `disconnects` +1 with `lastdisconnectreason == "peer_eof"`; invalid JSON is
  logged as `reason=bad_json`; three such cycles raise `connects` and
  `disconnects` by 3, with a last reason of `peer_eof` or `peer_reset`.

The users file is rewritten on the stats cycle, so each file check polls for
up to 90 s (`--poll-timeout`); the scenario adds a few minutes at most. The
probe prints one `PASS:`/`FAIL:` line per check, and the harness turns each
line into an assertion. Run it by hand against a running pool with:

```bash
python3 testing/reject_stats_regression.py --port 3336 \
    --logdir <logdir> --log <logdir>/e2e-diff.log \
    --reject-addr <addr1> --conn-addr <addr2>
```

Like the other scenarios it needs Linux (`epoll`) and BCHN; on macOS only the
static checks apply: `python3 -m py_compile testing/reject_stats_regression.py`
and `bash -n testing/regtest-e2e.sh`.

### Scenario 24 — the node's maxtime, or a 600 s fallback, caps share ntime

A node can state the latest block time it accepts as `maxtime` in
`getblocktemplate`; a block stamped later is rejected as time-too-new. With no
`maxtime`, the pool caps the roll at a fixed 600 s past the template time.

BCHN 29.2.0 sends no `maxtime`, so `testing/maxtime_regression.py probe --roll
600` first checks the fallback on the difficulty-policy pool, speaking raw
stratum V1 (no hashing): twelve submits at the job's ntime + 601 are all
rejected as `Ntime out of range`, and a submit at + 600 gets a reply that is not
an ntime reject.

The scenario then runs its own pool (port 3341) against
`testing/maxtime_regression.py proxy` (port 18545), a JSON-RPC forwarder that
adds a fixed `maxtime` 900 s ahead to every template and passes everything else
through. That is further out than the fallback, so the probe shows the node's
limit is honoured rather than clipped to 600 s:

- twelve submits at `maxtime + 1` are all rejected as `Ntime out of range`;
- a submit at `maxtime` gets a reply that is not an ntime reject (`Above
  target`); no reply fails the check.

The harness also checks that the pool's templates came through the proxy, that
the pool log never shows a block solve refused for its ntime, that the node's
height is unchanged across the burst (no miner runs here), and logs the
node's own template time fields. A found block is submitted anywhere inside
7000 s or `maxtime`, whichever reaches further. That path is not reached
here, because the pool floors regtest's network difficulty at 1, so an
unhashed share never qualifies as a block. The scenario runs last.
Static checks on macOS: `python3 -m py_compile testing/maxtime_regression.py`
and `bash -n testing/regtest-e2e.sh`.

## Installer and retention regression fixtures

Run `PYTHONDONTWRITEBYTECODE=1 python3 -m unittest discover -s testing -p '*regression*.py' -v`.
These tests use disposable directories and fixture RPC servers; they never operate on
an installed pool. They exercise rejected upgrades, configuration preservation,
launcher arguments, historical solve indexes, compressed logs and deletion refusal.

## Clean Ubuntu and Fedora builds and installations

Run from the checkout being reviewed:

```bash
CLEANHOST_BCHN_DIR=/opt/bchn CLEANHOST_LOG_DIR=/tmp/cashstratum-install-evidence \
  bash testing/cleanhost-installer-test.sh ubuntu:24.04 fedora:latest
```

Docker and Python 3 are required. The harness snapshots tracked files including
uncommitted edits and new nonignored files, records their SHA-256 hashes, and mounts
that snapshot read-only. It fetches the pinned secp256k1 revision, then builds and
checks both `--disable-sv2` and `--enable-sv2`, including staged installation and
uninstallation. The `--enable-sv2` leg also enables `--enable-sv2-interop` and runs the
Stratum V2 interop test (see below), with a pinned Rust toolchain installed inside the
container. `make distcheck --disable-sv2` also builds and tests the generated
source archive outside Git. Any Docker, build, test or installer failure returns nonzero.

`CLEANHOST_BCHN_DIR` must contain `bin/bitcoind` and `bin/bitcoin-cli`. With this mount,
the harness starts an isolated regtest node, installs the solo pool, reruns the
installer to check config preservation, starts the installed daemon using its unit
arguments, checks the external message helper, installs and exercises a BCH Stratum proxy
against that pool, and verifies a real unprivileged interactive install and rerun.
It then runs the payout suite against the
installer-produced binaries. Without the mount, these live checks are explicitly
reported as **NOT RUN**; a build-only result is insufficient for installer approval.
Each container has its own network and node data. Console output, the source manifest,
build logs and runtime logs remain in `CLEANHOST_LOG_DIR`, including on failure.

The cleanhost harness does not activate host systemd units. Inside the disposable
container, proxy service-management calls are recorded by a stub; the actual proxy
binary is launched with the generated unit arguments and must serve a Stratum
subscription. A real-systemd smoke test
remains a separate release check; inspect the generated unit and verify helper socket
access under its actual service account before deploying.

## Stratum V2 interop proof

This check shows that the Noise handshake certificate served by the CashStratum
responder (`src/sv2_conn.c`, `src/sv2_noise.c`) is accepted by an independent
initiator. The initiator is built on the reference Stratum V2 implementation's
`noise_sv2` crate (version 2.0.0), with `key-utils` 1.2.0 for parsing the Base58Check
authority key. The same initiator must reject a certificate that carries version 1.
That rejection is the negative control: without it, a pass would not show that the
certificate was actually checked.

Components:

- `testing/sv2-interop/` — Rust crate that builds the binary `sv2-noise-probe`.
  It exits 0 and prints `OK` when the handshake is accepted. It exits 1 when the
  certificate is rejected, printing the decoded `InvalidCertificate` (version,
  `valid_from`, `not_valid_after`). It exits 2 for any other error.
- `test/sv2_interop_responder` — stand-alone responder on loopback. It prints one
  line, `stratum2+tcp://127.0.0.1:<port>/<authority>`, on stdout once it is listening.
  With `-V <version>`, it serves a correctly signed certificate carrying that version.
- `testing/sv2-interop/sv2_interop.sh` — the automake test. It builds the crate with
  `cargo build --release --locked` and runs both legs: a version 0 certificate must
  be accepted, and a version 1 certificate must be rejected.

To run it:

```bash
./configure --enable-sv2 --enable-sv2-interop && make -j && make -C test check
```

The result appears as `sv2_interop` in the test summary. Details are in
`test/sv2_interop.log`. The flag is off by default, and `configure` refuses it
without SV2 support.

The test needs `cargo` and access to crates.io at test time. When `cargo` is not
executable, or the crate does not build, the test reports SKIP (exit 77) and prints
the reason first. The other SV2 tests still run. A SKIP is not a pass. `make distcheck`
never runs this test.

Clock caveat: the initiator checks the certificate's validity window with a 10 second
leeway, and the responder's window starts when the certificate is generated. A probe
host whose clock lags the responder host by more than that fails with the same
`InvalidCertificate` error as a wrong version. The printed `valid_from` value tells the
two cases apart. Running both on the same host, as the test does, cannot hit this.

Where it runs automatically:

- The hosted `sv2-interop` job in `.github/workflows/pr-gate.yml` runs on every
  non-draft pull request to the development repository. It uses an Ubuntu 24.04
  runner with cargo preinstalled.
- The clean-host Docker harness's `--enable-sv2` leg (see above) also enables and
  runs the interop test.

## Proxy version-rolling end-to-end check

`proxy_vrolling_e2e.py` runs a built daemon in proxy mode (`-p`, `-u`, and a binary
named `csproxy`) between a fake SV1 upstream and a raw-socket miner, and checks what
each side sees when a miner rolls version bits:

- `mining.configure` is the first line on every fresh upstream connection, and the
  upstream's answer (granted, narrower, refused, error, null, `true` without a mask,
  unparseable, silent, or arriving after authorisation) sets the grant.
- The configure reply a miner gets carries that grant; a zero grant answers
  `"version-rolling": false`.
- Submits with bits outside the grant are rejected locally with "Invalid version mask"
  and never reach the upstream. In-grant rolled shares reach it with six params, plain
  shares with five, and the upstream (which re-hashes every share itself) never sees a
  share stripped of its bits.
- An upstream `mining.set_version_mask` is relayed to configured miners only, and a
  reconnect that narrows the grant reaches connected miners without a restart.
- Shares credited locally equal shares the upstream accepted. Local credit is read
  from the daemon log's `Accepted client` lines and cross-checked against the miner's
  own accepted replies. This holds outside a grant change: a share in flight when the
  upstream narrows the grant is credited locally and then dropped, and the drop is logged.

Real share work is needed (the daemon refuses anything under difficulty 1, about 2^32
hashes per share), so the job is fixed and the solutions are precomputed with
`vroll_search.c`; the harness re-verifies them with `hashlib` before starting. The
daemon is configured with `nonce2length` 4 against a 4 byte upstream extranonce2, which
leaves no per-client extranonce bytes and keeps the solutions valid on every run.
Linux only, since the daemon needs epoll.

```bash
cc -O3 -pthread testing/vroll_search.c -o /tmp/vroll_search   # only to regenerate fixtures
python3 testing/proxy_vrolling_e2e.py --daemon src/ckpool [--only grant-full push ...]
python3 testing/proxy_vrolling_e2e.py --print-search          # fixture regeneration commands
```

The run prints one PASS or FAIL line per assertion and ends with `N/M assertions
passed`; the exit status is non-zero if any failed.
