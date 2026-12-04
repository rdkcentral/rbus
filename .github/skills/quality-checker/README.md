# Quality Checker Skill

Run rbus quality checks through chat, in the same Ubuntu 22.04 environment that CI uses.

## Quick Start

Ask Copilot in natural language:

```text
Run quality checks
```

```text
Check memory safety
```

```text
Run static analysis on my changes
```

## What Gets Checked

1. **Static analysis**: cppcheck + shellcheck
2. **Build verification**: desktop Debug build (project already uses `-Wall -Wextra -Werror`)
3. **Functional tests**: `rtrouted` + provider/consumer test apps + `rbus_gtest.bin`
4. **AddressSanitizer**: same as the `unit_tests_adress_sanitizer` workflow
5. **Valgrind memcheck**: same as the `unit_tests_valgrind` workflow
6. **Thread safety**: Helgrind or ThreadSanitizer (local only)

## Environment

- Image built from `.devcontainer/Containerfile` (tagged `rbus-dev:latest` locally)
- `cppcheck`, `shellcheck`, `valgrind` and `psmisc` are installed in the container on first use
- WSL Ubuntu 22.04 with the CI packages also works

## Typical Workflow

1. **Before committing**: "Quick check"
2. **Before pushing**: "Run quality checks"
3. **Coverity memory fix**: "Check memory safety"
4. **Coverity MISSING_LOCK fix**: "Check thread safety"

## Prerequisites

- Docker running (or WSL Ubuntu 22.04)
- Network access the first time the image is built

See [SKILL.md](SKILL.md) for the full commands.
