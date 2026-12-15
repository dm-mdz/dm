#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
DM_simple 构建、编码规范与五层架构依赖自动门禁（22 项静态检查）。
用法：
  python3 build.py check                             运行全部 22 项门禁
  python3 test/bld/check_bld.py                      运行全部 22 项门禁
  python3 test/bld/check_bld.py --root <path>        以指定消费仓根目录运行门禁
  python3 test/bld/check_bld.py --layer [--root <p>] 仅运行 T-LAYER-01 静态层级依赖卡口
  python3 test/bld/check_bld.py --self-test          运行 T-LAYER-01/T-RULE-06 红线拦截与合法跨层放行自测

检查项：
  T-BLD-03    DM（public/core/dm）里不含上层业务词
  T-BLD-05    格式：clang-format 检查全仓手写代码零差异（豁免自动生成 adapter 与第三方子模块）
  T-BLD-06    dm 核心中非 inline static 函数均带 dm__ 前缀
  T-BLD-07    dm 核心不包含 plug / src 头文件
  T-BLD-08    全仓自有源码/头文件统一 LF 行尾（无 CRLF、无 UTF-8 BOM）
  T-BLD-09    全仓自有手写源码/头文件顶部统一标准 Doxygen 横幅（/** + *** + @file + @brief）
  T-BLD-10    C++20 公共头文件卫生检查（clang++/g++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only）
  T-BLD-11    主代码目录（public/core/dm, public/plug, src）严禁混入测试文件、测试头或测试条件宏
  T-LOG-16    dm 核心与 src 中禁止裸打印（printf / puts / fprintf(stdout)）
  T-RULE-01   dm / plug / src 单个手写 .c 文件不超过 2200 行
  T-RULE-02   src/ 与 public/ext/*/src/ 中仅 plat/ 目录允许出现 OS 平台宏（_WIN32 / __APPLE__ / __linux__）
  T-RULE-03   禁止危险 C 字符串函数、位运算大小写比较（| 0x20）与裸 += snprintf（含跨行）
  T-RULE-04   src/ 中禁止直调系统 malloc/calloc/realloc/strdup/free（须用 dm_*）
  T-RULE-05   dm / plug / src 单函数体不超过 150 行
  T-RULE-06   公共头 / plug / src 禁止 <uv.h> / uv_* 泄露（单文件白名单 plug_client.c）；
              全仓禁止 <mbedtls/*> / mbedtls_* 泄露（仅单文件放行 plug_client.c 与 proto/tls.c）；
              dm/include 额外禁止 13 类 OS 头文件（dm.h 中 #include <dm/adapter.h> 桥接除外）
  T-RULE-07   dm / plug / src 非 static 全局变量须带 g_ 前缀
  T-RULE-08   dm/include / plug/*/include / src 公共头函数参数须标注 dm_in / dm_out / dm_io
  T-RULE-09   dm / plug / src 函数控制流嵌套深度不超过 4 层
  T-RULE-10   dm / plug / src 控制语句（if / for / while / else）必须带花括号 {}
  T-RULE-11   dm/include / plug / src 头文件函数声明参数不超过 5 个
  T-RULE-12   dm / plug / src 手写 typedef 后缀规范（struct _st、前向 _t/_h/_st、enum _et、union _ut、函数指针 _cb/_fn/_func）
  T-LAYER-01  五层架构静态层级依赖卡口（adapter / infra / service / link+proto / dm/scenario / dm_plug / src）
"""
import os
import posixpath
import re
import shutil
import subprocess
import sys
import tempfile

SCRIPT_ROOT = os.path.normpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), "..", ".."))
ROOT = SCRIPT_ROOT
DM_CORE = os.path.join(ROOT, "public", "core", "dm")
EXT = os.path.join(ROOT, "public", "ext")
PLUG = os.path.join(ROOT, "public", "plug")
SRC = os.path.join(ROOT, "src")
TEST = os.path.join(ROOT, "test")
CLANG_FORMAT = os.environ.get("CLANG_FORMAT", "clang-format")

GEN_ADAPTER_FILES = frozenset((
    "public/core/dm/include/dm/adapter.h",
    "public/core/dm/src/adapter/adapter.c",
))

FORMAT_GLOBS = [
    "public/core/dm/*.c", "public/core/dm/*.h",
    "public/core/mbedtls_user_config.h",
    "public/core/threading_alt.h",
    "public/core/mbedtls_win_lock.c",
    "public/ext/*.c", "public/ext/*.h",
    "public/plug/*.c", "public/plug/*.h",
    "src/*.c", "src/*.h",
    "test/*.c", "test/*.h",
    ":(exclude)public/core/dm/include/dm/adapter.h",
    ":(exclude)public/core/dm/src/adapter/adapter.c",
    ":(exclude)public/core/libuv/*",
    ":(exclude)public/core/mbedtls/*",
    ":(exclude)public/ext/third_party/*",
    ":(exclude)test/dm-uvtest/*",
]

THIRD_PARTY_PREFIXES = (
    "public/core/libuv/",
    "public/core/mbedtls/",
    "public/ext/third_party/",
    "test/dm-uvtest/",
)

MAX_C_LINES = 2200
MAX_FUNC_LINES = 150
MAX_NESTING_DEPTH = 4
MAX_FUNC_PARAMS = 5

# C 标准库白名单（供 dm_plug 零库依赖铁律校验）
C_STD_HEADERS = frozenset((
    "assert.h", "complex.h", "ctype.h", "errno.h", "fenv.h", "float.h",
    "inttypes.h", "iso646.h", "limits.h", "locale.h", "math.h", "setjmp.h",
    "signal.h", "stdalign.h", "stdarg.h", "stdatomic.h", "stdbool.h",
    "stddef.h", "stdint.h", "stdio.h", "stdlib.h", "stdnoreturn.h",
    "string.h", "tgmath.h", "threads.h", "time.h", "uchar.h", "wchar.h",
    "wctype.h",
))

# 单遍 C 词法正则：优先识别尖括号 #include <...>(防把 // 误判为单行注释)，正确区分字符串/字符字面量与注释
_C_LEX_RE = re.compile(
    r"(?P<anginc>#\s*include\s*<[^>\n]+>)"
    r'|(?P<str>"(?:\\.|[^"\\])*")'
    r"|(?P<chr>'(?:\\.|[^'\\])*')"
    r"|(?P<blk>/\*.*?\*/)"
    r"|(?P<line>//[^\n]*)",
    re.S,
)


def rel(path, root=ROOT):
    try:
        return os.path.relpath(path, root).replace("\\", "/")
    except ValueError:
        return path.replace("\\", "/")


def our_files(base, exts=(".c", ".h"), skip_gen=True, root=ROOT):
    if not os.path.isdir(base):
        return
    for dirpath, dirs, files in os.walk(base):
        rdir = rel(dirpath, root=root)
        if rdir == "public/core":
            dirs[:] = [d for d in dirs if d not in ("libuv", "mbedtls")]
        elif rdir == "public/ext":
            dirs[:] = [d for d in dirs if d != "third_party"]
        for name in sorted(files):
            if not name.endswith(exts):
                continue
            full = os.path.join(dirpath, name)
            rpath = rel(full, root=root)
            if any(rpath.startswith(p) for p in THIRD_PARTY_PREFIXES):
                continue
            if skip_gen and rpath in GEN_ADAPTER_FILES:
                continue
            yield full


def strip_comments(text, blank_strings=False):
    """精准去除 C 注释并保留行号；blank_strings=True 时将字符串/字符字面量内容替换为空格。"""
    def _repl(m):
        if m.group("anginc") is not None:
            return m.group(0)
        if m.group("blk") is not None:
            return "\n" * m.group("blk").count("\n")
        if m.group("line") is not None:
            return ""
        lit = m.group(0)
        if not blank_strings:
            return lit
        q = lit[0]
        return q + re.sub(r"[^\n]", " ", lit[1:-1]) + q

    return _C_LEX_RE.sub(_repl, text)


_EXTERN_C_OPEN_RE = re.compile(
    r'#\s*ifdef\s+__cplusplus\s+extern\s+"[^"]*"\s*\{\s*#\s*endif', re.S
)
_EXTERN_C_CLOSE_RE = re.compile(
    r'#\s*ifdef\s+__cplusplus\s*\}\s*#\s*endif', re.S
)


def strip_extern_c(clean_text):
    '''去掉 #ifdef __cplusplus extern "C" { #endif 包装并保留行号，防大括号深度偏移为 1。'''
    clean_text = _EXTERN_C_OPEN_RE.sub(lambda m: "\n" * m.group(0).count("\n"), clean_text)
    clean_text = _EXTERN_C_CLOSE_RE.sub(lambda m: "\n" * m.group(0).count("\n"), clean_text)
    return clean_text


def code_lines(path, blank_strings=False, splice=False):
    """去掉注释以后的行（行号，内容）；splice=True 时先合并反斜杠续行防绕过。"""
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    if splice:
        text = _splice_continuations(text)
    return list(enumerate(strip_comments(text, blank_strings=blank_strings).split("\n"), 1))


def _strip_preprocessor(clean_text):
    """去掉以 # 开头的预处理指令（含反斜杠续行）并保留行号。"""
    out = []
    in_pp = False
    for line in clean_text.split("\n"):
        if in_pp:
            out.append("")
            in_pp = line.rstrip().endswith("\\")
        elif line.lstrip().startswith("#"):
            out.append("")
            in_pp = line.rstrip().endswith("\\")
        else:
            out.append(line)
    return "\n".join(out)


def _flatten_header_top(raw_txt):
    """抹掉头文件中顶层大括号体并保留行号；顶层闭合 '}' 替换为 ';'，防止 inline 函数头吞并后续声明。"""
    top_chars = []
    bdepth = 0
    for ch in raw_txt:
        if ch == "{":
            bdepth += 1
            top_chars.append(" ")
        elif ch == "}":
            if bdepth == 1:
                top_chars.append(";")
            else:
                top_chars.append(" ")
            bdepth = max(0, bdepth - 1)
        elif bdepth == 0:
            top_chars.append(ch)
        elif ch == "\n":
            top_chars.append("\n")
        else:
            top_chars.append(" ")
    return "".join(top_chars)


def check_words(dm_core=None, root=None):
    root = ROOT if root is None else root
    dm_core = os.path.join(root, "public", "core", "dm") if dm_core is None else dm_core
    bad = []
    word = re.compile(r"\b(chat|harness|bot)\b", re.I)
    for path in our_files(dm_core, root=root):
        with open(path, encoding="utf-8", errors="replace") as f:
            for no, line in enumerate(f, 1):
                if word.search(line):
                    bad.append(f"{rel(path, root=root)}:{no}: {line.strip()}")
    return bad


def check_format(root=None):
    root = ROOT if root is None else root
    if shutil.which(CLANG_FORMAT) is None:
        return [f"SKIP/MISSING: clang-format binary not found ({CLANG_FORMAT})"]
    in_git = subprocess.run(
        ["git", "rev-parse", "--is-inside-work-tree"],
        cwd=root, capture_output=True, text=True,
    ).returncode == 0
    if in_git:
        res = subprocess.run(
            ["git", "ls-files", "--cached", "--others", "--exclude-standard"] + FORMAT_GLOBS,
            cwd=root, capture_output=True, text=True, check=True,
        )
        files = [f for f in res.stdout.splitlines() if f and os.path.isfile(os.path.join(root, f))]
    else:
        files = []
        for base in (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "public", "plug"),
            os.path.join(root, "src"),
            os.path.join(root, "test"),
        ):
            for p in our_files(base, exts=(".c", ".h"), skip_gen=True, root=root):
                files.append(rel(p, root=root))
    if not files:
        return []
    style_arg = []
    if not os.path.isfile(os.path.join(root, ".clang-format")):
        fallback_cfg = os.path.join(SCRIPT_ROOT, ".clang-format")
        if os.path.isfile(fallback_cfg):
            style_arg = [f"--style=file:{fallback_cfg}"]
    out = subprocess.run([CLANG_FORMAT, "--dry-run", "--Werror"] + style_arg + files, cwd=root,
                         capture_output=True, text=True)
    msgs = [l for l in out.stderr.splitlines() if "warning:" in l or "error:" in l]
    if out.returncode != 0 and not msgs:
        return [f"clang-format exited {out.returncode}: {(out.stderr or out.stdout).strip()}"]
    return msgs


def check_static_prefix(root=None):
    root = ROOT if root is None else root
    bad = []
    # 剥除函数体后匹配顶层非 inline static 函数（含跨行返回类型与声明），排除函数指针变量 (*name)
    sig = re.compile(
        r"(?:^|;)\s*static\s+(?!inline\b)([^;=()]+?)\b([A-Za-z_]\w*)\s*\((?!\s*\*)[^;{}]*\)\s*;",
        re.M | re.S,
    )
    skip_names = frozenset((
        "const", "volatile", "struct", "union", "enum", "unsigned", "signed",
        "long", "short", "void", "int", "char", "float", "double", "return",
        "if", "for", "while", "switch", "sizeof", "_Static_assert",
    ))
    targets = (
        (os.path.join(root, "public", "core", "dm"), "dm__"),
        (os.path.join(root, "public", "ext"), "dm__"),
        (os.path.join(root, "public", "plug", "dm_plug"), "dm__plug_"),
        (os.path.join(root, "public", "plug", "cmddm"), "dm__cmddm_"),
    )
    for base, prefix in targets:
        for path in our_files(base, root=root):
            with open(path, encoding="utf-8", errors="replace") as f:
                raw = f.read()
            clean = _strip_preprocessor(strip_extern_c(strip_comments(raw, blank_strings=True)))
            flat = _flatten_header_top(clean)
            for m in sig.finditer(flat):
                lead = m.group(1)
                name = m.group(2)
                if name in skip_names:
                    continue
                if re.search(r"\binline\b", lead):
                    continue
                if not name.startswith(prefix):
                    line_no = flat.count("\n", 0, m.start(2)) + 1
                    bad.append(
                        f"{rel(path, root=root)}:{line_no}: static function '{name}' "
                        f"must start with '{prefix}'"
                    )
    return bad


def check_includes(dm_core=None, root=None):
    root = ROOT if root is None else root
    dm_core = os.path.join(root, "public", "core", "dm") if dm_core is None else dm_core
    bad = []
    inc = re.compile(r'#\s*include\s*[<"]([^>"]+)[>"]')
    for path in our_files(dm_core, root=root):
        for no, line in code_lines(path):
            m = inc.search(line)
            if m and re.match(
                r"(\.\./)*(plug|src)/|^(plug|cmddm|dm_plug)/|^(?:plug|plug_client|cmddm|cmddm_internal)\.h$",
                m.group(1),
            ):
                bad.append(f"{rel(path, root=root)}:{no}: {line.strip()}")
    return bad


def check_prints(bases=None, root=None):
    root = ROOT if root is None else root
    if bases is None:
        bases = (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "src"),
        )
    bad = []
    pat = re.compile(r"\b(printf|puts)\s*\(|fprintf\s*\(\s*stdout")
    for base in bases:
        for path in our_files(base, root=root):
            for no, line in code_lines(path, blank_strings=True):
                if pat.search(line):
                    bad.append(f"{rel(path, root=root)}:{no}: {line.strip()}")
    return bad


def check_lf_eol(bases=None, root=None):
    root = ROOT if root is None else root
    if bases is None:
        bases = (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "public", "plug"),
            os.path.join(root, "src"),
            os.path.join(root, "test"),
        )
    bad = []
    extra = [
        os.path.join(root, "public", "core", "mbedtls_user_config.h"),
        os.path.join(root, "public", "core", "threading_alt.h"),
        os.path.join(root, "public", "core", "mbedtls_win_lock.c"),
    ]
    paths = []
    for base in bases:
        paths.extend(our_files(base, exts=(".c", ".h"), skip_gen=False, root=root))
    for p in extra:
        if os.path.isfile(p):
            paths.append(p)
    for path in paths:
        rpath = rel(path, root=root)
        with open(path, "rb") as f:
            data = f.read()
        if data.startswith(b"\xef\xbb\xbf"):
            bad.append(f"{rpath}: contains UTF-8 BOM (must be UTF-8 without BOM)")
        if b"\r" in data:
            bad.append(f"{rpath}: contains CR/CRLF (must be LF)")
    return bad


