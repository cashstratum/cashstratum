/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 *
 * Minimal Stratum V2 mining client for the end to end tests. It speaks the
 * Noise NX handshake with the daemon's own initiator code, then:
 *
 *   mine      SetupConnection, OpenStandardMiningChannel, and CPU mining on
 *             the standard jobs it is sent (header only: version, prevhash,
 *             merkle root, ntime, nbits, nonce) until enough shares are
 *             accepted. This is the path native SV2 firmware uses: the
 *             client never sees the coinbase, only the merkle root.
 *   setup     SetupConnection with the given flags, and print the answer.
 *   extended  SetupConnection, then OpenExtendedMiningChannel with the given
 *             min_extranonce_size, and print the answer.
 *   garbage   as extended, then once the channel is open send bytes that are
 *             no Noise frame, and wait for the daemon to close the connection.
 *   tlv       as extended, after RequestExtensions([0x0002]) with -e, then once
 *             the channel is open send one SubmitSharesExtended for a job that
 *             doesn't exist with a user_identity TLV holding -w, and print the
 *             answer. A TLV the daemon read and refused is rejected as
 *             invalid-user-identity; one it ignored, or accepted, leaves the
 *             share to fail on its job, as invalid-job-id.
 *   bench     hash locally for a few seconds and print the rate.
 *
 * Every message it receives is printed on stdout, one line each, for the
 * calling script to match on. Exit code 0: the mode's answer arrived (for
 * mine, the shares were accepted; for garbage, the daemon hung up); 1: it did
 * not; 2: usage or connection.
 */
#include "config.h"

#include <errno.h>
#include <getopt.h>
#include <netdb.h>
#include <poll.h>
#include <stdarg.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include <sys/socket.h>
#include <sys/types.h>

#include "libckpool.h"
#include "sha2.h"
#include "sv2_codec.h"
#include "sv2_noise.h"
#include "sv2_types.h"

/* x86 SHA extensions, picked at run time: the daemon's own build only uses
 * them when its assembler toolchain is present, and a share at the minimum
 * channel difficulty of 1 takes about 2^32 hashes. */
#if defined(__x86_64__) && defined(__GNUC__) && !defined(__clang__)
#define MINER_SHANI 1
#ifndef USE_X86_SHANI
#define USE_X86_SHANI 1
#define MINER_SHANI_LOCAL 1
#endif
#pragma GCC push_options
#pragma GCC target("sse4.1,sha")
#include "../src/sha256_x86_shani.c"
#pragma GCC pop_options
#ifdef MINER_SHANI_LOCAL
#undef USE_X86_SHANI
#endif
#endif

#define REQUEST_ID	7
#define MAX_JOBS	64
#define CHECK_EVERY	(1u << 18)

struct job {
	bool used;
	uint32_t job_id;
	uint32_t version;
	bool has_ntime;
	uint32_t ntime;
	uint8_t merkle_root[32];
};

/* Work the hashing threads run on. gen changes with every new job. */
struct work {
	uint64_t gen;
	uint32_t job_id;
	uint32_t version;
	uint32_t ntime;
	uint8_t header[80];
	uint8_t target[32];
};

struct solution {
	uint64_t gen;
	uint32_t job_id;
	uint32_t version;
	uint32_t ntime;
	uint32_t nonce;
};

static int sock = -1;
static sv2_noise_session_t *noise;
static uint8_t *rxbuf;
static size_t rxlen, rxcap;

static pthread_mutex_t work_lock = PTHREAD_MUTEX_INITIALIZER;
static struct work cur;
static bool have_work, quitting;
static struct solution found;
static bool have_found;
static uint64_t hashes;

/* The library's log lines go to stderr, leaving stdout to the protocol trace */
void logmsg(int loglevel, const char *fmt, ...)
{
	va_list ap;

	(void)loglevel;
	va_start(ap, fmt);
	vfprintf(stderr, fmt, ap);
	va_end(ap);
	fputc('\n', stderr);
}

