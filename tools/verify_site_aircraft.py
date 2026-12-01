#!/usr/bin/env python
"""站点 aircraft 四字段（equipment/airline/livery/engines）核对工具。

## 为什么需要它

这些字段**服务器静默丢弃时不会报错**：`$ER` 里看不到任何东西，客户端日志里
报文也长得完全正确。过去几轮排查全靠"贴站点 JSON 给下一个人看"，一次往返
要一天。这个工具把两侧对齐成一张表：

    本地发出   ← 日志里的 `[report] PI …` 行（client 实际发出去的 PI）
    站点存储   ← get_site 接口返回的 aircraft 对象（服务器实际存下来的）

哪个字段 `-` → 空，就锁定在哪一侧断的。

## 用法

    # 1) 只看本机最近一次上报（离线，读 logs/ 日志）
    python tools/verify_site_aircraft.py

    # 2) 和站点对照（站点接口匿名可读，不需要 token）
    python tools/verify_site_aircraft.py --online --callsign SJX110

    # 3) 指定日志文件（默认按修改时间取最新一份，见 _log_dirs）
    python tools/verify_site_aircraft.py --callsign SJX110 --log logs/xflysim-2026-11-27.log

站点接口：`/pilot/api/fsd/list/allOnlineUser`（2026-11-30 实测**匿名可读**；
`--token` / `--cookie` / `XFLYSIM_SITE_TOKEN` / `XFLYSIM_SITE_COOKIE` 仍保留，
登录态下走同一路径）。

## 判读

| 本地 | 站点 | 结论 |
|---|---|---|
| 有 | 有 | 正常 |
| 有 | null | 服务器整条丢弃 ACC → 看上面 `[ACC ]` 那行是否报白名单外的键 |
| null | null | 本机没算出来 → 日志里那行会带 `missing=` |

通道：`equipment/airline/livery` 走 PI（`#SB…:PI:GEN`），
`engines` 只能走 ACC（`$CQ…:ACC`）。

⚠️ 服务器**会**入库 ACC，但对 `config` 按白名单严格解析（七个键），多一个
未知键就整条丢弃且不回 `$ER` —— 症状是「PI 三个字段正常、engines/lights/
flaps/onGround 全停在旧值」。2026-11-29 加的 `config.aircraft.engines` 副本
正是踩了这个坑（详见 docs/上报四字段-根因与修复.md §13）。
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import re
import sys
import time
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_API = "https://api.xflysim.com/pilot/api/fsd/list/allOnlineUser"

RE_REPORT = re.compile(r"\[report\] (?P<cs>\S+) PI (?P<rest>.+)$")
# 客户端默认只把 FSD 原始报文进日志（`> #SB<cs>:<to>:PI:GEN:EQUIPMENT=…`），
# 没有 `[report]` 摘要行。只认摘要行会把「本机发了」误判成「本机没发」。
RE_PI_RAW = re.compile(
    r">\s*#SB(?P<cs>[A-Za-z0-9_]+):[^:]*:PI:GEN:(?P<rest>.+)$")
# engines 的唯一来源是 ACC（`$CQ…:ACC`），不是 PI 的 ENGINES= 占位。
#
# 目标要看三种：`SERVER`（旧实现）、`@94836`（swift 同构的默认目标）、
# 以及对端呼号（`{"request":"full"}` 那种不是 config，下面会跳过）。
# 旧正则写死 `:SERVER:ACF`，2026-11-30 客户端改成只发广播后，本工具立刻把
# "本机已发" 误判成 "本机没发" —— engines 明明在日志里。
RE_ACC_RAW = re.compile(r"([A-Za-z0-9_@]+):([A-Za-z0-9_@]+):ACC:(\{.*\})\s*$")
RE_ACC_SENT = re.compile(r"\[parts\].*?engines=(\d+)")
FIELDS = ("equipment", "airline", "livery", "engines")

# 服务器对 ACC 的 config 按白名单严格解析：多一个未知键整条丢弃、且不回 $ER
# （2026-11-30 用站点上 swift 客户端的样本逐键比对确认）。
ACFG_CONFIG_KEYS = ("is_full_data", "lights", "engines", "gear_down",
                    "flaps_pct", "spoilers_out", "on_ground")
# XFlySim FSD 只接受 6 个灯（与 xfly_client.aircraft_profile.SERVER_LIGHT_KEYS 一致）。
SERVER_LIGHT_KEYS = ("strobe_on", "landing_on", "taxi_on",
                     "beacon_on", "nav_on", "logo_on")


def acc_cfg_audit(text: str) -> dict:
    """审计一条 ACC 的 config 是否超出白名单（这是 engines 恒 null 的主因）。"""
    try:
        obj = json.loads(text)
    except (TypeError, ValueError):
        return {}
    cfg = obj.get("config") if isinstance(obj, dict) else None
    if not isinstance(cfg, dict):
        cfg = obj if isinstance(obj, dict) else {}
    extra = [k for k in cfg if k not in ACFG_CONFIG_KEYS]
    lights = cfg.get("lights")
    extra_lights = ([k for k in lights if k not in SERVER_LIGHT_KEYS]
                    if isinstance(lights, dict) else [])
    return {"extra": extra, "extra_lights": extra_lights}


def engines_from_acc_json(text: str) -> int:
    """从 ACC payload 取 `config.aircraft.engines` 的台数（兼容顶层形状）。"""
    try:
        obj = json.loads(text)
    except (ValueError, TypeError):
        return 0
    if not isinstance(obj, dict):
        return 0
    cfg = obj.get("config", obj)
    if not isinstance(cfg, dict):
        return 0
    ac = cfg.get("aircraft")
    eng = ac.get("engines") if isinstance(ac, dict) else None
    if eng is None:
        eng = cfg.get("engines")
    if isinstance(eng, dict):
        return len(eng)
    if isinstance(eng, (list, tuple)):
        return len(eng)
    try:
        return int(eng or 0)
    except (TypeError, ValueError):
        return 0


def _force_utf8_stdout() -> None:
    """Windows 控制台默认 GBK，输出中文/符号会 UnicodeEncodeError。"""
    for stream in (sys.stdout, sys.stderr):
        try:
            stream.reconfigure(encoding="utf-8", errors="replace")
        except (AttributeError, ValueError):
            pass


def _log_dirs() -> list[str]:
    """客户端的日志目录候选。

    仓库 `logs/` 只记录在仓库里跑的那次；用户实际运行的是发布包
    （`打包\\client-<ver>\\XFlySimClient.exe`），日志落在它自己目录下。
    只认仓库 logs/ 会把几天前的旧报文当成今天的证据 —— 这是实打实踩过的坑
    （读到 11-29 的 ACC，还以为现场没修复）。
    """
    dirs: list[str] = []
    env = os.environ.get("XFLYSIM_LOG_DIR")
    if env:
        dirs.append(env)
    dirs.append(os.path.join(ROOT, "logs"))
    # 脚本可能在仓库里跑（<repo>/tools/…），也可能被随包发到
    # <包根>/tools/…。发布包在 `G:\XFlySim-Client\打包\client-<ver>\logs\`
    # —— 比仓库深一层，`<dir>/*/logs` 这种单层 glob 扫不到，于是会退回
    # 仓库里几天前的旧日志（2026-11-30 现场就这么又踩了一次）。
    # 改成限深递归，确保 `打包\client-0.0.2\logs` 这种两层目录被覆盖。
    seen: set[str] = set()
    for base in (ROOT, os.path.dirname(ROOT)):
        for depth in (1, 2, 3):
            pat = os.path.join(base, *(["*"] * depth), "logs")
            for d in sorted(glob.glob(pat)):
                if d not in seen:
                    seen.add(d)
                    dirs.append(d)
    return dirs


def latest_log() -> str:
    """按修改时间取最新的一份客户端日志（不是按文件名排序）。

    `XFLYSIM_LOG_DIR` 一旦设置就**只**用该目录 —— 它是"人工指定取证对象"，
    不能被仓库/发布包的自动发现盖掉（测试与复盘都靠它）。
    """
    env = os.environ.get("XFLYSIM_LOG_DIR")
    dirs = [env] if env else _log_dirs()
    cands: list[tuple[float, str]] = []
    for d in dirs:
        if not os.path.isdir(d):
            continue
        for p in glob.glob(os.path.join(d, "xflysim-*.log")):
            try:
                cands.append((os.path.getmtime(p), p))
            except OSError:
                pass
    if cands:
        return max(cands)[1]
    old = os.path.join(ROOT, "fsd.log")
    return old if os.path.exists(old) else ""


def read_local(path: str, callsign: str = "") -> dict:
    """从日志里取最后一条 `[report] PI`（按需过滤呼号）。"""
    if not path or not os.path.exists(path):
        return {"error": f"日志不存在：{path or '(无)'}"}
    out: dict = {"path": path}
    with open(path, "r", encoding="utf-8", errors="ignore") as f:
        for line in f:
            stripped = line.strip()
            # ACC 通道（engines 真值）—— 与呼号无关，两类日志都记录一遍
            rm = RE_ACC_RAW.search(stripped)
            if rm:
                payload = rm.group(3)
                # `{"request":"full"}` 是我们向对端要配置的请求，不是 config
                if '"config"' in payload:
                    n = engines_from_acc_json(payload)
                    out["acc_target"] = rm.group(2)
                    # 以最后一条为界面展示依据；engines 台数保留最近一次非零，
                    # 免得末尾一条"最小全量"（只有台数占位）把结论打回未知。
                    if n > 0 or "acc_engines" not in out:
                        out["acc_engines"] = n
                    out["acc_raw"] = stripped
                    out["acc_cfg_keys"] = acc_cfg_audit(payload)
            sm = RE_ACC_SENT.search(stripped)
            if sm:
                out["acc_sent_server"] = True
                out["acc_log_engines"] = int(sm.group(1))
                out["acc_audit_raw"] = stripped

            m = RE_REPORT.search(stripped)
            if m:
                cs, rest = m.group("cs"), m.group("rest")
                miss: list[str] = []
                if "missing=" in rest:
                    rest, _, tail = rest.partition("missing=")
                    miss = [t for t in tail.strip().split(",") if t]
                pairs = {}
                for kv in rest.split():
                    if "=" in kv:
                        k, _, v = kv.partition("=")
                        pairs[k] = v
            else:
                m = RE_PI_RAW.search(stripped)
                if not m:
                    continue
                cs, rest = m.group("cs"), m.group("rest")
                miss = []
                pairs = {}
                for kv in rest.split(":"):      # 原始报文用冒号分隔
                    if "=" in kv:
                        k, _, v = kv.partition("=")
                        pairs[k] = v
            if callsign and callsign.upper() != cs.upper():
                continue
            out["callsign"] = cs
            out["pairs"] = pairs
            out["missing_sent"] = miss
            out["raw"] = stripped
    if "pairs" not in out:
        out["error"] = ("日志里没有 PI 报文（`[report]` 摘要行或 "
                        "`> #SB…:PI:GEN:` 原始行都没有；客户端需运行到连线状态）")
    return out


def fetch_site(url: str, token: str = "", cookie: str = "", timeout: float = 15.0) -> dict:
    req = urllib.request.Request(url)
    req.add_header("Accept", "application/json, text/plain, */*")
    req.add_header("User-Agent", "XFlySim-Client/verify-aircraft")
    req.add_header("Referer", "https://www.xflysim.com/")
    if token:
        req.add_header("Authorization",
                       token if token.lower().startswith("bearer ") else f"Bearer {token}")
    if cookie:
        req.add_header("Cookie", cookie)
    try:
        with urllib.request.urlopen(req, timeout=timeout) as resp:
            body = resp.read().decode("utf-8", errors="replace")
    except urllib.error.HTTPError as exc:
        hint = "（该接口需要登录态：--token / --cookie）" if exc.code in (401, 403) else ""
        return {"error": f"HTTP {exc.code}{hint}"}
    except OSError as exc:
        return {"error": f"连不上站点接口：{exc}"}
    try:
        return {"data": json.loads(body)}
    except ValueError:
        return {"error": "站点返回的不是 JSON（接口地址或登录态有问题）"}


def _find_players(items, depth: int = 0):
    """在多种外壳里找玩家列表：list / {pilots:[…]} / {data:{pilots:[…]}}。

    站点实际返回 `{"code":20000,"data":{"pilots":[…],"controllers":[…]}}`，
    旧实现只认 `{"data":[…]}`，会误报"结构无法识别"。
    """
    if isinstance(items, list):
        return items
    if not isinstance(items, dict) or depth > 3:
        return None
    for key in ("pilots", "data", "rows", "list", "result", "items"):
        if key in items:
            found = _find_players(items[key], depth + 1)
            if found is not None:
                return found
    return None


def pick_player(data, callsign: str) -> dict:
    """从站点返回里找目标呼号的 aircraft 对象（兼容多种外壳）。"""
    items = _find_players(data)
    if items is None:
        return {"error": "站点返回结构无法识别（预期是玩家列表）"}
    if not items:
        return {"error": "站点在线列表为空"}
    want = callsign.upper()
    for it in items:
        if not isinstance(it, dict):
            continue
        cs = str(it.get("callsign") or it.get("callsignText") or "").upper()
        if want and cs != want:
            continue
        ac = it.get("aircraft")
        if isinstance(ac, dict):
            return {"aircraft": ac, "raw": it}
    return {"error": f"站点列表里没有呼号 {callsign or '(未指定)'} 的在线记录"}


def print_table(local: dict, site: dict | None, callsign: str) -> int:
    print("=" * 74)
    print(f"站点 aircraft 四字段核对  呼号={callsign or '(未知)'}")
    if local.get("path"):
        # 一定要打出来：读错日志（比如几天前那份）会让整张表都是过期结论。
        print(f"日志: {local['path']}")
    print("=" * 74)
    lp = local.get("pairs") or {}
    sa = (site or {}).get("aircraft") or {}
    print(f"{'字段':10s} {'本地发出':28s} {'站点存储':28s} 判定")
    print("-" * 74)
    bad = 0
    # PI 的 ENGINES= 只是第 4 槽占位，服务器忽略其取值；engines 真值只能
    # 从发往 SERVER 的全量 ACC 里读，否则"PI 有 ENGINES=2"会被误判为已发。
    pi_n = 0
    try:
        pi_n = int(lp.get("ENGINES") or 0)
    except (TypeError, ValueError):
        pass
    acc_n = int(local.get("acc_engines") or 0) or int(local.get("acc_log_engines") or 0)
    site_missing = bool((site or {}).get("error"))
    for f in FIELDS:
        sv = sa.get(f)
        sv_txt = "" if sv in (None, "", {}, 0) else str(sv)
        if f == "engines":
            sent = acc_n > 0
            lv = str(acc_n) if sent else f"-（PI 占位={pi_n}，未知）"
        else:
            lv = lp.get(f.upper(), "")
            sent = bool(lv)
        ok = sent and bool(sv_txt)
        if ok:
            verdict = "[OK]"
        elif not sent:
            verdict = "[X] 本机没发"
        elif site_missing:
            verdict = "[X] 站点无记录"
        else:
            verdict = "[X] 服务器未采纳"
        if not ok:
            bad += 1
        print(f"{f:10s} {lv or '-':28s} {sv_txt or '-':28s} {verdict}")
    print()
    if local.get("error"):
        print(f"[本机] {local['error']}")
    if site and site.get("error"):
        print(f"[站点] {site['error']}")
    if site_missing and local.get("path") and os.path.exists(local["path"]):
        age = (time.time() - os.path.getmtime(local["path"])) / 60.0
        if age > 10:
            print(f"[提示] 日志已 {age:.0f} 分钟没写入 —— 客户端大概已退出，"
                  "站点自然查不到人。先让客户端在线，再跑本工具。")
    if local.get("missing_sent"):
        print(f"[本机] 该条 PI 缺键：{local['missing_sent']}")
    if local.get("raw"):
        print(f"[本机] {local['raw']}（ENGINES 仅为第 4 槽占位，非 engines 来源）")
    if local.get("acc_raw"):
        print(f"[ACC ] {local['acc_raw']}")
    elif local.get("acc_audit_raw"):
        print(f"[ACC ] {local['acc_audit_raw']}")
    elif acc_n <= 0:
        print("[ACC ] 日志里没有 `> $CQ…:ACC:{\"config\":…}`（含 @94836 广播）"
              " —— engines 的唯一通道未发出")
    audit = local.get("acc_cfg_keys") or {}
    extra = list(audit.get("extra") or [])
    extra += [f"lights.{k}" for k in (audit.get("extra_lights") or [])]
    if extra:
        print(f"[ACC ] ✗ config 里有白名单外的键：{', '.join(extra)}"
              "（多一个就整条丢弃）")
    elif audit:
        print("[ACC ] ✓ config 只有白名单七个键")
    print()
    if bad == 0:
        print("结论：四个字段两侧一致，无需处理。")
        return 0
    if lp and not any(lp.get(k) for k in ("EQUIPMENT", "AIRLINE", "LIVERY")):
        print("结论：本机这条 PI 是残缺报文（机型/涂装都没算出来）。"
              "看日志上一行的 `[report]` 与机型推断；残缺 PI 会被服务器"
              "整块覆盖，必须杜绝。")
    elif sa.get("engines") in (None, "", {}):
        if acc_n <= 0:
            print("结论：本机没有把带 config 的 ACC 发出去（默认目标 @94836，"
                  "`XFLYSIM_ACC_SERVER=1` 时才额外发 SERVER）—— engines 的唯一"
                  "通道缺席。看日志有没有 `[parts] acc json:` 与 "
                  "`客户端尚未进入 STATE_ONLINE`；PI 的 ENGINES= 只是占位。")
        elif extra:
            print(f"结论：ACC 的 config 里有白名单外的键（{', '.join(extra)}）——"
                  "服务器严格解析、整条丢弃，所以 engines 恒 null，"
                  "lights/flaps/onGround 也一起停在旧值。删掉这些键再复验"
                  "（见 docs/上报四字段-根因与修复.md §13）。")
        else:
            print(f"结论：本机 ACC 形状正确（单层 config、七个键、{acc_n} 台），"
                  "站点仍 null —— 客户端侧已无可改，需服务端日志确认入库。")
    else:
        print("结论：见上表逐字段判定。")
    return 1 if bad else 0


def main() -> int:
    _force_utf8_stdout()
    ap = argparse.ArgumentParser(description="核对站点 aircraft 四字段")
    ap.add_argument("--callsign", default="", help="呼号（默认取日志里最近一条）")
    ap.add_argument("--log", default="", help="日志路径（默认 logs/ 最新）")
    ap.add_argument("--online", action="store_true", help="同时读取站点接口")
    ap.add_argument("--api", default=os.environ.get("XFLYSIM_SITE_API") or DEFAULT_API)
    ap.add_argument("--token", default=os.environ.get("XFLYSIM_SITE_TOKEN", ""))
    ap.add_argument("--cookie", default=os.environ.get("XFLYSIM_SITE_COOKIE", ""))
    ap.add_argument("--json", action="store_true", help="输出原始 JSON")
    args = ap.parse_args()

    log = args.log or latest_log()
    local = read_local(log, args.callsign)
    callsign = args.callsign or local.get("callsign") or os.environ.get(
        "XFLYSIM_CALLSIGN", "")
    site = None
    if args.online:
        if not callsign:
            print("[!] --online 需要呼号：--callsign 或日志里的 [report] 行")
            return 2
        fetched = fetch_site(args.api, args.token, args.cookie)
        site = pick_player(fetched["data"], callsign) if "data" in fetched else fetched

    if args.json:
        print(json.dumps({"local": local, "site": site}, ensure_ascii=False, indent=2))
        return 0
    return print_table(local, site, callsign)


if __name__ == "__main__":
    sys.exit(main())