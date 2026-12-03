# `cmddm` 命令行运维手册

> **Language**: **中文** | [English](cmddm.en.md)

`cmddm` 是 DM 框架的独立纯客户端控制终端（零 `libdm` 依赖，链接 `libdm_plug_full_static`），支持通过 **TCP / UDP / IPC / TLS（含双向 mTLS）** 四种协议连接运行中的 `dm_main` 进程，提供**单条脚本执行**与**交互式 REPL（`dm> `）**两种工作模式。

---

## 1. 语法总览

```text
cmddm [全局选项] [--] [子命令 [参数...]]
```

- **不带子命令**：建立连接后进入交互式终端 `dm> `，逐行执行命令（单行最多 4096 字节、32 个空白分隔词元），输入 `exit` / `quit` 或 `EOF` 断开退出。
- **带子命令**：建立连接后执行单条命令、排版输出结果并立即断开退出，适合 Shell / 自动化运维脚本集成。
- **本地帮助免连网**：执行 `cmddm -h`、`cmddm --help`、`cmddm help` 或 `cmddm ?` 时直接打印帮助并以退出码 `0` 退出，无需运行中的 `dm_main`。

---

## 2. 全局连接选项

| 选项 | 参数格式 | 默认值 | 说明 |
| :--- | :--- | :--- | :--- |
| `--proto` | `tcp \| udp \| ipc \| tls` | `tcp` | 传输协议（对应扁平协议号 `TCP=1 / UDP=2 / IPC=3 / TLS=5`） |
| `--host` | `<ip \| path>` | `127.0.0.1` | 目标主机 IP（`tcp/udp/tls`）或本地套接字/命名管道路径（`ipc` **必填**，省略将报参数错退出码 `2`） |
| `--port` | `1..65535` | `37373` | 目标端口（`tcp/udp/tls` 有效；`ipc` 自动忽略） |
| `--timeout` | `1..600000` | `5000` | 单次建连与请求超时时间（毫秒，上限 10 分钟） |
| `--ca` | `<ca.pem>` | 无 | 可信 CA 证书 PEM 路径（`tls` 校验证书时必填，未设 `--insecure` 时强制 Fail-Closed 校验证书） |
| `--cert` | `<client.pem>` | 无 | 客户端证书 PEM 路径（双向 mTLS 时与 `--key` 成对必填） |
| `--key` | `<client.key>` | 无 | 客户端私钥 PEM 路径（双向 mTLS 时与 `--cert` 成对必填） |
| `--sni` | `<hostname>` | 无 | 期望的服务端 SNI 域名（长度上限 253 字节） |
| `--insecure` | 无参数 | 关闭 | 跳过服务端证书校验（**仅限本地开发自签测试，严禁用于生产环境**） |
| `-h`, `--help` | 无参数 | — | 打印完整用法与子命令清单并退出 `0` |
| `--` | 无参数 | — | 显式结束全局选项解析，其后参数均视为子命令 |

---

## 3. 子命令参考

### 3.1 基础查询与连通性

| 子命令（别名） | 用法 | 底层系统操作号 | 说明 |
| :--- | :--- | :--- | :--- |
| `help`（`?`） | `help` | 本地执行 | 打印全部内置子命令列表 |
| `echo` | `echo <text>` | `DM_SYS_OP_ECHO (0x00F1)` | 将拼接文本经 TLV 载荷发送至 `dm_main` 并原样回显，用于连通性与链路探活 |
| `version` | `version` | `DM_SYS_OP_STAT (0x00F2)` | 查询并输出 `dm_main` 与内置 `libuv` 版本号（格式：`dm <ver> (libuv <uv_ver>)`） |
| `stat` | `stat` | `DM_SYS_OP_STAT (0x00F2)` | 查询通信层只读运行统计（版本、当前/累计连接数、收发帧数/字节数、协议错/在途数/背压数） |
| `mem` | `mem` | `DM_SYS_OP_MEM (0x00F3)` | 查询 SLUB 内存分配器各业务标签（Tag）的实时存活块数、存活字节数、累计分配次数及 `bad_frees` |

