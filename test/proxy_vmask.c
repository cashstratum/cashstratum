/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 *
 * Version rolling in proxy mode. The bits a miner may roll are those its
 * upstream granted: the mining.configure reply offers them, every submit is
 * checked against them, and a change of grant is pushed to the miners that
 * negotiated version rolling with mining.set_version_mask. Upstreams are
 * created through the real subscribe= and vmask= handlers in
 * src/stratifier.c and miners talk through the real method dispatcher.
 *
 * Replies are captured where the stratifier hands them to the connector, as
 * in v1_hostile.c, so the bytes checked are the bytes a miner would read.
 */
#include "config.h"
#include <assert.h>
#include <stdarg.h>
#include <signal.h>
#include <stdio.h>
#include <unistd.h>

#include "../src/stratifier.c"

/* The daemon defines these in ckpool.c, which this test does not link. */
ckpool_t ckpool;

static int failures;
static int checks;

void logmsg(int loglevel, const char *fmt, ...)
{
	(void)loglevel; (void)fmt;
}

/* Entry points of other processes and of unrelated server paths. */
bool generator_checkaddr(const char *addr, bool *script, bool *segwit)
{
	(void)addr; (void)script; (void)segwit;
	abort();
}

bool generator_submitblock(const char *buf)
{
	(void)buf;
	abort();
}

void generator_preciousblock(const char *hash)
{
	(void)hash;
	abort();
}

bool generator_get_blockhash(int height, char *hash)
{
	(void)height; (void)hash;
	abort();
}

/* Shares forwarded upstream arrive here. A rejected share must never. */
static int upstream_submits;

void generator_add_send(yyjson_mut_doc *doc)
{
	upstream_submits++;
	yyjson_mut_doc_free(doc);
}

void connector_upstream_msg(char *msg)
{
	(void)msg;
	abort();
}

/* The JSON readers the subscribe= and vmask= handlers use, with the same
 * results as the daemon's own in ckpool.c, minus the logging. */
bool yyjson_obj_get_int(int *store, yyjson_val *val, const char *res)
{
	yyjson_val *entry = yyjson_obj_get(val, res);

	if (!entry || !yyjson_is_int(entry))
		return false;
	*store = yyjson_get_sint(entry);
	return true;
}

bool yyjson_obj_get_uint32(uint32_t *store, yyjson_val *val, const char *res)
{
	yyjson_val *entry = yyjson_obj_get(val, res);

	if (!entry || !yyjson_is_int(entry))
		return false;
	*store = (uint32_t)yyjson_get_uint(entry);
	return true;
}

bool yyjson_obj_get_bool(bool *store, yyjson_val *val, const char *res)
{
	yyjson_val *entry = yyjson_obj_get(val, res);

	if (!entry || !yyjson_is_bool(entry))
		return false;
	*store = yyjson_get_bool(entry);
	return true;
}

bool yyjson_mut_obj_get_string(char **store, yyjson_mut_val *val, const char *res)
{
	(void)store; (void)val; (void)res;
	abort();
}

bool yyjson_mut_obj_get_int64(int64_t *store, yyjson_mut_val *val, const char *res)
{
	(void)store; (void)val; (void)res;
	abort();
}

bool yyjson_mut_obj_get_int(int *store, yyjson_mut_val *val, const char *res)
{
	(void)store; (void)val; (void)res;
	abort();
}

bool yyjson_mut_obj_get_double(double *store, yyjson_mut_val *val, const char *res)
{
	(void)store; (void)val; (void)res;
	abort();
}

#ifdef HAVE_SV2
double sv2_strat_set_instance_diff(int64_t instance_id, double diff)
{
	(void)instance_id; (void)diff;
	abort();
}

void sv2_strat_clear_instance(int64_t instance_id)
{
	(void)instance_id;
	abort();
}
#endif

static sdata_t sdata;

