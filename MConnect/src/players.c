/* MConnect — 玩家表、位置插值、AI 对象注入与位置驱动。 */
#include "players.h"
#include "catalog.h"
#include "sc.h"
#include "xstr.h"

#include <stdio.h>
#include <string.h>

Player g_players[PLAYER_MAX];

/* AI 创建请求 ID 池：从 1000 起，与固定请求 ID（1/3/4）错开，
 * 且每个玩家独占一段，回包时靠 request_id → 玩家槽位反查。 */
#define AI_REQ_BASE 1000
#define AI_REQ_SPAN 4          /* 每玩家预留 4 个（重建时轮转，避免同一 ID 复用过快） */
static DWORD g_ai_req_seq = 0;

DWORD players_next_request_id(void) {
    g_ai_req_seq++;
    return AI_REQ_BASE + g_ai_req_seq;
}

/* 探针模式：跳过"等待机型目录"门（--parts-probe 只有 12s 窗口，
 * 而全量扫描要 40s+；探针用内置 C172 即可）。 */
static int g_skip_catalog_wait = 0;
void players_set_probe_mode(int on) { g_skip_catalog_wait = on; }

/* ---------------- UNRECOGNIZED_ID 风暴检测 ----------------
 *
 * AI 对象被模拟器单方面回收（Generic 静态机会被 AI 系统自动清理）后，
 * 50Hz 的位置/部件写每次都**异步**报 UNRECOGNIZED_ID —— 同步 hr 仍是
 * S_OK，现有的"写失败重建"路径永远不会触发。实测一场 23 分钟会话
 * 刷了 11.6 万条异常（日志巨量 I/O，对性能也有影响）。
 * 这里维护 1s 滑动窗口：速率超阈值 → 判定活跃对象已死 → 全部重建
 * （走正常 FAILED 退避逻辑，不会死循环）。 */
#define EXC_WIN 32                    /* 滑动窗口槽位数（2 的幂） */
static double g_exc_ts[EXC_WIN];      /* 最近异常的时间戳 */
static int    g_exc_idx = 0;
static double g_exc_last_react = 0.0; /* 上次触发重建的时间（限日志） */

void players_on_sc_exception(unsigned long exc) {
    if (exc != 3) return;   /* 只关心 UNRECOGNIZED_ID */
    LOCK_ENTER(g_players_lock);
    g_exc_ts[g_exc_idx] = xc_now_sec();
    g_exc_idx = (g_exc_idx + 1) & (EXC_WIN - 1);
    LOCK_LEAVE(g_players_lock);
}

/* 返回 now-1s 窗口内的 UNRECOGNIZED_ID 条数（持锁调用）。 */
static int exc_rate_1s(double now) {
    int i, n = 0;
    for (i = 0; i < EXC_WIN; i++)
        if (now - g_exc_ts[i] < 1.0) n++;
    return n;
}

/* ---------------- 平滑插值（与 XConnect 同构） ---------------- */

static double angle_delta(double a, double b) {
    double d = b - a;
    while (d > 180.0) d -= 360.0;
    while (d < -180.0) d += 360.0;
    return d;
}

static double lerp(double a, double b, double t) { return a + (b - a) * t; }

static double lerp_angle(double a, double b, double t) {
    return a + angle_delta(a, b) * t;
}

static double great_circle_m(const PositionFix* a, const PositionFix* b) {
    const double r = 6371000.0;
    const double d2r = 3.14159265358979323846 / 180.0;
    const double lat1 = a->lat * d2r, lat2 = b->lat * d2r;
    const double dlat = lat2 - lat1;
    const double dlon = (b->lon - a->lon) * d2r;
    double s = sin(dlat * 0.5);
    double x = s * s;
    s = sin(dlon * 0.5);
    x += cos(lat1) * cos(lat2) * s * s;
    if (x > 1.0) x = 1.0;
    return 2.0 * r * asin(sqrt(x));
}

const PositionFix* fix_at(const Player* p, int i) {
    if (i < 0 || i >= p->fix_count) return NULL;
    return &p->fixes[(p->fix_head - i + FIX_MAX * 2) % FIX_MAX];
}

void push_fix(Player* p, double lat, double lon, double alt_m,
              double heading, double pitch, double roll, double gs,
              double agl_m, int on_ground, double now) {
    const PositionFix* newest = fix_at(p, 0);
    PositionFix* slot;

    if (newest && fabs(now - newest->ts) < 1e-3) {
        slot = &p->fixes[p->fix_head];
    } else {
        p->fix_head = (p->fix_head + 1) % FIX_MAX;
        if (p->fix_count < FIX_MAX) p->fix_count++;
        slot = &p->fixes[p->fix_head];
        if (newest) {
            const double dt = now - newest->ts;
            if (dt > 1e-3) {
                if (p->avg_interval <= 0.0) p->avg_interval = dt;
                else p->avg_interval = 0.9 * p->avg_interval + 0.1 * dt;
            }
        }
    }
    slot->lat = lat;
    slot->lon = lon;
    slot->alt = alt_m;
    slot->heading = heading;
    slot->pitch = pitch;
    slot->roll = roll;
    slot->gs = gs;
    slot->agl = agl_m;
    slot->on_ground = on_ground;
    slot->ts = now;
}

static double player_delay(const Player* p) {
    const double iv = p->avg_interval;
    if (iv > 0.0 && iv < 1.5) return RENDER_DELAY_FAST;
    if (iv > 0.0) {
        double d = iv + RENDER_DELAY_RESERVE;
        if (d < RENDER_DELAY) d = RENDER_DELAY;
        if (d > RENDER_DELAY_MAX) d = RENDER_DELAY_MAX;
        return d;
    }
    return RENDER_DELAY;
}

static void snap_to(const PositionFix* f, Player* p) {
    p->cur_lat = f->lat;
    p->cur_lon = f->lon;
    p->cur_alt = f->alt;
    p->cur_heading = f->heading;
    p->cur_pitch = f->pitch;
    p->cur_roll = f->roll;
}

static void lerp_fix_to(const PositionFix* a, const PositionFix* b,
                        double t, Player* p) {
    p->cur_lat = lerp(a->lat, b->lat, t);
    p->cur_lon = lerp(a->lon, b->lon, t);
    p->cur_alt = lerp(a->alt, b->alt, t);
    p->cur_heading = lerp_angle(a->heading, b->heading, t);
    p->cur_pitch = lerp(a->pitch, b->pitch, t);
    p->cur_roll = lerp(a->roll, b->roll, t);
}

