#!/usr/bin/env python3
# -*- coding: utf-8 -*-
# ============================================================================
# dm 构建脚本(跨平台,Python 入口)。
#
# 设计要点:
#   - Python 源码天然 UTF-8,规避了 cmd 对 UTF-8 批处理的解析缺陷(该缺陷会
#     破坏 goto/label,甚至导致批处理递归)。注释用中文、控制台输出用英文,
#     符合项目规范。
#   - 项目唯一的构建入口(需要 Python 3)。
#   - 缺省行为:无参数 = Debug 静态库编译(dm_static)。
#
# 用法:
#   python build.py                  Debug 静态库编译 (dm_static)   [默认]
#   python build.py static           Debug 静态库编译 (dm_static)
#   python build.py shared           Debug 共享库编译 (dm)
#   python build.py all              Debug 编译全部目标
#   python build.py debug [target]   Debug 配置 + 编译(缺省目标 static)
#   python build.py release [target] Release 配置 + 编译(缺省目标 static)
#   python build.py configure        在 build/ 下生成构建系统
#   python build.py build [target]   仅编译(缺省目标 static)
#   python build.py test [module]    编译并运行模块化测试 (CTest)
#   python build.py test clean [module] 清理测试模块编译产物(缺省清理全部)
#   python build.py check            运行编码规范与层级依赖静态门禁 (22 项)
#   python build.py lint             运行 clang-tidy 深度静态分析 (全仓自有 .c)
#   python build.py verify           一键全检: check -> dmcmd debug all -> lint -> test
#   python build.py run              编译并运行演示应用
#   python build.py clean            删除整个 build/ 目录
#   python build.py help             显示本帮助
#
# 标志 dmcmd(任意位置):带上才编译 dm 侧命令行主机(cmddm),注入
#   -DDM_BUILD_CMDDM=ON;缺省不编译。如:python build.py dmcmd all。
#
# 目标 [target]: static | shared | all(缺省 static)。
#   优先级:命令行 > 环境变量 > 缺省(默认 Debug + 静态库)。
#
# 环境变量:
#   GENERATOR / DM_GENERATOR          CMake 生成器     (默认:Ninja)
#   CMAKE_BUILD_TYPE / DM_BUILD_TYPE  构建类型          (默认:Debug)
#   DM_MSYS2_ROOT                     MSYS2 根(仅 Windows)(默认:C:\msys64)
#   CMAKE_ARGS                        附加配置参数,如 "-DDM_BUILD_TESTS=OFF"
#   JOBS                              并行编译任务数
#
# 日志:build/log/{configure,build,test}.log
# ============================================================================

import os
import shutil
import subprocess
import sys
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent
SOURCE_DIR = ROOT_DIR / "public"
BUILD_DIR = ROOT_DIR / "build"
LOG_DIR = BUILD_DIR / "log"

# ---------- 环境与缺省值(命令行优先,其次环境变量,最后缺省) ----------
GENERATOR = os.environ.get("GENERATOR") or os.environ.get("DM_GENERATOR") or "Ninja"
BUILD_TYPE = os.environ.get("CMAKE_BUILD_TYPE") or os.environ.get("DM_BUILD_TYPE") or "Debug"
TARGET = "static"          # 编译目标:static | shared | all
CMAKE_ARGS = os.environ.get("CMAKE_ARGS", "").split()
JOBS = os.environ.get("JOBS", "")
WANT_CMDDM = False         # 出现 dmcmd 标志时置 True:要求构建缓存里 cmddm 为 ON


def say(msg: str) -> None:
    """控制台提示(英文输出)。"""
    print(f"\x1b[1;34m[dm]\x1b[0m {msg}")


def fail(msg: str) -> None:
    """致命错误:打印信息并退出。"""
    print(f"\x1b[1;31m[dm]\x1b[0m {msg}", file=sys.stderr)
    sys.exit(1)


