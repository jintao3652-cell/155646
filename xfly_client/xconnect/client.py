"""桥接客户端（XConnect / MConnect）：TCP JSON 行协议。

历史上本类只连 X-Plane 的 XConnect（127.0.0.1:51001）。现在 MSFS 侧的
MConnect 用完全相同的协议（默认 51002，占用时退 51003/51004），因此本类
升级为**多端点自动探测**：

- 按候选端口列表逐个尝试连接，任一桥在线即视为"模拟机在线"（connected=True）
- 覆盖了 XP11/XP12（XConnect）与 MSFS2020/2024（MConnect）三类模拟器
- 连接断开后回到候选列表重新探测，可在 XP / MSFS 之间无缝切换
- 接收插件推送的 flight_data（本机飞行数据，5Hz）
- 向插件推送在线玩家/管制列表 → 插件渲染 CSL 模型

报文：每条 JSON 一行（\n 结尾），字段 snake_case。
"""

from __future__ import annotations

import json
import socket
import threading
import time
from dataclasses import dataclass, field
from typing import Callable, Optional

from ..version import BRIDGE_PROTOCOL, CLIENT_NAME, CLIENT_VERSION

DEFAULT_HOST = "127.0.0.1"
DEFAULT_PORT = 51001
# MConnect 默认 51002，占用时依次退 51003/51004（见 MConnect/src/mconnect.c）
MCONNECT_FALLBACK_PORTS = (51002, 51003, 51004)
RECONNECT_INTERVAL = 3.0
# 多端点探测时单个端口的连接超时，避免某一端口无响应拖垮整轮扫描
PROBE_CONNECT_TIMEOUT = 1.5
RX_LINE_LIMIT = 1 << 16


def build_bridge_ports(xconnect_port: int = DEFAULT_PORT,
                       mconnect_port: int = MCONNECT_FALLBACK_PORTS[0]) -> list[int]:
    """构造桥接候选端口列表：XConnect 优先，随后 MConnect 及其退避端口。

    X-Plane 的 XConnect 独占 51001，MSFS 的 MConnect 用 51002（占用时退
    51003/51004）。三个模拟器任一在线都能被探测到。去重且保持顺序稳定。
    """
    ports: list[int] = []
    for p in (xconnect_port, mconnect_port, *MCONNECT_FALLBACK_PORTS):
        if p not in ports:
            ports.append(p)
    return ports


# 桥分类：XConnect（X-Plane）与 MConnect（MSFS）是**两个相互独立、同级**的
# 桥接组件，不是包含关系。客户端一次只连其中一个，bridge_kind 标明当前
# 连的是哪座桥，前端据此把 XC / MC 作为两个并列分类分别展示。
KIND_XCONNECT = "xconnect"
KIND_MCONNECT = "mconnect"


