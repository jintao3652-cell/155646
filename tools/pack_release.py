#!/usr/bin/env python3
"""发布包打包 + 上传前校验（软件中心 / 客户端自更新）。

## 为什么需要它

2026-11-27 的三次真机失败全部来自**包本身**，而不是客户端：

| 现象（弹窗原文） | 包的真相 |
|---|---|
| `包内 XFlySimClient.exe 不是有效的 Windows 程序：开头不是 MZ（实际前 8 字节：3c68746d6c3e3430）` | 那个"exe"是 16 字节的 `<html>40…` —— 浏览器 404 页面被存成了 exe |
| `包内 XFlySimClient.exe 是 0 字节` | 打包时 exe 还没生成好（PyInstaller 没跑/被杀毒清空） |
| `更新包里没有 XFlySimClient.exe（包内前几项：webui/dist/index.html）` | 只打了前端，成了"部分包"（现在客户端允许，但要确认是有意的） |

所以：**先 pack，再用同一个工具 --check 自检，最后才上传**。

## 用法

    :: 1) 打包（默认取 dist/XFlySimClient.exe + dist/XUpdate.exe + webui/dist）
    python tools/pack_release.py pack --version 1.0.2 --logs "1. xxx\n2. yyy"
    :: 产物：build/release/XFlySimClient-1.0.2.zip

    :: 2) 上传前校验（也适用于别人给你的任意 zip）
    python tools/pack_release.py check build/release/XFlySimClient-1.0.2.zip

    :: 3) 只算 md5 / 生成接口 JSON（link 填你在服务端的下载地址）
    python tools/pack_release.py check X.zip --link https://cloud.xflysim.com/f/xx/X.zip --json

校验项：zip 可读、路径合法（禁绝对路径/盘符/`..`/反斜杠逃逸）、
整包必含 `XFlySimClient.exe` 且是有效 PE 且非 0 字节、解压总量上限。
"""
from __future__ import annotations

import argparse
import hashlib
import json
import os
import sys
import time
import zipfile

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
EXE_NAME = "XFlySimClient.exe"
MAX_MEMBER = 512 * 1024 * 1024
MAX_TOTAL = 2 * 1024 * 1024 * 1024


def _pe_probe(data: bytes) -> tuple[bool, str]:
    if len(data) < 0x40:
        return False, f"文件过短（{len(data)} 字节）"
    if data[:2] != b"MZ":
        return False, f"开头不是 MZ（实际前 8 字节：{data[:8].hex()}）"
    off = int.from_bytes(data[0x3C:0x40], "little")
    if not 0x40 <= off <= 0x1000:
        return False, f"e_lfanew 异常（0x{off:x}）"
    if data[off:off + 4] != b"PE\0\0":
        return False, f"缺少 PE 签名（e_lfanew=0x{off:x}）"
    return True, ""


def _client_version() -> str:
    try:
        sys.path.insert(0, ROOT)
        from xfly_client.version import CLIENT_VERSION
        return CLIENT_VERSION
    except Exception:
        return "0.0.0"


# ---------------------------------------------------------------- 打包

def default_sources() -> list[tuple[str, str]]:
    """(源文件, 包内相对路径)。打包后解压即安装：exe 在根、webui 原样。"""
    out: list[tuple[str, str]] = []
    for name in (EXE_NAME, "XUpdate.exe"):
        p = os.path.join(ROOT, "dist", name)
        if os.path.isfile(p):
            out.append((p, name))
    webui = os.path.join(ROOT, "webui", "dist")
    for base, _dirs, files in os.walk(webui):
        for f in files:
            full = os.path.join(base, f)
            rel = os.path.relpath(full, webui).replace("\\", "/")
            out.append((full, f"webui/dist/{rel}"))
    return out


def cmd_pack(args) -> int:
    srcs = default_sources()
    if args.only_exe:
        srcs = [(s, d) for s, d in srcs if d.endswith(".exe")]
    exe = next((s for s, d in srcs if d == EXE_NAME), "")
    if not exe:
        print(f"[x] 找不到 dist/{EXE_NAME}：先跑 build_exe.ps1，再打包",
              file=sys.stderr)
        return 2
    if os.path.getsize(exe) <= 0:
        print(f"[x] dist/{EXE_NAME} 是 0 字节（打包未完成或被清空）", file=sys.stderr)
        return 2
    with open(exe, "rb") as f:
        ok, why = _pe_probe(f.read(4096))
    if not ok:
        print(f"[x] dist/{EXE_NAME} 不是有效 PE：{why}", file=sys.stderr)
        return 2

    version = args.version or _client_version()
    out_dir = args.out_dir or os.path.join(ROOT, "build", "release")
    os.makedirs(out_dir, exist_ok=True)
    out = args.out or os.path.join(out_dir, f"XFlySimClient-{version}.zip")
    with zipfile.ZipFile(out, "w", zipfile.ZIP_DEFLATED) as zf:
        for src, rel in srcs:
            zf.write(src, rel)
    print(f"[+] 已打包 {out}（{len(srcs)} 个文件，{os.path.getsize(out)} 字节）")
    print(json.dumps(_release_json(out, version, args.logs, args.link),
                     ensure_ascii=False, indent=2))
    return 0


