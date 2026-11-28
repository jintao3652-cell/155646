"""软件中心（飞行员中心）发布包解析器。

与 ``updater.py`` 的“清单逐文件更新”不同，这里处理软件中心托管的
**单个发布包**：先取版本信息，再按包内容落盘。

接口（``api_base`` 为服务根地址，``uuid`` 为软件标识）：

    GET {api_base}/softwareVersion/latest/{uuid}
        -> {"softwareName", "version", "logs", "link", "md5", "createdTime"}
    GET {api_base}/softwareVersion/logs/{uuid}
        -> {"softwareName", "records": [{"version", "logs", "createdTime"}]}

    ``/software/latest/{uuid}`` 与 ``/software/logs/{uuid}`` 作为旧路径别名。

落盘规则（用户需求，不可改）：

1. 下载文件**不是 zip**：直接放进根目录（文件名取下载链接末段）；
2. 下载文件**是 zip**：先解压，按包内相对路径放进根目录，不额外套一层
   以压缩包命名的子目录。

安全边界：校验服务端 md5、单包大小上限、zip slip（绝对路径/盘符/``..``
以及符号链接逃出根目录），落盘前先备份、失败整体回滚。不碰清单里没有
列出的文件。
"""
from __future__ import annotations

import hashlib
import io
import json
import os
import re
import zipfile
from dataclasses import dataclass, field
from typing import Callable
from urllib.parse import quote, unquote, urljoin, urlparse

from . import updater as U
from .logutil import redact

Fetcher = Callable[[str, int], bytes]

_MD5_RE = re.compile(r"^[0-9a-fA-F]{32}$")
_LATEST_PATH = "softwareVersion/latest/{uuid}"
_LOGS_PATH = "softwareVersion/logs/{uuid}"
_LEGACY_LATEST_PATH = "software/latest/{uuid}"
_LEGACY_LOGS_PATH = "software/logs/{uuid}"


class SoftwareUpdateError(U.UpdateError):
    """软件中心响应/发布包不合法。"""


@dataclass
class Release:
    software_name: str
    version: str
    logs: str
    link: str
    md5: str
    created_time: str

    @property
    def md5_hex(self) -> str:
        return self.md5.lower()


@dataclass
class PackageResult:
    """落盘结果；语义与 updater.ApplyResult 对齐。"""

    replaced: list[str] = field(default_factory=list)
    md5_ok: bool = False
    zipped: bool = False
    error: str = ""

    @property
    def ok(self) -> bool:
        return not self.error

    def summary(self) -> dict:
        return {
            "ok": self.ok,
            "md5_ok": self.md5_ok,
            "zipped": self.zipped,
            "replaced_files": len(self.replaced),
            "error": self.error,
        }


# ---------------------------------------------------------------- 解析

def _unwrap_envelope(data: dict) -> dict:
    """剥掉服务端的 `{code,message,data}` 外壳。

    线上实测（2026-11-27）：`GET /pilot/api/software/latest/{uuid}` 返回

        {"code":20000,"message":"操作成功","data":{"uuid":…,"version":…}}

    而契约文档给的是**裸对象**。两种都要能吃：`data` 里像"发布记录"
    （有 version/records/softwareName）才剥，其它形状原样返回。
    业务错误（如 code=51000 软件不存在）在这里转成异常，不再表现为
    "latest response has no version" 这种误导性报错。
    """
    if not isinstance(data, dict):
        return data
    code = data.get("code")
    if code is not None and str(code) not in ("200", "20000"):
        msg = str(data.get("message") or "").strip()
        raise SoftwareUpdateError(
            f"服务端拒绝：code={code} {msg}".strip())
    inner = data.get("data")
    if isinstance(inner, dict) and any(
            k in inner for k in ("version", "records", "softwareName")):
        return inner
    return data


def parse_release(data: dict) -> Release:
    """校验并规范化 ``latest`` 接口响应（兼容裸对象与 code/data 外壳）。"""
    data = _unwrap_envelope(data)
    if not isinstance(data, dict):
        raise SoftwareUpdateError("latest response must be a JSON object")
    version = str(data.get("version", "") or "").strip()
    link = str(data.get("link", "") or "").strip()
    md5 = str(data.get("md5", "") or "").strip()
    if not version:
        raise SoftwareUpdateError("latest response has no version")
    if not link:
        raise SoftwareUpdateError("latest response has no download link")
    if not _MD5_RE.match(md5):
        raise SoftwareUpdateError("latest response has invalid md5")
    return Release(
        software_name=str(data.get("softwareName", "") or "").strip(),
        version=version,
        logs=str(data.get("logs", "") or "").strip(),
        link=link,
        md5=md5,
        created_time=str(data.get("createdTime", "") or "").strip(),
    )


