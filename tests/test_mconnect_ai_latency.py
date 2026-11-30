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

    def test_catalog_miss_forces_generic_instead_of_long_backoff(self):
        """目录/内置表都没命中时也必须 Generic 兜底，不能只退避不创建。

        旧实现 `if (!m.found) { … retry_at = now + 30s; return; }`：
        冷门机型/目录未扫完时会静默无模型，只能等退避或 FSD 重连。
        现在 miss 只作诊断标记，随后强制找 ZZZZ 或字面 Generic 并继续
        走创建链；真正的创建失败由 create_attempts 分级退避。
        """
        start = self.players.index("static void ai_create")
        end = self.players.index("void players_on_assigned_object", start)
        body = self.players[start:end]
        miss = body[body.index("if (!m.found)"):
                    body.index("/* 2020 绝不能拿模块化", body.index("if (!m.found)"))]
        self.assertIn("Generic Airliner Twin Engines Asobo 00", miss,
                      "匹配失败必须强制 Generic 兜底")
        self.assertIn('catalog_match_ex("ZZZZ"', miss,
                      "先尝试内置 ZZZZ 通用机型")
        self.assertNotIn("p->state = AI_STATE_FAILED;", miss,
                         "匹配失败不能直接放弃创建")
        self.assertNotIn("return;", miss,
                         "匹配失败后必须继续走创建链")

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