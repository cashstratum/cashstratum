/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 *
 * Standard channel merkle root. A standard channel never sees the coinbase:
 * the pool sends it only the merkle root of the coinbase built from the
 * channel's extranonce prefix, so a wrong root, or one built from the wrong
 * coinbase, means every share and every block found on that channel is
 * invalid or pays the wrong address.
 *
 * stratifier_sv2_merkle_root() is run as the daemon runs it, on a workbase and
 * a session set up here, and checked against a reference built in this file
 * with libsodium's SHA-256: the coinbase coinb1 + extranonce prefix + zeroed
 * extranonce2 + coinb2, double hashed, folded left to right with each merkle
 * branch, in raw hash (block header) byte order. A header built from that
 * root must also hash exactly as the share verifier hashes the same work.
 */
#include "config.h"
#include <assert.h>
#include <stdio.h>
#include <sodium.h>

#include "../src/stratifier.c"

/* The daemon defines this in ckpool.c, which this test does not link. */
ckpool_t ckpool;

/* Linked in through the share path, never reached by these tests. */
bool _ckmsgq_add(ckmsgq_t *ckmsgq, void *data, bool head, const char *file,
		 const char *func, const int line)
{
	(void)ckmsgq; (void)data; (void)head; (void)file; (void)func; (void)line;
	abort();
}

yyjson_mut_doc *_yyjson_mut_pack(const char *file, const char *func, const int line,
				 const char *types, const char *fmt, ...)
{
	(void)file; (void)func; (void)line; (void)types; (void)fmt;
	abort();
}

void yyjson_mut_doc_free(yyjson_mut_doc *doc)
{
	(void)doc;
	abort();
}

bool unsafe_yyjson_val_pool_grow(yyjson_val_pool *pool, const yyjson_alc *alc,
				 size_t count)
{
	(void)pool; (void)alc; (void)count;
	abort();
}

/* The verifier's block submission path. The fixture's network difficulty is
 * out of reach, so no share gets there. */
const yyjson_alc ckyyalc;

yyjson_mut_doc *yyjson_mut_doc_new(const yyjson_alc *alc)
{
	(void)alc;
	abort();
}

yyjson_mut_doc *yyjson_mut_doc_mut_copy(yyjson_mut_doc *doc, const yyjson_alc *alc)
{
	(void)doc; (void)alc;
	abort();
}

bool unsafe_yyjson_str_pool_grow(yyjson_str_pool *pool, const yyjson_alc *alc, size_t len)
{
	(void)pool; (void)alc; (void)len;
	abort();
}

double sv2_strat_set_instance_diff(int64_t instance_id, double diff)
{
	(void)instance_id; (void)diff;
	abort();
}

#define EN1LEN		4
#define EN2LEN		8
#define HDR_VERSION		0x20000000u
#define HDR_NTIME		0x6553f100u
#define HDR_NBITS		0x207fffffu

static void dsha256(const unsigned char *data, size_t len, unsigned char out[32])
{
	unsigned char first[32];

	crypto_hash_sha256(first, data, len);
	crypto_hash_sha256(out, first, 32);
}

static void put_le32(unsigned char *p, uint32_t v)
{
	p[0] = v & 0xff;
	p[1] = (v >> 8) & 0xff;
	p[2] = (v >> 16) & 0xff;
	p[3] = (v >> 24) & 0xff;
}

/* The expected root, from nothing but the work's parts */
static void reference_root(const unsigned char *cb1, int cb1len,
			   const unsigned char *en1, const unsigned char *cb2, int cb2len,
			   unsigned char branches[][32], int nbranches, unsigned char root[32])
{
	unsigned char coinbase[1024], pair[64];
	int len = 0, i;

	memcpy(coinbase, cb1, cb1len);
	len += cb1len;
	memcpy(coinbase + len, en1, EN1LEN);
	len += EN1LEN;
	memset(coinbase + len, 0, EN2LEN);
	len += EN2LEN;
	memcpy(coinbase + len, cb2, cb2len);
	len += cb2len;
	dsha256(coinbase, len, root);
	for (i = 0; i < nbranches; i++) {
		memcpy(pair, root, 32);
		memcpy(pair + 32, branches[i], 32);
		dsha256(pair, 64, root);
	}
}

/* Bitcoin wire header: little endian fields, raw prevhash and merkle root */
static void wire_header(unsigned char hdr[80], const unsigned char prev[32],
			const unsigned char root[32], uint32_t nonce)
{
	put_le32(hdr, HDR_VERSION);
	memcpy(hdr + 4, prev, 32);
	memcpy(hdr + 36, root, 32);
	put_le32(hdr + 68, HDR_NTIME);
	put_le32(hdr + 72, HDR_NBITS);
	put_le32(hdr + 76, nonce);
}

