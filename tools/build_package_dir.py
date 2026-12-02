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
        if p.is_file() and p.name != "SHA256SUMS.txt" and p.suffix.lower() != ".log":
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
已启用单实例保护：重复双击只会写一行日志后退出，不会连 FSD / 拉起第二套 MConnect。

系统要求
--------
  Windows 10/11 x64
  Microsoft Edge WebView2 Runtime（Win10/11 一般已内置）

首次运行
--------
  配置与日志写在 exe 同目录（config/、logs/）。
  XUpdate.exe 是自更新器，可单独运行：XUpdate.exe --check

第三方声明
----------
  THIRD-PARTY-NOTICES.txt —— 界面图标字体（Font Awesome Free）的开源许可证
  与署名声明，请随软件一同保留分发。

版本
----
  VERSION            {v}
  构建方式           PyInstaller --onefile（Python 3.13）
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
  community\\xflysim-bridge\\   自研 WASM 桥（MSFS 2020 / 2024 通用）
  tools\\probe.exe          旧版 CommBus 探针（仅 2024；全系列验证请用 --dump-wasm）

运行方式
--------
  1) 由客户端自动拉起（推荐，会带 --traffic-lib 等正确参数）
  2) 手动：先启动 MSFS 进主菜单，再双击 MConnect.exe
  3) 随模拟器自启：写 exe.xml（见 MConnect/README.md）

LVar 支持（应答机/COM/音频面板等深度机模）
------------------------------------------
  MSFS 2020 / 2024 **通用**：把 community\\xflysim-bridge 整个目录拷进
  Community，无需 MobiFlight。自研桥走 ClientData 协议（兼容 MobiFlight 的
  MF.* 命令），两个版本都能用。

  自研桥用自己的通道前缀 XFlySimBridge.*，**不会**和已装在同一 Community 里
  的 MobiFlight WASM 模块抢区域（两者可以共存）。只装了 MobiFlight 模块
  的机器，MConnect 会在 5 秒超时后自动回退到 MobiFlight.*。
  装/更新时请**先删掉整个旧目录**再拷新的：旧版残留的 README.md 不在
  layout.json 里，会让 MSFS 把整个包判为无效（静默不加载）。

  未装任何 WASM 时：程序照常运行，标准 SimVar 部件/位置全部正常，
  只有"仅以 LVar/RPN 暴露"的写入（部分 Fenix/PMDG/FSL 面板操作）会退回标准事件。

验证 WASM 桥是否通（2020 / 2024 同一命令）
------------------------------------------
  1) 先删掉 MSFS\\Community\\xflysim-bridge，再把 community\\xflysim-bridge
     整个目录拷进去
  2) 完全退出并重启 MSFS（WASM 只在启动时加载），进入飞行（不是主菜单）
  3) 在 MConnectConsole.exe 所在目录执行：
         MConnectConsole.exe --dump-wasm
     期望：WASM 桥状态: ready（通道前缀 XFlySimBridge.*）
           WASM 模块版本: 0.0.2
     日志还应出现 wasm: 已在 "XFlySimBridge.*" 上请求注册为 "mconnect"
     若为 failed，命令会直接打印"失败原因:"一行，按它对照
     xflysim-bridge-README.md 的排查表。
  4) 再跑一次端到端自检（证明 RPN 真的能执行，不只是握手成功）：
         MConnectConsole.exe --wasm-selftest
     期望：[√] 自检通过：写 4242 → 读回 4242
           返回码 0；返回 1 表示写入或回读失败，同样先看 --dump-wasm。

  注意：MConnectConsole.exe 在 MConnect 包根目录，不在 Community。
  tools\\probe.exe 是旧版 2024-only CommBus 探针，不能用来验证本桥。

