"""本轮审计找到的三个缺陷的回归测试。

① ACC 令牌桶"永不回血"：旧的懒补充每次都把不足 5s 的余量抹掉，飞行中
   灯/起落架/油门一直在变（间隔 < 5s），桶在用完开局 10 个令牌后永远补不回来
   → 对端从此看不到部件变化。
② FSD/桥接链路无单行上限：对端持续发送不含换行的数据 → 接收缓冲无上限增长
   （O(n²) 拼接 + 内存耗尽）。
③ 对端可控字符串（呼号 / CSL 族名 / ACC parts）未收窄：会随 roster 下发，
   撑爆插件 64 KB 行上限，导致整份 roster 被丢弃。
"""
from __future__ import annotations

import unittest

from xfly_client.fsd import link as link_mod
from xfly_client.fsd import session as session_mod
from xfly_client.fsd.session import ACFG_CAPACITY, ACFG_REFILL_INTERVAL, FsdSession
from xfly_client.model import _clean_family, _clean_text, _valid_callsign


class TestTokenBucket(unittest.TestCase):
    """令牌桶必须按"整周期"回血，余量保留。"""

    def _session(self):
        s = FsdSession.__new__(FsdSession)
        s._acfg_tokens = 0
        s._acfg_refill_at = 1000.0
        return s

    def test_refills_after_interval_even_with_frequent_calls(self):
        s = self._session()
        clock = {"t": 1000.0}
        orig = session_mod.time.monotonic
        session_mod.time.monotonic = lambda: clock["t"]
        try:
            # 每 1s 调一次（飞行中部件变化就是这个节奏），连续 6s
            granted = 0
            for i in range(1, 7):
                clock["t"] = 1000.0 + i
                if s._acfg_take_token():
                    granted += 1
            # 6s 至少回 1 个令牌；旧实现这里恒为 0
            self.assertGreaterEqual(granted, 1)
        finally:
            session_mod.time.monotonic = orig

    def test_no_unbounded_burst_after_idle(self):
        s = self._session()
        s._acfg_tokens = 0
        orig = session_mod.time.monotonic
        session_mod.time.monotonic = lambda: 1000.0 + 3600.0   # 空闲 1 小时
        try:
            # 空闲再久也只能补满到容量，不能无限透支
            for _ in range(ACFG_CAPACITY):
                self.assertTrue(s._acfg_take_token())
            self.assertFalse(s._acfg_take_token())
        finally:
            session_mod.time.monotonic = orig

    def test_full_bucket_does_not_bank_credit(self):
        s = self._session()
        s._acfg_tokens = ACFG_CAPACITY
        orig = session_mod.time.monotonic
        session_mod.time.monotonic = lambda: 1000.0 + 100.0
        try:
            self.assertTrue(s._acfg_take_token())     # 用掉 1 个
            # 桶本来就满过：refill_at 应归零累计，不能"欠"3×容量
            for _ in range(ACFG_CAPACITY - 1):
                self.assertTrue(s._acfg_take_token())
            self.assertFalse(s._acfg_take_token())
        finally:
            session_mod.time.monotonic = orig


class TestLineLimit(unittest.TestCase):
    def test_normal_lines_split(self):
        lines, rest, dropped = link_mod.split_lines("", "#APa:SERVER:1\r\n#SBb:c\r\n")
        self.assertEqual(lines, ["#APa:SERVER:1", "#SBb:c"])
        self.assertEqual(rest, "")
        self.assertFalse(dropped)

    def test_oversize_partial_is_dropped(self):
        huge = "A" * (link_mod.MAX_LINE_BYTES + 100)
        lines, rest, dropped = link_mod.split_lines("", huge)
        self.assertEqual(lines, [])
        self.assertTrue(dropped)
        self.assertLessEqual(len(rest), link_mod.MAX_LINE_BYTES)

    def test_resync_after_oversize(self):
        huge = "B" * (link_mod.MAX_LINE_BYTES + 100)
        lines, rest, dropped = link_mod.split_lines("", huge)
        # 后续数据带换行 → 能重新同步，不产生假报文
        lines2, rest2, dropped2 = link_mod.split_lines(rest, "\r\n#APok:SERVER:1\r\n")
        self.assertIn("#APok:SERVER:1", lines2)
        self.assertFalse(dropped2)

    def test_tail_after_newline_is_kept(self):
        lines, rest, dropped = link_mod.split_lines("", "#SBa:b\r\nPART")
        self.assertEqual(lines, ["#SBa:b"])
        self.assertEqual(rest, "PART")
        self.assertFalse(dropped)


