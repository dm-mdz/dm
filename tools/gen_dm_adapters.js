#!/usr/bin/env node
/*
 * gen_dm_adapters.js —— 重新生成 dm 对 libuv 的完整适配层。
 *
 * 读取 libuv 的公共头文件(uv.h),输出:
 *   public/core/dm/include/dm/adapter.h        typedef uv_* -> dm_*、常量、函数声明
 *   public/core/dm/src/adapter/adapter.c       全部 dm_* 直通封装实现
 *
 * 生成文件已提交,因此正常构建无需 Node。
 * 升级 libuv 后重新运行:  node tools/gen_dm_adapters.js
 */

'use strict';

const fs = require('fs');
const path = require('path');

const ROOT = path.resolve(__dirname, '..');
const UV_H = path.join(ROOT, 'public', 'core', 'libuv', 'include', 'uv.h');
const HDR  = path.join(ROOT, 'public', 'core', 'dm', 'include');
const SRC  = path.join(ROOT, 'public', 'core', 'dm', 'src');
const ADAPTER_H = path.join(HDR, 'dm', 'adapter.h');
const ADAPTER_C = path.join(SRC, 'adapter', 'adapter.c');

/*
 * 函数名覆盖。
 * uv 的版本函数改名为 dm_uv_*,使 dm 自身的版本函数
 * (dm_version / dm_version_string / dm_version_hex,由 include/dm/version.h 驱动)
 * 与 libuv 的版本相互独立。
 */
const NAME_OVERRIDES = {
  uv_version:        'dm_uv_version',
  uv_version_string: 'dm_uv_version_string',
  uv_version_hex:    'dm_uv_version_hex',
};

/*
 * 类型名覆盖。
 * libuv 的分配器函数指针类型(uv_malloc_func / uv_realloc_func /
 * uv_calloc_func / uv_free_func)映射为 dmuv_* 前缀:这些是"函数指针类型",
 * 用 dmuv_ 显式区分"这是 uv 适配出的类型",避免与普通 dm_* 类型混淆。
 */
const TYPE_OVERRIDES = {
  malloc_func:  'dmuv_malloc_func',
  realloc_func: 'dmuv_realloc_func',
  calloc_func:  'dmuv_calloc_func',
  free_func:    'dmuv_free_func',
};

/*
 * 类型种类表 —— 决定 dm 类型名的后缀(结构体 _st / 枚举 _et / 联合 _ut)。
 *
 * 命名规则:
 *   - struct / enum / union:名字以 _t 结尾则把 _t 换成对应后缀,否则直接追加后缀。
 *     故 uv_loop_t -> dm_loop_st,uv_handle_type -> dm_handle_type_et。
 *   - scalar(标量别名,如 uv_pid_t = int)与 funcptr(函数指针,如 uv_timer_cb)
 *     保持 _t / 原名不变,不加种类后缀。
 *
 * 为什么硬编码、而不是解析 uv.h 自动分类:
 *   1) 这 102 个类型里有 21 个根本不在 uv.h(在 uv/unix.h、uv/win.h,如 uv_buf_t、
 *      uv_file),解析 uv.h 拿不到;
 *   2) uv_cond_t/uv_rwlock_t/uv_key_t/uv_once_t/uv_barrier_t 在 unix 是 pthread 结构体、
 *      在 win 是标量类型 —— 自动分类会让生成结果**随构建主机变化**,同一份 adapter.h
 *      在两个平台产出不同名字;
 *   3) libuv 升级新增类型时,硬编码表会**编译期硬报错**(见 dmTypeName),
 *      而不是静默给错后缀。
 * 新增 libuv 类型时,在下方对应分组里补一行即可。
 */
const KIND_STRUCT = 'struct';
const KIND_ENUM   = 'enum';
const KIND_UNION  = 'union';
const KIND_SCALAR = 'scalar';
const KIND_FUNCPTR = 'funcptr';

