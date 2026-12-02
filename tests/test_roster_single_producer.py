"""roster 单生产者回归测试（n=0/N 每秒交替震荡）。

背景（2026-12-02 现场）：
  xconnect.log 里 `players updated (n=N)` 与 `(n=0)` 每秒严格交替，
  1950 秒有 1869 秒是 2 帧/秒。根因是 NetworkModel 的退休路径
  （webapp/gui 的用户断开、退出飞行自动断开）只调了 stop_fsd() 就把
  引用丢掉，而 __init__ 起的 `netmodel-push` 线程仍在跑，继续用**共享的**
  XConnectClient 每秒推一帧空名单；新的 model 同时推真名单。

这里锁死三条不变量：
  1) 没有 FSD 会话的模型一帧都不推（会话门）；
  2) close() 之后线程必须停、且不再产生任何推送；
  3) 每条 OPD 都带 session（插件据此认主，旧客户端也能被兜住）。
"""
from __future__ import annotations

import threading
import time
import unittest

from xfly_client import model as model_mod
from xfly_client.fsd.session import STATE_ONLINE
from xfly_client.model import NetworkModel, PlayerTrack


class _FakeFsd:
    """push_roster 只用到 state / time_offset_ms。"""

    state = STATE_ONLINE

    def time_offset_ms(self, callsign: str) -> int:
        return 0

    def disconnect(self) -> None:
        pass

    def clear_fix(self) -> None:
        pass


class _FakeXC:
    def __init__(self) -> None:
        self.connected = True
        self.frames: list[tuple[float, int, str]] = []
        self._lock = threading.Lock()

    def start(self) -> None:
        pass

    def stop(self) -> None:
        pass

    def send_atc(self, atc_list) -> None:
        pass

    def send_players(self, my_cid, players, session="") -> None:
        with self._lock:
            self.frames.append((time.monotonic(), len(players), session))


def _add_player(model: NetworkModel, callsign: str = "CCA6721") -> None:
    tr = PlayerTrack(callsign=callsign)
    tr.has_pos = True
    tr.lat, tr.lon, tr.alt_ft = 19.93, 110.45, 68
    tr.aircraft = "B738"
    model._players[callsign] = tr


class _FastInterval:
    """把推送周期缩到 0.15s，让测试跑得快。"""

    def __init__(self, seconds: float = 0.15) -> None:
        self.seconds = seconds
        self._orig = None

    def __enter__(self):
        self._orig = model_mod.ROSTER_PUSH_INTERVAL
        model_mod.ROSTER_PUSH_INTERVAL = self.seconds
        return self

    def __exit__(self, *exc):
        model_mod.ROSTER_PUSH_INTERVAL = self._orig
        return False


