"""§13 定时器与速率参数对齐（docs/FSD_PROTOCOL.md §13，swift fsdclient.h）。

覆盖四项 swift 行为：
  1. 发送队列 10ms 周期 + sendQueuedMessage 的逐级放量出队节奏；
  2. 登录挂起超时 PendingConnectionTimeoutMs=7.5s；
  3. 位置时间偏移 Ref T297（6000/1500ms，最近 6 样本）；
  4. 接收端单批最多 74 行、超限延时 10ms 继续。
"""

import threading
import time
import unittest

from xfly_client.fsd import link as link_mod
from xfly_client.fsd import session as session_mod
from xfly_client.fsd.session import (FsdSession, STATE_ONLINE,
                                     STATE_WAIT_LOGIN,
                                     INTERIM_POSITION_TIME_OFFSET_MS,
                                     POSITION_TIME_OFFSET_MS)


class _FakeLink:
    def __init__(self) -> None:
        self.connected = True
        self.sent: list[str] = []
        self.closed = False

    def send(self, line: str) -> None:
        self.sent.append(line)

    def close(self) -> None:
        self.closed = True
        self.connected = False


def _session(callsign: str = "SJX110") -> FsdSession:
    s = FsdSession("127.0.0.1", 6809, callsign, "12345", "pw", "Tester", 16)
    s._link = _FakeLink()
    s.on_log = None
    s.state = STATE_ONLINE
    return s


class TestSendQueue(unittest.TestCase):
    def test_sync_fallback_when_sender_thread_absent(self):
        """发送线程未运行（单测/直发场景）→ _send 同步落盘，行为同旧实现。"""
        s = _session()
        s._send("$APSJX110:SERVER:...")
        self.assertEqual(s._link.sent, ["$APSJX110:SERVER:..."])
        self.assertEqual(len(s._send_queue), 0)

    def test_drain_escalation_matches_swift(self):
        """swift sendQueuedMessage：1 条起步，>5/10/20/30 逐级 +1，>50 批量。"""
        s = _session()
        cases = [
            (1, 1), (5, 1), (6, 2), (10, 2), (11, 3), (20, 3), (21, 4),
            (30, 4), (31, 5), (50, 5),
            (51, 15), (75, 15), (76, 25), (100, 25), (101, 35),
        ]
        for size, expect in cases:
            with self.subTest(size=size):
                with s._send_qlock:
                    s._send_queue.clear()
                    s._link.sent.clear()
                    s._send_queue.extend(f"$T{i}" for i in range(size))
                s._drain_send_queue()
                self.assertEqual(len(s._link.sent), expect)
                # FIFO：出的必须是队列头部顺序
                self.assertEqual(s._link.sent[0], "$T0")

    def test_drain_keeps_remainder_for_next_tick(self):
        """一次 drain 不清空队列，剩余留给下一个 10ms 周期。"""
        s = _session()
        with s._send_qlock:
            s._send_queue.extend(f"$T{i}" for i in range(10))
        s._drain_send_queue()
        self.assertEqual(len(s._link.sent), 2)     # size=10 → 2 条
        self.assertEqual(len(s._send_queue), 8)

    def test_disconnect_drains_queue(self):
        """#DP 与队列中的存量报文必须在 close 前全部上线。"""
        s = _session()
        with s._send_qlock:
            s._send_queue.extend(["$TA", "$TB"])
        s.disconnect()
        # FSD 删除飞行员报文前缀是 #DP（不是 $DP）
        self.assertEqual(set(s._link.sent), {"$TA", "$TB", "#DPSJX110:12345"})
        self.assertEqual(len(s._send_queue), 0)
        self.assertTrue(s._link.closed)


