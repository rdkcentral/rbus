---
name: technical-documentation-writer
description: Create and maintain rbus technical documentation - docs/README.md sections (design, threading model, call flows, configuration), Doxygen comments for the public API in include/*.h, component notes and Coverity/PR fix write-ups. Use when documenting new features or APIs, updating docs after behavior changes, or writing PR descriptions for fixes.
---

# Technical Documentation Writer for rbus

## Purpose

Write accurate, maintainable documentation for rbus. rbus is a shared IPC library used by
many RDK components, so its public API contract (ownership, threading, error codes) must
be stated precisely.

## Usage

Invoke this skill when:
- Adding or changing a public API in `include/rbus*.h`
- Changing threading, message flow, configuration or the wire format
- Updating `docs/README.md` after a behavior change
- Writing a PR description for a Coverity / security fix
- Documenting a sample app or test tool

## Where Documentation Lives

| Content | Location | Format |
|---------|----------|--------|
| Public API reference | `include/rbus.h`, `rbus_value.h`, `rbus_object.h`, `rbus_property.h`, `rbus_filter.h`, `rbus_buffer.h` | Doxygen comments (`docs/doxygen.cfg` uses `INPUT = ./include`) |
| Architecture, threading, call flows, configuration | `docs/README.md` | Markdown + Mermaid |
| Project overview / build | `README.md` | Markdown |
| Release notes | `CHANGELOG.md` | Markdown |
| Runtime configuration | `conf/` | Comments in config / service files |
| Sample usage | `sampleapps/` | Code + readme |

Prefer extending the existing `docs/README.md` sections (Design, Threading Model,
Component State Flow, Call Flows, Internal Modules, Component Interactions,
Implementation Details, Configuration) over creating new files. Create a new file under
`docs/` only for a large standalone topic, and link it from `docs/README.md`.

## Documentation Process

### Step 1: Read the Code First

Documentation must match the code, not assumptions:
1. Read the implementation of every function you describe
2. Trace the call path layer by layer: `src/rbus` → `src/core` → `src/rtmessage` → `rtrouted`
3. Identify which thread runs each step (reader thread, callback thread, thread pool,
   caller thread) and which lock is held
4. Identify ownership of every object crossing the API (Retain/Release semantics)
5. Check existing docs for statements your change makes wrong, and fix them

Common accuracy traps in rbus:
- The **reader thread** reads from the socket; the **callback thread** dispatches to
  handlers (`rtConnection_ReaderThread` vs `rtConnection_CallbackThread`)
- Setters such as `rbusProperty_SetValue` retain; getters such as
  `rbusProperty_GetValue` return borrowed references
- `rt_malloc` aborts on failure; `rt_try_malloc` returns NULL
- Wire byte order differs: rtMessage header is big-endian, rbusBuffer TLV is little-endian
- `MSG_ROUNDTRIP_TIME` changes the header layout

### Step 2: Document Public APIs (Doxygen)

Follow the existing style in `include/rbus.h` (`@fn`, `@brief`, `@param`, `@return`, and a
list of possible error values). Every public function must state:

- What it does, and who uses it (provider, consumer, or both)
- Parameters, including valid ranges and whether NULL is allowed
- Return codes (`rbusError_t` values) and when each occurs
- **Ownership**: who releases returned objects, and whether inputs are retained
- **Thread safety**: which threads may call it; whether it may be called from inside a
  handler/callback
- **Blocking behavior**: whether it waits on the broker, and the timeout used

```c
/** @fn rbusError_t rbusFoo_Get(
 *          rbusHandle_t handle,
 *          char const* name,
 *          rbusValue_t* value)
 *  @brief  Get the current value of a parameter.                           \n
 *  Used by: Consumer
 *  @param      handle  Bus handle returned by rbus_open
 *  @param      name    Fully qualified parameter name (must not be NULL)
 *  @param[out] value   On success, receives a new reference.
 *                      The caller must call rbusValue_Release.
 *  @return     RBus error code as defined by rbusError_t.
 *  Possible values are:
 *  RBUS_ERROR_SUCCESS: Value returned.
 *  RBUS_ERROR_INVALID_INPUT: handle, name or value is NULL.
 *  RBUS_ERROR_TIMEOUT: No response from the provider within the timeout.
 *  @note Thread-safe. Blocks until the provider responds or the timeout expires.
 *        Do not call from inside a get handler of the same provider.
 */
```

### Step 3: Document Architecture and Flows (docs/README.md)

Use Mermaid (already used in `docs/README.md`). Keep each diagram focused (about 10-12
nodes max).

Example: request/response flow
```mermaid
sequenceDiagram
    participant C as Consumer (caller thread)
    participant RC as rtConnection (consumer)
    participant B as rtrouted
    participant RP as rtConnection (provider)
    participant H as Provider get handler

    C->>RC: rbus_get()
    RC->>B: request (rtMessage)
    B->>RP: route by topic
    RP->>RP: reader thread reads, callback thread dispatches
    RP->>H: invoke handler (no library lock held)
    H-->>RP: value
    RP->>B: response
    B->>RC: route to reply topic
    RC-->>C: wake waiting caller, return value
```

For threading sections, list each thread, what it does, which locks it takes and the
lock order. Keep the format consistent with the existing "Threading Model" section.

### Step 4: Document Fixes (PRs, Coverity)

For Coverity or security fixes, use this structure (plain prose and bullets):

1. **The Issue**: CID number, checker name, and the event chain in words (where the data
   comes from, how it flows, where it is used unsafely). State what the code did
   *before* the change accurately, including any existing partial checks.
2. **How the Fix Works**: bullets in words, one per behavior change (what is now
   validated/locked/released, and where).
3. **What Changed**: files and functions touched, and any new constants or helpers.
4. **Testing**: what was run (gtest, test apps, ASan/valgrind, harness) and the result.

Do not claim behavior that the diff does not contain, and do not describe a rename of
a symbol that does not exist on the base branch.

### Step 5: Update Release Notes

For user-visible changes (API additions, behavior changes, new config), add an entry to
`CHANGELOG.md` following its existing format.

## Writing Style

- Be concise and specific; use exact function, file and constant names
- State ownership, threading and error behavior explicitly; never leave them implied
- Code examples must compile against the current headers and check return values
- Release every rbus object in examples (`rbusValue_Release`, `rbusObject_Release`, ...)
- Use relative links between Markdown files

## Quality Checklist

- [ ] Every new/changed public API has Doxygen comments (params, returns, ownership, thread safety)
- [ ] `docs/README.md` sections affected by the change are updated
- [ ] Thread and lock statements verified against the code
- [ ] Ownership statements verified against the implementation
- [ ] Diagrams render (VS Code Markdown preview or https://mermaid.live)
- [ ] Examples compile and release all objects
- [ ] `CHANGELOG.md` updated for user-visible changes
- [ ] Links are valid

## Verification

```bash
# Doxygen generates without new warnings for changed headers
doxygen docs/doxygen.cfg 2>&1 | grep -i warning

# Compile-check an example against the installed headers/libs
gcc -Wall -Wextra -I include example.c -L install/usr/lib -lrbus -o example
```
