"""网络数据模型：粘合 FSD 会话与 XConnect 插件客户端。

- 从 % 包构建管制列表，从 @/^/#SL/#ST 包构建玩家列表
- 应答 PIR/FSIPIR 机型查询，解析对方 PI/FSIPI 响应
- 将插件推送的飞行数据转发为 FSD 位置上报
- 定期把在线管制/玩家 roster 推送给插件 → CSL 渲染
- 插件断线（X-Plane 关闭）→ 自动断开 FSD 连接
"""

from __future__ import annotations

import json
import math
import re
import threading
import time
import uuid
from dataclasses import dataclass, field
from typing import Callable, Optional

from . import aircraft_db
from .aircraft_profile import AircraftParts, AircraftProfile, SOURCE_FSD, SOURCE_GUESS
from .fsd import packet as pk
from .fsd.parser import (
    AtcPositionData, PilotPositionData, ParsedPacket, SimData,
    simdata_lights, try_get_atc_position, try_get_pilot_position,
)
from .fsd.session import FsdSession, STATE_DISCONNECTED, STATE_ONLINE
from .registration import (
    looks_like_registration as _looks_like_registration,
    norm_registration as _norm_registration,
    resolve_registration, source_label,
)
from .report_identity import AircraftIdentity, resolve_identity
from .xconnect.client import AtcEntry, FlightData, PlayerEntry, XConnectClient

ATC_TIMEOUT = 45.0     # ATC 每 15s 重播 %，45s 无更新判离线
PLAYER_TIMEOUT = 30.0  # 玩家位置包通常 5s 一次
# roster 推送周期：与 #SB VI（1s）对齐；插件侧会对未变化的位置去重，
# 避免 3s 重复帧把插值速度拆成“零速→跳变→零速”，滑行看起来一卡一卡。
ROSTER_PUSH_INTERVAL = 1.0

# 远端 ACC 全量轮询：只靠增量广播会漏包，导致灯光/起落架/襟翼长期陈旧。
# 50km 内每架每 2s 一次（全部请求）；50km 外 30s 一次，每轮最多 10 个。
ACC_FULL_POLL_NEAR_S = 2.0
ACC_FULL_POLL_FAR_S = 30.0
ACC_FULL_NEAR_RADIUS_M = 50000.0
ACC_FULL_FAR_PER_TICK = 10

# 远端 roster 幽灵帧门：坐标接近 (0,0) 且机型/尾号都未知时，这一定不是
# 真实机组，而是 SimConnect/FSD 断线重连后的全默认帧。与本机 flight_data
# 的 0.05° 阈值保持一致（0.01° 放过实测的 (0.0004, 0.0139)）。
ROSTER_GHOST_DEG = 0.05


@dataclass
class PlayerTrack:
    callsign: str = ""
    lat: float = 0.0
    lon: float = 0.0
    alt_ft: int = 0
    gs_kt: int = 0
    pitch: float = 0.0
    bank: float = 0.0
    heading: float = 0.0
    on_ground: bool = False
    agl_ft: float = -1.0   # 遥测离地高度（^/#SL/#ST），-1 未知
    # 对端速度向量（m/s，+东/+上/+南）与角速度（rad/s）。仅 `^` 携带；
    # has_vel=False 表示"未知"，**不是零速**——插件据此决定能否用速度外推。
    vx: float = 0.0
    vy: float = 0.0
    vz: float = 0.0
    p_rate: float = 0.0
    q_rate: float = 0.0
    r_rate: float = 0.0
    has_vel: bool = False
    vel_ts: float = 0.0    # 速度最后一次刷新时刻（monotonic）；过期即视为未知
    nose_gear_deg: float = 0.0   # 前轮转角（对端 `^` 携带，驱动 CSL 前轮）
    model_requested: bool = False
    info_answered: bool = False   # 已收到 PI/FSIPI 应答（不再重复请求机型）
    has_pos: bool = False         # 是否收到过真实位置（无效→有效要立即推 OPD）
    aircraft: str = ""      # 机型 ICAO；空 = 尚未识别（不猜默认机型，避免全员 A320）
    family: str = ""
    airline: str = ""       # 航司/涂装码（PI AIRLINE 优先）
    livery: str = ""        # PI LIVERY（swift 的涂装串，常与 AIRLINE 同为航司码）
    registration: str = ""  # 尾号（PI LIVERY/REG；本客户端把尾号放 LIVERY，swift 不提供）
    # 远端 ACC 机模配置（增量合并后的灯光/襟翼/起落架/扰流板等），下发给插件渲染
    parts: dict = field(default_factory=dict)


def _dist_m(lat1: float, lon1: float, lat2: float, lon2: float) -> float:
    """Haversine 距离（米）。"""
    r = 6371000.0
    p1 = math.radians(lat1)
    p2 = math.radians(lat2)
    dp = p2 - p1
    dl = math.radians(lon2 - lon1)
    a = (math.sin(dp * 0.5) ** 2
         + math.cos(p1) * math.cos(p2) * math.sin(dl * 0.5) ** 2)
    return 2.0 * r * math.asin(min(1.0, math.sqrt(a)))


def _merge_parts(dst: dict, src: dict) -> None:
    """把 ACC 合并进已有部件表。

    swift 契约：is_full_data=true 整块替换（对端重新上线/请求全量后），
    false/unset 才逐字段增量合并。旧实现无条件合并，对端重启后残留的
    gear/lights 会一直盖住新值 —— 这正是"灯和起落架对不上"的一类根因。
    """
    if not src:
        return
    if src.get("is_full_data") is True:
        dst.clear()
        dst.update({k: v for k, v in src.items() if k != "is_full_data"})
        return
    for k, v in src.items():
        if k == "is_full_data":
            continue
        if isinstance(v, dict) and isinstance(dst.get(k), dict):
            _merge_parts(dst[k], v)
        else:
            dst[k] = v


# 第 ② 级诊断：下发插件的部件 JSON，按呼号 30s 节流。
_PARTS_LOG_INTERVAL = 30.0
_parts_log_at: dict[str, float] = {}

_FACILITY_NAMES = {1: "FSS", 2: "DEL", 3: "GND", 4: "TWR", 5: "APP", 6: "CTR"}

# ISA 温度修正补偿开关（对齐 xPilot `m_altitudeDelta` / `AdjustIncomingAltitude`）。
#
# XP12 的 `sim/flightmodel/position/elevation` 是**按温度修正过**的真高，而网络、
# MSFS、管制员看到的是未修正真高。不补偿 → 同一高度层上 XP12 与 MSFS 客户端
# 永久差一个温度误差量（高温机场可达数百英尺）。
# 置 False 可退回旧行为（直接把 elevation 当网络真高发），用于对拍排查。
_APPLY_ISA_TEMP_CORRECTION = True


def facility_name(facility: int) -> str:
    return _FACILITY_NAMES.get(facility, "OBS")


# 呼号白名单：FSD 呼号是字母数字 + 下划线（管制席位如 ZGGG_TWR），真实最长 12。
# 超过 16 或含其它字符的一律视为伪造/污染 —— 这类字符串会进 roster JSON，
# 插件按定长缓冲解析，超长值会把整份 roster 撑到 64 KB 行上限之外。
_CALLSIGN_RE = re.compile(r"^[^\s\x00-\x1f\x7f:]{1,16}$")


def _valid_callsign(callsign: str) -> bool:
    # 白名单本意是对端可控字符串进 roster JSON 的护栏。2026-12-02 真机发现
    # 本服务器允许中文呼号（"CSN康神开播"），旧版 ^[A-Za-z0-9_-]{1,16}$ 把
    # 整名玩家挡在 roster 外——对端在两个方向都看不到他。JSON 转义本身无
    # 注入风险，真正的硬限制是两端 C 侧 Player.callsign[24]（snprintf 23
    # 字节截断）：超限呼号在插件端会截成乱码，故按 UTF-8 字节数卡 23。
    # 冒号仍拒绝（FSD 行协议分隔符），空白与控制字符拒绝（日志/行安全）。
    return (bool(_CALLSIGN_RE.match(callsign or ""))
            and len((callsign or "").encode("utf-8")) <= 23)


def _near_null_coords(lat: float, lon: float) -> bool:
    """接近 0,0 的默认坐标（不是真实机场）。"""
    return (not math.isfinite(lat) or not math.isfinite(lon)
            or (abs(lat) <= ROSTER_GHOST_DEG
                and abs(lon) <= ROSTER_GHOST_DEG))


def _clean_family(raw: str) -> str:
    """机型族/CSL 包名：只留字母数字，最长 8（对端可控，必须截断）。"""
    s = "".join(ch for ch in (raw or "").upper() if ch.isalnum())
    return s[:8]


def _clean_text(raw: str, limit: int = 64) -> str:
    """对端可控的自由文本（真实姓名等）：去控制字符、截断。"""
    s = "".join(ch for ch in (raw or "")
                if ch.isprintable() and ch not in "\r\n\t").strip()
    return s[:limit]


def _clean_plan_aircraft(raw: str) -> str:
    """清洗飞行计划机型字段：去尾流后缀（A350/H → A350）、去空白/非法字符、
    大写，仅保留字母数字与连字符，限 2~6 字符。"""
    acc = []
    for ch in (raw or "").upper():
        if ch == "/":
            break            # /H /M /L 尾流类别直接截断
        if ch.isalnum() or ch == "-":
            acc.append(ch)
    s = "".join(acc)
    if 2 <= len(s) <= 6:
        return s
    return ""


