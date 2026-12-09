/*
 * Copyright 2026 Con Kolivas
 *
 * Tests for the work-source arbiter helpers in src/sv2_bridge.c: the local tip
 * ring, where a pool tip sits relative to it, and the plausibility filter.
 *
 * These decide whether ckproxy declares a template, bridges onto pool work, or
 * waits — and every one of those is a decision taken once per block, on data we
 * cannot manufacture in a live run, so the branches are pinned here instead.
 * Mirrors the tests in sv2-apps tip_bridge.rs so the port stays comparable.
 */

#include "config.h"

#include <stdio.h>
#include <string.h>

#include "sv2_bridge.h"

static int failures;

static void expect(int cond, const char *msg)
{
	if (!cond) {
		fprintf(stderr, "FAIL: %s\n", msg);
		failures++;
	}
}

/* A distinguishable 32 byte hash. */
static void mkhash(uint8_t out[32], uint8_t seed)
{
	memset(out, seed, 32);
}

static void test_ring(void)
{
	struct sv2_tip_ring r = {};
	uint8_t h[32], out[32];
	int i;

	mkhash(h, 1);
	expect(!sv2_tip_newest(&r, out), "empty ring has no newest tip");
	expect(sv2_tip_relation(&r, h) == SV2_TIP_NO_LOCAL,
	       "empty ring cannot classify a pool tip");

	sv2_tip_push(&r, h, 0x17033ec5, 1700000000);
	expect(r.count == 1, "one push holds one tip");
	expect(sv2_tip_newest(&r, out) && !memcmp(out, h, 32), "newest is the pushed tip");

	/* A fee-bump template on an unchanged tip must not consume the ring. */
	sv2_tip_push(&r, h, 0x17033ec5, 1700000030);
	expect(r.count == 1, "a repeat of the newest tip is ignored");
	expect(r.ntime[r.newest] == 1700000000, "and leaves its recorded ntime alone");

	/* Fill past capacity: the oldest tips fall out, the newest stays newest. */
	for (i = 2; i < 2 + SV2_TIP_RING; i++) {
		mkhash(h, (uint8_t)i);
		sv2_tip_push(&r, h, 0x17033ec5, 1700000000 + i);
	}
	expect(r.count == SV2_TIP_RING, "the ring is bounded");
	expect(sv2_tip_newest(&r, out) && out[0] == (uint8_t)(1 + SV2_TIP_RING),
	       "the last push is still the newest");
	mkhash(h, 1);
	expect(sv2_tip_relation(&r, h) == SV2_TIP_AHEAD,
	       "a tip evicted from the ring is no longer recognised as ours");
}

static void test_relation(void)
{
	struct sv2_tip_ring r = {};
	uint8_t old[32], cur[32], other[32];

	mkhash(old, 10);
	mkhash(cur, 11);
	mkhash(other, 12);
	sv2_tip_push(&r, old, 0x17033ec5, 1700000000);
	sv2_tip_push(&r, cur, 0x17033ec5, 1700000600);

	expect(sv2_tip_relation(&r, cur) == SV2_TIP_SAME,
	       "the pool on our tip is declarable");
	expect(sv2_tip_relation(&r, old) == SV2_TIP_BEHIND,
	       "a tip we have moved past means the pool lags us");
	expect(sv2_tip_relation(&r, other) == SV2_TIP_AHEAD,
	       "a tip we have never had means the pool leads us");
}

/* Push a fresh local tip carrying local_nbits, then classify pool_nbits. */
static enum sv2_tip_reject nbits_vs(struct sv2_tip_ring *r, uint8_t *seed,
				    uint32_t local_nbits, uint32_t pool_nbits)
{
	const uint32_t ntime = 1700000000;
	uint8_t h[32];

	mkhash(h, (*seed)++);
	sv2_tip_push(r, h, local_nbits, ntime);
	return sv2_tip_plausible(r, pool_nbits, ntime);
}

/*
 * Edges of the 2x nbits window. A compact nbits encodes the target
 * mant * 256^(size - 3), where size is the top byte and mant the low 23 bits;
 * for size < 3 the mantissa is shifted right and the bits shifted out are lost.
 * Each expected result below follows from that integer arithmetic alone.
 */
