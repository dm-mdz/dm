# DM 框架 C11 编码与五层架构规范（人类与 AI 共用正本）

> **Language**: 中文 | [English](CODING_STANDARD.en.md)

> 本文档是 DM 精简高性能 C11 框架的唯一工程规范正本。所有代码提交前必须通过 `python3 build.py verify`（串联 **22 项静态门禁 + `-Wall -Wextra -Werror` 强告警编译 + `.clang-tidy` 深度静态分析 + CTest 全量测试**），凡能机器拦截的规则全部固化为自动质检，绝不靠口头自觉。

---

## 1. 核心原则（道）与研发生命周期

1. **极简耐操**：代码越简洁，状态分支越少、读透成本越低、隐藏 Bug 越少；把复杂需求收束成极简结构，绝不用“叠包装、造工厂、加泳道”冒充架构。
2. **99/1 成本法则**：严禁为 1% 的边角假设，让 99% 的常规路径分摊代码体积、内存占用、CPU 指令与维护成本。
3. **跨层直调、绝不造透传壳**：上层允许直接调用下层基础组件（`infra` / `adapter`），禁止为了“形式分层”把 `dm_malloc_tag`、`DM_LOG_*` 等再包一层无意义转发。
4. **自上而下与头文件先行**：先冻边界与对外 `.h`（接口、结构体、错误码、所有权、线程约束、三端语义差异），评审通过再写 `.c`；测试例覆盖边界与异常路径。
5. **三端语义一致**：macOS / Linux / Windows 上错误码映射、UTF-8 路径语义、超时与释放语义保持一致，严禁一端报错、另一端静默吞错。
6. **扁平正交扩展、禁止二级套娃**：1 种底层机制对应 1 个扁平编号与 1 个独立插件文件（如传输层 `proto_id`：`TCP(1)` / `UDP(2)` / `IPC(3)`，预留 `SHM(4)` / `TLS(5)` / `HTTP(6)` / `WS(7)`）；严禁把多种物理模型不兼容的协议塞进单个插件靠参数/字符串做二级 `switch` 路由。

---

## 2. 五层目录结构与强制调用矩阵

> 逻辑上分**五层**（适配 / 基础 / 服务 / 通信 / 场景）；目录落地将核心 4 层（`⓪ adapter` / `① infra` / `② dm/service` / `③ link`）、外围零依赖插件库（`④ dm_plug`）与用户应用侧 2 层（`⑤ src/service` / `⑥ src/scenario`）独立分目录，由 `T-LAYER-01` 静态拦截一切越层包含。

```text
public/core/
  mbedtls/            内嵌第三方 mbedTLS v3.6.8 子模块（原位使用，严禁修改上游源码）
  libuv/              内嵌第三方 libuv 子模块（原位使用，严禁修改上游源码）
  dm/
    include/          公共头文件（dm.h 与 dm/{type,frame,tlv,list,hash,mem,log,gather,link,link_tls,mod,sys_proto,errno,version,adapter}.h）
    src/
      dm.c            顶层静态装配与 Graceful Drain 优雅排空冷停机/冷升级退出码(0/75)
      mod.c           顶层动态模块装配器（dm_mod：拷贝隔离 + ABI校验 + 原子路由事务 + 排空卸载）
      adapter/        ⓪ 适配层（adapter.c，隔离 libuv 与 OS 平台差异）
      infra/          ① 基础层（mem.c / log.c + include/dm/{tlv,list,hash,frame,sys_proto}.h）
      service/        ② DM 通用服务层（gather.c 1:N/N:1 汇聚，共享单 timer，严禁含 link）
      link/           ③ 通信路由层（link.c 协议无关核心 + link_internal.h + proto/{stream.h,tcp.c,udp.c,ipc.c,tls.c}）
      scenario/       ④ DM 内置系统场景层（sys_scene.c 纯 TLV 系统协议，与 src/scenario 同规范）
public/plug/
  dm_plug/            外围插件客户端库（严禁依赖 libdm）：
                        - 方案 A（libdm_plug）：plug.h/c，纯 libc + dm/{type,frame}.h 零库依赖纯协议引擎
                        - 方案 B（libdm_plug_full）：plug_client.h/c，0 泄露不透明客户端（TCP/UDP/IPC/TLS + 双线程模式）
  cmddm/              纯客户端控制终端（仅链 dm_plug_full_static，0 libdm 依赖，支持 TCP/UDP/IPC/mTLS）
src/
  main.c              用户应用装配入口（转调 dm_main()）
  service/            ⑤ 用户业务服务层（业务状态、1:N 扇出与 N:1 汇聚，默认主循环）
  scenario/           ⑥ 用户业务场景层（独立业务入口，严禁平级互调）
```

