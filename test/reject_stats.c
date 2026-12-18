/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 *
 * Reproduce huge rejected-difficulty batches and totals without a live miner,
 * and cap rejects at the highest assigned difficulty met by an accepted share.
 * The pool counter and the per-worker/per-user counters must credit the same
 * capped difficulty.
 */
#include "config.h"
#include <assert.h>
#include <math.h>
#include <stdio.h>

#include "../src/stratifier.c"

/* The daemon defines this in ckpool.c, which this test does not link. */
ckpool_t ckpool;

/* The SV2 share path links add_submit(), which can announce a new difficulty
 * through the message queue and the JSON encoder. No reject gets that far, so
 * these stand-ins abort rather than pretend to send. */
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

#ifdef HAVE_SV2
double sv2_strat_set_instance_diff(int64_t instance_id, double diff)
{
	(void)instance_id; (void)diff;
	abort();
}
#endif

static void test_client_rejects(void)
{
	stratum_instance_t client = {0}, other = {0}, highdiff = {0}, sv2 = {0};
	worker_instance_t worker = {0};
	pool_stats_t stats = {0};
	int i;

	client.start_diff = 1024;
	client.worker_instance = &worker;
	client.diff = client.suggest_diff = 1000000000000000000LL;
	for (i = 0; i < 20; i++)
		account_client_share(&stats, &client, client.diff, false);
	assert(stats.unaccounted_rejects == 20 * 1024);
	assert(!client.max_accepted_diff);
	assert(!stats.unaccounted_shares && !stats.unaccounted_diff_shares);

	/* A timestamp set by stale work must not unlock suggested difficulty. */
	client.first_share.tv_sec = 1;
	account_client_share(&stats, &client, client.diff, false);
	assert(stats.unaccounted_rejects == 21 * 1024);
	assert(!client.max_accepted_diff);

	/* Accept normal work, then suggest an enormous diff and submit rejects. */
	client.diff = 4096;
	account_client_share(&stats, &client, client.diff, true);
	assert(client.max_accepted_diff == 4096);
	assert(stats.unaccounted_shares == 1 && stats.unaccounted_diff_shares == 4096);
	client.diff = client.suggest_diff = 1000000000000000000LL;
	for (i = 0; i < 20; i++)
		account_client_share(&stats, &client, client.diff, false);
	assert(stats.unaccounted_rejects == 21 * 1024 + 20 * 4096);
	assert(client.max_accepted_diff == 4096);

	/* A lucky high PoW diff does not prove the higher assigned difficulty. */
	client.best_diff = 1e18;
	account_client_share(&stats, &client, client.diff, false);
	assert(stats.unaccounted_rejects == 21 * 1024 + 21 * 4096);

	/* Lower job difficulty is counted as-is, including old-diff submissions. */
	stats.unaccounted_rejects = 0;
	account_client_share(&stats, &client, 512, false);
	assert(stats.unaccounted_rejects == 512);

	/* Only acceptance at a higher assigned diff raises the cap. */
	account_client_share(&stats, &client, 8192, true);
	assert(client.max_accepted_diff == 8192);
	assert(stats.unaccounted_shares == 2 && stats.unaccounted_diff_shares == 12288);
	account_client_share(&stats, &client, 1e18, false);
	assert(stats.unaccounted_rejects == 512 + 8192);
	account_client_share(&stats, &client, 256, true);
	assert(client.max_accepted_diff == 8192);
	assert(stats.unaccounted_shares == 3 && stats.unaccounted_diff_shares == 12544);

	/* Pool stats resets must not erase this connection's accepted history. */
	memset(&stats, 0, sizeof(stats));
	account_client_share(&stats, &client, 16384, false);
	assert(stats.unaccounted_rejects == 8192);

	/* Another connection, even for the same worker, starts unproven. */
	other.start_diff = 1024;
	other.worker_instance = &worker;
	account_client_share(&stats, &other, 1e18, false);
	assert(stats.unaccounted_rejects == 8192 + 1024);
	assert(!other.max_accepted_diff);
	account_client_share(&stats, &other, 256, true);
	account_client_share(&stats, &other, 1e18, false);
	assert(stats.unaccounted_rejects == 8192 + 1024 + 256);

	/* Preserve each port's initial difficulty, not just global startdiff. */
	highdiff.start_diff = 1000000;
	stats.unaccounted_rejects = 0;
	account_client_share(&stats, &highdiff, 1e18, false);
	assert(stats.unaccounted_rejects == 1000000);

	/* SV2 negotiated difficulty obeys the same cap, including after a share. */
	sv2.start_diff = 1024;
	sv2.sv2 = true;
	sv2.diff = 1000000000000000LL;
	stats.unaccounted_rejects = 0;
	account_client_share(&stats, &sv2, sv2.diff, false);
	assert(stats.unaccounted_rejects == 1024);
	account_client_share(&stats, &sv2, 2048, true);
	account_client_share(&stats, &sv2, sv2.diff, false);
	assert(stats.unaccounted_rejects == 1024 + 2048);

	/* Even a client that has proved enormous difficulty cannot overflow. */
	account_client_share(&stats, &client, 1e18, true);
	for (i = 0; i < 20; i++)
		account_client_share(&stats, &client, 1e18, false);
	assert(stats.unaccounted_rejects == INT64_MAX);
}