@dataclass
class FlightData:
    sim: str = ""                 # 平台标识：xp11 / xp12 / msfs2020 / msfs2024
                                  # （日志与诊断都用它，避免"不知道跑的哪个版本"）
    in_flight: int = 1            # 1=用户正在控制飞机，0=已退出飞行回主菜单。
                                  # 老插件不带该字段时默认 1，避免误断开。
    aircraft_icao: str = ""        # 模拟器当前机型 ICAO（插件自动识别）
    aircraft_name: str = ""        # 机型 UI 名（acf_ui_name，如 "ToLiss A321"）
                                   # 同 ICAO 不同机模靠它区分，用于机型适配表匹配
    flight_id: str = ""            # Mode-S Flight ID（byte[8]，如 N844X/KLM511）
                                   # 注意不是 .acf 文件名，也不是 hexcode
    registration: str = ""         # 本机注册号（插件读 acf_tailnum，缺失时取涂装目录名）
    registration_src: str = ""     # 尾号来源：tailnum / livery / ""（插件标注）
    engine_count: int = 0          # 发动机数量（sim/aircraft/engine/acf_num_engines）
    latitude: float = 0.0
    longitude: float = 0.0
    altitude: float = 0.0
    elevation: float = 0.0
    altitude_msl: float = 0.0      # ft
    altitude_agl: float = 0.0      # ft
    altitude_indicated: float = 0.0  # ft（座舱高度表，用于 @ 包高度修正）
    # ---- 位置保真（对齐 swift / xPilot / vPilot）----
    # 这三个判据决定"模拟器是否还在推进"。暂停/回放/冻结时必须让速度字段归零，
    # 否则对端会拿"位置不动 + 速度非零"继续外推，随后被新样本橡皮筋拉回。
    paused: int = 0                # XP: sim/time/paused
    replay: int = 0                # XP: sim/operation/prefs/replay_mode
    frozen: int = 0                # MC: 位置连续 N 秒未变化（暂停/菜单/回放的等效判据）
    pressure_alt: float = 0.0      # ft：@ 第 10 字段（压力高−真高）的基准
    temp_error: float = 0.0        # ft：XP12 ISA 温度修正量（真高修正回去用）
    vx: float = 0.0                # m/s，+东（local_vx）
    vy: float = 0.0                # m/s，+上（local_vy）
    vz: float = 0.0                # m/s，+南（local_vz）
    p_rate: float = 0.0            # rad/s 滚转率（Prad）
    q_rate: float = 0.0            # rad/s 俯仰率（Qrad）
    r_rate: float = 0.0            # rad/s 偏航率（Rrad）
    # 速度是否可用。0 = 桥没采到（老 XP / AUX 注册失败）→ 客户端退回
    # "地速×航向"合成；**不能把 0 当成"静止"**，那会让对端把在飞的飞机冻住。
    has_vel: int = 0
    # 前轮实际转角（度，左负右正）：XConnect 读 tire_steer_actual_deg[0]，
    # MConnect 恒 0（MSFS 无对应 SimVar，前端按 0 处理即可）。
    nose_gear_deg: float = 0.0
    pitch: float = 0.0
    bank: float = 0.0
    heading: float = 0.0           # 磁航向 deg
    true_heading: float = 0.0
    groundspeed: float = 0.0       # kt
    indicated_airspeed: float = 0.0
    vertical_speed: float = 0.0    # fpm
    com1_freq: int = 0             # MHz*1000
    com2_freq: int = 0
    com3_freq: int = 0
    com1_standby: int = 0          # MHz*1000（不可用的机列为 0）
    com2_standby: int = 0
    com3_standby: int = 0
    # 音频面板（对齐 XVoice）：COM 一旦断电/未选中收听，频率虽在但不可用
    avionics_on: bool = False      # 航电总电门（COM 是否通电）
    # 单个 COM 电源开关（比 avionics_on 精确；缺失时插件用 avionics_on 兜底）
    com1_power: bool = False
    com2_power: bool = False
    com3_power: bool = False
    audio_sel_com1: bool = False   # 音频面板选中收听 COM1
    audio_sel_com2: bool = False   # 音频面板选中收听 COM2
    audio_sel_com3: bool = False   # 音频面板选中收听 COM3（部分机型无）
    audio_vol_com1: float = 0.0    # COM1 收听音量 [0..1]
    audio_vol_com2: float = 0.0    # COM2 收听音量 [0..1]
    # 副驾驶音频面板（双人机组/前后座；XVoice 同样采集这 4 项）
    audio_sel_com1_copilot: bool = False
    audio_sel_com2_copilot: bool = False
    audio_vol_com1_copilot: float = 0.0
    audio_vol_com2_copilot: float = 0.0

    # ---- 发射/接收选择 ----
    # 两套字段并存是历史原因，语义不同，**不要合并**：
    #   tx_com      : XConnect 私有，1-based，1/2/3=COM1/2/3，0=未选中
    #   pilot_xmit  : 两插件统一，0-based，0/1/2=COM1/2/3，-1=未选中
    # 前端 RMP 用 tx_com 高亮，控制回传用 pilot_xmit。
    tx_com: int = 0
    pilot_xmit: int = -1
    copilot_xmit: int = -1
    com_transmit: list = field(default_factory=list)  # [com1,com2,com3] 是否在发
    com_receive_all: bool = False  # 全收（所有 COM 同时接收）
    audio_panel_on: bool = True    # 音频面板供电（MSFS 侧主用；XConnect 侧看 avionics_on）
    transponder: int = 0
    # 应答机模式（规范枚举）：0=OFF 1=STBY 2=ON 3=ALT 4=TEST 5=GND
    # 插件内部对深度机模（FBW/Fenix/A220…）会改读其 LVar 并反解成这个枚举，
    # 因此**这个值可信**，可直接用于界面显示，不需要客户端自己判断机型。
    xpdr_mode: int = 0
    squark: str = "S"
    tcas_filter: int = 0           # 0=ALL 1=THRT 2=ABV 3=BLW 4=URSTR
    tcas_alert: int = 0            # 0/1 TCAS 告警
    tcas_advisory: int = 0         # 0=None 1=Traffic 2=Resolution
    xpdr_sys: int = -1             # 机型自定义：应答机 1/2 号（-1=该机型无此字段）
    xpdr_pwr: int = -1             # 机型自定义：电源 OFF/STBY/AUTO/ON
    xpdr_tcas_mode: int = -1       # 机型自定义：TCAS STBY/TA/TARA
    xpdr_tcas_alt: int = -1        # 机型自定义：ALL/ABV/BLW/THRT
    gear_deploy: float = 0.0
    flaps_ratio: float = 0.0
    throttle_ratio: float = 0.0
    parts: dict = field(default_factory=dict)   # 机模部件（ACC 配置），swift 键名


