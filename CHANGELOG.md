# Changelog

Notable changes to this fork. Newest first.

Entries record **what changed and what evidence backs it** — a fix with no observation behind it
says so rather than implying one.

---

## 1.11.0 — 2026-12-18

- **Proxy mode now forwards version rolling to its upstream.** Proxy mode (`-p`, `-u`, or a binary
  named `csproxy`) negotiates BIP310 version rolling with each upstream: it sends `mining.configure`
  before subscribing and keeps the granted mask, limited to the local `version_mask`. A refusal, an
  error, `true` without a mask, or no answer within 5 s leaves that upstream without rolling. An
  upstream that never answers is not offered it again when that proxy reconnects, nor is one that
  loses the connection during the offer twice in a row, so the wait is not repeated on every
  reconnect.
  Miners get only the granted bits (the bound upstream's grant, or before subscribe the grant common
  to every live upstream); `version-rolling` is false when nothing is granted. A miner bound to an
  upstream with a different grant is told with `mining.set_version_mask`. Submits are checked against
  the bound upstream's current grant, configured or not; out-of-grant bits are rejected as an invalid
  version mask before any credit. In-grant shares go upstream with the miner's bits as the sixth
  `mining.submit` parameter. Before this, they went without them, so the upstream hashed different
  work than the share credited locally. An upstream `mining.set_version_mask`, or a reconnect with a
  different grant, is relayed to miners that negotiated rolling. A share whose bits fall outside the
  grant at forward time is dropped and logged, never sent without them. Shares credited locally
  equal shares the upstream accepted outside a grant change; a share in flight when the upstream
  narrows the grant is credited locally and then dropped, and the drop is logged. Pool, node (`-N`),
  passthrough (`-P`) and redirector (`-R`) modes are unchanged. Evidence: unit tests (`proxy_notify`,
  new `proxy_vmask`) and a new end-to-end harness, `testing/proxy_vrolling_e2e.py` (fake SV1
  upstream, daemon in proxy mode, raw-socket rolling miner). Before the fix one scenario credited 5
  shares locally while the upstream accepted 2; after it the counts match. Not observed on a
  production deployment.

- **cashtop moved to its own repository.** The terminal dashboard now lives at
  `github.com/cashstratum/cashtop` (2.0.0) and also supports upstream CKPool. It is no longer built
  from `api/`; `install-cashstratum.sh` downloads the pinned release (`CASHTOP_VERSION`, default
  2.0.0), checks it against the release's `checksums.txt`, and only warns if the download fails.
  The Charm dependencies left the API's vendor tree with it.
- **The API survives rename-based log rotation.** `/find-block`, `/grep`, `/tail` and `/stats` read
  the live log plus its rotated copies (`cashstratum.log.YYYYMMDD[.N][.gz]`), and the block
  notifier keeps reading the renamed file until the pool reopens its log, so no event written
  across a rotation is lost. The round index resumes from the rotated copy after a restart,
  including one that happens mid-rotation. Covered by unit tests over plain and gzipped rotated
  sets; not yet observed on a production rotation.

- **Credentials no longer appear in the `-l 7` configuration log.** At log level 7 the daemon logs
  every configuration entry it reads, and that included the node RPC password (`Json found entry
  pass: ...`), which operators then pasted into public issues. The values of `pass`, `auth` and
  any key naming a password, secret, token or private/`_key` value (such as `sv2_static_key`) are
  now logged as `<redacted>`; every other entry logs as before. Two other log lines that could print
  a password no longer do: the node authentication failure now names only the user, and the
  user-proxy debug line no longer prints the worker password. Covered by a unit test and a check
  in the regtest e2e that the RPC password never appears in the daemon's level 7 output.
- **The SV2 interop test no longer fails at random.** It read the responder's URL file before the
  backgrounded responder had created it, and under `set -e` the failed read ended the test. The file
  is now created first. Test harness only; no daemon change.
- **The reason for a refused start is always in the log.** When the pool stopped at startup (for
  example on an invalid `pooladdress` with `poolfee_strict` on), the line naming the problem could
  be missing from the log file, because the process could exit before its log writer caught up.
  On exit the pool now waits until queued log lines are written to the log file and the console,
  for at most two seconds each, so a stuck log writer cannot hold the exit up for long. The new
  `log_exit` unit test holds the log writer back and checks the fatal line still lands; it fails
  on the previous code.
- **A daemonised start (`-D`) writes its log file.** The threads that write the log were
  started before `-D` forked, and a forked process doesn't get copies of its parent's threads. So
  the daemon kept running, but its log file stayed empty. They now start after the fork, in the
  process that keeps running. Lines logged before the fork go straight to the log file. Startup
  errors found before the fork, such as a bad config or an instance that is already running, still
  print on the terminal. Regtest scenario 25 checks this:
  `./testing/regtest-e2e.sh --daemonise-only` runs it alone, without a node.
- **`SV2 mining listen enabled on <host:port>` now reaches the log file.** It was logged while the
  config was being parsed, before the log file was open, so it only appeared on the console. It is
  now logged once the log file is open. A config test (`-T`) still shows the
  `Configured serverurl[N]: ... (SV2 mining)` line. The SV2 regtest check now requires the line
  in the log file.
- A valid CashAddr of an address type the pool cannot pay (e.g. a 32-byte P2PKH or a token-aware address) is still refused, but the miner is now told the address type is unsupported instead of "bad checksum or wrong network", and the daemon log says the same on Stratum V1 and V2.
- **Shares respect the node's `maxtime`, and the ntime roll is capped at 600 seconds.** A miner may
  roll a block's timestamp forward, and the pool allowed up to 7000 seconds past the job's time.
  That fits the node's current two-hour future limit, but the Bitcoin Cash network upgrade planned
  for May 2027 cuts the limit to 12 minutes, and a block stamped later than that is rejected,
  losing its reward. A node that knows its limit reports it in `getblocktemplate` as `maxtime`.
  The pool now reads it and stops crediting shares past it, on Stratum V1 and on SV2 standard,
  extended and custom jobs, so miners learn not to roll that far. It also refuses an SV2 custom job
  whose start time is past `maxtime`. The cap is the newest `maxtime` the node has reported, so an
  older job isn't held to a limit the node has since moved past. When the node reports `maxtime`
  and lists no `time` in `mutable`, shares must keep the job's time. A `maxtime` further out than
  600 seconds is still the node's limit and is honoured.
  When the node reports no `maxtime`, the roll is now capped at a fixed 600 seconds past the
  template time instead of 7000, on every network, before and after the upgrade. Bitcoin Cash Node
  29.2.0 sends no `maxtime`, so this applies on mainnet today. There is no setting for it.
  The 600 seconds only limits what is credited. A block that is found is still submitted anywhere
  inside 7000 seconds past the template time (as before) or the node's `maxtime`, whichever
  reaches further, with a warning when it is past `maxtime`: refusing it could never save the
  reward, a node that sends no `maxtime` still accepts it today, and the node's limit may have
  moved on since the last template.
  Shares rejected this way report the existing `Ntime out of range` error (`invalid-ntime` on
  SV2).
  Covered by unit tests of the window, the template parsing, the V1 workbase check, the block
  submit window and the SV2 custom-job path, including a custom-job block past `maxtime` that is
  still submitted while its share is refused. On regtest, a pool whose node sends no `maxtime`
  rejects a share 601 seconds past the job time as `Ntime out of range` and not one at 600
  seconds. A pool whose templates carry a `maxtime` 900 seconds ahead (added by a test proxy)
  rejects shares one second past it, answers a share at `maxtime` with a reason other than its
  time, and never refuses a block for its time. The V1 block submit path isn't reached on
  regtest, where the pool's difficulty floor of 1 keeps unhashed test shares from qualifying as
  blocks.
- **Stratum V2: per-worker stats behind one channel (extension `0x0002`).** The Mining Protocol
  now grants worker-specific hashrate tracking in `RequestExtensions`. A proxy that combines many
  miners into one extended channel can name the miner behind each share, and the pool credits the
  share to worker `<user>.<name>` of the channel's own user, shown in the user's stats like a V1
  worker. The name is a display name only: it never creates a user and never affects payouts or
  difficulty. At most 64 names per channel and 1024 per user become workers; past that, shares go
  to the channel's own worker. A name over 32 bytes, or with a byte outside printable ASCII, rejects
  the share with `invalid-user-identity`. Clients that do not negotiate the extension are
  unaffected. The Job Declaration server still refuses every extension. Unit tests cover the TLV
  decoding, the negotiation and the crediting. The SV2 end-to-end test runs translator v0.9.2 with
  the extension and checks that its miner's shares land on that miner's worker in the user's stats.
- **SV2 end-to-end test: translator ports moved below the ephemeral range.** The translator listen
  ports move from 34355–34358 to 24355–24358, outside Linux's default ephemeral range
  (32768–60999). An outgoing connection could take one of the old ports first and fail the bind.
