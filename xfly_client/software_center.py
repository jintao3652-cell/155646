"""软件中心（飞行员中心）组件目录与更新流水线。

管理中心 → 数据中心 → 版本管理里每个软件是一个 uuid；客户端按 uuid 拉：

    GET {api}/softwareVersion/latest/{uuid}   -> 最新发布（softwareName/version/logs/link/md5/createdTime）
    GET {api}/softwareVersion/logs/{uuid}     -> {"softwareName","records":[{version,logs,createdTime}]}
    GET {api}/software/latest/{uuid}          -> 旧路径别名
    GET {api}/software/logs/{uuid}            -> 旧路径别名

本模块只做三件事（**不含下载/落盘细节**，那些在 `software_update`）：

1. **组件目录**：`client / mconnect / xconnect / xshare` → uuid（可用环境变量覆盖）；
2. **安装根目录**：组件名 → 该组件的根目录（客户端=程序目录、XC=X-Plane 根、
   MC=MConnect 目录、XShare=单独目录）；
3. **一次跑完**：check（比对已装版本）→ 下载校验 md5 → 按 zip/非 zip 规则落盘。

设计上刻意与 `update_service`（客户端整包、带进度条与重启）解耦：
后者面向"在线更新的 UI 体验"，本模块面向"XUpdate.exe 批量更新各组件"，
两者共用同一套 `software_update` 解析与落盘实现。
"""
from __future__ import annotations

import os
from typing import Callable, Optional

from . import software_update as S
from . import updater as U

# 组件名（与 xupdate --component / 站点"版本管理"里的软件一一对应）
COMPONENTS: tuple[str, ...] = ("client", "mconnect", "xconnect", "xshare")

# 管理中心里已经建好的软件标识（2026-11-27 15:28 截图）。
# 客户端自身的 uuid 未在管理面板里出现（客户端走"客户端在线更新"通道），
# 需要时用 `software_uuid` 配置项或环境变量填入。
DEFAULT_UUIDS: dict[str, str] = {
    "mconnect": "8ce1a9d6-55dd-4b05-8e2d-3bf7eb2f8fed",
    "xconnect": "0963c3a9-1c4d-4408-aa5d-6603dc884c81",
    "xshare": "dd2d251f-10af-4a5f-b915-79b059f26b82",
}

ENV_API = "XFLYSIM_SOFTWARE_API"
# 每组件可单独覆盖：XFLYSIM_SOFTWARE_UUID_MCONNECT / _XCONNECT / _XSHARE / _CLIENT
ENV_UUID_PREFIX = "XFLYSIM_SOFTWARE_UUID_"

# 线上的 API 根地址（2026-11-27 实测）：
#   https://api.xflysim.com/pilot/api/software/latest/{uuid}      → 200
#   https://api.xflysim.com/pilot/api/software/logs/{uuid}        → 200
#   https://api.xflysim.com/pilot/api/softwareVersion/latest/...  → 404
# 即**部署只开了 `/software/` 这一套**（截图里的 `/softwareVersion/` 还没上）。
# 不把它写成默认值（避免静默联网），但端点探测会自动回退，见 `_load_release`。
OFFICIAL_API = "https://api.xflysim.com/pilot/api"

# 各组件根目录的环境变量（与 updater.component_root 的约定保持一致）
ENV_ROOT = {
    "client": "XFLYSIM_CLIENT_DIR",
    "mconnect": "XFLYSIM_MCONNECT_DIR",
    "xconnect": "XPLANE_ROOT",
    "xshare": "XFLYSIM_XSHARE_DIR",
}


class ComponentError(U.UpdateError):
    """组件名/根目录/uuid 不合法。"""


def normalize_component(name: str) -> str:
    key = (name or "").strip().lower()
    if key not in COMPONENTS:
        raise ComponentError(
            f"未知组件 {name!r}（可选：{', '.join(COMPONENTS)}）", "bad_component")
    return key