def check_file_banners(bases=None, root=None):
    root = ROOT if root is None else root
    if bases is None:
        bases = (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "public", "plug"),
            os.path.join(root, "src"),
            os.path.join(root, "test"),
        )
    bad = []
    extra = [
        os.path.join(root, "public", "core", "mbedtls_user_config.h"),
        os.path.join(root, "public", "core", "threading_alt.h"),
        os.path.join(root, "public", "core", "mbedtls_win_lock.c"),
    ]
    paths = []
    for base in bases:
        paths.extend(our_files(base, exts=(".c", ".h"), skip_gen=True, root=root))
    for p in extra:
        if os.path.isfile(p):
            paths.append(p)
    for path in paths:
        rpath = rel(path, root=root)
        with open(path, encoding="utf-8", errors="replace") as f:
            lines = f.read().splitlines()
        head = "\n".join(lines[:20])
        starts_ok = (
            len(lines) >= 5
            and lines[0].strip() == "/**"
            and lines[1].strip().startswith("********")
        )
        if not (starts_ok and ("@file" in head) and ("@brief" in head)):
            bad.append(f"{rpath}: missing standard top Doxygen banner (/** + *** + @file + @brief)")
    return bad


def check_file_lines(bases=None, root=None):
    root = ROOT if root is None else root
    if bases is None:
        bases = (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "src"),
            os.path.join(root, "public", "plug"),
        )
    bad = []
    for base in bases:
        for path in our_files(base, exts=(".c",), root=root):
            with open(path, encoding="utf-8", errors="replace") as f:
                text = f.read()
            if "DM_ALLOW_LONG_FILE" in text:
                continue
            count = len(text.splitlines())
            if count > MAX_C_LINES:
                bad.append(f"{rel(path, root=root)}: {count} lines (limit {MAX_C_LINES})")
    return bad


def check_os_macros(src=None, root=None):
    root = ROOT if root is None else root
    bases = [os.path.join(root, "src"), os.path.join(root, "public", "ext")] if src is None else [src]
    bad = []
    pat = re.compile(r"#\s*(if|ifdef|ifndef|elif)\b.*\b(_WIN32|WIN32|__APPLE__|__linux__)\b")
    for base in bases:
        if not os.path.isdir(base):
            continue
        for path in our_files(base, root=root):
            rpath = rel(path, root=root)
            if rpath.startswith("src/plat/"):
                continue
            if rpath.startswith("public/ext/"):
                parts = rpath.split("/")
                if len(parts) < 5 or parts[3] != "src" or parts[4] == "plat":
                    continue
            for no, line in code_lines(path, blank_strings=True):
                if pat.search(line):
                    bad.append(f"{rpath}:{no}: {line.strip()}")
    return bad


def check_unsafe_c(bases=None, root=None):
    root = ROOT if root is None else root
    if bases is None:
        bases = (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "public", "plug"),
            os.path.join(root, "src"),
        )
    bad = []
    banned = re.compile(r"\b(strcpy|strcat|sprintf|vsprintf|gets)\s*\(")
    bithack = re.compile(r"(?:\|\s*=?\s*0[xX]20[uUlL]*\b|\b0[xX]20[uUlL]*\s*\|)")
    bare_snprintf_add = re.compile(r"\+=\s*(?:\([^)]*\)\s*)?v?snprintf\s*\(", re.S)
    for base in bases:
        for path in our_files(base, root=root):
            with open(path, encoding="utf-8", errors="replace") as f:
                raw = f.read()
            clean = strip_comments(raw, blank_strings=True)
            lines = clean.split("\n")
            for no, line in enumerate(lines, 1):
                if banned.search(line):
                    bad.append(f"{rel(path, root=root)}:{no}: banned function -> {line.strip()}")
                elif bithack.search(line):
                    bad.append(f"{rel(path, root=root)}:{no}: unsafe '| 0x20' case-fold -> {line.strip()}")
            for m in bare_snprintf_add.finditer(clean):
                no = clean.count("\n", 0, m.start()) + 1
                snippet = " ".join(m.group(0).split())
                bad.append(f"{rel(path, root=root)}:{no}: bare '+= snprintf' -> {snippet}")
    return bad


RAW_MALLOC_WHITELIST = frozenset((
    "public/core/dm/src/infra/mem.c",
    "public/core/dm/src/adapter/adapter.c",
))


def check_raw_malloc(bases=None, root=ROOT):
    if bases is None:
        bases = (
            os.path.join(root, "src"),
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
        )
    bad = []
    pat = re.compile(r"\b(malloc|calloc|realloc|strdup|free)\s*\(")
    for base in bases:
        for path in our_files(base, root=root):
            rpath = rel(path, root=root)
            if rpath in RAW_MALLOC_WHITELIST:
                continue
            for no, line in code_lines(path, blank_strings=True):
                if pat.search(line):
                    bad.append(f"{rpath}:{no}: direct heap call -> {line.strip()}")
    return bad


def check_func_lines(bases=None, root=ROOT):
    if bases is None:
        bases = (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "src"),
            os.path.join(root, "public", "plug"),
        )
    bad = []
    kw = re.compile(r"^(if|for|while|switch|else|do|struct|union|enum|typedef)\b")
    for base in bases:
        for path in our_files(base, exts=(".c", ".h"), skip_gen=True, root=root):
            with open(path, encoding="utf-8", errors="replace") as f:
                raw = f.read()
            raw_lines = raw.split("\n")
            lines = _strip_preprocessor(strip_extern_c(strip_comments(raw, blank_strings=True))).split("\n")
            in_fn = False
            fn_start = 0
            fn_sig = ""
            fn_allow = False
            depth = 0
            for idx, line in enumerate(lines, 1):
                if not in_fn:
                    if depth == 0 and line.strip() == "{":
                        parts = []
                        paren_depth = 0
                        saw_close = False
                        sig_top = idx - 1
                        for j in range(idx - 2, max(-1, idx - 20), -1):
                            s = lines[j].strip()
                            if not s:
                                continue
                            if not saw_close:
                                if not s.endswith(")"):
                                    break
                                saw_close = True
                            parts.append(s)
                            sig_top = j + 1
                            paren_depth += s.count(")") - s.count("(")
                            if saw_close and paren_depth <= 0 and "(" in s:
                                if j > 0 and lines[j - 1].strip() and not lines[j - 1].strip().endswith((";", "}", "{")):
                                    parts.append(lines[j - 1].strip())
                                    sig_top = j
                                break
                        prev = " ".join(reversed(parts)).strip()
                        if saw_close and paren_depth == 0 and "(" in prev and not kw.match(prev):
                            in_fn = True
                            fn_start = idx
                            fn_sig = prev[:64]
                            ctx = "\n".join(raw_lines[max(0, sig_top - 4):idx])
                            fn_allow = "DM_ALLOW_LONG_FUNC" in ctx
                            depth = 1
                            continue
                    depth += line.count("{") - line.count("}")
                    if depth < 0:
                        depth = 0
                else:
                    depth += line.count("{") - line.count("}")
                    if depth <= 0:
                        length = idx - fn_start + 1
                        if length > MAX_FUNC_LINES and not fn_allow:
                            bad.append(
                                f"{rel(path, root=root)}:{fn_start}-{idx}: {length} lines "
                                f"(limit {MAX_FUNC_LINES}) -> {fn_sig}"
                            )
                        in_fn = False
                        depth = 0
    return bad


UV_LEAK_WHITELIST = frozenset((
    "public/plug/dm_plug/src/plug_client.c",
))

# dm.c / infra/mem.c 仅允许这两处变参/全局分配器直通桥接，禁止引入 <uv.h> 或其他 uv_* 调用
DM_UV_BRIDGE_SYMS = {
    "public/core/dm/src/dm.c": frozenset(("uv_loop_configure", "uv_replace_allocator")),
    "public/core/dm/src/infra/mem.c": frozenset(("uv_replace_allocator",)),
}

MBEDTLS_LEAK_WHITELIST = frozenset((
    "public/plug/dm_plug/src/plug_client.c",
    "public/core/dm/src/link/proto/tls.c",
    "public/ext/crypto/src/crypto.c",
))


def _ext_pub_inc_dirs(root):
    out = []
    ext_root = os.path.join(root, "public", "ext")
    if os.path.isdir(ext_root):
        for mod in sorted(os.listdir(ext_root)):
            if mod == "third_party":
                continue
            inc_d = os.path.join(ext_root, mod, "include")
            if os.path.isdir(inc_d):
                out.append(inc_d)
    return out


def check_no_uv_leak(bases=None, pub_inc_bases=None, mbedtls_bases=None, root=ROOT):
    if bases is None:
        bases = (
            os.path.join(root, "src"),
            os.path.join(root, "public", "plug"),
            os.path.join(root, "public", "core", "dm", "include"),
            os.path.join(root, "public", "core", "dm", "src"),
            os.path.join(root, "public", "ext"),
        )
    if pub_inc_bases is None:
        pub_inc_bases = tuple(
            [os.path.join(root, "public", "core", "dm", "include")] + _ext_pub_inc_dirs(root)
        )
    if mbedtls_bases is None:
        mbedtls_bases = (
            os.path.join(root, "src"),
            os.path.join(root, "public", "plug"),
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
        )
    all_pub_inc_bases = list(pub_inc_bases)
    plug_root = os.path.join(root, "public", "plug")
    if os.path.isdir(plug_root):
        for mod in sorted(os.listdir(plug_root)):
            inc_d = os.path.join(plug_root, mod, "include")
            if os.path.isdir(inc_d):
                all_pub_inc_bases.append(inc_d)

    bad = []
    inc_uv = re.compile(
        r'#\s*include\s*[<"](?:[^>"]*/)?(?:uv\.h|uv/[^>"]+\.h)[>"]'
    )
    inc_dm_priv = re.compile(
        r'#\s*include\s*[<"](?:[^>"]*/)?(?:uv_adapter\.h|adapter\.h|dm_internal\.h)[>"]'
    )
    dm_bridge_inc = re.compile(r'^\s*#\s*include\s*<dm/adapter\.h>\s*$')
    uv_sym = re.compile(r"\b(?:uv|UV)_[A-Za-z0-9_]+")
    inc_mbedtls = re.compile(
        r'#\s*include\s*[<"](?:[^>"]*/)?(?:mbedtls|psa)/[^>"]+\.h[>"]'
    )
    mbedtls_sym = re.compile(r"\b(?:mbedtls|MBEDTLS|psa|PSA)_[A-Za-z0-9_]+")
    inc_ext_3p = re.compile(
        r'#\s*include\s*[<"](?:[^>"]*/)?(?:llhttp|sqlite3|sqlite3ext|yyjson|monocypher|monocypher-ed25519)\.h[>"]',
        re.I,
    )
    inc_sys_leak = re.compile(
        r'#\s*include\s*[<"]'
        r'(?:winsock\.h|winsock2\.h|ws2tcpip\.h|ws2def\.h|windows\.h|winbase\.h|'
        r'pthread\.h|netinet/[^>"]+\.h|sys/socket\.h|sys/un\.h|'
        r'arpa/inet\.h|netdb\.h|ifaddrs\.h)[>"]',
        re.I,
    )
    inc_stdatomic = re.compile(r'#\s*include\s*[<"](?:[^>"]*/)?stdatomic\.h[>"]')
    atomic_kw = re.compile(r"\b_Atomic\b")

    for base in bases:
        for path in our_files(base, root=root):
            rpath = rel(path, root=root)
            uv_allowed = rpath in UV_LEAK_WHITELIST
            bridge_syms = DM_UV_BRIDGE_SYMS.get(rpath)
            for no, line in code_lines(path, blank_strings=False, splice=True):
                if rpath == "public/core/dm/include/dm.h" and dm_bridge_inc.match(line):
                    continue
                if inc_dm_priv.search(line):
                    bad.append(f"{rpath}:{no}: forbidden internal adapter header -> {line.strip()}")
                elif not uv_allowed and inc_uv.search(line):
                    bad.append(f"{rpath}:{no}: forbidden libuv header -> {line.strip()}")
            if not uv_allowed:
                for no, line in code_lines(path, blank_strings=True, splice=True):
                    syms = uv_sym.findall(line)
                    if bridge_syms is not None:
                        syms = [s for s in syms if s not in bridge_syms]
                    if syms:
                        bad.append(f"{rpath}:{no}: forbidden uv_*/UV_* symbol -> {line.strip()}")
    for base in mbedtls_bases:
        for path in our_files(base, root=root):
            rpath = rel(path, root=root)
            if rpath in MBEDTLS_LEAK_WHITELIST:
                continue
            for no, line in code_lines(path, blank_strings=False, splice=True):
                if inc_mbedtls.search(line):
                    bad.append(f"{rpath}:{no}: forbidden mbedtls/psa header -> {line.strip()}")
            for no, line in code_lines(path, blank_strings=True, splice=True):
                if mbedtls_sym.search(line):
                    bad.append(f"{rpath}:{no}: forbidden mbedtls_*/MBEDTLS_*/psa_*/PSA_* symbol -> {line.strip()}")
    for base in pub_inc_bases:
        for path in our_files(base, root=root):
            rpath = rel(path, root=root)
            for no, line in code_lines(path, blank_strings=False, splice=True):
                if inc_sys_leak.search(line):
                    bad.append(f"{rpath}:{no}: forbidden OS header in public include -> {line.strip()}")
                if inc_ext_3p.search(line):
                    bad.append(f"{rpath}:{no}: forbidden ext 3rd-party header in public include -> {line.strip()}")
    for base in all_pub_inc_bases:
        for path in our_files(base, exts=(".h",), skip_gen=True, root=root):
            rpath = rel(path, root=root)
            for no, line in code_lines(path, blank_strings=False, splice=True):
                if inc_stdatomic.search(line):
                    bad.append(f"{rpath}:{no}: forbidden <stdatomic.h> in public header -> {line.strip()}")
            for no, line in code_lines(path, blank_strings=True, splice=True):
                if atomic_kw.search(line):
                    bad.append(f"{rpath}:{no}: forbidden _Atomic in public header -> {line.strip()}")
    return bad


def check_global_prefix(bases=None, root=ROOT):
    if bases is None:
        bases = (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "src"),
            os.path.join(root, "public", "plug"),
        )
    bad = []
    skip_top_kw = re.compile(r"^(?:extern|typedef|return|case|default)\b")
    static_const_re = re.compile(r"^(?:static\s+const|const\s+static)\b")
    static_inline_re = re.compile(r"^(?:static\s+inline|inline\s+static)\b")
    decl_pat = re.compile(
        r"^(?:(?:static|const|volatile|_Atomic|_Thread_local)\s+)*"
        r"(?:(?:struct|union|enum)\s+[A-Za-z_]\w*|(?:(?:unsigned|signed|long|short)\s+)*[A-Za-z_]\w*)"
        r"(?:\s*(?:\*+\s*(?:const\s+|volatile\s+)*)|\s+)"
        r"([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?\s*(?:=|;)"
    )
    for base in bases:
        for path in our_files(base, exts=(".c",), root=root):
            depth = 0
            in_init_depth = -1
            with open(path, encoding="utf-8", errors="replace") as f:
                clean = _strip_preprocessor(strip_extern_c(strip_comments(f.read(), blank_strings=True)))
            for no, line in enumerate(clean.split("\n"), 1):
                s = line.strip()
                if s and not s.startswith("#"):
                    if depth == 0:
                        if not skip_top_kw.match(s) and not static_const_re.match(s) and not static_inline_re.match(s):
                            head = s.split("=", 1)[0]
                            if "(" not in head and "{" not in head:
                                m = decl_pat.match(s)
                                if m and not m.group(1).startswith("g_"):
                                    kind = "static global" if s.startswith("static") else "non-static global"
                                    bad.append(
                                        f"{rel(path, root=root)}:{no}: {kind} '{m.group(1)}' missing g_ prefix"
                                    )
                    elif in_init_depth < 0 and s.startswith("static") and re.match(r"^static\b", s):
                        if not static_const_re.match(s) and not static_inline_re.match(s):
                            head = s.split("=", 1)[0]
                            if "(" not in head and "{" not in head:
                                m = decl_pat.match(s)
                                if m and not m.group(1).startswith("s_"):
                                    bad.append(
                                        f"{rel(path, root=root)}:{no}: function-local static '{m.group(1)}' missing s_ prefix"
                                    )
                opens = line.count("{")
                closes = line.count("}")
                if depth == 0 and opens > 0 and ("=" in line or s.startswith(("struct", "union", "enum", "typedef"))):
                    in_init_depth = 0
                depth += opens - closes
                if depth <= 0:
                    depth = 0
                    in_init_depth = -1
    return bad


