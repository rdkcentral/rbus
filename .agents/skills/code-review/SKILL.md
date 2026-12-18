---
name: code-review
description: 'Review rbus pull requests (embedded C IPC/RPC bus: librbus, rbuscore, rtmessage, rtrouted) and generate a REVIEW.md with OpenSpec rule compliance, visual diff, impact assessment and regression risk. Use when: reviewing rbus PRs or local branches, checking public API/ABI or rtMessage wire compatibility, assessing memory/thread safety, validating untrusted-input handling, or preparing for a code review meeting.'
argument-hint: 'PR URL or number, with an optional focus filter (e.g., "#123", "https://github.com/rdkcentral/rbus/pull/123", or "#123 focus on wire compatibility"). Supported focus filters: "focus on memory safety", "focus on thread safety", "focus on api compatibility", "focus on wire compatibility", "focus on error handling", "focus on security". With no argument, review the current local branch against its base.'
---

# Code Review for rbus

## Purpose

Generate a `REVIEW.md` report for an rbus pull request (or local branch) that lets a senior engineer quickly understand the change, check it against the project's OpenSpec rules, and spot functional regressions in a library that ships on RDK-B and RDK-V devices.

rbus is ABI-stable (`librbus.so`), its rtMessage/rtrouted wire protocol must interoperate across versions on the same device, its public APIs and callbacks run on multiple threads, and every byte received over the bus is untrusted. Review with those four constraints first.

## Usage

**Invocation**: `/code-review <PR_URL_OR_NUMBER> [focus on <area>]`

- `<PR_URL_OR_NUMBER>`: `https://github.com/rdkcentral/rbus/pull/123` or `#123`. Omit it to review the current branch.
- `[focus on <area>]` *(optional)*: go deep on one area: `memory safety`, `thread safety`, `api compatibility`, `wire compatibility`, `error handling`, `security`. The OpenSpec rules gate (Step 4) always runs in full.

---

## Analysis Process

### Step 1: Fetch PR Metadata

```bash
gh pr view <PR> --repo rdkcentral/rbus --json number,title,body,author,baseRefName,headRefName,reviewRequests,statusCheckRollup
gh pr view <PR> --repo rdkcentral/rbus --json files
gh pr view <PR> --repo rdkcentral/rbus --json reviews,comments
```

If `gh` is unavailable, use the REST API (`GET /repos/rdkcentral/rbus/pulls/{n}`, `/files`, `/comments`, `/reviews`).

Record the CI result of each workflow: `unit_tests`, `unit_tests_adress_sanitizer` (the actual name, typo included) and `unit_tests_valgrind`.

**Coverity defects.** Scan PR comments for:
- comments from user **`rdkcmf-jenkins`**
- comments whose title starts with **"Coverity Issue"**

For each, extract defect type (e.g. `MISSING_LOCK`, `RESOURCE_LEAK`, `USE_AFTER_FREE`, `DEADLOCK`, `ATOMICITY`, `OVERRUN`), file:line, severity and checker description. If any are found:
1. Add a **Coverity Static Analysis** section to the report.
2. Cross-reference each defect in the module analysis.
3. HIGH severity defects are **MUST FIX**.
4. Factor them into the Safety part of the risk score.

### Step 2: Get the Diff

- PR: `gh pr diff <PR> --repo rdkcentral/rbus`
- Local: `git fetch origin && git diff origin/<base>...HEAD` (base is usually `develop`)

Parse hunks into added, removed and modified behavior. For non-trivial hunks, read the **full surrounding function** in the working tree. Lock and ownership bugs are rarely visible in the hunk alone.

### Step 3: Categorize Changes by Module

