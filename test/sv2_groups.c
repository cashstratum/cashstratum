/*
		* Copyright 2026 Con Kolivas
		*
		* Open real standard/extended wire requests against the stratifier with local
		* session/work stubs. Check the group extranonce and ID namespace invariants.
		*/

#include "config.h"
#include <stdio.h>
#include <fenv.h>
#include <stdlib.h>
#include <string.h>

#include "ckpool.h"
#include "libckpool.h"
#include "connector.h"
#include "stratifier.h"
#include "sv2_codec.h"
#include "sv2_jd.h"
#include "sv2_strat.h"
#include "sv2_work.h"
#include "../src/sv2_strat.c"

ckpool_t ckpool;

struct opened_channel {
	uint32_t channel_id;
	uint32_t group_id;
	unsigned int full_size;
};

static struct opened_channel opened;
static unsigned int success_count, sessions, session_open_calls, open_errors;
static int64_t expected_client;
static uint32_t expected_request;
static void *queued_share;
static double accounted_diff;
/* The worker name the last accounted share named, "(channel)" for none */
static char accounted_worker[64];
static unsigned int accounted_calls;
static uint64_t acknowledged_diff;
static bool custom_test;
static uint32_t test_node_maxtime;
/* A custom-job share past maxtime that still solves a block */
static bool test_custom_solve;
static unsigned int custom_blocks, share_errors;
static char share_error_code[64];
static unsigned int token_pins, token_unpins;
static bool sv2_lock_held(void);
static unsigned int custom_successes;

static void require(bool condition, const char *message)
{
	if (!condition) {
		fprintf(stderr, "FAIL: %s\n", message);
		exit(1);
	}
}

void logmsg(int __maybe_unused loglevel, const char __maybe_unused *fmt, ...)
{
}

static uint32_t ack_last_seq, ack_count;
/* Target of the last Open.Success */
static uint8_t open_target[32];
static struct sv2_close_channel closed;
static unsigned int close_count, set_targets, no_channels;

void connector_sv2_no_channels(int64_t client_id)
{
	require(client_id == expected_client, "no channels noted for the wrong connection");
	require(!sv2_lock_held(), "no channels noted under sv2_lock");
	no_channels++;
}

void connector_sv2_send_plain(int64_t client_id, uint8_t *plain, size_t plainlen)
{
	struct sv2_frame frame;
	const uint8_t *p = plain + SV2_FRAME_HEADER_LEN, *end = plain + plainlen;
	uint8_t target[32], prefix[32], prefix_len;
	uint32_t request;
	uint16_t extranonce_size = 0;

	require(client_id == expected_client, "reply sent to wrong connection");
	require(sv2_decode_header(plain, plainlen, &frame), "reply header");
	if (frame.msg_type == SV2_MSG_SET_CUSTOM_MINING_JOB_SUCCESS) {
		custom_successes++;
		free(plain);
		return;
	}
	if (frame.msg_type == SV2_MSG_SUBMIT_SHARES_SUCCESS) {
		struct sv2_submit_shares_success ack;

		require(sv2_decode_submit_shares_success(p, end - p, &ack), "decode share ack");
		acknowledged_diff += ack.new_shares_sum;
		ack_last_seq = ack.last_sequence_number;
		ack_count = ack.new_submits_accepted_count;
		free(plain);
		return;
	}
	if (frame.msg_type == SV2_MSG_SET_TARGET) {
		set_targets++;
		free(plain);
		return;
	}
	if (frame.msg_type == SV2_MSG_CLOSE_CHANNEL) {
		require(frame.extension_type & SV2_CHANNEL_MSG_BIT, "CloseChannel is a channel message");
		require(sv2_decode_close_channel(p, end - p, &closed), "decode CloseChannel");
		close_count++;
		free(plain);
		return;
	}
	if (frame.msg_type == SV2_MSG_OPEN_MINING_CHANNEL_ERROR) {
		open_errors++;
		free(plain);
		return;
	}
	if (frame.msg_type == SV2_MSG_SUBMIT_SHARES_ERROR) {
		struct sv2_submit_shares_error serr;

		require(sv2_decode_submit_shares_error(p, end - p, &serr), "decode share error");
		snprintf(share_error_code, sizeof(share_error_code), "%s", serr.error_code);
		share_errors++;
		free(plain);
		return;
	}
	require(frame.msg_type == SV2_MSG_OPEN_STANDARD_MINING_CHANNEL_SUCCESS ||
		frame.msg_type == SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL_SUCCESS,
		"expected Open.Success");
	require(sv2_read_u32(&p, end, &request) && request == expected_request,
		"request ID echoed");
	require(sv2_read_u32(&p, end, &opened.channel_id) &&
		sv2_read_u256(&p, end, target), "channel ID and target");
	if (frame.msg_type == SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL_SUCCESS)
		require(sv2_read_u16(&p, end, &extranonce_size), "extended size");
	require(sv2_read_b0_32(&p, end, prefix, &prefix_len) &&
		sv2_read_u32(&p, end, &opened.group_id) && p == end,
		"prefix and group ID");
	opened.full_size = prefix_len + extranonce_size;
	memcpy(open_target, target, 32);
	success_count++;
	free(plain);
}

static bool drop_during_open, fail_open;
/* Only tests that expect an UpdateChannel to change a difficulty allow it */
static bool set_diff_allowed;
static unsigned int set_diff_calls;
static int64_t last_instance;
/* Instances that work was looked up for, to see which channels got jobs */
static int64_t pushed[64];
static unsigned int npushed, tip_changes;
static bool recording;

static void note_push(int64_t instance_id)
{
	if (!recording)
		return;
	require(npushed < sizeof(pushed) / sizeof(pushed[0]), "push record space");
	pushed[npushed++] = instance_id;
}
static bool identity_resolved = true;
/* Queued work is only run when a test asks for it */
static struct {
	void (*func)(void *);
	void *data[SV2_MAX_DEFERRED_GLOBAL + 1];
	unsigned int count;
} test_queue;

ckmsgq_t *create_ckmsgq(const char __maybe_unused *name, const void *func)
{
	static ckmsgq_t queue;

	test_queue.func = (void (*)(void *))func;
	return &queue;
}

bool _ckmsgq_add(ckmsgq_t __maybe_unused *ckmsgq, void *data, bool __maybe_unused head,
		const char __maybe_unused *file, const char __maybe_unused *func,
		const int __maybe_unused line)
{
	require(test_queue.count < SV2_MAX_DEFERRED_GLOBAL, "queue stays bounded");
	test_queue.data[test_queue.count++] = data;
	return true;
}

static void run_queue(void)
{
	unsigned int i, count = test_queue.count;

	test_queue.count = 0;
	for (i = 0; i < count; i++)
		test_queue.func(test_queue.data[i]);
}

/* The per-miner floor stratifier_sv2_miner_floor() reports, and what it was
 * asked about. A d= request stands in for the floor and pins it here; the
 * real precedence is covered by sv2_session. */
static int64_t miner_floor, floor_requested;
static char floor_useragent[SV2_USERAGENT_LEN], floor_identity[SV2_MAX_STR_LEN + 1];
/* What the last session was opened with */
static double session_diff;
static int64_t session_floor;
static bool session_pinned;
static char session_identity[SV2_MAX_STR_LEN + 1];
/* The last identity an address lookup was asked about */
static char resolved_identity[SV2_MAX_STR_LEN + 1];

int64_t stratifier_sv2_miner_floor(const char *useragent, const char *user_identity,
				   int64_t requested_diff, bool *pinned)
{
	snprintf(floor_useragent, sizeof(floor_useragent), "%s", useragent);
	snprintf(floor_identity, sizeof(floor_identity), "%s", user_identity);
	floor_requested = requested_diff;
	*pinned = requested_diff > 0;
	return requested_diff > 0 ? requested_diff : miner_floor;
}

bool stratifier_sv2_identity_resolved(const char *user_identity)
{
	snprintf(resolved_identity, sizeof(resolved_identity), "%s", user_identity);
	return identity_resolved;
}

bool stratifier_sv2_open_session(int64_t __maybe_unused connector_id,
		uint32_t __maybe_unused channel_id, const char __maybe_unused *user_identity,
		const char __maybe_unused *address, int __maybe_unused server,
		const uint8_t __maybe_unused *enonce1, int __maybe_unused enonce1_len,
		double diff, int64_t floor, bool pinned, int64_t *out_instance_id)
{
	session_open_calls++;
	session_diff = diff;
	session_floor = floor;
	session_pinned = pinned;
	snprintf(session_identity, sizeof(session_identity), "%s", user_identity);
	if (fail_open)
		return false;
	/* Never reused, unlike the number of sessions */
	*out_instance_id = ++last_instance;
	sessions++;
	if (drop_during_open)
		sv2_strat_drop_client(connector_id);
	return true;
}

/* Sessions closed for each drop reason */
static unsigned int close_reasons[DR_MAX];

void stratifier_sv2_close_session(int64_t __maybe_unused instance_id, int reason)
{
	require(sessions > 0, "closing live session");
	require(reason >= 0 && reason < DR_MAX, "close reason in range");
	close_reasons[reason]++;
	sessions--;
}

bool stratifier_sv2_alloc_enonce1(uint8_t *out, int len)
{
	memset(out, 0, len);
	return true;
}

/* No live pool work is needed to inspect Open.Success. */
bool stratifier_sv2_snapshot_work(struct sv2_work_snap __maybe_unused *out,
		int64_t instance_id)
{
	note_push(instance_id);
	return false;
}

/* A broadcast takes the common work once, then fills it in for each session */
static unsigned int bases_held, bases_taken;

bool stratifier_sv2_get_base(struct sv2_work_snap *out, void **wbref)
{
	memset(out, 0, sizeof(*out));
	*wbref = &bases_held;
	bases_held++;
	bases_taken++;
	return true;
}

bool stratifier_sv2_user_work(void *wbref, int64_t instance_id,
			      struct sv2_work_snap __maybe_unused *snap,
			      uint8_t __maybe_unused merkle_root[32])
{
	require(wbref == &bases_held && bases_held, "work from a held base");
	note_push(instance_id);
	return false;
}

void stratifier_sv2_put_base(void *wbref)
{
	require(wbref == &bases_held && bases_held, "base released once");
	bases_held--;
}

bool stratifier_sv2_merkle_root(int64_t instance_id,
		uint8_t __maybe_unused merkle_root_le[32], int64_t __maybe_unused *wb_id_out,
		uint32_t __maybe_unused *version_out, uint32_t __maybe_unused *ntime_out,
		uint32_t __maybe_unused *nbits_out, uint8_t __maybe_unused prevhash_out[32])
{
	note_push(instance_id);
	return false;
}

bool sv2_jd_enabled(void)
{
	return custom_test;
}

static void send_request(uint8_t type, const uint8_t *payload, size_t len, bool setup)
{
	uint8_t *frame, *reply;
	size_t framelen, replylen;
	struct sv2_frame header;

	require(sv2_build_frame(0, type, payload, len, &frame, &framelen), "request frame");
	reply = sv2_strat_handle_frame(expected_client, frame, framelen, &replylen);
	if (setup)
		require(reply && sv2_decode_header(reply, replylen, &header) &&
			header.msg_type == SV2_MSG_SETUP_CONNECTION_SUCCESS, "setup succeeds");
	else
		require(!reply && !replylen, "open reply was queued");
	free(reply);
	free(frame);
}

static void check_connection(int64_t client_id, bool extended_first)
{
	struct sv2_setup_connection setup = {0};
	struct opened_channel channels[8];
	uint8_t payload[512], target[32], *p;
	struct sv2_client *c;
	size_t len;
	unsigned int before, i, j;
	bool extended;

	expected_client = client_id;
	setup.min_version = setup.max_version = 2;
	require(sv2_encode_setup_connection(payload, sizeof(payload), &len, &setup),
		"encode setup");
	/* A connection is only set up once, then can open more channels */
	c = client_get(client_id, false);
	if (!c || !c->setup_ok)
		send_request(SV2_MSG_SETUP_CONNECTION, payload, len, true);
	if (c)
		client_put(c);
	memset(target, 0xff, sizeof(target));
	for (i = 0; i < 8; i++) {
		extended = (i % 2 == 0) == extended_first;
		expected_request = i + 1;
		p = payload;
		sv2_write_u32(&p, expected_request);
		sv2_write_str0_255(&p, "worker");
		sv2_write_f32(&p, 0);
		sv2_write_u256(&p, target);
		if (extended)
			sv2_write_u16(&p, i % 3); /* Smaller minima still get full pool space. */
		before = success_count;
		send_request(extended ? SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL :
			     SV2_MSG_OPEN_STANDARD_MINING_CHANNEL, payload, p - payload, false);
		require(success_count == before + 1, "one open success");
		channels[i] = opened;
		require(opened.full_size == (unsigned int)(ckpool.nonce1length +
			(extended ? ckpool.nonce2length : 0)), "negotiated full extranonce size");
		for (j = 0; j <= i; j++) {
			require(opened.group_id != channels[j].channel_id &&
				opened.channel_id != channels[j].group_id, "group/mining namespace collision");
			if (j == i)
				continue;
			require(opened.channel_id != channels[j].channel_id, "unique mining ID");
			if (opened.group_id == channels[j].group_id)
				require(opened.full_size == channels[j].full_size,
					"same group has unequal full extranonce sizes");
			if (opened.full_size == channels[j].full_size)
				require(opened.group_id == channels[j].group_id, "compatible channels reuse group");
		}
	}
}

