# plug — 外部插件客户端与独立运维终端

> **Language**: **中文** | [English](README.en.md)

`public/plug/` 是 DM 系统的**外部客户端侧交付件**，与核心库 `libdm` 严格隔离（**0 `libdm` 链接依赖**），通过零依赖契约头文件 `<dm/frame.h>`、`<dm/tlv.h>`、`<dm/sys_proto.h>` 与运行中的 `dm_main` 通信。

```text
public/plug/
  dm_plug/                      # 双方案插件客户端库（严禁链接 libdm）
    include/plug.h              #   方案 A：纯 libc 全双工协议引擎 API（16B 可扩展复用帧）
    include/plug_client.h       #   方案 B：4 协议完整客户端 API（Opaque Pointer，0 uv/mbedtls 泄露）
    src/plug.c                  #   方案 A 实现：16B 封帧/切帧、64 槽 O(1) 代次路由、三路分发
    src/plug_client.c           #   方案 B 实现：libuv + 可选 mbedTLS，支持单线程 / 后台 IO 线程
  cmddm/                        # 独立运维控制终端（纯客户端，仅链 dm_plug_full_static）
    src/cmd.c                   #   命令分词、TLV 编解码与本地/远端命令分发
    src/cmddm_main.c            #   命令行入口（单次执行 / 交互式 REPL）
```

## 分层与定位

| 组件 | 目标产物 | 依赖 | 典型场景 |
| --- | --- | --- | --- |
| **dm_plug**（方案 A） | `libdm_plug`（动态/静态） | 仅 `libc` | 宿主已自带事件循环/网络栈（Qt、Asio、Node、嵌入式） |
| **dm_plug_full**（方案 B） | `libdm_plug_full`（动态/静态） | `dm_plug` + `libuv` + 可选 `mbedTLS` | 外部 C/C++ 应用开箱直连 TCP / UDP / IPC / TLS |
| **cmddm** | `cmddm` 可执行文件 | `dm_plug_full_static`（0 `libdm` 依赖） | 运维与开发终端：状态查询、日志调级、模块热升级、优雅停机/重启 |

## 构建

由顶层 `public/CMakeLists.txt` 控制：

```bash
cmake -B build -DDM_BUILD_PLUG=ON -DDM_BUILD_CMDDM=ON
cmake --build build
```

或使用仓库根目录构建脚本：

```bash
python3 build.py all dmcmd
```

默认产物位于 `build/bin/` 与 `build/lib/`：
- `libdm_plug.{so,dylib,dll}` / `libdm_plug.{a,lib}`
- `libdm_plug_full.{so,dylib,dll}` / `libdm_plug_full.{a,lib}`
- `cmddm`（开启 `-DDM_BUILD_CMDDM=ON` 时生成）

## 进一步阅读

- 方案 A/B 接入指南与线协议细节：[dm_plug/README.md](dm_plug/README.md)
- `cmddm` 简介与快速上手：[cmddm/README.md](cmddm/README.md)
- `cmddm` 完整命令行手册：[../../doc/cmddm.md](../../doc/cmddm.md)
