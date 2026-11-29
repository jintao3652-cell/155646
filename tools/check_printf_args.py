#!/usr/bin/env python3
"""C 侧 snprintf 格式串 / 实参对位检查（自审用）。

## 为什么需要它

`flight_data` 的 JSON 是一条约 60 个转换的巨型 `snprintf`，参数全在几十行
之后。少一个、多一个、或者 `%d` 配 `double`，**编译器默认不报错**，运行期
表现为：后面所有字段整体错位（或者打印出垃圾浮点），而且只在特定字段
组合下才看得出来 —— 这类 bug 排查成本极高，必须机器来卡。

## 用法

    python tools/check_printf_args.py XConnect/src/datarefs.c MConnect/src/datadefs.c

退出码 0 = 全部对位；1 = 有可疑点（打印文件:行号 + 转换列表 + 实参个数）。
"""
from __future__ import annotations

import re
import sys

# 转换说明符：%[flags][width][.prec][length]conv
SPEC = re.compile(r"%[-+ #0]*(?:\*|\d+)?(?:\.(?:\*|\d+))?(?:hh|h|ll|l|z|j|t|L)?([diouxXeEfgGaAcsp%])")

LEN_FIX = {"l", "ll", "h", "hh", "z", "j", "t", "L"}


def _join_literals(text: str) -> tuple[str, int]:
    """把连续的 "..." 字面量拼起来（跳过注释），返回 (拼接结果, 起始行号)。"""
    out: list[str] = []
    line = 0
    first = 0
    i = 0
    while i < len(text):
        ch = text[i]
        if ch == "\n":
            line += 1
        if text.startswith("/*", i):
            j = text.find("*/", i + 2)
            i = len(text) if j < 0 else j + 2
            continue
        if text.startswith("//", i):
            j = text.find("\n", i)
            i = len(text) if j < 0 else j
            continue
        if ch == '"':
            j = i + 1
            buf = []
            while j < len(text) and text[j] != '"':
                if text[j] == "\\":
                    buf.append(text[j:j + 2])
                    j += 2
                    continue
                buf.append(text[j])
                j += 1
            if not first:
                first = line + 1
            out.append("".join(buf))
            i = j + 1
            # 只在"空行/分号/逗号后面的新字符串"处断开拼接，这里宽松处理：
            # 由调用方按 snprintf( 起点切块，所以直接继续拼。
            continue
        i += 1
    return "".join(out), first


def check_file(path: str) -> list[str]:
    problems: list[str] = []
    with open(path, "r", encoding="utf-8", errors="replace") as f:
        text = f.read()

    # 逐个 snprintf( 调用：从名字后第一个 '(' 起做括号配平
    for m in re.finditer(r"\bsnprintf\s*\(", text):
        start = m.end() - 1
        depth = 0
        i = start
        while i < len(text):
            if text[i] == "(":
                depth += 1
            elif text[i] == ")":
                depth -= 1
                if depth == 0:
                    break
            i += 1
        call = text[start:i + 1]
        line_no = text[:m.start()].count("\n") + 1

        # 参数按顶层逗号切分
        args: list[str] = []
        buf: list[str] = []
        depth = 0
        in_str = False
        j = 1
        while j < len(call) - 1:
            c = call[j]
            if in_str:
                buf.append(c)
                if c == '"' and call[j - 1] != "\\":
                    in_str = False
                j += 1
                continue
            if c == '"':
                in_str = True
                buf.append(c)
            elif c in "([{":
                depth += 1
                buf.append(c)
            elif c in ")]}":
                depth -= 1
                buf.append(c)
            elif c == "," and depth == 0:
                args.append("".join(buf).strip())
                buf = []
            else:
                buf.append(c)
            j += 1
        if buf:
            args.append("".join(buf).strip())

        # snprintf(dest, size, fmt, ...) → 格式串是第 3 个实参
        if len(args) < 3:
            continue
        fmt, _ln = _join_literals(args[2])
        if "%" not in fmt:
            continue
        specs = [s for s in SPEC.findall(fmt) if s != "%"]
        n_args = len(args) - 3
        if len(specs) != n_args:
            problems.append(
                f"{path}:{line_no}: 格式串 {len(specs)} 个转换，实参 {n_args} 个"
                f"  specs={''.join(specs)}")

        # 粗查类型：%d/%s/%u 的实参不应是明显的浮点表达式
        for idx, spec in enumerate(specs):
            arg = args[idx + 3] if idx + 3 < len(args) else ""
            if spec in "diouxXc" and re.search(r"\.\d+f\b", arg):
                problems.append(
                    f"{path}:{line_no}: 第 {idx + 1} 个转换 %{spec} 配了浮点表达式：{arg[:60]}")
            if spec == "s" and re.fullmatch(r"[-+]?\d+(\.\d+)?f?", arg.strip()):
                problems.append(
                    f"{path}:{line_no}: 第 {idx + 1} 个转换 %s 配了数字字面量：{arg}")
    return problems


def main(argv: list[str]) -> int:
    files = argv[1:] or ["XConnect/src/datarefs.c", "MConnect/src/datadefs.c"]
    bad: list[str] = []
    for p in files:
        bad += check_file(p)
    if bad:
        print("发现可疑点：")
        for b in bad:
            print("  [!]", b)
        return 1
    print(f"OK：{len(files)} 个文件的 snprintf 格式串与实参全部对位")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))