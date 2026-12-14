# DM Framework C11 Coding & Five-Layer Architecture Standard (Canonical Source for Humans and AI)

> **Language**: [中文](CODING_STANDARD.md) | English

> This document is the single canonical engineering standard for the minimal, high-performance C11 DM framework. Before committing any change, all code must pass `python3 build.py verify` (chaining **22 static gates + `-Wall -Wextra -Werror` strict compilation + `.clang-tidy` deep static analysis + full CTest suite**). Every rule that can be enforced mechanically is automated as a hard gate rather than relying on manual discipline.

---

## 1. Core Principles & Development Lifecycle

1. **Minimalist & Battle-Hardened**: Simpler code means fewer state branches, lower comprehension cost, and fewer hidden bugs. Distill complex requirements into clean minimal structures; never disguise over-engineering with wrapper stacks, factory indirection, or redundant abstractions.
2. **99/1 Cost Principle**: Never force 99% of common paths to pay extra code size, memory footprint, CPU instructions, or maintenance cost for 1% speculative edge cases.
3. **Direct Cross-Layer Calls — No Pass-Through Shells**: Upper layers may call lower foundational components (`infra` / `adapter`) directly. Never wrap `dm_malloc_tag`, `DM_LOG_*`, or similar primitives in meaningless forwarding layers just for ceremonial layering.
4. **Top-Down & Header-First Design**: Freeze boundaries and public `.h` contracts first (APIs, structs, error codes, ownership, threading constraints, cross-platform semantics), review them, and then implement `.c`; tests must cover boundary and error paths.
5. **Cross-Platform Semantic Consistency**: Error code mapping, UTF-8 path semantics, timeouts, and teardown semantics must behave consistently across macOS / Linux / Windows — never fail on one platform while silently swallowing errors on another.
6. **Flat Orthogonal Extensions — No Nested Switch Dispatch**: One underlying transport mechanism maps to one flat ID and one standalone plugin file (e.g., transport `proto_id`: `TCP(1)` / `UDP(2)` / `IPC(3)`, with `SHM(4)` / `TLS(5)` / `HTTP(6)` / `WS(7)`). Never cram physically incompatible protocols into one plugin behind secondary parameter/string `switch` routing.

---

## 2. Five-Layer Directory Layout & Mandatory Dependency Matrix

> Logically organized into **five layers** (adapter / infra / service / link / scenario). On disk, the 4 core layers (`⓪ adapter` / `① infra` / `② dm/service` / `③ link`), the zero-`libdm` external plugin libraries (`public/plug/`), and the 2 application layers (`⑤ src/service` / `⑥ src/scenario`) live in separate directories, with all illegal includes statically blocked by `T-LAYER-01`.

```text
public/core/
  mbedtls/            Vendored mbedTLS v3.6.8 submodule (used in place, upstream unmodified)
  libuv/              Vendored libuv submodule (used in place, upstream unmodified)
  dm/
    include/          Public headers (dm.h and dm/{type,frame,tlv,list,hash,mem,log,gather,link,link_tls,mod,sys_proto,errno,version,adapter}.h)
    src/
      dm.c            Top-level static wiring & Graceful Drain cold shutdown/restart exit codes (0/75)
      mod.c           Top-level dynamic module loader (dm_mod: staging copy + ABI check + atomic route tx + drain unload)
      adapter/        ⓪ Adapter layer (adapter.c, isolating libuv and OS differences)
      infra/          ① Infra layer (mem.c / log.c + include/dm/{tlv,list,hash,frame,sys_proto}.h)
      service/        ② DM common service layer (gather.c 1:N/N:1 fan-in, single shared timer, link forbidden)
      link/           ③ Link routing layer (protocol-agnostic link.c + link_internal.h + proto/{stream.h,tcp.c,udp.c,ipc.c,tls.c})
      scenario/       ④ DM built-in system scenario layer (sys_scene.c pure-TLV system protocol, same rules as src/scenario)
public/plug/
  dm_plug/            External plugin client libraries (zero libdm dependency):
                        - Tier A (libdm_plug): plug.h/c, pure libc + dm/{type,frame}.h zero-dep protocol engine
                        - Tier B (libdm_plug_full): plug_client.h/c, 0-leak opaque client (TCP/UDP/IPC/TLS + dual thread mode)
  cmddm/              Pure-client control CLI (links only dm_plug_full_static, 0 libdm deps, TCP/UDP/IPC/mTLS)
src/
  main.c              Application entry point (forwards to dm_main())
  service/            ⑤ Application service layer (business state, 1:N fan-out & N:1 fan-in, main loop default)
  scenario/           ⑥ Application scenario layer (isolated business entry points, no sibling includes)
```

