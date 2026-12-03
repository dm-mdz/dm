#!/usr/bin/env node
/*
 * adapt_uvtest_to_dm.js —— 把 test/dm-uvtest 下 libuv 测试里的公共 uv_* 接口
 * 替换为 dm_* 适配接口。
 *
 * 数据驱动自生成的适配层(public/core/dm/include):
 *   - 只替换"有 dm_* 对应物"的 uv_* token(函数、类型、回调);
 *   - UV_XXX 大写常量替换为 DM_XXX(有 DM_* 对应物时);
 *   - 内部 uv__* 与测试助手 uv_test_* 无 dm_* 对应,保持不动;
 *   - #include "uv.h" / <uv.h> 改为 <dm.h>。
 *
 * 转换前请先备份: cp -r test/dm-uvtest test/dm-uvtest.orig
 *
 * 可选参数:目标目录(缺省 test/dm-uvtest)。用于把转换结果写到别处做核对:
 *   node tools/adapt_uvtest_to_dm.js build/uvtest-check
 */

'use strict';

const fs = require('fs');
const path = require('path');

const ROOT = path.resolve(__dirname, '..');
const TEST_DIR = process.argv[2]
  ? path.resolve(process.argv[2])
  : path.join(ROOT, 'test', 'dm-uvtest');
const DM_INC = path.join(ROOT, 'public', 'core', 'dm', 'include');
const ADAPTER_H = path.join(DM_INC, 'dm', 'adapter.h');

/*
 * 1. 类型名映射 —— 以 adapter.h 的 typedef 行为准(权威、精确)。
 *
 * 注意:不能用「把 dm_ 前缀换回 uv_」反推。适配层的类型名带种类后缀
 * (dm_timer_st / dm_handle_type_et),反推会得到 uv_timer_st 这种不存在的名字,
 * 于是查表失败、`|| m` 静默保留原样 —— 产物看起来"转换完成"却全是 uv_* 类型。
 */
const adapterText = fs.readFileSync(ADAPTER_H, 'utf8');
const typeMap = {};
for (const m of adapterText.matchAll(/^typedef\s+uv_(\w+)\s+(dm\w*)\s*;/gm)) {
  typeMap[`uv_${m[1]}`] = m[2];
}

/* 2. 其余 dm_ 名字(函数/回调):前缀互换即可,名字本身不变 */
function collectLower(file) {
  if (!fs.existsSync(file)) return [];
  const t = fs.readFileSync(file, 'utf8');
  return [...new Set(t.match(/\bdm_[a-z0-9_]+\b/g) || [])];
}
const dmNames = new Set([
  ...collectLower(ADAPTER_H),
  ...collectLower(path.join(DM_INC, 'dm.h')),
]);

const uvToDm = { ...typeMap };
const claimed = new Set(Object.values(typeMap));   /* 类型别名已由 typedef 行给出 */
for (const dm of dmNames) {
  if (claimed.has(dm)) continue;                    /* 别再造出 uv_timer_st 这种假名字 */
  if (dm.startsWith('dm_uv_')) continue;            /* dm_uv_version* 的 uv 名是 uv_version*,无规律 */
  const guess = 'uv_' + dm.slice(3);
  if (!(guess in uvToDm)) uvToDm[guess] = dm;
}

/* 3. 自检:映射表必须真的建起来了,且关键对应关系正确。
 * 这一段就是为了让上面那个静默失效不可能再悄悄通过。 */
const SENTINEL = {
  uv_timer_t: 'dm_timer_st', uv_loop_t: 'dm_loop_st', uv_tcp_t: 'dm_tcp_st',
  uv_handle_t: 'dm_handle_st', uv_handle_type: 'dm_handle_type_et',
  uv_buf_t: 'dm_buf_st', uv_loop_close: 'dm_loop_close', uv_handle_type_name: 'dm_handle_type_name',
};
if (Object.keys(typeMap).length < 100) {
  console.error(`类型映射仅 ${Object.keys(typeMap).length} 条(预期 102):` +
                ` ${path.relative(ROOT, ADAPTER_H)} 的 typedef 行格式可能已变,请检查本脚本的正则。`);
  process.exit(1);
}
for (const [uv, dm] of Object.entries(SENTINEL)) {
  if (uvToDm[uv] !== dm) {
    console.error(`映射自检失败:${uv} -> ${uvToDm[uv]}(预期 ${dm})`);
    process.exit(1);
  }
}

/* 4. 收集 DM_ 大写常量 */
function collectUpper(file) {
  if (!fs.existsSync(file)) return [];
  const t = fs.readFileSync(file, 'utf8');
  return [...new Set(t.match(/\bDM_[A-Z0-9_]+\b/g) || [])];
}
const dmConsts = new Set([
  ...collectUpper(ADAPTER_H),
  ...collectUpper(path.join(DM_INC, 'dm.h')),
  ...collectUpper(path.join(DM_INC, 'dm', 'errno.h')),
]);
/* UV_XXX -> DM_XXX(仅当有 DM_ 对应物) */
const uvToDmConst = {};
for (const dm of dmConsts) {
  uvToDmConst['UV_' + dm.slice(3)] = dm;
}

console.log(`dm 名字(小写):${dmNames.size}  类型别名:${Object.keys(typeMap).length}` +
            `  常量(DM_):${dmConsts.size}`);

/* 5. 逐文件转换 */
function transform(content) {
  /* include:uv.h -> dm.h */
  content = content.replace(/#\s*include\s*[<"](uv\.h)[>"]/g, '#include <dm.h>');
  /* 小写 uv_xxx -> dm_xxx(uv__内部 与 uv_test_ 助手无对应,自动保留) */
  content = content.replace(/\buv_([a-z0-9_]+)\b/g, (m, s) => uvToDm['uv_' + s] || m);
  /* 大写 UV_XXX -> DM_XXX */
  content = content.replace(/\bUV_([A-Z0-9_]+)\b/g, (m, s) => uvToDmConst['UV_' + s] || m);
  return content;
}

/* 转换后必须一个都不剩:出现在产物里的类型别名键 = 映射没生效(静默失效的现场) */
const leftoverRe = new RegExp(
  '\\b(?:' + Object.keys(typeMap).map(k => k.replace(/[.*+?^${}()|[\]\\]/g, '\\$&'))
    .sort((a, b) => b.length - a.length).join('|') + ')\\b', 'g');

let changed = 0, total = 0;
const leftovers = [];
for (const f of fs.readdirSync(TEST_DIR)) {
  if (!/\.(c|h)$/.test(f)) continue;               /* 跳过 fixtures 等非源码 */
  const fp = path.join(TEST_DIR, f);
  const src = fs.readFileSync(fp, 'utf8');
  const out = transform(src);
  total++;
  const rest = [...new Set(out.match(leftoverRe) || [])];
  if (rest.length) leftovers.push(`${f}: ${rest.join(', ')}`);
  if (out !== src) {
    fs.writeFileSync(fp, out);
    changed++;
  }
}
console.log(`processed ${total} files, changed ${changed}`);

/* 硬失败:产物里仍残留本应被替换掉的 uv_* 类型名 */
if (leftovers.length) {
  console.error(`\n转换不完整:${leftovers.length} 个文件仍残留 uv_* 类型名(映射未生效):`);
  for (const l of leftovers.slice(0, 20)) console.error('  ' + l);
  if (leftovers.length > 20) console.error(`  ...还有 ${leftovers.length - 20} 个`);
  process.exitCode = 1;
}
