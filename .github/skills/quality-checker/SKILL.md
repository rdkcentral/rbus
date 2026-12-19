---
name: quality-checker
description: Run rbus quality checks (static analysis, strict build, functional test apps, rbus_gtest, AddressSanitizer, Valgrind memcheck, Helgrind/TSan) in the rbus devcontainer image or WSL, mirroring the GitHub workflows unit_tests, unit_tests_adress_sanitizer and unit_tests_valgrind. Use when validating changes before committing or reproducing CI failures locally.
---

# Container-Based Quality Checker for rbus

## Purpose

Run the same checks as rbus CI locally, in an environment that matches CI
(Ubuntu 22.04 with the same packages), so that "passes locally" means "passes in CI".

## Usage

Invoke this skill when:
- Validating changes before committing or pushing
- Reproducing a failure from `unit_tests`, `unit_tests_adress_sanitizer` or
  `unit_tests_valgrind`
- Checking a Coverity fix for memory or thread regressions
- Running static analysis on changed files

## Environment

Preferred: the repository devcontainer image (`.devcontainer/Containerfile`,
Ubuntu 22.04 with cmake, gtest/gmock, msgpack, cJSON, curl, lcov, gcovr and linenoise).

Alternative: WSL Ubuntu 22.04 with the same packages (see the `Install packages` steps in
`.github/workflows/*.yml`), plus linenoise built as in the Containerfile.

Extra tools not in the image are installed on first use: `cppcheck`, `shellcheck`,
`valgrind`, `psmisc` (for `killall`).

## Available Checks

| # | Check | What it does | CI equivalent |
|---|-------|--------------|---------------|
| 1 | Static analysis | cppcheck on `src/`, `utils/`; shellcheck on `*.sh` | none (local only) |
| 2 | Build verification | Desktop Debug build; the project already uses `-Wall -Wextra -Werror` | all workflows |
| 3 | Functional tests | Start `rtrouted`, run provider/consumer test apps and `rbus_gtest.bin` | `unit_tests` |
| 4 | AddressSanitizer | Rebuild with `-DENABLE_ADDRESS_SANITIZER=ON`, rerun tests, collect ASan logs | `unit_tests_adress_sanitizer` |
| 5 | Valgrind memcheck | Run provider/consumer pairs under valgrind, check `ERROR SUMMARY` | `unit_tests_valgrind` |
| 6 | Thread safety | Helgrind on test pairs, or a TSan build | none (local only) |
| 7 | Coverage (optional) | `-DENABLE_CODE_COVERAGE=ON` + lcov/genhtml | `unit_tests` |

## Execution Process

All commands below run from the rbus repository root. Paths inside the container use
`/workspace`.

### Step 1: Prepare the Container

```bash
# Build the image only if it is missing
docker image inspect rbus-dev:latest >/dev/null 2>&1 || \
  docker build -f .devcontainer/Containerfile -t rbus-dev:latest .

NAME=rbus-qc-$(date +%s)
docker run -d --name "$NAME" -v "$PWD":/workspace -w /workspace rbus-dev:latest sleep infinity

# One-time extra tools
docker exec "$NAME" bash -c "apt-get update -qq && \
  apt-get install -y -qq cppcheck shellcheck valgrind psmisc >/dev/null"
```

Use a separate out-of-tree build directory per variant (`build/qc`, `build/asan`,
`build/tsan`) so results do not mix and the source tree stays clean.

### Step 2: Run Selected Checks

**1. Static analysis**
```bash
docker exec "$NAME" bash -c "
  mkdir -p /workspace/build
  cppcheck --enable=warning,performance,portability --inconclusive \
           --suppress=missingIncludeSystem --inline-suppr \
           -I include -I src/rtmessage -I src/core -I src/rbus \
           --xml --xml-version=2 src utils 2> /workspace/build/cppcheck-report.xml
  find . -path ./build -prune -o -name '*.sh' -print | xargs -r shellcheck -f gcc \
       > /workspace/build/shellcheck.txt || true
"
```
To scope to changed files: `git diff --name-only origin/develop... -- '*.c' '*.h'`.