站点机型字段（equipment/airline/livery/engines）核对
--------------------------------------------------
  客户端在线时，在本目录执行（站点接口匿名可读，不用登录）：
      python tools\\verify_site_aircraft.py --online --callsign <你的呼号>
  "本地发出"与"站点存储"两列都有值即通。站点 engines 为 null 时，看
  [ACC ] 那行是否报「白名单外的键」—— 服务器对 ACC 的 config 严格解析，
  多一个未知键就整条丢弃（症状：机型三个字段正常、engines/lights/flaps
  全停在旧值）。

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
    ap.add_argument("--only", choices=["all", "client", "mconnect", "xconnect"],
                    default="all",
                    help="只重打某个组件（默认全部）。客户端正在运行时 "
                         "XFlySimClient.exe 会被锁住，此时用 --only mconnect")
    args = ap.parse_args()
    v, out = args.version, Path(args.out)
    want = args.only
    built: list[str] = []

    if want in ("all", "client"):
        d = out / f"client-{v}"
        d.mkdir(parents=True, exist_ok=True)
        _copy(ROOT / "dist/XFlySimClient.exe", d / "XFlySimClient.exe")
        _copy(ROOT / "dist/XUpdate.exe", d / "XUpdate.exe")
        # Font Awesome（webui 内嵌）为 CC BY 4.0 / OFL，署名声明必须随包分发。
        _copy(ROOT / "THIRD-PARTY-NOTICES.txt", d / "THIRD-PARTY-NOTICES.txt")
        _finish(d, v, client_readme(v))
        built.append(f"client-{v}")

    if want in ("all", "mconnect"):
        d = out / f"mconnect-{v}"
        d.mkdir(parents=True, exist_ok=True)
        _copy(ROOT / "MConnect/build/MConnect.exe", d / "MConnect.exe")
        _copy(ROOT / "MConnect/build/MConnectConsole.exe", d / "MConnectConsole.exe")
        wasm = ROOT / "wasm/xflysim-bridge/package"
        # 必须先清空：留着上一版的文件（比如早先放进来的 README.md）会让
        # layout.json 与目录不一致，MSFS 会当成无效包静默不加载。
        community = d / "community/xflysim-bridge"
        if community.exists():
            shutil.rmtree(community)
        for p in wasm.rglob("*"):
            if p.is_file():
                _copy(p, community / p.relative_to(wasm))
        # README **不能**放进 community 目录：MSFS 的 layout.json 必须逐文件列全，
        # 多一个未登记的文件包会静默不加载（layout 与目录不一致）。放到包根目录。
        _copy(ROOT / "wasm/xflysim-bridge/README.md",
              d / "xflysim-bridge-README.md")
        probe = ROOT / "wasm/xflysim-bridge/probe"
        _copy(probe / "probe.cpp", d / "tools/probe.cpp")
        _copy(probe / "build/probe.exe", d / "tools/probe.exe")
        _copy(probe / "build/SimConnect.dll", d / "tools/SimConnect.dll")
        # 站点四字段核对脚本随包发：用户手里的只有这个包，源码仓库里那份
        # 他调不到（实测 `python tools\verify_site_aircraft.py` 直接 No such file）。
        _copy(ROOT / "tools/verify_site_aircraft.py",
              d / "tools/verify_site_aircraft.py")
        _finish(d, v, mconnect_readme(v))
        built.append(f"mconnect-{v}")

    if want in ("all", "xconnect"):
        d = out / f"xconnect-{v}"
        d.mkdir(parents=True, exist_ok=True)
        _copy(ROOT / "XConnect/build/XConnect.xpl", d / "XConnect.xpl")
        _copy(ROOT / "XConnect/radio.json", d / "radio.json")
        _finish(d, v, xconnect_readme(v))
        built.append(f"xconnect-{v}")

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
   community\\xflysim-bridge\\ 自研 WASM 桥（MSFS 2020/2024 通用；丢进 Community）
   tools\\probe.exe           旧版 2024-only CommBus 探针；请用 --dump-wasm 验证

3) xconnect-{v}\\          X-Plane 插件
   XConnect.xpl              放到 <X-Plane>\\Resources\\plugins\\XConnect\\
   radio.json                同目录（机型频率覆盖表）
   CSL 模型库不在此包内（X-CSL / BlueBell 自备）

平台差异（重要）
----------------
  MSFS 2020 / 2024：LVar 能力统一由 community\\xflysim-bridge 提供（ ClientData
    协议，全系列通用），无需 MobiFlight
  未装任何 WASM：程序正常运行，仅"仅以 LVar/RPN 暴露"的写入退回标准事件

完整性
------
  每个包内 SHA256SUMS.txt 为相对路径清单，校验：
      Get-FileHash <文件> -Algorithm SHA256
""", encoding="utf-8-sig")
    print(f"[+] 总说明 {out / f'README-{v}.txt'}")
    if want != "all":
        print(f"[i] 本次只重打: {', '.join(built)}（--only {want}）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