void interpolate_player(Player* p, double now) {
    const PositionFix* newest;
    const PositionFix* older;
    const PositionFix* oldest;
    const PositionFix* seg_a;
    const PositionFix* seg_b;
    double t_render, seg_dt, t;
    int i;

    newest = fix_at(p, 0);
    if (!newest) return;

    if (!p->have_first_fix) {
        snap_to(newest, p);
        p->have_first_fix = 1;
        return;
    }

    older = fix_at(p, 1);
    if (older && great_circle_m(older, newest) > SNAP_DIST_M) {
        snap_to(newest, p);
        return;
    }
    if (!older) {
        snap_to(newest, p);
        return;
    }

    t_render = now - player_delay(p);

    for (i = 0; i + 1 < p->fix_count; i++) {
        seg_b = fix_at(p, i);
        seg_a = fix_at(p, i + 1);
        seg_dt = seg_b->ts - seg_a->ts;
        if (seg_dt <= 1e-6) continue;
        if (t_render >= seg_a->ts && t_render <= seg_b->ts) {
            t = (t_render - seg_a->ts) / seg_dt;
            lerp_fix_to(seg_a, seg_b, t, p);
            return;
        }
    }

    oldest = fix_at(p, p->fix_count - 1);
    if (oldest && t_render < oldest->ts) {
        snap_to(oldest, p);
        return;
    }

    seg_dt = newest->ts - older->ts;
    if (seg_dt > 1e-6 && t_render > newest->ts &&
        t_render - newest->ts <= EXTRAP_MAX_SEC) {
        lerp_fix_to(older, newest, (t_render - older->ts) / seg_dt, p);
        return;
    }

    snap_to(newest, p);
}

/* ---------------- 出生高度兜底 ----------------
 *
 * 远端上报的高度是**气压高度**（部分客户端甚至是 0 或未填），而 AI 对象
 * 是按**几何高度**摆进世界里的。两者差几百英尺时，飞机就有一半埋进地面：
 * 引擎吊舱、起落架这些最低的部件被地形切掉，屏幕上看到的就是"机身以下
 * 是糊的/缺一块"，同时模拟器可能把它当撞地直接回收。
 *
 * 处理：对端在地面、且离本机足够近（同机场）、且高度与本机场标高差得离谱
 * 时，直接用本机推算出的机场标高。本机标高 = 本机 MSL 高度 - 本机 AGL。
 * 距离远或数据不全时不猜，保持原值。 */
static double local_field_elev_ft(int* valid) {
    double elev = 0.0;
    *valid = 0;
    if (!g_flight.valid) return 0.0;
    if (g_flight.alt_agl_ft > -100.0 && g_flight.alt_agl_ft < 20000.0 &&
        g_flight.alt_msl_ft > -2000.0) {
        elev = g_flight.alt_msl_ft - g_flight.alt_agl_ft;
        *valid = 1;
    }
    return elev;
}

static double dist_m_latlon(double lat1, double lon1, double lat2, double lon2) {
    PositionFix a, b;
    memset(&a, 0, sizeof(a));
    memset(&b, 0, sizeof(b));
    a.lat = lat1; a.lon = lon1;
    b.lat = lat2; b.lon = lon2;
    return great_circle_m(&a, &b);
}

/* 返回要写进 AI 的高度（英尺）。ground 场景才钳制。 */
static double players_ground_clamped_alt(const Player* p, const PositionFix* f,
                                         double alt_ft) {
    int have_field = 0;
    double field;
    double d;

    if (!f || !f->on_ground) return alt_ft;
    field = local_field_elev_ft(&have_field);
    if (!have_field) return alt_ft;
    if (dist_m_latlon(f->lat, f->lon, g_flight.lat_deg, g_flight.lon_deg) > 12000.0)
        return alt_ft;                      /* 不在同一机场，不猜 */
    if (f->agl >= 0.0 && f->agl < 120.0) return alt_ft;   /* 有 AGL 且合理，信它 */
    d = alt_ft - field;
    if (d > 150.0 || d < -150.0) {
        /* 只在"明显不合理"时纠正；偏差小的照旧，避免人为跳变 */
        return field;
    }
    return alt_ft;
}
/* ---------------- AI 对象管理 ---------------- */

/* 释放一个 AI 对象（发 AIRemoveObject）。模拟器在下一帧真正删除，
 * 因此这里只清本地状态，不等回包。
 *
 * ⚠️ 只要 object_id 非 0 就必须发 AIRemoveObject，**不能因为 state 不是
 * ACTIVE 就跳过**。旧实现只在 ACTIVE 时删，而"对象被模拟器回收/风暴重建"
 * 这两条路径都会把 state 置 FAILED 后直接把 object_id 清零 —— 于是
 * 那个对象既没被删、也没人记得它的 ID，会永远留在场景里：断线的机组
 * 一两分钟后还在原地，就是这些"没删干净的残影"。 */
static void ai_remove(Player* p) {
    if (p->object_id && g_sc.AIRemoveObject) {
        DWORD req = players_next_request_id();
        HRESULT hr = g_sc.AIRemoveObject(g_sc_handle, p->object_id, req);
        xc_logf("ai: %s remove object=%lu req=%lu -> 0x%08lx",
                p->callsign, (unsigned long)p->object_id,
                (unsigned long)req, (unsigned long)hr);
    } else if (p->object_id) {
        xc_logf("ai: %s drop object=%lu（AIRemoveObject 不可用）",
                p->callsign, (unsigned long)p->object_id);
    }
    p->state = AI_STATE_IDLE;
    p->object_id = 0;
    p->create_request_id = 0;
    p->write_fail_logged = 0;
    p->catalog_miss = 0;
    /* 新对象、新灯光、新部件：所有"已同步"状态作废 */
    p->lights_sent = LIGHTS_UNSYNCED;
    p->parts_sent_valid = 0;
    p->probe_pending = 0;
    p->activated_at = 0.0;
}

/* 创建 AI 飞机。level 仅用于日志。
 *
 * 2024 与 2020 的差异在这里落地：
 *   - 有 _EX1（2024 SU1+）：先试 _EX1 + livery。模块化机型（MSFS 2024 自带的
 *     全部官方机）只有 _EX1 才能带涂装；legacy 机型 _EX1 也支持（livery 传空）。
 *   - 无 _EX1（2020）：只能用基础版，且 livery 概念不存在。
 *   - _EX1 失败（机型不支持/涂装名错）时退回基础版再试一次，避免因为
 *     涂装名不匹配而整架飞机消失。 */
