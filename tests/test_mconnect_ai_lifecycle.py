"""MConnect AI 对象生命周期 / 灯光 / 引擎 / 涂装匹配的回归测试（读源码锁定语义）。

背景（用户实测，2026-11-27 会话 mconnect.log 可复现）：

① **残影**：AI 对象被模拟器回收后，旧的"全局异常风暴"逻辑把**所有**玩家
   置 FAILED 并把 object_id 清零，却**没发 AIRemoveObject** —— 那个对象既
   没被删、也没人记得它的 ID，会一直留在场景里。实测 22:55:57 断线的机组
   到 22:57 还在原地。
② **引擎声一卡一卡 / 机身下半截发糊**：同一段风暴逻辑让对象每 ~3s 被重建
   一次（一场 5 分钟会话里 NSZ803 重建 123 次）。每次重建都会重启引擎声音、
   重新流式加载模型 LOD 与贴图 —— 听到的是断续的引擎声，看到的是粗档模型。
③ **灯光对不上**：新对象的"已发送灯光状态"从 0 开始，对端灯全灭时 0==0 →
   一个事件都不发，飞机保留模拟器给的默认灯态（夜间 AI 逻辑自动开着陆灯）。
④ **涂装错配**：对端 airline=NSZ 本机没有该涂装，旧分级匹配直接取"第一条
   同 ICAO 的条目"→ 画成 AKASA AIR；且 AIG 的 MAX200 包也声明 B38M，
   于是"他的 737 MAX 8"被画成 737 MAX 200。

本测试不需要模拟器，只锁住源码里的这些不变量。
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]


def read(rel):
    return (ROOT / rel).read_text(encoding="utf-8", errors="replace")


class AiObjectLifecycleTest(unittest.TestCase):
    def setUp(self):
        self.players = read("MConnect/src/players.c")
        self.header = read("MConnect/src/players.h")
        self.mconnect = read("MConnect/src/mconnect.c")
        self.mconnect_h = read("MConnect/src/mconnect.h")
        self.datadefs = read("MConnect/src/datadefs.c")
        self.datadefs_h = read("MConnect/src/datadefs.h")
        self.catalog = read("MConnect/src/catalog.c")

    # ---------------- 残影 / 重建 ----------------

    def test_remove_always_frees_object(self):
        """ai_remove 必须只要 object_id 非 0 就发 AIRemoveObject。"""
        start = self.players.index("static void ai_remove")
        end = self.players.index("static void ai_create", start)
        body = self.players[start:end]
        self.assertIn("p->object_id && g_sc.AIRemoveObject", body,
                      "ai_remove 仍按 state 判断是否删除：残影会留在场景里")
        self.assertNotIn("p->state == AI_STATE_ACTIVE && p->object_id", body)

    def test_storm_does_not_rebuild_everyone(self):
        """异常风暴只允许"催探针"，不能把所有人置 FAILED / 清 object_id。"""
        # 只取代码块（从 if 到 g_exc_last_react 赋值），避开上方中文注释
        start = self.players.index("if (now - g_exc_last_react > 3.0")
        end = self.players.index("g_exc_last_react = now;", start)
        block = self.players[start:end + len("g_exc_last_react = now;")]
        self.assertIn("probe_sent", block)
        self.assertNotIn("AI_STATE_FAILED", block,
                         "风暴仍在全局重建：会连锁抖动（引擎声/贴图反复重载）")
        self.assertNotIn("object_id = 0", block,
                         "风暴仍在丢 object_id：不删对象 = 残影")

    def test_probe_exists(self):
        """必须有按对象的存活探针（同步 hr 无法判断对象是否已死）。"""
        self.assertIn("AI_PROBE_REQ_BASE", self.header)
        self.assertIn("AI_PROBE_TIMEOUT", self.header)
        self.assertIn("players_on_probe_reply", self.players)
        self.assertIn("players_on_probe_reply", self.mconnect,
                      "派发回调没有路由探针回包")
        self.assertIn("d->dwRequestID >= AI_PROBE_REQ_BASE", self.mconnect)

    def test_spawn_settle_and_rebuild_gap(self):
        self.assertIn("AI_SPAWN_SETTLE", self.header)
        self.assertIn("AI_REBUILD_MIN_GAP", self.header)
        self.assertIn("now - p->last_rebuild < AI_REBUILD_MIN_GAP", self.players)

    def test_roster_miss_cleanup(self):
        """断线清理走 roster 缺席（≈3s），不再只靠 30s 墙钟。"""
        self.assertIn("players_roster_frame_end", self.players)
        self.assertIn("players_roster_frame_end()", self.mconnect)
        self.assertIn("roster_miss >= 3", self.players)
        m = re.search(r"#define PLAYER_TIMEOUT\s+([0-9.]+)", self.mconnect_h)
        self.assertIsNotNone(m)
        self.assertLessEqual(float(m.group(1)), 15.0,
                             "墙钟超时仍偏长：断线残影会挂很久")

    # ---------------- 灯光 ----------------

    def test_lights_full_sync_on_new_object(self):
        self.assertIn("LIGHTS_UNSYNCED", self.header)
        start = self.players.index("void players_on_assigned_object")
        body = self.players[start:start + 2000]
        self.assertIn("lights_sent = LIGHTS_UNSYNCED", body,
                      "新对象没有标记灯光未同步：对端灯全灭时一个事件都不发")
        self.assertIn("need_all = (p->lights_sent == LIGHTS_UNSYNCED)",
                      self.players)

    def test_lights_reassert_and_mask_channel(self):
        self.assertIn("AI_LIGHT_REASSERT", self.header)
        self.assertIn("datadefs_write_ai_lights", self.players,
                      "没有 LIGHT ON STATES 掩码通道：事件不生效时灯光不可控")
        self.assertIn("DEF_AI_LIGHTS", self.datadefs_h)

    def test_light_event_ids_do_not_collide(self):
        """AI 灯事件 ID 不能和 control.h 的反向控制事件撞号（旧值 220）。"""
        m = re.search(r"#define CEV_AI_LIGHT_ON_BASE\s+(\d+)", self.players)
        self.assertIsNotNone(m)
        base = int(m.group(1))
        ctrl = read("MConnect/src/control.h")
        ids = [int(x) for x in re.findall(r"#define\s+CEV_[A-Z0-9_]+\s+(\d+)", ctrl)]
        self.assertTrue(ids)
        self.assertFalse(set(range(base, base + 12)) & set(ids),
                         f"AI 灯事件 ID {base}..{base+11} 与反向控制事件冲突")

    # ---------------- 引擎 / 部件 ----------------

    def test_parts_write_is_deduped_and_throttled(self):
        self.assertIn("AI_PARTS_INTERVAL", self.header)
        self.assertIn("parts_sent_valid", self.header)
        start = self.players.index("static void ai_write_parts")
        end = self.players.index("/* ---------------- 主更新循环", start)
        body = self.players[start:end]
        self.assertIn("changed", body)
        self.assertIn("AI_PARTS_INTERVAL", body,
                      "部件写入没有节流：100Hz 灌油门会让引擎声不断重启")

    def test_engine_combustion_channel(self):
        """AI 引擎默认运转，必须能按对端状态熄火。"""
        self.assertIn("DEF_AI_ENGINE", self.datadefs_h)
        self.assertIn("datadefs_write_ai_engines", self.players)
        self.assertIn("GENERAL ENG COMBUSTION", self.datadefs)

    def test_channels_reset_on_reconnect(self):
        self.assertIn("players_channels_reset", self.mconnect,
                      "重连后没有重置通道能力：灯/引擎状态会静默失效")

    # ---------------- 涂装匹配 ----------------

    def test_players_use_family_aware_match(self):
        self.assertIn("catalog_match_ex(", self.players)
        self.assertIn("p->family", self.players)
        self.assertGreaterEqual(self.players.count("catalog_match_ex("), 2)

    def test_variant_scoring_covers_max200(self):
        self.assertIn("max 200", self.catalog)
        self.assertIn("kMax200", self.catalog)
        self.assertIn("variant_score", self.catalog)

    def test_airline_token_and_generic_fallback(self):
        self.assertIn("code_token_match", self.catalog)
        self.assertIn("is_generic_name", self.catalog)
        self.assertIn("airline_missing", self.catalog)
        # 别家航司的涂装只能拿最低分，不能压过白机
        self.assertIn("score = 5;", self.catalog)

    def test_catalog_match_compat_wrapper(self):
        """旧的 4 参数入口必须保留（其它调用点/测试仍在用）。"""
        self.assertIn("void catalog_match(const char* icao, const char* airline",
                      self.catalog)


if __name__ == "__main__":
    unittest.main()