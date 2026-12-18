AM_CPPFLAGS = -I$(top_srcdir)/src -I$(top_builddir)
LDADD = $(top_builddir)/src/libckpool.a

check_PROGRAMS = sha256 cashaddr addrclassify cbfinal cbscriptsig merklebranch nodecompat reject_stats \
	password_diff v1_hostile base64 proxy_notify version_mask conf_secret log_exit ntime_window printable \
	proxy_vmask
TESTS = sha256 cashaddr addrclassify cbfinal cbscriptsig merklebranch nodecompat reject_stats \
	password_diff v1_hostile base64 proxy_notify version_mask conf_secret log_exit ntime_window printable \
	proxy_vmask

# A config test (-T) refuses an unsafe existing socket directory, as a real
# start does, and creates nothing.
dist_check_SCRIPTS = socket_dir.sh
TESTS += socket_dir.sh

sha256_SOURCES = sha256.c

# A message logged right before exit() reaches the log file. log_exit.c
# includes src/ckpool.c for its logging code; the daemon's entry point and
# what only it uses are discarded when linking.
log_exit_SOURCES = log_exit.c
log_exit_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
log_exit_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
log_exit_LDFLAGS = -Wl,--gc-sections

# Client strings stored or logged as text keep printable ASCII only.
printable_SOURCES = printable.c
base64_SOURCES = base64.c

# version_mask config parsing: short hex, case, and rejection of bad input.
version_mask_SOURCES = version_mask.c

# Credential-bearing configuration keys are recognised so their values stay out
# of the debug log.
conf_secret_SOURCES = conf_secret.c

# The forward ntime window: the fixed roll, the node's maxtime cap and a node
# that allows no roll. Header only, shared by the V1 and V2 share checks.
ntime_window_SOURCES = ntime_window.c

# Upstream work: hex checks on notify and subscribe, and each upstream's
# notify cap. proxy_notify.c includes src/generator.c; the yyjson sources are
# linked in for the JSON it parses and builds.
proxy_notify_SOURCES = proxy_notify.c $(top_srcdir)/src/yyjson.c $(top_srcdir)/src/yyjson_util.c
proxy_notify_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
proxy_notify_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
proxy_notify_LDFLAGS = -Wl,--gc-sections
merklebranch_SOURCES = merklebranch.c

# Rejected-difficulty accounting: the per-connection cap and saturating
# counters. reject_stats.c includes src/stratifier.c to exercise its actual
# accounting path; unrelated server entry points and their dependencies are
# discarded when linking.
reject_stats_SOURCES = reject_stats.c
reject_stats_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
reject_stats_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
reject_stats_LDFLAGS = -Wl,--gc-sections

# Password difficulty: a valid d=/diff= token pins the difficulty against
# vardiff and suggest_difficulty, and the vardiff target math for everyone
# else. password_diff.c includes src/stratifier.c, as reject_stats does.
password_diff_SOURCES = password_diff.c
password_diff_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
password_diff_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
password_diff_LDFLAGS = -Wl,--gc-sections

# Version rolling in proxy mode: the configure reply offers the upstream's
# grant, submits are checked against the bound subproxy's grant, and a grant
# change is pushed to miners that negotiated version rolling. proxy_vmask.c
# includes src/stratifier.c, as v1_hostile does.
proxy_vmask_SOURCES = proxy_vmask.c $(top_srcdir)/src/yyjson.c $(top_srcdir)/src/yyjson_util.c
proxy_vmask_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
proxy_vmask_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
proxy_vmask_LDFLAGS = -Wl,--gc-sections

# Stratum V1 hostile input: malformed and abusive frames fed to the method
# dispatcher and the subscribe, authorise and submit parsers in
# src/stratifier.c. The yyjson sources are linked in because the parsers build
# their replies with them; the send queue and connector hand-off are replaced
# by recorders inside the test.
v1_hostile_SOURCES = v1_hostile.c $(top_srcdir)/src/yyjson.c $(top_srcdir)/src/yyjson_util.c
v1_hostile_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
v1_hostile_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
v1_hostile_LDFLAGS = -Wl,--gc-sections

# BCH address unit tests (fork-local): CashAddr decode/checksum vectors and
# the local cashaddr+legacy classifier that feeds address_to_txn().
cashaddr_SOURCES = cashaddr.c
addrclassify_SOURCES = addrclassify.c

# Coinbase finality predicate (fork-local): the four nSequence/nLockTime
# combinations from the finality specification, plus malformed-buffer handling. The predicate
# itself comes from libckpool.a -- do not list src/coinbase_final.c here, or
# test/.deps and src/.deps collide on the same "coinbase_final.o" basename
# (same rule as sv2_codec below), which is why the program is named cbfinal.
cbfinal_SOURCES = cbfinal.c