/* Everything queued for a miner is recorded, with the client it is for. */
#define MAX_SENDS 64
static smsg_t *sent[MAX_SENDS];
static int nsent;
static char reply[MAX_SENDS][2048];
static int64_t reply_client[MAX_SENDS];
static int nreply;
static ckmsgq_t *ssend_q[1];
static int other_queue;	/* identity of the auth/share/txn queues */

bool _ckmsgq_add(ckmsgq_t *ckmsgq, void *data, bool head, const char *file,
		 const char *func, const int line)
{
	(void)head; (void)file; (void)func; (void)line;
	if (ckmsgq == sdata.ssends[0]) {
		assert(nsent < MAX_SENDS);
		sent[nsent++] = data;
		return true;
	}
	discard_json_params(data);
	return true;
}

void _connector_add_yymessage(yyjson_mut_doc *doc, const char *file,
			      const char *func, const int line)
{
	yyjson_mut_val *cid;
	char *buf;

	(void)file; (void)func; (void)line;
	assert(doc);
	assert(nreply < MAX_SENDS);
	cid = yyjson_mut_obj_get(yyjson_mut_doc_get_root(doc), "client_id");
	reply_client[nreply] = cid ? yyjson_mut_get_sint(cid) : -1;
	buf = yyjson_mut_write(doc, 0, NULL);
	snprintf(reply[nreply++], sizeof(reply[0]), "%s", buf ? buf : "<null>");
	free(buf);
	yyjson_mut_doc_free(doc);
}

/* Messages to the generator and connector processes: recruits, drops. */
void _queue_proc(proc_instance_t *pi, const char *msg, const char *file,
		 const char *func, const int line)
{
	(void)pi; (void)msg; (void)file; (void)func; (void)line;
}

static bool server_flags[4];

#define CHECK(cond, name) do { \
	checks++; \
	if (!(cond)) { \
		fprintf(stderr, "FAIL %s: %s\n", name, #cond); \
		failures++; \
	} \
} while (0)

#define GRANT_FULL 0x1fffe000u
#define GRANT_NARROW 0x00ffe000u

/* Work for a subproxy, enough to subscribe a miner to it and send it a job */
#define MAX_WBS 8
static workbase_t wbs[MAX_WBS];
static yyjson_mut_doc *merkle_docs[MAX_WBS];
static int nwbs;

static void clear_replies(void)
{
	int i;

	for (i = 0; i < nreply; i++)
		reply[i][0] = '\0';
	nreply = 0;
}

static void reset_world(void)
{
	clear_replies();
	nsent = 0;
	upstream_submits = 0;
	nwbs = 0;
	memset(wbs, 0, sizeof(wbs));
	memset(&sdata, 0, sizeof(sdata));
	mutex_init(&sdata.uastats_lock);
	mutex_init(&sdata.proxy_lock);
	cklock_init(&sdata.workbase_lock);
	cklock_init(&sdata.instance_lock);
	ssend_q[0] = (ckmsgq_t *)&sdata;	/* identity only, never dereferenced */
	sdata.ssends = ssend_q;
	sdata.ssend_shards = 1;
	sdata.sauthq = (ckmsgq_t *)&other_queue;
	sdata.sshareq = (ckmsgq_t *)&other_queue;
	sdata.stxnq = (ckmsgq_t *)&other_queue;
	ckpool.sdata = &sdata;
	ckpool.version_mask = GRANT_FULL;
	ckpool.trusted = server_flags;
	ckpool.nodeserver = server_flags;
	ckpool.passthroughserver = server_flags;
	ckpool.node = ckpool.btcsolo = ckpool.remote = false;
	ckpool.proxy = true;
	ckpool.passthrough = false;
	ckpool.startdiff = 42;
	ckpool.mindiff = 1;
	ckpool.maxdiff = 0;
	ckpool.nonce2length = 0;
}