```mermaid
flowchart TD
  SCEN["⑥ src/scenario & dm/src/scenario (Scenario Layer · No Sibling Calls)"]
  APPSVC["⑤ src/service (App Service Layer · 1:N/N:1 Convergence · Main Loop)"]
  MOD["dm/src/mod.c & dm.c (Top-Level Static/Dynamic Wiring & Drain)"]
  LINK["③ dm/src/link + proto/{tcp,udp,ipc,tls} (Link Layer · Orthogonal Proto Plugins)"]
  DMSVC["② dm/src/service (DM Service Layer: gather · Main Loop)"]
  INFRA["① dm/src/infra (Infra Layer: mem / log / tlv / hash / list / frame)"]
  ADAPT["⓪ dm/src/adapter (Adapter Layer: libuv / OS Isolation)"]
  PLUGA["public/plug/dm_plug Tier A (Pure libc Protocol Engine)"]
  PLUGB["public/plug/dm_plug_full Tier B (Standalone Client · 0 libdm)"]
  CMDDM["public/plug/cmddm (Pure-Client Control CLI · 0 libdm)"]

  SCEN --> APPSVC
  SCEN --> LINK
  SCEN -. "direct cross-layer" .-> DMSVC
  SCEN -. "direct cross-layer" .-> INFRA
  SCEN -. "direct cross-layer" .-> ADAPT
  MOD --> LINK
  MOD --> DMSVC
  APPSVC --> DMSVC
  APPSVC -. "direct cross-layer" .-> INFRA
  APPSVC -. "direct cross-layer" .-> ADAPT
  LINK --> DMSVC
  LINK --> INFRA
  LINK --> ADAPT
  DMSVC --> INFRA
  DMSVC --> ADAPT
  INFRA --> ADAPT
  PLUGA -. "only dm/type.h + dm/frame.h" .-> INFRA
  PLUGB --> PLUGA
  CMDDM --> PLUGB
```

### Mandatory Dependency Redlines (Automatically Blocked by `T-LAYER-01` & `T-RULE-06`)

| Redline | Rule Description | Violation Example (Auto-Fail) |
| :--- | :--- | :--- |
| **Redline 1: No Reverse Dependencies** | `adapter` forbids `infra/service/link/mod/scenario`; `infra` forbids `service/link/mod/scenario`; `dm/service` forbids `link/mod/scenario`; all `dm` core layers forbid `plug`/`src`. | `#include <dm/link.h>` in `infra/mem.c` |
| **Redline 2: Service Layer Isolates Link & Scenario** | Both `dm/service` and `src/service` forbid `<dm/link.h>` / `<dm/link_tls.h>` / `<dm/mod.h>` and `scenario/`, and must not hold raw external connection handles; all 1:N fan-out and N:1 fan-in live in the service layer. | `#include <dm/link.h>` in `src/service/auth.c` |
| **Redline 3: Orthogonal Proto Plugins & Scenario Sibling Isolation** | `link.c` forbids concrete `proto/` implementations and `dm/link_tls.h`; `proto/*.c` files forbid including each other (sharing only `proto/stream.h`); `dm/src/scenario/` and `src/scenario/` may include only their own matching private header and must never call sibling scenarios or re-export `dm_link_dispatch`. | `#include "order.h"` in `src/scenario/login.c` or `#include "udp.c"` in `proto/tcp.c` |
| **Redline 4: Zero `libdm` Dependency Across `public/plug/`** | `dm_plug` (Tier A) allows only libc + `dm/{type,frame}.h`; `plug_client.h` and `cmddm` forbid `dm.h`/`link.h`/`uv.h`/`mbedtls`; `plug_client.c` embeds `uv`/`mbedtls` privately; nothing under `public/plug/` may link `libdm`. | `#include <dm.h>` in `cmddm/src/cmd.c` or `#include <uv.h>` in `plug_client.h` |
| **Redline 5: Platform & Third-Party Isolation** | OS platform macros (`_WIN32`/`__APPLE__`/`__linux__`) in `src/` are allowed only in `src/plat/`; vendored submodules (`public/core/libuv/`, `public/core/mbedtls/`) must never be modified upstream; `<mbedtls/*>` is whitelisted strictly for `proto/tls.c` and `plug_client.c`. | `#ifdef _WIN32` in `src/scenario/x.c` or `#include <mbedtls/ssl.h>` in `dm/include/dm/link_tls.h` |

