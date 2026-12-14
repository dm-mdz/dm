# dm

> **简体中文** | [English](README.en.md) | [编码与架构规范](CODING_STANDARD.md) | [命令行手册](doc/cmddm.md)

一个极简、高性能、跨平台（macOS / Linux / Windows）的 C11 服务框架。核心库 `dm` 将 [libuv](public/core/libuv) 与 [mbedTLS v3.6.8](public/core/mbedtls) 完全隔离于应用之外（均以**未修改**原位子模块集成），严格按五层架构组织：
**adapter 适配层** / **infra 基础层**（mem/log/tlv/hash/list/rbtree/frame/flock/sha256/fs_util） / **service 通用服务层**（gather） / **link 通信层**（TCP/UDP/IPC/TLS 1.2+1.3 mTLS） / **scenario 场景层**（含内置纯 TLV 系统场景与 `dm_mod` 动态热插拔）。

## 目录布局

```text
public/                         CMake 源码根（构建入口）
  CMakeLists.txt                顶层构建文件（8 项 DM_ENABLE_* 核心裁剪 + 5 项 DM_EXT_* 扩展 + DM_BUILD_PLUG/CMDDM）
  core/
    mbedtls/                    内嵌 mbedTLS v3.6.8 子模块（未修改，默认启用 TLS 1.2/1.3 & mTLS）
    mbedtls_user_config.h       mbedTLS 精简配置（关 SELF_TEST，POSIX 启用线程安全）
    libuv/                      内嵌 libuv 子模块（未修改，原位使用）
    dm/                         核心库：共享 `dm` + 静态 `dm_static`
      include/
        dm.h                    总入口（含错误码表、分配器代理、dm_main）
        dm/adapter.h            适配层（自动生成）：319 个 dm_* 直通封装
        dm/frame.h              16B 可扩展多路复用帧头（REQ / RESP / NOTIFY）
        dm/tlv.h                零依赖有界 TLV 编解码；同目录含 type/list/hash/rbtree/mem/log/flock/sha256/fs_util/errno/version
        dm/sys_proto.h          零依赖 6 个内置系统场景操作号与 TLV Tag（dm 与 cmddm 共用）
        dm/gather.h             通用 N:1 结果汇聚原语（ONCE/WINDOW，共享单定时器）
        dm/link.h               全双工协议无关通信层公共契约（listen/dial/request/response/notify/publish）
        dm/link_tls.h           独立 TLS 1.2/1.3 & mTLS 配置头（0 mbedtls 符号泄露）
        dm/mod.h                动态业务模块热加载 / 热替换 / 热卸载公开接口
      src/
        dm.c                    顶层静态装配、环境变量监听配置与 Graceful Drain 冷停机（退出码 0/75）
        mod.c                   顶层动态装配器（拷贝隔离 + ABI 校验 + 原子路由事务 + 在途排空卸载）
        adapter/                适配层实现（自动生成 adapter.c）
        infra/                  基础层实现：mem.c（8 档 SLUB + 标签账本）、log.c、rbtree.c、flock.c、sha256.c、fs_util.c
        service/                框架级通用服务层：gather.c（0 <dm/link.h> 依赖）
        link/                   协议无关通信核心 link.c + 独立正交协议插件 proto/{stream.h,tcp.c,udp.c,ipc.c,tls.c}
        scenario/               内置系统场景层：sys_scene.c（ECHO / STAT / MEM / LOG / SHUTDOWN / MOD）
  ext/                          可选重扩展（默认全 OFF，核心 0 依赖；由 DM_EXT_HTTP/SQLITE/JSON/CRYPTO/PROC 独立门控）
    proto_http/                 HTTP/1.1 + WebSocket + SSE 传输扩展（vendored llhttp）
    db_sqlite/                  SQLite WAL 单写线程 + 迁移扩展（vendored sqlite3）
    json/                       JSON AST + RFC 6901 + 敏感擦零扩展（vendored yyjson）
    crypto/                     CSPRNG + HKDF + AES-GCM + Ed25519/X25519（vendored monocypher + mbedcrypto）
    proc_ext/                   隔离进程树执行 + 跨平台 PTY/ConPTY（plat/{posix,win}/ 平台隔离）
  plug/                         插件侧交付件（全目录 0 libdm 依赖，由 DM_BUILD_PLUG 门控）
    dm_plug/
      include/plug.h            方案 A（libdm_plug）：纯 libc 零库依赖协议引擎（与外部事件循环集成）
      include/plug_client.h     方案 B（libdm_plug_full）：0 泄露不透明客户端（TCP/UDP/IPC/TLS + 单/后台双线程模式）
    cmddm/                      纯客户端运维终端（仅链 dm_plug_full_static；由 DM_BUILD_CMDDM 二次门控）
src/                            守护进程交付件 dm_main（动态链接共享 libdm，支持动态热插拔）
  main.c                        转调 dm_main()；业务按规范扩展 src/service/ 与 src/scenario/
test/                           模块化测试套件（CTest 自动发现）
  dmlib/                        基础层 + gather 汇聚测试（list / hash / rbtree / mem / tlv / log / gather / flock / sha256 / fs_util）
  link/                         通信层全栈测试（16B 复用帧 / 路由事务 / TCP / UDP / IPC / TLS mTLS / sys_scene）
  plug/                         双档 dm_plug 测试（方案 A 纯引擎 + 方案 B 四协议 & 后台并发/反向请求/推送）
  mod/                          动态业务模块共享 libdm 热加载 / 在途排空热替换 / 失败原子回滚测试
  cmddm/                        真实双进程端到端测试（拉起 dm_main + 运行 cmddm 测四协议 / 0断连热替换 / 冷重启退出码75）
  bld/                          22 项静态规范与五层依赖门禁（check_bld.py，含 107 项对抗自测）
  dm-uvtest/                    适配为 dm_* 的 libuv 核心回归测试
build.py                        跨平台唯一构建与验证脚本（Python 3）
CODING_STANDARD.md              C11 极简编码与五层架构规范（人类与 AI 共用正本）
```