static void give_work(proxy_t *proxy)
{
	sdata_t *dsdata = proxy->sdata;
	workbase_t *wb;

	assert(nwbs < MAX_WBS);
	wb = &wbs[nwbs];
	merkle_docs[nwbs] = yyjson_mut_doc_new(&ckyyalc);
	yyjson_mut_doc_set_root(merkle_docs[nwbs], yyjson_mut_arr(merkle_docs[nwbs]));
	wb->yymerkle_doc = merkle_docs[nwbs];
	nwbs++;
	wb->id = 1;
	wb->proxy = true;
	strcpy(wb->idstring, "1");
	strcpy(wb->prevhash, "00");
	strcpy(wb->ntime, "5f5e1000");
	strcpy(wb->bbversion, "20000000");
	strcpy(wb->nbit, "1d00ffff");
	wb->coinb1 = "00";
	wb->coinb2 = "00";
	wb->enonce1varlen = 4;
	wb->enonce2varlen = 4;
	wb->diff = 42;
	HASH_ADD_I64(dsdata->workbases, id, wb);
	dsdata->current_workbase = wb;
}

/* Take a subproxy's work away again, so a submit that passes the version
 * check stops at the job lookup with SE_NO_WORKBASE instead of going on to
 * hash checks this test does not set up. */
static void take_work(proxy_t *proxy)
{
	proxy->sdata->current_workbase = NULL;
	proxy->sdata->workbases = NULL;
}

/* An upstream (re)subscribes through the generator's subscribe= message.
 * grant < 0 leaves version_mask out of the message. */
static proxy_t *upstream(const int id, const int subid, const bool global, const int userid,
			 const int64_t grant, const bool work)
{
	char cmd[512], mask[48] = "";
	proxy_t *proxy;

	if (grant >= 0)
		snprintf(mask, sizeof(mask), ",\"version_mask\":%"PRId64, grant);
	if (global) {
		snprintf(cmd, sizeof(cmd), "subscribe={\"proxy\":%d,\"subproxy\":%d,\"global\":true,"
			 "\"baseurl\":\"up.example:3333\",\"url\":\"up.example:3333\",\"auth\":\"a\","
			 "\"pass\":\"x\",\"enonce1\":\"aabbccdd\",\"nonce2len\":8%s}", id, subid, mask);
	} else {
		snprintf(cmd, sizeof(cmd), "subscribe={\"proxy\":%d,\"subproxy\":%d,\"global\":false,"
			 "\"userid\":%d,\"baseurl\":\"up.example:3333\",\"url\":\"up.example:3333\","
			 "\"auth\":\"a\",\"pass\":\"x\",\"enonce1\":\"aabbccdd\",\"nonce2len\":8%s}",
			 id, subid, userid, mask);
	}
	update_subscribe(cmd);
	proxy = existing_subproxy(&sdata, id, subid);
	assert(proxy);
	if (work && !proxy->sdata->current_workbase)
		give_work(proxy);
	return proxy;
}

static void push_vmask(const int id, const int subid, const uint32_t grant)
{
	char cmd[128];

	snprintf(cmd, sizeof(cmd), "vmask={\"proxy\":%d,\"subproxy\":%d,\"version_mask\":%u}",
		 id, subid, grant);
	update_vmask(cmd);
}

static stratum_instance_t *new_miner(const int64_t id)
{
	stratum_instance_t *client = ckzalloc(sizeof(*client));

	client->id = id;
	snprintf(client->identity, sizeof(client->identity), "%"PRId64, id);
	strcpy(client->address, "192.0.2.7");
	client->sdata = &sdata;
	HASH_ADD_I64(sdata.stratum_instances, id, client);
	return client;
}

static void drain_sends(void)
{
	int i, n = nsent;

	nsent = 0;
	for (i = 0; i < n; i++)
		ssend_process(sent[i]);
}

static void frame(stratum_instance_t *client, const char *json)
{
	yyjson_doc *idoc = yyjson_read(json, strlen(json), 0);
	smsg_t msg;

	assert(idoc);
	msg.doc = yyjson_doc_mut_copy(idoc, &ckyyalc);
	msg.client_id = client->id;
	parse_instance_msg(&sdata, &msg, client);
	drain_sends();
	yyjson_mut_doc_free(msg.doc);
	yyjson_doc_free(idoc);
}