def api_base(explicit: str = "") -> str:
    """软件中心 API 根地址：显式参数 → 环境变量 → 空（未配置）。"""
    return (explicit or os.environ.get(ENV_API, "") or "").strip().rstrip("/")


def resolve_uuid(component: str, explicit: str = "") -> str:
    """组件 → uuid。优先级：显式参数 → 组件专用环境变量 → 内置目录。

    内置目录来自管理中心截图；客户端没有默认 uuid（它走另一条通道），
    未配置时返回空串，由调用方决定报错还是静默关闭。
    """
    key = normalize_component(component)
    if explicit and explicit.strip():
        return explicit.strip()
    env_key = ENV_UUID_PREFIX + key.upper()
    from_env = (os.environ.get(env_key, "") or "").strip()
    if from_env:
        return from_env
    return DEFAULT_UUIDS.get(key, "")


def latest_url(component: str, api: str = "", uuid: str = "",
               *, legacy: bool = False) -> str:
    """构造 latest 端点（含旧路径别名），供 update_service 等直接使用。"""
    base = api_base(api)
    key = resolve_uuid(component, uuid)
    if not base or not key:
        return ""
    return S.latest_endpoint(base, key, legacy=legacy)


def logs_url(component: str, api: str = "", uuid: str = "",
             *, legacy: bool = False) -> str:
    base = api_base(api)
    key = resolve_uuid(component, uuid)
    if not base or not key:
        return ""
    return S.logs_endpoint(base, key, legacy=legacy)


def install_root(component: str, base_dir: str, *,
                 xplane_dir: str = "", mconnect_dir: str = "",
                 xshare_dir: str = "") -> str:
    """组件 → 落盘根目录。

    * `client`   —— 程序目录（exe 同目录）
    * `mconnect` —— `MConnect.exe` 所在目录（默认同程序目录，可用参数/环境变量）
    * `xconnect` —— X-Plane 根目录（插件路径 `Resources/plugins/XConnect/...`）
    * `xshare`   —— 单独目录（没有默认值，必须显式给出）

    找不到必要目录时抛 `PreconditionError`，绝不猜一个位置把文件丢进去。
    """
    key = normalize_component(component)
    if key == "client":
        return os.path.abspath(base_dir)
    if key == "mconnect":
        root = (mconnect_dir or os.environ.get(ENV_ROOT["mconnect"], "")
                or base_dir)
        return os.path.abspath(root)
    if key == "xconnect":
        root = (xplane_dir or os.environ.get(ENV_ROOT["xconnect"], "")).strip()
        if not root:
            raise U.PreconditionError(
                "X-Plane 根目录未指定：用 --xplane-dir 或环境变量 XPLANE_ROOT")
        return os.path.abspath(root)
    root = (xshare_dir or os.environ.get(ENV_ROOT["xshare"], "")).strip()
    if not root:
        raise U.PreconditionError(
            "XShare 目录未指定：用 --xshare-dir 或环境变量 XFLYSIM_XSHARE_DIR")
    return os.path.abspath(root)


def _load_release(base: str, ident: str, fetch: Callable[[str, int], bytes],
                  timeout: int, *, legacy: bool = False):
    """取 latest，**前缀自动回退**：`/softwareVersion/` → `/software/`。

    实测线上只部署了 `/software/`（`/softwareVersion/` 返回 404），而截图里
    的契约给的是 `/softwareVersion/`。与其让调用方猜，不如先按给定前缀取，
    遇到 404 自动换另一套；返回 `(release, 实际生效的 legacy 标志)`。
    """
    order = (True,) if legacy else (False, True)
    last: Exception | None = None
    for lg in order:
        try:
            return S.fetch_release(base, ident, fetch, timeout, legacy=lg), lg
        except (S.SoftwareUpdateError, U.UpdateError) as exc:
            last = exc
            if lg or "404" not in str(exc):
                raise
    raise last if last else U.UpdateError("no endpoint reachable")


