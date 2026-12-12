<!--
Copyright 2026 ddbsh reimplementation contributors.
SPDX-License-Identifier: Apache-2.0
-->

# Testing

`devtools/run-tests` runs the test suite (`--help` lists its options). It has
two parts, and a failure in either fails the run:

- **The golden suite** drives the shipping `ddbsh` binary through the harness
  in `tests/golden/` against real DynamoDB, and compares its output with the
  `.exp` files there. Every command family runs, global tables included. The
  `.exp` files are the fidelity contract, most of them inherited from the
  original C++11 ddbsh, whose engine is in git history under the `v0.8.1` tag.
- **The native unit tests** (GoogleTest, offline, with `FakeDDBClient` and
  `MemoryClient`) build with the project (`ddbsh-tests`) and are the
  deterministic, backend-free signal.

The golden suite creates and drops real tables, which costs money: run it in a
dedicated test account. Credentials and the region come from the standard AWS
chain (`~/.aws`, `AWS_PROFILE`, `AWS_REGION`; the default region is
`us-east-1`), and the cross-account family uses the `cross-acct` profile. The
script refuses to run when an endpoint override is set: `DDBSH_ENDPOINT_OVERRIDE`
or an `AWS_ENDPOINT_URL*` variable, `AWS_PROFILE` and `AWS_DEFAULT_PROFILE`
naming different profiles, or an `endpoint_url` or `services` key in the
profile in use or in `cross-acct` (in the AWS config or credentials file).
Before any test runs, the script echoes the target (endpoint, access key id,
and the caller ARN of the default and `cross-acct` profiles). With `DDBSH_REDACT_KEY_ID=1`, which CI sets, the echo shows the access key
id only by its first and last four characters. The script's artifacts are
`test-results/test-<suite>-<hash>.{log,txt}`, named by the commit.

## Running the native unit tests directly

After a build, run the native unit tests with CTest from the build directory:

```sh
ctest --test-dir build --output-on-failure
```

With the CMake presets, `ctest --preset linux-debug`, or
`ctest --preset linux-sanitize` for a build with ASan, UBSan and LSan.

## Continuous integration

GitHub Actions runs the suites in AWS accounts of their own. [CI](CI.md) has
the details for maintainers.

- **On every pull request, every push to `main`, and on demand**
  (`.github/workflows/test.yml`): the native unit tests; the same tests under
  ASan, UBSan and LSan; a clang-format 15 check of every C/C++ file; and the
  golden suite against real DynamoDB.
- **On every pull request, a created release, and on demand**
  (`.github/workflows/build.yml`): the release binary, and the browser bundle
  with the offline web gates.
- **Where the golden suite runs.** In two dedicated AWS accounts, which GitHub
  signs in to through OIDC with no stored credentials: one for the whole suite
  (us-east-1, plus us-east-2 and us-west-1 for the global-tables family) and one
  for the cross-account family.
