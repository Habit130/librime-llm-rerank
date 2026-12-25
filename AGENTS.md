# AGENTS.md

Repository instructions for every coding agent and harness.

## Governance (`agov`)

habit delegates repository-wide business work, PR creation and squash merge through `agov`,
subject to `agov-risk`, `plugin-native` and `plugin-eval`. Governance state stays outside Git.

- Discussion, research and review are read-only. First run `agov inspect --json` in the registered
  checkout for implementation or handoff. Verify the program and delegation. Resume the existing
  goal or use `agov start --intent "<request>"` from the latest `origin/master` for new work.
- Check uncertain paths with `agov inspect --path <file> --json`. Commit on a `<type>/<kebab-slug>`
  branch. Before an authorized push, check scope with `agov inspect --json`, confirm the branch
  has its own commit and verify `gh` acts as Habit098. Fix CI failures in a new commit. Rerunning
  a product check creates duplicate checks that block delivery.
- Use `agov deliver --json` for independent review and all required local checks. Add `--file`
  with a PR JSON file outside the repository for creation and `--goal <id>` for multiple goals.
- On `review_required`, arrange independent blind reviews by risk. Provide only the `packet` and
  read-only repository access, with no implementation context or other reviewers’ opinions.
  Each `clear` covers the entire change. Follow the tool’s guidance for follow-up reviews.
  Wait for an ongoing review of the same `requestDigest`.
  Never self-review, answer for reviewers or edit replies. Verify origin and digest. Save raw
  replies outside the repository and return them together with one `--feedback <file>` each.
- Fix blockers on the same goal until `status` is `accepted`, `receipt.current` is true and
  `receipt.head` matches the accepted commit. Product sign-off, release and activation are separate.
- Parallel writers use separate worktrees or clones. Deliver one branch at a time from the
  registered checkout. Delegation never widens authorization.
- If registration or authority is unclear or rules conflict, pause that action and ask habit.
  Never register, reconfigure, switch versions or bypass governance on your own.

### Sensitive changes

`agov` doesn't deliver a change that touches a sensitive path, even one reverted later. Put it on
its own branch and in an ordinary PR; habit approves the head and merges it. `agov-risk` fails until
habit approves, so rerun it after the approval. A submodule pointer or symbolic link change always
fails `agov-risk`, approved or not: habit decides how it lands, so ask before preparing one.

Sensitive paths are `agov`'s built-in ones, such as `.github/`, `.claude/` and `AGENTS.md`, plus
this repository's own: the input archive, the fact store and recorder, daemon control, deployment
and maintenance operations, and the scripts that verify the plugin. `.github/CODEOWNERS` lists them
all. A new file of one of these kinds is a sensitive change too, even before the list names it:
deliver it the same way and name it in the PR, so habit can have the list extended. The list is
generated: `docs/agents/build.md` says from what.

## Hard limits

- No agent pushes to `master`, force-pushes, rewrites pushed history, or changes rulesets,
  repository or Actions settings, or Actions secrets. The only merge an agent makes is the one
  `agov deliver` requests.
- No agent uses habit's maintainer account or its alias, `ghm`.
- No agent discards work it doesn't own: another session's branch, worktree or uncommitted changes.
- Never read, print, commit or post a credential. Name one only by its type and location. Tell habit
  at once about an exposed one; habit rotates it, and nobody rewrites history.
- Releases, live deployment, launchd registration and enabling input recording each need habit's
  explicit go-ahead. A merge enables none of them.

## Verification

While iterating, target the affected module, e.g. `python3.11 -m unittest daemon.test_retention`.
For shared formats or ordering changes, check affected consumers and native behavior too.
Reviewers can probe doubtful behavior without routinely repeating the suite.

Leave `scripts/smoke.sh` to `agov` at delivery. CI covers native builds and the full C++, daemon
and eval suites. Check affected `tools/check_*` contracts separately. Real models and live input
need separate evidence. Follow `docs/agents/build.md` and report remaining gaps.