const KIND_GROUPS = {
  [KIND_STRUCT]: [
    'async_t', 'buf_t', 'check_t', 'connect_t', 'cpu_info_t', 'dir_t', 'dirent_t',
    'env_item_t', 'fs_event_t', 'fs_poll_t', 'fs_t', 'getaddrinfo_t', 'getnameinfo_t',
    'group_t', 'handle_t', 'idle_t', 'interface_address_t', 'lib_t', 'loop_t',
    'metrics_t', 'passwd_t', 'pipe_t', 'poll_t', 'prepare_t', 'process_options_t',
    'process_t', 'random_t', 'req_t', 'rusage_t', 'shutdown_t', 'signal_t', 'stat_t',
    'statfs_t', 'stdio_container_t', 'stream_t', 'tcp_t', 'thread_options_t',
    'timespec64_t', 'timespec_t', 'timer_t', 'timeval64_t', 'timeval_t', 'tty_t',
    'udp_send_t', 'udp_t', 'utsname_t', 'work_t', 'write_t',
  ],
  [KIND_ENUM]: [
    'clock_id', 'fs_type', 'handle_type', 'loop_option', 'membership', 'req_type',
    'run_mode', 'tty_mode_t', 'tty_vtermstate_t',
  ],
  /* uv.h 公开 API 里没有被 typedef 出来的联合体(uv_any_handle/uv_any_req 不在
   * 适配类型表内),故本组为空;_ut 后缀保留给 dm 自己的联合体类型。 */
  [KIND_UNION]: [],
  [KIND_SCALAR]: [
    'barrier_t', 'cond_t', 'file', 'gid_t', 'key_t', 'mutex_t', 'once_t', 'os_fd_t',
    'os_sock_t', 'pid_t', 'rwlock_t', 'sem_t', 'thread_t', 'uid_t',
  ],
  [KIND_FUNCPTR]: [
    'after_work_cb', 'alloc_cb', 'async_cb', 'calloc_func', 'check_cb', 'close_cb',
    'connect_cb', 'connection_cb', 'exit_cb', 'free_func', 'fs_cb', 'fs_event_cb',
    'fs_poll_cb', 'getaddrinfo_cb', 'getnameinfo_cb', 'idle_cb', 'malloc_func',
    'poll_cb', 'prepare_cb', 'random_cb', 'read_cb', 'realloc_func', 'shutdown_cb',
    'signal_cb', 'thread_cb', 'timer_cb', 'udp_recv_cb', 'udp_send_cb', 'walk_cb',
    'work_cb', 'write_cb',
  ],
};

/* 种类 -> 后缀;标量与函数指针不在表内(不加后缀)。 */
const KIND_SUFFIX = {
  [KIND_STRUCT]: '_st',
  [KIND_ENUM]:   '_et',
  [KIND_UNION]:  '_ut',
};

/* 由分组表展开出 名字 -> 种类 的查找表,并自检分组两两不相交。 */
const TYPE_KIND = (() => {
  const map = new Map();
  for (const [kind, names] of Object.entries(KIND_GROUPS)) {
    for (const n of names) {
      if (map.has(n)) {
        throw new Error(`TYPE_KIND 表自身有误:${n} 同时出现在 ${map.get(n)} 与 ${kind} 组`);
      }
      map.set(n, kind);
    }
  }
  return map;
})();

/*
 * uv_<名字> -> dm 类型名的唯一出口。
 * 签名里的类型(mapTypes)与 typedef 列表必须都走这里,否则只改一处会产出
 * 「签名引用了未定义的类型」这类错误。
 * 未知类型直接抛出:libuv 升级新增类型时必须显式登记,绝不猜后缀。
 */
function dmTypeName(name) {
  const kind = TYPE_KIND.get(name);
  if (kind === undefined) {
    throw new Error(
      `未知的 libuv 类型 uv_${name}:请在 tools/gen_dm_adapters.js 的 KIND_GROUPS 表中` +
      `登记其种类(struct/enum/union/scalar/funcptr)后再重新生成。`);
  }
  if (TYPE_OVERRIDES[name]) return TYPE_OVERRIDES[name];
  // 标量别名与函数指针保持原名(_t 不动)
  if (kind === KIND_SCALAR || kind === KIND_FUNCPTR) return `dm_${name}`;
  const base = name.endsWith('_t') ? name.slice(0, -2) : name;
  return `dm_${base}${KIND_SUFFIX[kind]}`;
}

