"""XFlySim-Client pywebview 应用入口：HTML/CSS/JS 界面。

后端：NetworkModel（FSD + X-Plane UDP），通过 pywebview js_api 暴露给前端。
前端回调 pollEvent 用 api.pull() 拉取事件（日志/文本/飞行数据/状态），避免跨线程 evaluate_js。

运行：python webapp.py
打包：见 PACKAGING.md（PyInstaller，webui/dist 作为数据文件附带）。
"""

from __future__ import annotations

import os
import sys
import threading
import time
from collections import deque
from dataclasses import asdict
from typing import Optional

import webview

from xfly_client import aircraft_db
from xfly_client import component_updates
from xfly_client import update_service
from xfly_client.bridge_launcher import BridgeLauncher
from xfly_client.config import AppConfig, load_config, save_config
from xfly_client.diagnostics import collect as collect_diagnostics
from xfly_client.diagnostics import export as export_diagnostics_file
from xfly_client.fsd import packet as pk
from xfly_client.fsd.session import STATE_ONLINE
from xfly_client.i18n import translate
from xfly_client.logutil import (LEVELS, DailyLogWriter, app_base_dir,
                                 beijing_clock, classify_level,
                                 default_log_dir, format_log_line, redact,
                                 strip_level, tag_level)
from xfly_client.model import NetworkModel
from xfly_client.registration import norm_registration
from xfly_client.report_identity import airline_from_callsign
from xfly_client.resources import diagnostics_summary as resource_summary
from xfly_client.simbrief import SimbriefError
from xfly_client.simbrief import import_plan as simbrief_import_plan
from xfly_client.version import CLIENT_NAME, CLIENT_VERSION
from xfly_client.xconnect.client import XConnectClient

# 退出飞行 / 更换飞机：桥报告 in_flight=0 时**立即**断开 FSD，不设确认窗口。
# 早期版本曾等 2s 防 X-Plane 换机（unload→load）误断，但需求是"只要退出
# 当前飞行（含换机）就断开"，故取消延时。保留环境变量仅供极端场景把断开
# 推迟若干秒，默认 0=立即；设为负会被钳到 0。
EXIT_FLIGHT_GRACE = max(
    0.0, float(os.environ.get("XFLYSIM_EXIT_FLIGHT_GRACE", "0") or 0))

# 资源根：PyInstaller 打包后在 sys._MEIPASS 临时解包目录（webui/dist 经
# --add-data 随包附带）；源码运行时为 webapp.py 所在目录。
BASE_DIR = getattr(sys, "_MEIPASS", os.path.dirname(os.path.abspath(__file__)))
WEBUI_DIST = os.path.join(BASE_DIR, "webui", "dist", "index.html")
WEBUI_URL = "file:///" + WEBUI_DIST.replace("\\", "/")
ICON_PATH = os.path.join(BASE_DIR, "assets", "icon.ico")
# 日志落到独立目录，按北京时间每天一个文件，自动清理 7 天前的。
# 只记 > 发送行、< 接收行与 [fsd] 状态行，排查协议问题用。
LOG_DIR = default_log_dir()
_FSD_LOG = DailyLogWriter(LOG_DIR, keep_days=7)


def current_log_path() -> str:
    """今天的日志文件路径（供诊断导出读取尾部）。"""
    return getattr(_FSD_LOG, "path", os.path.join(LOG_DIR, "xflysim.log"))


# 单实例保护：两个客户端同时在线会各自拉起 MConnect、各自推 roster，
# SimConnect 侧看到两轮 create/remove，他机模型反复删建、加载不连贯。
# 用 Windows 命名互斥锁（Local\\ 按会话隔离，进程退出自动释放），
# 重复启动时只写一行日志后直接退出，不创建窗口、不连 FSD。
_SINGLE_INSTANCE_HANDLE = None
_SINGLE_INSTANCE_NAME = f"Local\\XFlySimClient-SingleInstance-{CLIENT_VERSION}"


def acquire_single_instance() -> bool:
    """抢到单实例锁返回 True；已有实例在跑则写日志并返回 False。"""
    global _SINGLE_INSTANCE_HANDLE
    if os.name != "nt":
        return True
    try:
        import ctypes
        from ctypes import wintypes

        kernel32 = ctypes.WinDLL("kernel32", use_last_error=True)
        kernel32.CreateMutexW.argtypes = (
            wintypes.LPVOID, wintypes.BOOL, wintypes.LPCWSTR)
        kernel32.CreateMutexW.restype = wintypes.HANDLE
        handle = kernel32.CreateMutexW(None, False, _SINGLE_INSTANCE_NAME)
        if not handle:
            return True  # 建锁失败不应阻断启动
        if ctypes.get_last_error() == 183:  # ERROR_ALREADY_EXISTS
            kernel32.CloseHandle(handle)
            try:
                _FSD_LOG.write(format_log_line(
                    "WARN", "[single-instance] 已有 XFlySimClient 在运行，"
                            "本次启动已退出") + "\n")
            except OSError:
                pass
            return False
        _SINGLE_INSTANCE_HANDLE = handle  # 持有到进程退出，防止被 GC 释放
        return True
    except Exception:
        return True  # 非 Windows / ctypes 异常：降级为不保护


def _validate(cfg: AppConfig) -> list[str]:
    missing = []
    if not cfg.callsign.strip():
        missing.append("callsign")
    if not cfg.cid.strip():
        missing.append("cid")
    if not cfg.password.strip():
        missing.append("password")
    if not cfg.real_name.strip():
        missing.append("realname")
    # 机型 ICAO 是 **2~4 位** 字母数字，不是固定 4 位。
    #
    # ICAO Doc 8643 原文："代码由最多四个字符组成"，即 2/3/4 位都合法。
    # 之前写死 `!= 4`，会把库里 **2126 条**合法代码全部拒绝：
    #     2 位 433 条（A9 Quail / B2 / C5 …）
    #     3 位 1693 条（WSP Wasp / RF9 / LCA Tejas / A20N? 不，A20N 是 4 位）
    # 用户开着这类机型时表现为"机型 ICAO（4位）缺失或无效"，
    # 但界面上明明已经识别出了机型 —— 这是个容易让人误解的假报错。
    icao = cfg.aircraft_icao.strip()
    if not (2 <= len(icao) <= 4 and icao.isalnum()):
        missing.append("aircraft")
    if len(cfg.airline_icao.strip()) != 3:
        missing.append("airline")
    return missing


# 桥握手（connected/hello_ack）的 (bridge_kind, sim) → FSD 登录 simtype。
# swift serializer.cpp Legacy SimType：10=MSFS 2020、11=MSFS 2024；
# X-Plane 用 xPilot 习惯值 15/16（与服务器约定一致，见文档 §14.1）。
_SIM_TYPE_BY_BRIDGE = {
    ("mconnect", "msfs2020"): pk.SIM_TYPE_MSFS2020,
    ("mconnect", "msfs2024"): pk.SIM_TYPE_MSFS2024,
    ("xconnect", "xp11"): pk.SIM_TYPE_XP11,
    ("xconnect", "xp12"): pk.SIM_TYPE_XP12,
}


