#!/usr/bin/env bash
#
# regtest-e2e.sh -- End-to-end regtest gate for bch-address-mining.
#
# End-to-end regtest verification of ckpool's solo (`-B`) per-address payout
# feature: spins up a throwaway BCHN `bitcoind -regtest` node, builds and
# starts `src/ckpool -B` against it, drives seven auth/payout scenarios with
# the bundled `testing/minerd` CPU miner (plus a couple of raw stratum
# JSON-RPC probes for cases minerd can't observe), and asserts every
# coinbase / auth outcome against the plan's acceptance matrix.
#
# WHY THIS MUST RUN ON LINUX, NOT ON THE AUTHORING MACHINE:
#   - src/ckpool links directly against <sys/epoll.h> (src/libckpool.c) --
#     it does not build on macOS/BSD.
#   - testing/minerd is a pre-compiled 64-bit Linux ELF binary.
#   - There is no BCH node or Docker available on the authoring machine.
# This script is therefore written, reviewed and lint-checked (`bash -n`)
# on macOS but only ever *executed* on the Ubuntu pool server. Build it
# there with `./autogen.sh && ./configure && make` before running.
#
# Design notes / known deviations worth flagging when reading logs:
#   - The plan text says "grep ckpool log for the explicit error" for the
#     typo'd-address rejection (scenario 5). Reading stratifier.c shows the
#     explicit "Invalid BCH address (...)" string is only ever sent to the
#     client over the stratum wire (client.show_message / the authorize
#     response's "error" field, stratifier.c:5750, send_auth_failure at
#     stratifier.c:7245-7248) -- LOGDEBUG only logs the message *type*
#     ("Sending stratum message authresult"), never its JSON body. So this
#     script captures the explicit error text with a raw stratum JSON-RPC
#     probe (stratum_probe(), scenario 5) rather than a log grep, and
#     additionally greps the log for the generic
#     "failed to authorise as user" line plus the absence of any
#     "Failed over" line, which the plan's Acceptance section separately
#     requires and which genuinely does land in the log.
#
# Usage: ./testing/regtest-e2e.sh [--daemonise-only]
#   --daemonise-only runs only scenario 25 (the -D start), which needs no
#   bitcoind, minerd or python3.
# Exit code: 0 if every assertion passed, 1 if any FAILed, 2 on missing
# prerequisites (nothing was started).

set -euo pipefail

# ---------------------------------------------------------------------------
# Paths / constants
# ---------------------------------------------------------------------------
SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
CKPOOL_BIN="$REPO_ROOT/src/ckpool"
CKPMSG_BIN="$REPO_ROOT/src/ckpmsg"
MINERD_BIN="$SCRIPT_DIR/minerd"

# Block-finding ceiling for mine_block_as(). Regtest difficulty is 1.0, so this
# is purely a question of CPU hash rate, and the old fixed 90s made the gate
# flaky on CI-grade hardware: a 36-core box scored 31/35 while a 4-core GitHub
# runner scored 13/20 on the SAME commit -- scenarios timing out, not failing.
# The poll loop breaks the moment the height increases, so a
# generous ceiling costs fast hardware nothing and only buys slow hardware the
# time it needs. Scales with core count: ~2 min on 36 cores, ~11 min on 4.
# Override with E2E_MINE_TIMEOUT to pin it explicitly.
E2E_CORES=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
E2E_MINE_TIMEOUT_SCALED=$(( 60 + 2400 / E2E_CORES ))
# Floor it. Scaling by core count alone gives the FASTEST machine the TIGHTEST
# ceiling, which is backwards: the poll loop breaks the instant a block lands,
# so a generous ceiling costs a fast box nothing and a tight one just invites
# flakes when that box happens to be busy -- a loaded 36-core host timed out at
# the 126s its core count implied. Generous everywhere, more generous when slow.
E2E_MINE_TIMEOUT="${E2E_MINE_TIMEOUT:-$(( E2E_MINE_TIMEOUT_SCALED > 300 ? E2E_MINE_TIMEOUT_SCALED : 300 ))}"

RPC_PORT=18543
P2P_PORT=18544
# NOTE: ckpool treats EVERY stratum port above 4000 as a "highdiff" port
# (src/connector.c: "All high port servers are treated as highdiff ports"),
# which overrides startdiff/mindiff and hands each client ckp->highdiff --
# 1000000 by default. At CPU-miner hash rates that is roughly a share every
# few months, so every mining scenario times out with no shares at all while
# the pool looks perfectly healthy. The conf below pins highdiff: 1 to keep
# this port usable for regtest; do not remove it without also moving
# STRATUM_PORT below 4000.
STRATUM_PORT=13333
# The difficulty-policy scenarios (11-14, see below) need real
# mindiff/startdiff/maxdiff/mindiff_overrides behaviour, so unlike
# STRATUM_PORT above this one is deliberately kept <= 4000 to stay OUT of
# the highdiff-port auto-override described in the comment above --
# picking another >4000 port here would just reproduce that same trap
# (either every clamp assertion silently observes ckp->highdiff instead of
# the configured values, or a second "highdiff: 1" pin would be needed and
# would defeat the point of testing highdiff-free policy).
DIFFPOLICY_STRATUM_PORT=3336
# Pool operator fee (percent) written into the baseline and difficulty-policy
# confs and asserted by assert_split. The PROP scenarios use their own value.
POOLFEE_PCT=2
# The PROP-shaped instance (scenarios 20-21): 50% to a payroll address, run
# with sharelogs beside the baseline daemon. Kept <= 4000 like the diff pool.
PROP_STRATUM_PORT=3337
PROP_FEE_PCT=50
# Scenario 23: a pool whose bchaddress and pooladdress are both P2SH32, run
# once in solo mode (-B) and once in pool mode. <= 4000 like the others.
P2SH32_SOLO_PORT=3339
P2SH32_POOLMODE_PORT=3340
# Scenario 25: a daemonised (-D) start. It needs no bitcoind, so it also runs
# on its own with --daemonise-only. <= 4000 like the others.
DAEMONISE_PORT=3352
# Scenario 24: a pool behind a JSON-RPC proxy that adds a node "maxtime" to
# getblocktemplate. Stratum <= 4000 like the others; the proxy listens beside
# the regtest RPC port, outside the ephemeral range.
MAXTIME_STRATUM_PORT=3341
MAXTIME_PROXY_PORT=18545
WALLET_NAME="e2e"
RPC_USER="e2euser"
RPC_PASS="e2epass"

WORKDIR=""
BITCOIND_PID=""
DAEMON_PID=""
DIFFPOOL_PID=""
PROP_PID=""
P2SH32_PID=""
DAEMONISE_PID=""
DAEMONISE_ONLY=0
MAXTIME_PID=""
MAXTIME_PROXY_PID=""
MINERD_PIDS=()
SCENARIO8_ADDR_A=""

TESTS_RUN=0
TESTS_FAILED=0

# ---------------------------------------------------------------------------
# Small helpers
# ---------------------------------------------------------------------------
log()  { printf '[e2e] %s\n' "$*" >&2; }
warn() { printf '[e2e][WARN] %s\n' "$*" >&2; }

# check DESCRIPTION CONDITION_RESULT
# CONDITION_RESULT must already be "true"/"false" (a shell string), so callers
# do the comparison first and print the observed value in DESCRIPTION.
check() {
	local desc="$1" ok="$2"
	TESTS_RUN=$((TESTS_RUN + 1))
	if [[ "$ok" == "true" ]]; then
		printf 'PASS: %s\n' "$desc"
	else
		printf 'FAIL: %s\n' "$desc"
		TESTS_FAILED=$((TESTS_FAILED + 1))
	fi
}

bch_cli() {
	bitcoin-cli -regtest -rpcport="$RPC_PORT" -rpcuser="$RPC_USER" -rpcpassword="$RPC_PASS" "$@"
}

# Wallet-scoped RPCs must name the wallet explicitly. Since BCHN gained
# multiwallet support, a bare wallet RPC fails with error -19 ("Wallet file
# not specified (must request wallet RPC through /wallet/<filename>
# uri-path)") whenever the node does not have exactly one unambiguous wallet
# loaded -- which is the case on BCHN 29.x with a freshly created wallet.
# Routing through -rpcwallet is correct on every version and does not depend
# on how many wallets happen to be loaded.
bch_wallet() {
	bitcoin-cli -regtest -rpcport="$RPC_PORT" -rpcuser="$RPC_USER" -rpcpassword="$RPC_PASS" \
		-rpcwallet="$WALLET_NAME" "$@"
}

cleanup() {
	local rc=$?
	log "cleaning up (exit code $rc)..."
	for pid in "${MINERD_PIDS[@]:-}"; do
		[[ -n "$pid" ]] && kill "$pid" >/dev/null 2>&1 || true
	done
	if [[ -n "$DAEMON_PID" ]] && kill -0 "$DAEMON_PID" >/dev/null 2>&1; then
		kill "$DAEMON_PID" >/dev/null 2>&1 || true
		wait "$DAEMON_PID" 2>/dev/null || true
	fi
	if [[ -n "$DIFFPOOL_PID" ]] && kill -0 "$DIFFPOOL_PID" >/dev/null 2>&1; then
		kill "$DIFFPOOL_PID" >/dev/null 2>&1 || true
		wait "$DIFFPOOL_PID" 2>/dev/null || true
	fi
	if [[ -n "$PROP_PID" ]] && kill -0 "$PROP_PID" >/dev/null 2>&1; then
		kill "$PROP_PID" >/dev/null 2>&1 || true
		wait "$PROP_PID" 2>/dev/null || true
	fi
	if [[ -n "$P2SH32_PID" ]] && kill -0 "$P2SH32_PID" >/dev/null 2>&1; then
		kill "$P2SH32_PID" >/dev/null 2>&1 || true
		wait "$P2SH32_PID" 2>/dev/null || true
	fi
	stop_daemonised
	local maxtime_pid
	for maxtime_pid in "$MAXTIME_PID" "$MAXTIME_PROXY_PID"; do
		if [[ -n "$maxtime_pid" ]] && kill -0 "$maxtime_pid" >/dev/null 2>&1; then
			kill "$maxtime_pid" >/dev/null 2>&1 || true
			wait "$maxtime_pid" 2>/dev/null || true
		fi
	done
	if [[ -n "$BITCOIND_PID" ]] && kill -0 "$BITCOIND_PID" >/dev/null 2>&1; then
		bch_cli stop >/dev/null 2>&1 || kill "$BITCOIND_PID" >/dev/null 2>&1 || true
		wait "$BITCOIND_PID" 2>/dev/null || true
	fi
	if [[ $rc -ne 0 && -n "$WORKDIR" && -d "$WORKDIR" ]]; then
		warn "run failed -- preserving workdir for inspection: $WORKDIR"
		[[ -f "$WORKDIR/logs/e2e.log" ]] && { warn "last 40 lines of CashStratum log:"; tail -40 "$WORKDIR/logs/e2e.log" >&2 || true; }
		[[ -f "$WORKDIR/logs-diff/e2e-diff.log" ]] && { warn "last 40 lines of difficulty-policy pool log:"; tail -40 "$WORKDIR/logs-diff/e2e-diff.log" >&2 || true; }
	elif [[ -n "$WORKDIR" && -d "$WORKDIR" ]]; then
		rm -rf "$WORKDIR"
	fi
}
trap cleanup EXIT

wait_for_tcp() {
	local host="$1" port="$2" timeout="${3:-60}" waited=0
	while ! (exec 3<>"/dev/tcp/$host/$port") 2>/dev/null; do
		# `exec fd<&-` with NO command makes its redirections PERMANENT for the
		# shell. The old form here was `exec 3<&- 2>/dev/null`, which did not
		# just silence this line -- it pointed the whole script's stderr at
		# /dev/null for the rest of the run, from the first moment ckpool
		# starts. Every log, warn, cleanup message and abort reason after that
		# was silently discarded, which is why a failing run gave no clue why.
		# Braces scope the redirection to the group instead.
		{ exec 3<&-; } 2>/dev/null || true
		waited=$((waited + 1))
		if [[ $waited -ge $timeout ]]; then
			return 1
		fi
		sleep 1
	done
	{ exec 3<&- 3>&-; } 2>/dev/null || true
	return 0
}