## Project and scope

`librime-llm-rerank` is a librime plugin that reranks IME candidates with a
language model conditioned on preceding text (上文). It is a separate repository,
not part of `Habit130/squirrel` and not its submodule. Installation through
`librime/install-plugins.sh Habit130/librime-llm-rerank` strips the `librime-`
prefix and clones it to `librime/plugins/llm-rerank`; librime's plugin CMake
auto-discovers that directory.

Development targets **Simplified Chinese only**, through `luna_pinyin`. Do not
generalize for Traditional Chinese or other script variants.

The original design is `Habit130/squirrel#16`, with original implementation
tickets #17–#22 there. These are historical design references, not an alternative
tracker for this repository's new work.

Use branch prefixes `feat/`, `fix/`, `docs/`, `refactor/` or `chore/`.

## Domain vocabulary

When working on candidate ordering or scoring, use the vocabulary from
`Habit130/squirrel`'s root `CONTEXT.md`: 候选 / span / 类别 / 重排组 / 同音候选 /
权重 / 品质 / 合并序 / 发射顺序 / 重排 / 组句 / 上文 / 语言模型分数. In particular,
权重 is log-space and 品质 is probability-space; do not mix them. This repository
does not inherit Squirrel's agent instructions.

## librime conventions

Match librime's idioms rather than introducing foreign abstraction layers:

- **Rerank filter:** follow `librime/src/rime/gear/single_char_filter.cc`: a
  `PrefetchTranslation` subclass rearranges candidates through `cache_.splice`,
  wrapped by a `Filter` whose `Apply` returns that translation.
- **Schema configuration:** follow `TranslatorOptions` in
  `librime/src/rime/gear/translator_commons.cc`. Guard `if (!ticket.schema)
  return;`, then use `config->Get*(ticket.name_space + "/key", &member_)`.
  Parameters live under the component's namespace so `.custom.yaml` patches can
  override them. An unaliased filter receives the generic `"filter"` namespace;
  fall back to its component name, as `Simplifier` and `ReverseLookupFilter` do.
- **Engine notifiers:** follow `librime/src/rime/gear/memory.cc`: connect in the
  constructor and disconnect every connection in the destructor.

## Chain-end pull timing

This filter is at the end of the filter chain, after uniquifier.
`UniquifiedTranslation` deduplicates against the menu's already-emitted
candidates. Buffering between it and the menu checks against a stale window and
can leak post-simplification duplicates, observed with `zh_hans` enabled.

- Pull upstream on demand through `PrefetchTranslation::Replenish()`, no faster
  than the consumer; never prefetch in the constructor.
- A rerank window intentionally buffers N candidates. Deduplicate that window
  by text inside this filter before scoring.

## Build, tests and review expectations

Before building the native plugin or verifying its installation, read
`docs/agents/build.md`, Native host build prerequisites, for the mandatory
Squirrel-hosted build commands, reconfiguration and artifact checks.

librime's `rime_test` does not link plugins. Use this repository's
`llm_rerank_test`, built under librime with `BUILD_TEST=ON`; plugin-owned tool/test
targets follow the `librime-octagram` and `librime-predict` precedents. The
prediction e2e needs sibling `librime/plugins/predict` and its `build_predict`;
without it that case skips while the rest still runs. Release CI installs the
pinned sibling and requires the tool.

Candidate-order tests assert externally observable emission order from known
candidates and scores, deterministically without a model, dictionary or deployed
user-data directory. Follow librime's `test/menu_test.cc` hand-written
`Translation` pattern. Review filter changes for both emission order and the
chain-end pull/deduplication constraints above.

For model-free verification, maintenance fingerprints/permissions, deployment
paths and evidence collection, read `docs/model-free-gates.md`: it is the
authoritative runbook for the commands, runtime, paired-native-helper,
optional-skip requirements and certification limits. For observed command
results, read `docs/agents/build.md`.
