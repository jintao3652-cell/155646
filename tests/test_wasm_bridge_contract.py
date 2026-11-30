"""WASM 桥两侧（MConnect C 客户端 ↔ xflysim-bridge wasm）的协议契约测试。

为什么需要这组测试
------------------
2026-11-29 真机第一次跑 `MConnectConsole.exe --dump-wasm` 直接得到
`WASM 桥状态: failed`。逐项核对后发现**四处**互不相关的致命错，任何一处
都足以让桥完全连不上，而且全都不报错、只表现为"超时判失败"：

1. `TestClientDataHdr` / `PmdgRecvHdr` 漏了 `dwObjectID` → `dwDefineID` 之后
   所有字段前移 4 字节，收到的报文永远匹配不上定义 ID，被整帧丢弃。
2. `CreateClientData(..., 0x1)` —— SimConnect.h 里 0x1 是 **READ_ONLY**，
   不是注释里以为的 "ALLOW_SHARED"；非创建者无法写入，命令/响应单向堵死。
3. `RequestClientData(..., flags, SC_UNUSED, size)` —— origin 传了
   0x7FFFFFFF 这种非法偏移，SimConnect 直接 E_FAIL，通道根本没订阅上。
4. 两侧区域尺寸不一致（客户端 256/128 vs WASM 1024/4096），后建的一方
   Create 失败，拿不到共享区。

这些错误有两个共同点：**静态可查**、**错了不崩只静默失效**。所以这里全部
做成静态断言，避免以后再"看起来改好了、真机还是 failed"。

另外还校验 wasm 的导入表：MSFS 的 WASM host 只提供固定的一组 env 导入，
一旦引入它没有的符号（例如 stack protector 的 `__stack_chk_fail`），模块
连实例化都过不去，而模拟器不会给任何提示。参照系用本机已装、确实能在
2020 里跑的 MobiFlight 模块——它的 270 项 env 导入里没有这两个符号。
"""

from __future__ import annotations

import json
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parent.parent
WASM_SRC = ROOT / "wasm/xflysim-bridge"


def read(rel: str) -> str:
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


def wasm_imports(path: Path) -> list[tuple[str, str]]:
    """解析 wasm 导入段，返回 [(module, field)]（不依赖第三方库）。"""
    d = path.read_bytes()
    if d[:4] != b"\x00asm":
        raise ValueError(f"不是 wasm 文件：{path}")
    i = 8

    def uleb(b: bytes, i: int) -> tuple[int, int]:
        r = 0
        s = 0
        while True:
            x = b[i]
            i += 1
            r |= (x & 0x7F) << s
            s += 7
            if not x & 0x80:
                return r, i

    def name(b: bytes, i: int) -> tuple[str, int]:
        n, i = uleb(b, i)
        return b[i:i + n].decode("utf-8", "replace"), i + n

    out: list[tuple[str, str]] = []
    while i < len(d):
        sid = d[i]
        i += 1
        size, i = uleb(d, i)
        body = d[i:i + size]
        i += size
        if sid != 2:          # 2 = import section
            continue
        n, j = uleb(body, 0)
        for _ in range(n):
            mod, j = name(body, j)
            fld, j = name(body, j)
            kind = body[j]
            j += 1
            if kind == 0:                      # func: typeidx
                _, j = uleb(body, j)
            elif kind == 1:                    # table
                j += 1
                flags = body[j]
                j += 1
                _, j = uleb(body, j)
                if flags:
                    _, j = uleb(body, j)
            elif kind == 2:                    # memory
                flags = body[j]
                j += 1
                _, j = uleb(body, j)
                if flags:
                    _, j = uleb(body, j)
            elif kind == 3:                    # global
                j += 2
            out.append((mod, fld))
    return out


def _wasm_sections(path: Path):
    """遍历 wasm 各节，yield (section_id, body)。"""
    d = path.read_bytes()
    if d[:4] != b"\x00asm":
        raise ValueError(f"不是 wasm 文件：{path}")
    i = 8

    def uleb(b: bytes, i: int) -> tuple[int, int]:
        r = 0
        s = 0
        while True:
            x = b[i]
            i += 1
            r |= (x & 0x7F) << s
            s += 7
            if not x & 0x80:
                return r, i

    while i < len(d):
        sid = d[i]
        i += 1
        size, i = uleb(d, i)
        yield sid, d[i:i + size]
        i += size


def wasm_custom_sections(path: Path) -> list[str]:
    """返回所有 custom section 的名字（MSFS 靠 StackSizesSection 等判断可加载）。"""
    out: list[str] = []
    for sid, body in _wasm_sections(path):
        if sid != 0:
            continue
        n = 0
        s = 0
        j = 0
        while True:
            x = body[j]
            j += 1
            n |= (x & 0x7F) << s
            s += 7
            if not x & 0x80:
                break
        out.append(body[j:j + n].decode("utf-8", "replace"))
    return out


