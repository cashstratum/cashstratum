/*
 * vroll_search -- find a share that meets difficulty 1 for a fixed stratum job.
 *
 * The version-rolling end-to-end harness (proxy_vrolling_e2e.py) feeds the
 * daemon real shares: the daemon recomputes every header hash and refuses
 * anything under difficulty 1, which takes about 2^32 double-SHA256 tries per
 * share. This tool does that search once, offline, for the job the harness's
 * fake upstream serves, so the harness can carry the answers as fixtures and
 * re-verify them with hashlib before it starts.
 *
 * Usage:
 *   vroll_search --version HEX --prevhash HEX --coinbase-prefix HEX
 *                --coinbase-suffix HEX --nonce2len N --ntime HEX --nbits HEX
 *                [--vbits HEX] [--nonce2 HEX] [--merkle HEX]... [--threads N]
 *
 *   --prevhash         32 bytes in header (internal) byte order
 *   --coinbase-prefix  coinbase1 followed by the extranonce1
 *   --coinbase-suffix  coinbase2
 *   --vbits            version bits ORed into the job version (default 0)
 *   --nonce2           first extranonce2 to try (default 0); each value is
 *                      scanned over all 2^32 nonces before the next is tried
 *   --merkle           merkle branch hash (internal byte order), repeatable
 *   --easy N           test aid (N up to 8): accept any hash whose top N bits are clear
 *
 * Prints "nonce2=<hex> nonce=<hex>" for the first share found. The nonce is
 * the big-endian hex of the header's 32-bit nonce, as stratum submits it.
 * A hit has its top 32 hash bits clear and the next 16 not all set, so it
 * is at or just above difficulty 1 with no rounding doubt.
 *
 * Build: cc -O3 -pthread vroll_search.c -o vroll_search
 * On arm64 add -mcpu=native to use the SHA-256 instructions.
 */

#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#if defined(__ARM_FEATURE_SHA2)
#include <arm_neon.h>
#endif

static const uint32_t K[64] = {
	0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
	0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
	0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
	0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
	0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
	0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
	0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
	0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2
};

static const uint32_t IV[8] = {
	0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19
};

/* One compression. w holds the 16 message words as numeric (big-endian
 * interpreted) values; state is updated in place. */
#if defined(__ARM_FEATURE_SHA2)
static inline void compress(uint32_t state[8], const uint32_t w[16])
{
	uint32x4_t m[4], abcd, efgh, s0, s1, wk, save;
	int i;

	s0 = abcd = vld1q_u32(state);
	s1 = efgh = vld1q_u32(state + 4);
	for (i = 0; i < 4; i++)
		m[i] = vld1q_u32(w + 4 * i);
	for (i = 0; i < 16; i++) {
		uint32x4_t cur = m[i & 3];

		wk = vaddq_u32(cur, vld1q_u32(K + 4 * i));
		if (i < 12) {
			uint32x4_t n = vsha256su0q_u32(cur, m[(i + 1) & 3]);

			m[i & 3] = vsha256su1q_u32(n, m[(i + 2) & 3], m[(i + 3) & 3]);
		}
		save = abcd;
		abcd = vsha256hq_u32(abcd, efgh, wk);
		efgh = vsha256h2q_u32(efgh, save, wk);
	}
	vst1q_u32(state, vaddq_u32(s0, abcd));
	vst1q_u32(state + 4, vaddq_u32(s1, efgh));
}
#else
#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))
static inline void compress(uint32_t state[8], const uint32_t in[16])
{
	uint32_t w[64], a, b, c, d, e, f, g, h, t1, t2;
	int i;

	memcpy(w, in, 64);
	for (i = 16; i < 64; i++) {
		uint32_t s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
		uint32_t s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);

		w[i] = w[i - 16] + s0 + w[i - 7] + s1;
	}
	a = state[0]; b = state[1]; c = state[2]; d = state[3];
	e = state[4]; f = state[5]; g = state[6]; h = state[7];
	for (i = 0; i < 64; i++) {
		t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + K[i] + w[i];
		t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
		h = g; g = f; f = e; e = d + t1;
		d = c; c = b; b = a; a = t1 + t2;
	}
	state[0] += a; state[1] += b; state[2] += c; state[3] += d;
	state[4] += e; state[5] += f; state[6] += g; state[7] += h;
}
#endif

static inline uint32_t bswap32(uint32_t x)
{
	return __builtin_bswap32(x);
}

/* SHA-256 of an arbitrary byte string. Used once per extranonce2, so it
 * favours clarity over speed. */