/* The per-worker and per-user counters credit exactly what the pool counter
 * does, including rejects that never reach the pool counter. */
static void test_entity_rejects(void)
{
	stratum_instance_t client = {0}, anon = {0};
	worker_instance_t worker = {0};
	user_instance_t user = {0};
	pool_stats_t stats = {0};
	int i;

	client.start_diff = 1024;
	client.worker_instance = &worker;
	client.user_instance = &user;
	client.diff = 1000000000000000000LL;

	/* Unproven connection: credited at start_diff for both counters. */
	for (i = 0; i < 20; i++) {
		account_client_share(&stats, &client, client.diff, false);
		account_reject(&client, client.diff, RB_STALE, "Stale");
	}
	assert(stats.unaccounted_rejects == 20 * 1024);
	assert(worker.rstats.rejected == 20 * 1024);
	assert(user.rstats.rejected == 20 * 1024);
	assert(worker.rstats.count == 20 && user.rstats.count == 20);
	assert(worker.rstats.buckets[RB_STALE] == 20);

	/* An early reject never reaches the pool counter but is still capped. */
	account_reject(&client, client.diff, RB_MALFORMED, "Invalid nonce");
	assert(stats.unaccounted_rejects == 20 * 1024);
	assert(worker.rstats.rejected == 21 * 1024);
	assert(user.rstats.rejected == 21 * 1024);
	assert(worker.rstats.buckets[RB_MALFORMED] == 1);

	/* Accepted work raises the cap for both counters alike. */
	account_client_share(&stats, &client, 4096, true);
	stats.unaccounted_rejects = 0;
	worker.rstats.rejected = user.rstats.rejected = 0;
	account_client_share(&stats, &client, client.diff, false);
	account_reject(&client, client.diff, RB_LOWDIFF, "Above target");
	assert(stats.unaccounted_rejects == 4096);
	assert(worker.rstats.rejected == 4096 && user.rstats.rejected == 4096);

	/* Lower job difficulty is credited as-is. */
	account_reject(&client, 512, RB_STALE, "Stale");
	assert(worker.rstats.rejected == 4096 + 512);

	/* Per-entity totals saturate rather than overflow. */
	account_client_share(&stats, &client, 1e18, true);
	for (i = 0; i < 20; i++)
		account_reject(&client, 1e18, RB_STALE, "Stale");
	assert(worker.rstats.rejected == INT64_MAX);
	assert(user.rstats.rejected == INT64_MAX);

	/* A client with no worker or user is counted on neither. */
	anon.start_diff = 1024;
	account_reject(&anon, 1e18, RB_WORKER, "Worker mismatch");
	assert(credited_reject_diff(&anon, 1e18) == 1024);
}

/* A block-solving share (sdiff >= network_diff) updates best_ever on user and
 * worker, but must not overwrite current-round best_diff on client, worker,
 * user, or pool stats after block_solve() has reset them to zero. */
