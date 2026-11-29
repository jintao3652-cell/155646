"""MConnect AI 出现延迟的回归测试（读源码锁定"不等目录"语义）。

背景（用户实测）：上线上线一分多钟才看到隔壁机组。两个延迟源：

① `ai_create()` 在 `catalog_ready()` 之前直接 return（最长 90s）——
   等 FSLTL/AIG 全量扫描（实测 12097 条、40s+）扫完才开始建 AI。
② "机型目录里没匹配到"时固定退避 30s，而对端机型信息常在几秒后
   才由客户端补齐；`retry_at` 不重置 → 补齐后仍要等到退避到期。

本测试只读 C 源码（不需要模拟器），锁住三点：
  · 创建路径不再有"未 ready 就 return"的门；
  · 无匹配退避是分级数组（<=30s 且首档很小）；
  · 玩家身份变化会清零退避/计数并回到 IDLE（下一轮立即重试）。
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


class AiCreateLatencyTest(unittest.TestCase):
    def setUp(self):
        self.players = read("MConnect/src/players.c")
        self.header = read("MConnect/src/players.h")
        self.mconnect = read("MConnect/src/mconnect.c")

    def test_no_catalog_ready_gate_in_create_path(self):
        """ai_create 里不能再因目录未 ready 而 return。"""
        start = self.players.index("static void ai_create")
        end = self.players.index("void players_on_assigned_object", start)
        body = self.players[start:end]
        # 旧门：`if (!catalog_ready() && !g_skip_catalog_wait) { … return; }`
        self.assertNotIn("!g_skip_catalog_wait", body,
                         "创建路径仍有 90s 目录就绪门：会等到扫描完才建 AI")
        self.assertNotIn("s_scan_deadline", body,
                         "90s 扫描截止逻辑应已删除")
        # 现在只允许"标记暂定模型"这一处判断（不阻塞创建）
        self.assertIn("model_provisional", body)

    def test_miss_backoff_is_graded_and_short_at_first(self):
        self.assertIn("kBackoff", self.players)
        m = re.search(r"kBackoff\[\]\s*=\s*\{([^}]*)\}", self.players)
        self.assertIsNotNone(m, "缺少分级退避数组")
        vals = [float(x.strip()) for x in m.group(1).split(",") if x.strip()]
        self.assertGreaterEqual(len(vals), 3)
        self.assertLessEqual(vals[0], 2.0, "首档必须小（机型信息可能马上到）")
        self.assertLessEqual(max(vals), 30.0)
        # 旧实现是裸的 30s
        self.assertIsNone(
            re.search(r"retry_at = xc_now_sec\(\) \+ 30\.0;\s*/\* 机型目录",
                      self.players),
            "仍存在固定 30s 退避")

    def test_identity_change_resets_retry(self):
        """机型/航司/尾号变化 → 清零退避并回到 IDLE。"""
        self.assertIn("身份（机型/航司/尾号）变化", self.mconnect)
        self.assertIn("p->retry_at = 0.0", self.mconnect)
        self.assertIn("p->catalog_miss_count = 0", self.mconnect)
        self.assertIn("p->state = AI_STATE_IDLE", self.mconnect)

    def test_probe_mode_bypasses_preferred_library_wait(self):
        """--parts-probe 只有 12s 窗口；15s 首选库等待门必须跳过。

        g_skip_catalog_wait 过去定义了却从未在 ai_create 的门上读取，
        探针窗口内一直等，导致部件探测一无所获。正常路径仍必须等
        首选库的**可创建**首批条目（空标题占位不算）。
        """
        start = self.players.index("static void ai_create")
        end = self.players.index("void players_on_assigned_object", start)
        body = self.players[start:end]
        self.assertIn("if (g_skip_catalog_wait)", body)
        self.assertIn("catalog_source_count(catalog_lib()) == 0", body)
        self.assertIn("15.0", body)

    def test_new_fields_exist(self):
        self.assertIn("catalog_miss_count", self.header)
        self.assertIn("model_provisional", self.header)
        self.assertIn("lib_wait_since", self.header)


if __name__ == "__main__":
    unittest.main()