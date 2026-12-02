"""§3 $XX Rehost：服务器迁移时切换连接（swift CFSDClient::handleRehost）。

swift 语义（fsdclient.cpp 1870）：
  - 收到 $XX<server>:<newhost> → 立即开新 TCP 连接（端口沿用当前连接，
    swift initiateConnection 用 m_socket->peerPort()）；
  - 成功 → 无缝换 socket，会话状态/呼号保持，**不重发登录**；
  - 失败 → 留在旧连接，直到它自己断开；
  - 迁移中再次收到 $XX 忽略（rehosting 审计）。

旧实现完全忽略 $XX —— 服务器迁移后客户端留在旧连接直到断链。
"""

from __future__ import annotations

import threading
import time
import unittest

from xfly_client.fsd import session as session_mod
from xfly_client.fsd.parser import parse
from xfly_client.fsd.session import FsdSession, STATE_ONLINE


class _FakeLink:
    """可注入的最小链路桩：记录 host/port/close，connect 可配失败。"""

    def __init__(self, host: str = "127.0.0.1", port: int = 6809) -> None:
        self.host = host
        self.port = port
        self.connected = True
        self.sent: list[str] = []
        self.closed = False
        self.on_line = None
        self.on_disconnected = None
        self.on_error = None

    def connect(self, timeout: float = 5.0) -> None:
        if getattr(self, "fail_connect", False):
            raise OSError(f"cannot connect to {self.host}:{self.port}")
        self.connected = True

    def send(self, line: str) -> None:
        self.sent.append(line)

    def close(self) -> None:
        self.closed = True
        self.connected = False


def _session(callsign: str = "SJX110") -> FsdSession:
    s = FsdSession("127.0.0.1", 6809, callsign, "12345", "pw", "Tester", 16)
    s._link = _FakeLink("127.0.0.1", 6809)
    s.on_log = None
    s.state = STATE_ONLINE
    return s


class TestParseXX(unittest.TestCase):
    def test_xx_fields(self):
        p = parse("$XXSERVER:fs2.example.com")
        self.assertEqual(p.kind, "$XX")
        self.assertEqual(p.from_, "SERVER")
        self.assertEqual(p.to, "fs2.example.com")

    def test_xx_no_match_in_no_to(self):
        # $XX 必须走 _WITH_TO（from=服务器、to=新主机），不是裸 RAW
        p = parse("$XXSERVER:h1")
        self.assertNotEqual(p.type, "RAW")


class TestRehost(unittest.TestCase):
    def setUp(self):
        self._orig_link_cls = session_mod.FsdLink
        session_mod.FsdLink = _FakeLink

    def tearDown(self):
        session_mod.FsdLink = self._orig_link_cls

    def _wait_rehost(self, s, deadline=2.0):
        end = time.monotonic() + deadline
        while s._rehosting and time.monotonic() < end:
            time.sleep(0.02)
        self.assertFalse(s._rehosting, "rehost worker 未在时限内完成")

    def test_success_swaps_link_and_keeps_state(self):
        s = _session()
        old = s._link
        s._info_acked = True
        s._on_line("$XXSERVER:fs2.example.com")
        self._wait_rehost(s)
        self.assertIsNot(s._link, old)
        self.assertEqual(s._link.host, "fs2.example.com")
        self.assertEqual(s._link.port, 6809)
        self.assertTrue(s._link.connected)
        self.assertTrue(old.closed)
        # 旧链路回调必须摘除：否则旧接收线程退出会触发 _on_socket_down
        self.assertIsNone(old.on_disconnected)
        self.assertTrue(s._link.on_disconnected is not None
                        or s._link.on_line is not None)
        # 会话状态保持（不重登录）
        self.assertEqual(s.state, STATE_ONLINE)
        # PI/ACC 复位待重发（私有网络未必有会话同步）
        self.assertFalse(s._info_acked)
        self.assertEqual(s._info_next_at, 0.0)

    def test_failure_keeps_old_link(self):
        s = _session()
        old = s._link
        # 让新链路 connect 失败
        orig_init = _FakeLink.__init__

        def init_failing(self, host="127.0.0.1", port=6809):
            orig_init(self, host, port)
            self.fail_connect = True

        session_mod.FsdLink = init_failing
        try:
            s._on_line("$XXSERVER:bad.example.com")
            self._wait_rehost(s)
        finally:
            session_mod.FsdLink = _FakeLink
        self.assertIs(s._link, old)          # 留在旧连接
        self.assertFalse(old.closed)
        self.assertTrue(old.connected)

    def test_rehosting_flag_blocks_second_xx(self):
        s = _session()
        s._rehosting = True                  # 模拟迁移进行中
        before = s._link
        s._on_line("$XXSERVER:fs2.example.com")
        self.assertIs(s._link, before)       # 未启动新迁移

    def test_empty_host_ignored(self):
        s = _session()
        before = s._link
        s._rehost_to("")
        self.assertFalse(s._rehosting)
        self.assertIs(s._link, before)


if __name__ == "__main__":
    unittest.main()