def wasm_exports(path: Path) -> list[tuple[str, int]]:
    """返回 [(导出名, kind)]。"""
    out: list[tuple[str, int]] = []
    for sid, body in _wasm_sections(path):
        if sid != 7:
            continue
        j = 0
        r = 0
        s = 0
        while True:
            x = body[j]
            j += 1
            r |= (x & 0x7F) << s
            s += 7
            if not x & 0x80:
                break
        for _ in range(r):
            ln = 0
            s = 0
            while True:
                x = body[j]
                j += 1
                ln |= (x & 0x7F) << s
                s += 7
                if not x & 0x80:
                    break
            nm = body[j:j + ln].decode("utf-8", "replace")
            j += ln
            kind = body[j]
            j += 1
            idx = 0
            s = 0
            while True:
                x = body[j]
                j += 1
                idx |= (x & 0x7F) << s
                s += 7
                if not x & 0x80:
                    break
            out.append((nm, kind))
    return out


class TestClientDataPacketLayout(unittest.TestCase):
    """报文头字段顺序；漏一个字段就整链路失效，而编译器不会报错。"""

    def test_module_length_comes_from_cbdata_not_definecount(self):
        """模块侧必须用 cbData 算可用字节数，不能用 dwDefineCount。

        `dwDefineCount` 是"数据项**个数**"。我们的定义是"offset 0 起 N 字节的
        单个项"，所以它恒等于 1。按 1 去 memcpy 只会拿到首字节，命令永远是
        空串 —— 现场表现极具迷惑性：模块日志里有
        `recv[XFlySimBridge] cnt=1 ""`，即"收得到 CLIENT_DATA 却永远不回
        Finished"。
        """
        src = read("wasm/xflysim-bridge/module.cpp")
        # 定位 dispatch 函数体（不是常量定义处），截到下一个顶层函数
        start = src.index("void dispatch(")
        seg = src[start:start + 2600]
        self.assertIn("offsetof(RecvClientData, dwData)", seg,
                      "必须用 offsetof 定位载荷起点（手写 40 会在改结构体时错位）")
        self.assertIn("cbData", seg, "必须用 cbData 推导可用长度")
        # 不能出现“把 dwDefineCount 直接当长度”的写法
        bad = re.search(r"\(\s*size_t\s*\)\s*d\s*->\s*dwDefineCount\s*;", seg)
        self.assertIsNone(bad, "dwDefineCount 是个数不是字节数，不能当长度用")

    def test_client_definition_size_is_bytes_not_datatype(self):
        """setup_channel 的第 6 参必须是**字节数**，不能传 DATATYPE 枚举。

        `SIMCONNECT_DATATYPE_STRING256` == 9。传进去就变成"这个定义只有 9 个
        字节"，SimConnect 把写入裁剪到 9 字节，而 hr 全是 S_OK —— 命令被腰斩
        且完全静默。曾经 4 处调用点全传错。
        """
        src = read("MConnect/src/wasmbridge.c")
        for m in re.finditer(r"setup_channel\((.*?)\)\s*[;{)]", src, re.S):
            args = m.group(1)
            self.assertNotIn("SC_DATATYPE_", args,
                             f"def_size 不能传 DATATYPE 枚举：{args.strip()[:120]}")
        self.assertIn("WASM_STR_LEN, WASM_STR_LEN", src,
                      "Command/Response 的 area_size 与 def_size 都应传给字节数")

    def test_wasmbridge_reuses_correct_struct(self):
        src = read("MConnect/src/wasmbridge.c")
        self.assertIn("typedef SC_RECV_SIMOBJECT_DATA TestClientDataHdr;", src)
        # 自己的结构体一旦"手写"，就必须包含 dwObjectID
        for m in re.finditer(r"typedef struct \{(.*?)\}\s*(\w+);", src, re.S):
            body, name = m.group(1), m.group(2)
            if "dwRequestID" in body:
                self.assertIn("dwObjectID", body,
                              f"{name} 缺少 dwObjectID，字段会整体前移 4 字节")

    def test_pmdg_recv_header_has_object_id(self):
        src = read("MConnect/src/pmdgbridge.c")
        end = src.index("} PmdgRecvHdr;")
        start = src.rindex("typedef struct {", 0, end)
        body = src[start:end]
        self.assertIn("dwObjectID", body)
        idx_req = body.index("dwRequestID")
        idx_obj = body.index("dwObjectID")
        idx_def = body.index("dwDefineID")
        self.assertLess(idx_req, idx_obj)
        self.assertLess(idx_obj, idx_def)

    def test_payload_offset_uses_offsetof_not_sizeof(self):
        """`sizeof(Hdr)-1` 会算进尾部对齐补齐，载荷起点偏 3~4 字节。"""
        for rel in ("MConnect/src/wasmbridge.c", "MConnect/src/pmdgbridge.c"):
            src = read(rel)
            self.assertNotIn("sizeof(TestClientDataHdr) - sizeof(DWORD)", src)
            self.assertNotIn("sizeof(PmdgRecvHdr) - 1", src)
            self.assertIn("offsetof(", src)


