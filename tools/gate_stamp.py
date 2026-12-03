#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
Git 钩子三检签章与 CI 防绕过核验工具（build + lint + check）。

设计目标：
  1. 标准提交路径（默认强制三检同时通过）：
     - pre-commit 对代码/构建改动自动执行：
         ① check（22 项编码与五层规范）
         ② build（dmcmd debug all，全目标 -Wall -Wextra -Werror）
         ③ lint（clang-tidy 深度静态分析）
       （纯文档改动仅执行 check）
     - 全部通过后写入当前暂存树哈希收据 .git/dm_gate_receipt；
     - commit-msg 校验收据与当前 git write-tree 一致，并自动在提交信息末尾签章：
         Gate-Status: PASS (build+lint+check) tree=<12位tree-sha>

  2. 特殊情况豁免申请通道（有迹可循 + 必须注明原因 + CI 强审）：
     - 设置环境变量 DM_GATE_BYPASS="<跳过项> | <原因与补救计划>" 进行提交，
       例如：DM_GATE_BYPASS="lint | emergency hotfix, follow-up #12" git commit -m "..."
     - 或在提交信息末尾手写规范声明：
         Gate-Bypass: <跳过项> | Reason: <具体原因>
     - 豁免提交绝不签发 Gate-Status: PASS，git log 一眼可见；
     - 推到远端后，CI 要求走 PR 并由仓库维护者打上 approved-gate-bypass 标签才放行；
       直接 --no-verify 既无有效签章又无豁免说明的提交，CI 直接红灯打回。

用法：
  python3 tools/gate_stamp.py pre-commit
  python3 tools/gate_stamp.py commit-msg <commit_msg_file>
  python3 tools/gate_stamp.py pre-push
  python3 tools/gate_stamp.py verify-ci [--base <sha>] [--head <sha>]