static void test_best_diff_block_solve_guard(void)
{
	sdata_t sdata = {0};
	workbase_t wb = {0};
	user_instance_t user = {0};
	worker_instance_t worker = {0};
	stratum_instance_t client = {0};

	mutex_init(&sdata.stats_lock);
	wb.network_diff = 1000.0;
	sdata.current_workbase = &wb;
	client.user_instance = &user;
	client.worker_instance = &worker;

	/* Normal sub-block share updates all current-round best_diff and best_ever. */
	record_best_diff(&sdata, &user, &worker, 500.0, &client, NULL, NULL);
	assert(client.best_diff == 500.0);
	assert(user.best_ever == 500.0 && worker.best_ever == 500.0);
	assert(user.best_diff == 500.0 && worker.best_diff == 500.0);
	assert(sdata.stats.best_diff == 500.0);

	/* Simulate block_solve() resetting current-round best_diff to zero, followed
	 * immediately by the caller invoking check_best_diff() with the winning share. */
	reset_pool_bestshares(&sdata);
	client.best_diff = user.best_diff = worker.best_diff = 0.0;
	record_best_diff(&sdata, &user, &worker, 2500.0, &client, NULL, NULL);
	assert(user.best_ever == 2500.0 && worker.best_ever == 2500.0);
	assert(client.best_diff == 0.0);
	assert(user.best_diff == 0.0 && worker.best_diff == 0.0);
	assert(sdata.stats.best_diff == 0.0);

	/* Subsequent normal share in the new round records cleanly. */
	record_best_diff(&sdata, &user, &worker, 120.0, &client, NULL, NULL);
	assert(user.best_ever == 2500.0 && worker.best_ever == 2500.0);
	assert(client.best_diff == 120.0);
	assert(user.best_diff == 120.0 && worker.best_diff == 120.0);
	assert(sdata.stats.best_diff == 120.0);
}

/* The share and solve ntime check on a workbase: 600 s past the workbase time
 * without a node maxtime, maxtime when stated however far it reaches, extended
 * by a newer template's maxtime, and no roll at all when the node fixes the
 * time. */
static void test_wb_ntime_window(void)
{
	sdata_t sdata = {0};
	workbase_t wb = {0};
	const uint32_t base = 1791273600;

	wb.ntime32 = base;

	/* No maxtime from the node: workbase time + 600 */
	assert(NTIME_ROLL_MAX == 600);
	assert(wb_ntime_ok(&sdata, &wb, base));
	assert(wb_ntime_ok(&sdata, &wb, base + 600));
	assert(!wb_ntime_ok(&sdata, &wb, base + 601));
	assert(!wb_ntime_ok(&sdata, &wb, base + 7000));
	assert(!wb_ntime_ok(&sdata, &wb, base - 1));
	/* Another workbase's maxtime alone does not change one without */
	sdata.node_maxtime = base + 7200;
	assert(wb_ntime_ok(&sdata, &wb, base + 600));
	assert(!wb_ntime_ok(&sdata, &wb, base + 601));

	/* The node's future limit: nothing past maxtime */
	sdata.node_maxtime = 0;
	wb.maxtime = base + 300;
	assert(wb_ntime_ok(&sdata, &wb, base));
	assert(wb_ntime_ok(&sdata, &wb, base + 300));
	assert(!wb_ntime_ok(&sdata, &wb, base + 301));
	assert(!wb_ntime_ok(&sdata, &wb, base + 600));

	/* A maxtime past the fallback is honoured as the node's limit */
	wb.maxtime = base + 720;
	assert(wb_ntime_ok(&sdata, &wb, base + 601));
	assert(wb_ntime_ok(&sdata, &wb, base + 720));
	assert(!wb_ntime_ok(&sdata, &wb, base + 721));

	/* A newer template's maxtime applies to this older workbase too */
	sdata.node_maxtime = base + 750;
	assert(wb_ntime_ok(&sdata, &wb, base + 750));
	assert(!wb_ntime_ok(&sdata, &wb, base + 751));
	/* but an older one never narrows it */
	sdata.node_maxtime = base + 500;
	assert(wb_ntime_ok(&sdata, &wb, base + 720));
	assert(!wb_ntime_ok(&sdata, &wb, base + 721));

	/* Today's two hour limit, if a node stated it */
	sdata.node_maxtime = 0;
	wb.maxtime = base + 7200;
	assert(wb_ntime_ok(&sdata, &wb, base + 7200));
	assert(!wb_ntime_ok(&sdata, &wb, base + 7201));

	/* "time" missing from mutable with a maxtime: the template time only */
	wb.maxtime = base + 720;
	wb.time_fixed = true;
	assert(wb_ntime_ok(&sdata, &wb, base));
	assert(!wb_ntime_ok(&sdata, &wb, base + 1));
	/* without one it changes nothing */
	wb.maxtime = 0;
	assert(wb_ntime_ok(&sdata, &wb, base + 600));
	assert(!wb_ntime_ok(&sdata, &wb, base + 601));
}

