"""FSD 登录 simtype 按桥自动判定（docs/FSD_PROTOCOL.md §14.1 SimType）。

swift Legacy SimType：10=MSFS 2020、11=MSFS 2024、16=X-Plane 11。
本客户端 XP 用 xPilot 习惯值 15/16（服务器约定），MSFS 侧此前一律沿
前端 set_sim 的 XP 值（15/16），与文档不一致 —— 现按 MConnect 握手的
sim 字段自动判定 10/11。
"""
from __future__ import annotations

import unittest
from types import SimpleNamespace

from xfly_client.fsd import packet as pk
from webapp import Api, _SIM_TYPE_BY_BRIDGE


def _bare_api(bridge_kind: str = "", sim: str = "",
              sim_type: int = pk.SIM_TYPE_XP12) -> Api:
    api = Api.__new__(Api)
    api._xconnect = SimpleNamespace(bridge_kind=bridge_kind, sim=sim)
    api._sim_type = sim_type
    api._model = None
    api._push = lambda *a, **k: None
    api._tr = lambda m: m
    return api


class TestMappingTable(unittest.TestCase):
    def test_msfs_mapping(self):
        self.assertEqual(_SIM_TYPE_BY_BRIDGE[("mconnect", "msfs2020")],
                         pk.SIM_TYPE_MSFS2020)
        self.assertEqual(_SIM_TYPE_BY_BRIDGE[("mconnect", "msfs2024")],
                         pk.SIM_TYPE_MSFS2024)

    def test_xplane_mapping(self):
        self.assertEqual(_SIM_TYPE_BY_BRIDGE[("xconnect", "xp11")],
                         pk.SIM_TYPE_XP11)
        self.assertEqual(_SIM_TYPE_BY_BRIDGE[("xconnect", "xp12")],
                         pk.SIM_TYPE_XP12)


class TestRefreshSimType(unittest.TestCase):
    def test_msfs2024_detected(self):
        api = _bare_api("mconnect", "msfs2024", pk.SIM_TYPE_XP12)
        api._refresh_sim_type()
        self.assertEqual(api._sim_type, pk.SIM_TYPE_MSFS2024)

    def test_msfs2020_detected(self):
        api = _bare_api("mconnect", "msfs2020", pk.SIM_TYPE_XP12)
        api._refresh_sim_type()
        self.assertEqual(api._sim_type, pk.SIM_TYPE_MSFS2020)

    def test_xp_unchanged(self):
        api = _bare_api("xconnect", "xp12", pk.SIM_TYPE_XP12)
        api._refresh_sim_type()
        self.assertEqual(api._sim_type, pk.SIM_TYPE_XP12)

    def test_unknown_sim_keeps_current(self):
        """旧版插件握手不带 sim（或 bridge 未就绪）→ 保留现值不动。"""
        api = _bare_api("mconnect", "", pk.SIM_TYPE_XP12)
        api._refresh_sim_type()
        self.assertEqual(api._sim_type, pk.SIM_TYPE_XP12)
        api = _bare_api("", "", pk.SIM_TYPE_XP11)
        api._refresh_sim_type()
        self.assertEqual(api._sim_type, pk.SIM_TYPE_XP11)

    def test_existing_session_updated(self):
        """桥切换（XP→MSFS）后，存量 FSD 会话的 simulator_type 同步更新，
        保证下一次登录（断线重连）立即用对值。"""
        api = _bare_api("mconnect", "msfs2024", pk.SIM_TYPE_XP12)
        fsd = SimpleNamespace(simulator_type=pk.SIM_TYPE_XP12)
        api._model = SimpleNamespace(fsd=fsd)
        api._refresh_sim_type()
        self.assertEqual(fsd.simulator_type, pk.SIM_TYPE_MSFS2024)

    def test_no_change_no_session_touch(self):
        """值未变化时不改写会话（避免无谓写）。"""
        api = _bare_api("xconnect", "xp11", pk.SIM_TYPE_XP11)
        fsd = SimpleNamespace(simulator_type=pk.SIM_TYPE_XP11)
        api._model = SimpleNamespace(fsd=fsd)
        api._refresh_sim_type()
        self.assertEqual(fsd.simulator_type, pk.SIM_TYPE_XP11)

    def test_set_sim_still_works(self):
        """前端 set_sim 的 XP 选择路径不受影响。"""
        api = _bare_api()
        api.set_sim("xp11")
        self.assertEqual(api._sim_type, pk.SIM_TYPE_XP11)
        api.set_sim("xp12")
        self.assertEqual(api._sim_type, pk.SIM_TYPE_XP12)


if __name__ == "__main__":
    unittest.main()
