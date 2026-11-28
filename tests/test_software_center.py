"""软件中心组件目录与更新流水线测试。

对应管理中心「数据中心 → 版本管理」的真实契约：

    GET {api}/softwareVersion/latest/{uuid}
    GET {api}/softwareVersion/logs/{uuid}
    GET {api}/software/latest/{uuid}          （旧路径别名）
    GET {api}/software/logs/{uuid}

以及用户明确要求的落盘规则：非 zip 放根目录、zip 解压后丢根目录、
每次都是全量包（不做增量比对，直接覆盖）。
"""
from __future__ import annotations

import hashlib
import io
import json
import os
import tempfile
import unittest
import unittest.mock
import zipfile

from xfly_client import software_center as C
from xfly_client import software_update as S
from xfly_client import update_service as US
from xfly_client import updater as U

API = "https://api.example.test/pilot"
MC_UUID = "8ce1a9d6-55dd-4b05-8e2d-3bf7eb2f8fed"
XC_UUID = "0963c3a9-1c4d-4408-aa5d-6603dc884c81"
XS_UUID = "dd2d251f-10af-4a5f-b915-79b059f26b82"


def _zip(files: dict[str, bytes]) -> bytes:
    buf = io.BytesIO()
    with zipfile.ZipFile(buf, "w") as zf:
        for name, data in files.items():
            zf.writestr(name, data)
    return buf.getvalue()


class _Fetcher:
    """按 URL 返回预置内容；记录被请求过的 URL。"""

    def __init__(self, routes: dict[str, bytes]) -> None:
        self.routes = routes
        self.urls: list[str] = []

    def __call__(self, url: str, timeout: int = 20) -> bytes:
        self.urls.append(url)
        if url not in self.routes:
            raise AssertionError(f"unexpected url {url}")
        return self.routes[url]


def _release_json(data: bytes, version: str = "1.0.1",
                  link: str = f"{API}/files/MConnect.zip") -> bytes:
    return json.dumps({
        "softwareName": "XFlySim Client",
        "version": version,
        "logs": "1. 修复 FSD 断线重连偶发失败\n2. 优化 CSL 模型匹配速度\n3. 新增客户端在线更新",
        "link": link,
        "md5": hashlib.md5(data).hexdigest(),
        "createdTime": "2026-11-27 15:30:00",
    }, ensure_ascii=False).encode()


class TestComponentRegistry(unittest.TestCase):
    def test_builtin_uuids_match_admin_panel(self):
        self.assertEqual(C.DEFAULT_UUIDS["mconnect"], MC_UUID)
        self.assertEqual(C.DEFAULT_UUIDS["xconnect"], XC_UUID)
        self.assertEqual(C.DEFAULT_UUIDS["xshare"], XS_UUID)
        # 客户端自身没有内置 uuid（走另一条通道），未配置时应为空
        self.assertEqual(C.resolve_uuid("client"), "")

    def test_unknown_component_rejected(self):
        with self.assertRaises(C.ComponentError):
            C.normalize_component("xshare2")

    def test_component_name_is_case_insensitive(self):
        self.assertEqual(C.normalize_component(" MConnect "), "mconnect")

    def test_env_override_per_component(self):
        with unittest.mock.patch.dict(os.environ,
                                      {"XFLYSIM_SOFTWARE_UUID_MCONNECT": "u-1"}):
            self.assertEqual(C.resolve_uuid("mconnect"), "u-1")
            # 其它组件不受影响
            self.assertEqual(C.resolve_uuid("xconnect"), XC_UUID)

    def test_explicit_uuid_wins(self):
        self.assertEqual(C.resolve_uuid("mconnect", "explicit"), "explicit")


