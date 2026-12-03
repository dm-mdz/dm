# plug — External Plugin Client Libraries & Standalone CLI

> **Language**: [中文](README.md) | **English**

`public/plug/` contains the **external client-side deliverables** of DM. The entire directory is strictly isolated from the core library (**zero `libdm` link dependency**) and communicates with a running `dm_main` through zero-dependency contract headers: `<dm/frame.h>`, `<dm/tlv.h>`, and `<dm/sys_proto.h>`.

```text
public/plug/
  dm_plug/                      # Dual-tier plugin client library (0 libdm dependency)
    include/plug.h              #   Tier A: pure-libc full-duplex protocol engine (16B multiplexed frame)
    include/plug_client.h       #   Tier B: 4-proto client API (opaque pointer, 0 uv/mbedtls leaks)
    src/plug.c                  #   Tier A impl: 16B framing, 64-slot O(1) gen table, 3-way dispatch
    src/plug_client.c           #   Tier B impl: libuv + optional mbedTLS, single / bg IO thread
  cmddm/                        # Standalone operations CLI (pure client, links dm_plug_full_static)
    src/cmd.c                   #   Tokenizer, TLV codec, and local/remote command dispatcher
    src/cmddm_main.c            #   CLI entrypoint (single-shot command / interactive REPL)
```

## Components & Positioning

| Component | Targets | Dependencies | Typical Use Case |
| --- | --- | --- | --- |
| **dm_plug** (Tier A) | `libdm_plug` (shared/static) | `libc` only | Host already owns an event loop / network stack (Qt, Asio, Node, embedded) |
| **dm_plug_full** (Tier B) | `libdm_plug_full` (shared/static) | `dm_plug` + `libuv` + optional `mbedTLS` | External C/C++ apps connecting directly over TCP / UDP / IPC / TLS |
| **cmddm** | `cmddm` executable | `dm_plug_full_static` (0 `libdm`) | Operations & debugging CLI: stats, log level, hot-reload, graceful drain |

## Build

Controlled by top-level `public/CMakeLists.txt`:

```bash
cmake -B build -DDM_BUILD_PLUG=ON -DDM_BUILD_CMDDM=ON
cmake --build build
```

Or via the repository build script:

```bash
python3 build.py all dmcmd
```

Artifacts are written to `build/bin/` and `build/lib/`:
- `libdm_plug.{so,dylib,dll}` / `libdm_plug.{a,lib}`
- `libdm_plug_full.{so,dylib,dll}` / `libdm_plug_full.{a,lib}`
- `cmddm` (built when `-DDM_BUILD_CMDDM=ON`)

## Further Reading

- Tier A / Tier B integration guide and wire protocol: [dm_plug/README.en.md](dm_plug/README.en.md)
- `cmddm` overview and quick start: [cmddm/README.en.md](cmddm/README.en.md)
- Complete `cmddm` CLI manual: [../../doc/cmddm.en.md](../../doc/cmddm.en.md)