# Coinbase scriptSig layout: byte-exact prefixes and the declared length for
# real and boundary inputs. The builder comes from libckpool.a; do not list
# src/coinbase_scriptsig.c here (same .deps basename rule as cbfinal).
cbscriptsig_SOURCES = cbscriptsig.c

# Node RPC compatibility (BCHN, BCHD, Flowee the Hub): request ids, the GBT
# capability list and template parsing. nodecompat.c includes src/bitcoin.c
# itself so the RPC layer can be stubbed; see the file header.
nodecompat_SOURCES = nodecompat.c nodecompat_yyjson.c nodecompat_alloc.c

if HAVE_SV2
AM_CPPFLAGS += @SV2_CFLAGS@
check_PROGRAMS += sv2_codec sv2_codec_fuzz sv2_authority_b58 sv2_noise_hs sv2_hs_limit \
	sv2_idle sv2_tx sv2_cb sv2_bridge sv2_groups sv2_jd_retention sv2_proxy_jobs sv2_jdc_session \
	sv2_merkle sv2_diff_floor sv2_session sv2_ext_negotiation sv2_ext_negotiation_jd
TESTS += sv2_codec sv2_codec_fuzz sv2_authority_b58 sv2_noise_hs sv2_hs_limit sv2_idle \
	sv2_tx sv2_cb sv2_bridge sv2_groups sv2_jd_retention sv2_proxy_jobs sv2_jdc_session \
	sv2_merkle sv2_diff_floor sv2_session sv2_ext_negotiation sv2_ext_negotiation_jd
# Channel difficulty floor: mindiff and the highdiff floor applied before the
# downstream max_target on open, SetTarget and vardiff. sv2_diff_floor.c
# includes src/sv2_strat.c; unrelated entry points are discarded when linking.
sv2_diff_floor_SOURCES = sv2_diff_floor.c
sv2_diff_floor_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
sv2_diff_floor_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
sv2_diff_floor_LDFLAGS = -Wl,--gc-sections
sv2_diff_floor_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
# RequestExtensions through the Mining and JD frame dispatch: one source,
# built once per server.
sv2_ext_negotiation_SOURCES = sv2_ext_negotiation.c
sv2_ext_negotiation_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
sv2_ext_negotiation_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
sv2_ext_negotiation_LDFLAGS = -Wl,--gc-sections
sv2_ext_negotiation_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
sv2_ext_negotiation_jd_SOURCES = sv2_ext_negotiation.c
sv2_ext_negotiation_jd_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining -DEXT_NEG_JD
sv2_ext_negotiation_jd_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
sv2_ext_negotiation_jd_LDFLAGS = -Wl,--gc-sections
sv2_ext_negotiation_jd_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
# Standard channel merkle root against a reference built in the test.
# sv2_merkle.c includes src/stratifier.c, as reject_stats does, and hashes its
# reference with libsodium rather than the daemon's own SHA-256.
sv2_merkle_SOURCES = sv2_merkle.c
sv2_merkle_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
sv2_merkle_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
sv2_merkle_LDFLAGS = -Wl,--gc-sections
sv2_merkle_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
# SV2 session teardown: the connector's drop reason on the session's Dropped
# line and worker disconnect stats. sv2_session.c includes src/stratifier.c,
# as reject_stats does.
sv2_session_SOURCES = sv2_session.c
sv2_session_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
sv2_session_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
sv2_session_LDFLAGS = -Wl,--gc-sections
sv2_session_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
# Include JDS internals to check retained snapshots without node/IPC workers.
sv2_jd_retention_SOURCES = sv2_jd_retention.c
sv2_jd_retention_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
sv2_jd_retention_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
sv2_jd_retention_LDFLAGS = -Wl,--gc-sections
sv2_jd_retention_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
sv2_groups_SOURCES = sv2_groups.c
sv2_groups_CPPFLAGS = $(AM_CPPFLAGS)
# Codec is in libckpool.a — do not list src/sv2_codec.c here (same object
# basename "sv2_codec.o" made test/.deps and src/.deps collide).
sv2_codec_SOURCES = sv2_codec.c
sv2_codec_LDADD = $(top_builddir)/src/libckpool.a
sv2_codec_fuzz_SOURCES = sv2_codec_fuzz.c
sv2_codec_fuzz_LDADD = $(top_builddir)/src/libckpool.a
# sv2_tx.c is in libckpool.a too (same object-basename collision rule).
sv2_tx_SOURCES = sv2_tx.c
sv2_tx_LDADD = $(top_builddir)/src/libckpool.a
sv2_cb_SOURCES = sv2_cb.c
sv2_cb_LDADD = $(top_builddir)/src/libckpool.a
# sv2_bridge.c is in libckpool.a too (same object-basename collision rule).
sv2_bridge_SOURCES = sv2_bridge.c
sv2_bridge_LDADD = $(top_builddir)/src/libckpool.a
# Default mutational budget is enough for make check; override with SV2_FUZZ_ITERS
# noise/conn still need their own objects; codec comes from the library
sv2_authority_b58_SOURCES = sv2_authority_b58.c \
	$(top_srcdir)/src/sv2_noise.c
