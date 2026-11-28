"""启动时检查客户端 / XConnect / MConnect 三个组件的更新。

三个组件在管理中心是**三个独立的软件 uuid**，所以"有没有更新"要分别查：

| 组件 | uuid 来源 | 已装版本来源 |
|---|---|---|
| `client` | 设置里的 `software_uuid`（或 `UPDATE_API_URL` 旧的整包地址） | `%APPDATA%\\XFlySim-Client\\update-installed.json` |
| `mconnect` | 内置 `software_center.DEFAULT_UUIDS` | 安装目录 `xupdate-installed.json`（默认同程序目录） |
| `xconnect` | 同上 | X-Plane 根目录的 `xupdate-installed.json`（未指定则**未知**） |

设计约束（都是为了"启动不被拖住"）：

- 全程后台线程 + 每组件独立 try：一个组件挂掉不影响另外两个；
- 默认超时 8s，且不重试；失败只写日志，不弹窗、不抛异常；
- 已装版本未知时**绝不谎报"有新版本"**（`update_available=None`）；
- API 根地址未配置时默认用 `software_center.OFFICIAL_API`（实测可用的
  `https://api.xflysim.com/pilot/api`），路径 404 会自动回退 `/software/`。
"""
from __future__ import annotations

import os
import threading
from typing import Callable, Optional

from . import software_center as C
from . import update_service as US
from . import updater as U

COMPONENTS: tuple[str, ...] = ("client", "mconnect", "xconnect")
DEFAULT_TIMEOUT = 8


def _installed_and_root(component: str, base_dir: str, *,
                        xplane_dir: str = "", mconnect_dir: str = ""
                        ) -> tuple[str, str]:
    """返回 (已装版本, 读取根目录)；目录未知/文件缺失都返回空串（不猜）。"""
    try:
        root = C.install_root(component, base_dir, xplane_dir=xplane_dir,
                              mconnect_dir=mconnect_dir)
    except U.UpdateError:
        return "", ""
    try:
        return U.installed_versions(root).get(component, ""), root
    except OSError:
        return "", root


def _check_one(component: str, *, api: str, uuid: str, base_dir: str,
               xplane_dir: str, mconnect_dir: str,
               fetch: Optional[Callable[[str, int], bytes]],
               timeout: int) -> dict:
    out: dict = {
        "component": component, "uuid": "", "latest": "", "installed": "",
        "update_available": None, "source": "", "note": "", "error": "",
        "root": "",
    }

    # 客户端自身走 UpdateManager 的同一套配置：software_api + software_uuid，
    # 或旧的完整 URL（UPDATE_API_URL / XFLYSIM_UPDATE_URL）。
    # 没配置就明确跳过，不发任何请求。
    if component == "client":
        url = US.resolve_api_url("", api, uuid)
        if not url:
            out["note"] = "未配置更新源"
            return out
        if not uuid:
            # 旧通道：完整 URL 直接 GET，已装版本读 %APPDATA% 的记录
            try:
                info = US.fetch_update_info(url)
            except Exception as exc:
                out["error"] = str(exc)
                return out
            installed = US.read_installed_version()
            out.update(latest=info.version, installed=installed,
                       source="client-url")
            out["update_available"] = (US.is_newer(info.version, installed)
                                       if installed else None)
            if not installed:
                out["note"] = "已装版本未知"
            return out

    base = (api or C.api_base() or C.OFFICIAL_API).strip()
    ident = uuid or (C.resolve_uuid(component) if component != "client" else "")
    if not ident:
        out["note"] = "没有软件 uuid"
        return out

    installed, root = _installed_and_root(component, base_dir,
                                          xplane_dir=xplane_dir,
                                          mconnect_dir=mconnect_dir)
    out["root"] = root
    try:
        rep = C.check(component, api=base, uuid=ident, fetch=fetch,
                      timeout=timeout,
                      root=None if not installed else base_dir)
    except Exception as exc:                 # 网络/解析/业务错误都只记在组件上
        out["error"] = str(exc)
        return out

    out.update(uuid=rep.get("uuid", ident),
               latest=rep.get("version", ""),
               installed=installed,
               source=rep.get("path", ""))
    if installed:
        out["update_available"] = bool(rep.get("update_available"))
    else:
        # 已装版本读不到（如没配 X-Plane 目录 / 还没跑过一次 XUpdate）：
        # 只报"最新是谁"，不谎报"有更新"
        out["update_available"] = None
        out["note"] = "已装版本未知"
    return out


def check_all(*, api: str = "", uuid: str = "", base_dir: Optional[str] = None,
              xplane_dir: str = "", mconnect_dir: str = "",
              fetch: Optional[Callable[[str, int], bytes]] = None,
              timeout: int = DEFAULT_TIMEOUT,
              components: tuple[str, ...] = COMPONENTS) -> list[dict]:
    """依次检查各组件；任何异常都被收敛到该组件的 `error` 字段。"""
    base_dir = os.path.abspath(base_dir or U.app_base_dir())
    results: list[dict] = []
    for name in components:
        try:
            results.append(_check_one(
                name, api=api, uuid=uuid if name == "client" else "",
                base_dir=base_dir, xplane_dir=xplane_dir,
                mconnect_dir=mconnect_dir, fetch=fetch, timeout=timeout))
        except Exception as exc:             # 兜底：绝不让检查线程打崩应用
            results.append({"component": name, "uuid": "", "latest": "",
                            "installed": "", "update_available": None,
                            "source": "", "note": "", "error": str(exc)})
    return results


def summary_line(r: dict) -> str:
    """一行日志文案（同时用于 UI 日志与文件日志）。"""
    name = {"client": "客户端", "mconnect": "MConnect",
            "xconnect": "XConnect"}.get(r["component"], r["component"])
    if r.get("error"):
        return f"[update] {name}: 检查失败（{r['error']}）"
    if r.get("note") == "未配置更新源":
        return f"[update] {name}: 未配置更新源，跳过"
    if r.get("note") == "已装版本未知":
        where = r.get("root") or "(未指定安装目录)"
        return (f"[update] {name}: 最新 {r['latest']}，已装版本未知"
                f"（未找到 {where}\\{U.INSTALLED_FILE}）")
    latest, installed = r["latest"], r["installed"]
    if r.get("update_available"):
        return f"[update] {name}: 有新版本 {latest}（当前 {installed or '未安装'}）"
    return f"[update] {name}: 已是最新（{installed or latest}）"


def start_background(*, api: str = "", uuid: str = "",
                     base_dir: Optional[str] = None,
                     xplane_dir: str = "", mconnect_dir: str = "",
                     on_result: Optional[Callable[[list[dict]], None]] = None,
                     timeout: int = DEFAULT_TIMEOUT) -> threading.Thread:
    """后台检查三组件；结果回调一次（UI 没起来也不会丢，调用方可自行落日志）。"""

    def _run() -> None:
        results = check_all(api=api, uuid=uuid, base_dir=base_dir,
                            xplane_dir=xplane_dir, mconnect_dir=mconnect_dir,
                            timeout=timeout)
        if on_result:
            try:
                on_result(results)
            except Exception:
                pass

    thread = threading.Thread(target=_run, name="component-updates", daemon=True)
    thread.start()
    return thread