class NetworkModel:
    def __init__(self, xconnect: XConnectClient | None = None) -> None:
        self._gate = threading.Lock()
        self._atc: dict[str, AtcPositionData] = {}
        self._players: dict[str, PlayerTrack] = {}
        self._atc_last_seen: dict[str, float] = {}
        self._pl_last_seen: dict[str, float] = {}
        self._pl_first_seen: dict[str, float] = {}  # 玩家首次出现（在线时长）
        self._model_req_at: dict[str, float] = {}   # 远程机型 PIR 请求节流
        self._parts_req_at: dict[str, float] = {}   # 远端全量 ACC 请求节流
        # $ER 文案去重表（同文案 20s 内只显示一次）。曾经漏初始化：任何一次
        # 服务器错误都会抛 `'NetworkModel' object has no attribute '_err_dedupe'`，
        # 把真正的错误文案吞掉（2026-11-30 日志 15:49:54 实测）。
        self._err_dedupe: dict[str, float] = {}

        self.fsd: Optional[FsdSession] = None
        # 插件客户端可注入共享实例（应用级监听插件上线，生命周期由调用方管理）
        self._owns_xconnect = xconnect is None
        self.xconnect: XConnectClient = (
            xconnect if xconnect is not None else XConnectClient())

        self.my_callsign = ""
        self.my_cid = ""
        self.aircraft_icao = "A320"
        # 用户在设置里手填的机型（机型库候选）：非空时连线后插件上报的
        # 机型不再覆盖它，清空即恢复自动识别。与 registration_manual 对称。
        self.aircraft_manual = ""
        # 上次因机模缺 ICAO 而推断出的机型。仅用于抑制重复日志
        # （推断每帧都会跑，但同一机型只打印一次）。
        self._last_guessed_icao = ""
        self._ghost_frame_logged = False   # 断线无效帧只提示一次（见帧门控）
        self._roster_ghost_logged = False  # 远端 roster 幽灵位置包同理
        self._roster_dirty = False         # 桥未连时收到过 roster 变更
        self._last_roster_resync_at = 0.0  # 重连立即推送的去重时间戳
        self._sim_aircraft_name = ""     # 最近一帧的机模名（机型反查用）
        self.identity: AircraftIdentity = AircraftIdentity()
        self._identity_key: tuple | None = None   # 输入指纹（跳过重复解析）
        self.airline_icao = ""
        self.livery_icao = ""
        # 注册号（尾号）四级来源，见 registration.py：
        #   手动填写 > 模拟器（尾号/涂装目录）> 同机型上次值 > 空（不伪造）
        self.registration_manual = ""        # 用户在飞行计划里手填
        self.registration_cache: dict[str, str] = {}   # 机型 ICAO → 上次自动值
        self.registration = ""               # 生效尾号（随 #SB PI 广播）
        self.registration_source = ""        # manual / tailnum / livery / cache
        self.engine_count = 0                # 发动机数量（随 PI 的 ENGINES= 广播）
        self._sim_reg = ""                   # 最近一帧模拟器上报的尾号
        self._sim_reg_src = ""               # 该值的来源（tailnum / livery）
        self._sim_reg_icao = ""              # 该值对应的机型（换机后不复用）
        self._sim_platform = ""              # 模拟器平台：xp11/xp12/msfs2020/msfs2024
        # 尾号变化回调：(呼号级别) (reg, src, icao) → 应用层持久化 + 刷新界面
        self.on_registration_resolved: Optional[Callable[[str, str, str], None]] = None

        self.on_log: Optional[Callable[[str], None]] = None
        self.on_roster_changed: Optional[Callable[[], None]] = None
        self.on_local_flight_data: Optional[Callable[[FlightData], None]] = None
        self.on_text_received: Optional[Callable[[str, str], None]] = None
        self.on_metar_received: Optional[Callable[[str], None]] = None
        self.on_fsd_unexpected_disconnect: Optional[Callable[[], None]] = None
        self.on_fsd_error: Optional[Callable[[str], None]] = None
        self.on_xconnect_connected: Optional[Callable[[], None]] = None
        self.on_xconnect_disconnected: Optional[Callable[[], None]] = None
        self.on_plugin_message: Optional[Callable[[dict], None]] = None
        self.on_csl_status: Optional[Callable[[dict], None]] = None
        self.on_fsd_state_changed: Optional[Callable[[str], None]] = None

        self._stop = threading.Event()
        # 本模型实例的推送来源标识：随每条 OPD 下发，插件据此认主。
        # 多生产者（孤儿模型、双开客户端）时插件只会采纳其中一个来源。
        self._session_id = uuid.uuid4().hex[:12]
        self._gc_thread = threading.Thread(
            target=self._gc_loop, name="netmodel-gc", daemon=True)
        self._gc_thread.start()
        self._push_thread = threading.Thread(
            target=self._push_loop, name="netmodel-push", daemon=True)
        self._push_thread.start()

        self.xconnect.on_flight_data = self._on_xconnect_flight_data
        self.xconnect.on_connected = self._on_xconnect_connected
        self.xconnect.on_disconnected = self._on_xconnect_disconnected
        self.xconnect.on_message = self._on_plugin_message
        self.xconnect.on_csl_status = self._on_csl_status
        self.xconnect.on_log = self._log

    # ---------- 生命周期 ----------

    def start_xconnect(self, host: str | None = None, port: int | None = None,
                       mconnect_port: int | None = None) -> None:
        if host:
            self.xconnect.host = host
        if mconnect_port:
            self.xconnect._mconnect_port = int(mconnect_port)
        if port:
            # port setter 按当前 _mconnect_port 重建候选列表（XConnect+MConnect）
            self.xconnect.port = port
        self.xconnect.start()

    def _bridge_tag(self) -> str:
        """当前桥的日志标签，带平台：`[xconnect/xp12]`、`[mconnect/msfs2020]`。

        平台从桥的 flight_data `sim` 字段来（XConnect 送 xp11/xp12，
        MConnect 送 msfs2020/msfs2024）。现场问题一大半是"他跑的是哪个版本"，
        日志不写清楚就得逐条问。
        """
        kind = getattr(self.xconnect, "bridge_kind", "")
        kind = "mconnect" if kind == "mconnect" else "xconnect"
        plat = getattr(self, "_sim_platform", "")
        return f"[{kind}/{plat}]" if plat else f"[{kind}]"

    def _on_xconnect_connected(self) -> None:
        self._log(f"{self._bridge_tag()} 数据通道就绪")
        # MConnect 重连时会 players_remove_all() 清空场景里的 AI；桥重连后
        # 必须立刻把完整 roster 重推，否则要等 1Hz tick，用户看到 1~3s
        # 空场景。XConnect 侧同样受益，报文格式不变（Send:OPD:FSD9）。
        self.push_roster()
        self._roster_dirty = False
        if self.on_xconnect_connected:
            self.on_xconnect_connected()

    def _on_plugin_message(self, doc: dict) -> None:
        """插件原始报文透传（供调试模式显示）。"""
        if self.on_plugin_message:
            self.on_plugin_message(doc)

    def _on_csl_status(self, doc: dict) -> None:
        """CSL 加载状态透传。"""
        if self.on_csl_status:
            self.on_csl_status(doc)

    def _on_xconnect_disconnected(self) -> None:
        self._log(f"{self._bridge_tag()} 未发现模拟机")
        if self.fsd is not None:
            # 数据源断开：停位置上报。否则客户端会拿着最后一次已知位置
            # 继续每 5s 广播 —— 对端永远能看到一架停在原地的"僵尸飞机"
            #（本机自己也当过这种僵尸的源头而不自知）。
            try:
                self.fsd.clear_fix()
            except Exception:
                pass
        if self.on_xconnect_disconnected:
            self.on_xconnect_disconnected()
        # 插件离线（X-Plane 关闭）→ 自动断开 FSD 连接
        if self.fsd is not None and self.fsd.state != STATE_DISCONNECTED:
            self._log("[fsd] 插件离线，自动断开 FSD 连接")
            threading.Thread(target=self._auto_disconnect_fsd,
                             daemon=True).start()

    def _auto_disconnect_fsd(self) -> None:
        # 桥（插件）断开也是意外断链，不是用户主动断开：保留 roster。
        self.stop_fsd(clear_roster=False)
        if self.on_fsd_unexpected_disconnect:
            self.on_fsd_unexpected_disconnect()

    def start_fsd(self, host: str, port: int, callsign: str, cid: str,
                  password: str, real_name: str, sim_type: int, *,
                  keep_roster: bool = False) -> None:
        """建立 FSD 会话。keep_roster=True 用于**意外断线后的重连**：
        只拆旧 socket，不清 roster（对端在线玩家的位置/机型继续有效，
        3s 内就能推给插件重建 AI）；用户主动连接/断开仍走 _clear_roster。
        """
        if keep_roster:
            self._detach_fsd()
        else:
            self.stop_fsd()
        self.my_callsign = callsign
        self.my_cid = cid

        session = FsdSession(host, port, callsign, cid, password,
                             real_name, sim_type)
        # 机型/航司/涂装/发动机数统一由 report_identity 解析：
        # 四个字段要么都有出处，要么明确知道缺哪个（不再各自为政地漏字段）。
        self.refresh_identity()
        ident = self.identity
        session.aircraft_icao = ident.equipment or self.aircraft_icao
        session.airline_icao = ident.airline
        session.livery_icao = ""
        session.registration = self.registration
        session.engines = ident.engines
        # 重置发动机数缓存：让插件首帧数据必然触发一次 PI 重发。
        # _on_xconnect_flight_data 里靠 "eng != self.engine_count" 判定变化，
        # 若这里保留上次会话的值（2），首帧 2 == 2 不成立 → ENGINES= 永远不发，
        # 服务器侧 aircraft.engines 就一直是 null。归零后首帧必然是 0→2 变化。
        # 注意 session.engines 保留档案兜底值：PI 首包就必须带 ENGINES。
        self.engine_count = 0
        session.on_log = self._log
        session.on_position_packet = self._on_fsd_packet
        session.on_plane_info_requested = self._on_plane_info_requested
        session.on_plane_info_received = self._on_plane_info_received
        session.on_flight_plan_received = self._on_flight_plan_received
        session.on_aircraft_config_received = self._on_aircraft_config_received
        session.on_simdata_received = self._on_simdata_received
        session.on_text_received = lambda f, m: self.on_text_received and \
            self.on_text_received(f, m)
        session.on_metar_received = lambda m: self.on_metar_received and \
            self.on_metar_received(m)
        session.on_socket_down_event = self._on_fsd_socket_down
        session.on_state_changed = self._on_fsd_state_change
        # 登录完成即刻重推 roster（不等 1Hz tick）：断线 1~30s 再连时
        # 插件侧 AI 必须在 3s 内拿到完整名单与最新位置。
        session.on_online = self._resync_roster_on_online
        session.on_error_text = self._on_fsd_error_text

        self.fsd = session
        session.connect()
        session.start_reporting()

    def _detach_fsd(self) -> None:
        """只拆 FSD 会话，不动 roster（意外断线/重连路径）。"""
        if self.fsd is not None:
            session, self.fsd = self.fsd, None
            session.on_position_packet = None
            session.on_plane_info_requested = None
            session.on_plane_info_received = None
            session.on_simdata_received = None
            session.on_socket_down_event = None
            session.on_online = None
            session.disconnect()

    def stop_fsd(self, clear_roster: bool = True) -> None:
        """用户主动断开。clear_roster=False 供意外断连回调使用：
        保持 roster，让对端在线的飞机留在场景里，重连后立即可用；
        对端真离线仍由 PLAYER_TIMEOUT/ATC_TIMEOUT 自然清理。"""
        self._detach_fsd()
        if clear_roster:
            self._clear_roster()

    def close(self) -> None:
        """让这个模型退休：停后台线程并卸掉 FSD，**不再推 roster**。

        与 shutdown() 的分工：
          * shutdown() 是"用户主动断开"的完整收尾（清 roster 并推一次空名单，
            让场景立刻清空）；
          * close() 是"这个模型对象不再代表当前会话"——线程必须停，否则
            `netmodel-push` 会永远每秒推一次 roster。历史上 webapp 的
            disconnect()/退出飞行只调了 stop_fsd() 就丢引用，孤儿模型的
            推送线程继续用**共享的** XConnectClient 每秒发空名单，
            插件侧表现就是 `players updated (n=N)` 与 `(n=0)` 每秒交替震荡
            （2026-12-02 现场日志 + 最小复现均确认）。

        这里**不**清 roster、**不**额外推空名单：退场路径自己决定要不要清
        （webapp 的断开是 stop_fsd() → 清；意外断线保留 roster 以便重连复用）。
        """
        self._stop.set()
        current = threading.current_thread()
        for th in (self._push_thread, self._gc_thread):
            if th.is_alive() and th is not current:
                th.join(timeout=1.5)
        if self.fsd is not None:
            self._detach_fsd()

    def shutdown(self) -> None:
        # 先停推送线程再清 roster：否则 stop_fsd() 推出的那条空名单之后，
        # 已进入 sleep 的推送线程还会再补一帧。
        self._stop.set()
        self.stop_fsd()
        current = threading.current_thread()
        for th in (self._push_thread, self._gc_thread):
            if th.is_alive() and th is not current:
                th.join(timeout=1.5)
        if self._owns_xconnect:
            self.xconnect.stop()

    def _on_fsd_socket_down(self) -> None:
        # ⚠️ 断线**不清 roster**。旧实现 _clear_roster() 会把整个场景的
        # 远端飞机瞬间清空：FSD 自动重连只要 1~5s，但 roster 清空 → 插件
        # roster_miss 3 帧删对象 → 重连后重建（机型目录匹配 + 出生沉降），
        # 观感就是"飞机消失了，重连才回来"。实测 CHH7956 落地正好赶上
        # 断线 → 落地即消失。断线期间位置包本来就不会更新，roster 保持
        # 原样 = 飞机原地保持（对端真离线时由 PLAYER_TIMEOUT/ATC_TIMEOUT
        # 自然超时清理，语义不变）。用户主动 stop_fsd 仍走 _clear_roster。
        if self.fsd is not None:
            if self.on_fsd_unexpected_disconnect:
                self.on_fsd_unexpected_disconnect()

    def _on_fsd_state_change(self, state: str) -> None:
        # 刚变为 ONLINE：主动补发一次完整 PI（机型/航司/尾号/发动机数）。
        # 必须主动发 —— _on_xconnect_flight_data 里只在"值变化"时才发 PI
        # （changed 判定）。若连上时 engine_count 已经是最终值（插件早就在推送、
        # 或复用上次状态），变化永远不会发生 → 服务器侧 aircraft.engines 恒为
        # null。实测就是这么漏的：登录后 aircraft.engines 一直是 null。
        if state == STATE_ONLINE:
            fsd = self.fsd
            if fsd is not None:
                self.refresh_identity()   # 首包就带全 equipment/livery/engines
                fsd.send_aircraft_info()
                # PI 只给 equipment/airline/livery；engines 只能靠全量 ACC
                # 的 config.aircraft.engines。此处必须显式补发，否则要等
                # 60s 周期重播，站点 engines 在这段时间恒 null。
                fsd.send_full_aircraft_config()
            self._resync_roster_on_online()
        if self.on_fsd_state_changed is not None:
            self.on_fsd_state_changed(state)

    def _resync_roster_on_online(self) -> None:
        """FSD 登录完成 → 立即把完整 roster 推给插件（不等 1Hz tick）。

        断线 1~30s 期间 roster 被刻意保留（见 _on_fsd_socket_down），
        但位置/机型请求节流表还在；重连首帧必须先清节流再推全量，
        否则 PIR/ACC 请求要等 30s，AI 只能用旧机型/旧位置建出来。
        0.5s 内去重：session.on_online 与 STATE_ONLINE 都会调到这里。
        """
        now = time.monotonic()
        if now - getattr(self, "_last_roster_resync_at", 0.0) < 0.5:
            return
        self._last_roster_resync_at = now
        with self._gate:
            self._model_req_at.clear()
            self._parts_req_at.clear()
        self.push_roster()

    def _on_fsd_error_text(self, text: str) -> None:
        """服务器 $ER 提示（非致命错误不断链，仅显示；同文案 20s 内去重防刷屏）。"""
        now = time.monotonic()
        if now - self._err_dedupe.get(text, 0.0) >= 20.0:
            self._err_dedupe[text] = now
            self._log(f"[fsd] {text}")
        if self.on_fsd_error is not None:
            self.on_fsd_error(text)

    # ---------- 上报身份 ----------

    def refresh_identity(self) -> AircraftIdentity:
        """重算并落地 equipment/airline/livery/engines（幂等，可随时调用）。

        四个字段在站点上分属两条通道（PI / ACC），过去由几个调用点各自维护，
        任何一个分支漏更新就表现为"某字段 null"。这里收敛成单一出口：

        * `equipment`：手填机型 → 桥上报（规范化）→ 机模名反查
        * `airline`：配置/界面 → 呼号前三字
        * `livery`：swift 机型库 `A<id>`（+ 尾号）
        * `engines`：桥实测 → 机型库台数

        每帧都会调用它，所以先用输入指纹挡掉重复计算：机型库反查是线性扫描
        （~1 万条），20~50Hz 直接跑会白烧 CPU。
        """
        # 每次重算都给出"身份是否真的变了"——调用方靠它决定是否重发 PI。
        # 旧实现把这个信息只用于打日志，airline/livery 由兜底推导变化时
        # 不重发，站点要等 60s 周期补发才更新（期间显示 null/旧值）。
        self._identity_changed = False
        key = (self.aircraft_icao, self._sim_aircraft_name, self.airline_icao,
               self.registration, self.engine_count, self.aircraft_manual,
               self.my_callsign)
        if key == getattr(self, "_identity_key", None):
            return self.identity
        ident = resolve_identity(
            icao=self.aircraft_icao,
            name=self._sim_aircraft_name,
            airline=self.airline_icao,
            registration=self.registration,
            measured_engines=self.engine_count,
            manual_icao=self.aircraft_manual,
            callsign=self.my_callsign,
        )
        changed = ident != self.identity
        self.identity = ident
        self._identity_key = key
        self._identity_changed = changed
        if ident.equipment:
            self.aircraft_icao = ident.equipment
        if ident.airline:
            self.airline_icao = ident.airline
        fsd = self.fsd
        if fsd is not None:
            fsd.aircraft_icao = self.aircraft_icao
            # LIVERY 也显式写回：session._effective_livery() 优先用它，
            # 保证 PI 里的 A<id> 与身份解析结果同步（严格服务器按 A<id>
            # 反查机型，任何不同步都会让整条 PI 的 aircraft 段被丢弃）。
            fsd.livery_icao = ident.livery
            # 机模名与桥实测台数必须透传给 session：_ensure_engines() 的
            # 四级兜底要用它们，否则库外 designator 拿不到台数 → engines
            # 恒 null（与 resolve_identity 的水平不一致）。
            fsd.aircraft_name = self._sim_aircraft_name
            fsd.measured_engines = self.engine_count
            fsd.airline_icao = self.airline_icao
            fsd.registration = self.registration
            # 无条件写回（含 0）：引擎数为 0 表示"未知"，让 session 的
            # _ensure_engines() 当场兜底，而不是沿用上一机型的错误台数。
            fsd.engines = ident.engines
        if changed:
            self._log(ident.audit())
        return ident

    def _clear_roster(self) -> None:
        with self._gate:
            self._atc.clear()
            self._players.clear()
            self._atc_last_seen.clear()
            self._pl_last_seen.clear()
            # 首见时间/机型请求节流表也必须清：否则同名呼号重连后
            # "在线时长"会从上次的起点继续算，"30s 内不重复请求"也会误抑制
            self._pl_first_seen.clear()
            self._model_req_at.clear()
            self._parts_req_at.clear()
        _parts_log_at.clear()
        if self.on_roster_changed:
            self.on_roster_changed()
        self.push_roster()  # 立即通知插件清空场景

    def _notify_roster_changed(self, immediate: bool = False) -> None:
        """roster 结构变化：通知界面，并可选立即推一次 OPD。

        位置/姿态的 20~50Hz 更新不在这里推（1Hz `_push_loop` 足够，避免
        每包序列化整份名单）。只有「新玩家 / 位置首次有效 / 机型首次到达 /
        玩家离开」这类结构变化才立即推，保证进港机组不必等下一 tick，
        更不必重连 FSD。桥未连时 push_roster 自己记 dirty，重连补发。
        """
        if self.on_roster_changed:
            self.on_roster_changed()
        if immediate:
            try:
                self.push_roster()
            except Exception as exc:
                self._log(f"{self._bridge_tag()} roster 即时推送失败: {exc}")

    # ---------- FSD 包处理 ----------

    def _on_fsd_packet(self, p: ParsedPacket) -> None:
        changed = False
        roster_structure_changed = False

        if p.kind == "%":
            atc = try_get_atc_position(p)
            if atc is not None and _valid_callsign(atc.callsign):
                with self._gate:
                    if atc.callsign not in self._atc:
                        roster_structure_changed = True
                    self._atc[atc.callsign] = atc
                    self._atc_last_seen[atc.callsign] = time.monotonic()
                changed = True

        elif p.kind in ("@", "^", "#SL", "#ST") or (
                p.kind == "#SB" and p.type == "VI"):
            pp = try_get_pilot_position(p)
            # 呼号白名单：对端可控字符串会进 roster JSON，超长/怪字符会把
            # 插件的整份 roster 顶出 64 KB 行上限（所有人的交通显示一起挂）
            if pp is not None and pp.callsign != self.my_callsign \
                    and _valid_callsign(pp.callsign):
                with self._gate:
                    tr = self._players.get(pp.callsign)
                    # 幽灵帧门：重连后服务器/对端会重播"坐标≈0 + 机型尾号空"
                    # 的默认帧。旧实现直接建 PlayerTrack 并推给插件，MConnect
                    # 据此把 AI 摆到几内亚湾；已有身份的机组保留旧位置，不覆盖。
                    if _near_null_coords(pp.lat, pp.lon):
                        if not self._roster_ghost_logged:
                            self._log("[fsd] 忽略 roster 幽灵位置包（坐标≈0）")
                            self._roster_ghost_logged = True
                        # 已知身份的机组仍算"在线"：只保活，不覆盖位置。
                        if tr is not None:
                            self._pl_last_seen[pp.callsign] = time.monotonic()
                    else:
                        self._roster_ghost_logged = False
                        if tr is None:
                            tr = PlayerTrack(callsign=pp.callsign)
                        had_pos = tr.has_pos
                        # @ 与 #SB VI 携带地速；^/#SL/#ST 只有位置/姿态，保留上次值
                        overwrite_gs = p.kind in ("@", "#SB")
                        _update_from_pbh(tr, pp, overwrite_gs=overwrite_gs)
                        self._players[pp.callsign] = tr
                        self._pl_last_seen[pp.callsign] = time.monotonic()
                        # 新玩家或"位置从无效→有效"：立即推 OPD。进港机组
                        # 首包常只有位置没有机型，随后 PI 才到；两次都必须
                        # 立即让插件建/重建，否则只能等 1Hz tick 甚至重连。
                        if not had_pos:
                            roster_structure_changed = True
                        if not tr.model_requested:
                            tr.model_requested = True
                            fsd = self.fsd
                            if fsd is not None:
                                threading.Thread(
                                    target=fsd.send_plane_info_request,
                                    args=(pp.callsign,), daemon=True).start()
                        changed = True

        elif p.kind == "#DP":
            with self._gate:
                removed = self._players.pop(p.from_, None) is not None
                self._pl_last_seen.pop(p.from_, None)
                self._pl_first_seen.pop(p.from_, None)
            changed = True
            if removed:
                roster_structure_changed = True

        elif p.kind == "#DA":
            with self._gate:
                removed = self._atc.pop(p.from_, None) is not None
                self._atc_last_seen.pop(p.from_, None)
            changed = True
            if removed:
                roster_structure_changed = True

        elif p.kind == "#AP":
            # #AP<呼号>:SERVER:<cid>:<pw>:<rating>:<rev>:<sim>:<真实姓名>
            # 部分服务器会把其他飞行员登录广播过来，可借此拿到"机长"姓名。
            if p.flds and p.from_ != self.my_callsign and _valid_callsign(p.from_):
                # 姓名也是对端可控：截断并去控制字符，避免长串污染界面/日志
                real = _clean_text(p.flds[4] if len(p.flds) > 4 else "", 64)
                with self._gate:
                    tr = self._players.get(p.from_)
                    if tr is None:
                        tr = PlayerTrack(callsign=p.from_)
                        self._players[p.from_] = tr
                        self._pl_first_seen[p.from_] = time.monotonic()
                        changed = True
                        roster_structure_changed = True
                    if real:
                        tr.real_name = real
                    self._pl_last_seen[p.from_] = time.monotonic()

        elif p.kind == "#AA":
            with self._gate:
                self._atc_last_seen[p.from_] = time.monotonic()

        elif p.kind == "$!!":
            reason = ":".join(p.flds)
            self._log(f"[fsd] killed by admin: {reason}")

        if changed:
            self._notify_roster_changed(immediate=roster_structure_changed)

    # ---------- 机型信息 ----------

    def _on_plane_info_requested(self, from_callsign: str, req_type: str) -> None:
        fsd = self.fsd
        if fsd is None:
            return
        if req_type == "FSIPIR":
            fsd.send_plane_info_fsi(from_callsign)
        else:
            fsd.send_plane_info(from_callsign)
        self._log(f"[fsd] plane info request from {from_callsign} ({req_type}) -> answered")

    def _on_plane_info_received(self, from_callsign: str, resp_type: str,
                                fields: list[str], raw: str) -> None:
        if not _valid_callsign(from_callsign):
            return          # 伪造呼号的 PI 直接忽略（不建表、不进 roster）
        equipment = ""
        family = ""
        airline = ""
        livery = ""
        liv_raw = ""
        registration = ""
        try:
            if resp_type == "PI" and fields:
                # Fields=[GEN, EQUIPMENT=A320, AIRLINE=CCA, LIVERY=CCA, ...]
                if fields[0].strip().upper() == "X":
                    return          # 旧版 PI 格式（swift 亦直接忽略）
                for kv in fields:
                    if "=" not in kv:
                        continue
                    key, _, val = kv.partition("=")
                    key = key.strip().upper()
                    val = val.strip()
                    if key == "EQUIPMENT":
                        equipment = _clean_plan_aircraft(val)
                    elif key == "AIRLINE":
                        airline = _norm_airline_code(val)
                    elif key == "LIVERY":
                        # 本客户端发的是尾号（B-1234），swift 发的是航司码或
                        # 内部映射 ID（swift_a9742），留到循环后统一判定
                        liv_raw = val
                    elif key == "REG":
                        # 本客户端扩展键：明确声明是尾号，优先于 LIVERY 猜测
                        registration = _norm_registration(val)
                    elif key == "CSL":
                        family = _clean_family(val)
            elif resp_type == "FSIPI" and len(fields) >= 3:
                # Fields=[0, airline, aircraft, ..., model串]
                airline = _norm_airline_code(fields[1])
                equipment = _clean_plan_aircraft(fields[2])
                if len(fields) > 3:
                    # 末位是 FSInn 的描述串（"DLH A359 B-1234"）：其中的尾号
                    # 可当注册号，整串是单个 3~5 位机型/包名时才当 CSL 包提示
                    model = fields[-1].strip().upper()
                    if model:
                        if " " not in model and 3 <= len(model) <= 5 \
                                and model.isalnum():
                            family = _clean_family(model)
                        else:
                            for tok in model.replace("/", " ").split():
                                if _looks_like_registration(tok):
                                    registration = _norm_registration(tok)
                                    break
        except Exception as exc:
            self._log(f"[fsd] plane info parse error from {from_callsign}: {exc}")

        # LIVERY 的语义判定：先看 REG= 是否已给出；否则按形状判断——含数字的
        # 长串（B-1234 / N829PL）当尾号，纯字母短码（DLH/CCA）当涂装码
        if not registration and liv_raw and _looks_like_registration(liv_raw):
            registration = _norm_registration(liv_raw)
            liv_raw = ""
        if liv_raw:
            livery = _norm_airline_code(liv_raw)

        if not equipment and not airline and not registration:
            return
        identity_changed = False
        with self._gate:
            tr = self._players.get(from_callsign)
            if tr is not None:
                before = (tr.aircraft, tr.airline, tr.registration, tr.family)
                if equipment:
                    tr.aircraft = equipment
                if family:
                    tr.family = family
                if airline:
                    tr.airline = airline
                if livery:
                    tr.livery = livery
                if registration:
                    tr.registration = registration
                tr.info_answered = True
                self._pl_last_seen[from_callsign] = time.monotonic()
                identity_changed = before != (
                    tr.aircraft, tr.airline, tr.registration, tr.family)
        self._log(f"[fsd] plane info from {from_callsign}: {equipment or '-'} "
                  f"({family or '-'}, {airline or '-'}, livery={livery or '-'}, "
                  f"reg={registration or '-'})")
        # 机型首次到达 / 航司尾号变化：MConnect 侧可能已按"无机型"失败退避，
        # 必须立即重推一份带身份的 OPD，清掉它的重试退避。
        if identity_changed:
            self._notify_roster_changed(immediate=True)

    def _on_aircraft_config_received(self, sender: str, config: dict) -> None:
        """远端机模配置（$CQ:@94836:ACC）：合并部件，供 CSL 渲染灯光/襟翼等。

        插件之前把远端灯光硬编码成全亮（因为收不到遥测），现在把对方 ACC 里的
        lights / flaps_pct / gear_down / spoilers_out 合并后随 roster 下发。

        ⚠️ 这是**对端可控数据**：合并后必须过 canonical 归一化
        （`AircraftParts`）——只保留已知字段、灯白名单、1..8 发、数值夹取。
        否则任一玩家都能往 `parts` 里塞任意键/超长字符串，随 roster 下发时
        撑爆插件的 64 KB 行上限 → 整份 roster 被丢弃，所有人的交通显示全灭。
        """
        if not sender or not isinstance(config, dict):
            return
        full = bool(config.get("is_full_data"))
        data = {k: v for k, v in config.items() if k != "is_full_data"}
        with self._gate:
            tr = self._players.get(sender)
            if tr is None:
                return          # 尚未收到过位置：不创建"幽灵"玩家
            if full:
                tr.parts = data
            else:
                _merge_parts(tr.parts, data)
            try:
                # ⚠️ 能收到 ACC 就说明对端发了**真实部件**，必须标
                # `fsd_parts`——ACC 报文里本就没有 parts_source 键，沿用
                # "缺键=guessed" 的旧逻辑会把真实部件标成 guessed，插件
                # 侧据此全 0 写入（灯全灭/引擎熄火/襟翼 0）。
                canon = AircraftParts.from_raw(
                    tr.parts, source=SOURCE_FSD).to_incremental_json()
                canon.pop("is_full_data", None)
                canon["parts_source"] = SOURCE_FSD
                tr.parts = canon
            except Exception:
                tr.parts = {}
            self._pl_last_seen[sender] = time.monotonic()

    def _on_simdata_received(self, sd: SimData) -> None:
        """Euroscope SIMDATA 流（§12.2）：远端位置/姿态/灯光/起落架 + 机型涂装。

        与 PI 的分工：PI 是机型识别主链路，且本客户端把注册号放在 PI LIVERY
        里 —— SIMDATA 的 model/livery 只在对应字段为空时**补位**，不覆盖已有
        识别结果（否则会把 PI 推导出的注册号冲掉）。
        灯光/起落架是真实遥测，经 AircraftParts 归一化后**增量合并**进 parts
        （保留此前 ACC 可能已给出的襟翼/扰流板/引擎），并标 parts_source=fsd。
        """
        if sd is None or not _valid_callsign(sd.callsign) \
                or sd.callsign == self.my_callsign:
            return
        changed = False
        roster_structure_changed = False
        with self._gate:
            # 幽灵帧门：坐标≈0 的默认帧只保活，不建新玩家（与位置包同策略）
            if _near_null_coords(sd.lat, sd.lon):
                if sd.callsign in self._players:
                    self._pl_last_seen[sd.callsign] = time.monotonic()
                return
            tr = self._players.get(sd.callsign)
            had_pos = tr.has_pos if tr is not None else False
            if tr is None:
                tr = PlayerTrack(callsign=sd.callsign)
            tr.lat = sd.lat
            tr.lon = sd.lon
            tr.has_pos = True
            tr.alt_ft = sd.alt_ft
            tr.gs_kt = sd.gs_kt
            tr.heading = sd.heading
            tr.bank = sd.bank
            tr.pitch = sd.pitch
            tr.on_ground = sd.on_ground
            self._players[sd.callsign] = tr
            self._pl_last_seen[sd.callsign] = time.monotonic()
            # 部件：灯光位标志 → canonical 灯键；gear% 非零即放下（swift
            # setGearDown(m_gearPercent) 同语义），经归一化再合并。
            try:
                inc = AircraftParts.from_raw(
                    {"lights": simdata_lights(sd.lights_flags),
                     "gear_down": sd.gear_pct > 0.0,
                     "on_ground": sd.on_ground},
                    source=SOURCE_FSD).to_incremental_json()
                inc.pop("is_full_data", None)
                _merge_parts(tr.parts, inc)
                tr.parts["parts_source"] = SOURCE_FSD
            except Exception:
                pass
            # 身份补位：只填空字段，PI（含注册号）优先
            if not tr.aircraft and sd.model:
                tr.aircraft = _clean_text(sd.model, 16)
            if not tr.livery and sd.livery:
                tr.livery = _clean_text(sd.livery, 32)
            if not had_pos:
                roster_structure_changed = True
            changed = True
        if changed:
            self._notify_roster_changed(immediate=roster_structure_changed)

    def _on_flight_plan_received(self, from_callsign: str, fp_type: str,
                                 flds: list[str], raw: str) -> None:
        """远程客户端飞行计划（$FP，服务器转发）。

        仅当 PI/PIR 未给出机型（aircraft 为空）时使用计划中的 aircraft 字段做
        CSL 匹配；已有 PI 结果则保留（PI 带涂装、更准确）。"""
        if not _valid_callsign(from_callsign):
            return
        try:
            aircraft = _clean_plan_aircraft((flds[0] or "").strip().upper())
            dep = (flds[2] or "").strip().upper() if len(flds) > 2 else ""
            dest = (flds[6] or "").strip().upper() if len(flds) > 6 else ""
        except (IndexError, AttributeError):
            return
        with self._gate:
            tr = self._players.get(from_callsign)
            if tr is None:
                return
            if tr.aircraft:
                return  # 已有机型信息（PIR 应答/PI），不覆盖
            tr.aircraft = aircraft
            self._pl_last_seen[from_callsign] = time.monotonic()
        self._log(f"[fsd] flight plan from {from_callsign}: "
                  f"{dep or '?'}->{dest or '?'} ({aircraft or '-'})")
        if aircraft:
            self._notify_roster_changed(immediate=True)

    # ---------- 后台循环 ----------

    def _gc_loop(self) -> None:
        # 用 Event.wait 而不是 sleep：close() 置位 _stop 时线程能立刻退出，
        # 不用等满 5s（否则 close() 的 join 超时，线程残活）。
        while not self._stop.wait(5.0):
            changed = False
            now = time.monotonic()
            with self._gate:
                for cs in list(self._atc_last_seen):
                    if now - self._atc_last_seen[cs] > ATC_TIMEOUT:
                        self._atc.pop(cs, None)
                        self._atc_last_seen.pop(cs, None)
                        changed = True
                for cs in list(self._pl_last_seen):
                    if now - self._pl_last_seen[cs] > PLAYER_TIMEOUT:
                        self._players.pop(cs, None)
                        self._pl_last_seen.pop(cs, None)
                        self._pl_first_seen.pop(cs, None)
                        changed = True
            if changed:
                # 清理超时玩家属于结构变化：立即推空位，别让模型多挂 1s。
                self._notify_roster_changed(immediate=True)

    # ---------- roster 推送（→ 插件渲染 CSL） ----------

    def _push_loop(self) -> None:
        while not self._stop.wait(ROSTER_PUSH_INTERVAL):
            # 没有 FSD 会话 = 手里没有权威名单，一律不推。
            # 这一条是"多生产者"的根闸：桥客户端是应用级共享实例，只要有
            # 一个模型的线程还活着，它就会每秒往同一个 socket 里塞一帧；
            # 退场路径一旦漏停线程，插件就会收到"空名单/真名单"交替。
            # 断线保留 roster 的路径（keep_roster=True）此时 fsd 为 None，
            # 也不再推旧名单——重连后由 _resync_roster_on_online 立即补一帧。
            if self.fsd is None:
                continue
            try:
                self.push_roster()
            except Exception as exc:
                self._log(f"{self._bridge_tag()} roster 推送失败: {exc}")

    def push_roster(self) -> None:
        if not self.xconnect.connected:
            # 插件还没连上：记脏，桥 _on_xconnect_connected 会补推一次，
            # 不再静默丢掉重连瞬间的完整 roster。
            self._roster_dirty = True
            return
        with self._gate:
            atc_list: list[AtcEntry] = []
            for a in self._atc.values():
                atc_list.append(AtcEntry(
                    callsign=a.callsign,
                    frequency=pk.khz_to_display(a.freq_khz),
                    type=facility_name(a.facility),
                    latitude=a.lat,
                    longitude=a.lon,
                    rating=a.rating,
                ))
            atc_callsigns = {a.callsign.lower() for a in atc_list}

            player_list: list[PlayerEntry] = []
            fsd = self.fsd
            pseen = {}
            for tr in self._players.values():
                pseen.setdefault(tr.callsign.lower(), tr)
            for tr in pseen.values():
                if tr.callsign.lower() in atc_callsigns:
                    continue  # 剔除与管制员同名的条目，防插件双重渲染
                # 统一中间层：机型档案决定引擎数/类型/起落架类别，
                # canonical 部件负责三态解析与兜底；插件不再按单机写死。
                raw_parts = tr.parts if isinstance(tr.parts, dict) else {}
                measured = len(raw_parts.get("engines") or {})
                profile = AircraftProfile.from_designator(
                    tr.aircraft, measured_engines=measured)
                if raw_parts:
                    cp = AircraftParts.from_raw(
                        raw_parts, source=raw_parts.get("parts_source") or SOURCE_GUESS)
                    eff = cp.effective(profile)
                    parts = dict(raw_parts)
                    parts["engines"] = {
                        str(i): ({"on": bool(on),
                                  "rpm_pct": eff["engines_rpm"][i]}
                                 if i in eff["engines_rpm"]
                                 else {"on": bool(on)})
                        for i, on in eff["engines"].items()
                    }
                    if eff["gear_down"] is not None:
                        parts["gear_down"] = eff["gear_down"]
                    # vPilot 3.3.1 起 ACC 携带 static_cg_height（英尺）：
                    # 插件地面钳制用 CG 高度把轮子精确放到地面
                    if eff["static_cg_height_ft"] is not None:
                        parts["static_cg_height"] = eff["static_cg_height_ft"]
                else:
                    parts = {}
                parts["engine_count"] = profile.engines or measured
                parts["engine_type"] = profile.engine_type.value
                parts["gear_type"] = profile.gear
                parts["parts_source"] = (
                    raw_parts.get("parts_source") or
                    (SOURCE_GUESS if raw_parts else "not_set"))
                if parts and (time.monotonic() -
                              _parts_log_at.get(tr.callsign, 0.0)
                              > _PARTS_LOG_INTERVAL):
                    _parts_log_at[tr.callsign] = time.monotonic()
                    self._log(
                        f"[parts] roster {tr.callsign}: "
                        f"{json.dumps(parts, separators=(',', ':'), ensure_ascii=False)}")
                # ACC 的 on_ground 比 PBH 位更可信（部分客户端 PBH 地面位恒 0）
                og = raw_parts.get("on_ground", tr.on_ground)
                player_list.append(PlayerEntry(
                    callsign=tr.callsign,
                    latitude=tr.lat,
                    longitude=tr.lon,
                    altitude=float(tr.alt_ft),
                    pitch=tr.pitch,
                    bank=tr.bank,
                    heading=tr.heading,
                    ground_speed=float(tr.gs_kt),
                    aircraft=tr.aircraft,
                    aircraft_family=tr.family,
                    airline=_derive_airline(tr),
                    registration=tr.registration,
                    on_ground=bool(og),
                    altitude_agl=tr.agl_ft,
                    vx=tr.vx, vy=tr.vy, vz=tr.vz,
                    p_rate=tr.p_rate, q_rate=tr.q_rate, r_rate=tr.r_rate,
                    nose_gear_deg=tr.nose_gear_deg,
                    # 速度带时效：对端可能只在移动时发 `^`，停下来后就不再发。
                    # 过期（>2 s）必须报"未知"，否则插件会拿一条陈旧的速度
                    # 一直外推，飞机在它屏幕上匀速飞走。
                    has_vel=(tr.has_vel and
                             (time.monotonic() - tr.vel_ts) < 2.0),
                    # swift Ref T297：远端位置 fix 的预估时间偏移
                    time_offset_ms=(fsd.time_offset_ms(tr.callsign)
                                    if fsd is not None else 0),
                    parts=parts,
                ))

        self.xconnect.send_atc(atc_list)
        self.xconnect.send_players(self.my_cid, player_list,
                                   session=self._session_id)
        # 机型/涂装未知的玩家：PIR + FSIPIR 双请求（swift / FSInn 两系客户端），
        # 收到 PI/FSIPI 应答后 aircraft/airline 更新，下一轮 roster 携带正确
        # 机型与涂装供插件选 CSL
        self._request_unknown_models()

    def _poll_aircraft_configs(self, items, now: float) -> int:
        """50km 内每架每 2s 请求全量 ACC；50km 外 30s 一次（本轮最多 10 个）。

        近距离全部请求，不做本轮限流（用户要求 50km 内都是 2s）。
        分开成独立方法便于单测；调用方已确认 FSD online。
        """
        fsd = self.fsd
        if fsd is None or fsd.state != STATE_ONLINE:
            return 0
        own_lat = float(getattr(fsd, "_lat", 0.0) or 0.0)
        own_lon = float(getattr(fsd, "_lon", 0.0) or 0.0)
        have_pos = abs(own_lat) > 1e-6 or abs(own_lon) > 1e-6

        near = []
        far = []
        for tr in items:
            if have_pos and _dist_m(own_lat, own_lon,
                                    tr.lat, tr.lon) <= ACC_FULL_NEAR_RADIUS_M:
                near.append(tr)
            else:
                far.append(tr)

        def send(tr) -> None:
            self._parts_req_at[tr.callsign] = now
            try:
                fsd.request_aircraft_config(tr.callsign)
            except Exception:
                pass

        sent = 0
        for tr in near:
            if (now - self._parts_req_at.get(tr.callsign, 0.0)
                    < ACC_FULL_POLL_NEAR_S):
                continue
            send(tr)
            sent += 1

        far_sent = 0
        for tr in far:
            if far_sent >= ACC_FULL_FAR_PER_TICK:
                break
            if (now - self._parts_req_at.get(tr.callsign, 0.0)
                    < ACC_FULL_POLL_FAR_S):
                continue
            send(tr)
            far_sent += 1
            sent += 1
        return sent

    def _request_unknown_models(self, limit: int = 5) -> None:
        """远程玩家机型/涂装识别（FSD 位置包不带机型，需外部补齐）：
        1) #SB ...:PIR → PI:GEN EQUIPMENT/AIRLINE/LIVERY 应答（swift/xPilot 系，
           精确度最高，同时给出涂装）；
        2) #SB ...:FSIPIR → FSIPI 应答（FSInn 系客户端）；
        3) $CQ:...:SERVER:FP:<呼号> → $FP 应答含计划机型（仅机型，无涂装）。
        每目标 30s 节流，每轮最多 limit 个；已收到 PI 应答的不再重复请求
        （即使对方没报涂装，也避免无休止刷请求）。"""
        fsd = self.fsd
        if fsd is None or fsd.state != STATE_ONLINE:
            return
        now = time.monotonic()
        with self._gate:
            items = list(self._players.values())
        self._poll_aircraft_configs(items, now)
        req = 0
        for tr in items:
            if req >= limit:
                break
            if tr.aircraft and tr.info_answered:
                continue
            if now - self._model_req_at.get(tr.callsign, 0.0) < 30.0:
                continue  # 30s 内已请求过，不重复骚扰
            self._model_req_at[tr.callsign] = now
            tr.model_requested = True
            req += 1
            if not tr.aircraft:
                fsd.request_flight_plan(tr.callsign)
            fsd.send_plane_info_request(tr.callsign)
            fsd.send_plane_info_request_fsi(tr.callsign)

    # ---------- 插件飞行数据 → FSD 上报 ----------

    def _on_xconnect_flight_data(self, fd: FlightData) -> None:
        # 机型推断要在推送前做：前端工具栏显示的 `aircraft_icao` 直接取自
        # 这里，而有些机模（F-14 等）插件读到的是空串。若只把插件原值推给
        # 前端，工具栏会一直显示**上一架飞机**的机型（实测：切 F-14 后
        # 仍显示 MD82）。所以先把推断结果写回 fd.aircraft_icao。
        #
        # ⚠️ `ATC*` 开头的是 MSFS 的通用占位符（ATCCOM/ATCPVT…机模没设
        # icao 时 MSFS 给的值），不是真机型 —— 必须当**未知**处理走名称
        # 推断。曾直接当真 ICAO 上报：服务器 equipment 存成 "ATCCOM"，
        # 且 swift_livery("ATCCOM") 反查不到 id → PI 缺 LIVERY 键 →
        # ENGINES 顶错槽位 → 站点 JSON 里 engines 恒 null（两条链一起坏）。
        #
        # ⚠️ **非空但非标准码同样要推断**（2026-11-27 livery=null 的根因）：
        # IniBuilds A350 上报 `A350-900`——非空、非 ATC*，直接穿透了上面
        # 的护栏 → swift 库查不到 id → PI 缺 LIVERY 键 → 站点 livery 恒
        # null。normalize_icao 统一处理：查得到 id 原样保留，查不到按
        # 名称重推（A350-900 → A359）。
        raw_icao = (fd.aircraft_icao or "").strip().upper()
        was_placeholder = raw_icao.startswith("ATC")
        norm = aircraft_db.normalize_icao(
            raw_icao, fd.aircraft_name or "", int(fd.engine_count or 0))
        fd.aircraft_icao = norm
        if norm and norm != raw_icao:
            if was_placeholder or not raw_icao:
                # 原"空/占位符 → 名称推断"路径，保留原日志文案
                if norm != self._last_guessed_icao:
                    self._last_guessed_icao = norm
                    self._log(f"机型推断：\"{fd.aircraft_name}\" → {norm}"
                              f"（机模未提供有效 ICAO，按 swift 机型库匹配）")
            else:
                # 新路径：ICAO 非空但不在 swift 库（A350-900 等）
                self._last_guessed_icao = norm
                self._log(f"机型规范化：\"{raw_icao}\"（机模名 "
                          f"\"{fd.aircraft_name}\"）→ {norm}"
                          f"（非标准 ICAO，按 swift 机型库重推）")
        elif not norm:
            self._last_guessed_icao = ""   # 名称也推不出，保持未知
        else:
            self._last_guessed_icao = ""   # 正常 ICAO，无需推断

        if self.on_local_flight_data:
            self.on_local_flight_data(fd)

        # ⚠️ **断线僵尸帧必须丢弃**（站点 aircraft 段变 null 的最常见来源）。
        #
        # SimConnect 管道断开重连时会推来一帧"全默认"数据：机型空、尾号空、
        # engine_count=1、坐标是**接近** 0,0 的默认值 —— 实测 MConnect 给的是
        # (0.0004150, 0.0139740)。旧判据 `|lon| < 0.01` 恰好放过这一帧
        # （fsd.log 18:17:29 仍在发残缺 PI）。现在阈值放到 0.05°，并且要求
        # 机型/机模名/尾号**全都**为空才判废，正常航班不可能同时满足。
        self._sim_aircraft_name = (fd.aircraft_name or "").strip()
        # 平台标识（xp11/xp12/msfs2020/msfs2024）：进日志标签与诊断导出
        plat = (getattr(fd, "sim", "") or "").strip().lower()
        if plat and plat != getattr(self, "_sim_platform", ""):
            self._sim_platform = plat
            self._log(f"{self._bridge_tag()} 平台识别为 {plat}")
        near_null = (abs(fd.latitude) <= 0.05 and abs(fd.longitude) <= 0.05)
        identify_ok = bool(norm) or bool(self._sim_aircraft_name) \
            or bool((fd.registration or "").strip())
        if near_null and not identify_ok:
            if not self._ghost_frame_logged:
                self._log("[fsd] 忽略断线后的无效 flight_data（机型未知 + 坐标"
                          "接近 0,0），不覆盖已上报的机型/部件")
                self._ghost_frame_logged = True
            return
        self._ghost_frame_logged = False

        fsd = self.fsd
        if fsd is not None and fsd.state == STATE_ONLINE:
            # `@` 第 10 字段的语义是 **压力高度 − 真高**（swift
            # `PilotDataUpdate::toTokens` 末位、xPilot `PDUPilotPosition` 末位），
            # 不是"指示高度 − 真高"。用指示高度冒充时，QNH 偏离 1013 会让
            # 对端重建的压力高度差出 (1013.25−QNH)×30 ft/mbar，可达数百英尺。
            #   压力高：桥的 pressure_alt（XP12 直读 dataref）；
            #          缺失时退回座舱高度表（XP11 降级，QNH≈1013 时可忽略）。
            paused = (bool(getattr(fd, "paused", 0))
                      or bool(getattr(fd, "replay", 0))
                      or bool(getattr(fd, "frozen", 0)))
            press_alt = float(getattr(fd, "pressure_alt", 0.0) or 0.0)
            if press_alt <= 0.0:
                press_alt = float(fd.altitude_indicated)
            # XP12 的 elevation 是**按 ISA 温度修正后**的真高，而网络基准是
            # 未修正真高（xPilot 注释：sim/flightmodel/position/elevation is
            # true altitude corrected for temperature）。发出去之前把修正量加回，
            # 与 MSFS 侧同一基准；|temp_error| 超过 500 ft 视为 dataref 异常不采信。
            temp_err = float(getattr(fd, "temp_error", 0.0) or 0.0)
            if not _APPLY_ISA_TEMP_CORRECTION or abs(temp_err) > 500.0:
                temp_err = 0.0
            true_alt_ft = float(fd.altitude_msl) + temp_err
            corr_ft = round(press_alt - true_alt_ft) if press_alt > 0.0 else 0
            # 应答机模式字母（FSD 只认三个）：
            #   S = Standby（待机，不发射）
            #   N = Normal（Mode A/C/S 正常发射）
            #   Y = Ident（瞬时脉冲，不发）
            # 插件侧已按 swift 规则折算（XP mode 0/1→S，其余→N），这里只做
            # 白名单校验，避免任何非 S/N 的值混进报文被服务器当成 S。
            # 之前写成 `"N" if squark == "N" else "S"` —— 虽然结果一样，
            # 但会把插件发来的 Y 静默改判成 S，语义不清晰。
            mode = fd.squark if fd.squark in ("S", "N", "Y") else "S"
            squawk = f"{fd.transponder:04d}"
            # onGround：优先机模部件真实标志（sim/flightmodel/failures/
            # onground_any，插件已读好放在 parts.on_ground）。
            #
            # 兜底**不能用"起落架放下"**：巡航中放下起落架会被对端误判为在地面，
            # 进而被按地形高度吸附（这是之前踩过的坑）。改用 AGL 高度兜底：
            # 离地 15ft 内算地面。gear_deploy 只在最后做兜底，且仅当 AGL
            # 不可用（部分快速包不带 AGL）。
            parts = fd.parts or {}
            if "on_ground" in parts:
                on_ground = bool(parts.get("on_ground"))
            elif fd.altitude_agl > 0.0:
                on_ground = fd.altitude_agl < 15.0
            else:
                on_ground = fd.gear_deploy > 0.9
            fsd.update_flight_state(
                fd.latitude, fd.longitude, round(true_alt_ft),
                round(fd.groundspeed), fd.pitch, fd.bank, fd.true_heading,
                corr_ft, mode, squawk, on_ground,
                alt_agl_ft=fd.altitude_agl, vs_fpm=fd.vertical_speed,
                gear_deploy=fd.gear_deploy,
                # 真速度向量与角速度（X-Plane 轴系）。冻结判据一并传给 session，
                # 由它决定是否把速度清零（见 session.update_flight_state）。
                vel_ms=(float(getattr(fd, "vx", 0.0) or 0.0),
                        float(getattr(fd, "vy", 0.0) or 0.0),
                        float(getattr(fd, "vz", 0.0) or 0.0)),
                # 线序是 pitch→heading→bank（swift VISUPDATE / packet.visual_position）：
                #   pitchRate = q（俯仰率）、headingRate = r（偏航率）、bankRate = p（滚转率）
                # 旧实现给成 (p, r, q)：俯仰率位置填滚转率、滚转率位置填俯仰率。
                # 对端做姿态外推时就成了"滚转率驱动俯仰、俯仰率驱动滚转" ——
                # 转弯/颠簸里机头一秒钟上下点几次、机翼反向摆，正是 MSFS 侧
                # 看到的"整机一抖一抖 + 姿态发飘"（2026-12-02 定位）。
                rates_rad=(float(getattr(fd, "q_rate", 0.0) or 0.0),
                           float(getattr(fd, "r_rate", 0.0) or 0.0),
                           float(getattr(fd, "p_rate", 0.0) or 0.0)),
                # has_vel=0（桥没采到）时由 session 退回"地速×航向"合成
                vel_valid=bool(getattr(fd, "has_vel", 0)),
                nose_gear_deg=float(getattr(fd, "nose_gear_deg", 0.0) or 0.0),
                paused=paused, replay=bool(getattr(fd, "replay", 0)))
            # 模拟器机型变化 → 向服务器更新 equipment（#SB PI:GEN）
            #
            # icao 已在函数开头做过推断填充（见 _on_xconnect_flight_data 起始处），
            # 这里只负责与上次值比较并触发重发。
            #
            # ⚠️ **空值也要参与比较**：原来的写法 `if icao and icao != ...`
            # 在 icao 为空时直接跳过，导致 self.aircraft_icao 保留上一架飞机的
            # 值，而尾号是独立更新的 → 服务器上出现 "equipment: MD82" +
            # "livery: N988DR(F-14)" 这种机型与尾号不匹配的脏数据（实测踩过）。
            # ATC* 占位符同样当未知（见函数开头说明）。
            icao = (fd.aircraft_icao or "").strip().upper()
            if icao.startswith("ATC"):
                icao = ""
            # 手填机型锁定：用户明确选定后，模拟器每帧上报的机型不再覆盖它
            if self.aircraft_manual:
                icao = self.aircraft_manual
            changed = False
            # ⚠️ 机型**识别不出**（icao 与机模名都为空）时保留上次已知值：
            # 把 aircraft_icao 清空会立刻产出 `PI:GEN:AIRLINE=SJX` 这种残缺
            # 报文，服务器会拿它覆盖站点记录。真换了机型但读不到 ICAO 的
            # 情况走"机模名非空 → 推断"，不会卡在旧值上。
            if identify_ok and icao != self.aircraft_icao:
                self.aircraft_icao = icao
                fsd.aircraft_icao = icao
                changed = True
            # 发动机数量（PI 的 ENGINES= 扩展键 / ACC 的 engines 掩码）：换机模时
            # 数量会变，需重发。桥在机型未加载完时给 0 → 由 refresh_identity
            # 用机型库台数兜底，绝不让站点 engines 因为"没数据"变成 null。
            eng = int(fd.engine_count or 0)
            eng_changed = eng != self.engine_count
            if eng_changed:
                # 0 也必须写回：它表示"未知"，不是"保持上次台数"。
                # 旧实现 `if eng > 0` 会让换机型后的 0 帧沿用上一机型的
                # engine_count，refresh_identity 的四期兜底拿脏值当实测，
                # 站点 engines 长期显示上一架飞机的台数。
                self.engine_count = eng
                changed = True
            reg_changed = False
            if identify_ok:
                reg_changed = self._apply_registration(
                    fd.registration, fd.registration_src, icao)
            # 四个上报字段的统一出口：补全 airline/livery/engines 的兜底值，
            # 并把当前身份写回 session（PI 直接读它）。
            self.refresh_identity()
            # identity 的兜底结果（airline/livery/equipment 修正、台数变化）
            # 也必须触发重发：只看桥的 icao/eng 字段会漏掉这些路径。
            if changed or reg_changed or getattr(self, "_identity_changed", False):
                fsd.send_aircraft_info()
                # 身份变化（含四级兜底算出的台数变化）必须同步刷新 ACC；
                # 只发 PI 不会改变站点的 engines（PI 的 ENGINES= 仅占槽位）。
                if getattr(self, "_identity_changed", False) or eng_changed:
                    fsd.send_full_aircraft_config()
            # 机模部件变化 → 增量机模配置 ACC 上报（$CQ:@94836）
            #
            # 不要往 ACC 里塞服务器 schema 之外的键：XFlySim 服务器按白名单
            # 解析 `config`，多一个未知键就**整条 ACC 被丢弃**，表现出来的却是
            # "PI 正常、站点 aircraft.engines 恒 null"。油门曾在这里以
            # `throttle_ratio` 注入，2026-11-30 站点实测确认就是这个键（连同
            # 早先的 `config.aircraft` 副本）把本机的 engines 一起带走了。
            # 发送前 `_acfg_swift_shape` 还会再按白名单裁一次，这里不再注入。
            acc_parts = dict(fd.parts or {})
            fsd.notify_aircraft_parts(acc_parts)

    # ---------- 注册号（尾号） ----------

    def set_registration_manual(self, manual: str) -> None:
        """用户在飞行计划里填写/清空尾号：立即生效（清空 = 回到自动识别）。"""
        manual = _norm_registration(manual)
        if manual == self.registration_manual:
            return
        self.registration_manual = manual
        # 清空时立刻回落到模拟器最近上报的值（不必等下一帧数据）
        sim = self._sim_reg if self._sim_reg_icao == self.aircraft_icao else ""
        sim_src = self._sim_reg_src if sim else ""
        changed = self._apply_registration(sim, sim_src, self.aircraft_icao)
        fsd = self.fsd
        if changed and fsd is not None and fsd.state == STATE_ONLINE:
            fsd.send_aircraft_info()

    def _apply_registration(self, fsd_reg: str, sim_src: str, icao: str) -> bool:
        """按四级优先级重算生效尾号 → 返回是否变化（调用方决定是否重发 PI）。

        `icao` 为模拟器当前机型，用于「同机型上次值」缓存键；空串表示未知机型，
        此时不使用缓存（避免给刚换的机型套上一个无关尾号）。
        """
        icao = (icao or "").strip().upper()
        # 自己的呼号不是尾号：MSFS 机模常把 `ATC ID` 写成呼号（SJX110），
        # MSFS 免费机模也常留空。不挡的话会把呼号当注册号上报，还会拼进
        # `LIVERY=SWIFT_A672-SJX110`，对端按这个变体码匹配涂装必然失败。
        sim_reg = (fsd_reg or "").strip()
        my_cs = (self.my_callsign or "").strip().upper()
        if sim_reg and my_cs and sim_reg.upper() == my_cs:
            sim_reg = ""
        key = icao or self.aircraft_icao
        if icao and _norm_registration(sim_reg):
            # 记住模拟器最近一次上报值：用户清空手填时立刻回落到它
            self._sim_reg = _norm_registration(fsd_reg)
            self._sim_reg_src = sim_src
            self._sim_reg_icao = icao
        cached = self.registration_cache.get(key, "") if icao else ""
        reg, src = resolve_registration(
            self.registration_manual, sim_reg, cached, sim_src)
        if reg and src in ("tailnum", "livery", "sim") and icao:
            # 记入缓存（仅模拟器读到的值；手动值不入缓存，避免清空后仍被回填）
            if self.registration_cache.get(icao, "") != reg:
                self.registration_cache[icao] = reg
                self._log(f"[fsd] 注册号记录 {icao} -> {reg}")
        if reg == self.registration and src == self.registration_source:
            return False
        old, self.registration, self.registration_source = (
            self.registration, reg, src)
        fsd = self.fsd
        if fsd is not None:
            fsd.registration = reg
        self._log(f"[fsd] 注册号 {reg or '—'}（{source_label(src)}）"
                  + (f"，原 {old}" if old and old != reg else ""))
        if self.on_registration_resolved:
            try:
                self.on_registration_resolved(reg, src, key)
            except Exception:
                pass
        return True

    # ---------- 工具 ----------

    def _log(self, msg: str) -> None:
        if self.on_log:
            self.on_log(msg)


