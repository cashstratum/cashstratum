#!/usr/bin/env bash
#
# sv2-regtest-e2e.sh -- end-to-end Stratum V2 gate on BCHN regtest.
#
# Path under test:
#
#   testing/minerd (SV1 CPU miner)
#     -> Stratum Reference Implementation translator (SV1 -> SV2, extended channel)
#       -> CashStratum -B built with --enable-sv2 (sv2url on loopback)
#         -> BCHN regtest
#
# The translator is an independent SV2 implementation, so an accepted share and
# a block with the right coinbase show that CashStratum's job, coinbase prefix /
# suffix, merkle path and version-rolling handling interoperate with it, which
# the unit and handshake-only interop tests cannot show.
#
# Every accepted share is also a regtest block: channel difficulty is floored at
# 1.0 and regtest network difficulty is 1.0. The translator is therefore told
# the miner hashes at CPU scale (about 4.3e8 H/s -> channel difficulty 1); the
# translator's sample 10 TH/s would ask for a difficulty no CPU ever reaches.
#
# Checks:
#   1. daemon log: "SV2 mining listen enabled", "SV2 SetupConnection ok"
#   2. the translator logs SubmitShares.Success
#   3. at least two regtest blocks solved, each coinbase paying the CashAddr
#      given as user_identity with the configured fee split, the second one
#      after an external tip change
#   4. optional leg: translator with required_extensions=[2], run only when the
#      source answers RequestExtensions: the pool replies RequestExtensions.Error
#      listing 2 as unsupported, and the client refuses that upstream
#   5. standard channel (test/sv2_miner, built on demand): a raw SV2 client
#      opens a standard channel, mines on the merkle root it is sent, and gets
#      SubmitShares.Success; the daemon logs the share accepted, and the block
#      it makes pays that channel's user_identity with the fee split
#   6. negatives:
#        bad-checksum CashAddr user_identity (translator) -> invalid-username
#        OpenExtendedMiningChannel, min_extranonce_size above the pool's
#        extranonce2 size (sv2_miner) -> unsupported-min-extranonce-size
#        SetupConnection with REQUIRES_VERSION_ROLLING, against a second
#        daemon with version_mask 0 (sv2_miner) -> unsupported-feature-flags,
#        flags = REQUIRES_VERSION_ROLLING; without the flag the same daemon
#        answers Success with REQUIRES_FIXED_VERSION
#   7. P2SH32: a bare or prefixed P2SH32 user_identity opens a solo channel and
#      a 32-byte P2PKH one is refused; in the full profile the translator then
#      mines a block on the bare P2SH32 identity, whose coinbase vout[0] must be
#      exactly OP_HASH256 <32> OP_EQUAL (aa20<hash>87)
#
# Environment:
#   SV2_TRANSLATOR_TARBALL  local copy of the pinned release tarball (still
#                           sha256-verified); skips the download
#   SV2_TRANSLATOR_CACHE    directory that keeps the verified translator tarball
#                           between runs (default: ${XDG_CACHE_HOME:-$HOME/.cache}
#                           /cashstratum-sv2). A cached file is re-checked against
#                           the pinned sha256 on every use and replaced by a fresh
#                           download on a mismatch; an unwritable directory just
#                           means no cache. SV2_TRANSLATOR_TARBALL takes precedence
#   E2E_MINE_TIMEOUT        block-finding ceiling in seconds
#   E2E_STD_TIMEOUT         ceiling for the standard channel client's share
#   E2E_STANDARD_CHANNEL    1 runs the standard channel leg, 0 skips it. By
#                           default it runs only where /proc/cpuinfo shows
#                           sha_ni: without SHA extensions the client takes
#                           around ten minutes per share on four cores
#
#   SV2_E2E_PROFILE         full (default) or hosted. full runs every scenario.
#                           hosted is for 2-core CI runners, where each block
#                           costs about 2^32 hashes at the SV2 difficulty-1
#                           floor: scenario 1 mines block 1 only (the tip
#                           change block 2 is skipped), the standard channel
#                           leg is skipped unless E2E_STANDARD_CHANNEL=1, and
#                           the negatives run as usual
#   E2E_HOSTED_BLOCK_TIMEOUT  hosted profile only: ceiling in seconds for the
#                           block 1 wait (default 2100)
#
# Per-scenario and per-block timings and the miner's hashrate are logged in
# both profiles.
#
# Exit code: 0 all assertions passed, 1 an assertion failed, 2 missing
# prerequisites (nothing was started).

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
REPO_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
CS_BIN="$REPO_ROOT/src/ckpool"
MINERD_BIN="$SCRIPT_DIR/minerd"
SV2_MINER_BIN="$REPO_ROOT/test/sv2_miner"

# Pinned third-party translator. The tarball is verified against the sha256
# below before anything in it is executed.
TRANSLATOR_VERSION="v0.9.2"
TRANSLATOR_URL="https://github.com/stratum-mining/sv2-apps/releases/download/${TRANSLATOR_VERSION}/miner-apps-x86_64-unknown-linux-musl.tar.gz"
TRANSLATOR_SHA256="05afbee4c00149acc5b96dea0a59522cfebfbe1b26dec867f506375efb118ad9"

E2E_CORES=$(nproc 2>/dev/null || sysctl -n hw.ncpu 2>/dev/null || echo 4)
E2E_MINE_TIMEOUT_SCALED=$(( 60 + 2400 / E2E_CORES ))
E2E_MINE_TIMEOUT="${E2E_MINE_TIMEOUT:-$(( E2E_MINE_TIMEOUT_SCALED > 300 ? E2E_MINE_TIMEOUT_SCALED : 300 ))}"
# The standard channel client hashes headers itself, about 2^32 of them per
# share at difficulty 1: a couple of minutes on four cores with SHA extensions.
E2E_STD_TIMEOUT="${E2E_STD_TIMEOUT:-$(( E2E_MINE_TIMEOUT > 900 ? E2E_MINE_TIMEOUT : 900 ))}"

SV2_E2E_PROFILE="${SV2_E2E_PROFILE:-full}"
case "$SV2_E2E_PROFILE" in
full | hosted) ;;
*)
	echo "sv2-regtest-e2e.sh: SV2_E2E_PROFILE must be full or hosted, got '$SV2_E2E_PROFILE'" >&2
	exit 2
	;;
