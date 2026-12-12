#!/usr/bin/env bash
# Copyright 2026 ddbsh reimplementation contributors.
# SPDX-License-Identifier: Apache-2.0
#
# golden_runner_check.sh — check the golden runner's -x option, which makes a
# golden test check the shell's exit status as well as its output.
#
# CTest's PASS_REGULAR_EXPRESSION ignores a test's exit status, so a family
# line that must check both a message and a status passes -x <status> to the
# runner (tests/golden/golden-runner.sh.in). This check builds a scratch CTest
# project whose tests run the runner on a stub shell that prints a chosen text
# and exits with a chosen status, and checks which tests pass. It also checks
# that no family file sets WILL_FAIL together with another property in one
# set_property call, or misspells PROPERTY: CTest then sets WILL_FAIL wrongly
# or not at all, and the line checks less than it says.
#
# Usage: golden_runner_check.sh <repo-root> <cmake> <ctest>
# Prints one line per case and exits nonzero if any case fails. Offline.

set -euo pipefail

ROOT="${1:?usage: golden_runner_check.sh <repo-root> <cmake> <ctest>}"
CMAKE="${2:?usage: golden_runner_check.sh <repo-root> <cmake> <ctest>}"
CTEST="${3:?usage: golden_runner_check.sh <repo-root> <cmake> <ctest>}"
RUNNER_IN="$ROOT/tests/golden/golden-runner.sh.in"
if [ ! -f "$RUNNER_IN" ]; then
    echo "golden_runner_check: not found: $RUNNER_IN" >&2
    exit 2
fi

T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
export TMPDIR="$T"
mkdir -p "$T/src"

sed -e "s|@DDBSH_SHELL_BIN@|$T/stub-shell|" -e 's|@DDBSH_SDK_LIB@||' "$RUNNER_IN" >"$T/runner"
chmod +x "$T/runner"
# The stub shell prints STUB_OUT and exits with STUB_RC.
cat >"$T/stub-shell" <<'EOF'
#!/usr/bin/env bash
printf '%s\n' "$STUB_OUT"
exit "$STUB_RC"
EOF
chmod +x "$T/stub-shell"
printf 'hello there\n' >"$T/hello.exp"

fails=0
pass() { echo "ok:   $1"; }
fail() { echo "FAIL: $1" >&2; fails=$((fails + 1)); }

# Each case: name, expected result (pass/fail), stub output, stub status,
# runner arguments, regex (empty for none).
cases=(
    "x0-right-output-right-status|pass|hello there|0|-x 0 -c q|hello"
    "x0-right-output-wrong-status|fail|hello there|1|-x 0 -c q|hello"
    "x0-wrong-output-right-status|fail|goodbye|0|-x 0 -c q|hello"
    "x1-right-output-right-status|pass|hello there|1|-x 1 -c q|hello"
    "x1-right-output-wrong-status|fail|hello there|0|-x 1 -c q|hello"
    "x1-golden-right-status|pass|hello there|1|-x 1 -T $T/hello.exp -c q|"
    "x1-golden-wrong-status|fail|hello there|0|-x 1 -T $T/hello.exp -c q|"
    "x0-golden-wrong-output|fail|goodbye|0|-x 0 -T $T/hello.exp -c q|"
    "no-x-golden-ignores-status|pass|hello there|3|-T $T/hello.exp -c q|"
    "no-x-regex-ignores-status|pass|hello there|1|-c q|hello"
    "x-not-a-number|fail|hello there|0|-x abc -c q|hello"
    "x-out-of-range|fail|hello there|0|-x 256 -c q|hello"
)
{
    echo 'cmake_minimum_required(VERSION 3.21)'
    echo 'project(golden_runner_check NONE)'
    echo 'enable_testing()'
    for c in "${cases[@]}"; do
        IFS='|' read -r name _ out rc args regex <<<"$c"
        echo "add_test(NAME $name COMMAND \"$T/runner\" $args)"
        echo "set_property(TEST $name PROPERTY ENVIRONMENT \"STUB_OUT=$out;STUB_RC=$rc\")"
        if [ -n "$regex" ]; then
            echo "set_property(TEST $name PROPERTY PASS_REGULAR_EXPRESSION \"$regex\")"
        fi
    done
} >"$T/src/CMakeLists.txt"

"$CMAKE" -S "$T/src" -B "$T/build" >"$T/configure.log" 2>&1 ||
    { cat "$T/configure.log" >&2; exit 2; }
"$CTEST" --test-dir "$T/build" >"$T/ctest.log" 2>&1 || true

for c in "${cases[@]}"; do
    IFS='|' read -r name want _ <<<"$c"
    if grep -qE "Test +#[0-9]+: $name \.+ +Passed" "$T/ctest.log"; then
        got=pass
    elif grep -qE "Test +#[0-9]+: $name \.+" "$T/ctest.log"; then
        got=fail
    else
        got=missing
    fi
    if [ "$got" = "$want" ]; then
        pass "$name: ${want}ed, as wanted"
    else
        fail "$name: $got, wanted $want"
    fi
done

# The runner's own message for a status mismatch, and nothing else.
out="$(STUB_OUT="hello there" STUB_RC=1 "$T/runner" -x 0 -c q 2>&1)" && rc=0 || rc=$?
if [ "$rc" -eq 1 ] && [ "$out" = "golden-runner: exit status 1, expected 0" ]; then
    pass "a status mismatch prints only the runner's message and exits 1"
else
    fail "status mismatch: rc $rc, output '$out'"
fi

# No family line sets WILL_FAIL with another property in one call, and none
# misspells PROPERTY.
bad="$(grep -nE 'WILL_FAIL[[:space:]]+PROP|PROPARTY' \
    "$ROOT"/tests/golden/families/*.txt || true)"
if [ -z "$bad" ]; then
    pass "no family line combines WILL_FAIL with another property"
else
    fail "family lines: $bad"
fi

if [ "$fails" -ne 0 ]; then
    echo "golden_runner_check: $fails case(s) failed" >&2
    exit 1
fi
echo "golden_runner_check: all cases passed"
