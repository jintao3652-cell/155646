#!/usr/bin/env python3
"""把构建产物组装成 G:\\XFlySim-Client\\打包 下的三组件发布目录。

用法：
    python tools/build_package_dir.py --version 0.0.2 \
        --out "G:\\XFlySim-Client\\打包"

输入（来自仓库）：
  client : dist/XFlySimClient.exe + dist/XUpdate.exe
  mconnect: MConnect/build/{MConnect,MConnectConsole}.exe
            wasm/xflysim-bridge/package/*  → community/xflysim-bridge/
            wasm/xflysim-bridge/probe/{probe.cpp,build/probe.exe,build/SimConnect.dll} → tools/
  xconnect: XConnect/build/XConnect.xpl + XConnect/radio.json

每个组件目录含 VERSION / README-PACKAGE.txt / SHA256SUMS.txt。
不从旧包复制任何文件（避免残留上一版 exe）。
"""
from __future__ import annotations

import argparse
import hashlib
import os
import shutil
import sys
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent


def _sha256(p: Path) -> str:
    h = hashlib.sha256()
    with open(p, "rb") as f:
        for chunk in iter(lambda: f.read(1024 * 1024), b""):
            h.update(chunk)
    return h.hexdigest().upper()


def _copy(src: Path, dst: Path) -> None:
    if not src.is_file():
        raise SystemExit(f"[x] 缺少构建产物：{src}")
    dst.parent.mkdir(parents=True, exist_ok=True)
    shutil.copy2(src, dst)