def setup_msys2_path() -> None:
    """Windows 下若 ninja 不可用,把 MSYS2 工具链(ucrt64/mingw64/usr)前置到 PATH。"""
    if os.name != "nt":
        return
    if shutil.which("ninja"):
        return
    root = os.environ.get("DM_MSYS2_ROOT", "C:\\msys64")
    for sub in ("ucrt64", "mingw64", "usr"):
        d = os.path.join(root, sub, "bin")
        if os.path.isdir(d):
            os.environ["PATH"] = d + os.pathsep + os.environ.get("PATH", "")


def run_logged(name: str, args: list) -> None:
    """运行命令,stdout 同时写入日志与控制台(字节直通,规避编码问题)。"""
    LOG_DIR.mkdir(parents=True, exist_ok=True)
    logfile = LOG_DIR / f"{name}.log"
    try:
        p = subprocess.Popen(args, stdout=subprocess.PIPE,
                             stderr=subprocess.STDOUT)
    except FileNotFoundError:
        fail(f"command not found: {args[0]} (install it and add to PATH)")
    with open(logfile, "wb") as lf:
        for line in p.stdout:
            lf.write(line)
            sys.stdout.buffer.write(line)
            sys.stdout.buffer.flush()
        rc = p.wait()
    if rc != 0:
        fail(f"command failed (exit {rc}); full log: {logfile}")


def target_name() -> str:
    """TARGET -> cmake --build 的 --target 值(空表示全部)。"""
    return {"static": "dm_static", "shared": "dm", "all": ""}[TARGET]


def set_target_opt(t: str) -> None:
    """校验并设置可选目标参数(debug / release / build 的第 2 个参数)。"""
    global TARGET
    if not t:
        return
    if t in ("static", "shared", "all"):
        TARGET = t
    else:
        fail(f"invalid target: {t} (valid: static | shared | all)")


# ---------- 命令实现 ----------
def cmd_configure() -> None:
    # cmddm 开关显式下发(ON/OFF 都发):只推 ON 会让已配置过的构建目录把 ON 永久粘住,
    # 之后"缺省不编译 cmddm"再也回不来,日志却仍写 cmddm=OFF —— 与 README 里
    # "切换构建类型要先重新 configure" 是同一类坑。用户经 CMAKE_ARGS 自行指定时以用户为准。
    cmddm_args = [a for a in CMAKE_ARGS if a.startswith("-DDM_BUILD_CMDDM")]
    cmddm = "ON" if (cmddm_args and cmddm_args[-1].endswith("ON")) else "OFF"
    say(f"configure: generator={GENERATOR} build_type={BUILD_TYPE} cmddm={cmddm}")
    args = ["cmake", "-S", str(SOURCE_DIR), "-B", str(BUILD_DIR),
            "-G", GENERATOR, f"-DCMAKE_BUILD_TYPE={BUILD_TYPE}",
            f"-DDM_BUILD_CMDDM={cmddm}"] + CMAKE_ARGS
    run_logged("configure", args)


def cmddm_configured() -> bool:
    """读构建缓存里 cmddm 的实际取值(缓存不存在或读不到则视为未开启)。"""
    try:
        text = (BUILD_DIR / "CMakeCache.txt").read_text(encoding="utf-8", errors="ignore")
    except OSError:
        return False
    for line in text.splitlines():
        if line.startswith("DM_BUILD_CMDDM:"):
            return line.rsplit("=", 1)[-1].strip().upper() == "ON"
    return False


def ensure_configured() -> None:
    """按需配置:缓存缺失必须配置;带了 dmcmd 标志而缓存未开启 cmddm 时也要重配。

    dmcmd 是**配置期**开关,不能像 CMAKE_BUILD_TYPE 那样靠"先跑一次 configure 命令"生效 ——
    否则 `python build.py dmcmd test` 在已配置过的目录上会静默不编 cmddm(只跑 10 个测试、
    没有 test_cmddm_host),与 README 的承诺不符。"""
    if not (BUILD_DIR / "CMakeCache.txt").exists() or (WANT_CMDDM and not cmddm_configured()):
        cmd_configure()


def cmd_build() -> None:
    # clean 之后没有 CMakeCache.txt,先自动 configure
    ensure_configured()
    t = target_name()
    args = ["cmake", "--build", str(BUILD_DIR)]
    if t:
        args += ["--target", t]
    if JOBS:
        args += ["--parallel", JOBS]
    say(f"build: target={TARGET} output -> {BUILD_DIR}")
    run_logged("build", args)


