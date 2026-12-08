<!--
Copyright 2026 ddbsh reimplementation contributors.
SPDX-License-Identifier: Apache-2.0
-->

# Continuous integration

This note is for maintainers. It covers the GitHub workflows, the AWS accounts
they use, the publish of the project's site, <https://www.ddbsh.org/>, and the
publish of the Python packages to PyPI.
[TESTING](TESTING.md) describes the suites themselves.

## Contents

- [What runs when](#what-runs-when)
- [AWS accounts and roles](#aws-accounts-and-roles)
- [GitHub environments](#github-environments)
- [The golden suite in CI](#the-golden-suite-in-ci)
- [Pull requests from forks](#pull-requests-from-forks)
- [The site publish](#the-site-publish)
- [The Python packages](#the-python-packages)
- [Releasing a version](#releasing-a-version)
- [Updating the pins](#updating-the-pins)
- [Rules for workflow changes](#rules-for-workflow-changes)

## What runs when

| Workflow | When | Jobs | AWS |
|---|---|---|---|
| `test.yml` | every pull request, every push to `main`, on demand | `aws-sdk` builds and caches the pinned AWS SDK for C++; `native` runs the native unit tests; `sanitize` runs them under ASan, UBSan and LSan; `format` checks clang-format 15; `real-dynamodb` runs the golden suite and the live Python tests (or, for a pull request from a fork, `real-dynamodb-fork-notice`) | `real-dynamodb` only, environment `ci` |
| `build.yml` | every pull request, a created release, on demand | `build-linux` builds the release binary; `build-wasm` builds, packages and checks the browser bundle | none |
| `web-bundle.yml` | called by `build.yml` and `publish-site.yml` | builds the browser bundle, runs the offline web gates and uploads the artifact `ddbsh-web-bundle` | none |
| `publish-site.yml` | every tag `vMAJOR.MINOR.PATCH`, on demand on a tag | `bundle` (the reusable workflow), then `publish` | `publish` only, environment `site` |
| `python.yml` | every pull request, every push to `main`, on demand; called by `pypi.yml` | `sdist` builds the source distribution and a wheel from it; `wheels` builds and tests the wheels with cibuildwheel on five platforms; `alias` builds and tests `libddbsh` | none |
| `pypi.yml` | every tag `vMAJOR.MINOR.PATCH` (PyPI), on demand (TestPyPI) | `build` (the reusable `python.yml`), `check`, then `pypi-ddbsh` and `pypi-libddbsh`, or `testpypi-ddbsh` and `testpypi-libddbsh` | none; the publish jobs sign in to the package index, environments `pypi`, `pypi-libddbsh`, `testpypi` and `testpypi-libddbsh` |
| `homebrew.yml` | a created release, on demand | updates the `aws/homebrew-tap` formula | none |

The real-DynamoDB job waits for the `native` and `format` jobs, so a pull
request whose native unit tests or formatting check fail never takes a
golden-suite slot. It does not wait for `sanitize`, which takes longer.

## AWS accounts and roles

GitHub signs in to AWS through OIDC; no AWS credential is stored on GitHub.
Each role below trusts only GitHub's OIDC provider, with audience
`sts.amazonaws.com` and the exact subject
`repo:awslabs/dynamodb-shell:environment:<environment>`, except the cross
role, which trusts only the CI main role.

| Account | Used for | Role | What the role may do |
|---|---|---|---|
| 291751120739 | CI main: the whole golden suite, in us-east-1, plus us-east-2 and us-west-1 for the global-tables family | `ddbsh-ci-tests` (environment `ci`; sessions up to 2 hours) | DynamoDB on this account's resources in any region; account-level DynamoDB `List*` and `Describe*`; reads of replica auto scaling; assume `ddbsh-ci-cross`. It may never put or delete a table's resource policy. |
| 457765142880 | CI cross: the cross-account family | `ddbsh-ci-cross`, assumed from `ddbsh-ci-tests` | DynamoDB on `ddbsh_test_table_1` in us-east-1 only; `ListTables`, `DescribeLimits`, `DescribeEndpoints`. No resource policies. |
| 321345175056 | the site (stack `ddbsh-web-site`) | `ddbsh-web-site-publisher` (environment `site`) | only the template's deployer policy: list the bucket, put and delete its objects, invalidate the distribution. It cannot read the bucket's settings or an invalidation's status. |

The CI accounts hold no tables but the suite's. Local test runs are meant to
use other accounts (no script refuses a CI account locally); then a local run
and a CI run never delete each other's tables.

## GitHub environments

| Environment | Protection | Variables (no secrets) |
|---|---|---|
| `ci` | none, so pull requests, `main` and manual runs can use it | `CI_ROLE_ARN` (`arn:aws:iam::291751120739:role/ddbsh-ci-tests`), `CI_CROSS_ROLE_ARN` (`arn:aws:iam::457765142880:role/ddbsh-ci-cross`), `CI_REGION` (`us-east-1`) |
| `site` | deployments only from tags matching `v[0-9]*`; no reviewers and no wait timer | `AWS_ROLE_ARN` (the publisher role), `SITE_BUCKET`, `SITE_DISTRIBUTION_ID`, `SITE_REGION` |
| `pypi`, `pypi-libddbsh` | deployments only from tags matching `v[0-9]*`; no reviewers and no wait timer | none |
| `testpypi`, `testpypi-libddbsh` | deployments from the branches `main` and `dev/*` and from tags matching `v[0-9]*`; no reviewers and no wait timer | none |

`ddbsh` publishes through `pypi` and `testpypi`, and `libddbsh` through
`pypi-libddbsh` and `testpypi-libddbsh`; the reason is in
[The Python packages](#the-python-packages). A maintainer with admin rights on
the repository creates the four environments in its settings, with the
protection rules in the table above; none has variables or secrets. PyPI and
TestPyPI accept an upload from them through the projects' trusted publishers
(see [The Python packages](#the-python-packages)).

The workflows also fix the accounts themselves: the credentials step accepts
only 291751120739 in `test.yml` and only 321345175056 in `publish-site.yml`,
and the cross-account profile names the cross role in 457765142880. A changed
variable therefore cannot point a run at another account; that takes a
change to the workflow file.

## The golden suite in CI

The `real-dynamodb` job:

1. Builds `ddbsh` and configures the golden suite with
   `devtools/run-tests --build-only`, and builds the Python package, before
   any credential exists on the runner.
2. Signs in as `ddbsh-ci-tests` with `aws-actions/configure-aws-credentials`,
   which writes the session to the `[default]` profile in `~/.aws`
   (`aws-profile: default`) and exports no `AWS_*` variable.
3. Adds a `cross-acct` profile: `role_arn` is the cross role and
   `source_profile` is `default`. ddbsh performs the AssumeRole into the cross
   account itself, the path the cross-account tests exist to exercise.
4. Runs `devtools/check-ci-target`, which fails the job unless:
   - no credential (a web identity included), profile or endpoint override is
     in the environment;
   - the AWS CLI resolves `[default]` to the CI main role and `cross-acct` to
     the cross role;
   - ddbsh itself, run as the cross-account family runs it, names the cross
     role in DynamoDB's access-denied message for a table the role may not
     read.
5. Runs the golden suite with `devtools/run-tests` (90 minutes at most).
6. Runs the live Python tests (`python/livetests`) with the Python package it
   built in step 1, through the same two profiles, whenever the target check
   passed and the run was not cancelled. They create and drop `ddbsh_py_live`
   in the main account and the cross-account family's `ddbsh_test_table_1` in
   the cross account. The log is `test-results/test-cipython-<hash>.log`.
7. Runs the cleanup tests afterwards (`ctest -R '^test-cleanup'`: the
   `test-cleanup` and `test-cleanup-last` families) whenever the target check
   passed, even after a failure or a cancellation. They drop the suite's fixed
   tables in both accounts. A failed target check skips them, because the
   drops are destructive and the target is unverified. DynamoDB refuses to
   delete a table while one of its indexes is being created, so
   `test-cleanup-last` waits up to 15 minutes for `icdwarmthroughput0`'s index
   to finish before it drops that table. A wait that runs out, or a refused
   drop, fails the step. The step's 20-minute limit leaves room for the wait.
8. Uploads `test-results/test-*` as the artifact `real-dynamodb-<run>-<attempt>`
   (kept 14 days) and adds the run's summary to the job summary. On a pull
   request, the checkout is GitHub's merge of the branch into `main`, so the
   file names carry that merge commit's short hash, not the branch head's.
   Any signed-in GitHub user can download the artifact, so the job sets
   `DDBSH_REDACT_KEY_ID=1`: the summary and the log show the session's access
   key id only by its first and last four characters (`ASIA…WXYZ`), and the
   caller ARN in full.

**Why a profile and never environment variables.** ddbsh takes credentials
from `AWS_ACCESS_KEY_ID`, `AWS_SECRET_ACCESS_KEY` and `AWS_SESSION_TOKEN` before
it reads any profile. If the session were in the environment, which is
`configure-aws-credentials`' default, ddbsh would ignore
`AWS_DEFAULT_PROFILE=cross-acct`, and the whole cross-account family would run
in the main account with every test passing. The target check fails the job
when any of those variables is set.

**One run at a time.** The suite's table names are fixed, so the job is in the
concurrency group `real-dynamodb`. A running job is never cancelled. GitHub
keeps at most one waiting job per group, so a newer waiting job replaces an
older one; the replaced job shows as cancelled but never touched AWS. Re-run
it if you need its result.

**Leftover tables.** The cleanup step drops the tables that most families
create. It does not list the tables of the composite-GSI, vector, explain,
show, formats, statement-end and global-tables families, or the create-drop
family's `icddpe` and `icddpd`: only the tests that create them drop them. A
run that stops in the
middle of one of those families can therefore leave its tables behind. A
leftover usually makes one later run fail, and that run removes it. When no
run is in progress, any table in the two CI accounts is a leftover; a
maintainer with access to the account can remove it:

```sh
aws dynamodb list-tables --region us-east-1
aws dynamodb delete-table --table-name <table> --region us-east-1
```

`delete-table` also refuses a table while one of its indexes is being created
("Cannot delete table while indexes are being created, updated, or
deleted."). The create-drop family adds an index with warm throughput to
`icdwarmthroughput0`, and DynamoDB has taken more than 25 minutes to build it.
The suite's last tests wait for that index and then drop the table. A run
that stops within about 10 minutes of creating the index can still leave the
table behind: the cleanup step's wait, 15 minutes at most, can run out before
the index is built. Before you delete a table with indexes, wait until every
`IndexStatus` is `ACTIVE`:

```sh
aws dynamodb describe-table --table-name icdwarmthroughput0 --region us-east-1 --query "Table.GlobalSecondaryIndexes[].IndexStatus"
```

`icddpe` is created with deletion protection on, which `delete-table`
refuses. Turn the protection off and wait for the table to be active first:

```sh
aws dynamodb update-table --table-name icddpe --no-deletion-protection-enabled --region us-east-1
aws dynamodb wait table-exists --table-name icddpe --region us-east-1
```

`gttest`, the global-tables family's table, lives in us-east-2 with a replica in
us-west-1. Remove the replica first, wait until it is gone from the table's
`Replicas`, then delete the table:

```sh
aws dynamodb update-table --table-name gttest --region us-east-2 --replica-updates '[{"Delete":{"RegionName":"us-west-1"}}]'
aws dynamodb describe-table --table-name gttest --region us-east-2 --query "Table.Replicas"
aws dynamodb delete-table --table-name gttest --region us-east-2
```

## Pull requests from forks

GitHub gives a pull request from a fork no OIDC token, so the golden suite
cannot run for it. The job "Golden suite (real DynamoDB): fork pull request"
fails with that explanation instead of skipping silently.

A maintainer can run the suite on the change by pushing it to a branch of
`awslabs/dynamodb-shell` and opening a pull request from that branch.
**Review the whole change before you push it.** From the push on, the
branch's code runs with this repository's secrets and `GITHUB_TOKEN`, and with
the CI role:

- a workflow that the change adds or edits can run on the push itself, before
  any pull request exists, with every secret this repository's workflows can
  read and with its `ci` environment. One of those secrets is `TOKEN`, which
  `homebrew.yml` uses to update the `aws/homebrew-tap` formula that Homebrew
  users of ddbsh install;
- the branch's workflows can also give their `GITHUB_TOKEN` write access with
  a `permissions:` key. Unless a ruleset limits who may create `v*` tags, the
  token can create a version tag and, through `workflow_dispatch`, start on
  that tag any workflow that has that trigger on `main`. The run uses the
  workflow file as it is at the tag, so a job in it can use the `site`
  environment, sign in as `ddbsh-web-site-publisher` and replace the site,
  the page where visitors paste short-term AWS credentials;
- unless the repository stops GitHub Actions from approving pull requests,
  the same token can approve pull requests, the one you open from the branch
  included, and merge them into `main`;
- the pull request runs the branch's workflows, `devtools/` scripts, build
  and tests, and the `ddbsh` it builds, in a job that signs in as
  `ddbsh-ci-tests`. That role may use DynamoDB throughout 291751120739 and
  assume `ddbsh-ci-cross`.

Read every changed file, everything under `.github/` and `devtools/`
included, then push exactly the commit you reviewed, by its full hash (here
`origin` is `awslabs/dynamodb-shell`):

```sh
git fetch origin pull/<number>/head
git push origin <reviewed-commit>:refs/heads/<branch>
```

If the author pushes more commits, review those before you push them.

## The site publish

`publish-site.yml` runs when a tag such as `v0.12.2` is pushed. The `bundle`
job builds the bundle from the tagged commit with `web-bundle.yml`, the same
build pull requests run. The `publish` job, in the `site` environment:

1. **Guards**, before any AWS call. The run must be on a tag
   `vMAJOR.MINOR.PATCH`; the tag's commit must be on `main`; the tag must be the
   newest such tag on `main`, so an older tag cannot replace a newer release;
   and the environment's variables must be well formed.
2. **Checks the downloaded bundle**: `SHA256SUMS`, the folder name
   `ddbsh-web-<version>` (which comes from the CMake project version, so it
   must match the tag), and the folder's files against `web/bundle-files.txt`.
3. **Signs in** as `ddbsh-web-site-publisher`, again as a profile, for 15
   minutes.
4. **Uploads** with the tag's own `web/hosting/aws/deploy.sh`, which also
   invalidates the distribution.
5. **Checks the live site anonymously**:
   `devtools/check-web-hosting --anonymous https://www.ddbsh.org/ --bucket-domain <bucket>.s3.<region>.amazonaws.com --wait 900`.
   It waits up to 15 minutes for the site to serve the new files, then checks
   every file's status, content type, `Cache-Control`, security headers and
   sha256, the HTTP redirect, and that the bucket refuses anonymous reads. The
   publisher role cannot read the invalidation, so serving the right bytes is
   the test. The check reaches only the CloudFront edge location nearest the
   runner: other edge locations can serve the old files until the
   invalidation finishes there. The log is kept as the artifact
   `site-publish-<run>-<attempt>`.

Two `publish` runs never overlap (concurrency group `site-publish`).

**When a publish fails.**
- A failure before step 4 leaves the site unchanged.
- A failure in step 4 or 5 can leave the site with a mix of old and new files,
  or with files that were not checked. Use **Re-run failed jobs**: the upload
  sends what changed and the check runs again. GitHub allows re-runs for 30
  days; after that, run the workflow by hand (**Run workflow**) on the tag.
- Running the workflow on a branch fails: the `site` environment accepts only
  tags.

**Rolling back** is a fix forward: revert the change on `main`, then tag the
next patch version. The workflow has no way to publish an older version. The
by-hand procedure in [HOSTING](HOSTING.md#publish-a-new-version) still works
for anyone with the deployer policy.

## The Python packages

`python.yml` builds every Python package on each pull request, without
publishing anything:

- `sdist`: the `ddbsh` source distribution, then a wheel built from it in a
  fresh virtual environment outside the checkout, and a query on an in-memory
  connection. A source file the sdist leaves out fails here.
- `wheels`: [cibuildwheel](https://cibuildwheel.pypa.io/), configured in
  `pyproject.toml` (`[tool.cibuildwheel]`), builds CPython 3.9 to 3.13 wheels
  on five runners: Linux x86_64 and aarch64 (in the `manylinux_2_28`
  container), macOS arm64 and x86_64, and Windows AMD64. Each wheel runs the
  offline pytest suite, `python/tests`. The Linux container's bison is too
  old for the grammar, so `python/ci/before-all-linux.sh` builds bison 3.8.2
  from its release tarball, checked against a pinned SHA-256; macOS uses
  Homebrew's bison and Windows `winflexbison3` from Chocolatey.
- `alias`: builds `libddbsh` (`python/alias`) and tests it with the Linux
  x86_64 `ddbsh` wheel.

`pypi.yml` publishes them. Its `check` job runs before any upload and stops
the publish unless:

- on a tag, the tag is `v<version>`, where the version is the CMake project
  version in `CMakeLists.txt`, and the tag's commit is on `main`;
- the files are exactly the 25 wheels (five platforms, five Python versions),
  the `ddbsh` sdist, and the `libddbsh` wheel and sdist, all of that version.
  (`python/alias/pyproject.toml` writes its version and its `ddbsh==` pin out;
  `python/tests/test_alias.py`, which every wheel job runs, checks that both
  equal the CMake version);
- `twine check --strict` accepts them.

On each index, one job uploads `ddbsh`, and a second job, which waits for the
first, uploads `libddbsh`, which depends on it. A file the index already has
is skipped, so **Re-run failed jobs** repeats a publish that failed half way. PyPI never accepts a file name twice, so a
version cannot be replaced; fix forward with the next patch version.

- **A tag** `vMAJOR.MINOR.PATCH` publishes to PyPI, in the environments `pypi`
  (`ddbsh`) and `pypi-libddbsh` (`libddbsh`).
- **Run workflow** publishes to TestPyPI, in the environments `testpypi`
  (`ddbsh`) and `testpypi-libddbsh` (`libddbsh`), from
  `main`, a `dev/*` branch or a tag matching `v[0-9]*`. Use it to try a publish before a release;
  TestPyPI also keeps a version once uploaded, so a second run of one version
  uploads only the files the index does not have yet. GitHub offers **Run
  workflow** (and `gh workflow run`) only for a workflow that is on the
  default branch, so a change that adds or renames `pypi.yml` cannot be
  dispatched from its own pull request: merge it first, then run it from
  `main`.

The uploads use [trusted publishing](https://docs.pypi.org/trusted-publishers/):
the job's OpenID Connect token is exchanged for a short-lived upload token, and
no PyPI token is stored on GitHub. Each project on each index needs a trusted
publisher with owner `awslabs`, repository `dynamodb-shell`, workflow
`pypi.yml`, and its own environment:

| Project | pypi.org | test.pypi.org |
|---|---|---|
| `ddbsh` | `pypi` | `testpypi` |
| `libddbsh` | `pypi-libddbsh` | `testpypi-libddbsh` |

Before a project's first upload this is a *pending* publisher, added under the
account's **Publishing** page; a pending publisher does not reserve the name,
and the first upload creates the project. An index accepts only one pending
publisher for each owner, repository, workflow and environment, so two new
projects cannot share an environment. That is why `libddbsh` has environments
of its own.
A maintainer adds each trusted publisher by hand on pypi.org and
test.pypi.org, with the values above.

## Releasing a version

1. Merge the pull request on GitHub.
2. Tag the merge commit `vMAJOR.MINOR.PATCH` and push the tag. This runs the
   site publish and the PyPI publish.
3. When both publishes are green, create the GitHub Release from the tag. Creating
   a Release runs `build.yml` and `homebrew.yml`, which updates the
   `aws/homebrew-tap` formula, so create it deliberately and last.

## Updating the pins

- **Actions** are pinned by full commit SHA, with the release in a comment
  (`uses: actions/checkout@<sha> # v7.0.1`), except the Homebrew bump action
  in `homebrew.yml`, which is pinned by its tag (`v3.11.0`). To update one, look up the
  release's commit (for an annotated tag, the commit it points to), replace
  the SHA and the comment in every workflow that uses the action, and run
  [actionlint](https://github.com/rhysd/actionlint) on the workflows.
- **cibuildwheel** is an action pin like the others; the Python versions and
  the manylinux image are in `pyproject.toml`. **bison** for the Linux wheels
  is pinned by version and SHA-256 in `python/ci/before-all-linux.sh`.
- **The AWS SDK for C++** is pinned in `test.yml` by `AWS_SDK_CPP_VERSION` and
  `AWS_SDK_CPP_COMMIT`; change both together. The `aws-sdk` job refuses a tag
  whose commit differs. The cache key contains the version, the runner image
  and the compiler version, so a change to any of them builds the SDK once
  more; raise the key's `-r1` suffix when the build recipe changes.
- **Emscripten** is pinned to 3.1.61 in `web-bundle.yml`. The vendor check and
  the offline web gates run on Node 22 from `actions/setup-node`: the emsdk that
  `setup-emsdk` installs brings Node 18.20.3, and the devtools scripts prefer a
  Node 20+ on `PATH` to it.
- **clang-format** is 15 (15.0.7, the `clang-format-15` package of Ubuntu
  24.04). The `format` job runs on `ubuntu-24.04` so the version stays fixed.
  Format with the same major version locally:
  `git ls-files -z '*.cpp' '*.hpp' '*.h' '*.cc' '*.c' | xargs -0 clang-format-15 --dry-run --Werror`.

## Rules for workflow changes

- Every workflow except `homebrew.yml` starts with `permissions: {}`, and
  each job asks only for what it needs: `contents: read`, plus
  `id-token: write` for the jobs that sign in to AWS (`real-dynamodb`, the
  site's `publish`) and the four publish jobs of `pypi.yml` (one per package
  per index), which have no other permission.
- `actions/checkout` runs with `persist-credentials: false`.
- Pull requests trigger workflows through `pull_request`, never
  `pull_request_target`, which would run a fork's code with this repository's
  token, environments and AWS roles.
- No `${{ }}` expression goes inside a `run:` script. Event data and variables
  reach a script through `env:`, quoted.
- Credentials reach a runner only as a profile (`aws-profile`), never as
  environment variables.
- Adding or removing a programming language in the repository also needs the
  repository's CodeQL language list updated in its settings.