# ---------------------------------------------------------------------------
# Prerequisite checks -- fail fast with a clear message (exit 2)
# ---------------------------------------------------------------------------
prereq_check() {
	local missing=()

	command -v jq >/dev/null 2>&1 || missing+=("jq not found in PATH")
	[[ -x "$CKPOOL_BIN" ]] || missing+=("$CKPOOL_BIN not built -- run make in $REPO_ROOT first")
	if [[ $DAEMONISE_ONLY -eq 0 ]]; then
		command -v bitcoind >/dev/null 2>&1 || missing+=("bitcoind (BCHN) not found in PATH")
		command -v bitcoin-cli >/dev/null 2>&1 || missing+=("bitcoin-cli (BCHN) not found in PATH")
		command -v python3 >/dev/null 2>&1 || missing+=("python3 not found in PATH -- needed by testing/stratum_diffprobe.py (scenarios 11-14)")
		[[ -x "$CKPMSG_BIN" ]] || missing+=("$CKPMSG_BIN not built -- run make in $REPO_ROOT first")
		[[ -x "$MINERD_BIN" ]] || missing+=("$MINERD_BIN missing or not executable")
	fi

	if [[ "$(uname -s)" != "Linux" ]]; then
		missing+=("this host is $(uname -s), not Linux -- CashStratum needs epoll(7) and testing/minerd is a Linux ELF binary; this script can only run on the Ubuntu pool server")
	fi

	if [[ ${#missing[@]} -gt 0 ]]; then
		echo "regtest-e2e.sh: cannot run here, missing prerequisites:" >&2
		local m
		for m in "${missing[@]}"; do
			echo "  - $m" >&2
		done
		exit 2
	fi
}

# ---------------------------------------------------------------------------
# bitcoind / ckpool lifecycle
# ---------------------------------------------------------------------------
start_bitcoind() {
	# -allowunconnectedmining is required: BCHN's getblocktemplate refuses to
	# build a template while the node has zero P2P peers (RPC error -9,
	# "Bitcoin is not connected!"). An isolated regtest node in CI never has a
	# peer, so without this flag ckpool can never obtain any work and every
	# mining scenario fails for a reason unrelated to the pool.
	log "starting bitcoind -regtest in $WORKDIR/bitcoind ..."
	mkdir -p "$WORKDIR/bitcoind"
	bitcoind -regtest -datadir="$WORKDIR/bitcoind" \
		-rpcuser="$RPC_USER" -rpcpassword="$RPC_PASS" \
		-rpcport="$RPC_PORT" -port="$P2P_PORT" \
		-rpcallowip=127.0.0.1 -rpcbind=127.0.0.1 \
		-listen=1 -daemon=0 -fallbackfee=0.0002 \
		-allowunconnectedmining=1 \
		-printtoconsole=0 -debug=0 -shrinkdebugfile=1 \
		>"$WORKDIR/bitcoind.stdout.log" 2>&1 &
	BITCOIND_PID=$!

	local waited=0
	until bch_cli getblockchaininfo >/dev/null 2>&1; do
		waited=$((waited + 1))
		if [[ $waited -ge 60 ]]; then
			echo "regtest-e2e.sh: bitcoind RPC never came up (see $WORKDIR/bitcoind.stdout.log)" >&2
			exit 2
		fi
		sleep 1
	done
	log "bitcoind RPC is up on 127.0.0.1:$RPC_PORT"
}

mature_chain_and_addresses() {
	log "creating wallet and maturing 101 blocks..."
	bch_cli createwallet "$WALLET_NAME" >/dev/null

	MATURE_ADDR=$(bch_wallet getnewaddress "mature")
	bch_cli generatetoaddress 101 "$MATURE_ADDR" >/dev/null

	# Pool's own addresses (config: bchaddress / pooladdress). Both are
	# regular regtest cashaddr (bchreg: prefix) from the node's wallet.
	POOL_ADDR=$(bch_wallet getnewaddress "pool-bchaddress")
	FEE_ADDR=$(bch_wallet getnewaddress "pool-fee")

	# Scenario 1: prefixed cashaddr username.
	ADDR1=$(bch_wallet getnewaddress "scenario1")
	# Scenario 2 / 6: bare cashaddr (strip the "bchreg:" prefix off the
	# payload) -- scenario 6 reuses this same address, uppercased, to
	# prove it resolves to the identical user account.
	ADDR2=$(bch_wallet getnewaddress "scenario2")
	ADDR2_BARE="${ADDR2#*:}"
	ADDR6_UPPER=$(printf '%s' "$ADDR2_BARE" | tr '[:lower:]' '[:upper:]')

	# Scenario 3: legacy Base58Check regtest address, if this bitcoind
	# build supports requesting the "legacy" address type explicitly.
	ADDR3=""
	if bch_wallet getnewaddress "scenario3" legacy >/tmp/e2e_addr3.$$ 2>/tmp/e2e_addr3.err.$$; then
		ADDR3=$(cat /tmp/e2e_addr3.$$)
	else
		warn "getnewaddress ... legacy not supported by this bitcoind build -- scenario 3 will be SKIPPED"
	fi
	rm -f /tmp/e2e_addr3.$$ /tmp/e2e_addr3.err.$$

	# Scenario 5: same payload as scenario 1, prefix kept, last payload
	# character flipped so the CashAddr checksum fails (a realistic typo).
	local prefix="${ADDR1%%:*}" payload="${ADDR1#*:}" last rest flipped
	last="${payload: -1}"
	rest="${payload:0:${#payload}-1}"
	if [[ "$last" == "q" ]]; then flipped="p"; else flipped="q"; fi
	ADDR5_TYPO="${prefix}:${rest}${flipped}"

	# Scenario 5b: same payload as scenario 3, last Base58 character
	# flipped so the Base58Check checksum fails. Regression guard for the
	# legacy leading-char gap in looks_like_address() -- a typo'd regtest
	# legacy address ('m'/'n'/'2' leading char) must be rejected as a typo
	# rather than silently authorised as a pool-fallback user.
	ADDR5B_TYPO_LEGACY=""
	if [[ -n "$ADDR3" ]]; then
		local l3 r3 f3
		l3="${ADDR3: -1}"
		r3="${ADDR3:0:${#ADDR3}-1}"
		if [[ "$l3" == "a" ]]; then f3="b"; else f3="a"; fi
		ADDR5B_TYPO_LEGACY="${r3}${f3}"
	fi

	# Scenario 9: ONE address used in BOTH its prefixed and bare forms.
	# Distinct from ADDR1/ADDR2 on purpose -- scenarios 1 and 2 use two
	# DIFFERENT addresses, so nothing in this suite has ever compared the
	# prefixed and bare spellings of the SAME address against each other.
	# That is the gap this scenario closes.
	ADDR9=$(bch_wallet getnewaddress "scenario9")
	ADDR9_BARE="${ADDR9#*:}"

	log "pool bchaddress   = $POOL_ADDR"
	log "pool fee address  = $FEE_ADDR"
	log "scenario1 (prefixed cashaddr) = $ADDR1"
	log "scenario2 (bare cashaddr)     = $ADDR2_BARE"
	[[ -n "$ADDR3" ]] && log "scenario3 (legacy)            = $ADDR3"
	log "scenario5 (typo'd cashaddr)   = $ADDR5_TYPO"
	[[ -n "$ADDR5B_TYPO_LEGACY" ]] && log "scenario5b (typo'd legacy)    = $ADDR5B_TYPO_LEGACY"
	log "scenario6 (uppercase bare)    = $ADDR6_UPPER"
	log "scenario9 (prefixed vs bare)  = $ADDR9  /  $ADDR9_BARE"
}

write_ckpool_conf() {
	CONF="$WORKDIR/ckpool.conf"
	SOCKDIR="$WORKDIR/sock/"
	LOGDIR="$WORKDIR/logs"
	mkdir -p "$SOCKDIR"

	jq -n \
		--arg url "127.0.0.1:$RPC_PORT" \
		--arg auth "$RPC_USER" \
		--arg pass "$RPC_PASS" \
		--arg bchaddress "$POOL_ADDR" \
		--arg pooladdress "$FEE_ADDR" \
		--arg serverurl "127.0.0.1:$STRATUM_PORT" \
		--arg logdir "$LOGDIR" \
		--argjson poolfee "$POOLFEE_PCT" \
		'{
			btcd: [ { url: $url, auth: $auth, pass: $pass, notify: true } ],
			bchaddress: $bchaddress,
			pooladdress: $pooladdress,
			poolfee: $poolfee,
			btcsig: "/regtest-e2e/",
			blockpoll: 100,
			donation: 0,
			nonce1length: 4,
			nonce2length: 8,
			update_interval: 30,
			serverurl: [ $serverurl ],
			mindiff: 1,
			startdiff: 1,
			maxdiff: 0,
			highdiff: 1,
			logdir: $logdir
		}' >"$CONF"

	log "wrote $CONF"
}

start_ckpool() {
	log "starting CashStratum -B ..."
	"$CKPOOL_BIN" -B -c "$CONF" -s "$SOCKDIR" -n e2e -l 7 -L \
		>"$WORKDIR/ckpool.stdout.log" 2>&1 &
	DAEMON_PID=$!

	if ! wait_for_tcp 127.0.0.1 "$STRATUM_PORT" 60; then
		echo "regtest-e2e.sh: CashStratum stratum port $STRATUM_PORT never came up (see $WORKDIR/ckpool.stdout.log and $LOGDIR/e2e.log)" >&2
		exit 2
	fi
	log "CashStratum stratum listening on 127.0.0.1:$STRATUM_PORT"

	# At -l 7 the config parser logs every entry. The node RPC password must
	# be masked there, and the masked line must be present so this cannot pass
	# by the entry going unlogged.
	check "log level 7 config dump masks the node RPC password" \
		"$(grep -qF 'Json found entry pass: <redacted>' "$WORKDIR/ckpool.stdout.log" \
			&& ! grep -qF "$RPC_PASS" "$WORKDIR/ckpool.stdout.log" && echo true || echo false)"
}

# ---------------------------------------------------------------------------
# Second ckpool instance for the difficulty-policy scenarios (11-14) below.
# Deliberately isolated from write_ckpool_conf/start_ckpool and the shared
# conf above: those stay byte-identical so scenarios 1-10's baseline -- in
# particular scenario 8's hashrate-sensitive guard -- is never perturbed.
# This instance shares the SAME regtest bitcoind (no
# reason to spin up a second node just to read difficulty behaviour) but
# gets its own port, sockdir, logdir and process name so its log/sharelog
# output never interleaves with the first instance's.
# ---------------------------------------------------------------------------
write_diffpolicy_conf() {
	DIFFCONF="$WORKDIR/ckpool-diff.conf"
	DIFFSOCKDIR="$WORKDIR/sock-diff/"
	DIFFLOGDIR="$WORKDIR/logs-diff"
	mkdir -p "$DIFFSOCKDIR"

	jq -n \
		--arg url "127.0.0.1:$RPC_PORT" \
		--arg auth "$RPC_USER" \
		--arg pass "$RPC_PASS" \
		--arg bchaddress "$POOL_ADDR" \
		--arg pooladdress "$FEE_ADDR" \
		--arg serverurl "127.0.0.1:$DIFFPOLICY_STRATUM_PORT" \
		--arg logdir "$DIFFLOGDIR" \
		--argjson poolfee "$POOLFEE_PCT" \
		'{
			btcd: [ { url: $url, auth: $auth, pass: $pass, notify: true } ],
			bchaddress: $bchaddress,
			pooladdress: $pooladdress,
			poolfee: $poolfee,
			btcsig: "/regtest-e2e-diff/",
			blockpoll: 100,
			donation: 0,
			nonce1length: 4,
			nonce2length: 8,
			update_interval: 30,
			serverurl: [ $serverurl ],
			mindiff: 2,
			startdiff: 8,
			maxdiff: 4096,
			mindiff_overrides: {
				mrr: 1000000,
				s9: 1,
				nicehash: 500000,
				miningrigrentals: 1000000
			},
			logdir: $logdir
		}' >"$DIFFCONF"

	log "wrote $DIFFCONF (mindiff 2 / startdiff 8 / maxdiff 4096, overrides mrr/s9/nicehash/miningrigrentals)"
}

start_diffpolicy_pool() {
	log "starting difficulty-policy CashStratum -B ..."
	"$CKPOOL_BIN" -B -c "$DIFFCONF" -s "$DIFFSOCKDIR" -n e2e-diff -l 7 -L \
		>"$WORKDIR/ckpool-diff.stdout.log" 2>&1 &
	DIFFPOOL_PID=$!

	if ! wait_for_tcp 127.0.0.1 "$DIFFPOLICY_STRATUM_PORT" 60; then
		echo "regtest-e2e.sh: difficulty-policy CashStratum stratum port $DIFFPOLICY_STRATUM_PORT never came up (see $WORKDIR/ckpool-diff.stdout.log and $DIFFLOGDIR/e2e-diff.log)" >&2
		exit 2
	fi
	log "difficulty-policy CashStratum stratum listening on 127.0.0.1:$DIFFPOLICY_STRATUM_PORT"
}

# ---------------------------------------------------------------------------
# PROP-shaped instance: -B -L, poolfee 50, payroll pooladdress, its own
# -n/-s/logdir/port. Shares the regtest bitcoind with the baseline daemon.
# write_prop_conf TAG PORT POOLADDRESS STRICT(true|false|default)
# POOLADDRESS "-" omits the key entirely.
# writes $WORKDIR/ckpool-TAG.conf and sets PROPCONF/PROPSOCKDIR/PROPLOGDIR.
# ---------------------------------------------------------------------------
write_prop_conf() {
	local tag="$1" port="$2" pooladdr="$3" strict="$4"
	local strict_json="{}"
	PROPCONF="$WORKDIR/ckpool-$tag.conf"
	PROPSOCKDIR="$WORKDIR/sock-$tag/"
	PROPLOGDIR="$WORKDIR/logs-$tag"
	mkdir -p "$PROPSOCKDIR"
	[[ "$strict" != "default" ]] && strict_json="{\"poolfee_strict\": $strict}"

	jq -n \
		--arg url "127.0.0.1:$RPC_PORT" \
		--arg auth "$RPC_USER" \
		--arg pass "$RPC_PASS" \
		--arg bchaddress "$POOL_ADDR" \
		--arg pooladdress "$pooladdr" \
		--arg serverurl "127.0.0.1:$port" \
		--arg logdir "$PROPLOGDIR" \
		--argjson poolfee "$PROP_FEE_PCT" \
		--argjson extra "$strict_json" \
		'{
			btcd: [ { url: $url, auth: $auth, pass: $pass, notify: true } ],
			bchaddress: $bchaddress,
			pooladdress: $pooladdress,
			poolfee: $poolfee,
			btcsig: "/regtest-e2e-prop/",
			blockpoll: 100,
			donation: 0,
			nonce1length: 4,
			nonce2length: 8,
			update_interval: 30,
			serverurl: [ $serverurl ],
			mindiff: 1,
			startdiff: 1,
			maxdiff: 0,
			logdir: $logdir
		} + $extra' >"$PROPCONF"
	if [[ "$pooladdr" == "-" ]]; then
		jq 'del(.pooladdress)' "$PROPCONF" >"$PROPCONF.tmp" && mv "$PROPCONF.tmp" "$PROPCONF"
	fi

	log "wrote $PROPCONF (poolfee $PROP_FEE_PCT, pooladdress $pooladdr, strict=$strict)"
}

start_prop_pool() {
	log "starting PROP-shaped CashStratum -B -L ..."
	"$CKPOOL_BIN" -B -c "$PROPCONF" -s "$PROPSOCKDIR" -n e2e-prop -l 7 -L \
		>"$WORKDIR/ckpool-prop.stdout.log" 2>&1 &
	PROP_PID=$!

	if ! wait_for_tcp 127.0.0.1 "$PROP_STRATUM_PORT" 60; then
		echo "regtest-e2e.sh: PROP CashStratum stratum port $PROP_STRATUM_PORT never came up (see $WORKDIR/ckpool-prop.stdout.log and $PROPLOGDIR/e2e-prop.log)" >&2
		exit 2
	fi
	log "PROP CashStratum stratum listening on 127.0.0.1:$PROP_STRATUM_PORT"
}

# ---------------------------------------------------------------------------
# minerd wrapper -- single place that knows minerd's actual CLI flags.
# Confirms with --help at runtime rather than assuming a flag exists.
# ---------------------------------------------------------------------------
MINERD_HELP=""
minerd_help() {
	if [[ -z "$MINERD_HELP" ]]; then
		MINERD_HELP="$("$MINERD_BIN" --help 2>&1 || true)"
	fi
	printf '%s' "$MINERD_HELP"
}

# run_miner USERNAME [EXTRA_MINERD_ARGS...]
# Launches minerd in the background against the local stratum port and
# records its PID in MINERD_PIDS for cleanup. Logs to $WORKDIR/minerd-<user>.log
# (username sanitised for the filename).
run_miner() {
	local user="$1"; shift || true
	local safe_name; safe_name="$(printf '%s' "$user" | tr -c 'A-Za-z0-9._-' '_')"
	local logfile="$WORKDIR/minerd-${safe_name}.log"
	local args=(-a sha256d -o "stratum+tcp://127.0.0.1:${MINER_PORT:-$STRATUM_PORT}" -u "$user" -p x)

	# NOTE: deliberately no --coinbase-addr. That option belongs to solo
	# getblocktemplate mining, where the miner builds its own coinbase. Under
	# stratum the POOL builds the coinbase, and the payout address under test
	# is the stratum *username* -- so the option is meaningless here, and
	# actively harmful: this cpuminer validates the value as legacy Base58 and
	# exits instantly on a cashaddr with "invalid address", which made every
	# mining scenario fail with no miner having ever started.
	args+=("$@")

	"$MINERD_BIN" "${args[@]}" >"$logfile" 2>&1 &
	local pid=$!
	MINERD_PIDS+=("$pid")
	printf '%s' "$pid"
}

stop_miner() {
	local pid="$1"
	kill "$pid" >/dev/null 2>&1 || true
	wait "$pid" 2>/dev/null || true
}

# mine_block_as USERNAME -> echoes the new block hash, or empty string on timeout
# ckpmsg_json COMMAND -- ask the stratifier for COMMAND and return only the JSON.
#
# Three separate traps live in this one call, and every one of them fails
# quietly rather than loudly:
#   1. The command is read from STDIN, not argv (src/ckpmsg.c:121). A trailing
#      `ckpmsg ... users` is ignored and you get empty output with rc 0.
#   2. The socket path is assembled as <-s>/<-n>/<-N> (src/ckpmsg.c:252-262).
#      `-s` is a PARENT directory. ckpool here runs with -s "$SOCKDIR", so its
#      sockets sit directly in SOCKDIR and `-n .` keeps the assembled path
#      pointing at them without splitting SOCKDIR into parent and basename.
#   3. ckpmsg logs to STDOUT, not stderr, and the payload arrives inside a
#      "Received response: " log line. Capturing raw stdout hands jq three
#      lines of chatter and it exits 5 on the parse error -- which is exactly
#      what aborted this suite under `set -e` before scenario 6 could report.
ckpmsg_json() {
	local cmd="$1" out
	# Take everything from the marker to EOF and rejoin it, so a response
	# printed over several lines (as older ckpmsg builds did) still parses.
	out=$(printf '%s\n' "$cmd" | "$CKPMSG_BIN" -s "$SOCKDIR" -n . -N stratifier 2>/dev/null \
		| sed -n '/Received response: /,$p' \
		| sed '1s/^.*Received response: //' | tr -d '\n') || true
	# A missing socket or an empty reply must still yield parseable JSON so the
	# assertions below fail as assertions, not as a shell abort.
	[[ -n "$out" ]] && printf '%s' "$out" || printf '{}'
}

