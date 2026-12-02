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
from unittest.mock import patch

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
        self.model_src = read("xfly_client/model.py")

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
        end = self.players.index("void players_channels_reset", start)
        body = self.players[start:end]
        self.assertIn("changed", body)
        # 去重语义现在长在部件结构通道的门上（`changed && g_ai_parts_writable`）：
        # 引擎燃烧位拆成独立通道后不能再用 early-return 去重 —— 那会把引擎
        # 开关一起带走（一次部件写入失败 → 所有飞机引擎开关静默失效），且
        # 堵死"周期重申"路径（见 ai_write_engines 注释）。
        self.assertIn("if (changed && g_ai_parts_writable) {", body,
                      "部件结构写入必须真去重：同值 10Hz 重写会让 fycyc C919 这类"
                      "自定义机模的起落架动画反复重启")
        self.assertNotIn(
            "if (!changed) return;",
            body, "early-return 去重会连坐引擎燃烧位通道并堵死周期重申")
        self.assertNotIn(
            "if (!changed && now - p->last_parts_write < AI_PARTS_INTERVAL) return;",
            body, "旧条件让未变化的部件也被 10Hz 重写")
        # 引擎燃烧位独立通道：不被部件结构通道的失败连坐，且有周期重申
        self.assertIn("ai_write_engines(p, now);", body,
                      "引擎燃烧位必须在 ai_write_parts 内独立调用")
        eng_start = self.players.index("static void ai_write_engines")
        eng_end = self.players.index("/* 写部件。", eng_start)
        eng_body = self.players[eng_start:eng_end]
        self.assertIn("AI_ENGINE_REASSERT", eng_body,
                      "引擎燃烧位必须周期重申：只写一次会被模拟器 AI 盖回默认运转")
        self.assertIn("CEV_AI_ENGINE_AUTO_OFF", eng_body,
                      "掩码通道失效时全关/全开必须有 ENGINE_AUTO 事件兜底")
        # 探针回读：燃烧位/灯光写没写进去必须可观测
        self.assertIn("eng_rb_drift", self.players)
        self.assertIn("datadefs_lights_from_mask", self.players)

    def test_parts_grace_flush_and_readback(self):
        """宽限期丢弃 + 模拟器盖回：部件必须有自愈通道（落地机襟翼/扰流板）。

        首份 ACC（含襟翼/扰流板）几乎总在 AIReleaseControl 宽限期（8s）内
        到达，写入被模拟器静默丢弃且此后值不变 → 永不重写 —— 落地机
        襟翼 75%/扰流板放出在站点 JSON 里清清楚楚，游戏内机翼却全收起。
        位置有探针漂移兜底、引擎/灯光有重申兜底，部件结构必须有同等的
        自愈：宽限期结束全量重发一次 + 探针回读漂移触发重写。"""
        # 全量重发已从 ai_write_parts 提到 ai_grace_flush：后者对所有
        # ACTIVE 对象生效（含 has_parts=0 的落地机组），前者只负责部件通道。
        start = self.players.index("static void ai_grace_flush")
        end = self.players.index("static void ai_rebuild_after_write_failure",
                                 start)
        body = self.players[start:end]
        self.assertIn("grace_flushed", body,
                      "宽限期结束后必须作废去重状态全量重发")
        self.assertIn("parts_sent_valid = 0;", body)
        self.assertIn("LIGHTS_UNSYNCED", body,
                      "灯光也要随宽限期结束全量重发（首份 ACC 灯态同样被丢弃）")
        self.assertIn("last_write = 0.0", body, "位置也必须立刻全量重写")
        parts_start = self.players.index("static void ai_write_parts")
        parts_end = self.players.index("void players_channels_reset", parts_start)
        parts_body = self.players[parts_start:parts_end]
        self.assertIn("ai_grace_flush(p, now);", parts_body,
                      "部件通道也必须调用统一的全量重发")
        # 探针回读：襟翼/扰流板
        reply_start = self.players.index("void players_on_probe_reply")
        reply_end = self.players.index("void players_roster_frame_end", reply_start)
        reply = self.players[reply_start:reply_end]
        self.assertIn("flaps_rb_drift", reply,
                      "襟翼回读漂移必须可观测并触发重写")
        self.assertIn("spoiler_rb_drift", reply,
                      "扰流板回读漂移必须可观测并触发重写")
        self.assertIn("parts_sent_valid = 0", reply,
                      "部件漂移必须作废去重状态触发重写")
        # 探针定义必须注册襟翼/扰流板回读变量
        m = self.datadefs
        probe_start = m.index("int datadefs_register_ai_probe")
        probe_end = m.index("/* ---------------- 辅助遥测", probe_start)
        probe = m[probe_start:probe_end]
        self.assertIn("TRAILING EDGE FLAPS LEFT PERCENT", probe,
                      "探针必须回读襟翼")
        self.assertIn("SPOILERS HANDLE POSITION", probe,
                      "探针必须回读扰流板")

    def test_atcid_rewrite_after_grace_and_readback(self):
        """呼号标签（ATC ID）只写一次且死在宽限期内 → 必须重写 + 回读自愈。

        MSFS 内置机模标签显示的就是 AI 的 ATC ID。旧实现对象激活后 ~0.6s
        （AI_SPAWN_SETTLE）写一次 atcid_written=1 —— 而控制权移交要 8s，
        宽限期内的写入被静默丢弃，S_OK 照样返回 → 标签永不显示。宽限期
        结束必须重写；探针回读 ATC ID，漂移触发重写。"""
        self.assertIn("ATC ID", self.datadefs,
                      "探针定义必须注册 ATC ID 回读")
        self.assertIn("atc_id[32]", self.datadefs_h,
                      "探针结构必须带 ATC ID 字段")
        start = self.players.index("static void ai_grace_flush")
        end = self.players.index("static void ai_rebuild_after_write_failure",
                                 start)
        body = self.players[start:end]
        self.assertIn("p->atcid_written = 0;", body,
                      "宽限期结束时必须作废呼号写入状态触发重写")
        remove = self.players[self.players.index("static void ai_remove"):
                              self.players.index("static double ai_grace_start")]
        self.assertIn("p->atcid_written = 0;", remove,
                      "ai_remove 也必须清呼号写入状态（旧实现漏了，重建后标签不显示）")
        reply_start = self.players.index("void players_on_probe_reply")
        reply_end = self.players.index("void players_roster_frame_end", reply_start)
        reply = self.players[reply_start:reply_end]
        self.assertIn("atcid_rb_drift", reply,
                      "呼号回读漂移必须可观测并触发重写")
        self.assertIn("p->atcid_written = 0;", reply,
                      "呼号漂移必须作废写入状态触发重写")

    def test_overlay_polling_heartbeat_log(self):
        """overlay 轮询必须有存活心跳日志，区分'页面没加载'与'无玩家'。

        实测呼号不显示时 mconnect.log 里零条 roster snapshot 记录无法区分
        是 InGameMarkers 页面没被加载（layout.json/MSFS 未重启）还是没有
        玩家 —— 60s 心跳把两者区分开。"""
        self.assertIn("overlay 轮询存活", self.mconnect,
                      "轮询存活必须有心跳日志")
        self.assertIn("60s 内零轮询", self.mconnect,
                      "零轮询（页面未加载）必须有明确告警日志")

    def test_lights_event_fallback_when_mask_ignored(self):
        """掩码写入被机模无视（回读持续漂移）时，事件通道必须全量重申。

        实测 FSLTL A333（CHH7956）对 LIGHT ON STATES 写入完全无效：
        探针回读累计 1000+ 次漂移、回读恒为模拟器默认灯态 0xF。老逻辑
        事件"只在变化时发"，首轮发完 lights_sent==lights 就再也不会发
        —— 掩码失效的机模从此保持错误灯态。回读漂移 ≥ 阈值后事件必须
        每次重申全量发 6 盏 ON/OFF。"""
        self.assertIn("AI_LIGHT_EVT_DRIFT", self.header)
        start = self.players.index("static void ai_write_lights")
        end = self.players.index("/* 引擎燃烧位通道能力 */", start)
        body = self.players[start:end]
        self.assertIn("evt_all = (!g_ai_light_mask_ok ||\n"
                      "                   p->light_rb_drift >= "
                      "AI_LIGHT_EVT_DRIFT);", body,
                      "掩码不可用或回读证明被无视时必须启用事件全量兜底")
        self.assertIn("if (!evt_all && (p->lights & bit) == (sent & bit)) "
                      "continue;", body,
                      "只有 evt_all 关闭时才允许按'变化'过滤事件")

    def test_ground_low_speed_extrapolation_hold(self):
        """地面低速断流不得按最后速度直行外推（滑行转弯切出跑道）。

        实测 CHH7956 脱离跑道时赶上包间隙，游戏内直行冲出跑道上草地，
        站点航迹却是正常脱离进机位。地面且地速 < 阈值时必须原地保持；
        着陆滑跑速度高且跑道是直的，照常外推。"""
        self.assertIn("GROUND_EXTRAP_HOLD_KT", self.header)
        start = self.players.index("void interpolate_player")
        end = self.players.index("/* ---------------- 出生高度兜底", start)
        body = self.players[start:end]
        self.assertIn("newest->on_ground && newest->gs < GROUND_EXTRAP_HOLD_KT",
                      body, "地面低速必须有外推保持判据")
        # 保持必须发生在速度外推之前（先判地面低速，再谈遥测速度）
        self.assertLess(body.index("GROUND_EXTRAP_HOLD_KT"),
                        body.index("extrapolate_by_velocity"),
                        "地面低速保持必须先于遥测速度外推判定")

    def test_roster_kept_on_fsd_socket_down(self):
        """FSD 意外断线不得清空 roster（1s 断线 → 全场景飞机消失重建）。

        实测 CHH7956 落地正好赶上 FSD 断线：_clear_roster → 插件 3 帧删
        对象 → 重连后重建，观感是"落地后飞机消失，重连才回来"。断线期间
        位置包本来就不会更新，保持 roster = 飞机原地保持；对端真离线时
        PLAYER_TIMEOUT/ATC_TIMEOUT 自然超时清理，语义不变。"""
        src = self.model_src
        start = src.index("def _on_fsd_socket_down")
        end = src.index("def _on_fsd_state_change", start)
        body = src[start:end]
        calls = [ln for ln in body.splitlines()
                 if "_clear_roster()" in ln and not ln.strip().startswith("#")]
        self.assertFalse(
            calls,
            f"意外断线不得调用 _clear_roster()（注释提及不算）：{calls} —— "
            "否则每次 1s 抖动都全场景清空重建")
        self.assertIn("on_fsd_unexpected_disconnect", body)

    def test_frozen_object_rebuild(self):
        """探针运动判据：渲染点推进而回读原地 → 重建（冻结对象残影）。

        旧探针只检测"死对象"（无回包）；被模拟器冻结的 AI（写入 S_OK 但
        不动）会永远残留在出生点 —— 机组已飞走，模型还卡在原机场。
        但判据必须是推进量对比而不是固定偏差阈值：渲染点自带网络滞后
        （RENDER_DELAY 1.5~8s），MSFS AI 对象跟随写入流又有追点滞后，
        巡航机型常态偏差就有 1~3km —— 固定 1km 阈值把快速机型打成
        删建循环（2026-11-29 模型加载不连贯的根因）。"""
        self.assertIn("AI_DRIFT_MAX_M", self.header)
        self.assertIn("AI_DRIFT_MIN_ADV_M", self.header)
        self.assertIn("AI_DRIFT_MOTION_RATIO", self.header)
        self.assertNotIn("AI_DRIFT_MAX_DEG", self.header,
                         "固定偏差阈值已废弃：对巡航机型全量误报")
        self.assertIn("AI_DRIFT_REBUILD_STRIKES", self.header)
        self.assertIn("drift_strikes", self.players)
        start = self.players.index("void players_on_probe_reply")
        end = self.players.index("void players_roster_frame_end", start)
        body = self.players[start:end]
        self.assertIn("AI_DRIFT_REBUILD_STRIKES", body,
                      "漂移诊断必须触发重建而不只是打日志")
        self.assertIn("AI_DRIFT_MOTION_RATIO", body,
                      "必须按推进量对比判冻结（固定偏差阈值误报巡航机）")
        self.assertIn("AI_DRIFT_MIN_ADV_M", body,
                      "慢速窗必须豁免（滑行/停机不做判据）")

    def test_guessed_parts_do_not_drive_ai(self):
        """guessed（没收到 ACC）的玩家不得触发部件写入。

        roster 永远带 parts 对象（档案字段 engine_count/gear_type 就在里面），
        旧逻辑无条件 has_parts=1 → 没发 ACC 的机组被按"全 0 部件"写入：
        灯全灭、引擎被写熄火、襟翼恒 0。has_parts 必须只在真实部件键
        （lights/gear_down/flaps_pct/spoilers_out/throttle_ratio/engines）
        出现时置位；客户端侧 ACC 收到的必须标 fsd_parts。"""
        start = self.mconnect.index("static void parse_player_parts")
        end = self.mconnect.index("static void handle_client_line", start)
        body = self.mconnect[start:end]
        self.assertIn("p->has_parts = real;", body,
                      "has_parts 必须按真实部件键判定")
        self.assertIn("int real = 0;", body)
        # 客户端：ACC 收到的数据必须标 fsd_parts（否则插件侧误判 guessed）
        self.assertIn('canon["parts_source"] = SOURCE_FSD', self.model_src)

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
        # 别家航司的涂装只能拿最低分，不能压过白机；
        # 航司未知的条目居中（比对端误报别家航司更接近真实，绝不串漆）
        self.assertIn("score = e->airline[0] ? 5 : 15;", self.catalog)

    def test_catalog_match_compat_wrapper(self):
        """旧的 4 参数入口必须保留（其它调用点/测试仍在用）。"""
        self.assertIn("void catalog_match(const char* icao, const char* airline",
                      self.catalog)

    # ---------------- 落地机组不显示：根因链守卫 ----------------

    def test_ai_create_fallback_chain_and_diagnosable_log(self):
        """_EX1(title,livery) → _EX1(title,"") → 基础版，且失败日志可定位。

        旧实现只在有涂装/模块化时才走 _EX1；2024 上无涂装的 legacy
        条目直接掉到基础版，某些机模只有 _EX1 能创建 —— 落地机组
        一架都不出现。失败日志必须同时给出 title/livery/尾号/HRESULT。
        """
        start = self.players.index("static void ai_create")
        end = self.players.index("void players_on_assigned_object", start)
        body = self.players[start:end]
        self.assertIn("g_sc.AICreateNonATCAircraft_EX1", body)
        self.assertIn("g_sc.AICreateNonATCAircraft(", body)
        self.assertIn("create EX1 (no livery)", body)
        self.assertIn("CREATE FAILED", body)
        self.assertIn('title=\\"%s\\" livery=\\"%s\\"', body)
        self.assertIn("hr=0x%08lx", body)
        self.assertIn("ai_hr_name(hr)", body)
        self.assertIn("pos.Airspeed = 0;", body,
                      "vPilot 3.11.3：初始高空速会让后续部件写入被吞")

    def test_create_backoff_not_consumed_by_object_loss(self):
        """重建（写入失败/探针漂移）不得消耗创建失败退避计数。"""
        create = self.players[self.players.index("static void ai_create"):
                              self.players.index("void players_on_assigned_object")]
        self.assertEqual(create.count("p->create_attempts++"), 1,
                         "三次 HR 调用只能算一次创建失败")
        rb_start = self.players.index("static void ai_rebuild_after_write_failure")
        rb_end = self.players.index("/* 创建 AI 飞机。level 仅用于日志。",
                                    rb_start)
        rb = self.players[rb_start:rb_end]
        self.assertNotIn("p->create_attempts++", rb)
        self.assertIn("ai_remove(p)", rb, "写入失败必须删对象再重建")
        pose = self.players[self.players.index("static int ai_write_pose"):
                            self.players.index("/* ---------------- AI 部件驱动")]
        self.assertIn("ai_rebuild_after_write_failure(p, now, hr, \"position\")",
                      pose)

    def test_local_position_gate_requires_fresh_valid_coords(self):
        """本机位置无效/过期时禁止启用 40nm 距离门。"""
        self.assertIn("AI_LOCAL_POS_MAX_AGE", self.header)
        self.assertIn("int players_pos_usable(double lat, double lon)", self.header)
        self.assertIn("int players_local_pos_usable(", self.header)
        body = self.players[self.players.index("void update_players"):
                            self.players.index("void players_remove_all")]
        self.assertIn("players_local_pos_usable(", body)
        self.assertIn("players_pos_usable(f->lat, f->lon)", body,
                      "对端 0,0/NaN 不能拿去建 AI 或判超距")

    def test_release_control_failure_is_retried(self):
        """AIReleaseControl 失败必须重试，宽限期从移交成功时刻起算。"""
        self.assertIn("double released_at", self.header)
        self.assertIn("HRESULT release_hr", self.header)
        body = self.players[self.players.index("void update_players"):
                            self.players.index("void players_remove_all")]
        self.assertIn("FAILED(p->release_hr)", body,
                      "控制权移交失败不能只发一次就完事")
        self.assertIn("ai_grace_start(p)", self.players)
        reply = self.players[self.players.index("void players_on_probe_reply"):
                             self.players.index("void players_roster_frame_end")]
        self.assertIn("!isfinite(rlat) || !isfinite(rlon)", reply,
                      "NaN 回包不能因为比较为假被当成位置吻合")
        self.assertIn("2 * sizeof(double)", reply,
                      "富探针 84B < AiPoseRaw 104B，门控必须只读两个 double")

    # ---------------- 断线重连后位置不跟随：根因链守卫 ----------------

    def test_push_fix_resets_on_reconnect_gap(self):
        """位置流大间隙必须清 ring/收敛状态并吸附到新包。

        旧实现把 20s 断线喂进 avg_interval → player_delay 冲到 8s，
        converge_to(oldest) 又把 AI 拉回断线前的旧机场，之后一直追旧帧。

        2026-12-02：阈值随 avg_interval 自适应（去重后真实 @ 间隔实测 5s，
        固定 2s 会把每个新帧误判成断流复位并清 avg_interval，永远弹跳），
        并设 10s 下限兜底。
        """
        self.assertIn("POS_GAP_RESET_SEC", self.header)
        body = self.players[self.players.index("void push_fix"):
                            self.players.index("static double lerp_lon",
                                               self.players.index("void push_fix"))]
        self.assertIn("gap_lim", body, "断流复位阈值必须自适应")
        self.assertIn("players_reset_position(p, 0)", body)
        self.assertIn("newest = NULL", body)
        reset = self.players[self.players.index("void players_reset_position"):
                             self.players.index("void push_fix")]
        self.assertIn("p->avg_interval = 0.0", reset)
        self.assertIn("p->have_first_fix = 0", reset)
        self.assertIn("p->last_conv_ts = 0.0", reset)

    def test_push_fix_dedups_repeated_roster_frames(self):
        """1Hz roster 重推同一位置不能当成新帧。

        MConnect 2026-12-02 真机 MSFS20：重复帧把 avg_interval 污染成 ≈1s，
        插值退化成"零速 4s → 1s 滑动"，模型每 5s 跳一次。XConnect 66bc880
        已同款修复，MConnect 必须保持同构。
        """
        body = self.players[self.players.index("void push_fix"):
                            self.players.index("static double lerp_lon",
                                               self.players.index("void push_fix"))]
        self.assertIn("same_pos", body, "必须识别位置重复帧")
        self.assertIn("same_att", body, "必须识别姿态重复帧")
        self.assertIn("与 XConnect", body, "与 XConnect 保持同构注释")
        # 去重命中必须提前返回，且就地刷新速度字段
        self.assertIn("return;", body)
        self.assertIn("n->vx = vx", body)

    def test_ai_pose_uses_real_velocity_not_pitch_synth(self):
        """AI 位姿的垂直速度必须优先用 `^` 真实向量，禁止只靠 pitch 合成。

        2026-12-02 真机 MSFS20：MSFS 在两次 SetDataOnSimObject 之间按
        VELOCITY WORLD 积分位置，旧实现用 地速×sin(pitch) 合成爬升率，
        平飞（pitch≈2.5°、真实爬升率≈0）与下降（机头抬起、垂直速度为负）
        时是假速度 → 写入间爬升、写回时拉下，50Hz 锯齿 = 整机上下抽搐。
        """
        fill = self.datadefs[self.datadefs.index("void datadefs_fill_ai_pose"):
                             self.datadefs.index("/* ---------------- 系统状态")]
        self.assertIn("has_vel", fill, "fill_ai_pose 必须接受真实速度开关")
        self.assertIn("vel_east_ms", fill)
        self.assertIn("vel_up_ms", fill)
        self.assertIn("vel_south_ms", fill)
        self.assertIn("north_fps = -vel_south_ms", fill,
                      "协议轴系 +南 → MSFS X 北必须取负")
        # 调用侧：真实速度必须带水平模长 vs 地速一致性判据（防 `^` 过期残留）
        caller = self.players[self.players.index("static int ai_write_pose"):
                              self.players.index("/* ---------------- AI 部件驱动")]
        self.assertIn("use_real_vel", caller)
        self.assertIn("fabs(v_horiz - gs_ms)", caller,
                      "旧向量与地速不符时必须退回合成，不能直接沿用")
        self.assertIn("velocity_plausible(f)", caller)

    def test_large_jump_snaps_from_render_point(self):
        """整条 ring 都停在旧位置时也要按大跳吸附（不能只比 older↔newest）。"""
        start = self.players.index("void interpolate_player")
        end = self.players.index("/* ---------------- 出生高度兜底", start)
        body = self.players[start:end]
        self.assertIn("great_circle_m(&cur, newest) > SNAP_DIST_M", body,
                      "缺这条判据时重连后的 AI 会被平滑推向旧机场")
        self.assertIn("newest->on_ground && newest->gs < GROUND_EXTRAP_HOLD_KT",
                      body, "地面低速必须禁止外推（防滑出跑道）")

    def test_rebuild_starts_from_latest_network_fix(self):
        """ai_remove / 对象分配都要复位插值状态并用最新包吸附。"""
        rem = self.players[self.players.index("static void ai_remove"):
                           self.players.index("static double ai_grace_start")]
        self.assertIn("players_reset_position(p, 1)", rem)
        assigned = self.players[self.players.index("void players_on_assigned_object"):
                                self.players.index("/* ---------------- 存活探针")]
        self.assertIn("players_reset_position(p, 1)", assigned)
        self.assertIn("p->have_first_fix = 0;",
                      self.players[self.players.index("void players_reset_position"):
                                   self.players.index("void push_fix")])

    def test_pose_written_during_spawn_settle(self):
        """位置/速度 50Hz 写入不能被出生沉降或宽限期跳过；沉降只拦部件。"""
        start = self.players.index("void update_players")
        body = self.players[start:self.players.index("void players_remove_all", start)]
        pose_at = body.index("ai_write_pose(p, now);")
        settle_at = body.index("now - p->activated_at < AI_SPAWN_SETTLE")
        parts_at = body.index("ai_write_parts(p, f, now);")
        self.assertLess(pose_at, settle_at,
                        "必须先写位置，再判断是否处于沉降期")
        self.assertLess(settle_at, parts_at,
                        "沉降期只跳过部件/灯光，不跳过位置")
        self.assertNotIn("now - base < AI_RELEASE_GRACE_SEC",
                         body[pose_at:settle_at],
                         "宽限期不得跳过位置写入")

    def test_freeze_detection_within_two_probes(self):
        """冻结残影：两探针没跟上即重建，检测宽限短于部件宽限。

        重建走 ai_drift_rebuild 助手（内含 ai_remove），回复函数体只引用
        助手 —— 断言助手存在且助手内确实删对象。"""
        self.assertIn("AI_DRIFT_GRACE_SEC", self.header)
        reply = self.players[self.players.index("void players_on_probe_reply"):
                             self.players.index("void players_roster_frame_end")]
        self.assertIn("now - ai_grace_start(p) < AI_DRIFT_GRACE_SEC", reply)
        self.assertIn("AI_DRIFT_REBUILD_STRIKES", reply)
        self.assertIn("ai_drift_rebuild(p", reply)
        helper = self.players[self.players.index(
            "static void ai_drift_rebuild"):self.players.index(
            "void players_on_probe_reply")]
        self.assertIn("ai_remove(p)", helper,
                      "漂移重建助手必须真的删对象")

    def test_mconnect_rejects_ghost_coordinates(self):
        """C 侧 roster 解析必须有幽灵坐标门，且与客户端 0.05° 门分层。"""
        start = self.mconnect.index("static void handle_player_list")
        body = self.mconnect[start:self.mconnect.index("static void handle_client_line",
                                                       start)]
        self.assertIn("players_pos_usable(lat, lon)", body,
                      "0,0/NaN 位置不得进入 push_fix")
        self.assertIn("push_fix(p, lat, lon", body)

    def test_roster_parse_retries_on_position_and_identity_change(self):
        """进港机组首包无位置/无机型时被挡，后续有效信息必须唤醒创建。"""
        start = self.mconnect.index("static void handle_player_list")
        body = self.mconnect[start:self.mconnect.index(
            "static void handle_client_line", start)]
        self.assertIn("新玩家进入 roster", body,
                      "新玩家必须有一条可观测入表日志")
        self.assertIn("位置首次有效", body,
                      "位置无效→有效必须清退避")
        self.assertIn("p->create_blocked = AI_BLOCK_NONE", body,
                      "位置/身份恢复必须清 block")
        self.assertIn("p->create_request_id = 0", body,
                      "身份变化要作废 PENDING 的旧创建请求")
        self.assertIn("身份更新", body,
                      "身份变化必须打 icao/airline/reg 日志")

    def test_fsd_online_pushes_roster_immediately(self):
        """session 登录完成回调 + 模型层重连推送，两者都必须存在。"""
        session = read("xfly_client/fsd/session.py")
        self.assertIn("self.on_online", session)
        self.assertIn("if self.on_online:", session)
        body = self.model_src[self.model_src.index("def _resync_roster_on_online"):
                              self.model_src.index("# ---------- FSD 包处理")]
        self.assertIn("self.push_roster()", body)
        self.assertIn("self._model_req_at.clear()", body)
        conn = self.model_src[self.model_src.index("def _on_xconnect_connected"):
                              self.model_src.index("def _on_plugin_message")]
        self.assertIn("self.push_roster()", conn)

    def test_unexpected_drop_keeps_roster_in_upper_layers(self):
        """上层意外断连回调不得走会清 roster 的 stop_fsd() 默认路径。"""
        gui = read("gui.py")
        web = read("webapp.py")
        for src in (gui, web):
            start = src.index("def _on_fsd_dropped")
            body = src[start:start + 900]
            self.assertIn("stop_fsd(clear_roster=False)", body,
                          "意外断线清 roster → AI 消失，3s 后才重建")
            self.assertIn("_dropped_model", body,
                          "重连必须复用保留 roster 的同一模型实例")
        self.assertIn("keep_roster: bool = False", self.model_src)
        self.assertIn("clear_roster: bool = True", self.model_src)

    def test_catalog_modular_is_hard_filtered_on_2020(self):
        """2020 的模块化过滤必须是硬跳过，不能只扣 100 分。"""
        self.assertIn("if (e->modular && !g_sc.supports_modular) continue;",
                      self.catalog)
        self.assertNotIn("score -= 100", self.catalog,
                         "REG 100 + 变体 8 - 100 仍会选中模块化条目，创建必失败")
        src = self.catalog[self.catalog.index("int catalog_source_count"):
                           self.catalog.index("int catalog_builtin_count")]
        self.assertIn("if (!e->title[0]) continue;", src)
        self.assertIn("if (e->modular && !g_sc.supports_modular) continue;", src)


