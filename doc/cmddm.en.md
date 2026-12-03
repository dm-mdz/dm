# `cmddm` Command-Line Operations Manual

> **Language**: [中文](cmddm.md) | **English**

`cmddm` is the standalone pure-client control CLI for the DM framework (zero `libdm` dependency; links only `libdm_plug_full_static`). It connects to a running `dm_main` daemon over **TCP / UDP / IPC / TLS (including mutual mTLS)** and supports both **single-command execution** and an **interactive REPL (`dm> `)**.

---

## 1. Synopsis

```text
cmddm [global options] [--] [subcommand [args...]]
```

- **Without subcommand**: connects and enters the interactive REPL `dm> ` (up to 4096 bytes and 32 whitespace-delimited tokens per line). Enter `exit`, `quit`, or `EOF` to disconnect and exit.
- **With subcommand**: connects, executes a single command, formats the response, disconnects, and exits immediately — ideal for shell and automation scripts.
- **Offline help**: `cmddm -h`, `cmddm --help`, `cmddm help`, or `cmddm ?` prints usage and exits with code `0` without requiring a running `dm_main`.

---

## 2. Global Connection Options

| Option | Argument | Default | Description |
| :--- | :--- | :--- | :--- |
| `--proto` | `tcp \| udp \| ipc \| tls` | `tcp` | Transport protocol (`TCP=1 / UDP=2 / IPC=3 / TLS=5`) |
| `--host` | `<ip \| path>` | `127.0.0.1` | Target IP (`tcp/udp/tls`) or local socket / named pipe path (**required** for `ipc`; omitting exits with code `2`) |
| `--port` | `1..65535` | `37373` | Target port (`tcp/udp/tls`; ignored for `ipc`) |
| `--timeout` | `1..600000` | `5000` | Connect and per-request timeout in milliseconds (max 10 minutes) |
| `--ca` | `<ca.pem>` | none | Trusted CA certificate PEM path (required for `tls` verification; fail-closed unless `--insecure` is set) |
| `--cert` | `<client.pem>` | none | Client certificate PEM path (required together with `--key` for mutual mTLS) |
| `--key` | `<client.key>` | none | Client private key PEM path (required together with `--cert` for mutual mTLS) |
| `--sni` | `<hostname>` | none | Expected server SNI hostname (max 253 bytes) |
| `--insecure` | none | off | Skip server certificate verification (**local self-signed dev testing only — never use in production**) |
| `-h`, `--help` | none | — | Print full usage and subcommand list, then exit `0` |
| `--` | none | — | Explicitly end global option parsing; all following arguments are treated as the subcommand |

---

## 3. Subcommand Reference

### 3.1 Basic Inspection & Connectivity

| Subcommand (Alias) | Usage | System OpID | Description |
| :--- | :--- | :--- | :--- |
| `help` (`?`) | `help` | Local | Print all built-in subcommands |
| `echo` | `echo <text>` | `DM_SYS_OP_ECHO (0x00F1)` | Send joined text as a TLV payload to `dm_main` and echo it back for liveness checks |
| `version` | `version` | `DM_SYS_OP_STAT (0x00F2)` | Query `dm_main` and vendored `libuv` version (`dm <ver> (libuv <uv_ver>)`) |
| `stat` | `stat` | `DM_SYS_OP_STAT (0x00F2)` | Query read-only link statistics (version, current/total connections, rx/tx frames & bytes, wire/pending/backpressure counters) |
| `mem` | `mem` | `DM_SYS_OP_MEM (0x00F3)` | Query SLUB allocator live blocks, live bytes, total allocations per tag, and `bad_frees` |

**Example `stat` output**:
```text
version      : dm 0.1.0-dev (libuv 1.52.2-dev)
conns        : cur=1 total=4
rx           : frames=12 bytes=384
tx           : frames=11 bytes=640
errors       : wire=0 pending=0 backpress=0
```

**Example `mem` output**:
```text
mem bad_frees=0
  [  1 DM_DEFAULT    ] live=0 (0 B) total=12
  [200 LINK_CONN     ] live=1 (304 B) total=4
  [300 SERVICE_GATHER] live=0 (0 B) total=0
  [301 MOD           ] live=0 (0 B) total=0
```

### 3.2 Dynamic Log Level Control

| Subcommand | Usage | System OpID | Description |
| :--- | :--- | :--- | :--- |
| `log-level` | `log-level [0..4 \| debug\|info\|warn\|error\|none]` | `DM_SYS_OP_LOG (0x00F4)` | Without argument: query current global log level. With argument: switch dynamically (`0=DEBUG`, `1=INFO`, `2=WARN`, `3=ERROR`, `4=NONE`) |

### 3.3 Dynamic Business Module Hot-Reload (Zero-Disconnect)

All 4 actions use `DM_SYS_OP_MOD (0x00F6)` distinguished by the 16B header `u16SubOp`:

| Subcommand | Usage | `u16SubOp` | Description |
| :--- | :--- | :---: | :--- |
| `mod-list` | `mod-list` | `1 (LIST)` | List loaded modules (name, version, route `owner`, `inflight` tasks, state `ACTIVE` / `DRAINING`) |
| `mod-load` | `mod-load <path>` | `2 (LOAD)` | Load a business shared library (`.dylib` / `.so` / `.dll`): isolated staging copy -> ABI check -> atomic route registration |
| `mod-reload` | `mod-reload <name> <path>` | `3 (RELOAD)` | **Zero-disconnect hot replacement**: new version takes over new traffic while old version enters `DRAINING` and auto-unloads when in-flight count reaches 0; automatically rolls back if new `pfInit` fails |
| `mod-unload` | `mod-unload <name>` | `4 (UNLOAD)` | Detach routes to stop new traffic, wait for in-flight tasks to drain to 0, then execute `pfFini` + `dlclose` |