static void sha256_bytes(const uint8_t *data, size_t len, uint8_t out[32])
{
	size_t total = ((len + 8) / 64 + 1) * 64, off, i;
	uint8_t *buf = calloc(total, 1);
	uint64_t bits = (uint64_t)len * 8;
	uint32_t st[8], w[16];

	memcpy(buf, data, len);
	buf[len] = 0x80;
	for (i = 0; i < 8; i++)
		buf[total - 8 + i] = (uint8_t)(bits >> (56 - 8 * i));
	memcpy(st, IV, sizeof(st));
	for (off = 0; off < total; off += 64) {
		for (i = 0; i < 16; i++)
			w[i] = ((uint32_t)buf[off + 4 * i] << 24) | (buf[off + 4 * i + 1] << 16) |
			       (buf[off + 4 * i + 2] << 8) | buf[off + 4 * i + 3];
		compress(st, w);
	}
	free(buf);
	for (i = 0; i < 8; i++) {
		out[4 * i] = st[i] >> 24;
		out[4 * i + 1] = st[i] >> 16;
		out[4 * i + 2] = st[i] >> 8;
		out[4 * i + 3] = st[i];
	}
}

static void sha256d(const uint8_t *data, size_t len, uint8_t out[32])
{
	uint8_t tmp[32];

	sha256_bytes(data, len, tmp);
	sha256_bytes(tmp, 32, out);
}

static int hexval(int c)
{
	if (c >= '0' && c <= '9')
		return c - '0';
	if (c >= 'a' && c <= 'f')
		return c - 'a' + 10;
	if (c >= 'A' && c <= 'F')
		return c - 'A' + 10;
	return -1;
}

static uint8_t *unhex(const char *s, size_t *len)
{
	size_t n = strlen(s) / 2, i;
	uint8_t *out = malloc(n ? n : 1);

	if (strlen(s) % 2 || !out)
		goto bad;
	for (i = 0; i < n; i++) {
		int hi = hexval(s[2 * i]), lo = hexval(s[2 * i + 1]);

		if (hi < 0 || lo < 0)
			goto bad;
		out[i] = (hi << 4) | lo;
	}
	*len = n;
	return out;
bad:
	fprintf(stderr, "bad hex: %s\n", s);
	exit(2);
}

struct job {
	uint32_t midstate[8];
	uint32_t tail0;		/* header bytes 64..67 as a word */
	uint32_t ntime_w;	/* header bytes 68..71 as a word */
	uint32_t nbits_w;	/* header bytes 72..75 as a word */
};

struct search {
	const struct job *job;
	int easy;		/* test aid: only this many top bits (max 8) must be clear */
	int threads;
	volatile int found;
	uint32_t nonce;
	pthread_mutex_t lock;
};

struct targ {
	struct search *s;
	int id;
};

static void *worker(void *p)
{
	struct targ *ta = p;
	struct search *s = ta->s;
	const struct job *j = s->job;
	uint64_t n;

	for (n = ta->id; n < (1ull << 32); n += s->threads) {
		uint32_t st[8], w[16], h[8];

		if (!(n & 0xffff) && s->found)
			return NULL;
		memcpy(st, j->midstate, sizeof(st));
		w[0] = j->tail0;
		w[1] = j->ntime_w;
		w[2] = j->nbits_w;
		w[3] = bswap32((uint32_t)n);
		w[4] = 0x80000000u;
		memset(w + 5, 0, 10 * sizeof(uint32_t));
		w[15] = 640;
		compress(st, w);
		memcpy(w, st, 32);
		w[8] = 0x80000000u;
		memset(w + 9, 0, 6 * sizeof(uint32_t));
		w[15] = 256;
		memcpy(h, IV, sizeof(h));
		compress(h, w);
		/* h[7] is the last four digest bytes: the hash's top 32 bits. */
		if (s->easy) {
			if (!((h[7] & 0xff) >> (8 - s->easy))) {
				pthread_mutex_lock(&s->lock);
				if (!s->found) {
					s->nonce = (uint32_t)n;
					s->found = 1;
				}
				pthread_mutex_unlock(&s->lock);
				return NULL;
			}
		} else if (h[7] == 0) {
			/* Digest bytes 27 and 26 are the low two bytes of h[6] and
			 * hold the next 16 hash bits; they must not both be 0xff. */
			if ((h[6] & 0xffff) != 0xffff) {
				pthread_mutex_lock(&s->lock);
				if (!s->found) {
					s->nonce = (uint32_t)n;
					s->found = 1;
				}
				pthread_mutex_unlock(&s->lock);
				return NULL;
			}
		}
	}
	return NULL;
}