mine_block_as() {
	local user="$1" timeout="${2:-$E2E_MINE_TIMEOUT}"
	local start_height pid height hash=""
	# Trailing args (if any, beyond user/timeout) are forwarded to run_miner.
	if [[ $# -ge 2 ]]; then shift 2; else shift $#; fi

	start_height=$(bch_cli getblockcount)
	pid=$(run_miner "$user" "$@")

	# Poll every 0.2s, not 1s: at this regtest's network_diff (~1.0, same as
	# mindiff/startdiff:1) an untethered miner can solve blocks every few
	# seconds, and a 1s poll leaves enough of a gap for it to keep hashing
	# and land an extra share before the height-increase check here even
	# notices and stops it. $SECONDS (bash's own elapsed-time counter)
	# keeps the TIMEOUT argument in the same "seconds" units every existing
	# caller already relies on, independent of the finer poll interval.
	local deadline=$((SECONDS + timeout))
	while [[ $SECONDS -lt $deadline ]]; do
		height=$(bch_cli getblockcount)
		if [[ "$height" -gt "$start_height" ]]; then
			hash=$(bch_cli getblockhash "$height")
			break
		fi
		sleep 0.2
	done

	stop_miner "$pid"
	printf '%s' "$hash"
}

# ---------------------------------------------------------------------------
# Per-user / pool-wide stats file polling -- statsupdate() (src/stratifier.c)
# rewrites <logdir>/users/<user> and <logdir>/pool/pool.status wholesale on
# its own ~60s cadence (once shortly after startup, then every ~60s), and
# only for AUTHORISED users. Poll rather than sleep-and-check-once so a run
# doesn't flake just because it landed between two rewrite cycles.
# ---------------------------------------------------------------------------

# wait_for_user_field USER JQ_BOOL_EXPR [TIMEOUT] -> echoes the last content
# read from <logdir>/users/USER (still valid JSON, "{}" if never found) and
# returns 0 once JQ_BOOL_EXPR is true against it, 1 if TIMEOUT seconds
# elapse first.
wait_for_user_field() {
	local user="$1" jqexpr="$2" timeout="${3:-90}" waited=0
	local file="$LOGDIR/users/$user" content="{}" ok="false"

	while [[ $waited -lt $timeout ]]; do
		if [[ -f "$file" ]]; then
			content=$(cat "$file" 2>/dev/null || echo "{}")
			ok=$(printf '%s' "$content" | jq -e "$jqexpr" >/dev/null 2>&1 && echo true || echo false)
			[[ "$ok" == "true" ]] && break
		fi
		waited=$((waited + 1))
		sleep 1
	done

	printf '%s' "$content"
	[[ "$ok" == "true" ]]
}

# pool_status_field NAME -> that field's value from the current pool.status
# snapshot on stdout (possibly empty if it hasn't landed yet), or a non-zero
# return if the file doesn't exist at all. pool.status is rewritten whole
# each cycle (fopen ... "we") and holds three separate JSON objects, one per
# line; only the "diff"/"luck"/"accepted"/... one (stratifier.c's dedicated
# comment: "diff" MUST stay the first key there) carries these fields, and
# jq parses newline-separated JSON texts from a file natively.
pool_status_field() {
	local field="$1" file="$LOGDIR/pool/pool.status"
	[[ -f "$file" ]] || return 1
	jq -r --arg f "$field" 'select(has($f)) | .[$f]' "$file" 2>/dev/null | tail -n1
}

# pool_status_luck -> the "luck" value; see pool_status_field.
pool_status_luck() {
	pool_status_field luck
}

# ---------------------------------------------------------------------------
# Raw stratum JSON-RPC probe -- used where we need the literal wire content
# (auth error text) rather than what minerd chooses to print.
# ---------------------------------------------------------------------------
# stratum_probe USERNAME PASSWORD -> prints every line received within 5s
stratum_probe() {
	local user="$1" pass="$2" fd line sub=""
	exec {fd}<>"/dev/tcp/127.0.0.1/$STRATUM_PORT"
	printf '{"id":1,"method":"mining.subscribe","params":["regtest-e2e-probe"]}\n' >&"$fd"

	# Wait for the subscribe RESULT before authorising.
	#
	# Stratum requires a session to be subscribed before it authorises, and
	# ckpool enforces it. Writing both lines back-to-back races the server:
	# when authorise is processed first, ckpool correctly answers
	#   {"result":false,"error":"Failed subscription","id":2}
	# instead of the real authorise result, and any assertion about that
	# result fails on a perfectly healthy pool. Observed on a CI run
	# where scenario 5b failed this way while scenario 5 --
	# the same assertion over a cashaddr -- passed in the same run.
	#
	# The read is bounded so a pool that never answers still fails the
	# scenario rather than hanging it.
	while IFS= read -r -t 10 line <&"$fd"; do
		sub+="$line"$'\n'
		[[ "$line" == *'"id":1'* ]] && break
	done

	printf '{"id":2,"method":"mining.authorize","params":["%s","%s"]}\n' "$user" "$pass" >&"$fd"

	# Callers grep the whole exchange, so emit the subscribe response too.
	printf '%s' "$sub"
	timeout 5 cat <&"$fd" || true
	exec {fd}<&- {fd}>&- 2>/dev/null || true
}

# ---------------------------------------------------------------------------
# Coinbase assertions
# ---------------------------------------------------------------------------
# vout_address INDEX BLOCK_JSON -> lowercased payload of scriptPubKey address
# (handles both the legacy "addresses":[...] and newer singular "address")
vout_addr_payload() {
	local idx="$1" block="$2"
	local addr
	addr=$(printf '%s' "$block" | jq -r ".tx[0].vout[$idx].scriptPubKey.address // .tx[0].vout[$idx].scriptPubKey.addresses[0] // empty")
	printf '%s' "${addr#*:}" | tr '[:upper:]' '[:lower:]'
}

# assert_split SCENARIO_NAME BLOCK_HASH EXPECTED_MINER_ADDR [FEE_PCT] [FEE_ADDR]
# FEE_PCT and FEE_ADDR default to the baseline daemon's POOLFEE_PCT / FEE_ADDR.
assert_split() {
	local scenario="$1" hash="$2" expected_miner="$3"
	local fee_pct="${4:-$POOLFEE_PCT}" fee_addr="${5:-$FEE_ADDR}"
	local block vout_count v0 v1 sats0 sats1 total fee_expected miner_expected
	local expected_miner_payload expected_fee_payload got_miner_payload got_fee_payload

	if [[ -z "$hash" ]]; then
		check "$scenario: block was found within timeout" "false"
		return
	fi

	block=$(bch_cli getblock "$hash" 2)
	vout_count=$(printf '%s' "$block" | jq '.tx[0].vout | length')
	check "$scenario: coinbase has exactly 2 outputs (observed: $vout_count)" \
		"$([[ "$vout_count" == "2" ]] && echo true || echo false)"

	v0=$(printf '%s' "$block" | jq -r '.tx[0].vout[0].value')
	v1=$(printf '%s' "$block" | jq -r '.tx[0].vout[1].value')
	sats0=$(jq -n --arg v "$v0" '($v|tonumber) * 100000000 | round')
	sats1=$(jq -n --arg v "$v1" '($v|tonumber) * 100000000 | round')
	total=$((sats0 + sats1))
	# Fee-split arithmetic (README.md "What is canonical", stratifier.c
	# :604-624): fee truncates down, miner absorbs the remainder.
	fee_expected=$((total * fee_pct / 100))
	miner_expected=$((total - fee_expected))
	check "$scenario: vout[0] (miner, $sats0 sats) + vout[1] (fee, $sats1 sats) = coinbasevalue ($total sats)" \
		"$([[ $((sats0 + sats1)) -eq "$total" ]] && echo true || echo false)"
	check "$scenario: vout[0] is $((100 - fee_pct))% of coinbasevalue (fee truncated down) (observed $sats0, expected $miner_expected)" \
		"$([[ "$sats0" -eq "$miner_expected" ]] && echo true || echo false)"
	check "$scenario: vout[1] is exactly the ${fee_pct}% fee (observed $sats1, expected $fee_expected)" \
		"$([[ "$sats1" -eq "$fee_expected" ]] && echo true || echo false)"

	expected_miner_payload=$(printf '%s' "${expected_miner#*:}" | tr '[:upper:]' '[:lower:]')
	expected_fee_payload=$(printf '%s' "${fee_addr#*:}" | tr '[:upper:]' '[:lower:]')
	got_miner_payload=$(vout_addr_payload 0 "$block")
	got_fee_payload=$(vout_addr_payload 1 "$block")
	check "$scenario: vout[0] pays the expected miner address (observed $got_miner_payload, expected $expected_miner_payload)" \
		"$([[ "$got_miner_payload" == "$expected_miner_payload" ]] && echo true || echo false)"
	check "$scenario: vout[1] pays pooladdress (observed $got_fee_payload, expected $expected_fee_payload)" \
		"$([[ "$got_fee_payload" == "$expected_fee_payload" ]] && echo true || echo false)"
}

# ---------------------------------------------------------------------------
# Scenarios
# ---------------------------------------------------------------------------
scenario_1_prefixed_cashaddr() {
	log "=== Scenario 1: prefixed cashaddr username (${ADDR1}.w1) ==="
	local hash; hash=$(mine_block_as "${ADDR1}.w1")
	assert_split "scenario1 (prefixed cashaddr)" "$hash" "$ADDR1"
}

scenario_2_bare_cashaddr() {
	log "=== Scenario 2: bare cashaddr payload username (${ADDR2_BARE}.w1) ==="
	local hash; hash=$(mine_block_as "${ADDR2_BARE}.w1")
	assert_split "scenario2 (bare cashaddr)" "$hash" "$ADDR2_BARE"
}

scenario_3_legacy() {
	if [[ -z "$ADDR3" ]]; then
		log "=== Scenario 3: legacy address -- SKIPPED (unsupported by this bitcoind build) ==="
		return
	fi
	log "=== Scenario 3: legacy regtest address username (${ADDR3}.w1) ==="
	local hash; hash=$(mine_block_as "${ADDR3}.w1")
	assert_split "scenario3 (legacy address)" "$hash" "$ADDR3"
}

scenario_4_fallback() {
	log "=== Scenario 4: non-address username (rig01), pool fallback ==="
	local hash; hash=$(mine_block_as "rig01")
	# Fallback users mine to the pool's own bchaddress (the
	# stratifier.c pool_fallback path) -- fee split still applies.
	assert_split "scenario4 (rig01 fallback)" "$hash" "$POOL_ADDR"
}

scenario_5_typo_rejected() {
	log "=== Scenario 5: typo'd cashaddr (${ADDR5_TYPO}.w1) must be REJECTED ==="
	local response
	response=$(stratum_probe "${ADDR5_TYPO}.w1" "x")

	local has_explicit_error has_notify
	has_explicit_error=$(printf '%s' "$response" | grep -qi "Invalid BCH address" && echo true || echo false)
	# Match the notify *method call*, not the bare string: a stratum
	# subscribe response always contains the subscription topic name
	# "mining.notify" -- e.g.
	#   {"result":[[["mining.notify","6a8f2eda"]],"da2e8f6a",8],"id":1}
	# so grepping for the bare string matches the handshake itself and can
	# never be false, regardless of whether any work was served.
	has_notify=$(printf '%s' "$response" | grep -q '"method"[[:space:]]*:[[:space:]]*"mining.notify"' && echo true || echo false)

	check "scenario5: auth response carries the explicit typo error over the wire" "$has_explicit_error"
	check "scenario5: no mining.notify (work) was served to the rejected client" "$([[ "$has_notify" == "false" ]] && echo true || echo false)"
	log "scenario5: raw stratum exchange was:"
	printf '%s\n' "$response" >&2

	sleep 1
	local logtext=""
	[[ -f "$LOGDIR/e2e.log" ]] && logtext=$(cat "$LOGDIR/e2e.log")
	local has_generic_reject has_failover
	has_generic_reject=$(printf '%s' "$logtext" | grep -qi "failed to authorise as user" && echo true || echo false)
	has_failover=$(printf '%s' "$logtext" | grep -qi "Failed over" && echo true || echo false)
	check "scenario5: daemon log records the generic auth-failure line" "$has_generic_reject"
	check "scenario5: daemon log has NO 'Failed over' line (bitcoind was never marked dead)" \
		"$([[ "$has_failover" == "false" ]] && echo true || echo false)"
}

scenario_5b_legacy_typo_rejected() {
	if [[ -z "$ADDR5B_TYPO_LEGACY" ]]; then
		log "=== Scenario 5b: typo'd legacy address -- SKIPPED (no legacy address available) ==="
		return
	fi
	log "=== Scenario 5b: typo'd legacy address (${ADDR5B_TYPO_LEGACY}.w1) must be REJECTED ==="
	local response
	response=$(stratum_probe "${ADDR5B_TYPO_LEGACY}.w1" "x")

	local has_explicit_error has_notify
	has_explicit_error=$(printf '%s' "$response" | grep -qi "Invalid BCH address" && echo true || echo false)
	# Match the notify *method call*, not the bare string: a stratum
	# subscribe response always contains the subscription topic name
	# "mining.notify" -- e.g.
	#   {"result":[[["mining.notify","6a8f2eda"]],"da2e8f6a",8],"id":1}
	# so grepping for the bare string matches the handshake itself and can
	# never be false, regardless of whether any work was served.
	has_notify=$(printf '%s' "$response" | grep -q '"method"[[:space:]]*:[[:space:]]*"mining.notify"' && echo true || echo false)

	check "scenario5b: auth response carries the explicit typo error over the wire" "$has_explicit_error"
	check "scenario5b: no mining.notify (work) was served to the rejected client" \
		"$([[ "$has_notify" == "false" ]] && echo true || echo false)"
	log "scenario5b: raw stratum exchange was:"
	printf '%s\n' "$response" >&2

	sleep 1
	local logtext=""
	[[ -f "$LOGDIR/e2e.log" ]] && logtext=$(cat "$LOGDIR/e2e.log")
	local has_silent_fallback
	has_silent_fallback=$(printf '%s' "$logtext" | \
		grep -qi "User ${ADDR5B_TYPO_LEGACY} is not a BCH address, mining to pool address" && echo true || echo false)
	check "scenario5b: typo was NOT silently redirected to the pool address" \
		"$([[ "$has_silent_fallback" == "false" ]] && echo true || echo false)"
}

scenario_6_uppercase_same_user() {
	log "=== Scenario 6: UPPERCASE bare cashaddr ($ADDR6_UPPER) normalises onto scenario 2's canonical bchreg: user ($ADDR2) ==="
	local pid; pid=$(run_miner "$ADDR6_UPPER")
	sleep 5

	# Query while the miner is still CONNECTED. userinfo()'s "workers" is a
	# count of live connections, not a cumulative total: the previous version
	# stopped the miner first and then asserted >= 2 ("scenario2's connection
	# plus this one"), which could never hold -- scenario 2's client
	# disconnected long ago and this one had just been killed, so the row
	# always read 0. The identity assertion below is what actually proves the
	# uppercase form normalized onto the same user.
	#
	# The pool keys every CashAddr user by the canonical prefixed spelling
	# ("<chain prefix>:<lowercase payload>", e.g. $ADDR2), not the bare
	# payload -- so the row is looked up under $ADDR2, and $ADDR2_BARE /
	# $ADDR6_UPPER must NOT have minted user accounts of their own.
	local users_json
	users_json=$(ckpmsg_json users)
	local row workers_count bare_row upper_row
	row=$(printf '%s' "$users_json" | jq -c --arg u "$ADDR2" '.users[]? | select(.user == $u)')
	workers_count=$(printf '%s' "$row" | jq -r '.workers // 0')
	bare_row=$(printf '%s' "$users_json" | jq -c --arg u "$ADDR2_BARE" '.users[]? | select(.user == $u)')
	upper_row=$(printf '%s' "$users_json" | jq -c --arg u "$ADDR6_UPPER" '.users[]? | select(.user == $u)')
	stop_miner "$pid"

	log "scenario6: ckpmsg users row for $ADDR2: ${row:-<none>}"
	check "scenario6: exactly one user row exists for the canonical bchreg: address (no duplicate uppercase user)" \
		"$([[ -n "$row" ]] && echo true || echo false)"
	check "scenario6: the UPPERCASE connection is counted under that same user (observed workers: ${workers_count:-0})" \
		"$([[ "${workers_count:-0}" -ge 1 ]] && echo true || echo false)"
	check "scenario6: no separate user row was minted for the bare or uppercase spellings (bare: ${bare_row:-<none>}, upper: ${upper_row:-<none>})" \
		"$([[ -z "$bare_row" && -z "$upper_row" ]] && echo true || echo false)"
}

scenario_7_multi_worker() {
	log "=== Scenario 7: ${ADDR1}.w1 and ${ADDR1}.w2 concurrently -- one user, two workers ==="
	local pid1 pid2
	pid1=$(run_miner "${ADDR1}.w1")
	pid2=$(run_miner "${ADDR1}.w2")
	sleep 5
	stop_miner "$pid1"
	stop_miner "$pid2"

	local workers_json w1_present w2_present
	workers_json=$(ckpmsg_json workers)
	log "scenario7: ckpmsg workers for $ADDR1: $(printf '%s' "$workers_json" | jq -c --arg u "$ADDR1" '[.workers[]? | select(.user == $u)]')"

	w1_present=$(printf '%s' "$workers_json" | jq -e --arg w "${ADDR1}.w1" '.workers[]? | select(.worker == $w)' >/dev/null 2>&1 && echo true || echo false)
	w2_present=$(printf '%s' "$workers_json" | jq -e --arg w "${ADDR1}.w2" '.workers[]? | select(.worker == $w)' >/dev/null 2>&1 && echo true || echo false)
	check "scenario7: worker ${ADDR1}.w1 is registered under user $ADDR1" "$w1_present"
	check "scenario7: worker ${ADDR1}.w2 is registered under user $ADDR1" "$w2_present"
}

# Per-user round reset: a block solve must reset the per-user round (round_shares,
# best_diff) only for the finder, not for every user -- reset_bestshares()
# (src/stratifier.c) took an unconditional finder=NULL before that change.
# NOTE on the post-solve residual asserted below: reset_bestshares() (called
# from block_solve(), src/stratifier.c) runs BEFORE the winning share's own
# accounting completes -- add_submit()'s "user->round_shares += diff" and its
# "new best diff" log line consistently land AFTER "Solved and confirmed
# block N by <user>" in the log. That's pre-existing upstream ordering in
# ckpool's solve pipeline, unrelated to the finder-only reset fix (which only changed
# WHO gets reset, not WHEN reset fires relative to accounting). So the
# finder never lands on an exact 0 immediately after its own solve -- it
# restarts the round already holding that one winning share's own
# (int64-truncated) diff. On mainnet difficulty a single share's diff is a
# rounding error against round_shares, so this is invisible there; it only
# shows up here because this regtest's network_diff floors at ~1.0, making
# one truncated share's contribution comparable to (or larger than) the
# reset itself.
#
# A further consequence, confirmed empirically (run with mindiff/startdiff:1
# against this ~1.0 network_diff): on THIS harness the finder solves on
# NEARLY EVERY accepted share, not occasionally -- a share clearing the
# diff:1 floor is essentially the same event as clearing the network
# target. That makes "A accumulates a multi-share round before its solve"
# structurally impossible here (round_shares gets reset by A's own solve
# before a second share can ever land), unlike mainnet where network_diff
# vastly exceeds any single share's diff. So A's pre-solve baseline gates on
# the cumulative "shares" counter (A's first share may itself be the solve,
# which resets round_shares), and the independence proof rests entirely
# on: (a) B's round staying untouched and non-zero across A's solve (the
# actual point of this whole plan), and (b) A's post-solve round/bestshare
# being bounded by -- not equal to zero, but no more than -- the winning
# share's own logged diff, proving the reset fired for the right user
# rather than proving it produced a pristine zero it structurally can't.
scenario_8_per_user_round_independence() {
	log "=== Scenario 8: block solve resets round_shares only for the finder ==="
	local addr_a addr_b
	addr_a=$(bch_wallet getnewaddress "scenario8a")
	addr_b=$(bch_wallet getnewaddress "scenario8b")
	log "scenario8: miner A (finder) = $addr_a, miner B (bystander) = $addr_b"

	# B mines alone first and is stopped the moment it has accumulated some
	# round_shares, so it can never race A to solve the block below -- this
	# scenario is about A's solve leaving B's round untouched, not about who
	# gets there first. At this regtest's network_diff (~1.0, same as
	# mindiff/startdiff:1 -- see STRATUM_PORT's highdiff comment above)
	# essentially every accepted share is ALSO block-worthy, so B may solve
	# (and self-reset) its own block while accumulating here -- harmless,
	# since we only care that round_shares is non-zero at the moment we
	# stop it, not its solve history.
	local pid_b pre_b
	pid_b=$(run_miner "${addr_b}.w1")
	if pre_b=$(wait_for_user_field "$addr_b" '.roundshares > 0' "$E2E_MINE_TIMEOUT"); then
		check "scenario8: B accumulated round_shares before A's solve" "true"
	else
		check "scenario8: B accumulated round_shares before A's solve" "false"
	fi
	stop_miner "$pid_b"

	local pre_b_round pre_b_bestever
	pre_b_round=$(printf '%s' "$pre_b" | jq -r '.roundshares // 0')
	pre_b_bestever=$(printf '%s' "$pre_b" | jq -r '.bestever // 0')

	# A mines next, kept running (not stopped) once it has an accepted share
	# -- gated on the cumulative "shares" counter because A's first share
	# may itself be the solve; per the NOTE
	# above the function, a multi-share pre-solve baseline is not
	# achievable on this harness, so the independence proof rests on B's
	# untouched round plus A's residual-bounded post-solve state instead.
	local start_height pid_a pre_a
	start_height=$(bch_cli getblockcount)
	pid_a=$(run_miner "${addr_a}.w1")
	# Gate on the cumulative accepted-share counter, not on roundshares: a
	# block solve resets the finder's round_shares, and here the very first
	# accepted share can itself be the solve, so ".roundshares > 0" may never
	# be observed. "shares" is never reset by a solve, so it turns positive
	# whether A's first share solved or a later one did.
	if pre_a=$(wait_for_user_field "$addr_a" '.shares > 0' "$E2E_MINE_TIMEOUT"); then
		check "scenario8: A had an accepted share before its solve" "true"
	else
		check "scenario8: A had an accepted share before its solve" "false"
		stop_miner "$pid_a"
		return
	fi
	local luck_before
	luck_before=$(pool_status_luck || echo 0)
	log "scenario8: B pre-solve roundshares=$pre_b_round bestever=$pre_b_bestever; pool luck=$luck_before"
	# luck may legitimately be fractional (e.g. "12.34"), which breaks bash's
	# integer-only [[ -gt ]] -- awk does the numeric compare instead, and
	# treats a missing/empty value as 0 rather than erroring.
	check "scenario8: pool-wide luck was non-zero before A's solve (observed ${luck_before:-<none>})" \
		"$(awk -v v="$luck_before" 'BEGIN{exit !(v+0>0)}' && echo true || echo false)"

	# Watch A's ALREADY-RUNNING miner for the actual block (no restart --
	# that would lose the round_shares accumulation just confirmed above).
	# Same 0.2s-poll idiom mine_block_as() uses, inlined here since we're
	# reusing an existing PID rather than starting a fresh one.
	local height hash="" deadline=$((SECONDS + E2E_MINE_TIMEOUT))
	while [[ $SECONDS -lt $deadline ]]; do
		height=$(bch_cli getblockcount)
		if [[ "$height" -gt "$start_height" ]]; then
			hash=$(bch_cli getblockhash "$height")
			break
		fi
		sleep 0.2
	done
	stop_miner "$pid_a"

	if [[ -z "$hash" ]]; then
		check "scenario8: A's block was found within timeout" "false"
		return
	fi
	check "scenario8: A's block was found within timeout" "true"
	log "scenario8: A solved block $height: $hash"

	# The winning share's own diff, straight from the log (not the stats
	# file) -- this is the independent source the residual is compared
	# against below, per the NOTE above the function.
	local winning_diff
	winning_diff=$(grep -m1 -A10 "Solved and confirmed block ${height} by ${addr_a}" "$LOGDIR/e2e.log" 2>/dev/null \
		| grep -m1 -oE "Submitting possible block solve share diff [0-9.]+" \
		| grep -oE "[0-9.]+$")
	log "scenario8: A's winning share diff (from the log) = ${winning_diff:-<not found>}"

	# Any share already written to A's socket in the instant before
	# stop_miner's kill landed is still being processed server-side --
	# give the stratifier a few seconds before trusting the file.
	sleep 5

	local ceiling
	ceiling=$(awk -v w="$winning_diff" 'BEGIN{print int(w) + 1}')
	local post_a
	if post_a=$(wait_for_user_field "$addr_a" ".roundshares <= $ceiling" 90); then
		check "scenario8: A's roundshares dropped to about the winning share's own diff (ceiling $ceiling)" "true"
	else
		check "scenario8: A's roundshares dropped to about the winning share's own diff (ceiling $ceiling)" "false"
	fi
	local post_a_round post_a_best post_a_bestever
	post_a_round=$(printf '%s' "$post_a" | jq -r '.roundshares // -1')
	post_a_best=$(printf '%s' "$post_a" | jq -r '.bestshare // -1')
	post_a_bestever=$(printf '%s' "$post_a" | jq -r '.bestever // 0')
	log "scenario8: A post-solve roundshares=$post_a_round bestshare=$post_a_best (winning share's own diff was ${winning_diff:-<none>})"
	# No assertion on A's post-solve bestshare VALUE. Three attempts failed,
	# each on a provably unchanged binary, and the field simply does not
	# support one:
	#
	#   1. "equals the winning share's diff" -- bestshare resets to 0 for the
	#      finder and is then set by whatever share arrives NEXT. The miner is
	#      not silent at that moment: shares written before stop_miner's kill
	#      are still being processed. The next share's difficulty is a random
	#      draw, so it failed in BOTH directions --
	#      one CI run: 7.415 vs winning 1.072 (above)
	#      another:    2.735 vs winning 10.472 (below)
	#
	#   2. "bestever >= bestshare, a high-water mark" -- false by TYPE.
	#      best_ever is int64 (stratifier.c:6217, yyjson_obj_get_int64) while
	#      bestshare is a double, so any fractional part breaks it --
	#      observed on CI: best=4.9005 ever=4.
	#
	# The reset IS asserted, deterministically, on both sides of this comment:
	# roundshares dropping to the computed ceiling above, and bestever
	# surviving non-zero below. Those are the property this scenario exists to
	# test -- the finder's counters reset, the bystander's did not. Re-adding a
	# value check here needs A's pre-solve bestshare captured AND the miner
	# proven quiescent first; short of that it is a false-red generator.
	log "scenario8: A post-solve bestshare=$post_a_best (not asserted -- see comment above)"
	check "scenario8: A's bestever survived the reset (observed $post_a_bestever)" \
		"$([[ "${post_a_bestever:-0}" -gt 0 ]] && echo true || echo false)"

	# B was never touched by A's solve, so re-reading its file directly
	# (rather than polling) is enough -- it should be identical to pre_b.
	local post_b post_b_round post_b_bestever
	post_b=$(cat "$LOGDIR/users/$addr_b" 2>/dev/null || echo '{}')
	post_b_round=$(printf '%s' "$post_b" | jq -r '.roundshares // -1')
	post_b_bestever=$(printf '%s' "$post_b" | jq -r '.bestever // 0')
	check "scenario8: B's roundshares is UNCHANGED and non-zero after A's solve (pre=$pre_b_round, post=$post_b_round)" \
		"$([[ "$post_b_round" == "$pre_b_round" && "$post_b_round" -gt 0 ]] && echo true || echo false)"
	check "scenario8: B's bestever survived (observed $post_b_bestever)" \
		"$([[ "${post_b_bestever:-0}" -gt 0 ]] && echo true || echo false)"

	# Pool-wide luck resets unconditionally on every solve regardless of who
	# found it -- but at this regtest's ~1.0 network_diff floor, luck =
	# round(accepted*10000/network_diff)/100 pins at exactly 100.0 for ANY
	# non-zero truncated residual (accepted=1 -> 100.0, accepted=10 ->
	# 1000.0, but accepted never grows past a single share's residual here,
	# so it's 100.0 before AND after every solve all run -- confirmed
	# empirically: every pool.status snapshot across a whole run reads
	# "luck":100.0). There is no "before vs after" to observe on luck
	# itself. The pool-wide reset is proven directly instead: sum every
	# solve's own winning-share diff logged this run (there were several --
	# scenario8 alone drives at least two, and 1-7 several more before it)
	# to get the TOTAL diff that actually flowed through the pool, then
	# show pool.status's "accepted" (accounted_diff_shares) stayed bounded
	# at a single share's residual instead of accumulating that total --
	# which is exactly what "resets on every solve" means.
	local total_solve_diff accepted_after solve_count
	total_solve_diff=$(grep -oE "Submitting possible block solve share diff [0-9.]+" "$LOGDIR/e2e.log" 2>/dev/null \
		| grep -oE "[0-9.]+$" | awk '{s+=$1} END{print s+0}')
	solve_count=$(grep -cE "Submitting possible block solve share diff [0-9.]+" "$LOGDIR/e2e.log" 2>/dev/null || echo 0)
	accepted_after=$(pool_status_field accepted || echo "")
	log "scenario8: pool accepted (accounted_diff_shares)=${accepted_after:-<none>}; total diff summed across every solve this run=$total_solve_diff ($solve_count solves); residual ceiling=$ceiling"
	# Behavioural clause -- the thing this scenario actually tests: the
	# finder's post-solve residual against a host-speed-independent ceiling
	# (derived above from the winning share's own diff). Asserted
	# unconditionally, on its own.
	check "scenario8: pool-wide accepted stayed at a single share's residual (observed $accepted_after, ceiling $ceiling) -- proves the pool-wide reset fires on every solve" \
		"$(awk -v acc="$accepted_after" -v ceil="$ceiling" 'BEGIN{exit !(acc+0 <= ceil)}' && echo true || echo false)"

	# Sensitivity guard -- proves the behavioural clause above wasn't
	# trivially true for lack of anything to reset. The old fixed
	# "total > ceiling * 3" multiplier depended on the CPU miner's hashrate:
	# a 36-core box solves at low share difficulty, so the summed diff can
	# legitimately land under any constant multiplier while pool behaviour
	# is still correct -- which is exactly what turned this scenario red on
	# fast hardware. This replacement depends only on counts and a relative
	# comparison, neither of which tracks hash rate: >=2 solves (scenario8
	# drives one itself, plus scenarios 1-7 before it -- controlled by the
	# harness, not the CPU), and total > accepted (any second solve's own
	# diff, whatever its size, pushes the run's sum above the single-share
	# residual it's compared to). Reported separately and never counted as
	# a failed assertion -- a run merely light on solves is not a pool
	# defect, the behavioural clause above already covers that.
	if awk -v n="$solve_count" -v total="$total_solve_diff" -v acc="$accepted_after" \
		'BEGIN{exit !(n+0>=2 && total+0>acc+0)}'; then
		log "scenario8: sensitivity guard met -- $solve_count solves logged, total diff $total_solve_diff strictly exceeds the accepted residual $accepted_after"
	else
		log "scenario8: sensitivity guard not met -- solves=$solve_count total_solve_diff=$total_solve_diff accepted=$accepted_after (not counted as a failure; behavioural clause above already asserted)"
	fi

	local luck_after
	luck_after=$(pool_status_luck || echo "")
	check "scenario8: pool-wide luck is a finite, non-negative reading after the solve (observed ${luck_after:-<none>})" \
		"$(awk -v v="$luck_after" 'BEGIN{exit !(v+0>=0)}' && echo true || echo false)"

	# A block-solving share is never kept as a round best. This is a bound,
	# not the exact-value check ruled out above: whatever share lands next,
	# the user's and every worker's bestshare stay below the network
	# difficulty. It runs last because A mines again here, and any further
	# solve would move the pool-wide counters asserted above. Waiting for
	# A's share count to grow past the post-solve read guarantees the file
	# reflects at least one share after the solve, not the solve alone.
	# The 300 s wait is deliberately generous: it covers the miner's
	# connect/authorise plus up to one 30 s stats cycle on a slow runner.
	local post_a_shares pid_a2 bound_a bound_jq bound_t0 bound_elapsed
	post_a_shares=$(printf '%s' "$post_a" | jq -r '.shares // 0')
	bound_jq=".shares > $post_a_shares and (.networkdiff as \$n | .bestshare < \$n and ([.worker[]?.bestshare] | all(. < \$n)))"
	pid_a2=$(run_miner "${addr_a}.w1")
	bound_t0=$SECONDS
	if bound_a=$(wait_for_user_field "$addr_a" "$bound_jq" 300); then
		check "scenario8: A's bestshare and every worker bestshare stay below networkdiff after a further share" "true"
	else
		bound_elapsed=$((SECONDS - bound_t0))
		log "scenario8: bound wait timed out after ${bound_elapsed}s (post-solve shares=$post_a_shares) -- last read: shares=$(printf '%s' "$bound_a" | jq -r '.shares // -1') bestshare=$(printf '%s' "$bound_a" | jq -r '.bestshare // -1') workers=$(printf '%s' "$bound_a" | jq -c '[.worker[]? | .bestshare]') networkdiff=$(printf '%s' "$bound_a" | jq -r '.networkdiff // -1')"
		check "scenario8: A's bestshare and every worker bestshare stay below networkdiff after a further share" "false"
	fi
	stop_miner "$pid_a2"
	log "scenario8: A after a further share: shares=$(printf '%s' "$bound_a" | jq -r '.shares // -1') bestshare=$(printf '%s' "$bound_a" | jq -r '.bestshare // -1') workers=$(printf '%s' "$bound_a" | jq -c '[.worker[]? | .bestshare]') networkdiff=$(printf '%s' "$bound_a" | jq -r '.networkdiff // -1')"

	# Scenario 16 restarts the daemon over this user's file.
	SCENARIO8_ADDR_A="$addr_a"
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------
# Scenario 9 -- prefixed vs bare cashaddr for the SAME address
#
# WHY THIS EXISTS: scenario 6 proves BARE-UPPERCASE normalises onto
# BARE-LOWERCASE. It does not prove that "bchreg:qq..." and bare "qq..." are
# one user, because scenarios 1 and 2 use two DIFFERENT addresses -- so the
# comparison has never been made. canonicalise_username() (stratifier.c,
# landed in the fix for this defect) now lowercases a cashaddr
# username AND PREPENDS the chain prefix if it is missing, so both spellings
# hash to the SAME key at get_create_user(): "<chain prefix>:<lowercase
# payload>". A build that reintroduces the split (lowercases without
# prepending) makes this scenario fail again -- that is its job.
#
# THIS SCENARIO IS A REGRESSION TEST FOR THE FIXED DEFECT: it converts a
# production observation into a permanent guard against reintroducing the
# split.
# ---------------------------------------------------------------------------
scenario_9_prefixed_and_bare_same_user() {
	log "=== Scenario 9: prefixed ($ADDR9) and bare ($ADDR9_BARE) are ONE user ==="
	local pid users_json rows user_list

	# Authorise under the prefixed spelling first, then the bare one. A user
	# is created at authorise time, so neither connection needs to find a
	# block -- it only needs to log in.
	pid=$(run_miner "${ADDR9}.w1")
	sleep 5
	stop_miner "$pid"

	pid=$(run_miner "${ADDR9_BARE}.w1")
	sleep 5
	users_json=$(ckpmsg_json users)
	stop_miner "$pid"

	# Count user rows whose address PAYLOAD (prefix stripped, if any) matches.
	# A correct build yields exactly one row; the defect yields two.
	rows=$(printf '%s' "$users_json" \
		| jq -r --arg p "$ADDR9_BARE" \
			'[.users[]? | select((.user | sub("^[^:]*:";"")) == $p)] | length' 2>/dev/null) || rows="jq-error"
	user_list=$(printf '%s' "$users_json" \
		| jq -r --arg p "$ADDR9_BARE" \
			'[.users[]? | select((.user | sub("^[^:]*:";"")) == $p) | .user] | join(", ")' 2>/dev/null) || user_list="?"

	log "scenario9: user rows for this address: ${user_list:-<none>}"
	check "scenario9: prefixed and bare spellings resolve to exactly ONE user (observed $rows: ${user_list:-<none>})" \
		"$([[ "$rows" == "1" ]] && echo true || echo false)"
}

# ---------------------------------------------------------------------------
# Scenario 22 -- a P2SH32 payout address
#
# A P2SH32 CashAddr carries a 32-byte script hash and pays the 35-byte
# script OP_HASH256 <32> OP_EQUAL (aa 20 <hash> 87). Bare, it is 61
# characters rather than the 42 of every 20-byte address, so a shape check
# that only knows 42 does not see an address at all and mines the user to the
# POOL's own bchaddress instead. The node wallet never hands one out, so
# testing/p2sh32_addr.py encodes one, from HASH256 of a one-byte redeem
# script, and the node's own validateaddress cross-checks it before use.
# ---------------------------------------------------------------------------

scenario_22_p2sh32_payout() {
	local hash32 addr bare want_script valid node_script
	read -r hash32 addr < <(python3 -I "$SCRIPT_DIR/p2sh32_addr.py" bchreg)
	bare="${addr#*:}"
	want_script="aa20${hash32}87"
	log "=== Scenario 22: bare P2SH32 username (${bare}.w1) is paid its own 35-byte script ==="

	check "scenario22: encoded P2SH32 address is 61 characters bare (observed ${#bare})" \
		"$([[ ${#bare} -eq 61 ]] && echo true || echo false)"
	valid=$(bch_cli validateaddress "$addr" | jq -r '.isvalid')
	node_script=$(bch_cli validateaddress "$addr" | jq -r '.scriptPubKey // empty')
	check "scenario22: the node accepts the encoded P2SH32 address (isvalid=$valid)" \
		"$([[ "$valid" == "true" ]] && echo true || echo false)"
	check "scenario22: the node's scriptPubKey for it is aa20<hash>87 (observed $node_script)" \
		"$([[ "$node_script" == "$want_script" ]] && echo true || echo false)"

	local hash block vout_count spk0 spk1 rawcb pool_script fee_script v0 v1 sats0 sats1 total fee_expected
	hash=$(mine_block_as "${bare}.w1")
	if [[ -z "$hash" ]]; then
		check "scenario22: block was found within timeout" "false"
		return
	fi
	block=$(bch_cli getblock "$hash" 2)
	vout_count=$(printf '%s' "$block" | jq '.tx[0].vout | length')
	spk0=$(printf '%s' "$block" | jq -r '.tx[0].vout[0].scriptPubKey.hex')
	spk1=$(printf '%s' "$block" | jq -r '.tx[0].vout[1].scriptPubKey.hex')
	rawcb=$(printf '%s' "$block" | jq -r '.tx[0].hex')
	pool_script=$(bch_cli validateaddress "$POOL_ADDR" | jq -r '.scriptPubKey')
	fee_script=$(bch_cli validateaddress "$FEE_ADDR" | jq -r '.scriptPubKey')
	log "scenario22: block $hash coinbase vout[0] script $spk0"

	check "scenario22: coinbase has exactly 2 outputs (observed: $vout_count)" \
		"$([[ "$vout_count" == "2" ]] && echo true || echo false)"
	check "scenario22: vout[0] pays exactly the P2SH32 script $want_script (observed $spk0)" \
		"$([[ "$spk0" == "$want_script" ]] && echo true || echo false)"
	check "scenario22: the raw coinbase carries the 35-byte script with its length byte (23${want_script})" \
		"$([[ "$rawcb" == *"23${want_script}"* ]] && echo true || echo false)"
	check "scenario22: vout[1] pays the fee address (observed $spk1, expected $fee_script)" \
		"$([[ "$spk1" == "$fee_script" ]] && echo true || echo false)"
	check "scenario22: no output pays the pool's own bchaddress ($pool_script)" \
		"$(printf '%s' "$block" | jq -e --arg s "$pool_script" '[.tx[0].vout[].scriptPubKey.hex] | index($s) == null' >/dev/null && echo true || echo false)"

	v0=$(printf '%s' "$block" | jq -r '.tx[0].vout[0].value')
	v1=$(printf '%s' "$block" | jq -r '.tx[0].vout[1].value')
	sats0=$(jq -n --arg v "$v0" '($v|tonumber) * 100000000 | round')
	sats1=$(jq -n --arg v "$v1" '($v|tonumber) * 100000000 | round')
	total=$((sats0 + sats1))
	fee_expected=$((total * POOLFEE_PCT / 100))
	check "scenario22: vout[1] is exactly the ${POOLFEE_PCT}% fee (observed $sats1, expected $fee_expected)" \
		"$([[ "$sats1" -eq "$fee_expected" ]] && echo true || echo false)"

	local logtext="" users_json rows
	[[ -f "$LOGDIR/e2e.log" ]] && logtext=$(cat "$LOGDIR/e2e.log")
	check "scenario22: the P2SH32 user was not sent to the pool fallback" \
		"$(printf '%s' "$logtext" | grep -F "$bare" | grep -q "mining to pool address" && echo false || echo true)"

	# The prefixed, uppercased spelling is the same user under its canonical
	# bchreg:<lowercase> key, exactly like a 20-byte address (scenario 9).
	local pid upper
	upper=$(printf '%s' "$addr" | tr '[:lower:]' '[:upper:]')
	pid=$(run_miner "${upper}.w2")
	sleep 5
	users_json=$(ckpmsg_json users)
	stop_miner "$pid"
	rows=$(printf '%s' "$users_json" \
		| jq -r --arg p "$bare" '[.users[]? | select((.user | sub("^[^:]*:";"")) == $p)] | length' 2>/dev/null) || rows="jq-error"
	check "scenario22: bare and prefixed uppercase spellings are ONE user (observed $rows)" \
		"$([[ "$rows" == "1" ]] && echo true || echo false)"
	check "scenario22: that user is keyed by the canonical $addr" \
		"$(printf '%s' "$users_json" | jq -e --arg u "$addr" '[.users[]?.user] | index($u) != null' >/dev/null && echo true || echo false)"

	# The same 32-byte hash as a P2PKH (version 0x03) has a valid checksum but
	# no script anyone can spend. Bare, it is still 61 characters, so it must
	# be refused as a bad address -- never authorised onto the pool fallback.
	local p2pkh32 response
	read -r _ p2pkh32 < <(python3 -I "$SCRIPT_DIR/p2sh32_addr.py" bchreg 51 03)
	response=$(stratum_probe "${p2pkh32#*:}.w1" "x")
	check "scenario22: a bare 32-byte P2PKH is told its address type is unsupported" \
		"$(printf '%s' "$response" | grep -qi "Unsupported CashAddr type" && echo true || echo false)"
	check "scenario22: a bare 32-byte P2PKH is not told its checksum or network is wrong" \
		"$(printf '%s' "$response" | grep -qi "bad checksum" && echo false || echo true)"
	check "scenario22: no mining.notify (work) was served to the 32-byte P2PKH" \
		"$(printf '%s' "$response" | grep -q '"method"[[:space:]]*:[[:space:]]*"mining.notify"' && echo false || echo true)"
}

# ---------------------------------------------------------------------------
# Scenario 23 -- P2SH32 bchaddress and pooladdress
#
# The pool's own two addresses can be P2SH32 too. bchaddress receives the
# reward of a non-address username in solo mode (the pool fallback) and of
# every share in pool mode; pooladdress receives the operator fee in both. So
# one coinbase carries two 35-byte scripts, back to back: the reward output's
# script, the fee output's 8-byte value, then the fee output's script. Two
# different hashes keep the outputs apart. Each mode runs its own daemon on its
# own port beside the baseline one, sharing the regtest node.
# ---------------------------------------------------------------------------

# p2sh32_pool_leg TAG PORT DAEMON_FLAG POOL_ADDR POOL_SCRIPT FEE_ADDR FEE_SCRIPT
# DAEMON_FLAG is "-B" for solo mode, "-" for pool mode.
p2sh32_pool_leg() {
	local tag="$1" port="$2" flag="$3" pool_addr="$4" pool_script="$5" fee_addr="$6" fee_script="$7"
	local conf="$WORKDIR/ckpool-p2sh32-$tag.conf" sockdir="$WORKDIR/sock-p2sh32-$tag/"
	local logdir="$WORKDIR/logs-p2sh32-$tag" name="e2e-p2sh32-$tag" label="scenario23 ($tag mode)"
	local -a flags=()
	[[ "$flag" != "-" ]] && flags=("$flag")
	mkdir -p "$sockdir"

	jq -n \
		--arg url "127.0.0.1:$RPC_PORT" \
		--arg auth "$RPC_USER" \
		--arg pass "$RPC_PASS" \
		--arg bchaddress "$pool_addr" \
		--arg pooladdress "$fee_addr" \
		--arg serverurl "127.0.0.1:$port" \
		--arg logdir "$logdir" \
		--argjson poolfee "$POOLFEE_PCT" \
		'{
			btcd: [ { url: $url, auth: $auth, pass: $pass, notify: true } ],
			bchaddress: $bchaddress,
			pooladdress: $pooladdress,
			poolfee: $poolfee,
			btcsig: "/regtest-e2e-p2sh32/",
			blockpoll: 100,
			donation: 0,
			nonce1length: 4,
			nonce2length: 8,
			update_interval: 30,
			serverurl: [ $serverurl ],
			mindiff: 1,
			startdiff: 1,
			maxdiff: 0,
			logdir: $logdir
		}' >"$conf"

	log "starting CashStratum ${flags[*]:-(pool mode)} with P2SH32 bchaddress and pooladdress on port $port ..."
	"$CKPOOL_BIN" "${flags[@]}" -c "$conf" -s "$sockdir" -n "$name" -l 7 -L \
		>"$WORKDIR/$name.stdout.log" 2>&1 &
	P2SH32_PID=$!
	# A daemon that refuses either address exits at startup. That is a failed
	# assertion here, not a missing prerequisite.
	if ! wait_for_tcp 127.0.0.1 "$port" 60; then
		check "$label: daemon starts with a P2SH32 bchaddress and pooladdress (see $WORKDIR/$name.stdout.log)" "false"
		kill "$P2SH32_PID" >/dev/null 2>&1 || true
		wait "$P2SH32_PID" 2>/dev/null || true
		P2SH32_PID=""
		return
	fi
	check "$label: daemon starts with a P2SH32 bchaddress and pooladdress" "true"

	local hash block vout_count spk0 spk1 rawcb v0 v1 sats0 sats1 total fee_expected
	hash=$(MINER_PORT="$port" mine_block_as "rig23${tag}")
	check "$label: the log names the P2SH32 fee address" \
		"$(cat "$logdir/$name.log" "$WORKDIR/$name.stdout.log" 2>/dev/null | grep -qF "percent pool operator fee to $fee_addr" && echo true || echo false)"
	if [[ "$flag" == "-B" ]]; then
		check "$label: rig23${tag} was sent to the pool fallback" \
			"$(grep -qF "User rig23${tag} is not a BCH address, mining to pool address" "$logdir/$name.log" 2>/dev/null && echo true || echo false)"
	fi
	kill "$P2SH32_PID" >/dev/null 2>&1 || true
	wait "$P2SH32_PID" 2>/dev/null || true
	P2SH32_PID=""
	if [[ -z "$hash" ]]; then
		check "$label: block was found within timeout" "false"
		return
	fi

	block=$(bch_cli getblock "$hash" 2)
	vout_count=$(printf '%s' "$block" | jq '.tx[0].vout | length')
	spk0=$(printf '%s' "$block" | jq -r '.tx[0].vout[0].scriptPubKey.hex')
	spk1=$(printf '%s' "$block" | jq -r '.tx[0].vout[1].scriptPubKey.hex')
	rawcb=$(printf '%s' "$block" | jq -r '.tx[0].hex')
	log "$label: block $hash vout[0] script $spk0, vout[1] script $spk1"

	check "$label: coinbase has exactly 2 outputs (observed: $vout_count)" \
		"$([[ "$vout_count" == "2" ]] && echo true || echo false)"
	check "$label: vout[0] pays exactly the bchaddress script $pool_script (observed $spk0)" \
		"$([[ "$spk0" == "$pool_script" ]] && echo true || echo false)"
	check "$label: vout[1] pays exactly the pooladdress script $fee_script (observed $spk1)" \
		"$([[ "$spk1" == "$fee_script" ]] && echo true || echo false)"
	# Length byte 0x23, the reward script, the fee output's 8-byte value, then
	# length byte 0x23 and the fee script.
	check "$label: the raw coinbase carries both 35-byte scripts with their length bytes, in order" \
		"$([[ "$rawcb" =~ 23${pool_script}[0-9a-f]{16}23${fee_script} ]] && echo true || echo false)"

	v0=$(printf '%s' "$block" | jq -r '.tx[0].vout[0].value')
	v1=$(printf '%s' "$block" | jq -r '.tx[0].vout[1].value')
	sats0=$(jq -n --arg v "$v0" '($v|tonumber) * 100000000 | round')
	sats1=$(jq -n --arg v "$v1" '($v|tonumber) * 100000000 | round')
	total=$((sats0 + sats1))
	fee_expected=$((total * POOLFEE_PCT / 100))
	check "$label: vout[1] is exactly the ${POOLFEE_PCT}% fee (observed $sats1, expected $fee_expected)" \
		"$([[ "$sats1" -eq "$fee_expected" ]] && echo true || echo false)"
	check "$label: vout[0] is the rest of coinbasevalue (observed $sats0, expected $((total - fee_expected)))" \
		"$([[ "$sats0" -eq $((total - fee_expected)) ]] && echo true || echo false)"
}

scenario_23_p2sh32_pool_and_fee() {
	local pool_hash pool_addr fee_hash fee_addr pool_script fee_script
	read -r pool_hash pool_addr < <(python3 -I "$SCRIPT_DIR/p2sh32_addr.py" bchreg 53)
	read -r fee_hash fee_addr < <(python3 -I "$SCRIPT_DIR/p2sh32_addr.py" bchreg 54)
	pool_script="aa20${pool_hash}87"
	fee_script="aa20${fee_hash}87"
	log "=== Scenario 23: P2SH32 bchaddress ($pool_addr) and pooladdress ($fee_addr) ==="

	check "scenario23: the node's scriptPubKey for the P2SH32 bchaddress is $pool_script" \
		"$([[ "$(bch_cli validateaddress "$pool_addr" | jq -r '.scriptPubKey // empty')" == "$pool_script" ]] && echo true || echo false)"
	check "scenario23: the node's scriptPubKey for the P2SH32 pooladdress is $fee_script" \
		"$([[ "$(bch_cli validateaddress "$fee_addr" | jq -r '.scriptPubKey // empty')" == "$fee_script" ]] && echo true || echo false)"

	# Solo mode: rig23solo is not an address, so it mines to bchaddress.
	p2sh32_pool_leg solo "$P2SH32_SOLO_PORT" -B "$pool_addr" "$pool_script" "$fee_addr" "$fee_script"
	# Pool mode: every share mines to bchaddress.
	p2sh32_pool_leg pool "$P2SH32_POOLMODE_PORT" - "$pool_addr" "$pool_script" "$fee_addr" "$fee_script"
}

# ---------------------------------------------------------------------------
# Scenario 10 -- coinbase scriptSig shape
#
# The suite asserts coinbase OUTPUTS (who gets paid) but has never looked at
# the coinbase INPUT's scriptSig. These are the consensus-facing properties:
# decoderawtransaction (which is all ckpool's own startup self-check runs --
# bitcoin.c:90) is a PARSER and enforces none of them, so a scriptSig that
# violates BIP34 or the 100-byte cap starts, mines, and validates shares
# normally, then fails at submitblock -- i.e. the first time a block is found.
# These assertions are the gate for any future change to generate_coinbase().
# They also pin the order: height, operator text written raw, flags, then
# direct pushes ending with the extranonce.
# ---------------------------------------------------------------------------

# hex_le_to_dec HEXSTRING -> decimal value of a little-endian byte string
hex_le_to_dec() {
	local h="$1" n=$(( ${#1} / 2 )) i v=0
	for (( i = n - 1; i >= 0; i-- )); do
		v=$(( v * 256 + 16#${h:$((i * 2)):2} ))
	done
	printf '%s' "$v"
}

scenario_10_coinbase_scriptsig() {
	log "=== Scenario 10: coinbase scriptSig is consensus-shaped ==="
	local hash block script height_actual
	local total_bytes push0 height_hex height_decoded
	local sig sig_hex sig_len sig_ofs after_ofs flags_byte flags_len pos n last_push walk_ok

	hash=$(mine_block_as "${ADDR1}.w1")
	if [[ -z "$hash" ]]; then
		check "scenario10: block was found within timeout" "false"
		return
	fi

	block=$(bch_cli getblock "$hash" 2)
	script=$(printf '%s' "$block" | jq -r '.tx[0].vin[0].coinbase')
	height_actual=$(printf '%s' "$block" | jq -r '.height')
	total_bytes=$(( ${#script} / 2 ))

	log "scenario10: scriptSig ($total_bytes bytes) = $script"

	# --- consensus cap ---
	check "scenario10: scriptSig is within the 100-byte consensus cap (observed $total_bytes)" \
		"$([[ "$total_bytes" -le 100 ]] && echo true || echo false)"

	# --- BIP34: the FIRST push must be the block height ---
	push0=$(( 16#${script:0:2} ))
	height_hex="${script:2:$(( push0 * 2 ))}"
	height_decoded=$(hex_le_to_dec "$height_hex")
	check "scenario10: first push is the BIP34 block height (decoded $height_decoded, block is at $height_actual)" \
		"$([[ "$height_decoded" == "$height_actual" ]] && echo true || echo false)"

	# --- btcsig follows the height directly, raw, with no length byte ---
	# Explorers and miner screens render the scriptSig as text, so the
	# operator text sits straight after the height and is written without
	# a push-length byte. write_ckpool_conf() sets this; keep the two in step.
	sig="/regtest-e2e/"
	sig_hex=$(printf '%s' "$sig" | od -An -tx1 | tr -d ' \n')
	sig_len=$(( ${#sig_hex} / 2 ))
	sig_ofs=$(( 2 + push0 * 2 ))
	check "scenario10: '$sig' ($sig_len bytes) starts right after the height push, raw, with no length byte before it" \
		"$([[ "${script:$sig_ofs:${#sig_hex}}" == "$sig_hex" ]] && echo true || echo false)"

	# --- after the text: flags length + flags, direct pushes, extranonce last ---
	# The byte after the text is the coinbase flags length. Every later
	# element is a direct push (1-75 bytes) and the last one is the
	# 4 + 8 byte extranonce, which must end the scriptSig: coinb2 starts at
	# the input's nSequence.
	after_ofs=$(( sig_ofs + ${#sig_hex} ))
	flags_byte=${script:$after_ofs:2}
	flags_len=$(( 16#${flags_byte:-ff} ))
	pos=$(( after_ofs + 2 + flags_len * 2 ))
	last_push=0
	walk_ok=true
	[[ "$flags_len" -le 32 ]] || walk_ok=false
	while [[ "$walk_ok" == true && "$pos" -lt "${#script}" ]]; do
		n=$(( 16#${script:$pos:2} ))
		if [[ "$n" -lt 1 || "$n" -gt 75 ]]; then
			walk_ok=false
			break
		fi
		last_push=$n
		pos=$(( pos + 2 + n * 2 ))
	done
	check "scenario10: the byte after '$sig' is the flags length ($flags_len) and the 12-byte extranonce push ends the scriptSig" \
		"$([[ "$walk_ok" == true && "$pos" -eq "${#script}" && "$last_push" -eq 12 ]] && echo true || echo false)"
}

# ---------------------------------------------------------------------------
# Difficulty-policy scenarios (11-14): the accept predicate, the password
# difficulty parser, the mindiff_overrides worker-segment match, and
# mining.suggest_difficulty. All four run against the SEPARATE ckpool
# instance started by start_diffpolicy_pool() (mindiff 2 / startdiff 8 /
# maxdiff 4096, overrides mrr/s9/nicehash/miningrigrentals), via
# testing/stratum_diffprobe.py rather than minerd: a random nonce is
# already below any assigned difficulty >= 1, so no hashing is needed to
# submit a share that proves a reject, and minerd only ever submits shares
# that meet the difficulty it was told.
# ---------------------------------------------------------------------------

# diffprobe [ARGS...] -> raw JSON from stratum_diffprobe.py against the
# difficulty-policy pool. See testing/stratum_diffprobe.py --help for ARGS.
diffprobe() {
	python3 "$SCRIPT_DIR/stratum_diffprobe.py" --host 127.0.0.1 --port "$DIFFPOLICY_STRATUM_PORT" "$@"
}

# diffpool_user_shares USER -> that user's cumulative "shares" count from
# <DIFFLOGDIR>/users/USER, or 0 if the file doesn't exist yet (statsupdate
# writes it on its own ~30s cadence -- see write_diffpolicy_conf's
# update_interval -- so a file never appearing at all is an equally valid
# way for "no share was ever credited" to hold true).
diffpool_user_shares() {
	local user="$1"
	local file="$DIFFLOGDIR/users/$user"
	[[ -f "$file" ]] || { printf '0'; return 0; }
	jq -r '.shares // 0' "$file" 2>/dev/null || printf '0'
}

# diffpool_sharelog_record WORKERNAME -> the LAST .sharelog record matching
# WORKERNAME across every <height>/<idstring>.sharelog file under
# DIFFLOGDIR (there is normally only one, this run never advances the
# chain), or "{}" if none exists yet.
diffpool_sharelog_record() {
	local workername="$1" rec="{}" f m
	for f in "$DIFFLOGDIR"/*/*.sharelog; do
		[[ -f "$f" ]] || continue
		m=$(jq -c --arg w "$workername" 'select(.workername == $w)' "$f" 2>/dev/null | tail -n1)
		[[ -n "$m" ]] && rec="$m"
	done
	printf '%s' "$rec"
}

# find_diffpolicy_test_address KEY -> a fresh regtest address whose BARE
# payload (no "bchreg:" prefix) contains KEY, or nothing (return 1) if none
# turns up within the bound. bchreg: cashaddrs draw from the base32 charset
# "qpzry9x8gf2tvdw0s3jn54khce6mua7l" (no b/i/o/1), so a short lowercase key
# drawn from that alphabet (e.g. "s9") occurs in a real but modest fraction
# of freshly generated addresses. Callers must skip-with-log on failure
# rather than fabricate an address.
find_diffpolicy_test_address() {
	local key="$1" tries=0 addr bare
	while [[ $tries -lt 150 ]]; do
		addr=$(bch_wallet getnewaddress "diffprobe-search-$tries")
		bare="${addr#*:}"
		if [[ "$bare" == *"$key"* ]]; then
			printf '%s' "$addr"
			return 0
		fi
		tries=$((tries + 1))
	done
	return 1
}

scenario_11_reject_below_diff() {
	log "=== Scenario 11: a share below the assigned difficulty is rejected, not credited ==="
	local addr; addr=$(bch_wallet getnewaddress "scenario11")
	local worker="${addr}.w1"
	local probe_json
	probe_json=$(diffprobe --user "$worker" --password x --submit)
	log "scenario11: raw probe JSON: $probe_json"

	local result_ok error_text error_code
	result_ok=$(printf '%s' "$probe_json" | jq -r '.submit_reply.result')
	error_text=$(printf '%s' "$probe_json" | jq -r \
		'.submit_reply.error as $e | if ($e | type) == "array" then ($e[1] // "") else ($e // "") end')
	# Numeric error code 23 (SE_HIGH_DIFF) confirmed on the wire against a
	# live pool run: a rejected submit replies
	# {"result": null, "error": [23, "Above target", null]}. result is
	# always null here, never false, so the lenient "!= true" check below
	# stays as-is.
	error_code=$(printf '%s' "$probe_json" | jq -r \
		'.submit_reply.error as $e | if ($e | type) == "array" then ($e[0] // "null") else "null" end')
	log "scenario11: observed wire error code: $error_code"

	check "scenario11: submit reply result is not a success (observed: ${result_ok:-<none>})" \
		"$([[ "$result_ok" != "true" ]] && echo true || echo false)"
	check "scenario11: submit reply error carries 'Above target' (observed: '$error_text')" \
		"$(printf '%s' "$error_text" | grep -qi "Above target" && echo true || echo false)"
	check "scenario11: submit reply error code is 23/SE_HIGH_DIFF (observed: $error_code)" \
		"$([[ "$error_code" == "23" ]] && echo true || echo false)"

	sleep 1
	local shares; shares=$(diffpool_user_shares "$addr")
	check "scenario11: logs/users/$addr shares stayed at 0 after the rejected submit (observed: ${shares:-0})" \
		"$([[ "${shares:-0}" == "0" ]] && echo true || echo false)"

	local logtext=""
	[[ -f "$DIFFLOGDIR/e2e-diff.log" ]] && logtext=$(cat "$DIFFLOGDIR/e2e-diff.log")
	check "scenario11: difficulty-policy pool log has a 'Rejected client ... high diff' line" \
		"$(printf '%s' "$logtext" | grep -qi "Rejected client .* high diff" && echo true || echo false)"
	check "scenario11: difficulty-policy pool log has NO 'Accepted client' line (nothing was ever credited)" \
		"$(printf '%s' "$logtext" | grep -q "Accepted client" && echo false || echo true)"

	local rec res_field errn_field
	rec=$(diffpool_sharelog_record "$worker")
	log "scenario11: sharelog record: $rec"
	res_field=$(printf '%s' "$rec" | jq -r 'if has("result") then (.result|tostring) else "null" end')
	errn_field=$(printf '%s' "$rec" | jq -r '.errn // "null"')
	check "scenario11: sharelog record has result:false (observed: $res_field)" \
		"$([[ "$res_field" == "false" ]] && echo true || echo false)"
	check "scenario11: sharelog record has errn:5 (SE_HIGH_DIFF, observed: $errn_field)" \
		"$([[ "$errn_field" == "5" ]] && echo true || echo false)"
	check "scenario11: sharelog record has sdiff < diff" \
		"$(printf '%s' "$rec" | jq -e '(.sdiff // 1e18) < (.diff // -1)' >/dev/null 2>&1 && echo true || echo false)"
}

scenario_12_password_diff_table() {
	log "=== Scenario 12: password difficulty parser table ==="
	local rows=(
		"x|8|bare password, no diff token -> startdiff"
		"d=64|64|d= token"
		"diff=64|64|diff= token"
		"x,d=64|64|d= after a comma"
		"x;d=64|64|d= after a semicolon"
		"x d=64|64|d= after a space"
		"worker_id=64|8|unanchored 'd=' inside worker_id= must not fire"
		"pwd=64|8|unanchored 'd=' inside pwd= must not fire"
		"notdiff=64|8|unanchored diff= must not fire"
		"diff=64junk|8|partial numeric token must not fire"
		"d=999999999999999999999999|8|overflow must not fire"
		"d=0|8|d=0 is not >0, falls back to startdiff"
		"d=-5|8|negative d= is not >0, falls back to startdiff"
		"d=999999999|4096|clamped to maxdiff"
		"d=1|2|clamped to mindiff"
	)
	local i=0 row password expected desc user probe_json observed
	for row in "${rows[@]}"; do
		i=$((i + 1))
		IFS='|' read -r password expected desc <<<"$row"
		user="diffprobe-p$i"
		probe_json=$(diffprobe --user "$user" --password "$password")
		observed=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
		log "scenario12 row $i ($desc): password='$password' expected=$expected observed=$observed raw=$probe_json"
		check "scenario12 row $i: $desc (password '$password' -> $expected, observed $observed)" \
			"$([[ "$observed" == "$expected" ]] && echo true || echo false)"
	done

	# Rental requests are clamped at subscribe time, before password policy.
	# Both password requests must remain inside the global maxdiff.
	local rental_rows=(
		"d=1|4096|nicehash d=1 retains the bounded rental floor"
		"d=500001|4096|nicehash high request obeys maxdiff"
	)
	i=0
	for row in "${rental_rows[@]}"; do
		i=$((i + 1))
		IFS='|' read -r password expected desc <<<"$row"
		user="diffprobe-nh$i"
		probe_json=$(diffprobe --user "$user" --password "$password" --useragent "NiceHashMiner/1.0")
		observed=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
		log "scenario12 nicehash row $i ($desc): password='$password' expected=$expected observed=$observed raw=$probe_json"
		check "scenario12 nicehash row $i: $desc (observed $observed)" \
			"$([[ "$observed" == "$expected" ]] && echo true || echo false)"
	done
}

scenario_13_override_lookup() {
	log "=== Scenario 13: mindiff_overrides worker-segment match ==="
	local addr_mrr addr_s9 addr_rig1 addr_bare
	addr_mrr=$(bch_wallet getnewaddress "scenario13-mrr")
	addr_s9=$(bch_wallet getnewaddress "scenario13-s9")
	addr_rig1=$(bch_wallet getnewaddress "scenario13-rig1")
	addr_bare=$(bch_wallet getnewaddress "scenario13-bare")

	local rows=(
		"${addr_mrr}.mrr|4096|override 'mrr' (raw 1000000) clamped DOWN to maxdiff"
		"${addr_s9}.s9|2|override 's9' (raw 1) clamped UP to mindiff"
		"${addr_rig1}.rig1|8|'rig1' is not a configured key -> startdiff, no match"
		"${addr_bare}|8|no '.'/'_' separator at all -> override loop skipped entirely -> startdiff"
	)
	local row worker expected desc probe_json observed
	for row in "${rows[@]}"; do
		IFS='|' read -r worker expected desc <<<"$row"
		probe_json=$(diffprobe --user "$worker" --password x)
		observed=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
		log "scenario13 ($desc): worker='$worker' expected=$expected observed=$observed raw=$probe_json"
		check "scenario13: $desc (worker '$worker' -> $expected, observed $observed)" \
			"$([[ "$observed" == "$expected" ]] && echo true || echo false)"
	done

	local addr_key
	if addr_key=$(find_diffpolicy_test_address "s9"); then
		worker="${addr_key}.w1"
		probe_json=$(diffprobe --user "$worker" --password x)
		observed=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
		log "scenario13 (address text contains 's9', worker suffix '.w1' does not): address=$addr_key observed=$observed raw=$probe_json"
		check "scenario13: an address whose TEXT contains a configured key is never matched, only the worker segment is (address '$addr_key' -> 8, observed $observed)" \
			"$([[ "$observed" == "8" ]] && echo true || echo false)"
	else
		log "scenario13: SKIPPED the 'address text contains an override key' check -- no generated regtest address contained 's9' within the search bound (not fabricating one)"
	fi

	# Rental client: useragent detection at subscribe time sets the floor
	# and skips the whole workername-override loop outright
	# (stratifier.c:6770), even though ".s9" would otherwise match.
	worker="${addr_s9}.s9"
	probe_json=$(diffprobe --user "$worker" --password x --useragent "NiceHashMiner/1.0")
	observed=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
	log "scenario13 (NiceHash rental skips the override loop): worker='$worker' observed=$observed raw=$probe_json"
	check "scenario13: NiceHash bounded rental floor wins over a matching override key; the loop was skipped (worker '$worker' -> 4096, observed $observed)" \
		"$([[ "$observed" == "4096" ]] && echo true || echo false)"
}

# Unpinned (password x) connections only; scenario 17 covers the d= pin.
scenario_14_suggest_difficulty() {
	log "=== Scenario 14: mining.suggest_difficulty obeys operator bounds ==="
	local user1="diffprobe-s14-huge"
	local probe_json
	probe_json=$(diffprobe --user "$user1" --password x --suggest 1000000000 --submit)
	log "scenario14 (huge suggest): raw probe JSON: $probe_json"

	local suggested result_ok error_text error_code
	suggested=$(printf '%s' "$probe_json" | jq -r '.suggest_reply_difficulty // "null"')
	result_ok=$(printf '%s' "$probe_json" | jq -r '.submit_reply.result')
	error_text=$(printf '%s' "$probe_json" | jq -r \
		'.submit_reply.error as $e | if ($e | type) == "array" then ($e[1] // "") else ($e // "") end')
	# Numeric error code 23 (SE_HIGH_DIFF) confirmed on the wire against a
	# live pool run: a rejected submit replies
	# {"result": null, "error": [23, "Above target", null]}. result is
	# always null here, never false, so the lenient "!= true" check below
	# stays as-is.
	error_code=$(printf '%s' "$probe_json" | jq -r \
		'.submit_reply.error as $e | if ($e | type) == "array" then ($e[0] // "null") else "null" end')
	log "scenario14: observed wire error code: $error_code"

	check "scenario14: suggest_difficulty(1000000000) clamps to maxdiff (observed: $suggested)" \
		"$([[ "$suggested" == "4096" ]] && echo true || echo false)"
	check "scenario14: a random-nonce submit at that pinned difficulty is still rejected 'Above target' (observed: '$error_text')" \
		"$(printf '%s' "$error_text" | grep -qi "Above target" && echo true || echo false)"
	check "scenario14: submit reply is not a success (observed result: ${result_ok:-<none>})" \
		"$([[ "$result_ok" != "true" ]] && echo true || echo false)"
	check "scenario14: submit reply error code is 23/SE_HIGH_DIFF (observed: $error_code)" \
		"$([[ "$error_code" == "23" ]] && echo true || echo false)"

	sleep 1
	local shares; shares=$(diffpool_user_shares "$user1")
	check "scenario14: logs/users/$user1 shares stayed at 0 after the rejected submit (observed: ${shares:-0})" \
		"$([[ "${shares:-0}" == "0" ]] && echo true || echo false)"

	local user2="diffprobe-s14-zero"
	probe_json=$(diffprobe --user "$user2" --password x --suggest 0)
	log "scenario14 (suggest 0, fresh connection): raw probe JSON: $probe_json"
	suggested=$(printf '%s' "$probe_json" | jq -r '.suggest_reply_difficulty // "null"')
	check "scenario14: suggest_difficulty(0) clamps to the pool mindiff on a fresh connection (observed: $suggested)" \
		"$([[ "$suggested" == "2" ]] && echo true || echo false)"
}

# diffpool_client_id WORKERNAME -> the client id the difficulty-policy pool
# logged for the LAST "Authorised client <id> ... worker WORKERNAME as user"
# line, or nothing if there is none. Lets a scenario pick out the pool-log
# lines for exactly one probe connection by id, never by line counting.
diffpool_client_id() {
	local worker="$1"
	[[ -f "$DIFFLOGDIR/e2e-diff.log" ]] || return 0
	grep -F "worker $worker as user" "$DIFFLOGDIR/e2e-diff.log" 2>/dev/null \
		| grep "Authorised client " | tail -n1 \
		| sed -E 's/.*Authorised client ([^ ]+) .*/\1/'
}

# diffpool_client_lines ID PATTERN -> number of pool-log lines of the form
# "Client <ID> <PATTERN>" (the id is followed by a space, so id 1 never
# matches id 12).
diffpool_client_lines() {
	local id="$1" pattern="$2"
	[[ -f "$DIFFLOGDIR/e2e-diff.log" ]] || { printf '0'; return 0; }
	grep -cE "Client ${id} ${pattern}" "$DIFFLOGDIR/e2e-diff.log" 2>/dev/null || true
}

# Scenario 17: a d=/diff= password pins the difficulty, so
# mining.suggest_difficulty on that connection is ignored (one NOTICE) and
# the share is credited at the pinned difficulty.
scenario_17_pin_vs_suggest() {
	log "=== Scenario 17: password d= pin survives mining.suggest_difficulty ==="
	local addr; addr=$(bch_wallet getnewaddress "scenario17")
	local worker="${addr}.pin"
	local probe_json
	probe_json=$(diffprobe --user "$worker" --password d=64 --suggest 4096 --suggest-wait 3 --submit)
	log "scenario17: raw probe JSON: $probe_json"

	local after_auth after_suggest reply_id reply_ok
	after_auth=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
	after_suggest=$(printf '%s' "$probe_json" | jq -r '.set_difficulty_after_suggest | length')
	reply_id=$(printf '%s' "$probe_json" | jq -r '.submit_reply.id // "null"')
	reply_ok=$(printf '%s' "$probe_json" | jq -r '.submit_reply | if . == null then "false" elif has("result") and has("error") then "true" else "false" end')
	check "scenario17: password d=64 starts the connection at 64 (observed $after_auth)" \
		"$([[ "$after_auth" == "64" ]] && echo true || echo false)"
	check "scenario17: no mining.set_difficulty followed the suggest_difficulty(4096) (observed $after_suggest)" \
		"$([[ "$after_suggest" == "0" ]] && echo true || echo false)"
	check "scenario17: no 4096 push ever arrived and the last difficulty is 64 (set_difficulty: $(printf '%s' "$probe_json" | jq -c '.set_difficulty'))" \
		"$(printf '%s' "$probe_json" | jq -r '(.set_difficulty | (index(4096) == null) and (.[-1] == 64))')"
	check "scenario17: the submit after the ignored suggest got a well-formed JSON-RPC reply (id $reply_id)" \
		"$([[ "$reply_id" == "4" && "$reply_ok" == "true" ]] && echo true || echo false)"

	sleep 1
	local rec diff_field
	rec=$(diffpool_sharelog_record "$worker")
	log "scenario17: sharelog record: $rec"
	diff_field=$(printf '%s' "$rec" | jq -r '.diff // "null"')
	check "scenario17: sharelog record for the worker has diff 64 (observed $diff_field)" \
		"$(printf '%s' "$rec" | jq -r '(.diff == 64)')"

	local id; id=$(diffpool_client_id "$worker")
	check "scenario17: the pool log names a client id for $worker (observed '${id:-<none>}')" \
		"$([[ -n "$id" ]] && echo true || echo false)"
	local n
	n=$(diffpool_client_lines "${id:-NOID}" "ignored suggest_difficulty: difficulty pinned to 64 via password parameter")
	check "scenario17: exactly one ignored-suggest NOTICE for client ${id:-?} (observed $n)" \
		"$([[ "$n" == "1" ]] && echo true || echo false)"
	n=$(diffpool_client_lines "${id:-NOID}" "set difficulty to 64 via password parameter \\(pinned\\)")
	check "scenario17: exactly one '(pinned)' notice at 64 for client ${id:-?} (observed $n)" \
		"$([[ "$n" == "1" ]] && echo true || echo false)"
}

# Scenario 18: the password-difficulty notices. Each probe is mapped to its
# client id through its unique worker name in the Authorised-client line.
scenario_18_password_diff_notices() {
	log "=== Scenario 18: password difficulty notices ==="
	local probe_json id n observed

	# Malformed token: one fixed-text NOTICE, no password text, vardiff start.
	probe_json=$(diffprobe --user "diffprobe-n18-bad" --password "d=10M")
	observed=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
	sleep 1
	id=$(diffpool_client_id "diffprobe-n18-bad")
	log "scenario18 (d=10M): client id '${id:-<none>}' diff_after_auth=$observed"
	check "scenario18: d=10M leaves the client on startdiff 8 (observed $observed)" \
		"$([[ "$observed" == "8" ]] && echo true || echo false)"
	check "scenario18: d=10M -- the pool log names a client id (observed '${id:-<none>}')" \
		"$([[ -n "$id" ]] && echo true || echo false)"
	n=$(diffpool_client_lines "${id:-NOID}" "ignored password difficulty token: not a valid d= or diff= value")
	check "scenario18: d=10M yields exactly one ignored-token NOTICE (observed $n)" \
		"$([[ "$n" == "1" ]] && echo true || echo false)"
	n=$(diffpool_client_lines "${id:-NOID}" "set difficulty to .* via password parameter")
	check "scenario18: d=10M yields no 'set difficulty ... via password parameter' line (observed $n)" \
		"$([[ "$n" == "0" ]] && echo true || echo false)"
	check "scenario18: the pool log never contains the password text '10M'" \
		"$(grep -qF '10M' "$DIFFLOGDIR/e2e-diff.log" 2>/dev/null && echo false || echo true)"

	# Valid, unclamped.
	probe_json=$(diffprobe --user "diffprobe-n18-ok" --password "d=64")
	observed=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
	sleep 1
	id=$(diffpool_client_id "diffprobe-n18-ok")
	n=$(diffpool_client_lines "${id:-NOID}" "set difficulty to 64 via password parameter \\(pinned\\)$")
	check "scenario18: d=64 starts at 64 (observed $observed)" \
		"$([[ "$observed" == "64" ]] && echo true || echo false)"
	check "scenario18: d=64 yields exactly one '(pinned)' notice at 64 (client '${id:-<none>}', observed $n)" \
		"$([[ -n "$id" && "$n" == "1" ]] && echo true || echo false)"

	# Valid, clamped up to mindiff.
	probe_json=$(diffprobe --user "diffprobe-n18-clamp" --password "d=1")
	observed=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
	sleep 1
	id=$(diffpool_client_id "diffprobe-n18-clamp")
	n=$(diffpool_client_lines "${id:-NOID}" "set difficulty to 2 via password parameter \\(pinned, requested 1\\)$")
	check "scenario18: d=1 is applied as mindiff 2 (observed $observed)" \
		"$([[ "$observed" == "2" ]] && echo true || echo false)"
	check "scenario18: d=1 yields exactly one 'set difficulty to 2 ... (pinned, requested 1)' notice (client '${id:-<none>}', observed $n)" \
		"$([[ -n "$id" && "$n" == "1" ]] && echo true || echo false)"

	# Plain password: nothing password-difficulty related is logged.
	probe_json=$(diffprobe --user "diffprobe-n18-plain" --password "x")
	observed=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth // "null"')
	sleep 1
	id=$(diffpool_client_id "diffprobe-n18-plain")
	n=$(diffpool_client_lines "${id:-NOID}" "(set difficulty to .* via password parameter|ignored password difficulty token)")
	check "scenario18: password x starts at startdiff 8 (observed $observed)" \
		"$([[ "$observed" == "8" ]] && echo true || echo false)"
	check "scenario18: password x logs no password-difficulty line (client '${id:-<none>}', observed $n)" \
		"$([[ -n "$id" && "$n" == "0" ]] && echo true || echo false)"
}

# Scenario 19: the pin lasts for the life of the connection. The pool accepts
# one mining.authorize per connection, so a second one sent after the first
# reply gets no success reply and no difficulty push, and the connection
# stays up at the pinned difficulty.
scenario_19_second_authorize_keeps_pin() {
	log "=== Scenario 19: a second authorize keeps the password d= pin ==="
	local probe_json first last connected

	probe_json=$(diffprobe --user "diffprobe-n19-twice" --password d=64 \
		--reauth-password x --timeout 3)
	log "scenario19: raw probe JSON: $probe_json"
	first=$(printf '%s' "$probe_json" | jq -r '.diff_after_auth | tostring')
	last=$(printf '%s' "$probe_json" | jq -r '.set_difficulty[-1] | tostring')
	connected=$(printf '%s' "$probe_json" | jq -r '.connected | tostring')
	check "scenario19: d=64 starts the connection at 64 (observed $first)" \
		"$([[ "$first" == "64" ]] && echo true || echo false)"
	check "scenario19: a second authorize gets no success reply and no set_difficulty (reply $(printf '%s' "$probe_json" | jq -c '.reauth_result'), pushes $(printf '%s' "$probe_json" | jq -c '.set_difficulty_after_reauth'))" \
		"$(printf '%s' "$probe_json" | jq -r '(.reauth_result != true) and (.set_difficulty_after_reauth | length == 0)')"
	check "scenario19: the difficulty is still 64 (observed $last)" \
		"$([[ "$last" == "64" ]] && echo true || echo false)"
	check "scenario19: the connection stayed up (observed $connected)" \
		"$([[ "$connected" == "true" ]] && echo true || echo false)"
}

# ---------------------------------------------------------------------------
# Scenario 15: per-worker reject counters and disconnect reasons.
#
# Runs testing/reject_stats_regression.py against the difficulty-policy pool
# (low mindiff/startdiff, so random-nonce submits are reliable rejects and a
# short update_interval keeps the users-file polls quick). The probe prints
# one PASS:/FAIL: line per check; each line becomes one harness assertion.
# ---------------------------------------------------------------------------
scenario_15_reject_stats() {
	log "=== Scenario 15: reject counters and disconnect reasons ==="
	local reject_addr conn_addr out="$WORKDIR/reject-stats.out" rc=0 line
	reject_addr=$(bch_wallet getnewaddress "scenario15-reject")
	conn_addr=$(bch_wallet getnewaddress "scenario15-conn")

	python3 "$SCRIPT_DIR/reject_stats_regression.py" \
		--host 127.0.0.1 --port "$DIFFPOLICY_STRATUM_PORT" \
		--logdir "$DIFFLOGDIR" --log "$DIFFLOGDIR/e2e-diff.log" \
		--reject-addr "$reject_addr" --conn-addr "$conn_addr" \
		>"$out" 2>"$out.err" || rc=$?
	cat "$out.err" >&2

	while IFS= read -r line; do
		case "$line" in
			PASS:*) check "scenario15: ${line#PASS: }" true ;;
			FAIL:*) check "scenario15: ${line#FAIL: }" false ;;
		esac
	done <"$out"
	check "scenario15: reject_stats_regression.py exited 0 (rc=$rc)" \
		"$([[ "$rc" -eq 0 ]] && echo true || echo false)"
}

# ---------------------------------------------------------------------------
# Scenario 16: a restored round best at or above the network difficulty does
# not survive a restart.
#
# Round bests are persisted in the users file and read back at startup, when
# the network difficulty is not known yet. The daemon drops any restored
# round best at or above it once the first workbase arrives. To prove that,
# stop the main pool, hand-edit scenario 8's finder file so the user and its
# first worker carry bestshare = 10 x networkdiff, and start it again. The
# pool-wide round best in pool.status gets the same treatment.
#
# The user is re-authorised with a bare subscribe/authorize probe rather than
# a miner: stats are only written for authorised users, and a miner's share
# would almost certainly solve a block at this regtest's difficulty floor,
# whose finder reset would zero the round best whether or not the restart
# path works. The clamp's own log line pins the cause.
#
# bestever is set to 20 x networkdiff, above the edited bestshare, so the
# loader's "raise bestever to at least bestshare" step leaves it alone and
# "unchanged" means exactly the value written here.
# ---------------------------------------------------------------------------
scenario_16_restored_bestshare_clamped() {
	log "=== Scenario 16: restored round best at or above networkdiff is dropped on restart ==="
	local addr="$SCENARIO8_ADDR_A" file nd bs be wname
	if [[ -z "$addr" ]]; then
		check "scenario16: scenario 8's finder address is available" "false"
		return
	fi
	file="$LOGDIR/users/$addr"

	if [[ -n "$DAEMON_PID" ]] && kill -0 "$DAEMON_PID" >/dev/null 2>&1; then
		kill "$DAEMON_PID" >/dev/null 2>&1 || true
		wait "$DAEMON_PID" 2>/dev/null || true
	fi
	DAEMON_PID=""

	if [[ ! -f "$file" ]]; then
		check "scenario16: users file for $addr exists after stopping the pool" "false"
		return
	fi
	nd=$(jq -r '.networkdiff // 0' "$file")
	bs=$(awk -v n="$nd" 'BEGIN{printf "%.6f", n * 10}')
	be=$(awk -v n="$nd" 'BEGIN{v = n * 20; printf "%d", (v == int(v)) ? v : int(v) + 1}')
	jq --argjson bs "$bs" --argjson be "$be" \
		'.bestshare = $bs | .bestever = $be | .worker[0].bestshare = $bs | .worker[0].bestever = $be' \
		"$file" >"$file.edit"
	mv "$file.edit" "$file"
	wname=$(jq -r '.worker[0].workername // ""' "$file")
	log "scenario16: wrote bestshare=$bs bestever=$be (networkdiff $nd) for $addr and $wname"

	# The pool-wide round best is restored from pool.status's "bestshare",
	# which the loader only accepts as an integer, so write the ceiling of
	# 10 x networkdiff (at least 1, still above networkdiff on regtest).
	# jq -c keeps one JSON object per line, the layout the loader splits on.
	local pfile="$LOGDIR/pool/pool.status" pbs
	pbs=$(awk -v n="$nd" 'BEGIN{v = n * 10; v = (v == int(v)) ? v : int(v) + 1; if (v < 1) v = 1; printf "%d", v}')
	if [[ -f "$pfile" ]] && jq -c --argjson b "$pbs" 'if has("bestshare") then .bestshare = $b else . end' \
		"$pfile" >"$pfile.edit"; then
		mv "$pfile.edit" "$pfile"
		check "scenario16: pool.status carries the edited pool round best before restart" \
			"$([[ "$(pool_status_field bestshare)" == "$pbs" ]] && echo true || echo false)"
	else
		rm -f "$pfile.edit"
		check "scenario16: pool.status carries the edited pool round best before restart" "false"
	fi
	log "scenario16: wrote pool.status bestshare=$pbs (networkdiff $nd)"

	start_ckpool
	stratum_probe "${addr}.w1" x >/dev/null 2>&1 || true

	local post
	if post=$(wait_for_user_field "$addr" '.networkdiff < 1e15 and .bestshare < .networkdiff and .worker[0].bestshare < .networkdiff' 150); then
		check "scenario16: restored bestshare is below networkdiff for the user and worker after restart" "true"
	else
		check "scenario16: restored bestshare is below networkdiff for the user and worker after restart" "false"
	fi
	log "scenario16: after restart bestshare=$(printf '%s' "$post" | jq -r '.bestshare // -1') worker bestshare=$(printf '%s' "$post" | jq -r '.worker[0].bestshare // -1') networkdiff=$(printf '%s' "$post" | jq -r '.networkdiff // -1')"

	local post_be post_wbe
	post_be=$(printf '%s' "$post" | jq -r '.bestever // -1')
	post_wbe=$(printf '%s' "$post" | jq -r '.worker[0].bestever // -1')
	check "scenario16: user bestever is unchanged (expected $be, observed $post_be)" \
		"$([[ "$post_be" == "$be" ]] && echo true || echo false)"
	check "scenario16: worker bestever is unchanged (expected $be, observed $post_wbe)" \
		"$([[ "$post_wbe" == "$be" ]] && echo true || echo false)"

	local clamp_log
	# Nothing is restored before this restart in a fresh run, so every clamp
	# line in the log comes from it.
	clamp_log=$(grep -F "Dropping restored round best" "$LOGDIR/e2e.log" 2>/dev/null || true)
	printf '%s\n' "$clamp_log" >&2
	check "scenario16: the daemon logged dropping the user's restored round best" \
		"$(printf '%s' "$clamp_log" | grep -qF "for user $addr " && echo true || echo false)"
	check "scenario16: the daemon logged dropping the worker's restored round best" \
		"$(printf '%s' "$clamp_log" | grep -qF "for worker $wname " && echo true || echo false)"

	# pool.status still holds the edited value until the first stats write
	# after the clamp, so poll until it drops below networkdiff.
	local post_pbs="" waited=0 pool_ok="false"
	while [[ $waited -lt 150 ]]; do
		post_pbs=$(pool_status_field bestshare 2>/dev/null || true)
		if [[ -n "$post_pbs" ]] && awk -v b="$post_pbs" -v n="$nd" 'BEGIN{exit !(b + 0 < n + 0)}'; then
			pool_ok="true"
			break
		fi
		waited=$((waited + 1))
		sleep 1
	done
	check "scenario16: restored pool round best is below networkdiff after restart (observed ${post_pbs:-<none>}, networkdiff $nd)" "$pool_ok"
	check "scenario16: the daemon logged dropping the restored pool round best" \
		"$(grep -qF "Dropping restored pool round best" "$LOGDIR/e2e.log" 2>/dev/null && echo true || echo false)"
}

# ---------------------------------------------------------------------------
# PROP-shaped instance scenarios
# ---------------------------------------------------------------------------
scenario_20_prop_fifty_percent_split() {
	log "=== Scenario 20: PROP instance, poolfee $PROP_FEE_PCT, payroll output ==="
	local payroll miner hash
	payroll=$(bch_wallet getnewaddress "prop-payroll")
	miner=$(bch_wallet getnewaddress "scenario20")
	write_prop_conf prop "$PROP_STRATUM_PORT" "$payroll" default
	start_prop_pool

	check "scenario20 (PROP): startup log shows the operator fee line" \
		"$(grep -q "${PROP_FEE_PCT}.0 percent pool operator fee to $payroll" "$PROPLOGDIR/e2e-prop.log" 2>/dev/null && echo true || echo false)"

	hash=$(MINER_PORT="$PROP_STRATUM_PORT" mine_block_as "${miner}.w1")
	assert_split "scenario20 (PROP 50/50)" "$hash" "$miner" "$PROP_FEE_PCT" "$payroll"

	kill "$PROP_PID" >/dev/null 2>&1 || true
	wait "$PROP_PID" 2>/dev/null || true
	PROP_PID=""
}

scenario_21_poolfee_fail_closed() {
	log "=== Scenario 21: invalid pooladdress with poolfee > 0 ==="
	local bad="bchreg:notavalidaddress" pid i rc=""
	local port=$((PROP_STRATUM_PORT + 1))

	# Default (strict): the daemon must exit non-zero instead of paying the
	# finder 100%.
	write_prop_conf strict "$port" "$bad" default
	"$CKPOOL_BIN" -B -c "$PROPCONF" -s "$PROPSOCKDIR" -n e2e-strict -l 7 -L \
		>"$WORKDIR/ckpool-strict.stdout.log" 2>&1 &
	pid=$!
	for i in $(seq 1 60); do
		kill -0 "$pid" >/dev/null 2>&1 || break
		sleep 0.5
	done
	if kill -0 "$pid" >/dev/null 2>&1; then
		kill "$pid" >/dev/null 2>&1 || true
		wait "$pid" 2>/dev/null || true
		check "scenario21: strict default exits on an invalid pooladdress" "false"
	else
		wait "$pid" 2>/dev/null && rc=0 || rc=$?
		check "scenario21: strict default exits non-zero on an invalid pooladdress (rc=$rc)" \
			"$([[ "$rc" != "0" ]] && echo true || echo false)"
	fi
	check "scenario21: strict exit names the address in the log" \
		"$(grep -q "$bad" "$PROPLOGDIR/e2e-strict.log" 2>/dev/null && echo true || echo false)"

	# poolfee set with no pooladdress at all is fatal too.
	write_prop_conf missing "$port" "-" default
	"$CKPOOL_BIN" -B -c "$PROPCONF" -s "$PROPSOCKDIR" -n e2e-missing -l 7 -L \
		>"$WORKDIR/ckpool-missing.stdout.log" 2>&1 &
	pid=$!
	for i in $(seq 1 60); do
		kill -0 "$pid" >/dev/null 2>&1 || break
		sleep 0.5
	done
	if kill -0 "$pid" >/dev/null 2>&1; then
		kill "$pid" >/dev/null 2>&1 || true
		wait "$pid" 2>/dev/null || true
		check "scenario21: strict default exits when pooladdress is missing" "false"
	else
		wait "$pid" 2>/dev/null && rc=0 || rc=$?
		check "scenario21: strict default exits non-zero when pooladdress is missing (rc=$rc)" \
			"$([[ "$rc" != "0" ]] && echo true || echo false)"
	fi

	# poolfee_strict=false: the old warn-and-disable behaviour, daemon runs.
	write_prop_conf loose "$port" "$bad" false
	"$CKPOOL_BIN" -B -c "$PROPCONF" -s "$PROPSOCKDIR" -n e2e-loose -l 7 -L \
		>"$WORKDIR/ckpool-loose.stdout.log" 2>&1 &
	pid=$!
	if wait_for_tcp 127.0.0.1 "$port" 60; then
		check "scenario21: poolfee_strict=false starts despite an invalid pooladdress" "true"
	else
		check "scenario21: poolfee_strict=false starts despite an invalid pooladdress" "false"
	fi
	kill "$pid" >/dev/null 2>&1 || true
	wait "$pid" 2>/dev/null || true
}

# ---------------------------------------------------------------------------
# Scenario 24: the node's maxtime, or a 600 s fallback, caps share ntime.
#
# A node states the latest block time it will accept as getblocktemplate
# "maxtime"; a block stamped later is rejected as time-too-new and the reward
# is lost. With no maxtime, the pool caps the roll at 600 s past the template
# time. BCHN 29.2.0 sends no maxtime, so the probe first checks that fallback
# on the difficulty-policy pool: job ntime + 601 is rejected as "Ntime out of
# range", job ntime + 600 is not. Then a pool reaches bitcoind through
# testing/maxtime_regression.py's proxy, which adds a fixed maxtime 900 s ahead,
# further out than the fallback. The probe submits at maxtime + 1 (each
# rejected as "Ntime out of range") and at maxtime (answered, and not an ntime
# reject), so the node's limit is honoured past the fallback. The pool log must
# show no block solve refused for its ntime. Runs last, with its own pool, so
# nothing it does can touch the scenarios before it.
# ---------------------------------------------------------------------------
scenario_24_node_maxtime() {
	log "=== Scenario 24: node maxtime or the 600 s fallback caps share ntime ==="
	local conf="$WORKDIR/ckpool-mt.conf" sockdir="$WORKDIR/sock-mt/" logdir="$WORKDIR/logs-mt"
	local out="$WORKDIR/maxtime.out" maxtime user rc=0 frc=0 line height_before height_after
	mkdir -p "$sockdir"
	user="$(bch_wallet getnewaddress "scenario24").w1"

	# No maxtime from the node: the fixed 600 s roll past the job time
	python3 "$SCRIPT_DIR/maxtime_regression.py" probe \
		--port "$DIFFPOLICY_STRATUM_PORT" --user "$user" --roll 600 \
		>"$out.fallback" 2>"$out.fallback.err" || frc=$?
	cat "$out.fallback.err" >&2
	while IFS= read -r line; do
		case "$line" in
			PASS:*) check "scenario24 fallback: ${line#PASS: }" true ;;
			FAIL:*) check "scenario24 fallback: ${line#FAIL: }" false ;;
			*) log "scenario24 fallback: $line" ;;
		esac
	done <"$out.fallback"
	check "scenario24 fallback: maxtime_regression.py exited 0 (rc=$frc)" \
		"$([[ "$frc" -eq 0 ]] && echo true || echo false)"

	maxtime=$(( $(date +%s) + 900 ))
	log "scenario24: node template time fields: $(bch_cli getblocktemplate 2>/dev/null |
		jq -c '{curtime, mintime, maxtime, mutable}' 2>/dev/null)"

	python3 "$SCRIPT_DIR/maxtime_regression.py" proxy \
		--listen-port "$MAXTIME_PROXY_PORT" --rpc-port "$RPC_PORT" --maxtime "$maxtime" \
		>"$WORKDIR/maxtime-proxy.log" 2>&1 &
	MAXTIME_PROXY_PID=$!
	if ! wait_for_tcp 127.0.0.1 "$MAXTIME_PROXY_PORT" 30; then
		check "scenario24: maxtime proxy came up" "false"
		return
	fi

	jq -n \
		--arg url "127.0.0.1:$MAXTIME_PROXY_PORT" \
		--arg auth "$RPC_USER" \
		--arg pass "$RPC_PASS" \
		--arg bchaddress "$POOL_ADDR" \
		--arg pooladdress "$FEE_ADDR" \
		--arg serverurl "127.0.0.1:$MAXTIME_STRATUM_PORT" \
		--arg logdir "$logdir" \
		--argjson poolfee "$POOLFEE_PCT" \
		'{
			btcd: [ { url: $url, auth: $auth, pass: $pass, notify: false } ],
			bchaddress: $bchaddress,
			pooladdress: $pooladdress,
			poolfee: $poolfee,
			btcsig: "/regtest-e2e-mt/",
			blockpoll: 100,
			donation: 0,
			nonce1length: 4,
			nonce2length: 8,
			update_interval: 30,
			serverurl: [ $serverurl ],
			mindiff: 1,
			startdiff: 1,
			maxdiff: 0,
			logdir: $logdir
		}' >"$conf"
	"$CKPOOL_BIN" -B -c "$conf" -s "$sockdir" -n e2e-mt -l 7 -L \
		>"$WORKDIR/ckpool-mt.stdout.log" 2>&1 &
	MAXTIME_PID=$!
	if ! wait_for_tcp 127.0.0.1 "$MAXTIME_STRATUM_PORT" 60; then
		check "scenario24: maxtime pool came up" "false"
		return
	fi

	height_before=$(bch_cli getblockcount)
	python3 "$SCRIPT_DIR/maxtime_regression.py" probe \
		--port "$MAXTIME_STRATUM_PORT" --user "$user" --maxtime "$maxtime" \
		>"$out" 2>"$out.err" || rc=$?
	height_after=$(bch_cli getblockcount)
	cat "$out.err" >&2
	while IFS= read -r line; do
		case "$line" in
			PASS:*) check "scenario24: ${line#PASS: }" true ;;
			FAIL:*) check "scenario24: ${line#FAIL: }" false ;;
			*) log "scenario24: $line" ;;
		esac
	done <"$out"
	check "scenario24: maxtime_regression.py exited 0 (rc=$rc)" \
		"$([[ "$rc" -eq 0 ]] && echo true || echo false)"
	check "scenario24: the pool's templates came through the proxy with maxtime $maxtime" \
		"$(grep -q "^getblocktemplate curtime [0-9]* maxtime $maxtime\$" "$WORKDIR/maxtime-proxy.log" 2>/dev/null && echo true || echo false)"
	log "scenario24: first proxied template: $(grep -m1 '^getblocktemplate' "$WORKDIR/maxtime-proxy.log" 2>/dev/null)"
	# No found block is ever refused for its ntime here: every ntime
	# submitted is inside the node's maxtime, or one second past it. The
	# unhashed burst is below network difficulty, so nothing reaches the node
	# and its height stays put (no miner runs in this scenario).
	check "scenario24: the pool log exists and never refused a block solve for its ntime" \
		"$([[ -s "$logdir/e2e-mt.log" ]] && ! grep -q "Not submitting block solve with out of range ntime" "$logdir/e2e-mt.log" && echo true || echo false)"
	check "scenario24: node height unchanged across the over-limit burst ($height_before -> $height_after)" \
		"$([[ -n "$height_before" && "$height_before" == "$height_after" ]] && echo true || echo false)"

	kill "$MAXTIME_PID" >/dev/null 2>&1 || true
	wait "$MAXTIME_PID" 2>/dev/null || true
	MAXTIME_PID=""
	kill "$MAXTIME_PROXY_PID" >/dev/null 2>&1 || true
	wait "$MAXTIME_PROXY_PID" 2>/dev/null || true
	MAXTIME_PROXY_PID=""
}

# ---------------------------------------------------------------------------
# Scenario 25: a daemonised (-D) start keeps writing its log file.
#
# -D forks and the parent exits, so the log file is only written if the
# logger runs in the process that keeps going. Its btcd points at a port
# nothing listens on, so only that surviving process logs the connection
# failures looked for here: lines written before the fork can't satisfy the
# check. No bitcoind is needed.
# ---------------------------------------------------------------------------
stop_daemonised() {
	local i

	[[ -n "$DAEMONISE_PID" ]] || return 0
	if kill -0 "$DAEMONISE_PID" >/dev/null 2>&1; then
		kill "$DAEMONISE_PID" >/dev/null 2>&1 || true
		# Not a child of this shell, so poll rather than wait
		for i in $(seq 1 40); do
			kill -0 "$DAEMONISE_PID" >/dev/null 2>&1 || break
			sleep 0.25
		done
		kill -9 "$DAEMONISE_PID" >/dev/null 2>&1 || true
	fi
	DAEMONISE_PID=""
}

scenario_25_daemonise_keeps_logging() {
	log "=== Scenario 25: a daemonised (-D) start writes its log file ==="
	local dir="$WORKDIR/daemonise" sockdir logdir conf logfile pidfile
	local i rc=0 lines=0 found=false

	sockdir="$dir/sock/"
	logdir="$dir/logs"
	conf="$dir/ckpool.conf"
	logfile="$logdir/e2e-daemon.log"
	pidfile="${sockdir}main.pid"
	mkdir -p "$sockdir"
	chmod 0750 "$dir/sock"

	jq -n \
		--arg serverurl "127.0.0.1:$DAEMONISE_PORT" \
		--arg logdir "$logdir" \
		'{
			btcd: [ { url: "127.0.0.1:1", auth: "user", pass: "pass", notify: false } ],
			bchaddress: "bchreg:qpm2qsznhks23z7629mms6s4cwef74vcwvgpseywxy",
			serverurl: [ $serverurl ],
			mindiff: 1,
			startdiff: 1,
			logdir: $logdir
		}' >"$conf"

	"$CKPOOL_BIN" -B -D -c "$conf" -s "$sockdir" -n e2e-daemon -l 7 \
		>"$dir/stdout.log" 2>&1 || rc=$?
	check "scenario25: the -D start returns 0 to the shell (rc=$rc)" \
		"$([[ $rc -eq 0 ]] && echo true || echo false)"

	for i in $(seq 1 40); do
		[[ -s "$pidfile" ]] && break
		sleep 0.25
	done
	DAEMONISE_PID=$(cat "$pidfile" 2>/dev/null || true)
	check "scenario25: the pid file names the running daemon (pid ${DAEMONISE_PID:-<none>})" \
		"$([[ "$DAEMONISE_PID" =~ ^[0-9]+$ ]] && kill -0 "$DAEMONISE_PID" >/dev/null 2>&1 && echo true || echo false)"

	for i in $(seq 1 60); do
		if grep -qE "Failed to connect socket to 127\.0\.0\.1:1 |No bitcoinds active" "$logfile" 2>/dev/null; then
			found=true
			break
		fi
		sleep 0.5
	done
	[[ -f "$logfile" ]] && lines=$(wc -l <"$logfile")
	check "scenario25: the daemonised process logs its btcd failures to $logfile ($((lines)) lines)" "$found"

	stop_daemonised
}

summary() {
	echo
	echo "===================================================================="
	printf '%d/%d assertions passed\n' "$((TESTS_RUN - TESTS_FAILED))" "$TESTS_RUN"
	echo "===================================================================="

	[[ $TESTS_FAILED -eq 0 ]]
}

# ---------------------------------------------------------------------------
# wait_for_log_line FIXED_TEXT FILE -> true once FILE holds FIXED_TEXT (10 s)
wait_for_log_line() {
	local i
	for i in $(seq 1 20); do
		grep -qF -- "$1" "$2" 2>/dev/null && return 0
		sleep 0.5
	done
	return 1
}

# A user agent or worker name carrying CR/LF must not forge a log line. The
# user agent names a built-in rental pattern so the useragent_diff notice
# logs it, and continues with a fake block line; the worker name, refused for
# its control characters, carries one too. Neither may start a line of the
# pool log, and the API must report the user agent with no control byte left.
# A long user agent is stored cut to 128 bytes: the logger once split a
# message over 510 bytes into several lines, and a padded user agent could
# then start the second one.
scenario_26_log_injection() {
	log "=== Scenario 26: client strings cannot forge log lines ==="
	local fd fd2 line sub="" forged="Solved and confirmed block 1 by forged.probe" clients ua
	local poollog="$LOGDIR/e2e.log" pad

	exec {fd}<>"/dev/tcp/127.0.0.1/$STRATUM_PORT"
	printf '%s\n' '{"id":1,"method":"mining.subscribe","params":["nicehash\n[2026-01-01 00:00:00.000] '"$forged"' on SV1\r\n[2026-01-01 00:00:00.001] cr only\r"]}' >&"$fd"
	while IFS= read -r -t 10 line <&"$fd"; do
		sub+="$line"$'\n'
		[[ "$line" == *'"id":1'* ]] && break
	done

	pad=$(printf 'A%.0s' $(seq 1 600))
	exec {fd2}<>"/dev/tcp/127.0.0.1/$STRATUM_PORT"
	printf '%s\n' '{"id":1,"method":"mining.subscribe","params":["nicehash'"$pad$forged"' padded"]}' >&"$fd2"
	IFS= read -r -t 10 line <&"$fd2" || true
	printf '%s\n' '{"id":2,"method":"mining.authorize","params":["'"$ADDR1"'.w\n[2026-01-01 00:00:00.002] '"$forged"'.w","x"]}' >&"$fd2"
	IFS= read -r -t 10 line <&"$fd2" || true

	# A worker name full of printf conversions is logged as text
	printf '%s\n' '{"id":3,"method":"mining.authorize","params":["'"$ADDR1"'.fmt%s%n%x%p","x"]}' >&"$fd"
	IFS= read -r -t 10 line <&"$fd" || true

	clients=$(ckpmsg_json clients)
	ua=$(jq -r '[.clients[]?.useragent | select(startswith("nicehash?"))][0] // ""' <<<"$clients" 2>/dev/null || true)
	exec {fd}>&- {fd2}>&-
	# The logger writes from its own thread: wait for the padded notice
	for _ in $(seq 1 20); do
		grep -q "matched useragent 'nicehashAAAA" "$poollog" && break
		sleep 0.5
	done

	check "scenario26: the subscribe got a reply" "$([[ "$sub" == *'"id":1'* ]] && echo true || echo false)"
	check "scenario26: the useragent_diff notice logged the user agent" \
		"$(grep -q "matched useragent 'nicehash?\[2026-01-01" "$poollog" && echo true || echo false)"
	check "scenario26: no pool log line starts with an injected stamp" \
		"$(grep -Eq "^\[2026-01-01 00:00:00\.00[0-2]\]" "$poollog" && echo false || echo true)"
	check "scenario26: no pool log message starts with the forged text" \
		"$(grep -Eq "^\[[^]]*\] $forged" "$poollog" && echo false || echo true)"
	check "scenario26: the padded user agent is stored cut to 128 bytes" \
		"$(grep -q "matched useragent 'nicehash${pad:0:120}' for client" "$poollog" && echo true || echo false)"
	check "scenario26: no pool log line holds a carriage return" \
		"$(grep -q $'\r' "$poollog" && echo false || echo true)"
	check "scenario26: the API reports the user agent sanitised (got '${ua:0:40}')" \
		"$([[ "$ua" == "nicehash?[2026-01-01 00:00:00.000] $forged on SV1??[2026-01-01 00:00:00.001] cr only?" ]] && echo true || echo false)"
	check "scenario26: the subscribe is logged once with its source address and port" \
		"$(grep -Eq "\] Client [0-9]+ subscribed from 127\.0\.0\.1:[1-9][0-9]* useragent 'nicehash\?\[2026-01-01 00:00:00\.000\] $forged on SV1\?\?\[2026-01-01 00:00:00\.001\] cr only\?'\$" "$poollog" && echo true || echo false)"
	check "scenario26: a worker name of printf conversions is logged as text" \
		"$(wait_for_log_line "worker $ADDR1.fmt%s%n%x%p as user" "$poollog" && echo true || echo false)"
	check "scenario26: the API user agent has no control byte" \
		"$([[ -n "$ua" && "$ua" != *[[:cntrl:]]* ]] && echo true || echo false)"
}

main() {
	if [[ "${1:-}" == "--daemonise-only" ]]; then
		DAEMONISE_ONLY=1
	elif [[ -n "${1:-}" ]]; then
		echo "Usage: $0 [--daemonise-only]" >&2
		exit 2
	fi
	prereq_check
	WORKDIR=$(mktemp -d "${TMPDIR:-/tmp}/cashstratum-e2e.XXXXXX")
	log "workdir: $WORKDIR"

	if [[ $DAEMONISE_ONLY -eq 1 ]]; then
		scenario_25_daemonise_keeps_logging
		summary
		return
	fi

	start_bitcoind
	mature_chain_and_addresses
	write_ckpool_conf
	start_ckpool

	scenario_1_prefixed_cashaddr
	scenario_2_bare_cashaddr
	scenario_3_legacy
	scenario_4_fallback
	scenario_5_typo_rejected
	scenario_5b_legacy_typo_rejected
	scenario_6_uppercase_same_user
	scenario_7_multi_worker
	scenario_8_per_user_round_independence
	scenario_9_prefixed_and_bare_same_user
	scenario_10_coinbase_scriptsig
	scenario_22_p2sh32_payout
	scenario_26_log_injection

	scenario_20_prop_fifty_percent_split
	scenario_21_poolfee_fail_closed
	scenario_23_p2sh32_pool_and_fee
	scenario_25_daemonise_keeps_logging

	write_diffpolicy_conf
	start_diffpolicy_pool

	scenario_11_reject_below_diff
	scenario_12_password_diff_table
	scenario_13_override_lookup
	scenario_14_suggest_difficulty
	scenario_15_reject_stats
	scenario_16_restored_bestshare_clamped
	scenario_17_pin_vs_suggest
	scenario_18_password_diff_notices
	scenario_19_second_authorize_keeps_pin
	scenario_24_node_maxtime

	summary
}

main "$@"
