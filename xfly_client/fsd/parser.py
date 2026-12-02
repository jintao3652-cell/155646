"""FSD 报文解析：全类型解析 + 位置包字段提取。"""

from __future__ import annotations

from dataclasses import dataclass, field, fields as dc_fields


@dataclass
class ParsedPacket:
    kind: str = ""
    from_: str = ""
    to: str = ""
    type: str = ""
    flds: list[str] = field(default_factory=list)
    raw: str = ""

    @property
    def fields(self) -> list[str]:
        return self.flds

    def __str__(self) -> str:
        return self.raw


@dataclass
class PilotPositionData:
    callsign: str = ""
    mode: str = "S"
    squawk: str = ""
    rating: int = 0
    lat: float = 0.0
    lon: float = 0.0
    alt_ft: int = 0
    gs_kt: int = 0
    pbh: int = 0
    on_ground: bool = False   # PBH bit1（@ 与 VI/SL/ST 都携带）
    agl_ft: float = -1.0      # 遥测离地高度（仅 ^ / #SL / #ST 携带，-1 未知）
    # ---- 视觉位置的速度向量与角速度（仅 `^` 携带，swift VisualPilotDataUpdate）
    # 轴系：vx=+东、vy=+上、vz=+南（m/s）；p/q/r=滚转/俯仰/偏航率（rad/s）。
    # 这三个分量是"对端转弯时轨迹准不准"的关键：没有它们，本地只能用两帧
    # 位移连线外推，弦被当成切线，转弯半径会系统性偏大。
    vx: float = 0.0
    vy: float = 0.0
    vz: float = 0.0
    p_rate: float = 0.0
    q_rate: float = 0.0
    r_rate: float = 0.0
    has_vel: bool = False     # `^` 且速度字段齐全
    # 前轮实际转角（度，左负右正）：xPilot 的 noseWheelAngle，驱动 CSL 前轮偏转
    nose_gear_deg: float = 0.0


@dataclass
class AtcPositionData:
    callsign: str = ""
    freq_khz: int = 0
    facility: int = 0
    rating: int = 0
    lat: float = 0.0
    lon: float = 0.0


@dataclass
class SimData:
    """Euroscope SIMDATA（docs/FSD_PROTOCOL.md §12.2，swift EuroscopeSimData）。

    ``bank``/``pitch`` 存**真实姿态**：线上值按 FSD 约定与实际姿态反号
    （同 PBH），swift 在 handleEuroscopeSimData 里同样取负还原。
    """
    callsign: str = ""
    model: str = ""          # 对端机型串（Euroscope 报文原样）
    livery: str = ""
    timestamp_ms: int = 0    # 对端发送时刻（本端不消费，偏移按到达间隔估算）
    lat: float = 0.0
    lon: float = 0.0
    alt_ft: int = 0
    heading: float = 0.0
    bank: float = 0.0        # 已还原符号
    pitch: float = 0.0       # 已还原符号
    gs_kt: int = 0
    on_ground: bool = False
    gear_pct: float = 0.0
    thrust_pct: float = 0.0
    lights_flags: int = 0


# 灯光位标志（§12.2；与 swift CAircraftLights 语义对齐，键名用 canonical
# snake_case，可直接并入 AircraftParts 的 lights 字典）。wing 无对应位。
SIMDATA_LIGHT_BITS: dict[str, int] = {
    "nav_on": 0x008,
    "beacon_on": 0x002,
    "landing_on": 0x020,
    "taxi_on": 0x040,
    "strobe_on": 0x004,
    "logo_on": 0x200,
    "recognition_on": 0x080,
    "cabin_on": 0x400,
}


def simdata_lights(flags: int) -> dict[str, bool]:
    return {k: bool(flags & bit) for k, bit in SIMDATA_LIGHT_BITS.items()}