**2. Build verification**
```bash
docker exec "$NAME" bash -c "
  cmake -S . -B build/qc -DBUILD_FOR_DESKTOP=ON -DENABLE_UNIT_TESTING=ON \
        -DCMAKE_BUILD_TYPE=Debug -DCMAKE_INSTALL_PREFIX=/workspace/install/qc/usr && \
  make -C build/qc -j\$(nproc) && make -C build/qc install
"
```

**3. Functional tests** (mirrors `unit_tests.yml`)
```bash
docker exec "$NAME" bash -c '
  set -u
  cd /workspace/install/qc/usr && export LD_LIBRARY_PATH=$PWD/lib RT_LOG_LEVEL=info
  mkdir -p /tmp/qc_logs
  nohup ./bin/rtrouted -f -l DEBUG > /tmp/qc_logs/rtrouted.txt 2>&1 &
  sleep 1

  nohup ./bin/rbusTestTimeoutValuesProvider > /tmp/qc_logs/timeoutProvider.txt 2>&1 &
  ./bin/rbusTestTimeoutValuesConsumer > /tmp/qc_logs/timeoutConsumer.txt 2>&1; echo "timeout rc=$?"

  nohup ./bin/rbusTestProvider > /tmp/qc_logs/testProvider.txt 2>&1 &
  sleep 2
  ./bin/rbusTestConsumer -a > /tmp/qc_logs/testConsumer.txt 2>&1; echo "testConsumer rc=$?"

  nohup ./bin/multiRbusOpenProvider > /tmp/qc_logs/multiOpenProvider.txt 2>&1 &
  ./bin/multiRbusOpenConsumer > /tmp/qc_logs/multiOpenConsumer.txt 2>&1; echo "multiOpen rc=$?"

  cd /workspace/build/qc
  nohup ./src/session_manager/rbus_session_mgr > /tmp/qc_logs/session_mgr.txt 2>&1 &
  sleep 1
  ./unittests/rbus_gtest.bin > /tmp/qc_logs/gtest.txt 2>&1; echo "gtest rc=$?"

  killall -15 rbus_session_mgr rbusTestProvider multiRbusOpenProvider \
              rbusTestTimeoutValuesProvider 2>/dev/null || true
  /workspace/install/qc/usr/bin/rtrouted_diag shutdown || true
  rm -rf /tmp/rtrouted*
'
docker exec "$NAME" bash -c "grep -E '^\[  (PASSED|FAILED)  \]' /tmp/qc_logs/gtest.txt"
```

**4. AddressSanitizer** (mirrors `address-sanitizer.yml`)
```bash
docker exec "$NAME" bash -c "
  cmake -S . -B build/asan -DBUILD_FOR_DESKTOP=ON -DENABLE_UNIT_TESTING=ON \
        -DENABLE_ADDRESS_SANITIZER=ON -DCMAKE_BUILD_TYPE=Debug \
        -DCMAKE_INSTALL_PREFIX=/workspace/install/asan/usr && \
  make -C build/asan -j\$(nproc) && make -C build/asan install
"
# Re-run step 3 against install/asan and build/asan, with, per binary:
#   export ASAN_OPTIONS=log_path=/tmp/asan_logs/asan_<name>
# Then report any file under /tmp/asan_logs that contains "ERROR".
```

**5. Valgrind memcheck** (mirrors `valgrind-test.yml`)
```bash
docker exec "$NAME" bash -c '
  cd /workspace/install/qc/usr && export LD_LIBRARY_PATH=$PWD/lib
  mkdir -p /tmp/valgrind
  nohup ./bin/rtrouted -f -l DEBUG > /dev/null 2>&1 & sleep 1
  for pair in "rbusTestProvider:rbusTestConsumer -a" \
              "rbusMethodProvider:rbusMethodConsumer -a" \
              "multiRbusOpenRbusGetProvider:multiRbusOpenRbusGetConsumer"; do
    p=${pair%%:*}; c=${pair#*:}
    valgrind --leak-check=full --log-file=/tmp/valgrind/$p.log ./bin/$p > /dev/null 2>&1 &
    sleep 2
    valgrind --leak-check=full --log-file=/tmp/valgrind/${c%% *}.log ./bin/$c > /dev/null 2>&1
    killall -15 "$p" 2>/dev/null; sleep 2
  done
  ./bin/rtrouted_diag shutdown || true; rm -rf /tmp/rtrouted*
  grep -H "ERROR SUMMARY" /tmp/valgrind/*.log
'
```