/* Submit an old job after two retargets; both the worker and wire ACK must
 * retain the job's difficulty for standard and extended channels. */
static void check_job_targets(bool extended)
{
	struct sv2_channel *ch;
	struct sv2_submit_shares_extended sub = {0};
	struct sv2_custom_job *dead = NULL;
	uint8_t payload[128];
	size_t len;

	ckpool.nonce1length = 4;
	ckpool.nonce2length = 8;
	check_connection(1, extended);
	ch = channel_find_ref(1, SV2_FIRST_CHANNEL_ID);
	sv2_strat_set_instance_diff(ch->instance_id, 100);
	mutex_lock(&sv2_lock);
	channel_note_job_locked(ch, 1, 1000, false, NULL, 0x20000000, false, &dead);
	mutex_unlock(&sv2_lock);
	sv2_strat_set_instance_diff(ch->instance_id, 400);
	mutex_lock(&sv2_lock);
	channel_note_job_locked(ch, 2, 1001, false, NULL, 0x20000000, false, &dead);
	mutex_unlock(&sv2_lock);

	sub.base.channel_id = ch->channel_id;
	sub.base.sequence_number = 1;
	sub.base.job_id = 1;
	sub.base.version = 0x20000000;
	sub.extranonce_len = ch->extranonce_size;
	require(sv2_encode_submit_shares_extended(payload, sizeof(payload), &len, &sub), "encode share");
	send_request(extended ? SV2_MSG_SUBMIT_SHARES_EXTENDED : SV2_MSG_SUBMIT_SHARES_STANDARD,
		     payload, extended ? len : 24, false);
	require(queued_share != NULL, "share queued");
	sv2_strat_set_instance_diff(ch->instance_id, 50);
	accounted_diff = 0;
	acknowledged_diff = 0;
	sv2_strat_process_share_job(queued_share);
	queued_share = NULL;
	flush_success_batch(ch);
	require(accounted_diff == 100 && acknowledged_diff == 100,
		"old active job keeps its target across retargets and queue delay");
	channel_put(ch);
	sv2_strat_drop_all();
}

/* A TLV, type and length little endian */
static size_t put_tlv(uint8_t *buf, uint16_t ext, uint8_t field, const void *val, size_t vlen)
{
	buf[0] = ext & 0xff;
	buf[1] = ext >> 8;
	buf[2] = field;
	buf[3] = vlen & 0xff;
	buf[4] = (vlen >> 8) & 0xff;
	memcpy(buf + 5, val, vlen);
	return 5 + vlen;
}

/* RequestExtensions on the connection under test; true if 0x0002 is in a
 * Success answer */
static bool request_extensions(const uint16_t *exts, uint16_t count)
{
	struct sv2_request_extensions req = {0};
	struct sv2_request_extensions_success ok;
	uint8_t payload[64], *frame, *reply;
	size_t len, framelen, replylen;
	struct sv2_frame header;
	bool granted = false;
	unsigned int i;

	req.request_id = 5;
	req.count = count;
	memcpy(req.extensions, exts, count * sizeof(uint16_t));
	require(sv2_encode_request_extensions(payload, sizeof(payload), &len, &req),
		"encode RequestExtensions");
	require(sv2_build_frame(SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, len,
				&frame, &framelen), "RequestExtensions frame");
	reply = sv2_strat_handle_frame(expected_client, frame, framelen, &replylen);
	require(reply && sv2_decode_header(reply, replylen, &header) &&
		header.extension_type == SV2_EXT_NEGOTIATION, "RequestExtensions answered");
	if (header.msg_type == SV2_MSG_REQUEST_EXTENSIONS_SUCCESS) {
		require(sv2_decode_request_extensions_success(reply + SV2_FRAME_HEADER_LEN,
							      header.msg_length, &ok), "decode Success");
		for (i = 0; i < ok.count; i++)
			granted |= ok.extensions[i] == SV2_EXT_WORKER_HASHRATE;
	}
	free(reply);
	free(frame);
	return granted;
}

/* Submit an extended share for job 1 with tlv appended. Returns the code of
 * an immediate SubmitShares.Error, or "" once the share was queued and
 * accounted, with the worker it named in accounted_worker. */
static const char *submit_tlv(struct sv2_channel *ch, const uint8_t *tlv, size_t tlvlen)
{
	static struct sv2_submit_shares_error err;
	struct sv2_submit_shares_extended sub = {0};
	uint8_t payload[256], *frame, *reply;
	size_t len, framelen, replylen;
	struct sv2_frame header;
	static uint32_t seq;

	sub.base.channel_id = ch->channel_id;
	sub.base.sequence_number = ++seq;
	sub.base.job_id = 1;
	sub.base.version = 0x20000000;
	sub.extranonce_len = ch->extranonce_size;
	require(sv2_encode_submit_shares_extended(payload, sizeof(payload), &len, &sub),
		"encode share");
	require(len + tlvlen <= sizeof(payload), "share fits");
	memcpy(payload + len, tlv, tlvlen);
	require(sv2_build_frame(0, SV2_MSG_SUBMIT_SHARES_EXTENDED, payload, len + tlvlen,
				&frame, &framelen), "share frame");
	accounted_calls = 0;
	accounted_worker[0] = '\0';
	reply = sv2_strat_handle_frame(expected_client, frame, framelen, &replylen);
	free(frame);
	if (reply) {
		require(!queued_share, "a rejected share is not queued");
		require(sv2_decode_header(reply, replylen, &header) &&
			header.msg_type == SV2_MSG_SUBMIT_SHARES_ERROR &&
			sv2_decode_submit_shares_error(reply + SV2_FRAME_HEADER_LEN,
						       header.msg_length, &err), "SubmitShares.Error");
		free(reply);
		return err.error_code;
	}
	require(queued_share != NULL, "share queued");
	sv2_strat_process_share_job(queued_share);
	queued_share = NULL;
	flush_success_batch(ch);
	require(accounted_calls == 1, "share accounted once");
	return "";
}

/* The worker an accepted share was credited to, or an error code */
static const char *tlv_result(struct sv2_channel *ch, const uint8_t *tlv, size_t tlvlen)
{
	const char *code = submit_tlv(ch, tlv, tlvlen);

	return code[0] ? code : accounted_worker;
}

/*
 * Extension 0x0002: once negotiated, a user_identity TLV after the fields of
 * a SubmitSharesExtended names the worker its share is credited to. Before,
 * or on a connection that never asked, every trailing byte is ignored.
 */
static void check_worker_tlv(void)
{
	const uint16_t want2[1] = { SV2_EXT_WORKER_HASHRATE };
	const uint16_t other[1] = { 0x4c54 };
	struct sv2_custom_job *dead = NULL;
	char long_name[40], max_name[33];
	uint8_t tlv[128];
	struct sv2_channel *ch;
	struct sv2_client *c;
	size_t n;

	ckpool.nonce1length = 4;
	ckpool.nonce2length = 8;
	check_connection(3, true);
	ch = channel_find_ref(3, SV2_FIRST_CHANNEL_ID);
	require(ch && !ch->standard, "extended channel for TLV shares");
	mutex_lock(&sv2_lock);
	channel_note_job_locked(ch, 1, 1000, false, NULL, 0x20000000, false, &dead);
	mutex_unlock(&sv2_lock);
	memset(long_name, 'a', sizeof(long_name));
	memset(max_name, 'm', 32);
	max_name[32] = '\0';

	/* Not negotiated: the TLV is ignored, even one that would be rejected */
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "rig7", 4);
	require(!strcmp(tlv_result(ch, tlv, n), "(channel)"), "unnegotiated TLV ignored");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, long_name, 40);
	require(!strcmp(tlv_result(ch, tlv, n), "(channel)"), "unnegotiated long TLV ignored");
	require(!strcmp(tlv_result(ch, (const uint8_t *)"\x02", 1), "(channel)"),
		"unnegotiated trailing byte ignored");

	/* Another extension alone is refused, as before */
	require(!request_extensions(other, 1), "unknown extension not granted");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "rig7", 4);
	require(!strcmp(tlv_result(ch, tlv, n), "(channel)"), "still ignored after a refusal");

	require(request_extensions(want2, 1), "0x0002 granted");
	c = client_get(3, false);
	require(c && c->worker_names, "connection notes 0x0002");
	client_put(c);

	/* The name reaches the stratifier, which credits it under the user */
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "rig7", 4);
	require(!strcmp(tlv_result(ch, tlv, n), "rig7"), "named worker credited");
	require(!strcmp(tlv_result(ch, NULL, 0), "(channel)"), "no TLV, channel worker");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "", 0);
	require(!strcmp(tlv_result(ch, tlv, n), "(channel)"), "empty name, channel worker");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, max_name, 32);
	require(!strcmp(tlv_result(ch, tlv, n), max_name), "32 byte name credited");

	/* Unknown types are skipped; the first user_identity is used */
	n = put_tlv(tlv, 0x0003, 0x01, "zz", 2);
	n += put_tlv(tlv + n, SV2_EXT_WORKER_HASHRATE, 0x02, "other field", 11);
	n += put_tlv(tlv + n, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "rig8", 4);
	n += put_tlv(tlv + n, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "rig9", 4);
	require(!strcmp(tlv_result(ch, tlv, n), "rig8"), "unknown TLVs skipped, first name used");
	n = put_tlv(tlv, 0x0003, 0x01, long_name, 40);
	require(!strcmp(tlv_result(ch, tlv, n), "(channel)"), "long unknown TLV skipped");

	/* A difficulty token is removed and requests nothing */
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "rig9+d=5000", 11);
	require(!strcmp(tlv_result(ch, tlv, n), "rig9"), "+d= removed from the name");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "+d=5000", 7);
	require(!strcmp(tlv_result(ch, tlv, n), "(channel)"), "name of only +d=, channel worker");

	/* Rejected messages */
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, long_name, 33);
	require(!strcmp(tlv_result(ch, tlv, n), "invalid-user-identity"), "33 bytes rejected");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "ri\tg", 4);
	require(!strcmp(tlv_result(ch, tlv, n), "invalid-user-identity"), "control byte rejected");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "ri\x7fg", 4);
	require(!strcmp(tlv_result(ch, tlv, n), "invalid-user-identity"), "DEL rejected");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "ri\xc3\xb6g", 5);
	require(!strcmp(tlv_result(ch, tlv, n), "invalid-user-identity"), "non-ASCII rejected");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "_rig", 4);
	require(!strcmp(tlv_result(ch, tlv, n), "invalid-user-identity"),
		"name V1 refuses rejected");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "a/b", 3);
	require(!strcmp(tlv_result(ch, tlv, n), "invalid-user-identity"), "'/' rejected");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "+d=5.rig", 8);
	require(!strcmp(tlv_result(ch, tlv, n), "invalid-user-identity"),
		"name left starting with '.' rejected");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, "rig7", 4);
	require(!strcmp(tlv_result(ch, tlv, n - 1), "invalid-user-identity"),
		"value cut short rejected");
	require(!strcmp(tlv_result(ch, tlv, 3), "invalid-user-identity"), "header cut short rejected");
	n += put_tlv(tlv + n, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, long_name, 33);
	require(!strcmp(tlv_result(ch, tlv, n), "invalid-user-identity"),
		"any invalid user_identity rejects the message");
	/* The spec's example reads its type and length big endian; on the
	 * little endian wire that is extension 0x0200 with a 2560 byte value */
	require(!strcmp(tlv_result(ch, (const uint8_t *)"\x00\x02\x01\x00\x0aWorker_001", 15),
			"invalid-user-identity"), "type and length are little endian");

	/* Asking again without 0x0002 withdraws it */
	require(!request_extensions(other, 1), "0x0002 not asked for again");
	n = put_tlv(tlv, SV2_EXT_WORKER_HASHRATE, SV2_TLV_USER_IDENTITY, long_name, 40);
	require(!strcmp(tlv_result(ch, tlv, n), "(channel)"), "ignored once withdrawn");

	channel_put(ch);
	free_dead_custom_jobs(dead);
	sv2_strat_drop_all();
}

static void check_custom_request(struct sv2_set_custom_mining_job *req, bool accept)
{
	uint8_t payload[65536], *frame, *reply;
	size_t len, flen, rlen;
	unsigned int before = custom_successes;

	require(sv2_encode_set_custom_mining_job(payload, sizeof(payload), &len, req), "encode custom");
	require(sv2_build_frame(SV2_CHANNEL_MSG_BIT, SV2_MSG_SET_CUSTOM_MINING_JOB,
		payload, len, &frame, &flen), "frame custom");
	reply = sv2_strat_handle_frame(expected_client, frame, flen, &rlen);
	if (accept)
		require(!reply && custom_successes == before + 1, "custom accepted");
	else
		require(reply && reply[2] == SV2_MSG_SET_CUSTOM_MINING_JOB_ERROR &&
			custom_successes == before, "custom rejected");
	free(frame);
	free(reply);
}

/* Whether a custom-job share at ntime is credited: inside the hard window
 * validate_custom_share() applies and not past the node's maxtime */
