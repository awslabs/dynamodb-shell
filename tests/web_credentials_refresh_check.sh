#!/usr/bin/env bash
# Copyright 2026 ddbsh reimplementation contributors.
# SPDX-License-Identifier: Apache-2.0
#
# web_credentials_refresh_check.sh — check that the browser-edition golden
# gate mints its short-term credentials again during a long run.
#
# devtools/run-web-golden runs every golden command through a wrapper that
# web_write_shell_wrapper (devtools/lib-web.sh) writes. Before it starts
# node, the wrapper mints the credentials again (web_refresh_credentials)
# once creds.json is DDBSH_WEB_CRED_REFRESH_SECONDS old.
#
# A stub `aws` stands in for the AWS CLI: `sts get-session-token` fails (as it
# does for session credentials) and `configure export-credentials` returns
# ASIAFAKE<n> from a counter, with a fixed secret and token. The wrapper runs
# a small script under the real Node in place of ddbsh-node.mjs, which prints
# the access key id it reads and its arguments. Needs `node` on PATH; makes
# no network call.
#
# Usage: web_credentials_refresh_check.sh <repo-root>
# Prints one line per case and exits nonzero if any case fails.

set -euo pipefail

ROOT="${1:?usage: web_credentials_refresh_check.sh <repo-root>}"
LIB="$ROOT/devtools/lib-web.sh"
if [ ! -f "$LIB" ]; then
    echo "web_credentials_refresh_check: not found: $LIB" >&2
    exit 2
fi
if ! NODE_BIN="$(command -v node)"; then
    echo "web_credentials_refresh_check: node not found on PATH" >&2
    exit 2
fi

T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
mkdir -p "$T/bin" "$T/tmp" "$T/cred"
chmod 700 "$T/cred"
export TMPDIR="$T/tmp"
export STUB_DIR="$T"
unset DDBSH_WEB_CRED_REFRESH_SECONDS DDBSH_WEB_CRED_SECONDS

cat >"$T/bin/aws" <<'EOF'
#!/usr/bin/env bash
case "$1 $2" in
    "sts get-session-token")
        echo "An error occurred (AccessDenied): Cannot call GetSessionToken with session credentials" >&2
        exit 254 ;;
    "configure export-credentials")
        n=$(( $(cat "$STUB_DIR/count" 2>/dev/null || echo 0) + 1 ))
        echo "$n" >"$STUB_DIR/count"
        if [ -f "$STUB_DIR/fail" ]; then
            echo "stub aws: export-credentials failed" >&2
            exit 255
        fi
        printf '{"Version":1,"AccessKeyId":"ASIAFAKE%04d","SecretAccessKey":"STUBSECRET","SessionToken":"STUBTOKEN"}\n' "$n"
        exit 0 ;;
esac
echo "stub aws: unexpected: $*" >&2
exit 2
EOF
chmod +x "$T/bin/aws"
export PATH="$T/bin:$PATH"

cat >"$T/show-key.mjs" <<'EOF'
import { readFileSync } from "node:fs";
const c = JSON.parse(readFileSync(process.env.DDBSH_WEB_CREDS_FILE, "utf8"));
process.stdout.write(`${c.default.AccessKeyId} ${process.argv.slice(2).join(" ")}\n`);
EOF

fails=0
pass() { echo "ok:   $1"; }
fail() { echo "FAIL: $1" >&2; fails=$((fails + 1)); }
count() { cat "$T/count" 2>/dev/null || echo 0; }
age_creds() { touch -d "@$(( $(date +%s) - $1 ))" "$T/cred/creds.json"; }
mode_of() { stat -c %a "$1" 2>/dev/null || stat -f %Lp "$1"; }
leftovers() { ls -A "$T/cred" | grep -E '^sts-|\.tmp$' || true; }

# shellcheck source=devtools/lib-web.sh
. "$LIB"

web_mint_credentials "$T/cred" default cross-acct
export DDBSH_WEB_CREDS_FILE="$T/cred/creds.json"
[ "$(count)" = 2 ] && pass "first mint asks once per profile" || fail "first mint: count $(count), wanted 2"
[ "$(web_creds_source "$T/cred" default)" = "exported from profile" ] &&
    pass "the source of an exported set is recorded" ||
    fail "source: '$(web_creds_source "$T/cred" default || true)'"
[ "$(web_creds_expires "$DDBSH_WEB_CREDS_FILE" default)" = "(not reported)" ] &&
    pass "a set with no Expiration echoes (not reported)" ||
    fail "expires: '$(web_creds_expires "$DDBSH_WEB_CREDS_FILE" default)'"

web_write_shell_wrapper "$T/wrapper" "$T/show-key.mjs" "$T/cred" default cross-acct

