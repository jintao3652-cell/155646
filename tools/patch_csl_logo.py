#!/usr/bin/env python3
"""X-CSL 包 logo 灯门控补丁。

症状：对端 ACC 明明报 logo_on=false，XP 里 AI 机在机位/夜间仍亮着 LOGO 灯。

根因（B738 等 5578 个 OBJ 实证）：X-CSL 发行包只给
beacon/taxi/landing/nav/strobe 五组灯绑了
``ANIM_hide -1.0 0.0 libxplanemp/controls/xxx_lites_on`` 门控，
唯独 logo 灯是一对裸的 ``LIGHT_PARAM full_custom_halo_night``（纯夜间
光晕、不绑任何 dataref）——夜里永远亮。

修复：把每处未门控的灯光行包进
    ANIM_begin
        ANIM_hide  -1.0 0.0  libxplanemp/controls/<对应>_lites_on
        ... 原灯光行 ...
    ANIM_end
门控名按灯光类型选择（logo/beacon/taxi/landing/nav/strobe/taillight）。
与包内已有门控写法逐字一致（ANIM_hide v1 v2 dataref：值 ∈ [-1,0] 时隐藏，
>0 时显示）。

幂等：先按 ANIM 门控扫描，已门控的行不再处理；.orig 备份只写一次。
用法：python tools/patch_csl_logo.py "<XP>/Resources/plugins/XConnect/CSL"
"""

import os
import re
import sys

LIGHT_RE = re.compile(r'^(LIGHT\w*|LIGHT_PARAM)\b')
HIDE_RE = re.compile(r'ANIM_hide\s+[-\d.]+\s+[-\d.]+\s+(\S+)')
GATE_RE = re.compile(r'libxplanemp/controls/(\w+)')

# 灯光类型 → libxplanemp 门控 dataref（按名称关键词，先长后短匹配）
GATE_RULES = [
    ('full_custom_halo_night', 'logo_lites_on'),
    ('logo', 'logo_lites_on'),
    ('beacon', 'beacon_lites_on'),
    ('taillight', 'nav_lites_on'),
    ('strobe', 'strobe_lites_on'),
    ('landing', 'landing_lites_on'),
    ('headlight', 'landing_lites_on'),
    ('taxi', 'taxi_lites_on'),
    ('nav', 'nav_lites_on'),
]


def gate_for(light_line: str) -> str | None:
    low = light_line.lower()
    for kw, gate in GATE_RULES:
        if kw in low:
            return gate
    return None


def scan_ungated(lines):
    """返回 [(行号0基, 门控名)]：未被任何 lites_on 门控覆盖的灯光行。"""
    out = []
    depth = 0
    gates = []  # 每层 ANIM 块内生效的门控名集合
    for i, line in enumerate(lines):
        s = line.strip()
        if s.startswith('ANIM_begin'):
            depth += 1
            gates.append(set())
        elif s.startswith('ANIM_end'):
            if depth > 0:
                gates.pop()
                depth -= 1
        else:
            m = HIDE_RE.search(s)
            if m:
                g = GATE_RE.search(m.group(1))
                if g and gates:
                    gates[-1].add(g.group(1))
            elif LIGHT_RE.match(s):
                active = set()
                for layer in gates:
                    active |= layer
                if not active:
                    gate = gate_for(s)
                    if gate:
                        out.append((i, gate))
    return out


def patch_lines(lines, ungated):
    """把未门控灯光行按连续段包进 ANIM 门控块。段内允许夹注释/空行。

    ⚠️ 少数 OBJ 最后一行没有换行符（B738fa.obj 实证）：直接在它后面插
    'ANIM_end\\n' 会拼成 "...0.40ANIM_end"，ANIM_end 变成灯光行的一部分、
    token 失效 → ANIM 配对被破坏。所以先把所有行归一化为带换行。"""
    patched = [ln if ln.endswith('\n') else ln + '\n' for ln in lines]
    # 倒序处理，插入不移动未处理行号
    runs = []  # (start, end, gate)
    i = 0
    n = len(ungated)
    while i < n:
        start, gate = ungated[i]
        end = start
        j = i
        while j + 1 < n and ungated[j + 1][1] == gate:
            # 允许夹空行/注释；若中间出现其它指令行则断开
            between = [ln.strip() for ln in patched[ungated[j][0] + 1:ungated[j + 1][0]]]
            if any(b and not (b.startswith('#') or LIGHT_RE.match(b))
                   for b in between):
                break
            j += 1
            end = ungated[j][0]
        runs.append((start, end, gate))
        i = j + 1
    for start, end, gate in reversed(runs):
        block = [
            'ANIM_begin\n',
            '\tANIM_hide\t-1.0 0.0\tlibxplanemp/controls/%s\n' % gate,
        ] + patched[start:end + 1] + ['ANIM_end\n']
        patched[start:end + 1] = block
    return patched, len(runs)


def main():
    if len(sys.argv) != 2:
        print(__doc__)
        sys.exit(2)
    base = sys.argv[1]
    if not os.path.isdir(base):
        print('目录不存在: %s' % base)
        sys.exit(2)
    files = 0
    patched_files = 0
    blocks = 0
    for pack in sorted(os.listdir(base)):
        pd = os.path.join(base, pack)
        if not os.path.isdir(pd):
            continue
        for fn in os.listdir(pd):
            if not fn.endswith('.obj'):
                continue
            path = os.path.join(pd, fn)
            files += 1
            with open(path, 'r', errors='replace') as f:
                lines = f.readlines()
            ungated = scan_ungated(lines)
            if not ungated:
                continue
            new_lines, nruns = patch_lines(lines, ungated)
            if nruns == 0:
                continue
            orig = path + '.orig'
            if not os.path.exists(orig):
                with open(orig, 'w', encoding='utf-8', errors='replace') as f:
                    f.writelines(lines)
            with open(path, 'w', encoding='utf-8', errors='replace') as f:
                f.writelines(new_lines)
            patched_files += 1
            blocks += nruns
            # 自检：补完后不应再有未门控灯光
            remain = scan_ungated(new_lines)
            if remain:
                print('!! %s/%s 仍有 %d 处未门控' % (pack, fn, len(remain)))
    print('扫描 OBJ %d 个；补丁 %d 个文件、%d 个门控块' %
          (files, patched_files, blocks))


if __name__ == '__main__':
    main()