static void ai_create(Player* p) {
    CatalogMatch m;
    SC_DATA_INITPOSITION pos;
    HRESULT hr = E_FAIL;
    DWORD req;
    int use_ex1;
    const PositionFix* f = fix_at(p, 0);

    if (!g_sc_handle) return;

    /* 机型目录扫描未完成时**仍然立即创建**（用当前已有条目 + 内置兜底表）。
 *
 * 为什么不再等：FSLTL/AIG 全量扫描实测 40s+（12097 条），旧逻辑在
 * `catalog_ready()` 之前直接 return，最长等到 90s —— 用户上线一分多钟
 * 才看到隔壁机组，就是这段等待。当前逻辑：
 *   1) 目录是**增量**累加的，扫描中也能匹配到已入库的机型；
 *   2) 先按现有目录建出来（可能落到 Asobo 通用白机），
 *   3) 目录扫完后 update 循环的 model-change 检测会自动换成
 *      AIG/FSLTL 涂装（`model_provisional` 只用于日志）。
 * 另外把目录扫描的等待日志降级：只在真正"扫完前后各打一次"，
 * 不再每个玩家打一行。 */

    catalog_match_ex(p->icao, p->airline, p->reg, p->family, &m);
    if (!m.found) {
        xc_logf("ai: %s no catalog match icao=%s airline=%s reg=%s"
                " (catalog=%d ready=%d)",
                p->callsign, p->icao, p->airline, p->reg,
                catalog_count(), catalog_ready());
        p->catalog_miss = 1;
        p->state = AI_STATE_FAILED;
        /* 分级退避：目录可能还在扫，或对端机型信息稍后才到。
         * 旧值固定 30s —— 玩家 5s 后补上机型，却要再等 25s 才创建。 */
        {
            static const double kBackoff[] = { 1.0, 2.0, 4.0, 8.0, 15.0, 30.0 };
            int idx = p->catalog_miss_count;
            if (idx > (int)(sizeof(kBackoff) / sizeof(kBackoff[0])) - 1)
                idx = (int)(sizeof(kBackoff) / sizeof(kBackoff[0])) - 1;
            if (idx < 0) idx = 0;
            p->catalog_miss_count = idx + 1;
            p->retry_at = xc_now_sec() + kBackoff[idx];
        }
        return;
    }
    p->catalog_miss_count = 0;
    if (!catalog_ready()) p->model_provisional = 1;   /* 目录未扫完：先建，稍后升级 */
    /* 匹配成功：创建失败/对象回收等暂态问题不算“缺模型” */
    p->catalog_miss = 0;

    /* 匹配结果行：明确记录用了哪个来源的模型（AIGAIM_/FSLTL_/Asobo），
     * 排查"映射没生效"时与 --scan-only 抽样对照 */
    xc_logf("ai: %s match lvl=%d score=%d src=%s icao=%s family=%s airline=%s reg=%s"
            " -> \"%s\"/\"%s\"%s",
            p->callsign, m.level, m.score, catalog_source_name(m.source),
            p->icao, p->family[0] ? p->family : "-", p->airline, p->reg,
            m.title, m.livery,
            m.airline_missing ? "  [本机无该航司涂装，用同型替代]" : "");

    /* 记住已选的模型（换型/换漆判断用） */
    snprintf(p->model_title, sizeof(p->model_title), "%s", m.title);
    snprintf(p->model_livery, sizeof(p->model_livery), "%s", m.livery);
    snprintf(p->model_icao, sizeof(p->model_icao), "%s", p->icao);
    snprintf(p->model_airline, sizeof(p->model_airline), "%s", p->airline);

    /* 尾号：没有就退呼号。
     * AICreateNonATCAircraft 的 szTailNumber 为空时，注入的 AI 会拿到同一个
     * 空 ATC ID —— 多个对象撞成同一身份，模拟器会把后建的当重复项清掉，
     * 于是"建好 1 秒就没了"、我们这边表现为写入全部 UNRECOGNIZED_ID。 */
    {
        const char* tail = p->reg[0] ? p->reg : p->callsign;

        memset(&pos, 0, sizeof(pos));
        if (f) {
            double alt_ft = f->alt * 3.280839895;   /* m → ft */
            pos.Latitude = f->lat;
            pos.Longitude = f->lon;
            pos.Altitude = players_ground_clamped_alt(p, f, alt_ft);
            pos.Pitch = f->pitch;
            pos.Bank = f->roll;
            pos.Heading = f->heading;
            pos.OnGround = f->on_ground ? 1 : 0;
            pos.Airspeed = (DWORD)(f->gs > 0.0 ? f->gs : 0.0);
        }
        snprintf(p->spawn_tail, sizeof(p->spawn_tail), "%s", tail);
    }

    req = players_next_request_id();
    p->create_request_id = req;
    p->state = AI_STATE_PENDING;
    p->create_attempts++;

    /* 涂装传递策略（2024 SDK 实测语义：szLivery **先查涂装文件夹名**，
     * 再查 livery.cfg 的 name，都找不到才用默认涂装）：
     *   - 模块化机型：必须走 _EX1（legacy 基础版建不出来），有涂装名就传；
     *   - legacy 机型（FSLTL/AIG 等 2020 包）：有 texture 文件夹名也传 ——
     *     这正是 AIG/FSLTL 的航司涂装选择方式，传对了就显示对应航司涂装，
     *     传错了 SDK 会自动退默认涂装，不会导致创建失败。 */
    use_ex1 = (g_sc.AICreateNonATCAircraft_EX1 != NULL) &&
              (m.modular || m.livery[0]);

    if (use_ex1) {
        hr = g_sc.AICreateNonATCAircraft_EX1(g_sc_handle, m.title,
                                             m.livery[0] ? m.livery : "",
                                             p->spawn_tail,
                                             pos, req);
        xc_logf("ai: %s create EX1 title=\"%s\" livery=\"%s\" req=%lu -> 0x%08lx",
                p->callsign, m.title, m.livery, (unsigned long)req,
                (unsigned long)hr);
        if (FAILED(hr) && (m.livery[0] || m.modular)) {
            /* 涂装名不被接受（枚举与实际包不一致）→ 退回不带涂装 */
            req = players_next_request_id();
            p->create_request_id = req;
            hr = g_sc.AICreateNonATCAircraft_EX1(g_sc_handle, m.title, "",
                                                 p->spawn_tail,
                                                 pos, req);
            xc_logf("ai: %s create EX1 (no livery) req=%lu -> 0x%08lx",
                    p->callsign, (unsigned long)req, (unsigned long)hr);
        }
    }

    if (FAILED(hr)) {
        /* 基础版最后兜底：2020 全走这里；2024 上 legacy 机型也能成功 */
        req = players_next_request_id();
        p->create_request_id = req;
        hr = g_sc.AICreateNonATCAircraft(g_sc_handle, m.title,
                                         p->spawn_tail,
                                         pos, req);
        xc_logf("ai: %s create base title=\"%s\" req=%lu -> 0x%08lx",
                p->callsign, m.title, (unsigned long)req, (unsigned long)hr);
    }

    if (FAILED(hr)) {
        xc_logf("ai: %s CREATE FAILED level=%d icao=%s title=\"%s\"",
                p->callsign, m.level, p->icao, m.title);
        p->state = AI_STATE_FAILED;
        /* 指数退避，最多 60s：机型目录扫完后重试能成功 */
        {
            double back = 5.0 * (double)(p->create_attempts < 5 ? p->create_attempts : 5);
            if (back > 60.0) back = 60.0;
            p->retry_at = xc_now_sec() + back;
        }
    }
    /* 成功时保持 PENDING，等 ASSIGNED_OBJECT_ID 回包 */
}