- **SV2 end-to-end test: the first block and the worker-names block wait long enough.** The pool
  rounds a channel's difficulty up to a whole number, so the test's translator mines at difficulty
  2, and on a loaded runner the fixed 360-second wait for the first block could run out before
  its first share. Both waits now scale to the miner's measured hashrate and the channel's
  difficulty, as the later block waits already do, with 360 seconds as the floor. Before its first
  share the miner's rate is read from its per-thread reports. Test harness only; no daemon change.

---

## 1.10.1 — 2026-12-09

**The stratum server changed:** rebuild and restart the pool for this to take effect. Nothing in a
conf needs to change.

### Security

- **Forged log lines.** A client could inject forged log lines (for example a fake "Solved and
  confirmed block …") through control characters or an over-long user agent. Client-supplied
  strings are now sanitised and length-capped, and log lines are no longer split.
  - **Stored strings.** The V1 user agent (from `mining.subscribe`, and as a remote node passes
    it on) and the SV2 `SetupConnection` vendor, hardware version, firmware and device id (on the
    mining and the Job Declaration server) are kept as printable ASCII, every other byte replaced
    by `?`, and cut to 128 bytes. The endpoint host is made printable too. The API and the share
    log report the stored copy. Worker names holding a control character were already refused.
  - **The logger.** Any control byte other than a tab left in a log message, from any source, is
    replaced by `?` before the line is written.
  - **One message, one line.** A message longer than 510 bytes used to be written as several
    lines with the same stamp; it is now written whole. `cashtop` and `monitor.sh` take a line
    longer than 510 bytes as complete, and still rejoin split lines in older logs.
  - **Log readers.** The API's block notifier and `/find-block` now match a block line only when
    it opens the message, after the stamp, not when the same words appear inside another message.
    `/stats` does the same for every figure it reads from the log (hashrate, users, workers,
    transactions, and the height when the node does not answer), so a user agent can no longer
    set them.
  - **Display and JSON.** The API and `cashtop` strip control and escape sequences from every
    client-derived string (user agents, worker and user names, finders, reject reasons) read from
    logs, share logs, user files or the pool, before `cashtop` draws it or the API returns it as
    JSON or in a block webhook. Printable Unicode is kept.
- **Connection log lines.** Each connection is logged once, as a NOTICE, with its source address
  and port, so a client sending hostile strings can be traced:
  `Client <id> subscribed from <ip>:<port> useragent '<user agent>'` and
  `SV2 client <id> connected from <ip>:<port> vendor '<vendor>' firmware '<firmware>'`. An IPv6
  address is written `[addr]:port`. The authorise line already named the address. See
  [docs/security/log-injection.md](docs/security/log-injection.md).
- **If you parse logs for found blocks, verify each height and hash on chain.** Anything that acts
  on log lines (dashboards, notifiers, payout or round systems) must verify the block on chain
  before acting. The new guide covers the tells of a forged line and a recipe to check old logs.
- **Evidence.** A unit test covers the sanitiser, the 128-byte cap and the logger's filter over
  every byte value. The V1 regtest gate sends a user agent and a worker name with embedded CR/LF
  and a 600-byte padded user agent, and checks that no pool log line starts with the injected text
  and that the API reports the user agent with no control byte. The SV2 gate does the same with a
  `SetupConnection` vendor; the SV2 test miner gains `-V` to set it. An API test checks the block
  notifier ignores block text quoted inside another message. The V1 gate also checks the subscribe
  line's format and that a worker name of printf conversions (`%s%n%x%p`) is logged as plain text;
  the SV2 gate checks the connect line. Go tests cover the control and escape stripping over every
  byte value and on each API route and webhook that carries a client string.
- **Proofs: 143 verified blocks**, unchanged.

---

## 1.10.0 — 2026-12-09

**The stratum server changed:** rebuild and restart the pool for this to take effect. The API and
the daemon can be upgraded in either order.

This is the first release that ships and documents the Stratum V2 Mining server: an opt-in `--enable-sv2` build
(installers: `--sv2`) serves SV2 miners and translators next to V1, with Noise encryption, V1's
per-miner difficulty floors and an optional fixed difficulty. See [docs/sv2.md](docs/sv2.md). The
default build is still V1-only.

**Upgrading.** Nothing in an existing conf needs to change, and a V1-only pool behaves as before
apart from the fixes below. P2SH32 CashAddr addresses are now accepted as payout addresses; a bare
P2SH32 username on a V1 solo pool used to mine to the pool's own address. A client of the API's
`/coinbase` that matched outputs on legacy `1…`/`3…` addresses must match the CashAddr form instead.

- **Proofs: 143 verified blocks.** Blocks 978452 and 978761 (released v1.8.0 build) and 978915 and
  979777 (released v1.9.0 build) are added to `docs/proofs/recent-blocks.json` with redacted solve
  excerpts, and the README proof figures follow.
- **P2SH32 payout addresses.** A P2SH32 CashAddr (a 32-byte script hash, 61 characters without
  the prefix) is now a payout address everywhere a P2PKH or P2SH one is: as a V1 or SV2 solo
  username, with or without the prefix and in either case, and as `bchaddress` or `pooladdress`.
  The coinbase pays it the 35-byte script `OP_HASH256 <32-byte hash> OP_EQUAL`. Before, a bare
  P2SH32 username on V1 was not recognised as an address and mined to the pool's own
  `bchaddress`; SV2 refused it and the daemon refused it in the configuration. The decoder now
  accepts exactly P2PKH and P2SH with a 20-byte hash and P2SH with a 32-byte hash, and requires
  the version byte's size bits to match the hash. Every other kind is refused, including a
  32-byte P2PKH, which nothing can spend. A bare 61-character address that fails its checksum
  is rejected as a typo, like a 42-character one. The API's `/coinbase` names P2SH32 outputs, and
  keys P2SH32 addresses case-insensitively.
  Covered by the spec's CashAddr test vectors in the C and Go unit tests and by exact script bytes
  in the classifier tests. On regtest, V1 mines a block to a bare P2SH32 username, and mines with
  a P2SH32 `bchaddress` and `pooladdress` in solo mode (a non-address username) and pool mode,
  checking both 35-byte scripts in the raw coinbase. SV2 opens channels for bare and prefixed
  P2SH32 identities, and in the full profile mines a block that pays the bare identity's 35-byte
  script; the hosted CI profile skips that block. The Job Declaration server's
  AllocateMiningJobToken outputs are covered only by a unit test, which checks the exact 35-byte
  script for a P2SH32 solo identity and for a P2SH32 `bchaddress`; no regtest scenario runs JD.
- **API: `/coinbase` names every output by its CashAddr.** P2PKH and P2SH outputs were named by
  a mainnet legacy Base58 address, whatever the pool's network, so a regtest or testnet pool
  reported addresses for the wrong chain. They are now a prefixed, lowercase CashAddr on the
  pool's network (`CASHSTRATUM_CASHADDR_PREFIX`), like P2SH32 outputs. A mainnet pool reports
  `bitcoincash:q…` where it used to report `1…`, so a client that matched on the legacy form
  must convert. Covered by Go tests with the CashAddr spec's legacy translation pairs on mainnet
  and regtest.
- **Stratum V2: installer opt-in.** `install-cashstratum.sh` and
  `scripts/install-cashstratum-solo.sh` take `--sv2` to build with `--enable-sv2`, and refuse to
  install unless the configure summary reports SV2 enabled. The choice is stored as `.sv2-build`
  in the installation directory, so an upgrade without a flag keeps it; `--disable-sv2` builds
  without SV2 and clears it. The default build is still V1-only, and the installers add no `sv2url`.
- **Stratum V2: installers keep the Noise keys across reboots.** On an `--sv2` install the
  installers set `sv2_authority_key` and `sv2_static_key` to a `sv2/` directory under the install
  directory when those settings are absent. Before, the keys defaulted to `/tmp/cashstratum`, so a
  reboot generated a new authority key and broke every client that pinned the old one. A setting or
  key file you already have is never changed, and keys left in `/tmp/cashstratum` by an earlier run
  are copied across on upgrade. The solo installer's regression tests cover a fresh install, a rerun, an
  operator-set path, an existing key file and a non-SV2 install; the general installer's key
  handling is tested by running its exact helper call, including the unparseable-configuration
  warning (helper exit status 3), since the installer itself is interactive.
- **Stratum V2: a channel's difficulty is held at the floor.** The floor is the pool
  `mindiff`, `highdiff` on a highdiff port, or the miner's own per-miner floor (next entry). It now
  holds when the channel opens, when the client sends `UpdateChannel` and on every vardiff change.
  `maxdiff`, when set, caps the result and wins over the floor, as for V1. The client's
  `maximum_target` is applied last and can only make the target harder.
- **Stratum V2: the V1 per-miner difficulty floors now apply.** The `useragent_diff` table (and its
  built-in rental entries) is matched against the `SetupConnection` vendor, hardware version,
  firmware and device id; `mindiff_overrides` is matched against the worker part of the
  `user_identity`. V1 precedence and the `[mindiff, maxdiff]` clamp are the same. On a highdiff
  port the per-miner floor **replaces** `highdiff`, even when lower, as in V1: NiceHash at 500,000
  on a 1,000,000 highdiff port floats from 500,000. With no per-miner floor, `highdiff` applies.
  Before, SV2 channels ignored these tables.
- **Stratum V2: `+d=` difficulty in the user identity.** SV2 has no password field, so a `+d=<N>`
  or `+diff=<N>` segment in the `user_identity` (`addr.rig1+d=5000`, or `addr.rig1+d=5000.miner1`
  behind an SRI translator) does what `d=` in a V1 password does. The token is optional: one port
  serves everyone, and a miner without it gets vardiff.
  - It pins the channel's difficulty, clamped to `[mindiff, maxdiff]` and raised to a rental
    floor. Vardiff and `UpdateChannel` hashrate re-derivation do not move it.
  - The segment is removed before the address check, worker naming, stats and `mindiff_overrides`.
  - An invalid value (`d=5k`, `d=0`, `D=5000`, or a fraction such as `d=1.5`) is removed whole,
    ignored and logged, as in a V1 password; a fraction never becomes part of the worker name.
  - A pinned channel follows the client's `maximum_target` both ways: a stricter one raises it, a
    later, easier one brings it back to exactly the pin. A `d=` above 1e15, the largest channel
    difficulty, is capped there.
- **Stratum V2: disconnect reasons reach each session.** A connection dropped for a protocol or
  encryption error, EOF, reset or idle close now shows its reason (`sv2_proto`, `sv2_encrypt`,
  `peer_eof`, `peer_reset`, `idle_drop`) on each channel's `Dropped client` line and in the
  worker's `disconnects` and `lastdisconnectreason`; before, every SV2 channel showed `other`, including when the connection is dropped while one of its frames is being handled.
  A `dropall` shows `dropall` and is not counted as a disconnect; a channel the client closes
  itself still shows `other`.
- **`version_mask` accepts short hex.** One to eight hex digits in any case, zero-padded (so
  `"0"` or `"e000"` work). A zero value turns version rolling off; any other valid value sets the mask. A
  JSON number is accepted only as `0`. Anything else
  logs an `Invalid version_mask` warning that names the value and the default `1fffe000`, instead of
  silently falling back.
- **Startup refuses an unsafe socket directory.** An existing socket directory that is not a real
  directory, is owned by another user, is world-writable, or is group-writable for a group other than
  the daemon's now stops the daemon. `-T` checks an existing directory too (a root `-T` skips only
  the owner check, since it cannot know which user the daemon will run as).