def check_param_direction(bases=None, root=None):
    root = ROOT if root is None else root
    if bases is None:
        bases = [
            os.path.join(root, "public", "core", "dm", "include"),
            os.path.join(root, "public", "plug", "cmddm", "include"),
            os.path.join(root, "public", "plug", "dm_plug", "include"),
            os.path.join(root, "src"),
        ] + _ext_pub_inc_dirs(root)
    bad = []
    decl_re = re.compile(
        r"^(?!\s*typedef\b)\s*(?:DM_API\s+)?[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*"
        r"\(([^;{}]*?)\)\s*(?:(?:DM_PRINTF_FMT|__attribute__)\s*\([^;{}]*\)\s*)*;",
        re.M,
    )
    dir_re = re.compile(r"^(?:dm_in|dm_out|dm_io)\b")
    for base in bases:
        for path in our_files(base, exts=(".h",), root=root):
            with open(path, encoding="utf-8", errors="replace") as f:
                raw_txt = _strip_preprocessor(strip_extern_c(strip_comments(f.read(), blank_strings=True)))
            txt = _flatten_header_top(raw_txt)
            for m in decl_re.finditer(txt):
                sig = m.group(0)
                if re.match(r"^\s*extern\b[^;()]*\(\s*\*", sig):
                    continue
                name = m.group(1)
                params = m.group(2).strip()
                if name in ("typedef", "return", "if", "for", "while", "switch") or params in ("", "void"):
                    continue
                parts, depth, cur = [], 0, []
                for ch in params:
                    if ch == "(":
                        depth += 1
                    elif ch == ")":
                        depth -= 1
                    if ch == "," and depth == 0:
                        parts.append("".join(cur).strip())
                        cur = []
                    else:
                        cur.append(ch)
                if cur:
                    parts.append("".join(cur).strip())
                missing = [pt for pt in parts if pt and pt != "..." and not dir_re.match(pt)]
                if missing:
                    bad.append(f"{rel(path, root=root)}: {name}() missing dm_in/dm_out/dm_io on {missing[0]!r}")
    return bad


_C_TOK_RE = re.compile(r"[A-Za-z_]\w*|[{}()\[\];=,:?]")
_CTRL_PARENS_KW = frozenset(("if", "for", "while", "switch"))
_FOREACH_MACRO_RE = re.compile(r"^DM_[A-Z0-9_]*FOREACH[A-Z0-9_]*$")
_NON_FN_KW = frozenset(("if", "for", "while", "switch", "else", "do", "struct", "union", "enum", "typedef", "return"))


def _tokenize_c(clean_text):
    tokens = []
    for line_no, line in enumerate(clean_text.split("\n"), 1):
        for m in _C_TOK_RE.finditer(line):
            tokens.append((m.group(0), line_no))
    return tokens


def _match_open_paren_back(tokens, close_idx):
    depth = 0
    for j in range(close_idx, -1, -1):
        t = tokens[j][0]
        if t == ")":
            depth += 1
        elif t == "(":
            depth -= 1
            if depth == 0:
                return j
    return -1


def _match_close_paren_fwd(tokens, open_idx):
    depth = 0
    for j in range(open_idx, len(tokens)):
        t = tokens[j][0]
        if t == "(":
            depth += 1
        elif t == ")":
            depth -= 1
            if depth == 0:
                return j
    return -1


def _classify_open_brace(tokens, i, brace_stack):
    if brace_stack and brace_stack[-1] == "init":
        return "init", ""
    prev = tokens[i - 1][0] if i > 0 else ""
    if not brace_stack:
        if prev == ")":
            open_p = _match_open_paren_back(tokens, i - 1)
            if open_p > 0:
                fn_tok = tokens[open_p - 1][0]
                if fn_tok not in _NON_FN_KW and re.match(r"^[A-Za-z_]\w*$", fn_tok):
                    return "fn", fn_tok
        return "init", ""
    if prev == "do":
        return "ctrl_do", ""
    if prev == "else":
        return "ctrl", ""
    if prev == ")":
        open_p = _match_open_paren_back(tokens, i - 1)
        if open_p > 0:
            ctrl_tok = tokens[open_p - 1][0]
            if ctrl_tok in _CTRL_PARENS_KW or _FOREACH_MACRO_RE.match(ctrl_tok):
                return "ctrl", ""
        return "init", ""
    if prev in ("=", ",", "(", "[", "?"):
        return "init", ""
    if prev in ("struct", "union", "enum"):
        return "init", ""
    if i >= 2 and tokens[i - 2][0] in ("struct", "union", "enum"):
        return "init", ""
    return "bare", ""


def check_nesting_depth(bases=None, root=ROOT):
    if bases is None:
        bases = (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "src"),
            os.path.join(root, "public", "plug"),
        )
    bad = []
    for base in bases:
        for path in our_files(base, exts=(".c", ".h"), skip_gen=True, root=root):
            with open(path, encoding="utf-8", errors="replace") as f:
                raw = f.read()
            clean = _strip_preprocessor(strip_extern_c(strip_comments(raw, blank_strings=True)))
            tokens = _tokenize_c(clean)
            brace_stack = []
            fn_name = ""
            max_ctrl = 0
            max_line = 0
            ctrl_depth = 0
            for i, (tok, line_no) in enumerate(tokens):
                if tok == "{":
                    kind, name = _classify_open_brace(tokens, i, brace_stack)
                    brace_stack.append(kind)
                    if kind == "fn":
                        fn_name = name
                        max_ctrl = 0
                        max_line = line_no
                        ctrl_depth = 0
                    elif kind in ("ctrl", "ctrl_do"):
                        ctrl_depth += 1
                        if ctrl_depth > max_ctrl:
                            max_ctrl = ctrl_depth
                            max_line = line_no
                elif tok == "}":
                    if brace_stack:
                        popped = brace_stack.pop()
                        if popped in ("ctrl", "ctrl_do"):
                            ctrl_depth = max(0, ctrl_depth - 1)
                        elif popped == "fn":
                            if max_ctrl > MAX_NESTING_DEPTH:
                                bad.append(
                                    f"{rel(path, root=root)}:{max_line}: control-flow nesting depth "
                                    f"{max_ctrl} (limit {MAX_NESTING_DEPTH}) in {fn_name}()"
                                )
                            fn_name = ""
                            max_ctrl = 0
                            ctrl_depth = 0
    return bad


def check_control_braces(bases=None, root=ROOT):
    if bases is None:
        bases = (
            os.path.join(root, "public", "core", "dm"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "src"),
            os.path.join(root, "public", "plug"),
        )
    bad = []
    for base in bases:
        for path in our_files(base, exts=(".c", ".h"), skip_gen=True, root=root):
            with open(path, encoding="utf-8", errors="replace") as f:
                raw = f.read()
            clean = _strip_preprocessor(strip_extern_c(strip_comments(raw, blank_strings=True)))
            tokens = _tokenize_c(clean)
            brace_stack = []
            last_closed = None
            n = len(tokens)
            for i, (tok, line_no) in enumerate(tokens):
                if tok == "{":
                    kind, _name = _classify_open_brace(tokens, i, brace_stack)
                    brace_stack.append(kind)
                    last_closed = None
                    continue
                if tok == "}":
                    last_closed = brace_stack.pop() if brace_stack else None
                    continue
                in_fn = bool(brace_stack) and brace_stack[0] == "fn" and brace_stack[-1] != "init"
                if not in_fn:
                    last_closed = None
                    continue
                if tok in ("if", "for", "while") or _FOREACH_MACRO_RE.match(tok):
                    if i + 1 < n and tokens[i + 1][0] == "(":
                        close_p = _match_close_paren_fwd(tokens, i + 1)
                        if close_p != -1 and close_p + 1 < n:
                            nxt = tokens[close_p + 1][0]
                            if tok == "while" and last_closed == "ctrl_do" and nxt == ";":
                                last_closed = None
                                continue
                            if nxt != "{":
                                bad.append(
                                    f"{rel(path, root=root)}:{line_no}: braceless '{tok}' statement "
                                    f"(must wrap body in {{}})"
                                )
                elif tok == "else":
                    if i + 1 < n and tokens[i + 1][0] not in ("{", "if"):
                        bad.append(
                            f"{rel(path, root=root)}:{line_no}: braceless 'else' statement "
                            f"(must wrap body in {{}})"
                        )
                last_closed = None
    return bad


def check_max_params(bases=None, root=None):
    root = ROOT if root is None else root
    if bases is None:
        bases = [
            os.path.join(root, "public", "core", "dm", "include"),
            os.path.join(root, "public", "ext"),
            os.path.join(root, "public", "plug"),
            os.path.join(root, "src"),
        ]
    bad = []
    decl_re = re.compile(
        r"^(?!\s*typedef\b)\s*(?:DM_API\s+)?[A-Za-z_][\w\s\*]*?\b([A-Za-z_]\w*)\s*"
        r"\(([^;{}]*?)\)\s*(?:(?:DM_PRINTF_FMT|__attribute__)\s*\([^;{}]*\)\s*)*;",
        re.M,
    )
    for base in bases:
        for path in our_files(base, exts=(".h",), root=root):
            with open(path, encoding="utf-8", errors="replace") as f:
                raw_txt = _strip_preprocessor(strip_extern_c(strip_comments(f.read(), blank_strings=True)))
            txt = _flatten_header_top(raw_txt)
            for m in decl_re.finditer(txt):
                sig = m.group(0)
                if re.match(r"^\s*extern\b[^;()]*\(\s*\*", sig):
                    continue
                name = m.group(1)
                params = m.group(2).strip()
                if name in ("typedef", "return", "if", "for", "while", "switch") or params in ("", "void"):
                    continue
                parts, depth, cur = [], 0, []
                for ch in params:
                    if ch == "(":
                        depth += 1
                    elif ch == ")":
                        depth -= 1
                    if ch == "," and depth == 0:
                        parts.append("".join(cur).strip())
                        cur = []
                    else:
                        cur.append(ch)
                if cur:
                    parts.append("".join(cur).strip())
                parts = [pt for pt in parts if pt]
                if len(parts) > MAX_FUNC_PARAMS:
                    line_no = txt.count("\n", 0, m.start()) + 1
                    bad.append(
                        f"{rel(path, root=root)}:{line_no}: {name}() has {len(parts)} params "
                        f"(limit {MAX_FUNC_PARAMS}; pack into struct)"
                    )
    return bad


# ============================ T-LAYER-01 静态层级依赖卡口 ============================

_INC_ANY_RE = re.compile(r'^\s*#\s*include\s*([<"])([^>"]+)[>"]')


def _splice_continuations(text):
    """按 C 预处理 Phase 2 合并反斜杠续行，并保持物理行号一一对应（续行位补空行）。"""
    raw_lines = text.replace("\r\n", "\n").replace("\r", "\n").split("\n")
    out = []
    i = 0
    n = len(raw_lines)
    while i < n:
        cur = raw_lines[i]
        absorbed = 0
        while re.search(r"\\[ \t]*$", cur) and (i + 1 + absorbed) < n:
            cur = re.sub(r"\\[ \t]*$", "", cur) + raw_lines[i + 1 + absorbed]
            absorbed += 1
        out.append(cur)
        for _ in range(absorbed):
            out.append("")
        i += 1 + absorbed
    return "\n".join(out)


def _iter_includes(path, rpath):
    """
    合并反斜杠续行并去除注释后提取所有 #include，返回：
      (行号, 定界符 '<' 或 '"', 规范化目标路径 target, 双引号相对仓根解析路径 resolved 或 None, 原行)
    """
    with open(path, encoding="utf-8", errors="replace") as f:
        text = f.read()
    clean = strip_comments(_splice_continuations(text), blank_strings=False)
    cur_rel_dir = posixpath.dirname(rpath)
    for no, line in enumerate(clean.split("\n"), 1):
        m = _INC_ANY_RE.match(line)
        if not m:
            continue
        delim = m.group(1)
        raw_target = m.group(2).strip().replace("\\", "/")
        target = posixpath.normpath(raw_target)
        resolved = None
        if delim == '"':
            resolved = posixpath.normpath(posixpath.join(cur_rel_dir, raw_target))
        yield no, delim, target, resolved, line.strip()


def _match_layer_forbid(target_re, resolved_re, target, resolved):
    if target_re.search(target):
        return True
    if resolved is not None and resolved_re.search(resolved):
        return True
    return False


def _dm_plug_include_ok(delim, target, resolved):
    """dm_plug 方案 A（plug.h/plug.c）零库依赖白名单：仅允许 C 标准库 + dm/{type,frame,tlv}.h + plug.h。"""
    if target in C_STD_HEADERS:
        return True
    if target in ("dm/type.h", "dm/frame.h", "dm/tlv.h", "plug.h"):
        return True
    if delim == '"' and resolved == "public/plug/dm_plug/include/plug.h":
        return True
    return False


def _dm_plug_client_hdr_ok(delim, target, resolved):
    """dm_plug 方案 B 公共头（plug_client.h）白名单：严禁 uv.h / mbedtls / dm.h / link.h。"""
    if target in C_STD_HEADERS:
        return True
    if target in ("dm/type.h", "dm/frame.h", "dm/tlv.h", "plug.h", "plug_client.h"):
        return True
    if delim == '"' and resolved in (
        "public/plug/dm_plug/include/plug.h",
        "public/plug/dm_plug/include/plug_client.h",
    ):
        return True
    return False


def _dm_plug_client_src_ok(delim, target, resolved):
    """dm_plug 方案 B 实现（plug_client.c）白名单：允许 libuv 与 mbedTLS，仍严禁 dm.h/libdm 与裸 OS 头。"""
    if target in C_STD_HEADERS:
        return True
    if target in ("dm/type.h", "dm/frame.h", "dm/tlv.h", "plug.h", "plug_client.h", "uv.h"):
        return True
    if target.startswith(("uv/", "mbedtls/", "psa/")):
        return True
    if delim == '"' and resolved in (
        "public/plug/dm_plug/include/plug.h",
        "public/plug/dm_plug/include/plug_client.h",
    ):
        return True
    return False


def _cmddm_include_ok(delim, target, resolved):
    """cmddm 纯客户端白名单：仅允许 C 标准库 + 零依赖 dm/{type,frame,tlv,sys_proto}.h + plug*.h + 本地 cmd.h。"""
    if target in C_STD_HEADERS:
        return True
    if target in (
        "dm/type.h",
        "dm/frame.h",
        "dm/tlv.h",
        "dm/sys_proto.h",
        "plug.h",
        "plug_client.h",
    ):
        return True
    if delim == '"' and resolved in (
        "public/plug/cmddm/src/cmd.h",
        "public/plug/dm_plug/include/plug.h",
        "public/plug/dm_plug/include/plug_client.h",
    ):
        return True
    return False


