#!/bin/bash
# Checks the server image against the usages documented for the official image
# (https://github.com/mumble-voip/mumble-docker README), so it stays a drop-in for it, plus the upgrade
# paths from this image's own earlier releases.
#
#   docker/test-server-image.sh <image>
#
#   DOCKER=podman      container CLI to use (default: docker)
#   UPSTREAM=1         skip the checks for this image's own legacy layout, to run the suite against
#                      mumblevoip/mumble-server itself as a reference
#
# Needs python3 on the host (to check the SuperUser password hash in the copied-out database).
set -euo pipefail

IMAGE="${1:?usage: $0 <image>}"
DOCKER="${DOCKER:-docker}"
UPSTREAM="${UPSTREAM:-0}"
PREFIX="mvtest-$$"
WORK="$(mktemp -d)"
FAILED=0
CONTAINERS=()
VOLUMES=()

cleanup() {
	for c in "${CONTAINERS[@]}"; do "$DOCKER" rm -f "$c" > /dev/null 2>&1 || true; done
	for v in "${VOLUMES[@]}"; do "$DOCKER" volume rm -f "$v" > /dev/null 2>&1 || true; done
	rm -rf "$WORK"
}
trap cleanup EXIT

pass() { echo "  ok   $*"; }
fail() {
	echo "  FAIL $*"
	FAILED=$((FAILED + 1))
}
check() { # check <description> <command...>
	local what="$1"
	shift
	if "$@"; then pass "$what"; else fail "$what"; fi
}

volume() { # volume <name> -> creates and tracks a named volume
	local v="${PREFIX}-$1"
	"$DOCKER" volume create "$v" > /dev/null
	VOLUMES+=("$v")
	echo "$v"
}

# start <name> <docker run args...>: starts detached and waits for the server to listen.
start() {
	local name="${PREFIX}-$1"
	shift
	CONTAINERS+=("$name")
	"$DOCKER" run -d --name "$name" "$@" > /dev/null
	for _ in $(seq 1 60); do
		if logs_have "$name" "Server listening on"; then
			echo "$name"
			return 0
		fi
		if [ "$("$DOCKER" inspect -f '{{.State.Running}}' "$name" 2> /dev/null)" != "true" ]; then
			break
		fi
		sleep 0.5
	done
	echo "--- $name never listened; its log:" >&2
	"$DOCKER" logs "$name" >&2 2>&1 || true
	echo "$name"
	return 1
}

stop() { "$DOCKER" rm -f "$1" > /dev/null 2>&1 || true; }

# grep without -q: -q exits at the first match, which under pipefail fails the pipeline on SIGPIPE.
logs_have() { "$DOCKER" logs "$1" 2>&1 | grep -F -- "$2" > /dev/null; }
logs_match() { "$DOCKER" logs "$1" 2>&1 | grep -E -- "$2" > /dev/null; }
not() { if "$@"; then return 1; else return 0; fi; }
in_ctr() { "$DOCKER" exec "$1" sh -c "$2"; }
config_of() { in_ctr "$1" 'cat "$(tr "\0" "\n" < /proc/1/cmdline | grep -A1 -x -- --ini | tail -1)"'; }
config_has() { config_of "$1" | grep -Fx -- "$2" > /dev/null; }
config_count() { config_of "$1" | grep -c -- "^$2=" || true; }
pid1_uid() { in_ctr "$1" 'awk "/^Uid:/ {print \$2}" /proc/1/status'; }
owner_of() { in_ctr "$1" "stat -c %u:%g $2"; }

# su_password <container> <password>: prints match, mismatch or error for the SuperUser row's hash
# against PBKDF2-SHA384 of that password.
su_password() {
	local db="$WORK/$1.sqlite"
	"$DOCKER" cp "$1:/data/mumble-server.sqlite" "$db" > /dev/null
	python3 - "$db" "$2" << 'EOF'
import hashlib, sqlite3, sys
db, password = sys.argv[1], sys.argv[2]
con = sqlite3.connect(db)
for (table,) in con.execute("SELECT name FROM sqlite_master WHERE type='table'"):
    cols = [r[1] for r in con.execute(f'PRAGMA table_info("{table}")')]
    for h, s, i in (("password_hash", "salt", "kdf_iterations"), ("pw", "salt", "kdfiterations")):
        if {"user_id", h, s, i} <= set(cols):
            rows = con.execute(f'SELECT "{h}", "{s}", "{i}" FROM "{table}" WHERE user_id = 0').fetchall()
            ok = [r for r in rows if r[0] and r[1] and r[2] and hashlib.pbkdf2_hmac(
                "sha384", password.encode(), bytes.fromhex(r[1]), int(r[2]), 48).hex() == r[0].lower()]
            print("match" if ok else "mismatch")
            sys.exit(0)
print("error")
EOF
}

