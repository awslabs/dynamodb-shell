# Copyright 2026 ddbsh reimplementation contributors.
# SPDX-License-Identifier: Apache-2.0
#
# devtools/lib-web.sh — shared setup for the browser-edition devtools
# (run-web-smoke, run-web-golden, serve-web, vendor-aws-sdk-js), plus the
# golden-run lock and the endpoint-override check that devtools/run-tests
# uses. Source it; do not execute it.
#
# Provides:
#   web_select_node      make `node` on PATH a Node >= 20 (the floor of the
#                        vendored AWS SDK for JavaScript): keep a Node 20+ that
#                        is already on PATH, else put emsdk's newest bundled
#                        Node first. vendor-aws-sdk-js and web_setup_emsdk both
#                        use it, so they always pick the same Node.
#   web_setup_emsdk      locate the pinned emsdk, pick a python >= 3.10 for its
#                        scripts, put emcc/emcmake on PATH, pick Node with
#                        web_select_node, and set NODE_BIN.
#   web_build_bundle     configure (once) + build the wasm-release preset and
#                        its packaging step (ddbsh-web-package), and set
#                        WEB_OUT to the staged static bundle dir.
#   web_offline_gates    run the offline web gates: against WEB_OUT, the glue
#                        no-eval check, app-core.test.mjs, sdk-bridge.test.mjs,
#                        streaming.test.mjs (the built ddbsh.wasm with stub
#                        hooks) and package.test.mjs; against the sources, the
#                        browser-storage gate and the upload-command drift
#                        gate (deploy.sh vs docs/HOSTING.md). Needs WEB_OUT
#                        and NODE_BIN. Every caller runs the same set:
#                        run-web-smoke,
#                        run-web-golden and CI (.github/workflows/
#                        web-bundle.yml). Returns nonzero on any failure.
#
# Env overrides: EMSDK (emsdk root; default $HOME/emsdk), EMSDK_PYTHON,
# DDBSH_WASM_BUILD_DIR.

web_setup_emsdk() {
    EMSDK_ROOT="${EMSDK:-$HOME/emsdk}"
    if [ ! -f "$EMSDK_ROOT/emsdk_env.sh" ]; then
        echo "error: emsdk not found at '$EMSDK_ROOT' (set EMSDK or install per web/README.md)." >&2
        return 1
    fi
    if [ -z "${EMSDK_PYTHON:-}" ]; then
        if python3 -c 'import sys; sys.exit(0 if sys.version_info>=(3,10) else 1)' 2>/dev/null; then
            EMSDK_PYTHON="$(command -v python3)"
        else
            for cand in python3.13 python3.12 python3.11 python3.10; do
                if command -v "$cand" >/dev/null 2>&1; then
                    EMSDK_PYTHON="$(command -v "$cand")"
                    break
                fi
            done
        fi
    fi
    if [ -z "${EMSDK_PYTHON:-}" ]; then
        echo "error: no python >= 3.10 found for the emsdk scripts (set EMSDK_PYTHON)." >&2
        return 1
    fi
    export EMSDK_PYTHON
    export EMSDK="$EMSDK_ROOT"
    export PATH="$EMSDK_ROOT:$EMSDK_ROOT/upstream/emscripten:$PATH"
    if ! command -v emcmake >/dev/null 2>&1; then
        echo "error: emcmake not on PATH after emsdk setup (EMSDK=$EMSDK_ROOT)." >&2
        return 1
    fi
    web_select_node "$EMSDK_ROOT" || return 1
    NODE_BIN="$(command -v node)"
}

# web_node_ok <node>
# True when <node> runs and is Node 20 or newer, the floor of the vendored AWS
# SDK for JavaScript (SDK >= 3.950). False for an empty argument.
web_node_ok() {
    [ -n "$1" ] &&
        "$1" -e 'process.exit(Number(process.versions.node.split(".")[0]) >= 20 ? 0 : 1)' \
            >/dev/null 2>&1
}

# web_node_version <node>
# "<version> (<path>)" for an error message, or "no Node" for an empty
# argument or a node that does not run.
web_node_version() {
    local v
    if [ -n "$1" ] && v="$("$1" --version 2>/dev/null)"; then
        printf '%s (%s)' "$v" "$1"
    else
        printf 'no Node'
    fi
}

