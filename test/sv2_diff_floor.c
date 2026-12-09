/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 *
 * SV2 channel difficulty floor. Shares on an SV2 channel are checked and
 * credited at the difficulty the channel advertised, so that difficulty must
 * never fall below the floor the stratifier gives the session: the pool
 * mindiff, raised to the highdiff floor on a highdiff port. The downstream's
 * max_target is applied after the floor. It can only make the target harder:
 * a max_target harder than the floor wins, and an easier one never pulls the
 * difficulty below the floor. A configured pool maxdiff caps the difficulty
 * ahead of the floor and wins over it, as in SV1.
 *
 * Covers channel opening (choose_channel_diff), the SetTarget builder every
 * later change goes through (push_set_target), and the vardiff entry point
 * (sv2_strat_set_instance_diff). Every result must be a whole number, since
 * vardiff only runs on shares whose job difficulty equals the client's.
 */
#include "config.h"
#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../src/sv2_strat.c"

ckpool_t ckpool;

static unsigned int set_targets;
static uint8_t last_set_target[32];
static uint32_t last_set_target_channel;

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

/* Records each SetTarget the channel sends. */
void connector_sv2_send_plain(int64_t __maybe_unused client_id, uint8_t *plain,
			      size_t plainlen)
{
	struct sv2_frame frame;
	struct sv2_set_target st;
	const uint8_t *p = plain + SV2_FRAME_HEADER_LEN;

	require(sv2_decode_header(plain, plainlen, &frame), "frame header");
	if (frame.msg_type == SV2_MSG_SET_TARGET) {
		require(sv2_decode_set_target(p, plainlen - SV2_FRAME_HEADER_LEN, &st),
			"decode SetTarget");
		memcpy(last_set_target, st.maximum_target, 32);
		last_set_target_channel = st.channel_id;
		set_targets++;
	}
	free(plain);
}

/* Reached only through the last channel ref, which these tests never drop. */
void sv2_jd_unpin_token(const uint8_t __maybe_unused *token, uint8_t __maybe_unused len)
{
	abort();
}

static bool whole(double diff)
{
	return isfinite(diff) && diff == floor(diff);
}

static void target_for(uint8_t target[32], double diff)
{
	target_from_diff(target, diff);
}

static void reset_pool(int64_t mindiff, int64_t startdiff, int64_t highdiff)
{
	memset(&ckpool, 0, sizeof(ckpool));
	ckpool.mindiff = mindiff;
	ckpool.startdiff = startdiff;
	ckpool.highdiff = highdiff;
}

static void test_open_easy_max_target(void)
{
	uint8_t max_target[32];
	double diff = 0;

	/* max_target at difficulty 1 is far easier than the pool mindiff. */
	reset_pool(1000, 42, 0);
	target_for(max_target, 1.0);
	choose_channel_diff(0.0f, max_target, 0.0, &diff);
	require(diff == 1000.0, "open: easy max_target clamped up to mindiff");
	require(whole(diff), "open: floored diff is whole");

	/* On a highdiff port the highdiff floor replaces a lower mindiff. */
	reset_pool(1000, 42, 50000);
	choose_channel_diff(0.0f, max_target, 50000.0, &diff);
	require(diff == 50000.0, "open: easy max_target clamped up to highdiff floor");
}

static void test_open_hard_max_target(void)
{
	uint8_t max_target[32];
	double diff = 0;

	/* A max_target harder than the floor sets the difficulty. */
	reset_pool(1000, 42, 0);
	target_for(max_target, 250000.0);
	choose_channel_diff(0.0f, max_target, 0.0, &diff);
	require(diff >= 250000.0 && diff < 250002.0, "open: hard max_target wins over mindiff");
	require(whole(diff), "open: max_target diff is whole");
}

static struct sv2_channel *new_channel(int64_t instance_id, double diff, double min_diff,
				       double max_target_diff)
{
	struct sv2_channel *ch = calloc(1, sizeof(*ch));

	require(ch != NULL, "alloc channel");
	ch->client_id = 7;
	ch->channel_id = 3;
	ch->instance_id = instance_id;
	ch->standard = true;
	ch->diff = diff;
	ch->min_diff = min_diff;
	target_for(ch->max_target, max_target_diff);
	ch->has_max_target = true;
	ch->refs = 1;
	mutex_init(&ch->publish_lock);
	return ch;
}

static void free_channel(struct sv2_channel *ch)
{
	mutex_destroy(&ch->publish_lock);
	free(ch);
}

/* The SetTarget on the wire must match the difficulty the channel records,
 * which is the difficulty its shares are credited at. */
static void require_wire_target(const struct sv2_channel *ch, const char *what)
{
	uint8_t want[32];

	target_from_diff(want, ch->advertised_diff);
	if (target_cmp_le(want, ch->max_target) > 0)
		memcpy(want, ch->max_target, 32);
	require(last_set_target_channel == ch->channel_id, what);
	require(!memcmp(last_set_target, want, 32), what);
}