def _visual_velocity(f: list[str]) -> dict:
    """解析 `^` 尾部的速度向量与角速度。

    swift `VisualPilotDataUpdate::toTokens()` 线序：
        from:lat:lon:altTrue:altAgl:pbh:vx:vy:vz:pitchRate:headingRate:bankRate:noseGear
    ``fromTokens`` 把 tokens[9] 当 pitch、[10] 当 heading、[11] 当 bank —— 与
    构造参数顺序不同，按"线上顺序"解析才不会把偏航率当滚转率。

    缺字段/非数字 → ``has_vel=False``，**不填 0**。0 速度在下游表示"对端确实静止"，
    与"未知"必须区分开：混在一起会让静止判据误判。
    """
    if len(f) < 9:
        return {"has_vel": False}
    try:
        vx, vy, vz = float(f[6]), float(f[7]), float(f[8])
    except ValueError:
        return {"has_vel": False}
    out: dict = {"vx": vx, "vy": vy, "vz": vz, "has_vel": True}
    for key, idx in (("q_rate", 9), ("r_rate", 10), ("p_rate", 11)):
        try:
            out[key] = float(f[idx]) if len(f) > idx else 0.0
        except ValueError:
            out[key] = 0.0
    # 第 13 个字段（下标 12）= noseGearAngle（度）。老客户端可能发 0/1 当"放下"用，
    # 数值本身无害：1° 的偏转在视觉上就是直轮。
    try:
        out["nose_gear_deg"] = float(f[12]) if len(f) > 12 else 0.0
    except ValueError:
        out["nose_gear_deg"] = 0.0
    return out


_NO_TO = {"@", "^", "#ST", "#SL", "#DP", "#DA", "%", "SIMDATA"}
_WITH_TO = {"#AP", "#AA", "#TM", "#SB", "$DI", "$ID", "$ER",
            "$AX", "$AR", "$CQ", "$CR", "$XX", "$PI", "$PO", "$ZC",
            "$ZR", "$FP", "$!!"}


def get_kind(line: str) -> str:
    if not line:
        return ""
    if line[0] in "@^%":
        return line[0]
    for prefix in ("#SB", "#ST", "#SL", "#DP", "#DA", "#AP", "#AA", "#TM",
                   "$DI", "$ID", "$ER", "$AX", "$AR", "$CQ", "$CR", "$XX",
                   "$PI", "$PO", "$ZC", "$ZR", "$!!", "SIMDATA"):
        if line.startswith(prefix):
            return prefix
    return line[:2]


def parse(line: str) -> ParsedPacket:
    p = ParsedPacket(raw=line)
    if len(line) < 3:
        return p

    kind = get_kind(line)
    rest = line[len(kind):]
    if kind == "SIMDATA" and rest.startswith(":"):
        # SIMDATA 与首字段间有冒号（$CQ<from> 等前缀则紧贴首字段），
        # 剥掉后 f 恰为规格 18 字段：f[0]=空、f[1]=呼号、…、f[17]=灯光标志
        rest = rest[1:]
    f = rest.split(":")

    if kind in _NO_TO:
        p.kind = kind
        if kind == "@":
            # @mode:from:squawk:rating:lat:lon:alt:gs:pbh:corr
            p.from_ = f[1] if len(f) > 1 else ""
            p.flds = f
        else:
            # %from:freq:facility:vis:rating:lat:lon:0
            # #DPfrom:cid  / 快位置 from:lat:lon:...
            # SIMDATA::<sender>:<model>:… （f[0] 是线上的空字段）
            p.from_ = f[0] if f else ""
            if kind == "SIMDATA":
                p.from_ = f[1] if len(f) > 1 else ""
            p.flds = f
    elif kind in _WITH_TO:
        p.kind = kind
        p.from_ = f[0] if f else ""
        if len(f) > 1:
            p.to = f[1]
        if len(f) > 2:
            p.type = f[2]
        if len(f) > 3:
            p.flds = f[3:]
    else:
        p.kind = kind
        p.type = "RAW"
    return p


def parse_freq(raw: str) -> int:
    """解析 "22800" 或 "22800&19980" 频率字段，返回首个频率（kHz 偏移）。"""
    first = raw.split("&")[0]
    try:
        return int(float(first))
    except ValueError:
        return 0


def try_get_atc_position(p: ParsedPacket) -> AtcPositionData | None:
    if p.kind != "%" or len(p.flds) < 7:
        return None
    try:
        return AtcPositionData(
            callsign=p.flds[0],
            freq_khz=parse_freq(p.flds[1]),
            facility=int(float(p.flds[2])),
            rating=int(float(p.flds[4])),
            lat=float(p.flds[5]),
            lon=float(p.flds[6]),
        )
    except ValueError:
        return None


