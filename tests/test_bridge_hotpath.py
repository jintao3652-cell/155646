"""桥接层（XConnect/MConnect）热路径优化的回归测试（读源码锁定行为）。

背景：实测一份 82151 行的 mconnect.log 里 92.7% 是逐条 EXCEPTION 日志，
且每条日志一次 fopen/fclose；机型目录（12097 条）在 100Hz 主循环里被
反复全表扫描；InputEvent 分类（600~1500 条 × 20+ 次 strstr）每帧重算；
玩家名单逐字节 recv（一份 ~40KB 名单 4 万次系统调用）。

本测试不需要模拟器，只锁住源码里的这些不变量，防止优化被无意回退。
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


class MConnectHotPathTest(unittest.TestCase):
    def setUp(self):
        self.mconnect = read("MConnect/src/mconnect.c")
        self.net_h = read("MConnect/src/net.h")
        self.net_c = read("MConnect/src/net.c")
        self.inputev = read("MConnect/src/inputev.c")
        self.caps = read("MConnect/src/aircraftcaps.c")
        self.catalog = read("MConnect/src/catalog.c")
        self.catalog_h = read("MConnect/src/catalog.h")
        self.players = read("MConnect/src/players.c")
        self.players_h = read("MConnect/src/players.h")

    def test_exception_log_is_rate_limited(self):
        """异常风暴不得逐条落日志（实测 92.7% 的日志行是它）。"""
        self.assertIn("mconnect_log_exception", self.mconnect)
        self.assertIn("EXC_LOG_MAX_PER_SEC", self.mconnect)
        self.assertIn("s_exc_suppressed", self.mconnect,
                      "被限流的异常必须有聚合计数")
        self.assertIn("exc_log_pump()", self.mconnect,
                      "抑制计数需要心跳汇总，风暴停止后也要能看到总量")
        # 派发回调里不能再直接 xc_logf 每条异常
        start = self.mconnect.index("case SC_RECV_ID_EXCEPTION")
        end = self.mconnect.index("case SC_RECV_ID_QUIT", start)
        self.assertNotIn('xc_logf("sc: EXCEPTION', self.mconnect[start:end],
                         "派发回调仍在逐条写异常日志")

    def test_log_uses_persistent_handle(self):
        """日志必须常开句柄（每条 fopen/fclose 是 I/O 热点），并有轮转。"""
        start = self.mconnect.index("static void log_write")
        body = self.mconnect[start:self.mconnect.index("void xc_logf")]
        self.assertIn("g_log_fp", body)
        self.assertNotIn('fopen(g_log_path, "a")\n    if (!f)', body,
                         "log_write 仍在每条开关文件")
        self.assertIn("maybe_rotate_log", self.mconnect)

    def test_net_thread_uses_buffered_reader(self):
        """网络线程不得逐字节 recv（一份名单 4 万次系统调用）。"""
        self.assertIn("net_read_line_buf", self.net_h)
        self.assertIn("net_read_line_buf", self.net_c)
        self.assertIn("net_read_line_buf(&rx", self.mconnect,
                      "net 线程未切换到缓冲读取")

    def test_inputev_category_cached(self):
        """分类必须缓存：每条 20+ 次 strstr × 1500 条 × 100Hz 是 CPU 热点。"""
        self.assertIn("g_cat_count", self.inputev)
        start = self.inputev.index("int inputev_count_category")
        body = self.inputev[start:self.inputev.index("void inputev_dump")]
        self.assertNotIn("inputev_classify(g_events", body,
                         "count/get_category 仍在逐条现算分类")
        self.assertNotIn("strstr(low", body,
                         "get_category 仍在做子串搜索")

    def test_aircaps_tick_throttled(self):
        """aircaps_tick 在 100Hz 循环里调用，指纹重建必须节流。"""
        start = self.caps.index("int aircaps_tick(void)")
        body = self.caps[start:self.caps.index("void aircaps_on_aircraft_change")]
        self.assertIn("s_last_build", body, "缺少时间节流")
        self.assertIn("cnt != s_last_count", body,
                      "事件表变化必须立即感知（计数哨兵）")

    def test_catalog_uses_icao_index(self):
        """匹配不得全表线性扫描（12097 条 × 100Hz × N 玩家）。"""
        self.assertIn("icao_index_extend", self.catalog)
        self.assertIn("g_icao_head", self.catalog)
        start = self.catalog.index("static int match_in_catalog")
        body = self.catalog[start:self.catalog.index("void catalog_match_ex")]
        self.assertIn("g_icao_head[bucket]", body,
                      "match_in_catalog 未走哈希桶")
        self.assertNotIn("for (i = 0; i < g_cat_n; i++)", body,
                         "match_in_catalog 仍在全表扫描")

    def test_catalog_version_and_player_cache(self):
        """玩家侧必须按"身份+目录版本"缓存匹配结果。"""
        self.assertIn("unsigned long catalog_version(void)", self.catalog_h)
        self.assertIn("catalog_bump_version", self.catalog)
        self.assertIn("match_ver", self.players_h)
        start = self.players.index("/* 机型/涂装变化 → 换模型（先删后建） */")
        end = self.players.index("if (changed)", start)
        body = self.players[start:end]
        self.assertIn("catalog_version()", body)
        self.assertIn("catalog_match_ex(p->icao, p->airline, p->reg, "
                      "p->family, &m)", body,
                      "缓存未命中路径仍要真实匹配（保住 family 感知语义）")

    def test_main_loop_idle_backoff(self):
        """无客户端且无 AI 时主循环应降频，不再固定 100ms×10 空转。"""
        start = self.mconnect.index("/* 空闲降频")
        body = self.mconnect[start:self.mconnect.index("}", start)]
        self.assertIn("has_client || ac || pd", body)

    def test_player_probe_semantics_untouched(self):
        """优化不得破坏既有生命周期不变量（探针/残影/风暴）。"""
        self.assertIn("players_on_sc_exception(e->dwException)", self.mconnect,
                      "风暴检测的异常时间戳入口必须保留")
        self.assertIn("AI_PROBE_REQ_BASE", self.players_h)


class XConnectHotPathTest(unittest.TestCase):
    def setUp(self):
        self.xconnect = read("XConnect/src/xconnect.c")
        self.datarefs = read("XConnect/src/datarefs.c")
        self.net_h = read("XConnect/src/net.h")
        self.net_c = read("XConnect/src/net.c")

    def test_log_uses_persistent_handle(self):
        self.assertIn("g_log_fp", self.xconnect)
        self.assertIn("maybe_rotate_log", self.xconnect)
        start = self.xconnect.index("void xconnect_logf")
        body = self.xconnect[start:self.xconnect.index("static void log_shutdown")]
        self.assertNotIn('f = fopen(g_log_path, "a");\n    if (!f) return;',
                         body, "xconnect_logf 仍在每条开关文件")

    def test_net_thread_uses_buffered_reader(self):
        self.assertIn("net_read_line_buf(&rx", self.xconnect)
        self.assertIn("net_read_line_buf", self.net_c)

    def test_xpdr_dump_only_on_change(self):
        """xpdrv 校准转储不得每秒无条件落一行。"""
        start = self.datarefs.index("void dump_xpdr_values(void)")
        body = self.datarefs[start:self.datarefs.index("void discover_matching_datarefs")]
        self.assertIn("strcmp(line, last_line)", body,
                      "xpdrv 转储缺少变化检测")

    def test_has_parts_requires_real_keys(self):
        """guessed（没收到 ACC）的玩家不得按全 0 部件渲染：CSL 夜里一片黑。"""
        start = self.xconnect.index("static void handle_client_line")
        body = self.xconnect[start:start + 20000]
        self.assertIn("p->has_parts = real;", body,
                      "has_parts 必须按真实部件键判定")
        self.assertIn("int real = 0;", body)


class BridgeJsonArenaTest(unittest.TestCase):
    def test_both_projects_share_arena_json(self):
        """两个项目的 json.c/json.h 必须保持一致且使用块分配器。"""
        mc_h = read("MConnect/src/json.h")
        xc_h = read("XConnect/src/json.h")
        mc_c = read("MConnect/src/json.c")
        xc_c = read("XConnect/src/json.c")
        self.assertEqual(mc_h, xc_h, "两份 json.h 不一致（协议层共享文件）")
        self.assertEqual(mc_c, xc_c, "两份 json.c 不一致（协议层共享文件）")
        self.assertIn("arena_alloc", mc_c)
        self.assertIn("JsonBlock", mc_c)
        self.assertIn("void* arena;", mc_h)
        # 失败路径必须整批释放，不能在中途 json_free 局部子树
        self.assertNotIn("json_free(arr);", mc_c)
        self.assertNotIn("json_free(obj);", mc_c)


class ClientRxLoopTest(unittest.TestCase):
    def test_rx_loop_scans_incrementally(self):
        """接收循环不得每行都从头 split（O(n^2) 拷贝）。"""
        src = read("xfly_client/xconnect/client.py")
        self.assertIn("buf.find(b\"\\n\", scan)", src)
        self.assertIn("buf = buf[scan:]", src)


if __name__ == "__main__":
    unittest.main()