def _finish(d: Path, version: str, readme: str) -> None:
    with open(d / "VERSION", "w", encoding="utf-8", newline="\n") as f:
        f.write(version + "\n")
    with open(d / "README-PACKAGE.txt", "w", encoding="utf-8-sig",
              newline="\n") as f:
        f.write(readme)
    lines = []
    for p in sorted(d.rglob("*")):
        if p.is_file() and p.name not in ("SHA256SUMS.txt",):
            lines.append(f"{_sha256(p)}  {p.relative_to(d).as_posix()}")
    # LF 行尾：sha256sum -c 与 Get-FileHash 都能直接校验（CRLF 会让
    # sha256sum 把 \r 当成文件名的一部分）。
    with open(d / "SHA256SUMS.txt", "w", encoding="utf-8", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print(f"[+] {d.name}: {len(lines)} 个文件")


def client_readme(v: str) -> str:
    return f"""XFlySim Client {v}
====================

双击 XFlySimClient.exe 运行（无需安装 Python）。

系统要求
--------
  Windows 10/11 x64
  Microsoft Edge WebView2 Runtime（Win10/11 一般已内置）

首次运行
--------
  配置与日志写在 exe 同目录（config/、logs/）。
  XUpdate.exe 是自更新器，可单独运行：XUpdate.exe --check

版本
----
  VERSION            {v}
  构建方式           PyInstaller --onefile（Python 3.14）
  构建脚本           tools/build_exe_pipfree.ps1（本机 pip 损坏时的替代路径）

完整性
------
  SHA256SUMS.txt —— 校验：Get-FileHash <文件> -Algorithm SHA256
"""


def mconnect_readme(v: str) -> str:
    return f"""MConnect {v}
=============

内容
----
  MConnect.exe            GUI 子系统（无控制台），日常运行
  MConnectConsole.exe     同一份代码的控制台版，看日志/诊断用
  community\\xflysim-bridge\\   自研 WASM 桥（**仅 MSFS 2024 需要**）
  tools\\probe.exe          CommBus 双向通验证探针（配 SimConnect.dll）

运行方式
--------
  1) 由客户端自动拉起（推荐，会带 --traffic-lib 等正确参数）
  2) 手动：先启动 MSFS 进主菜单，再双击 MConnect.exe
  3) 随模拟器自启：写 exe.xml（见 MConnect/README.md）

LVar 支持（应答机/COM/音频面板等深度机模）
------------------------------------------
  MSFS 2024：把 community\\xflysim-bridge 整个目录拷进 Community，无需 MobiFlight。
  MSFS 2020：**仍需 MobiFlight WASM Module**。
  依据：2020 自带的 SimConnect.dll（1.39.12.0，91 个导出）没有
        SimConnect_SubscribeToCommBusEvent；2024 SDK 的（117 个导出）才有。

  MSFS 2020 且不装任何 WASM 时：程序照常运行，标准 SimVar 部件/位置全部正常，
  只有"仅以 LVar/RPN 暴露"的写入（部分 Fenix/PMDG/FSL 面板操作）会退回标准事件。

验证 CommBus 是否通
-------------------
  启动 MSFS 2024 进主菜单后：
      tools\\probe.exe
  期望： [rsp] PONG 1  →  [probe] 结果：双向通 OK
  在 MSFS 2020 上运行会因缺少 CommBus 导出而无法启动探针（符合上表）。

版本：{v}
"""


def xconnect_readme(v: str) -> str:
    return f"""XConnect {v}
=============

安装
----
  把本目录整体放到：<X-Plane 12 或 11>\\Resources\\plugins\\XConnect\\
  最终结构：
      Resources\\plugins\\XConnect\\XConnect.xpl
      Resources\\plugins\\XConnect\\radio.json        （机型频率覆盖表）
      Resources\\plugins\\XConnect\\CSL\\<机型>\\xsb_aircraft.txt + obj   （模型库，另行安装）

要点
----
  * XConnect 是 X-Plane 插件，靠 XPLM（宿主提供），**没有第三方运行时依赖**。
  * CSL 模型库不是本包内容（X-CSL / BlueBell 由用户自备），缺库时退化为白色通用模型。
  * 日志：XConnect\\xconnect.log，启动首行会写明平台：
        platform: xp12 (internal_version=12105, nose_steer=1, paused=1, ...)
  * 机型私有 dataref（AirbusFBW/* 等）读不到时自动回落通用路径，不影响连线。

版本：{v}
"""


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--version", required=True)
    ap.add_argument("--out", required=True)
    args = ap.parse_args()
    v, out = args.version, Path(args.out)

    # client
    d = out / f"client-{v}"
    d.mkdir(parents=True, exist_ok=True)
    _copy(ROOT / "dist/XFlySimClient.exe", d / "XFlySimClient.exe")
    _copy(ROOT / "dist/XUpdate.exe", d / "XUpdate.exe")
    _finish(d, v, client_readme(v))

    # mconnect
    d = out / f"mconnect-{v}"
    d.mkdir(parents=True, exist_ok=True)
    _copy(ROOT / "MConnect/build/MConnect.exe", d / "MConnect.exe")
    _copy(ROOT / "MConnect/build/MConnectConsole.exe", d / "MConnectConsole.exe")
    wasm = ROOT / "wasm/xflysim-bridge/package"
    for p in wasm.rglob("*"):
        if p.is_file():
            _copy(p, d / "community/xflysim-bridge" / p.relative_to(wasm))
    _copy(ROOT / "wasm/xflysim-bridge/README.md",
          d / "community/xflysim-bridge/README.md")
    probe = ROOT / "wasm/xflysim-bridge/probe"
    _copy(probe / "probe.cpp", d / "tools/probe.cpp")
    _copy(probe / "build/probe.exe", d / "tools/probe.exe")
    _copy(probe / "build/SimConnect.dll", d / "tools/SimConnect.dll")
    _finish(d, v, mconnect_readme(v))

    # xconnect
    d = out / f"xconnect-{v}"
    d.mkdir(parents=True, exist_ok=True)
    _copy(ROOT / "XConnect/build/XConnect.xpl", d / "XConnect.xpl")
    _copy(ROOT / "XConnect/radio.json", d / "radio.json")
    _finish(d, v, xconnect_readme(v))

    # 总说明
    (out / f"README-{v}.txt").write_text(f"""XFlySim 打包产物 {v}
====================

三个组件，版本号均为 {v}。

1) client-{v}\\            客户端（Windows x64）
   XFlySimClient.exe         主程序（双击运行，无需装 Python）
   XUpdate.exe               自更新器（XUpdate.exe --check）
   要求：Win10/11 + WebView2 Runtime；配置与日志写在 exe 同目录

2) mconnect-{v}\\          MSFS 桥（外部进程）
   MConnect.exe              GUI 版，随客户端自动拉起或手动运行
   MConnectConsole.exe       控制台版，诊断看日志用
   community\\xflysim-bridge\\ 自研 WASM 桥（**仅 MSFS 2024** 需要；丢进 Community）
   tools\\probe.exe           CommBus 双向验证探针（同目录需 SimConnect.dll）

3) xconnect-{v}\\          X-Plane 插件
   XConnect.xpl              放到 <X-Plane>\\Resources\\plugins\\XConnect\\
   radio.json                同目录（机型频率覆盖表）
   CSL 模型库不在此包内（X-CSL / BlueBell 自备）

平台差异（重要）
----------------
  MSFS 2024：LVar 能力由 community\\xflysim-bridge 提供，无需 MobiFlight
  MSFS 2020：自带的 SimConnect.dll 无 CommBus，仍需 MobiFlight WASM Module
  未装任何 WASM：程序正常运行，仅"仅以 LVar/RPN 暴露"的写入退回标准事件

完整性
------
  每个包内 SHA256SUMS.txt 为相对路径清单，校验：
      Get-FileHash <文件> -Algorithm SHA256
""", encoding="utf-8-sig")
    print(f"[+] 总说明 {out / f'README-{v}.txt'}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