| Path pattern | Module | Default criticality |
|---|---|---|
| `include/*.h` | Public API/ABI (`librbus.so`) | **Critical** |
| `src/rtmessage/rtMessage*`, `rtMessageHeader*`, `rtConnection*`, `rtEncoder*`, `rtSocket*`, `rtCipher*` | Wire protocol / transport | **Critical** |
| `src/rtmessage/rtrouted.c`, `rtrouteBase*`, `rtRoutingTree*` | Router daemon (`rtrouted`) | **Critical** |
| `src/rbus/*` | rbus API layer (handles, element tree, subscriptions, value-change, interval and async subscribe, rbusValue/Object/Property/Filter) | High |
| `src/core/*` | rbuscore (`rbuscore.c`, `rbuscore_message.c`) | High |
| other `src/rtmessage/*` | rtmessage utilities (`rtList`, `rtVector`, `rtHashMap`, `rtRetainable`, `rtThreadPool`, `rtSemaphore`, `rtLog`, `rtTime`, …) | Medium–High |
| `src/session_manager/*` | Session manager (`rbus_session_mgr`) | Medium |
| `utils/rbuscli/*` | rbuscli | Medium |
| `utils/dataProvider/*`, `utils/codegen/*` | Utilities | Low |
| `sampleapps/*`, `test/*` | Sample and test provider/consumer apps | Low |
| `unittests/*` | gtest suite (`rbus_gtest.bin`) | Low (counts as test coverage) |
| `CMakeLists.txt`, `cmake/*`, `src/*/CMakeLists.txt`, `*.cmake.in` | Build | Medium |
| `conf/*` | Runtime config / systemd units | Medium |
| `.github/workflows/*` | CI | Medium |
| `openspec/*`, `docs/*`, `*.md` | Specs / docs | Low |

Raise criticality when a lower-tier file sits on a hot path (e.g. `rtRetainable.c`, `rtList.c`).

### Step 4: OpenSpec Rules Gate (always run)

**Read `openspec/config.yaml` first. It is the source of truth.** If it has changed since this skill was written, follow the file and note any rule that isn't covered below. Evaluate every rule and record each one in the **OpenSpec Compliance** table (✅ met / ⚠️ partial or unclear / ❌ violated / N/A, with file:line evidence).

| # | Rule (from `openspec/config.yaml`) | What to check in the diff |
|---|---|---|
| R1 | Public API in `include/*.h` is strictly ABI and API stable; additions only | No changed function signatures, struct field order/size/type, enum values or ordering, macro values, or documented behavior. New enum values only appended. New functions are additive and exported. Behavior changes behind existing APIs count as breaks. |
| R2 | rtMessage/rtrouted wire protocol stays backward compatible | No changes to header layout (`rtMessageHeader`), encoding (`rtEncoder`), field names/types read by peers, or routing/inbox topic names (e.g. `_RTROUTED.*`). New fields must be optional and ignored by old peers, and new code must tolerate their absence. The design must explain old↔new interop. |
| R3 | Data received over the bus is untrusted | Every decoded length, count, type tag and string is validated before use. Check for NUL termination, integer overflow in `count * sizeof(...)`, negative sizes, and NULL from `rbusMessage_Get*`/`rtMessage_Get*`. Also check that return codes of decode calls are checked. |
| R4 | `rbus_*` APIs in `include/rbus.h` and their callbacks run on multiple threads; every change defines and keeps its locking rules. Exception: the rbusValue/rbusProperty/rbusObject APIs are documented as not thread-safe | Which locks are taken, in what order, and on which thread each callback runs. No new unprotected shared state. No rbusValue_t/rbusProperty_t/rbusObject_t instance shared across threads without caller synchronization. See Step 5b. |
| R5 | No new third-party dependencies beyond cJSON, msgpack, linenoise, rdklogger | New `find_package`, `target_link_libraries`, `#include` of external headers, or vendored code. |
| R6 | Embedded footprint: memory, CPU, thread count, binary size | New threads, unbounded queues/lists/caches, polling loops, large stack buffers, and allocations on hot paths. |
| R7 | Match surrounding conventions; build clean under `-Wall -Wextra -Werror` | Logging uses `RBUSLOG_*` in `src/rbus`, `RBUSCORELOG_*` in `src/core`, `rtLog_*` in `src/rtmessage`. Error handling and naming match neighboring code. No new warnings (`-Werror` is set in the top-level `CMakeLists.txt` for Debug and Release). |
| R8 | Tests: gtest in `unittests/` for each behavior change; `test/` apps or `sampleapps/` when observable behavior changes; ASan and Valgrind clean | New or updated cases in `unittests/*.cpp`. Negative, untrusted-input and concurrency scenarios covered. Test provider/consumer updated where relevant. CI ASan/Valgrind status. |
| R9 | Doxygen in `include/*.h` and `docs/` updated; rbuscli extended when public API grows | New or changed public functions have `@brief/@param/@return`, thread-safety and ownership notes. `utils/rbuscli/rbuscli.c` covers new APIs. |
| R10 | Specific `rbusError_t` / `rtError` codes for errors, where the API returns one | In APIs that return `rbusError_t` / `rtError`, new error paths return a specific, documented code (not blanket `RBUS_ERROR_BUS_ERROR` / `RT_ERROR`), and the `rtError`→`rbusError_t` mapping (`rbusCoreError_to_rbusError` in `src/rbus/rbus.c`) stays consistent. For void, pointer or bool APIs (e.g. `rbusValue_SetString`, `rbusValue_SetBytes`), the failure behavior is defined and observable instead (returned NULL/false, resulting value or state, no crash). |

