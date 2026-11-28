"""启动检查三组件更新的回归测试。

要求（用户口径）：客户端一启动就要知道 client / XConnect / MConnect
三个组件有没有更新；任何单个组件失败都不影响另外两个。
"""
from __future__ import annotations

import json
import os
import shutil
import tempfile
import unittest
import unittest.mock

from xfly_client import component_updates as CU
from xfly_client import updater as U

API = "https://api.example.test/pilot/api"
MC_UUID = "8ce1a9d6-55dd-4b05-8e2d-3bf7eb2f8fed"
XC_UUID = "0963c3a9-1c4d-4408-aa5d-6603dc884c81"


def _latest(version: str, uuid: str) -> bytes:
    """线上真实形状：code/data 外壳（见 software_update._unwrap_envelope）。"""
    return json.dumps({
        "code": 20000, "message": "操作成功",
        "data": {"uuid": uuid, "softwareName": "X", "version": version,
                 "logs": "", "link": f"{API}/f/{uuid}.zip",
                 "md5": "a" * 32, "createdTime": "2026-11-27T15:30:00"},
    }, ensure_ascii=False).encode()


def _fetcher(latest: dict[str, str]):
    """latest: uuid -> version；返回 (fetch, seen)。"""
    seen: list[str] = []

    def fetch(url: str, timeout: int = 8) -> bytes:
        seen.append(url)
        for uuid, ver in latest.items():
            if uuid in url and "latest" in url:
                return _latest(ver, uuid)
        raise AssertionError(f"unexpected url {url}")

    return fetch, seen


class TestComponentCheck(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix="cu-")

    def tearDown(self):
        shutil.rmtree(self.root, ignore_errors=True)

    def _install(self, component: str, version: str) -> None:
        path = os.path.join(self.root, U.INSTALLED_FILE)
        data = {"schema": "xflysim-update-installed", "versions": {}}
        if os.path.isfile(path):
            with open(path, "r", encoding="utf-8") as f:
                data = json.load(f)
        data.setdefault("versions", {})[component] = version
        with open(path, "w", encoding="utf-8") as f:
            json.dump(data, f)

    def test_three_components_reported(self):
        self._install("mconnect", "0.0.0.dev")
        self._install("client", "1.0.0")
        fetch, seen = _fetcher({MC_UUID: "0.0.1", XC_UUID: "0.0.2"})
        results = CU.check_all(
            api=API, uuid="client-uuid", base_dir=self.root,
            xplane_dir=self.root, fetch=fetch)
        by = {r["component"]: r for r in results}
        self.assertEqual(set(by), {"client", "mconnect", "xconnect"})
        # MConnect：本地 0.0.0.dev，远端 0.0.1 → 有更新
        self.assertEqual(by["mconnect"]["latest"], "0.0.1")
        self.assertTrue(by["mconnect"]["update_available"])
        # XConnect：本地未装 → 只报最新，不下"有更新"的结论
        self.assertEqual(by["xconnect"]["latest"], "0.0.2")
        self.assertIsNone(by["xconnect"]["update_available"])
        # 三次 requests：三个组件各一次
        self.assertEqual(len([u for u in seen if "latest" in u]), 3)

    def test_up_to_date_is_not_flagged(self):
        self._install("mconnect", "0.0.1")
        fetch, _ = _fetcher({MC_UUID: "0.0.1"})
        res = CU.check_all(api=API, base_dir=self.root, xplane_dir=self.root,
                           fetch=fetch, components=("mconnect",))
        self.assertFalse(res[0]["update_available"])
        self.assertIn("已是最新", CU.summary_line(res[0]))

    def test_one_component_failure_does_not_break_others(self):
        self._install("mconnect", "0.0.0.dev")

        def fetch(url: str, timeout: int = 8) -> bytes:
            if MC_UUID in url:
                raise OSError("network down")
            return _latest("0.0.2", XC_UUID)

        res = CU.check_all(api=API, base_dir=self.root, xplane_dir=self.root,
                           fetch=fetch, components=("mconnect", "xconnect"))
        by = {r["component"]: r for r in res}
        self.assertTrue(by["mconnect"]["error"])
        self.assertEqual(by["xconnect"]["latest"], "0.0.2")
        self.assertIn("检查失败", CU.summary_line(by["mconnect"]))

    def test_client_without_config_is_skipped(self):
        fetch, seen = _fetcher({MC_UUID: "0.0.1"})
        with unittest.mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("XFLYSIM_UPDATE_URL", None)
            with unittest.mock.patch.object(CU.US, "UPDATE_API_URL", ""):
                res = CU.check_all(api="", uuid="", base_dir=self.root,
                                   fetch=fetch, components=("client",))
        self.assertEqual(res[0]["note"], "未配置更新源")
        self.assertEqual(seen, [])          # 未配置就不发请求

    def test_background_thread_reports_once(self):
        got: list[list[dict]] = []
        self._install("mconnect", "0.0.0.dev")
        fetch, _ = _fetcher({MC_UUID: "0.0.1", XC_UUID: "0.0.1"})
        # start_background 不暴露 fetch 参数（生产走真实网络），测试里把
        # check_all 换成注入了假 fetcher 的版本，验证"线程跑一次并回调一次"。
        orig = CU.check_all
        try:
            CU.check_all = lambda **kw: orig(fetch=fetch, **kw)
            th = CU.start_background(api=API, base_dir=self.root,
                                     xplane_dir=self.root,
                                     on_result=got.append)
            th.join(timeout=10)
        finally:
            CU.check_all = orig
        self.assertFalse(th.is_alive())
        self.assertEqual(len(got), 1)
        self.assertEqual(len(got[0]), 3)


class TestSummaryLines(unittest.TestCase):
    def test_lines(self):
        self.assertIn("有新版本 0.0.1",
                      CU.summary_line({"component": "mconnect",
                                       "update_available": True,
                                       "latest": "0.0.1",
                                       "installed": "0.0.0.dev"}))
        self.assertIn("已是最新",
                      CU.summary_line({"component": "xconnect",
                                       "update_available": False,
                                       "latest": "1.0", "installed": "1.0"}))
        self.assertIn("未配置更新源",
                      CU.summary_line({"component": "client",
                                       "note": "未配置更新源"}))
        self.assertIn("已装版本未知",
                      CU.summary_line({"component": "xconnect",
                                       "note": "已装版本未知",
                                       "latest": "0.0.2"}))
        self.assertIn("检查失败",
                      CU.summary_line({"component": "mconnect",
                                       "error": "boom"}))


if __name__ == "__main__":
    unittest.main()