static const char *CONFIGURE = "{\"id\":1,\"method\":\"mining.configure\",\"params\":"
	"[[\"version-rolling\"],{\"version-rolling.mask\":\"ffffffff\","
	"\"version-rolling.min-bit-count\":2}]}";
static const char *SUBSCRIBE = "{\"id\":2,\"method\":\"mining.subscribe\",\"params\":[\"probe/1.0\"]}";

/* Index of the first reply holding every one of the given substrings, or -1 */
static int find_reply(const char *a, const char *b)
{
	int i;

	for (i = 0; i < nreply; i++) {
		if (strstr(reply[i], a) && (!b || strstr(reply[i], b)))
			return i;
	}
	return -1;
}

static int count_replies(const char *a)
{
	int i, n = 0;

	for (i = 0; i < nreply; i++) {
		if (strstr(reply[i], a))
			n++;
	}
	return n;
}

#define SET_MASK "\"method\":\"mining.set_version_mask\""

/* Submit as the authorised worker user.w1 with the given version bits, NULL
 * for a five parameter submit. */
static enum share_err submit(stratum_instance_t *client, const char *bits, bool *ret)
{
	static worker_instance_t worker;
	static user_instance_t user;
	char params[256];
	yyjson_doc *idoc;
	yyjson_mut_doc *doc;
	enum share_err err = SE_NONE;

	memset(&worker, 0, sizeof(worker));
	memset(&user, 0, sizeof(user));
	client->worker_instance = &worker;
	client->user_instance = &user;
	if (!client->workername)
		client->workername = strdup("user.w1");
	client->authorised = true;
	if (bits)
		snprintf(params, sizeof(params), "[\"user.w1\",\"1\",\"00000000\",\"5f5e1000\",\"00000000\",\"%s\"]", bits);
	else
		snprintf(params, sizeof(params), "[\"user.w1\",\"1\",\"00000000\",\"5f5e1000\",\"00000000\"]");
	idoc = yyjson_read(params, strlen(params), 0);
	doc = yyjson_doc_mut_copy(idoc, &ckyyalc);
	*ret = parse_submit(client, yyjson_mut_doc_get_root(doc), &err);
	drain_sends();
	yyjson_mut_doc_free(doc);
	yyjson_doc_free(idoc);
	return err;
}

/* ---- mining.configure before subscribe: the common grant ---- */
static void test_configure_intersection(void)
{
	stratum_instance_t *client;

	reset_world();
	upstream(0, 0, true, 0, GRANT_FULL, true);
	upstream(0, 1, true, 0, GRANT_NARROW, true);
	client = new_miner(7);
	frame(client, CONFIGURE);
	CHECK(nreply == 1, "intersection: one reply");
	CHECK(find_reply("\"version-rolling\":true", "\"version-rolling.mask\":\"00ffe000\"") == 0,
	      "intersection: 1fffe000 and 00ffe000 offer 00ffe000");
	CHECK(client->version_rolling && client->version_mask == GRANT_NARROW,
	      "intersection: client records what it was told");

	/* A dead subproxy is no longer a candidate */
	existing_subproxy(&sdata, 0, 1)->dead = true;
	clear_replies();
	frame(client, CONFIGURE);
	CHECK(find_reply("\"version-rolling.mask\":\"1fffe000\"", NULL) == 0,
	      "intersection: dead subproxy excluded");

	/* No live subproxy: no rolling */
	reset_world();
	client = new_miner(7);
	frame(client, CONFIGURE);
	CHECK(nreply == 1 && find_reply("\"version-rolling\":false", NULL) == 0,
	      "intersection: none live replies version-rolling false");
	CHECK(find_reply("version-rolling.mask", NULL) < 0, "intersection: none live carries no mask");
	CHECK(!client->version_rolling, "intersection: none live is not negotiated");
}