def _load_logs(base: str, ident: str, fetch: Callable[[str, int], bytes],
               timeout: int, *, legacy: bool = False):
    order = (True,) if legacy else (False, True)
    last: Exception | None = None
    for lg in order:
        try:
            return S.fetch_logs(base, ident, fetch, timeout, legacy=lg), lg
        except (S.SoftwareUpdateError, U.UpdateError) as exc:
            last = exc
            if lg or "404" not in str(exc):
                raise
    raise last if last else U.UpdateError("no endpoint reachable")


def check(component: str, *, api: str = "", uuid: str = "",
          fetch: Optional[Callable[[str, int], bytes]] = None,
          timeout: int = 20, legacy: bool = False,
          root: Optional[str] = None) -> dict:
    """查最新版本并和已装版本比对（不下载）。

    返回可直接打印/序列化的报告；`update_available` 是布尔结论。
    `path` 说明实际命中的是哪套前缀（softwareVersion / software）。
    """
    key = normalize_component(component)
    base = api_base(api)
    ident = resolve_uuid(key, uuid)
    if not base:
        raise ComponentError("软件中心 API 根地址未配置（--software-api / XFLYSIM_SOFTWARE_API）", "no_api")
    if not ident:
        raise ComponentError(f"组件 {key} 没有 uuid（--software-uuid / "
                             f"{ENV_UUID_PREFIX}{key.upper()}）", "no_uuid")
    fetch = fetch or U.default_fetch
    release, used_legacy = _load_release(base, ident, fetch, timeout,
                                         legacy=legacy)
    installed = ""
    if root:
        installed = U.installed_versions(os.path.abspath(root)).get(key, "")
    return {
        "component": key,
        "uuid": ident,
        "path": "software" if used_legacy else "softwareVersion",
        "software": release.software_name,
        "version": release.version,
        "installed": installed,
        "logs": release.logs,
        "createdTime": release.created_time,
        "md5": release.md5,
        "update_available": (not installed) or (installed != release.version),
    }


def history(component: str, *, api: str = "", uuid: str = "",
            fetch: Optional[Callable[[str, int], bytes]] = None,
            timeout: int = 20, legacy: bool = False) -> list[dict]:
    key = normalize_component(component)
    base = api_base(api)
    ident = resolve_uuid(key, uuid)
    if not base or not ident:
        raise ComponentError("软件中心 API / uuid 未配置", "no_api")
    records, _ = _load_logs(base, ident, fetch or U.default_fetch, timeout,
                            legacy=legacy)
    return records


def update(component: str, root: str, *, api: str = "", uuid: str = "",
           fetch: Optional[Callable[[str, int], bytes]] = None,
           timeout: int = 20, legacy: bool = False,
           force: bool = False) -> dict:
    """下载 + 校验 + 落盘一条龙（XUpdate 用）。

    `force=True` 时即使版本相同也重新落盘（全量覆盖，用于修复被改坏的安装）。
    只取一次 latest：check 与 apply 复用同一个 release。
    """
    key = normalize_component(component)
    base = api_base(api)
    ident = resolve_uuid(key, uuid)
    if not base or not ident:
        raise ComponentError("软件中心 API / uuid 未配置", "no_api")
    fetch = fetch or U.default_fetch
    release, used_legacy = _load_release(base, ident, fetch, timeout,
                                         legacy=legacy)
    installed = U.installed_versions(os.path.abspath(root)).get(key, "")
    available = (not installed) or (installed != release.version)
    if not available and not force:
        return {"mode": "apply", "component": key, "skipped": True,
                "path": "software" if used_legacy else "softwareVersion",
                "uuid": ident, "version": release.version,
                "installed": installed}
    data = S.download_package(release, fetch, timeout, api_base=base)
    result = S.apply_package(release, data, root, component=key)
    return {
        "mode": "apply",
        "component": key,
        "path": "software" if used_legacy else "softwareVersion",
        "uuid": ident,
        "version": release.version,
        "installed": installed,
        **result.summary(),
    }