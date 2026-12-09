/* Client strings stored or logged as text. sanitise_printable() keeps
 * printable ASCII and turns every other byte into '?'; sanitise_client_str()
 * and strdup_client_str() also cap the string at CLIENT_STR_MAX bytes, the
 * form a user agent is stored in; sanitise_log_text() is what the logger
 * applies to each message, so no string in it can end the line. */
#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "libckpool.h"

static int fails;

#define CHECK(cond, ...) do { \
	if (!(cond)) { \
		fails++; \
		fprintf(stderr, "FAIL %s:%d: ", __FILE__, __LINE__); \
		fprintf(stderr, __VA_ARGS__); \
		fputc('\n', stderr); \
	} \
} while (0)

static void expect(const char *in, const char *want)
{
	char *s = strdup(in), *d = strdup_client_str(in);

	CHECK(sanitise_printable(s) == s, "sanitise_printable returns its argument");
	CHECK(!strcmp(s, want), "sanitise_printable(\"%s\") gave \"%s\", want \"%s\"", in, s, want);
	CHECK(d && !strcmp(d, want), "strdup_client_str(\"%s\") gave \"%s\", want \"%s\"",
	      in, d ? d : "(null)", want);
	free(s);
	free(d);
}

static void expect_log(const char *in, const char *want)
{
	char *s = strdup(in);

	sanitise_log_text(s);
	CHECK(!strcmp(s, want), "sanitise_log_text(\"%s\") gave \"%s\", want \"%s\"", in, s, want);
	free(s);
}

int main(void)
{
	char all[256], big[600], *d;
	int i;

	/* Printable ASCII passes untouched */
	expect("", "");
	expect("NiceHash/1.0.0", "NiceHash/1.0.0");
	expect("cgminer/4.12.1 (x86) [pool] {a=b}~", "cgminer/4.12.1 (x86) [pool] {a=b}~");

	/* A user agent that would forge a block line */
	expect("nicehash\n[2026-01-01 10:00:00.000] Solved and confirmed block 900000 by x.probe",
	       "nicehash?[2026-01-01 10:00:00.000] Solved and confirmed block 900000 by x.probe");
	expect("a\rb\r\nc", "a?b??c");
	expect("tab\there", "tab?here");
	expect("esc\x1b[2Jdel\x7f", "esc?[2Jdel?");
	/* Bytes above 0x7e, including UTF-8 sequences, are not printable ASCII */
	expect("caf\xc3\xa9", "caf??");
	expect("\x80\xff", "??");

	/* Every byte value: 0x20-0x7e kept, everything else replaced */
	for (i = 1; i < 256; i++)
		all[i - 1] = (char)i;
	all[255] = '\0';
	sanitise_printable(all);
	for (i = 1; i < 256; i++) {
		char want = (i >= 0x20 && i <= 0x7e) ? (char)i : '?';

		CHECK(all[i - 1] == want, "byte 0x%02x became 0x%02x", i, (unsigned char)all[i - 1]);
	}

	/* A long client string is cut to CLIENT_STR_MAX bytes, copied or in place */
	memset(big, 'A', sizeof(big) - 1);
	big[sizeof(big) - 1] = '\0';
	big[CLIENT_STR_MAX] = '\n';
	d = strdup_client_str(big);
	CHECK(d && strlen(d) == CLIENT_STR_MAX, "copy capped at %d, got %zu", CLIENT_STR_MAX,
	      d ? strlen(d) : 0);
	CHECK(d && !strchr(d, '\n'), "copy has no newline");
	free(d);
	big[CLIENT_STR_MAX - 1] = '\r';
	CHECK(sanitise_client_str(big) == big, "sanitise_client_str returns its argument");
	CHECK(strlen(big) == CLIENT_STR_MAX && big[CLIENT_STR_MAX - 1] == '?',
	      "in place capped at %d and sanitised", CLIENT_STR_MAX);

	CHECK(sanitise_printable(NULL) == NULL, "NULL passes through");
	CHECK(sanitise_client_str(NULL) == NULL, "NULL passes through the cap");
	CHECK(strdup_client_str(NULL) == NULL, "NULL copies to NULL");

	/* The logger: control bytes and DEL replaced, tab and high bytes kept */
	expect_log("ua 'x\n[2026-01-01 10:00:00.000] Solved' end",
		   "ua 'x?[2026-01-01 10:00:00.000] Solved' end");
	expect_log("cr\r lf\n esc\x1b del\x7f", "cr? lf? esc? del?");
	expect_log("tab\tkept caf\xc3\xa9", "tab\tkept caf\xc3\xa9");
	for (i = 1; i < 256; i++)
		all[i - 1] = (char)i;
	all[255] = '\0';
	sanitise_log_text(all);
	for (i = 1; i < 256; i++) {
		char want = ((i < 0x20 && i != '\t') || i == 0x7f) ? '?' : (char)i;

		CHECK(all[i - 1] == want, "log byte 0x%02x became 0x%02x", i, (unsigned char)all[i - 1]);
	}

	if (fails) {
		fprintf(stderr, "printable: %d failure(s)\n", fails);
		return 1;
	}
	puts("printable: client strings sanitised and capped; log text has no control byte");
	return 0;
}