**`stat` 输出样例**：
```text
version      : dm 0.1.0-dev (libuv 1.52.2-dev)
conns        : cur=1 total=4
rx           : frames=12 bytes=384
tx           : frames=11 bytes=640
errors       : wire=0 pending=0 backpress=0
```

**`mem` 输出样例**：
```text
mem bad_frees=0
  [  1 DM_DEFAULT    ] live=0 (0 B) total=12
  [200 LINK_CONN     ] live=1 (304 B) total=4
  [300 SERVICE_GATHER] live=0 (0 B) total=0
  [301 MOD           ] live=0 (0 B) total=0
```

### 3.2 动态日志控制

| 子命令 | 用法 | 底层系统操作号 | 说明 |
| :--- | :--- | :--- | :--- |
| `log-level` | `log-level [0..4 \| debug\|info\|warn\|error\|none]` | `DM_SYS_OP_LOG (0x00F4)` | 不带参数时查询当前全局日志级别；带参数时动态切换级别（`0=DEBUG`, `1=INFO`, `2=WARN`, `3=ERROR`, `4=NONE`） |

### 3.3 业务动态库热插拔（零断连热替换）

底层统一走 `DM_SYS_OP_MOD (0x00F6)`，通过 16B 帧头 `u16SubOp` 区分 4 种动作：

| 子命令 | 用法 | `u16SubOp` | 说明 |
| :--- | :--- | :---: | :--- |
| `mod-list` | `mod-list` | `1 (LIST)` | 列出全部已加载动态模块（名称、版本、路由归属 `owner`、在途任务 `inflight`、状态 `ACTIVE` / `DRAINING`） |
| `mod-load` | `mod-load <path>` | `2 (LOAD)` | 首次加载业务动态库（`.dylib` / `.so` / `.dll`）：拷贝隔离副本 → ABI 校验 → 原子注册路由 |
| `mod-reload` | `mod-reload <name> <path>` | `3 (RELOAD)` | **不断长连接热替换**同名模块：新版接管新流量，旧版进入 `DRAINING` 待在途任务归零后自动卸载；若新版 `pfInit` 失败自动原子回滚 |
| `mod-unload` | `mod-unload <name>` | `4 (UNLOAD)` | 摘除模块路由停止新流量，在途任务归零后执行 `pfFini` + `dlclose` 安全卸载 |

**`mod-list` 输出样例**：
```text
  order            ver=2.0.0      owner=2 inflight=0 state=ACTIVE
```

### 3.4 优雅停机与冷升级重启

| 子命令 | 用法 | 底层系统操作号 | 说明 |
| :--- | :--- | :--- | :--- |
| `shutdown` | `shutdown --yes [--restart] [--drain-ms N]` | `DM_SYS_OP_SHUTDOWN (0x00F5)` | 触发 `dm_main` 优雅 Drain 排空停机：<br>• **`--yes`**（必填安全确认，缺失报错退出码 `2`）<br>• **`--restart`**（可选：令 `dm_main` 排空后返回约定冷升级退出码 **`75`**，不带则返回 **`0`**）<br>• **`--drain-ms N`**（可选：排空等待上限毫秒，范围 `0..600000`，默认 `5000`） |

### 3.5 原始业务请求调试与会话控制

| 子命令（别名） | 用法 | 说明 |
| :--- | :--- | :--- |
| `req`（`request`） | `req <op_id> [text]` | 向指定业务操作号 `op_id`（支持十进制 `1..65535` 或十六进制 `0x1001`）发送原始载荷并打印 `status=<n> len=<n> [body=...]` |
| `exit` / `quit` | `exit` / `quit` | 仅交互模式有效，关闭连接并退出 `0` |

---

## 4. 退出码约定（脚本自动化）

### `cmddm` 退出码
| 退出码 | 含义 | 典型场景 |
| :---: | :--- | :--- |
| `0` | 成功 | 命令执行成功、`--help` / `help` 展示、交互模式正常退出 |
| `1` | 连接或远端执行失败 | 无法连接 `dm_main`、TLS 证书校验失败、请求超时、`dm_main` 返回非 `0` 业务状态码 |
| `2` | 本地命令行参数错误 | 未知选项、端口/超时/级别越界、`--proto ipc` 未指定 `--host`、`shutdown` 缺少 `--yes` |

