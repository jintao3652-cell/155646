"""上报线序回归：PI 四字段齐全、ACC 与 swift 同构（全量七键 + 广播）、降级自愈。

这是"站点 JSON 某字段恒 null"这类问题的**线级**防线：不验证服务器怎么想，
只验证我们真的把四个字段按契约发出去了、并且 ACC 的字节形状与同一台服务器上
engines 能被读到的客户端（swift/vPilot 系）一致。
"""

import contextlib
import json
import time
import unittest

from xfly_client.fsd import packet as pk
from xfly_client.fsd import session as session_mod
from xfly_client.fsd.session import (
    ACFG_BROADCAST_TO, ACFG_SERVER_TARGET, STATE_ONLINE, FsdSession,
)


@contextlib.contextmanager
def server_target_enabled():
    """临时打开 ACC 直发 SERVER 的 A/B 开关（默认关，见 ACC_SEND_TO_SERVER）。"""
    old = session_mod.ACC_SEND_TO_SERVER
    session_mod.ACC_SEND_TO_SERVER = True
    try:
        yield
    finally:
        session_mod.ACC_SEND_TO_SERVER = old


@contextlib.contextmanager
def _acc_on_pir_enabled():
    """临时打开 PIR 应答附带全量 ACC 的开关。"""
    old = session_mod.ACC_ON_PIR
    session_mod.ACC_ON_PIR = True
    try:
        yield
    finally:
        session_mod.ACC_ON_PIR = old


@contextlib.contextmanager
def atis_target_enabled():
    """临时打开 ACC 投递给 atis_collector 的 A/B 开关（默认关）。"""
    old = session_mod.ACC_SEND_TO_ATIS
    session_mod.ACC_SEND_TO_ATIS = True
    try:
        yield
    finally:
        session_mod.ACC_SEND_TO_ATIS = old


class _FakeLink:
    """最小 FSD 连接桩：只记录发出的行。"""

    def __init__(self) -> None:
        self.connected = True
        self.sent: list[str] = []

    def send(self, line: str) -> None:
        self.sent.append(line)


def _session(callsign: str = "SJX110") -> FsdSession:
    s = FsdSession("127.0.0.1", 6809, callsign, "12345", "pw", "Tester", 16)
    s._link = _FakeLink()
    s.on_log = None
    s.state = STATE_ONLINE
    return s


class TestPlaneInfoWire(unittest.TestCase):
    def test_pi_carries_all_four_fields(self):
        s = _session()
        s.aircraft_icao = "A320"
        s.airline_icao = "SJX"
        s.registration = "B-8493"
        s.engines = 2
        line = s._pi_line("SERVER")
        # 有涂装注册号时 LIVERY 直接是注册号（站点该字段应该显示 B-8493
        # 这种飞机注册号，而不是 swift 机型库 id）。A/B 已验证纯注册号
        # LIVERY 被站点接受；机型反查仍走 EQUIPMENT=A320。
        for key in ("EQUIPMENT=A320", "AIRLINE=SJX", "LIVERY=B-8493"):
            self.assertIn(key, line)
        self.assertNotIn("ENGINES=", line)
        self.assertNotIn("REG=", line)

    def test_pi_engines_fall_back_to_aircraft_db(self):
        """桥给 0 台时机型库兜底台数（PI 不带 ENGINES，台数走 ACC）。"""
        s = _session()
        s.aircraft_icao = "B744"
        s.airline_icao = "SJX"
        s.engines = 0
        line = s._pi_line("SERVER")
        self.assertNotIn("ENGINES=", line)
        self.assertIn("EQUIPMENT=B744", line)

    def test_unknown_aircraft_sends_nothing(self):
        s = _session()
        s.aircraft_icao = ""
        s.airline_icao = "SJX"
        s.engines = 0
        self.assertEqual(s._pi_line("SERVER"), "")

    def test_airline_filled_from_callsign(self):
        s = _session("CCA1378")
        s.aircraft_icao = "A320"
        s.airline_icao = ""
        self.assertIn("AIRLINE=CCA", s._pi_line("SERVER"))

    def test_clear_fix_stops_position_reporting_gate(self):
        """桥断开必须清 _has_fix：否则 @/VI/^ 持续广播最后已知位置
        —— 对端会看到一架永远停在原地的僵尸飞机。"""
        s = _session()
        s.update_flight_state(31.0, 121.0, 1000, 250, 0, 0, 0, 0,
                              "N", "2000")
        self.assertTrue(s._has_fix)
        s.clear_fix()
        self.assertFalse(s._has_fix)