# web_select_node <emsdk-root>
# Make `node` on PATH a Node 20 or newer. A Node 20+ already on PATH is kept:
# CI's actions/setup-node, or a developer's own install. Only when PATH has no
# Node 20+ does emsdk's newest bundled Node go first on PATH. The Node that
# emsdk bundles depends on the emsdk checkout, not on the Emscripten version:
# for 3.1.61, CI's setup-emsdk v16 brings Node 18.20.3 and a current emsdk
# checkout brings Node 24. So emsdk's Node never shadows a newer one.
# Returns 1, naming both candidates, when neither is Node 20+.
web_select_node() {
    local emsdk_root="$1" path_node emsdk_node emsdk_bin
    path_node="$(command -v node || true)"
    if web_node_ok "$path_node"; then
        return 0
    fi
    emsdk_node="$(ls -d "$emsdk_root"/node/*/bin/node 2>/dev/null | sort -V | tail -1 || true)"
    if web_node_ok "$emsdk_node"; then
        emsdk_bin="$(dirname "$emsdk_node")"
        PATH="$emsdk_bin:$PATH"
        export PATH
        return 0
    fi
    echo "error: Node >= 20 required; found $(web_node_version "$path_node") on PATH and $(web_node_version "$emsdk_node") in emsdk ($emsdk_root). Put Node 20+ on PATH, or install emsdk per web/README.md." >&2
    return 1
}

web_build_bundle() {
    local repo="$1"
    WASM_BUILD="${DDBSH_WASM_BUILD_DIR:-$repo/build-preset/wasm-release}"
    if [ ! -f "$WASM_BUILD/CMakeCache.txt" ]; then
        (cd "$repo" && emcmake cmake --preset wasm-release) || return 1
    fi
    cmake --build "$WASM_BUILD" || return 1
    # The packaging step: dist/ddbsh-web-<version>/ + zip + SHA256SUMS,
    # checked by package.test.mjs in web_offline_gates.
    cmake --build "$WASM_BUILD" --target ddbsh-web-package || return 1
    WEB_OUT="$WASM_BUILD/web"
    local f
    for f in ddbsh.js ddbsh.wasm index.html app.js sdk-bridge.mjs ddbsh-node.mjs \
             vendor/aws-sdk/aws-sdk-dynamodb.mjs vendor/aws-sdk/allowed-hosts.mjs; do
        if [ ! -f "$WEB_OUT/$f" ]; then
            echo "error: web bundle incomplete: $WEB_OUT/$f missing" >&2
            return 1
        fi
    done
}

web_offline_gates() {
    local rc=0 repo storage_re storage_ok bad deploy_cmds guide_cmds upload_re
    # The source gates read the repository, found from this file's location
    # (devtools/), so callers pass nothing beyond WEB_OUT and NODE_BIN.
    repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
    if [ -z "${WEB_OUT:-}" ] || [ -z "${NODE_BIN:-}" ]; then
        echo "error: web_offline_gates needs WEB_OUT and NODE_BIN" >&2
        return 1
    fi
    echo "--- glue no-eval check ---"
    if grep -nE 'newFunc\(Function|new Function|[^A-Za-z_.]eval\(' "$WEB_OUT/ddbsh.js"; then
        echo "FAIL: ddbsh.js contains dynamic code; the page CSP (script-src 'self' 'wasm-unsafe-eval') would block it" >&2
        rc=1
    else
        echo "ok: ddbsh.js has no eval / new Function"
    fi
    echo "--- app-core.test.mjs ---"
    (cd "$WEB_OUT" && "$NODE_BIN" app-core.test.mjs) || rc=1
    echo "--- sdk-bridge.test.mjs ---"
    (cd "$WEB_OUT" && "$NODE_BIN" sdk-bridge.test.mjs) || rc=1
    echo "--- streaming.test.mjs ---"
    (cd "$WEB_OUT" && "$NODE_BIN" streaming.test.mjs) || rc=1
    echo "--- package.test.mjs ---"
    (cd "$WEB_OUT" && "$NODE_BIN" package.test.mjs) || rc=1

    # Credentials stay in the tab's memory: sdk-bridge.mjs never
    # touches browser storage, and app.js uses it only for the command
    # history (read, write, and the "Clear history" removal).
    echo "--- storage grep gate ---"
    storage_re='localStorage|sessionStorage|indexedDB|document\.cookie'
    storage_ok=1
    bad="$(grep -nE "$storage_re" "$repo/web/sdk-bridge.mjs" || true)"
    if [ -n "$bad" ]; then
        echo "$bad"
        echo "FAIL: sdk-bridge.mjs touches browser storage" >&2
        storage_ok=0
    fi
    bad="$(grep -nE "$storage_re" "$repo/web/app.js" | grep -vE 'localStorage\.(getItem|setItem|removeItem)\(HISTORY_KEY' | grep -vE '^[0-9]+:\s*//' || true)"
    if [ -n "$bad" ]; then
        echo "$bad"
        echo "FAIL: app.js uses browser storage beyond the command history" >&2
        storage_ok=0
    fi
    if [ "$storage_ok" -eq 1 ]; then
        echo "ok: no credential-capable storage use"
    else
        rc=1
    fi

    # The upload commands exist twice by design: web/hosting/aws/deploy.sh
    # runs them and docs/HOSTING.md shows them for copy-paste. The two
    # copies must not drift apart.
    echo "--- upload-command drift gate (deploy.sh vs docs/HOSTING.md) ---"
    upload_re='^aws (s3 sync|cloudfront create-invalidation) '
    deploy_cmds="$(grep -E "$upload_re" "$repo/web/hosting/aws/deploy.sh" || true)"
    guide_cmds="$(grep -E "$upload_re" "$repo/docs/HOSTING.md" || true)"
    if [ "$(printf '%s\n' "$deploy_cmds" | grep -c .)" -ne 7 ] || [ "$deploy_cmds" != "$guide_cmds" ]; then
        # diff exits 1 here; `|| true` keeps a caller's errexit (CI's
        # bash -eo pipefail) from ending the function before the FAIL line.
        diff <(printf '%s\n' "$deploy_cmds") <(printf '%s\n' "$guide_cmds") || true
        echo "FAIL: deploy.sh and docs/HOSTING.md must carry the same seven upload commands" >&2
        rc=1
    else
        echo "ok: deploy.sh and docs/HOSTING.md carry the same seven upload commands"
    fi
    return $rc
}

