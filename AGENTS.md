<!--
Copyright 2026 ddbsh reimplementation contributors.
SPDX-License-Identifier: Apache-2.0
-->

# AGENTS.md — contributor onboarding for the ddbsh reimplementation

This file orients a contributor, human or AI, working in this repository
(`dynamodb-shell`). It is the fast path to building, testing, and changing the
reimplementation correctly. Read it before you touch anything. The user-facing
command reference is [`docs/reference/`](docs/reference/); building is in
[`docs/BUILDING.md`](docs/BUILDING.md), testing in
[`docs/TESTING.md`](docs/TESTING.md), CI in [`docs/CI.md`](docs/CI.md), and the
general contribution process in [`CONTRIBUTING.md`](CONTRIBUTING.md).

## What this repo is

A SQL-like interactive shell for Amazon DynamoDB, delivered as:

- **An engine library** (`libddbsh`, CMake target `ddbsh`): lexer, parser,
  command model, expression engine, SQL→API planner, execution behind an
  injected client (`ddbsh::IDDBClient`), and output/EXPLAIN formatting.
  **SDK-free and terminal-free** public API under `include/ddbsh/`.
- **Clients:** `ddbsh::aws` (`aws/`, the AWS SDK for C++ client) and
  `ddbsh::wire` (`wire/`, an SDK-free AWS JSON 1.0 codec and client).
- **A thin CLI** (CMake target `ddbsh-cli`, installed as the executable
  **`ddbsh`**): argument parsing, prompt, line editing + history, config-file
  loading, signal handling, and wiring the AWS client into the library. No
  lexing/parsing/execution logic lives here.
- **A browser edition** (`web/`, the engine compiled to WebAssembly with the
  AWS SDK for JavaScript) and **a Python package** (`python/`,
  `pyproject.toml`).

The original C++11 `ddbsh` (upstream tag `v0.8.1`) is the **fidelity oracle**:
its golden output is the byte-for-byte reference. Its sources are not in the
working tree; read them from git history with `git show v0.8.1:ddbsh/<path>`.
Its golden contract (family files, `.exp` results, `.sql` seeds, `ddbsh-wait`)
lives in `tests/golden/` and remains the regression contract.

## Repository layout

```
include/ddbsh/     public library headers (SDK-free, terminal-free)
  aws/             the SDK-dependent headers of ddbsh::aws
  wire/            ddbsh::wire headers
  testing/         header-only test doubles (MemoryClient, CannedTransport)
src/               engine library implementation
  parser/          flex lexer.l + bison grammar.yy (reentrant; PIMPL'd)
  expressions/     WHERE expression tree, symbol table, attribute serialization
  planner/         key-schema resolution, SELECT GetItem/Query/Scan planner
  execute/         per-command executors
  render/          output + EXPLAIN formatting
aws/               the optional AWS-backed client component (ddbsh::aws)
wire/              the SDK-free AWS JSON 1.0 codec and client (ddbsh::wire)
cli/               the ddbsh CLI (readline; links ddbsh::aws) and the
                   terminal-free batch driver (repl.cpp, ddbsh-cli-core)
web/               the browser edition (see web/README.md)
python/            the Python package (see docs/PYTHON.md)
tests/             native GoogleTest unit tests + boundary_check.sh
  golden/          golden-parity CTest project (drives the shipping binary):
                   families/ manifests, results/*.exp, data/*.sql seeds,
                   ddbsh-wait and ddbsh-put-item helpers
examples/          embedding samples (offline over MemoryClient, and live)
devtools/          run-tests (the test entry point), the edition gates it
                   calls, and helper scripts
```

## Build directories

| Directory                     | Produced by                     | Contains                                     |
|-------------------------------|---------------------------------|----------------------------------------------|
| `build-engine/`               | `devtools/run-tests`            | the shipping `ddbsh` CLI (Release)           |
| `build-golden/`               | `devtools/run-tests`            | configure-only golden-parity CTest project   |
| `build-unit/`                 | `devtools/run-tests`            | the native unit tests (Debug)                |
| `build-golden-web/`           | `devtools/run-web-golden`       | the golden project driving the browser path  |
| `build-golden-python/`, `build-python/` | `devtools/run-python-golden` | the golden project for `python -m ddbsh`; the wheel build and its virtualenv |
| `build-preset/<preset>/`      | `CMakePresets.json`             | local builds: `linux-debug`, `linux-release`, `linux-sanitize`, `wasm-release` |