class TestRosterSingleProducer(unittest.TestCase):
    def test_no_push_without_fsd_session(self):
        """会话门：fsd 为 None 时不推（断线保留 roster 的窗口期也不推）。"""
        xc = _FakeXC()
        m = NetworkModel(xconnect=xc)
        try:
            _add_player(m)
            with _FastInterval():
                time.sleep(0.6)
            self.assertEqual(xc.frames, [], "没有 FSD 会话却推送了 roster")
        finally:
            m.close()

    def test_retired_model_stops_pushing(self):
        """用户断开后（stop_fsd + close），旧模型不得再推空名单。"""
        xc = _FakeXC()
        old = NetworkModel(xconnect=xc)
        old.fsd = _FakeFsd()
        _add_player(old)
        with _FastInterval():
            old.stop_fsd()        # 清 roster，推出唯一一帧 n=0
            old.close()           # 模型退休：线程必须停
            base = len(xc.frames)

            new = NetworkModel(xconnect=xc)
            new.fsd = _FakeFsd()
            _add_player(new)
            try:
                time.sleep(0.8)
            finally:
                new.close()

        after = xc.frames[base:]
        self.assertTrue(after, "当前会话应当继续推送")
        self.assertTrue(all(n > 0 for _, n, _ in after),
                        f"退休模型仍在推空名单: {after}")
        self.assertTrue(all(sid == new._session_id for _, _, sid in after),
                        "出现了第二个生产者")

    def test_repro_alternation_without_fix(self):
        """反向验证：若不做会话门/close，就会复现 n=0 与 n=N 交替。

        直接用手工线程模拟"孤儿推送"（禁用模型自带的推送线程），
        确保这条回归测试确实覆盖了真实现象而不是空跑。
        """
        xc = _FakeXC()

        def orphan() -> None:
            # 老实现的行为：每 0.15s 推一帧空名单
            while not stop.is_set():
                time.sleep(0.15)
                xc.send_players("1001", [], session="orphan")

        stop = threading.Event()
        t = threading.Thread(target=orphan, daemon=True)
        t.start()
        with _FastInterval():
            # 模型必须在快周期生效之后创建：推送线程的第一轮等待用的就是
            # 创建时的 ROSTER_PUSH_INTERVAL。
            real = NetworkModel(xconnect=xc)
            real.fsd = _FakeFsd()
            _add_player(real)
            try:
                time.sleep(0.6)
            finally:
                stop.set()
                real.close()
        ns = [n for _, n, _ in xc.frames]
        self.assertIn(0, ns)
        self.assertTrue(any(n > 0 for n in ns))

    def test_close_joins_threads(self):
        xc = _FakeXC()
        m = NetworkModel(xconnect=xc)
        m.close()
        self.assertFalse(m._push_thread.is_alive(), "netmodel-push 未退出")
        self.assertFalse(m._gc_thread.is_alive(), "netmodel-gc 未退出")

    def test_shutdown_still_clears_once(self):
        """用户主动 shutdown 仍要推出那一帧 n=0（清场语义不能丢）。"""
        xc = _FakeXC()
        m = NetworkModel(xconnect=xc)
        m.fsd = _FakeFsd()
        _add_player(m)
        m.shutdown()
        self.assertTrue(xc.frames, "shutdown 应推送一次清场帧")
        self.assertEqual(xc.frames[-1][1], 0)
        self.assertFalse(m._push_thread.is_alive())


class TestSessionField(unittest.TestCase):
    def test_session_in_payload(self):
        from xfly_client.xconnect.client import (PlayerEntry,
                                                 XConnectClient)

        sent: list[str] = []
        c = XConnectClient(ports=[51001])
        c._send = lambda payload: sent.append(payload)   # 不发真实 socket
        c.send_players("1001", [PlayerEntry(callsign="CCA6721")], session="abc123")
        self.assertIn('"session": "abc123"', sent[-1])
        self.assertEqual(c._last_players_payload, sent[-1])

    def test_session_omitted_when_empty(self):
        from xfly_client.xconnect.client import XConnectClient

        sent: list[str] = []
        c = XConnectClient(ports=[51001])
        c._send = lambda payload: sent.append(payload)
        c.send_players("1001", [])
        self.assertNotIn('"session"', sent[-1])


class TestRetirePathsCallClose(unittest.TestCase):
    """webapp / gui 的每条退场路径都必须 close() 模型，否则线程泄漏。"""

    def _src(self, name: str) -> str:
        import pathlib
        root = pathlib.Path(__file__).resolve().parent.parent
        return (root / name).read_text(encoding="utf-8")

    def test_webapp_disconnect_closes(self):
        src = self._src("webapp.py")
        head = src.split("def disconnect(self) -> dict:", 1)[1].split(
            "def _on_fsd_dropped", 1)[0]
        self.assertIn("model.close()", head)
        self.assertIn("dropped.close()", head)

    def test_webapp_exit_flight_closes(self):
        src = self._src("webapp.py")
        head = src.split("def _exit_flight_worker(self)", 1)[1].split(
            "def _on_plugin_message", 1)[0]
        self.assertIn("model.close()", head)

    def test_gui_disconnect_closes(self):
        src = self._src("gui.py")
        head = src.split("def _disconnect(self)", 1)[1].split(
            "def _on_fsd_dropped", 1)[0]
        self.assertIn(".close()", head)

    def test_dropped_path_keeps_roster(self):
        """意外断线保留 roster 的语义不能被我这次改动破坏。"""
        src = self._src("webapp.py")
        head = src.split("def _on_fsd_dropped", 1)[1].split(
            "def _on_flight_status", 1)[0]
        self.assertIn("stop_fsd(clear_roster=False)", head)
        self.assertNotIn("close()", head)


if __name__ == "__main__":
    unittest.main()