# web_mint_credentials <dir> <profile>...
# Mint short-term STS session credentials for each profile (aws sts
# get-session-token, DDBSH_WEB_CRED_SECONDS, default 7200; for a profile that
# cannot call it — session credentials, a role_arn/source_profile or SSO
# profile — fall back to `aws configure export-credentials --format process`,
# which passes the profile's own credentials through and must yield ASIA…
# credentials) and write
# <dir>/creds.json = { "<profile>": {AccessKeyId, SecretAccessKey,
# SessionToken, Expiration}, ... } — the DDBSH_WEB_CREDS_FILE format
# web/ddbsh-node.mjs reads — and <dir>/creds-sources, one line per profile:
# "<profile> get-session-token" or "<profile> exported from profile". Both files
# are written to a temporary name and renamed into place, so a reader sees the
# old set or the new one. <dir> must be private (0700); files are 0600.
# Secrets never appear on a command line or in a log. A minting failure is an
# infrastructure failure (nonzero return), never a skip.
web_mint_credentials() {
    local dir="$1"
    shift
    local seconds="${DDBSH_WEB_CRED_SECONDS:-7200}"
    local p
    (
        umask 077
        # The STS JSON holds secrets: remove it however this subshell exits.
        trap 'rm -f "$dir"/sts-*.json "$dir"/sts-*.err "$dir"/creds.json.tmp "$dir"/creds-sources.tmp' EXIT
        : >"$dir/creds-sources.tmp"
        for p in "$@"; do
            if AWS_STS_REGIONAL_ENDPOINTS=regional aws sts get-session-token \
                    --duration-seconds "$seconds" --profile "$p" --region us-east-1 \
                    --output json >"$dir/sts-$p.json" 2>"$dir/sts-$p.err"; then
                echo "$p get-session-token" >>"$dir/creds-sources.tmp"
            elif AWS_STS_REGIONAL_ENDPOINTS=regional aws configure export-credentials \
                    --profile "$p" --format process >"$dir/sts-$p.json"; then
                echo "$p exported from profile" >>"$dir/creds-sources.tmp"
            else
                cat "$dir/sts-$p.err" >&2
                echo "error: could not mint short-term credentials for profile '$p' (sts get-session-token and configure export-credentials both failed)." >&2
                exit 1
            fi
            rm -f "$dir/sts-$p.err"
        done
        "$NODE_BIN" -e '
            const fs = require("node:fs");
            const [dir, ...profiles] = process.argv.slice(1);
            const out = {};
            for (const p of profiles) {
                const doc = JSON.parse(fs.readFileSync(`${dir}/sts-${p}.json`, "utf8"));
                const c = doc.Credentials || doc; // STS JSON, or credential-process JSON
                if (!c || !/^ASIA/.test(c.AccessKeyId || "") || !c.SessionToken) {
                    console.error(`error: profile ${p}: STS did not return short-term (ASIA…) credentials`);
                    process.exit(1);
                }
                out[p] = { AccessKeyId: c.AccessKeyId, SecretAccessKey: c.SecretAccessKey,
                           SessionToken: c.SessionToken, Expiration: c.Expiration };
            }
            fs.writeFileSync(`${dir}/creds.json.tmp`, JSON.stringify(out), { mode: 0o600 });
        ' "$dir" "$@" || exit 1
        mv -f "$dir/creds.json.tmp" "$dir/creds.json" || exit 1
        mv -f "$dir/creds-sources.tmp" "$dir/creds-sources" || exit 1
    )
}