class TestClientDataCallParameters(unittest.TestCase):
    """CreateClientData / RequestClientData 的实参含义容易记错。"""

    def test_create_client_data_uses_default_flag(self):
        # SimConnect.h: DEFAULT=0, READ_ONLY=0x1（没有 ALLOW_SHARED）
        for rel in ("MConnect/src/wasmbridge.c", "MConnect/src/pmdgbridge.c"):
            src = read(rel)
            self.assertNotIn("ALLOW_SHARED", src,
                             f"{rel} 仍把 0x1 当共享标志（它是 READ_ONLY）")
        self.assertIn("#define WASM_CREATE_FLAG 0u", read("MConnect/src/wasmbridge.c"))
        # pmdg 侧不允许再出现 0x1 常量
        pmdg = read("MConnect/src/pmdgbridge.c")
        self.assertNotRegex(pmdg, r"CreateClientData\([^;]*0x1\b")

    def test_wasm_module_creates_shared_area(self):
        src = read("wasm/xflysim-bridge/module.cpp")
        self.assertIn("CREATE_FLAG_DEFAULT    = 0x0", src)
        self.assertNotIn("CREATE_FLAG_ALLOW_SHARED", src)

    def test_request_client_data_has_nine_parameters(self):
        """SDK SimConnect.h:1083 —— 9 个参数，**没有** cbUnitSize。

        cbUnitSize 是 SimConnect_SetClientData（同文件 1084，7 个参数）的。
        两者容易混：曾经以为 RequestClientData 也要传，改成 10 参数后
        与宿主/已知可用模块的导入签名全都对不上。
        """
        sc = read("MConnect/src/sc.h")
        m = re.search(r"PFN_SC_RequestClientData\)\((.*?)\);", sc, re.S)
        self.assertIsNotNone(m)
        params = [p.strip() for p in m.group(1).split(",") if p.strip()]
        self.assertEqual(len(params), 9,
                         "SimConnect_RequestClientData 有 9 个参数"
                         "（最后三个是 origin/interval/limit）")
        self.assertEqual([p.split()[-1] for p in params[-3:]],
                         ["origin", "interval", "limit"])
        # 调用点必须传 9 个实参，且 origin/interval/limit 全 0
        for rel in ("MConnect/src/wasmbridge.c", "MConnect/src/pmdgbridge.c"):
            src = read(rel)
            calls = re.findall(r"g_sc\.RequestClientData\(([^;]*?)\);", src, re.S)
            self.assertTrue(calls, f"{rel}: 没找到 RequestClientData 调用点")
            for raw in calls:
                args = [a.strip() for a in raw.split(",") if a.strip()]
                self.assertEqual(len(args), 9, f"{rel}: 实参个数不是 9 → {args}")
                self.assertEqual(args[-3:], ["0", "0", "0"],
                                 f"{rel}: origin/interval/limit 必须为 0")


    def test_wasm_side_request_has_nine_parameters(self):
        """WASM 侧同签名（9 参），且实参个数一致。"""
        src = read("wasm/xflysim-bridge/module.cpp")
        m = re.search(r"int SC_RequestData\((.*?)\);", src, re.S)
        self.assertIsNotNone(m)
        params = [p.strip() for p in m.group(1).split(",") if p.strip()]
        self.assertEqual(len(params), 9,
                         "SC_RequestData 必须 9 个参数（无 cbUnitSize）")
        for raw in re.findall(r"SC_RequestData\((.*?)\);", src, re.S)[1:]:
            args = [a.strip() for a in raw.split(",") if a.strip()]
            self.assertEqual(len(args), 9,
                             f"SC_RequestData 实参应为 9 个 → {args}")

    def test_wasm_module_writes_boot_probe(self):
        """模块启动后必须往 Response 区写一行自检标记。

        MConnect 用 PERIOD_ONCE 读这一行，用来区分"模块没加载"与"加载了
        但 SimConnect 打不开"——否则两者在日志里长得一模一样。
        """
        src = read("wasm/xflysim-bridge/module.cpp")
        self.assertIn("XFYSIM-BOOT", src)
        self.assertIn('probe_module_boot', read("MConnect/src/wasmbridge.c"))
        self.assertIn("XFYSIM-BOOT", read("MConnect/src/wasmbridge.c"))