class TestUrls(unittest.TestCase):
    def test_latest_and_logs_both_prefixes(self):
        self.assertEqual(
            C.latest_url("mconnect", API),
            f"{API}/softwareVersion/latest/{MC_UUID}")
        self.assertEqual(
            C.logs_url("mconnect", API, legacy=True),
            f"{API}/software/logs/{MC_UUID}")

    def test_trailing_slash_in_api(self):
        self.assertEqual(
            S.latest_endpoint(API + "/", MC_UUID),
            f"{API}/softwareVersion/latest/{MC_UUID}")

    def test_missing_config_returns_empty(self):
        self.assertEqual(C.latest_url("client", API), "")   # 无 uuid
        self.assertEqual(C.latest_url("mconnect", ""), "")  # 无 api


class TestInstallRoot(unittest.TestCase):
    def setUp(self):
        self.base = tempfile.mkdtemp(prefix="xfsc-")

    def test_client_lands_in_program_dir(self):
        self.assertEqual(C.install_root("client", self.base),
                         os.path.abspath(self.base))

    def test_mconnect_defaults_to_program_dir(self):
        self.assertEqual(C.install_root("mconnect", self.base),
                         os.path.abspath(self.base))
        self.assertEqual(
            C.install_root("mconnect", self.base, mconnect_dir="D:/MC"),
            os.path.abspath("D:/MC"))

    def test_xconnect_needs_xplane_root(self):
        with self.assertRaises(U.PreconditionError):
            C.install_root("xconnect", self.base)
        self.assertEqual(
            C.install_root("xconnect", self.base, xplane_dir="E:/XP12"),
            os.path.abspath("E:/XP12"))

    def test_xshare_needs_own_dir(self):
        with self.assertRaises(U.PreconditionError):
            C.install_root("xshare", self.base)
        self.assertEqual(
            C.install_root("xshare", self.base, xshare_dir="D:/XShare"),
            os.path.abspath("D:/XShare"))


class TestPipeline(unittest.TestCase):
    def setUp(self):
        self.root = tempfile.mkdtemp(prefix="xfsc-root-")
        self.files = {"MConnect.exe": b"NEW-EXE",
                      "plugins/helper.dll": b"DLL"}
        self.zip_bytes = _zip(self.files)
        self.latest_url = f"{API}/softwareVersion/latest/{MC_UUID}"
        self.dl_url = f"{API}/files/MConnect.zip"
        self.fetcher = _Fetcher({
            self.latest_url: _release_json(self.zip_bytes),
            self.dl_url: self.zip_bytes,
        })

    def test_check_reports_available_with_logs(self):
        rep = C.check("mconnect", api=API, fetch=self.fetcher, root=self.root)
        self.assertTrue(rep["update_available"])
        self.assertEqual(rep["version"], "1.0.1")
        self.assertIn("CSL", rep["logs"])
        self.assertEqual(rep["uuid"], MC_UUID)

    def test_update_applies_zip_flat_into_root(self):
        rep = C.update("mconnect", self.root, api=API, fetch=self.fetcher)
        self.assertTrue(rep["ok"], rep)
        self.assertTrue(rep["zipped"])
        # zip 解压后按包内相对路径落根目录，不额外套一层目录
        with open(os.path.join(self.root, "MConnect.exe"), "rb") as fh:
            self.assertEqual(fh.read(), b"NEW-EXE")
        self.assertTrue(
            os.path.isfile(os.path.join(self.root, "plugins", "helper.dll")))
        # 版本写进组件键，不是硬编码的 client
        installed = U.installed_versions(self.root)
        self.assertEqual(installed.get("mconnect"), "1.0.1")
        self.assertNotIn("client", installed)
        # 成功后不留备份文件
        leftovers = [n for n in os.listdir(self.root) if n.endswith(".xupdate-bak")]
        self.assertEqual(leftovers, [])

    def test_second_run_skips_when_version_same(self):
        C.update("mconnect", self.root, api=API, fetch=self.fetcher)
        rep = C.update("mconnect", self.root, api=API, fetch=self.fetcher)
        self.assertTrue(rep.get("skipped"), rep)

    def test_force_reapplies_same_version(self):
        C.update("mconnect", self.root, api=API, fetch=self.fetcher)
        rep = C.update("mconnect", self.root, api=API, fetch=self.fetcher,
                       force=True)
        self.assertFalse(rep.get("skipped"))
        self.assertTrue(rep["ok"])

    def test_non_zip_package_uses_link_filename(self):
        exe = b"RAW-EXE"
        dl = f"{API}/files/XFlySimClient.exe"
        fetcher = _Fetcher({
            self.latest_url: _release_json(exe, link=dl),
            dl: exe,
        })
        rep = C.update("mconnect", self.root, api=API, fetch=fetcher)
        self.assertTrue(rep["ok"], rep)
        self.assertFalse(rep["zipped"])
        self.assertTrue(os.path.isfile(os.path.join(self.root,
                                                    "XFlySimClient.exe")))

    def test_md5_mismatch_writes_nothing(self):
        bad = dict(self.fetcher.routes)
        bad[self.latest_url] = _release_json(b"OTHER")
        with self.assertRaises(S.SoftwareUpdateError):
            C.update("mconnect", self.root, api=API, fetch=_Fetcher(bad))
        self.assertFalse(os.path.exists(os.path.join(self.root,
                                                     "MConnect.exe")))

    def test_history_uses_logs_endpoint(self):
        logs_url = f"{API}/softwareVersion/logs/{MC_UUID}"
        fetcher = _Fetcher({
            logs_url: json.dumps({
                "softwareName": "XFlySim Client",
                "records": [
                    {"version": "1.0.1", "logs": "修复若干问题",
                     "createdTime": "2026-11-27 15:30:00"},
                ],
            }, ensure_ascii=False).encode(),
        })
        records = C.history("mconnect", api=API, fetch=fetcher)
        self.assertEqual(records[0]["version"], "1.0.1")