def _derive_airline(tr: PlayerTrack) -> str:
    """涂装/航司码：PI AIRLINE → 呼号前三位 → PI LIVERY（仅当它像"纯码"）。

    ⚠️ **顺序不能把 LIVERY 放前面**。swift 系客户端的 `LIVERY` 是
    `SWIFT_A10765` 这种**内部 CSL 映射 ID**，取前四位得到 `SWIF` —— 一个不存在
    的航司码。插件拿它去 CSL 库匹配必然落空，最后退到"同机型随机真实航司"，
    用户看到的就是"厦航的 A321 被挂成 Santa Xpress"。
    呼号前三位（CXA/CCA/DLH）才是对端能用来选涂装的最可靠信息。
    """
    code = _norm_airline_code(tr.airline)
    if code:
        return code
    cs = (tr.callsign or "")[:3].upper()
    if len(cs) == 3 and cs.isalpha():
        return cs
    # 兜底：LIVERY 里偶尔直接写航司码（"CCA"/"CXA"），但 SWIFT_/含分隔符的一律拒绝
    return _norm_airline_code(tr.livery)


def _norm_airline_code(raw: str) -> str:
    """航司/涂装码归一化：只接受能确认是"码"的串，否则返回空交给上层回退。

    接受：
      - 整串 2~4 位字母数字（"DLH" / "CCA" / "BA"）；
      - "CCA (Air China)" 这种"码 + 括注"（取括号前的码）；
      - "CCA-1" / "CCA_1" 这种"码 + 分隔符后缀"（取分隔符前的码）。
    拒绝：
      - 描述串（"Air China" / "British Airways"）——首词会变成 AIR/BRI 这类
        伪码，宁可回退到呼号前三位的航空码；
      - swift 的内部 CSL 映射 ID（"swift_a9742"）——它不是航司/涂装码。
    """
    s = (raw or "").strip().upper()
    if not s:
        return ""
    if any(ch.isspace() for ch in s):
        head, _, rest = s.partition(" ")
        # 只有"码 + 括注"（CCA (Air China)）才认，纯描述串一律丢弃
        if not rest.lstrip().startswith("("):
            return ""
        s = head
    for sep in ("_", "-", "/"):
        if sep in s:
            s = s.split(sep, 1)[0]
            break
    return s if 2 <= len(s) <= 4 and s.isalnum() else ""