class TestPendingTimeout(unittest.TestCase):
    def test_times_out_when_still_wait_login(self):
        """登录挂起超过 7.5s → 断开（swift pendingTimeoutCheck）。"""
        s = _session()
        s.state = STATE_WAIT_LOGIN
        s._login_since = time.monotonic() - session_mod.PENDING_CONNECTION_TIMEOUT - 1
        s._pending_timeout_check_now()
        self.assertTrue(s._link.closed)
        self.assertEqual(s.state, session_mod.STATE_DISCONNECTED)

    def test_no_timeout_once_online(self):
        s = _session()
        s.state = STATE_ONLINE
        s._login_since = time.monotonic() - session_mod.PENDING_CONNECTION_TIMEOUT - 1
        s._pending_timeout_check_now()
        self.assertFalse(s._link.closed)

    def test_no_timeout_within_grace(self):
        s = _session()
        s.state = STATE_WAIT_LOGIN
        s._login_since = time.monotonic() - 1.0
        s._pending_timeout_check_now()
        self.assertFalse(s._link.closed)


class TestPositionTimeOffset(unittest.TestCase):
    def test_first_fix_defaults_to_position_offset(self):
        s = _session()
        self.assertEqual(s._received_position_fix("DAL625", now=100.0),
                         POSITION_TIME_OFFSET_MS)

    def test_low_rate_stream_stays_6000(self):
        """对端只发 5s @ → 偏移恒 6000。"""
        s = _session()
        for i in range(6):
            off = s._received_position_fix("DAL625", now=100.0 + i * 5.0)
        self.assertEqual(off, POSITION_TIME_OFFSET_MS)

    def test_high_rate_stream_switches_to_1500(self):
        """对端发 1s VI（间隔 1000ms）→ 样本 ≥3 后偏移降为 1500。"""
        s = _session()
        seq = [POSITION_TIME_OFFSET_MS, POSITION_TIME_OFFSET_MS,
               POSITION_TIME_OFFSET_MS, INTERIM_POSITION_TIME_OFFSET_MS,
               INTERIM_POSITION_TIME_OFFSET_MS]
        for i, expect in enumerate(seq):
            off = s._received_position_fix("DAL1", now=100.0 + i * 1.0)
            self.assertEqual(off, expect, msg=f"fix #{i}")

    def test_keeps_only_recent_samples(self):
        """swift c_maxOffsetTimes=6：只保留最近 6 个间隔样本。"""
        s = _session()
        for i in range(10):
            s._received_position_fix("DAL625", now=100.0 + i)
        self.assertEqual(len(s._offset_times["DAL625"]), 6)

    def test_time_offset_ms_query(self):
        s = _session()
        self.assertEqual(s.time_offset_ms("UNKNOWN"), POSITION_TIME_OFFSET_MS)
        s._received_position_fix("DAL1", now=100.0 + 0)
        s._received_position_fix("DAL1", now=101.0 + 0)
        self.assertEqual(s.time_offset_ms("DAL1"), POSITION_TIME_OFFSET_MS)

    def test_remote_packets_hook_updates_offset(self):
        """远端 @/VI/^ 位置包经 _on_line 自动更新偏移；自己的包不记。"""
        s = _session()
        s._on_line("@N:DAL625:2000:1:40.0:-73.0:26000:400:0:0")
        self.assertIn("DAL625", s._last_position_fix)
        s._on_line("#SBDAL625:ALL:VI:40.0:-73.0:26000:400:0")
        self.assertIn("DAL625", s._offset_times)
        s._on_line(f"@N:{s.callsign}:2000:1:40.0:-73.0:26000:400:0:0")
        self.assertNotIn(s.callsign, s._last_position_fix)


class TestLinkLineBatch(unittest.TestCase):
    def test_all_lines_delivered_in_order(self):
        """单次收到超过 74 行：分批回调，顺序不变、不丢行。"""
        lk = link_mod.FsdLink("127.0.0.1", 6809)
        got: list[str] = []
        done = threading.Event()
        lk.on_line = got.append
        orig_emit = lk._emit_error
        lk._emit_error = lambda exc: done.set()   # 回调异常在此暴露
        lines = [f"$TM{i}" for i in range(200)]
        lk._dispatch_lines(lines)
        self.assertEqual(got, lines)
        self.assertFalse(done.is_set())

    def test_batch_cap_matches_swift(self):
        self.assertEqual(link_mod.MAX_LINES_PER_BATCH, 74)
        self.assertEqual(link_mod.READ_AGAIN_DELAY, 0.010)


if __name__ == "__main__":
    unittest.main()
