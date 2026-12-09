/* parse_version_mask(): the version_mask config string accepts 1 to 8 hex
 * digits in either case and rejects everything else without touching the
 * output. */
#include "config.h"

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include "libckpool.h"

static int fails;

static void ok(const char *in, uint32_t want)
{
	uint32_t got = 0xdeadbeef;

	if (!parse_version_mask(in, &got) || got != want) {
		fprintf(stderr, "FAIL: \"%s\" -> %08x, want %08x\n", in, got, want);
		fails++;
	}
}

static void bad(const char *in)
{
	uint32_t got = 0xdeadbeef;

	if (parse_version_mask(in, &got) || got != 0xdeadbeef) {
		fprintf(stderr, "FAIL: \"%s\" should be rejected\n", in ? in : "(null)");
		fails++;
	}
}

int main(void)
{
	ok("0", 0);
	ok("00000000", 0);
	ok("1fffe000", 0x1fffe000);
	ok("1FFFE000", 0x1fffe000);

	ok("e000", 0xe000);
	ok("E000", 0xe000);
	ok("1fffffe0", 0x1fffffe0);
	ok("ffffffff", 0xffffffff);
	ok("1", 1);
	ok("abc", 0xabc);

	bad("");
	bad("xyz");
	bad("1fffe00g");
	bad("123456789");
	bad("0x1fffe000");
	bad(" 1fffe000");
	bad("-1");
	bad(NULL);

	if (fails)
		return 1;
	printf("version_mask: all checks passed\n");
	return 0;
}
