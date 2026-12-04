---
name: memory-safety-analyzer
description: Analyze rbus C/C++ code (rbus API, rbuscore, rtmessage, rtrouted) for memory safety issues - leaks, use-after-free, double free, buffer overflows, unvalidated wire lengths and Retain/Release imbalance - and propose fixes. Use when reviewing memory management, triaging Coverity RESOURCE_LEAK / TAINTED_SCALAR / FORWARD_NULL / NULL_RETURNS findings, or debugging crashes.
---

# Memory Safety Analysis for rbus

## Purpose

Systematically analyze rbus code for memory safety issues that can crash a provider, a
consumer, or the `rtrouted` broker. A broker crash takes down IPC for every component on
the device, so these issues are high impact.

## Usage

Invoke this skill when:
- Reviewing new code that allocates memory or handles messages from the socket
- Triaging Coverity findings (RESOURCE_LEAK, TAINTED_SCALAR, FORWARD_NULL,
  REVERSE_INULL, NULL_RETURNS, CHECKED_RETURN, USE_AFTER_FREE, OVERRUN)
- Debugging crashes reported by the `unit_tests_adress_sanitizer` or
  `unit_tests_valgrind` workflows
- Investigating memory growth in long-running providers or `rtrouted`

## Code Map

| Area | Path | Notes |
|------|------|-------|
| Public API | `include/rbus*.h`, `src/rbus/` | `rbusValue`, `rbusObject`, `rbusProperty`, `rbusFilter` |
| Core layer | `src/core/` | `rbuscore`, msgpack-based `rbuscore_message` |
| Transport | `src/rtmessage/` | `rtConnection`, `rtMessageHeader`, `rtEncoder`, cJSON-based `rtMessage` |
| Broker | `src/rtmessage/rtrouted.c` | Reads untrusted data from every client |
| Tools | `utils/rbuscli/`, `utils/dataProvider/` | CLI parses user input |

## Analysis Process

### Step 1: Identify All Allocations

rbus uses its own allocator wrappers (`src/rtmessage/rtMemory.h`):

| Function | On failure | Required caller behavior |
|----------|------------|--------------------------|
| `rt_malloc`, `rt_calloc`, `rt_realloc` | Logs fatal and **aborts** the process | No NULL check needed; only use where abort is acceptable |
| `rt_try_malloc`, `rt_try_calloc`, `rt_try_realloc` | Returns NULL | **Must** NULL-check and unwind |
| `malloc`, `calloc`, `strdup` | Returns NULL | **Must** NULL-check |

Also search for:
- `fopen`, `open`, `socket`, `accept` (fd leaks)
- `pthread_mutex_init`, `pthread_cond_init`, `pthread_create` (check return values)
- `cJSON_*` and `msgpack_*` objects (each has its own free/destroy call)

For each allocation, verify:
1. The return value is checked (unless an aborting `rt_*` variant is used)
2. A matching free/close exists on the success path
3. Every error path frees what was already acquired
4. Ownership is clear when the pointer is returned or stored in a list/map

### Step 2: Check Retain/Release Balance (reference-counted types)

These types are reference counted. Each `*_Init`/`*_Retain` must be matched by exactly
one `*_Release`:

- `rbusValue`, `rbusObject`, `rbusProperty`, `rbusFilter`, `rbusMessage`
- `rtMessage`, `rtBuffer`, `rtMessageInfo` (`rtMessageInfo_Release`)

Ownership conventions to check against:
- Setters such as `rbusProperty_SetValue` **retain** the value they store, so the caller
  still owns (and must release) its own reference
- Getters such as `rbusProperty_GetValue` return a **borrowed** reference; do not
  release it unless you explicitly `*_Retain` it first

Check for:
- **Leak**: local reference never released after handing the object to a retaining setter
- **Use-after-release**: object used after its last `*_Release`
- **Double release**: releasing a borrowed reference
- **Error paths**: early `return` that skips `*_Release`

```c
// PROBLEM: local reference leaked
rbusValue_t v;
rbusValue_Init(&v);
rbusValue_SetString(v, "data");
rbusProperty_SetValue(prop, v);   // property takes its own reference
return RBUS_ERROR_SUCCESS;        // v leaked

// FIX
rbusValue_t v;
rbusValue_Init(&v);
rbusValue_SetString(v, "data");
rbusProperty_SetValue(prop, v);
rbusValue_Release(v);
return RBUS_ERROR_SUCCESS;
```

