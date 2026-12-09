/*
 * Copyright 2026 Con Kolivas
 *
 * This program is free software; you can redistribute it and/or modify it
 * under the terms of the GNU General Public License as published by the Free
 * Software Foundation; either version 3 of the License, or (at your option)
 * any later version.  See COPYING for more details.
 *
 * Work from an upstream pool: a notify and a subscribe reply are only taken
 * when every hex field really is hex, and each upstream keeps at most
 * MAX_WORKBASES notifies, losing its own oldest rather than another's.
 */
#include "config.h"
#include <assert.h>
#include <ctype.h>
#include <stdio.h>

#include "../src/generator.c"

/* The daemon defines these in ckpool.c, which this test does not link. */
ckpool_t ckpool;

static int sent_notifies;
static const char *upstream_line;

void logmsg(int __maybe_unused loglevel, const char __maybe_unused *fmt, ...)
{
}

/* Messages to the stratifier: only count the notifies */
void _queue_proc(proc_instance_t __maybe_unused *pi, const char *msg,
		 const char __maybe_unused *file, const char __maybe_unused *func,
		 const int __maybe_unused line)
{
	if (!strncmp(msg, "notify=", 7))
		sent_notifies++;
}

/* The upstream's next line, as the daemon's socket reader would return it */
int read_socket_line(connsock_t *cs, float __maybe_unused *timeout)
{
	if (!upstream_line)
		return -1;
	free(cs->buf);
	cs->buf = strdup(upstream_line);
	upstream_line = NULL;
	return strlen(cs->buf);
}

/* The result of a JSON-RPC reply, as the daemon's own helper takes it */
yyjson_doc *yyjson_msg_result(const char *msg, yyjson_val **res_val, yyjson_val **err_val)
{
	yyjson_doc *doc = yyjson_read(msg, strlen(msg), 0);
	yyjson_val *root;

	*res_val = *err_val = NULL;
	if (!doc)
		return NULL;
	root = yyjson_doc_get_root(doc);
	*err_val = yyjson_obj_get(root, "error");
	*res_val = yyjson_obj_get(root, "result");
	if (yyjson_is_null(*res_val))
		*res_val = NULL;
	return doc;
}

#ifdef HAVE_SV2
void sv2_jdc_template_put(struct sv2_jdc_template __maybe_unused *t) {}
void sv2_jdc_pool_tip_clear(int __maybe_unused proxy_id) {}
void sv2_noise_session_free(sv2_noise_session_t __maybe_unused *s) {}
#endif

#define PREVHASH "00000000000000000a1b2c3d4e5f60718293a4b5c6d7e8f90123456789abcdef"
#define MERKLE "f0e1d2c3b4a5968778695a4b3c2d1e0f00112233445566778899aabbccddeeff"

/* Feed proxi one mining.notify params array, returning what parse_notify()
 * made of it, and checking that only a taken notify reaches the stratifier */
static bool notify(proxy_instance_t *proxi, const char *prevhash, const char *coinb2,
		   const char *merkle)
{
	char json[1024];
	int before = sent_notifies;
	yyjson_doc *doc;
	bool ret;

	snprintf(json, sizeof(json),
		 "[\"job\",\"%s\",\"01000000010000\",\"%s\",[\"%s\"],"
		 "\"20000000\",\"1d00ffff\",\"5f5e1000\",true]",
		 prevhash, coinb2, merkle);
	doc = yyjson_read(json, strlen(json), 0);
	assert(doc);
	ret = parse_notify(proxi, yyjson_doc_get_root(doc));
	yyjson_doc_free(doc);
	assert(sent_notifies == before + (ret ? 1 : 0));
	return ret;
}

static void test_notify_hex(proxy_instance_t *proxi)
{
	char upper[sizeof(PREVHASH)], bad[sizeof(PREVHASH)];
	unsigned int i;

	assert(notify(proxi, PREVHASH, "ffffffff", MERKLE));
	for (i = 0; i < sizeof(upper); i++)
		upper[i] = toupper((unsigned char)PREVHASH[i]);
	assert(notify(proxi, upper, "FFFFFFFF", MERKLE));
	/* An empty coinb2 is whole bytes of hex, none of them */
	assert(notify(proxi, PREVHASH, "", MERKLE));

	/* Right length, but not hex */
	memcpy(bad, PREVHASH, sizeof(bad));
	bad[10] = 'g';
	assert(!notify(proxi, bad, "ffffffff", MERKLE));
	memcpy(bad, MERKLE, sizeof(bad));
	bad[63] = 'x';
	assert(!notify(proxi, PREVHASH, "ffffffff", bad));
	assert(!notify(proxi, PREVHASH, "ffffzz", MERKLE));
}

