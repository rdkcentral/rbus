---
name: thread-safety-analyzer
description: Analyze rbus C/C++ code for thread safety issues - data races, MISSING_LOCK findings, deadlocks, lock-order violations, callbacks invoked under a lock, and unsafe thread start/stop. Use when reviewing concurrent code in rtConnection, rtrouted, rbus subscriptions or providers, triaging Coverity MISSING_LOCK / ATOMICITY / LOCK findings, or debugging hangs.
---

# Thread Safety Analysis for rbus

## Purpose

Systematically analyze rbus code for races and deadlocks. rbus runs user callbacks
(get/set handlers, event handlers, method handlers) on library-owned threads, so a
locking mistake can deadlock or corrupt state in every process that links librbus.

## Usage

Invoke this skill when:
- Reviewing changes in `src/rtmessage/rtConnection.c`, `src/rbus/*.c`, or `src/core/`
- Triaging Coverity MISSING_LOCK, ATOMICITY, LOCK, or SLEEP findings
- Debugging hangs, timeouts (`RBUS_ERROR_TIMEOUT`), or intermittent test failures
- Adding a new thread, mutex, or callback path

## rbus Threading Model (know this first)

| Thread | Created in | Lifetime / join |
|--------|-----------|-----------------|
| Reader thread | `rtConnection_StartThreads` → `rtConnection_ReaderThread` | Joined in `rtConnection_StopThreads` |
| Callback thread | `rtConnection_StartThreads` → `rtConnection_CallbackThread` | Joined in `rtConnection_StopThreads` |
| Thread pool workers | `src/rtmessage/rtThreadPool.c` | Pool-managed |
| Async subscribe retrier | `src/rbus/rbus_asyncsubscribe.c` | Joined |
| Interval subscription publisher (per sub) | `src/rbus/rbus_intervalsubscription.c` | Joined |
| Value-change polling thread | `src/rbus/rbus_valuechange.c` | Joined |
| Async method invoke | `rbusMethod_InvokeAsync` in `src/rbus/rbus.c` | **Detached** |
| Broker | `src/rtmessage/rtrouted.c` | Separate process |

Key locks (non-exhaustive):

| Lock | Protects |
|------|----------|
| `rtConnection.mutex` | Connection state, `run_threads`, pending request queue |
| `rtConnection.callback_message_mutex` + `callback_message_cond` | Callback message list |
| `rtConnection.reconnect_mutex` | Reconnect logic |
| `gMutex` (`src/rbus/rbus.c`) | Global rbus handle state |
| `handle_eventSubsMutex`, `handle_subsMutex` (`rbus_handle.h`) | Per-handle subscription lists |
| `element_mutex`, `elmMutex` (`rbus_element.*`) | Registration tree / per-element data |
| `gMsgMutex` (`rbus_message.c`) | rbusMessage state |
| `gInternalSubMutex` and per-record `mutex`/`cond` | Interval subscriptions |
| `g_mutex` (`src/core/rbuscore.c`) | rbuscore global state |

Established rules in the code base:
- **Never hold a library mutex while calling a user callback.** The callback thread
  drops `con->mutex` before dispatching (see the comment in `rtConnection_CallbackThread`).
  A handler may call back into rbus, which would deadlock.
- **`run_threads` must be read/written under `con->mutex`.** Use `GetRunThreadsSync()` /
  `SetRunThreadsSync()`, not direct `con->run_threads` access.
- **Nested dispatch:** when `rtConnection_SendRequest` runs on the reader thread
  (`tid == con->read_tid`), it reads and dispatches inline instead of waiting on a
  semaphore. It releases `con->mutex` first; keep it that way.

## Analysis Process

### Step 1: Identify Shared Data

For each struct field or global touched by more than one thread:
1. Which lock protects it? Is that documented next to the field?
2. Are **all** reads and writes done under that lock (Coverity MISSING_LOCK counts the
   ratio of locked vs unlocked accesses)?
3. Is it initialized before the threads that use it start?

```c
// PROBLEM (CID 71590 / 56121 pattern): unlocked read of a lock-protected field
if (0 != con->run_threads)
  rtLog_Error("...");

// FIX: use the existing locked accessor
if (0 != GetRunThreadsSync(con))
  rtLog_Error("...");
```

Before adding a lock, confirm no caller already holds it (rbus mutexes are not
recursive by default, so re-locking deadlocks).

### Step 2: Review Lock Usage