class Api:
    def __init__(self) -> None:
        # 注意：所有状态均为私有属性（下划线开头）。pywebview 会递归遍历
        # js_api 对象的公开属性，若暴露 model/window 等含 .NET/COM 对象的
        # 属性会触发跨线程 COM 访问异常（pythonnet 3.x 行为）。
        self._cfg: AppConfig = load_config()
        self._model: Optional[NetworkModel] = None
        self._events: deque[tuple[str, object]] = deque()
        # 最近日志的结构化缓冲（诊断导出用，全部已脱敏；上限防止无限增长）
        self._log_records: deque[dict] = deque(maxlen=200)
        self._sim_type = pk.SIM_TYPE_XP12
        self._debug: bool = self._cfg.debug_mode
        # 最近一次插件上报的机型名 / 引擎数（connect() 兜底推断用）
        self._last_ac_name: str = ""
        self._last_eng: int = 0
        # 退出飞行自动断开的待确认截止时间（monotonic，0=无待办）
        self._exit_flight_deadline: float = 0.0

        # MConnect 自动启动（无窗口；仅当 exe 存在且未运行时拉起）
        # 用 app_base_dir()（源码=仓库根，打包=exe 同目录），不能对 __file__
        # 再做两层 dirname：webapp.py 本身就在仓库根，两层会指到上一级，
        # 导致永远找不到 MConnect/build/MConnect.exe 而误报"未编译"。
        self._bridge = BridgeLauncher(
            app_base_dir(),
            on_log=lambda m: self._push("log", self._tr(m)),
            toggle_labels=getattr(self._cfg, "msfs_toggle_labels", False),
            traffic_lib=getattr(self._cfg, "msfs_traffic_lib", "auto"),
            msfs2020_community=getattr(self._cfg, "msfs2020_community", ""),
            msfs2024_community=getattr(self._cfg, "msfs2024_community", ""))
        if self._cfg.auto_start_mconnect:
            self._bridge.start()

        # 桥接客户端：应用级生命周期，同时探测 XConnect(51001) 与
        # MConnect(51002/51003/51004)，XP11/XP12/MSFS20/24 任一在线即可连线
        self._xconnect = XConnectClient(
            self._cfg.xconnect_host, self._cfg.xconnect_port,
            mconnect_port=self._cfg.mconnect_port)
        self._xconnect.on_log = lambda m: self._push("log", self._tr(m))
        # XC 与 MC 是两个同级独立分类：按当前连的桥分别推 "xconnect" /
        # "mconnect" 事件，前端据此分栏展示，MC 不再挂在 XC 名下
        self._xconnect.on_connected = lambda: self._push_bridge_state("connected")
        self._xconnect.on_disconnected = \
            lambda: self._push_bridge_state("disconnected")
        # 桥报告用户退出飞行（回主菜单）→ 自动断开 FSD
        self._xconnect.on_flight_status = self._on_flight_status
        # 未连线 FSD 也接收并显示飞行数据（连线后由 NetworkModel 接管上报）
        #
        # ⚠️ **这里必须自己做机型推断**，不能把插件原值直接推给前端。
        #
        # 曾经踩过的死锁：
        #   ① 有些机模（F-14 等）`acf_ICAO` 是空串，插件按设计不猜，原样上报 "";
        #   ② 这一行把 "" 直推前端 → `store.aircraft` 被写成 "" （store.js 里
        #      "空值也是合法状态" 那条注释）；
        #   ③ 用户点连接 → 后端 `_validate` 发现 aircraft 为空 → 拒绝；
        #   ④ 连不上 FSD → `NetworkModel` 永远不会创建 → 而机型推断恰好只写在
        #      `NetworkModel._on_xconnect_flight_data` 里 → **推断永远不执行**。
        # 于是界面报「机型 ICAO 缺失」，但用户明明已经开着 F-14 了。
        #
        # 修法：在推送前补一次推断，与 NetworkModel 里的逻辑保持一致。
        # （两处都做是有意为之：这条路径是"未连线预览"，那条是"连线后上报"，
        #  谁都无法保证对方一定先跑过。）
        self._xconnect.on_flight_data = self._push_flight
        self._xconnect.on_csl_status = lambda d: self._push("csl", d)
        self._start_xconnect()

        # 在线更新：客户端整包。地址来源二选一——
        #   ① update_service.UPDATE_API_URL / XFLYSIM_UPDATE_URL（完整地址）
        #   ② 配置里的 software_api + software_uuid（软件中心"版本管理"，
        #      拼成 /softwareVersion/latest/{uuid}，与 MC/XC/XShare 同一套接口）
        # 都没有则整个功能静默关闭（前端 state=disabled）。
        self._update = self._make_update_manager()
        self._announce_last_update()
        self._update.check(manual=False)
        # 启动即检查三个组件（客户端 / XConnect / MConnect）是否有更新。
        # 后台线程、每组件独立失败、不弹窗；结果写日志并推 components 事件。
        self._start_component_update_check()

    def _start_component_update_check(self) -> None:
        """后台查 client / mconnect / xconnect 三个 uuid 的最新版本。"""
        try:
            component_updates.start_background(
                api=getattr(self._cfg, "software_api", ""),
                uuid=getattr(self._cfg, "software_uuid", ""),
                base_dir=app_base_dir(),
                xplane_dir=(os.environ.get("XPLANE_ROOT", "")
                            or os.environ.get("XFLYSIM_XPLANE_DIR", "")),
                mconnect_dir=os.environ.get("XFLYSIM_MCONNECT_DIR", ""),
                on_result=self._on_component_updates)
        except Exception as exc:      # 检查器自身的问题不能影响启动
            self._push("log", f"[update] 组件更新检查启动失败：{exc}")

    def _on_component_updates(self, results: list) -> None:
        for r in results:
            self._push("log", component_updates.summary_line(r))
        self._push("components", results)

    def _manual_aircraft(self) -> str:
        """手填机型（库内合法码）；空串表示完全交给自动识别。"""
        m = (getattr(self._cfg, "aircraft_manual", "") or "").strip().upper()
        return m if 2 <= len(m) <= 4 and m.isalnum() else ""

    def _push_flight(self, fd) -> None:
        """推送飞行数据到前端；机型缺失或非标准时先规范化补上。"""
        # 记下原始机型名与引擎数，供 connect() 在必要时兜底重推
        self._last_ac_name = getattr(fd, "aircraft_name", "") or ""
        self._last_eng = int(getattr(fd, "engine_count", 0) or 0)
        manual = self._manual_aircraft()
        if manual:
            # 用户在设置里明确选定了机型（来自机型库候选）：前端显示、上报
            # 都以它为准，插件每帧上报的机型不再覆盖。清空手填值即恢复自动。
            fd.aircraft_icao = manual
        else:
            # ATC* 是 MSFS 通用占位符（ATCCOM 等）；`A350-900` 这类非标准 ICAO
            # 会让 swift_livery 查不到 id → PI 缺 LIVERY 键 → 站点 livery=null。
            # normalize_icao 统一护栏：占位符当未知、库外码按名称重推
            # （与 NetworkModel._on_xconnect_flight_data 同款逻辑）。
            norm = aircraft_db.normalize_icao(
                getattr(fd, "aircraft_icao", "") or "",
                self._last_ac_name, self._last_eng)
            fd.aircraft_icao = norm
            if norm:
                # 同时回写配置，否则下次 _validate 仍拿旧值
                if self._cfg.aircraft_icao != norm:
                    self._cfg.aircraft_icao = norm
        self._push("flight", asdict(fd))

    def _start_xconnect(self) -> None:
        # 两座桥的初始状态各自独立推送（同层级，互不包含）
        self._push("xconnect", "waiting")
        self._push("mconnect", "waiting")
        self._xconnect.start()  # 持续重连，直到任一桥上线

    def _push_bridge_state(self, state: str) -> None:
        """按当前桥的分类推送状态事件：XConnect→"xconnect"、MConnect→"mconnect"。"""
        kind = getattr(self._xconnect, "bridge_kind", "")
        self._push("mconnect" if kind == "mconnect" else "xconnect", state)
        if state == "connected":
            # on_connected 在握手解析（sim/bridge_kind 已就位）之后触发，
            # 此时按桥身份刷新 FSD 登录 simtype（MSFS→10/11）。
            self._refresh_sim_type()
            # XP 桥：把用户设置的 CSL 目录下发（XConnect 每次连线都会收，
            # 无需持久化；留空时也发空串让插件回退默认目录）。
            if kind == getattr(pk, "KIND_XCONNECT", "xconnect"):
                self._push_csl_root()

    def _push_csl_root(self) -> None:
        """把 xp_csl_dir 下发给 XConnect（模型匹配规则文件设置）。

        发送失败只记日志：目录无效时插件会拒绝并回退默认，不影响遥测。
        """
        path = (getattr(self._cfg, "xp_csl_dir", "") or "").strip()
        try:
            self._xconnect.send_csl_root(path)
        except Exception as exc:
            self._push("log", f"[xconnect] CSL 目录下发失败: {exc}")
            return
        if path:
            self._push("log", self._tr(
                f"[xconnect] CSL 目录已下发: {path}（插件校验后生效）"))

    # ---------- 诊断 ----------

    def _diagnostics_extra(self) -> dict:
        xc = self._xconnect
        extra = {
            "xconnect": {
                "connected": bool(xc and xc.connected),
                "bridge_kind": getattr(xc, "bridge_kind", ""),
                "plugin": getattr(xc, "plugin", ""),
                "plugin_version": getattr(xc, "plugin_version", ""),
                "sim": getattr(xc, "sim", ""),
                "active_port": getattr(xc, "active_port", 0),
                "candidate_ports": list(getattr(xc, "ports", [])),
                "protocol": getattr(xc, "protocol_version", 0),
                "capabilities": sorted(getattr(xc, "capabilities", set()) or []),
            }
        }
        # 资源层：只做目录存在性 + 读小清单，不遍历文件、不算哈希。
        extra["resources"] = resource_summary()
        m = self._model
        if m is not None:
            extra["model"] = {
                "players": len(m._players),
                "atc": len(m._atc),
                "fsd_state": m.fsd.state if m.fsd else None,
            }
        extra["log"] = {
            "level_counts": {
                lv: sum(1 for r in self._log_records if r["level"] == lv)
                for lv in LEVELS
            },
            "recent": list(self._log_records),
        }
        return extra

    def diagnostics(self) -> dict:
        """返回可展示/复制的诊断 JSON（日志尾部已脱敏）。"""
        return collect_diagnostics(log_path=current_log_path(),
                                   extra=self._diagnostics_extra())

    def export_diagnostics(self) -> dict:
        """导出诊断 JSON 到程序目录，返回路径。"""
        name = f"xflysim-diagnostics-{time.strftime('%Y%m%d-%H%M%S')}.json"
        path = os.path.join(app_base_dir(), name)
        try:
            p = export_diagnostics_file(path=path, log_path=current_log_path(),
                                        extra=self._diagnostics_extra())
            return {"ok": True, "path": p}
        except OSError as exc:
            return {"ok": False, "error": str(exc)}

    # ---------- 事件推送（前端回调） ----------

    def _tr(self, msg: str) -> str:
        """按保存的语言翻译后端日志/提示文案。"""
        return translate(self._cfg.language, msg)

    def _push(self, event: str, payload) -> None:
        # 日志/UI 回显前先脱敏（#AP 密码 / CID 等），落盘用同一份脱敏正文。
        level = "INFO"
        stamp = beijing_clock()
        if event == "log" and isinstance(payload, str):
            body = redact(payload).strip()
            level = classify_level(body)
            self._log_records.append({"time": stamp, "level": level,
                                      "text": body})
            payload = tag_level(level, body)
        self._events.append((event, payload))
        # 关键报文落盘，方便事后排查（UI 日志关掉就丢了）。
        # 记：> 发送行、< 接收行、[fsd] 状态/错误行；不记 flight（5Hz 刷爆）。
        if event in ("log", "fsdstate") or event == "xconnect":
            try:
                if event == "log" and isinstance(payload, str):
                    _level, s = strip_level(payload)
                    s = s.strip()
                    if not (s.startswith(">") or s.startswith("<")
                            or s.startswith("[fsd]")):
                        s = ""
                    if s:
                        _FSD_LOG.write(
                            format_log_line(level, s, stamp) + "\n")
                else:
                    s = f"<{event}> {redact(str(payload))}"
                    _FSD_LOG.write(format_log_line("INFO", s, stamp) + "\n")
            except OSError:
                pass
        if len(webview.windows):
            webview.windows[0].evaluate_js("pollEvent()")

    def pull(self) -> list[dict]:
        out: list[dict] = []
        while self._events:
            e, p = self._events.popleft()
            out.append({"event": e, "data": p})
        return out

    # ---------- 设置 ----------

    def search_aircraft(self, query: str, limit: int = 12) -> list[dict]:
        """机型自动补全：输入关键词返回库内合法候选。

        供设置对话框的机型输入框调用。只返回机型库里的真实记录，
        因此选中的 designator 一定是可上报的标准代码。
        """
        try:
            return aircraft_db.search(query, limit)
        except Exception:
            return []

    def get_settings(self) -> dict:
        return asdict(self._cfg)

    def save_settings(self, d: dict) -> dict:
        try:
            cfg = self._cfg
            old_update_src = (getattr(cfg, "software_api", ""),
                              getattr(cfg, "software_uuid", ""))
            old_csl_dir = (getattr(cfg, "xp_csl_dir", "") or "").strip()
            old_scan_dirs = ((getattr(cfg, "msfs2020_community", "") or "").strip(),
                             (getattr(cfg, "msfs2024_community", "") or "").strip())
            for k, v in d.items():
                if not hasattr(cfg, k):
                    continue
                if k in ("server_port", "xconnect_port"):
                    v = int(v)      # 前端键盘输入可能为字符串
                setattr(cfg, k, v)
            if getattr(cfg, "msfs_traffic_lib", "auto") not in (
                    "auto", "fsltl", "aig"):
                cfg.msfs_traffic_lib = "auto"
            cfg.server_host = cfg.server_host.strip() or "ol.xflysim.com"
            cfg.xconnect_host = cfg.xconnect_host.strip() or "127.0.0.1"
            if not (1 <= cfg.server_port <= 65535) or \
                    not (1 <= cfg.xconnect_port <= 65535):
                return {"ok": False, "code": "port_range"}
            save_config(cfg)
            self._cfg = load_config()
            # 更新源改了要立即生效：重建 UpdateManager 并重新检查一次
            # （否则用户填完 software_api/uuid 得重启客户端才会有反应）。
            self._reload_updater_if_needed(old_update_src)
            # 模型匹配目录：CSL 目录变了立即重发 XP 桥；Community 目录
            # 变了提示重启 MConnect（--scan 是启动参数，运行中无法重扫根）。
            new_csl_dir = (getattr(self._cfg, "xp_csl_dir", "") or "").strip()
            if new_csl_dir != old_csl_dir:
                self._push_csl_root()
            new_scan = ((getattr(self._cfg, "msfs2020_community", "") or "").strip(),
                        (getattr(self._cfg, "msfs2024_community", "") or "").strip())
            if new_scan != old_scan_dirs:
                self._push("log", self._tr(
                    "[i] MSFS Community 目录已保存，重启客户端（或重启 MConnect）"
                    "后按新目录扫描机型"))
            return {"ok": True}
        except ValueError:
            return {"ok": False, "code": "port_number"}

    def _reload_updater_if_needed(self, old_src: tuple[str, str]) -> None:
        """更新源（software_api/uuid）变化后重建 UpdateManager 并重查。

        正在下载/重启时不重建：那会把状态机打断，让前端卡在 downloading。
        """
        new_src = (getattr(self._cfg, "software_api", ""),
                   getattr(self._cfg, "software_uuid", ""))
        if new_src == old_src or self._update.busy():
            return
        self._update = self._make_update_manager()
        self._update.check(manual=False)

    def _make_update_manager(self) -> update_service.UpdateManager:
        return update_service.UpdateManager(
            base_dir=app_base_dir(),
            current=CLIENT_VERSION,
            software_api=getattr(self._cfg, "software_api", ""),
            software_uuid=getattr(self._cfg, "software_uuid", ""),
            on_event=lambda st: self._push("update", st),
            log=lambda m, level="INFO": self._push("log", m))

    def set_sim(self, version: str) -> None:
        self._sim_type = pk.SIM_TYPE_XP12 if version == "xp12" else pk.SIM_TYPE_XP11

    def _refresh_sim_type(self) -> None:
        """按当前桥身份刷新 FSD 登录 simtype（文档 §14.1 SimType）。

        swift 约定 10=MSFS 2020、11=MSFS 2024；X-Plane 仍用 xPilot 习惯值
        15/16（服务器认可）。XP 以前端 set_sim 的选择为准；MSFS 由 MConnect
        握手的 sim 字段自动判定，不再一律报 X-Plane 的 15/16。
        旧版插件握手不带 sim（或字段未知）时保留现值不动。
        """
        xc = self._xconnect
        key = (str(getattr(xc, "bridge_kind", "") or ""),
               str(getattr(xc, "sim", "") or "").lower())
        st = _SIM_TYPE_BY_BRIDGE.get(key)
        if st is None or st == self._sim_type:
            return
        self._sim_type = st
        self._push("log", self._tr(
            f"[i] 登录 simtype 按桥自动判定: {st} "
            f"({key[0]}/{key[1] or '未知版本'})"))
        model = self._model
        if model is not None and getattr(model, "fsd", None) is not None:
            # 断线重连走 start_fsd 新建会话；这里同步存量会话，保证
            # 桥切换（XP↔MSFS）后的下一次登录立即用对值。
            model.fsd.simulator_type = st

    def set_debug(self, enabled: bool) -> None:
        """调试模式：开启后前端可查看插件原始报文。"""
        self._debug = bool(enabled)

    def toggle_msfs_labels(self) -> dict:
        """运行时翻转 MSFS 内置机模标签（设置开关保存时立即下发）。

        仅 MConnect（MSFS）支持：X-Plane 标签由 XConnect 自绘，无此概念。
        底层 toggle 语义，发一次切换一次；未连线时返回 not_connected，
        由前端决定如何提示。
        """
        if not self._xconnect.connected:
            return {"ok": False, "code": "not_connected"}
        try:
            self._xconnect.send_toggle_labels()
        except Exception as exc:
            self._push("log", f"[mconnect] 标签开关下发失败: {exc}")
            return {"ok": False, "code": "send_failed"}
        self._push("log", self._tr(
            "[mconnect] 呼号标签 overlay 显隐已切换，立即生效"))
        return {"ok": True}

    def set_msfs_traffic_lib(self, lib: str) -> dict:
        """运行时切换 MSFS 他机 AI 模型库（FSLTL / AIG / auto）。

        只对 MConnect 有意义：X-Plane 固定用 X-CSL。配置本身由
        save_settings 持久化；这里只负责让已运行的 MConnect 立即生效。
        """
        lib = str(lib or "auto").strip().lower()
        if lib not in ("auto", "fsltl", "aig"):
            return {"ok": False, "code": "bad_value"}
        if not self._xconnect.connected:
            return {"ok": False, "code": "not_connected"}
        kind = getattr(self._xconnect, "bridge_kind", "")
        if kind != getattr(pk, "KIND_MCONNECT", "mconnect"):
            return {"ok": False, "code": "not_mconnect"}
        try:
            self._xconnect.send_traffic_lib(lib)
        except Exception as exc:
            self._push("log", f"[mconnect] AI 模型库切换失败: {exc}")
            return {"ok": False, "code": "send_failed"}
        self._push("log", self._tr(
            f"[mconnect] AI 模型库偏好已切换为 {lib}，下一帧重建他机模型"))
        return {"ok": True}

    # ---------- 在线更新（仅客户端整包；插件不在此通道） ----------

    def _announce_last_update(self) -> None:
        """汇报上一次自更新的结果（助手在客户端退出后完成替换并重启）。

        结果由更新助手写入用户目录的 update-result.json，这里读一次即清除，
        所以只有紧随更新后的第一次启动会看到提示。
        """
        res = update_service.read_and_clear_result()
        if not res:
            return
        version = str(res.get("version") or "")
        if res.get("ok"):
            # 助手替换的版本应与正在运行的版本一致；不一致说明替换没生效
            # （例如源码运行 + XFLYSIM_UPDATE_TARGET 指向别处），按提示降级。
            try:
                same = update_service.compare_versions(
                    version, CLIENT_VERSION) == 0
            except update_service.UpdateError:
                same = False
            if same:
                self._push("log", self._tr(f"[update] 已更新到版本 {version}"))
                self._push("update", {"state": "updated", "latest": version,
                                      "current": CLIENT_VERSION})
            else:
                self._push("log", self._tr(
                    f"[update] 助手记录的目标版本为 {version}，当前运行版本为 "
                    f"{CLIENT_VERSION}"))
        else:
            self._push("log", self._tr(
                f"[update] 上次更新到 {version} 失败：{res.get('message') or ''}"))

    def get_version(self) -> dict:
        """当前版本：界面版本号与更新屏都以它为准，不再在文案里硬编码。"""
        return {"name": CLIENT_NAME, "version": CLIENT_VERSION,
                "installed": update_service.read_installed_version()}

    def update_state(self) -> dict:
        """更新状态快照（前端挂载时补一次，事件漏了也能自愈）。"""
        return self._update.state()

    def check_update(self, manual: bool = True) -> dict:
        """检查更新（只比版本号）。后台线程执行，结果走 update 事件。"""
        return self._update.check(manual=bool(manual))

    def apply_update(self) -> dict:
        """下载（断点续传 + 边下边算 MD5）→ 校验 → 拉起更新助手。

        助手起来后前端会收到 state=restarting，随后由前端调用 win_close 退出；
        绝不能在这里直接覆盖正在运行的 exe。
        """
        return self._update.apply()

    def cancel_update(self) -> dict:
        self._update.cancel()
        return {"ok": True}

    # ---------- 连线 / 断开 ----------

    def connect(self, callsign: str, aircraft: str, airline: str) -> dict:
        # 新一轮连线：取消上一次"退出飞行"待办，避免旧计时把新会话断开。
        self._exit_flight_deadline = 0.0
        if self._model is not None:
            return {"ok": False, "code": "already_connected"}
        if not self._xconnect.connected:
            return {"ok": False, "code": "plugin_offline"}
        # 航司优先按呼号的合法前缀推导（CCA1501 → CCA）；注册号式呼号
        # （B16101 / N829PL）推不出航司，必须保留用户手填值，不能截成 B16。
        callsign = callsign.strip().upper()
        aircraft = aircraft.strip().upper()
        airline = airline_from_callsign(callsign) or airline.strip().upper()
        # 手填机型（设置里从机型库候选选定）优先于前端传来的自动识别值。
        manual = self._manual_aircraft()
        if manual:
            aircraft = manual
        # 机型兜底：前端传来的值不可用时，用**最后一次插件原始数据**重新推断。
        #
        # 为什么需要这层：前端 `store.aircraft` 可能因为某些时序问题仍是空值
        # （比如刚切机模、推送还没到达，或者前端被清空后没来得及刷新）。
        # 只依赖前端传值会让"明明识别得出来"的机型卡在校验上。
        # 这里拿 `self._last_fd_*` 兜底，保证只要插件读到过机型名就能连。
        # 注意：不回退到配置里的旧机型——那不是"当前正在使用的机型"。
        if not (2 <= len(aircraft) <= 4 and aircraft.isalnum()):
            fb = aircraft_db.guess_designator(
                getattr(self, "_last_ac_name", "") or "",
                int(getattr(self, "_last_eng", 0) or 0))
            if fb:
                aircraft = fb
        self._cfg.callsign = callsign
        self._cfg.aircraft_icao = aircraft
        self._cfg.airline_icao = airline
        missing = _validate(self._cfg)
        if missing:
            return {"ok": False, "code": "missing_fields", "fields": missing}
        save_config(self._cfg)
        self._cfg = load_config()

        # 注入应用级共享插件客户端（保持监听插件上线，断开 FSD 不影响）。
        # 意外断线后复用同一模型实例：roster 里还留着对端位置，重连后
        # 立刻推全量即可；新建模型会空表重来，3s 内不可能出现飞机。
        model = getattr(self, "_dropped_model", None)
        keep_roster = model is not None
        self._dropped_model = None
        if model is None:
            model = NetworkModel(xconnect=self._xconnect)
        model.aircraft_icao = self._cfg.aircraft_icao
        # 手填机型锁定：连线后插件上报机型不再覆盖用户明确选定的值
        model.aircraft_manual = manual
        model.airline_icao = self._cfg.airline_icao
        # 尾号：先按「手动填写 > 同机型上次记录」定值，首包 PI 即可带上；
        # 连线后插件每帧上报 acf_tailnum / 涂装目录，自动覆盖为模拟器值
        model.registration_manual = norm_registration(self._cfg.registration)
        model.registration_cache = dict(self._cfg.registration_cache or {})
        model.on_registration_resolved = self._on_registration_resolved
        model.on_log = lambda m: self._push("log", self._tr(m))
        model.on_text_received = lambda f, m: self._push("text", [f, m])
        model.on_local_flight_data = lambda fd: self._push("flight", asdict(fd))
        model.on_fsd_unexpected_disconnect = lambda: self._on_fsd_dropped(model)
        model.on_xconnect_connected = lambda: self._push_bridge_state("connected")
        model.on_xconnect_disconnected = \
            lambda: self._push_bridge_state("disconnected")
        model.on_plugin_message = self._on_plugin_message
        model.on_csl_status = lambda d: self._push("csl", d)
        model.on_fsd_state_changed = lambda _: self._push("fsdstate", self.status())
        model._apply_registration("", "", model.aircraft_icao)

        # 连接前按当前桥身份再刷一次（桥已在线而 FSD 未连的常规路径），
        # 避免"桥是 MSFS、登录包仍报 X-Plane simtype"的错配。
        self._refresh_sim_type()
        sim_type = self._sim_type
        cfg = self._cfg
        self._model = model

        def worker() -> None:
            model.start_fsd(cfg.server_host, cfg.server_port,
                            cfg.callsign, cfg.cid.strip(), cfg.password,
                            cfg.real_name, sim_type, keep_roster=keep_roster)
            self._push("log", self._tr(f"[i] 已发送登录请求，呼号 {cfg.callsign}"))
            # 存在已保存的飞行计划 → 连线后自动提交
            # 诊断开关：XFLYSIM_NO_FLIGHT_PLAN=1 时只发必要登录/身份/部件报文，
            # 不提交 $FP，用于验证飞行计划是否干扰服务端 aircraft.engines 入库。
            fp = cfg.flight_plan
            if os.environ.get("XFLYSIM_NO_FLIGHT_PLAN") == "1":
                fp = None
            if fp and fp.get("dest") and model.fsd:
                try:
                    time.sleep(1.0)  # 等待服务器完成 #AP 认证
                    self._send_flight_plan(model.fsd, fp)
                    self._push("log",
                               self._tr(f"[i] 已自动提交已保存飞行计划 "
                                        f"({fp.get('dep', '')}→{fp.get('dest', '')})"))
                except Exception as exc:
                    self._push("sys", self._tr(f"自动提交飞行计划失败: {exc}"))

        threading.Thread(target=worker, daemon=True).start()
        return {"ok": True}

    def disconnect(self) -> dict:
        self._exit_flight_deadline = 0.0
        model, self._model = self._model, None
        dropped, self._dropped_model = self._dropped_model, None
        if model is None and dropped is None:
            return {"ok": True}

        def worker() -> None:
            # 仅断开 FSD；X-Plane 数据源为应用级共享，保持监听
            if model is not None:
                model.stop_fsd()      # 用户主动断开：清 roster
                # 必须让模型退休：只 stop_fsd() 而丢掉引用的话，
                # `netmodel-push` 线程仍活着，会每秒往**共享的**桥客户端
                # 推一帧空名单 → 插件侧 n=N / n=0 每秒交替震荡。
                model.close()
            if dropped is not None and dropped is not model:
                # 意外断线留下的可复用模型，用户没再连就一起退休。
                dropped.close()
            self._push("disconnected", None)

        threading.Thread(target=worker, daemon=True).start()
        return {"ok": True}

    def _on_fsd_dropped(self, model: NetworkModel) -> None:
        """FSD 意外断连（含 X-Plane 断开联动）：清理 FSD，复位前端按钮。"""
        if self._model is model:
            self._model = None
        # 意外断连：只停 FSD，保留 roster 供重连复用（同步保存防竞态）。
        self._dropped_model = model

        def worker() -> None:
            model.stop_fsd(clear_roster=False)

        threading.Thread(target=worker, daemon=True).start()
        self._push("sys", self._tr("FSD 连接意外断开"))
        self._push("disconnected", None)

    # ---------- 退出飞行自动断开 ----------

    def _on_flight_status(self, doc: dict) -> None:
        """桥报告 in_flight 变化：0 = 用户退出当前飞行或更换飞机 → 立即断开 FSD。

        MSFS 的 SimStop、X-Plane 的 PLANE_UNLOADED 都是明确信号；换机同样按
        "离开当前飞行"处理，收到 0 就断，不再等待 unload→load 回稳。
        _exit_flight_deadline 仅作幂等锁：同一轮退出只启动一次断开线程；
        收到 in_flight=1（重新连线/进入新飞行）时清零，允许下一轮再触发。
        """
        try:
            active = int(doc.get("in_flight", 1)) != 0
        except (TypeError, ValueError):
            active = True
        if active:
            self._exit_flight_deadline = 0.0
            return
        if self._exit_flight_deadline > 0 or self._model is None:
            return
        self._exit_flight_deadline = time.monotonic() + max(EXIT_FLIGHT_GRACE, 1e-6)
        reason = str(doc.get("reason") or "unknown")
        self._push("log", self._tr(
            f"[i] 检测到退出当前飞行（{reason}），自动断开 FSD"))
        threading.Thread(target=self._exit_flight_worker, daemon=True).start()

    def _exit_flight_worker(self) -> None:
        deadline = self._exit_flight_deadline
        # EXIT_FLIGHT_GRACE 默认 0；仅当显式配置延时才在这里等待。
        while deadline > 0.0 and time.monotonic() < deadline:
            time.sleep(0.05)
            if self._exit_flight_deadline != deadline:
                return
        if self._exit_flight_deadline != deadline:
            return
        self._exit_flight_deadline = 0.0
        model = self._model
        if model is None:
            return
        # 与用户主动断开一致：清 roster（这一局已经结束，不再保留他机模型）。
        # 不做 _xconnect.in_flight 复查：换机时 unload→load 可能已回到 1，
        # 但需求是离开当前飞行即断，复查会把该断开取消掉。
        self._model = None
        self._dropped_model = None
        model.stop_fsd()
        # 这一局已经结束，模型也随之退休（停 netmodel-push/gc 线程）。
        model.close()
        self._push("log", self._tr("[i] 已退出当前飞行，FSD 连接已自动断开"))
        self._push("disconnected", None)
        self._push("fsdstate", self.status())

    def _on_plugin_message(self, doc: dict) -> None:
        """调试模式开启时，把插件原始报文推给前端。"""
        if self._debug:
            self._push("xplog", doc)

    def _on_registration_resolved(self, reg: str, src: str, icao: str) -> None:
        """尾号解析结果回调：缓存同机型的自动值 + 通知前端刷新显示。

        只缓存模拟器读到的值（src=tailnum/livery）——手动值不缓存，否则用户清空
        输入后会被旧值回填，"手动 → 自动" 的降级就失效了。
        """
        if reg and src in ("tailnum", "livery") and icao:
            cache = dict(self._cfg.registration_cache or {})
            if cache.get(icao) != reg:
                cache[icao] = reg
                self._cfg.registration_cache = cache
                save_config(self._cfg)
        self._push("registration", {"reg": reg, "src": src})

    # ---------- 消息 / METAR / 机型 ----------

    def send_text(self, to: str, msg: str) -> dict:
        model = self._model
        if model and model.fsd and to.strip() and msg.strip():
            model.fsd.send_text(to.strip().upper(), msg)
            return {"ok": True}
        return {"ok": False, "code": "not_connected_or_empty"}

    def send_freq(self, mhz: float, msg: str) -> dict:
        model = self._model
        if model and model.fsd and msg.strip():
            model.fsd.send_frequency_text(float(mhz), msg)
            return {"ok": True}
        return {"ok": False, "code": "not_connected_or_msg_empty"}

    # ---------- 模拟器反写（RMP 面板按键 → X-Plane） ----------
    #
    # 与 send_freq 的区别：send_freq 发的是 **FSD 文本**（`#TM` 频率消息），
    # 这里是把动作**写进模拟器**（XConnect 插件的 Send:RADIO / Send:XPDR）。
    # 两者互不替代：前者告诉服务器"我在守这个频率"，后者真正改座舱里的无线电。

    def xp_set_xpdr_code(self, code: str) -> dict:
        """设置应答机 4 位码（每位 0-7）。"""
        xc = self._xconnect
        if xc is None:
            return {"ok": False, "code": "xconnect_unavailable"}
        s = str(code).strip()
        if len(s) != 4 or any(c not in "01234567" for c in s):
            return {"ok": False, "code": "bad_squawk"}
        xc.send_transponder_code(s)
        return {"ok": True}

    def xp_set_xpdr_mode(self, mode: int) -> dict:
        """设置应答机模式：0=Off 1=Stby 2=On(A) 3=Alt(C) 4=Test 5=GND
        6=TA only 7=TA/RA。

        这与 X-Plane `transponder_mode` 枚举一致（共 8 个值）。
        插件优先发 sim/transponder/transponder_* 命令，机模面板会跟着动。
        """
        xc = self._xconnect
        if xc is None:
            return {"ok": False, "code": "xconnect_unavailable"}
        m = int(mode)
        if m < 0 or m > 7:
            return {"ok": False, "code": "bad_mode"}
        xc.send_transponder_state(m)
        return {"ok": True}

    def xp_xpdr_ident(self) -> dict:
        """触发应答机 IDENT（瞬时脉冲，无法"取消"）。"""
        xc = self._xconnect
        if xc is None:
            return {"ok": False, "code": "xconnect_unavailable"}
        xc.send_transponder_ident(True)
        return {"ok": True}

    def xp_set_com(self, com: int, mhz: float, active: bool = True) -> dict:
        """设置 COM 频率。com=1..3，mhz 单位 MHz（121.8），active 区分主/备频。"""
        xc = self._xconnect
        if xc is None:
            return {"ok": False, "code": "xconnect_unavailable"}
        c = int(com)
        if c < 1 or c > 3:
            return {"ok": False, "code": "bad_com"}
        mhz1000 = int(round(float(mhz) * 1000))
        # COM 波段 118.000~136.975 MHz。上界是 136975 不是 137000 ——
        # 137.000 是波段预留边界，8.33kHz 间隔下最高合法值就是 136.975。
        if mhz1000 < 118000 or mhz1000 > 136975:
            return {"ok": False, "code": "freq_out_of_band"}
        xc.send_radio_frequency(c, mhz1000, bool(active))
        return {"ok": True}

    def xp_swap_com(self, com: int) -> dict:
        """主备频率互换（走 X-Plane 命令，机模面板会同步）。"""
        xc = self._xconnect
        if xc is None:
            return {"ok": False, "code": "xconnect_unavailable"}
        c = int(com)
        if c < 1 or c > 3:
            return {"ok": False, "code": "bad_com"}
        xc.send_radio_swap(c)
        return {"ok": True}

    def request_metar(self, icao: str) -> dict:
        model = self._model
        if model and model.fsd and icao.strip():
            model.fsd.request_metar(icao.strip().upper())
            return {"ok": True}
        return {"ok": False, "code": "not_connected"}

    def request_pi(self, callsign: str) -> dict:
        model = self._model
        if model and model.fsd and callsign.strip():
            model.fsd.send_plane_info_request(callsign.strip().upper())
            return {"ok": True}
        return {"ok": False, "code": "not_connected"}

    _FP_KEYS = ("type", "cruise_speed", "cruise_alt", "dep",
                "dest", "alt", "plan_time", "actual_time", "enroute_h",
                "enroute_m", "fuel_h", "fuel_m", "remarks", "route")

    def _send_flight_plan(self, fsd, fp: dict) -> None:
        fsd.send_flight_plan(
            flight_type=str(fp.get("type", "I")).upper(),
            # 机型不再由计划填写：始终用当前机型（模拟器自动识别/配置）
            aircraft=self._cfg.aircraft_icao.upper(),
            cruise_speed=str(fp.get("cruise_speed", "450")),
            dep_airport=str(fp.get("dep", "")).upper(),
            plan_time=str(fp.get("plan_time", "0000")),
            actual_time=str(fp.get("actual_time", "0000")),
            cruise_alt=str(fp.get("cruise_alt", "FL350")).upper(),
            dest_airport=str(fp.get("dest", "")).upper(),
            enroute_h=int(fp.get("enroute_h", 0)),
            enroute_m=int(fp.get("enroute_m", 0)),
            fuel_h=int(fp.get("fuel_h", 0)),
            fuel_m=int(fp.get("fuel_m", 0)),
            alt_airport=str(fp.get("alt", "")).upper(),
            remarks=str(fp.get("remarks", "")),
            route=str(fp.get("route", "")).upper(),
        )

    def submit_flight_plan(self, d: dict) -> dict:
        """提交飞行计划（$FP），并保存到本地配置供下次连线自动提交。

        表单里的「注册号」不进入 $FP 报文（FSD 计划无此字段），而是作为本机尾号的
        手动值：非空 → 覆盖自动识别结果并立即重发 `#SB PI`；清空 → 回到自动识别。
        """
        model = self._model
        if not (model and model.fsd):
            return {"ok": False, "code": "not_online"}
        try:
            self._send_flight_plan(model.fsd, d)
        except ValueError:
            return {"ok": False, "code": "plan_field_error"}
        # 提交成功后保存本地
        self._cfg.flight_plan = {k: d[k] for k in self._FP_KEYS if k in d}
        reg = norm_registration(str(d.get("registration", "")))
        self._cfg.registration = reg
        save_config(self._cfg)
        try:
            model.set_registration_manual(reg)
        except Exception as exc:      # 尾号失败不影响计划提交
            self._push("sys", self._tr(f"设置注册号失败: {exc}"))
        return {"ok": True, "saved": True, "registration": model.registration}

    # ---------- SimBrief 导入 ----------

    def _remember_simbrief_user(self, user: str) -> None:
        """记住 SimBrief 用户名/ID。

        关键：**失败也要记**。之前只在成功时保存，导致网络不通 / 用户名打错时
        输入框下次打开就是空的，看起来像"根本没缓存"。
        """
        user = (user or "").strip()
        if not user or user == self._cfg.simbrief_user:
            return
        self._cfg.simbrief_user = user
        try:
            save_config(self._cfg)
        except OSError as exc:
            self._push("sys", self._tr(f"保存 SimBrief 用户名失败: {exc}"))

    def simbrief_import(self, username: str) -> dict:
        """按 SimBrief 用户名/用户 ID 取最新 OFP，返回表单字段（不自动提交）。

        只做「填表」：用户核对/修改后自己点提交，避免拿到一份旧计划就误发 $FP。
        未连线也可用（离线准备计划是常规流程）。
        """
        user = (username or "").strip()
        self._remember_simbrief_user(user)      # 先记输入，失败也不丢
        try:
            plan = simbrief_import_plan(user, timeout=10.0)
        except SimbriefError as exc:
            return {"ok": False, "code": exc.code, "error": exc.detail,
                    "username": user}
        return {"ok": True, "username": user, "plan": plan}

    # ---------- 状态 ----------

    def _bridge_flags(self) -> tuple[bool, bool]:
        """返回 (xconnect_online, mconnect_online)。

        XC 与 MC 是两个同级独立分类：按当前桥分类分别给出布尔值，
        前端据此分栏显示，而不是把 MC 塞进 XC 的状态里。
        """
        xc = self._xconnect
        conn = bool(xc and xc.connected)
        kind = getattr(xc, "bridge_kind", "")
        return (conn and kind != "mconnect", conn and kind == "mconnect")

    def status(self) -> dict:
        model = self._model
        xc_on, mc_on = self._bridge_flags()
        if model is None:
            reg = norm_registration(self._cfg.registration)
            return {"fsd": "Disconnected",
                    "xconnect": xc_on, "mconnect": mc_on,
                    "atc": 0, "players": 0,
                    "reg": reg, "reg_src": "manual" if reg else ""}
        fsd = model.fsd
        with model._gate:
            atc = len(model._atc)
            players = len(model._players)
        return {
            "fsd": fsd.state if fsd else "Disconnected",
            "online": fsd is not None and fsd.state == STATE_ONLINE,
            "xconnect": xc_on,
            "mconnect": mc_on,
            "atc": atc,
            "players": players,
            "reg": model.registration,
            "reg_src": model.registration_source,
        }

    # ---------- 在线列表（ATC / 飞行员） ----------

    def get_atc_list(self) -> list:
        """在线管制列表（未连线/无数据返回空列表）。"""
        model = self._model
        return model.online_atc() if model is not None else []

    def get_pilot_list(self) -> list:
        """在线飞行员列表（未连线/无数据返回空列表）。"""
        model = self._model
        return model.online_pilots() if model is not None else []

    # ---------- 窗口控制（frameless 自绘标题栏） ----------

    def win_minimize(self) -> None:
        try:
            webview.windows[0].minimize()
        except Exception:
            pass

    def win_maximize(self) -> None:
        """切换最大化/还原。"""
        try:
            webview.windows[0].toggle_fullscreen()
        except Exception:
            pass

    def win_close(self) -> None:
        try:
            webview.windows[0].destroy()
        except Exception:
            pass

    def close(self) -> None:
        """应用退出：断开 FSD、停止插件监听、取消未完成的下载。"""
        try:
            self._update.cancel()
        except Exception:
            pass
        model, self._model = self._model, None
        dropped, self._dropped_model = self._dropped_model, None
        if model is not None:
            model.shutdown()
        if dropped is not None and dropped is not model:
            dropped.close()   # 意外断线留下的可复用模型也要退休（停线程）
        self._xconnect.stop()
        if self._cfg.mconnect_stop_on_exit:
            self._bridge.stop()