/* Give parse_subscribe() a subscribe reply with this enonce1, returning
 * what it made of it */
static bool subscribe(proxy_instance_t *proxi, const char *enonce1)
{
	connsock_t cs = {0};
	char reply[256];
	bool ret;

	snprintf(reply, sizeof(reply),
		 "{\"id\":1,\"result\":[[[\"mining.notify\",\"1\"]],\"%s\",4],\"error\":null}",
		 enonce1);
	upstream_line = reply;
	ret = parse_subscribe(&cs, proxi);
	free(cs.buf);
	return ret;
}

static void test_subscribe_enonce1(proxy_instance_t *proxi)
{
	assert(subscribe(proxi, "a1B2c3D4"));
	assert(!strcmp(proxi->enonce1, "a1B2c3D4") && proxi->nonce1len == 4);
	/* Half a byte, or not hex: the previous enonce1 stays */
	assert(!subscribe(proxi, "a1b2c"));
	assert(!subscribe(proxi, "a1b2zz"));
	assert(!strcmp(proxi->enonce1, "a1B2c3D4") && proxi->nonce1len == 4);
}

static int count_source(gdata_t *gdata, const proxy_instance_t *proxi)
{
	int64_t key = (int64_t)proxi->id << 32 | (uint32_t)proxi->subid;
	struct notify_source *source;

	HASH_FIND_I64(gdata->notify_sources, &key, source);
	return source ? source->count : 0;
}

static void test_notify_eviction(gdata_t *gdata, proxy_instance_t *a, proxy_instance_t *b)
{
	notify_instance_t *ni;
	int64_t first_a, other, i;

	/* Start from nothing */
	age_notifies(gdata, time(NULL) + 601);
	while (gdata->notify_instances) {
		notify_instance_t *dead = NULL;

		mutex_lock(&gdata->notify_lock);
		__del_notify(gdata, gdata->notify_instances, &dead);
		mutex_unlock(&gdata->notify_lock);
		clear_notifies(dead);
	}

	assert(notify(b, PREVHASH, "ffffffff", MERKLE));
	other = gdata->proxy_notify_id - 1;
	first_a = gdata->proxy_notify_id;
	for (i = 0; i < MAX_WORKBASES; i++)
		assert(notify(a, PREVHASH, "ffffffff", MERKLE));
	assert(count_source(gdata, a) == MAX_WORKBASES && count_source(gdata, b) == 1);
	assert(HASH_COUNT(gdata->notify_instances) == MAX_WORKBASES + 1);

	/* One more from a takes exactly a's oldest */
	assert(notify(a, PREVHASH, "ffffffff", MERKLE));
	assert(count_source(gdata, a) == MAX_WORKBASES && count_source(gdata, b) == 1);
	assert(HASH_COUNT(gdata->notify_instances) == MAX_WORKBASES + 1);
	HASH_FIND_I64(gdata->notify_instances, &first_a, ni);
	assert(!ni);
	i = first_a + 1;
	HASH_FIND_I64(gdata->notify_instances, &i, ni);
	assert(ni);
	HASH_FIND_I64(gdata->notify_instances, &other, ni);
	assert(ni && ni->source->key == ((int64_t)b->id << 32 | (uint32_t)b->subid));
}

int main(void)
{
	proxy_instance_t a = {0}, b = {0};
	gdata_t gdata = {0};

	mutex_init(&gdata.notify_lock);
	ckpool.gdata = &gdata;
	a.parent = &a;
	a.id = 1;
	b.parent = &b;
	b.id = 2;

	test_notify_hex(&a);
	test_subscribe_enonce1(&a);
	test_notify_eviction(&gdata, &a, &b);
	puts("proxy_notify: all OK");
	return 0;
}