```mermaid
flowchart TD
  SCEN["⑥ src/scenario & dm/src/scenario (场景层 · 严禁平级互调)"]
  APPSVC["⑤ src/service (用户服务层 · 1:N/N:1收敛 · 默认主循环)"]
  MOD["dm/src/mod.c & dm.c (顶层静态/动态装配与 Drain)"]
  LINK["③ dm/src/link + proto/{tcp,udp,ipc,tls} (通信路由层 · 协议插件正交)"]
  DMSVC["② dm/src/service (DM通用服务层: gather · 默认主循环)"]
  INFRA["① dm/src/infra (基础层: mem / log / tlv / hash / list / frame)"]
  ADAPT["⓪ dm/src/adapter (适配层: libuv / OS 隔离)"]
  PLUGA["public/plug/dm_plug 方案A (纯 libc 协议引擎)"]
  PLUGB["public/plug/dm_plug_full 方案B (独立客户端库 · 0 libdm)"]
  CMDDM["public/plug/cmddm (纯客户端控制终端 · 0 libdm)"]

  SCEN --> APPSVC
  SCEN --> LINK
  SCEN -. "跨层直调" .-> DMSVC
  SCEN -. "跨层直调" .-> INFRA
  SCEN -. "跨层直调" .-> ADAPT
  MOD --> LINK
  MOD --> DMSVC
  APPSVC --> DMSVC
  APPSVC -. "跨层直调" .-> INFRA
  APPSVC -. "跨层直调" .-> ADAPT
  LINK --> DMSVC
  LINK --> INFRA
  LINK --> ADAPT
  DMSVC --> INFRA
  DMSVC --> ADAPT
  INFRA --> ADAPT
  PLUGA -. "仅 dm/type.h + dm/frame.h" .-> INFRA
  PLUGB --> PLUGA
  CMDDM --> PLUGB
```

### 强制调用红线（由 `T-LAYER-01` 与 `T-RULE-06` 自动拦截）

| 红线 | 规则说明 | 违规示例（自动红灯） |
| :--- | :--- | :--- |
| **红线 1：严禁反向依赖** | `adapter` 禁含 `infra/service/link/mod/scenario`；`infra` 禁含 `service/link/mod/scenario`；`dm/service` 禁含 `link/mod/scenario`；所有 `dm` 核心层禁含 `plug`/`src`。 | `infra/mem.c` 中 `#include <dm/link.h>` |
| **红线 2：服务层隔离通信与场景** | `dm/service` 与 `src/service` 均禁止包含 `<dm/link.h>` / `<dm/link_tls.h>` / `<dm/mod.h>` 或 `scenario/`，不裸持外部连接句柄；1:N 扇出与 N:1 汇聚全收敛在服务层。 | `src/service/auth.c` 中 `#include <dm/link.h>` |
| **红线 3：协议插件正交与场景平级隔离** | `link.c` 禁含 `proto/` 具体实现及 `dm/link_tls.h`；`proto/*.c` 之间禁互含（仅共用 `proto/stream.h`）；`dm/src/scenario/` 与 `src/scenario/` 仅允许含自身同名私有头，严禁平级互调或重导出 `dm_link_dispatch`。 | `src/scenario/login.c` 中 `#include "order.h"` 或 `proto/tcp.c` 中 `#include "udp.c"` |
| **红线 4：`public/plug/` 全目录零 `libdm` 依赖** | `dm_plug`（方案 A）仅允许 libc + `dm/{type,frame}.h`；`plug_client.h` 与 `cmddm` 禁含 `dm.h`/`link.h`/`uv.h`/`mbedtls`；`plug_client.c` 仅允许独立内嵌 `uv`/`mbedtls`，全 `public/plug/` 严禁链接 `libdm`。 | `cmddm/src/cmd.c` 中 `#include <dm.h>` 或 `plug_client.h` 中 `#include <uv.h>` |
| **红线 5：平台与第三方隔离** | OS 条件编译（`_WIN32`/`__APPLE__`/`__linux__`）仅允许出现在 `src/plat/` 与框架底层适配/基础设施；第三方子模块（`public/core/libuv/`、`public/core/mbedtls/`）严禁改动上游源码，`<mbedtls/*>` 仅单文件放行 `proto/tls.c`、`plug_client.c` 与 `ext/crypto/src/crypto.c`。 | `src/scenario/x.c` 中 `#ifdef _WIN32` 或 `dm/include/dm/link_tls.h` 中 `#include <mbedtls/ssl.h>` |