class TestIdentityFallbackWire(unittest.TestCase):
    """四字段兜底链路上线前的最后几道门（历史上每一条都导致过 null）。"""

    def test_livery_is_registration_when_available(self):
        """有注册号时 LIVERY = 纯注册号（站点 aircraft.livery 显示涂装号）。"""
        s = _session()
        s.aircraft_icao = "A320"
        s.registration = "B-8493"
        self.assertEqual(s._effective_livery(), "B-8493")

    def test_livery_falls_back_to_swift_id_without_registration(self):
        """无注册号时退回 swift A<id>，机型反查仍可用。"""
        s = _session()
        s.aircraft_icao = "A320"
        s.registration = ""
        self.assertEqual(s._effective_livery(), "SWIFT_A672")

    def test_engines_fallback_uses_name_and_measured(self):
        """库外 designator 也要靠机模名/桥实测拿到台数，不能只查 icao。"""
        s = _session()
        s.aircraft_icao = "A350-900"       # swift 库外码
        s.livery_icao = "SWIFT_A1234"      # 上游 normalize_icao 已反查到 livery
        s.aircraft_name = "Airbus A350-900"
        s.measured_engines = 2
        s.engines = 0
        self.assertEqual(s._ensure_engines(), 2)
        self.assertNotIn("ENGINES=", s._pi_line("SERVER"))

    def test_audit_flags_zero_engines(self):
        """ENGINES=0 虽然保住槽位，但站点仍是 null，自检必须如实报。"""
        s = _session()
        logs: list[str] = []
        s.on_log = logs.append
        s.aircraft_icao = "ZZZZ"           # 真·未知机型
        s.airline_icao = "SJX"
        s.engines = 0
        s._pi_line("SERVER")
        audit = [x for x in logs if x.startswith("[report]")]
        self.assertTrue(audit)
        self.assertIn("ENGINES", audit[-1].split("missing=")[-1])

    def test_004_from_pi_does_not_disable_acc_server(self):
        """PI 引起的 004（如拒绝 ENGINES=）不能关掉 ACC 的 SERVER 通道。"""
        import time
        s = _session()
        self.assertTrue(s._acfg_server_ok)
        s._last_acc_server_sent = time.monotonic() - 0.5
        s._last_pi_sent = time.monotonic()       # 004 紧跟 PI
        self.assertFalse(s._maybe_disable_unsupported(pk.ERR_SYNTAX))
        self.assertTrue(s._acfg_server_ok, "PI 的 004 不得误伤 ACC 通道")

    def test_full_acc_reaches_server_when_tokens_exhausted(self):
        """A/B 下令牌桶空时 SERVER 那条也必须发出去。"""
        s = _session()
        s.engines = 2
        s._acfg_full = {"engines": {"1": {"on": True}}}
        s._acfg_tokens = 0
        with server_target_enabled():
            s._broadcast_full_aircraft_config()
        targets = [ln.split(":")[1] for ln in s._link.sent]
        self.assertIn(ACFG_SERVER_TARGET, targets)

    def test_fsipir_gets_pi_gen_reply(self):
        """FSIPI 不含四字段，采集器用 FSIPIR 请求时必须补一条 PI:GEN。"""
        s = _session()
        s.aircraft_icao = "A320"
        s.airline_icao = "SJX"
        s.engines = 2
        s._on_line("#SBatis_collector:SJX110:FSIPIR:0")
        self.assertTrue(any(":PI:GEN:" in ln and "EQUIPMENT=A320" in ln
                            for ln in s._link.sent))

    def test_collector_pir_gets_full_acc(self):
        """采集器 PIR → 除 PI 外必须点对点回一条全量 ACC（含 engines）。

        站点 A321 2026-12-01 11:35：PIR→PI 应答让前三字段有值，但采集器
        从不问 ACC，部件区全停在默认值。swift 同场 engines 有值说明它在
        PIR 时把 ACC 一起送了过去。这是这个开关的回归防线。
        """
        s = _session()
        s.aircraft_icao = "A320"
        s.airline_icao = "A32"
        s.engines = 2
        s._acfg_full = {"engines": {"1": {"on": True}, "2": {"on": False}},
                        "gear_down": True, "on_ground": True, "flaps_pct": 0}
        with contextlib.ExitStack() as stack:
            stack.enter_context(_acc_on_pir_enabled())
            s._on_line("#SBatis_collector:SJX110:PIR")
        accs = [ln for ln in s._link.sent if ":ACC:" in ln]
        self.assertEqual(len(accs), 1, accs)
        self.assertIn(":atis_collector:ACC:", accs[0])
        cfg = json.loads(accs[0].split(":ACC:", 1)[1])["config"]
        self.assertEqual(set(cfg), {
            "lights", "engines", "gear_down",
            "flaps_pct", "on_ground", "spoilers_out"})
        self.assertEqual(len(cfg["engines"]), 2)

    def test_collector_pir_gets_acc_before_first_parts_frame(self):
        """桥还没给部件帧时，PIR 应答也必须带七键全量 ACC（含 engines）。

        pyfsd 的 `#SB`/`$CQ` 都是不透明组播，服务端采集器只能从应答报文本身
        取 engines；旧实现在 `_acfg_full is None` 时直接 return，于是 PI 应答
        让前三字段有值、engines 却恒 null（同场 swift 不会，因为它总有 parts）。
        """
        s = _session()
        s.aircraft_icao = "A320"
        s.airline_icao = "A32"
        s.engines = 2
        self.assertIsNone(s._acfg_full)
        with contextlib.ExitStack() as stack:
            stack.enter_context(_acc_on_pir_enabled())
            s._on_line("#SBatis_collector:SJX110:PIR")
        accs = [ln for ln in s._link.sent if ":ACC:" in ln]
        self.assertEqual(len(accs), 1, accs)
        self.assertIn(":atis_collector:ACC:", accs[0])
        cfg = json.loads(accs[0].split(":ACC:", 1)[1])["config"]
        self.assertEqual(set(cfg), {
            "lights", "engines", "gear_down",
            "flaps_pct", "on_ground", "spoilers_out"})
        self.assertEqual(len(cfg["engines"]), 2)

    def test_non_collector_pir_gets_no_acc(self):
        """普通玩家问 PIR 不应收到我们的 ACC（只对采集器开放）。"""
        s = _session()
        s.engines = 2
        s._acfg_full = {"engines": {"1": {"on": True}}}
        with contextlib.ExitStack() as stack:
            stack.enter_context(_acc_on_pir_enabled())
            s._on_line("#SBSJX110:SJX110:PIR")
        self.assertFalse([ln for ln in s._link.sent if ":ACC:" in ln])

    def test_only_collector_pir_is_remembered(self):
        """普通玩家的 PIR 不能顶掉采集器，否则换机型后 PI 发错目标。"""
        from xfly_client.fsd.session import is_pi_collector
        self.assertTrue(is_pi_collector("atis_collector"))
        self.assertTrue(is_pi_collector("ATIS"))
        self.assertFalse(is_pi_collector("SJX110"))
        s = _session()
        s._on_line("#SBatis_collector:SJX110:PIR")
        self.assertEqual(s._last_pi_requester, "atis_collector")
        s._on_line("#SBSJX110:SJX110:PIR")
        self.assertEqual(s._last_pi_requester, "atis_collector")