/* ---- mining.configure after subscribe: the bound grant ---- */
static void test_configure_bound(void)
{
	stratum_instance_t *client;

	reset_world();
	upstream(0, 0, true, 0, GRANT_NARROW, true);
	upstream(0, 1, true, 0, GRANT_FULL, true);
	client = new_miner(7);
	frame(client, SUBSCRIBE);
	CHECK(client->subscribed && client->proxy == existing_subproxy(&sdata, 0, 0),
	      "bound: subscribe binds to 0:0");
	CHECK(count_replies(SET_MASK) == 0, "bound: no set_version_mask without configure");
	clear_replies();
	frame(client, CONFIGURE);
	CHECK(nreply == 1 && find_reply("\"version-rolling\":true", "\"version-rolling.mask\":\"00ffe000\"") == 0,
	      "bound: configure after subscribe offers the bound grant");

	/* Bound to a subproxy granting nothing */
	reset_world();
	upstream(0, 0, true, 0, -1, true);	/* no version_mask in subscribe= */
	CHECK(existing_subproxy(&sdata, 0, 0)->version_mask == 0, "grant 0: missing field is no grant");
	client = new_miner(7);
	frame(client, CONFIGURE);
	CHECK(find_reply("\"version-rolling\":false", NULL) == 0, "grant 0: unsubscribed reply false");
	frame(client, SUBSCRIBE);
	clear_replies();
	frame(client, CONFIGURE);
	CHECK(nreply == 1 && find_reply("\"version-rolling\":false", NULL) == 0,
	      "grant 0: subscribed reply false");
	CHECK(find_reply("version-rolling.mask", NULL) < 0, "grant 0: no mask in reply");
	CHECK(!client->version_rolling, "grant 0: not negotiated");

	/* An upstream mask is never wider than the local one */
	reset_world();
	upstream(0, 0, true, 0, 0xffffffffll, true);
	CHECK(existing_subproxy(&sdata, 0, 0)->version_mask == GRANT_FULL,
	      "grant: limited to the local mask");
}

/* ---- the bound grant differs from the mask told at configure ---- */
static void test_bind_correction(void)
{
	stratum_instance_t *client;
	int sub, mask, diff;
	session_t *session;

	/* Wider: offered the common grant, bound to a subproxy granting more */
	reset_world();
	upstream(0, 0, true, 0, GRANT_FULL, true);
	upstream(0, 1, true, 0, GRANT_NARROW, true);
	client = new_miner(7);
	frame(client, CONFIGURE);
	clear_replies();
	frame(client, SUBSCRIBE);
	sub = find_reply("\"result\":[[[\"mining.notify\"", NULL);
	mask = find_reply(SET_MASK, "[\"1fffe000\"]");
	diff = find_reply("mining.set_difficulty", NULL);
	CHECK(sub >= 0 && mask > sub, "bind wider: set_version_mask after the subscribe result");
	CHECK(diff > mask, "bind wider: set_version_mask before any work");
	CHECK(count_replies(SET_MASK) == 1, "bind wider: sent once");
	CHECK(client->version_mask == GRANT_FULL, "bind wider: stored mask updated");

	/* Narrower: the grant changes between configure and subscribe */
	reset_world();
	upstream(0, 0, true, 0, GRANT_FULL, true);
	client = new_miner(7);
	frame(client, CONFIGURE);
	push_vmask(0, 0, GRANT_NARROW);
	drain_sends();
	CHECK(count_replies(SET_MASK) == 0, "bind narrower: unbound client not walked");
	clear_replies();
	frame(client, SUBSCRIBE);
	CHECK(count_replies(SET_MASK) == 1 && find_reply(SET_MASK, "[\"00ffe000\"]") >= 0,
	      "bind narrower: told the bound grant at subscribe");

	/* Narrower: switched at subscribe to the user's own proxy */
	reset_world();
	upstream(0, 0, true, 0, GRANT_FULL, true);
	upstream(1, 0, false, 5, GRANT_NARROW, true);
	session = ckzalloc(sizeof(*session));
	session->session_id = 99;
	session->userid = 5;
	strcpy(session->address, "192.0.2.7");
	HASH_ADD_INT(sdata.disconnected_sessions, session_id, session);
	client = new_miner(7);
	frame(client, CONFIGURE);
	CHECK(find_reply("\"version-rolling.mask\":\"1fffe000\"", NULL) == 0,
	      "user proxy: configure offers the global grant");
	clear_replies();
	frame(client, SUBSCRIBE);
	CHECK(client->proxy == existing_subproxy(&sdata, 1, 0), "user proxy: bound to the user's proxy");
	CHECK(count_replies(SET_MASK) == 1 && find_reply(SET_MASK, "[\"00ffe000\"]") >= 0,
	      "user proxy: told the user proxy's narrower grant");
	CHECK(client->version_mask == GRANT_NARROW, "user proxy: stored mask updated");

	/* Same grant: nothing extra is sent */
	reset_world();
	upstream(0, 0, true, 0, GRANT_FULL, true);
	client = new_miner(7);
	frame(client, CONFIGURE);
	clear_replies();
	frame(client, SUBSCRIBE);
	CHECK(count_replies(SET_MASK) == 0, "bind same: no set_version_mask");
}