- **Pid files are written with mode 0640.**
- **A V1 `ntime` must be exactly 8 hex digits.**
- **Solo SV2 channels never get the pool's `coinb2`**, so the pool fee outputs cannot reach a solo
  miner's coinbase.
- **Stale Job Declaration shares are counted** as stale rejects in the share statistics.
- **CI: Stratum V2 is built and unit-tested on every pull request.** A new `sv2-build` job builds
  with `--enable-sv2` and runs `make -C test check` on GitHub-hosted runners, including forks and
  the public repo. It fails with a clear message if the bundled `secp256k1` sources are incomplete.
  Checked on a Linux test box: an intact tree passed 27 of 27 tests; a tree missing
  `bitcoin_secp.m4` is rejected by the new check, where without it the build died inside
  `secp256k1`'s own configure.
- **CI: the full Stratum V2 regtest end-to-end test runs on every pull request.** On
  `cashstratum/dev` it runs in its own job on a dedicated self-hosted runner, separate from the V1
  money gate, so the two fixed-port suites never overlap; elsewhere the same job runs the lighter
  `hosted` profile on a GitHub-hosted runner. The workflows pick self-hosted runners only for
  `cashstratum/dev`, so a public or fork pull request never reaches one. The test caches
  the translator it downloads in `SV2_TRANSLATOR_CACHE` (default `~/.cache/cashstratum-sv2`), re-checking its sha256 on every
  use, so only the first run fetches it. It also refuses SV2 test ports above 4000, which the
  daemon treats as highdiff ports. The end-to-end test also asserts that a translator requiring
  extension `0x0002` is answered with `RequestExtensions.Error` and refuses the pool.
- **CI: regtest gates run Bitcoin Cash Node 29.2.0**, the current release, instead of 29.1.0.
  The pin is set once per workflow and the download is still checked against its sha256. The
  self-hosted runner keeps each version under `/opt/bchn-<version>`, so the pin picks the binary.
- **Tests: `RequestExtensions` and the tip bridge.** `RequestExtensions` (`0x0001`) has a fuzz
  branch with a reference decoder and a boundary sweep, plus a dispatch test for the Mining and Job
  Declaration servers (reply after setup, silence before it, `unsupported=[2]`, discarded
  channel-bit and other-extension frames). The `sv2_bridge` tests pin the 2x `nbits` window at its
  edges: exact 2x and one step past it in both directions and across an exponent byte, the 34/35-byte
  compact size limit, and 1- and 2-byte sizes. Of 13 mutants of the range check, all fail the suite
  except two that are provably equivalent at factor 2.
- **Stratum V2: channel limits.** Mining channels are now capped per connection
  (`sv2_max_client_channels`, default 1024), per source address (`sv2_max_source_channels`,
  where an IPv6 source is its /64) and pool-wide (`sv2_max_channels`, default 4096). An open past
  a limit gets `channel-limit-reached`. At startup a per-source or pool-wide limit set below the
  limit it contains is raised to it, with a warning.
- **Control characters are refused in worker names.** A V1 username or an SV2 `user_identity`
  containing a control character (below 0x20, or 0x7f) is refused; over SV2 the channel open gets
  `invalid-username`. A newline in a worker name could otherwise forge log lines.
- **Stratum V2: a block found by an SV2 miner with no worker name** is now logged in the
  `Block N solved by ... accepted on SV2/JD` form that the operator API and `cashtop` parse.
- **Stratum V2: `RequestExtensions` (extension `0x0001`) is answered.** An empty request gets
  `RequestExtensions.Success`; any other gets `RequestExtensions.Error` listing every requested
  extension as unsupported. No optional extension is implemented.
- **Docs: Stratum V2 operator guide.** New [docs/sv2.md](docs/sv2.md) covers building, the
  installer flags, every SV2 configuration key, Noise key custody and the pool URL, firewall
  exposure, share difficulty, payout identity, client setup (SV2 firmware and the SRI
  translator), logs, troubleshooting, the regtest end-to-end test and known limitations. The
  README, installation guide and security hardening notes gain SV2 sections.

## 1.9.0 — 2026-11-22

**The stratum server changed:** rebuild and restart the pool for this to take effect. The API and
`cashtop` need no restart for the API and docs changes below to work, and the API and the daemon
can be upgraded in either order.

- **Per-client difficulty floors are now a conf table, `useragent_diff`.** Before, the floors for
  rental services were compiled in. Now a case-insensitive useragent substring maps to a difficulty
  floor; the first matching entry in file order wins, and the value is clamped to `[mindiff, maxdiff]`.
  - Built-in table, used when the key is absent: `nicehash` 500k, `miningrigrentals` and `mrr-hash`
    1M, and `braiins/hashpower` 1M, so Braiins Hashpower buyers are now matched out of the box.
  - **A `useragent_diff` key in the conf replaces the built-in table entirely**, even when empty
    (an empty object disables every floor). List every service you want a floor for. The startup
    log shows the active table.
  - The legacy `mindiff_overrides` keys `nicehash`, `miningrigrentals` (also used for `mrr-hash`)
    and `braiins` are still honoured and adjust the built-in values.
  - A client that sends no useragent matches nothing.
- **Vardiff can bring a floor client back down toward its floor.** A client matched to a floor starts
  there. Vardiff may raise it, and now also lowers it again toward the floor when its rate drops,
  never below the floor. A lower `d=` password value is still raised to the floor; a higher one is
  honoured and pinned.
- **Solo connect order: the authorize result and difficulty come before the first job.** The first
  `mining.notify` used to be able to reach a miner ahead of its authorize result. The sequence is now
  subscribe result, `mining.set_difficulty`, authorize result, `mining.set_difficulty`, then the
  first notify. The two `set_difficulty` messages are unchanged. Each client's outgoing messages now go
  through one queue and one sender thread, so frames reach the miner in the order the pool queued them.
  Before this, a pool with several sender threads could deliver two consecutive frames swapped.
  Different clients are still sent in parallel.
- **The payout script is published under the instance lock.** The per-user payout script is now built
  in a local buffer and copied in while holding the instance lock, which the readers that assemble
  the user coinbase also hold, so they never see it half written.
- **Startup refuses a non-positive `startdiff`.** `startdiff` is the fallback difficulty when nothing
  else assigned one, so zero or a negative value left a client with no usable difficulty. The daemon
  now exits at startup with a clear message instead.