sv2_authority_b58_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
sv2_authority_b58_CPPFLAGS = $(AM_CPPFLAGS) -DHAVE_SV2
sv2_noise_hs_SOURCES = sv2_noise_hs.c \
	$(top_srcdir)/src/sv2_noise.c
sv2_noise_hs_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
sv2_noise_hs_CPPFLAGS = $(AM_CPPFLAGS) -DHAVE_SV2
sv2_hs_limit_SOURCES = sv2_hs_limit.c \
	$(top_srcdir)/src/sv2_conn.c \
	$(top_srcdir)/src/sv2_noise.c
sv2_hs_limit_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
sv2_hs_limit_CPPFLAGS = $(AM_CPPFLAGS) -DHAVE_SV2
sv2_idle_SOURCES = sv2_idle.c \
	$(top_srcdir)/src/sv2_conn.c \
	$(top_srcdir)/src/sv2_noise.c
sv2_idle_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
sv2_idle_CPPFLAGS = $(AM_CPPFLAGS) -DHAVE_SV2
# Loopback SV2 responder driven by the interop test below. It is a server, so
# it is built for make check but never listed in TESTS.
check_PROGRAMS += sv2_interop_responder
sv2_interop_responder_SOURCES = sv2_interop_responder.c \
	$(top_srcdir)/src/sv2_conn.c \
	$(top_srcdir)/src/sv2_noise.c
sv2_interop_responder_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
sv2_interop_responder_CPPFLAGS = $(AM_CPPFLAGS) -DHAVE_SV2
# Standard channel mining client for testing/sv2-regtest-e2e.sh, which builds
# it on demand. It needs a running daemon, so it is never listed in TESTS.
check_PROGRAMS += sv2_miner
sv2_miner_SOURCES = sv2_miner.c \
	$(top_srcdir)/src/sv2_noise.c
sv2_miner_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
sv2_miner_CPPFLAGS = $(AM_CPPFLAGS) -DHAVE_SV2
endif

# Stratum V2 interoperability test (./configure --enable-sv2-interop). The
# wrapper is copied into the build directory under the name sv2_interop, so
# its results land in test/sv2_interop.log and test/sv2_interop.trs rather
# than next to the source. It exits 77 (SKIP) when cargo is unavailable or
# the crate cannot be built.
if HAVE_SV2_INTEROP
check_SCRIPTS = sv2_interop
TESTS += sv2_interop
AM_TESTS_ENVIRONMENT = \
	SV2_INTEROP_RESPONDER=./sv2_interop_responder; export SV2_INTEROP_RESPONDER; \
	CARGO='$(CARGO)'; export CARGO; \
	SV2_INTEROP_CRATE='$(abs_top_srcdir)/testing/sv2-interop'; export SV2_INTEROP_CRATE; \
	CARGO_TARGET_DIR='$(abs_builddir)/sv2-interop-target'; export CARGO_TARGET_DIR;
endif

sv2_interop: $(top_srcdir)/testing/sv2-interop/sv2_interop.sh
	$(AM_V_GEN)cp $(top_srcdir)/testing/sv2-interop/sv2_interop.sh $@ && chmod +x $@

CLEANFILES = sv2_interop

# Distributed in every configuration so that make distcheck finds them.
EXTRA_DIST = $(top_srcdir)/testing/sv2-interop/sv2_interop.sh \
	$(top_srcdir)/testing/sv2-interop/Cargo.toml \
	$(top_srcdir)/testing/sv2-interop/Cargo.lock \
	$(top_srcdir)/testing/sv2-interop/src/main.rs

clean-local:
	rm -rf sv2-interop-target

if HAVE_SV2
sv2_proxy_jobs_SOURCES = sv2_proxy_jobs.c
sv2_proxy_jobs_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
sv2_proxy_jobs_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
sv2_proxy_jobs_LDFLAGS = -Wl,--gc-sections
endif

if HAVE_SV2
sv2_jdc_session_SOURCES = sv2_jdc_session.c $(top_srcdir)/src/sv2_noise.c
sv2_jdc_session_CPPFLAGS = $(AM_CPPFLAGS) -I$(top_srcdir)/ipc/mining
sv2_jdc_session_CFLAGS = $(AM_CFLAGS) $(CFLAGS) -ffunction-sections -fdata-sections
sv2_jdc_session_LDFLAGS = -Wl,--gc-sections
sv2_jdc_session_LDADD = $(top_builddir)/src/libckpool.a @SV2_LIBS@
endif