class TestChannelIdInvariants(unittest.TestCase):
    """通道 ID 的三条硬约束。违反任意一条都不报错，只表现为"桥 failed"。

    真机实测（2026-11-30）栽在第一条：两条通道共用 DefineID，而
    `AddToClientDataDefinition` 是**追加**语义 —— 定义被堆成
    "2 项 × 1024 = 2048 字节"，去配 1024 字节的区域，
    于是 SetClientData / RequestClientData 全部 `INVALID_DATA_SIZE(19)`，
    写入被整个丢弃、区域永远全 0。返回值是 S_OK，错误只在 dispatch 里
    冒一条 EXCEPTION。现象：模块收到 CLIENT_DATA、内容是空串、永不回 ack。
    """

    def test_each_channel_has_own_define_id(self):
        src = read("MConnect/src/wasmbridge.c")
        ids = re.findall(r"#define\s+(CD_DEF_\w+)\s+(\d+)", src)
        self.assertGreaterEqual(len(ids), 5, f"定义 ID 太少：{ids}")
        vals = [int(v) for _, v in ids]
        dup = {v for v in vals if vals.count(v) > 1}
        self.assertEqual(dup, set(),
                         f"这些 DefineID 被多条通道共用：{sorted(dup)}。"
                         "AddToClientDataDefinition 是追加语义，共用会让定义"
                         "超出区域尺寸 → INVALID_DATA_SIZE，写入被静默丢弃")

    def test_clears_definition_before_adding(self):
        """重复初始化（回退前缀 / 重连）会往同一个 DefineID 继续追加，
        所以每次 AddTo 前必须先 Clear。"""
        src = read("MConnect/src/wasmbridge.c")
        seg = src[src.index("static int setup_channel"):]
        seg = seg[:seg.index("static int register_own_channels")]
        self.assertIn("ClearClientDataDefinition", seg)
        self.assertLess(seg.index("ClearClientDataDefinition"),
                        seg.index("AddToClientDataDefinition("),
                        "必须先 Clear 再 AddTo")

    def test_period_constants_match_sdk(self):
        """SIMCONNECT_CLIENT_DATA_PERIOD：0=NEVER 1=ONCE 2=VISUAL_FRAME
        3=ON_SET 4=SECOND。曾经把 ON_SET 写成 2（VISUAL_FRAME），
        于是每帧都被叫一次，还把"写入其实失败了"掩盖成"一直在收空串"。"""
        c = read("MConnect/src/wasmbridge.c")
        self.assertRegex(c, r"#define\s+SC_PERIOD_ON_SET\s+3\b")
        self.assertRegex(c, r"#define\s+SC_PERIOD_ONCE\s+1\b")
        m = read("wasm/xflysim-bridge/module.cpp")
        self.assertRegex(m, r"PERIOD_ON_SET\s+=\s*3;")
        # 调用点不得再出现裸的 2
        self.assertNotRegex(c, r"setup_channel\([^;]*,\s*2\s*\)",
                            "setup_channel 的 period 不能传裸 2")

    def test_fallback_uses_separate_client_data_ids(self):
        """同一个本地 ClientDataID 不能改映射到另一个名字，
        否则回退前缀必然 DUPLICATE_ID / ILLEGAL_OPERATION。"""
        src = read("MConnect/src/wasmbridge.c")
        ids = re.findall(r"#define\s+(CD_ID_\w+)\s+(\d+)", src)
        vals = [int(v) for _, v in ids]
        dup = {v for v in vals if vals.count(v) > 1}
        self.assertEqual(dup, set(), f"ClientDataID 重复：{sorted(dup)}")
        self.assertIn("CD_ID_FB_CMD", src, "回退前缀必须有独立 ID 段")


class TestWasmWriteSize(unittest.TestCase):
    """WASM 模块写回包时必须**按整块区域尺寸**写。

    `SimConnect_SetClientData` 的 cbUnitSize 小于区域尺寸时返回 S_OK，
    却在 dispatch 里异步抛 `INVALID_DATA_SIZE(19)` 并丢弃整次写入。
    实测：模块侧 `boot probe hr=0`、`ack hr=0` 全是假象，客户端一个字节
    都收不到；MobiFlight 的模块一律按整块消息尺寸写，所以它一直正常。
    """

    def test_all_writes_go_through_full_area_helper(self):
        src = read("wasm/xflysim-bridge/module.cpp")
        self.assertIn("int write_area_bytes(", src)
        self.assertIn("int write_area_text(", src)
        # 唯一允许直接调 SetClientData 的地方就是那个 helper
        direct = re.findall(r"SC_SetData\(g_h", src)
        self.assertEqual(len(direct), 1,
                         "除 write_area_bytes 外不得直接调 SetClientData"
                         "（短写会 INVALID_DATA_SIZE 且返回值仍是 S_OK）")
        # helper 内部必须按 area_bytes 写，而不是 len
        helper = src[src.index("int write_area_bytes("):]
        helper = helper[:helper.index("int write_area_text(")]
        self.assertIn("SC_SetData(g_h, area, def, 0, 0, area_bytes, buf)", helper)

    def test_reenlist_does_not_readd_definitions(self):
        """FlightLoaded 每次重订都 AddDef 会把定义越堆越大。"""
        src = read("wasm/xflysim-bridge/module.cpp")
        seg = src[src.index("void reenlist_all("):]
        seg = seg[:seg.index("/* ---------------- SimConnect 回调")]
        self.assertNotIn("SC_AddDef", seg,
                         "reenlist_all 不能重新 AddDef（追加语义会让定义翻倍）")