# ---------------------------------------------------------------- 校验

def _release_json(path: str, version: str, logs: str, link: str) -> dict:
    with open(path, "rb") as f:
        md5 = hashlib.md5(f.read()).hexdigest()
    return {
        "softwareName": "XFlySim Client",
        "version": version,
        "logs": logs,
        "link": link or "<上传后的直链>",
        "md5": md5,
        "createdTime": time.strftime("%Y-%m-%dT%H:%M:%S"),
    }


def cmd_check(args) -> int:
    path = args.package
    if not os.path.isfile(path):
        print(f"[x] 文件不存在：{path}", file=sys.stderr)
        return 2
    if not zipfile.is_zipfile(path):
        print("[x] 不是 zip（软件中心整包更新只接受 zip）", file=sys.stderr)
        return 2
    problems: list[str] = []
    exe_ok = False
    exe_present = False
    total = 0
    with zipfile.ZipFile(path) as zf:
        names = [i for i in zf.infolist() if not i.is_dir()]
        if not names:
            problems.append("包内没有任何文件")
        for info in names:
            name = info.filename
            norm = name.replace("\\", "/")
            if norm.startswith("/") or (len(norm) > 1 and norm[1] == ":"):
                problems.append(f"绝对路径成员：{name}")
            if ".." in norm.split("/"):
                problems.append(f"路径穿越成员：{name}")
            if info.file_size > MAX_MEMBER:
                problems.append(f"单文件超限：{name}（{info.file_size} 字节）")
            total += info.file_size
            if os.path.basename(norm).lower() == EXE_NAME.lower():
                exe_present = True
                if info.file_size <= 0:
                    problems.append(f"{name} 是 0 字节")
                else:
                    with zf.open(info) as fh:
                        ok, why = _pe_probe(fh.read(4096))
                    if ok:
                        exe_ok = True
                    else:
                        problems.append(f"{name} 不是有效 PE：{why}")
        if total > MAX_TOTAL:
            problems.append("解压后总量超限，疑似压缩炸弹")
    result = {
        "package": os.path.abspath(path),
        "files": len(names),
        "uncompressed_bytes": total,
        "has_exe": exe_ok,
        "exe_member": exe_present,
        "partial": not exe_present,
        "problems": problems,
    }
    if args.json:
        print(json.dumps({**result,
                          "release": _release_json(
                              path, args.version or _client_version(),
                              args.logs, args.link)},
                         ensure_ascii=False, indent=2))
    else:
        print(f"包：{result['package']}")
        print(f"文件数：{result['files']}  解压后：{total} 字节")
        if exe_present:
            print(f"含 {EXE_NAME}：{'是（PE 有效）' if exe_ok else '有但无效'}")
        else:
            print(f"含 {EXE_NAME}：否（前端部分包）")
        if problems:
            print("问题：")
            for p in problems:
                print(f"  [!] {p}")
        else:
            print("校验通过：可以直接上传")
        if not exe_ok and not problems:
            print("提示：这是前端部分包，客户端只会覆盖包内文件、保留旧 exe。")
            print("      发布整包时请确认 dist/XFlySimClient.exe 已生成。")
        release = _release_json(path, args.version or _client_version(),
                                args.logs, args.link)
        print("接口 JSON（填进管理中心的版本记录）：")
        print(json.dumps(release, ensure_ascii=False, indent=2))
    return 0 if not problems else 2


def main() -> int:
    ap = argparse.ArgumentParser(description="发布包打包 / 上传前校验")
    sub = ap.add_subparsers(dest="cmd", required=True)

    p_pack = sub.add_parser("pack", help="从 dist/ 与 webui/dist 打包")
    p_pack.add_argument("--version", default="")
    p_pack.add_argument("--logs", default="")
    p_pack.add_argument("--link", default="")
    p_pack.add_argument("--out", default="")
    p_pack.add_argument("--out-dir", default="")
    p_pack.add_argument("--only-exe", action="store_true",
                        help="只打 exe（不打 webui/dist）")
    p_pack.set_defaults(func=cmd_pack)

    p_check = sub.add_parser("check", help="上传前校验任意 zip")
    p_check.add_argument("package")
    p_check.add_argument("--version", default="")
    p_check.add_argument("--logs", default="")
    p_check.add_argument("--link", default="")
    p_check.add_argument("--json", action="store_true")
    p_check.set_defaults(func=cmd_check)

    args = ap.parse_args()
    return args.func(args)


if __name__ == "__main__":
    sys.exit(main())