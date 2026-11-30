"""上报线序回归：PI 四字段齐全、全量 ACC 同时进服务器、被拒自动降级。

这是"站点 JSON 某字段恒 null"这类问题的**线级**防线：不验证服务器怎么想，
只验证我们真的把四个字段按契约发出去了、并且 ACC 走的是两条通道。
"""

import json
import time
import unittest

from xfly_client.fsd import packet as pk
from xfly_client.fsd.session import (
    ACFG_BROADCAST_TO, ACFG_SERVER_TARGET, STATE_ONLINE, FsdSession,
)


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
        # LIVERY 必须是纯 `SWIFT_A<id>`：服务器按严格形状反查机型，
        # 带尾号后缀会让整条 aircraft 段被静默丢弃（四字段全 null）。
        # 尾号只走 REG=，站点 registration 字段照常有值。
        for key in ("EQUIPMENT=A320", "AIRLINE=SJX", "LIVERY=SWIFT_A672",
                    "ENGINES=2", "REG=B-8493"):
            self.assertIn(key, line)
        self.assertNotIn("LIVERY=SWIFT_A672-B-8493", line)

    def test_pi_engines_fall_back_to_aircraft_db(self):
        """桥给 0 台时靠机型库兜底，PI 里不许缺 ENGINES。"""
        s = _session()
        s.aircraft_icao = "B744"
        s.airline_icao = "SJX"
        s.engines = 0
        self.assertIn("ENGINES=4", s._pi_line("SERVER"))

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

    def test_livery_never_carries_registration(self):
        """默认不带尾号后缀：严格服务器对 LIVERY 的 A<id> 反查不容忍。"""
        s = _session()
        s.aircraft_icao = "A320"
        s.registration = "B-8493"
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
        self.assertIn("ENGINES=2", s._pi_line("SERVER"))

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
        """令牌桶空时 SERVER 那条也必须发出去（engines 唯一来源）。"""
        s = _session()
        s.engines = 2
        s._acfg_full = {"engines": {"1": {"on": True}}}
        s._acfg_tokens = 0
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

    def test_full_broadcast_targets_server_and_broadcast(self):
        s = _session()
        self._prime(s)
        s._broadcast_full_aircraft_config()
        targets = [line.split(":")[1] for line in s._link.sent]
        # SERVER 必须在前：令牌桶被增量吃紧时优先保住 engines 的唯一通道
        self.assertEqual(targets, [ACFG_SERVER_TARGET, ACFG_BROADCAST_TO])

        cfg = json.loads(s._link.sent[0].split("ACC:", 1)[1])["config"]
        self.assertIs(cfg["is_full_data"], True)
        self.assertEqual(cfg["engines"]["1"]["on"], True)
        # 严格白名单：不得出现 aircraft 副本（服务器会整条丢弃）
        self.assertNotIn("aircraft", cfg)
        self.assertLessEqual(set(cfg), set(FsdSession.ACFG_CONFIG_KEYS))

    def test_full_broadcast_synthesizes_engines_when_missing(self):
        s = _session()
        s.engines = 2
        s._acfg_full = {"lights": {"beacon_on": True}}   # 桥没给 engines
        s._broadcast_full_aircraft_config()
        cfg = json.loads(s._link.sent[0].split("ACC:", 1)[1])["config"]
        self.assertEqual(cfg["engines"], {"1": {"on": False}, "2": {"on": False}})

    def test_full_broadcast_without_parts_frame_still_sends_engines(self):
        """重连后 `_acfg_full=None`（部件帧还没到）也必须发 SERVER 全量。

        旧实现在这里直接 return：登录后只有 PI 上线、一条 SERVER ACC 都没发，
        站点 engines 会一直 null 到下一次 60s 重播（或永远）。
        """
        s = _session()
        s.engines = 2
        s.aircraft_icao = "A320"
        s.livery_icao = "SWIFT_A672"
        self.assertIsNone(s._acfg_full)
        s.send_full_aircraft_config()
        server = [ln for ln in s._link.sent
                  if ln.startswith("$CQ") and f":{ACFG_SERVER_TARGET}:ACC:" in ln]
        self.assertTrue(server, "必须有一条发往 SERVER 的全量 ACC")
        cfg = json.loads(server[0].split("ACC:", 1)[1])["config"]
        self.assertTrue(cfg["is_full_data"])
        self.assertEqual(len(cfg["engines"]), 2)
        self.assertNotIn("aircraft", cfg)

    def test_004_downgrade_self_heals(self):
        """004 误归因关闭 SERVER 通道后必须在重探时恢复，不能整会话失效。"""
        s = _session()
        self._prime(s)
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
        s._broadcast_full_aircraft_config()
        self.assertEqual(len(s._link.sent), 2)
        self.assertTrue(s._maybe_disable_unsupported(pk.ERR_SYNTAX))
        self.assertFalse(s._acfg_server_ok)
        s._link.sent.clear()
        s._broadcast_full_aircraft_config()
        self.assertEqual([ln.split(":")[1] for ln in s._link.sent],
                         [ACFG_BROADCAST_TO])
        # 位置类降级不受影响
        self.assertFalse(s._visual_pos_disabled)

    def test_caps_request_answered_with_acconfig(self):
        s = _session()
        s._on_line("$CQSERVER:SJX110:CAPS")
        self.assertTrue(any(":CAPS:" in ln and "ACCONFIG=1" in ln
                            for ln in s._link.sent))


