# Code Review Skill (rbus)

Code review assistant for rbus pull requests. It checks each change against the project's OpenSpec rules (`openspec/config.yaml`) and the regression patterns found in past rbus fixes.

## Quick Start

```
/code-review https://github.com/rdkcentral/rbus/pull/123
/code-review #123
/code-review #123 focus on wire compatibility
/code-review                      # current branch vs its base
```

## What It Does

Generates `reviews/PR-<number>-REVIEW.md` (or `reviews/local-<branch>-REVIEW.md`). The `reviews/` folder is git-ignored. The report includes:

- **OpenSpec compliance table**: each rule in `openspec/config.yaml` (ABI stability, wire compatibility, untrusted input, locking, dependencies, footprint, conventions, tests, Doxygen, error codes) marked ✅ / ⚠️ / ❌ with file:line evidence
- **Coverity defects** taken from `rdkcmf-jenkins` "Coverity Issue" PR comments
- **Module map** for rbus layers (public API, wire protocol, rtrouted, rbus, rbuscore, rtmessage utilities, session manager, rbuscli, tests, build)
- **Memory and thread safety** checks using rbus terms: rbusValue/Object/Property/Filter Retain/Release, `gMutex`, per-handle and per-element mutexes, rtConnection reader and callback threads, `rbusMethod_InvokeAsync`, value-change, async-subscribe and interval threads
- **Known pitfalls** (P1–P18), each tied to a merged rbus fix (#547, #533, #512, #549, #511, #462, …)
- **Risk level** (LOW / MEDIUM / HIGH / CRITICAL). Any ABI or wire break makes it CRITICAL
- **Mermaid change tree** and **MUST / SHOULD / CONSIDER** recommendations

## Example Excerpt

```markdown
## OpenSpec Compliance (openspec/config.yaml)
| # | Rule | Status | Evidence |
|---|---|---|---|
| R1 | Public API/ABI additions only | ✅ | include/rbus.h:1420 new function appended |
| R3 | Untrusted bus input validated | ❌ | src/core/rbuscore.c:812 array length from wire used unchecked (P6) |
| R8 | gtest / test apps / ASan+Valgrind | ⚠️ | no negative test for oversized count |
```

## Limitations

- Needs `gh` or GitHub API access for remote PRs
- The risk score is heuristic; complex ownership and concurrency logic still needs human judgment
- Flags possible wire-compatibility breaks but cannot prove them; interop must be tested with mixed-version peers

## Maintaining

- When a new class of bug is fixed in rbus, add a row to the pitfalls table in `SKILL.md`
- If `openspec/config.yaml` rules change, update the R1–R10 table in `SKILL.md`. At runtime the skill reads the YAML as the source of truth either way
- Related skills (memory/thread-safety analyzers, quality-checker, doc writer) are listed in `SKILL.md` and marked *Planned* until they are ported