- **Pull requests from forks.** GitHub gives them no OIDC token, so the golden
  suite cannot run. Instead, the job "Golden suite (real DynamoDB): fork pull
  request" fails with an explanation. A maintainer can run the suite after
  reviewing the whole change: pushing it to `awslabs/dynamodb-shell` runs it
  with the repository's secrets and `GITHUB_TOKEN`, and with the CI role
  ([CI](CI.md#pull-requests-from-forks)).
- **One golden run at a time.** The suite's table names are fixed, so the
  golden job queues. A running job is never cancelled; a newer waiting job
  replaces an older waiting one.
- **Not in CI:** the live web gates below, which need credentials in the
  browser code path.

## Browser edition gates

The browser edition (ddbsh.wasm + the bundled AWS SDK for JavaScript) has its own
gates. Both need emsdk and Node 20+ (see [BUILDING](BUILDING.md#build-the-browser-edition));
the live parts talk to real DynamoDB.

- **`devtools/run-tests --web-golden`** (or `devtools/run-web-golden`) runs the
  offline gates, then the **whole golden suite** through the browser code path:
  the golden runner drives
  `web/ddbsh-node.mjs`, a CLI-shaped Node front end that loads the same files as
  the page, against real DynamoDB, and diffs against the same `.exp` files as
  the native CLI. The only expectation that differs is the `ishow-connection`
  `Backend:` pattern (`DDBSH_GOLDEN_BACKEND_REGEX`). Artifacts:
  `test-results/test-webgolden-<hash>.{log,txt}`.
- **`devtools/run-tests --web-smoke`** (or `devtools/run-web-smoke`) builds and
  packages the bundle and runs the offline gates, which CI and `--web-golden`
  run too: the glue has no `eval`/`new Function`; `app-core.test.mjs`;
  `sdk-bridge.test.mjs`, which exercises the real SDK bundle with a stub HTTP
  handler; `streaming.test.mjs`, which runs the built engine's streaming entry
  point with stub transport hooks and checks that each row reaches the page
  before the next request; `package.test.mjs`, which checks the packaged folder, zip and
  `SHA256SUMS` against the publish allowlist and that `package.cmake` refuses
  bad input; a grep that keeps browser storage away from credentials; and a
  check that `web/hosting/aws/deploy.sh` and [HOSTING](HOSTING.md) carry the
  same upload commands. Then it runs a short live smoke through the page's
  `DdbshSession.run` and `runStreaming` paths on one `ddbsh_web_smoke_<pid>`
  table. Artifact:
  `test-results/test-websmoke-<hash>.log`.
- **`devtools/check-web-hosting <stack> [label]`** checks a deployed
  [hosting](HOSTING.md) stack from outside: every published file over HTTPS
  (status, content type, `Cache-Control`, the eight security headers, sha256
  against `SHA256SUMS`), the HTTP-to-HTTPS redirect, and that the bucket is
  private. Run it with credentials that can read the stack and the bucket's
  settings. With **`--anonymous <site-url>`** it checks the served files by the
  site's address and needs no credentials; `--bucket-domain <name>` adds the
  anonymous S3 refusals, and `--wait <seconds>` first waits until the site
  serves the packaged bundle.
  Artifact: `test-results/test-<label>-<hash>.log` (label default `s3host`, or
  `anonymous`).

`run-web-golden` and `run-web-smoke` get short-term credentials for the
`default` profile, plus `cross-acct` for the golden suite, into a private
temporary directory that is removed on exit. They try
`aws sts get-session-token` (lifetime `DDBSH_WEB_CRED_SECONDS`, default 7200)
and, for a profile that cannot call it, use the profile's own session
credentials (`aws configure export-credentials`). The echo shows each access
key id with how it was obtained, its expiry (or `(not reported)`), and the
caller ARN. During `run-web-golden`, each golden command first gets the
credentials again once they are `DDBSH_WEB_CRED_REFRESH_SECONDS` old
(default 600), and the log gets a line with the time and the new access key
ids. Getting them again reads the source profile again, so a run outlasts the
first credential session only when that source refreshes (a
`credential_process`, SSO, a role profile, or keys rewritten during the run).
A failure to get credentials fails the run; nothing is skipped.

## Python package gates

**`devtools/run-tests --python`** (or `devtools/run-python-golden`) builds the
[Python package](PYTHON.md) into a virtualenv (`build-python/venv-gate`) and
runs, against real DynamoDB:

- the offline pytest suite, `python/tests`: the DB-API cursor and the type
  mapping over the in-memory connection, `Connection.run`, a fake transport
  (retries, transport failures, `CONNECT`), every `isel-*` EXPLAIN golden on
  `isel1` compared byte for byte, and the botocore transport's signing with a
  stubbed HTTP session;
- the live pytest suite, `python/livetests`, on the table `ddbsh_py_live` and,
  through the `cross-acct` profile, the cross-account family's
  `ddbsh_test_table_1`;
- the **whole golden suite** through `python -m ddbsh`, a CLI-shaped front end
  over `Connection.run_result`, diffed against the same `.exp` files as the
  native CLI. The only expectation that differs is the `ishow-connection`
  `Backend:` pattern.

It needs a Python 3.9 or later with its C headers (`DDBSH_PYTHON`, default
`python3`; on Amazon Linux install `python3.11-devel`), and network access to
PyPI for the build requirements. `DDBSH_PYTHON` only creates the virtualenv:
a virtualenv left by an earlier run is reused with its own interpreter, which
the log names. Credentials come from the standard AWS chain,
as for the native suite. Artifacts: `test-results/test-python-<hash>.{log,txt}`.

In CI, `python.yml` runs the offline suite against every wheel it builds (25
wheels on five platforms), and the `real-dynamodb` job of `test.yml` runs the
live suite after the golden suite ([CI](CI.md#the-python-packages)). The
golden suite through `python -m ddbsh` runs only here.

The native, web and Python golden suites create and drop the same
fixed-name tables, so they must not run at the same time. Within one
checkout each takes the same exclusive lock (`build-golden.lock` at the
repository root, via `flock -n`) and refuses to start while another holds it;
a run from another checkout is not guarded, and where `flock` is missing the
scripts only print a warning.