class TestClientUpdateUrl(unittest.TestCase):
    """客户端在线更新要能吃"软件中心 base+uuid"这套配置。"""

    def test_builds_latest_url_from_software_center(self):
        with unittest.mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("XFLYSIM_UPDATE_URL", None)
            with unittest.mock.patch.object(US, "UPDATE_API_URL", ""):
                url = US.resolve_api_url(software_api=API,
                                         software_uuid="client-uuid")
        self.assertEqual(url, f"{API}/softwareVersion/latest/client-uuid")

    def test_explicit_url_still_wins(self):
        url = US.resolve_api_url("https://full.example/latest",
                                 software_api=API, software_uuid="u")
        self.assertEqual(url, "https://full.example/latest")

    def test_unconfigured_stays_disabled(self):
        with unittest.mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("XFLYSIM_UPDATE_URL", None)
            os.environ.pop("XFLYSIM_SOFTWARE_API", None)
            os.environ.pop("XFLYSIM_SOFTWARE_UUID", None)
            with unittest.mock.patch.object(US, "UPDATE_API_URL", ""):
                self.assertEqual(US.resolve_api_url(), "")

    def test_manager_disables_without_config(self):
        with unittest.mock.patch.dict(os.environ, {}, clear=False):
            os.environ.pop("XFLYSIM_UPDATE_URL", None)
            with unittest.mock.patch.object(US, "UPDATE_API_URL", ""):
                mgr = US.UpdateManager(base_dir=tempfile.mkdtemp())
        self.assertEqual(mgr.state()["state"], "disabled")


