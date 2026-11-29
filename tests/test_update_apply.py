"""更新助手（文件替换/回滚/重启）的单元测试。

不启动真实 exe：用伪造的 PE 文件 + 临时目录验证"备份 → 原子替换 → 回滚"，
以及作业结果文件与版本号落盘。
"""
from __future__ import annotations

import hashlib
import json
import os
import shutil
import struct
import tempfile
import unittest
import unittest.mock

from xfly_client import update_apply as UA
from xfly_client import update_service as US


def make_pe(path: str, payload: bytes = b"fake-pe-body") -> None:
    """造一个能过 MZ/PE 头校验的最小文件。"""
    data = bytearray(b"MZ" + b"\0" * 62)
    struct.pack_into("<I", data, 0x3C, 0x40)
    data.extend(b"\0" * (0x40 - len(data)))
    data.extend(b"PE\0\0")
    data.extend(payload)
    with open(path, "wb") as f:
        f.write(bytes(data))


def read(path: str) -> bytes:
    with open(path, "rb") as f:
        return f.read()


class TestPeCheck(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="xfu-apply-")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_looks_like_pe(self):
        good = os.path.join(self.tmp, "good.exe")
        make_pe(good)
        self.assertTrue(UA.looks_like_pe(good))

        html = os.path.join(self.tmp, "bad.exe")
        with open(html, "w", encoding="utf-8") as f:
            f.write("<html>404</html>")
        self.assertFalse(UA.looks_like_pe(html))

        stub = os.path.join(self.tmp, "stub.exe")
        with open(stub, "wb") as f:
            f.write(b"MZ")
        self.assertFalse(UA.looks_like_pe(stub))
        self.assertFalse(UA.looks_like_pe(os.path.join(self.tmp, "nope.exe")))

    def test_check_package_rejects_non_pe_and_bad_md5(self):
        bad = os.path.join(self.tmp, "bad.exe")
        with open(bad, "w", encoding="utf-8") as f:
            f.write("not a program")
        with self.assertRaises(US.UpdateError) as ctx:
            UA.check_package(bad)
        self.assertEqual(ctx.exception.code, "update_bad_package")

        good = os.path.join(self.tmp, "good.exe")
        make_pe(good)
        good_md5 = hashlib.md5(read(good)).hexdigest()
        UA.check_package(good, good_md5, log=lambda *a, **k: None)   # 不抛
        with self.assertRaises(US.UpdateError) as ctx:
            UA.check_package(good, "0" * 32, log=lambda *a, **k: None)
        self.assertEqual(ctx.exception.code, "update_bad_md5")

    def test_check_package_missing_or_empty(self):
        with self.assertRaises(US.UpdateError):
            UA.check_package(os.path.join(self.tmp, "nope.exe"))
        empty = os.path.join(self.tmp, "empty.exe")
        open(empty, "wb").close()
        with self.assertRaises(US.UpdateError):
            UA.check_package(empty)


class TestWait(unittest.TestCase):
    def test_pid_zero_means_no_wait(self):
        self.assertTrue(UA.wait_for_process_exit(0))

    def test_current_process_times_out(self):
        self.assertFalse(UA.wait_for_process_exit(os.getpid(), timeout=0.3))

    def test_dead_pid(self):
        self.assertTrue(UA.wait_for_process_exit(0x7FFFFFF, timeout=0.3))


class TestSwap(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="xfu-swap-")
        self.target = os.path.join(self.tmp, "XFlySimClient.exe")
        self.package = os.path.join(self.tmp, "pkg.exe")
        make_pe(self.target, b"old-version")
        make_pe(self.package, b"new-version")

    def tearDown(self):
        shutil.rmtree(self.tmp, ignore_errors=True)

    def test_swap_replaces_and_drops_backup(self):
        UA.swap_files(self.package, self.target, log=lambda *a, **k: None)
        self.assertIn(b"new-version", read(self.target))
        self.assertFalse(os.path.exists(self.target + ".bak"))
        self.assertFalse(os.path.exists(self.target + ".update-new"))

    def test_swap_creates_missing_target(self):
        os.remove(self.target)
        UA.swap_files(self.package, self.target, log=lambda *a, **k: None)
        self.assertTrue(os.path.isfile(self.target))
        self.assertFalse(os.path.exists(self.target + ".bak"))

    def test_swap_rolls_back_when_rename_fails(self):
        calls = []

        def flaky(src, dst, *a, **kw):
            calls.append((src, dst))
            if len(calls) == 2:            # 第二次 = staged → target 失败
                raise US.UpdateError("被占用", "update_locked")
            os.replace(src, dst)

        with unittest.mock.patch.object(UA, "_replace_with_retry", flaky):
            with self.assertRaises(US.UpdateError):
                UA.swap_files(self.package, self.target,
                              log=lambda *a, **k: None)
        self.assertIn(b"old-version", read(self.target))    # 旧版回来了
        self.assertFalse(os.path.exists(self.target + ".bak"))
        self.assertFalse(os.path.exists(self.target + ".update-new"))