/* ---- submits are checked against the bound grant ---- */
static void test_submit_grant(void)
{
	stratum_instance_t *client;
	enum share_err err;
	proxy_t *proxy;
	bool ret;

	reset_world();
	proxy = upstream(0, 0, true, 0, GRANT_NARROW, true);
	client = new_miner(7);
	frame(client, CONFIGURE);
	frame(client, SUBSCRIBE);
	take_work(proxy);

	err = submit(client, "1f000000", &ret);
	CHECK(!ret && err == SE_INVALID_VERSION_MASK, "submit: bits outside the grant rejected");
	CHECK(upstream_submits == 0, "submit: rejected share never forwarded");
	CHECK(client->worker_instance->shares == 0 && client->user_instance->shares == 0,
	      "submit: rejected share never credited");
	err = submit(client, "00ffe000", &ret);
	CHECK(err == SE_NO_WORKBASE, "submit: bits inside the grant pass the version check");
	err = submit(client, NULL, &ret);
	CHECK(err == SE_NO_WORKBASE, "submit: no bits pass the version check");
	err = submit(client, "00000000", &ret);
	CHECK(err == SE_NO_WORKBASE, "submit: zero bits pass the version check");

	/* A client that never configured, on a subproxy granting nothing */
	reset_world();
	proxy = upstream(0, 0, true, 0, 0, true);
	client = new_miner(7);
	frame(client, SUBSCRIBE);
	take_work(proxy);
	err = submit(client, "00002000", &ret);
	CHECK(!ret && err == SE_INVALID_VERSION_MASK, "submit: unconfigured client, grant 0, bits rejected");
	CHECK(upstream_submits == 0, "submit: unconfigured rejected share never forwarded");
	err = submit(client, NULL, &ret);
	CHECK(err == SE_NO_WORKBASE, "submit: unconfigured client, grant 0, no bits pass");

	/* Not bound to any subproxy */
	reset_world();
	client = new_miner(7);
	client->subscribed = true;
	err = submit(client, "00002000", &ret);
	CHECK(!ret && err == SE_INVALID_VERSION_MASK, "submit: unbound client may roll nothing");
}

