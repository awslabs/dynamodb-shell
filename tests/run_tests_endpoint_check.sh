#!/usr/bin/env bash
# Copyright 2026 ddbsh reimplementation contributors.
# SPDX-License-Identifier: Apache-2.0
#
# run_tests_endpoint_check.sh — check what ddbsh_check_no_endpoint_override
# refuses.
#
# devtools/run-tests calls ddbsh_check_no_endpoint_override
# (devtools/lib-web.sh) before its target echo, which says "no override".
# This check sources lib-web.sh and calls the function once for each case:
# the environment variables, AWS_PROFILE and AWS_DEFAULT_PROFILE naming
# different profiles, a ddbsh config file, an AWS config or credentials file
# variable that names no regular file, and endpoint_url or services keys in
# the config and credentials files, for the profile in use and for
# cross-acct. Each must be refused with the source named, and a clean
# configuration must pass. Scratch config files only; no AWS call.
#
# Usage: run_tests_endpoint_check.sh <repo-root>
# Prints one line per case and exits nonzero if any case fails.

set -euo pipefail

ROOT="${1:?usage: run_tests_endpoint_check.sh <repo-root>}"
LIB="$ROOT/devtools/lib-web.sh"
if [ ! -f "$LIB" ]; then
    echo "run_tests_endpoint_check: not found: $LIB" >&2
    exit 2
fi

T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
export TMPDIR="$T"
export HOME="$T/home"
mkdir -p "$HOME"
unset AWS_PROFILE AWS_DEFAULT_PROFILE DDBSH_ENDPOINT_OVERRIDE AWS_CONFIG_FILE \
    AWS_SHARED_CREDENTIALS_FILE DDBSH_CONFIG_FILE
for v in $(compgen -e | grep '^AWS_ENDPOINT_URL' || true); do unset "$v"; done

# shellcheck source=devtools/lib-web.sh
. "$LIB"

CLEAN_CONFIG='[default]
region = us-east-1

[profile cross-acct]
role_arn = arn:aws:iam::123456789012:role/example
source_profile = default
region = us-east-1

[profile other]
endpoint_url = http://localhost:8000
'

fails=0
# run_case <name> <expected rc> <expected text or ""> <config> <credentials> [VAR=value...]
# With UNSET_FILES=1 among the variables, AWS_CONFIG_FILE and
# AWS_SHARED_CREDENTIALS_FILE are unset, so the files under $HOME/.aws apply.
run_case() {
    local name="$1" want_rc="$2" want_text="$3" config="$4" creds="$5"
    shift 5
    printf '%s' "$config" >"$T/config"
    printf '%s' "$creds" >"$T/credentials"
    local rc=0 out
    out="$(env AWS_CONFIG_FILE="$T/config" AWS_SHARED_CREDENTIALS_FILE="$T/credentials" "$@" \
        bash -c 'if [ "${UNSET_FILES:-}" = 1 ]; then unset AWS_CONFIG_FILE AWS_SHARED_CREDENTIALS_FILE; fi
            unset UNSET_FILES; . "$1"; ddbsh_check_no_endpoint_override' check "$LIB" 2>&1)" || rc=$?
    if [ "$rc" -ne "$want_rc" ]; then
        echo "FAIL: $name: exit $rc, wanted $want_rc: $out" >&2
        fails=$((fails + 1))
    elif [ -n "$want_text" ] && [[ "$out" != *"$want_text"* ]]; then
        echo "FAIL: $name: output lacks '$want_text': $out" >&2
        fails=$((fails + 1))
    elif [ "$want_rc" -eq 0 ] && [ -n "$out" ]; then
        echo "FAIL: $name: printed '$out'" >&2
        fails=$((fails + 1))
    else
        echo "ok:   $name"
    fi
}

run_case "a clean configuration passes" 0 "" "$CLEAN_CONFIG" ""
run_case "missing default config files pass" 0 "" "" "" UNSET_FILES=1
mkdir -p "$HOME/.aws"
printf '[default]\nendpoint_url = http://localhost:8000\n' >"$HOME/.aws/config"
run_case "~/.aws/config is read when AWS_CONFIG_FILE is unset" 1 "$HOME/.aws/config:" "" "" \
    UNSET_FILES=1
rm "$HOME/.aws/config"
printf '[default]\nendpoint_url = http://localhost:8000\n' >"$HOME/.aws/credentials"
run_case "~/.aws/credentials is read when AWS_SHARED_CREDENTIALS_FILE is unset" 1 \
    "$HOME/.aws/credentials:" "" "" UNSET_FILES=1
rm -r "$HOME/.aws"
for v in AWS_CONFIG_FILE AWS_SHARED_CREDENTIALS_FILE; do
    run_case "$v naming a missing file is refused" 1 "error: $v (" "$CLEAN_CONFIG" "" \
        "$v=$T/none"
    run_case "$v naming a directory is refused" 1 "error: $v (" "$CLEAN_CONFIG" "" "$v=$T"
    run_case "$v holding a literal ~ is refused" 1 "error: $v (" "$CLEAN_CONFIG" "" \
        "$v=~/config"
