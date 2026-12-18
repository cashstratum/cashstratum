/*
 * Copyright 2026 Con Kolivas
 *
 * RequestExtensions (extension 0x0001) through the frame dispatch of the
 * Mining server and, built with -DEXT_NEG_JD, of the Job Declaration server.
 * A request after SetupConnection is answered; before it, nothing is sent.
 * The Mining server supports 0x0002 (worker-specific hashrate tracking): a
 * request naming it gets a Success listing it once, and the connection notes
 * it. The Job Declaration server supports nothing. A request with nothing
 * supported gets an Error that lists every requested id as unsupported and
 * nothing as required.
 */
#include "config.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef EXT_NEG_JD
#include "../src/sv2_jd.c"
#define HANDLE_FRAME	sv2_jd_handle_frame
typedef struct sv2_jd_client ext_client_t;
#else
#include "sv2_work.h"
#include "../src/sv2_strat.c"
#define HANDLE_FRAME	sv2_strat_handle_frame
typedef struct sv2_client ext_client_t;
#endif

ckpool_t ckpool;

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

/* Replies are returned by the handler, nothing here may send on its own */
void connector_sv2_send_plain(int64_t __maybe_unused client_id, uint8_t *plain,
			      size_t __maybe_unused plainlen)
{
	free(plain);
}

void connector_sv2_no_channels(int64_t __maybe_unused client_id)
{
}

ckmsgq_t *create_ckmsgq(const char __maybe_unused *name, const void __maybe_unused *func)
{
	return ckzalloc(sizeof(ckmsgq_t));
}

ckmsgq_t *create_ckmsgqs(const char __maybe_unused *name, const void __maybe_unused *func,
			 const int __maybe_unused count)
{
	return ckzalloc(sizeof(ckmsgq_t));
}

bool _ckmsgq_add(ckmsgq_t __maybe_unused *ckmsgq, void *data, bool __maybe_unused head,
		 const char __maybe_unused *file, const char __maybe_unused *func,
		 const int __maybe_unused line)
{
	free(data);
	return true;
}


#ifndef EXT_NEG_JD
/* The Mining server's calls out to the stratifier and the JD server. None of
 * them is reached by a RequestExtensions frame. */
bool stratifier_sv2_identity_resolved(const char __maybe_unused *user_identity)
{
	return true;
}

bool stratifier_sv2_open_session(int64_t __maybe_unused connector_id,
		uint32_t __maybe_unused channel_id, const char __maybe_unused *user_identity,
		const char __maybe_unused *address, int __maybe_unused server,
		const uint8_t __maybe_unused *enonce1, int __maybe_unused enonce1_len,
		double __maybe_unused diff, int64_t __maybe_unused floor,
		bool __maybe_unused pinned, int64_t __maybe_unused *out_instance_id)
{
	return false;
}

void stratifier_sv2_close_session(int64_t __maybe_unused instance_id,
				  int __maybe_unused reason)
{
}

int64_t stratifier_sv2_miner_floor(const char __maybe_unused *useragent,
				   const char __maybe_unused *user_identity,
				   int64_t __maybe_unused requested_diff, bool *pinned)
{
	if (pinned)
		*pinned = false;
	return 0;
}

bool stratifier_sv2_alloc_enonce1(uint8_t __maybe_unused *out, int __maybe_unused len)
{
	return false;
}

bool stratifier_sv2_snapshot_work(struct sv2_work_snap __maybe_unused *out,
		int64_t __maybe_unused instance_id)
{
	return false;
}

bool stratifier_sv2_user_work(void __maybe_unused *wbref, int64_t __maybe_unused instance_id,
			      struct sv2_work_snap __maybe_unused *snap,
			      uint8_t __maybe_unused merkle_root[32])
{
	return false;
}

bool stratifier_sv2_merkle_root(int64_t __maybe_unused instance_id,
		uint8_t __maybe_unused merkle_root_le[32], int64_t __maybe_unused *wb_id_out,
		uint32_t __maybe_unused *version_out, uint32_t __maybe_unused *ntime_out,
		uint32_t __maybe_unused *nbits_out, uint8_t __maybe_unused prevhash_out[32])
{
	return false;
}

bool stratifier_queue_share_work(bool __maybe_unused is_sv2, void __maybe_unused *payload)
{
	return false;
}

void stratifier_sv2_set_diff(int64_t __maybe_unused instance_id, double __maybe_unused diff)
{
}

bool stratifier_sv2_custom_tip(uint8_t __maybe_unused prev[32], uint32_t __maybe_unused *nbits,
			       uint32_t __maybe_unused *mintime, int __maybe_unused *height,
			       int64_t __maybe_unused *wb_id)
{
	return false;
}

uint32_t stratifier_sv2_node_maxtime(void)
{
	return 0;
}

bool stratifier_sv2_custom_solve(int64_t __maybe_unused workbase_id, double __maybe_unused sdiff)
{
	return false;
}

bool sv2_jd_enabled(void)
{
	return false;
}

bool sv2_jd_token_is_declared(const uint8_t __maybe_unused *token, uint8_t __maybe_unused token_len)
{
	return false;
}

