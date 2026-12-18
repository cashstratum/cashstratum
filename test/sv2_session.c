/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 *
 * SV2 session teardown. An SV2 connection is dropped by the connector under
 * its own client id, which no stratifier session has: each mining channel is
 * a session with an id of its own. The reason the connection went for is
 * handed to stratifier_sv2_close_session() with each of those sessions, and
 * must be what the session's "Dropped client" line and its worker's
 * disconnect stats show, as they do for an SV1 client.
 *
 * Sessions are set up here as stratifier_sv2_open_session() leaves them, in
 * the instance table with a user and worker, and closed through the real
 * close and drop path in src/stratifier.c.
 *
 * Per-miner difficulty floors. An SV2 channel has no V1 subscribe or
 * authorise, so stratifier_sv2_miner_floor() finds the V1 floors from what it
 * does carry: the useragent_diff table against the SetupConnection strings
 * and mindiff_overrides against the worker name in user_identity, a useragent
 * match taking precedence, each clamped to [mindiff, maxdiff]. The session
 * keeps the channel's floor in suggest_diff, where vardiff floors it. A d=
 * request, taken from user_identity in place of the V1 password, replaces
 * either floor as apply_password_diff() does and pins the session.
 *
 * Named workers. A share whose extension 0x0002 user_identity TLV names a
 * worker is credited to "<user>.<name>" under the channel's own user, never
 * another user's, and creates no user. At most 64 names per channel and 1024
 * per user become workers; past either the channel's own worker is credited,
 * and the cap is logged once. Vardiff stays the channel's.
 */
#include "config.h"
#include <stdarg.h>
#include <stdio.h>

#include "../src/stratifier.c"

/* The daemon defines this in ckpool.c, which this test does not link. */
ckpool_t ckpool;

static void require(bool condition, const char *message)
{
	if (!condition) {
		fprintf(stderr, "FAIL: %s\n", message);
		exit(1);
	}
}

/* The last "Dropped" line logged */
static char dropped_line[512];
/* Cap notices for extension 0x0002 named workers */
static unsigned int channel_cap_logs, user_cap_logs;

void logmsg(int loglevel, const char *fmt, ...)
{
	char buf[512];
	va_list ap;

	(void)loglevel;
	va_start(ap, fmt);
	vsnprintf(buf, sizeof(buf), fmt, ap);
	va_end(ap);
	if (!strncmp(buf, "Dropped", 7))
		snprintf(dropped_line, sizeof(dropped_line), "%s", buf);
	if (strstr(buf, "named over 64 workers"))
		channel_cap_logs++;
	if (strstr(buf, "named over 1024 workers"))
		user_cap_logs++;
}

/* Linked in through unrelated paths, never reached by these tests. An SV2
 * session's difficulty goes out as a SetTarget, never as a V1 message. */
void yyjson_mut_doc_free(yyjson_mut_doc *doc)
{
	(void)doc;
	abort();
}

yyjson_mut_doc *_yyjson_mut_pack(const char *file, const char *func, const int line,
				 const char *types, const char *fmt, ...)
{
	(void)file; (void)func; (void)line; (void)types; (void)fmt;
	abort();
}

static int cleared_instances;

void sv2_strat_clear_instance(int64_t instance_id)
{
	(void)instance_id;
	cleared_instances++;
}

/* Vardiff on an SV2 session retargets its channel through here */
static unsigned int set_instance_calls;

double sv2_strat_set_instance_diff(int64_t instance_id, double diff)
{
	(void)instance_id;
	set_instance_calls++;
	return diff;
}

static sdata_t sdata;
static user_instance_t user;
static worker_instance_t worker;

static void reset_world(void)
{
	memset(&sdata, 0, sizeof(sdata));
	memset(&user, 0, sizeof(user));
	memset(&worker, 0, sizeof(worker));
	cklock_init(&sdata.instance_lock);
	cklock_init(&sdata.workbase_lock);
	ckpool.sdata = &sdata;
	snprintf(user.username, sizeof(user.username), "bchtest");
	worker.workername = "bchtest.rig1";
	worker.user_instance = &user;
	dropped_line[0] = '\0';
	cleared_instances = 0;
}