struct fixture {
	sdata_t sdata;
	workbase_t wb;
	stratum_instance_t client;
	user_instance_t user;
	worker_instance_t worker;
	unsigned char coinb1[83];
	unsigned char coinb2[61];
	unsigned char prev[32];
	unsigned char branches[GENWORK_MAX_MERKLE_DEPTH][32];
};

static void fixture_init(struct fixture *f, int nbranches)
{
	unsigned char hdr[80];
	int i, j;

	memset(f, 0, sizeof(*f));
	cklock_init(&f->sdata.workbase_lock);
	cklock_init(&f->sdata.instance_lock);
	for (i = 0; i < (int)sizeof(f->coinb1); i++)
		f->coinb1[i] = (unsigned char)(i * 7 + 1);
	for (i = 0; i < (int)sizeof(f->coinb2); i++)
		f->coinb2[i] = (unsigned char)(0xc0 ^ (i * 13));
	for (i = 0; i < 32; i++)
		f->prev[i] = (unsigned char)(0x5a + i);
	/* Distinct branches, so a fold in the wrong order gives another root */
	for (i = 0; i < nbranches; i++)
		for (j = 0; j < 32; j++)
			f->branches[i][j] = (unsigned char)(i * 0x31 + j * 3 + 0x11);

	f->wb.id = 42;
	f->wb.version = HDR_VERSION;
	f->wb.ntime32 = HDR_NTIME;
	snprintf(f->wb.nbit, sizeof(f->wb.nbit), "%08x", HDR_NBITS);
	/* An unreachable network difficulty keeps the verifier from treating a
	 * share as a block */
	f->wb.network_diff = 1e300;
	f->wb.diff = 1e300;
	f->wb.coinb1bin = f->coinb1;
	f->wb.coinb1len = sizeof(f->coinb1);
	f->wb.coinb2bin = f->coinb2;
	f->wb.coinb2len = sizeof(f->coinb2);
	f->wb.enonce1varlen = EN1LEN;
	f->wb.enonce2varlen = EN2LEN;
	f->wb.merkles = nbranches;
	for (i = 0; i < nbranches; i++)
		memcpy(f->wb.merklebin[i], f->branches[i], 32);
	/* headerbin holds the header with each 32 bit word byte swapped */
	wire_header(hdr, f->prev, (const unsigned char[32]){0}, 0);
	flip_80(f->wb.headerbin, hdr);
	f->sdata.current_workbase = &f->wb;

	f->client.id = 7;
	f->client.sdata = &f->sdata;
	f->client.authorised = true;
	f->client.user_instance = &f->user;
	f->client.worker_instance = &f->worker;
	/* The prefix, then bytes past it that must stay out of the coinbase */
	for (i = 0; i < (int)sizeof(f->client.enonce1bin); i++)
		f->client.enonce1bin[i] = i < EN1LEN ? (unsigned char)(0xa1 + i * 0x11) : 0xee;
	HASH_ADD_I64(f->sdata.stratum_instances, id, &f->client);
	ckpool.sdata = &f->sdata;
}

static void fixture_free(struct fixture *f)
{
	HASH_DEL(f->sdata.stratum_instances, &f->client);
	assert(!f->wb.readcount);
	ckpool.sdata = NULL;
	cklock_destroy(&f->sdata.instance_lock);
	cklock_destroy(&f->sdata.workbase_lock);
}

/* The verifier, given the zeroed extranonce2 a standard channel mines with,
 * hashes the same header a miner builds from the root it was sent. */
static void check_share_hash(struct fixture *f, const unsigned char root[32])
{
	unsigned char hdr[80], want[32], got[32];
	char nonce2[EN2LEN * 2 + 1], nonce[9];
	uint32_t n;
	double sdiff;

	memset(nonce2, '0', EN2LEN * 2);
	nonce2[EN2LEN * 2] = '\0';
	for (n = 0; n < 3; n++) {
		uint32_t value = 0x1000 + n * 0x01010101u;

		wire_header(hdr, f->prev, root, value);
		dsha256(hdr, sizeof(hdr), want);
		snprintf(nonce, sizeof(nonce), "%08x", value);
		sdiff = submission_diff(&f->sdata, &f->client, &f->wb, nonce2, HDR_NTIME,
					HDR_VERSION, true, nonce, got, false);
		assert(sdiff > 0);
		assert(!memcmp(want, got, 32));
	}
}