bool sv2_jd_token_outputs_fund_payout(const uint8_t __maybe_unused *token,
		uint8_t __maybe_unused token_len, const uint8_t __maybe_unused *outputs,
		uint16_t __maybe_unused outputs_len)
{
	return false;
}

bool sv2_jd_custom_matches(const struct sv2_set_custom_mining_job __maybe_unused *req,
			   uint8_t __maybe_unused hole)
{
	return false;
}

bool sv2_jd_pin_token(const uint8_t __maybe_unused *token, uint8_t __maybe_unused len)
{
	return false;
}

void sv2_jd_unpin_token(const uint8_t __maybe_unused *token, uint8_t __maybe_unused len)
{
}
#endif

#ifdef EXT_NEG_JD
/* The JD server's calls out to the stratifier and generator. None of them is
 * reached by a RequestExtensions frame. */
bool stratifier_sv2_identity_resolved(const char __maybe_unused *user_identity)
{
	return true;
}

bool stratifier_user_address(const char __maybe_unused *username, bool __maybe_unused *script,
			     bool __maybe_unused *segwit)
{
	return false;
}

bool generator_checkaddr(const char __maybe_unused *addr, bool __maybe_unused *script,
			 bool __maybe_unused *segwit)
{
	return false;
}

bool generator_alive(void)
{
	return false;
}

int stratifier_sv2_tip_height(void)
{
	return 0;
}

bool stratifier_sv2_tip_for_jd(uint32_t __maybe_unused *version_out,
			       uint32_t __maybe_unused *ntime_out,
			       uint32_t __maybe_unused *nbits_out,
			       uint8_t __maybe_unused prevhash_header[32])
{
	return false;
}
#endif

static uint8_t *request(int64_t id, uint16_t ext, uint8_t type, const uint8_t *payload,
			size_t plen, size_t *rlen)
{
	uint8_t *frame = NULL, *reply;
	size_t flen = 0;

	require(sv2_build_frame(ext, type, payload, (uint32_t)plen, &frame, &flen),
		"build request frame");
	*rlen = 0;
	reply = HANDLE_FRAME(id, frame, flen, rlen);
	free(frame);
	return reply;
}

static size_t encode_req(uint8_t *buf, size_t cap, uint16_t request_id,
			 const uint16_t *exts, uint16_t count)
{
	struct sv2_request_extensions m;
	size_t len = 0;

	memset(&m, 0, sizeof(m));
	m.request_id = request_id;
	m.count = count;
	memcpy(m.extensions, exts, (size_t)count * sizeof(uint16_t));
	require(sv2_encode_request_extensions(buf, cap, &len, &m), "encode request");
	return len;
}

/* A new connection that has finished SetupConnection */
static void setup_done(int64_t id)
{
	ext_client_t *c = client_get(id, true);

	require(c != NULL, "client created");
	c->setup_ok = true;
	client_put(c);
}

static void expect_error(uint8_t *reply, size_t rlen, uint16_t request_id,
			 const uint16_t *unsupported, uint16_t count)
{
	struct sv2_request_extensions_error err;
	struct sv2_frame fr;

	require(reply != NULL, "an Error reply");
	require(sv2_decode_header(reply, rlen, &fr), "reply header");
	require(fr.extension_type == SV2_EXT_NEGOTIATION, "reply is extension 0x0001");
	require(fr.msg_type == SV2_MSG_REQUEST_EXTENSIONS_ERROR, "reply is Error");
	require(rlen == SV2_FRAME_HEADER_LEN + fr.msg_length, "reply length matches header");
	require(sv2_decode_request_extensions_error(reply + SV2_FRAME_HEADER_LEN,
						    fr.msg_length, &err), "decode Error");
	require(err.request_id == request_id, "request id echoed");
	require(err.unsupported_count == count, "unsupported count");
	require(!memcmp(err.unsupported, unsupported, (size_t)count * sizeof(uint16_t)),
		"unsupported ids");
	require(err.required_count == 0, "nothing required");
	free(reply);
}

#ifndef EXT_NEG_JD
/* Success listing exactly 0x0002 */
static void expect_worker_names(uint8_t *reply, size_t rlen, uint16_t request_id)
{
	struct sv2_request_extensions_success ok;
	struct sv2_frame fr;

	require(reply != NULL, "a Success reply");
	require(sv2_decode_header(reply, rlen, &fr), "reply header");
	require(fr.extension_type == SV2_EXT_NEGOTIATION &&
		fr.msg_type == SV2_MSG_REQUEST_EXTENSIONS_SUCCESS, "reply is Success");
	require(sv2_decode_request_extensions_success(reply + SV2_FRAME_HEADER_LEN,
						      fr.msg_length, &ok), "decode Success");
	require(ok.request_id == request_id, "request id echoed");
	require(ok.count == 1 && ok.extensions[0] == 0x0002, "0x0002 listed once");
	free(reply);
}

static bool worker_names(int64_t id)
{
	ext_client_t *c = client_get(id, false);
	bool on;

	require(c != NULL, "client exists");
	on = c->worker_names;
	client_put(c);
	return on;
}
#endif

