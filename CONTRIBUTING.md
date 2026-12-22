# Contributing to moqx

This document describes current guidelines for contributing to the `moqx` project, and related OpenMOQ repos. Openness and community participation are foundational principles of the OpenMOQ Consortium. All are welcome and encouraged to use the software here freely, and contribute to testing, fixing, and enhancing the code when possible.

The following describes the general philosophy and approach for handling contributions. The process remains flexible and subject to review, and may change in the future. The ultimate goal is to facilitate the production of high-quality, high-performance, professional-grade software.

## Pull request scope and content

**Each PR should address a single and logically cohesive thesis.**

This makes reviews more approachable and more likely to occur. Avoid bundling various unrelated changes and ad hoc changes.

**Keep each PR under 1,000 added lines of source.** Only lines added under `src/` count; tests, docs, build files and scripts do not.

- Over 1,000 lines, split the PR into a stack with [`gh stack`](https://github.com/github/gh-stack). A reviewer can accept a larger PR when a split does not make sense.
- Over 2,000 lines, the PR has to be split before it can land.
- `gh stack` needs push access to this repo. From a fork, open the parts one at a time against `main`, each after the previous one lands, or ask a maintainer to push the stack for you.

The following is a list of ideals for PR content — developer discretion and sound judgement is expected:

- The title should clearly reflect the functional impact of the PR (in most cases this becomes the commit message on the merge commit).
- The description should contain additional technical details and solution rationale.
- If the PR addresses an existing issue, reference it in the description — `Fixes #N` to auto-close on merge, or `Refs #N` for partial or related work.
- Tests or other evaluation criteria should be included for independent pass/fail evaluation (including unit tests where possible).
- Relevant logs, developer test output, or other supporting material may be attached to support the review process.

## PR state

PRs with all checks passing may be merged by maintainers at unpredictable times based on availability and relative priority. The author can signal merge intent in the following ways:

- **Draft** — not ready for review; CI still runs.
- **`WIP:` prefix** — ready for review and CI, not ready for merge.
- **Ready** (non-draft, no `WIP:` prefix) — merge when all checks pass (manual for now).

## How to contribute

`moqx` is a public repo — fork-based PRs are welcome.

- Outside contributors: fork, branch, PR against `main`.
- Org members: branch directly on this repo, PR against `main`.

PRs run CI with no secrets. Publish, release, and deploy run only on
`push: main` after merge.

## Reviews

At least one approving review is required. The reviewer pool is small —
be patient, reciprocate.

Gemini reviews a PR from a branch in this repository only when someone
adds the `gemini-review` label. The label is removed when the review
starts, so add it again for another review. GitHub doesn't run the review
while the PR has merge conflicts: resolve them, then remove the label and
add it again. A review with nothing above LOW also approves the reviewed
commit, and that approval counts toward the required one.

To ask Gemini a question, start a PR comment or a review-thread reply
with `/gemini` and your question, then add the label. If any such
questions are still unanswered, Gemini answers them in place of a
review. It answers people with write access, on PRs from branches in
this repository; other contributors can ask a maintainer to pass a
question on.

**Admin override** (`gh pr merge --admin`) is for:
- CI/infrastructure repairs blocked by branch protection itself.
- Release-critical merges under urgency.
- Docs-only or other low/no-risk changes.

## CI

- `ci pr` — format, build (linux + asan), tests. Must pass before merge.
- `ci main` — publish / release / deploy on push to `main` and `release/*`.

See [docs/ci-architecture.md](docs/ci-architecture.md).

## Branches

The following branch naming conventions are offered as developer guidance:

- `main` — rolling head; `snapshot-latest` builds from here.
- `release/<name>` — pinned demo / customer release branches. See [docs/release.md](docs/release.md).
- `devops/*`, `feature/*`, `fix/*`, `hotfix/*` — convention only, no enforcement.

The specific suffix branch name is up to the developer — something informative is often helpful (please clean up stale branches).

## Merge

PRs are squash-merged; the PR title becomes the commit message on `main`.
Authors are encouraged to maintain a concise, informative commit
history on the branch — it aids review. Authors may request a merge commit in the
PR description if preserving history on `main` is warranted.

> **Note:** *Delete branch on merge* is the current default setting.

## Changelog

[CHANGELOG.md](CHANGELOG.md) follows [Keep a Changelog 1.1.0](https://keepachangelog.com/en/1.1.0/). Versions follow [Semantic Versioning 2.0.0](https://semver.org/spec/v2.0.0.html).

- A PR adds an entry file for its user-visible changes to [changelog.d/](changelog.d/README.md); that README defines the format.
- An entry covers what an operator or client of the shipped product can observe.
- Wording, format and routing of diagnostic log messages (XLOG and XCHECK output) are not user-visible; the access log is.
- A headline feature goes in `changelog.d/headline/`.
- Everything else goes in the matching section directory: `added`, `changed`, `deprecated`, `removed`, `fixed` or `security`.
- `Dependencies` belongs to the release PR (see [docs/release.md](docs/release.md#changelog)). Other PRs do not add or edit it.
- Write for the operator, not the reviewer: what changed for them, in one sentence. Name the config key, flag or endpoint.
- Link the doc section that covers the change, when one exists.
- A breaking change starts with `**Breaking:**`.
- CHANGELOG.md version headings are in setext form, underlined with `===`.

Cutting a release: see [docs/release.md](docs/release.md#changelog).

## Local development

Before submitting:

1. `scripts/dev/format.sh` — formats and lints C++ and Python. Needs
   clang-format 19 and either `uv` or the pinned ruff on PATH.
2. Build and run tests locally.
3. Update [docs/config.md](docs/config.md) or [RUNNING.md](RUNNING.md)
   if you changed admin API or runtime config.
4. Add tests; bug fixes include a regression test.

## Issues

GitHub Issues track bugs and features. Include version, config, repro
steps, logs.

## Security & License

Report security issues via [SECURITY.md](SECURITY.md) — not public
issues. Contributions are licensed under [LICENSE](LICENSE).

Every C/C++ source file starts with one of two headers. New files use:

```cpp
/*
 * Copyright (c) OpenMOQ contributors.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */
```

Files copied or substantially derived from moxygen keep Meta's copyright:

```cpp
/*
 * Copyright (c) Meta Platforms, Inc. and affiliates.
 * Copyright (c) OpenMOQ contributors.
 * Originally from github.com/facebookexperimental/moxygen.
 * This source code is licensed under the Apache 2.0 license found in the
 * LICENSE file in the root directory of this source tree.
 */
```

A file description below the header is optional. If a file has one, put it in
its own comment.