# web_creds_field <creds.json> <profile> <field>
# Print one non-secret field (AccessKeyId or Expiration) for the target echo,
# or nothing when the minted set has no such field (`aws configure
# export-credentials` reports no Expiration for keys from a credentials file).
web_creds_field() {
    "$NODE_BIN" -e '
        const [f, p, k] = process.argv.slice(1);
        if (k !== "AccessKeyId" && k !== "Expiration") { process.exit(2); }
        process.stdout.write(String(JSON.parse(require("node:fs").readFileSync(f, "utf8"))[p][k] ?? ""));
    ' "$1" "$2" "$3"
}

# web_creds_expires <creds.json> <profile>
# The Expiration for the target echo, or "(not reported)" when there is none.
web_creds_expires() {
    local e
    e="$(web_creds_field "$1" "$2" Expiration)" || return 1
    printf '%s' "${e:-(not reported)}"
}

# web_creds_source <dir> <profile>
# How web_mint_credentials obtained the profile's set: "get-session-token" or
# "exported from profile".
web_creds_source() {
    local p s
    while read -r p s; do
        if [ "$p" = "$2" ]; then
            printf '%s' "$s"
            return 0
        fi
    done <"$1/creds-sources"
    return 1
}

# web_file_age <file>
# Seconds since <file> was last modified. Returns 1 when it does not exist.
web_file_age() {
    local now mtime
    now="$(date +%s)" || return 1
    mtime="$(stat -c %Y "$1" 2>/dev/null || stat -f %m "$1" 2>/dev/null)" || return 1
    [ -n "$mtime" ] || return 1
    printf '%s' "$((now - mtime))"
}

# web_check_refresh_seconds <value>
# Return 1, saying why, unless <value> (DDBSH_WEB_CRED_REFRESH_SECONDS) is a
# positive whole number of seconds.
web_check_refresh_seconds() {
    if ! [[ "$1" =~ ^[1-9][0-9]*$ ]]; then
        echo "error: DDBSH_WEB_CRED_REFRESH_SECONDS must be a positive whole number of seconds, not '$1'." >&2
        return 1
    fi
}

# web_refresh_credentials <dir> <max-age-seconds> <profile>...
# Mint <dir>/creds.json again (web_mint_credentials) when it is <max-age-seconds>
# old or older, and append one line to <dir>/remint.log: the UTC time and the
# new access key id of each profile, never a secret. The age is the file's,
# not the set's Expiration, which `aws configure export-credentials` does not
# always report. Concurrent callers serialize on <dir>/mint.lock with flock(1)
# where it is available, and a caller that waited re-reads the age, so one
# expiry mints once. Returns nonzero when the
# age is not a positive whole number of seconds, when creds.json is missing,
# or when minting fails; the old file is then left as it was.
web_refresh_credentials() {
    local dir="$1" max="$2"
    shift 2
    local age line p
    web_check_refresh_seconds "$max" || return 1
    if ! age="$(web_file_age "$dir/creds.json")"; then
        echo "error: $dir/creds.json is missing; nothing to refresh." >&2
        return 1
    fi
    [ "$age" -ge "$max" ] || return 0
    (
        if command -v flock >/dev/null 2>&1; then
            flock 8 || exit 1
        fi
        age="$(web_file_age "$dir/creds.json")" || exit 1
        [ "$age" -ge "$max" ] || exit 0
        web_mint_credentials "$dir" "$@" || exit 1
        line="$(date -u +%Y-%m-%dT%H:%M:%SZ) re-minted:"
        for p in "$@"; do
            line="$line $p=$(web_creds_field "$dir/creds.json" "$p" AccessKeyId)"
        done
        printf '%s\n' "$line" >>"$dir/remint.log"
    ) 8>"$dir/mint.lock"
}