echo "Testing ${IMAGE} with ${DOCKER}"

echo "README: docker run with published ports and a /data volume"
v=$(volume basic)
c=$(start basic -p 64738 -p 64738/udp -v "$v:/data" "$IMAGE") && pass "starts and listens" || fail "starts and listens"
check "logs go to stdout" logs_have "$c" "Server listening on 0.0.0.0:64738"
check "server runs as 10000" test "$(pid1_uid "$c")" = 10000
check "/data owned by 10000:10000" test "$(owner_of "$c" /data/mumble-server.sqlite)" = 10000:10000
check "database in /data" config_has "$c" "database=/data/mumble-server.sqlite"
check "default port" config_has "$c" "port=64738"
check "default users" config_has "$c" "users=100"
check "default ice" config_has "$c" 'ice="tcp -h 127.0.0.1 -p 6502"'
stop "$c"
c=$(start basic-again -v "$v:/data" "$IMAGE") && pass "restarts on the same volume" || fail "restarts on the same volume"
check "keeps the certificate" not logs_have "$c" "Generating new server certificate"
stop "$c"

echo "README: MUMBLE_CONFIG_* environment variables"
c=$(start env -e MUMBLE_CONFIG_SERVER_PASSWORD=123 -e MUMBLE_CONFIG_USERS=7 -e "MUMBLE_CONFIG_WELCOMETEXT=Hello World" \
	-e 'MUMBLE_CONFIG_USERNAME="^[-_a-z0-9]{3,15}$"' -e MUMBLE_CONFIG_suggest_push_to_talk=true "$IMAGE") || true
check "serverpassword set" config_has "$c" "serverpassword=123"
check "users overrides the default" test "$(config_count "$c" users)" = 1
check "users=7" config_has "$c" "users=7"
check "welcometext set" config_has "$c" "welcometext=Hello World"
check "quoted regex kept" config_has "$c" 'username="^[-_a-z0-9]{3,15}$"'
check "name matched ignoring case and underscores (suggest_push_to_talk -> suggestPushToTalk)" config_has "$c" "suggestPushToTalk=true"
check "sensitive value masked in the log" not logs_match "$c" "serverpassword.*123"
stop "$c"

echo "README: unknown settings"
name="${PREFIX}-unknown"
CONTAINERS+=("$name")
"$DOCKER" run --name "$name" -e MUMBLE_CONFIG_NOT_A_REAL_OPTION=1 "$IMAGE" > /dev/null 2>&1 && rc=0 || rc=$?
check "refused (exit $rc)" test "$rc" -ne 0
check "error names the variable" logs_have "$name" 'Unable to find config corresponding to variable "NOT_A_REAL_OPTION"'
c=$(start unknown-ok -e MUMBLE_CONFIG_NOT_A_REAL_OPTION=1 -e MUMBLE_ACCEPT_UNKNOWN_SETTINGS=true "$IMAGE") &&
	pass "accepted with MUMBLE_ACCEPT_UNKNOWN_SETTINGS" || fail "accepted with MUMBLE_ACCEPT_UNKNOWN_SETTINGS"
check "passed as-is" config_has "$c" "NOT_A_REAL_OPTION=1"
stop "$c"

echo "README: MUMBLE_SUPERUSER_PASSWORD"
c=$(start supw -e MUMBLE_SUPERUSER_PASSWORD=Hunter2-test "$IMAGE") || true
check "log says it was set" logs_have "$c" "Successfully configured superuser password"
check "database holds that password" test "$(su_password "$c" Hunter2-test)" = match
check "and not another" test "$(su_password "$c" wrong-password)" = mismatch
stop "$c"