def _find_windows_by_pid(pid: int) -> list:
    """按进程 PID 枚举顶层窗口（frameless 无标题，不能用标题查找）。
    返回 (hwnd, visible, width, height) 列表。"""
    import ctypes
    from ctypes import wintypes

    out = []

    @ctypes.WINFUNCTYPE(wintypes.BOOL, wintypes.HWND, wintypes.LPARAM)
    def cb(hwnd, _lparam):
        wp = wintypes.DWORD()
        ctypes.windll.user32.GetWindowThreadProcessId(hwnd, ctypes.byref(wp))
        if wp.value == pid:
            r = wintypes.RECT()
            ctypes.windll.user32.GetWindowRect(hwnd, ctypes.byref(r))
            out.append({
                "hwnd": hwnd,
                "vis": bool(ctypes.windll.user32.IsWindowVisible(hwnd)),
                "w": r.right - r.left,
                "h": r.bottom - r.top,
            })
        return True

    ctypes.windll.user32.EnumWindows(cb, 0)
    return out


def _set_window_icon_hwnd(hwnd, ico: str) -> None:
    """WM_SETICON 直接写窗柄图标（绕过后端差异；任务管理器按窗口图标显示）。

    - x64 下必须显式声明 argtypes/restype，否则句柄被 32 位截断失效；
    - WinForms 显示/主题变化时会重建窗口句柄，需调用方周期性重设。"""
    import ctypes
    from ctypes import wintypes
    try:
        user32 = ctypes.windll.user32
        user32.LoadImageW.restype = ctypes.c_void_p
        user32.SendMessageW.restype = ctypes.c_void_p
        user32.SendMessageW.argtypes = [
            wintypes.HWND, wintypes.UINT, ctypes.c_void_p, ctypes.c_void_p]
        # IMAGE_ICON=1, LR_LOADFROMFILE=0x10
        big = ctypes.c_void_p(user32.LoadImageW(None, ico, 1, 32, 32, 0x10))
        small = ctypes.c_void_p(user32.LoadImageW(None, ico, 1, 16, 16, 0x10))
        # WM_SETICON=0x0080, ICON_SMALL=0, ICON_BIG=1
        if small.value:
            user32.SendMessageW(hwnd, 0x0080, ctypes.c_void_p(0), small)
        if big.value:
            user32.SendMessageW(hwnd, 0x0080, ctypes.c_void_p(1), big)
    except Exception:
        pass