static void out(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void out(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	vprintf(fmt, ap);
	va_end(ap);
	putchar('\n');
	fflush(stdout);
}

static double now(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return ts.tv_sec + ts.tv_nsec / 1e9;
}

static void hexstr(char *dst, const uint8_t *src, size_t len)
{
	static const char digits[] = "0123456789abcdef";
	size_t i;

	for (i = 0; i < len; i++) {
		dst[i * 2] = digits[src[i] >> 4];
		dst[i * 2 + 1] = digits[src[i] & 0xf];
	}
	dst[len * 2] = '\0';
}

static void put_le32(uint8_t *p, uint32_t v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

static bool write_all(const uint8_t *buf, size_t len)
{
	while (len) {
		ssize_t n = write(sock, buf, len);

		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		buf += n;
		len -= n;
	}
	return true;
}

static bool read_exact(uint8_t *buf, size_t len, int timeout_ms)
{
	while (len) {
		struct pollfd pfd = { .fd = sock, .events = POLLIN };
		ssize_t n;

		if (poll(&pfd, 1, timeout_ms) < 1)
			return false;
		n = read(sock, buf, len);
		if (n < 0 && errno == EINTR)
			continue;
		if (n <= 0)
			return false;
		buf += n;
		len -= n;
	}
	return true;
}

static bool connect_to(const char *hostport)
{
	char host[256], *colon;
	struct addrinfo hints, *res, *ai;

	snprintf(host, sizeof(host), "%s", hostport);
	colon = strrchr(host, ':');
	if (!colon)
		return false;
	*colon = '\0';
	memset(&hints, 0, sizeof(hints));
	hints.ai_family = AF_UNSPEC;
	hints.ai_socktype = SOCK_STREAM;
	if (getaddrinfo(host, colon + 1, &hints, &res))
		return false;
	for (ai = res; ai; ai = ai->ai_next) {
		sock = socket(ai->ai_family, ai->ai_socktype, ai->ai_protocol);
		if (sock < 0)
			continue;
		if (!connect(sock, ai->ai_addr, ai->ai_addrlen))
			break;
		close(sock);
		sock = -1;
	}
	freeaddrinfo(res);
	return sock >= 0;
}

static bool handshake(const char *authority_b58)
{
	uint8_t authority[32], act1[64], act2[234];

	if (!sv2_noise_authority_b58_to_xonly(authority_b58, authority)) {
		fprintf(stderr, "bad authority key\n");
		return false;
	}
	noise = sv2_noise_client_session_new(authority);
	if (!noise || !sv2_noise_client_act1(noise, act1) || !write_all(act1, sizeof(act1)))
		return false;
	if (!read_exact(act2, sizeof(act2), 15000)) {
		fprintf(stderr, "no handshake reply\n");
		return false;
	}
	if (!sv2_noise_client_act2(noise, act2, sizeof(act2))) {
		fprintf(stderr, "server certificate rejected\n");
		return false;
	}
	out("Noise handshake complete");
	return true;
}

static bool send_msg_ext(uint16_t ext, uint8_t msg_type, bool channel_msg, const uint8_t *pay,
			 size_t paylen)
{
	uint8_t *frame = NULL, *ct = NULL;
	size_t flen = 0, ctlen = 0;
	bool ret = false;

	if (sv2_build_frame(ext | (channel_msg ? SV2_CHANNEL_MSG_BIT : 0), msg_type, pay,
			    (uint32_t)paylen, &frame, &flen) &&
	    sv2_noise_encrypt_frame(noise, frame, flen, &ct, &ctlen))
		ret = write_all(ct, ctlen);
	free(frame);
	free(ct);
	return ret;
}

static bool send_msg(uint8_t msg_type, bool channel_msg, const uint8_t *pay, size_t paylen)
{
	return send_msg_ext(0, msg_type, channel_msg, pay, paylen);
}

/* One decrypted frame, waiting up to timeout_ms. 1 got one, 0 timeout, -1 gone. */
static int read_frame(uint8_t **plain, size_t *plainlen, int timeout_ms)
{
	for (;;) {
		struct pollfd pfd = { .fd = sock, .events = POLLIN };
		size_t consumed = 0;
		uint8_t buf[8192];
		ssize_t n;
		int rc;

		if (rxlen) {
			rc = sv2_noise_decrypt_frame(noise, rxbuf, rxlen, &consumed, plain, plainlen);
			if (rc == 0) {
				memmove(rxbuf, rxbuf + consumed, rxlen - consumed);
				rxlen -= consumed;
				return 1;
			}
			if (rc == -2)
				return -1;
		}
		rc = poll(&pfd, 1, timeout_ms);
		if (rc < 0 && errno == EINTR)
			continue;
		if (rc < 1)
			return 0;
		n = read(sock, buf, sizeof(buf));
		if (n <= 0)
			return -1;
		if (rxlen + n > rxcap) {
			rxcap = (rxlen + n) * 2;
			rxbuf = realloc(rxbuf, rxcap);
			if (!rxbuf)
				return -1;
		}
		memcpy(rxbuf + rxlen, buf, n);
		rxlen += n;
	}
}

/* SetupConnection vendor; -V replaces it to probe how the pool treats one */
static const char *setup_vendor = "cashstratum-test";

static bool send_setup(uint32_t flags)
{
	struct sv2_setup_connection sc;
	uint8_t buf[1200];
	size_t len = 0;

	memset(&sc, 0, sizeof(sc));
	sc.protocol = SV2_PROTOCOL_MINING;
	sc.min_version = 2;
	sc.max_version = 2;
	sc.flags = flags;
	snprintf(sc.endpoint_host, sizeof(sc.endpoint_host), "127.0.0.1");
	snprintf(sc.vendor, sizeof(sc.vendor), "%s", setup_vendor);
	snprintf(sc.hardware_version, sizeof(sc.hardware_version), "cpu");
	snprintf(sc.firmware, sizeof(sc.firmware), "sv2_miner");
	return sv2_encode_setup_connection(buf, sizeof(buf), &len, &sc) &&
	       send_msg(SV2_MSG_SETUP_CONNECTION, false, buf, len);
}

static bool send_open_standard(const char *user, float hashrate)
{
	uint8_t buf[400], *p = buf, max_target[32];

	memset(max_target, 0xff, sizeof(max_target));
	sv2_write_u32(&p, REQUEST_ID);
	sv2_write_str0_255(&p, user);
	sv2_write_f32(&p, hashrate);
	sv2_write_u256(&p, max_target);
	return send_msg(SV2_MSG_OPEN_STANDARD_MINING_CHANNEL, false, buf, p - buf);
}

static bool send_open_extended(const char *user, float hashrate, uint16_t min_en)
{
	struct sv2_open_extended_channel o;
	uint8_t buf[400];
	size_t len = 0;

	memset(&o, 0, sizeof(o));
	o.request_id = REQUEST_ID;
	snprintf(o.user_identity, sizeof(o.user_identity), "%s", user);
	o.nominal_hash_rate = hashrate;
	memset(o.max_target, 0xff, sizeof(o.max_target));
	o.min_extranonce_size = min_en;
	return sv2_encode_open_extended_channel(buf, sizeof(buf), &len, &o) &&
	       send_msg(SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL, false, buf, len);
}

static bool send_submit(uint32_t channel_id, uint32_t seq, const struct solution *s)
{
	uint8_t buf[24], *p = buf;

	sv2_write_u32(&p, channel_id);
	sv2_write_u32(&p, seq);
	sv2_write_u32(&p, s->job_id);
	sv2_write_u32(&p, s->nonce);
	sv2_write_u32(&p, s->ntime);
	sv2_write_u32(&p, s->version);
	return send_msg(SV2_MSG_SUBMIT_SHARES_STANDARD, true, buf, p - buf);
}

/* RequestExtensions asking for worker-specific hashrate tracking (0x0002) */
static bool send_request_worker_names(void)
{
	struct sv2_request_extensions req;
	uint8_t buf[16];
	size_t len = 0;

	memset(&req, 0, sizeof(req));
	req.request_id = 3;
	req.count = 1;
	req.extensions[0] = SV2_EXT_WORKER_HASHRATE;
	return sv2_encode_request_extensions(buf, sizeof(buf), &len, &req) &&
	       send_msg_ext(SV2_EXT_NEGOTIATION, SV2_MSG_REQUEST_EXTENSIONS, false, buf, len);
}

/* A SubmitSharesExtended for a job that doesn't exist, with an extranonce of
 * the channel's size, then a user_identity TLV holding name as given, however
 * long; type and length little endian */
static bool send_tlv_submit(uint32_t channel_id, uint16_t extranonce_size, const char *name)
{
	uint8_t buf[600], *p = buf, en[32];
	size_t nlen = strlen(name);

	if (extranonce_size > sizeof(en) || nlen > 255)
		return false;
	memset(en, 0, sizeof(en));
	sv2_write_u32(&p, channel_id);
	sv2_write_u32(&p, 0);			/* sequence_number */
	sv2_write_u32(&p, 0xfffffff0);		/* job_id */
	sv2_write_u32(&p, 0);			/* nonce */
	sv2_write_u32(&p, (uint32_t)time(NULL));
	sv2_write_u32(&p, 0x20000000);
	sv2_write_b0_32(&p, en, (uint8_t)extranonce_size);
	*p++ = SV2_EXT_WORKER_HASHRATE & 0xff;
	*p++ = SV2_EXT_WORKER_HASHRATE >> 8;
	*p++ = SV2_TLV_USER_IDENTITY;
	*p++ = nlen & 0xff;
	*p++ = nlen >> 8;
	memcpy(p, name, nlen);
	p += nlen;
	return send_msg(SV2_MSG_SUBMIT_SHARES_EXTENDED, true, buf, p - buf);
}

/* Hash, read as a little endian 256 bit number, at or below target */
static bool meets_target(const uint8_t hash[32], const uint8_t target[32])
{
	int i;

	for (i = 31; i >= 0; i--) {
		if (hash[i] != target[i])
			return hash[i] < target[i];
	}
	return true;
}

struct thread_arg {
	int index;
	int count;
};

static bool use_shani;

#ifdef MINER_SHANI
static const uint32_t sha256_iv[8] = {
	0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
	0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
};

static void put_be32(uint8_t *p, uint32_t v)
{
	p[0] = (v >> 24) & 0xff;
	p[1] = (v >> 16) & 0xff;
	p[2] = (v >> 8) & 0xff;
	p[3] = v & 0xff;
}

/* Padded second block of an 80 byte header, and of a 32 byte digest */
static void pad_blocks(uint8_t tail[64], uint8_t digest[64])
{
	memset(tail, 0, 64);
	tail[16] = 0x80;
	tail[62] = 0x02;	/* 640 bits */
	tail[63] = 0x80;
	memset(digest, 0, 64);
	digest[32] = 0x80;
	digest[62] = 0x01;	/* 256 bits */
}

/* Double SHA-256 of the header whose first 64 bytes left state mid, with
 * tail holding its last 16 bytes already padded */
static void dsha_shani(const uint32_t mid[8], const uint8_t tail[64], uint8_t digest[64],
		       uint8_t hash[32])
{
	uint32_t st[8];
	int i;

	memcpy(st, mid, sizeof(st));
	sha256_x86_shani(st, tail, 1);
	for (i = 0; i < 8; i++)
		put_be32(digest + i * 4, st[i]);
	memcpy(st, sha256_iv, sizeof(st));
	sha256_x86_shani(st, digest, 1);
	for (i = 0; i < 8; i++)
		put_be32(hash + i * 4, st[i]);
}

/* Both hash paths must agree before the fast one is trusted */
static bool shani_matches(void)
{
	uint8_t hdr[80], tail[64], digest[64], want[32], first[32], got[32];
	uint32_t mid[8];
	int i;

	for (i = 0; i < 80; i++)
		hdr[i] = (uint8_t)(i * 37 + 11);
	sha256(hdr, 80, first);
	sha256(first, 32, want);
	pad_blocks(tail, digest);
	memcpy(mid, sha256_iv, sizeof(mid));
	sha256_x86_shani(mid, hdr, 1);
	memcpy(tail, hdr + 64, 16);
	dsha_shani(mid, tail, digest, got);
	return !memcmp(want, got, 32);
}
#endif

static void *hasher(void *arg)
{
	const struct thread_arg *ta = arg;
	uint64_t gen = 0, local = 0;
	struct work w;
	uint32_t nonce = 0, ntime = 0, start = 0;
	sha256_ctx mid, ctx;
	uint8_t hdr[80], h1[32], h2[32];
	bool valid = false;
#ifdef MINER_SHANI
	uint32_t mid_ni[8];
	uint8_t tail[64], digest[64];

	pad_blocks(tail, digest);
#endif

	for (;;) {
		uint32_t i;

		pthread_mutex_lock(&work_lock);
		hashes += local;
		local = 0;
		if (quitting) {
			pthread_mutex_unlock(&work_lock);
			break;
		}
		if (have_work && cur.gen != gen) {
			w = cur;
			gen = w.gen;
			valid = true;
			ntime = w.ntime;
			/* Each thread starts in its own slice of the nonce space */
			start = nonce = (uint32_t)(((uint64_t)ta->index << 32) / ta->count);
			memcpy(hdr, w.header, 80);
			put_le32(hdr + 68, ntime);
			sha256_init(&mid);
			sha256_update(&mid, hdr, 64);
#ifdef MINER_SHANI
			memcpy(mid_ni, sha256_iv, sizeof(mid_ni));
			if (use_shani)
				sha256_x86_shani(mid_ni, hdr, 1);
			memcpy(tail, hdr + 64, 16);
#endif
		}
		pthread_mutex_unlock(&work_lock);
		if (!valid) {
			usleep(50000);
			continue;
		}
		for (i = 0; i < CHECK_EVERY; i++, nonce++) {
			put_le32(hdr + 76, nonce);
#ifdef MINER_SHANI
			if (use_shani) {
				put_le32(tail + 12, nonce);
				dsha_shani(mid_ni, tail, digest, h2);
			} else
#endif
			{
				ctx = mid;
				sha256_update(&ctx, hdr + 64, 16);
				sha256_final(&ctx, h1);
				sha256(h1, 32, h2);
			}
			if (meets_target(h2, w.target)) {
				pthread_mutex_lock(&work_lock);
				if (!have_found && cur.gen == gen) {
					found.gen = gen;
					found.job_id = w.job_id;
					found.version = w.version;
					found.ntime = ntime;
					found.nonce = nonce;
					have_found = true;
				}
				pthread_mutex_unlock(&work_lock);
			}
		}
		local += CHECK_EVERY;
		/* Out of this slice: roll ntime forward and start it again */
		if ((uint32_t)(nonce - start) >= (uint32_t)(0xffffffffu / ta->count) - CHECK_EVERY) {
			nonce = start;
			put_le32(hdr + 68, ++ntime);
			sha256_init(&mid);
			sha256_update(&mid, hdr, 64);
#ifdef MINER_SHANI
			/* ntime is in the tail block, the midstate stays */
			memcpy(tail, hdr + 64, 16);
#endif
		}
	}
	return NULL;
}

static struct job jobs[MAX_JOBS];
static uint8_t prev_hash[32], target[32];
static uint32_t nbits;
static bool have_prev;

static struct job *find_job(uint32_t job_id)
{
	int i;

	for (i = 0; i < MAX_JOBS; i++)
		if (jobs[i].used && jobs[i].job_id == job_id)
			return &jobs[i];
	return NULL;
}

static struct job *new_job_slot(uint32_t job_id)
{
	static int next;
	struct job *j = &jobs[next];

	next = (next + 1) % MAX_JOBS;
	memset(j, 0, sizeof(*j));
	j->used = true;
	j->job_id = job_id;
	return j;
}

static void activate(const struct job *j)
{
	pthread_mutex_lock(&work_lock);
	cur.gen++;
	cur.job_id = j->job_id;
	cur.version = j->version;
	cur.ntime = j->ntime;
	put_le32(cur.header, j->version);
	memcpy(cur.header + 4, prev_hash, 32);
	memcpy(cur.header + 36, j->merkle_root, 32);
	put_le32(cur.header + 68, j->ntime);
	put_le32(cur.header + 72, nbits);
	put_le32(cur.header + 76, 0);
	memcpy(cur.target, target, 32);
	have_work = true;
	have_found = false;
	pthread_mutex_unlock(&work_lock);
	out("mining job %u version 0x%08x ntime %u nbits 0x%08x", j->job_id, j->version,
	    j->ntime, nbits);
}

static bool decode_new_mining_job(const uint8_t *pay, uint32_t len, struct job *j,
				  uint32_t *channel_id)
{
	const uint8_t *p = pay, *end = pay + len;

	return sv2_read_u32(&p, end, channel_id) &&
	       sv2_read_u32(&p, end, &j->job_id) &&
	       sv2_read_option_u32(&p, end, &j->has_ntime, &j->ntime) &&
	       sv2_read_u32(&p, end, &j->version) &&
	       sv2_read_u256(&p, end, j->merkle_root) && p == end;
}

static bool decode_open_standard_success(const uint8_t *pay, uint32_t len,
					 struct sv2_open_standard_channel_success *o)
{
	const uint8_t *p = pay, *end = pay + len;

	memset(o, 0, sizeof(*o));
	return sv2_read_u32(&p, end, &o->request_id) &&
	       sv2_read_u32(&p, end, &o->channel_id) &&
	       sv2_read_u256(&p, end, o->target) &&
	       sv2_read_b0_32(&p, end, o->extranonce_prefix, &o->extranonce_prefix_len) &&
	       sv2_read_u32(&p, end, &o->group_channel_id) && p == end;
}

enum mode { MODE_MINE, MODE_SETUP, MODE_EXTENDED, MODE_GARBAGE, MODE_BENCH, MODE_TLV };

struct state {
	enum mode mode;
	bool sent_garbage;
	bool sent_tlv;
	const char *tlv_name;
	uint32_t channel_id;
	bool open;
	int accepted;
	int want_shares;
	bool done;
	bool failed;
};

/* Handle one frame from the daemon, printing what it says */
static void handle(struct state *st, const uint8_t *frame, size_t flen)
{
	struct sv2_frame fr;
	char hex[2 * 32 + 1];

	if (!sv2_decode_header(frame, flen, &fr) ||
	    fr.msg_length > flen - SV2_FRAME_HEADER_LEN) {
		out("bad frame");
		st->failed = st->done = true;
		return;
	}
	fr.payload = frame + SV2_FRAME_HEADER_LEN;
	/* Extension 0x0001 reuses message types 0x00-0x02 */
	if ((fr.extension_type & SV2_EXTENSION_MASK) == SV2_EXT_NEGOTIATION) {
		struct sv2_request_extensions_success ok;
		struct sv2_request_extensions_error err;
		unsigned int i;

		if (fr.msg_type == SV2_MSG_REQUEST_EXTENSIONS_SUCCESS &&
		    sv2_decode_request_extensions_success(fr.payload, fr.msg_length, &ok)) {
			char list[128] = "";

			for (i = 0; i < ok.count && strlen(list) < sizeof(list) - 8; i++)
				snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%u",
					 i ? "," : "", ok.extensions[i]);
			out("RequestExtensions.Success request_id=%u supported=[%s]",
			    ok.request_id, list);
			return;
		}
		if (fr.msg_type == SV2_MSG_REQUEST_EXTENSIONS_ERROR &&
		    sv2_decode_request_extensions_error(fr.payload, fr.msg_length, &err)) {
			char list[128] = "";

			for (i = 0; i < err.unsupported_count && strlen(list) < sizeof(list) - 8; i++)
				snprintf(list + strlen(list), sizeof(list) - strlen(list), "%s%u",
					 i ? "," : "", err.unsupported[i]);
			out("RequestExtensions.Error request_id=%u unsupported=[%s]",
			    err.request_id, list);
			return;
		}
		out("undecodable extension 0x0001 message type 0x%02x length %u",
		    fr.msg_type, fr.msg_length);
		st->failed = st->done = true;
		return;
	}
	switch (fr.msg_type) {
	case SV2_MSG_SETUP_CONNECTION_SUCCESS: {
		struct sv2_setup_connection_success m;

		if (!sv2_decode_setup_connection_success(fr.payload, fr.msg_length, &m))
			break;
		out("SetupConnection.Success used_version=%u flags=0x%08x", m.used_version, m.flags);
		if (st->mode == MODE_SETUP)
			st->done = true;
		return;
	}
	case SV2_MSG_SETUP_CONNECTION_ERROR: {
		struct sv2_setup_connection_error m;

		if (!sv2_decode_setup_connection_error(fr.payload, fr.msg_length, &m))
			break;
		out("SetupConnection.Error code=%s flags=0x%08x", m.error_code, m.flags);
		st->done = true;
		st->failed = st->mode != MODE_SETUP;
		return;
	}
	case SV2_MSG_OPEN_STANDARD_MINING_CHANNEL_SUCCESS: {
		struct sv2_open_standard_channel_success m;
		char prefix[2 * SV2_MAX_B0_32 + 1];

		if (!decode_open_standard_success(fr.payload, fr.msg_length, &m))
			break;
		hexstr(prefix, m.extranonce_prefix, m.extranonce_prefix_len);
		hexstr(hex, m.target, 32);
		out("OpenStandardMiningChannel.Success request_id=%u channel_id=%u "
		    "extranonce_prefix=%s target=%s", m.request_id, m.channel_id, prefix, hex);
		st->channel_id = m.channel_id;
		st->open = true;
		memcpy(target, m.target, 32);
		return;
	}
	case SV2_MSG_OPEN_EXTENDED_MINING_CHANNEL_SUCCESS: {
		struct sv2_open_extended_channel_success m;

		if (!sv2_decode_open_extended_channel_success(fr.payload, fr.msg_length, &m))
			break;
		out("OpenExtendedMiningChannel.Success request_id=%u channel_id=%u extranonce_size=%u",
		    m.request_id, m.channel_id, m.extranonce_size);
		if (st->mode == MODE_EXTENDED)
			st->done = true;
		if (st->mode == MODE_GARBAGE && !st->sent_garbage) {
			uint8_t junk[64];

			/* Longer than an encrypted frame header, so the daemon
			 * tries to decrypt it and fails */
			memset(junk, 0xa5, sizeof(junk));
			out("sending %zu bytes that are not a Noise frame", sizeof(junk));
			st->sent_garbage = true;
			if (!write_all(junk, sizeof(junk)))
				st->failed = st->done = true;
		}
		if (st->mode == MODE_TLV && !st->sent_tlv) {
			out("sending SubmitSharesExtended with a %zu byte user_identity TLV",
			    strlen(st->tlv_name));
			st->sent_tlv = true;
			if (!send_tlv_submit(m.channel_id, m.extranonce_size, st->tlv_name))
				st->failed = st->done = true;
		}
		return;
	}
	case SV2_MSG_OPEN_MINING_CHANNEL_ERROR: {
		struct sv2_open_channel_error m;

		if (!sv2_decode_open_channel_error(fr.payload, fr.msg_length, &m))
			break;
		out("OpenMiningChannel.Error request_id=%u code=%s", m.request_id, m.error_code);
		st->done = true;
		st->failed = st->mode != MODE_EXTENDED;
		return;
	}
	case SV2_MSG_NEW_MINING_JOB: {
		struct job j, *slot;
		uint32_t ch;

		memset(&j, 0, sizeof(j));
		if (!decode_new_mining_job(fr.payload, fr.msg_length, &j, &ch))
			break;
		hexstr(hex, j.merkle_root, 32);
		out("NewMiningJob channel_id=%u job_id=%u future=%d version=0x%08x merkle_root=%s",
		    ch, j.job_id, !j.has_ntime, j.version, hex);
		slot = new_job_slot(j.job_id);
		*slot = j;
		slot->used = true;
		/* A job with min_ntime is for the current prevhash right away */
		if (j.has_ntime && have_prev)
			activate(slot);
		return;
	}
	case SV2_MSG_SET_NEW_PREV_HASH: {
		struct sv2_set_new_prev_hash m;
		struct job *j;

		if (!sv2_decode_set_new_prev_hash(fr.payload, fr.msg_length, &m))
			break;
		hexstr(hex, m.prev_hash, 32);
		out("SetNewPrevHash channel_id=%u job_id=%u prev_hash=%s nbits=0x%08x",
		    m.channel_id, m.job_id, hex, m.nbits);
		memcpy(prev_hash, m.prev_hash, 32);
		nbits = m.nbits;
		have_prev = true;
		j = find_job(m.job_id);
		if (j) {
			j->ntime = m.min_ntime;
			activate(j);
		}
		return;
	}
	case SV2_MSG_SET_TARGET: {
		struct sv2_set_target m;

		if (!sv2_decode_set_target(fr.payload, fr.msg_length, &m))
			break;
		hexstr(hex, m.maximum_target, 32);
		out("SetTarget channel_id=%u target=%s", m.channel_id, hex);
		memcpy(target, m.maximum_target, 32);
		pthread_mutex_lock(&work_lock);
		memcpy(cur.target, target, 32);
		cur.gen++;
		pthread_mutex_unlock(&work_lock);
		return;
	}
	case SV2_MSG_SUBMIT_SHARES_SUCCESS: {
		struct sv2_submit_shares_success m;

		if (!sv2_decode_submit_shares_success(fr.payload, fr.msg_length, &m))
			break;
		out("SubmitShares.Success channel_id=%u last_sequence_number=%u "
		    "new_submits_accepted_count=%u new_shares_sum=%llu", m.channel_id,
		    m.last_sequence_number, m.new_submits_accepted_count,
		    (unsigned long long)m.new_shares_sum);
		st->accepted += m.new_submits_accepted_count;
		if (st->accepted >= st->want_shares || st->mode == MODE_TLV)
			st->done = true;
		return;
	}
	case SV2_MSG_SUBMIT_SHARES_ERROR: {
		struct sv2_submit_shares_error m;

		if (!sv2_decode_submit_shares_error(fr.payload, fr.msg_length, &m))
			break;
		out("SubmitShares.Error channel_id=%u sequence_number=%u code=%s",
		    m.channel_id, m.sequence_number, m.error_code);
		if (st->mode == MODE_TLV)
			st->done = true;
		return;
	}
	default:
		out("message type 0x%02x length %u", fr.msg_type, fr.msg_length);
		return;
	}
	out("undecodable message type 0x%02x length %u", fr.msg_type, fr.msg_length);
	st->failed = st->done = true;
}

static void bench(int nthreads, int seconds)
{
	struct thread_arg *args = calloc(nthreads, sizeof(*args));
	pthread_t *tids = calloc(nthreads, sizeof(*tids));
	double t0;
	int i;

	memset(&cur, 0, sizeof(cur));
	cur.gen = 1;
	have_work = true;
	for (i = 0; i < nthreads; i++) {
		args[i].index = i;
		args[i].count = nthreads;
		pthread_create(&tids[i], NULL, hasher, &args[i]);
	}
	t0 = now();
	sleep(seconds);
	pthread_mutex_lock(&work_lock);
	quitting = true;
	pthread_mutex_unlock(&work_lock);
	for (i = 0; i < nthreads; i++)
		pthread_join(tids[i], NULL);
	out("bench threads=%d sha_ni=%d hashrate=%.0f H/s", nthreads, use_shani,
	    hashes / (now() - t0));
}

static void usage(void)
{
	fprintf(stderr,
		"usage: sv2_miner -o host:port -k authority_pubkey [-u user_identity]\n"
		"                 [-m mine|setup|extended|garbage|bench|tlv] [-f setup_flags]\n"
		"                 [-x min_extranonce_size] [-r nominal_hashrate]\n"
		"                 [-n shares] [-t threads] [-T timeout_seconds]\n"
		"                 [-e] [-w tlv_user_identity] [-V setup_vendor]\n");
}

int main(int argc, char **argv)
{
	const char *url = NULL, *authority = NULL, *user = "sv2-miner";
	struct thread_arg *args = NULL;
	pthread_t *tids = NULL;
	struct state st;
	uint32_t flags = 0, seq = 0;
	float hashrate = 1e6f;
	int min_en = 0, nthreads = 0, timeout = 600, opt, i;
	bool want_worker_names = false;
	double deadline, last_rate;

	memset(&st, 0, sizeof(st));
	st.want_shares = 1;
	st.tlv_name = "probe";
	while ((opt = getopt(argc, argv, "o:k:u:m:f:x:r:n:t:T:ew:V:")) != -1) {
		switch (opt) {
		case 'o': url = optarg; break;
		case 'k': authority = optarg; break;
		case 'u': user = optarg; break;
		case 'm':
			if (!strcmp(optarg, "mine"))
				st.mode = MODE_MINE;
			else if (!strcmp(optarg, "setup"))
				st.mode = MODE_SETUP;
			else if (!strcmp(optarg, "extended"))
				st.mode = MODE_EXTENDED;
			else if (!strcmp(optarg, "garbage"))
				st.mode = MODE_GARBAGE;
			else if (!strcmp(optarg, "bench"))
				st.mode = MODE_BENCH;
			else if (!strcmp(optarg, "tlv"))
				st.mode = MODE_TLV;
			else {
				usage();
				return 2;
			}
			break;
		case 'f': flags = (uint32_t)strtoul(optarg, NULL, 0); break;
		case 'x': min_en = atoi(optarg); break;
		case 'r': hashrate = strtof(optarg, NULL); break;
		case 'n': st.want_shares = atoi(optarg); break;
		case 't': nthreads = atoi(optarg); break;
		case 'T': timeout = atoi(optarg); break;
		case 'e': want_worker_names = true; break;
		case 'w': st.tlv_name = optarg; break;
		case 'V': setup_vendor = optarg; break;
		default:
			usage();
			return 2;
		}
	}
#ifdef MINER_SHANI
	__builtin_cpu_init();
	use_shani = __builtin_cpu_supports("sha") && __builtin_cpu_supports("sse4.1");
	if (use_shani && !shani_matches()) {
		fprintf(stderr, "SHA extensions disagree with the reference hash, not used\n");
		use_shani = false;
	}
#endif
	if (nthreads < 1) {
		long n = sysconf(_SC_NPROCESSORS_ONLN);

		nthreads = n > 0 ? (int)n : 1;
	}
	if (st.mode == MODE_BENCH) {
		bench(nthreads, timeout > 0 && timeout < 60 ? timeout : 5);
		return 0;
	}
	if (!url || !authority || optind != argc || min_en < 0 || min_en > 65535 ||
	    st.want_shares < 1 || timeout < 1) {
		usage();
		return 2;
	}
	if (!connect_to(url)) {
		fprintf(stderr, "cannot connect to %s\n", url);
		return 2;
	}
	if (!handshake(authority))
		return 2;
	if (!send_setup(flags))
		return 2;
	if (want_worker_names && !send_request_worker_names())
		return 2;
	if ((st.mode == MODE_EXTENDED || st.mode == MODE_GARBAGE || st.mode == MODE_TLV) &&
	    !send_open_extended(user, hashrate, (uint16_t)min_en))
		return 2;
	if (st.mode == MODE_MINE) {
		if (!send_open_standard(user, hashrate))
			return 2;
		args = calloc(nthreads, sizeof(*args));
		tids = calloc(nthreads, sizeof(*tids));
		for (i = 0; i < nthreads; i++) {
			args[i].index = i;
			args[i].count = nthreads;
			pthread_create(&tids[i], NULL, hasher, &args[i]);
		}
	}

	deadline = now() + timeout;
	last_rate = now();
	while (!st.done && now() < deadline) {
		uint8_t *plain = NULL;
		size_t plainlen = 0;
		struct solution s;
		bool submit = false;
		int rc;

		rc = read_frame(&plain, &plainlen, 100);
		if (rc < 0) {
			out("connection closed by the server");
			if (st.mode == MODE_GARBAGE && st.sent_garbage)
				st.done = true;
			else
				st.failed = true;
			break;
		}
		if (rc > 0) {
			handle(&st, plain, plainlen);
			free(plain);
		}
		pthread_mutex_lock(&work_lock);
		if (have_found) {
			s = found;
			have_found = false;
			submit = s.gen == cur.gen;
		}
		pthread_mutex_unlock(&work_lock);
		if (submit && st.open) {
			out("submitting job_id=%u nonce=0x%08x ntime=%u version=0x%08x sequence_number=%u",
			    s.job_id, s.nonce, s.ntime, s.version, seq);
			if (!send_submit(st.channel_id, seq++, &s)) {
				st.failed = true;
				break;
			}
		}
		if (st.mode == MODE_MINE && now() - last_rate >= 30) {
			pthread_mutex_lock(&work_lock);
			out("hashed %llu", (unsigned long long)hashes);
			pthread_mutex_unlock(&work_lock);
			last_rate = now();
		}
	}
	if (tids) {
		pthread_mutex_lock(&work_lock);
		quitting = true;
		pthread_mutex_unlock(&work_lock);
		for (i = 0; i < nthreads; i++)
			pthread_join(tids[i], NULL);
	}
	if (!st.done) {
		out("timed out");
		return 1;
	}
	return st.failed ? 1 : 0;
}