# web_write_shell_wrapper <path> <ddbsh-node.mjs> <cred-dir> <profile>...
# Write the golden runner's shell (DDBSH_SHELL_BIN) for the browser edition: a
# script that runs web_refresh_credentials on <cred-dir> (age limit
# DDBSH_WEB_CRED_REFRESH_SECONDS at the time it runs, default 600) and then
# execs NODE_BIN on <ddbsh-node.mjs>. When the refresh fails it prints why and
# exits 1, and does not run with the old credentials. Needs NODE_BIN.
web_write_shell_wrapper() {
    local path="$1" script="$2" dir="$3"
    shift 3
    local lib
    lib="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/lib-web.sh"
    {
        printf '#!/usr/bin/env bash\n'
        printf 'NODE_BIN=%q\n' "$NODE_BIN"
        printf '. %q\n' "$lib"
        printf 'web_refresh_credentials %q "${DDBSH_WEB_CRED_REFRESH_SECONDS:-600}"' "$dir"
        printf ' %q' "$@"
        printf ' || { echo "ddbsh-web: could not refresh the short-term credentials; not running with the old ones." >&2; exit 1; }\n'
        printf 'exec "$NODE_BIN" %q "$@"\n' "$script"
    } >"$path"
    chmod 700 "$path"
}

# web_caller_arn <creds.json> <profile>
# `aws sts get-caller-identity` run WITH the minted credentials (passed through
# the environment of that one command, never on its command line).
web_caller_arn() {
    "$NODE_BIN" -e '
        const { execFileSync } = require("node:child_process");
        const [f, p] = process.argv.slice(1);
        const c = JSON.parse(require("node:fs").readFileSync(f, "utf8"))[p];
        const env = { ...process.env, AWS_ACCESS_KEY_ID: c.AccessKeyId,
            AWS_SECRET_ACCESS_KEY: c.SecretAccessKey, AWS_SESSION_TOKEN: c.SessionToken };
        delete env.AWS_PROFILE; delete env.AWS_DEFAULT_PROFILE;
        try {
            process.stdout.write(execFileSync("aws", ["sts", "get-caller-identity", "--query", "Arn",
                "--output", "text", "--region", "us-east-1"], { env, encoding: "utf8" }).trim());
        } catch { process.stdout.write("(sts unavailable)"); }
    ' "$1" "$2"
}

# web_golden_lock <repo>
# Hold an exclusive lock on <repo>/build-golden.lock for the rest of the
# calling script so two golden runs (devtools/run-tests, run-web-golden,
# run-python-golden) from this checkout do not overlap: they create and drop
# the same fixed-name tables in one account. A run from another checkout
# does not see this lock. Uses flock(1) when available (Linux); elsewhere
# prints a warning.
web_golden_lock() {
    local lock="$1/build-golden.lock"
    if command -v flock >/dev/null 2>&1; then
        exec 9>"$lock"
        if ! flock -n 9; then
            echo "error: another golden run holds $lock; the native and web golden suites share the ddbsh_test_* tables and must not run concurrently." >&2
            return 1
        fi
    else
        echo "warning: flock(1) not found; not guarding against a concurrent golden run." >&2
    fi
}