echo "README: secrets in /run/secrets"
mkdir -p "$WORK/secrets"
printf '%s' secretserver > "$WORK/secrets/MUMBLE_CONFIG_SERVER_PASSWORD"
printf '%s' supassword > "$WORK/secrets/MUMBLE_SUPERUSER_PASSWORD"
chmod 755 "$WORK/secrets" && chmod 644 "$WORK/secrets"/*
c=$(start secrets -v "$WORK/secrets:/run/secrets:ro,z" "$IMAGE") || true
check "config option from a secret" config_has "$c" "serverpassword=secretserver"
check "superuser password from a secret" test "$(su_password "$c" supassword)" = match
stop "$c"

echo "README: PUID / PGID"
v=$(volume puid)
c=$(start puid -e PUID=1234 -e PGID=2345 -v "$v:/data" "$IMAGE") || true
check "server runs as 1234" test "$(pid1_uid "$c")" = 1234
check "/data owned by 1234:2345" test "$(owner_of "$c" /data/mumble-server.sqlite)" = 1234:2345
stop "$c"

echo "README: MUMBLE_CHOWN_DATA=false"
v=$(volume chown)
c=$(start chown-first -v "$v:/data" "$IMAGE") || true # a volume the server already owns
stop "$c"
"$DOCKER" run --rm -v "$v:/data" --entrypoint sh "$IMAGE" -c 'touch /data/marker && chown 4321:4321 /data/marker'
c=$(start nochown -e MUMBLE_CHOWN_DATA=false -v "$v:/data" "$IMAGE") || true
check "leaves ownership alone" test "$(owner_of "$c" /data/marker)" = 4321:4321
stop "$c"
c=$(start dochown -v "$v:/data" "$IMAGE") || true
check "(control) default takes ownership" test "$(owner_of "$c" /data/marker)" = 10000:10000
stop "$c"

echo "README: MUMBLE_CUSTOM_CONFIG_FILE"
v=$(volume custom)
"$DOCKER" run --rm -v "$v:/data" --entrypoint sh "$IMAGE" -c \
	'printf "database=/data/custom.sqlite\nport=64739\n" > /data/custom.ini'
c=$(start custom -e MUMBLE_CUSTOM_CONFIG_FILE=/data/custom.ini -e MUMBLE_CONFIG_PORT=64740 -v "$v:/data" "$IMAGE") || true
check "uses that file" logs_have "$c" "Server listening on 0.0.0.0:64739"
check "ignores MUMBLE_CONFIG_*" not logs_have "$c" "listening on 0.0.0.0:64740"
stop "$c"

echo "README: MUMBLE_VERBOSE"
c=$(start verbose -e MUMBLE_VERBOSE=true "$IMAGE") || true
check "server started with --verbose" in_ctr "$c" 'tr "\0" "\n" < /proc/1/cmdline | grep -qx -- --verbose'
stop "$c"

echo "Upgrade: volume from a murmur-era image"
v=$(volume murmur)
"$DOCKER" run --rm -v "$v:/data" --entrypoint sh "$IMAGE" -c 'touch /data/murmur.sqlite'
c=$(start murmur -v "$v:/data" "$IMAGE") || true
check "keeps using murmur.sqlite" config_has "$c" "database=/data/murmur.sqlite"
stop "$c"

echo "Shell passthrough"
out=$("$DOCKER" run --rm "$IMAGE" sh -c 'echo passthrough-ok')
check "sh -c runs" test "$(echo "$out" | tail -1)" = passthrough-ok

if [ "$UPSTREAM" != 1 ]; then
	echo "Upgrade: volume from this image's earlier releases (/data/mumble-server.ini)"
	v=$(volume legacy)
	"$DOCKER" run --rm -v "$v:/data" --entrypoint sh "$IMAGE" -c \
		'printf "database=/data/mumble-server.sqlite\nuname=mumble\nport=64741\n" > /data/mumble-server.ini'
	c=$(start legacy -e MUMBLE_CONFIG_PORT=64742 -v "$v:/data" "$IMAGE") || true
	check "uses /data/mumble-server.ini" logs_have "$c" "Server listening on 0.0.0.0:64741"
	check "warns that MUMBLE_CONFIG_* is ignored" logs_have "$c" "IGNORED while a config file is in use"
	check "server runs as 10000" test "$(pid1_uid "$c")" = 10000
	stop "$c"

	echo "Read-only ini bind-mounted into /data"
	mkdir -p "$WORK/ro"
	printf 'database=/data/mumble-server.sqlite\nport=64743\n' > "$WORK/ro/mumble-server.ini"
	chmod 644 "$WORK/ro/mumble-server.ini"
	v=$(volume ro)
	c=$(start ro -v "$v:/data" -v "$WORK/ro/mumble-server.ini:/data/mumble-server.ini:ro,z" "$IMAGE") &&
		pass "starts despite the chown failing" || fail "starts despite the chown failing"
	stop "$c"
fi

echo
if [ "$FAILED" -ne 0 ]; then
	echo "${FAILED} check(s) failed"
	exit 1
fi
echo "All checks passed"