void players_on_assigned_object(DWORD request_id, DWORD object_id) {
    int i;
    if (request_id < AI_REQ_BASE) return;   /* 非 AI 创建请求 */
    for (i = 0; i < PLAYER_MAX; i++) {
        Player* p = &g_players[i];
        double now = xc_now_sec();
        if (!p->active) continue;
        if (p->create_request_id != request_id) continue;
        p->object_id = object_id;
        p->state = AI_STATE_ACTIVE;
        p->write_fail_logged = 0;
        /* 新对象：灯/部件/探针全部重新对齐。
         * lights_sent = UNSYNCED 是关键 —— 否则"对端灯全灭"时 0==0，
         * 一个事件都不发，新对象保留模拟器默认灯态（夜里着陆灯亮着）。 */
        p->lights_sent = LIGHTS_UNSYNCED;
        p->parts_sent_valid = 0;
        p->last_light_write = 0.0;
        p->last_parts_write = 0.0;
        p->activated_at = now;          /* 出生沉降：先让模型/LOD 流式加载 */
        p->probe_pending = 0;
        p->probe_sent = 0.0;
        xc_logf("ai: %s object assigned id=%lu (req=%lu) tail=\"%s\" title=\"%s\"",
                p->callsign, (unsigned long)object_id,
                (unsigned long)request_id, p->spawn_tail, p->model_title);
        return;
    }
    xc_logf("ai: ASSIGNED_OBJECT_ID req=%lu id=%lu 无匹配玩家（可能已超时清理）",
            (unsigned long)request_id, (unsigned long)object_id);
}

/* ---------------- 存活探针 ---------------- */

void players_on_probe_reply(DWORD request_id, const void* data, DWORD cbData) {
    int slot;
    int i;
    if (request_id < AI_PROBE_REQ_BASE) return;
    slot = (int)(request_id - AI_PROBE_REQ_BASE);
    if (slot < 0 || slot >= PLAYER_MAX) return;
    LOCK_ENTER(g_players_lock);
    {
        Player* p = &g_players[slot];
        if (p->active && p->object_id) {
            p->probe_pending = 0;
            p->probe_alive_seen++;
            /* 顺手做一次"写入是否真的生效"的漂移诊断：回包里的位置是我们
             * 刚写下去的值还是对象自己在飞？漂移大说明写入没落地。 */
            if (cbData >= sizeof(AiPoseRaw) && p->probe_alive_seen % 15 == 0) {
                const AiPoseRaw* pose = (const AiPoseRaw*)data;
                double dlat = fabs(pose->latitude - p->cur_lat);
                double dlon = fabs(pose->longitude - p->cur_lon);
                if (dlat > 0.01 || dlon > 0.01) {
                    xc_logf("ai: %s 位置漂移 %.4f/%.4f°（写入可能未生效）",
                            p->callsign, dlat, dlon);
                }
            }
            i = 0; (void)i;
        }
    }
    LOCK_LEAVE(g_players_lock);
}

void players_roster_frame_end(void) {
    int i;
    LOCK_ENTER(g_players_lock);
    for (i = 0; i < PLAYER_MAX; i++) {
        Player* p = &g_players[i];
        if (!p->active) continue;
        if (p->roster_mark) {
            p->roster_mark = 0;
            p->roster_miss = 0;
        } else if (p->roster_miss < 1000) {
            p->roster_miss++;
        }
    }
    LOCK_LEAVE(g_players_lock);
}

/* 写位置。返回 1 成功。 */
static int ai_write_pose(Player* p, double now) {
    AiPoseRaw pose;
    const PositionFix* f = fix_at(p, 0);
    HRESULT hr;

    if (!g_sc_handle || !p->object_id) return 0;
    if (now - p->last_write < AI_WRITE_INTERVAL) return 1;
    p->last_write = now;

    /* 地面吸附：AI 系统会让飞机"贴地"，我们给的高度是重心高度（MSL），
     * 有落差时看起来悬空/陷地。地面状态直接用 AGL 把高度压到地形上：
     * 遥测 onGround 为真时，用 高度 - AGL 得到地面高度，再加 0（模型原点
     * 在轮胎接地点，与 XConnect 同样的处理思路）。 */
    {
        double alt_m = p->cur_alt;
        int ground = f ? f->on_ground : 0;

        if (ground && f && f->agl >= 0.0 && p->cur_alt > -1000.0) {
            double terrain = p->cur_alt - f->agl;
            if (fabs(f->agl) < 400.0 / 3.280839895) {
                /* AGL 在 ±400ft 内才 trusting：超出说明遥测基准不对 */
                alt_m = terrain;
            }
        }

        datadefs_fill_ai_pose(&pose, p->cur_lat, p->cur_lon,
                              alt_m * 3.280839895,
                              p->cur_heading, p->cur_pitch, p->cur_roll,
                              f ? f->gs : 0.0, ground);
    }

    hr = g_sc.SetDataOnSimObject(g_sc_handle, SC_DATA_SET_FLAG_DEFAULT,
                                 p->object_id, DEF_AI_POS, 1,
                                 (DWORD)sizeof(AiPoseRaw), &pose);
    if (FAILED(hr)) {
        /* SIZE_MISMATCH 最常见（定义与结构体不一致），只记一次以免刷日志 */
        if (!p->write_fail_logged) {
            p->write_fail_logged = 1;
            xc_logf("ai: %s SetDataOnSimObject failed hr=0x%08lx "
                    "(struct=%d bytes)", p->callsign, (unsigned long)hr,
                    (int)sizeof(AiPoseRaw));
        }
        /* 对象可能已被模拟器删除（撞地/超距）→ 重建 */
        if (hr == (HRESULT)0x80004005L) {
            p->state = AI_STATE_FAILED;
            p->retry_at = now + 5.0;
        }
        return 0;
    }
    return 1;
}