def _pbh_on_ground(pbh: int) -> bool:
    """PBH bit1 = onGround（swift packPBH / vPilot 同约定）。"""
    return bool((pbh >> 1) & 1)


def try_get_pilot_position(p: ParsedPacket) -> PilotPositionData | None:
    if p.kind == "@":
        f = p.flds
        if len(f) < 10:
            return None
        try:
            pbh = int(float(f[8]))
            return PilotPositionData(
                callsign=f[1],
                mode=f[0][0] if f[0] else "S",
                squawk=f[2],
                rating=int(float(f[3])),
                lat=float(f[4]),
                lon=float(f[5]),
                alt_ft=int(float(f[6])),
                gs_kt=int(float(f[7])),
                pbh=pbh,
                on_ground=_pbh_on_ground(pbh),
            )
        except ValueError:
            return None

    # 快速位置变体 ^ #SL #ST: from:lat:lon:altTrue:altAgl:pbh[:vel...]
    if p.kind in ("^", "#SL", "#ST"):
        f = p.flds
        if len(f) < 6:
            return None
        try:
            pbh = int(float(f[5]))
            agl = float(f[4])
            return PilotPositionData(
                callsign=f[0],
                mode="N",
                squawk="",
                lat=float(f[1]),
                lon=float(f[2]),
                alt_ft=int(float(f[3])),
                gs_kt=0,  # 快速包不携带地速，保留上次 @ 包的值
                pbh=pbh,
                # AGL≈0 也视为在地面（部分客户端 PBH 的 onGround 位恒为 0）
                on_ground=_pbh_on_ground(pbh) or (0.0 <= agl <= 1.5),
                agl_ft=agl,
                **_visual_velocity(f),
            )
        except ValueError:
            return None

    # swift 中间位置：#SB<from>:<to>:VI:<lat>:<lon>:<altTrue>:<gs>:<pbh>
    # 1s 一次，PBH 同样携带姿态/地面位；用于两地 5s @ 之间补密。已解析。
    if p.kind == "#SB" and p.type == "VI":
        f = p.flds          # flds[0]=lat, 1=lon, 2=alt, 3=gs, 4=pbh
        if len(f) < 5:
            return None
        try:
            pbh = int(float(f[4]))
            return PilotPositionData(
                callsign=p.from_,
                mode="N",
                squawk="",
                lat=float(f[0]),
                lon=float(f[1]),
                alt_ft=int(float(f[2])),
                gs_kt=int(float(f[3])),
                pbh=pbh,
                on_ground=_pbh_on_ground(pbh),
            )
        except ValueError:
            return None

    return None


def try_get_simdata(p: ParsedPacket) -> SimData | None:
    """解析 Euroscope SIMDATA 数据行（§12.2，18 字段）。

    线序：SIMDATA:<空>:<呼号>:<model>:<livery>:<时间戳>:<lat>:<lon>:<alt>:
          <heading>:<bank>:<pitch>:<gs>:<onGround>:<gear%>:<thrust%>:0:0.0:<灯光标志>
    缺字段/非数字 → None（与其他解析器一致的严格策略）。
    thrust%/中间两个固定字段线上有值但 swift 不消费，这里只保留原值。
    """
    if p.kind != "SIMDATA" or len(p.flds) < 18:
        return None
    f = p.flds
    try:
        return SimData(
            callsign=f[1],
            model=f[2],
            livery=f[3],
            timestamp_ms=int(float(f[4])) if f[4] else 0,
            lat=float(f[5]),
            lon=float(f[6]),
            alt_ft=int(float(f[7])),
            heading=float(f[8]),
            # FSD 约定 pitch/bank 与真实姿态反号（swift 取负还原，同 PBH）
            bank=-float(f[9]),
            pitch=-float(f[10]),
            gs_kt=int(float(f[11])),
            on_ground=bool(int(float(f[12]))),
            gear_pct=float(f[13]),
            thrust_pct=float(f[14]),
            lights_flags=int(float(f[17])),
        )
    except (ValueError, IndexError):
        return None


def extract_fields(data) -> dict:
    return {f.name: getattr(data, f.name) for f in dc_fields(data)}