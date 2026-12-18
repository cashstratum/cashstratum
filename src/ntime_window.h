/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 */

/*
 * The forward ntime window for crediting shares.
 *
 * A miner may roll ntime forward from the time in its job. The node rejects a
 * block stamped too far past its own clock ("time-too-new") and the reward is
 * lost, so the pool must not credit shares beyond that limit: that is what
 * keeps miners from rolling there.
 *
 * A node that knows its limit states it in getblocktemplate as "maxtime", an
 * absolute timestamp, and omits "time" from "mutable" when no roll is allowed
 * at all. When maxtime is present it is the limit, whatever its distance from
 * the job time. When it is absent the roll is capped at NTIME_ROLL_MAX past
 * the job time, which sits inside every future limit a node has enforced.
 *
 * A found block has a wider window of its own, NTIME_SOLVE_MAX past the job
 * time or maxtime, whichever reaches further: refusing a solved block can
 * never save its reward, the maxtime known here may be out of date, and a node
 * that states no maxtime may still accept it. NTIME_SOLVE_MAX sits inside the
 * two hour future limit nodes enforced before the May 2027 upgrade; past a
 * node's own limit it simply rejects the block, which costs nothing.
 */

#ifndef NTIME_WINDOW_H
#define NTIME_WINDOW_H

#include <stdbool.h>
#include <stdint.h>

/* Forward roll credited past the job time when the node states no maxtime. */
#define NTIME_ROLL_MAX	600

/* Forward roll a found block is still submitted with, past the job time. */
#define NTIME_SOLVE_MAX	7000

/* The node's limit to apply: the newest maxtime known for this node and the
 * job's own, whichever is later. maxtime is the node clock plus its future
 * limit when the template was made, and that limit only moves forward with
 * the clock, so a later template's maxtime is a valid bound for an older job
 * too and keeps an old job from being held to a limit the node has since
 * passed. 0 when the job came without one, which selects the fixed roll. */
static inline uint32_t ntime_effective_max(uint32_t job_maxtime, uint32_t node_maxtime)
{
	if (!job_maxtime)
		return 0;
	return node_maxtime > job_maxtime ? node_maxtime : job_maxtime;
}

/* The furthest roll past base that maxtime allows; 0 when it is at or below
 * base, so the unrolled job time itself is never refused: the job was built
 * at base, and refusing it would refuse every share on the job. */
static inline uint32_t ntime_max_roll(uint32_t base, uint32_t maxtime)
{
	return maxtime > base ? maxtime - base : 0;
}

/* True when a share with this ntime may be credited on a job whose time is
 * base.
 *
 * Never before base, measured as a difference so a base near the end of the
 * range cannot wrap. Without a maxtime, no more than NTIME_ROLL_MAX after
 * base. With one, no later than maxtime, even when that is further than
 * NTIME_ROLL_MAX; time_fixed then means the node allows no roll. Like the
 * rest of a node's limits, time_fixed only counts alongside a maxtime. */
static inline bool ntime_in_window(uint32_t ntime, uint32_t base, uint32_t maxtime,
				   bool time_fixed)
{
	uint32_t roll = (uint32_t)(ntime - base);

	if (!maxtime)
		return roll <= NTIME_ROLL_MAX;
	if (time_fixed)
		return roll == 0;
	return roll <= ntime_max_roll(base, maxtime);
}

/* True when a found block with this ntime is submitted: inside NTIME_SOLVE_MAX
 * or inside maxtime, whichever reaches further. */
static inline bool ntime_solve_in_window(uint32_t ntime, uint32_t base, uint32_t maxtime)
{
	uint32_t roll = (uint32_t)(ntime - base);
	uint32_t maxroll = ntime_max_roll(base, maxtime);

	return roll <= (maxroll > NTIME_SOLVE_MAX ? maxroll : NTIME_SOLVE_MAX);
}

#endif /* NTIME_WINDOW_H */