def cmd_conf_build() -> None:
    cmd_configure()
    cmd_build()


def cmd_build_target(target: str) -> None:
    # 只构建指定 CMake 目标(按需先自动 configure)
    ensure_configured()
    say(f"build: target {target}")
    run_logged("build", ["cmake", "--build", str(BUILD_DIR), "--target", target])


def cmd_test_clean(module: str) -> None:
    # 清理单个测试模块的编译产物(保留 CTest 注册与其余模块)
    d = BUILD_DIR / "test" / module
    if not d.is_dir():
        say(f"test-clean: build/test/{module} not found")
        return
    say(f"test-clean: {module}")
    for f in (d / f"test_{module}.exe", d / f"test_{module}"):
        if f.exists():
            f.unlink()
    shutil.rmtree(d / "CMakeFiles" / f"test_{module}.dir", ignore_errors=True)
    say("test-clean: done (CTest registration kept)")


def cmd_test_clean_all() -> None:
    """清理全部测试模块的编译产物(保留 CTest 注册与其余模块)。"""
    for d in (ROOT_DIR / "test").iterdir():
        # 只清理含 CMakeLists.txt 的真实模块,跳过 dm-uvtest.orig 等杂项目录
        if d.is_dir() and (d / "CMakeLists.txt").exists():
            cmd_test_clean(d.name)


def cmd_test(argv: list) -> None:
    global TARGET
    module = argv[2] if len(argv) > 2 else ""
    if module == "clean":
        # test clean [module]:指定模块则清理单个;缺省清理全部测试模块
        if len(argv) >= 4:
            cmd_test_clean(argv[3])
        else:
            cmd_test_clean_all()
        return
    if module:
        # 只编译并运行指定测试模块(增量,不重编其余模块)
        if not (ROOT_DIR / "test" / module).is_dir():
            fail(f"test module not found: test/{module}")
        cmd_build_target(f"test_{module}")
        say(f"test: ctest -R '^test_{module}$'")
        run_logged("test", ["ctest", "--test-dir", str(BUILD_DIR),
                            "-R", f"^test_{module}$", "--output-on-failure"])
        return
    # 无参数:编译全部目标(测试可执行文件分散在各模块 target),再运行全部测试
    TARGET = "all"
    cmd_build()
    say("test: ctest --test-dir " + str(BUILD_DIR))
    run_logged("test", ["ctest", "--test-dir", str(BUILD_DIR), "--output-on-failure"])


def cmd_run() -> None:
    global TARGET
    TARGET = "all"
    cmd_build()
    exe = BUILD_DIR / ("bin/dm_main.exe" if os.name == "nt" else "bin/dm_main")
    say(f"run: {exe}")
    # 直接运行,输出直通控制台(不写日志);按子进程退出码结束
    rc = subprocess.run([str(exe)]).returncode
    if rc != 0:
        raise SystemExit(rc)


def cmd_clean() -> None:
    say(f"clean: removing {BUILD_DIR}")
    shutil.rmtree(BUILD_DIR, ignore_errors=True)


def cmd_check() -> None:
    script = ROOT_DIR / "test" / "bld" / "check_bld.py"
    if not script.exists():
        fail(f"check script not found: {script}")
    say(f"check: {script}")
    rc = subprocess.run([sys.executable, str(script)]).returncode
    if rc != 0:
        raise SystemExit(rc)


