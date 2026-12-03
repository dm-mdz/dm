# cmddm — DM 独立运维控制终端

> **Language**: **中文** | [English](README.en.md)

`cmddm` 是运行中的 DM 守护进程（`dm_main`）的**独立纯客户端命令行终端**，不承载服务端监听，也不链接 `libdm`（仅静态链接 `dm_plug_full_static`）。

```text
public/plug/cmddm/
  CMakeLists.txt      # 仅链 dm_plug_full_static，0 libdm 依赖
  src/cmd.c           # 引号感知分词、TLV 编解码与本地/远端命令分发
  src/cmddm_main.c    # CLI 参数解析、建连/切连、单条命令执行与交互式 REPL
```

## 核心能力

- **4 协议接入**：通过 `--proto tcp|udp|ipc|tls` 连接本地或远端 `dm_main`，TLS 模式支持 CA 校验、SNI 与双向 mTLS（`--ca` / `--cert` / `--key` / `--sni` / `--insecure`）。
- **双模式运行**：
  - **单条命令模式**：直接附带命令参数执行后返回退出码，适合脚本与运维自动化。
  - **交互式 REPL 模式**：不传命令进入交互终端，支持 `connect` 动态切目标与命令回显。
- **完整系统控制**：支持状态/统计查询（`ping` / `status` / `stats`）、链路探测（`link-list` / `echo`）、日志调级（`log-level`）、动态模块热升级（`mod-list` / `mod-load` / `mod-reload` / `mod-unload`）以及冷升级优雅排空（`shutdown` / `restart`）。

## 构建与快速示例

```bash
# 构建 cmddm（默认关闭，需显式开启 DM_BUILD_CMDDM）
python3 build.py all dmcmd
# 或
cmake -B build -DDM_BUILD_CMDDM=ON && cmake --build build --target cmddm

# 连接本地默认 TCP 端口 127.0.0.1:37373 执行单条命令
./build/bin/cmddm status
./build/bin/cmddm mod-list
./build/bin/cmddm log-level 3

# 通过本地 IPC 套接字进入交互式 REPL
./build/bin/cmddm --proto ipc --host /tmp/dm_sys.sock

# 通过双向 mTLS 执行热重载
./build/bin/cmddm --proto tls --host 127.0.0.1 --port 37443 \
  --ca ca.pem --cert cli.pem --key cli.key --sni dm.local \
  mod-reload mod_biz /opt/dm/mods/libmod_biz_v2.so
```

## 完整手册

全部连接选项、命令语法、参数规范、退出码及安全注意事项，请查阅正式命令行手册：

- [doc/cmddm.md](../../doc/cmddm.md)