def check_layers(root=ROOT):
    """
    T-LAYER-01: 五层架构静态层级依赖卡口（全仓 #include 拓扑检查）。
    允许跨层直调下层（如 scene/service 直调 infra/adapter），严禁反向依赖、越权直触、协议耦合与场景平级互调。
    """
    bad = []
    dm_src = os.path.join(root, "public", "core", "dm", "src")
    dm_inc = os.path.join(root, "public", "core", "dm", "include")
    plug_dir = os.path.join(root, "public", "plug", "dm_plug")
    cmddm_dir = os.path.join(root, "public", "plug", "cmddm")
    app_src = os.path.join(root, "src")

    # 0) adapter/: 禁止包含 infra / service / link / scenario / dm/{mem,log,tlv,list,hash,rbtree,frame,flock,sha256,fs_util,diag,link,link_ipc,link_tls,gather,sys_proto,mod}.h / plug / src
    adapter_target_forbid = re.compile(
        r"(?:^|/)(?:infra|service|link|scenario|plug|dm_plug|cmddm)/"
        r"|(?:^|/)dm/(?:mem|log|tlv|list|hash|rbtree|frame|flock|sha256|fs_util|diag|link|link_ipc|link_tls|gather|sys_proto|mod)\.h$"
        r"|(?:^|/)(?:plug|plug_client|cmddm|cmddm_internal)\.h$"
        r"|^(?:\.\./)*src/"
    )
    adapter_resolved_forbid = re.compile(
        r"^(?:src|public/plug)/"
        r"|^public/core/dm/src/(?:infra|service|link|scenario)/"
        r"|^public/core/dm/include/dm/(?:mem|log|tlv|list|hash|rbtree|frame|flock|sha256|fs_util|diag|link|link_ipc|link_tls|gather|sys_proto|mod)\.h$"
    )
    for path in our_files(os.path.join(dm_src, "adapter"), skip_gen=False, root=root):
        rpath = rel(path, root=root)
        for no, _d, target, resolved, raw in _iter_includes(path, rpath):
            if _match_layer_forbid(adapter_target_forbid, adapter_resolved_forbid, target, resolved):
                bad.append(f"{rpath}:{no}: [adapter] forbidden include '{target}' -> {raw}")

    # 1) infra/: 禁止包含 service / link / scenario / dm/{link,link_ipc,link_tls,gather,sys_proto,mod}.h / plug / src
    infra_target_forbid = re.compile(
        r"(?:^|/)(?:service|link|scenario|plug|dm_plug|cmddm)/"
        r"|(?:^|/)dm/(?:link|link_ipc|link_tls|gather|sys_proto|mod)\.h$"
        r"|(?:^|/)(?:plug|plug_client|cmddm|cmddm_internal)\.h$"
        r"|^(?:\.\./)*src/"
    )
    infra_resolved_forbid = re.compile(
        r"^(?:src|public/plug)/"
        r"|^public/core/dm/src/(?:service|link|scenario)/"
        r"|^public/core/dm/include/dm/(?:link|link_ipc|link_tls|gather|sys_proto|mod)\.h$"
    )
    for path in our_files(os.path.join(dm_src, "infra"), skip_gen=True, root=root):
        rpath = rel(path, root=root)
        for no, _d, target, resolved, raw in _iter_includes(path, rpath):
            if _match_layer_forbid(infra_target_forbid, infra_resolved_forbid, target, resolved):
                bad.append(f"{rpath}:{no}: [infra] forbidden include '{target}' -> {raw}")

    # 2) dm/src/service/: 允许直调 infra/adapter，禁止包含 link / scenario / dm/{link,link_ipc,link_tls,sys_proto,mod}.h / plug / src
    dm_svc_target_forbid = re.compile(
        r"(?:^|/)(?:link|scenario|plug|dm_plug|cmddm)/"
        r"|(?:^|/)dm/(?:link|link_ipc|link_tls|sys_proto|mod)\.h$"
        r"|(?:^|/)(?:plug|plug_client|cmddm|cmddm_internal)\.h$"
        r"|^(?:\.\./)*src/"
    )
    dm_svc_resolved_forbid = re.compile(
        r"^(?:src|public/plug)/"
        r"|^public/core/dm/src/(?:link|scenario)/"
        r"|^public/core/dm/include/dm/(?:link|link_ipc|link_tls|sys_proto|mod)\.h$"
    )
    for path in our_files(os.path.join(dm_src, "service"), skip_gen=True, root=root):
        rpath = rel(path, root=root)
        for no, _d, target, resolved, raw in _iter_includes(path, rpath):
            if _match_layer_forbid(dm_svc_target_forbid, dm_svc_resolved_forbid, target, resolved):
                bad.append(f"{rpath}:{no}: [dm/service] forbidden include '{target}' -> {raw}")

    # 3) dm/src/link/: 允许直调 infra/adapter/service，禁止包含 scenario / dm/mod.h / plug / src；
    #    且 link 内核与 proto/ 协议插件严格解耦：
    #      - link/*.{c,h}（proto/ 之外）严禁包含 proto/* 具体实现/私有头及 dm/{link_ipc,link_tls}.h；
    #      - link/proto/* 严禁互含其他 proto/*.c 或兄弟协议头，仅允许 proto/stream.h、自身同名头及 ../link_internal.h。
    link_target_forbid = re.compile(
        r"(?:^|/)(?:scenario|plug|dm_plug|cmddm)/"
        r"|(?:^|/)dm/mod\.h$"
        r"|(?:^|/)(?:plug|plug_client|cmddm|cmddm_internal)\.h$"
        r"|^(?:\.\./)*src/"
    )
    link_resolved_forbid = re.compile(
        r"^(?:src|public/plug)/"
        r"|^public/core/dm/src/scenario/"
        r"|^public/core/dm/include/dm/mod\.h$"
    )
    link_core_proto_target_forbid = re.compile(
        r"(?:^|/)proto/"
        r"|(?:^|/)dm/(?:link_ipc|link_tls)\.h$"
    )
    link_core_proto_resolved_forbid = re.compile(
        r"^public/core/dm/src/link/proto/"
        r"|^public/core/dm/include/dm/(?:link_ipc|link_tls)\.h$"
    )
    for path in our_files(os.path.join(dm_src, "link"), skip_gen=True, root=root):
        rpath = rel(path, root=root)
        in_proto = rpath.startswith("public/core/dm/src/link/proto/")
        stem = os.path.splitext(os.path.basename(path))[0]
        own_proto_hdr = f"public/core/dm/src/link/proto/{stem}.h"
        for no, delim, target, resolved, raw in _iter_includes(path, rpath):
            if _match_layer_forbid(link_target_forbid, link_resolved_forbid, target, resolved):
                bad.append(f"{rpath}:{no}: [link] forbidden include '{target}' -> {raw}")
                continue
            if not in_proto:
                if _match_layer_forbid(
                    link_core_proto_target_forbid, link_core_proto_resolved_forbid, target, resolved
                ):
                    bad.append(f"{rpath}:{no}: [link/proto] link core must not include '{target}' -> {raw}")
            else:
                if rpath != "public/core/dm/src/link/proto/tls.c":
                    if _match_layer_forbid(
                        re.compile(r"(?:^|/)dm/link_tls\.h$"),
                        re.compile(r"^public/core/dm/include/dm/link_tls\.h$"),
                        target,
                        resolved,
                    ):
                        bad.append(
                            f"{rpath}:{no}: [link/proto] non-tls proto must not include '{target}' -> {raw}"
                        )
                        continue
                if rpath != "public/core/dm/src/link/proto/ipc.c":
                    if _match_layer_forbid(
                        re.compile(r"(?:^|/)dm/link_ipc\.h$"),
                        re.compile(r"^public/core/dm/include/dm/link_ipc\.h$"),
                        target,
                        resolved,
                    ):
                        bad.append(
                            f"{rpath}:{no}: [link/proto] non-ipc proto must not include '{target}' -> {raw}"
                        )
                        continue
                if delim == '"' and resolved is not None:
                    if resolved.startswith("public/core/dm/src/link/proto/"):
                        if resolved not in ("public/core/dm/src/link/proto/stream.h", own_proto_hdr):
                            bad.append(
                                f"{rpath}:{no}: [link/proto] forbidden sibling/concrete proto include "
                                f"'{target}' -> {raw}"
                            )
                    elif resolved.startswith("public/core/dm/src/link/"):
                        if resolved != "public/core/dm/src/link/link_internal.h":
                            bad.append(
                                f"{rpath}:{no}: [link/proto] forbidden link internal include "
                                f"'{target}' (only link_internal.h allowed) -> {raw}"
                            )
                elif delim == "<":
                    m_proto = re.search(r"(?:^|/)proto/(.+)$", target)
                    if m_proto and m_proto.group(1) not in ("stream.h", stem + ".h"):
                        bad.append(
                            f"{rpath}:{no}: [link/proto] forbidden sibling/concrete proto include "
                            f"'{target}' -> {raw}"
                        )

    # 3b) public/core/dm/include/ 下所有手写 .h 禁止重新对外暴露 dm_link_dispatch，且严禁跨层头污染
    dm_inc_upper_forbid_t = re.compile(
        r"(?:^|/)(?:plug|dm_plug|cmddm)/"
        r"|(?:^|/)(?:plug|plug_client|cmddm|cmddm_internal)\.h$"
        r"|^(?:\.\./)*src/"
    )
    dm_inc_upper_forbid_r = re.compile(r"^(?:src|public/plug)/")
    dm_inc_infra_forbid_t = re.compile(r"(?:^|/)dm/(?:gather|link|link_ipc|link_tls|mod)\.h$")
    dm_inc_infra_forbid_r = re.compile(r"^public/core/dm/include/dm/(?:gather|link|link_ipc|link_tls|mod)\.h$")
    dm_inc_gather_forbid_t = re.compile(r"(?:^|/)dm/(?:link|link_ipc|link_tls|mod)\.h$")
    dm_inc_gather_forbid_r = re.compile(r"^public/core/dm/include/dm/(?:link|link_ipc|link_tls|mod)\.h$")
    dm_inc_link_forbid_t = re.compile(r"(?:^|/)dm/(?:link_ipc|link_tls|mod)\.h$")
    dm_inc_link_forbid_r = re.compile(r"^public/core/dm/include/dm/(?:link_ipc|link_tls|mod)\.h$")
    dm_inc_tls_forbid_t = re.compile(r"(?:^|/)dm/(?:gather|link_ipc|mod)\.h$")
    dm_inc_tls_forbid_r = re.compile(r"^public/core/dm/include/dm/(?:gather|link_ipc|mod)\.h$")
    dm_inc_ipc_forbid_t = re.compile(r"(?:^|/)dm/(?:gather|link_tls|mod)\.h$")
    dm_inc_ipc_forbid_r = re.compile(r"^public/core/dm/include/dm/(?:gather|link_tls|mod)\.h$")
    dm_inc_infra_hdrs = frozenset((
        "public/core/dm/include/dm/type.h",
        "public/core/dm/include/dm/version.h",
        "public/core/dm/include/dm/errno.h",
        "public/core/dm/include/dm/mem.h",
        "public/core/dm/include/dm/log.h",
        "public/core/dm/include/dm/tlv.h",
        "public/core/dm/include/dm/list.h",
        "public/core/dm/include/dm/hash.h",
        "public/core/dm/include/dm/rbtree.h",
        "public/core/dm/include/dm/frame.h",
        "public/core/dm/include/dm/flock.h",
        "public/core/dm/include/dm/sha256.h",
        "public/core/dm/include/dm/fs_util.h",
        "public/core/dm/include/dm/diag.h",
        "public/core/dm/include/dm/sys_proto.h",
    ))
    for hdr in our_files(dm_inc, exts=(".h",), skip_gen=True, root=root):
        rpath = rel(hdr, root=root)
        with open(hdr, encoding="utf-8", errors="replace") as f:
            clean_hdr = strip_comments(_splice_continuations(f.read()), blank_strings=True)
        for no, line in enumerate(clean_hdr.split("\n"), 1):
            if re.search(r"\bdm_link_dispatch\b", line):
                bad.append(f"{rpath}:{no}: [dm/include] must not re-export dm_link_dispatch -> {line.strip()}")
        for no, _d, target, resolved, raw in _iter_includes(hdr, rpath):
            if _match_layer_forbid(dm_inc_upper_forbid_t, dm_inc_upper_forbid_r, target, resolved):
                bad.append(f"{rpath}:{no}: [dm/include] forbidden upper include '{target}' -> {raw}")
                continue
            if rpath in dm_inc_infra_hdrs:
                if _match_layer_forbid(dm_inc_infra_forbid_t, dm_inc_infra_forbid_r, target, resolved):
                    bad.append(f"{rpath}:{no}: [dm/include] infra header must not include '{target}' -> {raw}")
            elif rpath == "public/core/dm/include/dm/gather.h":
                if _match_layer_forbid(dm_inc_gather_forbid_t, dm_inc_gather_forbid_r, target, resolved):
                    bad.append(f"{rpath}:{no}: [dm/include] gather.h must not include '{target}' -> {raw}")
            elif rpath == "public/core/dm/include/dm/link.h":
                if _match_layer_forbid(dm_inc_link_forbid_t, dm_inc_link_forbid_r, target, resolved):
                    bad.append(f"{rpath}:{no}: [dm/include] link.h must not include '{target}' -> {raw}")
            elif rpath == "public/core/dm/include/dm/link_tls.h":
                if _match_layer_forbid(dm_inc_tls_forbid_t, dm_inc_tls_forbid_r, target, resolved):
                    bad.append(f"{rpath}:{no}: [dm/include] link_tls.h must not include '{target}' -> {raw}")
            elif rpath == "public/core/dm/include/dm/link_ipc.h":
                if _match_layer_forbid(dm_inc_ipc_forbid_t, dm_inc_ipc_forbid_r, target, resolved):
                    bad.append(f"{rpath}:{no}: [dm/include] link_ipc.h must not include '{target}' -> {raw}")

    # 3c) public/core/dm/src/scenario/: DM 内置系统场景层（与 src/scenario/ 同规范）
    #     允许包含 adapter/infra/service/link 与 dm/mod.h 等核心头及自身同名私有头；
    #     严禁平级包含兄弟场景头/源文件，严禁反向包含 plug/ 或用户 src/。
    dm_scen_dir = os.path.join(dm_src, "scenario")
    dm_scen_target_forbid = re.compile(
        r"(?:^|/)(?:plug|dm_plug|cmddm)/"
        r"|(?:^|/)(?:plug|plug_client|cmddm|cmddm_internal)\.h$"
        r"|^(?:\.\./)*src/"
    )
    dm_scen_resolved_forbid = re.compile(r"^(?:src|public/plug)/")
    for path in our_files(dm_scen_dir, skip_gen=True, root=root):
        rpath = rel(path, root=root)
        stem = os.path.splitext(os.path.basename(path))[0]
        own_hdr = stem + ".h"
        own_path = posixpath.join(posixpath.dirname(rpath), own_hdr)
        for no, delim, target, resolved, raw in _iter_includes(path, rpath):
            if _match_layer_forbid(dm_scen_target_forbid, dm_scen_resolved_forbid, target, resolved):
                bad.append(f"{rpath}:{no}: [dm/scenario] forbidden include '{target}' -> {raw}")
                continue
            if delim == '"':
                if target == "dm.h" or target.startswith("dm/"):
                    continue
                if target.startswith("scenario/"):
                    cand = posixpath.normpath(posixpath.join("public/core/dm/src", target))
                    if cand != own_path:
                        bad.append(
                            f"{rpath}:{no}: [dm/scenario] peer scenario include '{target}' "
                            f"(only own '{own_hdr}' allowed) -> {raw}"
                        )
                    continue
                if resolved is not None and (
                    resolved == "public/core/dm/src/scenario"
                    or resolved.startswith("public/core/dm/src/scenario/")
                ):
                    if resolved != own_path:
                        bad.append(
                            f"{rpath}:{no}: [dm/scenario] peer scenario include '{target}' "
                            f"(resolved '{resolved}', only own '{own_path}' allowed) -> {raw}"
                        )
            else:
                m_scen = re.search(r"(?:^|/)scenario/(.+)$", target)
                if m_scen:
                    cand = posixpath.normpath(posixpath.join("public/core/dm/src/scenario", m_scen.group(1)))
                    if cand != own_path:
                        bad.append(
                            f"{rpath}:{no}: [dm/scenario] peer scenario include '{target}' "
                            f"(only own '{own_hdr}' allowed) -> {raw}"
                        )

    # 4) public/plug/dm_plug/:
    #    - plug.h / plug.c（方案 A）：纯 libc + dm/{type,frame,tlv}.h
    #    - plug_client.h（方案 B 头）：严禁 uv.h / mbedtls / dm.h / link.h
    #    - plug_client.c（方案 B 实现）：允许 libuv / mbedtls，仍严禁 dm.h / libdm
    for path in our_files(plug_dir, skip_gen=True, root=root):
        rpath = rel(path, root=root)
        for no, delim, target, resolved, raw in _iter_includes(path, rpath):
            if rpath == "public/plug/dm_plug/include/plug_client.h":
                if not _dm_plug_client_hdr_ok(delim, target, resolved):
                    bad.append(f"{rpath}:{no}: [dm_plug/client.h] forbidden include '{target}' -> {raw}")
            elif rpath == "public/plug/dm_plug/src/plug_client.c":
                if not _dm_plug_client_src_ok(delim, target, resolved):
                    bad.append(f"{rpath}:{no}: [dm_plug/client.c] forbidden include '{target}' -> {raw}")
            else:
                if not _dm_plug_include_ok(delim, target, resolved):
                    bad.append(f"{rpath}:{no}: [dm_plug] zero-dep violation '{target}' -> {raw}")

    # 4b) public/plug/cmddm/: 纯客户端终端，严禁包含 dm.h / link.h / uv.h / mbedtls / libdm
    for path in our_files(cmddm_dir, skip_gen=True, root=root):
        rpath = rel(path, root=root)
        for no, delim, target, resolved, raw in _iter_includes(path, rpath):
            if not _cmddm_include_ok(delim, target, resolved):
                bad.append(f"{rpath}:{no}: [cmddm] forbidden include '{target}' -> {raw}")

    # 5) src/service/: 允许直调 dm/service, dm/infra, dm/adapter；禁止包含 scenario/ 与 dm/{link,link_ipc,link_tls,mod}.h
    app_svc_target_forbid = re.compile(
        r"(?:^|/)scenario/"
        r"|(?:^|/)dm/(?:link|link_ipc|link_tls|mod)\.h$"
        r"|(?:^|/)link/"
    )
    app_svc_resolved_forbid = re.compile(
        r"^src/scenario/"
        r"|^public/core/dm/src/(?:link|scenario)/"
        r"|^public/core/dm/include/dm/(?:link|link_ipc|link_tls|mod)\.h$"
    )
    for path in our_files(os.path.join(app_src, "service"), skip_gen=True, root=root):
        rpath = rel(path, root=root)
        for no, _d, target, resolved, raw in _iter_includes(path, rpath):
            if _match_layer_forbid(app_svc_target_forbid, app_svc_resolved_forbid, target, resolved):
                bad.append(f"{rpath}:{no}: [src/service] forbidden include '{target}' -> {raw}")

    # 6) src/scenario/: 允许直调 src/service, dm/link, dm/service, dm/infra, dm/adapter，
    #    以及自身同目录同名私有头 <stem>.h；严禁平级包含其他场景头/源文件
    scen_dir = os.path.join(app_src, "scenario")
    for path in our_files(scen_dir, skip_gen=True, root=root):
        rpath = rel(path, root=root)
        stem = os.path.splitext(os.path.basename(path))[0]
        own_hdr = stem + ".h"
        own_path = posixpath.join(posixpath.dirname(rpath), own_hdr)
        for no, delim, target, resolved, raw in _iter_includes(path, rpath):
            if delim == '"':
                # 1) 落入 src/service/ 直接放行
                if resolved == "src/service" or resolved.startswith("src/service/"):
                    continue
                # 2) 通过 -I src/ 引用 "service/..."（且当前场景目录下无同名遮蔽文件）直接放行
                if target.startswith("service/") and not os.path.exists(os.path.join(root, resolved)):
                    continue
                # 3) 通过 -I src/ 或相对路径引用 "scenario/..."，仅允许解析到自身同目录同名私有头
                if target.startswith("scenario/"):
                    cand = posixpath.normpath(posixpath.join("src", target))
                    if cand != own_path:
                        bad.append(
                            f"{rpath}:{no}: [src/scenario] peer scenario include '{target}' "
                            f"(only own '{own_hdr}' allowed) -> {raw}"
                        )
                    continue
                # 4) 公共 dm 头放行（排除伪造含 scenario/ 路径）
                if target == "dm.h" or target.startswith("dm/"):
                    continue
                # 5) 其余双引号相对路径若落在 src/scenario/ 内且不是自身私有头，一律拦截
                if resolved == "src/scenario" or resolved.startswith("src/scenario/"):
                    if resolved != own_path:
                        bad.append(
                            f"{rpath}:{no}: [src/scenario] peer scenario include '{target}' "
                            f"(resolved '{resolved}', only own '{own_path}' allowed) -> {raw}"
                        )
            else:
                # 尖括号显式指向 scenario/：仅允许自身同目录同名私有头
                m_scen = re.search(r"(?:^|/)scenario/(.+)$", target)
                if m_scen:
                    cand = posixpath.normpath(posixpath.join("src/scenario", m_scen.group(1)))
                    if cand != own_path:
                        bad.append(
                            f"{rpath}:{no}: [src/scenario] peer scenario include '{target}' "
                            f"(only own '{own_hdr}' allowed) -> {raw}"
                        )

    # 7) public/ext/ 三向架构隔离卡口：
    #    7a) core ↛ ext：public/core/dm/** 严禁包含任何 public/ext/、扩展公共头或扩展第三方头；
    #    7b) plug ↛ ext：已由上方 public/plug/* 严格白名单强制拦截；
    #    7c) ext 单向隔离：仅允许 C 标准库、核心公共头（dm.h / dm/*.h）、本模块自有头、
    #        本模块专属第三方头（仅 src/）；OS 平台头仅放行 ext/{crypto,proc_ext}/src/plat/；
    #        严禁包含 public/core/dm/src/*（含 link_internal.h）、public/plug/、src/、跨扩展私有/三方头。
    ext_pub_hdr_names = frozenset((
        "dm/link_http.h", "dm/http.h",
        "dm/db.h", "dm/sqlite.h",
        "dm/json.h",
        "dm/crypto.h",
        "dm/proc_ext.h", "dm/pty.h",
    ))
    ext_3p_hdr_re = re.compile(
        r"(?:^|/)(?:llhttp|sqlite3|sqlite3ext|yyjson|monocypher|monocypher-ed25519)\.h$",
        re.I,
    )
    core_forbid_ext_t = re.compile(
        r"(?:^|/)(?:public/ext|ext)/"
        r"|(?:^|/)dm_ext[^/]*\.h$"
        r"|(?:^|/)dm/(?:link_http|http|db|sqlite|json|crypto|proc_ext|pty)\.h$"
        r"|(?:^|/)(?:llhttp|sqlite3|sqlite3ext|yyjson|monocypher|monocypher-ed25519)\.h$",
        re.I,
    )
    core_forbid_ext_r = re.compile(r"^public/ext/")
    for path in our_files(os.path.join(root, "public", "core", "dm"), skip_gen=True, root=root):
        rpath = rel(path, root=root)
        for no, _d, target, resolved, raw in _iter_includes(path, rpath):
            if _match_layer_forbid(core_forbid_ext_t, core_forbid_ext_r, target, resolved):
                bad.append(f"{rpath}:{no}: [core->ext] core must not include ext/3p '{target}' -> {raw}")

    ext_mod_3p = {
        "proto_http": (frozenset(("llhttp.h",)), ()),
        "db_sqlite": (frozenset(("sqlite3.h",)), ()),
        "json": (frozenset(("yyjson.h",)), ()),
        "crypto": (frozenset(("monocypher.h", "monocypher-ed25519.h")), ("mbedtls/", "psa/")),
        "proc_ext": (frozenset(), ()),
    }
    ext_mod_pub = {
        "proto_http": frozenset(("dm/link_http.h", "dm/http.h")),
        "db_sqlite": frozenset(("dm/db.h", "dm/sqlite.h")),
        "json": frozenset(("dm/json.h",)),
        "crypto": frozenset(("dm/crypto.h",)),
        "proc_ext": frozenset(("dm/proc_ext.h", "dm/pty.h")),
    }
    ext_os_plat_prefixes = (
        "public/ext/crypto/src/plat/",
        "public/ext/proc_ext/src/plat/",
    )
    ext_forbid_core_priv_t = re.compile(
        r"(?:^|/)link_internal\.h$"
        r"|(?:^|/)core/dm/src/"
        r"|(?:^|/)(?:plug|dm_plug|cmddm)/"
        r"|(?:^|/)(?:plug|plug_client|cmddm|cmddm_internal)\.h$"
        r"|^(?:\.\./)*src/"
    )
    ext_forbid_core_priv_r = re.compile(
        r"^public/core/dm/src/"
        r"|^public/plug/"
        r"|^src/"
    )

    ext_dir = os.path.join(root, "public", "ext")
    for path in our_files(ext_dir, skip_gen=True, root=root):
        rpath = rel(path, root=root)
        parts = rpath.split("/")
        if len(parts) < 4:
            continue
        mod = parts[2]
        in_inc = parts[3] == "include"
        in_plat = rpath.startswith(ext_os_plat_prefixes)
        mod_prefix = f"public/ext/{mod}/"
        own_3p_exact, own_3p_pfx = ext_mod_3p.get(mod, (frozenset(), ()))
        own_pub = ext_mod_pub.get(mod, frozenset())

        for no, delim, target, resolved, raw in _iter_includes(path, rpath):
            # 1) 严禁核心私有头（含 link_internal.h）、plug、src
            if _match_layer_forbid(ext_forbid_core_priv_t, ext_forbid_core_priv_r, target, resolved):
                bad.append(f"{rpath}:{no}: [ext/{mod}] forbidden core-internal/plug/src include '{target}' -> {raw}")
                continue
            # 2) 严禁跨模块引用 public/ext/<other>/*
            if resolved is not None and resolved.startswith("public/ext/"):
                if not resolved.startswith(mod_prefix):
                    bad.append(f"{rpath}:{no}: [ext/{mod}] forbidden cross-ext include '{target}' -> {raw}")
                    continue
                if in_inc and resolved.startswith(f"public/ext/{mod}/src/"):
                    bad.append(f"{rpath}:{no}: [ext/{mod}/include] must not include private src header '{target}' -> {raw}")
                    continue
                continue
            # 3) 公共头 include/ 严禁任何第三方头与 OS 平台头
            if in_inc:
                if target in C_STD_HEADERS or target == "dm.h":
                    continue
                if target.startswith("dm/"):
                    if target in ext_pub_hdr_names and target not in own_pub:
                        bad.append(f"{rpath}:{no}: [ext/{mod}/include] forbidden cross-ext header '{target}' -> {raw}")
                    continue
                bad.append(f"{rpath}:{no}: [ext/{mod}/include] forbidden non-public/3p/OS header '{target}' -> {raw}")
                continue
            # 4) 实现目录 src/ 放行白名单检查
            if target in C_STD_HEADERS or target == "dm.h":
                continue
            if target.startswith("dm/"):
                if target in ext_pub_hdr_names and target not in own_pub:
                    bad.append(f"{rpath}:{no}: [ext/{mod}] forbidden cross-ext header '{target}' -> {raw}")
                continue
            # 本模块专属第三方头放行
            if target in own_3p_exact or (own_3p_pfx and target.startswith(own_3p_pfx)):
                continue
            # 拦截其他扩展的第三方头
            if ext_3p_hdr_re.search(target) or target.startswith(("mbedtls/", "psa/")):
                bad.append(f"{rpath}:{no}: [ext/{mod}] forbidden foreign 3rd-party header '{target}' -> {raw}")
                continue
            # OS 平台原生头仅放行 ext/{crypto,proc_ext}/src/plat/
            if in_plat and delim == "<":
                continue
            bad.append(f"{rpath}:{no}: [ext/{mod}] forbidden OS/unknown header outside plat/ '{target}' -> {raw}")

    return bad