static void check_dispatch(int64_t id)
{
	const uint16_t only2[1] = { 0x0002 };
	const uint16_t mixed[3] = { 0x0002, 0x4c54, 0x0002 };
	uint16_t many[SV2_MAX_REQ_EXTENSIONS], over[SV2_MAX_REQ_EXTENSIONS + 1];
	uint8_t payload[4 + 2 * (SV2_MAX_REQ_EXTENSIONS + 1)], *reply;
	struct sv2_request_extensions_success ok;
	struct sv2_frame fr;
	size_t plen, rlen;
	unsigned int i;

	/* Before SetupConnection nothing is sent */
	plen = encode_req(payload, sizeof(payload), 1, only2, 1);
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	require(!reply && !rlen, "no reply before setup");

	setup_done(id);

#ifdef EXT_NEG_JD
	/* 0x0002 is not supported: Error listing unsupported=[2], required=[] */
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	expect_error(reply, rlen, 1, only2, 1);

	/* Unknown and duplicate ids are all echoed back in request order */
	plen = encode_req(payload, sizeof(payload), 0xbeef, mixed, 3);
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	expect_error(reply, rlen, 0xbeef, mixed, 3);
#else
	/* Mining supports 0x0002: Success listing it, and the connection notes it */
	require(!worker_names(id), "not granted before it is asked for");
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	expect_worker_names(reply, rlen, 1);
	require(worker_names(id), "granted once asked for");

	/* With unknown and duplicate ids, only 0x0002 is listed, once */
	plen = encode_req(payload, sizeof(payload), 0xbeef, mixed, 3);
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	expect_worker_names(reply, rlen, 0xbeef);
	require(worker_names(id), "still granted");

	/* Unknown ids alone: Error, and the latest answer withdraws 0x0002 */
	plen = encode_req(payload, sizeof(payload), 0xbeef, mixed + 1, 1);
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	expect_error(reply, rlen, 0xbeef, mixed + 1, 1);
	require(!worker_names(id), "withdrawn by a request without it");
#endif

	/* An empty request succeeds with an empty list */
	plen = encode_req(payload, sizeof(payload), 9, NULL, 0);
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	require(reply != NULL, "Success reply");
	require(sv2_decode_header(reply, rlen, &fr) && fr.extension_type == SV2_EXT_NEGOTIATION &&
		fr.msg_type == SV2_MSG_REQUEST_EXTENSIONS_SUCCESS, "reply is Success");
	require(sv2_decode_request_extensions_success(reply + SV2_FRAME_HEADER_LEN,
						      fr.msg_length, &ok) &&
		ok.request_id == 9 && ok.count == 0, "empty Success echoes the id");
	free(reply);

	/* The largest accepted list is answered in full */
	for (i = 0; i < SV2_MAX_REQ_EXTENSIONS; i++)
		many[i] = (uint16_t)(0x0100 + i);
	plen = encode_req(payload, sizeof(payload), 3, many, SV2_MAX_REQ_EXTENSIONS);
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	expect_error(reply, rlen, 3, many, SV2_MAX_REQ_EXTENSIONS);

	/* Over the cap, truncated lists and trailing bytes are not answered */
	for (i = 0; i <= SV2_MAX_REQ_EXTENSIONS; i++)
		over[i] = (uint16_t)i;
	{
		uint8_t *p = payload;

		sv2_write_u16(&p, 4);
		sv2_write_u16(&p, SV2_MAX_REQ_EXTENSIONS + 1);
		for (i = 0; i <= SV2_MAX_REQ_EXTENSIONS; i++)
			sv2_write_u16(&p, over[i]);
		reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload,
				(size_t)(p - payload), &rlen);
		require(!reply && !rlen, "no reply above the extension cap");
	}
	plen = encode_req(payload, sizeof(payload), 5, mixed, 3);
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen - 1, &rlen);
	require(!reply && !rlen, "no reply to a truncated list");
	payload[plen] = 0;
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, plen + 1, &rlen);
	require(!reply && !rlen, "no reply with trailing bytes");
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, payload, 0, &rlen);
	require(!reply && !rlen, "no reply to an empty payload");

	/* Channel bit set (0x8001), another extension or message type: discarded */
	plen = encode_req(payload, sizeof(payload), 6, only2, 1);
	reply = request(id, SV2_EXT_NEGOTIATION | SV2_CHANNEL_MSG_BIT,
			SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	require(!reply && !rlen, "channel-bit 0x8001 discarded");
	reply = request(id, 0x0002, SV2_MSG_REQUEST_EXTENSIONS, payload, plen, &rlen);
	require(!reply && !rlen, "other extension discarded");
	reply = request(id, SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS_ERROR,
			payload, plen, &rlen);
	require(!reply && !rlen, "other 0x0001 message type discarded");
}

int main(void)
{
	check_dispatch(41);
	check_dispatch(42);
#ifdef EXT_NEG_JD
	puts("sv2_ext_negotiation_jd: all OK");
#else
	puts("sv2_ext_negotiation: all OK");
#endif
	return 0;
}
