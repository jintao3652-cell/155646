"""位置保真回归：真速度向量、冻结即零速、压力高度基准。

对应实现见:
  docs/位置保真-三家对拍与整改.md
  xfly_client/fsd/parser.py::_visual_velocity
  xfly_client/fsd/session.py::update_flight_state
  xfly_client/model.py::_on_xconnect_flight_data
"""

import unittest

from xfly_client.fsd import packet as pk
from xfly_client.fsd.parser import parse, try_get_pilot_position
from xfly_client.fsd.session import FsdSession


class TestVisualVelocity(unittest.TestCase):
    """`^` 包的速度向量：线序、轴系、精度。"""

    def test_velocity_roundtrip_axes(self):
        line = pk.visual_position(
            "SJX110", 31.2, 121.34, 1000.0, 500.0, 2,
            65.0, 2.5, -12.0, 0.01, 0.02, 0.03, 1.0)
        pp = try_get_pilot_position(parse(line))
        self.assertIsNotNone(pp)
        self.assertTrue(pp.has_vel)
        # 轴系：+东 / +上 / +南
        self.assertAlmostEqual(pp.vx, 65.0, places=3)
        self.assertAlmostEqual(pp.vy, 2.5, places=3)
        self.assertAlmostEqual(pp.vz, -12.0, places=3)
        # swift 线序：pitchRate → headingRate → bankRate
        self.assertAlmostEqual(pp.q_rate, 0.01, places=3)   # pitch
        self.assertAlmostEqual(pp.r_rate, 0.02, places=3)   # heading
        self.assertAlmostEqual(pp.p_rate, 0.03, places=3)   # bank

    def test_velocity_survives_roundtrip_precision(self):
        """速度保留 4 位小数：低于 0.1 m/s 的角速度不能被舍成 0。"""
        pp = try_get_pilot_position(parse(pk.visual_position(
            "A", 0.0, 0.0, 100.0, 100.0, 0, 0.0, 0.0, 0.0,
            0.0004, 0.0004, 0.0004)))
        self.assertAlmostEqual(pp.q_rate, 0.0004, places=4)

    def test_at_packet_carries_no_velocity(self):
        """`@` 没有速度字段 → has_vel=False（必须与"零速"区分）。"""
        pp = try_get_pilot_position(parse(pk.pilot_position(
            "SJX110", "N", "2000", 3, 31.2, 121.34, 1000, 250, 12345)))
        self.assertIsNotNone(pp)
        self.assertFalse(pp.has_vel)
        self.assertEqual((pp.vx, pp.vy, pp.vz), (0.0, 0.0, 0.0))

    def test_truncated_visual_packet_degrades_to_unknown(self):
        """老对端只发到 pbh 字段 → 无速度，不能崩也不能当成零速。"""
        pp = try_get_pilot_position(parse("^ABCD:31.2:121.3:1000.0:500.0:2"))
        self.assertIsNotNone(pp)
        self.assertFalse(pp.has_vel)


class TestFrozenZeroVelocity(unittest.TestCase):
    """冻结（暂停/回放）必须让速度归零；未知速度必须标记而不是当零。"""

    def _new_session(self):
        # update_flight_state 是纯状态赋值，不需要真实网络连接
        return object.__new__(FsdSession)

    def _update(self, s, **kw):
        args = dict(lat=31.2, lon=121.34, alt_true_ft=1000, gs_kt=250,
                    pitch_deg=1.0, bank_deg=2.0, heading_deg=90.0, corr_ft=0,
                    xpdr_mode="N", squawk="2000")
        args.update(kw)
        s.update_flight_state(args.pop("lat"), args.pop("lon"),
                              args.pop("alt_true_ft"), args.pop("gs_kt"),
                              args.pop("pitch_deg"), args.pop("bank_deg"),
                              args.pop("heading_deg"), args.pop("corr_ft"),
                              args.pop("xpdr_mode"), args.pop("squawk"),
                              **args)

    def test_paused_clears_velocity(self):
        s = self._new_session()
        self._update(s, vel_ms=(70.0, 2.0, -5.0), rates_rad=(0.1, 0.2, 0.3),
                     vel_valid=True, paused=True)
        self.assertEqual(s._vel_ms, (0.0, 0.0, 0.0))
        self.assertEqual(s._rates_rad, (0.0, 0.0, 0.0))
        # "确实没在动"是可信的零，不是"未知"
        self.assertTrue(s._vel_valid)

    def test_replay_clears_velocity(self):
        s = self._new_session()
        self._update(s, vel_ms=(70.0, 0.0, 0.0), vel_valid=True, replay=True)
        self.assertEqual(s._vel_ms, (0.0, 0.0, 0.0))

    def test_velocity_kept_when_running(self):
        s = self._new_session()
        self._update(s, vel_ms=(70.0, 2.0, -5.0), rates_rad=(0.1, 0.2, 0.3),
                     vel_valid=True)
        self.assertEqual(s._vel_ms, (70.0, 2.0, -5.0))
        self.assertEqual(s._rates_rad, (0.1, 0.2, 0.3))
        self.assertFalse(s._sim_paused)

    def test_unknown_velocity_is_not_zero_speed(self):
        """桥没采到速度时 vel_valid=False：上层要退回合成，不能当零速。"""
        s = self._new_session()
        self._update(s, vel_ms=(0.0, 0.0, 0.0), vel_valid=False)
        self.assertFalse(s._vel_valid)


class TestPlaneInfoUnaffected(unittest.TestCase):
    """回归护栏：位置改动不应影响 PI 的四个字段。"""

    def test_plane_info_still_has_equipment(self):
        line = pk.plane_info("SJX110", "SERVER", "A320", "SJX", "SWIFT_A1",
                             "B-1234", 2)
        self.assertIn("EQUIPMENT=A320", line)
        self.assertIn("AIRLINE=SJX", line)
        self.assertIn("LIVERY=SWIFT_A1", line)


class TestAirlineDerivation(unittest.TestCase):
    """CSL 涂装匹配用的航司码：不能被 swift 的内部 LIVERY 串污染。

    实测故障：CXA（厦门航空）的 A321 被挂成 Santa Xpress。根因之一是
    `_derive_airline` 在对端 PI 缺 `AIRLINE=` 时取 `LIVERY[:4]`，而 swift 的
    LIVERY 是 `SWIFT_A10765` —— 得到 `SWIF` 这个不存在的航司码，CSL 库必然
    匹配落空，最后落到"同机型随机真实航司涂装"。
    """

    def test_callsign_prefix_beats_swift_livery(self):
        from xfly_client.model import PlayerTrack, _derive_airline
        tr = PlayerTrack(callsign="CXA8563")
        tr.livery = "SWIFT_A10765"
        self.assertEqual(_derive_airline(tr), "CXA")

    def test_pi_airline_wins(self):
        from xfly_client.model import PlayerTrack, _derive_airline
        tr = PlayerTrack(callsign="CXA8563")
        tr.airline = "CXA"
        self.assertEqual(_derive_airline(tr), "CXA")

    def test_plain_livery_code_still_usable(self):
        from xfly_client.model import PlayerTrack, _derive_airline
        tr = PlayerTrack(callsign="1")     # 呼号给不出三字码
        tr.livery = "CCA"
        self.assertEqual(_derive_airline(tr), "CCA")

    def test_swift_livery_never_becomes_airline(self):
        from xfly_client.model import PlayerTrack, _derive_airline
        tr = PlayerTrack(callsign="1")
        tr.livery = "SWIFT_A10765"
        self.assertEqual(_derive_airline(tr), "")


if __name__ == "__main__":
    unittest.main()