### `dm_main` 配合冷升级的退出码
| 退出码 | 常量 | 含义 |
| :---: | :--- | :--- |
| `0` | `DM_SUCCESS` | 正常信号停机或 `cmddm shutdown --yes` |
| `75` | `DM_EXIT_RESTART` | `cmddm shutdown --yes --restart` 触发的冷升级重启信号，供 `systemd`（`RestartForceExitStatus=75`）/ `launchd` / 外部拉起脚本自动替换并拉起新版二进制 |

---

## 5. `dm_main` 服务端配套环境变量

`dm_main` 启动时默认监听回环 TCP + UDP `37373`，可通过环境变量定制多协议端点（`::1` 不可用时自动降级告警不阻塞 IPv4）：

| 环境变量 | 默认值 | 说明 |
| :--- | :--- | :--- |
| `DM_LISTEN_PORT` | `37373` | 覆盖默认回环 TCP + UDP 监听端口（设为 `0` 可关闭默认 TCP/UDP 监听） |
| `DM_IPC_PATH` | 未启用 | 设置本地套接字/命名管道路径以开启 `IPC(3)` 监听（POSIX 自动 `chmod 0600`） |
| `DM_TLS_PORT` | 未启用 | 设置端口以开启 `TLS(5)` 监听（需同时设置 `DM_TLS_CERT` 与 `DM_TLS_KEY`） |
| `DM_TLS_CERT` | 未启用 | 服务端证书 PEM 路径 |
| `DM_TLS_KEY` | 未启用 | 服务端私钥 PEM 路径 |
| `DM_TLS_CA` | 未启用 | 服务端校验客户端证书用的 CA PEM 路径（开启 `DM_TLS_VERIFY=1` 时必填） |
| `DM_TLS_VERIFY` | `0` | 设为 `1` 开启强制双向 mTLS（缺失 `DM_TLS_CA` 时拒绝启动，Fail-Closed） |

---

## 6. 常用操作示例

```sh
# 1. 本地 TCP 默认端口探活与巡检
./build/bin/cmddm echo hello dm
./build/bin/cmddm stat
./build/bin/cmddm mem
./build/bin/cmddm log-level debug

# 2. 进入交互式运维终端
./build/bin/cmddm --host 127.0.0.1 --port 37373

# 3. 通过本地 IPC（Unix Socket / Windows Named Pipe）连接
./build/bin/cmddm --proto ipc --host /tmp/dm.sock version

# 4. 通过 UDP 数据报发送单次请求
./build/bin/cmddm --proto udp --host 127.0.0.1 --port 37373 echo ping

# 5. 通过双向 mTLS 加密连接
./build/bin/cmddm --proto tls --host 127.0.0.1 --port 37443 \
  --ca /path/to/ca.pem --cert /path/to/client.pem --key /path/to/client.key \
  --sni dm.local stat

# 6. 业务动态库不断长连接热加载、热替换与卸载
./build/bin/cmddm mod-load /path/to/libmod_order_v1.so
./build/bin/cmddm req 0x2101 ping
./build/bin/cmddm mod-reload order /path/to/libmod_order_v2.so
./build/bin/cmddm mod-list
./build/bin/cmddm mod-unload order

# 7. 优雅排空停机与冷升级重启
./build/bin/cmddm shutdown --yes --drain-ms 5000
./build/bin/cmddm shutdown --yes --restart --drain-ms 5000
```

---

## 7. 安全注意事项

1. 生产环境跨网络运维务必使用 `--proto tls` 并配置 `--ca`（推荐开启双向 mTLS），**严禁在公网/不可信网络使用 `--insecure`**。
2. `mod-load` / `mod-reload` 会在目标 `dm_main` 进程内加载本地动态库代码，务必通过回环、权限受控的 `IPC(0600)` 或强制双向 `mTLS` 限制管理面访问来源。
3. POSIX 环境下 `cmddm` 启动时自动忽略 `SIGPIPE`，确保服务端断开或超时后进程按约定退出码 `1` 退出而不会异常信号终止。