class ReconnectRosterBehaviorTest(unittest.TestCase):
    """不连模拟器的功能级回归：幽灵帧门控 / 保 roster / 重连立即推送。"""

    def setUp(self):
        from xfly_client.model import NetworkModel, _near_null_coords
        from xfly_client.fsd.parser import ParsedPacket, PilotPositionData

        self.NetworkModel = NetworkModel
        self._near_null = _near_null_coords
        self.ParsedPacket = ParsedPacket
        self.PilotPositionData = PilotPositionData
        self.m = NetworkModel()
        self.m.my_callsign = "CCA1234"

    def _feed_position(self, callsign, lat, lon):
        fake = self.PilotPositionData(callsign=callsign, lat=lat, lon=lon)
        with patch("xfly_client.model.try_get_pilot_position",
                   return_value=fake):
            self.m._on_fsd_packet(self.ParsedPacket(kind="@", from_=callsign))

    def test_near_null_helper(self):
        self.assertTrue(self._near_null(0.0004, 0.0139))
        self.assertFalse(self._near_null(31.2, 121.5))
        self.assertTrue(self._near_null(float("nan"), 121.5))

    def test_ghost_position_does_not_enter_roster(self):
        self._feed_position("CSC9876", 0.0004, 0.0139)
        self.assertNotIn("CSC9876", self.m._players,
                         "幽灵帧必须在客户端就被门掉，不能推给 MConnect 建 AI")

    def test_valid_position_still_enters_roster(self):
        self._feed_position("CSC9876", 31.2, 121.5)
        self.assertIn("CSC9876", self.m._players)
        self.assertAlmostEqual(self.m._players["CSC9876"].lat, 31.2)

    def test_ghost_does_not_overwrite_known_aircraft(self):
        self._feed_position("CSC9876", 31.2, 121.5)
        self.m._players["CSC9876"].aircraft = "B738"
        self._feed_position("CSC9876", 0.0, 0.0)
        self.assertAlmostEqual(self.m._players["CSC9876"].lat, 31.2,
                               msg="已有身份的机组不能被幽灵坐标覆盖回 0,0")

    def test_soft_stop_keeps_roster_hard_stop_clears(self):
        self._feed_position("CSC9876", 31.2, 121.5)
        self.m.stop_fsd(clear_roster=False)
        self.assertIn("CSC9876", self.m._players,
                      "意外断线只停 FSD，不推空 roster")
        self.m.stop_fsd()
        self.assertNotIn("CSC9876", self.m._players,
                         "用户主动断开才清空 roster")

    def test_online_and_bridge_connect_push_roster(self):
        with patch.object(self.m, "push_roster") as push:
            self.m._resync_roster_on_online()
            self.m._resync_roster_on_online()   # 0.5s 内去重
            self.m._on_xconnect_connected()
        self.assertEqual(push.call_count, 2,
                         "登录完成 + 桥重连各推一次完整 roster")

    def test_new_player_pushes_roster_immediately(self):
        """新进港机组首包必须立即推 OPD，不能等 1Hz tick / 重连 FSD。"""
        with patch.object(self.m, "push_roster") as push:
            self._feed_position("CCA1378", 31.55151, 123.97554)
        self.assertIn("CCA1378", self.m._players)
        self.assertEqual(push.call_count, 1,
                         "新玩家进入 roster 必须立即推一次")

    def test_first_valid_position_pushes_immediately(self):
        """位置从无效→有效（此前只有 #AP 身份、没位置）必须立即推。"""
        from xfly_client.model import PlayerTrack
        self.m._players["CSC9876"] = PlayerTrack(callsign="CSC9876")
        self.assertFalse(self.m._players["CSC9876"].has_pos)
        with patch.object(self.m, "push_roster") as push:
            self._feed_position("CSC9876", 31.2, 121.5)
        self.assertTrue(self.m._players["CSC9876"].has_pos)
        self.assertEqual(push.call_count, 1,
                         "位置首次有效必须立即推，触发插件创建重试")

    def test_identity_change_pushes_immediately(self):
        """PI 补齐机型/航司/尾号后必须立即推，清掉 MConnect 的失败退避。"""
        from xfly_client.model import PlayerTrack
        self.m._players["CCA1378"] = PlayerTrack(
            callsign="CCA1378", has_pos=True, lat=31.5, lon=123.9)
        with patch.object(self.m, "push_roster") as push:
            self.m._on_plane_info_received(
                "CCA1378", "PI",
                ["GEN", "EQUIPMENT=A320", "AIRLINE=CCA", "REG=B-1234"], "")
        self.assertEqual(push.call_count, 1)
        self.assertEqual(self.m._players["CCA1378"].aircraft, "A320")


if __name__ == "__main__":
    unittest.main()