**Severity mapping:** R1/R2 violations are **MUST FIX** (and push risk to CRITICAL). R3/R4 violations with a concrete failure scenario are **MUST FIX**. All other ❌ are at least **SHOULD FIX**. Treat ⚠️ items as questions for the author.

If the PR adds or edits `openspec/changes/**`, mention it under Cross-Cutting Concerns. This skill does **not** trace implementation against specs or tasks.

### Step 5: Analyze Each Changed File

#### 5a. Memory safety (C sources)

- **Retain/Release ownership**: `rbusValue_t`, `rbusObject_t`, `rbusProperty_t`, `rbusFilter_t` are refcounted (`*_Init`/`*_Retain`/`*_Release`). Every `Init` or `Retain` must be paired with exactly one `Release` on **all** paths, including error paths and early returns. Setters such as `rbusProperty_SetValue` and `rbusObject_SetValue` retain their argument, so the caller still releases its own reference.
- **rtMessage lifetimes**: `rtMessage_Create`/`rtMessage_Retain` pair with `rtMessage_Release`. Replies from `rtConnection_SendRequest` belong to the caller. Watch for a reply leaked on timeout or failure, and for double release after an "undeliverable" branch.
- **Allocations**: return values of `malloc`/`calloc`/`realloc`/`strdup`/`rt_try_malloc` are checked. `realloc` goes through a temp pointer. Multiplications are overflow-checked (`(size_t)n * sizeof(T)`), and signed counts from the wire are checked for `< 0`.
- **Strings and buffers**: no `strcpy`/`sprintf`/`strcat`/`gets`. `snprintf` return is checked for truncation where it matters. Fixed buffers sized with `sizeof`, and bus strings are not assumed NUL-terminated.
- **Error-path cleanup**: single-exit `goto` cleanup in reverse order is the norm in `src/rbus` and `src/core`. Check for leaks in `goto exit` branches.
- **Lifetime across threads**: objects freed while another thread (rtConnection reader or callback thread, `rbusMethod_InvokeAsync` thread, interval publisher, async-subscribe retrier) may still hold a pointer.

#### 5b. Thread safety