/* An authorised SV2 session, as stratifier_sv2_open_session() leaves one */
static stratum_instance_t *add_session(int64_t id)
{
	stratum_instance_t *client = ckzalloc(sizeof(*client));

	client->id = id;
	client->sv2 = true;
	client->subscribed = client->authorised = true;
	client->sdata = &sdata;
	client->user_instance = &user;
	client->worker_instance = &worker;
	client->workername = strdup(worker.workername);
	client->useragent = strdup("sv2");
	client->password = strdup("x");
	snprintf(client->identity, sizeof(client->identity), "sv2:%d:%d", 9, (int)id);
	snprintf(client->address, sizeof(client->address), "192.0.2.1");
	client->connect_time = time(NULL);
	HASH_ADD_I64(sdata.stratum_instances, id, client);
	DL_APPEND2(user.clients, client, user_prev, user_next);
	user.workers++;
	worker.instance_count++;
	sdata.stats.workers++;
	sdata.stats.users = 1;
	return client;
}

static bool session_gone(int64_t id)
{
	return !__instance_by_id(&sdata, id);
}

/* The connector's reason reaches the log line and the worker */
static void check_connector_reason(void)
{
	reset_world();
	add_session(101);
	stratifier_sv2_close_session(101, DR_SV2_PROTO);
	require(session_gone(101) && cleared_instances == 1, "session dropped and cleared");
	require(strstr(dropped_line, "Dropped client sv2:9:101") &&
		strstr(dropped_line, " reason=sv2_proto "),
		"Dropped line shows the connector's reason");
	require(worker.disconnects == 1, "worker counts the disconnect");
	require(worker.last_disconnect_reason &&
		!strcmp(worker.last_disconnect_reason, "sv2_proto"),
		"worker records the connector's reason");

	reset_world();
	add_session(102);
	stratifier_sv2_close_session(102, DR_SV2_ENCRYPT);
	require(strstr(dropped_line, " reason=sv2_encrypt ") &&
		!strcmp(worker.last_disconnect_reason, "sv2_encrypt"),
		"encryption failures show as sv2_encrypt");
}

/* Closing without a reason still shows "other", as before */
static void check_no_reason(void)
{
	reset_world();
	add_session(103);
	stratifier_sv2_close_session(103, DR_OTHER);
	require(session_gone(103), "session dropped");
	require(strstr(dropped_line, " reason=other ") &&
		!strcmp(worker.last_disconnect_reason, "other") && worker.disconnects == 1,
		"no reason is recorded as other");
}

/* A reason the stratifier recorded first wins over the connector's, as it
 * does for SV1, where the connector's confirmation of a drop the stratifier
 * asked for comes back with a reason too */
static void check_first_reason_wins(void)
{
	stratum_instance_t *client;

	reset_world();
	client = add_session(104);
	record_drop_reason(client, DR_INVALID_SHARES, 0);
	stratifier_sv2_close_session(104, DR_PEER_RESET);
	require(strstr(dropped_line, " reason=invalid_shares ") &&
		!strcmp(worker.last_disconnect_reason, "invalid_shares"),
		"the stratifier's own reason stays");
}

/* A dropall is a pool wide event, not a worker's disconnect */
static void check_dropall(void)
{
	reset_world();
	add_session(105);
	stratifier_sv2_close_session(105, DR_DROPALL);
	require(session_gone(105), "session dropped");
	require(!worker.disconnects && !strcmp(worker.last_disconnect_reason, "dropall"),
		"dropall recorded without counting a disconnect");
}

/* A session still in use is dropped once it is let go, still with the
 * connector's reason */
static void check_held_session(void)
{
	stratum_instance_t *client;

	reset_world();
	client = add_session(106);
	client->ref = 1;
	stratifier_sv2_close_session(106, DR_PEER_EOF);
	require(!session_gone(106) && client->dropped && !dropped_line[0],
		"held session waits for its last reference");
	dec_instance_ref(&sdata, client);
	require(session_gone(106) && strstr(dropped_line, " reason=peer_eof ") &&
		!strcmp(worker.last_disconnect_reason, "peer_eof"),
		"then drops with the connector's reason");
}