def _collect_lint_files() -> list:
    """收集核心(dm)/插件(plug)/应用(src)及 compile_commands.json 中已启用的 public/ext/*/src/**/*.c。"""
    import json

    roots = (
        ROOT_DIR / "public" / "core" / "dm" / "src",
        ROOT_DIR / "public" / "plug",
        ROOT_DIR / "src",
    )
    skip = {(ROOT_DIR / "public" / "core" / "dm" / "src" / "adapter" / "adapter.c").resolve()}
    seen = set()
    files = []
    for base in roots:
        if not base.is_dir():
            continue
        for p in sorted(base.rglob("*.c")):
            rp = p.resolve()
            if rp not in skip and rp not in seen:
                seen.add(rp)
                files.append(p)
    # 若当前构建启用了 public/ext/*，从 compile_commands.json 自动纳管已启用的自有 ext .c（排除 third_party/）
    cc_path = BUILD_DIR / "compile_commands.json"
    ext_root = (ROOT_DIR / "public" / "ext").resolve()
    ext_tp = (ROOT_DIR / "public" / "ext" / "third_party").resolve()
    if cc_path.is_file() and ext_root.is_dir():
        try:
            entries = json.loads(cc_path.read_text(encoding="utf-8"))
        except (OSError, ValueError):
            entries = []
        ext_files = []
        for ent in entries:
            fp_raw = ent.get("file", "")
            if not fp_raw:
                continue
            fp = Path(fp_raw)
            if not fp.is_absolute():
                fp = Path(ent.get("directory", str(BUILD_DIR))) / fp
            rp = fp.resolve()
            if rp.suffix != ".c" or not rp.is_file() or rp in seen:
                continue
            try:
                rp.relative_to(ext_root)
            except ValueError:
                continue
            try:
                rp.relative_to(ext_tp)
                continue
            except ValueError:
                pass
            seen.add(rp)
            ext_files.append(rp)
        files.extend(sorted(ext_files))
    return files


def cmd_lint() -> None:
    """运行 clang-tidy 深度静态分析(使用仓根 .clang-tidy + build/compile_commands.json)。"""
    global WANT_CMDDM
    tidy_env = os.environ.get("CLANG_TIDY", "").strip()
    if tidy_env:
        tidy = shutil.which(tidy_env) or (tidy_env if Path(tidy_env).is_file() else "")
        if not tidy:
            fail(f"CLANG_TIDY='{tidy_env}' is not executable or not found in PATH")
    else:
        tidy = shutil.which("clang-tidy") or ""
        if not tidy:
            fail("clang-tidy not found (install LLVM clang-tidy or set CLANG_TIDY)")
    # 确保 compile_commands.json 存在且覆盖 cmddm 全部自有源文件
    if not (BUILD_DIR / "compile_commands.json").exists() or not cmddm_configured():
        WANT_CMDDM = True
        CMAKE_ARGS.append("-DDM_BUILD_CMDDM=ON")
        cmd_configure()
    files = _collect_lint_files()
    if not files:
        fail("lint: no C source files found")
    say(f"lint: {tidy} -p {BUILD_DIR} ({len(files)} files)")
    passed = 0
    failed = 0
    for f in files:
        rel_p = f.relative_to(ROOT_DIR).as_posix()
        try:
            res = subprocess.run(
                [tidy, "--quiet", "-p", str(BUILD_DIR), "--warnings-as-errors=*", str(f)],
                text=True,
                capture_output=True,
            )
        except OSError as exc:
            fail(f"lint: failed to run '{tidy}': {exc}")
        if res.returncode == 0:
            passed += 1
            print(f"PASS  {rel_p}")
        else:
            failed += 1
            print(f"FAIL  {rel_p}")
            if res.stdout.strip():
                print(res.stdout.rstrip())
            if res.stderr.strip():
                print(res.stderr.rstrip())
    print(f"==== lint: {passed} passed, {failed} failed ====")
    if failed != 0:
        raise SystemExit(1)


def cmd_verify() -> None:
    """一键全检: check(22项) -> dmcmd debug all -> lint(clang-tidy) -> dmcmd test。"""
    global BUILD_TYPE, TARGET, WANT_CMDDM
    say("verify [1/4]: static gates (check)")
    cmd_check()
    say("verify [2/4]: strict debug build (dmcmd debug all)")
    BUILD_TYPE = "Debug"
    WANT_CMDDM = True
    CMAKE_ARGS.append("-DDM_BUILD_CMDDM=ON")
    TARGET = "all"
    cmd_conf_build()
    say("verify [3/4]: clang-tidy deep static analysis (lint)")
    cmd_lint()
    say("verify [4/4]: full test suite (dmcmd test)")
    cmd_test(["build.py", "test"])
    say("verify: ALL PASSED (check + debug all + lint + test)")