Know the threads (see `docs/README.md` › Threading Model):
- **Caller threads** running `rbus_open`, `rbus_get`, `rbus_set`, `rbus_close`, `rbus_regDataElements`, …
- **rtConnection reader thread** (`rtConnection_ReaderThread`, one per connection). It reads the socket and completes the responses that threads blocked in `rtConnection_SendRequest` are waiting for. Listener messages are queued (`callback_message_list`) for the callback thread. It must never run user callbacks or block.
- **rtConnection callback thread** (`rtConnection_CallbackThread`, one per connection). It drains the callback queue and runs listener callbacks: provider get/set/method handlers and event callbacks. It may block, and because the reader thread is separate, a callback can issue `rtConnection_SendRequest` without deadlocking itself (RDKB-26837 comment in `rtConnection.c`). A slow callback still matters: once more than `MAX_ALLOWED_MESSAGES` are queued, the reader drops new incoming requests and logs `PROVIDER_NOT_RESPONDING`.
- **Async method threads**: one detached thread per `rbusMethod_InvokeAsync` call (`rbus.c`), which runs the request and the user's async callback. Note that `rtThreadPool` is built into librtMessage but not used by rbus.
- **Value-change detector thread** (`rbus_valuechange.c`, 2000 ms poll).
- **Async-subscribe retrier thread** (`rbus_asyncsubscribe.c`).
- **Interval-subscription publisher threads** (`rbus_intervalsubscription.c`).

Know the locks:
- `gMutex` (`src/rbus/rbus.c`) is process-wide and guards the handle list and open/close.
- `handle_eventSubsMutex` (consumer subscriptions) and `handle_subsMutex` (provider subscriptions) are per handle, in `rbus_handle.h`.
- `elmMutex` is per element node in `rbus_element.h`. `element_mutex` (`rbus_element.c`) guards the element tree.
- File-local `LOCK()`/`UNLOCK()` macros wrap **different** mutexes per file: `gVC->mutex` in `rbus_valuechange.c`, `gRetrier->mutexQueue` in `rbus_asyncsubscribe.c`, `element_mutex` in `rbus_element.c`. Always resolve which mutex a `LOCK()` refers to.
- `gInternalSubMutex` (`rbus_intervalsubscription.c`), `gMsgMutex` (`rbus_message.c`).
- `con->mutex` (`rtConnection.c`) is taken internally by `rtConnection_SendMessage`, so never call that function while already holding `con->mutex`.

Check:
- Shared state read **and** written under the same lock (Coverity `MISSING_LOCK` is the most common finding class in rbus).
- The `rbusValue_*`, `rbusProperty_*` and `rbusObject_*` APIs are not thread-safe (`include/rbus_value.h`, `rbus_property.h`, `rbus_object.h`). Flag new code that shares one instance across threads (e.g. a provider cache read from the callback thread and written from another thread) without caller synchronization.
- Lock ordering stays consistent with existing paths. Look for new nested acquisitions, especially `gMutex` together with handle or element locks.
- Nothing new runs on, or blocks, the reader thread. If it stalls, no `rtConnection_SendRequest` response is delivered and every waiting caller times out.
- No blocking work (bus round trips, `pthread_join`, sleeps) while holding a lock that the callback thread or another rbus thread also needs. Joining a thread that may be blocked on the lock you hold is a deadlock (see `trylock` handling in `rbus_intervalsubscription.c`).
- Re-entrancy: callbacks that call back into rbus (`rbus_close`, `rbus_unsubscribe`, `rbus_open`) from the callback thread.
- Required concurrency scenarios: unsubscribe during a callback, `rbus_close` from another thread while a callback runs, provider exit while calls are in flight, and an rtrouted restart/reconnect.
- Condition variables wait in a predicate loop. Thread create/join/detach is balanced, and mutexes are initialized and destroyed (`ERROR_CHECK(pthread_mutex_init/destroy)` pattern).

#### 5c. Error handling and logging

- Every return value is checked, including `rtMessage_Get*`, `rbusMessage_Get*`, `pthread_*` and socket calls.
- The specific `rbusError_t` (e.g. `RBUS_ERROR_INVALID_INPUT`, `RBUS_ERROR_TIMEOUT`, `RBUS_ERROR_DESTINATION_NOT_FOUND`) or `rtError` (`RT_ERROR_INVALID_ARG`, `RT_NO_CONNECTION`, `RT_ERROR_TIMEOUT`, `RT_OBJECT_NO_LONGER_AVAILABLE`) is returned. `RBUSCORE_ERROR_*` is used inside `src/core`.
- Log level fits the event (no ERROR spam on expected paths). Logs carry enough context for field debugging and include no payload secrets.
- Timeouts are bounded and retry loops have a limit.