def parse_logs(data: dict) -> list[dict]:
    """校验 ``logs`` 接口响应，返回版本记录列表（兼容 code/data 外壳）。"""
    data = _unwrap_envelope(data)
    if not isinstance(data, dict) or not isinstance(data.get("records"), list):
        raise SoftwareUpdateError("logs response must contain records[]")
    out: list[dict] = []
    for item in data["records"]:
        if not isinstance(item, dict):
            raise SoftwareUpdateError("invalid record in logs response")
        out.append({
            "version": str(item.get("version", "") or "").strip(),
            "logs": str(item.get("logs", "") or "").strip(),
            "createdTime": str(item.get("createdTime", "") or "").strip(),
        })
    return out


def _endpoint(api_base: str, path: str) -> str:
    return f"{api_base.rstrip('/')}/{path}"


def latest_endpoint(api_base: str, uuid: str, *, legacy: bool = False) -> str:
    """`latest` 端点 URL（供 update_service / software_center 共用）。

    旧路径 `/software/latest/{uuid}` 只作为别名保留：管理面板本身两套路径
    都活，线上以 `/softwareVersion/` 为准。
    """
    path = _LEGACY_LATEST_PATH if legacy else _LATEST_PATH
    return _endpoint(api_base, path.format(uuid=quote(uuid, safe="")))


def logs_endpoint(api_base: str, uuid: str, *, legacy: bool = False) -> str:
    path = _LEGACY_LOGS_PATH if legacy else _LOGS_PATH
    return _endpoint(api_base, path.format(uuid=quote(uuid, safe="")))


def fetch_json(url: str, fetch: Fetcher, timeout: int) -> dict:
    raw = fetch(url, timeout)
    try:
        data = json.loads(raw.decode("utf-8"))
    except (UnicodeDecodeError, json.JSONDecodeError) as e:
        raise SoftwareUpdateError(
            f"invalid JSON from {redact(url)}: {e}") from e
    if not isinstance(data, dict):
        raise SoftwareUpdateError(f"expected JSON object from {redact(url)}")
    return data


def fetch_release(api_base: str, uuid: str, fetch: Fetcher,
                  timeout: int = 20, *, legacy: bool = False) -> Release:
    """读取最新版本信息；legacy=True 用 ``/software/latest`` 旧路径。"""
    return parse_release(
        fetch_json(latest_endpoint(api_base, uuid, legacy=legacy),
                   fetch, timeout))


def fetch_logs(api_base: str, uuid: str, fetch: Fetcher,
               timeout: int = 20, *, legacy: bool = False) -> list[dict]:
    return parse_logs(
        fetch_json(logs_endpoint(api_base, uuid, legacy=legacy),
                   fetch, timeout))


def resolve_download_url(api_base: str, link: str) -> str:
    """link 为绝对 URL 时原样使用，相对路径按 API 根地址解析。"""
    if urlparse(link).scheme in ("http", "https", "file"):
        return link
    return urljoin(api_base.rstrip("/") + "/", link.lstrip("/"))


def download_package(release: Release, fetch: Fetcher, timeout: int,
                     *, api_base: str = "") -> bytes:
    """下载发布包并按服务端 md5 校验；错误统一转 SoftwareUpdateError。"""
    url = resolve_download_url(api_base, release.link)
    try:
        data = fetch(url, timeout)
    except Exception as e:
        raise SoftwareUpdateError(
            f"download failed: {redact(url)} ({e})") from e
    if not data:
        raise SoftwareUpdateError("downloaded package is empty")
    if len(data) > U._MAX_FILE:
        raise SoftwareUpdateError("downloaded package too large")
    if hashlib.md5(data).hexdigest().lower() != release.md5_hex:
        raise SoftwareUpdateError(
            f"md5 mismatch: expected {release.md5_hex}, "
            f"got {hashlib.md5(data).hexdigest()}")
    return data


# ---------------------------------------------------------------- 落盘

def is_zip(data: bytes) -> bool:
    """按文件内容识别 zip，不依赖 URL 后缀（下载接口常不带扩展名）。"""
    return zipfile.is_zipfile(io.BytesIO(data))


def package_files(data: bytes, link: str) -> list[tuple[str, bytes]]:
    """把发布包拆成 ``(相对根目录路径, 内容)`` 列表。

    - 非 zip：只有一个文件，文件名取下载链接末段；
    - zip：按包内相对路径展开，目录项忽略，名字重复时后者覆盖。

    两类都经过 :func:`updater.safe_rel` 校验，杜绝 zip slip 与绝对路径。
    """
    if not is_zip(data):
        name = os.path.basename(unquote(urlparse(link).path)).strip()
        if not name:
            raise SoftwareUpdateError(
                "download link has no filename; cannot place non-zip package")
        return [(U.safe_rel(name), data)]

    out: dict[str, bytes] = {}
    try:
        with zipfile.ZipFile(io.BytesIO(data)) as zf:
            for info in zf.infolist():
                if info.is_dir():
                    continue
                rel = U.safe_rel(info.filename)
                out[rel] = zf.read(info)
    except (zipfile.BadZipFile, OSError, RuntimeError) as e:
        raise SoftwareUpdateError(f"invalid zip package: {e}") from e
    if not out:
        raise SoftwareUpdateError("zip package contains no files")
    return list(out.items())


