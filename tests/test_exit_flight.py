"""退出飞行自动断开 FSD 的回归测试。"""
from __future__ import annotations

import json
import time
import unittest
from collections import deque
from types import SimpleNamespace

import webapp
from xfly_client.xconnect.client import FlightData, XConnectClient


class TestBridgeFlightStatus(unittest.TestCase):
    def setUp(self):
        self.c = XConnectClient(ports=[51001])
        self.seen = []
        self.c.on_flight_status = lambda doc: self.seen.append(dict(doc))

    def test_flight_data_defaults_in_flight(self):
        # 老插件没有 in_flight 字段时必须按"在飞"处理，不能误断开。
        self.assertEqual(FlightData().in_flight, 1)

    def test_flight_status_exit_and_reenter(self):
        self.c._handle_line(json.dumps({
            "type": "flight_status", "in_flight": 0, "reason": "sim_stop"}))
        self.assertEqual(self.c.in_flight, 0)
        self.assertEqual(self.seen[-1]["reason"], "sim_stop")

        self.c._handle_line(json.dumps({
            "type": "flight_status", "in_flight": 1, "reason": "sim_start"}))
        self.assertEqual(self.c.in_flight, 1)
        # 重复状态不重复回调，避免反复启动断开计时器
        before = len(self.seen)
        self.c._handle_line(json.dumps({
            "type": "flight_status", "in_flight": 1, "reason": "sim_start"}))
        self.assertEqual(len(self.seen), before)

    def test_flight_data_also_carries_exit(self):
        doc = {"type": "flight_data", "in_flight": 0, "sim": "xp12"}
        self.c._handle_line(json.dumps(doc))
        self.assertEqual(self.c.in_flight, 0)
        self.assertEqual(self.seen[-1]["in_flight"], 0)


class _FakeModel:
    def __init__(self):
        self.fsd = SimpleNamespace(state="Online")
        self.stop_args = None
        self._gate = __import__("threading").Lock()
        self._atc = {}
        self._players = {}

    def stop_fsd(self, clear_roster=True):
        self.stop_args = clear_roster


class TestApiAutoDisconnect(unittest.TestCase):
    def setUp(self):
        self.api = object.__new__(webapp.Api)
        self.api._events = deque()
        self.api._log_records = deque(maxlen=200)
        self.api._cfg = SimpleNamespace(language="zh-CN", registration="")
        self.api._xconnect = SimpleNamespace(in_flight=0, connected=True,
                                             bridge_kind="mconnect")
        self.api._model = _FakeModel()
        self.api._dropped_model = None
        self.api._exit_flight_deadline = 0.0
        self._orig_grace = webapp.EXIT_FLIGHT_GRACE
        webapp.EXIT_FLIGHT_GRACE = 0.0

    def tearDown(self):
        webapp.EXIT_FLIGHT_GRACE = self._orig_grace

    def test_exit_disconnects_and_clears_roster(self):
        model = self.api._model
        self.api._on_flight_status({"in_flight": 0, "reason": "sim_stop"})
        self.api._exit_flight_worker()
        self.assertIsNone(self.api._model)
        self.assertIsNone(self.api._dropped_model)
        self.assertEqual(model.stop_args, True)
        self.assertIn(("disconnected", None), list(self.api._events))

    def test_reenter_cancels_pending_disconnect(self):
        model = self.api._model
        webapp.EXIT_FLIGHT_GRACE = 1.0   # 留出可观察的待确认窗口
        self.api._on_flight_status({"in_flight": 0, "reason": "plane_unloaded"})
        self.assertGreater(self.api._exit_flight_deadline, 0.0)
        self.api._on_flight_status({"in_flight": 1, "reason": "plane_loaded"})
        self.assertEqual(self.api._exit_flight_deadline, 0.0)
        # 后台确认线程应在下一个 0.1s 轮询里发现取消并退出
        time.sleep(0.15)
        self.assertIs(self.api._model, model)
        self.assertIsNone(model.stop_args)


if __name__ == "__main__":
    unittest.main()