#### 5d. Security (untrusted bus input)

- Every decode path (`rbusMessage_Get*`, `rtMessage_Get*`, `rbusValue_SetTLV`, `rbusFilter_Decode`, header decode) validates type, length and bounds before use.
- Sender identity and ownership checks are not weakened (e.g. subscribe/unsubscribe sender validation in `rbuscore.c`, topic ownership in rtrouted).
- File paths: no predictable `/tmp` files trusted by privileged processes, no symlink following or path traversal from bus-supplied names, and no TOCTOU between check and use.
- Diagnostic and admin endpoints in rtrouted stay restricted.
- `select()` callers guard `fd >= FD_SETSIZE`.

#### 5e. Headers (`include/*.h`, internal `*.h`)

- Apply R1 in full for public headers. Internal headers may change, but check every includer (`grep -rn`).
- Include guards and `extern "C"` blocks are present. New public symbols carry Doxygen (R9).

#### 5f. Build (`CMakeLists.txt`, `cmake/*`)

- New options follow the existing `option(...)` style with a safe default. Feature flags (e.g. `ENABLE_RDKLOGGER`, `WITH_SPAKE2`, `MSG_ROUNDTRIP_TIME`, `BUILD_FOR_DESKTOP`) still build both ways.
- `-Werror` flags are not weakened. `ENABLE_ADDRESS_SANITIZER`, `ENABLE_UNIT_TESTING` and `ENABLE_CODE_COVERAGE` still work.
- No new external dependency (R5). Install targets and the `rbusConfig.cmake.in` exports still match.

#### 5g. Tests (`unittests/*.cpp`, `test/*`, `sampleapps/*`)

- Every behavior change has a gtest case. Bug fixes have a regression test.
- Negative tests cover NULL, oversized, malformed and wrong-type input. They assert the exact error code where the API returns one, and the observable result otherwise (returned NULL/false, resulting value or state).
- Tests are deterministic (no bare `sleep` races). They release every rbus object they create (Valgrind runs the test apps).
- New test binaries are wired into CMake and, if needed, the CI workflows.

### Step 6: Known rbus Pitfalls (from project history)

Check for each of these patterns. All are taken from merged rbus fixes; cite the reference when you flag a match.