## 核心特性

1. **16B 可扩展多路复用帧 + 四协议正交插件**：
   - `dm/frame.h` 定义 16 字节大端帧头（`magic 0xD44D` + `ver:4|hlen:4` + `type:3|flag:5` + 8B 联合元数据 + `u32Len`），天然支持 `REQ(1)` / `RESP(2)` / `NOTIFY(3)` 同连接双向复用，扩展头按 `hlen*4` 自动兼容，未定义标志位严格拒收。
   - `src/link/proto/` 按“1 种底层机制 = 1 个独立插件”内置 **`TCP(1)` / `UDP(2)` / `IPC(3)` / `TLS(5)`**（TLS 1.2/1.3、单向/双向 mTLS、5s 防 Slowloris 握手超时、热换证书零 UAF、私钥擦零）；`dm_link` 本身对等全双工（既是服务端也可主动 `dm_link_dial` 连其他 DM 节点），支持 1:N 跨协议 `dm_link_publish`。
2. **通用汇聚服务 `dm_gather`**：
   - 位于第 3 层 `src/service/gather.c`（0 `<dm/link.h>` 依赖），单模块共享 1 个定时器（空闲 0 唤醒），支持 `DM_GATHER_ONCE`（齐活即回）与 `DM_GATHER_WINDOW`（窗口收集）及 `bDedupByKey`，回调内重入 `dm_gather_destroy` 纯同步安全。
3. **双档外围客户端 `dm_plug` + 纯客户端终端 `cmddm`（0 `libdm` 依赖）**：
   - **方案 A（`libdm_plug`）**：仅链 `libc` + `dm/{type,frame}.h`，零循环、零锁、全双工异步状态机；
   - **方案 B（`libdm_plug_full`）**：不透明句柄 `dm_plug_client_t`，0 `<uv.h>` / 0 `<mbedtls/*>` / 0 `libdm` 泄露，支持 `TCP/UDP/IPC/TLS` 与 `bBgThread=0`（单线程 0 锁）/`bBgThread=1`（1 条后台 IO 线程支撑多业务线程并发同步请求、实时推送与反向请求）；
   - **`cmddm`**：独立纯客户端命令行（REPL + 单发模式），支持 `echo / version / stat / mem / log-level / mod-list / mod-load / mod-reload / mod-unload / req / shutdown --yes [--restart] [--drain-ms N]`，退出码约定 `0=成功 / 1=运行或通信错误 / 2=参数错误`。