/* ---------------- AI 部件驱动 ---------------- */
/*
 * MSFS 的 AI 对象与 X-Plane 的 CSL 实例能力不同：
 *   - 起落架/襟翼/扰流板/油门：SimVar 写入（DEF_AI_PARTS）
 *   - 灯：LIGHT xxx SimVar 只读，只能按 ObjectID 发 SimConnect 事件
 * 两者都做能力探测：第一次失败就全局禁用并打一条日志，避免每帧刷屏。
 */
#define CEV_AI_LIGHT_ON_BASE 300   /* 300..311：与 control.h 的 201..220 分开 */
static int g_ai_parts_writable = 1;
static int g_ai_parts_write_tried = 0;
static int g_ai_parts_write_ok = 0;
static int g_ai_light_events_ok = 0;
static int g_ai_light_events_tried = 0;

/* `--parts-probe` 用：把能力探测结果交给 main 打印结论。 */
void players_parts_status(int* parts_writable, int* parts_tried,
                          int* lights_ok, int* lights_tried) {
    if (parts_writable) *parts_writable = g_ai_parts_writable;
    if (parts_tried)    *parts_tried = g_ai_parts_write_tried;
    if (lights_ok)      *lights_ok = g_ai_light_events_ok;
    if (lights_tried)   *lights_tried = g_ai_light_events_tried;
}

static const DWORD kAiLightOn[6] = {
    CEV_AI_LIGHT_ON_BASE,      /* beacon */
    CEV_AI_LIGHT_ON_BASE + 2,  /* landing */
    CEV_AI_LIGHT_ON_BASE + 4,  /* taxi */
    CEV_AI_LIGHT_ON_BASE + 6,  /* nav */
    CEV_AI_LIGHT_ON_BASE + 8,  /* strobe */
    CEV_AI_LIGHT_ON_BASE + 10  /* logo */
};
static const char* kAiLightNames[6] = {
    "BEACON_LIGHTS_ON", "LANDING_LIGHTS_ON", "TAXI_LIGHTS_ON",
    "NAV_LIGHTS_ON", "STROBE_LIGHTS_ON", "LOGO_LIGHTS_ON"
};

static void ai_light_events_init(void) {
    int i;
    HRESULT hr = S_OK;
    if (g_ai_light_events_tried) return;
    g_ai_light_events_tried = 1;
    if (!g_sc_handle || !g_sc.MapClientEventToSimEvent) return;
    for (i = 0; i < 6; ++i) {
        char off_name[64];
        snprintf(off_name, sizeof(off_name), "%s", kAiLightNames[i]);
        /* _ON → _OFF：事件名只在末尾替换，映射必须成对 */
        {
            char* p = strstr(off_name, "_ON");
            if (p) memcpy(p, "_OFF", 4);
        }
        hr |= g_sc.MapClientEventToSimEvent(g_sc_handle, kAiLightOn[i],
                                            kAiLightNames[i]);
        hr |= g_sc.MapClientEventToSimEvent(g_sc_handle, kAiLightOn[i] + 1,
                                            off_name);
    }
    if (FAILED(hr)) {
        xc_logf("ai: light event map failed hr=0x%08lx (lights disabled)",
                (unsigned long)hr);
        return;
    }
    g_ai_light_events_ok = 1;
}

/* AI 灯光总线通道能力（LIGHT ON STATES 掩码写入） */
static int g_ai_light_mask_ok = 0;
static int g_ai_light_mask_tried = 0;

/* 下发灯光。三条规则：
 *   1) 对象刚建立（lights_sent == LIGHTS_UNSYNCED）→ **全量**下发一次，
 *      包括"全灭"。旧实现只在"变化"时发事件，而新对象的已发送状态是 0，
 *      对端灯全灭时 0==0 → 一个事件都不发，飞机保留模拟器给的默认灯态：
 *      夜里 AI 逻辑自动开灯，于是"对方上报全灭、本机看它着陆灯亮着"。
 *   2) 周期重申（AI_LIGHT_REASSERT）：模拟器的 AI 逻辑会按昼夜反复改灯，
 *      只在变化时发会被它盖回去，必须定期按回去。
 *   3) 双通道：事件（TransmitClientEvent）+ 总线掩码（LIGHT ON STATES）。
 *      事件对注入 AI 不一定生效，掩码是权威状态；任一通道可用即可。 */