class TestCommandPacingAndVersion(unittest.TestCase):
    """命令区是**一格**缓冲区，不是队列。

    2026-11-30 真机首次跑通时发现：桥 ready 了，但 `version=""`。
    原因是注册三连（Ping / Version.Get / Clients.Add）在同一帧连续三次
    SetClientData，WASM 每帧只读到最后一个值 —— 前两条被覆盖。
    推论：任何"同一帧发多条命令"的写法都会静默丢命令，包括
    "写 LVar 之后紧接着注册监视变量"这种最常用的组合。
    """

    def test_poll_sends_at_most_one_command(self):
        src = read("MConnect/src/wasmbridge.c")
        seg = src[src.index("void wasmbridge_poll("):]
        seg = seg[:seg.index("/* ---------------- 接收解析")]
        self.assertNotRegex(seg, r"sent\s*<\s*\d",
                            "poll 里不能再有'一帧发 N 条'的循环：命令区只有一格")
        self.assertIn("if (g_cmd_count > 0) {", seg)

    def test_version_is_reasked_after_ready(self):
        src = read("MConnect/src/wasmbridge.c")
        self.assertIn("g_ver_tries < 3", src)
        self.assertIn('send_cmd("MF.Version.Get")', src)
        # 补问必须只在队列空时发，否则又和自己的命令互相覆盖
        seg = src[src.index("g_ver_tries < 3"):]
        self.assertIn("g_cmd_count == 0", src[src.index("g_ver_tries < 3") - 200:
                                              src.index("g_ver_tries < 3") + 200])

    def test_shutdown_clears_version_cache(self):
        src = read("MConnect/src/wasmbridge.c")
        seg = src[src.index("void wasmbridge_shutdown(void)"):]
        seg = seg[:seg.index("/* ---------------- RPN 执行")]
        self.assertIn("g_version[0] = '\\0'", seg,
                      "重启通道后旧版本号必须清掉，否则日志会报上次的版本")

    def test_selftest_cli_exists(self):
        src = read("MConnect/src/mconnect.c")
        self.assertIn("--wasm-selftest", src)
        # 自检必须是"写进去再读回来"的闭环，不能只看状态
        self.assertIn("wasmbridge_exec_rpn(rpn)", src)
        self.assertIn("wasmbridge_get_value(0, &got)", src)

    def test_module_log_lookup_covers_2024_install_paths(self):
        """模块日志落点随安装方式不同，2024 不在 LOCALAPPDATA\\Packages 下。

        2026-11-30 实测：Steam 侧 MSFS 2024 的日志在
        `%APPDATA%\\Microsoft Flight Simulator 2024\\WASM\\MSFS2020\\<模块>\\work\\`，
        子目录名仍是 MSFS2020（2024 跑的还是 2020 那套 WASI host）。旧实现只查
        LOCALAPPDATA，2024 一 failed 就一个字都打不出来，看起来像模块没加载。
        """
        src = read("MConnect/src/wasmbridge.c")
        seg = src[src.index("void wasmbridge_dump_module_log(void)"):]
        seg = seg[:seg.index("void wasmbridge_dump_module_log(void)") + 4000]
        self.assertIn("APPDATA", seg)
        self.assertIn("Microsoft Flight Simulator 2024", seg)
        self.assertIn("WASM", seg)
        # 两个模拟器的日志会同时存在，必须按时间挑最新那份
        self.assertIn("CompareFileTime", seg)
        self.assertIn("GetFileAttributesExA", seg)

    def test_max_vars_setting_is_restored_and_never_zeroed(self):
        """MAX_VARS_PER_FRAME 是**模块全局**设置，不是客户端私有开关。

        2026-11-30 真机：命令全都到了、监视变量也 Add 成功，就是读不到值。
        模块日志末尾是上一次 `--dump-wasm` 退出时写的
        `MF.Config.MAX_VARS_PER_FRAME.Set.0` —— 模块此后每帧 read_vars()
        直接 n=0，LVars 区一直停在上一次的内容。收工时把它设 0 还会顺带
        废掉同一模块上的 MobiFlight Connector。
        """
        src = read("MConnect/src/wasmbridge.c")
        seg = src[src.index("void wasmbridge_shutdown(void)"):]
        seg = seg[:seg.index("/* ---------------- RPN 执行")]
        self.assertNotRegex(seg, r'send_cmd\("MF\.Config\.MAX_VARS_PER_FRAME\.Set\.0"\)',
                            "shutdown 不得把模块全局读数上限清零")
        self.assertIn("MF.Config.MAX_VARS_PER_FRAME.Set.%d", src,
                      "就绪后必须显式恢复每帧读数上限")


class TestSharedAreaSizes(unittest.TestCase):
    """两侧 CreateClientData 同一名字时，尺寸必须逐字节相同。"""

    def test_area_sizes_match_between_client_and_module(self):
        c = read("MConnect/src/wasmbridge.c")
        m = read("wasm/xflysim-bridge/module.cpp")
        c_str = int(re.search(r"#define WASM_STR_LEN\s+(\d+)", c).group(1))
        c_lv = int(re.search(r"#define WASM_LVARS_LEN\s+(\d+)", c).group(1))
        w_msg = int(re.search(r"MAX_MSG\s*=\s*(\d+)", m).group(1))
        w_lv = int(re.search(r"kVarsAreaBytes\s*=\s*(\d+)", m).group(1))
        self.assertEqual(c_str, w_msg, "Command/Response 区大小不一致")
        self.assertEqual(c_lv, w_lv, "LVars 区大小不一致")

    def test_lvars_definition_covers_float_array(self):
        """定义若是 DATATYPE_FLOAT32 只覆盖 4 字节，每帧只回读 1 个变量。"""
        m = read("wasm/xflysim-bridge/module.cpp")
        self.assertIn("SC_AddDef(g_h, c.def_lvars", m,
                      "LVars 区必须有自己的定义，否则 SetClientData 没有布局")
        c = read("MConnect/src/wasmbridge.c")
        self.assertIn("WASM_LVARS_DEF", c)
        self.assertNotIn("SC_DATATYPE_FLOAT32, 2 /* ON_SET */", c)