out1="$("$T/wrapper" -q -c "show tables")"
out2="$("$T/wrapper" -q)"
if [ "$out1" = "ASIAFAKE0001 -q -c show tables" ] && [ "$out2" = "ASIAFAKE0001 -q" ] &&
    [ "$(count)" = 2 ] && [ ! -e "$T/cred/remint.log" ]; then
    pass "a fresh set is reused and the arguments reach node"
else
    fail "fresh set: '$out1' / '$out2', count $(count)"
fi

age_creds 590
out="$("$T/wrapper")"
[ "$out" = "ASIAFAKE0001 " ] && [ "$(count)" = 2 ] &&
    pass "a set younger than the default 600 s is reused" ||
    fail "590 s: '$out', count $(count)"

age_creds 601
out="$("$T/wrapper")"
if [ "$out" = "ASIAFAKE0003 " ] && [ "$(count)" = 4 ]; then
    pass "a set older than the default 600 s is minted again"
else
    fail "601 s: '$out', count $(count)"
fi
[ "$(mode_of "$T/cred/creds.json")" = 600 ] && pass "creds.json stays 0600" ||
    fail "creds.json mode $(mode_of "$T/cred/creds.json")"
[ -z "$(leftovers)" ] && pass "no temporary file is left" || fail "left: $(leftovers)"
if [ "$(grep -c . "$T/cred/remint.log")" = 1 ] &&
    grep -qE '^[0-9]{4}-[0-9]{2}-[0-9]{2}T[0-9:]{8}Z re-minted: default=ASIAFAKE0003 cross-acct=ASIAFAKE0004$' "$T/cred/remint.log" &&
    ! grep -qE 'STUBSECRET|STUBTOKEN' "$T/cred/remint.log"; then
    pass "the log gets one line with the time and key ids and no secret"
else
    fail "remint.log: $(cat "$T/cred/remint.log")"
fi

age_creds 5
out="$(DDBSH_WEB_CRED_REFRESH_SECONDS=3 "$T/wrapper")"
[ "$out" = "ASIAFAKE0005 " ] && pass "DDBSH_WEB_CRED_REFRESH_SECONDS sets the age" ||
    fail "refresh 3 s: '$out', count $(count)"

# Five wrappers start together on an old set: the lock and the second age
# check make one of them mint, once, and every one of them runs node with the
# new set.
age_creds 700
before="$(count)"
pids=()
for i in 1 2 3 4 5; do
    "$T/wrapper" >"$T/par.$i" 2>&1 &
    pids+=("$!")
done
want="$(printf 'ASIAFAKE%04d ' $((before + 1)))"
par_bad=""
for i in 1 2 3 4 5; do
    rc=0
    wait "${pids[$((i - 1))]}" || rc=$?
    [ "$rc" -eq 0 ] && [ "$(cat "$T/par.$i")" = "$want" ] ||
        par_bad="$par_bad [$i: exit $rc, '$(cat "$T/par.$i")']"
done
[ "$(count)" = $((before + 2)) ] && pass "concurrent wrappers mint once" ||
    fail "concurrent: count $(count), wanted $((before + 2))"
[ -z "$par_bad" ] && pass "every concurrent wrapper exits 0 and runs node with the new set" ||
    fail "concurrent wrappers:$par_bad"

for bad in 0 -5 abc 1.5 " 9"; do
    if out="$(DDBSH_WEB_CRED_REFRESH_SECONDS="$bad" "$T/wrapper" 2>&1)"; then
        fail "refresh '$bad' ran: $out"
    elif [[ "$out" == *"must be a positive whole number of seconds, not '$bad'"* ]]; then
        pass "refresh '$bad' is refused"
    else
        fail "refresh '$bad': $out"
    fi
done

saved="$(cat "$T/cred/creds.json")"
age_creds 700
touch "$T/fail"
if out="$("$T/wrapper" 2>"$T/err")"; then
    fail "a failed re-mint ran node: '$out'"
elif [ -z "$out" ] && grep -q "not running with the old ones" "$T/err" &&
    [ "$(cat "$T/cred/creds.json")" = "$saved" ] && [ -z "$(leftovers)" ]; then
    pass "a failed re-mint exits nonzero, runs no node and keeps the file"
else
    fail "failed re-mint: out '$out', err $(cat "$T/err")"
fi
rm -f "$T/fail"

rm -f "$T/cred/creds.json"
if "$T/wrapper" >/dev/null 2>"$T/err"; then
    fail "a missing creds.json ran"
elif grep -q "creds.json is missing" "$T/err"; then
    pass "a missing creds.json is refused"
else
    fail "missing creds.json: $(cat "$T/err")"
fi

if [ "$fails" -ne 0 ]; then
    echo "web_credentials_refresh_check: $fails case(s) failed" >&2
    exit 1
fi
echo "web_credentials_refresh_check: all cases passed"