static void ai_write_lights(Player* p, double now) {
    int i;
    int need_all;
    unsigned sent;

    if (!p->has_parts || !g_sc_handle || !p->object_id) return;

    need_all = (p->lights_sent == LIGHTS_UNSYNCED);
    if (!need_all) {
        if (p->lights == p->lights_sent &&
            now - p->last_light_write < AI_LIGHT_REASSERT) return;
        if (now - p->last_light_write < 0.2) return;   /* 同帧内不重复刷 */
    }
    sent = need_all ? 0u : p->lights_sent;

    /* 通道 A：总线掩码（最可靠，一次调用搞定全部灯） */
    if (!g_ai_light_mask_tried) {
        g_ai_light_mask_tried = 1;
        g_ai_light_mask_ok = (datadefs_register_ai_lights() == 0);
        if (!g_ai_light_mask_ok)
            xc_logf("ai: LIGHT ON STATES 掩码通道不可用，只走事件通道");
    }
    if (g_ai_light_mask_ok) {
        if (datadefs_write_ai_lights(p->object_id, p->lights) != 0) {
            g_ai_light_mask_ok = 0;
            xc_logf("ai: LIGHT ON STATES 写入失败，禁用掩码通道（只走事件）");
        }
    }

    /* 通道 B：逐灯事件（保留，作为掩码不可用时的兜底） */
    ai_light_events_init();
    if (g_ai_light_events_ok && g_sc.TransmitClientEvent) {
        for (i = 0; i < 6; ++i) {
            unsigned bit = 1u << i;
            if ((p->lights & bit) == (sent & bit)) continue;
            {
                HRESULT hr = g_sc.TransmitClientEvent(
                    g_sc_handle, p->object_id,
                    kAiLightOn[i] + ((p->lights & bit) ? 0u : 1u), 0,
                    SC_GROUP_PRIORITY_HIGHEST,
                    SC_EVENT_FLAG_GROUPID_IS_PRIORITY);
                if (FAILED(hr)) {
                    g_ai_light_events_ok = 0;
                    xc_logf("ai: light event failed hr=0x%08lx on %s "
                            "(lights disabled)", (unsigned long)hr, p->callsign);
                    break;
                }
            }
        }
    }
    p->lights_sent = p->lights;
    p->last_light_write = now;
}

/* 引擎燃烧位通道能力 */
static int g_ai_engine_ok = 0;
static int g_ai_engine_tried = 0;

/* 写部件。**只在值真的变了才写、且最多 10Hz**。
 *
 * 为什么必须去重降频：旧实现每一帧（~100Hz）都把油门杆位置写一遍。
 * MSFS 的引擎声音是跟着油门/转速状态走的，100Hz 反复灌同一个值会让
 * 声音一直在"起播—重置"之间跳（听感就是"一卡一卡"），顺带把 SimConnect
 * 线程压满，位置写入也开始排队/失败。 */
static void ai_write_parts(Player* p, const PositionFix* f, double now) {
    AiPartsRaw raw;
    HRESULT hr;
    int gear;
    double throttle_in;
    int changed;

    if (!p->has_parts || !g_sc_handle || !p->object_id) return;
    if (!g_ai_parts_writable || !g_sc.SetDataOnSimObject) return;

    gear = p->has_gear ? p->gear_down : ((f && f->on_ground) ? 1 : 0);
    if (!p->has_gear && p->gear_type[0] == 'f') gear = 1;
    throttle_in = p->has_throttle ? p->throttle : -1.0;

    changed = (!p->parts_sent_valid ||
               p->parts_sent_gear != gear ||
               p->parts_sent_flaps != p->flaps_pct ||
               p->parts_sent_spoiler != p->spoilers_out ||
               p->parts_sent_engines != p->engines_on ||
               p->parts_sent_count != p->engine_count ||
               fabs(p->parts_sent_throttle - throttle_in) > 0.02);
    if (!changed && now - p->last_parts_write < AI_PARTS_INTERVAL) return;

    datadefs_fill_ai_parts(&raw, gear, p->flaps_pct, p->spoilers_out,
                           p->engines_on, p->engine_count, throttle_in);

    hr = g_sc.SetDataOnSimObject(g_sc_handle, SC_DATA_SET_FLAG_DEFAULT,
                                 p->object_id, DEF_AI_PARTS, 1,
                                 (DWORD)sizeof(AiPartsRaw), &raw);
    g_ai_parts_write_tried = 1;
    if (SUCCEEDED(hr)) g_ai_parts_write_ok = 1;
    if (FAILED(hr)) {
        g_ai_parts_writable = 0;
        xc_logf("ai: parts SetDataOnSimObject failed hr=0x%08lx on %s "
                "(parts disabled, struct=%d)",
                (unsigned long)hr, p->callsign, (int)sizeof(AiPartsRaw));
    }

    /* 引擎开关：AICreate 出来的 AI 引擎默认运转，只写油门杆不会熄火。
     * 对端冷舱时本机却一直听到怠速声、且每次重建声音重来一遍。 */
    if (!g_ai_engine_tried) {
        g_ai_engine_tried = 1;
        g_ai_engine_ok = (datadefs_register_ai_engine() == 0);
        if (!g_ai_engine_ok)
            xc_logf("ai: 引擎燃烧位通道不可用（对端熄火时本机仍会听到怠速）");
    }
    if (g_ai_engine_ok) {
        if (datadefs_write_ai_engines(p->object_id, p->engines_on,
                                      p->engine_count ? p->engine_count : 1) != 0) {
            g_ai_engine_ok = 0;
            xc_logf("ai: 引擎燃烧位写入失败，禁用该通道（声音将跟随模拟器默认）");
        }
    }

    p->parts_sent_valid = 1;
    p->parts_sent_gear = gear;
    p->parts_sent_flaps = p->flaps_pct;
    p->parts_sent_spoiler = p->spoilers_out;
    p->parts_sent_engines = p->engines_on;
    p->parts_sent_count = p->engine_count;
    p->parts_sent_throttle = throttle_in;
    p->last_parts_write = now;
}

void players_channels_reset(void) {
    g_ai_light_events_tried = 0;
    g_ai_light_events_ok = 0;
    g_ai_parts_writable = 1;
    g_ai_parts_write_tried = 0;
    g_ai_parts_write_ok = 0;
    g_ai_light_mask_tried = 0;
    g_ai_light_mask_ok = 0;
    g_ai_engine_tried = 0;
    g_ai_engine_ok = 0;
}
/* ---------------- 主更新循环 ---------------- */

