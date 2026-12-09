# Log injection: forged block lines

Fixed in CashStratum 1.10.1.

## Summary

Before 1.10.1, a mining client could write forged lines into the pool log. The pool logged the
user agent a client sent in `mining.subscribe`. A user agent holding a newline, or one padded
past the logger's line length, could produce a line that looked like a real pool message, for
example a fake "Solved and confirmed block" line.

The pool itself was never fooled. Block submission, share accounting and coinbase payouts do not
read the log. The risk is to everything else that reads the log as a record of what happened:
dashboards, round trackers, payout systems, proof collections and alerting.

An attempt was observed against a production deployment; no funds moved, and round state self-healed.

1.10.1 fixes the pool, the API and `cashtop`. Every pool should upgrade, and
any pool built on CKPool should check its own log readers.

## Threat model

The attacker is anyone who can open a stratum connection. No account, no hashrate and no valid
share are needed. The user agent is read before authorisation.

The target is any program that treats log text as trusted:

- dashboards and terminal views that announce found blocks;
- round trackers that use "block found" lines as round boundaries;
- payout systems that ingest rounds or blocks from the log;
- scripts that collect block proofs from logs;
- alerting and webhooks that fire on log patterns.

The pool's own consensus-relevant work is not the target. A forged line cannot create a block,
change a coinbase or credit a share.

## How the forgery works

### Route 1: a control byte in the user agent

When a client's user agent matches a rental pattern in `useragent_diff` (for example
`nicehash`), the pool logs a NOTICE that quotes the user agent. The user agent was logged as
sent. A user agent of the form `nicehash`, newline, then a fake stamped line, produced this
(shape only, every value is a placeholder):

```
[2030-01-01 12:00:00.500] useragent_diff pattern 'nicehash' matched useragent 'nicehash
[2030-01-01 12:00:00.100] Solved and confirmed block 900000 by bitcoincash:qEXAMPLEADDRESS.probe on SV1
' for client 7, applied difficulty 500000
```

The middle line was written by the attacker. To a line-based reader it is a normal message.
A carriage return or other control byte could be used the same way.

### Route 2: the 510-byte split

This route needs no control byte. The logger used to split any message longer than 510 bytes
into several lines, each with the same stamp. A user agent padded to the right length made a
later chunk begin with attacker text, right after a real stamp:

```
[2030-01-01 12:00:00.500] useragent_diff pattern 'nicehash' matched useragent 'nicehashxxxx...xxxx
[2030-01-01 12:00:00.500] Solved and confirmed block 900000 by bitcoincash:qEXAMPLEADDRESS.probe on SV1
[2030-01-01 12:00:00.500] ' for client 7, applied difficulty 500000
```

## Tells

A forged solve line shows one or more of these:

- Its stamp is earlier than the stamp of the line before it (route 1).
- The line before it ends inside an open `useragent '` quote, with no closing `' for client`.
- The line after it is a continuation that starts with `' for client N, applied difficulty`,
  with or without a stamp.
- No `Submitting block data!` and no `BLOCK ACCEPTED!` line comes before it, and no block hash
  or ZMQ block notification follows for that height.
- The finder address or worker name looks crafted, or is not a miner the pool knows.
- The height is above the chain tip at that time, or the block at that height was found by
  another pool and its coinbase does not pay this pool.

## What an attacker could gain

Nothing on chain. The damage is to whatever trusts the log:

- **Fake announcements.** Block-found messages, celebrations in a dashboard, and block webhooks
  for a block that does not exist or is not the pool's.
- **Round freeze and reset.** A PROP round tracker that took round boundaries from the log froze
  a fake round and started a new live round. If payouts were computed from those rounds, payout
  weight shifted between miners.
- **Proof pollution.** Scripts that collect block proofs from logs could record a block the pool
  never found.
- **Payout ingestion denial of service.** A payout system that waits on a forged round, or
  rejects it, can stall.
- **Noise.** Junk worker accounts and log noise that hide real events.

Payout systems that only ingest rounds after the chain settles them are much harder to move this
way: a forged height never settles as the pool's block.

## What 1.10.1 changes

### Pool

- Client strings are stored as printable ASCII and capped at 128 bytes. This covers the V1 user
  agent, and the SV2 `SetupConnection` vendor, hardware version, firmware and device id on the
  mining and Job Declaration servers. Every other byte becomes `?`.
- The logger replaces every control byte other than tab, and DEL, with `?` in every message,
  whatever its source.
- Each message is written as one line. The 510-byte split is gone.
- Worker names holding a control character were already refused, and still are.

### Connection log lines

1.10.1 logs where each connection comes from, so a connection that sends hostile strings can be
traced and blocked. Each is one NOTICE line after the usual `[YYYY-MM-DD HH:MM:SS.mmm] ` stamp:

```
Client <id> subscribed from <ip>:<port> useragent '<user agent>'
SV2 client <id> connected from <ip>:<port> vendor '<vendor>' firmware '<firmware>'
Authorised client <id> <ip> worker <worker> as user <user> with diff <diff>
```