/* Submitting a found block: inside 7000 s or the node's maxtime, whichever
 * reaches further, whatever mutable says. That is wider than the 600 s credit
 * window: a block past it is still submitted. */
static void test_solve_ntime_window(void)
{
	sdata_t sdata = {0};
	workbase_t wb = {0};
	const uint32_t base = 1791273600;

	wb.ntime32 = base;
	assert(solve_ntime_ok(&sdata, &wb, base));
	assert(solve_ntime_ok(&sdata, &wb, base + 601));
	assert(!wb_ntime_ok(&sdata, &wb, base + 601));
	assert(solve_ntime_ok(&sdata, &wb, base + 7000));
	assert(!solve_ntime_ok(&sdata, &wb, base + 7001));
	assert(!solve_ntime_ok(&sdata, &wb, base - 1));

	wb.maxtime = base + 300;
	wb.time_fixed = true;
	assert(solve_ntime_ok(&sdata, &wb, base + 301));
	assert(solve_ntime_ok(&sdata, &wb, base + 7000));
	assert(!solve_ntime_ok(&sdata, &wb, base + 7001));

	wb.maxtime = base + 7100;
	assert(solve_ntime_ok(&sdata, &wb, base + 7100));
	assert(!solve_ntime_ok(&sdata, &wb, base + 7101));
	/* a newer template's maxtime reaches further */
	sdata.node_maxtime = base + 7150;
	assert(solve_ntime_ok(&sdata, &wb, base + 7150));
	assert(!solve_ntime_ok(&sdata, &wb, base + 7151));
}

#ifdef HAVE_SV2
static void test_queued_custom_tip(void)
{
	sdata_t sdata = {0};
	workbase_t wb = {0};
	int64_t queued_job = 100;

	cklock_init(&sdata.workbase_lock);
	sdata.current_workbase = &wb;
	sdata.blockchange_id = wb.id = queued_job;
	assert(sv2_custom_job_current(&sdata, queued_job));
	/* A fee update while queued preserves validity. A new tip does not. */
	wb.id++;
	assert(sv2_custom_job_current(&sdata, queued_job));
	sdata.blockchange_id = ++wb.id;
	assert(!sv2_custom_job_current(&sdata, queued_job));
	assert(sv2_custom_job_current(&sdata, wb.id));
	assert(!sv2_custom_job_current(&sdata, 0));
	assert(!sv2_custom_job_current(&sdata, wb.id + 1));
	sdata.current_workbase = NULL;
	assert(!sv2_custom_job_current(&sdata, wb.id));
	cklock_destroy(&sdata.workbase_lock);
}

/* A custom job share from before the current tip is counted as a stale
 * reject at its job difficulty, like every other SV2 reject. */
static void test_sv2_stale_custom_reject(void)
{
	sdata_t sdata = {0}, *saved = ckpool.sdata;
	workbase_t wb = {0};
	worker_instance_t worker = {0};
	user_instance_t user = {0};
	stratum_instance_t client = {0};
	unsigned char hash[32] = {0};
	char errbuf[64];

	cklock_init(&sdata.workbase_lock);
	cklock_init(&sdata.instance_lock);
	sdata.current_workbase = &wb;
	sdata.blockchange_id = wb.id = 10;
	client.id = 7;
	client.authorised = true;
	client.worker_instance = &worker;
	client.user_instance = &user;
	client.start_diff = 1024;
	client.max_accepted_diff = 4096;
	client.diff = 2048;
	HASH_ADD_I64(sdata.stratum_instances, id, &client);
	ckpool.sdata = &sdata;

	assert(!stratifier_sv2_account_share(7, 9, hash, 1e9, 512, errbuf, sizeof(errbuf), NULL, NULL));
	assert(!strcmp(errbuf, "stale-share"));
	assert(worker.rstats.buckets[RB_STALE] == 1 && user.rstats.buckets[RB_STALE] == 1);
	/* Credited at the job's difficulty, not the connection's current one */
	assert(worker.rstats.rejected == 512 && user.rstats.rejected == 512);
	assert(!client.ref && !worker.shares && !client.best_diff);

	/* An unauthorised worker is rejected as that, stale or not */
	client.authorised = false;
	assert(!stratifier_sv2_account_share(7, 9, hash, 1e9, 512, errbuf, sizeof(errbuf), NULL, NULL));
	assert(!strcmp(errbuf, "unauthorized-worker"));
	assert(worker.rstats.buckets[RB_STALE] == 1 && worker.rstats.buckets[RB_WORKER] == 1);
	assert(!client.ref);

	HASH_DEL(sdata.stratum_instances, &client);
	ckpool.sdata = saved;
	cklock_destroy(&sdata.instance_lock);
	cklock_destroy(&sdata.workbase_lock);
}

