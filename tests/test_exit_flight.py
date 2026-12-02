"""退出飞行自动断开 FSD 的回归测试。"""
from __future__ import annotations

import json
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

    def close(self):
        """webapp/gui 的退场路径现在要求模型退休（停推送线程）。"""
        self.closed = True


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

    def test_plane_swap_unload_disconnects_immediately(self):
        """换机（plane_unloaded）与退出飞行一样立即断开，不因随后 load 取消。

        需求：只要离开当前飞行（含换机）就断，不再留 2s 防误断窗口。
        """
        model = self.api._model
        webapp.EXIT_FLIGHT_GRACE = 0.0
        self.api._on_flight_status({"in_flight": 0, "reason": "plane_unloaded"})
        self.api._exit_flight_worker()
        self.assertIsNone(self.api._model)
        self.assertEqual(model.stop_args, True)

        # 随后的 plane_loaded 只清零幂等锁，不会把已断开的连接恢复
        self.api._on_flight_status({"in_flight": 1, "reason": "plane_loaded"})
        self.assertIsNone(self.api._model)

    def test_inflight_recheck_no_longer_cancels_disconnect(self):
        """worker 不再因桥已回到 in_flight=1 而跳过断开（换机场景）。"""
        model = self.api._model
        webapp.EXIT_FLIGHT_GRACE = 0.0
        self.api._on_flight_status({"in_flight": 0, "reason": "plane_unloaded"})
        # 模拟换机瞬间桥状态已翻回在飞
        self.api._xconnect.in_flight = 1
        self.api._exit_flight_worker()
        self.assertIsNone(self.api._model)
        self.assertEqual(model.stop_args, True)

    def test_idempotent_lock_prevents_double_worker(self):
        """同一轮退出只启动一次断开；已在处理时重复 in_flight=0 直接返回。"""
        self.api._exit_flight_deadline = 1.0
        self.api._on_flight_status({"in_flight": 0, "reason": "sim_stop"})
        # 贯穿测试用伪时钟，deadline 不应刷新成新值
        self.assertEqual(self.api._exit_flight_deadline, 1.0)


if __name__ == "__main__":
    unittest.main()