For each `pthread_mutex_lock`:
- Is it unlocked on **every** path, including `goto` / early `return` / error paths?
- Is the return value of `pthread_mutex_init` checked (several recent CIDs fixed this)?
- Is a blocking call made while holding it (socket I/O, `rtSemaphore_TimedWait`,
  `sleep`, user callbacks)?
- Is the lock order consistent with other functions that take the same two locks?

```c
// PROBLEM: lock leaked on error
pthread_mutex_lock(&handle->handle_subsMutex);
if (!sub)
  return RBUS_ERROR_INVALID_INPUT;       // still locked
...
pthread_mutex_unlock(&handle->handle_subsMutex);

// FIX: single exit
rbusError_t rc = RBUS_ERROR_SUCCESS;
pthread_mutex_lock(&handle->handle_subsMutex);
if (!sub) { rc = RBUS_ERROR_INVALID_INPUT; goto exit; }
...
exit:
pthread_mutex_unlock(&handle->handle_subsMutex);
return rc;
```

### Step 3: Check Condition Variables

- `pthread_cond_wait` / `pthread_cond_timedwait` must be in a `while (!predicate)` loop
- The predicate must be modified under the same mutex used for waiting
- Timed waits must use the clock the condvar was created with (rbus uses `rtTime_*`
  helpers; check `CLOCK_MONOTONIC` consistency)

### Step 4: Check Thread Start/Stop

- `pthread_create` return value checked; partial start (reader started, callback
  failed) is cleaned up
- Stop sequence: set the run flag under lock → wake waiters (signal condvars, close or
  shut down the socket) → `pthread_join`
- Detached threads (`rbusMethod_InvokeAsync`) must not reference memory owned by a
  handle that can be closed before the thread finishes
- Thread functions must not use a handle after `rbus_close` has released it

### Step 5: Atomics

rbus provides `rt_atomic_fetch_add` in `src/rtmessage/rtAtomic.h`, which maps to
`__atomic_*`, `__sync_*`, or a mutex fallback depending on the compiler. Use it (or
`<stdatomic.h>` consistently) for simple counters instead of ad-hoc `volatile`. Do not
mix atomic and plain accesses to the same variable.

### Step 6: Deadlock Review

Look for:
1. Circular lock order (A→B in one function, B→A in another)
2. A lock held across a call that can re-enter rbus (user callback, `rbusEvent_Publish`
   from inside a handler, `rbus_get` from a get handler)
3. A lock held while waiting for a response on the same connection
4. Waits without timeout on paths that depend on the broker being alive

## Testing for Thread Safety

```bash
# ThreadSanitizer build (no CMake option exists; pass flags directly)
cmake -S . -B build/tsan -DBUILD_FOR_DESKTOP=ON -DENABLE_UNIT_TESTING=ON \
      -DCMAKE_BUILD_TYPE=Debug -DCMAKE_INSTALL_PREFIX=$PWD/install/tsan/usr \
      -DCMAKE_C_FLAGS="-fsanitize=thread -O1" \
      -DCMAKE_CXX_FLAGS="-fsanitize=thread -O1" \
      -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread \
      -DCMAKE_SHARED_LINKER_FLAGS=-fsanitize=thread
make -C build/tsan -j"$(nproc)" install

# Helgrind on a provider/consumer pair (start rtrouted first)
valgrind --tool=helgrind --track-lockorders=yes \
         --log-file=/tmp/helgrind/<bin>.log ./bin/<bin>
```

Good concurrency workloads already in the tree: `rbusTestProvider` /
`rbusTestConsumer -a`, the `multiRbusOpen*` provider/consumer pairs,
`rbus_unit_stresstest_server.cpp`, and `rbus_gtest.bin`.

## Output Format

```
## Thread Safety Analysis

### Critical Issues (must fix)
1. [src/rtmessage/rtConnection.c:<line>] MISSING_LOCK - run_threads read without con->mutex
2. [src/rbus/rbus.c:<line>] Deadlock - user callback invoked while holding gMutex

### Warnings (should fix)
1. [src/rbus/rbus_valuechange.c:<line>] cond_wait not in a predicate loop

### Recommendations
1. Document the protecting lock next to each shared field

### Suggested Fixes
[Code changes, reusing existing accessors such as GetRunThreadsSync]
```

## Verification

After fixes:
1. TSan / Helgrind report no new races or lock-order violations for the affected path
2. `rbus_gtest.bin` and the multi-open test pairs pass repeatedly (run several times)
3. Coverity re-scan clears the CID
4. Reviewer confirms no caller already holds the lock being added