static mindiff_override_t ua_table[2], overrides[2];

/* The floor with no d= request, which never pins */
static int64_t miner_floor(const char *useragent, const char *user_identity)
{
	bool pinned = true;
	int64_t floor = stratifier_sv2_miner_floor(useragent, user_identity, 0, &pinned);

	require(!pinned, "no d= request, no pin");
	return floor;
}

static void reset_floors(void)
{
	ckpool.mindiff = 1;
	ckpool.maxdiff = 0;
	ckpool.useragent_diff_set = false;
	ckpool.useragent_diff = NULL;
	ckpool.useragent_diff_count = 0;
	ckpool.mindiff_overrides = NULL;
	ckpool.mindiff_overrides_count = 0;
}

static void check_useragent_floor(void)
{
	reset_floors();
	ua_table[0] = (mindiff_override_t){ "rentalco", 50000 };
	ckpool.useragent_diff = ua_table;
	ckpool.useragent_diff_count = 1;
	ckpool.useragent_diff_set = true;
	require(miner_floor("Bitmain S21 RentalCo-proxy/2.1 dev7", "addr.rig1") == 50000,
		"useragent_diff matches any SetupConnection string, case-insensitively");
	require(!miner_floor("Bitmain S21 fw dev7", "addr.rig1"),
		"no useragent match, no worker override: no floor");
	require(!miner_floor("", "addr.rig1"), "empty useragent matches nothing");

	/* The built-in table applies when the config has none */
	ckpool.useragent_diff_set = false;
	require(miner_floor("NiceHash/1.0", "addr.rig1") == 500000,
		"built-in nicehash floor");
	require(miner_floor("MRR-Hash/3", "addr") == 1000000,
		"built-in MiningRigRentals floor");
}

static void check_worker_floor(void)
{
	reset_floors();
	overrides[0] = (mindiff_override_t){ "s19", 8192 };
	ckpool.mindiff_overrides = overrides;
	ckpool.mindiff_overrides_count = 1;
	require(miner_floor("vendor", "addr.S19-07") == 8192,
		"worker-name override matches the worker part of user_identity");
	require(miner_floor("vendor", "bchs19addr_s19") == 8192,
		"'_' separates the worker part too");
	require(!miner_floor("vendor", "bchs19addr"),
		"the address part never matches");
	require(!miner_floor("vendor", "addr.plain"), "unmatched worker: no floor");

	/* A useragent match is a rental floor and skips the worker name */
	ua_table[0] = (mindiff_override_t){ "rentalco", 50000 };
	ckpool.useragent_diff = ua_table;
	ckpool.useragent_diff_count = 1;
	ckpool.useragent_diff_set = true;
	require(miner_floor("RentalCo", "addr.s19") == 50000,
		"useragent floor wins over a worker override");
}

static void check_floor_clamped(void)
{
	reset_floors();
	ckpool.mindiff = 1000;
	ckpool.maxdiff = 20000;
	ua_table[0] = (mindiff_override_t){ "rentalco", 50000 };
	ua_table[1] = (mindiff_override_t){ "tiny", 10 };
	ckpool.useragent_diff = ua_table;
	ckpool.useragent_diff_count = 2;
	ckpool.useragent_diff_set = true;
	require(miner_floor("RentalCo", "addr") == 20000, "capped at maxdiff");
	require(miner_floor("tiny", "addr") == 1000, "raised to mindiff");
	overrides[0] = (mindiff_override_t){ "big", 1 << 30 };
	ckpool.mindiff_overrides = overrides;
	ckpool.mindiff_overrides_count = 1;
	require(miner_floor("x", "addr.bigrig") == 20000,
		"worker override capped at maxdiff");
}

/* The session carries the channel's floor, and vardiff can bring it back
 * down to that floor but no lower */