- An IPv6 address is written in brackets: `[2001:db8::1]:3333`.
- A port of 0 means the pool does not know it, for a client relayed by a passthrough that did not
  send one.
- The quoted strings are printable ASCII, at most 128 bytes, with any other byte shown as `?`.
  They may hold spaces and quotes, so parse the address from the start of the line, for example
  with `^\[[^]]+\] (?:SV2 client|Client) ([0-9]+) (?:subscribed|connected) from (\S+):([0-9]+) `.
- The authorise line has no port; match it to the connection by its client id.

### API and cashtop

- The API's block notifier and `/find-block` match a block line only when it opens the message,
  right after the stamp. Text quoted inside another message no longer matches.
- Strings from logs and from daemon JSON have control and escape sequences stripped before they
  are displayed by `cashtop` or written as JSON, block webhooks included.
- A forged line that begins with its own stamp still looks like a solve line to any log reader.
  1.10.1 stops the pool from writing one, but older logs may hold them, and a log reader cannot
  tell a real solve from a forgery by text alone. **Anything that acts on log lines (dashboards,
  notifiers, payout or round systems) must verify the block on chain before acting.**

### Published proofs

The block proofs under `docs/proofs/` are collected from the log, and the collector now refuses
a solve line that:

- is not a whole message;
- has no `BLOCK ACCEPTED!` before it;
- is out of stamp order or continues a split line;
- names a block whose coinbase lacks the pool's tag.

## Upgrade notes

- The stratum server changed. Rebuild and restart the pool.
- Nothing in a conf needs to change.
- Webhook consumers: treat a `pool.block` event as a claim, and confirm the height and the
  coinbase on chain before recording a block or telling anyone about it.
- Older logs may still contain split lines. `cashtop` and `monitor.sh` still rejoin them.
- The PROP round API, `cashtop` and the block notifier still take solve lines from the log. A
  1.10.1 pool cannot write a forged one, but an older log can hold them. Before pointing these
  tools at older logs, check them with the recipe in the checklist below.

## How any pool should defend

This applies to any pool that writes client data to a log, and especially to other CKPool forks,
which share the same logger and the same habit of quoting client strings.

1. **Sanitise at ingestion.** Treat every client string as hostile. Reduce it to printable ASCII
   and cap its length when it is received, not when it is printed.
2. **Filter in the logger too.** Replace control bytes in every message, whatever the source.
   Sanitising at each call site will miss one.
3. **One message per line.** Never split a message into lines that each carry a fresh stamp.
4. **Never derive rounds or money from log text.** Use the node, the share database or the pool's
   own state. A log is for humans.
5. **Verify against the chain before acting.** Before a block event moves a round, a payout, a
   webhook or a proof, check the height and hash on the node and check that the coinbase pays the
   pool or carries its signature.
6. **Alert on solve lines that are unknown or not yours.** A solve line with no matching block on
   chain, or a block whose coinbase is not the pool's, is a signal worth a page.

## Operator checklist

1. Upgrade to 1.10.1 or later, rebuild, and restart the pool.
2. For a PROP pool, check that the conf sets `btcsig` or `pooladdress` (with the PROP fee), and
   that the API has node RPC access. Check that the API start-up output and status show no
   warning about it.
3. Search old logs for the tells. Save this as `find-forged-solves.awk`:

   ```awk
   # Flags "Solved and confirmed block" lines that show the forgery tells.
   function stamp(s) { return (s ~ /^\[[0-9-]+ [0-9:.]+\] /) ? substr(s, 2, index(s, "]") - 2) : "" }
   function body(s)  { return (stamp(s) != "") ? substr(s, index(s, "]") + 2) : s }
   function check(   why) {
     if (body(cur) !~ /^Solved and confirmed block/) return
     why = ""
     if (prev ~ /matched useragent \047/ && prev !~ /\047 for client /) why = why " open-quote-before"
     if (body(nxt) ~ /^\047 for client /) why = why " continuation-after"
     if (stamp(cur) != "" && last != "" && stamp(cur) < last) why = why " stamp-goes-back"
     if (why != "") printf "%s:%d: SUSPECT (%s)\n  %s\n", FILENAME, curnr, substr(why, 2), cur
   }
   function advance() { if (stamp(cur) != "") last = stamp(cur); prev = cur }
   FNR == 1 && NR > 1 { nxt = ""; check(); have = 0; prev = ""; last = "" }
   {
     if (have) { nxt = $0; check(); advance() }
     cur = $0; curnr = FNR; have = 1
   }
   END { nxt = ""; if (have) check() }
   ```

   Run it with any POSIX awk:

   ```sh
   awk -f find-forged-solves.awk /path/to/logs/*.log
   gzip -dc /path/to/logs/*.log.gz | awk -f find-forged-solves.awk
   ```

   It prints each suspect line with the tells it shows. No output means no suspect line was
   found. A clean result does not prove a block is real; step 4 does.
4. For every block the logs report, including clean ones, look up the height and hash on a node
   or a block explorer. Check that the coinbase pays your pool address or carries your coinbase
   signature.
5. Treat block events taken from logs as untrusted everywhere: webhooks, dashboards, round
   trackers and payout tools. Act on them only after the check in step 4.
