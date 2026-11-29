"""发动机台数解析（engines）与 PI 槽位对齐的回归测试。

背景（2026-11-29「MC 还是没上报 engines」）：
MConnect 的 `NUMBER OF ENGINES` 在 WASM 机模上会给 0，桥按契约上报
`engine_count=0` + 省掉 `engines` 键；客户端旧逻辑只有"实测 → swift 机型库
精确记录"两级，冷门 designator 两级全落空时 `ENGINES=` 被整键省略 ——
而服务器对 PI 组是**按位置**解析的，`REG=` 会顶到第 4 槽，转数字失败，
站点 `engines` 恒 null。ACC 侧同时因为台数 0 不给掩码，两条通道一起断。

本测试锁定两件事：
1. `resolve_engines()` 四级兜底（sim / db / name / heuristic）不再产生 0；
2. 只要 LIVERY 在，PI 的第 4 槽永远是 `ENGINES=<数字>`，`REG` 永远是最后一键。
"""

import unittest

from xfly_client import aircraft_db as db
from xfly_client.fsd import packet
from xfly_client.report_identity import resolve_identity


class TestResolveEngines(unittest.TestCase):
    def test_measured_wins(self):
        self.assertEqual(db.resolve_engines("B744", "Boeing 747", 2), (2, "sim"))

    def test_db_exact(self):
        self.assertEqual(db.resolve_engines("B744")[0], 4)
        self.assertEqual(db.resolve_engines("B744")[1], "db")

    def test_unknown_code_falls_back_to_family(self):
        """库外码（`A32Q` 之类）必须靠机型族前缀给出台数，不能是 0。"""
        self.assertEqual(db.resolve_engines("A32Q"), (2, "heuristic"))
        self.assertEqual(db.resolve_engines("B77X"), (2, "heuristic"))
        self.assertEqual(db.resolve_engines("C130X"), (4, "heuristic"))

    def test_name_reverse_lookup(self):
        n, src = db.resolve_engines("", "Boeing 747-8 Intercontinental")
        self.assertEqual(n, 4)
        self.assertIn(src, ("db", "name"))

    def test_unknown_stays_unknown(self):
        """真未知（SHIP/BALL/ZZZZ）不许编造台数。"""
        for code in ("SHIP", "BALL", "ZZZZ", ""):
            self.assertEqual(db.resolve_engines(code)[0], 0, code)

    def test_bogus_code_does_not_get_fuzzy_matched(self):
        """`A33X` 曾被模型名模糊匹配到单发机型上（=1 台）。必须走族表。"""
        self.assertEqual(db.resolve_engines("A33X"), (2, "heuristic"))

    def test_normalize_icao_does_not_poison_engines(self):
        """串联路径：`normalize_icao` 把 A33X 改成 A33 后，台数从 2 掉到 1。

        这是只测 `resolve_engines("A33X")` 抓不到的路径 —— 身份解析先跑
        normalize_icao，再把结果交给 resolve_engines。族前缀表有确定值时
        normalize_icao 必须拒绝与它冲突的模糊猜测。
        """
        eq = db.normalize_icao("A33X", "", 0)
        self.assertEqual(eq, "A33X", "库外码不能当名称模糊匹配成单发 A33")
        self.assertEqual(db.resolve_engines(eq, "", 0), (2, "heuristic"))
        ident = resolve_identity(icao="A33X", airline="CCA", measured_engines=0)
        self.assertEqual(ident.equipment, "A33X")
        self.assertEqual(ident.engines, 2)

    def test_normalize_icao_still_infers_real_model_name(self):
        """收紧不能误伤 `A350-900`（名称缺失时仍能反查成 A359）。"""
        self.assertEqual(db.normalize_icao("A350-900", "", 0), "A359")


class TestIdentityEngines(unittest.TestCase):
    def test_db_source_reported(self):
        ident = resolve_identity(icao="B744", airline="SJX", measured_engines=0)
        self.assertEqual(ident.engines, 4)
        self.assertEqual(ident.source_of("engines"), "db")
        self.assertNotIn("engines", ident.problems)

    def test_bridge_zero_is_compensated(self):
        """MConnect 报 0 台时用机型库补 —— 站点因此不会拿到 null。"""
        ident = resolve_identity(icao="A320", measured_engines=0)
        self.assertEqual(ident.engines, 2)

    def test_unknown_aircraft_reports_missing(self):
        ident = resolve_identity(icao="ZZZZ", name="", measured_engines=0)
        self.assertEqual(ident.engines, 0)
        self.assertIn("engines", ident.problems)


class TestPlaneInfoSlotInvariant(unittest.TestCase):
    """只要 LIVERY 在，第 4 槽必须永远是数字型 ENGINES。"""

    def _slot(self, engines):
        line = packet.plane_info("SJX110", "SERVER", "A320", "SJX",
                                 "SWIFT_A672-B-8493", "B-8493", engines)
        keys = line.split(":PI:GEN:", 1)[1].split(":")
        return keys

    def test_numeric_at_fourth_slot(self):
        for n in (0, 1, 2, 3, 4, 8):
            keys = self._slot(n)
            self.assertEqual(len(keys), 5, keys)
            key, _, val = keys[3].partition("=")
            self.assertEqual(key, "ENGINES", keys)
            self.assertTrue(val.isdigit(), keys)
            self.assertEqual(int(val), n, keys)

    def test_reg_is_last(self):
        """REG 永远最后一键（不能滑进第 4 槽）。"""
        for n in (0, 2):
            keys = self._slot(n)
            self.assertTrue(keys[-1].startswith("REG="), keys)


if __name__ == "__main__":
    unittest.main()