static void test_nbits_bounds(void)
{
	struct sv2_tip_ring r = {};
	uint8_t seed = 40;

	/*
	 * Lower edge, local 0x17033ec5 (target 0x033ec5 * 256^20).
	 * 0x019f63 * 2 = 0x033ec6 >= 0x033ec5: ratio just under 2, accepted.
	 * (0x019f62 * 2 = 0x033ec4 < 0x033ec5 is the rejected twin in
	 * test_plausible().)
	 */
	expect(nbits_vs(&r, &seed, 0x17033ec5, 0x17019f63) == SV2_TIP_OK,
	       "just inside 2x target decrease is accepted");

	/*
	 * Same window with the local tip holding the larger target.
	 * 0x033ec5 * 2 = 0x067d8a: exactly half, accepted.
	 * 0x033ec5 * 2 = 0x067d8a < 0x067d8b: just under half, rejected.
	 * 0x033ec6 * 2 = 0x067d8c > 0x067d8b: just over half, accepted.
	 */
	expect(nbits_vs(&r, &seed, 0x17067d8a, 0x17033ec5) == SV2_TIP_OK,
	       "local target exactly 2x the pool target is accepted");
	expect(nbits_vs(&r, &seed, 0x17067d8b, 0x17033ec5) == SV2_TIP_NBITS,
	       "local target just past 2x the pool target is rejected");
	expect(nbits_vs(&r, &seed, 0x17067d8b, 0x17033ec6) == SV2_TIP_OK,
	       "local target just inside 2x the pool target is accepted");

	/*
	 * 2x across a compact exponent byte, from local 0x17400000 = 2^22 * 2^160
	 * = 2^182.
	 * 0x18008000 = 2^15 * 2^168 = 2^183, exactly 2x: accepted.
	 * 0x18008001 = 2^183 + 2^168, past 2x: rejected.
	 * 0x17200000 = 2^21 * 2^160 = 2^181, exactly half: accepted.
	 * 0x171fffff = (2^21 - 1) * 2^160, just under half: rejected.
	 */
	expect(nbits_vs(&r, &seed, 0x17400000, 0x18008000) == SV2_TIP_OK,
	       "exact 2x across an exponent byte is accepted");
	expect(nbits_vs(&r, &seed, 0x17400000, 0x18008001) == SV2_TIP_NBITS,
	       "just past 2x across an exponent byte is rejected");
	expect(nbits_vs(&r, &seed, 0x17400000, 0x17200000) == SV2_TIP_OK,
	       "exact half one mantissa bit down is accepted");
	expect(nbits_vs(&r, &seed, 0x17400000, 0x171fffff) == SV2_TIP_NBITS,
	       "just under half one mantissa bit down is rejected");
	/* Mirror: the local tip on the far side of the exponent byte. */
	expect(nbits_vs(&r, &seed, 0x18008000, 0x17400000) == SV2_TIP_OK,
	       "exact half across an exponent byte is accepted");
	expect(nbits_vs(&r, &seed, 0x18008001, 0x17400000) == SV2_TIP_NBITS,
	       "just under half across an exponent byte is rejected");

	/*
	 * Encoding size cap. 0x22400000 = 2^22 * 256^31 = 2^270 and
	 * 0x23004000 = 2^14 * 256^32 = 2^270: the same target, so only the size
	 * limit (34 bytes) separates them.
	 */
	expect(nbits_vs(&r, &seed, 0x22400000, 0x22400000) == SV2_TIP_OK,
	       "a 34 byte compact size is still decoded");
	expect(nbits_vs(&r, &seed, 0x22400000, 0x23004000) == SV2_TIP_NBITS,
	       "a 35 byte compact size is rejected even at an equal target");

	/*
	 * Sizes below 3 shift the mantissa right by 8 * (3 - size) bits.
	 * 0x02008000 -> 0x8000 >> 8 = 128, equal to 0x03000080 = 128: accepted.
	 * 0x020080ff -> 0x80ff >> 8 = 128 (the 0xff byte is dropped), exactly 2x
	 * of 0x03000040 = 64: accepted. Keeping the dropped byte would make it
	 * 128.996 and push it past 2x.
	 * 0x020000ff -> 0x00ff >> 8 = 0, no target at all: rejected, although
	 * 255/256 would sit within 2x of 0x03000001 = 1.
	 * 0x01003456 -> 0x3456 >> 16 = 0: rejected.
	 */
	expect(nbits_vs(&r, &seed, 0x03000080, 0x02008000) == SV2_TIP_OK,
	       "a 2 byte compact size decodes to its shifted mantissa");
	expect(nbits_vs(&r, &seed, 0x03000040, 0x020080ff) == SV2_TIP_OK,
	       "a 2 byte compact size drops the low mantissa byte");
	expect(nbits_vs(&r, &seed, 0x03000001, 0x020000ff) == SV2_TIP_NBITS,
	       "a 2 byte compact size that shifts to zero is rejected");
	expect(nbits_vs(&r, &seed, 0x03000001, 0x01003456) == SV2_TIP_NBITS,
	       "a 1 byte compact size that shifts to zero is rejected");
}