esac
E2E_HOSTED_BLOCK_TIMEOUT="${E2E_HOSTED_BLOCK_TIMEOUT:-2100}"
SUITE_START=$SECONDS

# Ports are distinct from regtest-e2e.sh so a stray process from one script
# cannot be mistaken for the other's. SV2 ports stay below 4000.
RPC_PORT="${SV2_E2E_RPC_PORT:-18743}"
P2P_PORT="${SV2_E2E_P2P_PORT:-18744}"
SV2_PORT="${SV2_E2E_PORT:-3346}"
SV2_PORT_FIXED="${SV2_E2E_PORT_FIXED:-3347}"
# The daemon treats a listen port above 4000 as a high-difficulty port and
# floors every channel there, so no share would ever be found at CPU speed.
for _p in "$SV2_PORT" "$SV2_PORT_FIXED"; do
	if [[ ! "$_p" =~ ^[0-9]+$ ]] || (( _p > 4000 )); then
		echo "sv2-regtest-e2e.sh: SV2 port '$_p' is above 4000 (or not a number); ports above 4000 are highdiff ports and shares would need highdiff difficulty. Use SV2_E2E_PORT / SV2_E2E_PORT_FIXED at or below 4000." >&2
		exit 2
	fi
done
unset _p
TRANSLATOR_PORT=34355
TRANSLATOR_PORT_NEG=34356
TRANSLATOR_PORT_EXT=34357
TRANSLATOR_PORT_P2SH32=34358
WALLET_NAME="sv2e2e"
RPC_USER="sv2e2euser"
RPC_PASS="sv2e2epass"
POOLFEE_PCT=2
INSTANCE="cs-sv2-e2e"
INSTANCE_FIXED="cs-sv2-e2e-fixed"
# More than the largest extranonce2 the pool can give (nonce2length is 2..8)
OVERSIZED_EXTRANONCE=16
# Advertised hashrate (H/s): channel difficulty = hashrate / 2^32 * 10, floored
# at 1, so this lands on difficulty 1.
CPU_HASHRATE="430000000.0"

WORKDIR=""
BITCOIND_PID=""
DAEMON_PID=""
DAEMON_FIXED_PID=""
TRANSLATOR_PIDS=()
MINERD_PIDS=()
TRANSLATOR_BIN=""

TESTS_RUN=0
TESTS_FAILED=0

log()  { printf '[sv2-e2e] %s\n' "$*" >&2; }
warn() { printf '[sv2-e2e][WARN] %s\n' "$*" >&2; }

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

bch_wallet() {
	bitcoin-cli -regtest -rpcport="$RPC_PORT" -rpcuser="$RPC_USER" -rpcpassword="$RPC_PASS" \
		-rpcwallet="$WALLET_NAME" "$@"
}

stop_pid() {
	local pid="$1"
	[[ -n "$pid" ]] || return 0
	if kill -0 "$pid" >/dev/null 2>&1; then
		kill "$pid" >/dev/null 2>&1 || true
		wait "$pid" 2>/dev/null || true
	fi
}

cleanup() {
	local rc=$?
	local pid
	log "cleaning up (exit code $rc)..."
	for pid in "${MINERD_PIDS[@]:-}"; do stop_pid "$pid"; done
	for pid in "${TRANSLATOR_PIDS[@]:-}"; do stop_pid "$pid"; done
	stop_pid "$DAEMON_FIXED_PID"
	stop_pid "$DAEMON_PID"
	if [[ -n "$BITCOIND_PID" ]] && kill -0 "$BITCOIND_PID" >/dev/null 2>&1; then
		bch_cli stop >/dev/null 2>&1 || kill "$BITCOIND_PID" >/dev/null 2>&1 || true
		wait "$BITCOIND_PID" 2>/dev/null || true
	fi
	if [[ $rc -ne 0 && -n "$WORKDIR" && -d "$WORKDIR" ]]; then
		warn "run failed -- preserving workdir for inspection: $WORKDIR"
		[[ -f "$WORKDIR/logs/$INSTANCE.log" ]] && { warn "last 40 lines of the CashStratum log:"; tail -40 "$WORKDIR/logs/$INSTANCE.log" >&2 || true; }
		local f
		for f in "$WORKDIR"/translator-*.log "$WORKDIR"/sv2-miner-*.log; do
			[[ -f "$f" ]] && { warn "last 25 lines of $(basename "$f"):"; tail -25 "$f" >&2 || true; }
		done
	elif [[ -n "$WORKDIR" && -d "$WORKDIR" ]]; then
		rm -rf "$WORKDIR"
	fi
}
trap cleanup EXIT

wait_for_tcp() {
	local host="$1" port="$2" timeout="${3:-60}" waited=0
	while ! (exec 3<>"/dev/tcp/$host/$port") 2>/dev/null; do
		{ exec 3<&-; } 2>/dev/null || true
		waited=$((waited + 1))
		[[ $waited -ge $timeout ]] && return 1
		sleep 1
	done
	{ exec 3<&- 3>&-; } 2>/dev/null || true
	return 0
}

# wait_for_log FILE REGEX [TIMEOUT] -> 0 once an extended-regex match appears
wait_for_log() {
	local file="$1" re="$2" timeout="${3:-60}" waited=0
	while [[ $waited -lt $timeout ]]; do
		if [[ -f "$file" ]] && grep -Eq -- "$re" "$file" 2>/dev/null; then
			return 0
		fi
		waited=$((waited + 1))
		sleep 1
	done
	return 1
}