---

## 3. 头文件卫生、组织与体积复杂度上限

### 3.1 头文件与 `#include` 规范

1. **一模块一边界**：对外公共头 `<mod>.h`、模块内部私有头 `<mod>_internal.h`（模块外严禁 `#include`）、实现 `<mod>*.c`。
2. **标准 Doxygen 文件头横幅**：所有手写 `.c`/`.h` 顶部（且位于 `#ifndef` 之前）必须包含标准横幅（`/**` + `***` + `@file` + `@brief`），简明交代“管什么、不管什么、线程约束”。
3. **`#include` 固定顺序**（`clang-format` 配置 `SortIncludes: Never`，手工保持整洁）：
   1. 本模块对应的公共头或私有头（验证头文件自包含）；
   2. DM 核心头（`<dm.h>`、`<dm/*.h>`）；
   3. 插件或业务公共头；
   4. C 系统标准头（按用途附简短注释）。
4. **防重定义与 C++20 卫生**：
   - 保护宏统一 `DM_<模块>_H`（或业务前缀 `<APP>_<模块>_H`）；公共头必须包 `#ifdef __cplusplus extern "C" { #endif`；
   - **最小包含原则**：头文件仅包含声明所需的最少头；严禁在头文件定义非 `static inline` 函数或非 `extern` 全局变量（防 ODR 冲突）；
   - 公共头禁止暴露 `<stdatomic.h>` / `_Atomic` 与 13 类 OS 系统头（`<windows.h>`、`<winsock2.h>`、`<pthread.h>`、`<sys/socket.h>` 等）；通用宏（如 `ARRAY_SIZE` / `container_of`）避免与 C++20 STL 及三方宏冲突；参数方向宏统一用 `dm_in` / `dm_out` / `dm_io`（禁用裸 `in` / `out` / `io`）。

```c
/**
 ******************************************************************************
 * @file    demo.h
 * @brief   示例模块对外接口（管什么、不管什么、线程约束）。
 ******************************************************************************
 */
#ifndef DM_DEMO_H
#define DM_DEMO_H

#include <dm.h>

#ifdef __cplusplus
extern "C"
{
#endif

int dm_demo_open(dm_in const dm_demo_opt_st *pstOpt, dm_out dm_demo_t **ppstOut);
void dm_demo_close(dm_io dm_demo_t *pstCtx);

#ifdef __cplusplus
}
#endif

#endif /* DM_DEMO_H */
```

### 3.2 体积与复杂度硬上限（`build.py check` 自动检查）

| 指标 | 建议值 | 硬门禁上限 | 说明 |
| :--- | :--- | :--- | :--- |
| 单个 `.c` 文件行数 | ≤ 1200 行 | **≤ 2200 行** | 保护 C 语言 `static` 私有封装，避免无谓拆碎，也防止巨石文件 |
| 单个函数体行数 | ≤ 80 行 | **≤ 150 行** | 超长逻辑必须按阶段拆成清晰 `static` 辅助函数 |
| 控制流嵌套深度 | ≤ 3 层 | **≤ 4 层** | `if`/`for`/`while`/`switch` 严禁超 4 层，优先用卫语句早返回拉平 |
| 函数声明参数个数 | ≤ 4 个 | **≤ 5 个** | 超出 5 个一律打包为只读配置结构体 `dm_in const xxx_st *pstOpt` |

> 严禁开发者或 AI 私自添加豁免注释绕过门禁；确有高度内聚大表等特例须先经架构师评审确认并注明理由。

---

## 4. 命名、数据结构与类型规范

### 4.1 函数与模块前缀

