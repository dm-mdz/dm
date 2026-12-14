# dm

> [简体中文](README.md) | **English** | [Coding & Architecture Standard](CODING_STANDARD.en.md) | [CLI Manual](doc/cmddm.en.md)

A minimal, high-performance, cross-platform (macOS / Linux / Windows) C11 service framework. The core library `dm` isolates unmodified [libuv](public/core/libuv) and [mbedTLS v3.6.8](public/core/mbedtls) submodules behind a strict five-layer architecture:
**adapter** / **infra** (`mem`/`log`/`tlv`/`hash`/`list`/`rbtree`/`frame`/`flock`/`sha256`/`fs_util`) / **service** (`gather`) / **link** (`TCP`/`UDP`/`IPC`/`TLS 1.2+1.3 mTLS`) / **scenario** (built-in pure-TLV system scene + `dm_mod` dynamic hot-reload).

## Layout

```text
public/                         CMake source root (build entry)
  CMakeLists.txt                top-level build file (8 DM_ENABLE_* core trim + 5 DM_EXT_* extensions + DM_BUILD_PLUG/CMDDM)
  core/
    mbedtls/                    vendored mbedTLS v3.6.8 submodule (unmodified; TLS 1.2/1.3 & mTLS)
    mbedtls_user_config.h       minimal mbedTLS user config (disables SELF_TEST, enables POSIX threading)
    libuv/                      vendored libuv submodule (unmodified, built in place)
    dm/                         core library: shared `dm` + static `dm_static`
      include/
        dm.h                    main entry (errno map, allocator proxy, dm_main)
        dm/adapter.h            auto-generated adapter: 319 dm_* pass-throughs
        dm/frame.h              16B extensible multiplexed frame header (REQ / RESP / NOTIFY)
        dm/tlv.h                zero-dep bounded TLV codec; type/list/hash/rbtree/mem/log/flock/sha256/fs_util/errno/version alongside
        dm/sys_proto.h          zero-dep 6 built-in system opcodes & TLV tags (shared by dm & cmddm)
        dm/gather.h             generic N:1 result gatherer (ONCE/WINDOW, single shared timer)
        dm/link.h               protocol-agnostic full-duplex link API (listen/dial/request/response/notify/publish)
        dm/link_tls.h           isolated TLS 1.2/1.3 & mTLS config header (0 mbedtls leaks)
        dm/mod.h                dynamic business module hot-load / hot-reload / hot-unload API
      src/
        dm.c                    top-level static wiring, env-configured listeners & Graceful Drain (exit 0/75)
        mod.c                   top-level dynamic loader (staging copy + ABI check + atomic route tx + drain unload)
        adapter/                auto-generated adapter implementation (adapter.c)
        infra/                  mem.c (8-class SLUB + live tag ledger), log.c, rbtree.c, flock.c, sha256.c, fs_util.c
        service/                framework common services: gather.c (0 <dm/link.h> dependency)
        link/                   protocol-agnostic core link.c + orthogonal proto plugins proto/{stream.h,tcp.c,udp.c,ipc.c,tls.c}
        scenario/               built-in system scene: sys_scene.c (ECHO / STAT / MEM / LOG / SHUTDOWN / MOD)
  ext/                          optional extensions (all default OFF, 0 core dependency; gated by DM_EXT_HTTP/SQLITE/JSON/CRYPTO/PROC)
    proto_http/                 HTTP/1.1 + WebSocket + SSE transport extension (vendored llhttp)
    db_sqlite/                  SQLite WAL single-writer + migrations extension (vendored sqlite3)
    json/                       JSON AST + RFC 6901 + sensitive zeroization (vendored yyjson)
    crypto/                     CSPRNG + HKDF + AES-GCM + Ed25519/X25519 (vendored monocypher + mbedcrypto)
    proc_ext/                   isolated process-tree runner + cross-platform PTY/ConPTY (plat/{posix,win}/ isolated)
  plug/                         external plugin deliverables (0 libdm dependency; gated by DM_BUILD_PLUG)
    dm_plug/
      include/plug.h            Tier A (libdm_plug): pure-libc zero-dep protocol engine for custom event loops
      include/plug_client.h     Tier B (libdm_plug_full): opaque 0-leak client (TCP/UDP/IPC/TLS + single/bg thread)
    cmddm/                      pure-client control CLI (links only dm_plug_full_static; gated by DM_BUILD_CMDDM)
src/                            daemon deliverable dm_main (links shared libdm for dynamic hot-reload)
  main.c                        forwards to dm_main(); app code extends src/service/ and src/scenario/
test/                           modular test suite (CTest auto-discovery)
  dmlib/                        infra + gather tests (list / hash / rbtree / mem / tlv / log / gather / flock / sha256 / fs_util)
  link/                         full-stack link tests (16B framing / route tx / TCP / UDP / IPC / TLS mTLS / sys_scene)
  plug/                         dual-tier dm_plug tests (Tier A + Tier B 4 protocols, bg concurrency, notify & reverse REQ)
  mod/                          shared-libdm dynamic hot-load / in-flight draining reload / atomic rollback tests
  cmddm/                        real dual-process E2E (spawns dm_main + runs cmddm over TCP/UDP/IPC/mTLS, 0-disconnect reload & exit 75)
  bld/                          22-rule static coding & 5-layer dependency gate (check_bld.py, 107 adversarial self-tests)
  dm-uvtest/                    selected libuv tests adapted to dm_*
build.py                        single cross-platform build & verification entry (Python 3)
CODING_STANDARD.md              C11 coding & 5-layer architecture standard
```