class TestRunJob(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.mkdtemp(prefix="xfu-run-")
        self.appdir = os.path.join(self.tmp, "app")
        os.makedirs(self.appdir)
        self.target = os.path.join(self.appdir, "XFlySimClient.exe")
        self.package = os.path.join(self.tmp, "pkg.exe")
        make_pe(self.target, b"old")
        make_pe(self.package, b"new")
        self._env = unittest.mock.patch.dict(
            os.environ, {"APPDATA": os.path.join(self.tmp, "appdata"),
                         "XDG_CONFIG_HOME": os.path.join(self.tmp, "xdg")})
        self._env.start()

    def tearDown(self):
        self._env.stop()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _job(self, **over):
        data = {"package": self.package, "target": self.target,
                "version": "1.0.1",
                "md5": hashlib.md5(read(self.package)).hexdigest(),
                "wait_pid": 0, "restart": False}
        data.update(over)
        return US.UpdateJob(**data)

    def test_success_writes_result_and_version(self):
        job_path = os.path.join(self.tmp, "job.json")
        US.write_job(self._job(), job_path)
        rc = UA.run_job_file(job_path, log=lambda *a, **k: None)
        self.assertEqual(rc, 0)
        self.assertIn(b"new", read(self.target))
        res = US.read_result()
        self.assertTrue(res["ok"])
        self.assertEqual(res["version"], "1.0.1")
        self.assertEqual(US.read_installed_version(), "1.0.1")

    def test_failure_keeps_old_file_and_reports(self):
        bad_pkg = os.path.join(self.tmp, "bad.exe")
        with open(bad_pkg, "w", encoding="utf-8") as f:
            f.write("<html>404</html>")
        job_path = os.path.join(self.tmp, "job.json")
        US.write_job(self._job(package=bad_pkg, md5=""), job_path)
        with unittest.mock.patch.object(UA, "show_error_dialog", lambda *a, **k: None):
            rc = UA.run_job_file(job_path, log=lambda *a, **k: None)
        self.assertEqual(rc, 2)
        self.assertIn(b"old", read(self.target))     # 原文件没动
        res = US.read_result()
        self.assertFalse(res["ok"])
        self.assertIn("PE", res["message"])

    def test_missing_job_file(self):
        with unittest.mock.patch.object(UA, "show_error_dialog", lambda *a, **k: None):
            rc = UA.run_job_file(os.path.join(self.tmp, "nope.json"),
                                 log=lambda *a, **k: None)
        self.assertEqual(rc, 2)

    def test_xupdate_cli_delegates_to_helper(self):
        """XUpdate.exe --apply-package 是助手入口，CLI 层也要真的替换。"""
        import xupdate
        job_path = os.path.join(self.tmp, "job.json")
        US.write_job(self._job(), job_path)
        rc = xupdate.main(["--apply-package", job_path, "--quiet"])
        self.assertEqual(rc, 0)
        self.assertIn(b"new", read(self.target))
        self.assertEqual(US.read_installed_version(), "1.0.1")


class TestPackageMode(unittest.TestCase):
    """全量包（zip）自更新：软件中心发的是压缩包，不是裸 exe。

    文档原写"只支持单个 exe"，而软件中心是"全量包 + zip 解压铺根目录"。
    这里锁定新行为：助手按 zip 展开覆盖安装目录，且**落盘前**就确认包里带
    目标 exe 且是 PE，避免"覆盖完了才发现包里没有 exe"。
    """

    def setUp(self):
        import zipfile

        self.tmp = tempfile.mkdtemp(prefix="xfu-tree-")
        self.appdir = os.path.join(self.tmp, "app")
        os.makedirs(self.appdir)
        self.target = os.path.join(self.appdir, "XFlySimClient.exe")
        make_pe(self.target, b"old")
        # 老版本自带一个待覆盖的 webui 文件
        os.makedirs(os.path.join(self.appdir, "webui", "dist"))
        with open(os.path.join(self.appdir, "webui", "dist", "index.html"),
                  "w", encoding="utf-8") as f:
            f.write("old-ui")

        # 造一个全量包：exe + webui/dist + 一个子目录
        new_exe = os.path.join(self.tmp, "new.exe")
        make_pe(new_exe, b"new")
        self.package = os.path.join(self.tmp, "pkg.zip")
        with zipfile.ZipFile(self.package, "w") as zf:
            zf.write(new_exe, "XFlySimClient.exe")
            zf.writestr("webui/dist/index.html", "new-ui")
            zf.writestr("webui/dist/assets/app.js", "console.log(1)")
        self._env = unittest.mock.patch.dict(
            os.environ, {"APPDATA": os.path.join(self.tmp, "appdata"),
                         "XDG_CONFIG_HOME": os.path.join(self.tmp, "xdg")})
        self._env.start()
        # rc=2 路径会弹 MessageBoxW（**阻塞等点击**）—— 不 stub 的话套件
        # 在交互会话里必挂死（谁都不会去点那个框）。其它类是按调用点
        # patch 的，这里类内所有失败路径统一 stub。
        self._dialog = unittest.mock.patch.object(
            UA, "show_error_dialog", lambda *a, **k: None)
        self._dialog.start()

    def tearDown(self):
        self._dialog.stop()
        self._env.stop()
        shutil.rmtree(self.tmp, ignore_errors=True)

    def _job(self, **over):
        data = {"package": self.package, "target": self.target,
                "version": "1.0.1",
                "md5": hashlib.md5(read(self.package)).hexdigest(),
                "wait_pid": 0, "restart": False,
                "mode": "package", "root": self.appdir, "component": "client"}
        data.update(over)
        return US.UpdateJob(**data)

    def test_zip_package_overwrites_install_tree(self):
        job_path = os.path.join(self.tmp, "job.json")
        US.write_job(self._job(), job_path)
        rc = UA.run_job_file(job_path, log=lambda *a, **k: None)
        self.assertEqual(rc, 0)
        self.assertIn(b"new", read(self.target))          # exe 已换
        ui = os.path.join(self.appdir, "webui", "dist", "index.html")
        self.assertEqual(read(ui), b"new-ui")             # 静态资源也换
        self.assertTrue(os.path.isfile(
            os.path.join(self.appdir, "webui", "dist", "assets", "app.js")))
        self.assertEqual(US.read_installed_version(), "1.0.1")

    def test_partial_package_updates_only_listed_files(self):
        """部分包（只带 webui）是合法发布形态：不能因为"没有 exe"就拒绝。

        截图实测：服务端上传的包只有 `webui/dist/index.html`；客户端应只覆盖
        这个文件、保留旧 exe，然后照常重启。
        """
        import zipfile

        partial = os.path.join(self.tmp, "ui-only.zip")
        with zipfile.ZipFile(partial, "w", zipfile.ZIP_DEFLATED) as zf:
            zf.writestr("webui/dist/index.html", "partial-ui")
        job_path = os.path.join(self.tmp, "job-ui.json")
        US.write_job(self._job(package=partial,
                               md5=hashlib.md5(read(partial)).hexdigest()),
                     job_path)
        rc = UA.run_job_file(job_path, log=lambda *a, **k: None)
        self.assertEqual(rc, 0)
        ui = os.path.join(self.appdir, "webui", "dist", "index.html")
        self.assertEqual(read(ui), b"partial-ui")
        self.assertIn(b"old", read(self.target))     # exe 原样保留

    def test_partial_package_without_installed_exe_is_rejected(self):
        """没有旧 exe 又收到部分包 → 装完就没程序可跑了，必须在落盘前拒绝。"""
        import zipfile

        os.remove(self.target)
        partial = os.path.join(self.tmp, "ui-only2.zip")
        with zipfile.ZipFile(partial, "w") as zf:
            zf.writestr("webui/dist/index.html", "x")
        job_path = os.path.join(self.tmp, "job-ui2.json")
        US.write_job(self._job(package=partial,
                               md5=hashlib.md5(read(partial)).hexdigest()),
                     job_path)
        rc = UA.run_job_file(job_path, log=lambda *a, **k: None)
        self.assertEqual(rc, 2)
        ui = os.path.join(self.appdir, "webui", "dist", "index.html")
        self.assertEqual(read(ui), b"old-ui")        # 一个文件都没动

    def test_non_pe_exe_in_zip_is_rejected(self):
        import zipfile

        bad = os.path.join(self.tmp, "badpe.zip")
        with zipfile.ZipFile(bad, "w") as zf:
            zf.writestr("XFlySimClient.exe", "<html>404</html>")
        job_path = os.path.join(self.tmp, "job3.json")
        US.write_job(self._job(package=bad,
                               md5=hashlib.md5(read(bad)).hexdigest()),
                     job_path)
        rc = UA.run_job_file(job_path, log=lambda *a, **k: None)
        self.assertEqual(rc, 2)
        self.assertIn(b"old", read(self.target))

    def test_deflated_zip_with_pe_is_accepted(self):
        """真实打包工具默认 deflate；预检不能因为压缩就判成"不是 PE"。"""
        import zipfile

        new_exe = os.path.join(self.tmp, "d.exe")
        make_pe(new_exe, b"deflated")
        pkg = os.path.join(self.tmp, "deflate.zip")
        with zipfile.ZipFile(pkg, "w", zipfile.ZIP_DEFLATED) as zf:
            zf.write(new_exe, "XFlySimClient.exe")
        job_path = os.path.join(self.tmp, "job-deflate.json")
        US.write_job(self._job(package=pkg,
                               md5=hashlib.md5(read(pkg)).hexdigest()),
                     job_path)
        rc = UA.run_job_file(job_path, log=lambda *a, **k: None)
        self.assertEqual(rc, 0)
        self.assertIn(b"deflated", read(self.target))

    def test_wrapper_directory_is_stripped(self):
        """把 dist 文件夹右键压缩 → 包内是 `XFlySimClientClient/…`，必须剥壳。

        不剥的话 exe 会落到子目录，重启的还是旧 exe（用户看到"更新成功但版本没变"）。
        """
        import zipfile

        new_exe = os.path.join(self.tmp, "w.exe")
        make_pe(new_exe, b"wrapped")
        pkg = os.path.join(self.tmp, "wrapped.zip")
        with zipfile.ZipFile(pkg, "w", zipfile.ZIP_DEFLATED) as zf:
            zf.write(new_exe, "XFlySimClient-v1.0.1/XFlySimClient.exe")
            zf.writestr("XFlySimClient-v1.0.1/webui/dist/index.html", "wrapped-ui")
        job_path = os.path.join(self.tmp, "job-wrap.json")
        US.write_job(self._job(package=pkg,
                               md5=hashlib.md5(read(pkg)).hexdigest()),
                     job_path)
        rc = UA.run_job_file(job_path, log=lambda *a, **k: None)
        self.assertEqual(rc, 0)
        self.assertIn(b"wrapped", read(self.target))
        self.assertEqual(
            read(os.path.join(self.appdir, "webui", "dist", "index.html")),
            b"wrapped-ui")
        self.assertFalse(os.path.isdir(
            os.path.join(self.appdir, "XFlySimClient-v1.0.1")))

    def test_zero_byte_exe_reports_the_real_reason(self):
        """截图里的失败：包里 exe 是 0 字节，必须直接说明而不是笼统"不是 PE"。"""
        import zipfile

        pkg = os.path.join(self.tmp, "zero.zip")
        with zipfile.ZipFile(pkg, "w") as zf:
            zf.writestr("XFlySimClient.exe", b"")
        job_path = os.path.join(self.tmp, "job-zero.json")
        US.write_job(self._job(package=pkg,
                               md5=hashlib.md5(read(pkg)).hexdigest()),
                     job_path)
        rc = UA.run_job_file(job_path, log=lambda *a, **k: None)
        self.assertEqual(rc, 2)
        res = US.read_result()
        self.assertFalse(res["ok"])
        self.assertIn("0 字节", res.get("message", ""))
        self.assertIn(b"old", read(self.target))

    def test_job_roundtrip_keeps_package_fields(self):
        job_path = os.path.join(self.tmp, "job4.json")
        US.write_job(self._job(link="https://host/pkg.zip"), job_path)
        back = US.read_job(job_path)
        self.assertEqual(back.mode, "package")
        self.assertEqual(back.root, self.appdir)
        self.assertEqual(back.component, "client")
        self.assertEqual(back.link, "https://host/pkg.zip")

    def test_read_job_rejects_unknown_mode(self):
        job_path = os.path.join(self.tmp, "job5.json")
        US.write_job(self._job(), job_path)
        with open(job_path, "r", encoding="utf-8") as f:
            data = json.load(f)
        data["mode"] = "carrier-pigeon"
        with open(job_path, "w", encoding="utf-8") as f:
            json.dump(data, f)
        with self.assertRaises(US.UpdateError):
            US.read_job(job_path)


if __name__ == "__main__":
    unittest.main()