def _update_from_pbh(tr: PlayerTrack, pp: PilotPositionData,
                     overwrite_gs: bool = True) -> None:
    tr.lat = pp.lat
    tr.lon = pp.lon
    tr.has_pos = True
    tr.alt_ft = pp.alt_ft
    if overwrite_gs:
        tr.gs_kt = pp.gs_kt
    h, b, p, on_ground = pk.decode_pbh(pp.pbh)
    tr.heading = h
    tr.bank = b
    tr.pitch = p
    # onGround 直接用遥测位（PBH bit1）；AGL 仅在快速包携带
    tr.on_ground = pp.on_ground or on_ground
    tr.agl_ft = pp.agl_ft
    # 速度向量只有 `^` 带；`@`/`#SB VI` 送来的是 has_vel=False 的默认值，
    # 直接覆盖会把上一帧的有效速度抹掉（对端在 5s 内就只剩一条直线轨迹），
    # 所以只在**本帧真的有速度**时才刷新。
    if pp.has_vel:
        tr.vx = pp.vx
        tr.vy = pp.vy
        tr.vz = pp.vz
        tr.p_rate = pp.p_rate
        tr.q_rate = pp.q_rate
        tr.r_rate = pp.r_rate
        tr.has_vel = True
        tr.vel_ts = time.monotonic()
    if pp.nose_gear_deg:
        tr.nose_gear_deg = pp.nose_gear_deg