static void check_session_floor(void)
{
	stratum_instance_t client;
	double drr;

	reset_floors();
	memset(&client, 0, sizeof(client));
	sv2_session_floor(&client, 0, false);
	require(!client.suggest_diff, "no floor leaves none");
	sv2_session_floor(&client, 4096, false);
	require(client.suggest_diff == 4096 && client.base_suggest_diff == 4096,
		"floor kept as the session's suggest_diff");

	/* A highdiff port's floor, set when the instance was added, is
	 * replaced by the miner's own floor, even a lower one, as in V1 */
	memset(&client, 0, sizeof(client));
	client.suggest_diff = client.base_suggest_diff = 100000;
	sv2_session_floor(&client, 0, false);
	require(client.suggest_diff == 100000, "no miner floor keeps the highdiff floor");
	sv2_session_floor(&client, 4096, false);
	require(client.suggest_diff == 4096 && client.base_suggest_diff == 4096,
		"a lower miner floor replaces the highdiff floor");
	memset(&client, 0, sizeof(client));
	client.suggest_diff = client.base_suggest_diff = 100000;
	sv2_session_floor(&client, 500000, false);
	require(client.suggest_diff == 500000, "a higher one replaces it too");

	/* Vardiff on a session raised well above its floor comes back to the
	 * floor on a rate drop, then stays there */
	require(vardiff_target(10.0, 200000, 4096, 1, 0, 1e12, &drr) == 4096,
		"vardiff lowers back to the floor");
	require(vardiff_target(1.0, 4096, 4096, 1, 0, 1e12, &drr) == 0,
		"and no lower");
}

/* On a highdiff port the session starts at the highdiff floor, as
 * __stratum_add_instance() sets it, and a rental match replaces it even when
 * lower: NiceHash's built-in 500k on a 1M port floats from 500k, as in V1 */
static void check_highdiff_rental(void)
{
	stratum_instance_t client;

	reset_floors();
	ckpool.highdiff = 1000000;
	memset(&client, 0, sizeof(client));
	client.suggest_diff = client.base_suggest_diff = ckpool.highdiff;
	sv2_session_floor(&client, miner_floor("NiceHash/1.0", "addr.rig1"), false);
	require(client.suggest_diff == 500000,
		"a 500k rental floor replaces the 1M highdiff floor");

	memset(&client, 0, sizeof(client));
	client.suggest_diff = client.base_suggest_diff = ckpool.highdiff;
	sv2_session_floor(&client, miner_floor("vendor", "addr.rig1"), false);
	require(client.suggest_diff == 1000000, "no match keeps the highdiff floor");
	ckpool.highdiff = 0;
}

/* A d= request from user_identity takes V1's password place: it replaces a
 * worker-name or highdiff floor, even lower, is raised to mindiff and to a
 * rental floor, is capped at maxdiff, and pins the difficulty */
static void check_requested_diff(void)
{
	bool pinned = false;

	reset_floors();
	require(stratifier_sv2_miner_floor("vendor", "addr.rig1", 5000, &pinned) == 5000 && pinned,
		"a request alone sets and pins the difficulty");
	require(stratifier_sv2_miner_floor("vendor", "addr", 5000, &pinned) == 5000 && pinned,
		"with no worker name too");

	overrides[0] = (mindiff_override_t){ "s19", 8192 };
	ckpool.mindiff_overrides = overrides;
	ckpool.mindiff_overrides_count = 1;
	require(stratifier_sv2_miner_floor("vendor", "addr.s19", 5000, &pinned) == 5000 && pinned,
		"a lower request replaces a worker-name floor");
	require(stratifier_sv2_miner_floor("vendor", "addr.s19", 20000, &pinned) == 20000 && pinned,
		"a higher one too");

	/* The built-in NiceHash floor is 500k: a lower request is raised to it,
	 * a higher one is honoured */
	require(stratifier_sv2_miner_floor("NiceHash/1.0", "addr.s19", 100000, &pinned) == 500000 &&
		pinned, "a request below a rental floor is raised to it");
	require(stratifier_sv2_miner_floor("NiceHash/1.0", "addr.s19", 2000000, &pinned) == 2000000 &&
		pinned, "a request above a rental floor is honoured");

	ckpool.mindiff = 1000;
	ckpool.maxdiff = 1000000;
	require(stratifier_sv2_miner_floor("vendor", "addr.rig1", 10, &pinned) == 1000 && pinned,
		"raised to mindiff");
	require(stratifier_sv2_miner_floor("vendor", "addr.rig1", 1LL << 40, &pinned) == 1000000 &&
		pinned, "capped at maxdiff");
	require(stratifier_sv2_miner_floor("NiceHash/1.0", "addr.rig1", 1LL << 40, &pinned) ==
		1000000 && pinned, "maxdiff wins over a rental floor");
}

