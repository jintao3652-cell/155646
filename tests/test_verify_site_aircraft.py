"""站点核对工具的回归测试。

关键不变量：engines 的"本机已发"必须从发往 SERVER 的全量 ACC 里读
（`config.aircraft.engines`），**不能**从 PI 的 `ENGINES=` 占位读 ——
后者被服务器忽略，用它判断会把"没发 ACC"误判成"服务器未采纳"。
"""

import contextlib
import io
import os
import tempfile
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
    def test_acc_sent_but_site_null_is_server_not_adopted(self):
        local = {"pairs": {"EQUIPMENT": "A320", "AIRLINE": "SJX",
                           "LIVERY": "SWIFT_A672", "ENGINES": "2"},
                 "acc_engines": 2, "acc_sent_server": True, "raw": ""}
        site = {"aircraft": {"equipment": "A320", "airline": "SJX",
                             "livery": "SWIFT_A672", "engines": None}}
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = v.print_table(local, site, "SJX110")
        out = buf.getvalue()
        self.assertEqual(rc, 1)
        self.assertIn("服务器未采纳", out)
        self.assertIn("pyfsd", out)
        self.assertIn("本机已向 SERVER 发全量 ACC", out)

    def test_engines_zero_is_not_ok(self):
        """ENGINES=0 表示未知，绝不能因为 truthy 被判成 [OK]。"""
        local = {"pairs": {"EQUIPMENT": "A320", "AIRLINE": "SJX",
                           "LIVERY": "SWIFT_A672", "ENGINES": "0"},
                 "acc_engines": 0, "raw": ""}
        site = {"aircraft": {"equipment": "A320", "airline": "SJX",
                             "livery": "SWIFT_A672", "engines": 2}}
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = v.print_table(local, site, "SJX110")
        self.assertEqual(rc, 1)
        self.assertIn("本机没发", buf.getvalue())

    def test_all_fields_ok(self):
        local = {"pairs": {"EQUIPMENT": "A320", "AIRLINE": "SJX",
                           "LIVERY": "SWIFT_A672", "ENGINES": "2"},
                 "acc_engines": 2, "raw": ""}
        site = {"aircraft": {"equipment": "A320", "airline": "SJX",
                             "livery": "SWIFT_A672", "engines": 2}}
        buf = io.StringIO()
        with contextlib.redirect_stdout(buf):
            rc = v.print_table(local, site, "SJX110")
        self.assertEqual(rc, 0)


if __name__ == "__main__":
    unittest.main()