---

## 3. Header Hygiene, Organization & Complexity Limits

### 3.1 Header & `#include` Rules

1. **One Module, One Boundary**: Public header `<mod>.h`, internal module header `<mod>_internal.h` (strictly forbidden outside the module), and implementation `<mod>*.c`.
2. **Standard Doxygen File Banner**: Every handwritten `.c`/`.h` must start (before `#ifndef`) with the standard banner (`/**` + `***` + `@file` + `@brief`), concisely stating what the module owns, what it does not own, and its threading constraints.
3. **Fixed `#include` Order** (`.clang-format` sets `SortIncludes: Never`; maintain manually):
   1. The module's own public or private header (verifies self-containment);
   2. DM core headers (`<dm.h>`, `<dm/*.h>`);
   3. Plugin or application public headers;
   4. Standard C system headers (with brief inline purpose comments).
4. **Include Guards & C++20 Hygiene**:
   - Guard macros follow `DM_<MODULE>_H` (or `<APP>_<MODULE>_H`); public headers must wrap declarations in `#ifdef __cplusplus extern "C" { #endif`.
   - **Minimal Includes**: Headers include only what their declarations strictly require; never define non-`static inline` functions or non-`extern` globals in headers (prevents ODR violations).
   - Public headers must never expose `<stdatomic.h>` / `_Atomic` or the 13 restricted OS header families (`<windows.h>`, `<winsock2.h>`, `<pthread.h>`, `<sys/socket.h>`, etc.); avoid macro collisions with C++20 STL (`ARRAY_SIZE` / `container_of`); annotate parameter directions with `dm_in` / `dm_out` / `dm_io` (never bare `in` / `out` / `io`).

```c
/**
 ******************************************************************************
 * @file    demo.h
 * @brief   Example module public API (ownership, scope, threading constraints).
 ******************************************************************************
 */
#ifndef DM_DEMO_H
#define DM_DEMO_H

#include <dm.h>

#ifdef __cplusplus
extern "C"
{
#endif

int dm_demo_open(dm_in const dm_demo_opt_st *pstOpt, dm_out dm_demo_t **ppstOut);
void dm_demo_close(dm_io dm_demo_t *pstCtx);

#ifdef __cplusplus
}
#endif

#endif /* DM_DEMO_H */
```

### 3.2 Hard Size & Complexity Limits (Enforced by `build.py check`)

| Metric | Recommended | Hard Gate Limit | Rationale |
| :--- | :--- | :--- | :--- |
| Lines per `.c` file | ≤ 1200 lines | **≤ 2200 lines** | Preserves `static` encapsulation without artificial fragmentation or monoliths |
| Lines per function body | ≤ 80 lines | **≤ 150 lines** | Split long flows into clear staged `static` helpers |
| Control-flow nesting depth | ≤ 3 levels | **≤ 4 levels** | Never exceed 4 levels of `if`/`for`/`while`/`switch`; flatten via early-return guards |
| Parameters per header declaration | ≤ 4 params | **≤ 5 params** | Pack > 5 arguments into a read-only config struct `dm_in const xxx_st *pstOpt` |

> Neither developers nor AI agents may add bypass annotations to silence gates; genuine exceptions require architect review with documented justification.

---

## 4. Naming, Data Structures & Type Conventions

### 4.1 Function & Module Prefixes