class TestCliComponent(unittest.TestCase):
    """端到端：xupdate --software-component mconnect 走真实 HTTP 接口。"""

    def setUp(self):
        import threading
        from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer

        zip_bytes = _zip({"MConnect.exe": b"NEW-EXE"})   # 闭包捕获（方法里的
        # self 是 handler 实例，不是 TestCase —— 用 self.xxx 会 AttributeError，
        # 表现为 "Remote end closed connection without response"）
        latest_path = f"/api/softwareVersion/latest/{MC_UUID}"
        pkg_path = "/api/files/MConnect.zip"
        payload = _release_json(zip_bytes,
                                link=f"http://127.0.0.1:PORT{pkg_path}")

        class _Handler(BaseHTTPRequestHandler):
            def do_GET(self):                      # noqa: N802
                if self.path == latest_path:
                    body = payload.replace(
                        b"PORT", str(self.server.server_address[1]).encode())
                    self.send_response(200)
                    self.send_header("Content-Type", "application/json")
                    self.send_header("Content-Length", str(len(body)))
                    self.end_headers()
                    self.wfile.write(body)
                elif self.path == pkg_path:
                    self.send_response(200)
                    self.send_header("Content-Type", "application/zip")
                    self.send_header("Content-Length", str(len(zip_bytes)))
                    self.end_headers()
                    self.wfile.write(zip_bytes)
                else:
                    self.send_response(404)
                    self.end_headers()

            def log_message(self, *a):             # 保持测试输出干净
                pass

        self.server = ThreadingHTTPServer(("127.0.0.1", 0), _Handler)
        self.thread = threading.Thread(target=self.server.serve_forever,
                                       daemon=True)
        self.thread.start()
        self.api = f"http://127.0.0.1:{self.server.server_address[1]}/api"

    def tearDown(self):
        self.server.shutdown()
        self.server.server_close()

    def test_apply_via_component_flag(self):
        import contextlib
        import io as _io

        import xupdate

        root = tempfile.mkdtemp(prefix="xfsc-cli-")
        out = _io.StringIO()
        with contextlib.redirect_stdout(out):
            code = xupdate.main([
                "--software-api", self.api,
                "--software-component", "mconnect",
                "--base-dir", root,
                "--apply", "--json",
            ])
        self.assertEqual(code, 0, out.getvalue())
        report = json.loads(out.getvalue())
        self.assertEqual(report["component"], "mconnect")
        self.assertTrue(report["ok"], report)
        self.assertEqual(
            U.installed_versions(root).get("mconnect"), "1.0.1")
        self.assertTrue(os.path.isfile(os.path.join(root, "MConnect.exe")))

    def test_check_only_does_not_write(self):
        import contextlib
        import io as _io

        import xupdate

        root = tempfile.mkdtemp(prefix="xfsc-cli2-")
        out = _io.StringIO()
        with contextlib.redirect_stdout(out):
            code = xupdate.main([
                "--software-api", self.api,
                "--software-component", "mconnect",
                "--base-dir", root, "--json",
            ])
        self.assertEqual(code, 1, out.getvalue())   # 1 = 有可用更新
        report = json.loads(out.getvalue())
        self.assertTrue(report["update_available"])
        self.assertEqual(os.listdir(root), [])      # 未落盘


class TestEndpointFallback(unittest.TestCase):
    """线上只部署了 `/software/`（`/softwareVersion/` 404），必须自动回退。"""

    def test_falls_back_to_legacy_on_404(self):
        from xfly_client.updater import UpdateError

        zipped = _zip({"MConnect.exe": b"NEW-EXE"})
        new_url = f"{API}/softwareVersion/latest/{MC_UUID}"
        old_url = f"{API}/software/latest/{MC_UUID}"
        dl_url = f"{API}/files/MConnect.zip"

        def fetch(url: str, timeout: int = 20) -> bytes:
            if url == new_url:
                raise UpdateError(f"download failed: {url} (HTTP Error 404)")
            if url == old_url:
                return _release_json(zipped, link=dl_url)
            if url == dl_url:
                return zipped
            raise AssertionError(url)

        rep = C.check("mconnect", api=API, fetch=fetch)
        self.assertEqual(rep["path"], "software")
        self.assertEqual(rep["version"], "1.0.1")

    def test_no_fallback_on_non_404(self):
        from xfly_client.updater import UpdateError

        def fetch(url: str, timeout: int = 20) -> bytes:
            raise UpdateError(f"download failed: {url} (HTTP Error 403)")

        with self.assertRaises((UpdateError, S.SoftwareUpdateError)):
            C.check("mconnect", api=API, fetch=fetch)


if __name__ == "__main__":
    unittest.main()