class TestWasmModuleLoadability(unittest.TestCase):
    """MSFS WASM host 只提供固定导入集；多一个符号模块就静默不加载。"""

    #: 2020/2024 的 WASM host 都提供的 SimConnect/Panels 导入
    ALLOWED_ENV = {
        "SimConnect_Open", "SimConnect_Close", "SimConnect_CallDispatch",
        "SimConnect_SubscribeToSystemEvent", "SimConnect_MapClientDataNameToID",
        "SimConnect_CreateClientData", "SimConnect_AddToClientDataDefinition",
        "SimConnect_RequestClientData", "SimConnect_SetClientData",
        "execute_calculator_code",
    }
    #: wasi 侧允许的子集（MobiFlight 模块有更多，这里只用这几个）。
    #: 加了文件日志（fopen/stdio）后会多出 path_open/fd_prestat_* 等，
    #: 这些在 MobiFlight 的模块导入表里都有，属于宿主已确认提供的能力。
    ALLOWED_WASI = {"fd_close", "fd_seek", "fd_write", "fd_read", "proc_exit",
                    "environ_get", "environ_sizes_get", "fd_fdstat_get",
                    "fd_fdstat_set_flags", "fd_prestat_get",
                    "fd_prestat_dir_name", "path_open"}
    #: Asobo 版 wasi-libc 的自定义扩展。MobiFlight 的模块**没有**导入它，
    #: 说明宿主是否导出没有保证；模块里必须用本地实现吃掉（module.cpp 里
    #: 定义了 __imported_wasi_snapshot_preview1_commit_pages）。
    FORBIDDEN_IMPORTS = {"commit_pages",
                         "__wasi_commit_pages",
                         "__imported_wasi_snapshot_preview1_commit_pages"}

    def _wasm(self) -> Path:
        for p in (WASM_SRC / "package/modules/xflysim-bridge.wasm",
                  WASM_SRC / "build/xflysim-bridge.wasm"):
            if p.exists():
                return p
        self.skipTest("还没有构建 wasm")

    def test_no_stack_chk_imports(self):
        imports = wasm_imports(self._wasm())
        names = {f for _, f in imports}
        self.assertNotIn("__stack_chk_fail", names,
                         "host 不导出 __stack_chk_fail，模块会实例化失败")
        self.assertNotIn("__stack_chk_guard", names)

    def test_env_imports_are_all_host_provided(self):
        imports = wasm_imports(self._wasm())
        env = {f for m, f in imports if m == "env"}
        unknown = env - self.ALLOWED_ENV
        self.assertEqual(unknown, set(), f"出现了 host 不存在的 env 导入：{unknown}")
        wasi = {f for m, f in imports if m == "wasi_snapshot_preview1"}
        self.assertEqual(wasi - self.ALLOWED_WASI, set())

    def test_no_asobo_only_wasi_extensions(self):
        """Asobo 私有扩展（如 commit_pages）不能进导入表。

        它是 Asobo 版 wasi-libc 的 sbrk/malloc 附带引入的，MobiFlight 的模块
        导入表里没有它；一旦被当 import，宿主缺这一项就会让整个模块实例化
        失败（表现为桥永远 failed、日志一片空白）。
        """
        names = {f for _, f in wasm_imports(self._wasm())}
        bad = names & self.FORBIDDEN_IMPORTS
        self.assertEqual(bad, set(),
                         f"这些符号必须由模块本地实现，不能变成 import：{bad}")

    def test_exports_module_entry_points(self):
        src = read("wasm/xflysim-bridge/module.cpp")
        self.assertIn('extern "C" MSFS_CALLBACK void module_init()', src)
        self.assertIn('extern "C" MSFS_CALLBACK void module_deinit()', src)

    def test_build_uses_official_msfs_toolchain_flags(self):
        """构建参数必须与官方 Common.targets 一致。

        2026-11-30 的根因：官方 vs\\2022\\Microsoft.Cpp.MSFS.Common.targets 的
        第 121/129 行是 MSFS 唯一支持的参数集。缺 -fstack-size-section 就没有
        StackSizesSection（模拟器靠它算栈），缺 -mbulk-memory 就没有
        target_features，链接期不链 MSFS_WasmVersions.a 就没有
        GetSimConnectVersion。任一项缺失时，wasm 照样被 AOT 编成 DLL
        （LocalState\\packages\\<包>\\*.dll 有产物），但 module_init 永不执行、
        零日志 —— 正是"桥永远 failed"的样子。
        """
        ps = read("wasm/xflysim-bridge/build.ps1")
        code = "\n".join(ln for ln in ps.splitlines()
                         if not ln.lstrip().startswith("#"))
        for flag in ("-fstack-size-section", "-mbulk-memory",
                     "-fvisibility=hidden", "-fno-stack-protector",
                     "-fno-exceptions", "--stack-guard-page",
                     "MSFS_WasmVersions.a", "GetSimConnectVersion",
                     "GetExtensionVersion", "GetExtensionVersionBuffer"):
            self.assertIn(flag, code, f"官方参数集缺 {flag}")

    def test_build_output_declares_msfs_sections(self):
        """产物必须真的带上 MSFS 要求的 custom section 与导出。"""
        wasm = self._wasm()
        customs = wasm_custom_sections(wasm)
        self.assertIn("target_features", customs)
        self.assertIn("StackSizesSection", customs,
                      "缺 StackSizesSection 模拟器不会实例化模块")
        self.assertIn("GuardPages", customs)
        exps = {n for n, _ in wasm_exports(wasm)}
        for name in ("module_init", "module_deinit", "__wasm_call_ctors",
                     "GetSimConnectVersion", "GetExtensionVersion",
                     "GetExtensionVersionBuffer"):
            self.assertIn(name, exps, f"缺导出 {name}")

    def test_no_stack_protector_symbols_become_imports(self):
        """--allow-undefined 本身是官方默认，但 stack_chk 绝不能漏成 import。

        官方靠 -fno-stack-protector 保证这一点；这里直接校验产物。
        """
        names = {f for _, f in wasm_imports(self._wasm())}
        bad = {n for n in names if "stack_chk" in n}
        self.assertEqual(bad, set(),
                         f"这些符号必须由模块本地实现，不能变成 import：{bad}")
        ps = read("wasm/xflysim-bridge/build.ps1")
        self.assertIn("-fno-stack-protector", ps,
                      "必须关掉 stack protector")