# 单条目/总解压上限：防止 zip 炸弹把安装盘写满（发布包实测 < 300 MB）
MAX_MEMBER_BYTES = 512 * 1024 * 1024
MAX_TOTAL_BYTES = 2 * 1024 * 1024 * 1024

# 落盘时的写入器：writer(tmp_path) 负责把内容写进临时文件
Writer = Callable[[str], None]


def _commit_files(root: str, pairs: list[tuple[str, Writer]], *,
                  version: str, component: str) -> PackageResult:
    """逐文件备份 → 写临时 → 原子替换；任何一步失败按逆序回滚。

    与 updater.apply_plans 同一套语义；成功后清理 `.xupdate-bak`。
    `pairs` 是 `(相对根目录的路径, writer)`，路径已过 `updater.safe_rel`。
    """
    result = PackageResult()
    committed: list[tuple[str, str | None]] = []
    root_abs = os.path.abspath(root)
    try:
        for rel, writer in pairs:
            target = U.safe_join(root_abs, rel)
            backup = target + ".xupdate-bak"
            os.makedirs(os.path.dirname(target), exist_ok=True)
            if os.path.exists(target):
                try:
                    os.replace(target, backup)
                except PermissionError as e:
                    raise U.PreconditionError(
                        f"文件被占用，无法替换：{target}"
                        "（请关闭客户端/模拟器后重试）") from e
            committed.append((target, backup if os.path.exists(backup) else None))
            tmp = target + ".xupdate-tmp"
            try:
                writer(tmp)
                os.replace(tmp, target)
            except BaseException:
                try:
                    os.remove(tmp)
                except OSError:
                    pass
                raise
            result.replaced.append(target)

        versions = U.installed_versions(root_abs)
        versions[component] = version
        U._atomic_write(
            os.path.join(root_abs, U.INSTALLED_FILE),
            json.dumps({"schema": "xflysim-update-installed",
                        "versions": versions},
                       ensure_ascii=False, indent=2).encode("utf-8"))
        # 更新成功：清掉本次留下的备份（失败路径还要用，不能提前删）
        for target, backup in committed:
            if not backup:
                continue
            try:
                if os.path.exists(backup) and os.path.exists(target):
                    os.remove(backup)
            except OSError:
                pass
    except BaseException as e:
        for target, backup in reversed(committed):
            try:
                if backup and os.path.exists(backup):
                    os.replace(backup, target)
                elif os.path.exists(target):
                    os.remove(target)
            except OSError:
                pass
        result.error = str(e)
        result.replaced = []
    return result


def apply_package(release: Release, data: bytes, root: str,
                  *, component: str = "client") -> PackageResult:
    """落盘：非 zip 直接放根目录；zip 解压后按包内路径放根目录。

    `component` 决定写入 `xupdate-installed.json` 的版本键
    （client / mconnect / xconnect / xshare）—— 旧实现硬编码 "client"，
    用同一条流水线更新 MC/XC 时会把它们的版本号写到客户端名下。

    `data` 是全内存版本（软件中心 `check/update` 用，包通常 < 百 MB）。
    自更新助手手里是**磁盘上的大包**，走 :func:`apply_package_file` 流式落盘。
    """
    result = PackageResult()
    result.zipped = is_zip(data)
    if hashlib.md5(data).hexdigest().lower() != release.md5_hex:
        result.error = "md5 mismatch before apply"
        return result

    try:
        files = package_files(data, release.link)
    except (SoftwareUpdateError, U.UpdateError) as e:
        result.error = str(e)
        return result

    pairs: list[tuple[str, Writer]] = [
        (rel, (lambda tmp, payload=payload: _write_bytes(tmp, payload)))
        for rel, payload in files
    ]
    out = _commit_files(root, pairs, version=release.version,
                        component=component)
    out.zipped = result.zipped
    out.md5_ok = True
    return out


def _write_bytes(tmp: str, payload: bytes) -> None:
    with open(tmp, "wb") as f:
        f.write(payload)
        f.flush()
        os.fsync(f.fileno())