**6. Thread safety**
```bash
# Helgrind: same loop as step 5 with
#   valgrind --tool=helgrind --track-lockorders=yes --log-file=/tmp/helgrind/<bin>.log
# or a TSan build:
docker exec "$NAME" bash -c "
  cmake -S . -B build/tsan -DBUILD_FOR_DESKTOP=ON -DENABLE_UNIT_TESTING=ON \
        -DCMAKE_BUILD_TYPE=Debug -DCMAKE_INSTALL_PREFIX=/workspace/install/tsan/usr \
        -DCMAKE_C_FLAGS='-fsanitize=thread -O1' -DCMAKE_CXX_FLAGS='-fsanitize=thread -O1' \
        -DCMAKE_EXE_LINKER_FLAGS=-fsanitize=thread -DCMAKE_SHARED_LINKER_FLAGS=-fsanitize=thread && \
  make -C build/tsan -j\$(nproc) && make -C build/tsan install
"
```

**7. Coverage (optional)**
```bash
# Configure build/qc with -DENABLE_CODE_COVERAGE=ON, run step 3, then:
lcov -c -o build/coverage.info -d build/qc/src
lcov --remove build/coverage.info '/usr/include/*' -o build/filtered-coverage.info
genhtml build/filtered-coverage.info --output-directory build/coverage_report
```

### Step 3: Report Results

Summarize for the user:
- cppcheck counts by severity (error / warning / portability / performance), with
  findings in changed files listed first
- Build result (any error fails, since the build uses `-Werror`)
- Exit codes of each test app and the gtest PASSED/FAILED summary with failing test names
- ASan reports (first frame in rbus code, file:line)
- Valgrind `ERROR SUMMARY` per binary and any `definitely lost` stacks
- Helgrind/TSan races or lock-order reports in rbus code

### Step 4: Cleanup

```bash
docker exec "$NAME" bash -c "killall -q rtrouted rbus_session_mgr 2>/dev/null; rm -rf /tmp/rtrouted*" || true
docker rm -f "$NAME"
```
Leave `build/` and `install/` for inspection unless the user asks to remove them. rbus has
no `.gitignore`, so these directories show up as untracked files; never commit them.

## Interpreting Results

- **cppcheck error**: investigate; **style/information**: usually skip unless in new code
- **Build**: warnings are errors; fix them, do not add `-Wno-*`
- **Test apps**: a hanging consumer usually means `rtrouted` is not running or a stale
  `/tmp/rtrouted` socket exists; remove it and restart
- **ASan**: `heap-buffer-overflow`, `heap-use-after-free` and `LeakSanitizer` are must-fix
- **Valgrind**: `definitely lost` / `indirectly lost` are leaks; `still reachable` at exit is
  usually acceptable
- **Helgrind/TSan**: verify each report against the protecting lock (see the
  `thread-safety-analyzer` skill); some reports from libc internals are false positives

## User Interaction

When invoked, ask the user (if not already clear):
1. **Which checks**: all, quick (static + build + gtest), memory (ASan + valgrind),
   thread (helgrind/TSan), or a custom set
2. **Scope**: full tree or changed files only (static analysis)
3. **Environment**: devcontainer image (default) or WSL

## Example Invocations

| What to say | What runs |
|-------------|-----------|
| "Run quality checks" | Checks 1-5 |
| "Quick check" | Checks 1, 2, gtest part of 3 |
| "Check memory safety" | Checks 4 and 5 |
| "Check thread safety" | Check 6 |
| "Reproduce the ASan CI failure" | Check 4 with the failing test pair |
| "Static analysis on my changes" | Check 1 scoped to `git diff` files |

## Limitations

- Requires Docker (or WSL Ubuntu 22.04 with the CI packages)
- Valgrind and TSan runs are slow; scope them to the affected test pair when possible
- Device-specific issues (32-bit ARM, Yocto toolchains) are not covered; see the
  `platform-portability-checker` skill
- Coverity is not run locally; confirm CID fixes with a Coverity re-scan