class TestFullAccWire(unittest.TestCase):
    def _prime(self, s: FsdSession) -> None:
        s.engines = 2
        s._acfg_full = {"lights": {"beacon_on": True},
                        "engines": {"1": {"on": True}, "2": {"on": True}},
                        "gear_down": True}

    def test_full_broadcast_goes_to_broadcast_only_by_default(self):
        """默认只发 `@94836`：同服务器上 engines 有值的客户端全部如此。"""
        s = _session()
        self._prime(s)
        s._broadcast_full_aircraft_config()
        targets = [line.split(":")[1] for line in s._link.sent]
        self.assertEqual(set(targets), {ACFG_BROADCAST_TO})
        flat = [ln for ln in s._link.sent if '"aircraft"' not in ln]
        self.assertEqual(len(flat), 1, "主报文只发一条（嵌套伴随另行统计）")

        cfg = json.loads(flat[0].split("ACC:", 1)[1])["config"]
        self.assertEqual(cfg["engines"]["1"], {"on": True})
        # 严格白名单：主报文里不得出现 aircraft 副本
        self.assertNotIn("aircraft", cfg)
        self.assertLessEqual(set(cfg), set(FsdSession.ACFG_CONFIG_KEYS))

    def test_full_broadcast_hits_server_first_when_ab_enabled(self):
        """A/B：XFLYSIM_ACC_SERVER=1 时 SERVER 在前（令牌吃紧先保 SERVER）。"""
        s = _session()
        self._prime(s)
        with server_target_enabled():
            s._broadcast_full_aircraft_config()
        targets = [line.split(":")[1] for line in s._link.sent]
        # 主报文 + 嵌套 accompany，各自 [SERVER, @94836]
        self.assertEqual(targets, [ACFG_SERVER_TARGET, ACFG_BROADCAST_TO])

    def test_full_broadcast_reaches_atis_collector_when_ab_enabled(self):
        """A/B：XFLYSIM_ACC_ATIS=1 时同一份 ACC 也投递给采集器本人。

        站点只对我们回 PI，采集器从没收到过我们的 ACC；对端 engines 有值
       的报文是点对点发的。打开开关后应同时覆盖广播和采集器两条路，
       且两份报文的 JSON 字节完全相同（只有收件人不同）。
        """
        s = _session()
        self._prime(s)
        with atis_target_enabled():
            s._broadcast_full_aircraft_config()
        targets = [line.split(":")[1] for line in s._link.sent]
        self.assertIn(ACFG_BROADCAST_TO, targets)
        self.assertIn("atis_collector", targets)

        flat = [ln for ln in s._link.sent if '"aircraft"' not in ln]
        self.assertEqual(len(flat), 2)
        payloads = {ln.split("ACC:", 1)[1] for ln in flat}
        self.assertEqual(len(payloads), 1, "两份 ACC 的 JSON 必须逐字节相同")
        cfg = json.loads(flat[0].split("ACC:", 1)[1])["config"]
        self.assertEqual(cfg["engines"]["1"], {"on": True})

    def test_full_broadcast_synthesizes_engines_when_missing(self):
        s = _session()
        s.engines = 2
        s._acfg_full = {"lights": {"beacon_on": True}}   # 桥没给 engines
        s._broadcast_full_aircraft_config()
        cfg = json.loads(s._link.sent[0].split("ACC:", 1)[1])["config"]
        self.assertEqual(cfg["engines"],
                         {"1": {"on": False}, "2": {"on": False}})

    def test_no_placeholder_skips_empty_full_acc(self):
        """XFLYSIM_ACC_NO_PLACEHOLDER=1：桥无部件帧时不发占位全量。

        占位报文（只有 engines 全关 + is_full_data）会把站点的
        engines/lights/onGround 钉死成初值，真值全量随后覆盖不上去。
        """
        s = _session()
        s.engines = 2
        self.assertIsNone(s._acfg_full)
        old = session_mod.ACC_NO_PLACEHOLDER
        try:
            session_mod.ACC_NO_PLACEHOLDER = True
            s._broadcast_full_aircraft_config()
            self.assertEqual(s._link.sent, [], "无部件帧时不应发占位 ACC")
            # 有真实部件数据时照常发
            self._prime(s)
            s._broadcast_full_aircraft_config()
            self.assertTrue(any(":ACC:" in ln for ln in s._link.sent))
        finally:
            session_mod.ACC_NO_PLACEHOLDER = old

    def test_full_broadcast_without_parts_frame_still_sends_engines(self):
        """重连后 `_acfg_full=None`（部件帧还没到）也必须发一条全量。

        旧实现在这里直接 return：登录后只有 PI 上线、一条 ACC 都没发，
        站点 engines 会一直 null 到下一次 60s 重播（或永远）。
        """
        s = _session()
        s.engines = 2
        s.aircraft_icao = "A320"
        s.livery_icao = "SWIFT_A672"
        self.assertIsNone(s._acfg_full)
        s.send_full_aircraft_config()
        sent = [ln for ln in s._link.sent
                if ln.startswith("$CQ") and f":{ACFG_BROADCAST_TO}:ACC:" in ln]
        self.assertTrue(sent, "必须有一条发往广播的全量 ACC")
        cfg = json.loads(sent[0].split("ACC:", 1)[1])["config"]
        self.assertEqual(len(cfg["engines"]), 2)
        self.assertNotIn("aircraft", cfg)

    def test_004_downgrade_self_heals(self):
        """004 误归因关闭 SERVER 通道后必须在重探时恢复，不能整会话失效。"""
        s = _session()
        self._prime(s)
        with server_target_enabled():
            s._broadcast_full_aircraft_config()
            self.assertTrue(s._maybe_disable_unsupported(pk.ERR_SYNTAX))
            self.assertFalse(s._acfg_server_ok)
            s._acfg_server_retry_at = time.monotonic() - 1.0
            s._link.sent.clear()
            s._resend_aircraft_info()
            self.assertTrue(s._acfg_server_ok, "到点必须重新探测 SERVER 通道")
            self.assertTrue(any(f":{ACFG_SERVER_TARGET}:ACC:" in ln
                                for ln in s._link.sent))

    def test_syntax_error_disables_server_target_only(self):
        s = _session()
        self._prime(s)
        with server_target_enabled():
            s._broadcast_full_aircraft_config()
            self.assertEqual(len(s._link.sent), 2)   # 主报文两条目标
            self.assertTrue(s._maybe_disable_unsupported(pk.ERR_SYNTAX))
            self.assertFalse(s._acfg_server_ok)
            s._link.sent.clear()
            s._broadcast_full_aircraft_config()
            self.assertEqual({ln.split(":")[1] for ln in s._link.sent},
                             {ACFG_BROADCAST_TO})
        # 位置类降级不受影响
        self.assertFalse(s._visual_pos_disabled)

    def test_caps_request_answered_with_acconfig(self):
        s = _session()
        s._on_line("$CQSERVER:SJX110:CAPS")
        self.assertTrue(any(":CAPS:" in ln and "ACCONFIG=1" in ln
                            for ln in s._link.sent))