@dataclass
class AtcEntry:
    callsign: str = ""
    frequency: str = ""
    type: str = ""
    latitude: float = 0.0
    longitude: float = 0.0
    rating: int = 0


@dataclass
class PlayerEntry:
    callsign: str = ""
    latitude: float = 0.0
    longitude: float = 0.0
    altitude: float = 0.0          # ft MSL（真高）
    pitch: float = 0.0
    bank: float = 0.0
    heading: float = 0.0
    ground_speed: float = 0.0
    aircraft: str = ""             # 机型 ICAO；空 = 未识别（插件回退通用模型）
    aircraft_family: str = ""
    airline: str = ""              # 涂装/航司码（PI AIRLINE/LIVERY 或呼号前三位）
    registration: str = ""         # 注册号（尾号）：CSL 匹配第一级
    on_ground: bool = False        # 遥测 onGround（PBH bit1 / #SB VI / ACC）
    altitude_agl: float = -1.0     # ft；<0 = 未知（^/#SL/#ST 包才携带）
    # 远端速度向量（m/s，+东/+上/+南）与角速度（rad/s）。来自对端 `^` 包；
    # 插件用它做外推与姿态推进（比"两帧位移连线"准，转弯时不会把弦当切线）。
    vx: float = 0.0
    vy: float = 0.0
    vz: float = 0.0
    p_rate: float = 0.0
    q_rate: float = 0.0
    r_rate: float = 0.0
    # 前轮实际转角（度）：驱动 CSL 的 libxplanemp/controls/nws_ratio
    nose_gear_deg: float = 0.0
    # **必须区分"未知"与"零速"**：has_vel=False 时插件不能用这三个分量做外推
    # （对端可能只发 @/VI，没有速度字段）。全填 0 会让插件以为"它静止"，
    # 于是把应该匀速外推的航段冻在原地。
    has_vel: bool = False
    # 对端自报的模型锚点高度（米）：对应 vPilot 的 static_cg_height。
    # 0 = 未知，插件回退默认值。
    cg_height: float = 0.0
    # swift Ref T297：该呼号最近一次位置 fix 的预估时间偏移
    # （@ ≈6000ms；对端发 1s VI / 200ms ^ 时 ≈1500ms）。会话侧动态估算，
    # 插件暂未消费，留作后续按"包龄"外推的输入。
    time_offset_ms: int = 0
    # 远端 ACC 机模部件（lights/flaps_pct/gear_down/spoilers_out 等），供 CSL 渲染
    parts: dict = field(default_factory=dict)