/* A share whose extension 0x0002 user_identity names a worker is credited to
 * "<user>.<name>" under the channel's own user, while the channel's worker
 * and difficulty are left as they were. A share short of the job difficulty
 * names no worker into existence. */
static void test_sv2_named_worker_share(void)
{
	sdata_t sdata = {0}, *saved = ckpool.sdata;
	workbase_t wb = {0};
	worker_instance_t worker = {0}, *named;
	user_instance_t user = {0};
	stratum_instance_t client = {0};
	unsigned char hash[32] = {1}, hash2[32] = {2};
	char errbuf[64];

	cklock_init(&sdata.workbase_lock);
	cklock_init(&sdata.instance_lock);
	mutex_init(&sdata.share_lock);
	mutex_init(&sdata.uastats_lock);
	sdata.current_workbase = &wb;
	sdata.blockchange_id = wb.id = 10;
	wb.diff = wb.network_diff = 1e15;
	/* Above any share here, so no best-diff bookkeeping */
	sdata.stats.best_diff = 1000000000000LL;
	snprintf(user.username, sizeof(user.username), "bchreg:qminer");
	worker.workername = "bchreg:qminer.proxy";
	worker.user_instance = &user;
	client.id = 7;
	client.sdata = &sdata;
	client.authorised = true;
	client.worker_instance = &worker;
	client.user_instance = &user;
	client.diff = client.start_diff = 512;
	client.best_diff = 1e12;
	HASH_ADD_I64(sdata.stratum_instances, id, &client);
	ckpool.sdata = &sdata;

	assert(stratifier_sv2_account_share(7, 10, hash, 1e9, 512, errbuf, sizeof(errbuf),
					    NULL, "rig7"));
	named = user.worker_instances;
	assert(named && !named->next && named != &worker);
	assert(!strcmp(named->workername, "bchreg:qminer.rig7") && named->user_instance == &user);
	assert(named->shares == 512 && named->dsps1 > 0 && named->last_share.tv_sec);
	/* Its first share's best diff is the new worker's, not the channel's */
	assert(named->best_diff == 1e9 && named->best_ever == 1e9);
	assert(!worker.best_diff && !worker.best_ever);
	assert(!worker.shares && !worker.dsps1 && user.shares == 512);
	assert(client.diff == 512 && client.dsps1 > 0 && !client.ref);

	/* Short of the job difficulty: rejected, and no worker is made */
	assert(!stratifier_sv2_account_share(7, 10, hash2, 100, 512, errbuf, sizeof(errbuf),
					     NULL, "rig8"));
	assert(!strcmp(errbuf, "difficulty-too-low"));
	assert(user.worker_instances == named && !named->next);

	/* The accepted share again under a new name: a duplicate, and no worker
	 * is made for a share that was not accepted */
	assert(!stratifier_sv2_account_share(7, 10, hash, 1e9, 512, errbuf, sizeof(errbuf),
					     NULL, "rig9"));
	assert(!strcmp(errbuf, "duplicate-share"));
	assert(user.worker_instances == named && !named->next && client.sv2_nnamed == 1);

	HASH_DEL(sdata.stratum_instances, &client);
	free(client.sv2_named);
	ckpool.sdata = saved;
	cklock_destroy(&sdata.instance_lock);
	cklock_destroy(&sdata.workbase_lock);
}

/* An SV2 channel in a solo pool never gets work paying the pool's own coinb2:
 * not without a session, not for a session that has gone, and not for a user
 * whose own coinb2 doesn't exist. A pool shares its coinb2 with everyone. */
