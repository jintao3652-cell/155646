"""注册号来源链的护栏：呼号绝不能被当成尾号。

真实场景（MSFS）：机模/涂装的 `ATC ID` 常被写成呼号（`SJX110`），或被留空。
旧代码直接把它当 registration 上报 →
  - 站点 `registration` 显示呼号；
  - PI 变成 `LIVERY=SWIFT_A672-SJX110`，对端按这个变体码匹配涂装必然失败；
  - CSL 匹配掉到"同航司同机型"甚至默认白机。

本测试锁定两道防线：
  ① 客户端 `NetworkModel._apply_registration`：模拟器值 == 本机呼号 → 丢弃；
  ② `registration.resolve_registration` 的优先级不被破坏（手动 > 模拟器 > 缓存）。
"""
from __future__ import annotations

import unittest
from unittest.mock import MagicMock

from xfly_client.model import NetworkModel
from xfly_client.registration import norm_registration as _norm_registration
from xfly_client.registration import looks_like_registration, tail_from_text


def _bare_model(callsign: str = "SJX110") -> NetworkModel:
    m = NetworkModel.__new__(NetworkModel)
    m.my_callsign = callsign
    m.registration = ""
    m.registration_manual = ""
    m.registration_cache = {}
    m.registration_source = ""
    m._sim_reg = ""
    m._sim_reg_src = ""
    m._sim_reg_icao = ""
    m.aircraft_icao = "A320"
    m.on_registration_resolved = None
    m.fsd = None
    m._log = MagicMock()
    return m


class TestRegistrationGuard(unittest.TestCase):
    def test_callsign_as_atc_id_is_rejected(self):
        m = _bare_model()
        changed = m._apply_registration("SJX110", "atc_id", "A320")
        self.assertEqual(m.registration, "")
        self.assertFalse(changed)

    def test_callsign_rejected_case_insensitive(self):
        m = _bare_model()
        m._apply_registration("sjx110", "atc_id", "A320")
        self.assertEqual(m.registration, "")

    def test_real_tail_number_accepted(self):
        m = _bare_model()
        m._apply_registration("B-8493", "atc_id", "A320")
        self.assertEqual(m.registration, "B-8493")
        self.assertEqual(m.registration_source, "sim")   # 插件来源 → sim 标签

    def test_msfs2024_livery_name_yields_registration(self):
        """MSFS2024 涂装名里带注册号（真机实测 Fenix A319 B-6236）。
        ATC ID 此时是 `-`（用户故意改成标点防覆盖机身号），
        所以注册号必须从 LIVERY NAME 提取 —— 桥侧已按此实现。"""
        self.assertEqual(
            tail_from_text("Air China 'Standard' B-6236 (2025)"), "B-6236")

    def test_msfs2024_livery_name_other_airlines(self):
        self.assertEqual(
            tail_from_text("Lufthansa 'Classic' D-AIKN (2024)"), "D-AIKN")
        self.assertEqual(
            tail_from_text("China Southern CCA N829PL"), "N829PL")

    def test_msfs2024_engine_code_not_registration(self):
        """TFDi MD-11 涂装名：CF6-80c 是发动机型号，真尾号在括号里。"""
        self.assertEqual(
            tail_from_text("CF6-80c EVA Air(B-16101)"), "B-16101")
        self.assertEqual(_norm_registration("CF6-80C"), "CF6-80C")
        self.assertFalse(looks_like_registration("CF6-80C"))

    def test_punctuation_atc_id_never_becomes_registration(self):
        """用户把 ATC ID 改成 `,`/`.`/`-` 时客户端绝不能上报它。"""
        for atc in (",", ".", "-", ",,", ".."):
            self.assertEqual(tail_from_text(atc), "")
            self.assertEqual(_norm_registration(atc), "")

    def test_manual_still_wins_over_sim(self):
        m = _bare_model()
        m.registration_manual = "B-6419"
        m._apply_registration("B-8493", "atc_id", "A320")
        self.assertEqual(m.registration, "B-6419")
        self.assertEqual(m.registration_source, "manual")

    def test_cache_used_when_sim_empty(self):
        m = _bare_model()
        m.registration_cache["A320"] = "B-8493"
        m._apply_registration("", "", "A320")
        self.assertEqual(m.registration, "B-8493")
        self.assertEqual(m.registration_source, "cache")


if __name__ == "__main__":
    unittest.main()