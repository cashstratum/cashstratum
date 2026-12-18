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
 *
 * Version rolling with an upstream: mining.configure goes first, its grant is
 * limited to our own mask and is zero for anything but an explicit mask, a
 * late reply is never taken for another one, mining.set_version_mask replaces
 * the grant, and a share goes upstream with its version bits or not at all.
 * An upstream that never answers the offer isn't offered it again, nor is one
 * that hangs up on it twice in a row, and nothing it sent before hanging up
 * outlives that connection.
 */
#include "config.h"
#include <assert.h>
#include <ctype.h>
#include <arpa/inet.h>
#include <netinet/in.h>
#include <stdarg.h>
#include <stdio.h>

#include "../src/generator.c"

/* The daemon defines these in ckpool.c, which this test does not link. */
ckpool_t ckpool;

static int sent_notifies;

/* Lines the upstream sends, in order. A NULL entry is a read that times out
 * with nothing to read, as is reading past the last line, and HANGUP is the
 * connection failing. */
#define MAX_UPSTREAM_LINES 8
static const char HANGUP[] = "";
static const char *upstream_lines[MAX_UPSTREAM_LINES];
static int upstream_count, upstream_next;

/* What we sent upstream, and the last version mask the stratifier was told */
#define MAX_SENT 8
static char *sent_upstream[MAX_SENT];
static int sent_count;
static char *stratifier_vmask;
static char *stratifier_subscribe;

void logmsg(int __maybe_unused loglevel, const char __maybe_unused *fmt, ...)
{
}

/* Messages to the stratifier: count the notifies, keep the subscription and
 * the version mask */
void _queue_proc(proc_instance_t __maybe_unused *pi, const char *msg,
		 const char __maybe_unused *file, const char __maybe_unused *func,
		 const int __maybe_unused line)
{
	if (!strncmp(msg, "notify=", 7))
		sent_notifies++;
	else if (!strncmp(msg, "vmask=", 6)) {
		free(stratifier_vmask);
		stratifier_vmask = strdup(msg);
	} else if (!strncmp(msg, "subscribe=", 10)) {
		free(stratifier_subscribe);
		stratifier_subscribe = strdup(msg);
	}
}

static void upstream_sends(int count, ...)
{
	va_list ap;
	int i;

	assert(count <= MAX_UPSTREAM_LINES);
	va_start(ap, count);
	for (i = 0; i < count; i++)
		upstream_lines[i] = va_arg(ap, const char *);
	va_end(ap);
	upstream_count = count;
	upstream_next = 0;
}

/* The upstream's next line, as the daemon's socket reader would return it */
int read_socket_line(connsock_t *cs, float __maybe_unused *timeout)
{
	const char *line;

	if (upstream_next >= upstream_count)
		return 0;
	line = upstream_lines[upstream_next++];
	if (!line)
		return 0;
	if (line == HANGUP)
		return -1;
	free(cs->buf);
	cs->buf = strdup(line);
	return strlen(cs->buf);
}

/* A message to the upstream: keep it to check what was sent */
bool _send_yyjson_msg(connsock_t __maybe_unused *cs, yyjson_mut_doc *doc,
		      const char __maybe_unused *file, const char __maybe_unused *func,
		      const int __maybe_unused line)
{
	assert(doc && sent_count < MAX_SENT);
	sent_upstream[sent_count++] = yyjson_mut_write(doc, 0, NULL);
	return true;
}

/* Reached only through a passthrough reconnect, which no test here makes */
int set_sendbufsize(const int __maybe_unused fd, const int len)
{
	return len;
}

int set_recvbufsize(const int __maybe_unused fd, const int len)
{
	return len;
}

static void clear_sent(void)
{
	while (sent_count)
		free(sent_upstream[--sent_count]);
	free(stratifier_vmask);
	stratifier_vmask = NULL;
	free(stratifier_subscribe);
	stratifier_subscribe = NULL;
}