| # | Pitfall | What to look for | Reference |
|---|---|---|---|
| P1 | List walked without the lock that guards its writers | Iterating a shared list/array (retrier items, listeners, subscriptions) without the mutex that every writer holds | #547 (CID 56102, `rbus_asyncsubscribe.c`), #533 (CID 56094/56132, `rtConnection.c`), #537, #538 |
| P2 | Use-after-free when a lock is dropped around a call | Releasing a mutex to call out (subscribe, user callback, send), then touching an item another thread may have freed. Fix pattern: mark `inFlight`/`cancelled`, owner frees | #547 (`inFlight`, `cancelled`, `rbusAsyncSubscribe_DetachSubscription`) |
| P3 | Holding a lock across a call that takes the same lock | e.g. holding `con->mutex` across `rtConnection_SendMessage`. Fix pattern: copy under lock, send outside lock | #533 |
| P4 | `rbus_close`/`rbus_open` from inside a callback, or concurrent with one | Deadlock on `gMutex`, or a freed handle used after the callback returns | #547 |
| P5 | Reply leaked on RPC timeout or failure | An attached `rtMessageInfo` not released when the request fails or times out, or a double release after the undeliverable branch | #462 (`rtConnection.c`) |
| P6 | Integer overflow in `count * sizeof(T)` from wire data | Signed or unvalidated counts used in allocation size, especially on 32-bit builds | #512 (`rbus.c` property arrays), #549 (`rbuscore.c` discovery arrays), #442 |
| P7 | Non-NUL-terminated or oversized strings and TLVs from msgpack | Reading bus strings as C strings, or `rbusValue_SetTLV` trusting the peer length | #512 (`rbusMessage_GetString`, `rbusValue_SetTLV`) |
| P8 | Uninitialized output on unknown type tag | Decode functions that leave out-params unset for unknown enum values, so callers free wild pointers | #512 (`rbusFilter_Decode`) |
| P9 | Unchecked decode return values / count≠length | Ignoring the return of `rtMessage_GetInt32`/`GetArrayLength`, or mismatched size vs array length | #549 (`rbus_resolveWildcardDestination`) |
| P10 | Missing sender/ownership validation | Subscribe/unsubscribe requests accepted without matching sender identity. Topics removed without an ownership check | #549 (`rbuscore.c`), #511 (rtrouted unsubscribe) |
| P11 | Header-length heap overflow | Trusting `header_length` from the socket in `rtConnection_Read` / rtrouted | #511 |
| P12 | Trusted files in `/tmp` and symlink or TOCTOU issues | Privileged processes reading caches or writing logs at predictable `/tmp` paths, chmod/unlink on bus-supplied names | #511, #512, #532 |
| P13 | Unrestricted diagnostics in rtrouted | Diag destinations allowing shutdown, listener binding or traffic capture without restriction | #532, #511 |
| P14 | Dangling pointers in the routing tree | Removing a topic while ancestor route lists still reference it | #511 (`rtRoutingTree_RemoveTopic`) |
| P15 | `select()` with `fd >= FD_SETSIZE` | `FD_SET` on large descriptors causes a stack overflow | #511 (`rtrouted.c`) |
| P16 | Interval publisher using a freed subscription | Table-row removal frees an `rbusSubscription_t` still used by the interval thread. Join with trylock to avoid deadlock | #512 (`rbus_intervalsubscription.c`) |
| P17 | y2k38 / time overflow | 32-bit `time_t` or timeout arithmetic overflow (build uses `-D_TIME_BITS=64`) | #442, #375 |
| P18 | Data race in rtConnection callback thread | Shared connection state read in `rtConnection_CallbackThread` without the lock | #440 (cid 559883) |

### Step 7: Assess Regression Risk

The risk level is heuristic. Weights show where to focus, not a formula.

| Factor | Weight | Indicators |
|---|---|---|
| Scope | 30% | Files, modules, LOC |
| Criticality | 25% | Module tier from Step 3 (public API, wire, rtrouted = top) |
| Complexity | 20% | Control-flow, locking or ownership changes, protocol changes |
| Safety | 15% | Memory/thread/security findings, Coverity defects |
| Testing | 10% | gtest added, CI (unit, ASan, Valgrind) status |

Quick scoring aids (0–10 each):
- **Scope**: 1–5 files/1 module/<100 LOC → 1–2; 6–15/1–2/100–500 → 3–5; 16–30/2–4/500–1000 → 6–8; >30/>4/>1000 → 9–10.
- **Complexity**: typo/doc → 1; single function <20 LOC → 2–3; multi-function refactor → 4–6; state machine/retry logic → 7–8; new lock/thread or wire change → 9–10.
- **Safety**: clean → 0; missing NULL/return check → 3–4; plausible race → 5–6; confirmed leak → 7–8; deadlock/UAF/overflow from bus input → 9–10. Coverity: HIGH +3, MEDIUM +2, LOW +1.

**Risk levels** (choose the highest level that applies):
- **LOW**: <10 files, single Low/Medium module, tests added, no safety concerns, all OpenSpec rules ✅/N/A.
- **MEDIUM**: 10–30 files, 2–3 modules, a High-tier module, or minor ⚠️ findings.
- **HIGH**: >30 files, cross-layer (e.g. rtmessage + rbus), any R3/R4 ❌, or safety issues present.
- **CRITICAL**: any R1 (ABI) or R2 (wire) break, rtrouted/routing or rtConnection changes without tests, or a confirmed memory, thread or security defect.

When factors disagree, escalate. A single confirmed use-after-free makes a 3-line change HIGH or higher.

### Step 8: Visual Diff Summary

