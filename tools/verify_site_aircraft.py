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

    # 2) 和站点对照（需要站点登录态）
    python tools/verify_site_aircraft.py --online --token <Bearer token>
    python tools/verify_site_aircraft.py --online --cookie "SESSION=..."

    # 3) 指定呼号/日志文件
    python tools/verify_site_aircraft.py --callsign SJX110 --log logs/xflysim-2026-11-27.log

站点接口：`/pilot/api/fsd/list/allOnlineUser`（需登录；匿名 403）。
token/cookie 用浏览器开发者工具 → Network 里任意 `/pilot/api/` 请求的头部，
或环境变量 `XFLYSIM_SITE_TOKEN` / `XFLYSIM_SITE_COOKIE`。

## 判读

| 本地 | 站点 | 结论 |
|---|---|---|
| 有 | 有 | 正常 |
| 有 | null | 服务器侧未采纳 → 看下一节"通道" |
| null | null | 本机没算出来 → 日志里那行会带 `missing=` |

通道：`equipment/airline/livery` 走 PI（`#SB…:PI:GEN`），
`engines` 只能走 ACC（`$CQ…:ACC`）。所以"前三个有值、engines 为 null"
= PI 通了、ACC 没被采纳，与 2026-11-27 的症状完全一致。
"""
from __future__ import annotations

import argparse
import glob
import json
import os
import re
import sys
import urllib.error
import urllib.request

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
DEFAULT_API = "https://api.xflysim.com/pilot/api/fsd/list/allOnlineUser"

RE_REPORT = re.compile(r"\[report\] (?P<cs>\S+) PI (?P<rest>.+)$")
# engines 的唯一来源是发往 SERVER 的全量 ACC，不是 PI 的 ENGINES= 占位。
RE_ACC_RAW = re.compile(r":SERVER:ACC:(\{.*\})\s*$")
RE_ACC_SENT = re.compile(r"\[parts\] full ACC -> SERVER（engines=(\d+)")
FIELDS = ("equipment", "airline", "livery", "engines")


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


def latest_log() -> str:
    base = os.environ.get("XFLYSIM_LOG_DIR") or os.path.join(ROOT, "logs")
    files = sorted(glob.glob(os.path.join(base, "xflysim-*.log")))
    if files:
        return files[-1]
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
                n = engines_from_acc_json(rm.group(1))
                if n > 0 or "acc_engines" not in out:
                    out["acc_engines"] = n
                    out["acc_raw"] = stripped
            sm = RE_ACC_SENT.search(stripped)
            if sm:
                out["acc_sent_server"] = True
                out["acc_log_engines"] = int(sm.group(1))
                out["acc_audit_raw"] = stripped

            m = RE_REPORT.search(stripped)
            if not m:
                continue
            cs = m.group("cs")
            if callsign and callsign.upper() != cs.upper():
                continue
            rest = m.group("rest")
            miss: list[str] = []
            if "missing=" in rest:
                rest, _, tail = rest.partition("missing=")
                miss = [t for t in tail.strip().split(",") if t]
            out["callsign"] = cs
            pairs = {}
            for kv in rest.split():
                if "=" in kv:
                    k, _, v = kv.partition("=")
                    pairs[k] = v
            out["pairs"] = pairs
            out["missing_sent"] = miss
            out["raw"] = stripped
    if "pairs" not in out:
        out["error"] = "日志里没有 [report] PI 行（客户端需运行到连线状态）"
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
        verdict = "[OK]" if ok else ("[X] 本机没发" if not sent else "[X] 服务器未采纳")
        if not ok:
            bad += 1
        print(f"{f:10s} {lv or '-':28s} {sv_txt or '-':28s} {verdict}")
    print()
    if local.get("error"):
        print(f"[本机] {local['error']}")
    if site and site.get("error"):
        print(f"[站点] {site['error']}")
    if local.get("missing_sent"):
        print(f"[本机] 该条 PI 缺键：{local['missing_sent']}")
    if local.get("raw"):
        print(f"[本机] {local['raw']}（ENGINES 仅为第 4 槽占位，非 engines 来源）")
    if local.get("acc_raw"):
        print(f"[ACC ] {local['acc_raw']}")
    elif local.get("acc_audit_raw"):
        print(f"[ACC ] {local['acc_audit_raw']}")
    elif acc_n <= 0:
        print("[ACC ] 日志里没有 `> $CQ…:SERVER:ACC:{…}` —— engines 的唯一通道未发出")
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
            print("结论：本机没有把全量 ACC 发到 SERVER —— engines 的唯一通道"
                  "缺席。检查 `[parts] full ACC -> SERVER` 与 "
                  "`服务器不接受直发 SERVER 的 ACC`；PI 的 ENGINES= 只是占位，"
                  "服务器忽略它。")
        else:
            print(f"结论：本机已向 SERVER 发全量 ACC（engines={acc_n} 台），"
                  "但站点仍为 null —— 服务器未采纳。pyfsd 本体只把 "
                  "$CQ…:SERVER:ACC 当未知查询静默丢弃、无站点 API；"
                  "需在服务器/插件侧解析 config.aircraft.engines 并合并进玩家记录"
                  "（见 docs/上报四字段-根因与修复.md §12）。")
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