static bool custom_ntime_ok(struct sv2_channel *ch, uint32_t ntime)
{
	uint8_t zeros[12] = {0}, hash[32];
	char error[64] = "";
	double diff;
	bool ok;

	ok = validate_custom_share(ch->custom, zeros, 4, zeros, 8, ntime, 0,
				   ch->custom->version, hash, &diff, error, sizeof(error));
	require(ok || !strcmp(error, "invalid-ntime"), "only the ntime window rejects");
	return ok && custom_ntime_creditable(ch->custom, ntime);
}

/* Submit one extended share at ntime on the channel's custom job and run it */
static void run_custom_share(struct sv2_channel *ch, uint32_t ntime)
{
	struct sv2_submit_shares_extended sub = {0};
	uint8_t payload[128];
	size_t len;

	sub.base.channel_id = ch->channel_id;
	sub.base.sequence_number = 77;
	sub.base.job_id = ch->active_job_id;
	sub.base.version = ch->custom->version;
	sub.base.ntime = ntime;
	sub.extranonce_len = ch->extranonce_size;
	require(sv2_encode_submit_shares_extended(payload, sizeof(payload), &len, &sub),
		"encode custom share past maxtime");
	send_request(SV2_MSG_SUBMIT_SHARES_EXTENDED, payload, len, false);
	require(queued_share != NULL, "custom share past maxtime queued");
	sv2_strat_process_share_job(queued_share);
	queued_share = NULL;
}

/* The node's maxtime caps both the job's min_ntime and every share's ntime;
 * without one the fixed roll of 600 s past min_ntime applies. */
static void check_custom_ntime_window(struct sv2_channel *ch,
				      struct sv2_set_custom_mining_job *req)
{
	uint32_t now = time(NULL);

	/* No maxtime: min_ntime + NTIME_ROLL_MAX (600 s), no further */
	require(NTIME_ROLL_MAX == 600, "fallback roll is 600 s");
	test_node_maxtime = 0;
	req->min_ntime = now - 10;
	check_custom_request(req, true);
	require(ch->custom->maxtime == 0, "no maxtime recorded on the job");
	require(custom_ntime_ok(ch, now - 10), "fallback accepts min_ntime");
	require(custom_ntime_ok(ch, now - 10 + NTIME_ROLL_MAX), "fallback accepts the full roll");
	require(!custom_ntime_ok(ch, now - 10 + NTIME_ROLL_MAX + 1), "fallback rejects past the roll");
	require(!custom_ntime_ok(ch, now - 11), "fallback rejects before min_ntime");

	/* maxtime 300s ahead: a job may start at it but not after it */
	test_node_maxtime = now + 300;
	req->min_ntime = now + 301;
	check_custom_request(req, false);
	req->min_ntime = now + 300;
	check_custom_request(req, true);
	require(ch->custom->maxtime == now + 300, "maxtime recorded on the job");
	require(custom_ntime_ok(ch, now + 300), "accepts min_ntime at maxtime");
	require(!custom_ntime_ok(ch, now + 301), "rejects one past maxtime");

	/* Shares roll up to maxtime and are rejected one second past it */
	req->min_ntime = now - 10;
	check_custom_request(req, true);
	require(custom_ntime_ok(ch, now - 10), "accepts unrolled ntime under maxtime");
	require(custom_ntime_ok(ch, now + 300), "accepts ntime at maxtime");
	require(!custom_ntime_ok(ch, now + 301), "rejects ntime past maxtime");
	require(!custom_ntime_ok(ch, now - 10 + NTIME_ROLL_MAX), "maxtime tightens the fixed roll");

	/* Past maxtime a share is never credited (the account stub aborts if
	 * called), but a block it solves is still submitted */
	{
		unsigned int blocks = custom_blocks, errors = share_errors;

		test_custom_solve = true;
		run_custom_share(ch, now + 301);
		require(custom_blocks == blocks + 1, "block solved past maxtime is still submitted");
		require(share_errors == errors + 1 && !strcmp(share_error_code, "invalid-ntime"),
			"and the share is refused as invalid-ntime");
		test_custom_solve = false;
		run_custom_share(ch, now + 301);
		require(custom_blocks == blocks + 1, "no block without a solve");
		require(share_errors == errors + 2 && !strcmp(share_error_code, "invalid-ntime"),
			"share past maxtime refused");
	}

	/* A later template's maxtime extends an existing job's window */
	test_node_maxtime = now + 600;
	require(custom_ntime_ok(ch, now + 600), "newer node maxtime applies to an older job");
	require(!custom_ntime_ok(ch, now + 601), "and still caps it");
	test_node_maxtime = 0;
	require(custom_ntime_ok(ch, now + 300), "job keeps its own maxtime");
	require(!custom_ntime_ok(ch, now + 301), "job's own maxtime still caps it");

	/* A maxtime further out than the fixed roll is still the node's limit */
	test_node_maxtime = now + 1000;
	req->min_ntime = now - 10;
	check_custom_request(req, true);
	require(custom_ntime_ok(ch, now - 10 + NTIME_ROLL_MAX + 1),
		"a far maxtime reaches past the fixed roll");
	require(custom_ntime_ok(ch, now + 1000), "accepts ntime at a far maxtime");
	require(!custom_ntime_ok(ch, now + 1001), "rejects one past a far maxtime");

	/* No maxtime: a share past the 600 s credit roll is refused, but a block
	 * it solves is still submitted inside NTIME_SOLVE_MAX */
	test_node_maxtime = 0;
	req->min_ntime = now - 10;
	check_custom_request(req, true);
	{
		unsigned int blocks = custom_blocks, errors = share_errors;

		test_custom_solve = true;
		run_custom_share(ch, now - 10 + NTIME_ROLL_MAX + 1);
		require(custom_blocks == blocks + 1, "block solved past the credit roll is submitted");
		require(share_errors == errors + 1 && !strcmp(share_error_code, "invalid-ntime"),
			"and its share is refused as invalid-ntime");
		run_custom_share(ch, now - 10 + NTIME_SOLVE_MAX);
		require(custom_blocks == blocks + 2, "block solved at the solve roll is submitted");
		run_custom_share(ch, now - 10 + NTIME_SOLVE_MAX + 1);
		require(custom_blocks == blocks + 2, "no block past the solve roll");
		require(share_errors == errors + 3 && !strcmp(share_error_code, "invalid-ntime"),
			"and that share is refused as invalid-ntime");
		test_custom_solve = false;
	}
}

static void check_custom_validation(void)
{
	struct sv2_set_custom_mining_job req = {0};
	struct sv2_channel *ch;
	struct sv2_client *client;
	uint8_t outputs[3003] = {0}, zeros[12] = {0}, hash[32];
	char error[64];
	double diff;
	unsigned int i;

	custom_test = true;
	ckpool.nonce1length = 4;
	ckpool.nonce2length = 8;
	check_connection(1, true);
	client = client_get(1, false);
	client->flags |= SV2_FLAG_REQUIRES_WORK_SELECTION;
	client_put(client);
	ch = channel_find_ref(1, SV2_FIRST_CHANNEL_ID);
	req.channel_id = ch->channel_id;
	req.mining_job_token_len = 1;
	req.version = 0x20000000;
	memset(req.prev_hash, 0x12, 32);
	req.nbits = 0x17021ec5;
	req.min_ntime = time(NULL) - 10;
	req.coinbase_prefix_len = ser_number(req.coinbase_prefix, 700000);
	req.coinbase_tx_version = 2;
	req.coinbase_tx_input_nSequence = UINT32_MAX;
	outputs[0] = 0xfd; outputs[1] = 0x2c; outputs[2] = 1;
	for (i = 0; i < 300; i++) {
		outputs[3 + i * 10 + 8] = 1;
		outputs[3 + i * 10 + 9] = 0x51;
	}
	req.coinbase_tx_outputs = outputs;
	req.coinbase_tx_outputs_len = sizeof(outputs);
	check_custom_request(&req, true);
	require(validate_custom_share(ch->custom, zeros, 4, zeros, 8,
		req.min_ntime, 0, req.version, hash, &diff, error, sizeof(error)),
		"accepted large coinbase hashes successfully");
	/* Group requests install one shared ID/material on extended members.
	 * Standard members are ignored and invalid group requests change none. */
	{
		struct sv2_channel *member, *tmp;
		uint32_t group_job;
		unsigned int count = 0, before;
		uint8_t payload[65536];
		size_t len;

		req.channel_id = SV2_EXTENDED_GROUP_ID;
		check_custom_request(&req, true);
		group_job = ch->active_job_id;
		HASH_ITER(hh, sv2_channels, member, tmp) {
			if (member->standard) {
				require(!member->custom, "standard channel ignores group custom job");
				continue;
			}
			require(member->active_job_id == group_job && member->custom == ch->custom,
				"extended group shares job ID and immutable material");
			count++;
		}
		require(count == 4 && ch->custom->refs == count, "group material references");
		req.nbits++;
		check_custom_request(&req, false);
		req.nbits--;
		require(ch->active_job_id == group_job, "invalid group request is atomic");
		req.channel_id = SV2_STANDARD_GROUP_ID;
		before = custom_successes;
		require(sv2_encode_set_custom_mining_job(payload, sizeof(payload), &len, &req),
			"encode standard group custom request");
		send_request(SV2_MSG_SET_CUSTOM_MINING_JOB, payload, len, false);
		require(custom_successes == before, "standard-only group ignored");
		req.channel_id = ch->channel_id;
	}
	req.min_ntime = 0;
	check_custom_request(&req, false);
	req.min_ntime = time(NULL) + 7201;
	check_custom_request(&req, false);
	check_custom_ntime_window(ch, &req);
	req.min_ntime = time(NULL);
	req.nbits++;
	check_custom_request(&req, false);
	req.nbits--;
	req.coinbase_prefix[1] ^= 1;
	check_custom_request(&req, false);
	req.coinbase_prefix[1] ^= 1;
	req.coinbase_prefix_len = 89;
	check_custom_request(&req, false);
	req.coinbase_prefix_len = ser_number(req.coinbase_prefix, 700000);

	/* Filling the job ring replaces every custom job, releasing each after
	 * unlocking */
	{
		unsigned int unpins = token_unpins;

		for (i = 0; i < SV2_JOB_RING; i++)
			check_custom_request(&req, true);
		require(token_unpins > unpins, "replaced custom jobs released");
	}

	/* A share on a custom job shares the job, and with it the job's token pin,
	 * rather than copying it, keeping it after the ring replaces it. Its last
	 * reference then releases the token, without sv2_lock. */
	{
		struct sv2_submit_shares_extended sub = {0};
		struct sv2_custom_job *cj = ch->custom;
		struct sv2_share_job *job;
		uint8_t payload[128];
		unsigned int pins = token_pins, unpins = token_unpins, refs = cj->refs;
		size_t len;

		sub.base.channel_id = ch->channel_id;
		sub.base.sequence_number = 9;
		sub.base.job_id = ch->active_job_id;
		sub.base.version = req.version;
		sub.extranonce_len = ch->extranonce_size;
		require(sv2_encode_submit_shares_extended(payload, sizeof(payload), &len, &sub),
			"encode custom share");
		send_request(SV2_MSG_SUBMIT_SHARES_EXTENDED, payload, len, false);
		job = queued_share;
		require(job && job->is_custom && job->custom == cj && cj->refs == refs + 1 &&
			token_pins == pins, "custom share shares the job and its pin");
		free_share_job(queued_share);
		queued_share = NULL;
		require(cj->refs == refs && token_unpins == unpins, "and gives it back");

		send_request(SV2_MSG_SUBMIT_SHARES_EXTENDED, payload, len, false);
		job = queued_share;
		require(job && job->custom == cj, "custom share queued again");
		for (i = 0; i < SV2_JOB_RING; i++)
			check_custom_request(&req, true);
		/* The others the ring held are released */
		require(ch->custom != cj && cj->refs == 1, "replaced job lives on for the share");
		unpins = token_unpins;
		free_share_job(queued_share);
		queued_share = NULL;
		require(token_unpins == unpins + 1, "its last reference releases the token");
	}
	/* A new tip clears custom jobs, releasing them after unlocking */
	require(ch->custom && token_pins > token_unpins, "custom jobs still held");
	sv2_strat_on_work_update(true);
	require(!ch->custom, "tip change clears custom jobs");
	/* Dropping a channel releases its custom jobs once it's freed */
	check_custom_request(&req, true);
	require(ch->custom && token_pins > token_unpins, "new custom job held");
	channel_put(ch);
	sv2_strat_drop_all();
	require(token_pins == token_unpins, "every pinned token unpinned");
	custom_test = false;
}

/* Every index has exactly the open channels it should, and no others */
static void check_indexes(void)
{
	unsigned int instances = 0, batches = 0, listed = 0, batched = 0;
	struct sv2_channel *ch, *tmp, *found;
	struct sv2_client *c, *ctmp;

	HASH_ITER(hh, sv2_channels, ch, tmp) {
		HASH_FIND(inst_hh, sv2_instances, &ch->instance_id, sizeof(ch->instance_id), found);
		require(found == (ch->instance_id ? ch : NULL), "found by instance");
		require(ch->source && !ch->batch_prev == !ch->batch_count,
			"listed only while it has a batch");
		instances += !!ch->instance_id;
		batches += !!ch->batch_count;
	}
	HASH_ITER(hh, sv2_clients, c, ctmp) {
		DL_FOREACH2(c->open_channels, ch, client_next) {
			require(ch->client_id == c->client_id, "listed by its own client");
			HASH_FIND(hh, sv2_channels, &ch->key, sizeof(ch->key), found);
			require(found == ch, "client only lists open channels");
			listed++;
		}
	}
	DL_FOREACH2(sv2_batches, ch, batch_next) {
		require(ch->source && ch->batch_count, "only open channels are flushed");
		batched++;
	}
	require(listed == HASH_COUNT(sv2_channels) &&
		HASH_CNT(inst_hh, sv2_instances) == instances &&
		batched == batches && sv2_batch_count == batches, "nothing missing or left over");
}