| 作用域 | 对外函数前缀 | 内部 `static` 函数前缀 | 示例 |
| :--- | :--- | :--- | :--- |
| **DM 核心库（`public/core/dm/`）** | `dm_<模块>_[<对象>_]<动词>` | `dm__<模块>_[<对象>_]<动词>`（门禁强检） | `dm_link_init`、`dm_link_request_register`、`dm_link_proto_register` / `dm__link_handler_find` |
| **插件客户端（`public/plug/dm_plug/`）** | `dm_plug_[<对象>_]<动词>` | `dm__plug_[<对象>_]<动词>` | `dm_plug_request`、`dm_plug_client_open` / `dm__plug_frame_on` |
| **命令行终端（`public/plug/cmddm/`）** | `dm_cmddm_[<对象>_]<动词>` | `dm__cmddm_[<对象>_]<动词>` | `dm_cmddm_cmd_exec` / `dm__cmddm_line_parse` |
| **用户业务模块（`src/`）** | `<业务前缀>_<模块>_[<对象>_]<动词>` | `<业务前缀>__<模块>_[<对象>_]<动词>` | `app_order_create`、`app_order_status_get` / `app__order_check` |

- **对象前置、动词置尾（全小写 `snake_case`）**：统一采用 **`<前缀>_<模块>_[<对象>_]<动词>`**（如 `dm_link_request_register`、`dm_link_notify_register`、`dm_link_proto_register`、`dm_link_work_submit`、`dm_link_stats_get`），让同一对象的全部操作按前缀自然成组（IDE 补全一眼聚齐），严禁同模块内一边写 `proto_register` 一边写 `register_request` 破坏对称性；模块自身顶层动作无子对象时直接写 `<前缀>_<模块>_<动词>`（如 `dm_link_init`、`dm_link_listen`、`dm_link_request`、`dm_link_response`）。
- **名词词根全仓唯一**：请求/响应/通知全链路统一用 **`request` / `response` / `notify`**（结构体/宏缩写 `req` / `resp` / `notify`），严禁在同一语义下混用 `call` / `reply` / `rpc` 等多套同义词。
- **生命周期配对对称**：`init`/`fini`、`create`/`destroy`、`open`/`close`、`start`/`stop`、`register`/`unregister`、`sub`/`unsub`、`lock`/`unlock`、`acquire`/`release`。

### 4.2 数据结构与类型后缀

| 类型种类 | 命名规则与后缀 | 示例 |
| :--- | :--- | :--- |
| **结构体（`struct`）** | `typedef struct dm_xxx { ... } dm_xxx_st;`（后缀 `_st`） | `dm_link_msg_st`、`dm_mem_tag_stat_st` |
| **不透明句柄 / 对象** | `typedef struct dm_xxx dm_xxx_t;` 或 `_h`（隐藏内部布局） | `dm_plug_t`、`dm_plug_client_t`、`dm_gather_t` |
| **枚举（`enum`）** | `typedef enum dm_xxx { ... } dm_xxx_et;`（后缀 `_et`） | `dm_errno_et`、`dm_log_level_et` |
| **联合体（`union`）** | `typedef union dm_xxx { ... } dm_xxx_ut;`（后缀 `_ut`） | `dm_frame_meta_ut` |
| **函数指针 / 回调** | `typedef ... (*dm_xxx_cb)(...);`（后缀 `_cb`、`_fn` 或 `_func`） | `dm_link_before_cb`、`dm_plug_resp_cb`、`dm_malloc_func` |
| **宏、常量与枚举值** | 全大写下划线 + 模块前缀 | `DM_SUCCESS`、`DM_FRAME_HEAD`、`DM_LOG_LEVEL_INFO` |

### 4.3 变量前缀与定宽类型

| 类别 | 强制 / 推荐前缀 | 示例与说明 |
| :--- | :--- | :--- |
| **作用域前缀（强制）** | 全局/模块级 `g_`；函数内 `static` 局部 `s_` | `g_stLinkHashTable`、`g_u64CurSize`、`s_acVer` |
| **指针前缀（强制）** | 结构体指针 `pst`、字符/串指针 `pc`、字节指针 `pu8`、通用指针 `pv`、函数指针 `pf`、二级指针 `ppst`/`ppc`/`ppv` | `pstMsg`、`pcName`、`pu8Data`、`pvArg`、`pfWork`、`ppstOut` |
| **数组前缀（推荐）** | `a` + 元素前缀：`ac`（char[]）、`au8`（uint8[]）、`ast`（struct[]）、`apc`（char*[]） | `acLine`、`au8Rx`、`astSeen`、`apcTagName` |
| **标量前缀（推荐）** | 有符号 `i`/`i32`/`i64`、无符号 `u`/`ui`/`u16`/`u32`/`u64`、布尔 `b`、枚举 `e`、错误码统一 `iErrCode`/`iErr` | `iErrCode`、`u32Len`、`bConnected`、`eLevel` |
| **参数方向宏（强制）** | 只读输入 `dm_in`、纯输出 `dm_out`、读写双向 `dm_io` | `int fn(dm_in const char *pcIn, dm_out size_t *puOut);` |