/* The session carries a pinned difficulty in suggest_diff and is pinned, so
 * vardiff leaves it alone, as add_submit() leaves a V1 password pin */
static void check_session_pin(void)
{
	stratum_instance_t client;
	bool pinned = false;
	int64_t floor;

	reset_floors();
	ckpool.highdiff = 1000000;
	memset(&client, 0, sizeof(client));
	client.suggest_diff = client.base_suggest_diff = ckpool.highdiff;
	floor = stratifier_sv2_miner_floor("vendor", "addr.rig1", 5000, &pinned);
	sv2_session_floor(&client, floor, pinned);
	require(client.pinned_diff && client.suggest_diff == 5000,
		"a d= request pins the session below the highdiff floor");
	require(client.base_suggest_diff == 1000000,
		"leaving the floor it had before any request, as V1 does");

	memset(&client, 0, sizeof(client));
	sv2_session_floor(&client, miner_floor("vendor", "addr.rig1"), false);
	require(!client.pinned_diff && !client.suggest_diff, "no request, no pin");
	ckpool.highdiff = 0;
}

/* A session as stratifier_sv2_open_session() leaves it with the channel's
 * floor, at difficulty start with rate dsps and its vardiff window due, run
 * through 200 shares on the real add_submit() path */
static void vardiff_session(stratum_instance_t *client, int64_t floor, bool pinned,
			    int64_t start, double dsps)
{
	static workbase_t wb;

	reset_world();
	memset(&wb, 0, sizeof(wb));
	mutex_init(&sdata.uastats_lock);
	wb.network_diff = 1e12;
	sdata.current_workbase = &wb;
	memset(client, 0, sizeof(*client));
	client->sv2 = true;
	client->id = 77;
	client->sdata = &sdata;
	client->user_instance = &user;
	client->worker_instance = &worker;
	strcpy(client->identity, "sv2:9:77");
	sv2_session_floor(client, floor, pinned);
	client->diff = client->old_diff = client->start_diff = start;
	client->first_share.tv_sec = client->ldc.tv_sec = 1;
	client->ssdc = 71;
	client->dsps1 = client->dsps5 = dsps;
	set_instance_calls = 0;
	for (int s = 0; s < 200; s++)
		add_submit(client, start, true, true);
}

/* Vardiff never moves a pinned session, whichever way its rate points, and
 * never retargets its channel; a session with no d= request still varies */
static void check_pinned_vardiff(void)
{
	const double rates[] = { 1e6, 1e-3 };
	stratum_instance_t client;
	unsigned int i;
	bool pinned = false;
	int64_t floor;

	reset_floors();
	for (i = 0; i < sizeof(rates) / sizeof(rates[0]); i++) {
		floor = stratifier_sv2_miner_floor("vendor", "addr.rig1", 5000, &pinned);
		vardiff_session(&client, floor, pinned, floor, rates[i]);
		require(client.pinned_diff && client.diff == 5000 && client.suggest_diff == 5000 &&
			!set_instance_calls, "vardiff never moves a pinned session");
	}
	vardiff_session(&client, miner_floor("vendor", "addr.rig1"), false, 64, 1e6);
	require(!client.pinned_diff && client.diff > 64 && set_instance_calls,
		"a session with no request still varies");
	vardiff_session(&client, 5000, false, 5000, 1e6);
	require(client.diff > 5000 && set_instance_calls, "and so does a floored one");
}