/* ---- a grant change reaches the bound miners that negotiated rolling ---- */
static void test_grant_change(void)
{
	stratum_instance_t *rolling, *plain, *other;
	enum share_err err;
	proxy_t *proxy;
	int i;
	bool ret;

	reset_world();
	proxy = upstream(0, 0, true, 0, GRANT_FULL, true);
	upstream(0, 1, true, 0, GRANT_FULL, true);
	rolling = new_miner(7);
	plain = new_miner(8);
	frame(rolling, SUBSCRIBE);
	frame(rolling, CONFIGURE);
	frame(plain, SUBSCRIBE);
	CHECK(rolling->proxy == proxy && plain->proxy == proxy, "change: both bound to 0:0");
	/* A configured client bound elsewhere is not told */
	existing_subproxy(&sdata, 0, 0)->clients = existing_subproxy(&sdata, 0, 0)->max_clients;
	other = new_miner(9);
	frame(other, CONFIGURE);
	frame(other, SUBSCRIBE);
	CHECK(other->proxy == existing_subproxy(&sdata, 0, 1), "change: third client bound to 0:1");
	existing_subproxy(&sdata, 0, 0)->clients = 2;
	take_work(proxy);

	clear_replies();
	push_vmask(0, 0, GRANT_NARROW);
	drain_sends();
	CHECK(count_replies(SET_MASK) == 1, "vmask narrows: exactly one set_version_mask");
	i = find_reply(SET_MASK, "[\"00ffe000\"]");
	CHECK(i >= 0 && reply_client[i] == 7, "vmask narrows: sent to the configured client only");
	CHECK(rolling->version_mask == GRANT_NARROW, "vmask narrows: stored mask updated");
	CHECK(plain->version_mask == 0 && !plain->version_rolling, "vmask narrows: plain client untouched");
	CHECK(proxy->version_mask == GRANT_NARROW, "vmask narrows: grant updated");

	err = submit(rolling, "1f000000", &ret);
	CHECK(!ret && err == SE_INVALID_VERSION_MASK, "vmask narrows: next out-of-grant submit rejected");
	err = submit(plain, "10000000", &ret);
	CHECK(!ret && err == SE_INVALID_VERSION_MASK, "vmask narrows: unconfigured client rejected too");
	err = submit(rolling, "00ffe000", &ret);
	CHECK(err == SE_NO_WORKBASE, "vmask narrows: in-grant submit still passes");
	CHECK(upstream_submits == 0, "vmask narrows: nothing forwarded");

	clear_replies();
	push_vmask(0, 0, GRANT_NARROW);
	drain_sends();
	CHECK(nreply == 0, "vmask same: nothing sent");

	clear_replies();
	push_vmask(0, 0, 0);
	drain_sends();
	CHECK(count_replies(SET_MASK) == 1 && find_reply(SET_MASK, "[\"00000000\"]") >= 0,
	      "vmask withdraw: 00000000 sent to the configured client");
	err = submit(rolling, "00002000", &ret);
	CHECK(err == SE_INVALID_VERSION_MASK, "vmask withdraw: any bits rejected");

	/* A malformed mask withdraws the grant */
	push_vmask(0, 0, GRANT_FULL);
	update_vmask("vmask={\"proxy\":0,\"subproxy\":0,\"version_mask\":\"1fffe000\"}");
	CHECK(proxy->version_mask == 0, "vmask malformed: grant withdrawn");
	update_vmask("vmask={\"proxy\":3,\"subproxy\":0,\"version_mask\":1}");	/* unknown */
	update_vmask("vmask=");

	/* The upstream is replaced and grants differently */
	push_vmask(0, 0, GRANT_NARROW);
	drain_sends();
	clear_replies();
	upstream(0, 0, true, 0, GRANT_FULL, false);
	drain_sends();
	CHECK(count_replies(SET_MASK) == 1 && find_reply(SET_MASK, "[\"1fffe000\"]") >= 0,
	      "resubscribe: new grant pushed to the configured client");
	CHECK(rolling->proxy == proxy && proxy->version_mask == GRANT_FULL, "resubscribe: grant replaced");
	clear_replies();
	upstream(0, 0, true, 0, -1, false);
	drain_sends();
	CHECK(find_reply(SET_MASK, "[\"00000000\"]") >= 0 && proxy->version_mask == 0,
	      "resubscribe: no grant in subscribe= withdraws it");
	err = submit(rolling, "00002000", &ret);
	CHECK(err == SE_INVALID_VERSION_MASK, "resubscribe: withdrawn grant rejects rolled shares");
	clear_replies();
	upstream(0, 0, true, 0, -1, false);
	drain_sends();
	CHECK(count_replies(SET_MASK) == 0, "resubscribe: unchanged grant sends nothing");
}