/* Anything left over here would eventually lock out all SV2 clients */
static void require_nothing_used(void)
{
	check_indexes();
	require(!sv2_channels && !sv2_channel_slots && !sv2_sources && !sv2_deferred_opens &&
		!sv2_instances && !sv2_batches && !sessions, "everything used was given back");
}

static void check_admission_limits(void)
{
	struct sv2_source *source;
	struct sv2_client *c;
	unsigned int i;

	c = client_get(77, true);
	mutex_lock(&sv2_lock);
	for (i = 0; i < SV2_MAX_SHARES_CLIENT; i++)
		require(reserve_share_locked(c, sizeof(struct sv2_share_job)), "share reservation");
	require(!reserve_share_locked(c, sizeof(struct sv2_share_job)), "client share count cap");
	mutex_unlock(&sv2_lock);
	sv2_strat_drop_client(77);
	for (i = 0; i < SV2_MAX_SHARES_CLIENT; i++)
		release_share(c, sizeof(struct sv2_share_job));
	require(!sv2_queued_shares && !sv2_queued_share_bytes, "drop drains reservations");
	mutex_lock(&sv2_lock);
	require(reserve_share_locked(c, SV2_MAX_SHARE_BYTES_CLIENT), "byte budget boundary");
	require(!reserve_share_locked(c, 1), "client share byte cap");
	mutex_unlock(&sv2_lock);
	release_share(c, SV2_MAX_SHARE_BYTES_CLIENT);
	client_put(c);

	for (i = 0; i < SV2_MAX_CHANNELS_CLIENT / 8; i++)
		check_connection(1, true);
	c = client_get(1, false);
	require(c->channels == SV2_MAX_CHANNELS_CLIENT && !reserve_channel(c, &source),
		"channel admission cap");
	client_put(c);
	sv2_strat_drop_all();
	require_nothing_used();
}

static void setup_client(int64_t id, const char *address)
{
	struct sv2_setup_connection setup = { .min_version = 2, .max_version = 2 };
	uint8_t payload[512];
	size_t len;

	expected_client = id;
	sv2_strat_note_client(id, address, 0, 0);
	require(sv2_encode_setup_connection(payload, sizeof(payload), &len, &setup),
		"encode setup");
	send_request(SV2_MSG_SETUP_CONNECTION, payload, len, true);
}

enum open_result { OPENED, REFUSED, WAITING };
/* The error code of the last open that was refused */
static char refused_code[64];

/* Open a channel and report what happened to it straight away. junk is how
 * many bytes to add to the end of the message. */
static enum open_result open_channel(int64_t id, bool extended, unsigned int junk)
{
	unsigned int before = success_count, queued = test_queue.count;
	uint8_t *payload = ckzalloc(512 + junk), target[32], *p = payload, *frame, *reply;
	struct sv2_frame header;
	size_t framelen, replylen;

	expected_client = id;
	expected_request = 1;
	memset(target, 0xff, sizeof(target));
	sv2_write_u32(&p, 1);
	sv2_write_str0_255(&p, "worker");
	sv2_write_f32(&p, 0);
	sv2_write_u256(&p, target);
	if (extended)
		sv2_write_u16(&p, 0);
	require(sv2_build_frame(0, extended ? SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL :
				SV2_MSG_OPEN_STANDARD_MINING_CHANNEL, payload,
				p - payload + junk, &frame, &framelen), "open frame");
	reply = sv2_strat_handle_frame(id, frame, framelen, &replylen);
	free(payload);
	free(frame);
	if (reply) {
		struct sv2_open_channel_error err;

		require(sv2_decode_header(reply, replylen, &header) &&
			header.msg_type == SV2_MSG_OPEN_MINING_CHANNEL_ERROR &&
			success_count == before && test_queue.count == queued,
			"refused open only replies with an error");
		require(sv2_decode_open_channel_error(reply + SV2_FRAME_HEADER_LEN,
						      replylen - SV2_FRAME_HEADER_LEN, &err) &&
			err.request_id == 1, "refused open error decodes");
		snprintf(refused_code, sizeof(refused_code), "%s", err.error_code);
		free(reply);
		return REFUSED;
	}
	if (success_count == before + 1)
		return OPENED;
	require(success_count == before && test_queue.count == queued + 1, "open is waiting");
	return WAITING;
}

static void check_source_limits(void)
{
	unsigned int i;

	/* One source can't get past its limit with more connections */
	ckpool.sv2_max_source_channels = 6;
	setup_client(1, "192.0.2.1");
	setup_client(2, "::ffff:192.0.2.1");
	setup_client(3, "192.0.2.2");
	for (i = 0; i < 6; i++)
		require(open_channel(1 + i % 2, i & 2, 0) == OPENED, "source within its limit");
	require(open_channel(1, false, 0) == REFUSED && open_channel(2, true, 0) == REFUSED,
		"source limit covers all of its connections");
	require(open_channel(3, true, 0) == OPENED, "another source isn't affected");
	close_channels(2, SV2_FIRST_CHANNEL_ID, DR_OTHER);
	require(open_channel(1, true, 0) == OPENED && open_channel(1, true, 0) == REFUSED,
		"closing a channel makes room for one more");
	sv2_strat_drop_client(1);
	setup_client(4, "192.0.2.1");
	require(open_channel(4, false, 0) == OPENED, "disconnecting makes room");
	sv2_strat_drop_all();
	require_nothing_used();

	/* A source limited by its /64 */
	ckpool.sv2_max_source_channels = 1;
	setup_client(1, "2001:db8::1");
	setup_client(2, "2001:db8::2");
	setup_client(3, "2001:db8:0:1::1");
	require(open_channel(1, false, 0) == OPENED && open_channel(2, false, 0) == REFUSED &&
		open_channel(3, false, 0) == OPENED, "IPv6 sources are a /64");
	sv2_strat_drop_all();
	require_nothing_used();

	/* Pool limit, then every way an open can fail has to give back its slot */
	ckpool.sv2_max_source_channels = 0;
	ckpool.sv2_max_channels = 2;
	setup_client(1, "192.0.2.1");
	setup_client(2, "192.0.2.2");
	fail_open = true;
	for (i = 0; i < 4; i++)
		require(open_channel(1, i & 1, 0) == REFUSED, "failed session refuses the channel");
	fail_open = false;
	require(open_channel(1, false, 0) == OPENED && open_channel(2, true, 0) == OPENED &&
		open_channel(1, true, 0) == REFUSED, "configured pool limit");
	sv2_strat_drop_all();
	require_nothing_used();
	ckpool.sv2_max_channels = 0;
	require(max_channels() == 4096 && max_client_channels() == 1024 &&
		max_source_channels() == 1024, "default limits");
	ckpool.sv2_max_channels = 100;
	require(max_source_channels() == SV2_MAX_CHANNELS_CLIENT,
		"by default a source can use all of one connection");
	ckpool.sv2_max_channels = 16384;
	require(max_source_channels() == 2048, "default source limit is an eighth of the pool");
	ckpool.sv2_max_channels = 0;
	ckpool.sv2_max_client_channels = 2000;
	require(max_source_channels() == 2000 && max_deferred_source() == 2000,
		"default source limit follows the connection limit");
	ckpool.sv2_max_client_channels = 0;
}

/* A connection flooding channel opens past its limit only gets errors, and
 * never more sessions than the limit. */
static void check_client_limits(void)
{
	unsigned int i;

	ckpool.sv2_max_client_channels = 5;
	setup_client(1, "192.0.2.1");
	setup_client(2, "192.0.2.1");
	for (i = 0; i < 5; i++)
		require(open_channel(1, i & 1, 0) == OPENED, "connection within its limit");
	for (i = 0; i < 200; i++) {
		require(open_channel(1, i & 1, 0) == REFUSED &&
			!strcmp(refused_code, "channel-limit-reached"),
			"open past the connection limit gets channel-limit-reached");
	}
	require(sessions == 5 && sv2_channel_slots == 5, "flood leaves the channel count bounded");
	require(open_channel(2, true, 0) == OPENED,
		"another connection from the same source isn't affected");
	close_channels(1, SV2_FIRST_CHANNEL_ID, DR_OTHER);
	require(open_channel(1, false, 0) == OPENED && open_channel(1, false, 0) == REFUSED,
		"closing a channel makes room on the connection");
	sv2_strat_drop_all();
	require_nothing_used();
	ckpool.sv2_max_client_channels = 0;

	/* Startup raises limits set below the ones they contain */
	ckpool.sv2_max_client_channels = 100;
	ckpool.sv2_max_source_channels = 10;
	ckpool.sv2_max_channels = 50;
	sv2_strat_check_limits();
	require(max_source_channels() == 100 && max_channels() == 100,
		"limits below the connection limit are raised");
	ckpool.sv2_max_client_channels = 8192;
	ckpool.sv2_max_source_channels = 0;
	ckpool.sv2_max_channels = 0;
	sv2_strat_check_limits();
	require(max_source_channels() == 8192 && max_channels() == 8192,
		"default pool limit is raised to fit one connection");
	ckpool.sv2_max_client_channels = 0;
	ckpool.sv2_max_source_channels = 0;
	ckpool.sv2_max_channels = 0;
	sv2_strat_check_limits();
	require(!ckpool.sv2_max_source_channels && !ckpool.sv2_max_channels,
		"default limits are left alone");
}

static void check_deferred_opens(void)
{
	unsigned int i, calls;

	setup_client(1, "192.0.2.1");
	identity_resolved = false;
	for (i = 0; i < 2; i++) {
		calls = session_open_calls;
		/* A message padded with junk must not all be kept */
		require(open_channel(1, i, 100000) == WAITING && session_open_calls == calls,
			"unknown account doesn't open on the event thread");
		require(((struct sv2_deferred_open *)test_queue.data[0])->len == SV2_MAX_OPEN_PAYLOAD,
			"queued open is bounded");
		run_queue();
		require(session_open_calls == calls + 1, "queued open is handled");
	}
	require(sv2_channel_slots == 2 && !sv2_deferred_opens, "queued opens succeed");

	/* Known accounts don't wait behind it */
	require(open_channel(1, false, 0) == WAITING, "unknown account waits");
	identity_resolved = true;
	require(open_channel(1, false, 0) == OPENED, "known account doesn't wait");
	identity_resolved = false;
	fail_open = true;
	i = open_errors;
	run_queue();
	require(open_errors == i + 1, "queued open can still be refused");
	fail_open = false;

	/* Disconnected while queued, even if its id is in use again */
	require(open_channel(1, false, 0) == WAITING, "open queued before disconnect");
	sv2_strat_drop_client(1);
	setup_client(1, "192.0.2.1");
	calls = session_open_calls;
	run_queue();
	require(session_open_calls == calls, "disconnected client's open is discarded");

	/* Disconnected while it's being handled */
	require(open_channel(1, true, 0) == WAITING, "open queued before disconnect");
	drop_during_open = true;
	run_queue();
	drop_during_open = false;
	require_nothing_used();

	/* One source can't fill the queue, however many connections it has */
	setup_client(2, "192.0.2.2");
	setup_client(3, "192.0.2.2");
	for (i = 0; i < SV2_MAX_DEFERRED_SOURCE; i++)
		require(open_channel(2 + (i & 1), false, 0) == WAITING, "source within queue limit");
	require(open_channel(2, false, 0) == REFUSED && open_channel(3, true, 0) == REFUSED,
		"source queue limit covers all of its connections");
	setup_client(4, "192.0.2.4");
	require(open_channel(4, false, 0) == WAITING, "another source can still queue");
	sv2_strat_drop_all();
	run_queue();
	require_nothing_used();

	/* The queue as a whole is bounded as well */
	for (i = 0; i < SV2_MAX_DEFERRED_GLOBAL; i++) {
		char address[32];

		if (!(i % SV2_MAX_DEFERRED_SOURCE)) {
			snprintf(address, sizeof(address), "198.51.100.%u",
				 i / SV2_MAX_DEFERRED_SOURCE);
			setup_client(100 + i / SV2_MAX_DEFERRED_SOURCE, address);
		}
		require(open_channel(100 + i / SV2_MAX_DEFERRED_SOURCE, false, 0) == WAITING,
			"within total queue limit");
	}
	setup_client(5, "192.0.2.5");
	require(open_channel(5, false, 0) == REFUSED, "total queue limit");
	sv2_strat_drop_all();
	run_queue();
	require_nothing_used();
	identity_resolved = true;
}

/* dropidle closes only the idle session's channel, telling the client */
/* Nominal hashrate the floor channels are opened with */
static float open_hashrate;

/* Open one channel for user with a max_target at max_diff, or the easiest
 * target when max_diff is 0. Returns the channel, holding a reference. */
