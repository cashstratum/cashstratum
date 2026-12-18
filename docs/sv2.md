# Stratum V2

CashStratum can serve Bitcoin Cash miners over Stratum V2 (SV2) as well as Stratum V1. One
binary serves both: SV2 is compiled in at build time and switched on per instance by adding an
`sv2url` listen address to the configuration. A build or configuration without SV2 behaves as
a V1-only pool.

SV2 support is opt-in. The default build, both installers and every example configuration stay
V1-only until you ask for SV2.

- [What is supported](#what-is-supported)
- [Building with SV2](#building-with-sv2)
- [Installer flags](#installer-flags)
- [Configuration](#configuration)
- [Noise keys and the pool URL](#noise-keys-and-the-pool-url)
- [Firewall and port exposure](#firewall-and-port-exposure)
- [Share difficulty](#share-difficulty)
- [Payout identity](#payout-identity)
- [Protocol extensions](#protocol-extensions)
- [Connecting miners](#connecting-miners)
- [Monitoring and logs](#monitoring-and-logs)
- [Troubleshooting](#troubleshooting)
- [Testing](#testing)
- [Known limitations](#known-limitations)

## What is supported

| Part | Status |
|---|---|
| SV2 Mining Protocol, extended channels | Implemented. Used by SV2 firmware and by translators that put V1 miners behind one SV2 connection. |
| SV2 Mining Protocol, standard channels | Implemented. The pool sends a merkle root, so the client rolls only the nonce, ntime and version. |
| Noise encryption and authentication | Always on. The pool authenticates with an authority key whose public half is part of the miner URL. |
| Version rolling | Implemented on the BIP323 general-purpose bits, `0x1fffffe0`; see [`version_mask`](#version_mask). |
| Worker-specific hashrate tracking (extension `0x0002`) | Implemented on the Mining Protocol. A proxy that sends one extended channel for many miners can name the worker behind each share; see [Per-worker stats behind one channel](#per-worker-stats-behind-one-channel-0x0002). |
| Pool modes | `sv2url` is accepted in pool mode, solo mode (`-B`) and plain passthrough mode. Proxy, user proxy, node and redirector modes ignore it with a warning. |
| Job Declaration (`sv2jdurl`) | Compiled in, **off by default and not supported for production**. See below. |
| Template Distribution | Not provided. The pool builds work from its node's `getblocktemplate`, as for V1. |

The implemented parts are covered by unit tests, a handshake interoperability test and a regtest
end-to-end test against an independent SV2 implementation (see [Testing](#testing)). SV2 is
opt-in; run it on your own pool only after testing it with your miners.

**Why Job Declaration stays off.** With Job Declaration a miner proposes its own block template.
A pool must check each declared template for consensus validity before it accepts work on it.
CashStratum does that check through a node's `checkBlock` call over the Cap'n Proto mining IPC
interface, and BCH node software does not provide that interface. Without it the Job Declaration
server fails closed: it refuses every declared job with `validation-unavailable` and never
accepts unvalidated work. So on a BCH node it cannot accept any declared job, and it should
stay unconfigured. Leave `sv2jdurl` out of the configuration.

For SV2 through a passthrough instance, see
[CashStratum modes](../README-CS_MODES.md). The rest of this guide covers a pool or solo
instance that serves SV2 miners directly.

## Building with SV2

SV2 needs two things in addition to the normal build prerequisites:

- **libsodium** development files: `libsodium-dev` on Debian and Ubuntu, `libsodium-devel`
  on Fedora, `libsodium` in Homebrew. `configure` finds it through `pkg-config libsodium`,
  or failing that through `sodium.h` and `-lsodium`.
- **The bundled secp256k1 sources** in `src/secp256k1`, with the ElligatorSwift and Schnorr
  signature modules. A release tree ships them as plain files. A git checkout carries them as
  a submodule: run `git submodule update --init src/secp256k1` first.

`configure` has three SV2 modes:

| Flag | Behaviour |
|---|---|
| `--enable-sv2` | Build SV2. `configure` fails, naming what is missing, if either dependency is absent. |
| `--disable-sv2` | Never build SV2. |
| *(neither)* | Auto mode: build SV2 only if both dependencies are present, and **silently** build without it otherwise. |

Use `--enable-sv2` for a pool that should serve SV2, so a missing dependency fails the build
rather than producing a V1-only binary:

```sh
sudo apt-get install libsodium-dev
git submodule update --init src/secp256k1   # git checkouts only
./autogen.sh
./configure --enable-sv2
make -j"$(nproc)"
```

**Check the build.** The `configure` summary must say:

```text
  SV2 (Stratum V2).....: yes
```

When it says `no`, the next line names what is missing. You can also ask a built binary.
`-T` (`--testconfig`) parses a configuration, prints the resolved settings and exits without
starting the pool:

```sh
./src/ckpool -T -c cashstratum.conf -n cashstratum | grep sv2
```

`sv2_compiled = 1` means the binary has SV2. With an `sv2url` configured, the output also lists
each SV2 listen address as `type=sv2`, and shows the key paths and channel limits in effect.
**A binary built without SV2 ignores `sv2url` and the other SV2 keys without any warning**, so
check `sv2_compiled` rather than relying on the absence of errors.

`--enable-sv2-interop` adds a handshake interoperability test to `make check`; see
[Testing](#testing). A pool does not need it.

## Installer flags

Both installers build V1-only by default. Pass `--sv2` to build with SV2:

```sh
# Guided installer, from a checkout
bash install-cashstratum.sh --sv2

# Solo installer
sudo --preserve-env=CASHSTRATUM_RPC_PASSWORD \
  bash scripts/install-cashstratum-solo.sh --source-dir "$PWD" --user cashstratum \
  --rpc-url 127.0.0.1:8332 --rpc-user pool \
  --address 'bitcoincash:YOUR_VALID_CASHADDR' --no-start --sv2
```

With `--sv2`, each installer:

- needs the libsodium development files. The guided installer adds them to the package list it
  prints or installs, and stops on a remembered SV2 build if `pkg-config` cannot find them; the
  solo installer stops if `pkg-config` cannot find libsodium;
- fetches the `src/secp256k1` submodule when building a git checkout that lacks it, and stops if
  the sources are still missing;
- runs `./configure --enable-sv2` and refuses to install unless the summary reports
  `SV2 (Stratum V2).....: yes`;
- writes an empty marker file, `.sv2-build`, in the installation directory.

**The choice is remembered.** A later run without either flag sees `.sv2-build` and builds with
SV2 again, so an upgrade does not quietly drop it. It prints
`Previous install was built with Stratum V2; keeping it`. Pass `--disable-sv2` to build without
SV2 and remove the marker.

The installers build the SV2 code but do not turn it on. They write no `sv2url` and no key
paths, and the generated configuration still listens for V1 on port 3333 only. Add the SV2 keys
yourself, as described next. The proxy installer, `scripts/install-csproxy.sh`, is V1-only and
rejects SV2 pool URLs.

## Configuration

Add these keys to the instance's JSON configuration. Every key is optional except `sv2url`,
which is what turns SV2 on.

| Key | Type | Default | Meaning |
|---|---|---|---|
| `sv2url` | string, or array of strings | unset (SV2 off) | SV2 Mining Protocol listen address(es), `host:port`. A host with no port gets port **3336**. |
| `sv2_authority_key` | string (path) | `<socket dir>/sv2_authority.key` | Authority secret key file. Its public key is part of the miner URL. |
| `sv2_static_key` | string (path) | `<socket dir>/sv2_static.key` | Static (server) secret key file used in the Noise handshake. |
| `sv2_max_client_channels` | integer | 1024 | Most mining channels one SV2 connection may have open. |
| `sv2_max_source_channels` | integer | larger of `sv2_max_channels / 8` and `sv2_max_client_channels` | Most channels from one source address across all of its connections. |
| `sv2_max_channels` | integer | 4096 | Most SV2 channels on the whole pool. |
| `version_mask` | hex string | `"1fffe000"` | Shared with V1. For SV2, only zero versus non-zero matters; see below. |
| `sv2jdurl` | string, or array of strings | unset | Job Declaration listen address (default port 3337). Leave unset; see [What is supported](#what-is-supported). |

A channel limit of zero or less, or an absent key, means the default.

A minimal solo-mode example with persistent keys:

```json
{
  "btcd": [{ "url": "127.0.0.1:8332", "auth": "rpcuser", "pass": "rpcpassword", "notify": true }],
  "bchaddress": "bitcoincash:YOUR_VALID_CASHADDR",
  "serverurl": ["0.0.0.0:3333"],
  "sv2url": ["0.0.0.0:3336"],
  "sv2_authority_key": "/opt/cashstratum/sv2/sv2_authority.key",
  "sv2_static_key": "/opt/cashstratum/sv2/sv2_static.key",
  "logdir": "logs"
}
```

### `sv2url`

- Each entry is a listen address like `serverurl`. V1 and SV2 cannot share a port: the daemon
  exits at startup with `Listen port clash` if two listen addresses use the same port on
  overlapping hosts (the same host, or either one a wildcard such as `0.0.0.0`).
- `serverurl` is not required. A configuration with only `sv2url` serves SV2 only; with
  neither, the daemon falls back to a V1 listen on `0.0.0.0:3333`.
- **Ports above 4000 are highdiff ports, for SV2 as for V1.** Channels opened on such a port
  start from, and never go below, `highdiff` (default 1,000,000), unless the miner has a
  per-miner floor or a `+d=` difficulty (see [Share difficulty](#share-difficulty)), which
  replaces it, even when lower, exactly as in V1. Keep the SV2 port below 4000 unless that is
  what you want.

### Channel limits

An `Open*MiningChannel` request past any of the three limits gets an
`OpenMiningChannel.Error` with `channel-limit-reached`. A source is an IPv4 address, or the /64
of an IPv6 address. At startup a per-source limit below the per-connection limit is raised to
it, and a pool-wide limit below the per-source limit is raised to that, each with a warning.
Reaching the pool-wide limit is logged as a warning at most once a minute. Sizing guidance:
[Stratum V2 Channel Limits](../README-CASHSTRATUM.md#stratum-v2-channel-limits).

### `version_mask`

SV2 has no message for advertising a narrower version-rolling mask, so SV2 clients may roll all
BIP323 general-purpose bits, `0x1fffffe0`, and shares are checked against that mask. For SV2,
`version_mask` is therefore an on/off switch:

- **Non-zero (the default):** SV2 version rolling is on. Leave it this way. A configuration
  whose `version_mask` is neither the default nor `1fffffe0` logs a notice at startup that the
  value applies to V1 only.
- **Zero:** SV2 version rolling is off. A client whose `SetupConnection` sets
  `REQUIRES_VERSION_ROLLING` is refused with `unsupported-feature-flags`, and other clients are
  told `REQUIRES_FIXED_VERSION` in `SetupConnection.Success`. The SRI translator requires
  version rolling, so this locks it out.

`version_mask` is a JSON string of 1 to 8 hex digits, in any case, zero-padded on the left: `"0"`,
`"e000"` and `"1fffe000"` are all valid. A bare JSON `0` also means zero. Any other value, such as
a longer string, a non-hex character or another JSON number, logs an `Invalid version_mask`
warning that names the value, and the default `1fffe000` applies. To turn version rolling off,
write `"version_mask": "0"` (or `"00000000"`).

## Noise keys and the pool URL

Every SV2 connection is encrypted and authenticated with the Noise protocol. The pool holds
two secp256k1 secret keys:

- **Authority key.** Its public key is published to miners, who use it to verify the pool. It
  signs a certificate over the static key. **Changing it changes the pool URL for every miner.**
- **Static key.** Used in each handshake and certified by the authority key. Miners never see it
  directly, so replacing it does not change the pool URL.

### Generation

On first start with SV2 enabled, the daemon generates any missing key and writes it with mode
0600, refusing to overwrite an existing file. A key file is text: optional `#` comment lines,
then one line of 64 hex digits. The daemon re-dates the certificate automatically when it is
within a day of expiry, so a long-running pool needs no restart for it. Upgrade notes for the
certificate format: [Stratum V2 certificates](installation.md#stratum-v2-certificates).

### Use a persistent location

**The installers do this for you; a manual install must.** With `--sv2`,
`install-cashstratum.sh` and `scripts/install-cashstratum-solo.sh` set `sv2_authority_key` and
`sv2_static_key` to `sv2/` under the installation directory when those settings are absent, and
never change one you set. If you install by hand, set both explicitly, to a directory that
survives a reboot. The defaults sit in the socket directory, which is `/tmp/<name>/` unless `-s`
sets it. The service units and start scripts run with `-n cashstratum` and without `-s`, so the
default keys would be `/tmp/cashstratum/sv2_authority.key` and `/tmp/cashstratum/sv2_static.key`.
Anything that clears `/tmp` would then make the daemon generate a new authority key, and every
miner would have to be given the new URL.

Create the directory before the first start; the daemon creates the key files, not their
directory:

```sh
sudo install -d -m 700 -o cashstratum /opt/cashstratum/sv2
```

Requirements the daemon enforces on an existing key file:

- a regular file, not a symbolic link;
- owned by the user the daemon runs as;
- no group or other permission bits (mode 0600 or stricter).

If the daemon cannot **write** a new key (for example the directory is missing or not writable),
it logs `could not persist ... ephemeral this run` and uses a key held only in memory. The pool
URL then changes on every restart. If an existing key file cannot be **used** (wrong owner or
mode, a link, or no 64-hex-digit line), the daemon logs `SV2 Noise key init failed — SV2 clients
will be rejected` and refuses every SV2 connection. V1 keeps running in both cases.

### Backup

Back up both key files, and the authority key above all, the same way as other pool secrets.
Anyone with the authority secret key can impersonate the pool to SV2 miners. Restoring the
backed-up files to the configured paths before the next start keeps the same pool URL. To
rotate a key, stop the daemon, move the file away and start it again; a new key is generated.
Rotating the authority key changes the URL.

### Publishing the pool URL

SV2 miners connect to `stratum2+tcp://<host>:<port>/<authority public key>`, with the public key
in base58check. The daemon logs it at every start:

```text
SV2 authority URL path (stratum2+tcp://<host>:<port>/9b...)
```

Replace `<host>:<port>` with your public host name and SV2 port, and publish the result. The
line ends with `[new/ephemeral material]` when a key was generated during that start. Expect
that once, on the first start. Seeing it on a later start means the keys did not persist. The
same public key is logged in hex as `SV2 authority pubkey x-only hex: ...` for clients that ask
for that form. The authority public key is not secret.

## Firewall and port exposure

- Open only the SV2 mining port (`sv2url`, 3336 by default) to the miners who should reach it,
  alongside the V1 port. Do not expose a Job Declaration port; leave `sv2jdurl` unset.
- The SV2 port needs no privileged-port capability unless you choose a port below 1024; see
  [Binding privileged ports](installation.md#binding-privileged-ports).
- The daemon limits the cost of an exposed SV2 port without configuration:
  - **Handshakes:** at most 30 handshake starts per source per minute, and at most 256 in
    progress pool-wide. A connection over either limit is closed before any key exchange work
    and logged as `SV2 handshake rate-limited from <address>`. Many miners behind one NAT
    address share the per-source budget.
  - **Idle connections:** a connection that has not finished the Noise handshake within
    10 seconds, has not sent `SetupConnection` within 60 seconds, or has not opened a channel
    within 60 seconds of setup is closed.
  - **Frame size:** a decrypted mining frame larger than 1 MiB is dropped.
  - **Channels:** the [channel limits](#channel-limits) above.

## Share difficulty

Each SV2 channel has a difficulty floor: the pool's `mindiff`, `highdiff` on a highdiff port
(a port above 4000), or the miner's own per-miner floor or `+d=` difficulty (below). CashStratum applies the floor when it opens a channel, when the client
sends `UpdateChannel`, and on every vardiff change. **An SV2 client cannot get easier shares than
the floor.**

The client's `maximum_target` is applied after the floor and can only make the target harder: a
harder target wins, and an easier one never lowers the difficulty below the floor.

When a channel opens, its starting difficulty is `startdiff`, or, when the client sends a
non-zero `nominal_hash_rate`, the difficulty that gives about six shares a minute at that hash
rate. The floor and `maximum_target` then apply as above. Difficulties are whole numbers.

Vardiff then manages the channel from the shares it submits, as for V1, and the client is sent a
`SetTarget` on each change. An `UpdateChannel` is applied only when the difficulty it implies
differs from the current one by more than four times, so a translator's periodic updates do not
fight vardiff. A stricter `maximum_target` in an `UpdateChannel` always applies.

**Per-miner difficulty floors.** The V1 per-miner floors apply to SV2 channels too, taken from the
fields SV2 carries instead of the V1 subscribe and authorize:

- The `useragent_diff` table (or its built-in rental entries when the configuration has none) is
  matched, case-insensitively as a substring, against the `SetupConnection` `vendor`,
  `hardware_version`, `firmware` and `device_id`, joined with spaces.
- Otherwise `mindiff_overrides` is matched against the worker part of the `user_identity` (after
  the first `.` or `_`), never the address, as for V1. A `useragent_diff` match is a rental floor
  and skips `mindiff_overrides`.
- The floor is clamped to `[mindiff, maxdiff]`.
- On a highdiff port the per-miner floor **replaces** `highdiff`, even when lower, as in V1: with
  `highdiff` at 1,000,000 and a matching NiceHash floor of 500,000, the channel floats from
  500,000. With no per-miner floor, `highdiff` applies.
- Vardiff can bring the channel back down to its floor, never below it.
- SV2 has no `mining.suggest_difficulty`. A client can only ask for a harder target, through
  `maximum_target`.

### Setting a fixed difficulty (`+d=`)

SV2 has no password field, so the V1 `d=` has no place to go. Put it in the `user_identity`
instead, as a segment of its own: `+d=<N>` or `+diff=<N>`. **The token is optional.** One port
serves everyone: a miner without the token gets vardiff with the floors above, and a miner with
one gets a fixed difficulty, as with `d=` in a V1 password.

Examples:

- A native SV2 miner, in its `user_identity`: `bitcoincash:qq...addr.rig1+d=5000`
- An SRI translator, in the `user_identity` of its upstream configuration:

  ```toml
  user_identity = "bitcoincash:qq...addr.rig1+d=5000"
  ```

  The translator appends its own `.minerN` suffix, which the token survives:
  `addr.rig1+d=5000.miner1` is read as worker `rig1.miner1` at difficulty 5000.

How it is read:

- The segment ends at the next `.`, `_` or `+`, or at the end of the identity. A `.` followed by
  a digit doesn't end it: `+d=1.5` is one token. So a worker suffix that starts with a digit
  must not follow the token directly: `addr.w1+d=5000.1` asks for nothing, while
  `addr.w1.1+d=5000` is worker `w1.1` at difficulty 5000.
- It is removed before anything else reads the identity. The payout address check, the worker
  name, the stats and `mindiff_overrides` all see `addr.rig1`.
- The value follows the V1 password rules: lower-case `d=` or `diff=` and a whole positive number
  that fits. A valid `diff=` wins over `d=`.
- Anything else (`d=5k`, `d=0`, `D=5000`, `d=1.5`) is removed whole and ignored, and logged as
  `SV2 user ... ignored difficulty token`. The channel then uses vardiff.

What it does:

- **It pins the channel's difficulty**, exactly as `d=` pins a V1 client. Vardiff and the hashrate
  re-derivation on `UpdateChannel` never move it.
- It replaces any `useragent_diff`, `mindiff_overrides` or `highdiff` floor, even a lower one. A
  request below a rental floor is raised to it, and the result is clamped to `[mindiff, maxdiff]`.
  A value above 1e15, the largest channel difficulty, is capped there.
- The client's `maximum_target` still applies and can only make the difficulty harder. A stricter
  `maximum_target` in an `UpdateChannel` raises the pin; a later, easier one brings the channel
  back to exactly the pin, never below.

Without per-miner floors or a token, the floor is the same for every SV2 channel on a port, so
choose `mindiff` with your smallest SV2 miners in mind. For example, a miner hashing at 1 TH/s
finds a share at difficulty 500,000 about every 36 minutes.

`maxdiff`, when set, caps the channel's difficulty and wins over the floor, as it does for V1. A
`maxdiff` below `mindiff` (or below `highdiff` on a highdiff port) therefore holds SV2 channels at
`maxdiff`, the same as V1 clients.

## Payout identity

The `user_identity` in `OpenStandardMiningChannel` or `OpenExtendedMiningChannel` is read like a
V1 username: an account, optionally followed by `.` or `_` and a worker name. An identity that
is empty, starts with `.` or `_`, contains `/` or contains a control character is refused with
`invalid-username`.

**In solo mode (`-B`)** the account part must be a valid BCH address for the pool's network,
usually a CashAddr such as `bitcoincash:qq...`. P2PKH, P2SH and P2SH32 CashAddr addresses are
accepted, with or without the prefix, and legacy P2PKH and P2SH addresses also decode. The block
coinbase pays that address, less the configured pool fee, as for V1. One difference from V1:

- **No pool-address fallback.** V1 lets a plain username such as `rig01` mine to the pool's
  `bchaddress`. SV2 refuses any identity that is not a valid address, with `invalid-username`.

A mistyped address, for example one with a bad checksum, is refused the same way.

**In pool mode** the identity is used as the account name, as a V1 username is.

## Protocol extensions

Extension negotiation (extension type `0x0001`) is answered. After `SetupConnection.Success`, a
`RequestExtensions` message gets:

- `RequestExtensions.Success` listing the requested extensions the pool supports, or an empty
  list when it asks for none;
- `RequestExtensions.Error` when none of the requested extensions is supported, listing each of
  them as unsupported.

The Mining Protocol supports one optional extension, `0x0002`, described below. The Job
Declaration server supports none and refuses every request. A client that requires an extension
gets a definite answer rather than waiting for one. All other extension messages are discarded,
as the specification requires.

### Per-worker stats behind one channel (`0x0002`)

A proxy such as the SRI translator can combine many miners into one extended channel. Without
this extension the pool sees one worker for all of them. A client that negotiates `0x0002` adds
a `user_identity` field (a TLV) to each `SubmitSharesExtended`, naming the miner that found the
share. The pool then credits the share to the worker `<account>.<name>`, where `<account>` is
the channel's own worker name up to its first `.` or `_`, spelled as the channel spelled it, and
that worker shows in the user's stats like a V1 worker. A channel that opened as
`qq….translator-proxy` gets `qq….rig7`.

- **The name is a display name only.** It never creates a user, is never checked as an address
  and never changes a payout. A name that looks like another user's worker still becomes a worker
  of the channel's own user. Payouts, the coinbase and block credit follow the channel's
  `user_identity`, as before.
- **Difficulty stays per channel.** Vardiff, `mindiff`, the highdiff floor and a `+d=` pin apply
  to the channel as a whole. A `+d=` in a worker name is removed and has no effect.
- **Caps.** At most 64 names per channel become workers, and none once the user has 1024 workers
  of any kind, counting V1 workers and workers restored from its stats at startup. Past either cap, shares are credited to the channel's own worker, and the pool logs the
  cap once. The caps are fixed and have no configuration setting. A name becomes a worker only
  once a share for it is accepted.
- **Rejected names.** A name longer than 32 bytes, or with a byte outside printable ASCII, rejects
  the share with `invalid-user-identity`, as does a name a V1 worker name may not have, such as
  one starting with `.` or `_` or containing `/`. An empty name, or no name, credits the channel's
  own worker.
- **Only after negotiation.** A client that never asked for `0x0002` is unaffected: anything after
  its share fields is ignored, as the specification requires.
- Rejected shares are counted against the channel's own worker. A share refused with
  `invalid-user-identity` is refused before it is accounted, so it is not counted as a reject.
- The user's `workers` count is its connected sessions, so named workers are not in it; they
  show in its `worker` list.

To use it with translator v0.9.2, set both `supported_extensions = [2]` and
`required_extensions = [2]`. The translator asks for extensions only when it requires them. The
names are most useful with `aggregate_channels = true`, where every V1 miner shares one channel;
the end-to-end test runs with one channel per miner. It then sends the part of each V1 miner's username after the first
`.` (the whole username if there is none), cut to 32 bytes. A V1 miner authorising as
`<address>.rig7` therefore shows as worker `<address>.rig7`, where `<address>` is the translator's
`user_identity`.

## Connecting miners

Every client needs three things from you: the pool host and SV2 port, the authority public key
(or the full `stratum2+tcp://host:port/<key>` URL), and a `user_identity`. In solo mode that is
the miner's BCH address, optionally with a worker suffix.

### SV2 firmware (AxeOS on Bitaxe and similar)

Firmware with SV2 support connects directly and opens an extended channel. In its pool settings,
choose Stratum V2 where offered, then enter the host, the SV2 port, the authority public key and
the user (the BCH address). Where those fields are depends on the firmware and its version, so
check its documentation. On the pool side, check for `SV2 SetupConnection ok` and an
`SV2 session ... authorised=1` line for the address (see [Monitoring and logs](#monitoring-and-logs)).

Small devices are held at `mindiff` like any SV2 client; see [Share difficulty](#share-difficulty).

### V1 miners through the SRI translator

The Stratum Reference Implementation (SRI) translator accepts V1 miners on one side and connects
to the pool over SV2 on the other. CashStratum's end-to-end test runs translator v0.9.2 from the
`stratum-mining/sv2-apps` release `miner-apps-x86_64-unknown-linux-musl.tar.gz`. The
configuration below is the one the test uses, with the listen address, port, hash rate and
upstream changed for a real pool:

```toml
downstream_address = "127.0.0.1"
downstream_port = 34255
max_supported_version = 2
min_supported_version = 2
downstream_extranonce2_size = 4
verify_payout = false
aggregate_channels = false
supported_extensions = []

[downstream_difficulty_config]
min_individual_miner_hashrate = 10000000000000.0
shares_per_minute = 6.0
enable_vardiff = false
job_keepalive_interval_secs = 60

[[upstreams]]
address = "pool.example.com"
port = 3336
authority_pubkey = "<authority public key from the pool log>"
user_identity = "bitcoincash:YOUR_VALID_CASHADDR"
```

- **`verify_payout = false`.** The translator's own coinbase payout check is written for Bitcoin
  outputs and does not parse CashAddr, so turn it off for BCH. CashStratum builds the coinbase
  itself and pays the `user_identity` address, which the end-to-end test checks on every block
  it mines.
- **`aggregate_channels = false`** opens one channel per V1 miner, so each one is a separate
  worker on the pool and counts towards `sv2_max_client_channels`. With `true` the translator
  combines its miners into one channel.
- The translator opens extended channels and requires version rolling, so keep `version_mask`
  non-zero.
- Point the V1 miners at the translator's `downstream_address:downstream_port`. The test binds
  to loopback; set `downstream_address` to an interface your miners can reach.
- `min_individual_miner_hashrate` sets the hash rate the translator reports, and so the starting
  difficulty, subject to `mindiff` on the pool.

## Monitoring and logs

The daemon log is `<logdir>/<name>.log`, for example `logs/cashstratum.log`. Lines to look for:

| Log line | Meaning |
|---|---|
| `SV2 mining listen enabled on <host:port>` | `sv2url` was accepted at startup. Logged once the log file is open, so it is in the log file and on the console. A config test (`-T`) stops before that point and shows the `Configured serverurl` line below instead. |
| `Configured serverurl[N]: <host:port> (SV2 mining)` | The SV2 listen address in the final list. Printed while the config is read, before the log file is open, so it appears on the console (or the journal) and in `-T` output, not in the log file. |
| `SV2 Noise server keys ready (auth=... static=...)` | Keys loaded or generated; SV2 is serving. |
| `SV2 authority URL path (stratum2+tcp://<host>:<port>/...)` | The pool URL to publish. |
| `SV2 SetupConnection ok client N vendor=...` | A client completed setup. |
| `SV2 session instance N user <identity> authorised=1 diff=D` | A channel opened for that identity. |
| `SV2 UpdateChannel ch=... diff=... (was ...)` | A client update changed the difficulty. |
| `Block N solved by <worker> accepted on SV2/JD` | A block was found on SV2 work. |
| `SV2/JD block submit rejected/error height N ...` | The node rejected a block from SV2 work. |
| `SV2 solo reject invalid address user <identity>` | A solo identity that is not a valid address was refused. |
| `SV2 handshake rate-limited from <address>` | A source passed the handshake limits. |
| `Reaping client id N <address> idle without ... for S seconds` | An idle limit closed a connection. |
| `SV2 pool-wide channel limit sv2_max_channels N reached` | New channels are being refused. |

Share accepts and rejects (`SV2 accepted instance ...`, `SV2 reject instance ...
difficulty-too-low ...`) and per-connection channel refusals are logged at info level, which
needs `-l 6` or higher.

**Status file.** Each status interval the daemon rewrites `<logdir>/pool/pool.status`, which
includes a line like
`{"clients":2,"channels":5,"jdclients":0}`, and logs that line with an `SV2:` prefix: connected SV2 clients, open channels, and Job Declaration clients (0 while
`sv2jdurl` is unset).

**Operator API and `cashtop`.** Block finds on SV2 are parsed from the `accepted on SV2/JD`
line, and each found block's record carries `"protocol": "SV2"` or `"SV1"`. The API has no SV2
client or channel counters; use the status line above.

**Disconnect reasons.** The connector records two SV2-specific reasons when it closes a
connection:

- `sv2_proto`: the peer sent something the Noise layer or the SV2 framing could not accept, such
  as a failed handshake, a frame that fails decryption, or data past the receive limit. It is
  logged as `SV2 client N protocol/crypto error, dropping`.
- `sv2_encrypt`: encrypting an outgoing frame for the client failed. It is logged at info level
  as `SV2 encrypt failed client N on sender shard, dropping`.

Each channel on an SV2 connection is a separate stratifier session, and each logs its own
`Dropped client sv2:<connection>:<channel> ... reason=<reason>` line. The worker's `disconnects`
and `lastdisconnectreason` in the per-user stats record the same reason.

- It is the reason the connection was dropped for: `sv2_proto` or `sv2_encrypt` above, `peer_eof`
  or `peer_reset` when the miner goes away, and so on. A reason recorded first, such as
  `invalid_shares`, takes precedence.
- An idle channel closed by the pool shows `idle_drop`.
- A channel the miner closes itself with `CloseChannel` shows `other`.
- A pool-wide `dropall` shows `dropall` and is not counted as a disconnect.

## Troubleshooting

| Symptom | Likely cause and fix |
|---|---|
| No `SV2 mining listen enabled` line in the log file | The binary has no SV2 (`-T` shows `sv2_compiled = 0`): rebuild with `--enable-sv2`. Or the instance runs in proxy, user proxy, node or redirector mode, which logs `Ignoring sv2url`. |
| `configure` summary says `SV2 (Stratum V2).....: no` | Install libsodium development files, or fetch `src/secp256k1` with `git submodule update --init src/secp256k1`. Use `--enable-sv2` so this fails loudly. |
| Startup exits with `Listen port clash` | `sv2url` uses the same port as a `serverurl` or another listen address. Pick distinct ports. |
| Pool URL changes after a restart | The keys did not persist: they are under `/tmp`, or the key directory is missing or not writable. Look for `ephemeral this run` and `[new/ephemeral material]`. Set persistent key paths; the installers' `--sv2` option does this, so check the conf if you set up by hand. |
| `SV2 Noise key init failed — SV2 clients will be rejected` | A key file exists but cannot be used. Check the earlier `SV2 key file ...` error: it must be a regular file owned by the daemon user, mode 0600, containing one 64-hex-digit line. |
| Client reports a handshake or authority error | The miner has the wrong authority public key, or the keys changed. Copy the key from the latest `SV2 authority URL path` line. |
| `unsupported-feature-flags` at setup | `version_mask` is zero and the client requires version rolling. Restore a non-zero `version_mask`. A client that sets `REQUIRES_WORK_SELECTION` (Job Declaration) is also refused this way. |
| `version_mask` set to zero but clients still roll | Check the log for an `Invalid version_mask` warning: a value that is not 1 to 8 hex digits (or a number other than `0`) falls back to the default `1fffe000`. Write `"version_mask": "0"` (or `"00000000"`). |
| `invalid-username` on channel open | In solo mode, the identity is not a valid BCH address for this network: a typo, a plain username or the wrong network prefix. |
| `unauthorized-worker` on channel open | In pool mode, the account was refused (for example, the user limit was reached). |
| `unsupported-min-extranonce-size` | The client asked for more extranonce space than `nonce2length` provides. |
| `unsupported-channel-flags` | The client required standard jobs at setup, then asked for an extended channel. |
| `channel-limit-reached` | A channel limit was hit, or too many channel opens are waiting on address checks. Raise the [channel limits](#channel-limits) or reduce channels per connection. |
| Few or no shares from a small miner | Its difficulty is held at `mindiff`, `highdiff` on a port above 4000, or its per-miner floor or `+d=`. See [Share difficulty](#share-difficulty). |
| Connections closed after 10 or 60 seconds | The client stalled in the handshake, before `SetupConnection`, or before opening a channel. Check the `Reaping client id ...` line for which step. |

## Testing

**Unit tests.** On a build configured with `--enable-sv2`, `make -C test check` adds the SV2
unit tests: the codec and a decode fuzzer, the Noise handshake, the authority-key encoding, the
handshake limits and idle timeouts, coinbase and transaction handling, channel groups,
standard-channel merkle roots, and the Job Declaration retention and client session tests.

**Interop test.** `./configure --enable-sv2 --enable-sv2-interop` adds a test that completes the
Noise handshake against an initiator built on the Stratum Reference Implementation's `noise_sv2`
crate. It needs `cargo` and network access to fetch crates; without `cargo` it reports SKIP. See
[testing/README.md](../testing/README.md#stratum-v2-interop-proof).

**End-to-end test.** `testing/sv2-regtest-e2e.sh` mines real BCH regtest blocks through SV2:

```text
testing/minerd (V1 CPU miner) -> SRI translator v0.9.2 -> CashStratum -B (sv2url) -> BCHN regtest
```

It checks that the daemon starts SV2 and completes `SetupConnection`, that the translator gets
`SubmitShares.Success`, and that each block's coinbase pays the `user_identity` CashAddr with
the configured fee split. It also opens a standard channel with the in-tree client
`test/sv2_miner` and checks the refusals `invalid-username` (bad-checksum CashAddr),
`unsupported-min-extranonce-size`, and `unsupported-feature-flags` against a second daemon with
`version_mask` `00000000`. It also runs a translator that requires extension `0x0002` and
checks that the shares of its V1 miner are credited to that miner's
worker in the pool's user stats. Raw `test/sv2_miner` clients then check that a `user_identity`
TLV is ignored without negotiation, and that one over 32 bytes is refused once it is
negotiated.

Requirements: Linux on x86_64; `bitcoind` and `bitcoin-cli` from Bitcoin Cash Node on `PATH`;
`jq`, `tar`, `sha256sum`, and `curl` (or a local copy of the translator tarball); and a tree
built with `./configure --enable-sv2 && make`. The script downloads the pinned translator and
verifies its sha256 before running it. The verified tarball is cached in `SV2_TRANSLATOR_CACHE`
(default `~/.cache/cashstratum-sv2`) and its sha256 is checked again on every use, so only the
first run downloads it.

```sh
./configure --enable-sv2 && make -j"$(nproc)"
PATH="$HOME/bchn/bin:$PATH" ./testing/sv2-regtest-e2e.sh
```

Profiles, set with `SV2_E2E_PROFILE`:

| Profile | What runs |
|---|---|
| `full` (default) | Every scenario: two translator blocks (the second after an external tip change), the standard-channel leg, and the refusals. |
| `hosted` | For 2-core CI runners: one translator block, then the refusals. The tip-change block and the standard-channel leg are skipped. |

Every SV2 share in this test is also a regtest block: channel difficulty never goes below 1,
which already meets the regtest network difficulty. Each block therefore costs about 2^32
hashes, which takes minutes on a small machine. That is what the `hosted` profile accounts for.

Other environment variables:

| Variable | Meaning |
|---|---|
| `SV2_TRANSLATOR_CACHE` | Directory that keeps the verified translator tarball between runs. Default `${XDG_CACHE_HOME:-$HOME/.cache}/cashstratum-sv2`; with no usable directory the tarball is not cached. |
| `SV2_E2E_PORT`, `SV2_E2E_PORT_FIXED` | Listen ports of the two SV2 daemons (defaults 3346 and 3347). The script refuses a port above 4000, because the daemon treats those as highdiff ports. |
| `SV2_TRANSLATOR_TARBALL` | Path to a local copy of the translator tarball, still sha256-checked; skips the download. |
| `E2E_MINE_TIMEOUT` | Ceiling in seconds for finding a block. Scaled to the core count by default. |
| `E2E_STD_TIMEOUT` | Ceiling in seconds for the standard-channel client's share. |
| `E2E_STANDARD_CHANNEL` | `1` runs the standard-channel leg, `0` skips it. By default it runs only where the CPU has SHA extensions (`sha_ni`). |
| `E2E_HOSTED_BLOCK_TIMEOUT` | `hosted` only: ceiling in seconds for the block wait (default 2100). |
| `SV2_E2E_PORT`, `SV2_E2E_PORT_FIXED`, `SV2_E2E_RPC_PORT`, `SV2_E2E_P2P_PORT` | Loopback ports for the two daemons and the regtest node. |

Exit status: 0 when every check passed, 1 when a check failed, 2 when a prerequisite is missing
(nothing was started).

**CI.** The pull-request gate builds with `--enable-sv2` and runs `make -C test check` on a
GitHub-hosted runner, as the `sv2-build` job, which also checks that the bundled `secp256k1`
sources are complete. The `sv2-e2e` job runs the end-to-end test in the `hosted` profile on a
GitHub-hosted runner. The `cashstratum/dev` self-hosted gate runs the `full` profile.

## Known limitations

- **Job Declaration** is not supported for production on BCH; see
  [What is supported](#what-is-supported).
- **No pool-address fallback** for plain usernames in solo mode over SV2.
- **`version_mask` is on or off for SV2.** Clients that roll may use all bits in `0x1fffffe0`.
- **One optional SV2 extension**, `0x0002` (worker-specific hashrate tracking), and only on the
  Mining Protocol.
- **No SV2 counters in the operator API**; the pool status line carries client and channel
  counts.
- **The installers do not add `sv2url`.** With `--sv2` they build SV2 and point `sv2_authority_key`
  and `sv2_static_key` at a persistent `sv2/` directory under the install directory, but the SV2
  listen address (`sv2url`) and any firewall rule for its port are added by hand.
- **The proxy installer and csproxy are V1-only** towards their upstream pools.
