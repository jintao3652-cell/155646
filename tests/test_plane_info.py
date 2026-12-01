"""PI:GEN 报文（packet.plane_info）的槽位回归测试。

背景：XFlySim 服务器对 PI 组的 livery/engines **按位置**解析
（第 3 键 = LIVERY，第 4 键 = ENGINES）。两种实测过的 engines=null 路径：

  ① REG 插在 ENGINES 前面 → 第 4 键是 REG → 解析不出数字 → engines null；
  ② LIVERY 缺失（机型反查不到 swift id，如 MSFS 的 ATCCOM 占位符）时
     仍发 ENGINES → ENGINES 顶到 LIVERY 的槽位 → 第 4 键是 REG →
     engines null（fsd.log 23:13 会话实证）。

所以规则是：**只有 EQUIPMENT 与 LIVERY 都有值时才发 PI**，且 ENGINES
固定排在第 4 槽、REG 永远最后。LIVERY 缺失时整条不发 —— 省略 ENGINES
一样会让 REG 顶进第 4 槽（engines=null），残缺 PI 还可能覆盖站点记录。
engines 的真值来源是全量 ACC 的 `config.aircraft.engines`，PI 的 ENGINES
只是占位。
"""

import unittest

from xfly_client.fsd import packet


def _keys(line: str) -> list[str]:
    """取 PI:GEN 报文的键列表（不含头三段 #SB<cs>:<to>:PI:GEN）。"""
    return line.split(":PI:GEN:", 1)[1].split(":")


class TestPlaneInfoEnginesSlot(unittest.TestCase):
    def test_engines_follows_livery(self):
        line = packet.plane_info("T1", "SERVER", "A320", "SJX",
                                 "SWIFT_A672", "B-6419", 2)
        keys = _keys(line)
        self.assertEqual(keys,
                         ["EQUIPMENT=A320", "AIRLINE=SJX",
                          "LIVERY=SWIFT_A672", "ENGINES=2", "REG=B-6419"])

    def test_no_livery_returns_empty(self):
        """LIVERY 缺失时整条不发送：省 ENGINES 仍会让 REG 顶进第 4 槽。"""
        line = packet.plane_info("T1", "SERVER", "ATCCOM", "SJX",
                                 "", "B-6419", 2)
        self.assertEqual(line, "")

    def test_zero_engines_keeps_slot(self):
        """台数未知时必须发 `ENGINES=0`，绝不能省略（2026-11-29 修）。

        省略的后果：REG 顶到第 4 槽 → 服务器按位置转数字失败 → engines null，
        与"根本没上报"同症状。0 在本协议里 = 未知，保住槽位才有下一次覆盖的
        机会；真正消灭 0 的是 `aircraft_db.resolve_engines()` 的四级兜底。
        """
        line = packet.plane_info("T1", "SERVER", "A320", "SJX",
                                 "SWIFT_A672", "B-6419", 0)
        keys = _keys(line)
        self.assertEqual(keys,
                         ["EQUIPMENT=A320", "AIRLINE=SJX",
                          "LIVERY=SWIFT_A672", "ENGINES=0", "REG=B-6419"])
        # 关键不变量：REG 永远是最后一键，第 4 槽永远是数字
        self.assertEqual(keys[3].split("=")[0], "ENGINES")
        self.assertTrue(keys[3].split("=")[1].isdigit())

    def test_empty_equipment_returns_empty(self):
        """EQUIPMENT 缺失会让槽位左移；残缺 PI 一律不发。"""
        line = packet.plane_info("T1", "SERVER", "", "SJX",
                                 "SWIFT_A672", "B-6419", 2)
        self.assertEqual(line, "")

    def test_no_equipment_no_livery_returns_empty(self):
        """机型完全未知时整条不发送：残缺 PI 会覆盖服务器已有的正确记录。

        实测 fsd.log 18:17:29：`PI:GEN:AIRLINE=SJX` 让站点 equipment/livery/
        engines 全变 null（只剩 airline）。返回空串由 _send 跳过。
        """
        self.assertEqual(
            packet.plane_info("SJX110", "SERVER", "", "SJX", "", "B-8493", 2),
            "")
        # 只有尾号、连航司都没有，同样不发送
        self.assertEqual(
            packet.plane_info("SJX110", "SERVER", "", "", "", "B-8493", 0),
            "")

    def test_airline_only_with_no_registration_returns_empty(self):
        """只有 AIRLINE 一个键时绝不能发出（用户贴的 null JSON 的直接来源）。"""
        self.assertEqual(
            packet.plane_info("SJX110", "atis_collector", "", "SJX", "", "", 0),
            "")


class TestSwiftMode(unittest.TestCase):
    """A/B：逐字节克隆同场 swift/vPilot 客户端的三键 PI。"""

    def test_swift_mode_pi_has_only_three_keys(self):
        line = packet.plane_info(
            "SJX110", "atis_collector", "A320", "SJX", "SWIFT_A672",
            "B-8493", 2, swift_mode=True)
        self.assertEqual(
            line,
            "#SBSJX110:atis_collector:PI:GEN:"
            "EQUIPMENT=A320:AIRLINE=SJX:LIVERY=SWIFT_A672")
        self.assertNotIn("ENGINES=", line)
        self.assertNotIn("REG=", line)