static struct sv2_channel *open_floor_channel(int64_t id, bool extended, const char *user,
					      double max_diff)
{
	unsigned int before = success_count;
	uint8_t payload[512], target[32], *p = payload, *frame, *reply;
	size_t framelen, replylen;

	expected_client = id;
	expected_request = 1;
	if (max_diff > 0)
		target_from_diff(target, max_diff);
	else
		memset(target, 0xff, sizeof(target));
	sv2_write_u32(&p, 1);
	sv2_write_str0_255(&p, user);
	sv2_write_f32(&p, open_hashrate);
	sv2_write_u256(&p, target);
	if (extended)
		sv2_write_u16(&p, 0);
	require(sv2_build_frame(0, extended ? SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL :
				SV2_MSG_OPEN_STANDARD_MINING_CHANNEL, payload,
				p - payload, &frame, &framelen), "open frame");
	reply = sv2_strat_handle_frame(id, frame, framelen, &replylen);
	free(frame);
	require(!reply && success_count == before + 1, "floor channel opened");
	return channel_find_ref(id, opened.channel_id);
}

static bool open_target_is(double diff)
{
	uint8_t want[32];

	target_from_diff(want, diff);
	return !memcmp(open_target, want, 32);
}

/* The per-miner floor joins the channel's floor: the open target, the
 * session and every later difficulty change keep to it, maxdiff still caps it
 * and a downstream max_target can only make it harder */
static void check_miner_floor(bool extended)
{
	struct sv2_setup_connection setup = { .min_version = 2, .max_version = 2 };
	uint8_t payload[1200];
	struct sv2_channel *ch;
	size_t len;

	ckpool.mindiff = ckpool.startdiff = 1;
	ckpool.maxdiff = 0;

	/* The SetupConnection strings are what the floor is looked up by */
	expected_client = 1;
	sv2_strat_note_client(1, "192.0.2.1", 0, 0);
	snprintf(setup.vendor, sizeof(setup.vendor), "RentalCo");
	snprintf(setup.firmware, sizeof(setup.firmware), "proxy\x01v2");
	snprintf(setup.device_id, sizeof(setup.device_id), "rig-7");
	require(sv2_encode_setup_connection(payload, sizeof(payload), &len, &setup),
		"encode setup");
	send_request(SV2_MSG_SETUP_CONNECTION, payload, len, true);

	miner_floor = 4096;
	ch = open_floor_channel(1, extended, "addr.rig7", 0);
	require(!strcmp(floor_useragent, "RentalCo proxy?v2 rig-7") &&
		!strcmp(floor_identity, "addr.rig7"),
		"floor looked up by the setup strings and the user");
	require(ch->min_diff == 4096 && ch->diff == 4096 && open_target_is(4096),
		"channel opens at the miner's floor");
	require(session_floor == 4096 && session_diff == 4096,
		"session opened with the floor and the floored difficulty");
	/* Vardiff and UpdateChannel can't take it below the floor */
	require(sv2_strat_set_instance_diff(ch->instance_id, 10) == 4096,
		"lower difficulty raised back to the floor");
	require(sv2_strat_set_instance_diff(ch->instance_id, 9000) == 9000,
		"a higher difficulty is kept");
	channel_put(ch);

	/* maxdiff caps the floor, as in V1 */
	ckpool.maxdiff = 2048;
	ch = open_floor_channel(1, extended, "addr.rig7", 0);
	require(ch->diff == 2048 && open_target_is(2048), "maxdiff caps the floor");
	channel_put(ch);
	ckpool.maxdiff = 0;

	/* max_target is applied after the floor and can only make it harder */
	ch = open_floor_channel(1, extended, "addr.rig7", 8192);
	require(ch->diff >= 8192 && ch->diff < 8194 && target_cmp_le(open_target, ch->max_target) <= 0,
		"a harder max_target wins");
	channel_put(ch);
	ch = open_floor_channel(1, extended, "addr.rig7", 100);
	require(ch->diff == 4096 && open_target_is(4096),
		"an easier max_target doesn't undercut the floor");
	channel_put(ch);

	/* No match leaves only the pool floor */
	miner_floor = 0;
	ch = open_floor_channel(1, extended, "addr.plain", 0);
	require(ch->min_diff == 0 && ch->diff == 1 && session_floor == 0 && open_target_is(1),
		"no per-miner floor, pool mindiff only");
	channel_put(ch);

	/* On a highdiff port a per-miner floor replaces the highdiff floor,
	 * even a lower one, as a rental or worker-name match replaces it in V1 */
	{
		bool highdiff[1] = { true };

		ckpool.server_highdiff = highdiff;
		ckpool.serverurls = 1;
		ckpool.highdiff = 1000000;
		miner_floor = 0;
		ch = open_floor_channel(1, extended, "addr.plain", 0);
		require(ch->min_diff == 1000000 && ch->diff == 1000000 &&
			session_floor == 1000000 && open_target_is(1000000),
			"no per-miner floor keeps the highdiff floor");
		channel_put(ch);
		/* NiceHash's built-in floor on a 1M highdiff port */
		miner_floor = 500000;
		ch = open_floor_channel(1, extended, "addr.rig7", 0);
		require(ch->min_diff == 500000 && ch->diff == 500000 &&
			session_floor == 500000 && open_target_is(500000),
			"a lower miner floor replaces the highdiff floor");
		require(sv2_strat_set_instance_diff(ch->instance_id, 10) == 500000,
			"vardiff floors the channel at the miner's floor");
		channel_put(ch);
		miner_floor = 2000000;
		ch = open_floor_channel(1, extended, "addr.rig7", 0);
		require(ch->min_diff == 2000000 && ch->diff == 2000000 && session_floor == 2000000,
			"a higher miner floor replaces it too");
		channel_put(ch);
		ckpool.server_highdiff = NULL;
		ckpool.serverurls = 0;
		ckpool.highdiff = 0;
	}

	miner_floor = 0;
	ckpool.mindiff = ckpool.startdiff = 0;
	sv2_strat_drop_all();
	require_nothing_used();
}

/* Send an UpdateChannel for channel ch_id with nominal hashrate hr and a
 * max_target at max_diff, or the easiest one when max_diff is 0, as a proxy
 * does when its devices change */
static void update_channel(int64_t id, uint32_t ch_id, float hr, double max_diff)
{
	uint8_t payload[64], target[32], *p = payload, *frame, *reply;
	size_t framelen, replylen;

	if (max_diff > 0)
		target_from_diff(target, max_diff);
	else
		memset(target, 0xff, sizeof(target));
	sv2_write_u32(&p, ch_id);
	sv2_write_f32(&p, hr);
	sv2_write_u256(&p, target);
	require(sv2_build_frame(SV2_CHANNEL_MSG_BIT, SV2_MSG_UPDATE_CHANNEL, payload,
				p - payload, &frame, &framelen), "update frame");
	reply = sv2_strat_handle_frame(id, frame, framelen, &replylen);
	free(frame);
	require(!reply, "update accepted");
}

/* A "+d=<N>" or "+diff=<N>" segment in user_identity is SV2's password d=:
 * it is removed before anything else sees the identity, its value is read as
 * V1 reads a password token, and a valid one pins the channel's difficulty */