/* A name is a worker of the channel's own user, whatever it looks like */
static void check_named_mapping(void)
{
	stratum_instance_t *a, *b;
	worker_instance_t *w, *spoof;
	user_instance_t victim;
	unsigned int users;

	reset_world();
	memset(&victim, 0, sizeof(victim));
	snprintf(victim.username, sizeof(victim.username), "victim");
	HASH_ADD_STR(sdata.user_instances, username, &victim);
	users = HASH_COUNT(sdata.user_instances);
	a = add_session(31);
	b = add_session(32);

	w = sv2_named_worker(&sdata, a, "rig7", true);
	require(w != &worker && w->user_instance == &user, "named worker under the channel's user");
	require(!strcmp(w->workername, "bchtest.rig7"), "named <user>.<name>");
	require(sv2_named_worker(&sdata, a, "rig7", true) == w, "the same name, the same worker");
	require(sv2_named_worker(&sdata, b, "rig7", true) == w, "shared by the user's channels");
	require(sv2_named_worker(&sdata, a, NULL, true) == &worker &&
		sv2_named_worker(&sdata, a, "", true) == &worker, "no name, the channel's worker");

	/* Naming another user's worker only makes a worker of this user's */
	spoof = sv2_named_worker(&sdata, a, "victim.rig1", true);
	require(spoof->user_instance == &user && !strcmp(spoof->workername, "bchtest.victim.rig1"),
		"another user's name stays under the channel's user");
	spoof = sv2_named_worker(&sdata, a, "victim", true);
	require(spoof->user_instance == &user && !strcmp(spoof->workername, "bchtest.victim"),
		"a bare user name too");
	require(!victim.worker_instances && HASH_COUNT(sdata.user_instances) == users,
		"no other user touched or created");

	/* A name equal to the channel's own worker is that worker */
	require(sv2_named_worker(&sdata, a, "rig1", true) == &worker,
		"the channel's own name, its own worker");

	/* A bare cashaddr channel: the user is the canonical prefixed form, the
	 * names keep the channel's own spelling of the account */
	reset_world();
	snprintf(user.username, sizeof(user.username), "bchreg:qqbare");
	worker.workername = "qqbare.translator-proxy";
	a = add_session(33);
	w = sv2_named_worker(&sdata, a, "rig7", true);
	require(w != &worker && w->user_instance == &user && !strcmp(w->workername, "qqbare.rig7"),
		"a bare identity names <account>.<name> as the channel spells it");
	require(sv2_named_worker(&sdata, a, "translator-proxy", true) == &worker,
		"a bare identity's own name, its own worker");
	worker.workername = "qqbare_rig1";
	b = add_session(34);
	w = sv2_named_worker(&sdata, b, "rig8", true);
	require(!strcmp(w->workername, "qqbare.rig8"), "the account ends at a '_' as well");
}

/* 64 names per channel and 1024 per user, each cap logged once */
static void check_named_caps(void)
{
	stratum_instance_t *ch[20], *last;
	worker_instance_t *w;
	char name[16];
	int i, j, made = 0;

	/* Workers the user already has, such as those restored from its stats
	 * at startup, count against the user cap */
	reset_world();
	channel_cap_logs = user_cap_logs = 0;
	ck_wlock(&sdata.instance_lock);
	for (i = 0; i < 1000; i++) {
		snprintf(name, sizeof(name), "bchtest.old%d", i);
		__create_worker(&user, name);
	}
	ck_wunlock(&sdata.instance_lock);
	last = add_session(61);
	for (i = 0; i < 24; i++) {
		snprintf(name, sizeof(name), "n%d", i);
		require(sv2_named_worker(&sdata, last, name, true) != &worker,
			"under the user cap with restored workers");
	}
	require(sv2_named_worker(&sdata, last, "n24", true) == &worker && user_cap_logs == 1,
		"restored workers count against the user cap");
	w = sv2_named_worker(&sdata, last, "old5", true);
	require(w != &worker && !strcmp(w->workername, "bchtest.old5"),
		"a restored worker is still credited");

	reset_world();
	channel_cap_logs = user_cap_logs = 0;
	ch[0] = add_session(40);
	for (i = 0; i < 64; i++) {
		snprintf(name, sizeof(name), "c%d", i);
		w = sv2_named_worker(&sdata, ch[0], name, true);
		require(w != &worker, "under the channel cap");
	}
	require(ch[0]->sv2_nnamed == 64, "64 named on the channel");
	for (i = 64; i < 70; i++) {
		snprintf(name, sizeof(name), "c%d", i);
		require(sv2_named_worker(&sdata, ch[0], name, true) == &worker,
			"past 64 names, the channel's worker");
	}
	require(channel_cap_logs == 1, "the channel cap logged once");
	w = sv2_named_worker(&sdata, ch[0], "c3", true);
	require(w != &worker && !strcmp(w->workername, "bchtest.c3"),
		"names from before the cap still credited");

	/* Up to 1024 workers for the user, over 16 channels */
	for (j = 1; j < 16; j++) {
		ch[j] = add_session(40 + j);
		for (i = 0; i < 64; i++) {
			snprintf(name, sizeof(name), "u%d_%d", j, i);
			require(sv2_named_worker(&sdata, ch[j], name, true) != &worker,
				"under the user cap");
		}
	}
	for (w = user.worker_instances; w; w = w->next)
		made++;
	require(made == 1024, "1024 workers for the user");
	last = add_session(60);
	for (i = 0; i < 3; i++) {
		snprintf(name, sizeof(name), "new%d", i);
		require(sv2_named_worker(&sdata, last, name, true) == &worker,
			"past 1024 workers, the channel's worker");
	}
	require(user_cap_logs == 1, "the user cap logged once");
	require(channel_cap_logs == 1, "no channel cap logged by the user cap");
	/* An existing worker is still found by a channel with room */
	w = sv2_named_worker(&sdata, last, "u3_7", true);
	require(w != &worker && !strcmp(w->workername, "bchtest.u3_7"),
		"existing workers still credited past the user cap");
	made = 0;
	for (w = user.worker_instances; w; w = w->next)
		made++;
	require(made == 1024, "no worker made past the user cap");
}