class TestDefaultChannelPrefix(unittest.TestCase):
    """两侧必须用同一个、且不与 MobiFlight 模块冲突的前缀。

    MobiFlight 的 WASM 模块注册的是 "MobiFlight.Command/Response/LVars"。
    两个模块同时装在 Community 时若都抢这几个名字，后建的一方 Create
    失败，整个模块的默认客户端就废了 —— 表现为"装了模块也 failed"。
    """

    def test_module_uses_own_prefix(self):
        src = read("wasm/xflysim-bridge/module.cpp")
        self.assertIn('kClientName    = "XFlySimBridge"', src)
        self.assertNotIn('kClientName    = "MobiFlight"', src)

    def test_client_prefers_own_prefix_then_falls_back(self):
        src = read("MConnect/src/wasmbridge.c")
        self.assertIn('#define WASM_PREFIX_PRIMARY  "XFlySimBridge"', src)
        self.assertIn('#define WASM_PREFIX_FALLBACK "MobiFlight"', src)
        # 回退必须发生在注册超时之后（而不是建通道时——区域不存在时
        # CreateClientData 会成功创建，探不出有没有模块）
        self.assertIn("WASM_PREFIX_PRIMARY", src)
        self.assertIn("回退到", src)


class TestWasmImportSignatures(unittest.TestCase):
    """导入的**类型**必须与宿主一致，否则模块实例化失败且没有任何日志。

    2026-11-29 的第五个（也是最隐蔽的）致命错：把 SimConnect 的 `HANDLE`
    声明成了 `i32`。MSFS 的 WASM host 是按自身原生 x64 签名提供这些函数的，
    `HANDLE` 在 wasm 侧是 **i64**（`long long`）：

        已知可用模块                     SimConnect_Open
        MobiFlightWasmModule.wasm   (i32, i32, i32, i32, i64, i32) -> i32
        FSUIPC7_WASM.wasm           (i32, i32, i32, i32, i64, i32) -> i32
        本模块（修复前）            (i32, i32, i32, i32, i32, i32) -> i32

    签名不匹配时模拟器**照样**把 wasm AOT 编译成
    `LocalState\\packages\\<包名>\\*.dll`（所以"有产物"不等于"跑了"），
    但 module_init 永不执行、模块也从不连 SimConnect —— 现象就是桥永远
    failed，连回退到 MobiFlight 前缀都超时。
    """

    #: 句柄是 i64；SimConnect_Open 的首参是指向句柄的指针（i32），
    #: 第 5 参 hEventHandle 才是 i64
    HANDLE_I64_FIRST = {
        "SimConnect_Close", "SimConnect_CallDispatch",
        "SimConnect_SubscribeToSystemEvent", "SimConnect_MapClientDataNameToID",
        "SimConnect_CreateClientData", "SimConnect_AddToClientDataDefinition",
        "SimConnect_RequestClientData", "SimConnect_SetClientData",
    }

    def _types(self) -> dict[str, list[str]]:
        path = (WASM_SRC / "package/modules/xflysim-bridge.wasm")
        if not path.exists():
            path = WASM_SRC / "build/xflysim-bridge.wasm"
        if not path.exists():
            self.skipTest("还没有构建 wasm")
        d = path.read_bytes()
        i = 8
        types: list[list[str]] = []
        out: dict[str, list[str]] = {}
        vt = {0x7F: "i32", 0x7E: "i64", 0x7D: "f32", 0x7C: "f64"}

        def uleb(b: bytes, i: int) -> tuple[int, int]:
            r = s = 0
            s = 0
            while True:
                x = b[i]
                i += 1
                r |= (x & 0x7F) << s
                s += 7
                if not x & 0x80:
                    return r, i

        def name(b: bytes, i: int) -> tuple[str, int]:
            n, i = uleb(b, i)
            return b[i:i + n].decode("utf-8", "replace"), i + n

        while i < len(d):
            sid = d[i]
            i += 1
            size, i = uleb(d, i)
            body = d[i:i + size]
            i += size
            if sid == 1:                      # type section
                n, j = uleb(body, 0)
                for _ in range(n):
                    j += 1                    # 0x60
                    np, j = uleb(body, j)
                    params = [vt.get(x, hex(x)) for x in body[j:j + np]]
                    j += np
                    nr, j = uleb(body, j)
                    j += nr
                    types.append(params)
            elif sid == 2:                    # import section
                n, j = uleb(body, 0)
                for _ in range(n):
                    mod, j = name(body, j)
                    fld, j = name(body, j)
                    kind = body[j]
                    j += 1
                    if kind == 0:
                        t, j = uleb(body, j)
                        out[fld] = types[t]
                    elif kind == 1:
                        j += 1
                        flags = body[j]
                        j += 1
                        _, j = uleb(body, j)
                        if flags:
                            _, j = uleb(body, j)
                    elif kind == 2:
                        flags = body[j]
                        j += 1
                        _, j = uleb(body, j)
                        if flags:
                            _, j = uleb(body, j)
                    elif kind == 3:
                        j += 2
        return out

    def test_handle_parameters_are_i64(self):
        types = self._types()
        for fname in self.HANDLE_I64_FIRST:
            self.assertIn(fname, types, f"缺少导入 {fname}")
            self.assertEqual(types[fname][0], "i64",
                             f"{fname} 的 HANDLE 必须是 i64（i32 会让模块"
                             f"实例化时绑定失败，且无任何日志）")

    def test_open_takes_pointer_and_i64_event(self):
        types = self._types()
        self.assertEqual(types["SimConnect_Open"],
                         ["i32", "i32", "i32", "i32", "i64", "i32"],
                         "SimConnect_Open 首参是指向 i64 句柄的指针，"
                         "第 5 参 hEventHandle 是 i64")

    def test_all_imports_match_known_good_module(self):
        """与 MobiFlight 模块的导入签名逐项对齐（它是 2020 里确实能跑的）。"""
        ref = Path("L:/MSFS/Community/mobiflight-event-module/modules/"
                   "MobiFlightWasmModule.wasm")
        if not ref.exists():
            self.skipTest("本机没有 MobiFlight 模块可作参照")
        d = ref.read_bytes()
        i = 8
        types: list[list[str]] = []
        ref_types: dict[str, list[str]] = {}
        vt = {0x7F: "i32", 0x7E: "i64", 0x7D: "f32", 0x7C: "f64"}

        def uleb(b: bytes, i: int) -> tuple[int, int]:
            r = s = 0
            s = 0
            while True:
                x = b[i]
                i += 1
                r |= (x & 0x7F) << s
                s += 7
                if not x & 0x80:
                    return r, i

        def name(b: bytes, i: int) -> tuple[str, int]:
            n, i = uleb(b, i)
            return b[i:i + n].decode("utf-8", "replace"), i + n

        while i < len(d):
            sid = d[i]
            i += 1
            size, i = uleb(d, i)
            body = d[i:i + size]
            i += size
            if sid == 1:
                n, j = uleb(body, 0)
                for _ in range(n):
                    j += 1
                    np, j = uleb(body, j)
                    params = [vt.get(x, hex(x)) for x in body[j:j + np]]
                    j += np
                    nr, j = uleb(body, j)
                    j += nr
                    types.append(params)
            elif sid == 2:
                n, j = uleb(body, 0)
                for _ in range(n):
                    mod, j = name(body, j)
                    fld, j = name(body, j)
                    kind = body[j]
                    j += 1
                    if kind == 0:
                        t, j = uleb(body, j)
                        ref_types[fld] = types[t]
                    elif kind == 1:
                        j += 1
                        flags = body[j]
                        j += 1
                        _, j = uleb(body, j)
                        if flags:
                            _, j = uleb(body, j)
                    elif kind == 2:
                        flags = body[j]
                        j += 1
                        _, j = uleb(body, j)
                        if flags:
                            _, j = uleb(body, j)
                    elif kind == 3:
                        j += 2
        mine = self._types()
        for fname, sig in mine.items():
            if fname not in ref_types:
                continue
            self.assertEqual(sig, ref_types[fname],
                             f"{fname} 签名与已知可用模块不一致："
                             f"{sig} vs {ref_types[fname]}")