static void check_identity_diff(bool extended)
{
	static const char cashaddr[] =
		"bitcoincash:qpm2qsznhks23z7629mms6s4cwef74vcwvy22gdx6a";
	static const struct {
		const char *sent, *seen;
		int64_t requested;
	} cases[] = {
		{ "addr.rig1+d=5000", "addr.rig1", 5000 },
		{ "addr.rig1+diff=7000", "addr.rig1", 7000 },
		/* An SRI translator appends ".minerN" to its configured identity */
		{ "addr.w1+d=5000.miner1", "addr.w1.miner1", 5000 },
		{ "addr_w1+d=5000_x", "addr_w1_x", 5000 },
		/* No worker name, as a V1 username with no worker */
		{ "addr+d=5000", "addr", 5000 },
		{ "addr.rig1", "addr.rig1", 0 },
		{ "addr.rig1+foo", "addr.rig1+foo", 0 },
		{ "addr.rig1+dx=5", "addr.rig1+dx=5", 0 },
		{ "addr.rig1+d=", "addr.rig1", 0 },
		{ "addr.rig1+d=abc", "addr.rig1", 0 },
		{ "addr.rig1+d=0", "addr.rig1", 0 },
		{ "addr.rig1+d=-5", "addr.rig1", 0 },
		/* '+' ends a token, so "+5" is a segment of its own and kept */
		{ "addr.rig1+d=+5", "addr.rig1+5", 0 },
		{ "addr.rig1+d=99999999999999999999", "addr.rig1", 0 },
		{ "addr.rig1+D=5000", "addr.rig1", 0 },
		{ "addr.rig1+DIFF=5000", "addr.rig1", 0 },
		{ "addr.rig1+d=5k", "addr.rig1", 0 },
		{ "addr.rig1+diff=1e6", "addr.rig1", 0 },
		/* A valid diff= wins over any d=, the first diff= over later ones,
		 * and a later d= over an earlier one, as in a V1 password */
		{ "addr.a+d=1+diff=9.b", "addr.a.b", 9 },
		{ "addr.a+diff=9+d=1", "addr.a", 9 },
		{ "addr.a+diff=9+diff=10", "addr.a", 9 },
		{ "addr.a+d=1+d=2", "addr.a", 2 },
		{ "addr.a+d=1+d=x", "addr.a", 1 },
		/* A fraction is part of the token, so it is invalid, as "d=1.5"
		 * is in a V1 password, and goes with it */
		{ "addr.rig1+d=1.5", "addr.rig1", 0 },
		{ "addr.rig1+diff=2.5", "addr.rig1", 0 },
		{ "addr.rig1+D=1.5", "addr.rig1", 0 },
		{ "addr.rig1+d=.5", "addr.rig1", 0 },
		{ "addr.rig1+d=1.5x", "addr.rig1", 0 },
		{ "addr.rig1+d=1.2.3", "addr.rig1", 0 },
		{ "addr.rig1+d=1.5.x", "addr.rig1.x", 0 },
		{ "addr.rig1+d=1.5_x", "addr.rig1_x", 0 },
		{ "addr.rig1+diff=2.5+d=7", "addr.rig1", 7 },
		{ "addr.rig1+d=7+diff=2.5", "addr.rig1", 7 },
		/* So is a worker suffix that starts with a digit */
		{ "addr.w1+d=5000.1", "addr.w1", 0 },
		/* A '.' before a letter still ends a valid token */
		{ "addr.rig1+d=1000.rig2", "addr.rig1.rig2", 1000 },
	};
	struct sv2_setup_connection setup = { .min_version = 2, .max_version = 2 };
	char sent[SV2_MAX_STR_LEN + 1], seen[SV2_MAX_STR_LEN + 1];
	uint8_t payload[1200];
	struct sv2_channel *ch;
	unsigned int i;
	size_t len;

	ckpool.mindiff = ckpool.startdiff = 1;
	ckpool.maxdiff = 0;
	expected_client = 1;
	sv2_strat_note_client(1, "192.0.2.1", 0, 0);
	snprintf(setup.vendor, sizeof(setup.vendor), "vendor");
	require(sv2_encode_setup_connection(payload, sizeof(payload), &len, &setup),
		"encode setup");
	send_request(SV2_MSG_SETUP_CONNECTION, payload, len, true);
	miner_floor = 0;

	for (i = 0; i < sizeof(cases) / sizeof(cases[0]); i++) {
		resolved_identity[0] = floor_identity[0] = session_identity[0] = '\0';
		ch = open_floor_channel(1, extended, cases[i].sent, 0);
		require(!strcmp(resolved_identity, cases[i].seen) &&
			!strcmp(floor_identity, cases[i].seen) &&
			!strcmp(session_identity, cases[i].seen) &&
			!strcmp(ch->user_identity, cases[i].seen),
			"every use of the identity sees it without the token");
		require(floor_requested == cases[i].requested, "requested difficulty read");
		require(ch->pinned == (cases[i].requested > 0) &&
			session_pinned == (cases[i].requested > 0),
			"only a valid request pins the channel and the session");
		if (cases[i].requested) {
			require(ch->min_diff == cases[i].requested &&
				ch->diff == cases[i].requested &&
				session_floor == cases[i].requested &&
				open_target_is(cases[i].requested),
				"the channel opens at the requested difficulty");
		} else {
			require(ch->min_diff == 0 && ch->diff == 1 && open_target_is(1),
				"no valid request leaves plain vardiff");
		}
		channel_put(ch);
	}

	/* An identity that is only an address-less token is refused */
	{
		const char *empty[] = { "+d=5000", "+d=5000.rig" };
		unsigned int calls = session_open_calls;

		for (i = 0; i < sizeof(empty) / sizeof(empty[0]); i++) {
			struct sv2_open_channel_error err;
			uint8_t target[32], *p = payload, *frame, *reply;
			size_t flen, rlen;

			memset(target, 0xff, sizeof(target));
			sv2_write_u32(&p, 7);
			sv2_write_str0_255(&p, empty[i]);
			sv2_write_f32(&p, 0);
			sv2_write_u256(&p, target);
			if (extended)
				sv2_write_u16(&p, 0);
			require(sv2_build_frame(0, extended ? SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL :
						SV2_MSG_OPEN_STANDARD_MINING_CHANNEL, payload,
						p - payload, &frame, &flen), "token-only frame");
			reply = sv2_strat_handle_frame(1, frame, flen, &rlen);
			require(reply && reply[2] == SV2_MSG_OPEN_MINING_CHANNEL_ERROR &&
				sv2_decode_open_channel_error(reply + SV2_FRAME_HEADER_LEN,
					rlen - SV2_FRAME_HEADER_LEN, &err) &&
				!strcmp(err.error_code, "invalid-username") &&
				session_open_calls == calls,
				"an identity with no address left is refused");
			free(reply);
			free(frame);
		}
	}

	/* A request beyond the largest channel difficulty is capped there, and
	 * the session gets the same pinned floor as the channel */
	ch = open_floor_channel(1, extended, "addr.rig1+d=9223372036854775807", 0);
	require(floor_requested == INT64_MAX && ch->pinned && session_pinned &&
		ch->min_diff == SV2_MAX_CHANNEL_DIFF && ch->diff == SV2_MAX_CHANNEL_DIFF &&
		session_floor == (int64_t)SV2_MAX_CHANNEL_DIFF,
		"a huge request is capped alike on the channel and the session");
	channel_put(ch);
	ch = open_floor_channel(1, extended, "addr.rig1+d=1000000000000001", 0);
	require(floor_requested == 1000000000000001LL && ch->pinned && session_pinned &&
		ch->min_diff == SV2_MAX_CHANNEL_DIFF && ch->diff == SV2_MAX_CHANNEL_DIFF &&
		session_floor == (int64_t)SV2_MAX_CHANNEL_DIFF,
		"a request just above the cap is capped alike");
	channel_put(ch);
	ch = open_floor_channel(1, extended, "addr.rig1+d=1000000000000000", 0);
	require(ch->min_diff == SV2_MAX_CHANNEL_DIFF && session_floor == 1000000000000000LL,
		"a request at the cap is kept");
	channel_put(ch);

	/* The address part is never changed */
	snprintf(sent, sizeof(sent), "%s.rig1+d=5000", cashaddr);
	snprintf(seen, sizeof(seen), "%s.rig1", cashaddr);
	ch = open_floor_channel(1, extended, sent, 0);
	require(!strcmp(floor_identity, seen) && !strcmp(session_identity, seen) &&
		floor_requested == 5000, "cashaddr kept whole");
	channel_put(ch);

	/* A pinned difficulty ignores the hashrate the channel announces,
	 * which would otherwise open it far higher */
	open_hashrate = 1e15f;
	ch = open_floor_channel(1, extended, "addr.rig1", 0);
	require(ch->diff > 1000000, "the hashrate opens an unpinned channel high");
	channel_put(ch);
	ch = open_floor_channel(1, extended, "addr.rig1+d=5000", 0);
	require(ch->diff == 5000 && session_diff == 5000 && open_target_is(5000),
		"a pinned channel opens at its difficulty whatever its hashrate");

	/* UpdateChannel never re-derives a pinned difficulty */
	set_diff_allowed = true;
	set_diff_calls = 0;
	update_channel(1, ch->channel_id, 1e17f, 0);
	require(ch->diff == 5000 && !set_diff_calls, "UpdateChannel leaves a pinned difficulty");
	/* A stricter maximum_target raises it, and an easier one later brings
	 * it back to the pin, never below */
	update_channel(1, ch->channel_id, 0, 8192);
	require(ch->diff >= 8192 && ch->diff < 8194 && set_diff_calls == 1,
		"a stricter maximum_target raises a pinned channel");
	update_channel(1, ch->channel_id, 0, 0);
	require(ch->diff == 5000 && set_diff_calls == 2,
		"an easier maximum_target brings it back to the pin");
	update_channel(1, ch->channel_id, 0, 100);
	require(ch->diff == 5000 && set_diff_calls == 2,
		"and one easier than the pin leaves it there");
	channel_put(ch);
	set_diff_calls = 0;
	ch = open_floor_channel(1, extended, "addr.rig1+d=abc", 0);
	update_channel(1, ch->channel_id, 1e17f, 0);
	require(ch->diff > 1000000 && set_diff_calls == 1,
		"an ignored token leaves UpdateChannel working");
	channel_put(ch);
	set_diff_allowed = false;
	open_hashrate = 0;

	/* Nothing re-targets a pinned channel, up or down, and no SetTarget
	 * goes out for it; without a valid token the channel still moves */
	ch = open_floor_channel(1, extended, "addr.rig1+d=5000", 0);
	{
		unsigned int targets = set_targets;

		require(sv2_strat_set_instance_diff(ch->instance_id, 10) == 5000 &&
			sv2_strat_set_instance_diff(ch->instance_id, 90000) == 5000 &&
			ch->diff == 5000 && set_targets == targets,
			"vardiff never moves a pinned channel");
	}
	channel_put(ch);
	ch = open_floor_channel(1, extended, "addr.rig1+d=0", 0);
	require(sv2_strat_set_instance_diff(ch->instance_id, 90000) == 90000 && ch->diff == 90000,
		"vardiff still moves a channel with an ignored token");
	channel_put(ch);

	/* maxdiff caps the channel, and a harder max_target still wins */
	ckpool.maxdiff = 2048;
	ch = open_floor_channel(1, extended, "addr.rig1+d=5000", 0);
	require(ch->diff == 2048 && open_target_is(2048), "maxdiff caps a pinned channel");
	channel_put(ch);
	ckpool.maxdiff = 0;
	ch = open_floor_channel(1, extended, "addr.rig1+d=5000", 8192);
	require(ch->diff >= 8192 && ch->diff < 8194, "a harder max_target wins over the pin");
	channel_put(ch);

	/* On a highdiff port a d= replaces the highdiff floor, even lower */
	{
		bool highdiff[1] = { true };

		ckpool.server_highdiff = highdiff;
		ckpool.serverurls = 1;
		ckpool.highdiff = 1000000;
		ch = open_floor_channel(1, extended, "addr.rig1+d=5000", 0);
		require(ch->min_diff == 5000 && ch->diff == 5000 && session_floor == 5000 &&
			ch->pinned, "d= replaces the highdiff floor");
		channel_put(ch);
		ckpool.server_highdiff = NULL;
		ckpool.serverurls = 0;
		ckpool.highdiff = 0;
	}

	ckpool.mindiff = ckpool.startdiff = 0;
	sv2_strat_drop_all();
	require_nothing_used();
}

/* The reason a connection is dropped for reaches the close of every session
 * it carried, since the stratifier knows those only by their own ids */
static void check_close_reasons(void)
{
	struct sv2_channel *ch;
	int64_t instance;

	memset(close_reasons, 0, sizeof(close_reasons));
	setup_client(1, "192.0.2.1");
	require(open_channel(1, false, 0) == OPENED && open_channel(1, true, 0) == OPENED &&
		sessions == 2, "open two channels");
	require(sv2_strat_drop_client_reason(1, DR_SV2_PROTO), "dropped the connection");
	require(close_reasons[DR_SV2_PROTO] == 2 && !sessions,
		"both sessions closed for the connection's reason");
	require(!close_reasons[DR_OTHER], "none closed without one");

	/* Without a reason, as for a channel the client closes itself */
	setup_client(1, "192.0.2.1");
	require(open_channel(1, false, 0) == OPENED, "open a channel");
	require(sv2_strat_drop_client(1) && close_reasons[DR_OTHER] == 1,
		"no reason given closes with DR_OTHER");

	/* An idle channel closes as an idle drop */
	setup_client(1, "192.0.2.1");
	require(open_channel(1, false, 0) == OPENED, "open a channel");
	ch = channel_find_ref(1, SV2_FIRST_CHANNEL_ID);
	instance = ch->instance_id;
	channel_put(ch);
	expected_client = 1;
	sv2_strat_close_idle(instance);
	require(close_reasons[DR_IDLE_DROP] == 1, "idle close carries idle_drop");
	sv2_strat_drop_client(1);

	/* A passthrough's clients go for the passthrough's reason */
	setup_client((5ll << 32) | 1, "192.0.2.1");
	require(open_channel((5ll << 32) | 1, false, 0) == OPENED, "open a subclient channel");
	sv2_strat_drop_passthrough(5, DR_PEER_RESET);
	require(close_reasons[DR_PEER_RESET] == 1, "passthrough reason passed on");

	/* A dropall closes every session as a dropall */
	setup_client(1, "192.0.2.1");
	require(open_channel(1, false, 0) == OPENED, "open a channel");
	sv2_strat_drop_all();
	require(close_reasons[DR_DROPALL] == 1 && !sessions, "dropall closes as dropall");
	require_nothing_used();
}

static void check_close_idle(void)
{
	struct sv2_channel *idle, *busy;
	int64_t instance;

	setup_client(1, "192.0.2.1");
	set_targets = 0;
	require(open_channel(1, false, 0) == OPENED && open_channel(1, true, 0) == OPENED,
		"open two channels");
	/* Open.Success carries the target, so no SetTarget follows it */
	require(!set_targets, "no SetTarget on open");
	idle = channel_find_ref(1, SV2_FIRST_CHANNEL_ID);
	busy = channel_find_ref(1, SV2_FIRST_CHANNEL_ID + 1);
	instance = idle->instance_id;
	require(sv2_strat_set_instance_diff(instance, 54321) == 54321 && set_targets == 1,
		"a new difficulty still sends SetTarget");
	channel_put(idle);
	close_count = no_channels = 0;
	expected_client = 1;
	sv2_strat_close_idle(instance);
	require(close_count == 1 && closed.channel_id == SV2_FIRST_CHANNEL_ID &&
		!strcmp(closed.reason_code, "idle"), "CloseChannel sent for the idle channel");
	require(!channel_find_ref(1, SV2_FIRST_CHANNEL_ID) && HASH_COUNT(sv2_channels) == 1 &&
		busy->instance_id, "only the idle channel closed");
	require(!no_channels && sv2_strat_has_channel(1), "a channel is still open");
	check_indexes();
	sv2_strat_close_idle(instance);
	require(close_count == 1, "closing it again does nothing");
	/* Closing the last leaves the connection to be reaped if it opens no
	 * more */
	sv2_strat_close_idle(busy->instance_id);
	require(close_count == 2 && no_channels == 1 && !sv2_strat_has_channel(1),
		"last channel closed");
	channel_put(busy);
	sv2_strat_close_idle(instance);
	require(no_channels == 1, "nothing more to close");
	require(!sv2_strat_has_channel(2), "unknown connection has no channels");
	sv2_strat_drop_all();
	require_nothing_used();
}