prereq_check() {
	local missing=()
	command -v bitcoind >/dev/null 2>&1 || missing+=("bitcoind (BCHN) not found in PATH")
	command -v bitcoin-cli >/dev/null 2>&1 || missing+=("bitcoin-cli (BCHN) not found in PATH")
	command -v jq >/dev/null 2>&1 || missing+=("jq not found in PATH")
	command -v tar >/dev/null 2>&1 || missing+=("tar not found in PATH")
	if ! command -v sha256sum >/dev/null 2>&1; then
		missing+=("sha256sum not found in PATH")
	fi
	if [[ -z "${SV2_TRANSLATOR_TARBALL:-}" ]] && ! command -v curl >/dev/null 2>&1; then
		missing+=("curl not found in PATH (or set SV2_TRANSLATOR_TARBALL)")
	fi
	[[ -x "$CS_BIN" ]] || missing+=("$CS_BIN not built -- run ./configure --enable-sv2 && make in $REPO_ROOT first")
	[[ -x "$MINERD_BIN" ]] || missing+=("$MINERD_BIN missing or not executable")
	[[ -f "$REPO_ROOT/test/Makefile" ]] || missing+=("$REPO_ROOT/test/Makefile missing -- run ./configure --enable-sv2 first")
	if [[ -x "$CS_BIN" ]] && ! grep -aq "SV2 mining" "$CS_BIN" 2>/dev/null; then
		missing+=("$CS_BIN was built without SV2 -- reconfigure with --enable-sv2")
	fi
	if [[ "$(uname -s)" != "Linux" ]]; then
		missing+=("this host is $(uname -s), not Linux -- the daemon needs epoll(7) and the translator is a Linux binary")
	elif [[ "$(uname -m)" != "x86_64" ]]; then
		missing+=("this host is $(uname -m); the pinned translator and testing/minerd are x86_64 builds")
	fi
	if [[ ${#missing[@]} -gt 0 ]]; then
		echo "sv2-regtest-e2e.sh: cannot run here, missing prerequisites:" >&2
		local m
		for m in "${missing[@]}"; do echo "  - $m" >&2; done
		exit 2
	fi
}

# translator_cache_dir -> prints the writable cache directory, or nothing
translator_cache_dir() {
	local dir="${SV2_TRANSLATOR_CACHE:-${XDG_CACHE_HOME:-${HOME:+$HOME/.cache}}/cashstratum-sv2}"
	[[ "$dir" == /* ]] || return 0
	mkdir -p "$dir" 2>/dev/null && [[ -w "$dir" ]] && printf '%s' "$dir"
	return 0
}

# fetch_translator -> sets TRANSLATOR_BIN after verifying the pinned sha256.
# Source order: SV2_TRANSLATOR_TARBALL, then the cache (re-verified on every
# use, discarded on a mismatch), then a download that refreshes the cache.
fetch_translator() {
	local tarball="$WORKDIR/translator.tar.gz" got cache_dir cached=""
	cache_dir="$(translator_cache_dir)"
	[[ -n "$cache_dir" ]] && cached="$cache_dir/translator-${TRANSLATOR_VERSION}-${TRANSLATOR_SHA256}.tar.gz"
	if [[ -n "${SV2_TRANSLATOR_TARBALL:-}" ]]; then
		cp "$SV2_TRANSLATOR_TARBALL" "$tarball"
	else
		if [[ -n "$cached" && -f "$cached" ]]; then
			got=$(sha256sum "$cached" | awk '{print $1}')
			if [[ "$got" == "$TRANSLATOR_SHA256" ]]; then
				log "translator cache hit: $cached"
				cp "$cached" "$tarball"
			else
				warn "cached translator failed sha256 (got $got); discarding it"
				rm -f "$cached"
			fi
		fi
		if [[ ! -f "$tarball" ]]; then
			log "downloading translator $TRANSLATOR_VERSION ..."
			if ! curl -fsSL --retry 3 -o "$tarball" "$TRANSLATOR_URL"; then
				echo "sv2-regtest-e2e.sh: could not download $TRANSLATOR_URL" >&2
				exit 2
			fi
		fi
	fi
	got=$(sha256sum "$tarball" | awk '{print $1}')
	if [[ "$got" != "$TRANSLATOR_SHA256" ]]; then
		echo "sv2-regtest-e2e.sh: translator tarball sha256 mismatch (got $got, pinned $TRANSLATOR_SHA256)" >&2
		exit 2
	fi
	# Only a verified download is cached, via a temp name and an atomic rename.
	if [[ -z "${SV2_TRANSLATOR_TARBALL:-}" && -n "$cached" && ! -f "$cached" ]]; then
		if cp "$tarball" "$cached.$$" 2>/dev/null && mv -f "$cached.$$" "$cached" 2>/dev/null; then
			log "translator cached at $cached"
		else
			rm -f "$cached.$$" 2>/dev/null || true
		fi
	fi
	mkdir -p "$WORKDIR/translator-dist"
	tar -xzf "$tarball" -C "$WORKDIR/translator-dist"
	TRANSLATOR_BIN="$WORKDIR/translator-dist/translator/translator_sv2"
	chmod +x "$TRANSLATOR_BIN"
	[[ -x "$TRANSLATOR_BIN" ]] || { echo "sv2-regtest-e2e.sh: translator binary missing from tarball" >&2; exit 2; }
	log "translator sha256 verified ($TRANSLATOR_SHA256)"
}

# build_sv2_miner -> make sure test/sv2_miner is built from this tree
build_sv2_miner() {
	if ! make -C "$REPO_ROOT/test" sv2_miner >"$WORKDIR/sv2_miner-build.log" 2>&1; then
		echo "sv2-regtest-e2e.sh: could not build $SV2_MINER_BIN (see $WORKDIR/sv2_miner-build.log)" >&2
		exit 2
	fi
	[[ -x "$SV2_MINER_BIN" ]] || { echo "sv2-regtest-e2e.sh: $SV2_MINER_BIN missing after build" >&2; exit 2; }
	log "standard channel client built: $SV2_MINER_BIN"
}

start_bitcoind() {
	# -allowunconnectedmining: BCHN refuses getblocktemplate with zero peers.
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
			echo "sv2-regtest-e2e.sh: bitcoind RPC never came up (see $WORKDIR/bitcoind.stdout.log)" >&2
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

	POOL_ADDR=$(bch_wallet getnewaddress "pool-bchaddress")
	FEE_ADDR=$(bch_wallet getnewaddress "pool-fee")
	MINER_ADDR=$(bch_wallet getnewaddress "sv2-miner")
	MINER_ADDR_EXT=$(bch_wallet getnewaddress "sv2-miner-ext")
	MINER_ADDR_STD=$(bch_wallet getnewaddress "sv2-miner-standard")

	# Same payload as MINER_ADDR with the last character flipped, so the
	# CashAddr checksum fails (a realistic typo).
	local prefix="${MINER_ADDR%%:*}" payload="${MINER_ADDR#*:}" last rest flipped
	last="${payload: -1}"
	rest="${payload:0:${#payload}-1}"
	if [[ "$last" == "q" ]]; then flipped="p"; else flipped="q"; fi
	TYPO_ADDR="${prefix}:${rest}${flipped}"

	log "pool bchaddress = $POOL_ADDR"
	log "pool fee addr   = $FEE_ADDR"
	log "miner address   = $MINER_ADDR"
	log "typo'd address  = $TYPO_ADDR"
}

# write_daemon_conf TAG NAME SV2_PORT VERSION_MASK -> sets CONF SOCKDIR LOGDIR
write_daemon_conf() {
	local tag="$1" name="$2" port="$3" vmask="$4"
	CONF="$WORKDIR/$name.conf"
	SOCKDIR="$WORKDIR/sock-$tag/"
	LOGDIR="$WORKDIR/logs-$tag"
	mkdir -p "$SOCKDIR" "$LOGDIR"

	jq -n \
		--arg url "127.0.0.1:$RPC_PORT" \
		--arg auth "$RPC_USER" \
		--arg pass "$RPC_PASS" \
		--arg bchaddress "$POOL_ADDR" \
		--arg pooladdress "$FEE_ADDR" \
		--arg sv2url "127.0.0.1:$port" \
		--arg logdir "$LOGDIR" \
		--arg akey "$WORKDIR/keys-$tag/sv2_authority.key" \
		--arg skey "$WORKDIR/keys-$tag/sv2_static.key" \
		--arg vmask "$vmask" \
		--argjson poolfee "$POOLFEE_PCT" \
		'{
			btcd: [ { url: $url, auth: $auth, pass: $pass, notify: true } ],
			bchaddress: $bchaddress,
			pooladdress: $pooladdress,
			poolfee: $poolfee,
			btcsig: "/sv2-regtest-e2e/",
			blockpoll: 100,
			donation: 0,
			update_interval: 30,
			sv2url: [ $sv2url ],
			sv2_authority_key: $akey,
			sv2_static_key: $skey,
			version_mask: $vmask,
			mindiff: 1,
			startdiff: 1,
			maxdiff: 0,
			logdir: $logdir
		}' >"$CONF"
	mkdir -p "$WORKDIR/keys-$tag"
	log "wrote $CONF (sv2url 127.0.0.1:$port, version_mask $vmask)"
}

# start_daemon TAG NAME PORT -> sets DAEMON_LAST_PID
start_daemon() {
	local tag="$1" name="$2" port="$3"
	log "starting CashStratum -B -n $name ..."
	"$CS_BIN" -B -c "$CONF" -s "$SOCKDIR" -n "$name" -l 7 -L \
		>"$WORKDIR/$name.stdout.log" 2>&1 &
	DAEMON_LAST_PID=$!
	if ! wait_for_tcp 127.0.0.1 "$port" 60; then
		echo "sv2-regtest-e2e.sh: SV2 port $port never came up (see $WORKDIR/$name.stdout.log and $LOGDIR/$name.log)" >&2
		exit 2
	fi
	log "CashStratum SV2 listening on 127.0.0.1:$port"
}

# authority_key_from_log LOGFILE -> base58 authority pubkey from the startup URL
authority_key_from_log() {
	local logfile="$1" key=""
	wait_for_log "$logfile" 'stratum2\+tcp://<host>:<port>/[1-9A-HJ-NP-Za-km-z]+' 30 || true
	key=$(grep -Eo 'stratum2\+tcp://<host>:<port>/[1-9A-HJ-NP-Za-km-z]+' "$logfile" 2>/dev/null \
		| tail -1 | sed 's|.*/||')
	printf '%s' "$key"
}

# write_translator_conf NAME DOWNSTREAM_PORT UPSTREAM_PORT AUTHORITY USER_IDENTITY [REQUIRED_EXT]
write_translator_conf() {
	local name="$1" dport="$2" uport="$3" auth="$4" ident="$5" reqext="${6:-}"
	local f="$WORKDIR/translator-$name.toml"
	{
		cat <<EOF
downstream_address = "127.0.0.1"
downstream_port = $dport
max_supported_version = 2
min_supported_version = 2
downstream_extranonce2_size = 4
verify_payout = false
aggregate_channels = false
supported_extensions = []
EOF
		[[ -n "$reqext" ]] && printf 'required_extensions = [%s]\n' "$reqext"
		cat <<EOF

[downstream_difficulty_config]
min_individual_miner_hashrate = $CPU_HASHRATE
shares_per_minute = 6.0
enable_vardiff = false
job_keepalive_interval_secs = 60

[[upstreams]]
address = "127.0.0.1"
port = $uport
authority_pubkey = "$auth"
user_identity = "$ident"
EOF
	} >"$f"
	printf '%s' "$f"
}

# start_translator NAME CONFFILE DOWNSTREAM_PORT -> sets TRANSLATOR_LAST_PID
start_translator() {
	local name="$1" conf="$2" dport="$3"
	RUST_LOG="${RUST_LOG:-info}" "$TRANSLATOR_BIN" -c "$conf" \
		>"$WORKDIR/translator-$name.log" 2>&1 &
	TRANSLATOR_LAST_PID=$!
	TRANSLATOR_PIDS+=("$TRANSLATOR_LAST_PID")
}

run_miner() {
	local user="$1" port="$2"
	"$MINERD_BIN" -a sha256d -o "stratum+tcp://127.0.0.1:$port" -u "$user" -p x \
		>"$WORKDIR/minerd-$port.log" 2>&1 &
	MINER_LAST_PID=$!
	MINERD_PIDS+=("$MINER_LAST_PID")
}

stop_miner() {
	stop_pid "$1"
}

# wait_for_height_above H [TIMEOUT] [LABEL] -> echoes the new height, empty on
# timeout. With a LABEL, logs how long the wait took.
wait_for_height_above() {
	local base="$1" timeout="${2:-$E2E_MINE_TIMEOUT}" label="${3:-}" deadline height began=$SECONDS
	deadline=$((SECONDS + timeout))
	while [[ $SECONDS -lt $deadline ]]; do
		height=$(bch_cli getblockcount)
		if [[ "$height" -gt "$base" ]]; then
			[[ -n "$label" ]] && log "timing: $label found after $((SECONDS - began)) s (cap $timeout s)" >&2
			printf '%s' "$height"
			return 0
		fi
		sleep 0.2
	done
	[[ -n "$label" ]] && log "timing: $label NOT found after $((SECONDS - began)) s (cap $timeout s)" >&2
	return 1
}

# log_miner_rate -> last hashrate the CPU miner reported, else its share count
log_miner_rate() {
	local f rate n
	for f in "$WORKDIR"/minerd-*.log; do
		[[ -f "$f" ]] || continue
		rate=$(grep -Eio '[0-9.]+ *[kMG]?hash(es)?/s(ec)?' "$f" 2>/dev/null | tail -1 || true)
		if [[ -n "$rate" ]]; then
			log "timing: $(basename "$f") last reported hashrate: $rate"
		else
			n=$(grep -ci 'accepted' "$f" 2>/dev/null || true)
			log "timing: $(basename "$f") reported no hashrate; ${n:-0} accepted shares in $((SECONDS - SUITE_START)) s"
		fi
	done
}

vout_addr_payload() {
	local idx="$1" block="$2" addr
	addr=$(printf '%s' "$block" | jq -r ".tx[0].vout[$idx].scriptPubKey.address // .tx[0].vout[$idx].scriptPubKey.addresses[0] // empty")
	printf '%s' "${addr#*:}" | tr '[:upper:]' '[:lower:]'
}

# assert_split LABEL BLOCK_HASH EXPECTED_MINER_ADDR: two outputs, miner share
# plus a truncated-down fee, and both payees correct.
assert_split() {
	local label="$1" hash="$2" expected_miner="$3"
	local block vout_count v0 v1 sats0 sats1 total fee_expected miner_expected
	local want_miner want_fee got_miner got_fee

	if [[ -z "$hash" ]]; then
		check "$label: block was found within timeout" "false"
		return
	fi
	block=$(bch_cli getblock "$hash" 2)
	vout_count=$(printf '%s' "$block" | jq '.tx[0].vout | length')
	check "$label: coinbase has exactly 2 outputs (observed: $vout_count)" \
		"$([[ "$vout_count" == "2" ]] && echo true || echo false)"

	v0=$(printf '%s' "$block" | jq -r '.tx[0].vout[0].value')
	v1=$(printf '%s' "$block" | jq -r '.tx[0].vout[1].value')
	sats0=$(jq -n --arg v "$v0" '($v|tonumber) * 100000000 | round')
	sats1=$(jq -n --arg v "$v1" '($v|tonumber) * 100000000 | round')
	total=$((sats0 + sats1))
	fee_expected=$((total * POOLFEE_PCT / 100))
	miner_expected=$((total - fee_expected))
	check "$label: vout[0] is $((100 - POOLFEE_PCT))% of coinbasevalue (observed $sats0, expected $miner_expected)" \
		"$([[ "$sats0" -eq "$miner_expected" ]] && echo true || echo false)"
	check "$label: vout[1] is exactly the ${POOLFEE_PCT}% fee (observed $sats1, expected $fee_expected)" \
		"$([[ "$sats1" -eq "$fee_expected" ]] && echo true || echo false)"

	want_miner=$(printf '%s' "${expected_miner#*:}" | tr '[:upper:]' '[:lower:]')
	want_fee=$(printf '%s' "${FEE_ADDR#*:}" | tr '[:upper:]' '[:lower:]')
	got_miner=$(vout_addr_payload 0 "$block")
	got_fee=$(vout_addr_payload 1 "$block")
	check "$label: vout[0] pays the user_identity address (observed $got_miner, expected $want_miner)" \
		"$([[ "$got_miner" == "$want_miner" ]] && echo true || echo false)"
	check "$label: vout[1] pays pooladdress (observed $got_fee, expected $want_fee)" \
		"$([[ "$got_fee" == "$want_fee" ]] && echo true || echo false)"
}

# ---------------------------------------------------------------------------
# Scenarios
# ---------------------------------------------------------------------------
scenario_mine_two_blocks() {
	log "=== Scenario 1: translator -> SV2 server, two blocks around a tip change ==="
	local conf start hash height
	conf=$(write_translator_conf main "$TRANSLATOR_PORT" "$SV2_PORT" "$AUTHORITY_KEY" "${MINER_ADDR}.w1")
	start_translator main "$conf" "$TRANSLATOR_PORT"
	if ! wait_for_tcp 127.0.0.1 "$TRANSLATOR_PORT" 60; then
		check "translator downstream port came up" "false"
		return
	fi

	# Logged during config parsing, before the instance log file is opened, so
	# it lands on the daemon's console output instead.
	check "daemon log: SV2 mining listen enabled" \
		"$(cat "$WORKDIR/$INSTANCE.stdout.log" "$LOGDIR/$INSTANCE.log" 2>/dev/null | grep -q 'SV2 mining listen enabled' && echo true || echo false)"
	check "daemon log: SV2 SetupConnection ok" \
		"$(wait_for_log "$LOGDIR/$INSTANCE.log" 'SV2 SetupConnection ok' 30 && echo true || echo false)"

	start=$(bch_cli getblockcount)
	run_miner "${MINER_ADDR}.w1" "$TRANSLATOR_PORT"
	local pid="$MINER_LAST_PID"

	local b1_timeout="$E2E_MINE_TIMEOUT"
	[[ "$SV2_E2E_PROFILE" == hosted ]] && b1_timeout="$E2E_HOSTED_BLOCK_TIMEOUT"
	height=$(wait_for_height_above "$start" "$b1_timeout" "block 1" || true)
	if [[ -n "$height" ]]; then
		hash=$(bch_cli getblockhash "$height")
	else
		hash=""
	fi
	check "translator logged SubmitShares.Success" \
		"$(wait_for_log "$WORKDIR/translator-main.log" 'SubmitShares\.?Success|SubmitSharesSuccess' 30 && echo true || echo false)"
	assert_split "block 1 (first share)" "$hash" "$MINER_ADDR"

	if [[ "$SV2_E2E_PROFILE" == hosted ]]; then
		log "SKIP: block 2 (tip change) not run in the hosted profile; the full profile covers it"
		log_miner_rate
		stop_miner "$pid"
		return
	fi

	# Tip change from outside the pool: the daemon must roll to new work on the
	# new tip and still produce a valid block from it.
	bch_cli generatetoaddress 1 "$MATURE_ADDR" >/dev/null
	local ext_height; ext_height=$(bch_cli getblockcount)
	height=$(wait_for_height_above "$ext_height" "$E2E_MINE_TIMEOUT" "block 2" || true)
	if [[ -n "$height" ]]; then
		hash=$(bch_cli getblockhash "$height")
	else
		hash=""
	fi
	assert_split "block 2 (after tip change)" "$hash" "$MINER_ADDR"
	log_miner_rate
	stop_miner "$pid"
}

scenario_required_extensions() {
	log "=== Scenario 2: translator with required_extensions=[2] ==="
	if ! grep -q sv2_reply_request_extensions_unsupported "$REPO_ROOT/src/sv2_strat.c"; then
		log "SKIP: this source has no RequestExtensions handler"
		return
	fi
	# The pool negotiates no optional extension yet, so it must answer
	# RequestExtensions([2]) with RequestExtensions.Error listing 2 as unsupported.
	# A client that *requires* the extension then refuses this upstream by design
	# (the SRI translator falls back), so no mining is expected on this leg.
	local conf
	conf=$(write_translator_conf ext "$TRANSLATOR_PORT_EXT" "$SV2_PORT" "$AUTHORITY_KEY" "${MINER_ADDR_EXT}.w1" "2")
	start_translator ext "$conf" "$TRANSLATOR_PORT_EXT"
	check "required_extensions: pool answers RequestExtensions.Error with 2 unsupported" \
		"$(wait_for_log "$WORKDIR/translator-ext.log" 'unsupported=\[2\]' 60 && echo true || echo false)"
	check "required_extensions: client refuses the upstream it cannot use" \
		"$(wait_for_log "$WORKDIR/translator-ext.log" 'RequiredExtensionsNotSupported' 15 && echo true || echo false)"
	stop_pid "$TRANSLATOR_LAST_PID"
}

# run_sv2_miner NAME ARGS... -> runs test/sv2_miner, output in sv2-miner-NAME.log,
# sets SV2_MINER_RC
run_sv2_miner() {
	local name="$1"
	shift
	SV2_MINER_RC=0
	"$SV2_MINER_BIN" "$@" >"$WORKDIR/sv2-miner-$name.log" 2>&1 || SV2_MINER_RC=$?
}

# miner_said NAME REGEX -> true/false, an extended-regex match in its output
miner_said() {
	grep -Eq -- "$2" "$WORKDIR/sv2-miner-$1.log" 2>/dev/null && echo true || echo false
}

scenario_standard_channel() {
	log "=== Scenario 3: standard channel, header-only mining ==="
	local start height hash accepted_before accepted_after
	if [[ "$SV2_E2E_PROFILE" == hosted && "${E2E_STANDARD_CHANNEL:-}" != 1 ]]; then
		log "SKIP: standard channel leg not run in the hosted profile (set E2E_STANDARD_CHANNEL=1 to force); the full profile covers it"
		return
	fi
	case "${E2E_STANDARD_CHANNEL:-}" in
	1) ;;
	0)
		log "SKIP: standard channel leg disabled (E2E_STANDARD_CHANNEL=0)"
		return
		;;
	*)
		if ! grep -qw sha_ni /proc/cpuinfo 2>/dev/null; then
			log "SKIP: standard channel leg needs SHA extensions (set E2E_STANDARD_CHANNEL=1 to force)"
			return
		fi
		;;
	esac
	accepted_before=$(grep -c 'SV2 accepted instance' "$LOGDIR/$INSTANCE.log" 2>/dev/null || true)
	start=$(bch_cli getblockcount)
	run_sv2_miner std -m mine -o "127.0.0.1:$SV2_PORT" -k "$AUTHORITY_KEY" \
		-u "${MINER_ADDR_STD}.std1" -T "$E2E_STD_TIMEOUT"
	check "standard channel: OpenStandardMiningChannel.Success" \
		"$(miner_said std '^OpenStandardMiningChannel\.Success request_id=7 ')"
	check "standard channel: NewMiningJob received" \
		"$(miner_said std '^NewMiningJob ')"
	check "standard channel: SubmitShares.Success (client exit $SV2_MINER_RC)" \
		"$([[ $SV2_MINER_RC -eq 0 ]] && miner_said std '^SubmitShares\.Success .*new_submits_accepted_count=[1-9]')"
	accepted_after=$(grep -c 'SV2 accepted instance' "$LOGDIR/$INSTANCE.log" 2>/dev/null || true)
	check "standard channel: daemon log shows the share accepted ($accepted_before -> $accepted_after)" \
		"$([[ ${accepted_after:-0} -gt ${accepted_before:-0} ]] && echo true || echo false)"

	# Channel difficulty is floored at 1, so the accepted share is also a
	# regtest block, built from the coinbase the client never saw.
	height=$(wait_for_height_above "$start" 60 "standard channel block" || true)
	if [[ -n "$height" ]]; then hash=$(bch_cli getblockhash "$height"); else hash=""; fi
	assert_split "standard channel block" "$hash" "$MINER_ADDR_STD"
}

scenario_negatives() {
	log "=== Scenario 4: negatives ==="
	local conf saved_logdir fixed_key

	# invalid-username: a bad-checksum CashAddr as user_identity.
	# The translator opens its upstream channel only once a downstream miner
	# sends its first message, so a miner has to connect for the refusal to
	# happen at all.
	conf=$(write_translator_conf typo "$TRANSLATOR_PORT_NEG" "$SV2_PORT" "$AUTHORITY_KEY" "${TYPO_ADDR}.w1")
	start_translator typo "$conf" "$TRANSLATOR_PORT_NEG"
	if wait_for_tcp 127.0.0.1 "$TRANSLATOR_PORT_NEG" 60; then
		run_miner "${TYPO_ADDR}.w1" "$TRANSLATOR_PORT_NEG"
		local typo_miner="$MINER_LAST_PID"
	fi
	check "bad-checksum user_identity is refused with invalid-username" \
		"$(wait_for_log "$WORKDIR/translator-typo.log" 'invalid-username' 45 && echo true || echo false)"
	if [[ -n "${typo_miner:-}" ]]; then stop_miner "$typo_miner"; fi

	# An extended channel asking for more extranonce than the pool has.
	run_sv2_miner ext-min -m extended -o "127.0.0.1:$SV2_PORT" -k "$AUTHORITY_KEY" \
		-u "${MINER_ADDR}.w2" -x "$OVERSIZED_EXTRANONCE" -T 30
	check "min_extranonce_size $OVERSIZED_EXTRANONCE is refused with unsupported-min-extranonce-size" \
		"$(miner_said ext-min '^OpenMiningChannel\.Error request_id=7 code=unsupported-min-extranonce-size$')"

	# A frame that doesn't decrypt on an open channel: the connector drops
	# the connection, and the reason it gives reaches the session's
	# Dropped line.
	run_sv2_miner garbage -m garbage -o "127.0.0.1:$SV2_PORT" -k "$AUTHORITY_KEY" \
		-u "${MINER_ADDR}.garbage1" -T 30
	check "undecryptable frame: channel opened first, then the daemon hung up (client exit $SV2_MINER_RC)" \
		"$([[ $SV2_MINER_RC -eq 0 ]] && miner_said garbage '^OpenExtendedMiningChannel\.Success ')"
	check "undecryptable frame: the session's Dropped line says reason=sv2_proto" \
		"$(wait_for_log "$LOGDIR/$INSTANCE.log" 'Dropped client .* worker [^ ]*\.garbage1 .*reason=sv2_proto ' 30 && echo true || echo false)"
	log "garbage1 drop: $(grep -E 'Dropped client .* worker [^ ]*\.garbage1 ' "$LOGDIR/$INSTANCE.log" | tail -1)"

	# Version rolling: the default daemon accepts a client that requires it...
	run_sv2_miner vr-default -m setup -o "127.0.0.1:$SV2_PORT" -k "$AUTHORITY_KEY" -f 4 -T 30
	check "REQUIRES_VERSION_ROLLING is accepted with the default version_mask" \
		"$(miner_said vr-default '^SetupConnection\.Success used_version=2 flags=0x00000000$')"

	# A SetupConnection vendor carrying CR/LF cannot forge a log line: the
	# daemon logs it with the control bytes replaced.
	run_sv2_miner inject -m setup -o "127.0.0.1:$SV2_PORT" -k "$AUTHORITY_KEY" -T 30 \
		-V $'cs-probe\n[2026-01-01 00:00:00.000] Solved and confirmed block 1 by forged.probe\r\n[2026-01-01 00:00:00.001] cr only\r'
	check "control bytes in the SetupConnection vendor: the setup still succeeds" \
		"$(miner_said inject '^SetupConnection\.Success ')"
	check "control bytes in the SetupConnection vendor: logged with them replaced" \
		"$(wait_for_log "$LOGDIR/$INSTANCE.log" 'vendor=cs-probe\?\[2026-01-01 00:00:00\.000\] Solved' 15 && echo true || echo false)"
	check "control bytes in the SetupConnection vendor: the connect line names the source and quotes the vendor" \
		"$(grep -Eq "\] SV2 client [0-9]+ connected from 127\.0\.0\.1:[1-9][0-9]* vendor 'cs-probe\?\[2026-01-01 00:00:00\.000\] Solved" "$LOGDIR/$INSTANCE.log" && echo true || echo false)"
	check "control bytes in the SetupConnection vendor: no log line starts with the forged text" \
		"$(grep -Eq '^\[2026-01-01 00:00:00\.00[01]\]' "$LOGDIR/$INSTANCE.log" && echo false || echo true)"

	# ...and one with version_mask 0 refuses it, naming the flag.
	saved_logdir="$LOGDIR"
	write_daemon_conf fixed "$INSTANCE_FIXED" "$SV2_PORT_FIXED" "00000000"
	start_daemon fixed "$INSTANCE_FIXED" "$SV2_PORT_FIXED"
	DAEMON_FIXED_PID="$DAEMON_LAST_PID"
	fixed_key=$(authority_key_from_log "$LOGDIR/$INSTANCE_FIXED.log")
	LOGDIR="$saved_logdir"
	run_sv2_miner vr-fixed -m setup -o "127.0.0.1:$SV2_PORT_FIXED" -k "$fixed_key" -f 4 -T 30
	check "version_mask 0: REQUIRES_VERSION_ROLLING is refused with unsupported-feature-flags" \
		"$(miner_said vr-fixed '^SetupConnection\.Error code=unsupported-feature-flags flags=0x00000004$')"
	run_sv2_miner fixed -m setup -o "127.0.0.1:$SV2_PORT_FIXED" -k "$fixed_key" -f 0 -T 30
	check "version_mask 0: a client without the flag gets REQUIRES_FIXED_VERSION" \
		"$(miner_said fixed '^SetupConnection\.Success used_version=2 flags=0x00000001$')"
	stop_pid "$DAEMON_FIXED_PID"
	DAEMON_FIXED_PID=""
}

# A P2SH32 address (32-byte script hash, 61 characters bare) is a solo payout
# address on SV2 exactly as on V1: the channel opens, bare or prefixed, and is
# never refused as an invalid user. The same hash as a 32-byte P2PKH, which
# nothing can spend, is still refused.
scenario_p2sh32_identity() {
	log "=== Scenario 5: P2SH32 user_identity opens a solo channel ==="
	local hash32 addr bare p2pkh32
	read -r hash32 addr < <(python3 -I "$SCRIPT_DIR/p2sh32_addr.py" bchreg 52)
	read -r _ p2pkh32 < <(python3 -I "$SCRIPT_DIR/p2sh32_addr.py" bchreg 52 03)
	bare="${addr#*:}"
	log "P2SH32 address = $addr (script aa20${hash32}87)"

	run_sv2_miner p2sh32-bare -m extended -o "127.0.0.1:$SV2_PORT" -k "$AUTHORITY_KEY" \
		-u "${bare}.p1" -T 30
	check "bare P2SH32 user_identity: OpenExtendedMiningChannel.Success" \
		"$(miner_said p2sh32-bare '^OpenExtendedMiningChannel\.Success request_id=7 ')"
	run_sv2_miner p2sh32-prefixed -m extended -o "127.0.0.1:$SV2_PORT" -k "$AUTHORITY_KEY" \
		-u "${addr}.p2" -T 30
	check "prefixed P2SH32 user_identity: OpenExtendedMiningChannel.Success" \
		"$(miner_said p2sh32-prefixed '^OpenExtendedMiningChannel\.Success request_id=7 ')"
	check "the P2SH32 user is never refused as an invalid address" \
		"$(grep -F "$bare" "$LOGDIR/$INSTANCE.log" 2>/dev/null | grep -q 'reject invalid address' && echo false || echo true)"

	run_sv2_miner p2pkh32 -m extended -o "127.0.0.1:$SV2_PORT" -k "$AUTHORITY_KEY" \
		-u "${p2pkh32#*:}.p3" -T 30
	check "a 32-byte P2PKH user_identity is refused with invalid-username" \
		"$(miner_said p2pkh32 '^OpenMiningChannel\.Error request_id=7 code=invalid-username$')"
	check "a 32-byte P2PKH user_identity gets no channel" \
		"$([[ "$(miner_said p2pkh32 '^OpenExtendedMiningChannel\.Success')" == false ]] && echo true || echo false)"

	if [[ "$SV2_E2E_PROFILE" == hosted ]]; then
		log "SKIP: P2SH32 mined block not run in the hosted profile; the full profile covers it"
		return
	fi

	# A block mined on the bare P2SH32 identity pays its 35-byte script.
	local conf start height hash block want spk0 spk1 rawcb fee_script vout_count pid
	want="aa20${hash32}87"
	conf=$(write_translator_conf p2sh32 "$TRANSLATOR_PORT_P2SH32" "$SV2_PORT" "$AUTHORITY_KEY" "${bare}.p4")
	start_translator p2sh32 "$conf" "$TRANSLATOR_PORT_P2SH32"
	local tpid="$TRANSLATOR_LAST_PID"
	if ! wait_for_tcp 127.0.0.1 "$TRANSLATOR_PORT_P2SH32" 60; then
		check "P2SH32 translator downstream port came up" "false"
		stop_pid "$tpid"
		return
	fi
	start=$(bch_cli getblockcount)
	run_miner "${bare}.p4" "$TRANSLATOR_PORT_P2SH32"
	pid="$MINER_LAST_PID"
	height=$(wait_for_height_above "$start" "$E2E_MINE_TIMEOUT" "P2SH32 block" || true)
	stop_miner "$pid"
	stop_pid "$tpid"
	if [[ -z "$height" ]]; then
		check "P2SH32 block: block was found within timeout" "false"
		return
	fi
	hash=$(bch_cli getblockhash "$height")
	block=$(bch_cli getblock "$hash" 2)
	vout_count=$(printf '%s' "$block" | jq '.tx[0].vout | length')
	spk0=$(printf '%s' "$block" | jq -r '.tx[0].vout[0].scriptPubKey.hex')
	spk1=$(printf '%s' "$block" | jq -r '.tx[0].vout[1].scriptPubKey.hex')
	rawcb=$(printf '%s' "$block" | jq -r '.tx[0].hex')
	fee_script=$(bch_cli validateaddress "$FEE_ADDR" | jq -r '.scriptPubKey')
	log "P2SH32 block $hash: vout[0] script $spk0"
	check "P2SH32 block: coinbase has exactly 2 outputs (observed: $vout_count)" \
		"$([[ "$vout_count" == "2" ]] && echo true || echo false)"
	check "P2SH32 block: vout[0] pays exactly $want (observed $spk0)" \
		"$([[ "$spk0" == "$want" ]] && echo true || echo false)"
	check "P2SH32 block: the raw coinbase carries the 35-byte script with its length byte (23$want)" \
		"$([[ "$rawcb" == *"23${want}"* ]] && echo true || echo false)"
	check "P2SH32 block: vout[1] pays pooladdress (observed $spk1, expected $fee_script)" \
		"$([[ "$spk1" == "$fee_script" ]] && echo true || echo false)"
}

timed_scenario() {
	local began=$SECONDS
	"$1"
	log "timing: $1 took $((SECONDS - began)) s"
}

main() {
	prereq_check

	WORKDIR="$(mktemp -d "${TMPDIR:-/tmp}/cashstratum-sv2-e2e.XXXXXX")"
	log "workdir: $WORKDIR"
	fetch_translator
	build_sv2_miner
	start_bitcoind
	mature_chain_and_addresses

	write_daemon_conf main "$INSTANCE" "$SV2_PORT" "1fffe000"
	local main_logdir="$LOGDIR"
	start_daemon main "$INSTANCE" "$SV2_PORT"
	DAEMON_PID="$DAEMON_LAST_PID"

	AUTHORITY_KEY=$(authority_key_from_log "$main_logdir/$INSTANCE.log")
	if [[ -z "$AUTHORITY_KEY" ]]; then
		echo "sv2-regtest-e2e.sh: no authority pubkey in $main_logdir/$INSTANCE.log" >&2
		exit 2
	fi
	log "authority pubkey = $AUTHORITY_KEY"

	LOGDIR="$main_logdir"
	log "profile: $SV2_E2E_PROFILE"
	timed_scenario scenario_mine_two_blocks
	timed_scenario scenario_required_extensions
	timed_scenario scenario_standard_channel
	timed_scenario scenario_negatives
	timed_scenario scenario_p2sh32_identity
	log "timing: suite total $((SECONDS - SUITE_START)) s"

	echo
	log "$((TESTS_RUN - TESTS_FAILED))/$TESTS_RUN checks passed"
	if [[ $TESTS_FAILED -gt 0 ]]; then
		echo "FAILED: $TESTS_FAILED of $TESTS_RUN checks"
		exit 1
	fi
	echo "OK: all $TESTS_RUN checks passed"
}

main "$@"