- **跨平台定宽类型**：凡进入线协议、磁盘文件或跨端数据布局的字段，一律使用 `<dm/type.h>` 定宽类型（`int8`~`int64`、`uint8`~`uint64`）；布尔值使用 `bool_t` + `DM_TRUE` / `DM_FALSE`；字节大小与内存索引使用 `size_t`；关键结构大小与对齐在编译期用 `_Static_assert` 锁定。
- **局部变量务实原则**：指针前缀、`g_`、错误码与 `dm_in/dm_out/dm_io` 严格执行；极短循环变量（如 `i`、`uIdx`）以清晰无歧义为主，类型安全由 `-Wall -Wextra -Werror` 兜底。

---

## 5. 编码格式、语句纪律、宏安全与注释

1. **编码与排版**：全仓统一 **UTF-8（无 BOM）+ `LF` 行尾**；严格遵循仓根 `.clang-format`（**Allman 大括号换行、2 空格缩进、100 列行宽、`extern "C"` 内不缩进**），`build.py check` 强制零 diff。
2. **强制语句纪律**：
   - **`if` / `for` / `while` / `else` 严禁省略 `{}`**：哪怕只有 1 条语句也必须写 Allman 花括号（彻底杜绝 `goto fail` 类漏洞）；
   - **一行只声明一个变量并就地初始化**：严禁 `char *a, b;` 同行混写；指针初始化为 `NULL`、整数置 `0`、错误码置默认错误值；
   - **条件比较常量放左**：写 `NULL == pstMsg`、`DM_SUCCESS != iErrCode`，防止 `==` 误写成 `=`；
   - **`void` 函数末尾显式写 `return;`**；结构体字段附简明中文注释。

```c
/* ❌ 反例：省略花括号 + 同行多声明指针陷阱 + 未初始化 */
int iRet, iCount;
char *pcBuf, pcEnd;        /* 坑：pcEnd 是 char，不是 char * */
if (pstEnt == NULL)
  return DM_INVALID;

/* ✅ 正例：一行一变量就地初始化 + 常量放左 + 强制 Allman 花括号 */
int iErrCode = DM_FAILD;
uint32 u32Count = 0u;
char *pcBuf = NULL;
char *pcEnd = NULL;

if (NULL == pstEnt)
{
  return DM_INVALID;
}
```

3. **宏安全铁律**：
   - 能用 `enum`、`static const` 或 `static inline` 表达的，**一律不用宏**；
   - 带参宏的每个形参与整体表达式必须加括号；多语句宏必须用 `do { ... } while (0)` 包裹；严禁向宏传入带副作用的实参（如 `i++`、`fn()`）。
4. **`switch` 完整性**：每个非空 `case` 必须以显式 `break;`、`return` 或 `/* fallthrough */` 结尾；必须带 `default:` 分支兜底非法或未知枚举值。
5. **常量与注释纪律**：禁止裸写魔法数字（上限/超时/端口号一律用具名常量或枚举）；**公共头文件中的每个公开函数声明与结构体字段均须附简明中文注释（一眼看懂用途、关键参数/返回值、所有权与线程约束）**；实现内注释写设计意图、不变量与避坑原因，不复述字面代码；禁止在注释或代码中残留个人本机绝对路径、密钥或测试临时账密。

---

## 6. 错误处理、断言与日志口径

1. **统一错误码分段**：`0 = DM_SUCCESS`，负数表示错误且各模块区间互不重叠：
   - libuv 系统错：`-4096 ~ -1`
   - DM 基础错误码：`-100000` 起（`dm/errno.h` + `DM_ERRNO_MAP`）
   - `link` 错误码：`-110000` 起
   - `dm_plug` 错误码：`-120000` 起（独立零依赖区间）
   - `cmddm` 错误码：`-130000` 起
2. **禁止静默丢错**：有返回值的函数必须处理错误；确需刻意忽略时显式写 `(void)fn();` 并注释理由。
3. **断言与运行期错误严格分离**：
   - `DMASSERT(cond)` **仅用于捕获内部编程契约违规**（如重复注册、不可达内部状态）：Debug 构建立刻触发终止定位，Release 构建（定义 `NDEBUG`）不编译并由紧随其后的防御分支返回错误码；
   - **一切外部网络输入、文件 I/O 失败、内存分配失败严禁使用断言**，必须返回明确错误码并安全恢复。