- **Comments on the skipped finality check.** Blocks reported by an upstream node or a remote pool
  skip the coinbase finality check, because this stratifier did not build their coinbase; the code
  now says so. No behaviour change.
- **API: `CASHSTRATUM_STRATUM_HOST`.** A second instance running its own operator API can set the
  host the stratum probe connects to (its own stratum port); without it the probe uses the first pool.
- **API: `/find-block` keeps found blocks cached.** Found blocks stay in the cache past the usual
  expiry instead of dropping out and being looked up again.
- **Docs.** The ping limit is documented as 300, and the second-instance guide covers the stratum
  host setting.
- **Tests.** Regtest e2e scenario 8 now gates on cumulative shares, so a miner that solves on its
  very first share no longer fails it intermittently. New `testing/connect-order-probe.py` checks
  the connect order against a running pool. The password-difficulty unit test covers the new
  table and the floor behaviour, and the remote payout regression stubs the instance lock.
- **Proofs: 139 verified blocks.** Blocks 977797, 977885, 978109, 978283 and 978349 (released v1.8.0
  build) are added to `docs/proofs/recent-blocks.json` with redacted solve excerpts, and the README
  proof figures follow.

**Upgrading.** A conf without `useragent_diff` keeps its NiceHash and MiningRigRentals behaviour and
gains a Braiins Hashpower floor. A conf that adds `useragent_diff` replaces the table, so list every
service you want a floor for.

## 1.8.0 — 2026-11-15

**The stratum server changed:** rebuild and restart the pool for this to take effect. The API and
`cashtop` need no restart for it to work, and the API reads jobs from daemons of either layout, so
the API and the daemon can be upgraded in either order.

- **The pool text now sits right after the block height in the coinbase.** Before, the text was
  written after the extranonce, behind about 24 binary bytes and a stray length character, so
  explorers and miner screens showed noise before the pool's name. Now it follows the height
  directly and is written without a length byte, so those displays show it cleanly.
  - The timestamp fields are kept; they now come after the text.
  - Coinbase outputs, the payout split and the block reward are unchanged.
  - Blocks already mined keep the old layout; nothing on chain changes.
  - `/coinbase` now returns the text in `coinbase_message`; it was always empty before.
  - The API accepts jobs from daemons of either layout. Against an older daemon
    `coinbase_message` stays empty.
- **The daemon warns if the coinbase scriptSig would be too long.** Consensus allows a coinbase
  scriptSig of 2 to 100 bytes. The daemon now logs a warning when a job would exceed 100, since
  nodes reject blocks from it; before, nothing said so.
- **Wording cleanup.** Some log messages and comments now say CashStratum instead of ckpool, and
  the regtest e2e temporary directory prefix is now `cashstratum-e2e.`. No binary, config key,
  environment variable or file name changed.
- **Proofs: 134 verified blocks.** Blocks 974043 (released v1.2.5 build) and 977317 (released v1.7.0
  build) are added to `docs/proofs/recent-blocks.json` with redacted solve excerpts, and the README proof figures
  follow.

## 1.7.2 — 2026-11-12

**`cashtop` only.** The stratum server and the API did not change; no pool restart is needed.

- **The PROP view takes the miners' share from the pool conf.** Before, `cashtop` always estimated
  each address's reward from a miners' pot of 48% of the coinbase, the payroll output minus a fixed
  2% operator share. An operator who keeps a different share off-chain saw estimates that did not
  match what it pays.
  - New conf key `miners_pot_bp`: the miners' pot in basis points of the coinbase, from 1 to 5000
    (the whole payroll output). `4600` means 46%. The daemon ignores the key.
  - Without the key the pot stays at 4800 (48%), so existing pools see no change. A value that is
    not a whole number in range is logged and the 48% default is used.
  - The pot is computed from the payroll output, as before, so an odd coinbase never estimates a
    satoshi the output does not hold. The help screen states the configured percentage.
- **Proofs: 132 verified blocks.** Three blocks found on the released v1.7.0 build (976731, 977082,
  977085) are added to `docs/proofs/recent-blocks.json`, with redacted solve excerpts, and the README
  proof figures follow.

## 1.7.1 — 2026-11-09

**`cashtop` only.** The stratum server and the API did not change; no pool restart is needed.

- **Fix: a solo pool's blocks were shown as orphaned.** 1.7.0 decided whether a chain block is the
  pool's own by the `pooladdress` paid at coinbase output 1 whenever the conf set one. A solo
  conf sets `pooladdress` as its fee address, so blocks found while the operator used a different
  fee address were classed as a competitor's and marked orphaned, though they were on the best
  chain. Observed on a production solo pool: 5 of 61 blocks (976287 to 976456), all with the pool's
  btcsig, all paying the fee address in use before a change.
  - `pooladdress` now marks a block only in a PROP conf (`poolfee` 50), where it receives the
    payroll output. Any other pool is told by its `btcsig`.
  - With the ownership rule, the orphan check re-checks orphan verdicts too, and runs once at
    start instead of only after 6 network blocks. A wrongly orphaned block is restored the first
    time the new `cashtop` runs; on the affected pool all 5 returned to confirmed within a minute.

## 1.7.0 — 2026-11-09

**The stratum server changed:** rebuild and restart the pool. The API and `cashtop` changed too.
**One default changed:** a pool that sets a fee with a missing or invalid `pooladdress` no longer
starts with the fee silently off. Read the first bullet before restarting such a pool.

- **Behaviour change: a fee with a bad payout address refuses to start.** The new conf boolean
  `poolfee_strict` defaults to `true`. With `poolfee > 0`, a `pooladdress` that is invalid, or
  missing, is now a fatal startup error. Before, an invalid address logged a warning and turned the
  fee off, and a missing address gave the finder the whole reward. A pool with a valid address needs
  no change. To keep the previous warn-and-continue behaviour, set `"poolfee_strict": false`.
  - The startup log now prints the fee address line (`Pool operator fee address valid …`) whenever
    a `pooladdress` and a `poolfee` are both set.