static void check_channel_indexes(void)
{
	struct sv2_channel *ch[3][4], *held;
	int64_t instance;
	unsigned int i, j;

	for (i = 0; i < 3; i++) {
		setup_client(i + 1, "192.0.2.1");
		for (j = 0; j < 4; j++) {
			require(open_channel(i + 1, j & 1, 0) == OPENED, "open channel");
			ch[i][j] = channel_find_ref(i + 1, SV2_FIRST_CHANNEL_ID + j);
			require(ch[i][j] != NULL, "find channel");
			channel_put(ch[i][j]); /* The table still has a ref */
		}
	}
	check_indexes();

	/* Only the instance's own channel gets its difficulty */
	expected_client = 2;
	require(sv2_strat_set_instance_diff(ch[1][2]->instance_id, 12345) == 12345,
		"difficulty applied");
	for (i = 0; i < 3; i++) {
		for (j = 0; j < 4; j++)
			require((ch[i][j]->diff == 12345) == (i == 1 && j == 2),
				"only the instance's channel changes");
	}

	/* A cleared instance can't be found, or be confused with another */
	instance = ch[1][2]->instance_id;
	sv2_strat_clear_instance(instance);
	sv2_strat_clear_instance(instance);
	check_indexes();
	require(!ch[1][2]->instance_id && sv2_strat_set_instance_diff(instance, 777) == 777 &&
		ch[1][2]->diff == 12345, "cleared instance isn't found");
	sessions--; /* The stratifier dropped this one, so it won't be closed */

	/* New work goes to every channel except the one without an instance */
	npushed = tip_changes = bases_taken = 0;
	recording = true;
	sv2_strat_on_work_update(true);
	recording = false;
	require(tip_changes == 1 && npushed == 11, "work sent to channels with instances");
	require(bases_taken == 1 && !bases_held, "one base for the whole broadcast");
	for (i = 0; i < npushed; i++) {
		require(pushed[i] > 0 && pushed[i] != instance, "work looked up by live instance");
		for (j = 0; j < i; j++)
			require(pushed[j] != pushed[i], "each instance looked up once");
	}
	check_indexes();

	/* Without an instance, shares and updates are refused before anything
	 * is reserved, rather than reaching the stratifier with instance 0 */
	require(ch[1][1]->instance_id && !ch[1][1]->standard && ch[1][2]->standard,
		"one extended and one standard channel");
	sv2_strat_clear_instance(ch[1][1]->instance_id);
	sessions--;
	for (i = 1; i <= 2; i++) {
		struct sv2_submit_shares_extended sub = {0};
		struct sv2_submit_shares_error serr;
		uint8_t payload[128], target[32], *frame, *reply, *p;
		size_t len, flen, rlen;

		sub.base.channel_id = ch[1][i]->channel_id;
		sub.base.sequence_number = 7;
		sub.base.job_id = 1;
		sub.base.version = 0x20000000;
		sub.extranonce_len = ch[1][i]->extranonce_size;
		require(sv2_encode_submit_shares_extended(payload, sizeof(payload), &len, &sub),
			"encode share");
		/* A standard share is the first 24 bytes of an extended one */
		require(sv2_build_frame(SV2_CHANNEL_MSG_BIT, ch[1][i]->standard ?
			SV2_MSG_SUBMIT_SHARES_STANDARD : SV2_MSG_SUBMIT_SHARES_EXTENDED,
			payload, ch[1][i]->standard ? 24 : len, &frame, &flen), "share frame");
		reply = sv2_strat_handle_frame(2, frame, flen, &rlen);
		require(reply && reply[2] == SV2_MSG_SUBMIT_SHARES_ERROR &&
			sv2_decode_submit_shares_error(reply + 6, rlen - 6, &serr) &&
			!strcmp(serr.error_code, "invalid-channel-id") &&
			!queued_share && !sv2_queued_shares && !sv2_queued_share_bytes,
			"share for a cleared instance refused");
		free(reply);
		free(frame);

		memset(target, 0xff, sizeof(target));
		p = payload;
		sv2_write_u32(&p, ch[1][i]->channel_id);
		sv2_write_f32(&p, 1e12);
		sv2_write_u256(&p, target);
		require(sv2_build_frame(SV2_CHANNEL_MSG_BIT, SV2_MSG_UPDATE_CHANNEL,
			payload, p - payload, &frame, &flen), "update frame");
		reply = sv2_strat_handle_frame(2, frame, flen, &rlen);
		require(reply && reply[2] == SV2_MSG_UPDATE_CHANNEL_ERROR &&
			memmem(reply, rlen, "invalid-channel-id", 18),
			"update for a cleared instance refused");
		free(reply);
		free(frame);
	}

	/* Batches are listed until sent, and only sent once old enough */
	expected_client = 1;
	note_share_success(ch[0][0], 1, 1);
	note_share_success(ch[0][0], 2, 1);
	note_share_success(ch[0][1], 1, 1);
	check_indexes();
	require(sv2_batch_count == 2, "one entry per batch");
	ch[0][1]->batch_start.tv_sec -= 2;
	sv2_strat_flush_aged_shares();
	check_indexes();
	require(sv2_batch_count == 1 && ch[0][0]->batch_count == 2 && !ch[0][1]->batch_count,
		"only the old batch is sent");

	/* Closing a channel, one client's group, then a client, leaves the rest */
	close_channels(1, SV2_FIRST_CHANNEL_ID, DR_OTHER);
	check_indexes();
	require(HASH_COUNT(sv2_channels) == 11 && !sv2_batches, "closed one channel");
	expected_client = 3;
	close_channels(3, SV2_EXTENDED_GROUP_ID, DR_OTHER);
	check_indexes();
	require(HASH_COUNT(sv2_channels) == 9, "closed a group");
	close_channels(99, SV2_FIRST_CHANNEL_ID, DR_OTHER);
	require(!sv2_strat_drop_client(99) && HASH_COUNT(sv2_channels) == 9,
		"unknown client has no effect");
	expected_client = 2;
	require(sv2_strat_drop_client(2), "dropped a client");
	check_indexes();
	require(HASH_COUNT(sv2_channels) == 5, "only that client's channels were dropped");

	/* A share can finish after its channel is dropped. Its batch must never
	 * be listed, or flushing could free the channel while it's in use. */
	expected_client = 1;
	held = channel_find_ref(1, SV2_FIRST_CHANNEL_ID + 1);
	note_share_success(held, 3, 1);
	require(sv2_batches == held, "batch on an open channel");
	sv2_strat_drop_client(1);
	check_indexes();
	require(!sv2_batches && held->batch_count == 1 && held->refs == 1,
		"dropped channel's batch isn't listed");
	flush_success_batch(held);
	note_share_success(held, 4, 1);
	require(!sv2_batches && held->batch_count == 1, "nor is one started after that");
	held->batch_start.tv_sec -= 2;
	sv2_strat_flush_aged_shares();
	require(held->refs == 1 && held->batch_count == 1, "so it isn't flushed");
	ack_count = 0;
	channel_put(held);
	require(ack_count == 1, "it is sent when the channel is freed");

	expected_client = 3;
	sv2_strat_drop_all();
	require_nothing_used();
}

static void check_open_disconnect(bool extended)
{
	uint8_t payload[512], target[32], *p = payload;
	unsigned int before;

	check_connection(1, false);
	memset(target, 0xff, sizeof(target));
	sv2_write_u32(&p, 99);
	sv2_write_str0_255(&p, "worker");
	sv2_write_f32(&p, 0);
	sv2_write_u256(&p, target);
	if (extended)
		sv2_write_u16(&p, 0);
	before = success_count;
	drop_during_open = true;
	send_request(extended ? SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL :
		     SV2_MSG_OPEN_STANDARD_MINING_CHANNEL, payload, p - payload, false);
	drop_during_open = false;
	require(!sessions && !sv2_channels && !sv2_clients && success_count == before,
		"disconnect during authentication leaves no orphan session or channel");
}

static void check_protocol_validation(void)
{
	const uint32_t bad[] = {0x80000000, 0xbf800000, 0x7f800000, 0xff800000,
		0x7fc00000, 0x7f800001};
	struct sv2_client c = {0};
	struct sv2_setup_connection sc = {0};
	struct sv2_setup_connection_error err;
	uint8_t payload[512], *p, *reply, target[32];
	size_t len, rlen;
	unsigned int i;
	int traps;

	ckpool.version_mask = 0;
	sc.min_version = sc.max_version = 2;
	sc.flags = UINT32_MAX;
	require(sv2_encode_setup_connection(payload, sizeof(payload), &len, &sc), "encode flags");
	reply = handle_setup(&c, payload, len, &rlen);
	require(reply && !c.setup_ok && sv2_decode_setup_connection_error(reply + 6, rlen - 6, &err),
		"unsupported setup flags rejected");
	require(err.flags == (UINT32_MAX & ~SV2_FLAG_REQUIRES_STANDARD_JOBS), "all bad flags returned");
	free(reply);
	c.setup_ok = true;
	memset(target, 0xff, sizeof(target));
	traps = feenableexcept(FE_INVALID | FE_DIVBYZERO | FE_OVERFLOW);
	for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
		p = payload;
		sv2_write_u32(&p, 1);
		sv2_write_str0_255(&p, "worker");
		sv2_write_u32(&p, bad[i]); /* Preserve signalling NaN bits without arithmetic. */
		sv2_write_u256(&p, target);
		reply = handle_open_standard(&c, payload, p - payload, &rlen);
		require(reply && reply[2] == SV2_MSG_OPEN_MINING_CHANNEL_ERROR, "bad standard hashrate");
		free(reply);
		sv2_write_u16(&p, 0);
		reply = handle_open_extended(&c, payload, p - payload, &rlen);
		require(reply && reply[2] == SV2_MSG_OPEN_MINING_CHANNEL_ERROR, "bad extended hashrate");
		free(reply);
		{
			struct sv2_client *live = client_get(1, true);
			uint8_t *frame;
			size_t flen;

			live->setup_ok = true;
			p = payload;
			sv2_write_u32(&p, 1);
			sv2_write_u32(&p, bad[i]);
			sv2_write_u256(&p, target);
			require(sv2_build_frame(SV2_CHANNEL_MSG_BIT, SV2_MSG_UPDATE_CHANNEL,
				payload, p - payload, &frame, &flen), "encode invalid update");
			reply = sv2_strat_handle_frame(1, frame, flen, &rlen);
			require(reply && reply[2] == SV2_MSG_UPDATE_CHANNEL_ERROR, "bad update hashrate");
			free(reply);
			free(frame);
			client_put(live);
			sv2_strat_drop_client(1);
		}
	}
	fedisableexcept(FE_INVALID | FE_DIVBYZERO | FE_OVERFLOW);
	if (traps)
		feenableexcept(traps);
	require(!sessions && !sv2_channels, "invalid opens create no sessions");
}

/* Exercise decoded wire identities before the session/user allocator. The
 * session stub deliberately accepts anything: invalid input must not reach it. */
static void check_worker_identities(void)
{
	/* Control characters would let an identity forge log lines */
	const char *bad[] = {"", ".", "_", ".worker", "_worker", "user/worker",
		"user\nforged", "\n", "user\r", "user\tworker", "user\x7f",
		"bitcoincash:qpm2qsznhks23z7629mms6s4cwef74vcwvy22gdx6a.rig1\n",
		/* Removing a difficulty token never makes a bad name acceptable */
		"user+d=5\n", "user.rig+d=5000\x7f", ".rig+d=5000"};
	const char *good[] = {"user", "user.worker", "user_worker", "user.", "user_",
		"bitcoincash:qpm2qsznhks23z7629mms6s4cwef74vcwvy22gdx6a.rig1",
		"BITCOINCASH:QPM2QSZNHKS23Z7629MMS6S4CWEF74VCWVY22GDX6A",
		"bchreg:qpm2qsznhks23z7629mms6s4cwef74vcwvgpseywxy",
		"qpm2qsznhks23z7629mms6s4cwef74vcwvy22gdx6a_rig1"};
	struct sv2_setup_connection setup = {0};
	uint8_t payload[512], target[32], *p;
	size_t len;
	unsigned int i, extended, calls = session_open_calls;

	require(workername_error(NULL) != NULL, "NULL identity rejected");
	require(!strcmp(workername_error("user\nforged"), "Control character in username") &&
		!strcmp(workername_error("user\x7f"), "Control character in username"),
		"SV1 and SV2 share the control character rule");
	require(!workername_error("user\x80w"), "bytes above 0x7f stay allowed");
	expected_client = 3;
	setup.min_version = setup.max_version = 2;
	require(sv2_encode_setup_connection(payload, sizeof(payload), &len, &setup), "identity setup");
	send_request(SV2_MSG_SETUP_CONNECTION, payload, len, true);
	memset(target, 0xff, sizeof(target));
	for (extended = 0; extended < 2; extended++) {
		for (i = 0; i < sizeof(bad) / sizeof(bad[0]); i++) {
			struct sv2_open_channel_error err;
			struct sv2_client *c;
			uint8_t *frame, *reply;
			size_t flen, rlen;

			require(workername_error(bad[i]) != NULL, "invalid worker name rejected");
			p = payload;
			sv2_write_u32(&p, i + 1);
			sv2_write_str0_255(&p, bad[i]);
			sv2_write_f32(&p, 0);
			sv2_write_u256(&p, target);
			if (extended)
				sv2_write_u16(&p, 0);
			require(sv2_build_frame(0, extended ? SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL :
				SV2_MSG_OPEN_STANDARD_MINING_CHANNEL, payload, p - payload, &frame, &flen),
				"invalid identity frame");
			reply = sv2_strat_handle_frame(expected_client, frame, flen, &rlen);
			require(reply && reply[2] == SV2_MSG_OPEN_MINING_CHANNEL_ERROR &&
				sv2_decode_open_channel_error(reply + SV2_FRAME_HEADER_LEN,
					rlen - SV2_FRAME_HEADER_LEN, &err), "identity error reply");
			require(err.request_id == i + 1 && !strcmp(err.error_code, "invalid-username"),
				"invalid identity returns request ID and error code");
			require(session_open_calls == calls && !sessions && !sv2_channels,
				"invalid identity never reaches session or user allocation");
			c = client_get(expected_client, false);
			require(c && c->next_channel_id == SV2_FIRST_CHANNEL_ID,
				"invalid identity consumes no channel IDs");
			client_put(c);
			free(reply);
			free(frame);
		}
	}
	/* The same connection can still open valid names after repeated errors. */
	for (extended = 0; extended < 2; extended++) {
		for (i = 0; i < sizeof(good) / sizeof(good[0]); i++) {
			require(!workername_error(good[i]), "valid worker syntax preserved");
			p = payload;
			expected_request = i + 100;
			sv2_write_u32(&p, expected_request);
			sv2_write_str0_255(&p, good[i]);
			sv2_write_f32(&p, 0);
			sv2_write_u256(&p, target);
			if (extended)
				sv2_write_u16(&p, 0);
			send_request(extended ? SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL :
				SV2_MSG_OPEN_STANDARD_MINING_CHANNEL, payload, p - payload, false);
		}
	}
	require(sessions == 2 * sizeof(good) / sizeof(good[0]), "valid names create sessions");
	sv2_strat_drop_client(expected_client);
	require(!sessions && !sv2_channels, "identity test cleans up sessions");
}

static void check_batch_timer(void)
{
	struct sv2_channel *ch;

	check_connection(1, true);
	ch = channel_find_ref(1, SV2_FIRST_CHANNEL_ID);
	acknowledged_diff = 0;
	note_share_success(ch, UINT32_MAX, 100);
	flush_success_batch(ch);
	require(ack_last_seq == UINT32_MAX && ack_count == 1, "first sequence batch");
	note_share_success(ch, 0, 200);
	ch->batch_start.tv_sec -= 2;
	sv2_strat_flush_aged_shares();
	require(ack_last_seq == 0 && ack_count == 1 && acknowledged_diff == 300,
		"aged batch flushes independently and sequence wraps");
	require(!ch->batch_count && !ch->batch_shares_sum, "batch counters reset");
	note_share_success(ch, 9, 300);
	flush_success_batch(ch);
	note_share_success(ch, 8, 400);
	flush_success_batch(ch);
	require(ack_last_seq == 8 && ack_count == 1 && acknowledged_diff == 1000,
		"out of order worker completion reports its own batch");
	channel_put(ch);
	sv2_strat_drop_all();
}