def _apply_window_icon_async(ico: str) -> None:
    """运行期间持续把图标写到本进程窗口（幂等）。

    webview.start 阻塞；WinForms 会重建句柄，故每 2s 重设一次，
    覆盖句柄重建与后端差异。daemon 线程随进程退出。
    """

    def worker() -> None:
        while True:
            wins = _find_windows_by_pid(os.getpid())
            if wins:
                order = [w for w in wins
                         if w["vis"] and w["w"] >= 400 and w["h"] >= 500]
                for w in (order or wins):
                    _set_window_icon_hwnd(w["hwnd"], ico)
            time.sleep(2.0)

    threading.Thread(target=worker, daemon=True).start()


def run_web(debug: bool = False) -> None:
    if not acquire_single_instance():
        return
    from _noise import suppress_noise
    suppress_noise()
    if not os.path.exists(WEBUI_DIST):
        print(f"[!] 未找到前端构建产物：\n    {WEBUI_DIST}\n"
              "    请先构建：\n"
              "        cd webui\n"
              "        npm install\n"
              "        npm run build")
        raise SystemExit(1)
    api = Api()
    try:
        webview.create_window(
            "XShare - XFlySim Client",
            WEBUI_URL,
            width=420, height=577.5, resizable=False,
            js_api=api, background_color="#16181c",
            frameless=True, easy_drag=False,
            confirm_close=False)   # 退出确认由前端 ElMessageBox 完成（原生框会裁字）
        if os.path.exists(ICON_PATH):
            _apply_window_icon_async(ICON_PATH)
        webview.start(debug=debug,
                      icon=ICON_PATH if os.path.exists(ICON_PATH) else None)
    finally:
        api.close()


if __name__ == "__main__":
    import sys
    run_web(debug="--debug" in sys.argv)