### Step 3: Validate Data From the Wire (tainted input)

Anything read from a socket is untrusted, including data from local clients of
`rtrouted`. `rtEncoder_Decode*` and `rtEncoder_DecodeStr` do **no** bounds checking, so
callers must validate lengths before use.

For every length, count or offset decoded from a message:
- Check the lower bound before subtracting (avoid unsigned underflow)
- Check the upper bound against the destination buffer capacity
- Check that the field fits in the bytes actually received (for example `header_length`)
- Null-terminate strings copied from the wire

```c
// PROBLEM (CID 39929 pattern): tainted header_length used as a read size
rtEncoder_DecodeUInt16(&itr, &hdr.header_length);
rtConnection_ReadUntil(con, buf + PREAMBLE, hdr.header_length - PREAMBLE, timeout);

// FIX: bound the value on both sides first
if (hdr.header_length < RTMESSAGEHEADER_MINIMUM_SIZE_BYTES ||
    hdr.header_length > con->recv_buffer_capacity)
{
  rtLog_Error("Invalid header length %u", (unsigned int)hdr.header_length);
  return RT_NO_CONNECTION;
}
```

Apply the same scrutiny to `payload_length`, topic lengths, msgpack array/map sizes,
`rbusBuffer` TLV lengths, and rbuscli input.

### Step 4: Check Pointer Lifetimes

For each pointer:
- Is it NULL-initialized, and NULL-checked before dereference?
- If it is NULL-checked in one place, is it dereferenced elsewhere without a check
  (Coverity REVERSE_INULL / FORWARD_NULL)?
- Can a callback or another thread still hold it after it is freed (for example an
  `rtMessageInfo` queued on the callback list while the connection is being destroyed)?
- Is it set to NULL after free when it can be reached again?

### Step 5: Review Buffer and String Operations

- `strcpy` / `strcat` / `sprintf` → use `snprintf` or bounded copies with explicit size
- `strncpy` → make sure the destination is null-terminated
- `memcpy` → verify the size against both source and destination
- Fixed arrays such as `topic[RTMSG_HEADER_MAX_TOPIC_LENGTH]` → enforce
  `len < sizeof(array)` before copying

### Step 6: Static and Dynamic Analysis

```bash
# Static
cppcheck --enable=warning,performance,portability --inconclusive \
         --suppress=missingIncludeSystem -I include -I src/rtmessage src/

# ASan build (same flags as CI workflow unit_tests_adress_sanitizer)
cmake -S . -B build/asan -DBUILD_FOR_DESKTOP=ON -DENABLE_UNIT_TESTING=ON \
      -DENABLE_ADDRESS_SANITIZER=ON -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_INSTALL_PREFIX=$PWD/install/asan/usr
make -C build/asan -j"$(nproc)" install

# Valgrind (same pattern as CI workflow unit_tests_valgrind)
valgrind --leak-check=full --show-leak-kinds=definite,indirect \
         --track-origins=yes --log-file=/tmp/valgrind/<bin>.log ./bin/<bin>
```

For decode logic, a fast targeted check is to compile only the relevant
`src/rtmessage` files (for example `rtMessageHeader.c rtEncoder.c rtLog.c`) with
`-fsanitize=address,undefined` into a small harness, and feed it malformed buffers that
are exactly `header_length` bytes long.

## Output Format

```
## Memory Safety Analysis

### Critical Issues (must fix)
1. [src/rtmessage/rtConnection.c:<line>] Tainted length used as read size - <details>
2. [src/rbus/rbus.c:<line>] rbusValue leaked on error path - <details>

### Warnings (should fix)
1. [src/core/rbuscore.c:<line>] rt_try_malloc result dereferenced without NULL check

### Recommendations
1. ...

### Suggested Fixes
[Code changes for each issue, matching surrounding rbus style]
```

## Verification

After fixes:
1. `rbus_gtest.bin` and the test apps pass under the ASan build with no ASan reports
2. Valgrind logs show `ERROR SUMMARY: 0 errors` for the affected binaries
3. Coverity re-scan no longer reports the CID (or it is triaged with a justification)
4. Malformed-input cases are covered by a focused unit test where practical
