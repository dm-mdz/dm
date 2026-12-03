# Security Policy / 安全策略

## Reporting a Vulnerability / 漏洞上报

If you discover a security vulnerability in this repository (e.g., memory safety, frame/TLV parsing, TLS verification, IPC permissions, or dynamic module loading), please report it privately via the repository's **GitHub Security Advisories** (do not open a public issue with an unpatched exploit).

如果您在本仓库中发现安全漏洞（例如内存安全、帧/TLV 解析、TLS 证书校验、IPC 权限或动态模块加载相关问题），请通过本仓库的 **GitHub Security Advisories** 私密提交，切勿在公开 Issue 中直接披露未修复的利用细节。

## Deployment Security Recommendations / 部署安全建议

1. **Loopback / IPC by Default（默认回环与本地 IPC）**
   Keep plain TCP/UDP bound to loopback (`127.0.0.1` / `::1`) or use local `IPC` sockets (mode `0600` on POSIX) for local administration.
   本机运维请将明文 TCP/UDP 保持在回环地址（`127.0.0.1` / `::1`），或使用本地 `IPC` 套接字（POSIX 自动设权 `0600`）。

2. **Cross-Network Traffic（跨网络通信强制加密）**
   Always use `DM_LINK_PROTO_TLS (5)` with `bVerifyPeer = 1` and a trusted CA (`--ca` / `DM_TLS_CA`). Mutual TLS (mTLS) is strongly recommended for `cmddm` remote administration. Never use `--insecure` in production.
   跨主机通信务必启用 `DM_LINK_PROTO_TLS (5)` 并开启 `bVerifyPeer = 1` 与可信 CA（`--ca` / `DM_TLS_CA`），远端运维强烈建议启用双向 mTLS，生产环境严禁使用 `--insecure`。

3. **Hot-Reloadable Modules (`dm_mod` 动态热加载模块)**
   `mod-load` / `mod-reload` loads native shared libraries into `dm_main`. Restrict management access (`DM_SYS_OP_MOD` and `DM_SYS_OP_SHUTDOWN`) strictly to trusted operators over loopback, `0600` IPC, or mTLS.
   `mod-load` / `mod-reload` 会在 `dm_main` 进程内加载原生动态库，请将管理操作（`DM_SYS_OP_MOD` 与 `DM_SYS_OP_SHUTDOWN`）严格收敛在受信任的回环、`0600` IPC 或双向 mTLS 通道内。