# ddbsh_profile_endpoint_keys <file> <profile>
# Print "<file>:<line>: <key>" for each endpoint_url or services key in the
# profile's sections of an AWS config or credentials file, nested ones
# included (an indented endpoint_url under `dynamodb =`). A trailing carriage
# return is dropped, a line that starts with # or ; is a comment, and a
# comment that starts with a blank and then # or ; is cut off, so a header
# such as `[default] # note` still opens the section. A line whose first
# non-blank is [ and that holds a ] is a header; its name runs to the first ],
# with every ", ' and \ deleted. The name opens a section of the profile when
# it is the profile's name, or starts with "profile" and ends with a blank and
# the profile's name (in a config file, `[profile "x"]` and `[profilefoo x]`
# both name x to the AWS CLI). A key runs to the first = or :. Keys and
# section names compare without case and with runs of blanks as one. A
# missing file prints nothing.
ddbsh_profile_endpoint_keys() {
    [ -f "$1" ] || return 0
    awk -v file="$1" -v p="$2" '
        function norm(s) { gsub(/[ \t]+/, " ", s); sub(/^ /, "", s); sub(/ $/, "", s); return tolower(s) }
        BEGIN { want = norm(p); tail = " " want; insec = 0 }
        {
            line = $0
            sub(/\r$/, "", line)
            if (line ~ /^[#;]/) next
            if (match(line, /[ \t][#;]/)) line = substr(line, 1, RSTART - 1)
            if (line ~ /^[ \t]*\[/) {
                s = line; sub(/^[ \t]*\[/, "", s)
                e = index(s, "]")
                if (e > 0) {
                    s = substr(s, 1, e - 1); gsub(/["\047\\]/, "", s); s = norm(s)
                    insec = (s == want || (substr(s, 1, 7) == "profile" && length(s) > length(tail) &&
                        substr(s, length(s) - length(tail) + 1) == tail))
                }
                next
            }
            if (insec && line ~ /[=:]/) {
                k = line; sub(/[=:].*/, "", k); k = norm(k)
                if (k == "endpoint_url" || k == "services") { printf "%s:%d: %s\n", file, NR, k }
            }
        }
    ' "$1"
}

# ddbsh_check_no_endpoint_override
# Return 1, naming the source, when it finds any of these:
# DDBSH_ENDPOINT_OVERRIDE or any AWS_ENDPOINT_URL* variable set; AWS_PROFILE
# and AWS_DEFAULT_PROFILE both set to different profiles (the AWS CLI that
# prints the target echo reads AWS_PROFILE first, the AWS SDK for C++ that
# ddbsh uses reads AWS_DEFAULT_PROFILE first); DDBSH_CONFIG_FILE set or
# ~/.ddbsh_config present (the CLI runs that file at startup, and it can
# CONNECT to an endpoint); AWS_CONFIG_FILE or AWS_SHARED_CREDENTIALS_FILE set
# to a path that is not a regular file (the AWS CLI expands ~ and $VAR in
# them, this check does not); or an endpoint_url or services key
# (ddbsh_profile_endpoint_keys) in the profile ddbsh uses or in cross-acct, in
# the AWS config file (AWS_CONFIG_FILE, default ~/.aws/config) or the
# credentials file (AWS_SHARED_CREDENTIALS_FILE, default ~/.aws/credentials).
# It refuses even when AWS_IGNORE_CONFIGURED_ENDPOINT_URLS would make the SDK
# ignore such a key.
ddbsh_check_no_endpoint_override() {
    local v p f hits found=0
    while IFS= read -r v; do
        [ -n "$v" ] || continue
        if [ -n "${!v:-}" ]; then
            echo "error: $v is set; the golden gate runs against the real regional DynamoDB endpoint only." >&2
            found=1
        fi
    done < <({ echo DDBSH_ENDPOINT_OVERRIDE; compgen -e | grep '^AWS_ENDPOINT_URL' | sort; } || true)
    if [ -n "${AWS_PROFILE:-}" ] && [ -n "${AWS_DEFAULT_PROFILE:-}" ] &&
        [ "$AWS_PROFILE" != "$AWS_DEFAULT_PROFILE" ]; then
        echo "error: AWS_PROFILE ($AWS_PROFILE) and AWS_DEFAULT_PROFILE ($AWS_DEFAULT_PROFILE) differ; the AWS CLI and ddbsh would use different profiles." >&2
        found=1
    fi
    if [ -n "${DDBSH_CONFIG_FILE:-}" ] || { [ -n "${HOME:-}" ] && [ -e "$HOME/.ddbsh_config" ]; }; then
        echo "error: DDBSH_CONFIG_FILE is set or ~/.ddbsh_config exists; the golden suites assume no config file." >&2
        found=1
    fi
    for v in AWS_CONFIG_FILE AWS_SHARED_CREDENTIALS_FILE; do
        if [ -n "${!v:-}" ] && [ ! -f "${!v}" ]; then
            echo "error: $v (${!v}) is not a regular file; the check reads that file for an endpoint, so point it at the file or unset it." >&2
            found=1
        fi
    done
    for p in "${AWS_DEFAULT_PROFILE:-${AWS_PROFILE:-default}}" cross-acct; do
        for f in "${AWS_CONFIG_FILE:-$HOME/.aws/config}" "${AWS_SHARED_CREDENTIALS_FILE:-$HOME/.aws/credentials}"; do
            hits="$(ddbsh_profile_endpoint_keys "$f" "$p")"
            if [ -n "$hits" ]; then
                printf '%s\n' "$hits" >&2
                echo "error: profile '$p' sets an endpoint (endpoint_url or services); the golden gate runs against the real regional DynamoDB endpoint only." >&2
                found=1
            fi
        done
    done
    return "$found"
}