4. **单层记日志与级别口径（`DM_LOG_MOD` + `DM_PRINTF_FMT`）**：
   - 每个 `.c` 文件在 `#include <dm/log.h>` 之前定义 `#define DM_LOG_MOD "mod"`（未定义默认 `"dm"`）；
   - `DM_LOG_DEBUG/INFO/WARN/ERROR` 自动带入模块名、文件行号并开启 `DM_PRINTF_FMT(2, 3)` 编译期格式串校验；控制台统一写 `stderr`（不污染 `stdout`），文件 `"ab"` 追加，超长截断自动补 `\n`，级别过滤采用 `_Atomic int` 无锁读；
   - 级别选用：`ERROR`（业务/系统失败需关注）、`WARN`（可恢复降级、超时、边界拒收）、`INFO`（低频生命周期状态变迁，**高频逐包热路径严禁打 `INFO`**）、`DEBUG`（详细排障轨迹）；错误只在真正兜底的那一层记一次日志，中间透传层不重复刷屏；日志正文统一用英文并带关键上下文。

---

## 7. 内存、资源释放与算术/缓冲区安全

1. **全仓统一 SLUB + 业务标签**：
   - 框架与 `src/` 严禁直调系统 `malloc`/`calloc`/`realloc`/`strdup`/`free`（`infra/mem.c` 底层引擎与零依赖 `public/plug/dm_plug/` 例外）；
   - `dm_malloc/calloc/realloc/free` 默认直通内置 8 档 SLUB（32B–4KB TLS 无锁弹夹 + 64KB 空页归还 OS，>4KB 直通 libc）；`dm_main()` 首行调 `dm_mem_tag_init()` 接管 libuv 内部堆分配（且尊重先前 `dm_replace_allocator()` 的自定义接管）；
   - 模块内优先使用 `dm_malloc_tag(sz, DM_MEM_TAG_XXX)` / `dm_free_tag(p)`，新标签在 `dm.h` 预留区编号并在 `infra/mem.c` 的 `g_apcTagName` 登记；现网调 `dm_mem_dump()` 一键打印按业务标签泄漏表 + 类 `/proc/slabinfo` 档位表；ASan 构建自动旁路 SLUB 直通系统堆；
   - **配对契约**：`dm_replace_allocator()` 仅替换无标签组与 libuv，不覆盖 `dm_*_tag`；无标签组配对 `dm_free`，标签组配对 `dm_free_tag`。
2. **所有权显式化与多资源 `goto cleanup;`**：
   - 公共头文件必须写清指针所有权（“调用方释放 / 移交本模块 / 仅借用”）；释放后指针置 `NULL`；
   - 简单入参校验用早返回；一旦函数持有 **≥ 2 个需释放的资源**（堆块、文件句柄、锁），顶部统一初始化为哨兵值（`NULL`/`-1`），所有失败路径统一 `goto cleanup;` 按逆序释放；
   - 栈上结构体使用前必须 `memset(&st, 0, sizeof(st))` 或 `= {0}` 清零（避免 padding 泄露未初始化字节）；只读指针入参必加 `const`。