static void test_plausible(void)
{
	struct sv2_tip_ring r = {};
	uint32_t local_ntime = 1700000000;
	uint8_t h[32];

	expect(sv2_tip_plausible(&r, 0x1d00ffff, 1) == SV2_TIP_OK,
	       "with no local tip there is nothing to contradict");

	mkhash(h, 20);
	sv2_tip_push(&r, h, 0x17033ec5, local_ntime);
	expect(sv2_tip_plausible(&r, 0x17033ec5, local_ntime + 60) == SV2_TIP_OK,
	       "the same nbits and a nearby ntime is plausible");
	expect(sv2_tip_plausible(&r, 0x17034700, local_ntime + 60) == SV2_TIP_OK,
	       "per-block BCH ASERT upward target step is plausible");
	expect(sv2_tip_plausible(&r, 0x17033600, local_ntime + 60) == SV2_TIP_OK,
	       "per-block BCH ASERT downward target step is plausible");
	expect(sv2_tip_plausible(&r, 0x17067d8a, local_ntime + 60) == SV2_TIP_OK,
	       "exact 2x target increase is within the plausibility factor");
	expect(sv2_tip_plausible(&r, 0x17067d8b, local_ntime + 60) == SV2_TIP_NBITS,
	       "just past 2x target increase is rejected");
	expect(sv2_tip_plausible(&r, 0x17019f62, local_ntime + 60) == SV2_TIP_NBITS,
	       "just past 2x target decrease is rejected");
	expect(sv2_tip_plausible(&r, 0x1d00ffff, local_ntime) == SV2_TIP_NBITS,
	       "different difficulty bits are not the same chain");
	expect(sv2_tip_plausible(&r, 0, local_ntime) == SV2_TIP_NBITS,
	       "zero nbits is rejected");
	expect(sv2_tip_plausible(&r, 0x17833ec5, local_ntime) == SV2_TIP_NBITS,
	       "negative compact nbits is rejected");
	expect(sv2_tip_plausible(&r, 0x17000000, local_ntime) == SV2_TIP_NBITS,
	       "zero-mantissa nbits is rejected");
	expect(sv2_tip_plausible(&r, 0x23010000, local_ntime) == SV2_TIP_NBITS,
	       "oversized compact exponent is rejected");
	expect(sv2_tip_plausible(&r, 0x17033ec5,
				 local_ntime + SV2_TIP_NTIME_SKEW_SECS + 1) ==
	       SV2_TIP_NTIME_AHEAD, "an ntime hours ahead is rejected");
	expect(sv2_tip_plausible(&r, 0x17033ec5,
				 local_ntime - SV2_TIP_NTIME_SKEW_SECS - 1) ==
	       SV2_TIP_NTIME_BEHIND, "an ntime hours behind is rejected");
	/* Neither comparison may wrap: a tip near the u32 ceiling is legal. */
	mkhash(h, 21);
	sv2_tip_push(&r, h, 0x17033ec5, 0xfffffff0);
	expect(sv2_tip_plausible(&r, 0x17033ec5, 0xffffffff) == SV2_TIP_OK,
	       "timestamps near the u32 ceiling do not overflow");
	expect(sv2_tip_plausible(&r, 0x17033ec5, 1) == SV2_TIP_NTIME_BEHIND,
	       "and a wrapped-looking ntime is still rejected");

	/* Compact exponent-byte rollovers (0x177fffff <-> 0x18008000) differ by < 1 ppm. */
	mkhash(h, 22);
	sv2_tip_push(&r, h, 0x177fffff, local_ntime);
	expect(sv2_tip_plausible(&r, 0x18008000, local_ntime) == SV2_TIP_OK,
	       "exponent-byte upward rollover stays plausible");
	mkhash(h, 23);
	sv2_tip_push(&r, h, 0x18008000, local_ntime);
	expect(sv2_tip_plausible(&r, 0x177fffff, local_ntime) == SV2_TIP_OK,
	       "exponent-byte downward rollover stays plausible");

	test_nbits_bounds();
}

static void test_strings(void)
{
	/* Log lines carry these; a missing case would print "unknown" forever. */
	expect(!strcmp(sv2_tip_rel_str(SV2_TIP_SAME), "our tip"), "rel string");
	expect(!strcmp(sv2_tip_reject_str(SV2_TIP_OK), "plausible"), "reject string");
	expect(!strcmp(sv2_work_src_str(SV2_WS_LOCAL_JD), "LOCAL_JD"), "work source string");
	expect(!strcmp(sv2_work_src_str(SV2_WS_BRIDGE), "POOL_BRIDGE"), "bridge string");
}

int main(void)
{
	test_ring();
	test_relation();
	test_plausible();
	test_strings();

	if (failures) {
		fprintf(stderr, "%d work-source arbiter test(s) failed\n", failures);
		return 1;
	}
	printf("sv2_bridge: all tests passed\n");
	return 0;
}