| Scope | Public Function Prefix | Internal `static` Function Prefix | Examples |
| :--- | :--- | :--- | :--- |
| **DM Core (`public/core/dm/`)** | `dm_<mod>_[<obj>_]<verb>` | `dm__<mod>_[<obj>_]<verb>` (gate-enforced) | `dm_link_init`, `dm_link_request_register`, `dm_link_proto_register` / `dm__link_handler_find` |
| **Plugin Client (`public/plug/dm_plug/`)** | `dm_plug_[<obj>_]<verb>` | `dm__plug_[<obj>_]<verb>` | `dm_plug_request`, `dm_plug_client_open` / `dm__plug_frame_on` |
| **Control CLI (`public/plug/cmddm/`)** | `dm_cmddm_[<obj>_]<verb>` | `dm__cmddm_[<obj>_]<verb>` | `dm_cmddm_cmd_exec` / `dm__cmddm_line_parse` |
| **Application Modules (`src/`)** | `<app>_<mod>_[<obj>_]<verb>` | `<app>__<mod>_[<obj>_]<verb>` | `app_order_create`, `app_order_status_get` / `app__order_check` |

- **Object-First, Verb-Last (`snake_case`)**: Consistently use **`<prefix>_<mod>_[<obj>_]<verb>`** (e.g., `dm_link_request_register`, `dm_link_notify_register`, `dm_link_proto_register`, `dm_link_work_submit`, `dm_link_stats_get`) so all operations on the same object group naturally in autocomplete. Never mix `proto_register` with `register_request` in the same module. Top-level module actions without a sub-object omit `<obj>` (e.g., `dm_link_init`, `dm_link_listen`, `dm_link_request`, `dm_link_response`).
- **Single Canonical Vocabulary**: Use **`request` / `response` / `notify`** (abbreviated `req` / `resp` / `notify` in structs/macros) across the entire stack; never mix synonyms like `call` / `reply` / `rpc` for the same concept.
- **Symmetric Lifecycle Pairs**: `init`/`fini`, `create`/`destroy`, `open`/`close`, `start`/`stop`, `register`/`unregister`, `sub`/`unsub`, `lock`/`unlock`, `acquire`/`release`.

### 4.2 Data Structure & Type Suffixes

| Type Kind | Naming Rule & Suffix | Examples |
| :--- | :--- | :--- |
| **Struct (`struct`)** | `typedef struct dm_xxx { ... } dm_xxx_st;` (suffix `_st`) | `dm_link_msg_st`, `dm_mem_tag_stat_st` |
| **Opaque Handle / Object** | `typedef struct dm_xxx dm_xxx_t;` or `_h` (hides layout) | `dm_plug_t`, `dm_plug_client_t`, `dm_gather_t` |
| **Enum (`enum`)** | `typedef enum dm_xxx { ... } dm_xxx_et;` (suffix `_et`) | `dm_errno_et`, `dm_log_level_et` |
| **Union (`union`)** | `typedef union dm_xxx { ... } dm_xxx_ut;` (suffix `_ut`) | `dm_frame_meta_ut` |
| **Function Pointer / Callback** | `typedef ... (*dm_xxx_cb)(...);` (suffix `_cb`, `_fn`, or `_func`) | `dm_link_before_cb`, `dm_plug_resp_cb`, `dm_malloc_func` |
| **Macros, Constants & Enumerators** | `UPPER_SNAKE_CASE` with module prefix | `DM_SUCCESS`, `DM_FRAME_HEAD`, `DM_LOG_LEVEL_INFO` |

### 4.3 Variable Prefixes & Fixed-Width Types

| Category | Mandatory / Recommended Prefix | Examples & Notes |
| :--- | :--- | :--- |
| **Scope Prefix (Mandatory)** | Global / module-level `g_`; function-local `static` `s_` | `g_stLinkHashTable`, `g_u64CurSize`, `s_acVer` |
| **Pointer Prefix (Mandatory)** | Struct ptr `pst`, char/string ptr `pc`, byte ptr `pu8`, void ptr `pv`, function ptr `pf`, double ptr `ppst`/`ppc`/`ppv` | `pstMsg`, `pcName`, `pu8Data`, `pvArg`, `pfWork`, `ppstOut` |
| **Array Prefix (Recommended)** | `a` + element prefix: `ac` (`char[]`), `au8` (`uint8[]`), `ast` (`struct[]`), `apc` (`char*[]`) | `acLine`, `au8Rx`, `astSeen`, `apcTagName` |
| **Scalar Prefix (Recommended)** | Signed `i`/`i32`/`i64`, unsigned `u`/`ui`/`u16`/`u32`/`u64`, bool `b`, enum `e`, error code `iErrCode`/`iErr` | `iErrCode`, `u32Len`, `bConnected`, `eLevel` |
| **Parameter Direction Macros (Mandatory)** | Read-only input `dm_in`, output-only `dm_out`, read-write `dm_io` | `int fn(dm_in const char *pcIn, dm_out size_t *puOut);` |

