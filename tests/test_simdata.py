"""Euroscope SIMDATA（docs/FSD_PROTOCOL.md §12.2）客户端实现回归。

覆盖：
  1. 订阅请求线序 `$CQ<呼号>:@94835:SIMDATA:1`，登录完成即发送；
  2. SIMDATA 18 字段解析（含 pitch/bank 反号还原、灯光位标志）；
  3. 会话分发：数据行 → on_simdata_received，并参与 Ref T297 偏移追踪；
  4. 模型层消费：位置/姿态/部件入 PlayerTrack，model/livery 只补位不覆盖。
"""
from __future__ import annotations

import unittest
from unittest.mock import MagicMock

from xfly_client.fsd import packet as pk
from xfly_client.fsd.parser import (
    ParsedPacket, SimData, parse, simdata_lights, try_get_simdata,
)
from xfly_client.fsd.session import FsdSession, STATE_ONLINE
from xfly_client.aircraft_profile import SOURCE_FSD
from xfly_client.model import NetworkModel, PlayerTrack


class _FakeLink:
    def __init__(self) -> None:
        self.connected = True
        self.sent: list[str] = []
        self.closed = False

    def send(self, line: str) -> None:
        self.sent.append(line)

    def close(self) -> None:
        self.closed = True
        self.connected = False


def _session(callsign: str = "SJX110") -> FsdSession:
    s = FsdSession("127.0.0.1", 6809, callsign, "12345", "pw", "Tester", 16)
    s._link = _FakeLink()
    s.on_log = None
    s.state = STATE_ONLINE
    return s


# 一条完整 18 字段 SIMDATA 数据行（B738，灯光 taxi+beacon=0x42=66，
# gear 100%，pitch/bank 按线上约定与真实姿态反号；数值字段均为十进制文本）
SIMDATA_LINE = (
    "SIMDATA::CCA1234:B738:CCA:1700000000000:"
    "31.1434:121.8052:25000:270.5:-3.25:2.10:440:0:100:85:0:0.0:66"
)


class TestRequest(unittest.TestCase):
    def test_request_line_format(self):
        self.assertEqual(pk.simdata_request("SJX110"),
                         "$CQSJX110:@94835:SIMDATA:1")

    def test_sent_on_start_reporting(self):
        s = _session()
        s.start_reporting()
        self.assertIn(pk.simdata_request(s.callsign), s._link.sent)


class TestParse(unittest.TestCase):
    def test_parse_full_line(self):
        p = parse(SIMDATA_LINE)
        self.assertEqual(p.kind, "SIMDATA")
        self.assertEqual(p.from_, "CCA1234")
        sd = try_get_simdata(p)
        self.assertIsNotNone(sd)
        self.assertEqual(sd.callsign, "CCA1234")
        self.assertEqual(sd.model, "B738")
        self.assertEqual(sd.livery, "CCA")
        self.assertAlmostEqual(sd.lat, 31.1434)
        self.assertAlmostEqual(sd.lon, 121.8052)
        self.assertEqual(sd.alt_ft, 25000)
        self.assertAlmostEqual(sd.heading, 270.5)
        # 线上 -3.25 → 真实 bank 3.25；线上 2.10 → 真实 pitch -2.10
        self.assertAlmostEqual(sd.bank, 3.25)
        self.assertAlmostEqual(sd.pitch, -2.10)
        self.assertEqual(sd.gs_kt, 440)
        self.assertFalse(sd.on_ground)
        self.assertAlmostEqual(sd.gear_pct, 100.0)
        self.assertAlmostEqual(sd.thrust_pct, 85.0)
        self.assertEqual(sd.lights_flags, 66)  # taxi(0x40)+beacon(0x02)

    def test_lights_flags(self):
        flags = (0x008 | 0x002 | 0x020 | 0x040 | 0x004
                 | 0x200 | 0x080 | 0x400)
        lights = simdata_lights(flags)
        self.assertTrue(all(lights.values()))
        lights0 = simdata_lights(0)
        self.assertFalse(any(lights0.values()))
        # 单独一个位
        self.assertEqual(simdata_lights(0x008),
                         {"nav_on": True, "beacon_on": False,
                          "landing_on": False, "taxi_on": False,
                          "strobe_on": False, "logo_on": False,
                          "recognition_on": False, "cabin_on": False})

    def test_malformed_lines(self):
        # 字段不足
        p = parse("SIMDATA::CCA1:B738:CCA")
        self.assertIsNone(try_get_simdata(p))
        # 数字字段坏值
        p = parse("SIMDATA::CCA1:B738:CCA:ts:latX:121:0:0:0:0:0:0:0:0:0:0:0.0:0")
        self.assertIsNone(try_get_simdata(p))