int main(int argc, char **argv)
{
	const char *version = NULL, *prevhash = NULL, *prefix = NULL, *suffix = NULL;
	const char *ntime = NULL, *nbits = NULL, *vbits = "0", *n2s = "0";
	const char *merkles[64];
	int nmerkle = 0, n2len = 0, threads = 4, easy = 0, i;
	uint8_t *prev, *pre, *suf, *cb, mroot[32];
	size_t prevlen, prelen, suflen, cblen;
	uint64_t nonce2;

	for (i = 1; i + 1 < argc; i += 2) {
		const char *k = argv[i], *v = argv[i + 1];

		if (!strcmp(k, "--version")) version = v;
		else if (!strcmp(k, "--prevhash")) prevhash = v;
		else if (!strcmp(k, "--coinbase-prefix")) prefix = v;
		else if (!strcmp(k, "--coinbase-suffix")) suffix = v;
		else if (!strcmp(k, "--nonce2len")) n2len = atoi(v);
		else if (!strcmp(k, "--ntime")) ntime = v;
		else if (!strcmp(k, "--nbits")) nbits = v;
		else if (!strcmp(k, "--vbits")) vbits = v;
		else if (!strcmp(k, "--nonce2")) n2s = v;
		else if (!strcmp(k, "--threads")) threads = atoi(v);
		else if (!strcmp(k, "--easy")) easy = atoi(v);
		else if (!strcmp(k, "--merkle") && nmerkle < 64) merkles[nmerkle++] = v;
		else {
			fprintf(stderr, "unknown option %s\n", k);
			return 2;
		}
	}
	if (!version || !prevhash || !prefix || !suffix || !ntime || !nbits ||
	    n2len < 1 || n2len > 8 || threads < 1) {
		fprintf(stderr, "missing or invalid arguments, see the header comment\n");
		return 2;
	}
	prev = unhex(prevhash, &prevlen);
	if (prevlen != 32) {
		fprintf(stderr, "prevhash must be 32 bytes\n");
		return 2;
	}
	pre = unhex(prefix, &prelen);
	suf = unhex(suffix, &suflen);
	cb = malloc(prelen + n2len + suflen);
	nonce2 = strtoull(n2s, NULL, 16);

	for (;; nonce2++) {
		struct job job;
		struct search s;
		pthread_t th[64];
		struct targ ta[64];
		uint8_t hdr[64];
		uint32_t ver = (uint32_t)strtoul(version, NULL, 16) | (uint32_t)strtoul(vbits, NULL, 16);
		uint32_t w[16];
		int t;

		memcpy(cb, pre, prelen);
		for (t = 0; t < n2len; t++)
			cb[prelen + t] = (uint8_t)(nonce2 >> (8 * (n2len - 1 - t)));
		memcpy(cb + prelen + n2len, suf, suflen);
		cblen = prelen + n2len + suflen;
		sha256d(cb, cblen, mroot);
		for (t = 0; t < nmerkle; t++) {
			uint8_t pair[64];
			size_t ml;
			uint8_t *m = unhex(merkles[t], &ml);

			memcpy(pair, mroot, 32);
			memcpy(pair + 32, m, 32);
			free(m);
			sha256d(pair, 64, mroot);
		}
		/* Header bytes 0..63: version LE, prevhash, merkle root head. */
		hdr[0] = ver; hdr[1] = ver >> 8; hdr[2] = ver >> 16; hdr[3] = ver >> 24;
		memcpy(hdr + 4, prev, 32);
		memcpy(hdr + 36, mroot, 28);
		for (t = 0; t < 16; t++)
			w[t] = ((uint32_t)hdr[4 * t] << 24) | (hdr[4 * t + 1] << 16) |
			       (hdr[4 * t + 2] << 8) | hdr[4 * t + 3];
		memcpy(job.midstate, IV, sizeof(IV));
		compress(job.midstate, w);
		job.tail0 = ((uint32_t)mroot[28] << 24) | (mroot[29] << 16) | (mroot[30] << 8) | mroot[31];
		/* ntime and nbits are little-endian in the header, so as words
		 * they are the byte swap of their numeric values. */
		job.ntime_w = bswap32((uint32_t)strtoul(ntime, NULL, 16));
		job.nbits_w = bswap32((uint32_t)strtoul(nbits, NULL, 16));

		memset(&s, 0, sizeof(s));
		s.job = &job;
		s.easy = easy > 0 && easy <= 8 ? easy : 0;
		s.threads = threads > 64 ? 64 : threads;
		pthread_mutex_init(&s.lock, NULL);
		for (t = 0; t < s.threads; t++) {
			ta[t].s = &s;
			ta[t].id = t;
			pthread_create(&th[t], NULL, worker, &ta[t]);
		}
		for (t = 0; t < s.threads; t++)
			pthread_join(th[t], NULL);
		if (s.found) {
			printf("nonce2=%0*llx nonce=%08x\n", n2len * 2, (unsigned long long)nonce2, s.nonce);
			return 0;
		}
		fprintf(stderr, "nonce2 %llx: no hit, trying the next\n", (unsigned long long)nonce2);
	}
}
