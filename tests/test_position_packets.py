import unittest

from xfly_client.fsd import packet as pk
from xfly_client.fsd.parser import parse, try_get_pilot_position


class TestPositionPackets(unittest.TestCase):
    def test_interim_roundtrip(self):
        line = pk.interim_position("SJX110", 31.2, 121.34, 47, 12, 123456)
        self.assertTrue(line.startswith("#SBSJX110:ALL:VI:"))
        p = parse(line)
        self.assertEqual(p.kind, "#SB")
        self.assertEqual(p.type, "VI")
        pp = try_get_pilot_position(p)
        self.assertIsNotNone(pp)
        self.assertEqual(pp.callsign, "SJX110")
        self.assertAlmostEqual(pp.lat, 31.2)
        self.assertAlmostEqual(pp.lon, 121.34)
        self.assertEqual(pp.alt_ft, 47)
        self.assertEqual(pp.gs_kt, 12)
        self.assertEqual(pp.pbh, 123456)

    def test_visual_roundtrip(self):
        line = pk.visual_position(
            "SJX110", 31.2, 121.34, 47.0, 0.0, 2,
            44.2, -1.8, 0.0, nose_gear=1.0)
        self.assertTrue(line.startswith("^SJX110:"))
        p = parse(line)
        self.assertEqual(p.kind, "^")
        pp = try_get_pilot_position(p)
        self.assertIsNotNone(pp)
        self.assertEqual(pp.callsign, "SJX110")
        self.assertAlmostEqual(pp.lat, 31.2)
        self.assertAlmostEqual(pp.lon, 121.34)
        self.assertEqual(pp.alt_ft, 47)
        self.assertAlmostEqual(pp.agl_ft, 0.0)
        self.assertEqual(pp.pbh, 2)
        self.assertTrue(pp.on_ground)


class TestVisualRateAxes(unittest.TestCase):
    """`^` 的角速度三元组必须按 pitch→heading→bank 的线序落位。

    2026-12-02：发送端把 (p, r, q) 原样塞进这个三元组，对端拿到的
    pitchRate 其实是滚转率、bankRate 其实是俯仰率 —— 外推时"滚转率驱动
    俯仰、俯仰率驱动滚转"，转弯/颠簸里机头一秒钟上下点几次，MSFS 侧看
    AI 机就是"整机一抖一抖 + 姿态发飘"。
    """

    def test_rate_axes_roundtrip(self):
        q, r, p = 0.031, 0.117, -0.052     # 俯仰 / 偏航 / 滚转（rad/s）
        line = pk.visual_position(
            "SJX110", 31.2, 121.34, 3000.0, 0.0, 0,
            10.0, 0.0, -5.0,
            pitch_rate=q, heading_rate=r, bank_rate=p)
        pp = try_get_pilot_position(parse(line))
        self.assertAlmostEqual(pp.q_rate, q, 4)   # 第 9 字段 = 俯仰率
        self.assertAlmostEqual(pp.r_rate, r, 4)   # 第 10 字段 = 偏航率
        self.assertAlmostEqual(pp.p_rate, p, 4)   # 第 11 字段 = 滚转率

    def test_session_packs_qrp_order(self):
        """model.py 组 rates_rad 时必须按 (q, r, p) —— 与线序同源。"""
        import pathlib
        src = (pathlib.Path(__file__).resolve().parent.parent
               / "xfly_client" / "model.py").read_text(encoding="utf-8")
        head = src.split("rates_rad=(", 1)[1].split("vel_valid=", 1)[0]
        order = sorted(['"p_rate"', '"q_rate"', '"r_rate"'],
                       key=head.index)
        self.assertEqual(order, ['"q_rate"', '"r_rate"', '"p_rate"'],
                         "rates_rad 必须按 (q, r, p) 传参，否则对端轴系错位")


if __name__ == "__main__":
    unittest.main()
