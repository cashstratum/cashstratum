/* conf_key_is_secret(): credential-bearing configuration keys are recognised
 * so their values stay out of the debug log, and ordinary keys are not. */
#include "config.h"

#include <stdio.h>

#include "libckpool.h"

static int fails;

static void want(const char *key, bool secret)
{
	if (conf_key_is_secret(key) != secret) {
		fprintf(stderr, "FAIL: \"%s\" secret=%d, want %d\n",
			key ? key : "(null)", !secret, secret);
		fails++;
	}
}

int main(void)
{
	want("pass", true);
	want("PASS", true);
	want("auth", true);
	want("Auth", true);
	want("password", true);
	want("rpcpassword", true);
	want("api_secret", true);
	want("notify_token", true);
	want("sv2_authority_key", true);
	want("sv2_static_key", true);
	want("private_key", true);
	want("key", true);

	want("url", false);
	want("serverurl", false);
	want("btcsig", false);
	want("bchaddress", false);
	want("pooladdress", false);
	want("authorised", false);
	want("mindiff", false);
	want("logdir", false);
	want("zmqblock", false);
	want("jds", false);
	want("", false);
	want(NULL, false);

	/* Inter-process commands that carry a credential are logged by name */
	if (!cmd_carries_secret("subscribe={\"proxy\":0,\"pass\":\"x\"}") ||
	    !cmd_carries_secret("addproxy={\"url\":\"u\",\"pass\":\"x\"}") ||
	    !cmd_carries_secret("globaluser=0:1:2:user,pass")) {
		fprintf(stderr, "FAIL: a credential-bearing command was not recognised\n");
		fails++;
	}
	if (cmd_carries_secret("update") || cmd_carries_secret("stats") ||
	    cmd_carries_secret("getbase") || cmd_carries_secret(NULL)) {
		fprintf(stderr, "FAIL: an ordinary command was treated as secret\n");
		fails++;
	}

	if (fails)
		return 1;
	printf("conf_secret: all checks passed\n");
	return 0;
}