/* Shares credited to a named worker leave vardiff on the channel: the same
 * retarget as without one, its own worker's mindiff, and a pin kept */
static void check_named_vardiff(void)
{
	static workbase_t wb;
	stratum_instance_t client;
	worker_instance_t *named;
	int64_t plain_diff;
	int s;

	vardiff_session(&client, 0, false, 64, 1e6);
	plain_diff = client.diff;
	require(plain_diff > 64, "an unnamed session varies");

	for (int pinned = 0; pinned < 2; pinned++) {
		reset_world();
		memset(&wb, 0, sizeof(wb));
		mutex_init(&sdata.uastats_lock);
		wb.network_diff = 1e12;
		sdata.current_workbase = &wb;
		memset(&client, 0, sizeof(client));
		client.sv2 = true;
		client.id = 78;
		client.sdata = &sdata;
		client.user_instance = &user;
		client.worker_instance = &worker;
		strcpy(client.identity, "sv2:9:78");
		sv2_session_floor(&client, pinned ? 5000 : 0, pinned);
		client.diff = client.old_diff = client.start_diff = pinned ? 5000 : 64;
		client.first_share.tv_sec = client.ldc.tv_sec = 1;
		client.ssdc = 71;
		client.dsps1 = client.dsps5 = 1e6;
		named = sv2_named_worker(&sdata, &client, "rig7", true);
		require(named != &worker, "a named worker");
		/* A named worker's mindiff is no floor for the channel */
		named->mindiff = 1000000000;
		set_instance_calls = 0;
		for (s = 0; s < 200; s++)
			add_submit_worker(&client, named, client.start_diff, true, true);
		require(named->shares == 200 * client.start_diff && named->dsps1 > 0,
			"the named worker gets the shares");
		require(!worker.shares && !worker.dsps1, "the channel's worker gets none");
		require(user.shares == 200 * client.start_diff, "the user gets them all");
		if (pinned)
			require(client.pinned_diff && client.diff == 5000 && !set_instance_calls,
				"a pinned channel keeps its pin");
		else
			require(client.diff == plain_diff && set_instance_calls,
				"the channel retargets as it would unnamed");
		free(client.sv2_named);
	}
}

int main(void)
{
	check_connector_reason();
	check_no_reason();
	check_first_reason_wins();
	check_dropall();
	check_held_session();
	check_useragent_floor();
	check_worker_floor();
	check_floor_clamped();
	check_session_floor();
	check_highdiff_rental();
	check_requested_diff();
	check_session_pin();
	check_pinned_vardiff();
	check_named_mapping();
	check_named_caps();
	check_named_vardiff();
	puts("sv2_session: all OK");
	return 0;
}