class TestFullConfigOnEveryFrame(unittest.TestCase):
    """每次部件变化都发**完整七键** config（swift 同构），不是差分。

    2026-11-30 从同一台服务器抓到的对端 ACC（IFA310 / CSN6393 / CES5121）
    全是 `is_full_data:true` 的全量报文；而我们的差分一旦缺键，站点整块
    aircraft 部件区就停在旧值 —— 表现正是"engines 恒 null、flapsPct 恒 0"。
    """

    def _notify(self, s: FsdSession, parts: dict) -> None:
        s.notify_aircraft_parts(parts)

    @staticmethod
    def _accs(s: FsdSession) -> list:
        """[(目标, config)]：只取扁平 config 的主报文，跳过嵌套 engines 伴随报文。"""
        out = []
        for ln in s._link.sent:
            if ":ACC:" in ln and '"config"' in ln and '"aircraft"' not in ln:
                out.append((ln.split(":", 2)[1],
                            json.loads(ln.split("ACC:", 1)[1])["config"]))
        return out

    @staticmethod
    def _nested(s: FsdSession) -> list:
        """[(目标, config)]：嵌套 engines 的伴随报文（A/B 形状）。"""
        out = []
        for ln in s._link.sent:
            if ":ACC:" in ln and '"aircraft"' in ln:
                out.append((ln.split(":", 2)[1],
                            json.loads(ln.split("ACC:", 1)[1])["config"]))
        return out

    def test_one_full_acc_to_broadcast_per_change(self):
        s = _session()
        s.engines = 2
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": True}},
                         "gear_down": True})
        accs = self._accs(s)
        # 首帧：一条本帧全量 + 一条立即补发的全量重播，都只发广播
        self.assertEqual({to for to, _ in accs}, {"@94836"})
        self.assertEqual(len(accs), 2, "首帧必须伴随一次立即重播")
        cfg = accs[0][1]
        self.assertEqual(len(cfg["lights"]), 6, "站点只接受 6 灯，多一个键整条 ACC 被丢")
        # engines 默认对齐 swift：对象形状 + on:true
        self.assertEqual(cfg["engines"]["1"], {"on": True})
        self.assertNotIn("aircraft", cfg)

    def test_nested_companion_optional(self):
        """嵌套 engines 伴随报文是可选实验（默认关）：18:43 实测站点不读它。"""
        s = _session()
        s.engines = 2
        old = session_mod.ACC_NEST_ENGINES
        session_mod.ACC_NEST_ENGINES = True
        try:
            self._notify(s, {"lights": {"beacon_on": True},
                             "engines": {"1": {"on": True}, "2": {"on": True}},
                             "gear_down": True})
        finally:
            session_mod.ACC_NEST_ENGINES = old
        nested = self._nested(s)
        self.assertTrue(nested)
        self.assertEqual(nested[0][1]["aircraft"]["engines"],
                         {"1": {"on": True}, "2": {"on": True}})
        self.assertIn("gear_down", nested[0][1], "伴随报文要带部件，不能只剩 engines")

    def test_acc_json_keys_are_sorted_like_swift(self):
        """ACC 的 JSON 键必须按字母序（与 swift 的 QJsonObject 逐字节同构）。"""
        s = _session()
        s.engines = 2
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": True}},
                         "gear_down": True, "flaps_pct": 25,
                         "on_ground": True, "spoilers_out": False})
        line = [ln for ln in s._link.sent if ":ACC:" in ln][0]
        payload = line.split("ACC:", 1)[1]
        self.assertTrue(payload.startswith('{"config":{"engines"'), payload)
        keys = list(json.loads(payload)["config"])
        self.assertEqual(keys, sorted(keys))
        self.assertEqual(keys, ["engines", "flaps_pct", "gear_down",
                                "lights", "on_ground", "spoilers_out"])

    def test_later_frames_repeat_unchanged_fields(self):
        """第二帧只变襟翼：全量里仍必须带 lights/engines/gear。"""
        s = _session()
        s.engines = 2
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": True}},
                         "gear_down": True, "flaps_pct": 0})
        s._link.sent.clear()
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": True}},
                         "gear_down": True, "flaps_pct": 35})
        cfg = self._accs(s)[0][1]
        self.assertEqual(cfg["flaps_pct"], 35)
        self.assertIs(cfg["gear_down"], True)
        self.assertIs(cfg["lights"]["beacon_on"], True)
        self.assertEqual(cfg["engines"]["2"], {"on": True})

    def test_engine_state_survives_engine_less_frame(self):
        """桥某一帧没给引擎状态时，沿用上一次真实状态（不能变全关）。"""
        s = _session()
        s.engines = 2
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": True}},
                         "flaps_pct": 0})
        s._link.sent.clear()
        self._notify(s, {"lights": {"beacon_on": True}, "flaps_pct": 35})
        cfg = self._accs(s)[0][1]
        self.assertEqual(cfg["engines"]["1"], {"on": True})
        self.assertEqual(cfg["engines"]["2"], {"on": True})

    def test_engine_change_is_reported(self):
        """引擎状态变化能传到 ACC（关掉 force_on 才看得到 on 翻转）。"""
        import xfly_client.fsd.session as session_mod
        old = session_mod.ACC_ENGINE_FORCE_ON
        session_mod.ACC_ENGINE_FORCE_ON = False
        try:
            s = _session()
            s.engines = 2
            self._notify(s, {"lights": {"beacon_on": True},
                             "engines": {"1": {"on": True}, "2": {"on": True}},
                             "flaps_pct": 0})
            s._link.sent.clear()
            self._notify(s, {"lights": {"beacon_on": True},
                             "engines": {"1": {"on": True}, "2": {"on": False}},
                             "flaps_pct": 0})
            cfg = self._accs(s)[0][1]
            self.assertEqual(cfg["engines"]["2"], {"on": False})
            self.assertNotIn("aircraft", cfg)
        finally:
            session_mod.ACC_ENGINE_FORCE_ON = old


if __name__ == "__main__":
    unittest.main()