static void walk_timed_out(int sig)
{
	static const char msg[] = "FAIL subclient: grant change did not complete (instance_lock deadlock)\n";
	ssize_t ret;

	(void)sig;
	ret = write(STDERR_FILENO, msg, sizeof(msg) - 1);
	(void)ret;
	_exit(1);
}

/* ---- a grant change reaches a miner behind a passthrough ---- */
static void test_grant_change_subclient(void)
{
	stratum_instance_t *parent, *sub;
	int64_t sub_id = (5ll << 32) | 1;
	int i;

	reset_world();
	upstream(0, 0, true, 0, GRANT_FULL, true);
	parent = new_miner(5);
	parent->passthrough = true;
	sub = new_miner(sub_id);
	frame(sub, CONFIGURE);
	frame(sub, SUBSCRIBE);
	CHECK(sub->version_rolling && sub->proxy == existing_subproxy(&sdata, 0, 0),
	      "subclient: configured and bound to 0:0");

	/* Sending to a subclient looks its parent up under instance_lock, so
	 * the walk must not send while holding it. A regression hangs rather
	 * than fails, so bound it. */
	clear_replies();
	signal(SIGALRM, walk_timed_out);
	alarm(30);
	push_vmask(0, 0, GRANT_NARROW);
	alarm(0);
	drain_sends();
	i = find_reply(SET_MASK, "[\"00ffe000\"]");
	CHECK(count_replies(SET_MASK) == 1 && i >= 0, "subclient: set_version_mask queued");
	CHECK(i >= 0 && reply_client[i] == sub_id, "subclient: addressed to the subclient");
	CHECK(i >= 0 && strstr(reply[i], "\"node.method\""), "subclient: routed through its passthrough");
	CHECK(sub->version_mask == GRANT_NARROW, "subclient: stored mask updated");
}

/* ---- modes that keep the local mask ---- */
static void test_local_mask_modes(void)
{
	static const char *expect = "{\"result\":{\"version-rolling\":true,"
		"\"version-rolling.mask\":\"1fffe000\"},\"id\":1,\"error\":null,\"client_id\":7}";
	stratum_instance_t *client;
	static workbase_t pool_wb;

	/* Pool mode. Outside proxy mode the dispatcher waits for a current
	 * workbase before answering anything. */
	reset_world();
	ckpool.proxy = false;
	sdata.current_workbase = &pool_wb;
	client = new_miner(7);
	frame(client, CONFIGURE);
	CHECK(nreply == 1 && !strcmp(reply[0], expect), "pool mode: configure reply unchanged");
	if (nreply == 1 && strcmp(reply[0], expect))
		fprintf(stderr, "  got: %s\n", reply[0]);
	CHECK(!client->version_rolling, "pool mode: no proxy state recorded");

	/* Passthrough: the miner's messages go upstream unchanged */
	reset_world();
	ckpool.passthrough = true;
	sdata.current_workbase = &pool_wb;
	client = new_miner(7);
	frame(client, CONFIGURE);
	CHECK(nreply == 1 && !strcmp(reply[0], expect), "passthrough: configure reply unchanged");

	/* Pool mode keeps the local mask check on submits */
	reset_world();
	ckpool.proxy = false;
	client = new_miner(7);
	client->subscribed = true;
	{
		enum share_err err;
		bool ret;

		err = submit(client, "00002000", &ret);
		CHECK(err == SE_NO_WORKBASE, "pool mode: bits inside the local mask pass");
		err = submit(client, "20000000", &ret);
		CHECK(err == SE_INVALID_VERSION_MASK, "pool mode: bits outside the local mask rejected");
	}
}

int main(void)
{
	test_configure_intersection();
	test_configure_bound();
	test_bind_correction();
	test_submit_grant();
	test_grant_change();
	test_grant_change_subclient();
	test_local_mask_modes();
	if (failures) {
		fprintf(stderr, "proxy_vmask: %d of %d check(s) failed\n", failures, checks);
		return 1;
	}
	printf("proxy_vmask: all %d checks OK\n", checks);
	return 0;
}