**Example `mod-list` output**:
```text
  order            ver=2.0.0      owner=2 inflight=0 state=ACTIVE
```

### 3.4 Graceful Shutdown & Cold-Upgrade Restart

| Subcommand | Usage | System OpID | Description |
| :--- | :--- | :--- | :--- |
| `shutdown` | `shutdown --yes [--restart] [--drain-ms N]` | `DM_SYS_OP_SHUTDOWN (0x00F5)` | Trigger `dm_main` Graceful Drain shutdown:<br>• **`--yes`** (required safety confirmation; missing exits `2`)<br>• **`--restart`** (optional: exit with cold-upgrade code **`75`** after draining instead of **`0`**)<br>• **`--drain-ms N`** (optional: max drain wait in ms, range `0..600000`, default `5000`) |

### 3.5 Raw Request Debugging & Session Control

| Subcommand (Alias) | Usage | Description |
| :--- | :--- | :--- |
| `req` (`request`) | `req <op_id> [text]` | Send a raw payload to business `op_id` (decimal `1..65535` or hex `0x1001`) and print `status=<n> len=<n> [body=...]` |
| `exit` / `quit` | `exit` / `quit` | Interactive mode only: close connection and exit `0` |

---

## 4. Exit Codes (Automation Contract)

### `cmddm` Exit Codes
| Code | Meaning | Typical Cases |
| :---: | :--- | :--- |
| `0` | Success | Command succeeded, `--help`/`help` displayed, or clean REPL exit |
| `1` | Transport or remote error | Cannot connect to `dm_main`, TLS verification failed, timeout, or non-zero business status from `dm_main` |
| `2` | Local CLI argument error | Unknown option, out-of-range port/timeout/level, `--proto ipc` missing `--host`, or `shutdown` missing `--yes` |

### `dm_main` Cold-Upgrade Exit Codes
| Code | Constant | Meaning |
| :---: | :--- | :--- |
| `0` | `DM_SUCCESS` | Normal signal shutdown or `cmddm shutdown --yes` |
| `75` | `DM_EXIT_RESTART` | Cold-upgrade restart triggered by `cmddm shutdown --yes --restart` (for `systemd` `RestartForceExitStatus=75`, `launchd`, or supervisor wrapper scripts) |

---

## 5. `dm_main` Companion Environment Variables

By default, `dm_main` listens on loopback TCP + UDP `37373` (if `::1` is unavailable, it logs a warning without blocking IPv4):

| Variable | Default | Description |
| :--- | :--- | :--- |
| `DM_LISTEN_PORT` | `37373` | Override default loopback TCP + UDP port (set `0` to disable default TCP/UDP) |
| `DM_IPC_PATH` | disabled | Local socket / named pipe path to enable `IPC(3)` listener (`chmod 0600` on POSIX) |
| `DM_TLS_PORT` | disabled | Port to enable `TLS(5)` listener (requires `DM_TLS_CERT` and `DM_TLS_KEY`) |
| `DM_TLS_CERT` | disabled | Server certificate PEM path |
| `DM_TLS_KEY` | disabled | Server private key PEM path |
| `DM_TLS_CA` | disabled | Trusted CA PEM path for verifying client certificates (required when `DM_TLS_VERIFY=1`) |
| `DM_TLS_VERIFY` | `0` | Set to `1` to enforce mutual mTLS (refuses to start if `DM_TLS_CA` is missing — fail-closed) |

---

## 6. Common Examples

```sh
# 1. Local TCP liveness and health inspection
./build/bin/cmddm echo hello dm
./build/bin/cmddm stat
./build/bin/cmddm mem
./build/bin/cmddm log-level debug

# 2. Interactive operations console
./build/bin/cmddm --host 127.0.0.1 --port 37373

# 3. Connect over local IPC (Unix Domain Socket / Windows Named Pipe)
./build/bin/cmddm --proto ipc --host /tmp/dm.sock version

# 4. Single request over UDP
./build/bin/cmddm --proto udp --host 127.0.0.1 --port 37373 echo ping

# 5. Encrypted connection with mutual mTLS
./build/bin/cmddm --proto tls --host 127.0.0.1 --port 37443 \
  --ca /path/to/ca.pem --cert /path/to/client.pem --key /path/to/client.key \
  --sni dm.local stat

# 6. Zero-disconnect hot-load, hot-reload, and hot-unload of dynamic modules
./build/bin/cmddm mod-load /path/to/libmod_order_v1.so
./build/bin/cmddm req 0x2101 ping
./build/bin/cmddm mod-reload order /path/to/libmod_order_v2.so
./build/bin/cmddm mod-list
./build/bin/cmddm mod-unload order

# 7. Graceful drain shutdown and cold-upgrade restart
./build/bin/cmddm shutdown --yes --drain-ms 5000
./build/bin/cmddm shutdown --yes --restart --drain-ms 5000
```

---

## 7. Security Notes

1. Always use `--proto tls` with `--ca` (mutual mTLS recommended) over untrusted networks; **never use `--insecure` in production**.
2. `mod-load` / `mod-reload` loads native shared libraries into `dm_main`; restrict management endpoints strictly to loopback, `0600` IPC sockets, or mutual mTLS.
3. On POSIX platforms, `cmddm` ignores `SIGPIPE` on startup so peer disconnects cleanly yield exit code `1` instead of terminating by signal.