def _common_top(rels: list[str]) -> str:
    """所有成员共有的第一级目录（没有则空串）。"""
    tops = {r.split("/", 1)[0] for r in rels if "/" in r}
    return tops.pop() if len(tops) == 1 and all("/" in r for r in rels) else ""


def _strip_wrapper(pairs: list[tuple[str, str]], anchor: str
                   ) -> list[tuple[str, str]]:
    """剥掉"整包被套了一层目录"的外壳。

    典型来源：把 `dist/` 文件夹右键压缩 → 包内全是 `XFlySimClient/dist/...`。
    不剥的话 exe 会落到子目录里，客户端的 exe 没被替换，重启还是旧版。
    只在**所有成员同属一个顶层目录、且该目录里确实有 anchor（目标 exe）**、
    而根目录没有 anchor 时才剥，避免误伤本来就要装到子目录的包。
    """
    if not anchor:
        return pairs
    rels = [rel for rel, _ in pairs]
    top = _common_top(rels)
    if not top:
        return pairs
    want = anchor.lower()
    if want in {r.lower() for r in rels}:
        return pairs                       # 根目录已有 exe，不动
    if f"{top.lower()}/{want}" not in {r.lower() for r in rels}:
        return pairs
    return [(rel[len(top) + 1:], member) for rel, member in pairs]


def apply_package_file(release: Release, package_path: str, root: str,
                       *, component: str = "client",
                       link: str = "", anchor: str = "") -> PackageResult:
    """与 :func:`apply_package` 同语义，但**从磁盘流式**落盘（自更新助手用）。

    为什么单开一个入口：自更新包可能有几百 MB，整包 `read()` 进内存在
    32/低内存机器上会 OOM。zip 成员用 `copyfileobj` 逐块写，单文件与
    总量都有上限。

    `anchor` 是"更新后要启动的 exe 文件名"（如 `XFlySimClient.exe`）：
    给了它就会检测并剥掉"整包套一层目录"的外壳（见 :func:`_strip_wrapper`）。
    """
    result = PackageResult()
    if not os.path.isfile(package_path):
        result.error = f"package not found: {package_path}"
        return result
    actual = hashlib.md5()
    with open(package_path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            actual.update(chunk)
    if actual.hexdigest().lower() != release.md5_hex:
        result.error = "md5 mismatch before apply"
        return result
    result.md5_ok = True

    pairs: list[tuple[str, Writer]] = []
    if zipfile.is_zipfile(package_path):
        result.zipped = True
        members: list[tuple[str, str]] = []
        try:
            with zipfile.ZipFile(package_path) as zf:
                total = 0
                for info in zf.infolist():
                    if info.is_dir():
                        continue
                    rel = U.safe_rel(info.filename)
                    if info.file_size > MAX_MEMBER_BYTES:
                        raise SoftwareUpdateError(
                            f"包内文件过大：{rel}（{info.file_size} 字节）")
                    total += info.file_size
                    if total > MAX_TOTAL_BYTES:
                        raise SoftwareUpdateError("解压后总大小超限，疑似压缩炸弹")
                    members.append((rel, info.filename))
        except (zipfile.BadZipFile, OSError, RuntimeError) as e:
            result.error = f"invalid zip package: {e}"
            return result
        except SoftwareUpdateError as e:
            result.error = str(e)
            return result
        if not members:
            result.error = "zip package contains no files"
            return result
        members = _strip_wrapper(members, anchor)
        pairs = [(rel, _zip_writer(package_path, member))
                 for rel, member in members]
    else:
        try:
            name = os.path.basename(unquote(urlparse(link or "").path)).strip()
            rel = U.safe_rel(name or os.path.basename(package_path))
        except U.UpdateError as e:
            result.error = str(e)
            return result
        pairs.append((rel, _file_writer(package_path)))

    return _commit_files(root, pairs, version=release.version,
                         component=component)


def _zip_writer(zip_path: str, member: str) -> Writer:
    def write(tmp: str) -> None:
        with zipfile.ZipFile(zip_path) as zf, zf.open(member) as src, \
                open(tmp, "wb") as dst:
            # 逐块复制：不解压进内存，也不信任 ZipInfo.file_size
            written = 0
            while True:
                chunk = src.read(1 << 20)
                if not chunk:
                    break
                written += len(chunk)
                if written > MAX_MEMBER_BYTES:
                    raise SoftwareUpdateError(
                        f"包内文件解压超限：{member}")
                dst.write(chunk)
            dst.flush()
            os.fsync(dst.fileno())
    return write


def _file_writer(path: str) -> Writer:
    def write(tmp: str) -> None:
        with open(path, "rb") as src, open(tmp, "wb") as dst:
            while True:
                chunk = src.read(1 << 20)
                if not chunk:
                    break
                dst.write(chunk)
            dst.flush()
            os.fsync(dst.fileno())
    return write
