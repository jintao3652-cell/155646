"""站点核对工具的回归测试。

关键不变量：engines 的"本机已发"必须从发往 SERVER 的全量 ACC 里读
（`config.aircraft.engines`），**不能**从 PI 的 `ENGINES=` 占位读 ——
后者被服务器忽略，用它判断会把"没发 ACC"误判成"服务器未采纳"。
"""

import contextlib
import io
import os
import shutil
import tempfile
import time
import unittest

from tools import verify_site_aircraft as v


LOG = """\
[report] SJX110 PI EQUIPMENT=A320 AIRLINE=SJX LIVERY=SWIFT_A672 ENGINES=2 REG=B-8493
> $CQSJX110:SERVER:ACC:{"config":{"is_full_data":true,"aircraft":{"engines":{"1":{"on":true},"2":{"on":false}}}}}
[parts] full ACC -> SERVER（engines=2 台） —— 本机已发；站点是否采纳请用 tools/verify_site_aircraft.py 对照
"""


class TestEnginesFromAcc(unittest.TestCase):
    def test_nested_swift_shape(self):
        txt = '{"config":{"aircraft":{"engines":{"1":{"on":true},"2":{"on":false}}}}}'
        self.assertEqual(v.engines_from_acc_json(txt), 2)

    def test_flat_shape_still_understood(self):
        self.assertEqual(v.engines_from_acc_json(
            '{"config":{"engines":{"1":{"on":false}}}}'), 1)

    def test_bad_payload_is_zero(self):
        self.assertEqual(v.engines_from_acc_json("not json"), 0)
        self.assertEqual(v.engines_from_acc_json('{"config":{}}'), 0)


class TestReadLocal(unittest.TestCase):
    def _write(self, text: str) -> str:
        fd, path = tempfile.mkstemp(suffix=".log")
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write(text)
        self.addCleanup(lambda: os.path.exists(path) and os.remove(path))
        return path

    def test_engines_truth_comes_from_acc(self):
        local = v.read_local(self._write(LOG))
        self.assertEqual(local["pairs"]["ENGINES"], "2")
        self.assertEqual(local["acc_engines"], 2)
        self.assertTrue(local["acc_sent_server"])
        self.assertIn(":SERVER:ACC:", local["acc_raw"])

    def test_pi_placeholder_alone_is_not_engines_sent(self):
        """只有 PI、没有 SERVER ACC 时 acc_engines 必须为 0。"""
        local = v.read_local(self._write(LOG.splitlines()[0] + "\n"))
        self.assertEqual(local["pairs"]["ENGINES"], "2")
        self.assertEqual(local.get("acc_engines", 0), 0)


class TestVerdict(unittest.TestCase):
    def _run(self, local, site, cs="SJX110"):
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = v.print_table(local, site, cs)
        return rc, buf.getvalue()

    def test_acc_clean_but_site_null_blames_server(self):
        """ACC 形状正确（七个键）仍为 null → 客户端无可改，锅在服务端。"""
        local = {"pairs": {"EQUIPMENT": "A320", "AIRLINE": "SJX",
                           "LIVERY": "SWIFT_A672", "ENGINES": "2"},
                 "acc_engines": 2, "acc_sent_server": True, "raw": "",
                 "acc_cfg_keys": {"extra": [], "extra_lights": []}}
        site = {"aircraft": {"equipment": "A320", "airline": "SJX",
                             "livery": "SWIFT_A672", "engines": None}}
        rc, out = self._run(local, site)
        self.assertEqual(rc, 1)
        self.assertIn("服务器未采纳", out)
        self.assertIn("客户端侧已无可改", out)
        self.assertIn("✓ config 只有白名单七个键", out)

    def test_acc_extra_keys_are_called_out(self):
        """多一个未知键就整条丢弃 —— 这是 2026-11-30 的真根因。"""
        local = {"pairs": {"EQUIPMENT": "A320", "AIRLINE": "SJX",
                           "LIVERY": "SWIFT_A672", "ENGINES": "2"},
                 "acc_engines": 2, "raw": "",
                 "acc_cfg_keys": {"extra": ["aircraft", "throttle_ratio"],
                                  "extra_lights": []}}
        site = {"aircraft": {"equipment": "A320", "airline": "SJX",
                             "livery": "SWIFT_A672", "engines": None}}
        rc, out = self._run(local, site)
        self.assertEqual(rc, 1)
        self.assertIn("白名单外的键：aircraft, throttle_ratio", out)
        self.assertIn("整条丢弃", out)

    def test_extra_lights_are_called_out(self):
        """灯也有 6 个的白名单，第 7 个同样是毒药。"""
        self.assertEqual(
            v.acc_cfg_audit('{"config":{"lights":{"strobe_on":true,'
                            '"recognition_on":true}}}')["extra_lights"],
            ["recognition_on"])
        self.assertEqual(v.acc_cfg_audit('{"config":{"engines":{}}}')["extra"], [])

    def test_site_missing_is_not_reported_as_rejected(self):
        """人不在线时不能说"服务器未采纳" —— 会被误读成又被丢了。"""
        local = {"pairs": {"EQUIPMENT": "A320", "AIRLINE": "SJX",
                           "LIVERY": "SWIFT_A672", "ENGINES": "2"},
                 "acc_engines": 2, "raw": ""}
        rc, out = self._run(local, {"error": "站点列表里没有呼号 SJX110 的在线记录"})
        self.assertEqual(rc, 1)
        self.assertIn("站点无记录", out)
        self.assertNotIn("服务器未采纳", out)

    def test_engines_zero_is_not_ok(self):
        """ENGINES=0 表示未知，绝不能因为 truthy 被判成 [OK]。"""
        local = {"pairs": {"EQUIPMENT": "A320", "AIRLINE": "SJX",
                           "LIVERY": "SWIFT_A672", "ENGINES": "0"},
                 "acc_engines": 0, "raw": ""}
        site = {"aircraft": {"equipment": "A320", "airline": "SJX",
                             "livery": "SWIFT_A672", "engines": 2}}
        rc, out = self._run(local, site)
        self.assertEqual(rc, 1)
        self.assertIn("本机没发", out)

    def test_all_fields_ok(self):
        local = {"pairs": {"EQUIPMENT": "A320", "AIRLINE": "SJX",
                           "LIVERY": "SWIFT_A672", "ENGINES": "2"},
                 "acc_engines": 2, "raw": ""}
        site = {"aircraft": {"equipment": "A320", "airline": "SJX",
                             "livery": "SWIFT_A672", "engines": 2}}
        rc, _ = self._run(local, site)
        self.assertEqual(rc, 0)