static void test_set_target_below_floor(void)
{
	struct sv2_channel *ch;
	unsigned int before;

	/* A difficulty below mindiff with an easy max_target is raised. */
	reset_pool(1000, 42, 0);
	ch = new_channel(0, 10.0, 0.0, 1.0);
	before = set_targets;
	push_set_target(ch);
	require(set_targets == before + 1, "SetTarget sent");
	require(ch->diff == 1000.0 && ch->advertised_diff == 1000.0,
		"SetTarget: below-floor diff raised to mindiff");
	require(whole(ch->diff), "SetTarget: floored diff is whole");
	require_wire_target(ch, "SetTarget: wire target matches the floor");
	free_channel(ch);

	/* The channel's highdiff floor applies when above mindiff. */
	ch = new_channel(0, 10.0, 50000.0, 1.0);
	push_set_target(ch);
	require(ch->diff == 50000.0 && ch->advertised_diff == 50000.0,
		"SetTarget: below-floor diff raised to highdiff floor");
	require_wire_target(ch, "SetTarget: wire target matches the highdiff floor");
	free_channel(ch);

	/* A max_target harder than the floor still wins. */
	ch = new_channel(0, 10.0, 0.0, 250000.0);
	push_set_target(ch);
	require(ch->diff >= 250000.0 && ch->diff < 250002.0,
		"SetTarget: hard max_target wins over the floor");
	require(whole(ch->diff), "SetTarget: max_target diff is whole");
	require_wire_target(ch, "SetTarget: wire target honours max_target");
	free_channel(ch);

	/* A difficulty already above the floor is left alone. */
	ch = new_channel(0, 4096.0, 0.0, 1.0);
	push_set_target(ch);
	require(ch->diff == 4096.0, "SetTarget: diff above the floor unchanged");
	free_channel(ch);
}

static void test_vardiff_below_floor(void)
{
	struct sv2_channel *ch;
	double applied;

	/* Vardiff asks for less than the floor: the applied difficulty, which
	 * the stratifier adopts as the client's, is the floor. */
	reset_pool(1000, 42, 0);
	ch = new_channel(99, 4096.0, 0.0, 1.0);
	ensure_lock();
	HASH_ADD(inst_hh, sv2_instances, instance_id, sizeof(ch->instance_id), ch);
	applied = sv2_strat_set_instance_diff(99, 10.0);
	require(applied == 1000.0, "vardiff: below-floor diff applied at mindiff");
	require(ch->diff == 1000.0 && ch->advertised_diff == 1000.0,
		"vardiff: channel advertises the floor");
	require(ch->refs == 1, "vardiff: channel ref released");
	require_wire_target(ch, "vardiff: wire target matches the floor");

	/* Above the floor, vardiff's whole difficulty passes through. */
	applied = sv2_strat_set_instance_diff(99, 2048.0);
	require(applied == 2048.0 && ch->diff == 2048.0, "vardiff: diff above the floor kept");
	HASH_DELETE(inst_hh, sv2_instances, ch);
	free_channel(ch);
}

static void test_maxdiff_below_floor(void)
{
	struct sv2_channel *ch;
	uint8_t max_target[32];
	double diff = 0, applied;

	/* Open: maxdiff below mindiff wins, as in SV1. */
	reset_pool(1000, 42, 0);
	ckpool.maxdiff = 500;
	target_for(max_target, 1.0);
	choose_channel_diff(0.0f, max_target, 0.0, &diff);
	require(diff == 500.0, "open: maxdiff below mindiff wins");

	/* SetTarget: maxdiff below mindiff wins over the floor. */
	ch = new_channel(0, 10.0, 0.0, 1.0);
	push_set_target(ch);
	require(ch->diff == 500.0 && ch->advertised_diff == 500.0,
		"SetTarget: maxdiff below mindiff wins");
	require_wire_target(ch, "SetTarget: wire target matches maxdiff");
	free_channel(ch);

	/* SetTarget: maxdiff below the highdiff floor wins too. */
	ch = new_channel(0, 10.0, 50000.0, 1.0);
	push_set_target(ch);
	require(ch->diff == 500.0 && ch->advertised_diff == 500.0,
		"SetTarget: maxdiff below highdiff floor wins");
	require_wire_target(ch, "SetTarget: wire target matches maxdiff on highdiff");
	free_channel(ch);

	/* SetTarget: a diff above maxdiff is capped. */
	ch = new_channel(0, 4096.0, 0.0, 1.0);
	push_set_target(ch);
	require(ch->diff == 500.0, "SetTarget: diff above maxdiff capped");
	free_channel(ch);

	/* A max_target harder than maxdiff still makes the target harder. */
	ch = new_channel(0, 10.0, 0.0, 250000.0);
	push_set_target(ch);
	require(ch->diff >= 250000.0 && ch->diff < 250002.0,
		"SetTarget: hard max_target wins over maxdiff");
	require(whole(ch->diff), "SetTarget: max_target over maxdiff is whole");
	require_wire_target(ch, "SetTarget: wire target honours max_target over maxdiff");
	free_channel(ch);

	/* Vardiff: the applied difficulty equals maxdiff, from below and above. */
	ch = new_channel(98, 4096.0, 0.0, 1.0);
	ensure_lock();
	HASH_ADD(inst_hh, sv2_instances, instance_id, sizeof(ch->instance_id), ch);
	applied = sv2_strat_set_instance_diff(98, 10.0);
	require(applied == 500.0, "vardiff: maxdiff below mindiff applied");
	require(ch->diff == 500.0 && ch->advertised_diff == 500.0,
		"vardiff: channel advertises maxdiff");
	require(ch->refs == 1, "vardiff: channel ref released under maxdiff");
	require_wire_target(ch, "vardiff: wire target matches maxdiff");
	applied = sv2_strat_set_instance_diff(98, 2048.0);
	require(applied == 500.0 && ch->diff == 500.0, "vardiff: diff above maxdiff capped");
	HASH_DELETE(inst_hh, sv2_instances, ch);
	free_channel(ch);
}

int main(void)
{
	test_open_easy_max_target();
	test_open_hard_max_target();
	test_set_target_below_floor();
	test_vardiff_below_floor();
	test_maxdiff_below_floor();
	printf("sv2_diff_floor: all checks passed\n");
	return 0;
}