```mermaid
graph TD
    root["📁 rbus"]
    root --> include["📁 include"]
    root --> src["📁 src"]
    root --> unittests["📁 unittests"]

    include --> rbush["📄 rbus.h (+12/-0)"]

    src --> rbusdir["📁 rbus"]
    src --> rtmsg["📁 rtmessage"]

    rbusdir --> asyncsub["📄 rbus_asyncsubscribe.c (+120/-40) ⚠️"]
    rtmsg --> rtconn["📄 rtConnection.c (+30/-10) 🔴"]

    unittests --> asynctest["📄 rbusAsyncSubscribeTest.cpp (+80/-0) ✅"]

    classDef critical fill:#ff6b6b,stroke:#c92a2a,color:#fff
    classDef warning fill:#ffd43b,stroke:#f08c00,color:#000
    classDef safe fill:#51cf66,stroke:#2f9e44,color:#fff
    classDef neutral fill:#e0e0e0,stroke:#9e9e9e,color:#000

    class rtconn critical
    class asyncsub warning
    class asynctest safe
    class rbush neutral
```

Legend: 🔴 high regression risk · ⚠️ safety/OpenSpec concern · ✅ tests added · gray = neutral. Keep it to about 15 nodes and collapse unchanged directories.

### Step 9: Recommendations

1. **MUST FIX** (blocking): ABI/wire breaks (R1/R2), memory leaks, UAF, races or deadlocks with a concrete scenario, unvalidated bus input (R3), HIGH Coverity defects.
2. **SHOULD FIX** (before merge): other OpenSpec ❌ (tests, Doxygen, conventions, generic error codes), missing negative or concurrency tests, minor safety concerns.
3. **CONSIDER** (later): refactors, performance, duplication.