class TestRawPiLine(unittest.TestCase):
    """默认日志里只有 FSD 原始报文，没有 `[report]` 摘要行。

    只认摘要行会把「本机发了」误判成「本机没发」—— 实测踩过。
    """

    def test_parses_raw_pi_line(self):
        fd, path = tempfile.mkstemp(suffix=".log")
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write("12:31:05 [DEBUG] > #SBSJX110:SERVER:PI:GEN:"
                    "EQUIPMENT=A320:AIRLINE=SJX:LIVERY=SWIFT_A672:ENGINES=2\n")
        self.addCleanup(lambda: os.path.exists(path) and os.remove(path))
        local = v.read_local(path, "SJX110")
        self.assertEqual(local["pairs"]["EQUIPMENT"], "A320")
        self.assertEqual(local["pairs"]["LIVERY"], "SWIFT_A672")
        self.assertNotIn("error", local)

    def test_callsign_filter_still_works(self):
        fd, path = tempfile.mkstemp(suffix=".log")
        with os.fdopen(fd, "w", encoding="utf-8") as f:
            f.write("> #SBOTHER:SERVER:PI:GEN:EQUIPMENT=B738\n"
                    "> #SBSJX110:SERVER:PI:GEN:EQUIPMENT=A320\n")
        self.addCleanup(lambda: os.path.exists(path) and os.remove(path))
        self.assertEqual(v.read_local(path, "SJX110")["pairs"]["EQUIPMENT"], "A320")


class TestLatestLog(unittest.TestCase):
    def test_picks_newest_by_mtime(self):
        """按文件名排序会取到几天前那份（`xflysim-2026-11-29` > `…-28`），
        但用户真正在跑的是发布包里的客户端。必须按 mtime。"""
        d = tempfile.mkdtemp()
        self.addCleanup(lambda: shutil.rmtree(d, ignore_errors=True))
        old = os.path.join(d, "xflysim-2026-11-29.log")
        new = os.path.join(d, "xflysim-2026-11-28.log")   # 名字更小、时间更新
        for p in (old, new):
            open(p, "w").close()
        now = time.time()
        os.utime(old, (now - 600, now - 600))
        os.utime(new, (now, now))
        prev = os.environ.get("XFLYSIM_LOG_DIR")
        os.environ["XFLYSIM_LOG_DIR"] = d
        try:
            self.assertEqual(os.path.basename(v.latest_log()),
                             "xflysim-2026-11-28.log")
        finally:
            if prev is None:
                os.environ.pop("XFLYSIM_LOG_DIR", None)
            else:
                os.environ["XFLYSIM_LOG_DIR"] = prev


if __name__ == "__main__":
    unittest.main()
