# Security Policy

## Reporting a Vulnerability

If you discover a security vulnerability in this repository (e.g., memory safety,
frame/TLV parsing, TLS verification, IPC permissions, or dynamic module loading),
please report it privately via the repository's GitHub Security Advisories
(do not open a public issue with an unpatched exploit).

## Deployment Security Recommendations

1. **Loopback / IPC by Default**: Keep plain TCP/UDP bound to loopback (`127.0.0.1` / `::1`)
   or use local `IPC` sockets (mode `0600` on POSIX) for local administration.
2. **Cross-Network Traffic**: Always use `DM_LINK_PROTO_TLS (5)` with `bVerifyPeer = 1`
   and a trusted CA (`--ca` / `DM_TLS_CA`). Mutual TLS (mTLS) is strongly recommended
   for `cmddm` remote administration. Never use `--insecure` in production.
3. **Hot-Reloadable Modules (`dm_mod`)**: `mod-load` / `mod-reload` loads native shared
   libraries into `dm_main`. Restrict management access (`DM_SYS_OP_MOD` and
   `DM_SYS_OP_SHUTDOWN`) strictly to trusted operators over loopback, `0600` IPC, or mTLS.