// --------------------------------------------------------------------------
// 辅助函数
// --------------------------------------------------------------------------

/* 去掉 C 注释(块注释与行注释)。 */
function stripComments(text) {
  return text
    .replace(/\/\*[\s\S]*?\*\//g, ' ')
    .replace(/(^|[^\\])\/\/[^\n]*/g, '$1');
}

/* C 类型关键字(用于区分参数里的类型与名字)。 */
const C_KEYWORDS = new Set([
  'auto', 'break', 'case', 'char', 'const', 'continue', 'default', 'do',
  'double', 'else', 'enum', 'extern', 'float', 'for', 'goto', 'if', 'inline',
  'int', 'long', 'register', 'restrict', 'return', 'short', 'signed', 'sizeof',
  'static', 'struct', 'switch', 'typedef', 'union', 'unsigned', 'void',
  'volatile', 'while',
  'size_t', 'ssize_t', 'ptrdiff_t', 'intptr_t', 'uintptr_t',
  'int8_t', 'uint8_t', 'int16_t', 'uint16_t', 'int32_t', 'uint32_t',
  'int64_t', 'uint64_t', 'intmax_t', 'uintmax_t', 'va_list', '_Bool',
  'FILE', 'time_t', 'off_t', 'uid_t', 'gid_t', 'pid_t',
]);

/* 判断一个 token 是否是类型(token 为 C 关键字或以 uv_ 开头)。 */
function isTypeToken(tok) {
  return C_KEYWORDS.has(tok) || /^uv_/.test(tok);
}

/* 把签名里的 uv_* 类型改名为 dm_*(统一走 dmTypeName,见上)。 */
function mapTypes(s) {
  return s.replace(/\buv_([a-z0-9_]+)\b/g, (m, name) => dmTypeName(name));
}

// --------------------------------------------------------------------------
// 1. 从 uv.h 提取函数声明(UV_EXTERN ...;)
// --------------------------------------------------------------------------

function extractDecls(text) {
  const decls = [];
  const lines = text.split('\n');
  let cur = null;
  for (const raw of lines) {
    const line = raw.trim();
    if (cur === null) {
      if (!/^UV_EXTERN\b/.test(line) || /^#\s*define\s+UV_EXTERN/.test(line)) {
        continue;
      }
      cur = line.replace(/^UV_EXTERN\s*/, '');
    } else {
      cur += ' ' + line;
    }
    // 每次迭代都检查是否完整(单行声明也要处理)
    const body = cur.replace(/;\s*$/, '');
    if (cur.endsWith(';') && balanced(body)) {
      decls.push(body.trim());
      cur = null;
    }
  }
  if (cur !== null) throw new Error('未闭合的 UV_EXTERN 声明: ' + cur);
  return decls;
}

/* 判断括号是否配对平衡。 */
function balanced(s) {
  let d = 0;
  for (const c of s) {
    if (c === '(') d++;
    else if (c === ')') d--;
    if (d < 0) return false;
  }
  return d === 0;
}

/* 按顶层逗号拆分参数列表。 */
function splitParams(s) {
  const out = [];
  let depth = 0, cur = '';
  for (const c of s) {
    if (c === '(') depth++;
    else if (c === ')') depth--;
    if (c === ',' && depth === 0) { out.push(cur.trim()); cur = ''; }
    else cur += c;
  }
  if (cur.trim()) out.push(cur.trim());
  return out;
}

/*
 * 拆分单个参数,例如 'uv_handle_t* handle'、'const uv_buf_t*'、'unsigned int flags'、
 * 'uv_buf_t bufs[]'、'uv_file fds[2]'、'void *buf'、'void (*callback)(void)'、'...'。
 * 返回 { text: <完整的、类型已映射、可直接输出的参数文本>,
 *         name: <调用时透传的标识符;无名参数为 null> }
 */
function splitParam(p) {
  if (p === '...') return { text: '...', name: '...' };
  const t = p.trim();

  // 函数指针: 'void (*callback)(void)'
  const fp = t.match(/^(.+?)\s*\(\s*\*\s*([A-Za-z_]\w*)\s*\)(?:\s*\(.*\))?\s*$/);
  if (fp) return { text: mapTypes(t), name: fp[2] };

  // 尾部数组后缀: 'bufs[]'、'fds[2]'、'bufs[ ]'(注释已被剥离)
  let suffix = '';
  let base = t;
  const arr = t.match(/^(.*?)\s*((?:\[[^\]]*\])+)$/);
  if (arr) { base = arr[1].trim(); suffix = arr[2].replace(/\s+/g, ''); }

  const tokens = base.split(/\s+/);
  const last = tokens[tokens.length - 1] || '';

  // 指针紧贴在名字前: '*buf'、'**p'
  const starName = last.match(/^(\*+)([A-Za-z_]\w*)$/);
  if (starName) {
    const type = tokens.slice(0, -1).join(' ') +
                 (tokens.length > 1 ? ' ' : '') + starName[1];
    return { text: mapTypes(type) + ' ' + starName[2] + suffix, name: starName[2] };
  }
  // 末尾是普通标识符: 'loop'、'flags'、'name'
  if (/^[A-Za-z_]\w*$/.test(last) && !isTypeToken(last)) {
    return { text: mapTypes(tokens.slice(0, -1).join(' ')) + ' ' + last + suffix,
             name: last };
  }
  // 其余情况:整个文本就是(无名的)类型
  return { text: mapTypes(t), name: null };
}