def run_layer_self_test():
    """在临时目录构造 7 类违规 + 路径绕过样例 + 合法跨层直调样例，实测拦截无漏报、放行无误报。"""
    tmp = tempfile.mkdtemp(prefix="dm_layer_selftest_")
    passed = 0
    failed = 0

    def _write(base_dir, rpath, content):
        full = os.path.join(base_dir, rpath)
        os.makedirs(os.path.dirname(full), exist_ok=True)
        with open(full, "w", encoding="utf-8") as f:
            f.write(content)

    def _expect_fail(case_name, files_map, needle):
        nonlocal passed, failed
        case_dir = os.path.join(tmp, case_name)
        for rp, txt in files_map.items():
            _write(case_dir, rp, txt)
        bad = check_layers(root=case_dir)
        ok = any(needle in msg for msg in bad)
        if ok:
            passed += 1
            print(f"PASS  [catch] {case_name} -> {bad[0]}")
        else:
            failed += 1
            print(f"FAIL  [miss]  {case_name} (expected '{needle}', got {bad})")

    def _expect_pass(case_name, files_map):
        nonlocal passed, failed
        case_dir = os.path.join(tmp, case_name)
        for rp, txt in files_map.items():
            _write(case_dir, rp, txt)
        bad = check_layers(root=case_dir)
        if not bad:
            passed += 1
            print(f"PASS  [allow] {case_name} -> 0 violations")
        else:
            failed += 1
            print(f"FAIL  [fp]    {case_name} -> unexpected: {bad}")

    try:
        # 7 类基础违规 + 各类路径/续行绕过必拦截
        _expect_fail(
            "01a_adapter_includes_infra",
            {"public/core/dm/src/adapter/bad.c": "#include <dm/mem.h>\n"},
            "[adapter]",
        )
        _expect_fail(
            "01b_adapter_backslash_splice_bypass",
            {"public/core/dm/src/adapter/bad.c": "#include \\\n  <dm/mem.h>\n"},
            "[adapter]",
        )
        _expect_fail(
            "02a_infra_includes_link",
            {"public/core/dm/src/infra/bad.c": "#include <dm/link.h>\n"},
            "[infra]",
        )
        _expect_fail(
            "02b_infra_dotdot_link_bypass",
            {"public/core/dm/src/infra/bad.c": "#include <dm/../dm/link.h>\n"},
            "[infra]",
        )
        _expect_fail(
            "02c_infra_dotslash_link_bypass",
            {"public/core/dm/src/infra/bad.c": "#include <./dm/link.h>\n"},
            "[infra]",
        )
        _expect_fail(
            "02d_infra_relative_include_link_bypass",
            {"public/core/dm/src/infra/bad.c": '#include "../../include/dm/link.h"\n'},
            "[infra]",
        )
        _expect_fail(
            "02e_infra_double_slash_link_bypass",
            {"public/core/dm/src/infra/bad.c": "#include <dm//link.h>\n"},
            "[infra]",
        )
        _expect_fail(
            "03_dm_service_includes_link",
            {"public/core/dm/src/service/bad.c": '#include "../link/link.c"\n'},
            "[dm/service]",
        )
        _expect_fail(
            "03b_dm_service_includes_link_ipc",
            {"public/core/dm/src/service/bad_ipc.c": "#include <dm/link_ipc.h>\n"},
            "[dm/service]",
        )
        _expect_fail(
            "04a_link_includes_plug",
            {"public/core/dm/src/link/bad.c": "#include <plug.h>\n"},
            "[link]",
        )
        _expect_fail(
            "04b_link_dotslash_plug_bypass",
            {"public/core/dm/src/link/bad.c": "#include <./plug.h>\n"},
            "[link]",
        )
        _expect_fail(
            "04c_link_h_reexports_dispatch",
            {"public/core/dm/include/dm/link.h": "int dm_link_dispatch(int id);\n"},
            "[dm/include]",
        )
        _expect_fail(
            "04d_dm_h_reexports_dispatch",
            {"public/core/dm/include/dm.h": "int dm_link_dispatch(int id);\n"},
            "[dm/include]",
        )
        _expect_fail(
            "05a_dm_plug_breaks_zero_dep",
            {"public/plug/dm_plug/src/bad.c": "#include <dm.h>\n"},
            "[dm_plug]",
        )
        _expect_fail(
            "05b_dm_plug_fake_plug_h_path_bypass",
            {"public/plug/dm_plug/src/bad.c": '#include "../../core/dm/include/plug.h"\n'},
            "[dm_plug]",
        )
        _expect_fail(
            "06a_app_service_includes_scenario",
            {"src/service/bad_svc.c": '#include "../scenario/order.h"\n'},
            "[src/service]",
        )
        _expect_fail(
            "06b_app_service_includes_link",
            {"src/service/bad_svc2.c": "#include <dm/link.h>\n"},
            "[src/service]",
        )
        _expect_fail(
            "06c_app_service_includes_link_ipc",
            {"src/service/bad_svc_ipc.c": "#include <dm/link_ipc.h>\n"},
            "[src/service]",
        )
        _expect_fail(
            "07a_scenario_peer_local_include",
            {"src/scenario/login.c": '#include "order.h"\n'},
            "[src/scenario]",
        )
        _expect_fail(
            "07b_scenario_peer_dir_include",
            {"src/scenario/login.c": '#include "../scenario/pay.h"\n'},
            "[src/scenario]",
        )
        _expect_fail(
            "07c_scenario_subdir_fake_service_path_bypass",
            {"src/scenario/a/foo.c": '#include "../service/foo.h"\n'},
            "[src/scenario]",
        )

        # 新增 Wave 0：dm/src/scenario/ 隔离与下层 4 层禁反引
        _expect_fail(
            "08a_dm_scenario_peer_include",
            {"public/core/dm/src/scenario/sys_scene.c": '#include "other_scene.h"\n'},
            "[dm/scenario]",
        )
        _expect_fail(
            "08b_dm_scenario_includes_plug",
            {"public/core/dm/src/scenario/sys_scene.c": "#include <plug.h>\n"},
            "[dm/scenario]",
        )
        _expect_fail(
            "08c_link_includes_dm_scenario",
            {"public/core/dm/src/link/link.c": '#include "../scenario/sys_scene.h"\n'},
            "[link]",
        )
        _expect_fail(
            "08d_dm_service_includes_dm_scenario",
            {"public/core/dm/src/service/gather.c": '#include "../scenario/sys_scene.h"\n'},
            "[dm/service]",
        )

        # 新增 Wave 0：src/link/proto/ 解耦规则
        _expect_fail(
            "09a_link_core_includes_proto_c",
            {"public/core/dm/src/link/link.c": '#include "proto/tcp.c"\n'},
            "[link/proto]",
        )
        _expect_fail(
            "09b_link_core_includes_proto_stream",
            {"public/core/dm/src/link/link.c": '#include "proto/stream.h"\n'},
            "[link/proto]",
        )
        _expect_fail(
            "09c_link_core_includes_link_tls_h",
            {"public/core/dm/src/link/link.c": "#include <dm/link_tls.h>\n"},
            "[link/proto]",
        )
        _expect_fail(
            "09d_proto_includes_sibling_proto_c",
            {"public/core/dm/src/link/proto/tcp.c": '#include "udp.c"\n'},
            "[link/proto]",
        )
        _expect_fail(
            "09e_proto_includes_sibling_proto_h",
            {"public/core/dm/src/link/proto/tcp.c": '#include "tls_priv.h"\n'},
            "[link/proto]",
        )
        _expect_fail(
            "09f_proto_includes_link_c",
            {"public/core/dm/src/link/proto/tcp.c": '#include "../link.c"\n'},
            "[link/proto]",
        )

        # 新增 Wave 0：下层 4 层与 src/service 严禁反引 dm/mod.h
        _expect_fail(
            "10a_adapter_includes_mod_h",
            {"public/core/dm/src/adapter/bad.c": "#include <dm/mod.h>\n"},
            "[adapter]",
        )
        _expect_fail(
            "10b_infra_includes_mod_h",
            {"public/core/dm/src/infra/mem.c": "#include <dm/mod.h>\n"},
            "[infra]",
        )
        _expect_fail(
            "10c_dm_service_includes_mod_h",
            {"public/core/dm/src/service/gather.c": "#include <dm/mod.h>\n"},
            "[dm/service]",
        )
        _expect_fail(
            "10d_link_includes_mod_h",
            {"public/core/dm/src/link/link.c": "#include <dm/mod.h>\n"},
            "[link]",
        )
        _expect_fail(
            "10e_app_service_includes_mod_h",
            {"src/service/bad_svc.c": "#include <dm/mod.h>\n"},
            "[src/service]",
        )

        # 新增 Wave 0：dm_plug 方案 A/B 细分规则（plug.c / plug_client.h / plug_client.c）
        _expect_fail(
            "11a_plug_c_forbids_uv",
            {"public/plug/dm_plug/src/plug.c": "#include <uv.h>\n"},
            "[dm_plug]",
        )
        _expect_fail(
            "11b_plug_client_h_forbids_uv",
            {"public/plug/dm_plug/include/plug_client.h": "#include <uv.h>\n"},
            "[dm_plug/client.h]",
        )
        _expect_fail(
            "11c_plug_client_h_forbids_mbedtls",
            {"public/plug/dm_plug/include/plug_client.h": "#include <mbedtls/ssl.h>\n"},
            "[dm_plug/client.h]",
        )
        _expect_fail(
            "11d_plug_client_h_forbids_dm_h",
            {"public/plug/dm_plug/include/plug_client.h": "#include <dm.h>\n"},
            "[dm_plug/client.h]",
        )
        _expect_fail(
            "11e_plug_client_h_forbids_link_h",
            {"public/plug/dm_plug/include/plug_client.h": "#include <dm/link.h>\n"},
            "[dm_plug/client.h]",
        )
        _expect_fail(
            "11f_plug_client_c_forbids_dm_h",
            {"public/plug/dm_plug/src/plug_client.c": "#include <dm.h>\n"},
            "[dm_plug/client.c]",
        )
        _expect_fail(
            "11g_plug_client_c_forbids_link_h",
            {"public/plug/dm_plug/src/plug_client.c": "#include <dm/link.h>\n"},
            "[dm_plug/client.c]",
        )
        _expect_fail(
            "11h_cmddm_forbids_dm_h",
            {"public/plug/cmddm/src/cmd.c": "#include <dm.h>\n"},
            "[cmddm]",
        )
        _expect_fail(
            "11i_cmddm_forbids_link_h",
            {"public/plug/cmddm/src/cmd.c": "#include <dm/link.h>\n"},
            "[cmddm]",
        )
        _expect_fail(
            "11j_cmddm_forbids_uv_h",
            {"public/plug/cmddm/src/cmddm_main.c": "#include <uv.h>\n"},
            "[cmddm]",
        )
        _expect_fail(
            "11k_cmddm_forbids_mbedtls",
            {"public/plug/cmddm/src/cmddm_main.c": "#include <mbedtls/ssl.h>\n"},
            "[cmddm]",
        )

        # 合法跨层直调与注释假阳性验证（必放行）
        _expect_pass(
            "12_valid_cross_layer_direct_calls",
            {
                "public/core/dm/src/adapter/adapter.c": "#include <dm.h>\n",
                "public/core/dm/src/infra/mem.c": "#include <dm.h>\n#include <dm/mem.h>\n/* #include <dm/link.h> */\n",
                "public/core/dm/src/service/gather.c": "#include <dm.h>\n#include <dm/gather.h>\n#include <dm/mem.h>\n#include <dm/log.h>\n",
                "public/core/dm/src/link/link.c": '#include "link_internal.h"\n#include <dm.h>\n#include <dm/link.h>\n#include <dm/hash.h>\n#include <dm/log.h>\n',
                "public/core/dm/src/link/proto/tcp.c": '#include "../link_internal.h"\n#include "stream.h"\n#include <dm.h>\n#include <dm/link.h>\n',
                "public/core/dm/src/link/proto/ipc.c": '#include "../link_internal.h"\n#include "stream.h"\n#include <dm.h>\n#include <dm/link.h>\n#include <dm/link_ipc.h>\n',
                "public/core/dm/src/link/proto/tls.c": '#include "../link_internal.h"\n#include "stream.h"\n#include <dm.h>\n#include <dm/link.h>\n#include <dm/link_tls.h>\n',
                "public/core/dm/src/scenario/sys_scene.c": '#include "sys_scene.h"\n#include <dm.h>\n#include <dm/link.h>\n#include <dm/mod.h>\n#include <dm/gather.h>\n',
                "public/core/dm/include/dm/link.h": "/* dm_link_dispatch removed */\nint dm_link_proc(void *p);\n",
                "public/plug/dm_plug/include/plug.h": "#include <stddef.h>\n#include <string.h>\n#include <dm/type.h>\n#include <dm/frame.h>\n",
                "public/plug/dm_plug/src/plug.c": '#include "../include/plug.h"\n#include <stdlib.h>\n',
                "public/plug/dm_plug/include/plug_client.h": '#include "plug.h"\n#include <stddef.h>\n#include <dm/type.h>\n',
                "public/plug/dm_plug/src/plug_client.c": '#include "plug_client.h"\n#include <dm/frame.h>\n#include <uv.h>\n#include <mbedtls/ssl.h>\n#include <stdlib.h>\n',
                "public/plug/cmddm/src/cmd.c": '#include "cmd.h"\n#include <dm/sys_proto.h>\n#include <dm/tlv.h>\n#include <stdio.h>\n',
                "public/plug/cmddm/src/cmddm_main.c": '#include "cmd.h"\n#include <signal.h>\n#include <stdio.h>\n',
                "src/service/auth_svc.c": '#include "auth_svc.h"\n#include <dm.h>\n#include <dm/mem.h>\n#include <dm/log.h>\n',
                "src/scenario/login.c": '#include "login.h"\n#include "../service/auth_svc.h"\n#include "service/auth_svc.h"\n#include <dm/link.h>\n#include <dm/link_ipc.h>\n#include <dm/mod.h>\n#include <dm/mem.h>\n#include <dm/log.h>\n',
                "src/scenario/a/foo.c": '#include "foo.h"\n#include "../../service/auth_svc.h"\n#include <dm/link.h>\n',
            },
        )

        # 新增 Wave 0：T-RULE-06（uv / mbedtls 泄露检测与单文件白名单实测）
        def _expect_rule06_fail(case_name, files_map, needle):
            nonlocal passed, failed
            case_dir = os.path.join(tmp, case_name)
            for rp, txt in files_map.items():
                _write(case_dir, rp, txt)
            bad = check_no_uv_leak(root=case_dir)
            if any(needle in msg for msg in bad):
                passed += 1
                print(f"PASS  [catch] {case_name} -> {bad[0]}")
            else:
                failed += 1
                print(f"FAIL  [miss]  {case_name} (expected '{needle}', got {bad})")

        def _expect_rule06_pass(case_name, files_map):
            nonlocal passed, failed
            case_dir = os.path.join(tmp, case_name)
            for rp, txt in files_map.items():
                _write(case_dir, rp, txt)
            bad = check_no_uv_leak(root=case_dir)
            if not bad:
                passed += 1
                print(f"PASS  [allow] {case_name} -> 0 violations")
            else:
                failed += 1
                print(f"FAIL  [fp]    {case_name} -> unexpected: {bad}")

        _expect_fail(
            "09g_non_tls_proto_forbids_link_tls_h",
            {"public/core/dm/src/link/proto/tcp.c": "#include <dm/link_tls.h>\n"},
            "[link/proto]",
        )
        _expect_fail(
            "09h_link_core_includes_link_ipc_h",
            {"public/core/dm/src/link/link.c": "#include <dm/link_ipc.h>\n"},
            "[link/proto]",
        )
        _expect_fail(
            "09i_non_ipc_proto_forbids_link_ipc_h",
            {"public/core/dm/src/link/proto/tcp.c": "#include <dm/link_ipc.h>\n"},
            "[link/proto]",
        )
        _expect_fail(
            "10d_dm_inc_link_h_forbids_link_tls_h",
            {"public/core/dm/include/dm/link.h": "#include <dm/link_tls.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "10g_dm_inc_link_h_forbids_link_ipc_h",
            {"public/core/dm/include/dm/link.h": "#include <dm/link_ipc.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "10e_dm_inc_link_h_forbids_mod_h",
            {"public/core/dm/include/dm/link.h": "#include <dm/mod.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "10f_dm_inc_gather_h_forbids_link_h",
            {"public/core/dm/include/dm/gather.h": "#include <dm/link.h>\n"},
            "[dm/include]",
        )
        _expect_rule06_fail(
            "13a_rule06_dm_inc_mbedtls_hdr",
            {"public/core/dm/include/dm/link_tls.h": "#include <mbedtls/ssl.h>\n"},
            "forbidden mbedtls/psa header",
        )
        _expect_rule06_fail(
            "13b_rule06_dm_inc_mbedtls_sym",
            {"public/core/dm/include/dm/link_tls.h": "void f(mbedtls_ssl_context *p);\n"},
            "forbidden mbedtls_*/MBEDTLS_*/psa_*/PSA_* symbol",
        )
        _expect_rule06_fail(
            "13c_rule06_plug_client_h_mbedtls",
            {"public/plug/dm_plug/include/plug_client.h": "int mbedtls_x;\n"},
            "forbidden mbedtls_*/MBEDTLS_*/psa_*/PSA_* symbol",
        )
        _expect_rule06_fail(
            "13d_rule06_src_mbedtls",
            {"src/main.c": "#include <mbedtls/ctr_drbg.h>\n"},
            "forbidden mbedtls/psa header",
        )
        _expect_rule06_fail(
            "13e_rule06_link_c_mbedtls",
            {"public/core/dm/src/link/link.c": "#include <mbedtls/ssl.h>\n"},
            "forbidden mbedtls/psa header",
        )
        _expect_rule06_pass(
            "13f_rule06_whitelist_plug_client_c_and_tls_c",
            {
                "public/plug/dm_plug/src/plug_client.c": "#include <uv.h>\n#include <mbedtls/ssl.h>\nuv_loop_t g_l;\nmbedtls_ssl_context g_s;\n",
                "public/core/dm/src/link/proto/tls.c": "#include <mbedtls/ssl.h>\nmbedtls_ssl_context g_s;\n",
            },
        )
        _expect_rule06_fail(
            "13g_rule06_backslash_spliced_uv_hdr",
            {"src/main.c": "#include \\\n  <uv.h>\n"},
            "forbidden libuv header",
        )
        _expect_rule06_fail(
            "13h_rule06_psa_sym_leak",
            {"src/main.c": "void f(void) { (void)psa_crypto_init(); }\n"},
            "forbidden mbedtls_*/MBEDTLS_*/psa_*/PSA_* symbol",
        )

        # 通用门禁自测辅助器（覆盖 6 类收口盲区：P1-GATE-01..06）
        def _expect_fn_fail(case_name, fn, files_map, needle):
            nonlocal passed, failed
            case_dir = os.path.join(tmp, case_name)
            for rp, txt in files_map.items():
                _write(case_dir, rp, txt)
            bad = fn(root=case_dir)
            if any(needle in msg for msg in bad):
                passed += 1
                print(f"PASS  [catch] {case_name} -> {bad[0]}")
            else:
                failed += 1
                print(f"FAIL  [miss]  {case_name} (expected '{needle}', got {bad})")

        def _expect_fn_pass(case_name, fn, files_map):
            nonlocal passed, failed
            case_dir = os.path.join(tmp, case_name)
            for rp, txt in files_map.items():
                _write(case_dir, rp, txt)
            bad = fn(root=case_dir)
            if not bad:
                passed += 1
                print(f"PASS  [allow] {case_name} -> 0 violations")
            else:
                failed += 1
                print(f"FAIL  [fp]    {case_name} -> unexpected: {bad}")

        # P1-GATE-01: DM_*_FOREACH* 计入嵌套与花括号检查，且覆盖手写 .h
        _expect_fn_fail(
            "14a_rule09_foreach_nesting_over_4",
            check_nesting_depth,
            {
                "public/core/dm/src/link/deep.c": (
                    "void f(void)\n{\n"
                    "  DM_LIST_FOREACH(l, n)\n  {\n"
                    "    if (a)\n    {\n"
                    "      if (b)\n      {\n"
                    "        if (c)\n        {\n"
                    "          if (d)\n          {\n"
                    "            x();\n"
                    "          }\n        }\n      }\n    }\n  }\n}\n"
                )
            },
            "nesting depth 5",
        )
        _expect_fn_fail(
            "14b_rule10_braceless_foreach",
            check_control_braces,
            {
                "public/core/dm/src/link/nobrace.c": (
                    "void f(void)\n{\n"
                    "  DM_LIST_FOREACH(l, n)\n"
                    "    x();\n"
                    "}\n"
                )
            },
            "braceless 'DM_LIST_FOREACH'",
        )
        _expect_fn_fail(
            "14c_rule10_header_braceless_if",
            check_control_braces,
            {
                "public/core/dm/include/dm/bad_hdr.h": (
                    "static inline void f(int a)\n{\n"
                    "  if (a)\n    return;\n"
                    "}\n"
                )
            },
            "braceless 'if'",
        )
        _expect_fn_fail(
            "14d_rule09_header_nesting_over_4",
            check_nesting_depth,
            {
                "public/core/dm/include/dm/deep_hdr.h": (
                    "static inline void f(void)\n{\n"
                    "  if (a) { if (b) { if (c) { if (d) { if (e) { x(); } } } } }\n"
                    "}\n"
                )
            },
            "nesting depth 5",
        )
        _expect_fn_pass(
            "14e_rule09_10_valid_foreach_depth_4",
            check_nesting_depth,
            {
                "public/core/dm/src/link/ok.c": (
                    "void f(void)\n{\n"
                    "  DM_HASH_FOREACH(t, n, i, l)\n  {\n"
                    "    if (a) { if (b) { if (c) { x(); } } }\n"
                    "  }\n}\n"
                )
            },
        )

        # P1-GATE-02: T-RULE-04 覆盖 public/core/dm/，仅白名单 mem.c 与 adapter.c
        _expect_fn_fail(
            "15a_rule04_dm_core_raw_malloc",
            check_raw_malloc,
            {"public/core/dm/src/link/bad.c": "void *f(void) { return malloc(16); }\n"},
            "direct heap call",
        )
        _expect_fn_pass(
            "15b_rule04_mem_c_and_plug_allowed",
            check_raw_malloc,
            {
                "public/core/dm/src/infra/mem.c": "void *f(void) { return malloc(16); }\n",
                "public/plug/dm_plug/src/plug.c": "void *f(void) { return malloc(16); }\n",
            },
        )

        # P1-GATE-03: T-RULE-07 文件作用域 static 须 g_，函数内 static 须 s_，static const 放行
        _expect_fn_fail(
            "16a_rule07_static_global_missing_g",
            check_global_prefix,
            {"public/core/dm/src/dm.c": "static int bad_global = 0;\n"},
            "static global 'bad_global' missing g_ prefix",
        )
        _expect_fn_fail(
            "16b_rule07_func_local_static_missing_s",
            check_global_prefix,
            {"public/core/dm/src/dm.c": "void f(void)\n{\n  static char buf[16];\n  (void)buf;\n}\n"},
            "function-local static 'buf' missing s_ prefix",
        )
        _expect_fn_pass(
            "16c_rule07_valid_g_s_and_static_const",
            check_global_prefix,
            {
                "public/core/dm/src/dm.c": (
                    "static const int kTable[2] = {1, 2};\n"
                    "static int g_iOk = 0;\n"
                    "void f(void)\n{\n"
                    "  static char s_acBuf[16];\n"
                    "  static const char acLit[] = \"ok\";\n"
                    "  (void)kTable; (void)g_iOk; (void)s_acBuf; (void)acLit;\n"
                    "}\n"
                )
            },
        )

        # P1-GATE-04: T-BLD-06 扩展至 dm_plug/cmddm 且支持多行返回类型签名
        _expect_fn_fail(
            "17a_bld06_dm_plug_bad_prefix",
            check_static_prefix,
            {"public/plug/dm_plug/src/plug_client.c": "static void dm__cli_bad(void)\n{\n  return;\n}\n"},
            "must start with 'dm__plug_'",
        )
        _expect_fn_fail(
            "17b_bld06_cmddm_bad_prefix",
            check_static_prefix,
            {"public/plug/cmddm/src/cmd.c": "static int helper_bad(void)\n{\n  return 0;\n}\n"},
            "must start with 'dm__cmddm_'",
        )
        _expect_fn_fail(
            "17c_bld06_multiline_static_sig",
            check_static_prefix,
            {"public/core/dm/src/dm.c": "static const char *\nbad_multiline(void)\n{\n  return 0;\n}\n"},
            "must start with 'dm__'",
        )
        _expect_fn_pass(
            "17d_bld06_valid_prefixes_and_inline",
            check_static_prefix,
            {
                "public/core/dm/src/dm.c": "static const char *\ndm__ok(void)\n{\n  return 0;\n}\n",
                "public/plug/dm_plug/src/plug_client.c": "static void dm__plug_cli_ok(void)\n{\n}\n",
                "public/plug/cmddm/src/cmd.c": "static int dm__cmddm_ok(void)\n{\n  return 0;\n}\n",
                "public/core/dm/include/dm/list.h": "static inline void dm_list_ok(void)\n{\n}\n",
            },
        )

        # P1-GATE-05: T-LAYER-01 全量校验 public/core/dm/include/dm/*.h 层级
        _expect_fail(
            "18a_dm_inc_infra_mem_h_forbids_gather_h",
            {"public/core/dm/include/dm/mem.h": "#include <dm/gather.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "18b_dm_inc_infra_log_h_forbids_link_h",
            {"public/core/dm/include/dm/log.h": "#include <dm/link.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "18c_dm_inc_link_tls_h_forbids_mod_h",
            {"public/core/dm/include/dm/link_tls.h": "#include <dm/mod.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "18d_adapter_forbids_v34_infra_hdrs",
            {
                "public/core/dm/src/adapter/bad_flk.c": "#include <dm/flock.h>\n",
                "public/core/dm/src/adapter/bad_sha.c": "#include <dm/sha256.h>\n",
                "public/core/dm/src/adapter/bad_fsu.c": "#include <dm/fs_util.h>\n",
            },
            "[adapter]",
        )
        _expect_fail(
            "18e_dm_inc_flock_h_forbids_gather_h",
            {"public/core/dm/include/dm/flock.h": "#include <dm/gather.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "18f_dm_inc_sha256_h_forbids_link_h",
            {"public/core/dm/include/dm/sha256.h": "#include <dm/link.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "18g_dm_inc_fs_util_h_forbids_mod_h",
            {"public/core/dm/include/dm/fs_util.h": "#include <dm/mod.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "18h_adapter_forbids_rbtree_h",
            {"public/core/dm/src/adapter/bad_rb.c": "#include <dm/rbtree.h>\n"},
            "[adapter]",
        )
        _expect_fail(
            "18i_dm_inc_rbtree_h_forbids_link_h",
            {"public/core/dm/include/dm/rbtree.h": "#include <dm/link.h>\n"},
            "[dm/include]",
        )
        _expect_fail(
            "18j_dm_inc_link_ipc_h_forbids_mod_h",
            {"public/core/dm/include/dm/link_ipc.h": "#include <dm/mod.h>\n"},
            "[dm/include]",
        )

        # P1-GATE-06: T-RULE-06 禁止 dm/src/{service,link,scenario}/mod.c 裸调 uv_*，且禁止公共头出现 <stdatomic.h>/_Atomic
        _expect_rule06_fail(
            "19a_rule06_dm_link_raw_uv_sym",
            {"public/core/dm/src/link/link.c": "void f(void) { (void)uv_now(0); }\n"},
            "forbidden uv_*/UV_* symbol",
        )
        _expect_rule06_fail(
            "19b_rule06_dm_mod_raw_uv_hdr",
            {"public/core/dm/src/mod.c": "#include <uv.h>\n"},
            "forbidden libuv header",
        )
        _expect_rule06_fail(
            "19c_rule06_pub_hdr_stdatomic_inc",
            {"public/core/dm/include/dm/mem.h": "#include <stdatomic.h>\n"},
            "forbidden <stdatomic.h> in public header",
        )
        _expect_rule06_fail(
            "19d_rule06_plug_hdr_atomic_kw",
            {"public/plug/dm_plug/include/plug.h": "typedef struct { _Atomic int x; } a_st;\n"},
            "forbidden _Atomic in public header",
        )
        _expect_rule06_pass(
            "19e_rule06_dm_c_and_mem_c_bridge_only_allowed",
            {
                "public/core/dm/src/dm.c": (
                    "int a(void) { return uv_loop_configure(0, 0); }\n"
                    "int b(void) { return uv_replace_allocator(0, 0, 0, 0); }\n"
                ),
                "public/core/dm/src/infra/mem.c": (
                    "int c(void) { return uv_replace_allocator(0, 0, 0, 0); }\n"
                ),
            },
        )
        _expect_rule06_fail(
            "19f_rule06_mem_c_other_uv_sym_rejected",
            {"public/core/dm/src/infra/mem.c": "void f(void) { (void)uv_now(0); }\n"},
            "forbidden uv_*/UV_* symbol",
        )

        # CLI --root 参数化自测（模拟下游消费仓仅含 src/，无 public/core/dm/）
        root_bad_dir = os.path.join(tmp, "20a_cli_root_consumer_service_ipc_catch")
        _write(root_bad_dir, "src/service/bad_svc.c", "#include <dm/link_ipc.h>\n")
        if main(["--root", root_bad_dir, "--layer"]) != 0:
            passed += 1
            print("PASS  [catch] 20a_cli_root_consumer_service_ipc_catch -> --root --layer caught violation")
        else:
            failed += 1
            print("FAIL  [miss]  20a_cli_root_consumer_service_ipc_catch (--root --layer returned 0)")

        root_ok_dir = os.path.join(tmp, "20b_cli_root_consumer_valid_pass")
        _write(
            root_ok_dir,
            "src/service/ok_svc.h",
            "/**\n ******************************************************************************\n"
            " * @file    ok_svc.h\n * @brief   consumer service test header.\n"
            " ******************************************************************************\n */\n"
            "#ifndef OK_SVC_H\n#define OK_SVC_H\nint ok_svc_ping(void);\n#endif\n",
        )
        _write(
            root_ok_dir,
            "src/service/ok_svc.c",
            "/**\n ******************************************************************************\n"
            " * @file    ok_svc.c\n * @brief   consumer service test source.\n"
            " ******************************************************************************\n */\n"
            '#include "ok_svc.h"\n#include <dm/type.h>\nint ok_svc_ping(void)\n{\n  return 0;\n}\n',
        )
        if main(["--root", root_ok_dir, "--layer"]) == 0:
            passed += 1
            print("PASS  [allow] 20b_cli_root_consumer_valid_pass -> --root --layer 0 violations")
        else:
            failed += 1
            print("FAIL  [fp]    20b_cli_root_consumer_valid_pass (--root --layer returned non-zero)")

        # Stage 3 (v3.5.0) public/ext/ 三向架构隔离与 T-RULE-06 扩展白名单对抗自测（10 条）
        _expect_fail(
            "20a_core_link_includes_ext_http_h",
            {"public/core/dm/src/link/link.c": "#include <dm/link_http.h>\n"},
            "[core->ext]",
        )
        _expect_fail(
            "20b_core_dm_h_includes_sqlite3",
            {"public/core/dm/include/dm.h": "#include <sqlite3.h>\n"},
            "[core->ext]",
        )
        _expect_fail(
            "20c_plug_includes_ext_crypto_h",
            {"public/plug/dm_plug/src/plug.c": "#include <dm/crypto.h>\n"},
            "[dm_plug]",
        )
        _expect_fail(
            "20d_ext_http_includes_link_internal_h",
            {"public/ext/proto_http/src/http.c": '#include "../../../core/dm/src/link/link_internal.h"\n'},
            "[ext/proto_http]",
        )
        _expect_fail(
            "20e_ext_ws_includes_link_internal_h",
            {"public/ext/proto_http/src/ws.c": '#include "../link_internal.h"\n'},
            "[ext/proto_http]",
        )
        _expect_fail(
            "20f_ext_http_includes_sqlite3_h",
            {"public/ext/proto_http/src/http.c": "#include <sqlite3.h>\n"},
            "[ext/proto_http]",
        )
        _expect_rule06_fail(
            "20g_ext_pub_hdr_leaks_yyjson_or_mbedtls",
            {
                "public/ext/json/include/dm/json.h": "#include <yyjson.h>\n",
                "public/ext/crypto/include/dm/crypto.h": "#include <mbedtls/gcm.h>\n",
            },
            "forbidden",
        )
        _expect_pass(
            "21a_ext_valid_core_pub_and_own_3p",
            {
                "public/ext/proto_http/src/http.c": '#include "proto_http_internal.h"\n#include <dm/link.h>\n#include <llhttp.h>\n',
                "public/ext/db_sqlite/src/db.c": '#include "db_internal.h"\n#include <dm/mem.h>\n#include <sqlite3.h>\n',
                "public/ext/json/src/dm_json.c": "#include <dm/json.h>\n#include <yyjson.h>\n",
                "public/ext/crypto/src/crypto.c": "#include <dm/crypto.h>\n#include <monocypher.h>\n#include <mbedtls/gcm.h>\n",
                "public/ext/crypto/src/plat/posix/rand_plat.c": "#include <dm/crypto.h>\n#include <sys/random.h>\n",
                "public/ext/proc_ext/src/plat/posix/proc_plat.c": '#include "../../proc_ext_internal.h"\n#include <unistd.h>\n',
            },
        )
        _expect_rule06_pass(
            "21b_rule06_ext_crypto_mbedcrypto_whitelist_allow",
            {
                "public/ext/crypto/src/crypto.c": "#include <mbedtls/gcm.h>\n#include <mbedtls/hkdf.h>\n",
            },
        )
        _expect_rule06_fail(
            "21c_rule06_ext_json_mbedtls_reject",
            {
                "public/ext/json/src/dm_json.c": "#include <mbedtls/gcm.h>\n",
            },
            "forbidden mbedtls/psa header",
        )

        # T-RULE-02: public/ext/*/src/ 非 plat/ 禁 OS 宏；*/src/plat/ 放行
        case_dir = os.path.join(tmp, "22a_rule02_ext_non_plat_os_macro_reject")
        _write(case_dir, "public/ext/foo/src/bad.c", "#ifdef _WIN32\nint x = 1;\n#endif\n")
        bad_r02 = check_os_macros(root=case_dir)
        if any("public/ext/foo/src/bad.c" in msg for msg in bad_r02):
            passed += 1
            print(f"PASS  [catch] 22a_rule02_ext_non_plat_os_macro_reject -> {bad_r02[0]}")
        else:
            failed += 1
            print(f"FAIL  [miss]  22a_rule02_ext_non_plat_os_macro_reject (got {bad_r02})")

        case_dir = os.path.join(tmp, "22b_rule02_ext_plat_os_macro_allow")
        _write(case_dir, "public/ext/foo/src/plat/win/ok.c", "#ifdef _WIN32\nint x = 1;\n#endif\n")
        bad_r02_ok = check_os_macros(root=case_dir)
        if not bad_r02_ok:
            passed += 1
            print("PASS  [allow] 22b_rule02_ext_plat_os_macro_allow -> 0 violations")
        else:
            failed += 1
            print(f"FAIL  [fp]    22b_rule02_ext_plat_os_macro_allow -> unexpected: {bad_r02_ok}")
    finally:
        shutil.rmtree(tmp, ignore_errors=True)

    print(f"==== Gate adversarial self-test: {passed} passed, {failed} failed ====")
    return 1 if failed else 0


def check_cpp20_headers(root=None):
    """
    T-BLD-10: C++20 公共头文件卫生检查。
    用 clang++ / g++ -std=c++20 -Wall -Wextra -Werror -fsyntax-only 编译包含全部公共头 + STL +
    局部 in/out/io 变量 + DM_VERSION_HEX 预处理条件 + DM_LOG_INFO 实调的探测单元，确保零宏污染、零告警、零报错。
    """
    root = ROOT if root is None else root
    cxx_env = os.environ.get("CXX", "").strip()
    if cxx_env:
        cxx = shutil.which(cxx_env) or (cxx_env if os.path.isfile(cxx_env) else None)
        if not cxx:
            return [f"T-BLD-10: CXX='{cxx_env}' is not executable or not found in PATH"]
    else:
        cxx = shutil.which("clang++") or shutil.which("g++")
        if not cxx:
            return ["T-BLD-10: no C++20 compiler found (set CXX or install clang++/g++)"]

    dm_root = root if os.path.isdir(os.path.join(root, "public", "core", "dm", "include")) else SCRIPT_ROOT
    dm_inc = os.path.join(dm_root, "public", "core", "dm", "include")
    uv_inc = os.path.join(dm_root, "public", "core", "libuv", "include")
    plug_dir = os.path.join(root, "public", "plug")
    if not os.path.isdir(plug_dir) and dm_root != root:
        plug_dir = os.path.join(dm_root, "public", "plug")

    include_dirs = [dm_inc, uv_inc]
    includes = ["#include <dm.h>"]
    dm_sub = os.path.join(dm_inc, "dm")
    if os.path.isdir(dm_sub):
        for name in sorted(os.listdir(dm_sub)):
            if name.endswith(".h"):
                includes.append(f"#include <dm/{name}>")

    # 自动发现 public/plug/*/include/*.h，无需硬编码插件名
    if os.path.isdir(plug_dir):
        for mod in sorted(os.listdir(plug_dir)):
            inc_dir = os.path.join(plug_dir, mod, "include")
            if not os.path.isdir(inc_dir):
                continue
            include_dirs.append(inc_dir)
            for name in sorted(os.listdir(inc_dir)):
                if name.endswith(".h"):
                    includes.append(f"#include <{name}>")

    # 自动发现 public/ext/*/include/dm/*.h（排除 third_party），逐头验 C++20 自包含卫生
    for inc_dir in _ext_pub_inc_dirs(root):
        include_dirs.append(inc_dir)
        ext_dm_sub = os.path.join(inc_dir, "dm")
        if os.path.isdir(ext_dm_sub):
            for name in sorted(os.listdir(ext_dm_sub)):
                if name.endswith(".h"):
                    includes.append(f"#include <dm/{name}>")

    # 下游消费仓（--root）额外覆盖 src/proto/*.h 公共协议头自包含与 C++20 卫生检查
    if dm_root != root:
        proto_dir = os.path.join(root, "src", "proto")
        if os.path.isdir(proto_dir):
            include_dirs.append(proto_dir)
            for name in sorted(os.listdir(proto_dir)):
                if name.endswith(".h"):
                    includes.append(f"#include <{name}>")

    probe = (
        "\n".join(includes)
        + "\n"
        + "#include <algorithm>\n"
        + "#include <iostream>\n"
        + "#include <string>\n"
        + "#include <vector>\n"
        + "\n"
        + "#if DM_VERSION_HEX >= 0x000100\n"
        + "static constexpr unsigned kDmVerOk = 1u;\n"
        + "#else\n"
        + "static constexpr unsigned kDmVerOk = 0u;\n"
        + "#endif\n"
        + "\n"
        + "int dm_cpp20_hygiene_probe()\n"
        + "{\n"
        + "  int in = 1;\n"
        + "  int out = 2;\n"
        + "  int io = 3;\n"
        + "  std::vector<int> v{io, in, out};\n"
        + "  std::sort(v.begin(), v.end());\n"
        + "  std::string ver = dm_version_string();\n"
        + '  DM_LOG_INFO("cpp20 hygiene check: %s %d %u", ver.c_str(), in + out + io, kDmVerOk);\n'
        + "  if (ver.empty())\n"
        + "  {\n"
        + '    std::cout << "empty\\n";\n'
        + "  }\n"
        + "  return static_cast<int>(v.size());\n"
        + "}\n"
    )
    cmd = (
        [cxx, "-std=c++20", "-Wall", "-Wextra", "-Werror"]
        + [f"-I{d}" for d in include_dirs]
        + ["-fsyntax-only", "-x", "c++", "-"]
    )
    try:
        res = subprocess.run(cmd, input=probe, text=True, capture_output=True)
    except OSError as exc:
        return [f"T-BLD-10: failed to run C++ compiler '{cxx}': {exc}"]
    if res.returncode != 0:
        lines = [ln for ln in (res.stderr or res.stdout).splitlines() if ln.strip()]
        return lines[:30] or [f"C++20 combined header probe failed (exit {res.returncode})"]

    # 逐个公共头独立自包含编译检查（防隐式依赖前置头）
    bad = []
    for inc_line in includes:
        try:
            r_one = subprocess.run(cmd, input=inc_line + "\n", text=True, capture_output=True)
        except OSError as exc:
            return [f"T-BLD-10: failed to run C++ compiler '{cxx}': {exc}"]
        if r_one.returncode != 0:
            err_lines = [ln for ln in (r_one.stderr or r_one.stdout).splitlines() if ln.strip()]
            detail = err_lines[0] if err_lines else f"exit {r_one.returncode}"
            bad.append(f"standalone {inc_line} failed: {detail}")
    return bad


_TYPEDEF_FNPTR_RE = re.compile(r"\(\s*\*\s*([A-Za-z_]\w*)\s*\)\s*\(")
_TYPEDEF_LEAD_QUAL_RE = re.compile(r"^(?:(?:const|volatile|restrict|__restrict__?)\s+)+")
_TYPEDEF_AGG_RE = re.compile(r"^(struct|enum|union)\b")
_TYPEDEF_FWD_HEAD_RE = re.compile(r"^(?:struct|enum|union)\s+[A-Za-z_]\w*\s+")
_TYPEDEF_ATTR_RE = re.compile(r"__attribute__\s*\(\(.*?\)\)|__declspec\s*\([^)]*\)", re.S)


def check_typedef_suffixes(root=None):
    """
    T-RULE-12: 数据结构与类型后缀命名检查（dm / plug / src，排除自动生成 adapter）：
      - 完整结构体定义 typedef struct ... { ... } Name; -> _st
      - 不透明前向声明 typedef struct foo Name;         -> _t / _h / _st
      - 枚举 typedef enum ... Name;                     -> _et
      - 联合体 typedef union ... Name;                  -> _ut
      - 函数指针 typedef ... (*Name)(...);              -> _cb / _fn / _func
    """
    root = ROOT if root is None else root
    bad = []
    for base in (
        os.path.join(root, "public", "core", "dm"),
        os.path.join(root, "public", "ext"),
        os.path.join(root, "public", "plug"),
        os.path.join(root, "src"),
    ):
        for path in our_files(base, exts=(".c", ".h"), skip_gen=True, root=root):
            with open(path, encoding="utf-8", errors="replace") as f:
                raw = f.read()
            clean = _strip_preprocessor(strip_comments(raw, blank_strings=True))
            n = len(clean)
            for m in re.finditer(r"\btypedef\b", clean):
                pos = m.end()
                bdepth = 0
                has_body = False
                last_close_brace = -1
                end = -1
                i = pos
                while i < n:
                    ch = clean[i]
                    if ch == "{":
                        bdepth += 1
                        has_body = True
                    elif ch == "}":
                        if bdepth > 0:
                            bdepth -= 1
                            if bdepth == 0:
                                last_close_brace = i
                    elif ch == ";" and bdepth == 0:
                        end = i
                        break
                    i += 1
                if end < 0:
                    continue
                stmt = clean[pos:end].strip()
                line_no = clean.count("\n", 0, m.start()) + 1

                # 1) 函数指针 typedef（顶层，不在 struct/union 体内）
                if not has_body:
                    m_fp = _TYPEDEF_FNPTR_RE.search(stmt)
                    if m_fp:
                        name = m_fp.group(1)
                        if not name.endswith(("_cb", "_fn", "_func")):
                            bad.append(
                                f"{rel(path, root=root)}:{line_no}: function pointer typedef '{name}' "
                                f"must end with _cb / _fn / _func"
                            )
                        continue

                # 2) struct / enum / union typedef（剥除前导 const/volatile 与 __attribute__）
                stmt_no_qual = _TYPEDEF_LEAD_QUAL_RE.sub("", stmt)
                m_agg = _TYPEDEF_AGG_RE.match(stmt_no_qual)
                if not m_agg:
                    continue
                kind = m_agg.group(1)
                if has_body:
                    tail = clean[last_close_brace + 1 : end]
                else:
                    # 前向声明：剥除 "struct/enum/union <tag> " 后支持单别名及逗号多别名
                    m_fwd = _TYPEDEF_FWD_HEAD_RE.match(stmt_no_qual)
                    tail = stmt_no_qual[m_fwd.end() :] if m_fwd else ""
                tail = _TYPEDEF_ATTR_RE.sub("", tail).strip()
                aliases = [a.strip() for a in tail.split(",") if a.strip()]

                for alias in aliases:
                    alias = _TYPEDEF_ATTR_RE.sub("", alias).strip()
                    m_id = re.search(r"([A-Za-z_]\w*)\s*(?:\[[^\]]*\])?$", alias)
                    if not m_id:
                        continue
                    name = m_id.group(1)
                    if kind == "struct":
                        if has_body:
                            if not name.endswith("_st"):
                                bad.append(
                                    f"{rel(path, root=root)}:{line_no}: struct typedef '{name}' must end with _st"
                                )
                        else:
                            if not name.endswith(("_t", "_h", "_st")):
                                bad.append(
                                    f"{rel(path, root=root)}:{line_no}: opaque struct typedef '{name}' "
                                    f"must end with _t / _h / _st"
                                )
                    elif kind == "enum":
                        if not name.endswith("_et"):
                            bad.append(
                                f"{rel(path, root=root)}:{line_no}: enum typedef '{name}' must end with _et"
                            )
                    elif kind == "union":
                        if not name.endswith("_ut"):
                            bad.append(
                                f"{rel(path, root=root)}:{line_no}: union typedef '{name}' must end with _ut"
                            )
    return bad


def check_no_test_in_prod(root=ROOT):
    """
    T-BLD-11: 主代码目录（public/core/dm, public/plug, src）严禁混入测试文件、测试头或测试条件宏。
    """
    bad = []
    prod_dirs = [
        os.path.join(root, "public", "core", "dm"),
        os.path.join(root, "public", "ext"),
        os.path.join(root, "public", "plug"),
        os.path.join(root, "src"),
    ]
    test_name_re = re.compile(r"(?:^test_|_test\.)")
    test_inc_re = re.compile(r"(?:^|/)test/|(?:/|^)(?:test_[^/]+|[^/]+_test)\.h$")
    test_macro_re = re.compile(
        r"^\s*#\s*(?:if|ifdef|ifndef|elif|define)\b.*\b(?:DM_TEST|UNIT_TEST|DM_UNIT_TEST|DM_SELFTEST)\b"
    )
    for d in prod_dirs:
        if not os.path.isdir(d):
            continue
        for path in our_files(d, skip_gen=False, root=root):
            rpath = rel(path, root=root)
            base = os.path.basename(path)
            if test_name_re.search(base):
                bad.append(f"{rpath}: test-named file forbidden in production tree")
            for no, _delim, target, resolved, raw in _iter_includes(path, rpath):
                if test_inc_re.search(target) or (resolved is not None and resolved.startswith("test/")):
                    bad.append(f"{rpath}:{no}: production file includes test header '{target}' -> {raw}")
            with open(path, "r", encoding="utf-8", errors="replace") as fp:
                for no, line in enumerate(fp, 1):
                    if test_macro_re.match(line):
                        bad.append(f"{rpath}:{no}: test macro hook forbidden in production code -> {line.strip()}")
    return bad


def _parse_cli_args(args):
    """解析 --root <path> / --root=<path> / --layer / --self-test 参数。"""
    target_root = ROOT
    want_layer = False
    want_self_test = False
    i = 0
    while i < len(args):
        arg = args[i]
        if arg == "--self-test":
            want_self_test = True
        elif arg == "--layer":
            want_layer = True
        elif arg == "--root":
            if i + 1 >= len(args):
                return None, False, False, "error: --root requires a directory path"
            i += 1
            target_root = os.path.abspath(args[i])
        elif arg.startswith("--root="):
            val = arg.split("=", 1)[1]
            if not val:
                return None, False, False, "error: --root requires a directory path"
            target_root = os.path.abspath(val)
        else:
            return None, False, False, f"error: unknown argument '{arg}'"
        i += 1
    if not os.path.isdir(target_root):
        return None, False, False, f"error: --root directory not found: {target_root}"
    return target_root, want_layer, want_self_test, None


def main(argv=None):
    args = sys.argv[1:] if argv is None else argv
    target_root, want_layer, want_self_test, err = _parse_cli_args(args)
    if err is not None:
        print(err, file=sys.stderr)
        return 2
    if want_self_test:
        return run_layer_self_test()
    if want_layer:
        bad = check_layers(root=target_root)
        name = "T-LAYER-01 5-layer dependency matrix (adapter/infra/service/link/dm_plug/src)"
        print(f"{'PASS' if not bad else 'FAIL'}  {name}" + ("" if not bad else f"  ({len(bad)})"))
        for line in bad[:30]:
            print("      " + line)
        return 1 if bad else 0

    checks = [
        ("T-BLD-03   no upper-business words in dm core", lambda: check_words(root=target_root)),
        ("T-BLD-05   clang-format has no diff (all own handwritten files)", lambda: check_format(root=target_root)),
        ("T-BLD-06   static functions prefixed dm__ / dm__plug_ / dm__cmddm_ (incl. multiline)", lambda: check_static_prefix(root=target_root)),
        ("T-BLD-07   dm core includes no plug / src headers", lambda: check_includes(root=target_root)),
        ("T-BLD-08   all own .c/.h files use LF line endings", lambda: check_lf_eol(root=target_root)),
        ("T-BLD-09   all own handwritten .c/.h files have standard top Doxygen banner", lambda: check_file_banners(root=target_root)),
        ("T-BLD-10   C++20 public header hygiene (combined + per-header standalone -Werror)", lambda: check_cpp20_headers(root=target_root)),
        ("T-BLD-11   no test files/includes/macros in production code (public/ and src/)", lambda: check_no_test_in_prod(root=target_root)),
        ("T-LOG-16   no raw printing in dm core / src", lambda: check_prints(root=target_root)),
        ("T-RULE-01  .c file <= 2200 lines in dm / plug / src", lambda: check_file_lines(root=target_root)),
        ("T-RULE-02  OS macros restricted to src/plat/ and ext/*/src/plat/", lambda: check_os_macros(root=target_root)),
        ("T-RULE-03  no banned C string funcs, '| 0x20', or bare '+= snprintf'", lambda: check_unsafe_c(root=target_root)),
        ("T-RULE-04  no raw malloc/free in src/ and dm/ (only mem.c / adapter.c whitelisted)", lambda: check_raw_malloc(root=target_root)),
        ("T-RULE-05  function body <= 150 lines in dm / plug / src (.c and handwritten .h)", lambda: check_func_lines(root=target_root)),
        ("T-RULE-06  no uv_*/mbedtls_* leak (incl. dm/src) and no OS/<stdatomic.h>/_Atomic in public headers", lambda: check_no_uv_leak(root=target_root)),
        ("T-RULE-07  globals prefixed g_ (incl. static) and function-local static prefixed s_", lambda: check_global_prefix(root=target_root)),
        ("T-RULE-08  public header params annotated with dm_in/dm_out/dm_io", lambda: check_param_direction(root=target_root)),
        ("T-RULE-09  control-flow nesting depth <= 4 in dm / plug / src (.c/.h, incl. DM_*_FOREACH)", lambda: check_nesting_depth(root=target_root)),
        ("T-RULE-10  mandatory {} braces on if/for/while/else/DM_*_FOREACH in dm / plug / src (.c/.h)", lambda: check_control_braces(root=target_root)),
        ("T-RULE-11  header function declarations <= 5 params", lambda: check_max_params(root=target_root)),
        ("T-RULE-12  typedef naming suffixes (_st / _t|_h|_st / _et / _ut / _cb|_fn|_func)", lambda: check_typedef_suffixes(root=target_root)),
        ("T-LAYER-01 5-layer dependency matrix (adapter/infra/service/link+proto/dm_scenario/dm_plug/src)", lambda: check_layers(root=target_root)),
    ]
    failed = 0
    for name, fn in checks:
        bad = fn()
        print(f"{'PASS' if not bad else 'FAIL'}  {name}" + ("" if not bad else f"  ({len(bad)})"))
        for line in bad[:30]:
            print("      " + line)
        failed += 1 if bad else 0
    print(f"==== {len(checks) - failed} passed, {failed} failed ====")
    return 1 if failed else 0


if __name__ == "__main__":
    sys.exit(main())