Every item cites `file:line` and, where relevant, the OpenSpec rule (R#) or pitfall (P#).

---

## Output: REVIEW.md

**Location** (git-ignored via `reviews/` in the root `.gitignore`):
- PR: `reviews/PR-<number>-REVIEW.md`
- Local branch (no PR): `reviews/local-<branch>-REVIEW.md` (replace `/` in branch names with `-`)

Put the review date inside the report, not in the filename. Create `reviews/` if it doesn't exist.

**Template:**

```markdown
# Code Review: <PR title>

## Overview
- PR: #<number> (<base> ← <head>)
- Author: <username>
- Reviewed: <YYYY-MM-DD>
- Files Changed: X files, +Y/-Z lines
- CI: unit_tests <status> · ASan <status> · Valgrind <status>
- Risk Level: LOW | MEDIUM | HIGH | CRITICAL

## Executive Summary
<2–3 sentences: what changed, why, overall risk and the top concern>

## Coverity Static Analysis
<table, or "No Coverity comments found">
| Severity | Type | File:Line | Description |
|---|---|---|---|

## OpenSpec Compliance (openspec/config.yaml)
| # | Rule | Status | Evidence |
|---|---|---|---|
| R1 | Public API/ABI additions only | ✅/⚠️/❌/N/A | include/rbus.h:NN … |
| R2 | Wire protocol backward compatible | | |
| R3 | Untrusted bus input validated | | |
| R4 | Locking/thread-safety rules kept | | |
| R5 | No new third-party deps | | |
| R6 | Embedded footprint | | |
| R7 | Conventions + -Werror clean | | |
| R8 | gtest / test apps / ASan+Valgrind | | |
| R9 | Doxygen + rbuscli | | |
| R10 | Specific error codes | | |

## Changes by Module
<mermaid tree>

## Detailed Analysis
### <Module>
#### Files Modified
- path (+X/-Y)
#### Key Changes
- …
#### Impact Assessment
- **Memory Safety**:
- **Thread Safety**:
- **API/ABI Compatibility**:
- **Wire Compatibility**:
- **Error Handling**:
- **Security**:
#### Regression Risks
⚠️ <risk> (file:line), with the pitfall P# if it applies

## Cross-Cutting Concerns
- Build system / CMake options
- Configuration (conf/)
- Test coverage gaps
- Documentation / Doxygen / CHANGELOG
- OpenSpec change artifacts touched (if any)

## Recommendations
### MUST FIX
1. …
### SHOULD FIX
1. …
### CONSIDER
1. …

## Checklist
- [ ] Public API/ABI unchanged or additive only (include/*.h)
- [ ] rtMessage/rtrouted wire compatibility preserved
- [ ] Bus input validated (lengths, types, NULLs, bounds)
- [ ] Locking order and callback threads documented and safe
- [ ] Every Init/Retain paired with Release on all paths
- [ ] gtest cases added/updated in unittests/ (incl. negative + concurrency)
- [ ] unit_tests CI green
- [ ] ASan CI clean
- [ ] Valgrind CI clean (no new leaks)
- [ ] Doxygen updated; rbuscli extended if API grew
```

---

## Verifying the Change

The planned `quality-checker` skill is not available yet. Until it is, point the author or reviewer to:

**CI workflows** (`.github/workflows/`): `unit_tests.yml`, `address-sanitizer.yml`, `valgrind-test.yml`.

**Local run** (Linux or the dev container in `.devcontainer/`). These are the same steps as `unit_tests.yml`, run from the repo root:

```bash
cmake -S . -B build/rbus -DBUILD_FOR_DESKTOP=ON -DENABLE_UNIT_TESTING=ON -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_INSTALL_PREFIX=$PWD/install/usr                 # add -DENABLE_ADDRESS_SANITIZER=ON for ASan
make -C build/rbus && make -C build/rbus install
export LD_LIBRARY_PATH=$PWD/install/usr/lib
export RT_LOG_LEVEL=info
nohup ./install/usr/bin/rtrouted -f -l DEBUG > /tmp/rtrouted_log.txt &   # router must be running
cd build/rbus                                                 # gtest must run from here (see below)
nohup ./src/session_manager/rbus_session_mgr &                # session-manager tests need it
sleep 1                                                       # let both daemons come up
test_status=0
./unittests/rbus_gtest.bin || test_status=$?
killall -15 rbus_session_mgr; cd - && ./install/usr/bin/rtrouted_diag shutdown
(exit "$test_status")
```

Run `rbus_gtest.bin` from `build/rbus`: desktop fixtures start helpers by relative path (`./unittests/rbus_test_server`, `./unittests/rbus_event_server`), and the session tests fail unless `rbus_session_mgr` is running.

For leaks, run the test apps under Valgrind as `valgrind-test.yml` does, e.g. `valgrind --leak-check=full ./install/usr/bin/rbusTestProvider &` then `./install/usr/bin/rbusTestConsumer -a`.

---

## Limitations

- Needs GitHub access (`gh` or the REST API) for remote PRs.
- Risk assessment is heuristic. Complex concurrency and ownership logic still needs human reasoning.
- Cannot prove wire compatibility. It flags changes; interop needs testing with mixed-version peers.
- Cannot run on target hardware; footprint impact is estimated.

## Tips

1. Give context (ticket, CID, crash signature) when the PR fixes a specific bug.
2. Use `focus on <area>` for a deep dive. The OpenSpec gate still runs.
3. Re-run as the PR evolves. The report is overwritten in place.

## Related Skills

| Skill | Status | Use for |
|---|---|---|
| `openspec-explore`, `openspec-propose`, `openspec-apply-change`, `openspec-sync-specs`, `openspec-archive-change` | Available | Spec-driven change workflow under `openspec/` |
| `memory-safety-analyzer` | *Planned* | Deep dive on leaks, UAF, overflows, Retain/Release ownership |
| `thread-safety-analyzer` | *Planned* | Deep dive on races, deadlocks, lock ordering, callback threads |
| `quality-checker` | *Planned* | Build, gtest, ASan and Valgrind in one run |
| `platform-portability-checker` | *Planned (not scheduled)* | 32/64-bit, endianness and toolchain portability |
| `technical-documentation-writer` | *Planned* | Architecture, API and Doxygen documentation |