"""

from __future__ import annotations

import argparse
import json
import os
import re
import subprocess
import sys
from pathlib import Path

ROOT_DIR = Path(__file__).resolve().parent.parent

RE_PASS_TRAILER = re.compile(
    r"^Gate-Status:\s*PASS\s*\(([^)]+)\)\s+tree=([0-9a-f]{12})\s*$",
    re.MULTILINE,
)
RE_BYPASS_TRAILER = re.compile(
    r"^Gate-Bypass:\s*([^|\n]+?)\s*\|\s*Reason:\s*(.+?)\s*$",
    re.MULTILINE,
)

DOC_ONLY_EXTS = {".md", ".txt"}
DOC_ONLY_NAMES = {"LICENSE", "NOTICE", "SECURITY.md", "README.md", "README.en.md"}


def run(cmd: list[str], cwd: Path = ROOT_DIR, check: bool = True) -> subprocess.CompletedProcess:
    proc = subprocess.run(cmd, cwd=str(cwd), capture_output=True, text=True)
    if check and proc.returncode != 0:
        err = (proc.stderr or proc.stdout).strip()
        raise RuntimeError(f"command failed ({proc.returncode}): {' '.join(cmd)}\n{err}")
    return proc


def run_passthrough(cmd: list[str], cwd: Path = ROOT_DIR) -> int:
    return subprocess.run(cmd, cwd=str(cwd)).returncode


def git_dir() -> Path:
    res = run(["git", "rev-parse", "--git-dir"])
    p = Path(res.stdout.strip())
    return p if p.is_absolute() else (ROOT_DIR / p).resolve()


def receipt_path() -> Path:
    return git_dir() / "dm_gate_receipt.json"


def staged_tree_sha() -> str:
    return run(["git", "write-tree"]).stdout.strip()


def staged_files() -> list[str]:
    res = run(["git", "diff", "--cached", "--name-only"])
    return [line.strip() for line in res.stdout.splitlines() if line.strip()]


def is_doc_only(paths: list[str]) -> bool:
    if not paths:
        return True
    for p in paths:
        name = Path(p).name
        ext = Path(p).suffix.lower()
        if name in DOC_ONLY_NAMES or ext in DOC_ONLY_EXTS:
            continue
        return False
    return True


def parse_env_bypass() -> tuple[str, str] | None:
    raw = os.environ.get("DM_GATE_BYPASS", "").strip()
    if not raw:
        return None
    if "|" not in raw:
        print(
            "[gate] ERROR: DM_GATE_BYPASS must use format '<items> | <reason>', "
            'e.g. DM_GATE_BYPASS="lint | hotfix without clang-tidy"',
            file=sys.stderr,
        )
        sys.exit(1)
    items, reason = [part.strip() for part in raw.split("|", 1)]
    if not items or len(reason) < 4:
        print(
            "[gate] ERROR: DM_GATE_BYPASS requires non-empty skipped items and a meaningful reason (>= 4 chars).",
            file=sys.stderr,
        )
        sys.exit(1)
    return items, reason


def cmd_pre_commit() -> int:
    paths = staged_files()
    if not paths:
        return 0

    tree = staged_tree_sha()
    rpath = receipt_path()
    rpath.unlink(missing_ok=True)

    bypass = parse_env_bypass()
    if bypass is not None:
        items, reason = bypass
        print(f"\x1b[1;33m[gate] WAIVER MODE ACTIVE: skipping [{items}] — Reason: {reason}\x1b[0m")
        print("[gate] NOTE: This commit will NOT receive Gate-Status: PASS and requires maintainer approval in CI.")
        rpath.write_text(
            json.dumps(
                {
                    "status": "BYPASS",
                    "tree": tree,
                    "items": items,
                    "reason": reason,
                },
                ensure_ascii=False,
            ),
            encoding="utf-8",
        )
        return 0

    doc_only = is_doc_only(paths)
    py = sys.executable or "python3"

    if doc_only:
        print("[gate] pre-commit: doc-only change detected -> running check (22 gates)")
        if run_passthrough([py, "build.py", "check"]) != 0:
            print("[gate] FAIL: build.py check failed. Fix issues or apply via DM_GATE_BYPASS.", file=sys.stderr)
            return 1
        gates = "check"
    else:
        print("[gate] pre-commit [1/3]: coding standard & 5-layer gates (build.py check)")
        if run_passthrough([py, "build.py", "check"]) != 0:
            print("[gate] FAIL: check failed.", file=sys.stderr)
            return 1
        print("[gate] pre-commit [2/3]: strict -Werror compile (build.py dmcmd debug all)")
        if run_passthrough([py, "build.py", "dmcmd", "debug", "all"]) != 0:
            print("[gate] FAIL: compile failed.", file=sys.stderr)
            return 1
        print("[gate] pre-commit [3/3]: static analysis (build.py lint)")
        if run_passthrough([py, "build.py", "lint"]) != 0:
            print("[gate] FAIL: lint failed.", file=sys.stderr)
            return 1
        gates = "build+lint+check"

    rpath.write_text(
        json.dumps({"status": "PASS", "tree": tree, "gates": gates}, ensure_ascii=False),
        encoding="utf-8",
    )
    print(f"\x1b[1;32m[gate] pre-commit PASSED ({gates}) tree={tree[:12]}\x1b[0m")
    return 0


def cmd_commit_msg(msg_file: Path) -> int:
    text = msg_file.read_text(encoding="utf-8")
    tree = staged_tree_sha()
    tree12 = tree[:12]

    # 剥离用户误手写或旧 amend 残留的 Gate-Status: PASS（只认本轮钩子实测收据）
    lines = [ln for ln in text.splitlines() if not RE_PASS_TRAILER.match(ln)]
    cleaned = "\n".join(lines).rstrip() + "\n"

    rpath = receipt_path()
    receipt = None
    if rpath.is_file():
        try:
            receipt = json.loads(rpath.read_text(encoding="utf-8"))
        except Exception:
            receipt = None
        rpath.unlink(missing_ok=True)

    # 1) 刚通过 pre-commit 三检且 tree 严格匹配
    if receipt and receipt.get("status") == "PASS" and receipt.get("tree") == tree:
        gates = receipt.get("gates", "build+lint+check")
        trailer = f"Gate-Status: PASS ({gates}) tree={tree12}"
        msg_file.write_text(cleaned + "\n" + trailer + "\n", encoding="utf-8")
        print(f"[gate] stamped commit message: {trailer}")
        return 0

    # 2) 通过环境变量申请了特殊豁免
    if receipt and receipt.get("status") == "BYPASS" and receipt.get("tree") == tree:
        if not RE_BYPASS_TRAILER.search(cleaned):
            trailer = f"Gate-Bypass: {receipt['items']} | Reason: {receipt['reason']}"
            msg_file.write_text(cleaned + "\n" + trailer + "\n", encoding="utf-8")
            print(f"[gate] stamped waiver trailer: {trailer}")
        return 0

    # 3) commit message 自身包含规范的 Gate-Bypass: ... | Reason: ...
    if RE_BYPASS_TRAILER.search(cleaned):
        msg_file.write_text(cleaned, encoding="utf-8")
        print("[gate] accepted explicit Gate-Bypass trailer (requires maintainer approval in CI).")
        return 0

    print(
        "[gate] ERROR: No valid gate receipt for current staged tree "
        f"({tree12}), and no valid 'Gate-Bypass: <items> | Reason: <reason>' trailer found.\n"
        "       Run commit normally with hooks enabled, or supply DM_GATE_BYPASS='<items> | <reason>'.",
        file=sys.stderr,
    )
    return 1


def inspect_commit_stamp(commit_sha: str) -> tuple[str, str]:
    """返回 (status, detail): status in {'PASS', 'BYPASS', 'MISSING', 'MISMATCH'}"""
    actual_tree = run(["git", "rev-parse", f"{commit_sha}^{{tree}}"]).stdout.strip()[:12]
    msg = run(["git", "log", "-1", "--format=%B", commit_sha]).stdout
    short = commit_sha[:7]

    m_pass = RE_PASS_TRAILER.search(msg)
    if m_pass:
        gates, stamped_tree = m_pass.group(1), m_pass.group(2)
        if stamped_tree == actual_tree:
            return "PASS", f"{short}: Gate-Status PASS ({gates}) tree={actual_tree}"
        return (
            "MISMATCH",
            f"{short}: TAMPERED/STALE Gate-Status tree={stamped_tree} != actual tree={actual_tree}",
        )

    m_bypass = RE_BYPASS_TRAILER.search(msg)
    if m_bypass:
        items, reason = m_bypass.group(1).strip(), m_bypass.group(2).strip()
        if items and len(reason) >= 4:
            return "BYPASS", f"{short}: Gate-Bypass [{items}] | Reason: {reason}"

    return "MISSING", f"{short}: missing valid Gate-Status or Gate-Bypass trailer (possible --no-verify)"


def cmd_pre_push() -> int:
    # 校验当前 HEAD 至少具备有效签章或显式豁免说明（阻止 --no-verify 偷推）
    head = run(["git", "rev-parse", "HEAD"]).stdout.strip()
    status, detail = inspect_commit_stamp(head)
    if status == "PASS":
        print(f"[gate] pre-push OK: {detail}")
        return 0
    if status == "BYPASS":
        print(f"\x1b[1;33m[gate] pre-push WARNING (WAIVER): {detail}\x1b[0m")
        print("[gate] NOTE: Remote CI will hold merge until a maintainer approves the waiver.")
        return 0
    print(f"[gate] pre-push REJECTED: {detail}", file=sys.stderr)
    print(
        "[gate] Fix: re-commit with hooks active (python3 build.py hooks) so build+lint+check runs and stamps HEAD.",
        file=sys.stderr,
    )
    return 1


def pr_has_bypass_label() -> bool:
    ev_path = os.environ.get("GITHUB_EVENT_PATH", "")
    if not ev_path or not os.path.isfile(ev_path):
        return False
    try:
        ev = json.loads(Path(ev_path).read_text(encoding="utf-8"))
        labels = ev.get("pull_request", {}).get("labels", [])
        return any(lb.get("name") == "approved-gate-bypass" for lb in labels)
    except Exception:
        return False


def cmd_verify_ci(base: str, head: str) -> int:
    commits: list[str] = []
    if base and base != "0" * 40:
        res = run(["git", "rev-list", f"{base}..{head}"], check=False)
        if res.returncode == 0 and res.stdout.strip():
            commits = res.stdout.strip().splitlines()
    if not commits:
        commits = [run(["git", "rev-parse", head]).stdout.strip()]

    approved_waiver = pr_has_bypass_label()
    failed = False
    for sha in commits:
        status, detail = inspect_commit_stamp(sha)
        if status == "PASS":
            print(f"PASS   {detail}")
        elif status == "BYPASS":
            if approved_waiver:
                print(f"WAIVED {detail} (approved via 'approved-gate-bypass' PR label)")
            else:
                print(f"FAIL   {detail} -> requires PR label 'approved-gate-bypass' from maintainer", file=sys.stderr)
                failed = True
        else:
            print(f"FAIL   {detail}", file=sys.stderr)
            failed = True

    return 1 if failed else 0


def main() -> int:
    ap = argparse.ArgumentParser(description="DM commit gate receipt & CI stamp verifier")
    sub = ap.add_subparsers(dest="cmd", required=True)
    sub.add_parser("pre-commit")
    p_cm = sub.add_parser("commit-msg")
    p_cm.add_argument("msg_file", type=Path)
    sub.add_parser("pre-push")
    p_ci = sub.add_parser("verify-ci")
    p_ci.add_argument("--base", default="")
    p_ci.add_argument("--head", default="HEAD")
    args = ap.parse_args()

    if args.cmd == "pre-commit":
        return cmd_pre_commit()
    if args.cmd == "commit-msg":
        return cmd_commit_msg(args.msg_file)
    if args.cmd == "pre-push":
        return cmd_pre_push()
    if args.cmd == "verify-ci":
        return cmd_verify_ci(args.base, args.head)
    return 1


if __name__ == "__main__":
    sys.exit(main())
