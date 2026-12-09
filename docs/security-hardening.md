# CashStratum security hardening

This follow-up checks the historical findings in `SECURITY-share-inflation.md`
and an earlier comparison against other BCH pool forks against the current
source. These changes ship in CashStratum 1.2.1; this document does not certify
any running deployment.

See also [Log injection: forged block lines](security/log-injection.md), fixed in 1.10.1.

## Findings and changes

| Area | Finding | Result |
| --- | --- | --- |
| Share acceptance | Historical pool-minimum acceptance inflated assigned-difficulty credit | The original assigned-difficulty check was already present and is preserved. |
| Difficulty requests | Suggestions and rental defaults could exceed `maxdiff`; password parsing accepted partial numbers and embedded `diff=` | Enforce configured bounds and complete numeric password tokens. |
| Share accounting | Rejected SV2 submissions and repeated stale SV1 submissions could affect rate estimates | Separate eligible rate credit from rejection and upstream forwarding. Preserve block detection and accepted latency-grace work. |
| Share logs | Writing by filename truncated the file despite an open append stream | Write through the append stream and check write/close failures. |
| Client framing | Parsing beyond a newline could accept malformed frames or dispatch a request twice | Parse exactly one complete frame, handle EOF, and preserve allocations on resize failure. |
| Node recovery | Earlier synchronous reconnect issue | The existing asynchronous reconnect fix is preserved. |
| Block notifications | Notification mode lacked an independent tip-polling fallback | Add a five-second RPC backstop, bounded ZMQ polling, and failed-socket recovery. |
| Large BCH templates | A 65,535-transaction cap silently discarded transactions | Use heap-backed merkle construction and 32-level branches across template and proxy paths. Reject malformed templates instead of substituting empty work. |
| Proxy branches | Existing length/count checks prevented overflow, but hexadecimal validation was incomplete | Validate branch encoding and use the common branch capacity. |
| Coinbase flags | Earlier unbounded auxiliary flags | Existing parser and builder limits are preserved. |
| Payout scripts | Startup and remote-user conversion results were unchecked | Refuse empty payout scripts before starting mining work or registering an address-based remote user. |
| Chain detection | RPC failure or an unknown chain silently selected mainnet | Retry without selecting a CashAddr network until a supported chain is identified. |

## Regression coverage

- Compiled production-function harnesses exercise difficulty parsing, stale and
  rejected-share accounting, append preservation, socket framing, network
  selection, and notification failure/recovery paths.
- The C merkle test compares reconstructed coinbase branches against independently
  calculated full trees, including 65,535, 65,536 and 300,000 transactions.
- The BCH regtest harness covers real block construction and payouts, share
  rejection, password requests, overrides and difficulty suggestions.

## Stratum V2 deployments

These apply only to an instance built with `--enable-sv2` and configured with `sv2url`. The
full guide is [Stratum V2](sv2.md).

**Key custody.**

- The authority secret key proves the pool's identity to SV2 miners: anyone holding it can
  impersonate the pool. Its public key is part of every miner's URL.
- Set `sv2_authority_key` and `sv2_static_key` to files in a directory that survives a reboot and
  that only the daemon's user can enter. The defaults sit in the socket directory, which is under
  `/tmp` unless `-s` sets it, so a cleared `/tmp` would replace the keys and change the pool URL.
- The daemon creates missing keys with mode 0600 and never overwrites an existing file. It
  refuses to use a key file that is a symbolic link, is owned by another user, or has any group
  or other permission bit. It also refuses to start when the socket directory is writable by
  other users. With an unusable key, the daemon refuses SV2 connections and keeps serving V1.
- Back up both key files with your other pool secrets, and keep them out of logs and shared
  storage. The daemon logs only the public key.

**The SV2 port.**

- Expose only the SV2 mining port (`sv2url`, 3336 by default), and only to the miners that
  need it. Leave `sv2jdurl` unset. Job Declaration is not supported on BCH and should have
  no listening port.
- Every connection must complete a Noise handshake before any mining message is read. The
  daemon allows at most 30 handshake starts per source address per minute and 256 handshakes in
  progress at once. It closes connections that stall in the handshake (10 seconds), before setup
  (60 seconds), or before opening a channel (60 seconds), and drops decrypted mining frames
  over 1 MiB.
- A port above 4000 is a highdiff port for SV2 as for V1.
- SV2 channel difficulty never goes below `mindiff` (unless `maxdiff` is set lower), and a client's `max_target` can only raise
  it.

**Channel cap.** One authenticated connection can open many channels, and each channel is a
stratifier session that receives every new job. Three limits bound this: `sv2_max_client_channels`
per connection (default 1024), `sv2_max_source_channels` per source address, where an IPv6
source is its /64 (by default the larger of `sv2_max_channels / 8` and the per-connection
limit), and `sv2_max_channels` for the whole pool (default 4096). A request past any limit is
refused with `channel-limit-reached`. Channel opens waiting on address validation are bounded
too: per source by the per-connection limit, and at 4096 pool-wide. There is deliberately no per-account limit: nothing proves who owns an account, so
such a limit would let anyone use up someone else's channels. Keep `sv2_max_channels` several
times the per-connection limit so a few busy translators cannot lock out other SV2 miners.

CashStratum remains the product name. Existing compatibility binary/library names
and CKPool authorship and licensing remain intact.