static void test_sv2_solo_coinb2(void)
{
	sdata_t sdata = {0}, *saved = ckpool.sdata;
	uchar coinb1[4] = {1, 2, 3, 4}, coinb2[4] = {5, 6, 7, 8};
	bool saved_solo = ckpool.btcsolo;
	stratum_instance_t client = {0};
	user_instance_t user = {0};
	struct sv2_work_snap snap;
	workbase_t wb = {0};

	cklock_init(&sdata.workbase_lock);
	cklock_init(&sdata.instance_lock);
	wb.id = 10;
	wb.coinb1bin = coinb1;
	wb.coinb1len = sizeof(coinb1);
	wb.coinb2bin = coinb2;
	wb.coinb2len = sizeof(coinb2);
	wb.enonce1varlen = 8;
	wb.enonce2varlen = 8;
	sdata.current_workbase = &wb;
	client.id = 7;
	client.user_instance = &user;
	HASH_ADD_I64(sdata.stratum_instances, id, &client);
	ckpool.sdata = &sdata;

	/* Pool mode: the pool's coinb2 serves with or without a session */
	ckpool.btcsolo = false;
	assert(stratifier_sv2_snapshot_work(&snap, 0));
	assert(snap.coinb2len == 4 && !memcmp(snap.coinb2, coinb2, 4));
	assert(stratifier_sv2_snapshot_work(&snap, 7));
	assert(snap.coinb2len == 4 && !memcmp(snap.coinb2, coinb2, 4));
	assert(!stratifier_sv2_snapshot_work(&snap, 8));

	ckpool.btcsolo = true;
	/* No session */
	assert(!stratifier_sv2_snapshot_work(&snap, 0));
	/* A user without its own coinb2 for this workbase */
	assert(!stratifier_sv2_snapshot_work(&snap, 7));
	/* A session that has gone */
	client.dropped = true;
	assert(!stratifier_sv2_snapshot_work(&snap, 7));
	assert(!stratifier_sv2_snapshot_work(&snap, 8));
	assert(!wb.readcount);

	HASH_DEL(sdata.stratum_instances, &client);
	ckpool.btcsolo = saved_solo;
	ckpool.sdata = saved;
	cklock_destroy(&sdata.instance_lock);
	cklock_destroy(&sdata.workbase_lock);
}
#endif

int main(void)
{
	int64_t pending = 0, total = 0;
	int i;

	test_client_rejects();
	test_entity_rejects();
	test_best_diff_block_solve_guard();
	test_wb_ntime_window();
	test_solve_ntime_window();

#ifdef HAVE_SV2
	test_queued_custom_tip();
	test_sv2_stale_custom_reject();
	test_sv2_named_worker_share();
	test_sv2_solo_coinb2();
#endif
	assert(add_reject_diff(100, 42) == 142);
	assert(add_reject_diff(100, 42.5) == 142);
	assert(add_reject_diff(100, 0) == 100);
	assert(add_reject_diff(100, -1) == 100);
	assert(add_reject_diff(100, NAN) == 100);
	assert(add_reject_diff(100, INFINITY) == INT64_MAX);
	assert(add_reject_diff(0, 0x1p63) == INT64_MAX);
	assert(add_reject_diff(0, nextafter(0x1p63, 0)) == INT64_MAX - 1023);
	assert(add_reject_diff(INT64_MAX, 1) == INT64_MAX);
	assert(add_reject_diff(INT64_MAX - 1, 1) == INT64_MAX);
	assert(add_reject_diff(INT64_MAX - 1, 2) == INT64_MAX);
	assert(add_rejects(INT64_MAX - 1, 0) == INT64_MAX - 1);
	assert(add_rejects(0, INT64_MAX) == INT64_MAX);
	assert(add_rejects(INT64_MAX, INT64_MAX) == INT64_MAX);
	assert(add_rejects(0, -1) == 0);
	assert(add_rejects(INT64_MIN, 42) == 42);

	/* Many rejections within one stats interval. */
	for (i = 0; i < 20; i++)
		pending = add_reject_diff(pending, 1e18);
	assert(pending == INT64_MAX);

	/* The same submissions spread across stats intervals. */
	for (i = 0; i < 20; i++) {
		pending = add_reject_diff(0, 1e18);
		total = add_rejects(total, pending);
	}
	assert(total == INT64_MAX);
	assert(add_rejects(total, 0) == INT64_MAX);

	/* A block reset starts a fresh counter. */
	total = 0;
	assert(add_rejects(total, 42) == 42);
	puts("reject_stats: all OK");
	return 0;
}