- **Fixed-Width Portable Types**: All fields crossing the wire, disk, or ABI boundaries must use fixed-width types from `<dm/type.h>` (`int8`–`int64`, `uint8`–`uint64`); booleans use `bool_t` + `DM_TRUE` / `DM_FALSE`; byte sizes and indices use `size_t`; lock critical struct sizes and alignments at compile time with `_Static_assert`.
- **Pragmatic Local Variables**: Strictly enforce pointer prefixes, `g_`, error codes, and `dm_in`/`dm_out`/`dm_io`; short loop indices (e.g., `i`, `uIdx`) prioritize clarity, backed by `-Wall -Wextra -Werror`.

---

## 5. Formatting, Statement Discipline, Macro Safety & Comments

1. **Encoding & Formatting**: Uniform **UTF-8 (no BOM) + `LF` line endings** across the repository; strictly match the root `.clang-format` (**Allman braces, 2-space indent, 100-column width, no indent inside `extern "C"`**), enforced to zero diff by `build.py check`.
2. **Mandatory Statement Discipline**:
   - **Never omit `{}` on `if` / `for` / `while` / `else`**: Even single-statement branches require Allman braces (eliminates `goto fail`-style bugs).
   - **One variable per declaration line, initialized in place**: Never write `char *a, b;`; initialize pointers to `NULL`, integers to `0`, and error codes to default failure values.
   - **Constant on the left in comparisons**: Write `NULL == pstMsg`, `DM_SUCCESS != iErrCode` to prevent accidental assignment (`=`).
   - **Explicit `return;` at the end of `void` functions**; document struct fields clearly.

```c
/* BAD: omitted braces + multi-declaration pointer trap + uninitialized */
int iRet, iCount;
char *pcBuf, pcEnd;        /* trap: pcEnd is char, not char * */
if (pstEnt == NULL)
  return DM_INVALID;

/* GOOD: one initialized var per line + constant on left + mandatory Allman braces */
int iErrCode = DM_FAILD;
uint32 u32Count = 0u;
char *pcBuf = NULL;
char *pcEnd = NULL;

if (NULL == pstEnt)
{
  return DM_INVALID;
}
```

3. **Macro Safety Rules**:
   - Prefer `enum`, `static const`, or `static inline` over macros whenever possible.
   - Parenthesize every parameter and the entire expansion in function-like macros; wrap multi-statement macros in `do { ... } while (0)`; never pass arguments with side effects (e.g., `i++`, `fn()`).
4. **`switch` Exhaustiveness**: Every non-empty `case` must end with explicit `break;`, `return`, or `/* fallthrough */`; always include a `default:` branch to handle invalid/unknown values.
5. **Constants & Comment Hygiene**: No bare magic numbers (use named constants/enums for limits, timeouts, and ports); **every public function declaration and struct field in public headers must carry concise comments (purpose, key args/returns, ownership, threading constraints)**; implementation comments explain design intent, invariants, and pitfalls rather than restating syntax; never leave local absolute paths, secrets, or temporary credentials in comments or code.

---

## 6. Error Handling, Assertions & Logging

1. **Disjoint Error-Code Ranges**: `0 = DM_SUCCESS`; negative values indicate errors with non-overlapping per-module ranges:
   - libuv system errors: `-4096 .. -1`
   - DM core error codes: starting at `-100000` (`dm/errno.h` + `DM_ERRNO_MAP`)
   - `link` error codes: starting at `-110000`
   - `dm_plug` error codes: starting at `-120000` (standalone zero-dep range)
   - `cmddm` error codes: starting at `-130000`
2. **Never Silently Drop Errors**: Handle every non-void return value; when intentionally ignoring a return value, write `(void)fn();` explicitly with a brief rationale.
3. **Strict Separation of Assertions vs. Runtime Errors**:
   - `DMASSERT(cond)` is **strictly for catching internal programming contract bugs** (e.g., duplicate registration, unreachable internal states): aborts immediately in Debug builds and compiles out in Release (`NDEBUG`) with a defensive error-return fallback right behind it.
   - **Never assert on external network input, file I/O failure, or allocation failure** — always return an explicit error code and recover safely.