// --------------------------------------------------------------------------
// 2. 常量:枚举块 + 映射宏 + #define 常量
// --------------------------------------------------------------------------

function extractConstants(text) {
  const names = new Set();

  // (a) 枚举块:typedef enum { ... } 名字; 与 enum 名字 { ... };
  const enumRe = /(?:\btypedef\s+enum|\benum)\s*(?:[A-Za-z_]\w*)?\s*\{([^{}]*)\}/g;
  let m;
  while ((m = enumRe.exec(text))) {
    for (const cm of m[1].matchAll(/\b(UV_[A-Z0-9_]+)\b/g)) names.add(cm[1]);
  }

  // (b) 映射宏:UV_ERRNO_MAP / UV_HANDLE_TYPE_MAP / UV_REQ_TYPE_MAP
  //     其续行都以反斜杠结尾(uv.h 可能用 CRLF 行尾,故用 \r?\n)
  const mapRe = /#define\s+(UV_(?:ERRNO|HANDLE_TYPE|REQ_TYPE)_MAP)\(\s*XX\s*\)\s*\\\r?\n((?:[^\r\n]*\\\r?\n)*[^\r\n]*)/g;
  while ((m = mapRe.exec(text))) {
    for (const em of m[2].matchAll(/XX\(\s*([A-Z0-9_]+)\s*,/g)) names.add('UV_' + em[1]);
  }

  // (c) 普通整型 / 自引用 #define 常量
  const defRe = /#define\s+(UV_[A-Z0-9_]+)\s+(0[xX][0-9a-fA-F]+|\d+|\(INFINITY\)|\(NAN\)|INFINITY|NAN|UV_[A-Z0-9_]+)\s*\n/g;
  while ((m = defRe.exec(text))) names.add(m[1]);

  // (d) 定义在平台头(uv/unix.h、uv/win.h)里、但对外要用的常量
  const EXTRA_CONSTANTS = [
    'UV_ONCE_INIT',   /* dm_once 的静态初始化值 */
  ];
  for (const c of EXTRA_CONSTANTS) names.add(c);

  // 过滤掉内部 UV__* 名字、include 守卫以及 *_MAP 宏名
  const out = [...names].filter(n => !/^UV__/.test(n) && n !== 'UV_H' && !/_MAP$/.test(n));
  out.sort();
  return out;
}

// --------------------------------------------------------------------------
// 3. 收集签名中引用到的类型
// --------------------------------------------------------------------------

function collectTypes(decls) {
  const set = new Set();
  for (const d of decls) {
    const open = d.indexOf('(');
    const close = d.lastIndexOf(')');
    const head = d.slice(0, open).trim();
    const headTokens = head.split(/\s+/);
    headTokens.pop(); // 去掉函数名
    const ret = headTokens.join(' ');
    const sig = ret + ' ' + d.slice(open + 1, close);
    for (const m of sig.matchAll(/\buv_([a-z0-9_]+)\b/g)) set.add(m[1]);
  }
  // 补充公开但未出现在任何函数签名中的类型(如结构体成员、回调),
  // 保证适配层"不重不漏",消费方总能找到对应 dm_* 类型。
  const EXTRA_TYPES = [
    'statfs_t',
    'timespec_t',
    'timeval_t',
    'stdio_container_t',
    'exit_cb',
  ];
  for (const t of EXTRA_TYPES) set.add(t);
  return [...set].sort();
}

// --------------------------------------------------------------------------
// 主流程
// --------------------------------------------------------------------------

const text = stripComments(fs.readFileSync(UV_H, 'utf8'));
const decls = extractDecls(text);
const types = collectTypes(decls);
const constants = extractConstants(text);

/* 自检:TYPE_KIND 表与 uv.h 实际收集到的类型必须精确相等。
 *  - 表里缺(新类型没登记)  -> dmTypeName 会抛,这里提前给出更清楚的清单;
 *  - 表里多(libuv 删了类型) -> 只警告,不阻断(旧表项留着无害)。
 * 两个平台跑出的结果必须一致:本表是硬编码的,与构建主机无关。 */
{
  const missing = types.filter(t => !TYPE_KIND.has(t));
  const stale = [...TYPE_KIND.keys()].filter(t => !types.includes(t));
  if (missing.length) {
    throw new Error(
      `KIND_GROUPS 表缺少 ${missing.length} 个类型:\n  ${missing.join('\n  ')}\n` +
      `请在 tools/gen_dm_adapters.js 的 KIND_GROUPS 对应分组中登记后重新生成。`);
  }
  if (stale.length) {
    console.warn(`警告:KIND_GROUPS 表有 ${stale.length} 个类型已不在 uv.h 签名中: ${stale.join(', ')}`);
  }
}

const body = [];
const declLines = [];
const implLines = [];
const skippedVariadic = [];
const skippedHandwritten = [];

let argCounter;
for (const d of decls) {
  const open = d.indexOf('(');
  const close = d.lastIndexOf(')');
  const head = d.slice(0, open).trim();
  const paramsStr = d.slice(open + 1, close);
  const headTokens = head.split(/\s+/);
  const name = headTokens.pop();
  const ret = mapTypes(headTokens.join(' '));

  let params = splitParams(paramsStr).map(splitParam);
  // C 的 `(void)` 表示"无参数"
  if (params.length === 1 && params[0].text === 'void') params = [];

  // 变参函数(如 uv_loop_configure)无法前向传递 C 的 `...`;
  // 改由 dm.c 手工适配(见 skippedVariadic 注释)。
  if (params.some(p => p.name === '...')) {
    skippedVariadic.push(name);
    continue;
  }

  // uv_replace_allocator 由 dm.c 手工实现(参数校验 + 内部分配器登记),
  // 生成器只保留其 4 个函数指针类型别名(见 TYPE_OVERRIDES),不生成直通函数,
  // 否则会与 dm.c 的实现重复定义。
  if (name === 'uv_replace_allocator') {
    skippedHandwritten.push(name);
    continue;
  }

  argCounter = 1;
  const named = params.map(p => {
    if (p.name === '...') return p;
    if (!p.name) { p.name = 'arg' + (argCounter++); p.text += ' ' + p.name; }
    return p;
  });

  const shortName = name.replace(/^uv_/, ''); // uv_walk -> dm_walk
  const fullName = NAME_OVERRIDES[name] || `dm_${shortName}`;
  const sigParts = params.length === 0 ? ['void'] : named.map(p => p.text);
  const args = named.map(p => p.name).join(', ');

  declLines.push(`DM_API ${ret} ${fullName}(${sigParts.join(', ')});`);

  const call = `${name}(${args})`; // name 本身已带 uv_ 前缀
  const callStmt = (ret === 'void') ? `${call};` : `return ${call};`;
  // Allman 风格:花括号独立成行,与手写代码保持一致
  implLines.push(`DM_API ${ret} ${fullName}(${sigParts.join(', ')})`);
  implLines.push(`{`);
  implLines.push(`  ${callStmt}`);
  implLines.push(`}`);
}

const typedefLines = types.map(t => `typedef uv_${t} ${dmTypeName(t)};`);
const constLines = constants.map(c => {
  const n = c.replace(/^UV_/, '');
  return `#define DM_${n} UV_${n}`;
});

const variadicNote = skippedVariadic.length
  ? [
      '/* 变参函数(C 无法前向传递 `...`)不在此生成,由 dm.c 手工适配:',
      ` *   ${skippedVariadic.join(', ')}`,
      ' */',
    ]
  : [];

const handwrittenNote = skippedHandwritten.length
  ? [
      '/* 以下函数由 dm.c 手工实现(生成器只保留其类型别名,不生成直通函数):',
      ` *   ${skippedHandwritten.join(', ')}`,
      ' */',
    ]
  : [];

// ---- 写入 include/dm/adapter.h(合并后的适配头文件) ----
fs.mkdirSync(path.dirname(ADAPTER_H), { recursive: true });
fs.writeFileSync(ADAPTER_H, [
  '/* 由 tools/gen_dm_adapters.js 自动生成 —— 请勿手动修改。 */',
  '/* 升级 libuv 后重新生成:  node tools/gen_dm_adapters.js */',
  '#ifndef DM_ADAPTER_H',
  '#define DM_ADAPTER_H',
  '',
  '#include <uv.h>',
  '#include <stdint.h>',
  '',
  '/* ====================================================================== */',
  '/* DM_API —— 可见性宏:控制 Windows 下 DLL 符号的导入/导出装饰符。        */',
  '/* 与 libuv 的 UV_EXTERN 对应;守卫 #ifndef DM_API 使本头文件可单独包含,  */',
  '/* dm.h 通过 #include <dm/adapter.h> 间接使用同一宏。                    */',
  '/* ====================================================================== */',
  '#ifndef DM_API',
  '#  if defined(_WIN32) && defined(DM_SHARED)',
  '  /* Windows 动态库分支 */',
  '#    if defined(DM_BUILDING_SHARED)',
  '    /* 正在构建共享库 dm 自身(定义 DM_BUILDING_SHARED):导出符号 */',
  '#      define DM_API __declspec(dllexport)',
  '#    else',
  '    /* 消费者链接共享库 dm(定义 DM_SHARED):导入符号 */',
  '#      define DM_API __declspec(dllimport)',
  '#    endif',
  '#  else',
  '  /* 静态库(如 dm_static)或非 Windows 平台:空宏,无装饰符 */',
  '#    define DM_API',
  '#  endif',
  '#endif',
  '',
  '#ifdef __cplusplus',
  'extern "C" {',
  '#endif',
  '',
  '/* ---- 类型映射 uv_* -> dm_* ---- */',
  ...typedefLines,
  '',
  '/* ---- 常量:每个 DM_* 都是对应 UV_* 的别名 ---- */',
  ...constLines,
  '',
  '/* ---- 函数适配:dm_<name> 封装 uv_<name> ---- */',
  ...variadicNote,
  ...handwrittenNote,
  ...declLines,
  '',
  '#ifdef __cplusplus',
  '}',
  '#endif',
  '',
  '#endif /* DM_ADAPTER_H */',
  '',
].join('\n'));

// ---- 写入 src/adapter/adapter.c(合并后的适配实现) ----
fs.mkdirSync(path.dirname(ADAPTER_C), { recursive: true });
fs.writeFileSync(ADAPTER_C, [
  '/* 由 tools/gen_dm_adapters.js 自动生成 —— 请勿手动修改。 */',
  '/* 升级 libuv 后重新生成:  node tools/gen_dm_adapters.js */',
  '/* 本文件保存全部生成的封装;dm.c 保存手写的自有 API(版本 + hello) */',
  ...variadicNote,
  ...handwrittenNote,
  '',
  '#include <dm.h>',
  '',
  ...implLines,
  '',
].join('\n'));

console.log(`decls:     ${decls.length}`);
console.log(`types:     ${types.length}`);
console.log(`constants: ${constants.length}`);
console.log(`skipped variadic: ${skippedVariadic.join(', ') || '(none)'}`);
