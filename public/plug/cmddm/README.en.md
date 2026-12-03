# cmddm — Standalone DM Operations Control CLI

> **Language**: [中文](README.md) | **English**

`cmddm` is the **standalone pure-client command-line terminal** for controlling a running DM daemon (`dm_main`). It never hosts a server listener and never links `libdm` (links only `dm_plug_full_static`).

```text
public/plug/cmddm/
  CMakeLists.txt      # Links dm_plug_full_static only (0 libdm dependency)
  src/cmd.c           # Quote-aware tokenizer, TLV codec, and local/remote command dispatch
  src/cmddm_main.c    # CLI argument parser, single-shot execution, and interactive REPL
```

## Key Capabilities

- **4 Transports**: connects to local or remote `dm_main` via `--proto tcp|udp|ipc|tls`; TLS supports CA verification, SNI, and mutual mTLS (`--ca` / `--cert` / `--key` / `--sni` / `--insecure`).
- **Dual Modes**:
  - **Single-shot mode**: pass a subcommand directly for shell scripting and automation with structured exit codes (`0` / `1` / `2`).
  - **Interactive REPL**: omit the subcommand to enter the interactive `dm> ` console.
- **Full System Control**: liveness and diagnostics (`echo`, `version`, `stat`, `mem`), dynamic log level (`log-level`), zero-disconnect dynamic module hot-reload (`mod-list`, `mod-load`, `mod-reload`, `mod-unload`), raw request debugging (`req`), and graceful cold-upgrade drain (`shutdown --yes [--restart]`).

## Build & Quick Examples

```bash
# Build cmddm (disabled by default; enable via DM_BUILD_CMDDM)
python3 build.py all dmcmd
# or
cmake -B build -DDM_BUILD_CMDDM=ON && cmake --build build --target cmddm

# Single-shot commands over default local TCP 127.0.0.1:37373
./build/bin/cmddm stat
./build/bin/cmddm mod-list
./build/bin/cmddm log-level 3

# Interactive REPL over local IPC socket
./build/bin/cmddm --proto ipc --host /tmp/dm_sys.sock

# Zero-disconnect hot-reload over mutual mTLS
./build/bin/cmddm --proto tls --host 127.0.0.1 --port 37443 \
  --ca ca.pem --cert cli.pem --key cli.key --sni dm.local \
  mod-reload mod_biz /opt/dm/mods/libmod_biz_v2.so
```

## Full Manual

For all global options, subcommands, exit codes, environment variables, and security notes, see:

- [doc/cmddm.en.md](../../doc/cmddm.en.md)