4. **Single-Layer Logging & Level Discipline (`DM_LOG_MOD` + `DM_PRINTF_FMT`)**:
   - Define `#define DM_LOG_MOD "mod"` before `#include <dm/log.h>` in each `.c` file (defaults to `"dm"`).
   - `DM_LOG_DEBUG/INFO/WARN/ERROR` automatically attach module name, file/line, and compile-time `DM_PRINTF_FMT(2, 3)` format checking; console output goes strictly to `stderr` (never polluting `stdout`), file output appends in `"ab"` mode, truncated lines auto-append `\n`, and level checks use lock-free `_Atomic int` reads.
   - Level guide: `ERROR` (actionable system/business failure), `WARN` (recoverable degradation, timeouts, boundary rejections), `INFO` (low-frequency lifecycle transitions — **never log `INFO` on per-packet hot paths**), `DEBUG` (detailed diagnostics). Log an error once at the handling boundary rather than spamming every intermediate pass-through frame; keep log messages in English with key context.

---

## 7. Memory, Resource Cleanup & Arithmetic / Buffer Safety

1. **Unified SLUB + Business Tags**:
   - Core framework and `src/` must never call raw `malloc`/`calloc`/`realloc`/`strdup`/`free` directly (except the `infra/mem.c` engine itself and zero-dep `public/plug/dm_plug/`).
   - `dm_malloc/calloc/realloc/free` default to the built-in 8-class SLUB allocator (32B–4KB lock-free TLS magazines + 64KB empty slabs returned to OS; >4KB passes through to libc). `dm_main()` calls `dm_mem_tag_init()` first to capture libuv internal allocations (while respecting any prior `dm_replace_allocator()` override).
   - Prefer `dm_malloc_tag(sz, DM_MEM_TAG_XXX)` / `dm_free_tag(p)` inside modules; register new tags in `dm.h` and `g_apcTagName` in `infra/mem.c`. In production, `dm_mem_dump()` prints a per-tag live-block ledger plus a `/proc/slabinfo`-style class table. Under ASan builds, SLUB is bypassed directly to the system heap.
   - **Pairing Contract**: `dm_replace_allocator()` replaces only the untagged allocator and libuv, not `dm_*_tag`; always pair untagged allocations with `dm_free` and tagged allocations with `dm_free_tag`.
2. **Explicit Ownership & `goto cleanup;` for Multi-Resource Functions**:
   - Public headers must document pointer ownership ("caller frees / transferred to module / borrowed only"); reset pointers to `NULL` after freeing.
   - Use early returns for simple parameter checks; once a function holds **≥ 2 releasable resources** (heap blocks, file handles, locks), initialize all handles to sentinels (`NULL`/`-1`) at the top and release them in reverse order via `goto cleanup;`.
   - Zero-initialize stack structs with `memset(&st, 0, sizeof(st))` or `= {0}` before use (prevents leaking uninitialized padding bytes); mark read-only pointer parameters `const`.