class TestCommunityPackage(unittest.TestCase):
    """MSFS 的 layout.json 必须逐文件列全，多一个未登记文件包就不加载。"""

    def test_layout_lists_every_file(self):
        pkg = WASM_SRC / "package"
        layout = json.loads((pkg / "layout.json").read_text(encoding="utf-8-sig"))
        listed = {e["path"] for e in layout["content"]}
        actual = {
            p.relative_to(pkg).as_posix()
            for p in pkg.rglob("*") if p.is_file() and p.name != "layout.json"
        }
        self.assertEqual(actual - listed, set(),
                         "包内有 layout.json 未登记的文件（会被判为无效包）")
        self.assertEqual(listed - actual, set(), "layout.json 登记了不存在的文件")

    def test_layout_sizes_are_exact(self):
        pkg = WASM_SRC / "package"
        layout = json.loads((pkg / "layout.json").read_text(encoding="utf-8-sig"))
        for e in layout["content"]:
            size = (pkg / e["path"]).stat().st_size
            self.assertEqual(size, e["size"], f"{e['path']} 尺寸与 layout 不符")

    def test_manifest_has_no_bom(self):
        """PowerShell 5.1 的 -Encoding UTF8 会写 BOM，MSFS 包解析器不认。"""
        for name in ("manifest.json", "layout.json"):
            raw = (WASM_SRC / "package" / name).read_bytes()
            self.assertFalse(raw.startswith(b"\xef\xbb\xbf"),
                             f"{name} 带 UTF-8 BOM")

    def test_package_scripts_keep_community_dir_clean(self):
        """README 之类不能丢进 community 目录（layout 不会登记它）。"""
        tool = read("tools/build_package_dir.py")
        self.assertNotIn('d / "community/xflysim-bridge" / "README.md"', tool)
        self.assertIn("xflysim-bridge-README.md", tool)


if __name__ == "__main__":
    unittest.main()
