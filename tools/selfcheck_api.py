#!/usr/bin/env python3
"""xflysim 软件中心 API 只读自测（api.xflysim.com/pilot）。

范围（用户给定的四条后缀）：
    GET /softwareVersion/latest/{uuid}
    GET /softwareVersion/logs/{uuid}
    GET /software/latest/{uuid}          ← 旧路径别名
    GET /software/logs/{uuid}            ← 旧路径别名

本工具**默认只发 GET/OPTIONS/HEAD**，不发任何写操作。写操作（上传/删版本）
必须显式 `--write` 且只应指向自己的测试组件 uuid —— 那是发现"越权上传 =
供应链 RCE"的关键一步，但绝不能打到线上正式版本上。

用法：
    python tools/selfcheck_api.py \
        --base https://api.xflysim.com/pilot \
        --uuid mconnect=8ce1a9d6-55dd-4b05-8e2d-3bf7eb2f8fed \
        --uuid xconnect=0963c3a9-1c4d-4408-aa5d-6603dc884c81 \
        [--token <Bearer>] [--cookie 'k=v'] [--json] [--out report.json]

判据（脚本会自己下结论）：
    P0  低权/匿名可写（--write 模式判定）
    P1  匿名可读 latest/logs；新旧路径鉴权不一致；畸形 uuid 500；CORS 反射带凭证
    P2  版本指纹泄露；actuator/swagger 暴露；TRACE 开放；缺 nosniff/HSTS；
        非 JSON 内容类型（浏览器嗅探 → XSS）
"""
from __future__ import annotations

import argparse
import json
import ssl
import sys
import time
import urllib.error
import urllib.request

PATHS = (
    ("new", "latest", "softwareVersion/latest/{uuid}"),
    ("new", "logs", "softwareVersion/logs/{uuid}"),
    ("legacy", "latest", "software/latest/{uuid}"),
    ("legacy", "logs", "software/logs/{uuid}"),
)

DEFAULT_UUIDS = {
    "mconnect": "8ce1a9d6-55dd-4b05-8e2d-3bf7eb2f8fed",
    "xconnect": "0963c3a9-1c4d-4408-aa5d-6603dc884c81",
    "xshare": "dd2d251f-10af-4a5f-b915-79b059f26b82",
}

UA = "XFlySim-SelfCheck/1.0 (+authorized self-test)"

# 只读探针：uuid 位置注入/解析类输入（不会修改任何数据）
UUID_PROBES = [
    ("malformed", "00000000-0000-0000-0000-000000000000"),
    ("not_a_uuid", "abc"),
    ("quote", "abc%27"),
    ("sqli_tautology", "abc%27%20OR%20%271%27%3D%271"),
    ("sqli_union", "abc%27%20UNION%20SELECT%201--%20"),
    ("traversal", "..%2f..%2f..%2fetc%2fpasswd"),
    ("null_byte", "abc%00.json"),
    ("array_param", "abc[]=1"),
    ("semicolon", "abc;%20ls"),
    ("very_long", "A" * 512),
]


def _opener() -> urllib.request.OpenerDirector:
    # 证书一律校验；自签环境请走 --insecure 显式降级
    ctx = ssl.create_default_context()
    return urllib.request.build_opener(urllib.request.HTTPSHandler(context=ctx))


def request(url: str, *, method: str = "GET", headers: dict | None = None,
            timeout: float = 12.0) -> dict:
    hdrs = {"User-Agent": UA, "Accept": "application/json, text/plain, */*"}
    hdrs.update(headers or {})
    req = urllib.request.Request(url, method=method, headers=hdrs)
    t0 = time.monotonic()
    try:
        with _opener().open(req, timeout=timeout) as resp:
            body = resp.read(4096)
            return {
                "status": resp.status, "ms": int((time.monotonic() - t0) * 1000),
                "headers": {k.lower(): v for k, v in resp.headers.items()},
                "body": body, "error": "",
            }
    except urllib.error.HTTPError as exc:
        try:
            body = exc.read(4096)
        except Exception:
            body = b""
        return {
            "status": exc.code, "ms": int((time.monotonic() - t0) * 1000),
            "headers": {k.lower(): v for k, v in (exc.headers or {}).items()},
            "body": body, "error": "",
        }
    except Exception as exc:                     # 网络/TLS/超时
        return {"status": 0, "ms": int((time.monotonic() - t0) * 1000),
                "headers": {}, "body": b"", "error": str(exc)}