3. **Banned Unsafe String Functions & Bit-Tricks**:
   - Strictly forbid `strcpy`, `strcat`, `sprintf`, `vsprintf`, `gets`.
   - **Never write bare `uOff += (size_t)snprintf(...)`** (negative or truncated return values cause `uCap - uOff` unsigned underflow and OOB writes); always clamp against remaining capacity.
   - **Never fold ASCII case with `ch | 0x20`** (corrupts `[`, `\`, `@`, etc.); convert only `'A'..'Z'`.
4. **Arithmetic & Bounds Safety**:
   - Check overflow before multiplying or adding external lengths (`uCount > SIZE_MAX / uSize`, `uA > SIZE_MAX - uB`); check `uCap >= uOff` before subtracting.
   - Check `>= 0` before casting signed returns to unsigned (e.g., `ftell` returning `-1L` must never be cast directly to `uint64`).
   - Compare monotonic timestamps using unsigned deltas (`uNow - uStart >= uTimeout`); validate external floats with `isfinite()` before computation.
5. **Sensitive Data & System Boundaries**: Wipe key/secret buffers before freeing using DSE-resistant `volatile` zeroization (or `mbedtls_platform_zeroize`); never log keys or tokens; retry blocking POSIX syscalls on `EINTR`; reject `..` path traversal and embedded NUL bytes in external paths; convert UTF-8 to UTF-16 wide APIs on Windows.

---

## 8. Threading Model, Callback Re-Entrancy & Bounded Containers

1. **Single Main Loop + Native Thread Pool**: Regular shared state, 1:N broadcasts, and N:1 fan-in all run lock-free on the main `loop` thread by default; heavy CPU work and blocking I/O use `before → work (libuv thread pool) → after (automatically marshaled back to main thread)`.
2. **Lock Discipline**: Locks belong strictly in low-level infrastructure; **never invoke external user callbacks or perform blocking I/O while holding a lock**.
3. **Generational Handles & Callback Re-Entrancy Protection**:
   - Asynchronous cross-lifecycle objects (pooled connections, in-flight requests) use **slot + generation** handles to prevent ABA and async UAF.
   - Before invoking any external callback from protocol parsers or event loops, **advance cursors / unlink entries / snapshot generations first**, then re-read state from the struct after the callback returns — never assume the callback did not re-entrantly close or mutate the context.
4. **Bounded Containers & Backpressure**: Reuse `dm/list.h` and `dm/hash.h`; every queue, pending table, connection table, and receive buffer must enforce a named upper bound and explicit backpressure (e.g., returning `DM_BUSY`); no `O(n²)` hot paths.
5. **Single Shared Module Timer Rule**: Multi-instance modules (such as `dm_gather` and the pending outbound request table) must never allocate a per-instance `dm_timer_st` / `uv_timer_t`. Maintain **one module-level shared timer + intrusive wait list** on `dm_default_loop()` (stopped when idle for 0 wakeups). This avoids 152 B/instance bloat and keeps instance `destroy` purely synchronous (eliminating per-instance async `dm_close` races and UAF).

---

## 9. Automated Quality Triad (22 Static Gates + `-Werror` + `.clang-tidy`) & Blind Review Discipline

1. **Strict Compiler Warnings (On by Default)**: All own targets (`dm`/`dm_static`/`dm_plug`/`dm_plug_static`/`dm_plug_full`/`dm_plug_full_static`/`cmddm`/`dm_main`, own tests `test_{dmlib,link,plug,mod,cmddm}`, and demo dynamic modules `mod_demo_*`) compile with `-Wall -Wextra -Werror` (MSVC `/W4 /WX`); vendored `libuv`, `mbedtls`, and `dm-uvtest` remain isolated untouched.
2. **Deep Static Analysis (`python3 build.py lint`)**: Root `.clang-tidy` (which also drives VS Code `clangd` live diagnostics) is tailored for pure C11: enables `clang-analyzer-*` (minus C++ & Annex K noise), `bugprone-*` (minus `easily-swappable-parameters`), `cert-*` (minus `err33-c`), `readability-{isolate-declaration,braces-around-statements,misleading-indentation}`, `misc-redundant-expression`, with `WarningsAsErrors: '*'`, scanning only own code and headers.
3. **22 Static Gates (`python3 build.py check`)**:

| Gate ID | Scope | Core Requirement |
| :--- | :--- | :--- |
| `T-BLD-03` | `public/core/dm/` | Forbids upper-layer business terms (keeps core generic and pure) |
| `T-BLD-05` | All handwritten `.c`/`.h` | Zero `clang-format` diff (exempts auto-generated `adapter.h`/`adapter.c` and third-party `libuv`/`mbedtls`/`dm-uvtest`) |
| `T-BLD-06` | `public/core/dm/` | Non-`inline` `static` functions must use the `dm__` prefix |
| `T-BLD-07` | `public/core/dm/` | Core library must not include `plug/`, `src/`, `plug.h`, `plug_client.h`, or `cmddm.h` |
| `T-BLD-08` | All own `.c`/`.h` | Uniform LF line endings, no CR/CRLF, no UTF-8 BOM |
| `T-BLD-09` | All handwritten `.c`/`.h` | Standard top Doxygen banner (`/**` + `***` + `@file` + `@brief`, placed before `#ifndef`) |
| `T-BLD-10` | All public headers | C++20 hygiene check (`-std=c++20 -Wall -Wextra -Werror -fsyntax-only` with STL, `in`/`out`/`io`, and `DM_LOG_INFO`) |
| `T-BLD-11` | `public/`, `src/` production code | Forbids test files, test headers, or test-only macros (`DM_TEST` / `UNIT_TEST`) in production trees |
| `T-LOG-16` | `dm/`, `src/` | Forbids bare `printf` / `puts` / `fprintf(stdout)` (logs use `DM_LOG_*`; diagnostics/asserts write to `stderr`) |
| `T-RULE-01` | `dm/`, `plug/`, `src/` | Handwritten `.c` files ≤ 2200 lines |
| `T-RULE-02` | `src/`, `public/ext/*/src/` | OS platform macros (`_WIN32`/`__APPLE__`/`__linux__`) allowed only in `src/plat/` and `public/ext/*/src/plat/` |
| `T-RULE-03` | `dm/`, `plug/`, `src/` | Forbids unsafe C string functions, `\| 0x20`, and bare `+= snprintf` |
| `T-RULE-04` | `src/` | Forbids raw `malloc`/`calloc`/`realloc`/`strdup`/`free` (must use `dm_*`) |
| `T-RULE-05` | `dm/`, `plug/`, `src/` | Function body ≤ 150 lines |
| `T-RULE-06` | Public headers, `plug/`, `src/` | Forbids `<uv.h>`/`uv_*` leaks (single-file whitelist `plug_client.c`); forbids `<mbedtls/*>`/`mbedtls_*`/`psa_*` leaks repo-wide (whitelisted only for `proto/tls.c`, `plug_client.c`, & `ext/crypto/src/crypto.c`); forbids 13 OS header families in `dm/include/` |
| `T-RULE-07` | `dm/`, `plug/`, `src/` | Non-`static` global variables must use the `g_` prefix |
| `T-RULE-08` | All public headers | Every parameter in public function declarations must be annotated with `dm_in` / `dm_out` / `dm_io` |
| `T-RULE-09` | `dm/`, `plug/`, `src/` | Control-flow nesting depth ≤ 4 levels |
| `T-RULE-10` | `dm/`, `plug/`, `src/` | Mandatory `{}` braces on all `if` / `for` / `while` / `else` statements |
| `T-RULE-11` | `dm/include/`, `plug/`, `src/` headers | ≤ 5 parameters per function declaration (pack extras into `const xxx_st *`) |
| `T-RULE-12` | `dm/`, `plug/`, `src/` | Handwritten `typedef` suffixes: `struct` `_st` (opaque forward `_t`/`_h`/`_st`), `enum` `_et`, `union` `_ut`, function pointers `_cb`/`_fn`/`_func` |
| `T-LAYER-01` | All 5 layers & public headers | Enforces 5-layer dependency matrix, `link/proto/` orthogonality, zero-`libdm` `public/plug/`, `dm_link_dispatch` non-export, and scenario sibling isolation (107 adversarial self-tests including `public/ext/` 3-way isolation and `T-RULE-02`) |

### One-Shot Verification Commands (Run Before Every Delivery)

```sh
# 0) Primary end-to-end verification (check 22 gates -> dmcmd debug all -> lint -> dmcmd test)
python3 build.py verify

# 1) Individual checks: 22 static gates / layer gate / adversarial self-tests
python3 build.py check
python3 test/bld/check_bld.py --layer
python3 test/bld/check_bld.py --self-test

# 2) Deep clang-tidy static analysis only (all own handwritten .c files)
python3 build.py lint

# 3) Release strict-warning full build (with cmddm) & CTest suite
python3 build.py dmcmd release all && python3 build.py dmcmd test
```

### Independent Blind-Review Discipline
- After completing major features or core refactors, self-check and run full `python3 build.py verify` + Release CTest + Sanitizers (UBSan/ASan/TSan), then invoke an **independent uninvolved AI reviewer for a cold blind audit** (capped at 2 rounds) and confirm 0 P0 / 0 P1 defects remain before committing.
- **Evidence-First Severity Rule for P0/P1**: Any P0/P1 (high/medium severity) finding raised in review must include a minimal reproducible PoC, compiler/sanitizer output, or exact `file:line` evidence; unverified speculative concerns must be labeled `[unverified hypothesis]` to prevent churn.