3. **禁用危险字符串与位运算**：
   - 严禁 `strcpy`、`strcat`、`sprintf`、`vsprintf`、`gets`；
   - **严禁裸写 `uOff += (size_t)snprintf(...)`**（负返回值或截断值会导致 `uCap - uOff` 无符号下溢越界），必须钳位剩余长度；
   - **严禁 `ch | 0x20` 大小写折叠**（会误伤 `[`、`\`、`@` 等非字母字符），仅对 `'A'..'Z'` 做转换。
4. **算术与边界安全**：
   - 涉及外部长度的乘/加法在分配或拷贝前必做溢出检查（`uCount > SIZE_MAX / uSize`、`uA > SIZE_MAX - uB`）；减法前必检 `uCap >= uOff`；
   - 有符号数转无符号前必检 `>= 0`（如 `ftell` 返回 `-1L` 不可直接强转 `uint64`）；
   - 单调时钟超时比较统一用无符号差值（`uNow - uStart >= uTimeout`）；外部浮点输入运算前必检 `isfinite()`。
5. **敏感数据与系统边界**：密钥/口令等敏感缓冲释放前必须使用防编译器优化消除（DSE）的 `volatile` 擦零；严禁将密钥/Token 写入日志；POSIX 阻塞系统调用遇 `EINTR` 需重试；外部文件路径必须拦截 `..` 穿越与空字节；Windows 平台文件/进程路径须走 UTF-8 转 UTF-16 宽字符 API。

---

## 8. 线程模型、回调重入与容器上限

1. **单主循环 + 原生线程池**：常规共享状态、1:N 广播、N:1 汇聚全部默认挂在主 `loop` 线程无锁运行；重计算与阻塞 I/O 走 `before → work（libuv 线程池）→ after（自动汇聚回主线程）`。
2. **锁纪律**：锁只允许出现在底层基础设施中；**持锁期间严禁调用外部用户回调或执行阻塞 I/O**。
3. **句柄代次与回调重入保护**：
   - 异步跨生命周期对象（如池化连接/在途请求）优先使用 **槽位 + 代次（Generation）** 编号防止 ABA 与异步 UAF；
   - 协议解析或事件循环中触发外部回调前，**必须先推进自身游标/摘除条目/记录代次再回调**，回调返回后重新从结构体读取状态，严禁假设回调内未重入关闭或修改上下文。
4. **有界容器与背压**：优先复用 `dm/list.h`、`dm/hash.h`；一切队列、在途表、连接表、接收缓冲必须有具名上限与满时背压策略（如返回 `DM_BUSY`），热路径禁止 `O(n²)`。
5. **共享单定时器铁律**：多实例模块（如 `dm_gather`、出站在途请求表等）严禁为每个实例私建 `dm_timer_st` / `uv_timer_t`，统一在 `dm_default_loop()` 上维护 **1 个模块级共享定时器 + 侵入式等待链表**（空闲停表零唤醒），既省去 152 B/实例内存膨胀，又让实例 `destroy` 保持纯同步立刻释放（消灭逐实例异步 `dm_close` 竞态与 UAF）。

---

## 9. 自动质检三件套（22 项门禁 + `-Werror` + `.clang-tidy`）与盲审纪律

1. **编译器强告警（默认开启）**：所有自有目标（`dm`/`dm_static`/`dm_plug`/`dm_plug_static`/`dm_plug_full`/`dm_plug_full_static`/`cmddm`/`dm_main` 及自有测试 `test_{dmlib,link,plug,mod,cmddm}` + 演示动态模块 `mod_demo_*`）默认开启 `-Wall -Wextra -Werror`（MSVC `/W4 /WX`）；第三方 `libuv`、`mbedtls` 与 `dm-uvtest` 保持原样隔离。
2. **深度静态分析（`python3 build.py lint`）**：仓根 `.clang-tidy`（同步驱动 VS Code `clangd` 实时红线）专为纯 C11 定制，开启 `clang-analyzer-*`（关 C++ 项与 Annex K 噪音）、`bugprone-*`（关 `easily-swappable-parameters`）、`cert-*`（关 `err33-c`）、`readability-{isolate-declaration,braces-around-statements,misleading-indentation}`、`misc-redundant-expression`，`WarningsAsErrors: '*'`，仅扫自有代码与自有头文件。
3. **22 项静态门禁（`python3 build.py check`）**：

| 门禁编号 | 检查范围 | 核心要求 |
| :--- | :--- | :--- |
| `T-BLD-03` | `public/core/dm/` | 禁止出现上层业务词（保持底座通用纯净） |
| `T-BLD-05` | 全仓手写 `.c`/`.h` | `clang-format` 零差异（豁免自动生成 `adapter.h`/`adapter.c` 与第三方 `libuv`/`mbedtls`/`dm-uvtest`） |
| `T-BLD-06` | `public/core/dm/` | 非 `inline` 的 `static` 函数必须带 `dm__` 前缀 |
| `T-BLD-07` | `public/core/dm/` | 核心库禁止包含 `plug/`、`src/`、`plug.h`、`plug_client.h`、`cmddm.h` |
| `T-BLD-08` | 全仓自有 `.c`/`.h` | 统一 LF 行尾，无 CR/CRLF、无 UTF-8 BOM |
| `T-BLD-09` | 全仓手写 `.c`/`.h` | 文件顶部须有标准 Doxygen 横幅（`/**` + `***` + `@file` + `@brief`，位于 `#ifndef` 前） |
| `T-BLD-10` | 全部公共头文件 | C++20 卫生实测（`-std=c++20 -Wall -Wextra -Werror -fsyntax-only`，含 STL、`in`/`out`/`io` 与 `DM_LOG_INFO`） |
| `T-BLD-11` | `public/`、`src/` 主代码 | 严禁混入测试文件、测试头或测试专用条件宏（如 `DM_TEST` / `UNIT_TEST`） |
| `T-LOG-16` | `dm/`、`src/` | 禁止裸 `printf` / `puts` / `fprintf(stdout)`（日志走 `DM_LOG_*`，诊断/断言直写 `stderr`） |
| `T-RULE-01` | `dm/`、`plug/`、`src/` | 单个手写 `.c` 文件 ≤ 2200 行 |
| `T-RULE-02` | `src/`、`public/ext/*/src/` | 仅 `src/plat/` 与 `public/ext/*/src/plat/` 允许出现 OS 平台宏（`_WIN32`/`__APPLE__`/`__linux__`） |
| `T-RULE-03` | `dm/`、`plug/`、`src/` | 禁用危险 C 字符串函数、禁用 `\| 0x20`、禁用裸 `+= snprintf` |
| `T-RULE-04` | `src/` | 禁止直调系统 `malloc`/`calloc`/`realloc`/`strdup`/`free`（统一走 `dm_*`） |
| `T-RULE-05` | `dm/`、`plug/`、`src/` | 单函数体 ≤ 150 行 |
| `T-RULE-06` | 公共头、`plug/`、`src/` | 禁止 `<uv.h>`/`uv_*` 泄露（单文件白名单 `plug_client.c`）；全仓禁止 `<mbedtls/*>`/`mbedtls_*` 泄露（仅单文件放行 `proto/tls.c` 与 `plug_client.c`）；`dm/include/` 禁止 13 类 OS 系统头 |
| `T-RULE-07` | `dm/`、`plug/`、`src/` | 非 `static` 全局变量必须带 `g_` 前缀 |
| `T-RULE-08` | 所有公共头文件 | 函数声明所有参数必须标注 `dm_in` / `dm_out` / `dm_io`（禁用裸 `in`/`out`/`io`） |
| `T-RULE-09` | `dm/`、`plug/`、`src/` | 单函数控制流嵌套深度 ≤ 4 层 |
| `T-RULE-10` | `dm/`、`plug/`、`src/` | 所有 `if` / `for` / `while` / `else` 控制语句必须带 `{}` |
| `T-RULE-11` | `dm/include/`、`plug/`、`src/` 头文件 | 单个函数声明参数 ≤ 5 个（超参打包为 `const xxx_st *`） |
| `T-RULE-12` | `dm/`、`plug/`、`src/` | 手写 `typedef` 后缀：`struct` `_st`（前向 `_t`/`_h`/`_st`）、`enum` `_et`、`union` `_ut`、函数指针 `_cb`/`_fn`/`_func` |
| `T-LAYER-01` | 全仓五层源码与公共头 | 强制执行五层依赖矩阵、`link/proto/` 正交隔离、`public/plug/` 零 `libdm` 铁律、禁导出 `dm_link_dispatch` 与场景平级隔离（107 项对抗自测，含 `public/ext/` 三向隔离与 `T-RULE-02` 正反拦截） |

### 一键验收命令（每次交付必跑）

```sh
# 0) 首选一条龙全检（顺序执行：check 22项 -> dmcmd debug all -> lint -> dmcmd test）
python3 build.py verify

# 1) 分步运行：22 项静态门禁 / 层级卡口 / 107 项对抗拦截自测
python3 build.py check
python3 test/bld/check_bld.py --layer
python3 test/bld/check_bld.py --self-test

# 2) 仅跑 clang-tidy 深度静态分析（全仓自有手写 .c）
python3 build.py lint

# 3) Release 全目标强告警编译（含 cmddm）与 CTest 全量测试
python3 build.py dmcmd release all && python3 build.py dmcmd test
```

### 独立复审纪律
- 重要功能或底层重构完成后，先自查并跑全套 `python3 build.py verify` + Release CTest + Sanitizer（UBSan/ASan/TSan），再拉起**未参与编码的独立 AI 进行冷盲审**（最多 2 轮闭环），确认 0 高危/0 中危遗留后方可提交。
- **P0/P1 实证定级红线**：复审提出的 P0/P1（高/中危）缺陷必须附可复现的最小 PoC、编译器/消毒器输出或精确代码行实证；纯纸面推演未验证的疑点一律标为 `[待实证假设]`，避免虚报空转。