/* Spec 5.1: BIP323 bits 5-28 roll freely, nothing else may change. */
static void check_version_rolling(void)
{
	const uint32_t base = 0x20000000;

	require(sv2_submit_version_ok(base | 0x1fffffe0, base, true), "all BIP323 bits roll");
	require(sv2_submit_version_ok(base | 0x00001fe0, base, true), "bits 5-12 roll");
	require(!sv2_submit_version_ok(base | 0x00000010, base, true), "bit 4 is fixed");
	require(!sv2_submit_version_ok(base ^ 0x20000000, base, true), "bit 29 is fixed");
	require(!sv2_submit_version_ok(base | 0x00002000, base, false), "no rolling is exact");
	require(sv2_submit_version_ok(base, base, false), "unrolled version accepted");
}

static unsigned int count_channels(int64_t client_id, bool standard)
{
	struct sv2_channel *ch, *tmp;
	unsigned int n = 0;

	mutex_lock(&sv2_lock);
	HASH_ITER(hh, sv2_channels, ch, tmp) {
		if (ch->client_id == client_id && ch->standard == standard)
			n++;
	}
	mutex_unlock(&sv2_lock);
	return n;
}

static void send_close(uint32_t channel_id)
{
	uint8_t payload[64], *p = payload;

	sv2_write_u32(&p, channel_id);
	sv2_write_str0_255(&p, "test");
	send_request(SV2_MSG_CLOSE_CHANNEL, payload, p - payload, false);
}

/* Spec 5.3.9: closing a group channel closes every channel in the group. */
static void check_close_group(void)
{
	ckpool.nonce1length = 4;
	ckpool.nonce2length = 8;
	check_connection(1, false);
	require(count_channels(1, true) == 4 && count_channels(1, false) == 4 &&
		sessions == 8, "four channels of each kind open");
	no_channels = 0;
	send_close(SV2_FIRST_CHANNEL_ID);
	require(count_channels(1, true) + count_channels(1, false) == 7 && sessions == 7,
		"single channel close");
	send_close(SV2_STANDARD_GROUP_ID);
	require(!count_channels(1, true) && count_channels(1, false) >= 3,
		"standard group closed, extended untouched");
	require(!no_channels, "channels still open");
	send_close(SV2_EXTENDED_GROUP_ID);
	require(!count_channels(1, false) && !sessions, "extended group closed");
	require(no_channels == 1, "no channels left");
	/* A close that closes nothing mustn't renew a connection's time to
	 * open a channel */
	send_close(SV2_EXTENDED_GROUP_ID);
	send_close(SV2_FIRST_CHANNEL_ID);
	require(no_channels == 1, "empty closes change nothing");
	sv2_strat_drop_all();
}

/* A passthrough's SV2 clients count against maxsubclients, however they
 * would be created, and stop counting once dropped */
static void check_passthrough_cap(void)
{
	const int64_t a = 7ll << 32, b = 8ll << 32;
	struct sv2_parent *p;

	ckpool.maxsubclients = 2;
	require(sv2_strat_note_client(a | 1, "192.0.2.1", 0, 0) &&
		sv2_strat_note_client(a | 2, "192.0.2.1", 0, 0), "two subclients");
	require(sv2_strat_note_client(a | 2, "192.0.2.1", 0, 0), "one already there is no more");
	require(!sv2_strat_note_client(a | 3, "192.0.2.1", 0, 0), "a third refused");
	require(!client_get(a | 3, true) && HASH_COUNT(sv2_clients) == 2,
		"nor created by a frame");
	require(sv2_strat_note_client(b | 1, "192.0.2.1", 0, 0) &&
		sv2_strat_note_client(3, "192.0.2.1", 0, 0), "other passthroughs and direct clients unaffected");
	sv2_strat_drop_client(a | 1);
	require(sv2_strat_note_client(a | 3, "192.0.2.1", 0, 0), "room again after a drop");
	HASH_FIND_I64(sv2_parents, &(int64_t){7}, p);
	require(p && p->clients == 2, "counted");
	sv2_strat_drop_all();
	require(!sv2_parents, "nothing counted once all are dropped");
	ckpool.maxsubclients = 0;
}

/* Spec 5.3.1: a pool with no version mask must say so, as standard jobs
 * otherwise always permit rolling. */
static void check_fixed_version(void)
{
	const uint32_t masks[] = {0, 0x1fffe000};
	struct sv2_setup_connection_success ok;
	struct sv2_setup_connection sc = {0};
	uint32_t saved = ckpool.version_mask;
	uint8_t payload[512], *reply;
	size_t len, rlen;
	unsigned int i;

	sc.min_version = sc.max_version = 2;
	require(sv2_encode_setup_connection(payload, sizeof(payload), &len, &sc), "encode setup");
	for (i = 0; i < sizeof(masks) / sizeof(masks[0]); i++) {
		struct sv2_client c = {0};

		ckpool.version_mask = masks[i];
		reply = handle_setup(&c, payload, len, &rlen);
		require(reply && c.setup_ok && reply[2] == SV2_MSG_SETUP_CONNECTION_SUCCESS &&
			sv2_decode_setup_connection_success(reply + 6, rlen - 6, &ok),
			"setup accepted");
		require(!!(ok.flags & SV2_FLAG_REQUIRES_FIXED_VERSION) == !masks[i],
			"fixed version advertised only without a mask");
		free(reply);
	}
	ckpool.version_mask = saved;
}

/* SetupConnection only counts once, so its flags can't change under channels */
static void check_repeat_setup(void)
{
	struct sv2_setup_connection sc = { .min_version = 2, .max_version = 2 };
	struct sv2_client c = {0};
	uint8_t payload[512], *reply;
	size_t len, rlen;

	require(sv2_encode_setup_connection(payload, sizeof(payload), &len, &sc), "encode setup");
	reply = handle_setup(&c, payload, len, &rlen);
	require(reply && c.setup_ok && !c.flags && reply[2] == SV2_MSG_SETUP_CONNECTION_SUCCESS,
		"first setup accepted");
	free(reply);
	sc.flags = SV2_FLAG_REQUIRES_STANDARD_JOBS;
	require(sv2_encode_setup_connection(payload, sizeof(payload), &len, &sc), "encode setup");
	rlen = 0;
	reply = handle_setup(&c, payload, len, &rlen);
	require(!reply && !rlen && c.setup_ok && !c.flags, "repeated setup ignored");
}

int main(void)
{
	const int lengths[][2] = {{4, 8}, {2, 2}, {8, 8}, {8, 2}};
	unsigned int i;

	for (i = 0; i < sizeof(lengths) / sizeof(lengths[0]); i++) {
		ckpool.nonce1length = lengths[i][0];
		ckpool.nonce2length = lengths[i][1];
		check_connection(1, false);
		check_connection(2, true);
		sv2_strat_drop_all();
		require(!sessions, "all sessions closed");
	}
	check_job_targets(false);
	check_job_targets(true);
	check_worker_tlv();
	check_custom_validation();
	check_admission_limits();
	check_source_limits();
	check_client_limits();
	check_deferred_opens();
	check_channel_indexes();
	check_close_idle();
	check_close_reasons();
	check_miner_floor(false);
	check_miner_floor(true);
	check_identity_diff(false);
	check_identity_diff(true);
	check_open_disconnect(false);
	check_open_disconnect(true);
	check_protocol_validation();
	check_batch_timer();
	check_worker_identities();
	check_version_rolling();
	check_fixed_version();
	check_repeat_setup();
	check_close_group();
	check_passthrough_cap();
	puts("sv2_groups: all OK");
	return 0;
}

/* Unrelated share/JD entry points must not be reached by channel opens. */
bool stratifier_queue_share_work(bool __maybe_unused is_sv2, void __maybe_unused *payload)
{
	require(!queued_share, "one queued test share");
	queued_share = payload;
	return true;
}

bool stratifier_sv2_account_share(int64_t __maybe_unused instance_id, int64_t __maybe_unused workbase_id,
				  const unsigned char __maybe_unused hash[32], double __maybe_unused sdiff,
				  double __maybe_unused job_diff,
				  char __maybe_unused *errbuf, size_t __maybe_unused errbufsz,
				  bool __maybe_unused *network_diff_met,
				  const char __maybe_unused *worker_name)
{
	require(false, "unexpected stratifier_sv2_account_share");
	return 0;
}

void stratifier_sv2_set_diff(int64_t __maybe_unused instance_id, double __maybe_unused diff)
{
	require(set_diff_allowed, "unexpected stratifier_sv2_set_diff");
	set_diff_calls++;
}

bool stratifier_sv2_submit_block_bin(const unsigned char __maybe_unused *block, size_t __maybe_unused block_len,
				     int64_t __maybe_unused instance_id, const char __maybe_unused *workername_opt)
{
	require(test_custom_solve, "unexpected stratifier_sv2_submit_block_bin");
	custom_blocks++;
	return true;
}

bool stratifier_sv2_custom_solve(int64_t __maybe_unused workbase_id, double __maybe_unused sdiff)
{
	return test_custom_solve;
}

bool stratifier_sv2_submit_share(int64_t __maybe_unused instance_id, int64_t __maybe_unused workbase_id,
				 uint32_t __maybe_unused ntime, uint32_t __maybe_unused nonce, uint32_t __maybe_unused version,
				 const char __maybe_unused *nonce2hex, double __maybe_unused job_diff,
				 char __maybe_unused *errbuf, size_t __maybe_unused errbufsz, double __maybe_unused *sdiff_out,
				 const char *worker_name)
{
	accounted_diff = job_diff;
	accounted_calls++;
	snprintf(accounted_worker, sizeof(accounted_worker), "%s",
		 worker_name ? worker_name : "(channel)");
	return true;
}

bool stratifier_sv2_tip_for_jd(uint32_t __maybe_unused *version_out, uint32_t __maybe_unused *ntime_out,
			       uint32_t __maybe_unused *nbits_out, uint8_t __maybe_unused prevhash_header[32])
{
	return false; /* No tip known, so every update is a tip change */
}

int sv2_jd_client_count(void)
{
	require(false, "unexpected sv2_jd_client_count");
	return 0;
}

void sv2_jd_on_tip_change(void)
{
	require(!sv2_lock_held(), "tip change without sv2_lock");
	tip_changes++;
}

bool sv2_jd_rebuild_solved_block(const uint8_t __maybe_unused *token, uint8_t __maybe_unused token_len,
				 const uint8_t __maybe_unused *extranonce, uint8_t __maybe_unused extranonce_len,
				 uint32_t __maybe_unused version, uint32_t __maybe_unused ntime, uint32_t __maybe_unused nonce,
				 uint32_t __maybe_unused nbits, const uint8_t __maybe_unused prev_hash[32],
				 uint8_t __maybe_unused **block_out, size_t __maybe_unused *block_len)
{
	require(test_custom_solve, "unexpected sv2_jd_rebuild_solved_block");
	*block_out = ckzalloc(1);
	*block_len = 1;
	return true;
}

bool sv2_jd_token_is_declared(const uint8_t __maybe_unused *token, uint8_t __maybe_unused token_len)
{
	return custom_test;
}

bool sv2_jd_token_outputs_fund_payout(const uint8_t __maybe_unused *token, uint8_t __maybe_unused token_len,
				      const uint8_t __maybe_unused *outputs, uint16_t __maybe_unused outputs_len)
{
	return custom_test;
}


uint32_t stratifier_sv2_node_maxtime(void)
{
	return test_node_maxtime;
}

bool stratifier_sv2_custom_tip(uint8_t __maybe_unused prev[32], uint32_t __maybe_unused *nbits,
				uint32_t __maybe_unused *mintime, int __maybe_unused *height,
				int64_t __maybe_unused *wb_id)
{
	memset(prev, 0x12, 32);
	*nbits = 0x17021ec5;
	*mintime = time(NULL) - 60;
	*height = 700000;
	*wb_id = 1000;
	return custom_test;
}

bool sv2_jd_custom_matches(const struct sv2_set_custom_mining_job __maybe_unused *req,
			  uint8_t __maybe_unused hole)
{
	return custom_test;
}

/* jd_lock is taken in these, so sv2_lock must never be held calling them */
static bool sv2_lock_held(void)
{
	ensure_lock();
	if (pthread_mutex_trylock(&sv2_lock.mutex))
		return true;
	pthread_mutex_unlock(&sv2_lock.mutex);
	return false;
}

bool sv2_jd_pin_token(const uint8_t __maybe_unused *token, uint8_t __maybe_unused len)
{
	require(!sv2_lock_held(), "token pinned without sv2_lock");
	if (custom_test)
		token_pins++;
	return custom_test;
}

void sv2_jd_unpin_token(const uint8_t __maybe_unused *token, uint8_t __maybe_unused len)
{
	require(!sv2_lock_held(), "token unpinned without sv2_lock");
	token_unpins++;
}