def cmd_hooks() -> None:
    """启用仓库内置 .githooks 三检签章钩子（build + lint + check）。"""
    hooks_dir = ROOT_DIR / ".githooks"
    if not hooks_dir.is_dir():
        fail(f"hooks directory not found: {hooks_dir}")
    for name in ("pre-commit", "commit-msg", "pre-push"):
        hp = hooks_dir / name
        if hp.is_file():
            try:
                hp.chmod(hp.stat().st_mode | 0o111)
            except OSError:
                pass
    rc = subprocess.run(["git", "config", "core.hooksPath", ".githooks"], cwd=str(ROOT_DIR)).returncode
    if rc != 0:
        fail("git config core.hooksPath .githooks failed")
    say("hooks: installed core.hooksPath=.githooks (pre-commit + commit-msg + pre-push active)")


def usage() -> None:
    print("""usage: python build.py <command> [target] [dmcmd]

  (default)    Debug static library build (dm_static)
  static       Debug static library build (dm_static)
  shared       Debug shared library build (dm)
  all          Debug build all targets
  debug [t]    Debug configure + build (target default: static; assertions on)
  release [t]  Release configure + build (target default: static; optimized)
  configure    generate the build system in build/
  build [t]    compile only (target default: static)
  test         build & run all modular tests (CTest)
  test <m>     build & run one test module only (e.g. test hello)
  test clean [m] clean test module output (default: all modules)
  check        run coding-style, C++20 & layer-dependency gates (22 checks)
  lint         run clang-tidy static analysis on all own handwritten .c files
  verify       run full pipeline: check -> dmcmd debug all -> lint -> test
  hooks        install repo .githooks (build+lint+check gate stamp & waiver)
  run          build & run the demo application (dm_main)
  clean        remove the whole build/ directory
  help         show this message

[target]: static | shared | all (default static)

[dmcmd]:  build with the dm-side console host (cmddm) enabled; injects
          -DDM_BUILD_CMDDM=ON. Default: cmddm is NOT built. Place it anywhere,
          e.g. 'python build.py dmcmd all' or 'python build.py all dmcmd'.

env: GENERATOR, CMAKE_BUILD_TYPE, CMAKE_ARGS, JOBS (DM_* aliases accepted)
""")


def main(argv: list) -> None:
    global BUILD_TYPE, CMAKE_ARGS, WANT_CMDDM
    setup_msys2_path()
    # dmcmd 标志:可出现在任意位置,一旦出现即注入 -DDM_BUILD_CMDDM=ON(dm 侧命令行主机),
    # 缺省不注入则 cmddm 模块不编译(公共 CMake 选项默认 OFF)。
    WANT_CMDDM = dmcmd = "dmcmd" in argv
    argv = [argv[0]] + [a for a in argv[1:] if a != "dmcmd"]
    if dmcmd:
        CMAKE_ARGS.append("-DDM_BUILD_CMDDM=ON")
    cmd = argv[1] if len(argv) > 1 else "static"

    if cmd in ("static", "shared", "all"):
        set_target_opt(cmd)
        cmd_conf_build()
    elif cmd == "debug":
        BUILD_TYPE = "Debug"
        set_target_opt(argv[2] if len(argv) > 2 else "")
        cmd_conf_build()
    elif cmd == "release":
        BUILD_TYPE = "Release"
        set_target_opt(argv[2] if len(argv) > 2 else "")
        cmd_conf_build()
    elif cmd == "configure":
        cmd_configure()
    elif cmd == "build":
        set_target_opt(argv[2] if len(argv) > 2 else "")
        cmd_build()
    elif cmd == "test":
        cmd_test(argv)
    elif cmd == "check":
        cmd_check()
    elif cmd == "lint":
        cmd_lint()
    elif cmd == "verify":
        cmd_verify()
    elif cmd == "hooks":
        cmd_hooks()
    elif cmd == "run":
        cmd_run()
    elif cmd == "clean":
        cmd_clean()
    elif cmd in ("help", "-h", "--help"):
        usage()
    else:
        fail(f"unknown command: {cmd} (see 'python build.py help')")


if __name__ == "__main__":
    main(sys.argv)