void update_players(double now) {
    int i;
    LOCK_ENTER(g_players_lock);

    /* 异常风暴：只作为"立刻给所有对象做一次探针"的触发器，**绝不直接重建**。
     *
     * 旧实现把所有人置 FAILED 并 object_id = 0：
     *   - 一个对象死了 → 全体被删重建（连环抖动，引擎声每 3s 重启、
     *     LOD/贴图重新流式加载，观感就是"一卡一卡 / 机身下半截发糊"）；
     *   - 清零 object_id 却没发 AIRemoveObject → 死掉的那个和活着的一起
     *     变成没人管的残影，断线后仍留在场景里。
     * 现在异常只用来催探针，生死由每个对象自己的回包决定。 */
    if (now - g_exc_last_react > 3.0 && exc_rate_1s(now) > 16) {
        int n = 0;
        for (i = 0; i < PLAYER_MAX; i++) {
            Player* p = &g_players[i];
            if (!p->active || p->state != AI_STATE_ACTIVE) continue;
            p->probe_sent = 0.0;      /* 下一轮立刻发探针 */
            n++;
        }
        if (n) {
            xc_logf("ai: 异常风暴（>16/s），对 %d 个对象立即做存活探针", n);
            g_exc_last_react = now;
        }
    }

    for (i = 0; i < PLAYER_MAX; i++) {
        Player* p = &g_players[i];
        const PositionFix* f;

        if (!p->active) continue;

        /* 清理：roster 连续缺席（客户端每秒推权威名单）优先，
         * 墙钟超时只作兜底。旧实现只有 30s 墙钟，客户端自己还有 30s
         * 超时 —— 两级叠加意味着"对端断线后最多 60s 本机还在画他"。
         * 实测 22:55:57 断线、22:57 仍能看到，就是这段。 */
        if (p->roster_miss >= 3 && now - p->last_seen > 2.0) {
            xc_logf("ai: %s 已从 roster 消失 %d 帧，清理（last_seen %.1fs 前）",
                    p->callsign, p->roster_miss, now - p->last_seen);
            ai_remove(p);
            p->active = 0;
            continue;
        }
        if (now - p->last_seen > PLAYER_TIMEOUT) {
            xc_logf("ai: %s 超时 %.0fs，清理", p->callsign, now - p->last_seen);
            ai_remove(p);
            p->active = 0;
            continue;
        }

        /* 机型/涂装变化 → 换模型（先删后建） */
        if (p->state == AI_STATE_ACTIVE || p->state == AI_STATE_PENDING) {
            int changed = 0;
            CatalogMatch m;
            /* 匹配结果缓存：身份与目录版本都没变时复用上次结果。
             * 目录扫描是增量的（版本号随新增/补全推高），扫描中条目
             * 变化会自动触发重匹配；模型库偏好切换（Send:TRAFFICLIB）
             * 同样推高版本。 */
            unsigned long ver = catalog_version();
            if (p->match_ver != ver ||
                _stricmp(p->match_icao, p->icao) != 0 ||
                _stricmp(p->match_airline, p->airline) != 0 ||
                _stricmp(p->match_reg, p->reg) != 0 ||
                _stricmp(p->match_family, p->family) != 0) {
                catalog_match_ex(p->icao, p->airline, p->reg, p->family, &m);
                p->match_cache = m;
                p->match_ver = ver;
                snprintf(p->match_icao, sizeof(p->match_icao), "%s", p->icao);
                snprintf(p->match_airline, sizeof(p->match_airline), "%s", p->airline);
                snprintf(p->match_reg, sizeof(p->match_reg), "%s", p->reg);
                snprintf(p->match_family, sizeof(p->match_family), "%s", p->family);
            } else {
                m = p->match_cache;
            }
            if (m.found &&
                (_stricmp(m.title, p->model_title) != 0 ||
                 _stricmp(m.livery, p->model_livery) != 0)) {
                changed = 1;
            }
            if (changed) {
                /* 防抖：目录还在增量扫描时匹配结果会反复变，模型每变一次就
                 * 删了重建 —— 贴图/LOD 永远加载不完，看起来就是糊的。
                 * 同一玩家两次重建之间至少隔 AI_REBUILD_MIN_GAP 秒。 */
                if (now - p->last_rebuild < AI_REBUILD_MIN_GAP) {
                    /* 记录"想换但先忍着"，下一轮还会检测到，不必额外状态 */
                } else {
                    xc_logf("ai: %s model change \"%s\"/\"%s\" -> \"%s\"/\"%s\"",
                            p->callsign, p->model_title, p->model_livery,
                            m.title, m.livery);
                    ai_remove(p);
                    p->last_rebuild = now;
                    p->create_attempts = 0;
                }
            }
        }

        /* 需要建对象 */
        if (p->state == AI_STATE_IDLE || p->state == AI_STATE_FAILED) {
            if (p->state == AI_STATE_FAILED && now < p->retry_at) {
                /* 退避期内不重试 */
            } else if (!fix_at(p, 0)) {
                /* 还没有位置数据，等一帧再建（否则会先出现在 0,0） */
            } else {
                ai_create(p);
            }
        }

        if (p->state != AI_STATE_ACTIVE) continue;

        /* 存活探针：每 AI_PROBE_INTERVAL 秒一次单次数据请求。
         * 有回包 = 对象还在（players_on_probe_reply 清 pending）；
         * 超时无回包 = 对象已被模拟器回收 → 只重建这一个玩家。 */
        if (p->activated_at > 0.0 &&
            now - p->activated_at > AI_SPAWN_SETTLE) {
            if (p->probe_pending &&
                now - p->probe_sent > AI_PROBE_TIMEOUT) {
                xc_logf("ai: %s 对象 id=%lu 无响应 %.1fs（探针超时），重建",
                        p->callsign, (unsigned long)p->object_id,
                        now - p->probe_sent);
                p->obj_deaths++;
                ai_remove(p);                 /* 先删，别留残影 */
                p->state = AI_STATE_FAILED;
                p->retry_at = now + (p->obj_deaths > 5 ? 15.0 : 2.0);
                p->last_rebuild = now;
                continue;
            }
            if (!p->probe_pending && g_sc.RequestDataOnSimObject &&
                now - p->probe_sent > AI_PROBE_INTERVAL) {
                DWORD req = AI_PROBE_REQ_BASE + (DWORD)(p - g_players);
                HRESULT phr = g_sc.RequestDataOnSimObject(
                    g_sc_handle, req, DEF_AI_POS, p->object_id,
                    SC_PERIOD_ONCE, SC_DATA_REQUEST_FLAG_DEFAULT, 0, 0, 0);
                if (SUCCEEDED(phr)) {
                    p->probe_sent = now;
                    p->probe_pending = 1;
                } else {
                    /* 连请求都发不出去（对象 ID 已失效）→ 直接按超时处理，
                     * 下一轮就走重建；把 sent 往前拨，避免多等一个 2.5s。 */
                    xc_logf("ai: %s 探针请求失败 hr=0x%08lx（对象多半已失效）",
                            p->callsign, (unsigned long)phr);
                    p->probe_pending = 1;
                    p->probe_sent = now - AI_PROBE_TIMEOUT - 0.5;
                }
            }
        }

        interpolate_player(p, now);
        f = fix_at(p, 0);
        if (f && p->cur_alt < 0.0) p->cur_alt = 0.0;   /* 防御：负高度异常 */

        /* 出生沉降：对象分配后先给模型/LOD 一点时间，再开始每帧改写位置，
         * 否则模型还在流式加载就被连续瞬移，LOD 停在粗档（贴图发糊）。 */
        if (p->activated_at > 0.0 && now - p->activated_at < AI_SPAWN_SETTLE)
            continue;

        ai_write_pose(p, now);
        ai_write_parts(p, f, now);
        ai_write_lights(p, now);

        /* 呼号标签：把 ATC ID 写成呼号。MSFS 的内置"机模标签"显示的就是
         * ATC ID —— 用户开启标签（或 MConnect --labels）后即可看到呼号。
         * 只写一次；换模型（ai_remove 清零）后自动重写。 */
        if (!p->atcid_written && p->callsign[0]) {
            if (datadefs_write_ai_atcid(p->object_id, p->callsign) == 0)
                p->atcid_written = 1;
        }

        /* 部件写入诊断（节流 30s，卡断层用：raw → JSON → 动画三层对照） */
        if (p->has_parts && now - p->last_parts_log > 30.0) {
            p->last_parts_log = now;
            xc_logf("anim: %s src=%s gear=%d flaps=%d spoiler=%d "
                    "eng=%d/%d(%s) lights=%u parts_writable=%d lights_ok=%d",
                    p->callsign, p->parts_source[0] ? p->parts_source : "-",
                    p->gear_down, p->flaps_pct, p->spoilers_out,
                    (int)p->engines_on, p->engine_count,
                    p->engine_type[0] ? p->engine_type : "?",
                    p->lights, g_ai_parts_writable, g_ai_light_events_ok);
        }

        /* 地面吸附诊断（节流 10s） */
        if (f && f->on_ground && f->agl > 0.0 && f->agl < 400.0 / 3.280839895 &&
            now - p->last_snap_log > 10.0) {
            p->last_snap_log = now;
            xc_logf("ground-snap %s agl=%.1fm gs=%.0fkt onGround=1",
                    p->callsign, f->agl, f->gs);
        }
    }
    LOCK_LEAVE(g_players_lock);
}

