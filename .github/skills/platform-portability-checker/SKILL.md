---
name: platform-portability-checker
description: Verify rbus C/C++ code is portable across RDK targets (RDK-B, RDK-V, RDK-C, 32/64-bit ARM and x86 desktop builds) - fixed-width types, wire byte order, 64-bit time, format specifiers, libc/Linux-specific APIs and build options. Use when reviewing changes before merge or preparing rbus for a new platform.
---

# Platform Portability Checker for rbus

## Purpose

rbus ships on many RDK devices (often 32-bit ARM) and is also built on x86-64 desktops
for CI (`BUILD_FOR_DESKTOP`). Code that works on the desktop CI can still break on
device. This skill catches those differences before merge.

## When to Use

- Reviewing new code before merge
- Changing anything that is serialized (rtMessage headers, rbusBuffer TLV, msgpack)
- Adding system calls, new headers, or new CMake options
- Investigating device-only bugs that do not reproduce in CI

## Target Matrix

| Build | How it is selected | Notes |
|-------|--------------------|-------|
| Desktop / CI | `-DBUILD_FOR_DESKTOP=ON` | x86-64 Ubuntu 22.04 (see `.devcontainer/Containerfile`) |
| RDK-B / RDK-V devices | Yocto recipe, no desktop flag | Often 32-bit ARM, sometimes 64-bit |
| RDK-C | `-DRDKC_BUILD=ON` | Camera profile |
| rtMessage only | `-DBUILD_ONLY_RTMESSAGE=ON` | Builds transport without rbus layer |
| Round-trip timing | `-DMSG_ROUNDTRIP_TIME=ON` | Changes the rtMessage header layout |

All builds compile with `-Wall -Wextra -Werror` and `-D_TIME_BITS=64
-D_FILE_OFFSET_BITS=64` (top-level `CMakeLists.txt`).

## Portability Checklist

### 1. Integer Types

- Use `<stdint.h>` types for anything serialized or size-sensitive
- `long` and `size_t` are 32-bit on 32-bit ARM; do not assume 64-bit
- Use `size_t` for sizes and `ssize_t` for `recv`/`send` results; compare signed and
  unsigned values carefully (`-Wextra` + `-Werror` will reject sign-compare mistakes)

```c
// PROBLEM: truncates on 32-bit
long ts = some_uint64;

// FIX
uint64_t ts = some_uint64;
```

### 2. Format Specifiers

`-Werror` makes format mismatches build failures on some targets only.

| Type | Specifier |
|------|-----------|
| `size_t` | `%zu` |
| `ssize_t` | `%zd` |
| `int64_t` / `uint64_t` | `PRId64` / `PRIu64` from `<inttypes.h>` |
| `time_t` | cast to `(long long)` and use `%lld` (64-bit time on 32-bit) |
| `pid_t` | cast to `int` and use `%d` |

### 3. Byte Order (wire formats)

rbus has **two** byte orders on the wire. Do not mix them.

| Format | Byte order | Helpers |
|--------|------------|---------|
| rtMessage header (`rtMessageHeader.c`, `rtEncoder.c`) | Big-endian (network) | `rtEncoder_Encode*/Decode*` (use `htons`/`htonl`) |
| rbusBuffer TLV values (`src/rbus/rbus_buffer.c`) | Little-endian | `rbusHostToLittleInt16/32/64` and inverse |
| rtMessage body | cJSON text | n/a |
| rbuscore messages | msgpack | msgpack handles order |

Check that any new field is encoded and decoded with the matching helper, and that the
header length constants are updated when fields are added.

### 4. Time and y2k38