done
: >"$HOME/.ddbsh_config"
run_case "~/.ddbsh_config is refused" 1 "~/.ddbsh_config exists" "$CLEAN_CONFIG" ""
rm "$HOME/.ddbsh_config"
run_case "DDBSH_CONFIG_FILE is refused" 1 "DDBSH_CONFIG_FILE is set" "$CLEAN_CONFIG" "" \
    DDBSH_CONFIG_FILE="$T/ddbsh_config"
run_case "an equal AWS_PROFILE and AWS_DEFAULT_PROFILE pass" 0 "" "$CLEAN_CONFIG" "" \
    AWS_PROFILE=default AWS_DEFAULT_PROFILE=default
run_case "an empty variable counts as unset" 0 "" "$CLEAN_CONFIG" "" \
    DDBSH_ENDPOINT_OVERRIDE= AWS_ENDPOINT_URL= DDBSH_CONFIG_FILE=

for v in DDBSH_ENDPOINT_OVERRIDE AWS_ENDPOINT_URL AWS_ENDPOINT_URL_DYNAMODB AWS_ENDPOINT_URL_STS; do
    run_case "$v is refused" 1 "error: $v is set" "$CLEAN_CONFIG" "" "$v=http://localhost:8000"
done
run_case "differing AWS_PROFILE and AWS_DEFAULT_PROFILE are refused" 1 \
    "AWS_PROFILE (default) and AWS_DEFAULT_PROFILE (cross-acct) differ" "$CLEAN_CONFIG" "" \
    AWS_PROFILE=default AWS_DEFAULT_PROFILE=cross-acct

for prof in default cross-acct; do
    if [ "$prof" = default ]; then header='[default]'; else header="[profile $prof]"; fi
    run_case "$prof: a top-level endpoint_url is refused" 1 "profile '$prof' sets an endpoint" \
        "$CLEAN_CONFIG
$header
endpoint_url = http://localhost:8000
" ""
    run_case "$prof: a nested dynamodb endpoint_url is refused" 1 "$T/config:" \
        "$CLEAN_CONFIG
$header
dynamodb =
  endpoint_url = http://localhost:8000
" ""
    run_case "$prof: a services key is refused" 1 ": services" \
        "$CLEAN_CONFIG
$header
services = local
" ""
    run_case "$prof: an endpoint_url in the credentials file is refused" 1 "$T/credentials:" \
        "$CLEAN_CONFIG" "[$prof]
endpoint_url = http://localhost:8000
"
    for quoted in "[profile \"$prof\"]" "[profile '$prof']" "[profile \\$prof]" \
        "[profilex $prof]"; do
        run_case "$prof: the header $quoted does not hide a key" 1 \
            "profile '$prof' sets an endpoint" "$CLEAN_CONFIG
$quoted
endpoint_url = http://localhost:8000
" ""
    done
    run_case "$prof: a ':' delimiter does not hide a key" 1 ": endpoint_url" "$CLEAN_CONFIG
$header
endpoint_url: http://localhost:8000
" ""
    run_case "$prof: a ':' delimiter does not hide a services key" 1 ": services" \
        "$CLEAN_CONFIG
$header
services : local
" ""
    for comment in ' # local' ' ; local' $'\t# local' '# local'; do
        run_case "$prof: a comment after the header ('$comment') does not hide a key" 1 \
            "profile '$prof' sets an endpoint" "$CLEAN_CONFIG
$header$comment
endpoint_url = http://localhost:8000
" ""
    done
    run_case "$prof: CRLF line endings do not hide a key" 1 "profile '$prof' sets an endpoint" \
        "$(printf '%s\n%s\nendpoint_url = http://localhost:8000\n' "$CLEAN_CONFIG" "$header" |
            sed 's/$/\r/')" ""
    run_case "$prof: CRLF line endings in the credentials file do not hide a key" 1 \
        "$T/credentials:" "$CLEAN_CONFIG" \
        "$(printf '[%s]\r\nendpoint_url = http://localhost:8000\r\n' "$prof")"
done
run_case "a commented-out endpoint_url passes" 0 "" "$CLEAN_CONFIG
[default]
# endpoint_url = http://localhost:8000
  ; endpoint_url = http://localhost:8000
" ""
run_case "the profile in use comes from AWS_DEFAULT_PROFILE first" 1 "profile 'other'" \
    "$CLEAN_CONFIG" "" AWS_DEFAULT_PROFILE=other
run_case "the profile in use comes from AWS_PROFILE next" 1 "profile 'other'" \
    "$CLEAN_CONFIG" "" AWS_PROFILE=other
run_case "case and blanks in names do not hide a key" 1 ": endpoint_url" \
    "$CLEAN_CONFIG
[ Profile   cross-acct ]
  Endpoint_URL=http://localhost:8000
" ""
run_case "AWS_IGNORE_CONFIGURED_ENDPOINT_URLS does not lift the refusal" 1 \
    "profile 'default' sets an endpoint" "$CLEAN_CONFIG
[default]
endpoint_url = http://localhost:8000
" "" AWS_IGNORE_CONFIGURED_ENDPOINT_URLS=true

if [ "$fails" -ne 0 ]; then
    echo "run_tests_endpoint_check: $fails case(s) failed" >&2
    exit 1
fi
echo "run_tests_endpoint_check: all cases passed"