void players_remove_all(void) {
    int i;
    LOCK_ENTER(g_players_lock);
    for (i = 0; i < PLAYER_MAX; i++) {
        if (g_players[i].active || g_players[i].object_id) ai_remove(&g_players[i]);
        g_players[i].active = 0;
    }
    LOCK_LEAVE(g_players_lock);
}

void players_stats(int* active, int* pending, int* loaded_icao_n,
                   char loaded[][8], int cap) {
    int i, a = 0, pd = 0, ln = 0;
    LOCK_ENTER(g_players_lock);
    for (i = 0; i < PLAYER_MAX; i++) {
        Player* p = &g_players[i];
        if (!p->active) continue;
        if (p->state == AI_STATE_ACTIVE) {
            a++;
            if (ln < cap && p->icao[0]) {
                int k, dup = 0;
                for (k = 0; k < ln; k++)
                    if (_stricmp(loaded[k], p->icao) == 0) { dup = 1; break; }
                if (!dup) snprintf(loaded[ln++], 8, "%s", p->icao);
            }
        } else if (p->state == AI_STATE_PENDING) {
            pd++;
        }
    }
    LOCK_LEAVE(g_players_lock);
    if (active) *active = a;
    if (pending) *pending = pd;
    if (loaded_icao_n) *loaded_icao_n = ln;
}

/* ---------------- HTTP roster 快照 JSON ----------------
 *
 * MSFS 的 html_ui（Coherent JS）读不到注入 AI 的 SimVar，呼号标签 overlay
 * （xflysim-labels 覆盖包）只能 fetch 本机 HTTP 拉快照。这里把玩家表当前
 * 渲染位置拼成一行 JSON（数据流见 mconnect.c::serve_http_snapshot）。
 *
 * ⚠️ 历史坑（2026-11）：逗号判断曾写成 `off > 40`（误以为头部不足 40 字节），
 * 而头部实际 64 字节 —— 首个玩家也被前置逗号，快照变成 `["players":[,{…}` 的
 * 非法 JSON，overlay 的 r.json() 抛异常被静默吞掉 → roster 永远是 null →
 * 呼号标签永不显示（只要有玩家在场）。现在改用"已写入元素数 n"判断，
 * 并有 players_test 用 json_parse 锁住合法性。 */
int players_roster_snapshot_json(char* out, int cap, int labels_on,
                                 int* count_out) {
    int off = 0, i, n = 0;

    if (!out || cap < 64) {
        if (count_out) *count_out = 0;
        return 0;
    }

/* out 是指针参数（非数组），不能用 XSTR_APPEND 的 sizeof 形式；
 * 显式传 cap（同 aircraftcaps.c build_fingerprint 的做法）。 */
#define SNAP_APPEND(...)                                                   \
    (off = xstr_cat(off,                                                   \
                    snprintf(out + xstr_safe_off(off, cap),                \
                             xstr_rem(cap, off), __VA_ARGS__),             \
                    cap))

    SNAP_APPEND("{\"type\":\"roster_snapshot\",\"labels_on\":%d,"
                "\"sim\":\"msfs\",\"players\":[",
                labels_on ? 1 : 0);

    LOCK_ENTER(g_players_lock);
    for (i = 0; i < PLAYER_MAX && off < cap - 256; i++) {
        Player* p = &g_players[i];
        const PositionFix* f;
        if (!p->active || !p->have_first_fix || !p->callsign[0]) continue;
        f = fix_at(p, p->fix_count - 1);
        if (n > 0)   /* 非首个元素才补逗号（修复点） */
            SNAP_APPEND(",");
        SNAP_APPEND("{\"callsign\":\"%.23s\",\"icao\":\"%.7s\","
                    "\"lat\":%.7f,\"lon\":%.7f,\"alt\":%.1f,"
                    "\"heading\":%.1f,\"gs\":%.1f}",
                    p->callsign, p->icao,
                    p->cur_lat, p->cur_lon, p->cur_alt,
                    p->cur_heading, f ? f->gs : 0.0);
        n++;
    }
    LOCK_LEAVE(g_players_lock);

    SNAP_APPEND("],\"count\":%d}", n);
#undef SNAP_APPEND

    if (count_out) *count_out = n;
    return off;
}