All are git-ignored (`build*`), as is `test-results/`, where the gate scripts
write their logs.

## Canonical commands

```sh
# configure + build + unit tests with a preset (gcc14 + the AWS SDK for C++
# under ~/.local/aws-sdk-cpp; see docs/BUILDING.md for other hosts)
cmake --preset linux-debug && cmake --build --preset linux-debug
ctest --preset linux-debug
# also linux-release and linux-sanitize (ASan, UBSan, LSan); test presets
# exist for linux-debug and linux-sanitize

# formatting check (clang-format 15 and the repo's .clang-format; CI runs the
# same command with its clang-format-15)
git ls-files -z '*.cpp' '*.hpp' '*.h' '*.cc' '*.c' | xargs -0 clang-format --dry-run --Werror
```

The build uses warnings-as-errors (`-Wall -Wextra -Werror`, option
`DDBSH_WARNINGS_AS_ERRORS`, ON by default); the generated flex/bison
translation units are the only `-Wno-error` exceptions. That build is the
enforced lint gate. The repo carries a `.clang-tidy`, but no gate runs
clang-tidy: CI does not run it.

Use a clang-format of the same major version (15) as CI; another version
formats differently and the CI check fails. Never reformat generated or
vendored files.

## Testing

- **Run the suites with `devtools/run-tests`** (`--help` lists its options).
  It builds `build-engine/ddbsh`, runs every golden family through it against
  real DynamoDB, runs the native unit tests, and fails if either part fails.
  `--web-golden`, `--web-smoke` and `--python` run the browser and Python
  editions' gates instead; `--build-only` builds and configures without any
  AWS call. Use a raw `ctest` in a preset build directory only while
  iterating.
- **The backend is real DynamoDB** (us-east-1, plus us-east-2 and us-west-1
  for the global-tables family) through the standard AWS chain (`~/.aws`,
  `AWS_PROFILE`, `AWS_REGION`); the cross-account family uses the `cross-acct`
  profile. There is no DynamoDB Local and no endpoint override:
  `devtools/run-tests` does not check `DDBSH_ENDPOINT_OVERRIDE`, so make sure
  it is unset (the web golden and Python gates refuse it).
- **Runs cost money and are irreversible.** The suite creates and drops real
  tables (provisioned throughput, global-table replicas, backups) in the
  account you point it at: use a dedicated test account. Table names are
  fixed, so only one golden run (native, web or Python) may run in an account
  at a time; the scripts take a shared lock (`build-golden.lock`) on one
  machine. Do not interrupt a run: a run that stops mid-family can leave a
  table, or an index still building, that makes a later run fail.
- **Verify the target echo.** Before any test runs, the script prints the
  commit, region, endpoint, access key id and caller ARN. The endpoint line is
  fixed text; the caller ARN shows which account the run uses. Stop if the account is not the one
  you meant.
- **No test is skipped.** A missing credential or tool is an infrastructure
  failure to fix, not a reason to skip.
- **Artifacts** land in `test-results/`, named by the HEAD short hash:
  `test-<suite>-<hash>.{log,txt}` and `test-native-<hash>.log` (and
  `test-webgolden-…`, `test-websmoke-…`, `test-python-…` for the edition
  gates). The hash is HEAD's, so a run on a tree with uncommitted changes
  does not test that commit.
- **CI runs part of this, in its own AWS accounts** (`docs/CI.md`):
  `devtools/run-tests` (the golden and native unit suites), the offline web
  gates, and the Python offline and live pytest suites. `--web-golden`, the
  live web smoke and `--python` run only locally. GitHub Actions signs in
  through OIDC, and local runs never use those accounts.
- **Native unit tests** (GoogleTest, offline, zero cost) are the fastest
  signal while iterating; they include the EXPLAIN-via-`FakeDDBClient`
  fidelity tests and `engine_boundary_check`.

## Fidelity discipline (the regression contract)

- The golden `.exp` files in `tests/golden/results/` define behavior. Every
  command run through the shipping binary must produce the same stdout, byte
  for byte. Where the goldens are silent, the original program
  (`git show v0.8.1:ddbsh/<path>`) answers.
- Preserve exactly: the deterministic expression-alias scheme
  (`#a<prefix><n>` / `:v<prefix><n>`), the SQL→API decision matrix
  (GetItem/Query/Scan), item rendering (alpha-sorted attributes,
  quote-if-needed, `TRUE`/`FALSE`/`NULL`, top-level `: ` vs nested `:`
  spacing), status tokens, and error strings.