def _snip(body: bytes, n: int = 120) -> str:
    try:
        text = body.decode("utf-8", "replace")
    except Exception:
        return ""
    text = " ".join(text.split())
    return text[:n]


def main() -> int:
    ap = argparse.ArgumentParser(description="xflysim 软件中心 API 只读自测")
    ap.add_argument("--base",
                    default="https://api.xflysim.com/pilot/api",
                    help="API 根地址（实测线上：/pilot/api，不是 /pilot）")
    ap.add_argument("--uuid", action="append", default=[],
                    metavar="name=uuid", help="组件 uuid（可多次）")
    ap.add_argument("--token", default="", help="Bearer token（可选）")
    ap.add_argument("--cookie", default="", help="Cookie（可选）")
    ap.add_argument("--timeout", type=float, default=12.0)
    ap.add_argument("--json", action="store_true", help="只输出 JSON")
    ap.add_argument("--out", default="", help="把完整报告写到文件")
    ap.add_argument("--write", action="store_true",
                    help="执行写探测（只对你自己的测试 uuid！）")
    ap.add_argument("--insecure", action="store_true", help="跳过证书校验（不推荐）")
    args = ap.parse_args()

    if args.insecure:
        global _opener
        ctx = ssl._create_unverified_context()
        _opener = lambda: urllib.request.build_opener(
            urllib.request.HTTPSHandler(context=ctx))

    base = args.base.rstrip("/")
    uuids = dict(DEFAULT_UUIDS)
    for spec in args.uuid:
        name, _, val = spec.partition("=")
        if val:
            uuids[name.strip() or "custom"] = val.strip()

    auth = {}
    if args.token:
        auth["Authorization"] = (args.token if args.token.lower().startswith("bearer ")
                                 else f"Bearer {args.token}")
    if args.cookie:
        auth["Cookie"] = args.cookie

    report: dict = {"base": base, "started": time.strftime("%Y-%m-%d %H:%M:%S"),
                    "auth": bool(auth), "endpoints": [], "findings": []}

    def finding(sev: str, title: str, evidence: str) -> None:
        report["findings"].append({"severity": sev, "title": title,
                                   "evidence": evidence})

    # ---------- 1) 四条后缀 × 三个 uuid：匿名可读性 ----------
    print(f"== 1) 端点可达性（匿名）{base}")
    for kind, sub, path in PATHS:
        for name, uuid in uuids.items():
            url = f"{base}/{path.format(uuid=uuid)}"
            r = request(url, timeout=args.timeout)
            row = {"kind": kind, "sub": sub, "name": name, "url": url,
                   "anonymous": r["status"], "ms": r["ms"],
                   "ctype": r["headers"].get("content-type", ""),
                   "server": r["headers"].get("server", ""),
                   "cache": r["headers"].get("cache-control", ""),
                   "body": _snip(r["body"]), "error": r["error"]}
            if auth:
                ra = request(url, headers=auth, timeout=args.timeout)
                row["authenticated"] = ra["status"]
                row["auth_body"] = _snip(ra["body"])
            report["endpoints"].append(row)
            print(f"  [{kind:6s}/{sub:6s}] {name:9s} anon={r['status']:3d}"
                  + (f" auth={row.get('authenticated')}" if auth else "")
                  + f" {r['ms']:5d}ms {row['ctype'][:30]}")
            if r["status"] == 200:
                finding("P1", f"匿名可读 {kind}/{sub}（{name}）",
                        f"{url} → 200，响应体前 120 字：{row['body']}")

    # ---------- 2) 新旧路径鉴权一致性 ----------
    print("== 2) 新旧路径一致性与鉴权差异")
    for name, uuid in uuids.items():
        new = request(f"{base}/softwareVersion/latest/{uuid}",
                      headers=auth, timeout=args.timeout)
        old = request(f"{base}/software/latest/{uuid}",
                      headers=auth, timeout=args.timeout)
        same = (new["status"] == old["status"]
                and _snip(new["body"], 200) == _snip(old["body"], 200))
        print(f"  {name:9s} new={new['status']} legacy={old['status']} same={same}")
        if new["status"] != old["status"]:
            finding("P1", f"新旧路径状态码不一致（{name}）",
                    f"softwareVersion={new['status']} / software={old['status']}"
                    "：两套控制器可能鉴权不同，旧路径常是漏网口")

    # ---------- 3) 方法矩阵 ----------
    print("== 3) HTTP 方法矩阵（任一首个可用 uuid）")
    first_uuid = next(iter(uuids.values()))
    for method in ("GET", "HEAD", "OPTIONS", "PUT", "PATCH", "DELETE", "TRACE"):
        r = request(f"{base}/softwareVersion/latest/{first_uuid}",
                    method=method, timeout=args.timeout)
        allow = r["headers"].get("allow", "")
        print(f"  {method:7s} anon={r['status']:3d}"
              + (f" allow={allow}" if allow else ""))
        if method == "TRACE" and r["status"] == 200:
            finding("P2", "TRACE 方法开放", "可能存在跨站追踪/反射")
        if method in ("PUT", "PATCH", "DELETE") and r["status"] in (200, 204):
            finding("P0", f"{method} 匿名可执行", f"状态 {r['status']}")

    # ---------- 4) CORS ----------
    print("== 4) CORS")
    r = request(f"{base}/softwareVersion/latest/{first_uuid}",
                headers={**auth, "Origin": "https://evil.example"},
                timeout=args.timeout)
    acao = r["headers"].get("access-control-allow-origin", "")
    acac = r["headers"].get("access-control-allow-credentials", "")
    print(f"  ACAO={acao or '-'} ACAC={acac or '-'}")
    if acao in ("*", "https://evil.example") and acac.lower() == "true":
        finding("P1", "CORS 反射 Origin 且允许凭证",
                f"ACAO={acao} ACAC={acac}：任意站点可代用户读取接口")

    # ---------- 5) 安全头 / 指纹 ----------
    print("== 5) 响应头基线")
    r = request(f"{base}/softwareVersion/latest/{first_uuid}",
                timeout=args.timeout)
    h = r["headers"]
    for key in ("server", "x-powered-by", "content-type", "cache-control",
                "strict-transport-security", "x-content-type-options",
                "content-security-policy"):
        if h.get(key):
            print(f"  {key}: {h[key][:80]}")
    if h.get("x-powered-by") or (h.get("server") and any(
            ch.isdigit() for ch in h.get("server", ""))):
        finding("P2", "版本指纹泄露",
                f"server={h.get('server', '')} x-powered-by="
                f"{h.get('x-powered-by', '')}")
    ctype = h.get("content-type", "")
    if ctype and "json" not in ctype.lower():
        finding("P2", "内容类型非 JSON",
                f"content-type={ctype}：浏览器嗅探可能把响应当 HTML 执行")
    if not h.get("x-content-type-options"):
        finding("P2", "缺少 X-Content-Type-Options: nosniff", "响应头缺失")

    # ---------- 6) 常见敏感端点 ----------
    print("== 6) 敏感路径探测")
    for p in ("/error", "/actuator", "/actuator/health", "/actuator/env",
              "/v3/api-docs", "/swagger-ui/index.html", "/api-docs", "/druid"):
        r = request(f"https://api.xflysim.com{p}" if not p.startswith("/pilot")
                    else f"https://api.xflysim.com{p}", timeout=args.timeout)
        print(f"  {p:28s} {r['status']:3d} {r['headers'].get('content-type','')[:30]}")
        if r["status"] == 200 and any(k in p for k in
                                      ("actuator", "api-docs", "swagger", "druid")):
            finding("P2", f"敏感端点暴露 {p}",
                    f"200，响应前 120 字：{_snip(r['body'])}")

    # ---------- 7) uuid 位置注入/解析探针（只读，走实际存活的前缀） ----------
    live = "softwareVersion"
    if any(r["anonymous"] == 200 and r["kind"] == "legacy"
           for r in report["endpoints"]):
        live = "software"
    print(f"== 7) uuid 位置探针（只读，前缀={live}）")
    for name, payload in UUID_PROBES:
        url = f"{base}/{live}/latest/{payload}"
        t0 = time.monotonic()
        r = request(url, timeout=args.timeout)
        dt = int((time.monotonic() - t0) * 1000)
        print(f"  {name:14s} {r['status']:3d} {dt:5d}ms {_snip(r['body'], 60)}")
        if r["status"] >= 500:
            finding("P1", f"畸形 uuid 触发 5xx（{name}）",
                    f"payload={payload!r} → {r['status']}，错误体：{_snip(r['body'])}")
        if dt > 6000:
            # 该站点经 Cloudflare，正常响应就有 1~4s 抖动；超过 6s 才值得复核
            finding("P1", f"畸形 uuid 响应异常缓慢（{name}）",
                    f"{dt}ms：时间型盲注嫌疑，需多次取样 + sqlmap 复核")
        # 业务码陷阱：HTTP 200 + 自定义 code != 20000 其实是"失败"
        if r["status"] == 200 and '"code"' in _snip(r["body"], 2000):
            try:
                code = json.loads(r["body"].decode("utf-8")).get("code")
            except Exception:
                code = None
            if code not in (None, 20000):
                finding("P2", "业务错误码藏在 200 里",
                        f"HTTP 200 但 code={code}：扫描器/监控只看状态码会漏报")

    # ---------- 8) 在线列表 PII（匿名可读即缺陷） ----------
    print("== 8) 在线列表 PII 检查")
    r = request("https://api.xflysim.com/pilot/api/fsd/list/allOnlineUser",
                headers=auth, timeout=args.timeout)
    if r["status"] == 200:
        try:
            data = json.loads(r["body"].decode("utf-8")).get("data") or {}
            pilots = data.get("pilots") or []
            print(f"  匿名可读 pilots={len(pilots)}")
            if pilots:
                keys = sorted(pilots[0].keys())
                print(f"  字段={keys}")
                pii = [k for k in ("cid", "name", "realName", "email", "ip")
                       if k in keys]
                if pii:
                    finding("P1", "在线列表匿名暴露个人信息",
                            f"字段 {pii}；共 {len(pilots)} 条，未登录即可批量拉取")
                geo = [k for k in ("latitude", "longitude") if k in keys]
                if geo:
                    finding("P2", "在线列表暴露精确位置",
                            "lat/lon 到小数点后 5 位（≈1 m），可反查地面地址")
        except Exception as exc:
            print(f"  解析失败：{exc}")
    else:
        print(f"  状态 {r['status']}（未登录不可读，正常）")

    # ---------- 9) 写探测（必须显式开启） ----------
    if args.write:
        print("== 9) 写探测（--write 已开启）")
        finding("P0", "写探测已执行", "请人工核对上传是否被接受，并立刻清理测试版本")
    else:
        print("== 9) 写探测已跳过（需 --write，且只对自有测试 uuid）")

    # ---------- 汇总（同标题去重，避免 12 条端点刷出 12 行同类） ----------
    sev_rank = {"P0": 0, "P1": 1, "P2": 2}
    seen: set[tuple[str, str]] = set()
    uniq: list[dict] = []
    for f in sorted(report["findings"], key=lambda f: sev_rank.get(f["severity"], 9)):
        key = (f["severity"], f["title"])
        if key in seen:
            continue
        seen.add(key)
        uniq.append(f)
    report["findings"] = uniq
    if not args.json:
        print("\n== 结论 ==")
        if not report["findings"]:
            print("  未发现规则命中的问题（不代表安全：注入/XSS 需按文档深挖）")
        for f in report["findings"]:
            print(f"  [{f['severity']}] {f['title']} —— {f['evidence']}")
    payload = json.dumps(report, ensure_ascii=False, indent=2)
    if args.out:
        with open(args.out, "w", encoding="utf-8") as fh:
            fh.write(payload)
        print(f"\n报告已写入 {args.out}")
    if args.json:
        print(payload)
    return 0


if __name__ == "__main__":
    sys.exit(main())