class TestSessionDispatch(unittest.TestCase):
    def test_dispatch_calls_callback_and_offset_tracking(self):
        s = _session()
        seen: list[SimData] = []
        s.on_simdata_received = seen.append
        s._on_line(SIMDATA_LINE)
        self.assertEqual(len(seen), 1)
        self.assertEqual(seen[0].callsign, "CCA1234")
        # Ref T297：SIMDATA 也算位置 fix（首次只记 last，第二次入样本表）
        self.assertIn("CCA1234", s._last_position_fix)
        s._on_line(SIMDATA_LINE)
        self.assertIn("CCA1234", s._offset_times)

    def test_own_callsign_still_dispatched_to_session_callback(self):
        """会话层不滤自己的呼号（模型层负责），保持与其他位置包一致。"""
        s = _session(callsign="CCA1234")
        seen: list[SimData] = []
        s.on_simdata_received = seen.append
        s._on_line(SIMDATA_LINE)
        self.assertEqual(len(seen), 1)


class TestModelConsume(unittest.TestCase):
    def _bare_model(self) -> NetworkModel:
        m = NetworkModel.__new__(NetworkModel)
        m.my_callsign = "SJX110"
        m._players = {}
        m._pl_last_seen = {}
        import threading
        m._gate = threading.RLock()
        m._notify_roster_changed = MagicMock()
        m._log = MagicMock()
        return m

    def _sd(self, **kw) -> SimData:
        base = dict(callsign="CCA1234", model="B738", livery="CCA",
                    lat=31.1434, lon=121.8052, alt_ft=25000,
                    heading=270.5, bank=3.25, pitch=-2.10, gs_kt=440,
                    on_ground=False, gear_pct=100.0,
                    lights_flags=0x008 | 0x020 | 0x004)
        base.update(kw)
        return SimData(**base)

    def test_creates_track_and_updates_state(self):
        m = self._bare_model()
        m._on_simdata_received(self._sd())
        tr = m._players.get("CCA1234")
        self.assertIsNotNone(tr)
        self.assertTrue(tr.has_pos)
        self.assertAlmostEqual(tr.heading, 270.5)
        self.assertAlmostEqual(tr.pitch, -2.10)
        self.assertAlmostEqual(tr.bank, 3.25)
        self.assertEqual(tr.gs_kt, 440)
        self.assertFalse(tr.on_ground)
        # 新玩家 → 立即推 roster
        m._notify_roster_changed.assert_called_once()

    def test_identity_fills_only_when_empty(self):
        m = self._bare_model()
        tr = PlayerTrack(callsign="CCA1234")
        tr.aircraft = "A320"          # PI 已识别：不得覆盖
        tr.livery = "B-6236"          # PI LIVERY 承载注册号：不得覆盖
        m._players["CCA1234"] = tr
        m._on_simdata_received(self._sd())
        self.assertEqual(tr.aircraft, "A320")
        self.assertEqual(tr.livery, "B-6236")

    def test_identity_fills_empty_fields(self):
        m = self._bare_model()
        m._on_simdata_received(self._sd())
        tr = m._players["CCA1234"]
        self.assertEqual(tr.aircraft, "B738")
        self.assertEqual(tr.livery, "CCA")

    def test_parts_merged_and_gear(self):
        m = self._bare_model()
        m._on_simdata_received(self._sd(gear_pct=100.0))
        parts = m._players["CCA1234"].parts
        lights = parts.get("lights", {})
        self.assertTrue(lights.get("nav_on"))
        self.assertTrue(lights.get("landing_on"))
        self.assertTrue(lights.get("strobe_on"))
        self.assertFalse(lights.get("beacon_on"))
        self.assertTrue(parts.get("gear_down"))
        self.assertEqual(parts.get("parts_source"), SOURCE_FSD)
        # 已有部件（ACC 襟翼）不被 SIMDATA 清掉
        tr = m._players["CCA1234"]
        tr.parts["flaps_pct"] = 25
        m._on_simdata_received(self._sd(gear_pct=0.0))
        self.assertEqual(tr.parts.get("flaps_pct"), 25)
        self.assertFalse(tr.parts.get("gear_down"))

    def test_ghost_gate_and_own_callsign(self):
        m = self._bare_model()
        m._on_simdata_received(self._sd(lat=0.0, lon=0.0))
        self.assertEqual(m._players, {})
        m._on_simdata_received(self._sd(callsign="SJX110"))
        self.assertEqual(m._players, {})


if __name__ == "__main__":
    unittest.main()