class TestOutboundFrameInjection(unittest.TestCase):
    """出站报文的 CRLF 协议帧注入（不是 SQLi/XSS）。

    FSD 是 CRLF 分行的文本协议。用户可控串（私聊正文等）带 CR/LF 时，
    接收端会把它切成**两条报文** —— 一条私聊就能注入 `#DP`/`$CQ` 等任意命令。
    防线放在 `FsdLink.send()`：所有出站报文的唯一闸口。
    """

    class _Sock:
        def __init__(self):
            self.sent: list[bytes] = []

        def sendall(self, data: bytes) -> None:
            self.sent.append(data)

    def _link(self):
        from xfly_client.fsd.link import FsdLink
        lk = FsdLink("127.0.0.1")
        sock = self._Sock()
        lk._sock = sock          # 绕开真实 socket：只测分帧逻辑
        return lk, sock

    def test_crlf_in_payload_does_not_split_frame(self):
        lk, sock = self._link()
        lk.send("#TMA:B:hi\r\n#DP123456:999")
        raw = sock.sent[0]
        # 只允许结尾那一个 CRLF（行内的 CR/LF 已被替换成空格）
        self.assertEqual(raw.count(b"\r\n"), 1)
        self.assertTrue(raw.endswith(b"\r\n"))

    def test_injected_second_pdu_is_flattened(self):
        from xfly_client.fsd.link import split_lines
        lk, sock = self._link()
        lk.send("#TMA:B:hi\r\n#DP123456:999")
        lines, _rest, _dropped = split_lines("", sock.sent[0].decode("gb18030"))
        self.assertEqual(len(lines), 1, f"不应被切成多条报文：{lines}")
        # 注入内容退化成正文的一部分（空格分隔），仍以 #TM 开头
        self.assertTrue(lines[0].startswith("#TMA:B:hi"))

    def test_outbound_oversize_is_capped(self):
        from xfly_client.fsd.link import MAX_LINE_BYTES
        lk, sock = self._link()
        lk.send("#TMA:B:" + "x" * (MAX_LINE_BYTES * 2))
        self.assertLessEqual(len(sock.sent[0]), MAX_LINE_BYTES + 2)


class TestPeerInputSanitising(unittest.TestCase):
    def test_callsign_whitelist(self):
        self.assertTrue(_valid_callsign("SJX110"))
        self.assertTrue(_valid_callsign("ZGGG_TWR"))
        self.assertFalse(_valid_callsign(""))
        self.assertFalse(_valid_callsign("A" * 40))
        self.assertFalse(_valid_callsign("SJX 110"))
        self.assertFalse(_valid_callsign("SJX:110"))
        # 中文呼号合法（本服务器允许）：2026-12-02 真机 MSFS 侧整名玩家
        # 被旧 ASCII 白名单挡在 roster 外
        self.assertTrue(_valid_callsign("CSN康神开播"))
        self.assertTrue(_valid_callsign("呼号"))
        # 但 UTF-8 字节数超过 C 侧 callsign[24] 的 23 字节要拒绝
        self.assertFalse(_valid_callsign("康神开播了呀哈哈"))   # 8 汉字=24B
        self.assertTrue(_valid_callsign("康神开播了呀哈"))      # 7 汉字=21B

    def test_family_is_bounded(self):
        self.assertEqual(_clean_family("A320"), "A320")
        self.assertEqual(len(_clean_family("X" * 500)), 8)
        self.assertEqual(_clean_family("B73""8/../"), "B738")

    def test_text_is_truncated_and_stripped(self):
        self.assertEqual(_clean_text("  John\r\nDoe  ", 64), "JohnDoe")
        self.assertEqual(len(_clean_text("x" * 500, 64)), 64)


if __name__ == "__main__":
    unittest.main()