## Key Capabilities

1. **16B Extensible Multiplexed Framing + 4 Orthogonal Transport Plugins**:
   - `dm/frame.h` defines a 16-byte big-endian header (`magic 0xD44D`, `ver:4|hlen:4`, `type:3|flag:5`, 8B union metadata, `u32Len`) supporting full-duplex `REQ(1)` / `RESP(2)` / `NOTIFY(3)` multiplexing on one connection, forward-compatible `hlen*4` header skip, and strict rejection of unsupported flags.
   - `src/link/proto/` implements 4 independent orthogonal transport plugins — **`TCP(1)` / `UDP(2)` / `IPC(3)` / `TLS(5)`** (TLS 1.2/1.3, 1-way & mutual mTLS, 5s anti-Slowloris handshake timeout, live hot cert reload with 0 UAF, key zeroization). `dm_link` is symmetric peer-to-peer (`listen` + `dial`) with cross-protocol 1:N `dm_link_publish`.
2. **Generic `dm_gather` Fan-in Service**:
   - Lives in Layer 3 `src/service/gather.c` with 0 `<dm/link.h>` dependency; uses 1 shared module timer (0 idle wakeups), supports `DM_GATHER_ONCE`, `DM_GATHER_WINDOW`, `bDedupByKey`, and re-entry-safe synchronous `dm_gather_destroy`.
3. **Dual-Tier `dm_plug` + Pure-Client `cmddm` (Zero `libdm` Dependency)**:
   - **Tier A (`libdm_plug`)**: pure `libc` + `dm/{type,frame}.h` full-duplex protocol state machine;
   - **Tier B (`libdm_plug_full`)**: opaque `dm_plug_client_t` with 0 `<uv.h>` / 0 `<mbedtls/*>` / 0 `libdm` leaks, supporting `TCP/UDP/IPC/TLS`, `bBgThread=0` (single-thread 0-lock), and `bBgThread=1` (1 background IO thread enabling multi-threaded concurrent sync requests, live notifications, and reverse requests);
   - **`cmddm`**: standalone pure-client control CLI (REPL + single-shot) supporting `echo`, `version`, `stat`, `mem`, `log-level`, `mod-list/load/reload/unload`, `req`, and `shutdown --yes [--restart] [--drain-ms N]` with exit codes `0` (ok), `1` (runtime/transport error), `2` (argument error).