_FD_FIELDS = set(FlightData.__dataclass_fields__)

# 机型档案能力位 → 协议分类名（与 MConnect aircraftdb.h 的 CAP_* 一致）
_CAP_BITS = {
    "xpndr_code": 0x01,
    "xpndr_mode": 0x02,
    "com_freq":   0x04,
    "com_swap":   0x08,
    "com_select": 0x10,
}


class XConnectClient:
    def __init__(self, host: str = DEFAULT_HOST, port: int = DEFAULT_PORT, *,
                 ports: Optional[list[int]] = None,
                 mconnect_port: int = MCONNECT_FALLBACK_PORTS[0]) -> None:
        self.host = host
        self._mconnect_port = int(mconnect_port)
        # 候选端口：XConnect 优先，随后 MConnect 及退避端口。
        # 显式传 ports 时以其为准（工具/测试用），否则由 port + mconnect_port 构造。
        self.ports: list[int] = (
            list(dict.fromkeys(int(p) for p in ports)) if ports is not None
            else build_bridge_ports(int(port), self._mconnect_port))
        self.active_port = 0          # 当前实际连上的端口（0=未连接）
        self.bridge_kind = ""         # 当前桥分类：xconnect / mconnect / ""
        # MConnect 分类端口集合（含退避端口），用于连上后判定桥类型
        self._mconnect_ports = {int(self._mconnect_port), *MCONNECT_FALLBACK_PORTS}
        self._sock: Optional[socket.socket] = None
        self._stop = threading.Event()
        self._tx_lock = threading.Lock()
        self._rx_thread: Optional[threading.Thread] = None
        self._ever_connected = False
        # 最近一次完整 roster 报文缓存。桥自身重连（MConnect 重启）后
        # 立刻重发，不等模型层 1Hz tick —— AI 对象在桥重连时被清空。
        self._last_players_payload: Optional[str] = None
        self._last_atc_payload: Optional[str] = None

        # 桥协议握手信息（connected/hello_ack）
        self.protocol_version = 0
        self.plugin = ""
        self.plugin_version = ""
        self.sim = ""                 # "xplane" / "msfs"
        self.capabilities: set[str] = set()
        self.handshake_ok = False
        self.on_handshake: Optional[Callable[[dict], None]] = None
        # 当前是否仍在飞行中。每座桥重连后先假定在飞，等插件用
        # flight_status / flight_data 纠正，避免旧会话的 0 把新会话断开。
        self.in_flight = 1

        self.on_connected: Optional[Callable[[], None]] = None
        self.on_disconnected: Optional[Callable[[], None]] = None
        self.on_flight_status: Optional[Callable[[dict], None]] = None
        self.on_flight_data: Optional[Callable[[FlightData], None]] = None
        self.on_message: Optional[Callable[[dict], None]] = None
        self.on_csl_status: Optional[Callable[[dict], None]] = None
        # 机型能力：当前飞机能控制什么（MConnect 按实际机型探测后推送）
        # 结构见 docs/MConnect-PROTOCOL.md 的 aircraft_caps
        self.on_aircraft_caps: Optional[Callable[[dict], None]] = None
        self.aircraft_caps: dict = {}
        self.on_log: Optional[Callable[[str], None]] = None

    def has_capability(self, name: str) -> bool:
        """桥协议握手声明的能力（csl/parts/controls/wasm/diagnostics…）。"""
        return name in self.capabilities

    def control_options(self) -> dict:
        """当前机型可用的控制选项（按分类列出真实存在的事件名）。

        返回形如 {"xpndr_code": ["XPDR_CODE_SET", ...], "com_freq": [...]}。
        客户端应据此渲染选项：**只显示这架飞机真能操作的**，不要给假选项。
        机型切换后 MConnect 会自动重推，这里的值随之更新。
        """
        opts: dict = {}
        for ev in (self.aircraft_caps.get("events") or []):
            cat = ev.get("cat")
            name = ev.get("name")
            if cat and name:
                opts.setdefault(cat, []).append(name)
        return opts

    def supports(self, category: str) -> bool:
        """当前机型是否支持某类控制。

        category: "com_freq" / "com_select" / "xpdr_code" / "xpdr_mode" /
                  "xpndr_ident"

        判断顺序（与插件侧一致）：
          1. 机型档案声明支持（profile_caps 位）→ 最可靠
          2. InputEvent 语义分类有命中
          3. 标准事件兜底
        """
        caps = self.aircraft_caps
        if not caps:
            return True   # 未收到能力报文时保持乐观（老版本插件无此报文）

        bit = _CAP_BITS.get(category)
        if bit and (int(caps.get("profile_caps", 0) or 0) & bit):
            return True

        ie = caps.get("inputev") or {}
        if int(ie.get(category, 0) or 0) > 0:
            return True

        if category.startswith("com_") or category.startswith("xpndr_"):
            std = caps.get("standard") or {}
            if std.get("com") or std.get("xpdr"):
                return True
        return False

    def profile_id(self) -> str:
        """当前命中的机型档案 ID（如 "fbw-a32nx"），未知返回 "none"。

        用于界面提示"此机型走哪套写法"以及解释为什么某操作不可用。
        """
        return self.aircraft_caps.get("profile") or "none"

    def control_backend(self) -> str:
        """当前机型写入走哪条通道：standard / inputev / wasm / "”。

        帮助界面提示用户"为什么这个按钮能点/不能点"。
        """
        caps = self.aircraft_caps
        if not caps:
            return ""
        if (caps.get("wasm") or {}).get("state") == "ready":
            return "wasm"
        if int((caps.get("inputev") or {}).get("total", 0) or 0) > 0:
            return "inputev"
        return "standard"

    @property
    def port(self) -> int:
        """首选端口（兼容旧调用方读取/设置）；设置时重建候选列表。"""
        return self.ports[0] if self.ports else DEFAULT_PORT

    @port.setter
    def port(self, value: int) -> None:
        self.ports = build_bridge_ports(int(value), self._mconnect_port)

    @property
    def connected(self) -> bool:
        """任一桥接（XConnect/MConnect）在线（TCP 连接已建立）。"""
        return self._sock is not None

    def _classify_port(self, port: int) -> str:
        """按端口判定桥分类（握手前 provisional；握手后按插件名修正）。"""
        return KIND_MCONNECT if port in self._mconnect_ports else KIND_XCONNECT

    def _tag(self) -> str:
        """当前桥对应的日志标签：MC 与 XC 各用各的，互不混用。"""
        return "[mconnect]" if self.bridge_kind == KIND_MCONNECT else "[xconnect]"

    # ---------- 生命周期 ----------

    def start(self) -> None:
        """持续监听插件上线：连接失败自动重试。"""
        if self._rx_thread is not None and self._rx_thread.is_alive():
            return
        self._stop.clear()
        self._rx_thread = threading.Thread(
            target=self._run, name="xconnect-rx", daemon=True)
        self._rx_thread.start()

    def stop(self) -> None:
        self._stop.set()
        self._close()
        if self._rx_thread is not None and self._rx_thread.is_alive():
            self._rx_thread.join(timeout=2.0)
        self._rx_thread = None

    def _connect_any(self) -> tuple[Optional[socket.socket], int]:
        """按候选端口顺序探测，返回首个连上的 (socket, port)。"""
        for port in self.ports:
            if self._stop.is_set():
                return None, 0
            try:
                sock = socket.create_connection(
                    (self.host, port), timeout=PROBE_CONNECT_TIMEOUT)
                return sock, port
            except OSError:
                continue
        return None, 0

    def _run(self) -> None:
        while not self._stop.is_set():
            sock, port = self._connect_any()
            if sock is None:
                if not self._ever_connected:
                    # 探测阶段两座桥都在扫，还没有归属，用中性的 [bridge] 标签
                    self._log("[bridge] 未发现模拟机"
                              f"（已探测端口 {', '.join(map(str, self.ports))}）")
                self._stop.wait(RECONNECT_INTERVAL)
                continue
            self._ever_connected = True
            sock.settimeout(1.0)
            self._sock = sock
            self.active_port = port
            self.bridge_kind = self._classify_port(port)
            self.handshake_ok = False
            self.in_flight = 1
            self.plugin = ""
            self.plugin_version = ""
            self.sim = ""
            self.protocol_version = 0
            self.capabilities = set()
            self._log(f"{self._tag()} 已发现模拟机（端口 {port}）")
            # Bridge Protocol v1：插件也会主动推 connected，这里再发 hello
            self._send(json.dumps({
                "type": "hello", "protocol": BRIDGE_PROTOCOL,
                "client": CLIENT_NAME, "version": CLIENT_VERSION}))
            # 先补发上一份完整 roster（含断线期间保留的最新位置），再让
            # 模型层推当前快照；两者同报文格式 Send:OPD:FSD9，插件侧幂等。
            if self._last_atc_payload:
                self._send(self._last_atc_payload)
            if self._last_players_payload:
                self._send(self._last_players_payload)
            if self.on_connected:
                self.on_connected()
            self._rx_loop(sock)
            self._close()
            if self.on_disconnected:
                self.on_disconnected()
            if not self._stop.is_set():
                self._stop.wait(RECONNECT_INTERVAL)

    def _rx_loop(self, sock: socket.socket) -> None:
        buf = b""
        scan = 0   # buf 中已扫描过的偏移（避免每行都从头 find/split 复制）
        while not self._stop.is_set():
            try:
                data = sock.recv(65536)
            except socket.timeout:
                continue
            except OSError:
                return
            if not data:
                return
            buf += data
            while True:
                nl = buf.find(b"\n", scan)
                if nl < 0:
                    break
                line = buf[scan:nl].strip()
                scan = nl + 1
                if line:
                    self._handle_line(line)
            if scan:
                buf = buf[scan:]
                scan = 0
            if len(buf) > RX_LINE_LIMIT:
                # 半行超限：插件/伪造端持续发不含换行的数据时，buf 会无上限
                # 增长（RX_LINE_LIMIT 之前只是定义了没用）。丢到下一个换行为止。
                buf = b""
                scan = 0
                self._log(f"{self._tag()} 收到超长报文（>{RX_LINE_LIMIT} 字节），已丢弃")

    def _update_flight_active(self, value, doc: dict) -> None:
        """更新在飞状态；只在变化时回调（老插件没有该字段时默认在飞）。"""
        try:
            active = 1 if int(value) else 0
        except (TypeError, ValueError):
            active = 1
        if active == self.in_flight:
            return
        self.in_flight = active
        self._log(f"{self._tag()} {'进入飞行' if active else '已退出飞行（回主菜单）'}")
        if self.on_flight_status:
            self.on_flight_status(doc)

    def _handle_line(self, line: str) -> None:
        try:
            doc = json.loads(line)
        except json.JSONDecodeError:
            return
        if not isinstance(doc, dict):
            return   # 只处理对象报文，避免非预期类型在接收线程抛异常
        if self.on_message:
            self.on_message(doc)
        msg_type = doc.get("type", "")
        if msg_type in ("connected", "hello_ack"):
            first = not self.handshake_ok
            self.handshake_ok = True
            self.plugin = str(doc.get("plugin") or "")
            self.plugin_version = str(doc.get("version") or "")
            self.sim = str(doc.get("sim") or "")
            self.capabilities = set(doc.get("capabilities") or [])
            # 握手报文带插件名时按插件名修正分类（比端口推断更权威）：
            # MConnect 与 XConnect 是同级独立组件，绝不能混用标签
            pname = self.plugin.lower()
            if "mconnect" in pname:
                self.bridge_kind = KIND_MCONNECT
            elif "xconnect" in pname:
                self.bridge_kind = KIND_XCONNECT
            raw_ver = doc.get("version")
            if self.plugin:
                try:
                    self.protocol_version = int(doc.get("protocol") or 1)
                except (TypeError, ValueError):
                    self.protocol_version = 1
                if first:
                    self._log(f"{self._tag()} {self.plugin} "
                              f"v{self.plugin_version or '?'} "
                              f"协议 v{self.protocol_version}")
            else:
                # 旧版插件：connected 只有 {"version":1}，没有 plugin/capabilities
                try:
                    self.protocol_version = int(raw_ver or 1)
                except (TypeError, ValueError):
                    self.protocol_version = 1
                if first:
                    self._log(f"{self._tag()} 旧版插件（无握手信息）")
            if first and self.protocol_version != BRIDGE_PROTOCOL:
                self._log(f"{self._tag()} 协议版本不一致：插件 v{self.protocol_version}，"
                          f"客户端 v{BRIDGE_PROTOCOL}")
            if first and self.on_handshake:
                self.on_handshake(doc)
            return
        if msg_type == "csl_status":
            if self.on_csl_status:
                self.on_csl_status(doc)
        if msg_type == "flight_status":
            self._update_flight_active(doc.get("in_flight", 1), doc)
            return
        if msg_type == "aircraft_caps":
            # 机型能力：按实际机型给出的可选项（含真实事件名与 hash）
            self.aircraft_caps = doc
            if self.on_aircraft_caps:
                self.on_aircraft_caps(doc)
            return
        if msg_type != "flight_data":
            return
        # 老插件不带 flight_status 时，flight_data.in_flight 是唯一信号。
        self._update_flight_active(doc.get("in_flight", 1), doc)
        try:
            fd = FlightData(**{k: v for k, v in doc.items() if k in _FD_FIELDS})
        except (TypeError, ValueError):
            return   # 字段类型异常不应杀死接收线程
        if self.on_flight_data:
            self.on_flight_data(fd)

    # ---------- 发送 ----------

    def _send(self, payload: str) -> None:
        sock = self._sock
        if sock is None:
            return
        data = (payload + "\n").encode("utf-8")
        with self._tx_lock:
            try:
                sock.sendall(data)
            except OSError:
                pass

    def send_players(self, my_cid: str, players: list[PlayerEntry],
                     session: str = "") -> None:
        """推一帧完整 roster。

        `session` = 生产这帧的 NetworkModel 实例标识（每次 __init__ 生成）。
        桥客户端是应用级共享的，一旦某个模型退休时漏停推送线程，插件会
        收到两个生产者交替推来的名单（一份空、一份真），表现为
        `players updated (n=N)` 与 `(n=0)` 每秒震荡。带上 session 后插件
        能按来源认主，丢弃非主来源的帧。旧插件忽略未知键，向前兼容。
        """
        doc = {
            "type": "Send:OPD:FSD9", "mycid": my_cid,
            "data": [p.__dict__ for p in players]}
        if session:
            doc["session"] = session
        payload = json.dumps(doc, ensure_ascii=False)
        self._last_players_payload = payload
        self._send(payload)

    def send_atc(self, atc_list: list[AtcEntry]) -> None:
        payload = json.dumps({
            "type": "Send:ATC",
            "data": [a.__dict__ for a in atc_list]}, ensure_ascii=False)
        self._last_atc_payload = payload
        self._send(payload)

    # ---------- 反向控制（写模拟器） ----------
    #
    # X-Plane 侧（XConnect）与 MSFS 侧（MConnect）都支持这两个报文，但底层机制
    # 完全不同：XConnect 直写 dataref，MConnect 走 SimConnect 事件。对客户端
    # 而言接口一致，因此这里只按协议发，不区分插件类型。
    #
    # 注意：模拟器侧是「最新有效」语义，命令可能被丢弃（队列满）或被子系统
    # 覆盖（例如机模自己又改回应答机码），因此调用后应以回读的 flight_data
    # 为准刷新界面，不要假定写入一定成功。

    def send_radio_frequency(self, com: int, freq_mhz1000: int,
                             active: bool = True) -> None:
        """设置 COM 频率（主频/备频）。

        com: 1..3；freq_mhz1000: MHz*1000（122800 = 122.800 MHz），
        与 flight_data 的 com*_freq 单位一致，可直接回填。
        """
        self._send(json.dumps({
            "type": "Send:RADIO", "com": int(com),
            "active": bool(active), "freq": int(freq_mhz1000)}))

    def send_radio_swap(self, com: int) -> None:
        """主频与备频互换。"""
        self._send(json.dumps({
            "type": "Send:RADIO", "com": int(com), "swap": True}))

    def send_radio_transmit(self, com: int) -> None:
        """选定发射台（COM1/2/3）。对应读侧 flight_data 的 pilot_xmit。

        注意：这是"音频面板选哪个台发"，不是"开始发射语音"。
        实际按下 PTT 由模拟器/机模自己处理。
        """
        self._send(json.dumps({
            "type": "Send:RADIO", "com": int(com), "xmit": True}))

    def send_radio_receive_all(self, on: bool = True) -> None:
        """设置"全收"（所有 COM 同时接收）。"""
        self._send(json.dumps({
            "type": "Send:RADIO", "recv_all": bool(on)}))

    def send_transponder_code(self, code) -> None:
        """设置应答机 4 位码（0..7 每位）。接受 "1234" 或 1234。"""
        self._send(json.dumps({
            "type": "Send:XPDR", "code": str(code)}))

    def send_transponder_state(self, state: int) -> None:
        """设置应答机模式：0=Off 1=Stby 2=Test 3=On 4=Alt 5=Ground（MSFS）。"""
        self._send(json.dumps({
            "type": "Send:XPDR", "state": int(state)}))

    def send_transponder_ident(self, on: bool = True) -> None:
        """触发（或关闭）应答机 IDENT。"""
        self._send(json.dumps({
            "type": "Send:XPDR", "ident": bool(on)}))

    def send_input_event(self, name: str, value: float = 1.0) -> None:
        """按名字触发当前机模的 InputEvent（选项来自 aircraft_caps 报文）。

        这是"按实际机型给选项"的写入端配套：界面从
        ``self.control_options()`` 拿到这架飞机真实存在的事件名，
        用户选中后原样回传即可，不需要猜命名。

        注意：多数按钮是 Push(=1) / Release(=0) 两步，只发 1 通常也能触发
        （机模自己处理复位）。
        """
        self._send(json.dumps({
            "type": "Send:INPUTEV", "name": name, "value": float(value)}))

    def send_rpn(self, rpn: str) -> None:
        """执行一段 RPN（需要 MConnect + MobiFlight WASM 模块）。

        最强通道：能改 LVar、触发 B 事件。仅在
        ``self.control_backend() == "wasm"`` 时可用。
        """
        self._send(json.dumps({"type": "Send:RPN", "rpn": rpn}))

    def send_toggle_labels(self) -> None:
        """翻转 MSFS 内置机模标签（Traffic Nameplates）。

        仅 MConnect 支持（X-Plane 侧标签由 XConnect 自绘，无此概念）。
        底层是 toggle 语义：发一次切换一次状态。
        """
        self._send(json.dumps({"type": "Send:LABELS"}))

    def send_traffic_lib(self, lib: str) -> None:
        """运行时切换 MConnect 的 AI 模型库偏好（auto / fsltl / aig）。

        仅 MConnect 支持；X-Plane 侧固定使用 X-CSL 模型库，无此命令。
        """
        if lib not in ("auto", "fsltl", "aig"):
            lib = "auto"
        self._send(json.dumps({"type": "Send:TRAFFICLIB", "lib": lib}))

    def send_csl_root(self, path: str) -> None:
        """下发 X-Plane CSL 根目录（模型匹配规则文件设置）。

        path 为空串 = 回退默认目录（Resources/plugins/XConnect/CSL）。
        XConnect 校验目录存在后重设匹配根；只影响之后的模型加载。
        """
        self._send(json.dumps({"type": "Send:CSLROOT", "path": path or ""}))

    # ---------- 内部 ----------

    def _close(self) -> None:
        sock, self._sock = self._sock, None
        self.active_port = 0
        if sock is not None:
            try:
                sock.close()
            except OSError:
                pass

    def _log(self, msg: str) -> None:
        if self.on_log:
            self.on_log(msg)