class TestIncrementalAccWire(unittest.TestCase):
    """增量 ACC 的独立性：非引擎字段的变化不得携带 engines。

    swift/vPilot 与自家客户端都按字段合并增量（is_full_data=false）；
    注入全关 engines 掩码会把对端引擎错画成关车 —— 任何灯光/襟翼/
    起落架变化都会殃及引擎上报。站点 engines 只来自全量（直发 SERVER），
    与增量无关。
    """

    def _notify(self, s: FsdSession, parts: dict) -> None:
        s.notify_aircraft_parts(parts)

    @staticmethod
    def _accs(s: FsdSession) -> list:
        """[(目标, config)]：增量现在同时发 SERVER 与广播，要按目标看。"""
        out = []
        for ln in s._link.sent:
            if ":ACC:" in ln:
                to = ln.split(":", 2)[1]
                out.append((to, json.loads(ln.split("ACC:", 1)[1])["config"]))
        return out

    def test_first_frame_also_sends_full_to_server(self):
        s = _session()
        s.engines = 2
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": True}},
                         "gear_down": True})
        cfgs = [c for _, c in self._accs(s)]
        self.assertTrue(cfgs)
        full = [c for c in cfgs if c.get("is_full_data")]
        self.assertTrue(full, "首帧部件必须伴随一条全量 ACC（SERVER 端 engines 来源）")
        # 全量里的 engines 是真实状态，不是全关掩码
        self.assertIs(full[0]["engines"]["1"]["on"], True)

    def test_acc_json_keys_are_sorted_like_swift(self):
        """ACC 的 JSON 键必须按字母序（与 swift 的 QJsonObject 逐字节同构）。

        服务器是私有实现；2026-11-30 真机里我们与参考客户端唯一的剩余差异
        就是这个键序（我们原来是插入序，`is_full_data` 打头）。JSON 语义等价，
        但若服务端用前缀/字符串匹配取字段，插入序就取不到 engines。
        """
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
                                "is_full_data", "lights", "on_ground",
                                "spoilers_out"])

    def test_flaps_increment_keeps_last_engine_state(self):
        s = _session()
        s.engines = 2
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": True}},
                         "flaps_pct": 0})
        s._link.sent.clear()
        # 襟翼变化（引擎状态不变）→ 增量必须沿用上次真实引擎状态：
        # 站点只认 ACC 的 engines，缺键会冲掉已存值；注入全关又会误画对端 AI。
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": True}},
                         "flaps_pct": 35})
        accs = self._accs(s)
        # 增量也直发 SERVER（站点 aircraft 的部件字段是活数据，只吃增量流）
        self.assertEqual([to for to, _ in accs], ["SERVER", "@94836"])
        self.assertEqual(accs[0][1], accs[1][1])
        cfg = accs[0][1]
        self.assertEqual(cfg.get("flaps_pct"), 35)
        self.assertIs(cfg["engines"]["1"]["on"], True)
        self.assertIs(cfg["engines"]["2"]["on"], True)
        self.assertNotIn("aircraft", cfg)

    def test_engine_change_increment_carries_true_state(self):
        s = _session()
        s.engines = 2
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": True}},
                         "flaps_pct": 0})
        s._link.sent.clear()
        self._notify(s, {"lights": {"beacon_on": True},
                         "engines": {"1": {"on": True}, "2": {"on": False}},
                         "flaps_pct": 0})
        accs = self._accs(s)
        self.assertEqual([to for to, _ in accs], ["SERVER", "@94836"])
        self.assertIs(accs[0][1]["engines"]["2"]["on"], False)
        # 严格白名单：不得出现 aircraft 副本
        self.assertNotIn("aircraft", accs[0][1])


if __name__ == "__main__":
    unittest.main()