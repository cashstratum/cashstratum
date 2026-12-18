/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 *
 * The forward ntime window (src/ntime_window.h) shared by the Stratum V1 and
 * V2 share and block checks. Without a node maxtime the window is a fixed
 * roll of 600 s; with one, maxtime is the limit however far it reaches, and an
 * unrolled share is always accepted. A found block is submitted inside either
 * the wider 7000 s solve roll or maxtime, whichever reaches further.
 */
#include "config.h"

#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>

#include "ntime_window.h"

static int fails;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		fails++; \
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fputc('\n', stderr); \
	} \
} while (0)

#define IN(ntime, base, maxtime, fixed) \
	CHECK(ntime_in_window(ntime, base, maxtime, fixed), \
	      "ntime %u base %u maxtime %u fixed %d should be in the window", \
	      (unsigned)(ntime), (unsigned)(base), (unsigned)(maxtime), (int)(fixed))
#define OUT(ntime, base, maxtime, fixed) \
	CHECK(!ntime_in_window(ntime, base, maxtime, fixed), \
	      "ntime %u base %u maxtime %u fixed %d should be out of the window", \
	      (unsigned)(ntime), (unsigned)(base), (unsigned)(maxtime), (int)(fixed))

int main(void)
{
	const uint32_t base = 1791273600;

	CHECK(NTIME_ROLL_MAX == 600, "fixed roll changed to %d", NTIME_ROLL_MAX);

	/* No maxtime: exactly the fixed roll */
	IN(base, base, 0, false);
	IN(base + 1, base, 0, false);
	IN(base + 600, base, 0, false);
	OUT(base + 601, base, 0, false);
	OUT(base + 7000, base, 0, false);
	OUT(base - 1, base, 0, false);
	OUT(0, base, 0, false);
	/* Measured as a difference, so a base near the end cannot wrap */
	IN(UINT32_MAX, UINT32_MAX - 10, 0, false);
	OUT(UINT32_MAX - 11, UINT32_MAX - 10, 0, false);

	/* maxtime inside the fixed roll caps it, inclusively */
	IN(base, base, base + 300, false);
	IN(base + 300, base, base + 300, false);
	OUT(base + 301, base, base + 300, false);
	OUT(base + 600, base, base + 300, false);
	OUT(base - 1, base, base + 300, false);

	/* maxtime beyond the fixed roll is the node's limit and is honoured */
	IN(base + 601, base, base + 720, false);
	IN(base + 720, base, base + 720, false);
	OUT(base + 721, base, base + 720, false);
	IN(base + 7200, base, base + 7200, false);
	OUT(base + 7201, base, base + 7200, false);
	OUT(base - 1, base, base + 7200, false);

	/* maxtime at or below base: only the unrolled job time */
	IN(base, base, base, false);
	OUT(base + 1, base, base, false);
	IN(base, base, base - 60, false);
	OUT(base + 1, base, base - 60, false);

	/* No roll allowed by the node, which counts only with a maxtime */
	IN(base, base, 0, true);
	IN(base + 600, base, 0, true);
	OUT(base + 601, base, 0, true);
	OUT(base - 1, base, 0, true);
	IN(base, base, base + 720, true);
	OUT(base + 1, base, base + 720, true);

	/* A found block: NTIME_SOLVE_MAX or maxtime, whichever reaches further */
	CHECK(NTIME_SOLVE_MAX == 7000, "solve roll changed to %d", NTIME_SOLVE_MAX);
	CHECK(ntime_solve_in_window(base + 601, base, 0),
	      "a block past the credit roll is still submitted");
	CHECK(ntime_solve_in_window(base + 7000, base, 0), "solve at the solve roll");
	CHECK(!ntime_solve_in_window(base + 7001, base, 0), "solve past the solve roll");
	CHECK(!ntime_solve_in_window(base - 1, base, 0), "solve before the job time");
	CHECK(ntime_solve_in_window(base + 7000, base, base + 300),
	      "a near maxtime never refuses a block inside the solve roll");
	CHECK(!ntime_solve_in_window(base + 7001, base, base + 300), "nor widens it");
	CHECK(ntime_solve_in_window(base + 7200, base, base + 7200), "solve at a far maxtime");
	CHECK(!ntime_solve_in_window(base + 7201, base, base + 7200), "solve past a far maxtime");

	/* The effective maxtime: none without the job's own, else the later */
	CHECK(ntime_effective_max(0, 0) == 0, "no maxtime anywhere");
	CHECK(ntime_effective_max(0, base + 900) == 0,
	      "a job without maxtime keeps the fixed roll");
	CHECK(ntime_effective_max(base + 720, 0) == base + 720, "job maxtime alone");
	CHECK(ntime_effective_max(base + 720, base + 900) == base + 900,
	      "a later node maxtime extends an older job");
	CHECK(ntime_effective_max(base + 900, base + 720) == base + 900,
	      "an earlier node maxtime never shrinks a job's own");

	if (fails) {
		fprintf(stderr, "ntime_window: %d failure(s)\n", fails);
		return 1;
	}
	puts("ntime_window: fixed roll, maxtime cap, fixed time and solve window all OK");
	return 0;
}