4. **冷热升级替换**：
   - **冷升级（Graceful Drain）**：`dm_main` 收到 `SIGINT`/`SIGTERM` 或 `cmddm shutdown --yes [--restart]` 后进入 `RUNNING -> DRAINING -> STOPPED` 幂等状态机，立刻停接新连接与新请求，排空全部在途任务后倒序释放并返回约定退出码 `0` 或 `75`（`DM_EXIT_RESTART`）；
   - **热升级（`dm_mod`）**：业务动态库与 `dm_main` 统一链接共享库 `libdm`，经拷贝暂存隔离 → ABI 校验 → 原子路由事务切换（`pfInit` 失败瞬时回滚）→ 按归属代次等待旧版在途任务归零后自动 `pfFini` + `dm_dlclose`，**长连接全程不断**。

## 快速开始

### 构建与一键验收

```sh
python3 build.py hooks                     # 启用 .githooks（提交前强制编译+lint+22项规范并自动签章）
python3 build.py verify                    # 首选一条龙：22 项门禁 -> Debug 全编(-Werror) -> clang-tidy -> 全量 CTest
python3 build.py check                     # 仅跑 22 项静态规范、C++20 公共头卫生与五层依赖门禁
python3 test/bld/check_bld.py --self-test  # 跑 107 项静态门禁对抗自测
python3 build.py dmcmd release all && python3 build.py dmcmd test   # Release 全量编译与测试
# 核心 8 项裁剪开关（全默认 ON）：DM_ENABLE_PROTO_{TCP,UDP,IPC} / DM_ENABLE_TLS / DM_ENABLE_MOD / DM_ENABLE_SYS_SCENE / DM_ENABLE_GATHER / DM_ENABLE_FS_TOOLS
CMAKE_ARGS="-DDM_ENABLE_TLS=OFF" python3 build.py debug all         # 按需裁剪核心模块
# 扩展 5 项开关（全默认 OFF）：DM_EXT_HTTP / DM_EXT_SQLITE / DM_EXT_JSON / DM_EXT_CRYPTO / DM_EXT_PROC
CMAKE_ARGS="-DDM_EXT_HTTP=ON -DDM_EXT_SQLITE=ON -DDM_EXT_JSON=ON -DDM_EXT_CRYPTO=ON -DDM_EXT_PROC=ON" python3 build.py dmcmd debug all
```

### 双进程试跑（`dm_main` + `cmddm`）

```sh
# 终端 1：启动守护进程（默认回环监听 TCP+UDP 37373；支持 DM_LISTEN_PORT / DM_IPC_PATH / DM_TLS_* 环境变量）
./build/bin/dm_main

# 终端 2：通过纯客户端 cmddm 巡检、热运维或优雅冷重启
./build/bin/cmddm --proto tcp --port 37373 stat
./build/bin/cmddm --proto tcp --port 37373 mem
./build/bin/cmddm --proto tcp --port 37373 mod-list
./build/bin/cmddm --proto tcp --port 37373 mod-load ./build/test/mod/libmod_demo_v1.dylib
./build/bin/cmddm --proto tcp --port 37373 mod-reload demo ./build/test/mod/libmod_demo_v2.dylib
./build/bin/cmddm --proto tcp --port 37373 shutdown --yes --restart   # dm_main 排空后以退出码 75 退出
```

## 文档与许可

- **命令行运维手册**：[doc/cmddm.md](doc/cmddm.md)（[English](doc/cmddm.en.md)）
- **编码与五层架构规范**：[CODING_STANDARD.md](CODING_STANDARD.md)（[English](CODING_STANDARD.en.md)）
- **外围插件与终端文档**：[public/plug/README.md](public/plug/README.md)（[English](public/plug/README.en.md)）
- **libuv 适配开发指南**：[public/dm_libuv_guide.md](public/dm_libuv_guide.md)（[English](public/dm_libuv_guide.en.md)）
- **开源许可**：[Apache License 2.0](LICENSE)（第三方声明见 [NOTICE](NOTICE)，安全说明见 [SECURITY.md](SECURITY.md)）
- **第三方零修改**：`public/core/libuv/`（MIT）与 `public/core/mbedtls/`（Apache-2.0）均原位子模块编译，不改上游源码；升级 `libuv` 后运行 `node tools/gen_dm_adapters.js` 即可重新生成适配层（正常构建无需 Node）。
- **编码与质检**：全仓统一 UTF-8（无 BOM）+ LF 行尾；所有自有目标开启 `-Wall -Wextra -Werror` 与 `.clang-tidy`（`WarningsAsErrors: '*'`），公共头强制通过 `-std=c++20 -Wall -Wextra -Werror` 卫生校验。