static void check_pool(int nbranches)
{
	unsigned char root[32], want[32], prev[32];
	uint32_t version, ntime, nbits;
	struct fixture f;
	int64_t wb_id;
	int i;

	fixture_init(&f, nbranches);
	ckpool.btcsolo = false;
	reference_root(f.coinb1, sizeof(f.coinb1), f.client.enonce1bin, f.coinb2,
		       sizeof(f.coinb2), f.branches, nbranches, want);
	assert(stratifier_sv2_merkle_root(f.client.id, root, &wb_id, &version, &ntime,
					  &nbits, prev));
	assert(!memcmp(root, want, 32));
	assert(wb_id == 42 && version == HDR_VERSION && ntime == HDR_NTIME && nbits == HDR_NBITS);
	assert(!memcmp(prev, f.prev, 32));
	check_share_hash(&f, root);

	/* Every branch matters, in order */
	if (nbranches >= 2) {
		unsigned char swapped[GENWORK_MAX_MERKLE_DEPTH][32], other[32];

		memcpy(swapped, f.branches, sizeof(swapped));
		memcpy(swapped[0], f.branches[1], 32);
		memcpy(swapped[1], f.branches[0], 32);
		reference_root(f.coinb1, sizeof(f.coinb1), f.client.enonce1bin, f.coinb2,
			       sizeof(f.coinb2), swapped, nbranches, other);
		assert(memcmp(root, other, 32));
		reference_root(f.coinb1, sizeof(f.coinb1), f.client.enonce1bin, f.coinb2,
			       sizeof(f.coinb2), f.branches, nbranches - 1, other);
		assert(memcmp(root, other, 32));
	}

	/* Another channel's prefix gives another root */
	for (i = 0; i < EN1LEN; i++)
		f.client.enonce1bin[i] ^= 0x80;
	assert(stratifier_sv2_merkle_root(f.client.id, root, NULL, NULL, NULL, NULL, NULL));
	assert(memcmp(root, want, 32));
	reference_root(f.coinb1, sizeof(f.coinb1), f.client.enonce1bin, f.coinb2,
		       sizeof(f.coinb2), f.branches, nbranches, want);
	assert(!memcmp(root, want, 32));

	/* No session, no root */
	assert(!stratifier_sv2_merkle_root(8, root, NULL, NULL, NULL, NULL, NULL));
	f.client.dropped = true;
	assert(!stratifier_sv2_merkle_root(f.client.id, root, NULL, NULL, NULL, NULL, NULL));
	fixture_free(&f);
}

/* A solo pool pays each user from that user's own coinb2, so the root a
 * standard channel mines must be built from it rather than the pool's. */
static void check_solo(int nbranches)
{
	unsigned char root[32], want[32], pool_root[32], user_cb2[47];
	struct userwb userwb;
	struct fixture f;
	int i;

	fixture_init(&f, nbranches);
	ckpool.btcsolo = true;
	for (i = 0; i < (int)sizeof(user_cb2); i++)
		user_cb2[i] = (unsigned char)(0x3c + i * 5);
	memset(&userwb, 0, sizeof(userwb));
	userwb.id = f.wb.id;
	userwb.coinb2bin = user_cb2;
	userwb.coinb2len = sizeof(user_cb2);
	f.user.btcaddress = true;
	HASH_ADD_I64(f.user.userwbs, id, &userwb);

	reference_root(f.coinb1, sizeof(f.coinb1), f.client.enonce1bin, user_cb2,
		       sizeof(user_cb2), f.branches, nbranches, want);
	reference_root(f.coinb1, sizeof(f.coinb1), f.client.enonce1bin, f.coinb2,
		       sizeof(f.coinb2), f.branches, nbranches, pool_root);
	assert(memcmp(want, pool_root, 32));
	assert(stratifier_sv2_merkle_root(f.client.id, root, NULL, NULL, NULL, NULL, NULL));
	assert(!memcmp(root, want, 32));
	check_share_hash(&f, root);

	/* A user with no coinb2 of its own for this workbase gets no root,
	 * never one paying the pool */
	HASH_DEL(f.user.userwbs, &userwb);
	f.user.btcaddress = false;
	assert(!stratifier_sv2_merkle_root(f.client.id, root, NULL, NULL, NULL, NULL, NULL));
	ckpool.btcsolo = false;
	fixture_free(&f);
}

/* One root worked out independently of this file's reference: double SHA-256
 * of the fixture coinbase, folded with three branches (hashlib). */
static void check_known_root(void)
{
	static const unsigned char known[32] = {
		0xd2, 0xd1, 0x0f, 0x8c, 0xb9, 0x50, 0xd6, 0xd7,
		0xf8, 0x51, 0x4c, 0x54, 0xc8, 0x68, 0x78, 0x2c,
		0x93, 0x9c, 0xd3, 0xbf, 0x9a, 0x5b, 0xb5, 0xe7,
		0x67, 0x26, 0x14, 0xcf, 0x6b, 0xf7, 0x46, 0xd9
	};
	unsigned char root[32];
	struct fixture f;

	fixture_init(&f, 3);
	ckpool.btcsolo = false;
	assert(stratifier_sv2_merkle_root(f.client.id, root, NULL, NULL, NULL, NULL, NULL));
	assert(!memcmp(root, known, 32));
	fixture_free(&f);
}

int main(void)
{
	assert(sodium_init() >= 0);
	check_pool(0);
	check_pool(1);
	check_pool(3);
	check_pool(12);
	check_solo(0);
	check_solo(3);
	check_known_root();
	puts("sv2_merkle: all OK");
	return 0;
}