class TestOmitEnginesAB(unittest.TestCase):
    """XFLYSIM_PI_NO_ENGINES=1：PI 只发 EQUIPMENT/AIRLINE/LIVERY。

    2026-11-30 20:49 决定性现场：站点 engines 有值的三家客户端，PI 原文
    全部不带 ENGINES=；带 ENGINES=2 的自研客户端 engines 恒 null。
    omit_engines 只改 PI 两键，不动 ACC 形状与目标（与 swift_mode 区别）。
    """

    def test_omit_engines_drops_both_slots(self):
        line = packet.plane_info("SJX110", "atis_collector", "A320", "SJX",
                                 "SWIFT_A672", "B-8493", 2,
                                 omit_engines=True)
        self.assertEqual(
            line,
            "#SBSJX110:atis_collector:PI:GEN:"
            "EQUIPMENT=A320:AIRLINE=SJX:LIVERY=SWIFT_A672")
        self.assertNotIn("ENGINES=", line)
        self.assertNotIn("REG=", line)

    def test_default_still_carries_engines_slot(self):
        line = packet.plane_info("SJX110", "SERVER", "A320", "SJX",
                                 "SWIFT_A672", "B-8493", 2)
        self.assertIn("ENGINES=2", line)
        self.assertIn("REG=B-8493", line)


class TestCapsResponse(unittest.TestCase):
    def test_caps_declares_acconfig(self):
        """CAPS 必须声明 ACCONFIG=1 —— 不声明对方就不发机模配置，
        `aircraft.engines`（唯一来源是 ACC）也就永远拿不到。"""
        line = packet.caps_response("SJX110", "SERVER")
        self.assertTrue(line.startswith("$CRSJX110:SERVER:CAPS:"), line)
        self.assertIn("ACCONFIG=1", line)
        self.assertIn("MODELDESC=1", line)

    def test_caps_accepts_custom_list(self):
        line = packet.caps_response("A1", "B2", ("ACCONFIG=1",))
        self.assertEqual(line, "$CRA1:B2:CAPS:ACCONFIG=1")


class TestLoginPacketSwiftStyle(unittest.TestCase):
    """登录包 protocol/simtype/real_name 对齐同账号 swift。"""

    def test_add_pilot_default_matches_ours(self):
        # 我们默认 protocol=9 / simtype=XP12(16) / 带 real_name
        line = packet.add_pilot("SJX110", "3090", "pw", 1, 9, 16, "n")
        self.assertEqual(line, "#APSJX110:SERVER:3090:pw:1:9:16:n")

    def test_add_pilot_swift_style_matches_3090text(self):
        """2026-12-01 18:33 服务器广播的 swift 3090TEXT 登录包原文。

        `#AP3090TEXT:SERVER:***:***:1:1:16` —— protocol=1 / simtype=16 /
        无 real_name。旧的 1:1:11 来自另一版 swift 643，在本机被 $ER 004 拒。
        """
        from xfly_client.fsd.session import (
            SWIFT_LOGIN_PROTOCOL, SWIFT_LOGIN_SIMTYPE)

        line = packet.add_pilot("3090TEXT", "3090", "pw", 1,
                                SWIFT_LOGIN_PROTOCOL, SWIFT_LOGIN_SIMTYPE, "",
                                omit_real_name=True)
        self.assertEqual(line, "#AP3090TEXT:SERVER:3090:pw:1:1:16")
        self.assertTrue(line.endswith(":16"))


    def test_plane_info_equipment_only_matches_643(self):
        # 643 的 PI 原文: PI:GEN:EQUIPMENT=A320 （单键，无 AIRLINE/LIVERY/ENGINES/REG）
        line = packet.plane_info("643", "SJX110", "A320", "SJX", "SWIFT_A672",
                                 "B-1234", 2, equipment_only=True)
        self.assertEqual(line, "#SB643:SJX110:PI:GEN:EQUIPMENT=A320")

    def test_plane_info_equipment_only_no_livery_guard(self):
        # 单键模式允许 livery 为空（643 就没有 LIVERY）
        line = packet.plane_info("643", "SJX110", "A320", "", "", "", 0,
                                 equipment_only=True)
        self.assertEqual(line, "#SB643:SJX110:PI:GEN:EQUIPMENT=A320")


class TestPbhFlatOnGround(unittest.TestCase):
    """地面 PBH 钳制：pitch/bank 归零 → 高位不溢出符号位。"""

    def test_flat_on_ground_matches_643_pbh(self):
        # 桥报 pitch=0.4°/bank=0°，地面 on_ground=true，heading=149.8°
        # 默认编码会因 pitch=-1 占 bit22-31 → 0xFFC006AA（有符号为负）
        raw = packet.encode_pbh(0.4, 0.0, 149.8, True)
        self.assertGreater(raw, 2**31)  # 溢出（复现 bug）
        flat = packet.encode_pbh(0.4, 0.0, 149.8, True, flat_on_ground=True)
        self.assertLess(flat, 2**31)    # 修复后为正常正数
        # 与 643 同 heading 的 PBH 高位一致（pitch 字段 0）
        self.assertEqual((flat >> 22) & 0x3FF, 0)

    def test_flat_does_not_affect_airborne(self):
        air = packet.encode_pbh(5.0, 2.0, 90.0, False, flat_on_ground=True)
        plain = packet.encode_pbh(5.0, 2.0, 90.0, False)
        self.assertEqual(air, plain)  # 空中不受影响


if __name__ == "__main__":
    unittest.main()