/* Drop whatever was kept on proxi for later parsing, returning how many */
static int clear_kept_lines(proxy_instance_t *proxi)
{
	char *buf;
	int lines = 0;

	while ((buf = cached_proxy_line(proxi))) {
		free(buf);
		lines++;
	}
	return lines;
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
	upstream_sends(1, reply);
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

#define LOCAL_MASK 0x1fffe000u
#define SUBSCRIBE_REPLY "{\"id\":0,\"result\":[[[\"mining.notify\",\"1\"]],\"a1b2c3d4\",4],\"error\":null}"
#define CONFIGURE_GRANT(mask) \
	"{\"id\":-1,\"result\":{\"version-rolling\":true,\"version-rolling.mask\":\"" mask "\"},\"error\":null}"

static void test_configure_request(void)
{
	yyjson_mut_doc *doc;
	char *json;

	doc = configure_request(LOCAL_MASK);
	json = yyjson_mut_write(doc, 0, NULL);
	assert(!strcmp(json, "{\"id\":-1,\"method\":\"mining.configure\",\"params\":[[\"version-rolling\"],"
		       "{\"version-rolling.mask\":\"1fffe000\",\"version-rolling.min-bit-count\":2}]}"));
	free(json);
	yyjson_mut_doc_free(doc);

	/* Never ask for more bits than the mask has */
	doc = configure_request(0x00002000);
	json = yyjson_mut_write(doc, 0, NULL);
	assert(strstr(json, "\"version-rolling.mask\":\"00002000\",\"version-rolling.min-bit-count\":1}"));
	free(json);
	yyjson_mut_doc_free(doc);
}

/* Run offer_version_rolling() against an upstream answering with reply, which
 * may be NULL for no answer or HANGUP, returning the outcome */
static enum configure_result configure(proxy_instance_t *proxi, const char *reply)
{
	connsock_t cs = {0};
	enum configure_result ret;

	clear_sent();
	set_version_grant(proxi, 0xffffffff);
	upstream_sends(1, reply);
	ret = offer_version_rolling(&cs, proxi);
	free(cs.buf);
	/* The request goes first and alone */
	assert(sent_count == 1 && strstr(sent_upstream[0], "\"method\":\"mining.configure\""));
	clear_sent();
	return ret;
}

static bool answered(proxy_instance_t *proxi, const char *reply)
{
	return configure(proxi, reply) == CONFIGURE_ANSWERED;
}

static void test_configure_grant(proxy_instance_t *proxi)
{
	connsock_t cs = {0};

	ckpool.version_mask = LOCAL_MASK;
	assert(answered(proxi, CONFIGURE_GRANT("1fffe000")));
	assert(version_grant(proxi) == 0x1fffe000);
	/* A narrower grant is taken as given */
	assert(answered(proxi, CONFIGURE_GRANT("00ffe000")));
	assert(version_grant(proxi) == 0x00ffe000);
	/* Never wider than our own mask */
	assert(answered(proxi, CONFIGURE_GRANT("ffffffff")));
	assert(version_grant(proxi) == LOCAL_MASK);
	ckpool.version_mask = 0x00fff000;
	assert(answered(proxi, CONFIGURE_GRANT("1fffe000")));
	assert(version_grant(proxi) == 0x00ffe000);
	ckpool.version_mask = LOCAL_MASK;

	/* Answered, but nothing granted */
	assert(answered(proxi, "{\"id\":-1,\"result\":null,\"error\":[20,\"Unsupported\",null]}"));
	assert(version_grant(proxi) == 0);
	assert(answered(proxi, "{\"id\":-1,\"result\":{\"version-rolling\":false},\"error\":null}"));
	assert(version_grant(proxi) == 0);
	assert(answered(proxi, "{\"id\":-1,\"result\":null,\"error\":null}"));
	assert(version_grant(proxi) == 0);
	assert(answered(proxi, "{\"id\":-1,\"result\":{\"version-rolling\":true},\"error\":null}"));
	assert(version_grant(proxi) == 0);
	assert(answered(proxi, CONFIGURE_GRANT("1fffe00g")));
	assert(version_grant(proxi) == 0);
	assert(answered(proxi, CONFIGURE_GRANT("11fffe000")));
	assert(version_grant(proxi) == 0);
	assert(answered(proxi, "{\"id\":-1,\"result\":{\"version-rolling\":true,\"version-rolling.mask\":536862720},\"error\":null}"));
	assert(version_grant(proxi) == 0);

	/* No answer in time, or the upstream hung up */
	assert(configure(proxi, NULL) == CONFIGURE_SILENT);
	assert(version_grant(proxi) == 0);
	assert(configure(proxi, HANGUP) == CONFIGURE_LOST);
	assert(version_grant(proxi) == 0);

	/* Other lines while waiting are kept for later, in order */
	clear_sent();
	upstream_sends(3, "{\"id\":null,\"method\":\"mining.set_difficulty\",\"params\":[8]}",
		       "{\"id\":7,\"result\":true,\"error\":null}", CONFIGURE_GRANT("1fffe000"));
	assert(offer_version_rolling(&cs, proxi) == CONFIGURE_ANSWERED);
	assert(version_grant(proxi) == 0x1fffe000);
	assert(strstr(proxi->recvd_lines->buf, "mining.set_difficulty"));
	assert(clear_kept_lines(proxi) == 2);
	free(cs.buf);
	clear_sent();
}

/* subscribe_stratum() with these upstream lines, returning what was sent */
static bool subscribe_with(proxy_instance_t *proxi, int count, ...)
{
	connsock_t cs = {0};
	va_list ap;
	bool ret;
	int i;

	assert(count <= MAX_UPSTREAM_LINES);
	clear_sent();
	va_start(ap, count);
	for (i = 0; i < count; i++)
		upstream_lines[i] = va_arg(ap, const char *);
	va_end(ap);
	upstream_count = count;
	upstream_next = 0;
	proxi->no_params = false;
	ret = subscribe_stratum(&cs, proxi);
	free(cs.buf);
	return ret;
}

static void test_configure_first(proxy_instance_t *proxi)
{
	/* Configure, then subscribe, with the grant settled */
	ckpool.version_mask = LOCAL_MASK;
	assert(subscribe_with(proxi, 2, CONFIGURE_GRANT("00ffe000"), SUBSCRIBE_REPLY));
	assert(sent_count == 2);
	assert(strstr(sent_upstream[0], "\"method\":\"mining.configure\""));
	assert(strstr(sent_upstream[1], "\"method\":\"mining.subscribe\""));
	assert(version_grant(proxi) == 0x00ffe000);

	/* No mask of our own: no configure, nothing granted */
	ckpool.version_mask = 0;
	set_version_grant(proxi, 0x1fffe000);
	assert(subscribe_with(proxi, 1, SUBSCRIBE_REPLY));
	assert(sent_count == 1 && strstr(sent_upstream[0], "\"method\":\"mining.subscribe\""));
	assert(version_grant(proxi) == 0);

	/* A configure reply arriving after the wait isn't the subscribe reply */
	ckpool.version_mask = LOCAL_MASK;
	assert(subscribe_with(proxi, 3, NULL, CONFIGURE_GRANT("1fffe000"), SUBSCRIBE_REPLY));
	assert(sent_count == 2);
	assert(version_grant(proxi) == 0);
	assert(!proxi->recvd_lines);
	assert(proxi->no_configure);

	/* Having never answered, it isn't asked again */
	set_version_grant(proxi, 0x1fffe000);
	assert(subscribe_with(proxi, 1, SUBSCRIBE_REPLY));
	assert(sent_count == 1 && strstr(sent_upstream[0], "\"method\":\"mining.subscribe\""));
	assert(version_grant(proxi) == 0);
	proxi->no_configure = false;
	clear_sent();
}

/* A listening loopback socket for connect_proxy() to reach, with its port
 * written to port */
static int loopback_listener(char *port, const size_t len)
{
	struct sockaddr_in addr = {0};
	socklen_t addrlen = sizeof(addr);
	int fd, ret;

	fd = socket(AF_INET, SOCK_STREAM, 0);
	assert(fd >= 0);
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
	ret = bind(fd, (struct sockaddr *)&addr, sizeof(addr));
	assert(!ret);
	/* Room for every reconnect a test makes, none of which is accepted */
	ret = listen(fd, 8);
	assert(!ret);
	ret = getsockname(fd, (struct sockaddr *)&addr, &addrlen);
	assert(!ret);
	snprintf(port, len, "%d", ntohs(addr.sin_port));
	return fd;
}

static void test_configure_lost(proxy_instance_t *proxi)
{
	connsock_t cs = {0};
	char port[8];
	int listener;

	/* The upstream pushes a mask, then hangs up before answering. The
	 * reconnect has to reach somewhere, so it reaches a local listener. */
	listener = loopback_listener(port, sizeof(port));
	proxi->epfd = epoll_create1(0);
	assert(proxi->epfd >= 0);
	cs.fd = -1;
	cs.url = strdup("127.0.0.1");
	cs.port = strdup(port);
	ckpool.version_mask = LOCAL_MASK;
	set_version_grant(proxi, 0);
	proxi->no_params = false;
	proxi->no_configure = false;
	proxi->configure_losses = 0;
	clear_sent();
	upstream_sends(3, "{\"id\":null,\"method\":\"mining.set_version_mask\",\"params\":[\"1fffe000\"]}",
		       HANGUP, SUBSCRIBE_REPLY);
	assert(subscribe_stratum(&cs, proxi));
	assert(cs.fd > 0);
	assert(sent_count == 2);
	assert(strstr(sent_upstream[0], "\"method\":\"mining.configure\""));
	assert(strstr(sent_upstream[1], "\"method\":\"mining.subscribe\""));
	/* Subscribed without it, and the dropped connection's mask is gone
	 * rather than left for the authorise to apply */
	assert(version_grant(proxi) == 0);
	assert(!proxi->recvd_lines);
	/* One loss may be a passing fault, so the next connect offers again */
	assert(!proxi->no_configure);
	assert(proxi->configure_losses == 1);

	/* An answer in between starts the count again */
	clear_sent();
	upstream_sends(2, CONFIGURE_GRANT("00ffe000"), SUBSCRIBE_REPLY);
	assert(subscribe_stratum(&cs, proxi));
	assert(sent_count == 2);
	assert(strstr(sent_upstream[0], "\"method\":\"mining.configure\""));
	assert(version_grant(proxi) == 0x00ffe000);
	assert(proxi->configure_losses == 0);
	assert(!proxi->no_configure);

	/* So one more loss is again only the first */
	clear_sent();
	upstream_sends(2, HANGUP, SUBSCRIBE_REPLY);
	assert(subscribe_stratum(&cs, proxi));
	assert(sent_count == 2);
	assert(strstr(sent_upstream[0], "\"method\":\"mining.configure\""));
	assert(version_grant(proxi) == 0);
	assert(proxi->configure_losses == 1);
	assert(!proxi->no_configure);

	/* A second loss in a row withdraws the offer */
	clear_sent();
	upstream_sends(2, HANGUP, SUBSCRIBE_REPLY);
	assert(subscribe_stratum(&cs, proxi));
	assert(sent_count == 2);
	assert(strstr(sent_upstream[0], "\"method\":\"mining.configure\""));
	assert(strstr(sent_upstream[1], "\"method\":\"mining.subscribe\""));
	assert(version_grant(proxi) == 0);
	assert(proxi->no_configure);

	/* And it isn't offered on the next connect */
	clear_sent();
	upstream_sends(1, SUBSCRIBE_REPLY);
	assert(subscribe_stratum(&cs, proxi));
	assert(sent_count == 1 && strstr(sent_upstream[0], "\"method\":\"mining.subscribe\""));
	assert(version_grant(proxi) == 0);

	close(cs.fd);
	close(listener);
	close(proxi->epfd);
	proxi->epfd = 0;
	proxi->no_configure = false;
	proxi->configure_losses = 0;
	free(cs.buf);
	free(cs.url);
	free(cs.port);
	clear_sent();
}

/* auth_stratum() with these upstream lines */
static bool authorise_with(proxy_instance_t *proxi, const char *first, const char *second)
{
	connsock_t cs = {0};
	bool ret;

	clear_sent();
	upstream_sends(2, first, second);
	ret = auth_stratum(&cs, proxi);
	free(cs.buf);
	assert(sent_count == 1 && strstr(sent_upstream[0], "\"method\":\"mining.authorize\""));
	return ret;
}

static void test_authorise(proxy_instance_t *proxi)
{
	const char *granted = "{\"id\":42,\"result\":true,\"error\":null}";
	const char *refused = "{\"id\":42,\"result\":false,\"error\":null}";

	ckpool.version_mask = LOCAL_MASK;
	/* A late configure reply is skipped; the authorise reply decides */
	set_version_grant(proxi, 0);
	assert(authorise_with(proxi, CONFIGURE_GRANT("1fffe000"), granted));
	assert(version_grant(proxi) == 0);
	assert(!authorise_with(proxi, CONFIGURE_GRANT("1fffe000"), refused));
	/* Even one shaped like a failure */
	assert(authorise_with(proxi, "{\"id\":-1,\"result\":null,\"error\":[20,\"Unsupported\",null]}",
			      granted));

	/* A new mask pushed during authorise doesn't fail it */
	assert(authorise_with(proxi, "{\"id\":null,\"method\":\"mining.set_version_mask\",\"params\":[\"00ffe000\"]}",
			      granted));
	assert(version_grant(proxi) == 0x00ffe000);
	assert(stratifier_vmask && strstr(stratifier_vmask, "\"version_mask\":16769024"));
	clear_sent();
}

/* parse_method() on mining.set_version_mask with this mask */
static bool set_version_mask(proxy_instance_t *proxi, const char *mask)
{
	char msg[128];

	clear_sent();
	snprintf(msg, sizeof(msg),
		 "{\"id\":null,\"method\":\"mining.set_version_mask\",\"params\":[\"%s\"]}", mask);
	return parse_method(proxi, msg);
}

static void test_set_version_mask(proxy_instance_t *proxi)
{
	char expect[128];

	ckpool.version_mask = LOCAL_MASK;
	set_version_grant(proxi, 0);
	assert(set_version_mask(proxi, "1fffe000"));
	assert(version_grant(proxi) == 0x1fffe000);
	snprintf(expect, sizeof(expect), "vmask={\"proxy\":%d,\"subproxy\":%d,\"version_mask\":%u}",
		 proxi->parent->id, proxi->subid, 0x1fffe000u);
	assert(stratifier_vmask && !strcmp(stratifier_vmask, expect));

	/* Limited to our own mask, the top bit included */
	ckpool.version_mask = 0xffffffff;
	assert(set_version_mask(proxi, "e0000000"));
	assert(version_grant(proxi) == 0xe0000000);
	assert(strstr(stratifier_vmask, "\"version_mask\":3758096384}"));
	ckpool.version_mask = LOCAL_MASK;
	assert(set_version_mask(proxi, "ffffffff"));
	assert(version_grant(proxi) == LOCAL_MASK);

	/* Narrowed to nothing, and unparseable, both grant nothing */
	assert(set_version_mask(proxi, "00000000"));
	assert(version_grant(proxi) == 0);
	assert(strstr(stratifier_vmask, "\"version_mask\":0}"));
	set_version_grant(proxi, LOCAL_MASK);
	assert(set_version_mask(proxi, "zz"));
	assert(version_grant(proxi) == 0);
	assert(stratifier_vmask);

	/* A late configure reply is consumed and changes nothing */
	set_version_grant(proxi, 0x00ffe000);
	assert(parse_method(proxi, CONFIGURE_GRANT("1fffe000")));
	assert(version_grant(proxi) == 0x00ffe000);
	/* Any other reply is still left to the share parser */
	assert(!parse_method(proxi, "{\"id\":1,\"result\":true,\"error\":null}"));
	clear_sent();
}

/* The version mask the stratifier hears with a subscription */
static bool subscribed_mask(proxy_instance_t *proxi, const uint32_t mask)
{
	char expect[64];

	clear_sent();
	send_subscribe(proxi);
	snprintf(expect, sizeof(expect), ",\"version_mask\":%u}", mask);
	return stratifier_subscribe && strstr(stratifier_subscribe, expect) &&
		strlen(strstr(stratifier_subscribe, expect)) == strlen(expect);
}

static void test_send_subscribe(proxy_instance_t *proxi)
{
	ckpool.version_mask = LOCAL_MASK;
	set_version_grant(proxi, 0x00ffe000);
	assert(subscribed_mask(proxi, 0x00ffe000));
	set_version_grant(proxi, 0);
	assert(subscribed_mask(proxi, 0));
	ckpool.version_mask = 0xffffffff;
	set_version_grant(proxi, 0xe0000000);
	assert(subscribed_mask(proxi, 0xe0000000));
	ckpool.version_mask = LOCAL_MASK;
#ifdef HAVE_SV2
	/* An SV2 upstream takes the miner's bits in every share: our own mask */
	proxi->sv2 = true;
	set_version_grant(proxi, 0);
	assert(subscribed_mask(proxi, LOCAL_MASK));
	proxi->sv2 = false;
#endif
	clear_sent();
}

/* The upstream mining.submit for a share with these version bits */
static char *submit_json(const uint32_t bits)
{
	yyjson_mut_doc *doc = yyjson_mut_doc_new(NULL);
	yyjson_mut_val *jobid = yyjson_mut_str(doc, "6a");
	char *json;

	yyjson_mut_doc_set_root(doc, submit_request(doc, "worker", jobid, "0000000100000002",
						    "5f5e1000", "deadbeef", 77, bits));
	json = yyjson_mut_write(doc, 0, NULL);
	yyjson_mut_doc_free(doc);
	return json;
}

static void test_submit(void)
{
	yyjson_mut_doc *doc;
	char *json, *plain;

	/* No bits: the same five parameters as a share always had */
	doc = yyjson_mut_doc_new(NULL);
	yyjson_mut_doc_set_root(doc, yyjson_mut_pack_val(doc, "{s[sosss]sIss}", "params", "worker",
		yyjson_mut_str(doc, "6a"), "0000000100000002", "5f5e1000", "deadbeef",
		"id", (int64_t)77, "method", "mining.submit"));
	plain = yyjson_mut_write(doc, 0, NULL);
	yyjson_mut_doc_free(doc);
	json = submit_json(0);
	assert(!strcmp(json, plain));
	assert(!strcmp(json, "{\"params\":[\"worker\",\"6a\",\"0000000100000002\",\"5f5e1000\",\"deadbeef\"],"
		       "\"id\":77,\"method\":\"mining.submit\"}"));
	free(json);
	free(plain);

	/* Rolled: the miner's bits as an eight digit sixth parameter */
	json = submit_json(0x00002000);
	assert(!strcmp(json, "{\"params\":[\"worker\",\"6a\",\"0000000100000002\",\"5f5e1000\",\"deadbeef\","
		       "\"00002000\"],\"id\":77,\"method\":\"mining.submit\"}"));
	free(json);

	/* Only bits within the current grant may go upstream */
	assert(version_bits_granted(0, 0));
	assert(version_bits_granted(0, 0x1fffe000));
	assert(version_bits_granted(0x00002000, 0x1fffe000));
	assert(version_bits_granted(0x1fffe000, 0x1fffe000));
	assert(!version_bits_granted(0x00002000, 0));
	assert(!version_bits_granted(0x10000000, 0x00ffe000));
	assert(!version_bits_granted(0x20000000, 0x1fffe000));
	assert(!version_bits_granted(0x00001000, 0x1fffe000));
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

	a.baseurl = a.url = "stratum+tcp://upstream.invalid:3333";
	a.auth = "worker";
	a.pass = "x";
	test_configure_request();
	test_configure_grant(&a);
	test_configure_first(&a);
	test_configure_lost(&a);
	test_authorise(&a);
	test_set_version_mask(&a);
	test_send_subscribe(&a);
	test_submit();
	puts("proxy_notify: all OK");
	return 0;
}