- Builds use `-D_TIME_BITS=64`; `time_t` may be 64-bit even on 32-bit ARM
- Do not store `time_t` or `tv_sec` in `int`/`long`/`uint32_t`
- Do timeout math in a 64-bit type and guard overflow (see commit "RDK-60607: Fix for
  y2k38 issue and integer overflow")
- Prefer `CLOCK_MONOTONIC` for timeouts

### 5. Structure Layout

- Never `memcpy` a struct directly onto the wire; encode field by field (as
  `rtMessageHeader_Encode` does)
- Do not rely on `sizeof(struct)` for wire sizes; use explicit size constants

### 6. Linux / glibc-specific APIs

These exist in the tree today; keep new uses guarded or behind helpers:

| API | Location | Concern |
|-----|----------|---------|
| `syscall(__NR_gettid)` | `rtConnection.c`, `rtLog.c` | Linux-only |
| `SO_PEERCRED` | `rtrouted.c` (already guarded with `#if defined(__linux__) && defined(SO_PEERCRED)`) | Linux-only |
| `PTHREAD_ERRORCHECK_MUTEX_INITIALIZER_NP` | `rtAtomic.h` fallback | glibc extension (`_NP`), not in musl |
| `__atomic_*` / `__sync_*` | `rtAtomic.h` | GCC/Clang builtins; selected by compiler version |

For new code, guard with feature macros (`#ifdef __linux__`, `#ifdef SO_PEERCRED`) and
provide a fallback, following the `rtrouted.c` pattern.

### 7. Paths and Sockets

- Default broker address is `unix:///tmp/rtrouted`; RDK-C and other profiles may
  override through config (`conf/`). Do not hardcode new `/tmp/...` paths; reuse the
  existing configuration mechanism
- `tcp://` router addresses (`RTMSG_DEFAULT_ROUTER_LOCATION`) must work with IPv4
  parsing in `rtSocket.c`

### 8. Compiler Differences

- Device toolchains can be older GCC versions. Avoid features newer than the oldest
  supported toolchain (for example C11 `_Generic` or newer C++ features in tests)
- Unused parameters/variables are errors under `-Werror -Wextra`; use `(void)param;`

### 9. Optional Features and Dependencies

- `ENABLE_RDKLOGGER`, `WITH_SPAKE2`, `MSG_ROUNDTRIP_TIME`, `RDKC_BUILD` change what is
  compiled. Check that new code compiles with each relevant option ON and OFF
- `linenoise` is required for `rbuscli`; msgpack and cJSON are required for core

## Testing

```bash
# Desktop (CI equivalent)
cmake -S . -B build/desktop -DBUILD_FOR_DESKTOP=ON -DENABLE_UNIT_TESTING=ON \
      -DCMAKE_BUILD_TYPE=Debug
make -C build/desktop -j"$(nproc)"

# 32-bit compile check (needs gcc-multilib and 32-bit dev packages for deps)
cmake -S . -B build/m32 -DBUILD_FOR_DESKTOP=ON -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_C_FLAGS=-m32 -DCMAKE_CXX_FLAGS=-m32
make -C build/m32 -j"$(nproc)"

# Optional-feature variants
cmake -S . -B build/rtt -DBUILD_FOR_DESKTOP=ON -DMSG_ROUNDTRIP_TIME=ON
cmake -S . -B build/rtonly -DBUILD_FOR_DESKTOP=ON -DBUILD_ONLY_RTMESSAGE=ON
```

For device validation, build through the platform's Yocto recipe and run the rbus test
apps (`rbusTestProvider` / `rbusTestConsumer -a`) on target.

## Output Format

```
## Platform Portability Analysis

### Critical Issues
1. [src/rbus/rbus_buffer.c:<line>] New field encoded big-endian but decoded little-endian
2. [src/rtmessage/rtConnection.c:<line>] time_t stored in uint32_t (y2k38 / truncation)

### Warnings
1. [src/rbus/rbus.c:<line>] %lu used for size_t - use %zu
2. [src/rtmessage/foo.c:<line>] Linux-only API without guard

### Recommendations
1. ...

### Suggested Fixes
[Specific code changes]
```

## Verification

- Builds cleanly (with `-Werror`) on desktop and at least one 32-bit configuration
- Builds with each affected optional feature ON and OFF
- Wire format round-trip tests pass (encode → decode → compare)
- Device smoke test passes for changes to the transport or broker