- **Round API (new routes, behind the same Bearer key).** An operator can read a pro-rata pool's live
  round, the solved blocks and each frozen round over HTTP:
  - `GET /round`: the live round since the last accepted block, per address, with work, shares,
    best share, online state and hashrates;
  - `GET /rounds/solved?since=<height>`: solves above a height, oldest first;
  - `GET /round/{height}`: one frozen round, with its finder, coinbase outputs and per-address work;
  - `GET /round/history?hours=&bucket_minutes=`: the pool hashrate and best share per time bucket.
  - Times are unix seconds as integers, `null` when unknown. Work, shares and sats are strings. Full
    shapes are in [`docs/operator-api.md`](docs/operator-api.md#round-api-pro-rata-pool).
- **Frozen rounds.** Each solve is stored with its round as a frozen record and kept indefinitely.
  A frozen record never changes except for two things: its status (`accepted` or `orphaned`), and a
  one-time verification of its block hash against the node. The coinbase value and the finder and
  payroll outputs are filled once, from the node.
- **Orphan check by ownership.** A solve is accepted when the node's block at that height pays this
  pool: the `pooladdress` at vout 1, or the `btcsig` in the coinbase when no `pooladdress` is set. A
  block at that height that pays someone else, once the chain has moved past it, is marked orphaned.
  The check runs once a minute and re-checks solves for 100 blocks. A failed node call changes nothing.
- **Round index and its state.** The round index opens at startup and writes its cache and frozen
  rounds beside the log directory, under `api-state/`. If it cannot open, the round routes answer
  `503` and the rest of the API keeps working. The directories can be set with
  `CASHSTRATUM_INDEX_DIR` and `CASHSTRATUM_ROUNDS_DIR`.
- **`cashtop --log <file>`** reads the given pool log. Without it, the log path comes from the conf:
  `<logdir>/<name>.log`, where `<name>` is the conf file's stem and `<logdir>` defaults to `logs`.
  Pass `--log` when the daemon runs with a `-n` name that differs from the conf file name.
- **`cashtop` PROP view.** It appears on its own when the conf has `poolfee` 50 with a `pooladdress`
  set. It shows the block reward, the finder bonus, the pool work and each address's
  estimated reward in BCH, from the coinbase value the node is currently offering. An address under
  1% of the round is marked `<1%` and is not paid. Estimates are in BCH only.
- **Two instances on one host.** The operator docs now cover running a second pool instance next to
  the first: its own `-n` name, its own socket directory, `logdir`, stratum ports and conf file.
- **Proofs:** one more block (976535) is in `docs/proofs/`, for 129 verified in total.
## 1.6.1 — 2026-11-08

**Only `cashtop` changed.** The stratum server, the API and the notifier did not, so no pool restart
is needed. Replace the `cashtop` binary and relaunch it. On first start it rebuilds its cache from
the pool log once.

- **Blocks show the finder's own effort next to the pool's.** Each miner has its own round, which
  restarts only at that miner's blocks. The old single "effort" column was the pool round.
  - **Evidence:** block 976298 read 11.9% pool effort while its finder had done 355.98% of a network
    difficulty on its own (the finder's last per-minute user line before the solve). A sharelog sum
    of that address's accepted difficulty since its previous block gives 355.99%.
- **A complete 510-byte log line no longer swallows the next line.** The pool splits long lines at
  510 bytes. A message that was exactly 510 bytes long was joined with the following
  `Block solved after …` line, so that block's effort was lost and shown as 0%. Unknown values now
  show `–`, never 0%.
  - **Evidence:** block 976322 showed 0%; the log says 37.4%.
- **A pool restart closes every open session.** A restart logs no disconnects, so sessions open
  across it stayed "connected" forever. The dashboard's "longest" read exactly the pool uptime on a
  worker idle for 17 hours, and idle counts were inflated. The "longest" and "all alive" rows are
  replaced by "last block" and "top round".
- **Per-miner round breakdown.** The dashboard's round table lists each address's share of the
  current round, its own effort and its best share. Pressing Enter on a row opens that miner's page,
  with its own effort and the blocks it found, each with the finder effort.
  - **Evidence:** the sum over the sharelogs matched the pool's accepted total to 0.002%.
- **Workers: a disconnect shows at once** as `off <ago> · <reason>` (`peer_eof`, `peer_reset`, …).
  Off workers are hidden by default; `o` toggles them.
- **The block banner stays until Esc, Enter or Space.** Finds queue instead of replacing each other.
  The iTerm2 attention request is no longer sent. `ctrl+l` redraws the screen.
- **Share rain has one lane per miner**, with a legend: ● accepted, × rejected, ◆ near miss.
- **The Network tab lists recent network blocks** with the interval, the coinbase tag and the pool
  name, plus a difficulty trend.
- **Proofs: 10 more blocks** found by CashStratum v1.6.0 (975905 to 976456) are in `docs/proofs/`, for 128 verified in total.

## 1.6.0 — 2026-11-03

**The stratum server changed:** rebuild and restart the pool. The API, `cashtop` and `monitor.sh`
read both the old and the new log lines, so they can be upgraded in either order.

- **`d=N` in the password now pins the difficulty.** Until now `d=N` / `diff=N` only set a vardiff
  floor. Vardiff could raise a connection above N and, while that floor was set, never lowered it
  again until the miner reconnected.
  - **Evidence:** a NiceHash rig authorised at `d=100000000` ran at about 500 PH/s for 40 minutes,
    was raised to 398M, and stayed at 398M after its hashrate dropped to about 50 PH/s.
  - The pinned value is N after the existing limits: raised to `mindiff`, raised to the
    NiceHash/MiningRigRentals floor for rental useragents, capped at `maxdiff`.
  - Vardiff never re-targets a pinned connection, and `mining.suggest_difficulty` is ignored for
    it (one NOTICE per connection; the client is not dropped).
  - The pool accepts one `mining.authorize` per connection, so changing a pinned difficulty means
    reconnecting with a new password.
  - Any other password (for example `x`) keeps vardiff exactly as before, including rental and
    `mindiff_overrides` floors.
- **Log lines.** The password notice gains a suffix:
  `Client N set difficulty to D via password parameter (pinned)`, or
  `(pinned, requested R)` when a limit changed the value. The legacy prefix is unchanged.
  - A difficulty-looking token with no valid value (`d=10M`, `D=500`, `d=1e8`) now logs
    `Client N ignored password difficulty token: not a valid d= or diff= value` and the client stays
    on vardiff. The password itself is never logged.
- **Tests.** New unit test `test/password_diff.c` covers the pin, the vardiff target and the
  ignored-token detector. Regtest scenarios 17–19 cover the pin against `suggest_difficulty`, the
  log notices, and a second authorize on a pinned connection. The full regtest run passes 171/171.
- **Proofs:** three more mainnet blocks (975630, 975692, 975726) are added to
  `docs/proofs/recent-blocks.json`, bringing the verified total to 109. 975630 was found while
  v1.4.1 was the current release; 975692 and 975726 while v1.5.0 was. The stratum server is the
  same in both.

## 1.5.0 — 2026-11-02

API only. **The stratum server is unchanged:** nothing under `src/` or the C build differs from
1.4.1, so a running 1.4.1 pool needs no rebuild or restart. Replace the API binary and restart
the API service to get these changes.

- **New `GET /users` route.** One response with the pool totals and every miner's status file,
  with `active_since=<unix>` and `workers=1|true` filters. It reads files the engine already
  writes and makes no node RPC. See [docs/operator-api.md](docs/operator-api.md#get-users).
- **`/coinbase` is served from a per-height template.** One job is probed per block height, and
  each CashAddr's payout output is spliced into it. Viewers no longer each cost a per-user probe.
  The per-user probe remains the fallback for names that do not decode on this network, a stale
  `candidate_height`, and the case with no template. The response fields are unchanged.
- **The `/coinbase` probe no longer waits up to `update_interval`.** It returns as soon as it
  holds both the mining job and the authorise reply.
  - **Evidence:** against a btcsolo pool the job arrived before the authorise reply and no second
    job followed for 40 s, so the old loop ran into its deadline. With this change a cold
    `/coinbase` answered in 4.4 ms on a test pool, and an address the pool had never seen was
    answered from the cached template in 0.8 ms with no new Stratum connection.
  - **Evidence:** the coinbase of mainnet block 975630 splits into the template parts and rebuilds
    byte-identical; its txid matches the node's `getblock` result.
- **Tests:** the regtest end-to-end scenario 8 bound check now waits long enough for a slow runner.

## 1.4.1 — 2026-11-01

`cashtop` only. **The stratum server is unchanged:** nothing under `src/` or the C build differs
from 1.4.0, so a running 1.4.0 pool needs no rebuild or restart. Rebuild the API directory (or
re-run the installer) to get the fixed `cashtop`.

- **`cashtop` no longer aborts with "concurrent map read and map write".** 1.4.0 started keeping
  each worker's agent and difficulty across sharelog heights, but the refresh wrote into the same
  maps the node loop was reading, so the dashboard could die within minutes on a busy pool. Each
  refresh now writes into fresh copies of those maps.
  - **Evidence:** a new race test (`go test -race`, concurrent snapshots during refreshes) fails
    on 1.4.0 and passes here; `go test -race ./cmd/cashtop/...` passes.
- **Proofs:** 25 additional mainnet block proofs (heights 972548 → 975607) are mirrored under
  `docs/proofs/`, bringing the verified total to 106. 975348 and 975388 were found on the
  released v1.3.1 build; the six from 975500 to 975607 on the released v1.4.0 build.

## 1.4.0 — 2026-11-01

Fixes round-best data the stratum server could carry over from 1.3.1, and makes the `cashtop`
display say what the daemon actually counts. **The stratum server changed:** `src/stratifier.c`
differs from 1.3.1, so a running pool needs a rebuild and restart. Rebuild the API directory (or
re-run the installer) to get the updated `cashtop`.

- **Restored round bests are clamped at start.** Releases up to 1.3.1 could keep the share that
  solved a block as the finder's round best, so a users file could carry a `bestshare` at or above
  the network difficulty. On the first workbase after start, the daemon now drops any such value for
  every user and worker, and for the pool-wide round best restored from `pool.status`, and writes
  one log line per dropped value. `bestever` is untouched.
  - **Evidence:** the regtest end-to-end suite's scenario 8 now asserts that the finder's post-solve
    round best is below the network difficulty, and a new scenario restarts the daemon over a
    hand-edited users file.
  - To also start every round afresh, run the one-off `resetshares` command once after the upgrade.
    See [After upgrading from 1.3.1 or earlier](docs/installation.md#after-upgrading-from-131-or-earlier).
- **`cashtop` Network tab: pool share on the difficulty basis.** The pool's share of network
  hashrate is shown as a percentage with two decimals (parts per million below 0.01%), so share × 144
  equals the printed blocks per day. The help text names the pool-rate window.
- **`cashtop` Dashboard: pool counts say what the daemon counts.** `conn · idle · resum` replaces
  `total · idle · disc`. The help defines each count and states that they are not comparable to the
  live, stale, idle and off worker states.
- **`cashtop`: a fourth worker state, idle.** A worker that is connected with no recent shares shows
  its own glyph, is counted in the header on Workers and Dashboard, and sorts between stale and off.
  A dropped worker stays `off`.
- **`cashtop`: no decayed rates on idle and off rows.** The 1h and 1d rates on Workers, and the 1h
  rate on the address page, show a dash for idle and off rows. Best share and last share stay.
- **`cashtop`: workers keep their rig glyph and agent across heights.** The index remembers each
  worker's agent and last difficulty. A last-known agent renders dimmed.
- **`cashtop`: zmq state is spelled out.** `off` means not configured, `down` means the endpoint is
  unreachable, and `waiting` means connected with no block yet. Otherwise the age of the last block
  is shown.
- **`cashtop`: the last network block colours at 20 and 40 minutes** (previously 7 and 10). Amber
  and red mark a possibly stale chain view, not a late block.
- **`cashtop` Blocks tab uses wide terminals.** The hash column grows to the full 64 characters when
  there is room. A new `round` column shows the time since the previous accepted block.
- **`cashtop` help documents the Feed line columns:** the 1m, 5m and 1h decayed rates, `<n>w`
  connections, best, luck and rej.
- **Evidence:** `go test -race ./cmd/cashtop/...` passes. On the Linux test host, the daemon build,
  `make -C test check` and the regtest end-to-end suite passed (145/145 assertions).

## 1.3.1 — 2026-10-31

Adds `cashtop`, a read-only terminal dashboard, plus `monitor.sh` improvements and new block
proofs. **The stratum server is unchanged:** nothing under `src/` or the C build differs from
1.3.0, so a running 1.3.0 pool needs no rebuild or restart. Rebuild the API directory (or re-run
the installer) to get `cashtop`.

- **`cashtop`, a terminal dashboard for the pool host.** A Go program (`api/cmd/cashtop`) that reads
  the pool's own log, `pool.status`, user files and sharelogs, plus the node's RPC.
  - **Read-only by construction.** It never writes inside the pool install. It calls only an
    allowlist of read-only node RPC methods, and a disallowed method fails before any network I/O.
    It keeps a small index under `$XDG_CACHE_HOME/cashtop/`, so restarts resume without rescanning
    the log.
  - **Tabs:** Dashboard (hashrate, round effort and odds, the Block Meter, best shares since the
    last block, recent blocks), Workers, Blocks (history with rewards, plus the sharelog behind each
    block), Feed (the `monitor.sh` view) and Network. An address view shows one miner's live
    submits and its share of the work in each round.
  - **On a block:** a full-screen celebration, the terminal bell and a desktop notification where
    the terminal supports one. `--quiet` turns these off; `--replay-last-block` shows it again.
  - **Health:** the dashboard flags a stopped pool (no log activity for 150s, or nothing listening
    on the configured port), shows the age of the last network block (red past 10 minutes) and an
    arrow on difficulty changes.
  - **Rewards** come from the block's coinbase transaction alone, so large blocks don't hit the
    RPC response cap.
  - **Install:** `install-cashstratum.sh` builds it next to the API when Go is present.
    `post-install.sh` links it as `/usr/local/bin/cashtop` and `~/cashtop`, so `cashtop` runs from
    any directory. An existing non-symlink file at `/usr/local/bin/cashtop` is left alone.
  - **Try it without a pool:** `cd api && go run ./cmd/cashtop --demo=showcase`. The README
    screenshots come from that demo data.
  - **Evidence:** unit, golden and fuzz tests under `api/cmd/cashtop/` and the new shared packages
    (`go test ./...`), a parity test of its feed rules against `monitor.sh`, and the installer
    regression. It ran on a production pool host through block 975301: rewards, stale detection,
    the cache across restarts and the block celebration.
- **Shared Go packages.** The log tailer, ZMQ subscriber, block-event parsing and node RPC client
  moved out of the notifier into `api/internal/`, and the API's response types into
  `api/internal/apitypes`. Notifier webhook payloads are byte-identical on the existing fixtures.
- `monitor.sh` shows round luck on every miner row and on the POOL row, e.g. `luck 1.63%`.
  - It is the pool's own `luck` field: work since the last block found, as a percent of network
    difficulty, so 100% is one expected block of work.
  - Older logs that carry no `luck` field show none.
- **`monitor.sh` rejoins split log lines.** The pool writes any message over 510 bytes as several
  lines, stamped up to a millisecond apart. A user's stats line has passed that size since 1.3.0, so
  the filtered view printed its tail as a raw JSON fragment (`…"lastrejectreason":"",…`) every
  minute. Fields cut into that tail, such as `rejectedcount`, were also invisible to the miner row.
  A join stage now glues the pieces back together before any other rule runs.
  - **Evidence:** a new `testing/monitor_regression.py` case splits a user line at 510 bytes, 1 ms
    apart, with `rejectedcount` in the tail. One formatted row comes out, showing `rej 3`. On a live
    v1.3.0 pool following the log (mawk 1.3.4), no fragments printed after the change.
- **Proofs:** 17 additional mainnet block proofs (heights 972548 → 975301) are mirrored under
  `docs/proofs/`, bringing the verified total to 98.

## 1.3.0 — 2026-10-30

Adds per-user and per-worker reject statistics, a cap on the difficulty credited to rejected shares,
a recorded reason for every client disconnect, and a filtered `monitor.sh`. The accepted-share path
is unchanged. The cap changes what the pool-wide `rejected` counter reports: read the second bullet
before upgrading dashboards.

- **Per-user and per-worker reject statistics.** Each user object in `logs/users/<address>` and each
  `worker[]` entry gains `rejected` (summed credited difficulty), `rejectedcount`,
  `rejects{stale,duplicate,lowdiff,ntime,badjob,malformed,worker}`, `lastreject`,
  `lastrejectreason` and `rejectrate1m`/`rejectrate5m`/`rejectrate1hr` (hashrate format).
  - Every SV1 reject reason is counted, plus the SV2 reject returns, including reasons the
    pool-wide counter never saw.
  - The counters persist across restarts; older files load as zero.
  - The sum of `rejected` over all users can exceed the pool-wide `rejected`, because the per-user
    counters see reasons the pool-wide one does not.
  - Documented in `api/README.md` under "Reject statistics on /user-file".
- **Behaviour change: reject difficulty is capped.** A rejected share is credited at the
  connection's pool-assigned starting difficulty until the connection has an accepted share, and
  afterwards at most the highest difficulty it has actually met. Counters saturate instead of
  overflowing. The cap applies to the pool `rejected` in `pool.status` and the `Pool:` log line, and
  to the new per-worker counters. Ports upstream CKPool `47a61470` and `e9b66549`.
  - Consequence: a miner that ignores the assigned difficulty no longer inflates `rejected` by the
    difficulty it asked for, so graphs of the pool `rejected` counter grow much more slowly after
    upgrading.
  - Alert on `rejectedcount` and on the reject percentage, not on summed difficulty.
- **Disconnect reasons.** `Dropped client …` log lines now end with
  ` reason=<reason>[ errno=<n>] age=<seconds>`; everything before that suffix is unchanged.
  Reasons are lower-case names, among them `peer_eof`, `peer_reset`, `epollhup`, `epollrdhup`,
  `epollerr`, `bad_json`, `msg_oversize`, `buf_overload`, `sv2_proto`, `sv2_encrypt`,
  `not_subscribed`, `role_refused`, `write_err`, `blocked_60s`, `sendq_limit`,
  `pre_session_idle`, `auth_timeout`, `idle_drop`, `invalid_shares`, `upstream_reject`,
  `auth_rejected_upstream`, `reconnect_ignored`, `dropall`, `mining_term`, `smsg_err` and `other`.
  - Each `worker[]` entry gains `connects`, `disconnects`, `lastdisconnect` and
    `lastdisconnectreason`. A pool-wide dropall is not counted as a disconnect.
- **API.** `/shares` now fills `reject-reason` from the share log's `error` field; it was always
  null before. `api/README.md` now documents the real route table, the typed `/shares` fields and
  the new `/user-file` keys. An absent key means an older pool, not zero. The API must be rebuilt
  to pick up the `/shares` change.
- **Build:** clean builds with and without `--enable-sv2` produce zero compiler warnings. Three
  dead declarations were removed: an unused CashAddr encoding table, an SV2 debug buffer outside
  Cap'n Proto builds, and an SV2-only variable in non-SV2 builds.
- **Tests:**
  - Regtest e2e scenario 15 (`testing/reject_stats_regression.py`) checks the reject counters,
    buckets, `Dropped` reasons and connect counts.
  - New unit test `test/reject_stats.c`.
  - The code-extracting regression harnesses were updated for the new counters.
  - The Stratum V2 Noise handshake is now checked against an independent initiator built on the
    reference implementation's `noise_sv2` crate (2.0.0), with a negative control that must reject
    a version 1 certificate. It runs as an opt-in automake test (`--enable-sv2-interop`), in the
    clean-host harness, and as a hosted CI job.
- **Proofs:** 16 additional mainnet block proofs (heights 972548 → 975091) are mirrored under
  `docs/proofs/`, bringing the verified total to 97.
- `monitor.sh` now shows a filtered view by default; `--all` keeps the previous every-line view.
  - **Miners:** active miners get one compact row each (address without the network prefix,
    1m/5m/1h hashrate, workers, best share). Users with no current hashrate and no rejects are
    hidden.
  - **Pool:** the three per-minute `Pool:` lines fold into one POOL row, which flags any rise in
    the pool `rejected` counter.
  - **Connects and drops:** each is one `+`/`-` line with the session length. A connect line also
    shows where its difficulty came from: the NiceHash/MiningRigRentals floor, a password `d=`,
    or a worker-name pattern.
  - **Hidden:** the pool's own `cashstratum-api` probes from 127.0.0.1.
  - **Flapping:** two or more sessions shorter than 5 s within a minute fold into one FLAP line
    with a count. The threshold is set by `CS_MONITOR_FLAP_SECS`.
  - **Highlighted:** blocks, submit failures and errors.
  - **Colours:** each address has a stable colour. An optional groups file (`--groups`,
    `CS_MONITOR_GROUPS`, or `monitor-groups.txt` in the install dir) gives chosen addresses a
    label and colour. `NO_COLOR` is honoured.
  - **How it works:** a single POSIX awk pass, where the old script forked up to 20 `grep`
    processes per log line. Log text is no longer passed through `echo -e`.
  - **Evidence:** `testing/monitor_regression.py` runs it over a synthetic log. On a live log it
    produced identical output under gawk and mawk.
- `post-install.sh` installs the repository's `monitor.sh` in place of an embedded copy, so
  reinstalls and upgrades no longer bring the old monitor back.

Operator note: restart the pool to load the new engine; miners reconnect. Restart the connector and
stratifier together, as they are one binary. The new counters start at zero. Builds configured with
`--disable-sv2` do not contain the SV2 counting.

Validation: Linux default build, `make check` 7/7, zero warnings. `--enable-sv2` build,
`make check` 16/16, zero warnings. `testing/regtest-e2e.sh`: 139/139 assertions, scenarios 1–15.
`go vet` and `go test ./...` in `api/` pass. The PR gate passes: build, unit and API tests including
the Python regression discovery; the self-hosted regtest money gate; SV2 build and interop.

## 1.2.5 — 2026-10-16

Engine release limited to the Stratum V2 Noise handshake. Builds configured with `--disable-sv2`
are functionally identical to 1.2.4.

- Stratum V2 Noise certificates now carry format version **0**, as the SV2 specification requires.
  The listener previously signed version **1**. Initiators that enforce the specification, such as
  SRI `noise_sv2` **2.0.0** and later, rejected the handshake with `InvalidCertificate`; they should
  now complete it (see Validation). The wire observation and the SRI rejection are documented in
  cashstratum/cashstratum#3. Upstream CKPool fixed the same defect in `528b9baf`.
- CashStratum's own SV2 client (ckproxy and the job-declarator client) now rejects any certificate
  version other than 0 before it checks the signature.
- Certificates served by a long-running SV2 listener are re-dated for each handshake when they are
  within one day of expiry. The validity window was previously fixed at key-load time, so a listener
  up for more than 365 days served an expired certificate. Ports upstream CKPool commit `3c45dbe8`.

Operator note: restart the pool server to serve the new certificate. It is signed under the same
authority key, so published `stratum2+tcp://host:port/<key>` URLs do not change. Roll out pool
servers before proxies and job-declarator clients: an updated client refuses an upstream that still
serves version 1.

Validation: an SV2-enabled Linux build passes `make check` (15/15), including the new negative
test that refuses correctly signed certificates with versions 1, 0x0100 and 0xffff and the
long-uptime renewal test. Interoperability with an SRI `noise_sv2` 2.0.0+ initiator was verified by
reading the SRI source, not by running an SRI client; a report from an operator on SRI is welcome
on cashstratum/cashstratum#3.

## 1.2.4 — 2026-10-12

- Refresh the README with light/dark feature artwork, linked node logos, real block evidence,
  a concise reference-deployment overview and custom rounded badges. Document rental detection,
  regional HTTP probes, direct-address and username-based mining, guided installation,
  private deployments and optional pool setup. Keep the extended candidate-payout, block-history
  and notification gallery in the website draft. Clarify regtest and testnet validation in
  development before public releases, with links to public CI and detailed chain coverage.
- Add verified blocks **972524**, **972529** and **972535**, with redacted solve contexts: **81 blocks**,
  **253.31946287 BCH**, including **12 blocks on CashStratum v1.2.1** and **48 recovered solve excerpts**.
- Use saved BlockSniper per-block price snapshots for the headline USD valuation: **72 saved
  prices, two separately marked BlockSniper screenshot prices, and seven historical Coinbase fallbacks**,
  approximately **$132,752.44**. Retain the independent two-exchange calculation and extend the offline
  verifier to check both methods. Distinguish the proof collection from account-history totals.

No mining-engine, API or installer behavior changes.

## 1.2.3 — 2026-10-12

Documentation and proof release. **No engine, API or installer code changed**; a 1.2.2 build
and a 1.2.3 build are functionally identical.

### Added

- **Nine blocks found by the released CashStratum 1.2.1 build** join the production proofs:
  971726, 971744, 971770, 971817, 971860, 972310, 972313, 972318 and 972517 (2026-10-06 →
  2026-10-12, 28.13863015 BCH gross). They are the first blocks found by a tagged CashStratum
  release rather than its predecessor fork. Each record carries a redacted solve excerpt with
  SHA-256 checksums for the excerpt and its source, and a two-exchange valuation.
- **Block 966569 now has its solve excerpt**, recovered from a preserved log; it was previously
  listed as not recovered.
- **`software` field** on proof records whose deployment record names the running release.

### Changed

- **Proof collection: 69 → 78 blocks, 215.80288934 → 243.94151949 BCH, ≈ $121,575.15 →
  ≈ $129,968.85** at historical prices. Solve excerpts: 35 → 45. All 78 re-verified against
  the public chain on 2026-10-12.
- **`verify-values.py`** reads the block count from the data instead of a hard-coded 69.
- **README** rebuilt around the evidence: headline figures, the proof timeline by era, a
  verify-it-yourself walkthrough and a documentation map.

---

## 1.2.2 — 2026-10-06

Adds BCHD and Flowee the Hub as supported nodes and refuses block templates without a usable
`coinbasevalue`. Behaviour on BCHN is unchanged.

### Added

- **BCHD and Flowee the Hub as the node.** Contributed by
  [@CyberAshven](https://github.com/CyberAshven), who runs CashStratum in a StartOS package where
  the operator picks the node. Every JSON-RPC request now carries an `id`: BCHD treats a request
  without one as a notification and never answers it. `getblocktemplate` no longer asks for the
  `coinbasetxn` capability, which makes BCHD answer with a coinbase transaction instead of
  `coinbasevalue` (or an error when it has no `--miningaddr`). `coinbaseaux` is optional, as
  BIP22 allows, because Flowee the Hub omits it. Chain detection recognises BCHD's network names
  (`mainnet`, `testnet3`). BCHN, which ignores the capability list and always sends
  `coinbaseaux`, parses to the same template as before. See
  [Supported nodes](docs/installation.md#supported-nodes).

### Security

- **A template without `coinbasevalue` is refused.** The missing field used to be read as zero,
  so a node answering with `coinbasetxn` alone (BCHD started with `--miningaddr` and asked for
  that capability) would have produced work whose coinbase paid nothing. Covered by
  `test/nodecompat.c`, which fails 17 checks against the previous request strings and parser.

---

## 1.2.1 — 2026-10-06

Security hardening of share accounting, difficulty handling, client framing and large BCH
templates, plus two operator fixes. Details and the finding-by-finding disposition are in
[`docs/security-hardening.md`](docs/security-hardening.md).

### Security

- **Difficulty requests honour configured bounds.** `mining.suggest_difficulty` and rental
  defaults could exceed `maxdiff`; password parsing accepted partial numbers and an embedded
  `diff=`. Requests are now clamped to the configured range and password tokens must be complete
  numbers.
- **Rejected and repeated shares no longer inflate rate estimates.** Rejected SV2 submissions and
  repeated stale SV1 submissions could feed hashrate accounting. Eligible rate credit is now
  separated from rejection handling and upstream forwarding; block detection and accepted
  latency-grace work are unchanged.
- **Share logs are append-only.** Writing by filename truncated the file despite an open append
  stream. Writes go through the append stream and write/close failures are checked.
- **Malformed client frames are rejected.** Parsing past a newline could accept a malformed
  frame or dispatch one request twice. The connector now parses exactly one complete frame,
  handles EOF, and keeps its buffer on resize failure.
- **Proxy merkle branches are validated.** Hexadecimal encoding is checked and branches share
  the common capacity.
- **Empty payout scripts are refused** at startup and when registering an address-based remote
  user, instead of producing work that pays nothing.

### Fixed

- **Large BCH templates keep every transaction.** A 65,535-transaction cap silently dropped the
  rest of a template. Merkle construction is now heap-backed with 32-level branches across the
  template and proxy paths, and malformed templates are rejected instead of replaced with empty
  work. `test/merklebranch` checks reconstructed branches against independently computed trees
  at 65,535, 65,536 and 300,000 transactions.
- **Chain detection fails closed.** An RPC failure or unknown chain used to select mainnet
  silently; the pool now retries until it identifies a supported chain.
- **Block notifications recover on their own.** Notification mode gains a five-second RPC
  tip-polling backstop, bounded ZMQ polling and failed-socket recovery.
- **`disableproxy` on a parent proxy takes its subproxies down.** Previously only the parent
  socket closed: subproxies kept serving and the stratifier kept recruiting more, so the active
  proxy never moved. A disabled parent now drops its subproxies and stops recruiting. Verified
  with two upstreams: `disableproxy {"id":0}` switched the active proxy to 1 in the same second
  and the served coinbase changed; `enableproxy {"id":0}` switched back.
- **Monitor and cleanup scripts find the install directory.** `monitor.sh`,
  `clean-old-blocks.sh` and the monitor written by `post-install.sh` guessed the directory from
  `$HOME`, which failed for installs under `/opt/cashstratum` or when run as another user. They
  now resolve from the script's own location (following symlinks) and pick the first candidate
  that holds a pool log. `CASHSTRATUM_DIR` and `CKPOOL_DIR` still take precedence.
  `post-install.sh` installs the home-directory shortcut as a symlink instead of a copy.

### Tests

- New regressions under `testing/` for connector framing, difficulty policy, network-prefix
  selection, notification recovery, remote payout registration and share accounting, plus
  `stratum_diffprobe.py`.
- BCH regtest gate: 89/89 assertions, including real payout blocks and difficulty
  rejection/clamping. All C unit tests pass on a clean Ubuntu build with SV2 enabled.

---

## 1.2.0 — 2026-09-13

First public CashStratum release. The version follows the upstream ckpool 1.2.0 rebase this tree
is built on (`configure.ac` has declared 1.2.0 since that rebase), so the shipped source and the
development tags agree.

### Release

- **Public source tree.** The C mining engine, Go operator API and notifier, installers, unit
  tests, the regtest money gate and the mirrored block proofs under `docs/proofs/` ship together.
  Deployment configuration, hostnames and operator-only runbooks do not.
- **Documentation scrubbed for publication.** Example addresses use RFC 5737 documentation
  ranges, example usernames are neutral, and comments no longer name private hosts or internal
  CI runs. No runtime behaviour changed for this.

### Since the 2026-09-05 development snapshot

The upstream ckpool 1.2.0 rebase, six fixes from the 2026-09-04 rejected-shares incident, and
this repo's first pull-request CI. 34 commits.

### Security

- **Closed an out-of-bounds read reachable before authentication.** `cashaddr_decode_checked()`
  indexed `CHARSET_REV[128]` with a raw byte, so any byte ≥ 0x80 in a username read past the
  array. Proven against the *unfixed* file under AddressSanitizer —
  `global-buffer-overflow ... READ of size 1 ... 0 bytes after global variable 'CHARSET_REV'` —
  rather than inferred from the code. A test that only passes after a fix proves nothing about a
  memory error; ASAN on the old build is what showed the read was real.
- **Closed log injection on the same pre-auth path.** Three `LOGDEBUG` sites printed a raw
  client-supplied username, letting a client write CR to overwrite the line just logged, LF to
  forge whole entries, or a terminal escape that acts on the operator's terminal when the log is
  `cat`'d. Added `sanitise_addr()`: non-printable bytes become `?`, length bounded to 64.
- **Stopped the solo path guessing a coinbase.** When a client submitted a share against a
  workbase it had no per-user coinbase for, the code spliced in the *pool's own* payout script
  and validated against that — so a share was scored against a coinbase the miner never saw. The
  share is now rejected with `No user coinbase`. Reproduced on both builds with a temporary
  `getenv()` hook: the old build mislabelled it `"Above target"` with
  `sdiff 4.7e-10 ≈ 2⁻³¹`, the uniform-random-hash signature seen in the incident's rejected
  shares.
- **Guarded `__generate_userwb()` against a zero-length payout script.** With `user->txnlen == 0`
  it still wrote the length byte, emitting an output paying *nothing*. `generate_userwbs()`
  already guarded this; the two single-user call sites did not.

### Fixed

- **A third `mining.set_difficulty` in the subscribe → authorize window.** Measured on the live
  pool, then on the fix: **3 → 2**, last-announced value byte-identical. The review called this a
  regression from the port; diffing against *current* upstream rather than the fork point showed
  two of the three sends are upstream's and only the rental-motivated third is ours.
- **`live_server()` no longer runs inline on the stratifier thread.** A/B under a real `bitcoind`
  outage: pre-fix **0** `update_base` retries in 45 s across 4 distinct 5 s-loop phases (threads
  piled up inside `live_server()`); post-fix **10 retries + 2 give-ups** in 1 phase, updater back
  on its 30 s cadence.
- **Version-mask rejections now reach the log.** `SE_INVALID_VERSION_MASK` `goto out`s before the
  sharelog record is built, so these rejections appeared in **no** sink. Two investigations had
  cited "zero such records in 39,805 sharelog rows" as evidence clients were not sending
  out-of-mask bits — a corpus that structurally could not contain them.

### Added

- **Coinbase finality check before block submit** (`src/coinbase_final.{c,h}`, `test/cbfinal`,
  20 vectors). **Diagnostic only**: on a non-final coinbase it logs `LOGEMERG` and *still
  submits*, deliberately deviating from "refuse", because a bug in the predicate must never cost
  a real block.
- **`version_mask` in the `/shares` API**, emitted as a string to match the sharelog.
- **Pull-request CI** (`.github/workflows/pr-gate.yml`) — the repo previously had **none**;
  `release-gate.yml` fires only on tags. Build + `make check` + `go test` on GitHub-hosted
  runners, and the full regtest money gate on a self-hosted runner. Split because it was
  measured: the e2e was **killed at 28m20s by the 30-minute job timeout** on a hosted runner and
  takes **~6–7 min on the self-hosted runner** — CPU mining against 2–4 cores versus 36.
- `api/` to CI at all. `make check` never reached it, so the whole Go module was untested while
  the gate showed green.

### Changed

- **Rebased the C tree onto upstream ckpool 1.2.0**, then re-applied each BCH feature as its own
  reviewable commit: cashaddr identity, address validation, the pool-fee dual coinbase output,
  BCHN chain detection and RPC failover, rental difficulty floors, finder attribution and
  per-user luck.
- **`install-ckproxy.sh` now builds `--enable-sv2` and installs libsodium.** It clones *upstream*
  ckpool, not this fork, so the "SV2 is Bitcoin-only, we are BCH" reasoning behind
  `--disable-sv2` elsewhere does not apply. Its package list never installed libsodium, so
  `enable_sv2=auto` always resolved to **no** while the script prompted for an SV2 upstream URL it
  could never serve. Verified on clean Ubuntu 24.04 and Fedora containers.
- **Reconciled master's MRR-Hash hotfix** (`1418ab7b`) into `homolog`. It conflicted in four
  `stratifier.c` hunks after the rebase; all resolved to `homolog`, which is a strict functional
  superset — both the `mrr-hash` useragent match and the `rental_diff` floor on `d=` survive,
  plus the globalisation, `PRId64`, and a configurable MRR default that the hotfix hardcoded.

### Test reliability

Two assertions in the money gate were failing on **provably unchanged binaries** — found only
once the e2e started running automatically on every PR:

- `stratum_probe()` sent `mining.authorize` without waiting for the subscribe reply. Stratum
  requires subscribe-first and ckpool enforces it, so the pool correctly answered
  `"Failed subscription"`. The test client was violating the protocol.
- Scenario 8 asserted the finder's post-solve `bestshare` equals the winning share's diff. It
  resets to 0 and is then set by whatever share arrives next — a random draw — so it failed in
  **both** directions (7.415 vs 1.072; 2.735 vs 10.472). A replacement `bestever >= bestshare`
  "high-water mark" assertion was tried and is **also wrong**: `best_ever` is `int64`
  (`stratifier.c:6217`) while `bestshare` is a double, so any fractional part breaks it
  (4.9005 vs 4). The value assertion is now **removed**. This is a **coverage reduction**, stated
  plainly: the reset itself remains asserted by `roundshares` dropping to a computed ceiling and
  `bestever` surviving non-zero, which are the properties the scenario exists to test.

### Known issues

Tracked, pending resolution.

- The finality check is bypassed by the node (`stratifier.c:2623`) and remote
  (`:9419`) block paths. Diagnostic-only everywhere, so the gap is a missing `LOGEMERG`, not a
  missing safety gate.
- Solo `mining.notify` is sent before the authorise response.
- `startdiff != 0` is an unenforced invariant that `sauth_process()` now depends on.
- `reconnect` messages accumulate while `gen_loop()` is blocked during a long outage.
- Scenario 10 (`block was found within timeout`) failed once and has not been diagnosed.

### Not verified

- No deployment. Every result above is from a development host (Ubuntu 24.04, gcc 13.3) or CI, not from the
  production pool.
- The SV2 guard in `renotify_solo_client()` is argued from `stratum_broadcast()`'s identical
  guard, not observed: every build path here pins `--disable-sv2`.
- The atomic throttle is correct by construction; no test drives concurrent `sprocessor` threads
  through it.
- The `--enable-sv2` ckproxy change was verified by container builds, not by a full end-to-end
  install on a clean host.
