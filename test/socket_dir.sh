#!/bin/sh
# A config test (-T) refuses the same unsafe socket directories a real start
# does, when the directory already exists, and creates nothing when it doesn't:
# a world-writable directory, a symlink to a directory, and a directory owned
# by another user. The owner is only checked when not running as root, as root
# can't tell which user the daemon will run as.
#
# Exit codes follow the automake test protocol: 0 pass, 1 fail, 77 skip,
# 99 hard error.

CKPOOL=${CKPOOL:-../src/ckpool}
if [ ! -x "$CKPOOL" ]; then
	echo "socket_dir: $CKPOOL not built"
	exit 99
fi

tmp=$(mktemp -d "${TMPDIR:-/tmp}/socket_dir.XXXXXX") || exit 99
trap 'rm -rf "$tmp"' EXIT INT TERM
cat > "$tmp/test.conf" <<EOF
{
"btcd" : [ { "url" : "127.0.0.1:18443", "auth" : "user", "pass" : "pass" } ],
"btcaddress" : "bitcoincash:qpm2qsznhks23z7629mms6s4cwef74vcwvy22gdx6a",
"logdir" : "$tmp/logs"
}
EOF

failed=0

# expect <description> <0 to pass, 1 to refuse> <message or ""> <socket dir>
expect() {
	desc=$1 want=$2 msg=$3 dir=$4
	out=$("$CKPOOL" -T -c "$tmp/test.conf" -s "$dir" 2>&1)
	rc=$?
	if [ "$want" = 0 ] && [ "$rc" != 0 ]; then
		echo "FAIL: $desc: exit $rc"
		echo "$out"
		failed=1
	elif [ "$want" = 1 ] && { [ "$rc" = 0 ] || ! printf '%s\n' "$out" | grep -qF "$msg"; }; then
		echo "FAIL: $desc: exit $rc, expected \"$msg\""
		echo "$out"
		failed=1
	else
		echo "ok: $desc"
	fi
}

mkdir -m 0750 "$tmp/good"
expect "private directory" 0 "" "$tmp/good"

expect "missing directory" 0 "" "$tmp/missing"
if [ -e "$tmp/missing" ]; then
	echo "FAIL: a config test created the socket directory"
	failed=1
fi

mkdir "$tmp/open"
chmod 0757 "$tmp/open"
expect "world-writable directory" 1 "is writable by other users" "$tmp/open"

ln -s "$tmp/good" "$tmp/link"
expect "symlinked directory" 1 "is not a directory" "$tmp/link"
expect "symlinked directory with a trailing slash" 1 "is not a directory" "$tmp/link/"

if [ "$(id -u)" = 0 ]; then
	echo "skip: directory owned by another user (running as root)"
else
	# The root directory always exists and is owned by root
	expect "directory owned by another user" 1 "is owned by uid 0" "/"
fi

if [ -e "$tmp/logs" ]; then
	echo "FAIL: a config test created the log directory"
	failed=1
fi

exit $failed