4. **Cold & Hot Upgrades**:
   - **Cold Upgrade (Graceful Drain)**: on `SIGINT`/`SIGTERM` or `cmddm shutdown --yes [--restart]`, `dm_main` enters an idempotent `RUNNING -> DRAINING -> STOPPED` state machine, immediately stops accepting new connections/requests, drains all in-flight tasks, performs reverse teardown, and exits with `0` or `75` (`DM_EXIT_RESTART`).
   - **Hot Upgrade (`dm_mod`)**: dynamic business libraries and `dm_main` link the same shared `libdm`; reloads copy to a staging file, validate ABI, swap routes atomically (rolling back cleanly on `pfInit` failure), and wait for the old owner's in-flight count to reach zero before calling `pfFini` + `dm_dlclose` — **with zero client disconnections**.

## Quick Start

### Build & Verify

```sh
python3 build.py hooks                     # enable .githooks (build+lint+check gate stamp & waiver workflow)
python3 build.py verify                    # full pipeline: 22 static gates -> Debug all (-Werror) -> clang-tidy -> CTest
python3 build.py check                     # 22 static gates (formatting, C++20 header hygiene, 5-layer isolation)
python3 test/bld/check_bld.py --self-test  # 107 adversarial gate self-tests
python3 build.py dmcmd release all && python3 build.py dmcmd test   # Release build & full CTest
# 8 core trim switches (all default ON): DM_ENABLE_PROTO_{TCP,UDP,IPC}, DM_ENABLE_TLS, DM_ENABLE_MOD, DM_ENABLE_SYS_SCENE, DM_ENABLE_GATHER, DM_ENABLE_FS_TOOLS
CMAKE_ARGS="-DDM_ENABLE_TLS=OFF" python3 build.py debug all         # trim core modules as needed
# 5 optional extension switches (all default OFF): DM_EXT_HTTP, DM_EXT_SQLITE, DM_EXT_JSON, DM_EXT_CRYPTO, DM_EXT_PROC
CMAKE_ARGS="-DDM_EXT_HTTP=ON -DDM_EXT_SQLITE=ON -DDM_EXT_JSON=ON -DDM_EXT_CRYPTO=ON -DDM_EXT_PROC=ON" python3 build.py dmcmd debug all
```

### Dual-Process Try-Out (`dm_main` + `cmddm`)

```sh
# Terminal 1: start daemon (default TCP+UDP loopback:37373; configurable via DM_LISTEN_PORT / DM_IPC_PATH / DM_TLS_*)
./build/bin/dm_main

# Terminal 2: inspect, hot-reload modules, or trigger graceful cold restart via cmddm
./build/bin/cmddm --proto tcp --port 37373 stat
./build/bin/cmddm --proto tcp --port 37373 mem
./build/bin/cmddm --proto tcp --port 37373 mod-list
./build/bin/cmddm --proto tcp --port 37373 mod-load ./build/test/mod/libmod_demo_v1.dylib
./build/bin/cmddm --proto tcp --port 37373 mod-reload demo ./build/test/mod/libmod_demo_v2.dylib
./build/bin/cmddm --proto tcp --port 37373 shutdown --yes --restart   # dm_main drains and exits with code 75
```

## Documentation & License

- **CLI Manual (`cmddm`)**: [doc/cmddm.en.md](doc/cmddm.en.md) ([中文](doc/cmddm.md))
- **Coding & Architecture Standard**: [CODING_STANDARD.en.md](CODING_STANDARD.en.md) ([中文](CODING_STANDARD.md))
- **Plugin SDK & CLI Docs**: [public/plug/README.en.md](public/plug/README.en.md) ([中文](public/plug/README.md))
- **libuv Adapter Guide**: [public/dm_libuv_guide.en.md](public/dm_libuv_guide.en.md) ([中文](public/dm_libuv_guide.md))
- **License**: [Apache License 2.0](LICENSE) (third-party attributions in [NOTICE](NOTICE); security policy in [SECURITY.md](SECURITY.md))
- **Unmodified Third-Party Submodules**: `public/core/libuv/` (MIT) and `public/core/mbedtls/` (Apache-2.0) are compiled in place with zero upstream modifications. After a `libuv` upgrade, run `node tools/gen_dm_adapters.js` (normal builds require no Node).
- **Hygiene & Gates**: UTF-8 (no BOM) + LF line endings throughout; all own targets build with `-Wall -Wextra -Werror` and `.clang-tidy` (`WarningsAsErrors: '*'`), and all public headers pass `-std=c++20 -Wall -Wextra -Werror`.