- The browser edition and the Python package run the same `.exp` files; only
  the `ishow-connection` `Backend:` line differs
  (`DDBSH_GOLDEN_BACKEND_REGEX`).
- An intentional divergence from the original is a deliberate, reviewed
  change: the `.exp` is re-recorded on real DynamoDB, and the family file in
  `tests/golden/families/` carries a comment stating the reason. Existing
  divergences are annotated there.

## Library/CLI boundary

- The engine library (`include/ddbsh/*.hpp`, `src/`) and `wire/` have **no**
  terminal/I/O/process dependency: no `readline`, `iostream`, `cout`/`cerr`,
  `printf`, `FILE*`, no `exit`/`abort`, no `assert` on user/service/data
  paths, and no `<aws/...>` includes. Errors propagate as
  `Result<T> = std::expected<T, ddbsh::Error>`.
- `tests/boundary_check.sh` (CTest `engine_boundary_check`) enforces the I/O
  and exit rules (`iostream`, `cout`/`cerr`, `printf`/`fprintf`/`fputs`,
  `FILE*`, `exit(`, `abort(`) over `include/ddbsh`, `src` and `wire`, and no
  `<aws/...>` in the SDK-free headers; the `readline` and `assert` rules are
  checked in review. Run it before you open a pull request.
- SDK translation lives only in `aws/` (the optional `ddbsh::aws` component),
  behind the `ddbsh::IDDBClient` seam. `engine_boundary_check` also asserts
  that no SDK-free `include/ddbsh/*.hpp` header includes `<aws/...>`
  (SDK-dependent headers live under `include/ddbsh/aws/`).

## Interactive input: the isql `go` model

The CLI assembles input Sybase-isql style: it buffers physical lines until a
**terminator line**, then hands the whole batch to the engine
(`docs/reference/README.md`).

- The default terminator is the word `go` on a line by itself
  (case-insensitive).
- A bare `;` does **not** execute interactively — it only ends a statement
  inside the batch. `go`, a blank line (with `-t` and no argument), or EOF
  flushes.
- `-c`/`-f` always flush at EOF, which is why the golden `.exp` command
  strings (`;`-terminated, EOF-flushed) produce byte-identical output.

This is a deliberate, documented CLI-only divergence from the original; the
engine still parses `;`-terminated statements.

## Known gotchas

- **EXPLAIN of a SELECT is NOT backend-free.** The planner resolves the key
  schema via `DescribeTable`, so `EXPLAIN SELECT` against a table that does not
  exist fails with DescribeTable's error. The deterministic, backend-free EXPLAIN signal is
  the native `FakeDDBClient` tests, not the shipping binary against a bare
  account.
- **Shipping binary name.** The CLI builds as `ddbsh` (`build-engine/ddbsh`);
  the library file is `libddbsh`, so the executable and the library never
  collide.
- **AWS SDK toolchain.** A prebuilt AWS SDK must be linked with the compiler
  it was built with. The CMake presets select gcc14 (`gcc14-gcc`/`gcc14-g++`);
  `devtools/run-tests` defaults to them too, and `CC`/`CXX` override its
  choice. A compiler without C++23 `std::expected`, such as GCC 11, cannot
  build the engine.

## Git workflow

- Work on a `dev/<slug>` branch and open a pull request to `main`; `main` is
  protected, so changes land only through pull requests.
- Commit early and often; imperative first line ≤72 chars.
- Every source file carries the Apache-2.0 header used by the existing files
  (see `LICENSE`); vendored third-party files keep their upstream headers, and
  JSON files and the byte-exact golden data carry none.

## Versioning

The project has a single version, in `CMakeLists.txt`
(`project(ddbsh VERSION x.y.z)`). Every merged change bumps the **patch**
version, so every merge is a unique version; minor and major bumps are the
maintainers' call. A bump also updates the version shown in `README.md`,
`docs/PYTHON.md`, `docs/configurations/` and `docs/reference/control.md`, and
the version and `ddbsh==` pin in `python/alias/pyproject.toml`
(`python/tests/test_alias.py` checks them). The unit tests derive the expected
version from `ddbsh::version()`. A maintainer tags the merge commit on `main`
`v<MAJOR>.<MINOR>.<PATCH>`, which publishes the site and the PyPI packages
(`docs/CI.md`).
