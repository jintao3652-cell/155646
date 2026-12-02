/* MConnect — 玩家表、位置插值、AI 对象注入与位置驱动。 */
#include "players.h"
#include "catalog.h"
#include "sc.h"
#include "xstr.h"

#include <stdio.h>
#include <string.h>

Player g_players[PLAYER_MAX];

/* 详细日志开关（mconnect.c 定义，--verbose）。 */
extern int g_verbose_flag;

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

/* 探针富定义（DEF_AI_PROBE）能力：1 = 燃烧位/灯光掩码可回读。
 * 必须在 players_on_probe_reply 之前声明（回包解析里用它门控回读比对）。 */
static int g_ai_probe_tried = 0;
static int g_ai_probe_ok = 0;

/* 探针定义 ID：富定义注册成功用 DEF_AI_PROBE（可回读燃烧位/灯光掩码），
 * 否则退回 DEF_AI_POS（仅存活/位置漂移探针）。 */
static DWORD ai_probe_def_id(void) {
    if (!g_ai_probe_tried) {
        g_ai_probe_tried = 1;
        g_ai_probe_ok = (datadefs_register_ai_probe() == 0);
    }
    return g_ai_probe_ok ? DEF_AI_PROBE : DEF_AI_POS;
}

/* HRESULT 可读名。创建失败日志必须能一眼区分"机型不存在"与"桥断了"：
 * 0xc000014b 是 SimConnect 管道断裂（mconnect.c 的断线重连判据），
 * 0x80004005 是对象已失效，二者都跟 title 本身没关系。 */
static const char* ai_hr_name(HRESULT hr) {
    switch ((unsigned long)hr) {
    case 0x00000000u: return "S_OK";
    case 0x80004005u: return "E_FAIL";
    case 0x8007000Eu: return "E_OUTOFMEMORY";
    case 0x80070057u: return "E_INVALIDARG";
    case 0xC000014Bu: return "STATUS_PIPE_BROKEN";
    case 0xC000014Au: return "SIMCONNECT_EXCEPTION";
    default:          return "HRESULT";
    }
}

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

static void snap_to(const PositionFix* f, Player* p);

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

void players_reset_position(Player* p, int keep_latest) {
    PositionFix keep;
    int has_keep = 0;

    if (keep_latest) {
        const PositionFix* f = fix_at(p, 0);
        if (f) { keep = *f; has_keep = 1; }
    }
    p->fix_count = 0;
    p->fix_head = 0;
    p->avg_interval = 0.0;      /* 断线长间隙不能污染渲染延迟 */
    p->last_conv_ts = 0.0;
    p->have_first_fix = 0;
    p->cur_lat = p->cur_lon = p->cur_alt = 0.0;
    p->cur_heading = p->cur_pitch = p->cur_roll = 0.0;
    if (has_keep) {
        p->fixes[0] = keep;
        p->fix_count = 1;
        p->fix_head = 0;
        snap_to(&p->fixes[0], p);
        p->have_first_fix = 1;
    }
}

void push_fix(Player* p, double lat, double lon, double alt_m,
              double heading, double pitch, double roll, double gs,
              double agl_m, int on_ground,
              double vx, double vy, double vz,
              double p_rate, double q_rate, double r_rate,
              int has_vel, double now) {
    const PositionFix* newest = fix_at(p, 0);
    PositionFix* slot;
    int restart = 0;

    /* 重复帧去重（与 XConnect 66bc880 同构）：roster 1s 一推，而对端的
     * 位置可能 5s 才有一个 @（服务器转发节流）。把重复值当新帧会污染
     * avg_interval（≈1s → 渲染延迟缩到 1.5s），插值退化成
     * "零速保持 4s → 1s 滑到新点"，滑行中的模型表现成每 5s 跳一次
     * （2026-12-02 真机 MSFS20 复现；XP 侧 2026-11-25 已同款修复）。 */
    if (newest) {
        const double m_per_deg = 111320.0;
        const double d2r = 3.14159265358979323846 / 180.0;
        const double dlat_m = fabs(lat - newest->lat) * m_per_deg;
        const double dlon_m = fabs(lon - newest->lon) * m_per_deg *
                              fabs(cos(lat * d2r));
        const int same_pos = dlat_m < 0.5 && dlon_m < 0.5 &&
                             fabs(alt_m - newest->alt) < 0.5;
        const int same_att =
            fabs(angle_delta(newest->heading, heading)) < 0.2 &&
            fabs(pitch - newest->pitch) < 0.2 &&
            fabs(roll - newest->roll) < 0.2;
        if (same_pos && same_att) {
            PositionFix* n = &p->fixes[p->fix_head];
            n->gs = gs;
            n->agl = agl_m;
            n->on_ground = on_ground;
            /* 位置没变也要刷新速度：悬停/停机时速度从非零落到 0 正是一次
             * "位置不变但状态变了"的更新，丢掉它就等于让对端一直按旧速度
             * 外推。 */
            if (has_vel) {
                n->vx = vx; n->vy = vy; n->vz = vz;
                n->p_rate = p_rate; n->q_rate = q_rate; n->r_rate = r_rate;
                n->has_vel = 1;
            }
            return;
        }
    }

    if (newest) {
        const double dt = now - newest->ts;
        if (dt > 1e-3) {
            if (p->avg_interval <= 0.0) p->avg_interval = dt;
            else p->avg_interval = 0.9 * p->avg_interval + 0.1 * dt;
        }
        /* FSD 断线 1~30s：roster 保持不变（见 model.py::_on_fsd_socket_down），
         * 但位置流中断。重连后的第一包与断线前的旧帧同处一个 ring：
         *   - 插值会跨断线段取旧帧；
         *   - 长间隙被 EWMA 吃进去 → player_delay 冲到 8s → 渲染点一直追旧帧；
         *   - converge_to(oldest) 目标就是断线前的机场。
         * 因此按"新会话首帧"处理：清 ring、清收敛计时、下一帧直接吸附。
         * 阈值必须随真实帧距自适应并设 10s 下限：去重后真实 @ 间隔在本
         * 服务器实测 5s，旧固定 2s 会把每个新帧都误判成断流复位，且复位
         * 清 avg_interval 后下一帧再复位——永远弹跳。EWMA 提前到复位判定
         * 之前更新，保证复位后首个新帧就能重新播种 avg_interval。 */
        {
            double gap_lim = p->avg_interval * 3.0;
            if (gap_lim < 10.0) gap_lim = 10.0;
            if (dt > gap_lim) {
                xc_logf("ai: %s 位置流中断 %.1fs，复位插值缓冲并吸附到新位置"
                        "（%.4f/%.4f）", p->callsign, dt, lat, lon);
                players_reset_position(p, 0);
                newest = NULL;
                restart = 1;
            }
        }
    }

    if (restart) {
        slot = &p->fixes[0];
        p->fix_count = 1;
        p->fix_head = 0;
    } else if (newest && fabs(now - newest->ts) < 1e-3) {
        slot = &p->fixes[p->fix_head];
    } else {
        p->fix_head = (p->fix_head + 1) % FIX_MAX;
        if (p->fix_count < FIX_MAX) p->fix_count++;
        slot = &p->fixes[p->fix_head];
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
    slot->vx = vx; slot->vy = vy; slot->vz = vz;
    slot->p_rate = p_rate; slot->q_rate = q_rate; slot->r_rate = r_rate;
    slot->has_vel = has_vel;
    slot->ts = now;
}

/* 经度插值走最短弧。跨 ±180° 时直接 lerp 会插出 359.8° 的弧 —— 模型出现在
 * 地球另一侧（太平洋航线必现）。haversine 跳变判据本身是对的，所以这种航段
 * 一定走插值分支，也就一定会绕球。 */
static double lerp_lon(double a, double b, double t) {
    double d = b - a;
    double v;
    while (d > 180.0) d -= 360.0;
    while (d < -180.0) d += 360.0;
    v = a + d * t;
    while (v > 180.0) v -= 360.0;
    while (v < -180.0) v += 360.0;
    return v;
}

/* 速度是否可信（与 XConnect 同阈值） */
static int velocity_plausible(const PositionFix* f) {
    const double v = fabs(f->vx) + fabs(f->vy) + fabs(f->vz);
    const double r = fabs(f->p_rate) + fabs(f->q_rate) + fabs(f->r_rate);
    return v <= 1200.0 && r <= 9.0;
}

/* 角速度外推钳位（度）：与 XConnect 同阈值，理由见那边的注释 ——
 * 对端跑旧客户端时 p/q 是反的，一个真滚转率就能把俯仰推出去十几度。 */
#define RATE_EXTRAP_PITCH_MAX_DEG 6.0
#define RATE_EXTRAP_ROLL_MAX_DEG  10.0

static double clamp_deg(double v, double lim) {
    if (v > lim) return lim;
    if (v < -lim) return -lim;
    return v;
}

/* 用遥测速度向量外推：转弯中两帧连线是弦，速度向量才是切线。 */
static void extrapolate_by_velocity(const PositionFix* f, double ahead, Player* p) {
    const double d2r = 3.14159265358979323846 / 180.0;
    const double coslat = cos(f->lat * d2r);
    double dlon = 0.0;

    if (fabs(coslat) > 1e-6)
        dlon = f->vx * ahead / (M_PER_DEG_LAT * coslat);

    p->cur_lat = f->lat - f->vz * ahead / M_PER_DEG_LAT;
    p->cur_lon = lerp_lon(f->lon, f->lon + dlon, 1.0);
    p->cur_alt = f->on_ground ? f->alt : f->alt + f->vy * ahead;
    p->cur_heading = f->heading + f->r_rate * ahead / d2r;
    p->cur_pitch = f->pitch +
                   clamp_deg(f->q_rate * ahead / d2r, RATE_EXTRAP_PITCH_MAX_DEG);
    p->cur_roll = f->roll +
                  clamp_deg(f->p_rate * ahead / d2r, RATE_EXTRAP_ROLL_MAX_DEG);

    while (p->cur_lon > 180.0) p->cur_lon -= 360.0;
    while (p->cur_lon < -180.0) p->cur_lon += 360.0;
    while (p->cur_heading >= 360.0) p->cur_heading -= 360.0;
    while (p->cur_heading < 0.0) p->cur_heading += 360.0;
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
    p->cur_lon = lerp_lon(a->lon, b->lon, t);
    p->cur_alt = lerp(a->alt, b->alt, t);
    p->cur_heading = lerp_angle(a->heading, b->heading, t);
    p->cur_pitch = lerp(a->pitch, b->pitch, t);
    p->cur_roll = lerp(a->roll, b->roll, t);
}

/* vPilot/xPilot 式误差收敛（vPilot 3.0.7 "Fix rubber banding bug"）：
 * 断流恢复/外推耗尽后，渲染点从当前位置向目标按 τ=AI_CONVERGE_SEC
 * 指数收敛（帧率无关：alpha = 1-exp(-dt/τ)，dt 按 0.25s 限幅防卡顿帧
 * 一步到位），而不是瞬移 —— 瞬移正是"橡皮筋"观感的来源。逐帧调用
 * 直到条件消失（修复点追上缓冲），交接处位置连续无缝。
 * 大跳（>SNAP_DIST_M，重连/重生）仍然瞬移。 */
static void converge_to(Player* p, const PositionFix* target, double now) {
    PositionFix cur;
    double dt, alpha, dist;

    memset(&cur, 0, sizeof(cur));
    cur.lat = p->cur_lat;
    cur.lon = p->cur_lon;
    dist = great_circle_m(&cur, target);
    if (dist > SNAP_DIST_M) {
        snap_to(target, p);           /* 重连/重生：瞬移 */
        p->last_conv_ts = now;
        return;
    }
    if (p->last_conv_ts <= 0.0 || now <= p->last_conv_ts)
        dt = 0.05;                    /* 首步：按一帧计 */
    else {
        dt = now - p->last_conv_ts;
        if (dt > 0.25) dt = 0.25;
    }
    p->last_conv_ts = now;
    alpha = 1.0 - exp(-dt / AI_CONVERGE_SEC);
    p->cur_lat += (target->lat - p->cur_lat) * alpha;
    p->cur_lon = lerp_lon(p->cur_lon, target->lon, alpha);
    p->cur_alt += (target->alt - p->cur_alt) * alpha;
    p->cur_heading = lerp_angle(p->cur_heading, target->heading, alpha);
    p->cur_pitch += (target->pitch - p->cur_pitch) * alpha;
    p->cur_roll += (target->roll - p->cur_roll) * alpha;
}

void interpolate_player(Player* p, double now) {
    const PositionFix* newest;
    const PositionFix* older;
    const PositionFix* oldest;
    const PositionFix* seg_a;
    const PositionFix* seg_b;
    double t_render, seg_dt, t, ahead;
    int i;

    newest = fix_at(p, 0);
    if (!newest) return;

    if (!p->have_first_fix) {
        snap_to(newest, p);
        p->have_first_fix = 1;
        p->last_conv_ts = 0.0;
        return;
    }

    /* 渲染点本身离最新网络包超过 SNAP_DIST_M：重建/重连/瞬移后的第二道
     * 吸附门。只看 older↔newest 不够 —— 若整条 ring 都停在断线前的旧机场，
     * 两帧彼此很近、速度判据也不触发，模型就会被"平滑"着推向旧位置。
     * 这里按大跳直接吸附，不做指数收敛（收敛只用于小误差防橡皮筋）。 */
    {
        PositionFix cur;
        memset(&cur, 0, sizeof(cur));
        cur.lat = p->cur_lat;
        cur.lon = p->cur_lon;
        if (great_circle_m(&cur, newest) > SNAP_DIST_M) {
            snap_to(newest, p);
            p->last_conv_ts = 0.0;
            return;
        }
    }

    older = fix_at(p, 1);
    if (older) {
        const double d = great_circle_m(older, newest);
        const double dt = newest->ts - older->ts;
        if (d > SNAP_DIST_M || (dt >= 0.05 && d / dt > SNAP_SPEED_MPS)) {
            snap_to(newest, p);
            return;
        }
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
        /* 断流恢复：渲染点落后于缓冲 → 向最旧帧收敛而非瞬移 */
        converge_to(p, oldest, now);
        return;
    }

    if (t_render > newest->ts &&
        t_render - newest->ts <= EXTRAP_MAX_SEC) {
        /* 地面低速不外推：包间隙按最后速度直行外推，滑行转弯中正好切出
         * 跑道/滑行道边 —— 实测 CHH7956 脱离跑道时赶上断流，游戏内直行
         * 冲出跑道上草地（站点航迹是正常脱离进机位的）。低速原地保持
         * 肉眼无感，"拐弯拐到草地"明显错误；着陆滑跑 >此值时跑道是直的，
         * 照常外推更自然，不受此限。 */
        if (newest->on_ground && newest->gs < GROUND_EXTRAP_HOLD_KT) {
            snap_to(newest, p);
            return;
        }
        ahead = t_render - newest->ts;
        /* 优先用遥测速度（`^` 携带）：转弯中两帧连线是弦，速度才是切线。 */
        if (newest->has_vel && velocity_plausible(newest)) {
            extrapolate_by_velocity(newest, ahead, p);
            return;
        }
        seg_dt = newest->ts - older->ts;
        if (seg_dt > 1e-6) {
            lerp_fix_to(older, newest, (t_render - older->ts) / seg_dt, p);
            return;
        }
    }

    /* 外推耗尽（断流持续）：向最新帧收敛而非冻结后瞬移 */
    converge_to(p, newest, now);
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
    if (!players_local_pos_usable(g_flight.valid, g_flight.lat_deg,
                                  g_flight.lon_deg, datadefs_frame_age()))
        return 0.0;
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

/* 0,0 / NaN / Inf 不是"在几内亚湾"，而是"还没拿到坐标"。
 * roster 缺 latitude/longitude 时 mconnect.c 的 jnum 会把默认值 0 推下来；
 * SimConnect 的 sane() 也会把 NaN 洗成 0.0。距离门拿它算，本机附近机场的
 * 落地机组会被判成 >40nm：不创建、已建的还被 >42nm 删掉。 */
int players_pos_usable(double lat, double lon) {
    if (!isfinite(lat) || !isfinite(lon)) return 0;
    if (fabs(lat) > 90.0 || fabs(lon) > 180.0) return 0;
    /* 0.01° ≈ 1km，真实机场不会正好压在 (0,0) */
    if (fabs(lat) < 0.01 && fabs(lon) < 0.01) return 0;
    return 1;
}

int players_local_pos_usable(int valid, double lat, double lon, double age) {
    if (!valid) return 0;
    if (age < 0.0 || age > AI_LOCAL_POS_MAX_AGE) return 0;
    return players_pos_usable(lat, lon);
}

/* 返回要写进 AI 的高度（英尺）。ground 场景才钳制。 */
static double players_ground_clamped_alt(const Player* p, const PositionFix* f,
                                         double alt_ft) {
    int have_field = 0;
    double field;
    double target;
    double d;

    if (!f || !f->on_ground) return alt_ft;
    field = local_field_elev_ft(&have_field);
    if (!have_field) return alt_ft;
    if (dist_m_latlon(f->lat, f->lon, g_flight.lat_deg, g_flight.lon_deg) > 12000.0)
        return alt_ft;                      /* 不在同一机场，不猜 */
    if (f->agl >= 0.0 && f->agl < 120.0) return alt_ft;   /* 有 AGL 且合理，信它 */
    /* vPilot 3.3.1/3.4.1 借鉴（static_cg_height + "Use static CG height
     * for ground clamping"）：对端机模 CG 离地高度已知时，钳制目标 =
     * 场面标高 + CG —— 轮子精确落地；否则把 CG 当轮子，起落架埋进
     * 地面一小截（引擎吊舱被地形切掉）。 */
    target = field + (p->has_static_cg ? p->static_cg_height_ft : 0.0);
    d = alt_ft - target;
    if (d > 150.0 || d < -150.0) {
        /* 只在"明显不合理"时纠正；偏差小的照旧，避免人为跳变 */
        return target;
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
    p->pending_since = 0.0;
    p->write_fail_logged = 0;
    p->catalog_miss = 0;
    /* 新对象、新灯光、新部件：所有"已同步"状态作废 */
    p->lights_sent = LIGHTS_UNSYNCED;
    p->lights_refresh_at = 0.0;
    p->parts_sent_valid = 0;
    p->last_engine_write = 0.0;  /* 新对象引擎默认运转，燃烧位必须立刻下发 */
    p->last_conv_ts = 0.0;
    p->eng_rb_drift = 0;
    p->light_rb_drift = 0;
    p->flaps_rb_drift = 0;
    p->spoiler_rb_drift = 0;
    p->atcid_rb_drift = 0;
    p->grace_flushed = 0;
    p->probe_pending = 0;
    /* probe_sent 不能清 0：调度器按 now - probe_sent 判"该发下一针"，
     * 清 0 会让新对象分配后的首针立刻满足超时窗（差值是 uptime 级），
     * 探针还没发出去就先撞"无响应 2.5s"重建。 */
    p->probe_sent = xc_now_sec();
    p->drift_strikes = 0;
    p->drift_ref_valid = 0;
    p->drift_ref_lat = p->drift_ref_lon = 0.0;
    p->drift_rb_lat = p->drift_rb_lon = 0.0;
    p->activated_at = 0.0;
    p->release_sent = 0.0;
    p->released_at = 0.0;
    p->release_hr = E_FAIL;
    /* 注释里承诺"换模型后 ATC ID 自动重写"，旧实现漏了这一行：重建后
     * atcid_written 仍是 1，标签要等 8s 宽限 flush 才出来（断线重连后
     * 5s 内看不到呼号/模型观感）。新对象一律重发。 */
    p->atcid_written = 0;
    p->lib_wait_since = 0.0;
    p->last_write = 0.0;
    /* 重建必须从**最新网络位置**出生：旧实现保留 have_first_fix/cur_*，
     * 新对象在 fix_at(p,0) 出生后同一帧又被 interpolate_player 按滞后
     * 1.5s 的旧插值点覆盖 —— 飞机先出现在正确位置，再被拉回残影点。
     * 只保留一帧最新 fix，旧 ring 全部作废。 */
    players_reset_position(p, 1);
    /* create_attempts 故意不清：它是"连续创建失败"计数，由成功分配
     * 对象时清零。写入失败/探针重建属于暂态，不能借机洗掉退避。 */
}

/* 宽限期起点：控制权移交成功时刻优先；移交一直失败时退回对象分配时刻，
 * 保证 8s 后仍然强制全量重写一次（否则宽限期内丢的部件/呼号永不回来）。 */
static double ai_grace_start(const Player* p) {
    return p->released_at > 0.0 ? p->released_at : p->activated_at;
}

/* 宽限期结束：位置 / 部件 / 灯光 / 引擎 / ATC ID 全量重写一次。
 * 旧实现把这段逻辑塞在 ai_write_parts 里，而 ai_write_parts 在
 * !has_parts（没收到 ACC 的落地机组很常见）时直接 early-return —— 于是
 * 呼号标签与部件永远停在宽限期内被丢弃的第一次写入。 */
static void ai_grace_flush(Player* p, double now) {
    double base = ai_grace_start(p);
    if (p->grace_flushed) return;
    if (base <= 0.0 || now - base < AI_RELEASE_GRACE_SEC) return;
    p->grace_flushed = 1;
    p->parts_sent_valid = 0;
    p->lights_sent = LIGHTS_UNSYNCED;
    p->last_engine_write = 0.0;
    p->atcid_written = 0;
    p->last_write = 0.0;       /* 位置立刻重写，不等 20ms 节流 */
    xc_logf("ai: %s 控制权移交宽限期结束，位置/部件/灯光/引擎/呼号全量重发",
            p->callsign);
}

/* 创建被外部条件挡住：记录原因并限流打日志。条件恢复时 ai_unblock
 * 会清掉退避并立即重试 —— 进港机组常在"本机位置还没好/还在 40nm 外"
 * 时就进了 roster，旧实现只按新玩家评估一次，条件满足后不再重试。 */
static void ai_mark_blocked(Player* p, int reason, double now,
                            const PositionFix* f, int local_ok) {
    const char* why = "?";
    double dist_km = -1.0;
    if (reason == AI_BLOCK_NO_POS) why = "无有效位置";
    else if (reason == AI_BLOCK_RANGE) why = "在 40nm 绘制门外";
    else if (reason == AI_BLOCK_LOCAL_POS) why = "本机位置尚不可用";
    if (f && reason == AI_BLOCK_RANGE && local_ok)
        dist_km = dist_m_latlon(f->lat, f->lon,
                                g_flight.lat_deg, g_flight.lon_deg) / 1000.0;
    if (p->create_blocked != reason ||
        now - p->last_block_log > 10.0) {
        p->last_block_log = now;
        if (dist_km >= 0.0)
            xc_logf("ai: %s 暂不创建：%s（icao=%s airline=%s reg=%s"
                    " state=%d dist=%.1fkm local_ok=%d）",
                    p->callsign, why, p->icao[0] ? p->icao : "-",
                    p->airline[0] ? p->airline : "-",
                    p->reg[0] ? p->reg : "-",
                    (int)p->state, dist_km, local_ok);
        else
            xc_logf("ai: %s 暂不创建：%s（icao=%s airline=%s reg=%s"
                    " state=%d dist=未知 local_ok=%d）",
                    p->callsign, why, p->icao[0] ? p->icao : "-",
                    p->airline[0] ? p->airline : "-",
                    p->reg[0] ? p->reg : "-",
                    (int)p->state, local_ok);
    }
    p->create_blocked = reason;
}

/* 外部条件恢复：清掉上次"被挡"的退避，立即重新创建。
 * 只清 FAILED 的 retry_at，不动 create_attempts / catalog_miss_count 的
 * 统计；匹配失败仍按自己的分级退避走。 */
static void ai_unblock(Player* p, double now) {
    int was = p->create_blocked;
    p->create_blocked = AI_BLOCK_NONE;
    if (!was) return;
    if (p->state == AI_STATE_FAILED) {
        p->state = AI_STATE_IDLE;
        p->retry_at = 0.0;
    }
    xc_logf("ai: %s 创建条件恢复（%s），清除退避立即重试",
            p->callsign,
            was == AI_BLOCK_NO_POS ? "位置已有效" :
            was == AI_BLOCK_RANGE ? "已进入 40nm" : "本机位置已可用");
    (void)now;
}

/* 写入失败（对象被模拟器回收/撞地/超距）：删对象 + 短退避重建。
 * 与"创建失败"退避严格分开：不碰 create_attempts / catalog_miss_count，
 * 否则一次暂态回收就把后面真正的机型问题推进 60s 长退避。 */
static void ai_rebuild_after_write_failure(Player* p, double now, HRESULT hr,
                                           const char* channel) {
    double back;
    if (!p->object_id) return;
    xc_logf("ai: %s %s SetDataOnSimObject 失败 hr=0x%08lx(%s)，对象 %lu 重建"
            "（不消耗创建失败退避，create_attempts=%d）",
            p->callsign, channel, (unsigned long)hr, ai_hr_name(hr),
            (unsigned long)p->object_id, p->create_attempts);
    ai_remove(p);
    p->obj_deaths++;
    p->state = AI_STATE_FAILED;
    /* E_FAIL / 管道断裂 = 对象真死了，2s 后重造；其它（定义不匹配等）
     * 5s 兜底，避免错误定义每帧把对象删了重建。 */
    back = (hr == (HRESULT)0x80004005L || hr == (HRESULT)0xC000014BL)
               ? 2.0 : 5.0;
    if (back < AI_REBUILD_MIN_GAP &&
        now - p->last_rebuild < AI_REBUILD_MIN_GAP)
        back = AI_REBUILD_MIN_GAP;
    p->retry_at = now + back;
    p->last_rebuild = now;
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
    HRESULT hr = E_FAIL, hr_ex1 = E_FAIL, hr_base = E_FAIL;
    DWORD req;
    const PositionFix* f = fix_at(p, 0);

    if (!g_sc_handle) return;

    /* 初始加载门：偏好库（FSLTL/AIG）一条都没扫到时先不创建。
     *
     * 为什么：目录是增量扫描的，启动头几秒只有先扫到的库可用 —— 实测
     * 23:15 会话：偏好已设 FSLTL，但创建时 FSLTL 条目还没扫到，匹配落到
     * AIG（lvl=2 score=78）；9 秒后 FSLTL 条目到达 → model change → 整架
     * 删除重建（翻模 churn，对象还经历了一轮异常风暴）。等首选库首批
     * 条目到达（通常几秒）一次建成正确模型。
     *
     * 上限 15s：真没有该库就按现有目录建（匹配缺失时回退其它库），
     * 避免重现旧问题 —— 在 `catalog_ready()`（全量扫完，40s+）之前
     * 干等，"用户上线一分多钟才看到隔壁机组"。
     * 1s 重查且**不动** catalog_miss 长退避：这是"再等等"，不是"匹配
     * 失败"。 */
    if (g_skip_catalog_wait) {
        /* --parts-probe 窗口只有 12s，等 15s 库扫描会一无所获；
         * 探针用内置 C172 即可。旧实现定义了这个开关却从未在这条门上读，
         * 属于死变量。 */
        p->lib_wait_since = 0.0;
    } else if (catalog_lib() != CAT_LIB_AUTO && !catalog_ready() &&
               catalog_source_count(catalog_lib()) == 0) {
        double now = xc_now_sec();
        if (p->lib_wait_since <= 0.0) {
            p->lib_wait_since = now;
            xc_logf("ai: %s 等待首选库 %s 首批可创建条目（最多 15s，避免先建后翻）",
                    p->callsign, catalog_lib_name(catalog_lib()));
        }
        if (now - p->lib_wait_since < 15.0) {
            p->state = AI_STATE_FAILED;
            p->retry_at = now + 1.0;
            return;
        }
        xc_logf("ai: %s 等待首选库超时 15s，按现有目录创建", p->callsign);
        p->lib_wait_since = 0.0;
    } else {
        p->lib_wait_since = 0.0;
    }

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
        /* 最后一道兜底：即使当前目录/内置表都没命中，也必须给一个可创建的
         * Generic 机型，绝不能"无模型"。优先用内置 ZZZZ（Asobo 通用双发），
         * 再退到字面量。真正创建失败会在下面 CREATE FAILED 行给出 HRESULT，
         * 而不是静默卡在"无模型"。 */
        xc_logf("ai: %s no catalog match icao=%s airline=%s reg=%s"
                " (catalog=%d ready=%d) → 强制 Generic 兜底",
                p->callsign, p->icao[0] ? p->icao : "-",
                p->airline[0] ? p->airline : "-",
                p->reg[0] ? p->reg : "-",
                catalog_count(), catalog_ready());
        catalog_match_ex("ZZZZ", "", "", "", &m);
        if (!m.found || !m.title[0]) {
            memset(&m, 0, sizeof(m));
            snprintf(m.title, sizeof(m.title),
                     "%s", "Generic Airliner Twin Engines Asobo 00");
            m.livery[0] = '\0';
            m.source = CAT_SRC_OTHER;
            m.level = 4;
            m.found = 1;
            m.airline_missing = p->airline[0] ? 1 : 0;
        }
        p->catalog_miss = 1;
        /* 不再 return：Generic 也要尝试创建。catalog_miss 仅作诊断日志
         * 标记，退避由创建失败统一管理。 */
    }
    /* 2020 绝不能拿模块化 title 去调 AICreateNonATCAircraft（必失败）。
     * catalog.c 已经在打分前硬跳过这类条目；这里是第二道防线，防止
     * 偏好库切换/枚举回包竞态把 modular 条目塞回匹配结果。 */
    if (m.modular && !g_sc.supports_modular) {
        xc_logf("ai: %s 模块化 title=\"%s\" 在 MSFS 2020 不可创建，改 Generic 兜底",
                p->callsign, m.title);
        catalog_match_ex("ZZZZ", "", "", "", &m);
        if (!m.found || m.modular || !m.title[0]) {
            memset(&m, 0, sizeof(m));
            snprintf(m.title, sizeof(m.title),
                     "%s", "Generic Airliner Twin Engines Asobo 00");
            m.livery[0] = '\0';
            m.source = CAT_SRC_OTHER;
            m.level = 4;
            m.found = 1;
        }
        p->catalog_miss = 1;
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
            /* vPilot 3.11.3 借鉴（Ross 完整复盘 "gear not being down for
             * arrivals"）：INITPOSITION 的 Airspeed 高于机模上限
             * （FSLTL A320 = 209kt）时，之后 GEAR_DOWN 事件/放轮动作
             * 在 MSFS 2024 上被静默吞掉 —— 空中重建的飞机（巡航地速
             * 400+kt）起落架从此放不下来。vPilot 的修复就是初始
             * Airspeed 改 0；运动由我们 50Hz 的位置/速度写入接管，
             * 这个值只在对象出生的头几百毫秒有物理意义。 */
            pos.Airspeed = 0;
        }
        /* 不论有没有位置帧都强制 0：INITPOSITION 清零后万一字段顺序
         * 变化/上游补了默认速度，高空速会让后续部件写入被静默吞掉。 */
        pos.Airspeed = 0;
        snprintf(p->spawn_tail, sizeof(p->spawn_tail), "%s", tail);
    }

    /* 创建降级链：_EX1(title, livery) → _EX1(title, "") → 基础版。
     * 旧实现只在"有涂装/模块化"时才走 _EX1，2024 上无涂装的 legacy 条目
     * 直接掉到基础版；而某些 2024 机模只有 _EX1 能创建 —— 表现就是
     * "有尾号、有航司、有 ICAO 的落地机组一架空都不出现"。现在只要函数
     * 指针存在就先走 _EX1，失败再按链降级。 */
    req = players_next_request_id();
    p->create_request_id = req;
    p->state = AI_STATE_PENDING;
    p->pending_since = xc_now_sec();
    p->create_blocked = AI_BLOCK_NONE;
    /* create_attempts 不在这里 +1：三次 HR 调用算同一次创建尝试，
     * 只有整条链都失败才是"创建失败"，否则对象回收重建会吃满退避。 */

    if (g_sc.AICreateNonATCAircraft_EX1) {
        hr_ex1 = g_sc.AICreateNonATCAircraft_EX1(
            g_sc_handle, m.title, m.livery[0] ? m.livery : "",
            p->spawn_tail, pos, req);
        hr = hr_ex1;
        xc_logf("ai: %s create EX1 title=\"%s\" livery=\"%s\" tail=\"%s\""
                " req=%lu -> 0x%08lx(%s)",
                p->callsign, m.title, m.livery[0] ? m.livery : "(空)",
                p->spawn_tail, (unsigned long)req, (unsigned long)hr_ex1,
                ai_hr_name(hr_ex1));
        if (FAILED(hr_ex1) && m.livery[0]) {
            /* 涂装名不被接受（枚举与实际包不一致）→ 同 title 空涂装再试 */
            req = players_next_request_id();
            p->create_request_id = req;
            hr_ex1 = g_sc.AICreateNonATCAircraft_EX1(
                g_sc_handle, m.title, "", p->spawn_tail, pos, req);
            hr = hr_ex1;
            xc_logf("ai: %s create EX1 (no livery) title=\"%s\" req=%lu"
                    " -> 0x%08lx(%s)",
                    p->callsign, m.title, (unsigned long)req,
                    (unsigned long)hr_ex1, ai_hr_name(hr_ex1));
        }
    }

    if (FAILED(hr) && !g_sc.AICreateNonATCAircraft) {
        hr_base = E_FAIL;   /* 函数都没解析到：直接走失败日志，不崩 */
    } else if (FAILED(hr)) {
        /* 基础版最后兜底：2020 全走这里；2024 上 legacy 机型也能成功 */
        req = players_next_request_id();
        p->create_request_id = req;
        hr_base = g_sc.AICreateNonATCAircraft(g_sc_handle, m.title,
                                              p->spawn_tail, pos, req);
        hr = hr_base;
        xc_logf("ai: %s create base title=\"%s\" livery=N/A tail=\"%s\""
                " req=%lu -> 0x%08lx(%s)",
                p->callsign, m.title, p->spawn_tail, (unsigned long)req,
                (unsigned long)hr_base, ai_hr_name(hr_base));
    }

    if (FAILED(hr)) {
        /* 一条日志直接定位：用了哪个 title/涂装/尾号、哪一级失败、
         * HRESULT 数值与可读名、当前退避档位。 */
        p->create_attempts++;
        {
            double back = 5.0 * (double)(p->create_attempts < 12
                                         ? p->create_attempts : 12);
            if (back > 60.0) back = 60.0;
            p->retry_at = xc_now_sec() + back;
        }
        xc_logf("ai: %s CREATE FAILED level=%d icao=%s airline=%s reg=%s"
                " title=\"%s\" livery=\"%s\" tail=\"%s\" modular=%d/%d"
                " ex1_hr=0x%08lx(%s) base_hr=0x%08lx(%s)"
                " hr=0x%08lx(%s) attempt=%d backoff=%.0fs",
                p->callsign, m.level, p->icao, p->airline, p->reg,
                m.title, m.livery[0] ? m.livery : "(空)", p->spawn_tail,
                (int)m.modular, (int)g_sc.supports_modular,
                (unsigned long)hr_ex1, ai_hr_name(hr_ex1),
                (unsigned long)hr_base, ai_hr_name(hr_base),
                (unsigned long)hr, ai_hr_name(hr),
                p->create_attempts, p->retry_at - xc_now_sec());
        p->state = AI_STATE_FAILED;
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
        p->pending_since = 0.0;
        p->create_blocked = AI_BLOCK_NONE;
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
        p->probe_sent = now;            /* 同 ai_remove：清 0 会撞假超时 */
        p->drift_strikes = 0;
        p->drift_ref_valid = 0;
        p->drift_ref_lat = p->drift_ref_lon = 0.0;
        p->drift_rb_lat = p->drift_rb_lon = 0.0;
        /* 对象异步分配期间可能又到了新位置包；以分配时刻的最新包为准，
         * 保证首帧写入 = 出生位置 = 当前网络位置（不是旧缓冲）。 */
        players_reset_position(p, 1);
        /* 对象真的建出来了：清零连续创建失败退避。之后写入失败/探针
         * 重建不得再消耗它（那是另一类故障）。 */
        p->create_attempts = 0;
        p->catalog_miss = 0;
        p->catalog_miss_count = 0;
        p->release_sent = 0.0;
        p->released_at = 0.0;
        p->release_hr = E_FAIL;
        /* AI 系统对"空中/移动中创建"的对象保留控制权：不先申请释放，
         * SetDataOnSimObject 全部 S_OK 无效 —— 对象冻结在出生点，机组
         * 飞走后残留（实测 FDX4599 反复冻结、CSN7556 卡在 ZBAA）。
         * 申请控制权移交是 vPilot/xPilot 注入 AI 的标准流程。 */
        if (g_sc.AIReleaseControl) {
            DWORD rel = players_next_request_id();
            HRESULT rhr = g_sc.AIReleaseControl(g_sc_handle, object_id, rel);
            p->release_sent = now;
            p->release_hr = rhr;
            if (SUCCEEDED(rhr)) p->released_at = now;
            xc_logf("ai: %s release control req=%lu -> 0x%08lx(%s)",
                    p->callsign, (unsigned long)rel, (unsigned long)rhr,
                    ai_hr_name(rhr));
        }
        xc_logf("ai: %s object assigned id=%lu (req=%lu) tail=\"%s\" title=\"%s\"",
                p->callsign, (unsigned long)object_id,
                (unsigned long)request_id, p->spawn_tail, p->model_title);
        return;
    }
    if (g_verbose_flag)
        xc_logf("ai: ASSIGNED_OBJECT_ID req=%lu id=%lu 无匹配玩家"
                "（可能已超时清理 / AIReleaseControl 回包）",
                (unsigned long)request_id, (unsigned long)object_id);
}

/* ---------------- 存活探针 ---------------- */

/* 漂移命中达到阈值：删掉冻结对象，退避 2s 后在新位置重造。 */
static void ai_drift_rebuild(Player* p, double rlat, double rlon, double now) {
    p->obj_deaths++;
    xc_logf("ai: %s 写入连续 %d 次未生效，重建对象 id=%lu"
            "（对象卡在 %.3f/%.3f）",
            p->callsign, p->drift_strikes,
            (unsigned long)p->object_id, rlat, rlon);
    ai_remove(p);
    p->state = AI_STATE_FAILED;
    p->retry_at = now + 2.0;
    p->last_rebuild = now;
}

void players_on_probe_reply(DWORD request_id, const void* data, DWORD cbData) {
    int slot;
    if (request_id < AI_PROBE_REQ_BASE) return;
    slot = (int)(request_id - AI_PROBE_REQ_BASE);
    if (slot < 0 || slot >= PLAYER_MAX) return;
    LOCK_ENTER(g_players_lock);
    {
        Player* p = &g_players[slot];
        if (p->active && p->object_id) {
            p->probe_pending = 0;
            p->probe_alive_seen++;
            /* 冻结判据（运动感知）：比"推进量"，不比绝对位置。渲染点自带
             * RENDER_DELAY（1.5~8s）网络滞后，MSFS AI 对象跟随写入流又有
             * 数秒追点滞后 —— 巡航机型回读常态偏差就有 1~3km。旧实现拿
             * 回读绝对位置比固定 1km 阈值，任何巡航机都被误判"写入未
             * 生效"，10s 一轮删建循环（模型 LOD 反复重载、引擎声从头
             * 起播）。追踪中的对象每窗自推进 ≈ 渲染点推进（与滞后大小
             * 无关）；被冻结的对象推进 ≈ 0 而渲染点照跑，偏差每窗扩大
             * 一格。慢速窗（滑行/停机）不做判据也不清零，等快速窗判定。
             * 连续 2 次命中 ≈4s 仍能发现冻结对象。 */
            /* 位置字段在 AiPoseRaw 与 AiProbeRaw 中都在偏移 0。门控只要求
             * 两个 double（16B），不能用 sizeof(AiPoseRaw)=104B —— 富探针
             * AiProbeRaw 只有 84B，旧门让正常路径（DEF_AI_PROBE）的每一帧
             * 回包都进不了漂移检测，被冻结的 AI 永远不重建。 */
            if (cbData >= sizeof(SC_RECV_SIMOBJECT_DATA) - sizeof(DWORD) +
                          2 * sizeof(double)) {
                const double* probe_ll = (const double*)data;
                double rlat = probe_ll[0];
                double rlon = probe_ll[1];
                double now = xc_now_sec();
                int is_nan = !isfinite(rlat) || !isfinite(rlon);
                /* 期望推进 = 上窗回包→现在的渲染点位移；实际推进 = 上窗
                 * 回读→本次回读的位移；嫌疑 = 本次回读离渲染点多远。 */
                double exp_m = 0.0, got_m = 0.0, off_m = 0.0;
                PositionFix a, b;

                memset(&a, 0, sizeof(a));
                memset(&b, 0, sizeof(b));
                if (!is_nan) {
                    if (p->drift_ref_valid) {
                        a.lat = p->drift_ref_lat;
                        a.lon = p->drift_ref_lon;
                        b.lat = p->cur_lat;
                        b.lon = p->cur_lon;
                        exp_m = great_circle_m(&a, &b);
                        a.lat = p->drift_rb_lat;
                        a.lon = p->drift_rb_lon;
                        b.lat = rlat;
                        b.lon = rlon;
                        got_m = great_circle_m(&a, &b);
                    }
                    a.lat = rlat;
                    a.lon = rlon;
                    b.lat = p->cur_lat;
                    b.lon = p->cur_lon;
                    off_m = great_circle_m(&a, &b);
                }
                /* 存本窗基线（NaN 不覆盖回读基线，保留上一窗位置）。
                 * 先存再判：判定路径的 ai_remove 会把基线作废。 */
                p->drift_ref_valid = 1;
                p->drift_ref_lat = p->cur_lat;
                p->drift_ref_lon = p->cur_lon;
                if (!is_nan) {
                    p->drift_rb_lat = rlat;
                    p->drift_rb_lon = rlon;
                }
                /* 位置判据的宽限比部件短：连续 2 次（≈4s）命中即重建，
                 * 避免冻结残影挂满 8s 宽限期。第一帧偶发丢写不会触发
                 * （要连续 2 次），正常移交仍来得及生效。部件/灯光/呼号
                 * 沿用 AI_RELEASE_GRACE_SEC 的完整宽限。 */
                if (now - ai_grace_start(p) < AI_DRIFT_GRACE_SEC) {
                    /* 刚建对象：只建基线，不计数 */
                } else if (is_nan) {
                    /* 回包本身就是 NaN：不能当成"位置吻合"，按一次漂移
                     * 计数，连续 2 次同样重建。 */
                    p->drift_strikes++;
                    if (p->drift_strikes == 1 || p->drift_strikes % 15 == 0)
                        xc_logf("ai: %s 位置回读 NaN（连续 %d 次）",
                                p->callsign, p->drift_strikes);
                    if (p->drift_strikes >= AI_DRIFT_REBUILD_STRIKES)
                        ai_drift_rebuild(p, rlat, rlon, now);
                } else if (exp_m < AI_DRIFT_MIN_ADV_M) {
                    /* 慢速窗：冻结无从谈起，也不当"健康"清零 strikes */
                } else if (off_m > AI_DRIFT_MAX_M &&
                           got_m < AI_DRIFT_MOTION_RATIO * exp_m) {
                    p->drift_strikes++;
                    if (p->drift_strikes == 1 || p->drift_strikes % 15 == 0)
                        xc_logf("ai: %s 对象没跟上：窗内推进 %.0fm/%.0fm，"
                                "偏差 %.0fm（连续 %d 次）",
                                p->callsign, got_m, exp_m, off_m,
                                p->drift_strikes);
                    if (p->drift_strikes >= AI_DRIFT_REBUILD_STRIKES)
                        ai_drift_rebuild(p, rlat, rlon, now);
                } else {
                    p->drift_strikes = 0;
                }
            }
            /* 部件生效性回读（仅富探针 DEF_AI_PROBE）：写下去的引擎/灯状态
             * 到底有没有被 AI 接受。SetDataOnSimObject 的 S_OK 只代表"请求
             * 已排入"，被模拟器无视/盖回时 HRESULT 照样成功 —— 只有读回来
             * 才能发现。漂移 → 清零 last_*_write 触发立刻重写（引擎连续
             * 漂移还会升级 K 事件兜底，见 ai_write_engines）。宽限期内同样
             * 不计数，避免把"控制权还没移交完"当成漂移。 */
            if (g_ai_probe_ok && p->has_parts &&
                cbData >= sizeof(SC_RECV_SIMOBJECT_DATA) - sizeof(DWORD) +
                          sizeof(AiProbeRaw) &&
                xc_now_sec() - ai_grace_start(p) >= AI_RELEASE_GRACE_SEC) {
                const AiProbeRaw* rb = (const AiProbeRaw*)data;
                unsigned actual_eng =
                    (unsigned)((rb->combustion[0] ? 1u : 0u) |
                               (rb->combustion[1] ? 2u : 0u) |
                               (rb->combustion[2] ? 4u : 0u) |
                               (rb->combustion[3] ? 8u : 0u));
                if (actual_eng != (p->engines_on & 0xFu)) {
                    p->eng_rb_drift++;
                    p->last_engine_write = 0.0;   /* 下一帧立刻重写 */
                    if (p->eng_rb_drift == 1 || p->eng_rb_drift % 15 == 0)
                        xc_logf("ai: %s 燃烧位回读 0x%x ≠ 想写 0x%x（累计 %u 次，"
                                "掩码写入疑似被模拟器无视）",
                                p->callsign, actual_eng,
                                p->engines_on & 0xFu, p->eng_rb_drift);
                }
                if (p->lights != datadefs_lights_from_mask(rb->light_mask)) {
                    p->light_rb_drift++;
                    p->last_light_write = 0.0;    /* 下一帧立刻重写 */
                    if (p->light_rb_drift == 1 || p->light_rb_drift % 15 == 0)
                        xc_logf("ai: %s 灯光回读 %08lx ≠ 想写 %u（累计 %u 次，"
                                "掩码写入疑似被模拟器无视）",
                                p->callsign, (unsigned long)rb->light_mask,
                                p->lights, p->light_rb_drift);
                }
                /* 襟翼/扰流板回读：宽限期丢弃 + 模拟器盖回都表现为"回读
                 * 偏离想写值"。漂移即作废一次去重状态 → 下一帧全量重写
                 * （0.5Hz 的漂移驱动重写，远低于 10Hz 同值重灌 —— 不会
                 * 复发 fycyc C919 起落架对每次写入都响应的问题）。 */
                {
                    double want_flaps = p->flaps_pct / 100.0;
                    if (want_flaps < 0.0) want_flaps = 0.0;
                    if (want_flaps > 1.0) want_flaps = 1.0;
                    if (fabs(rb->flaps - want_flaps) > 0.02) {
                        p->flaps_rb_drift++;
                        p->parts_sent_valid = 0;   /* 下一帧全量重写部件 */
                        if (p->flaps_rb_drift == 1 || p->flaps_rb_drift % 15 == 0)
                            xc_logf("ai: %s 襟翼回读 %.2f ≠ 想写 %.2f（累计 %u 次，"
                                    "写入疑似被模拟器丢弃/盖回）",
                                    p->callsign, rb->flaps, want_flaps,
                                    p->flaps_rb_drift);
                    }
                }
                {
                    double want_spoiler = p->spoilers_out ? 1.0 : 0.0;
                    if (fabs(rb->spoilers - want_spoiler) > 0.05) {
                        p->spoiler_rb_drift++;
                        p->parts_sent_valid = 0;
                        if (p->spoiler_rb_drift == 1 || p->spoiler_rb_drift % 15 == 0)
                            xc_logf("ai: %s 扰流板回读 %.2f ≠ 想写 %.2f（累计 %u 次，"
                                    "写入疑似被模拟器丢弃/盖回）",
                                    p->callsign, rb->spoilers, want_spoiler,
                                    p->spoiler_rb_drift);
                    }
                }
                /* ATC ID 回读：呼号标签写入生效性。比较前去掉定长缓冲的
                 * 尾部填充（NUL/空格），只比有效字符。 */
                {
                    char id[24];
                    int n = 0, i;
                    for (i = 0; i < 32 && rb->atc_id[i] && n < 23; ++i) {
                        if (rb->atc_id[i] != ' ') id[n++] = rb->atc_id[i];
                    }
                    id[n] = '\0';
                    if (strcmp(id, p->callsign) != 0) {
                        p->atcid_rb_drift++;
                        p->atcid_written = 0;   /* 下一帧重写呼号 */
                        if (p->atcid_rb_drift == 1 ||
                            p->atcid_rb_drift % 15 == 0)
                            xc_logf("ai: %s 呼号回读 \"%s\" ≠ 想写 \"%s\""
                                    "（累计 %u 次，标签写入疑似被丢弃）",
                                    p->callsign,
                                    id[0] ? id : "(空)", p->callsign,
                                    p->atcid_rb_drift);
                    }
                }
            }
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

        if (ground && f && f->agl >= 0.0 && f->alt > -1000.0) {
            /* 地形用**同一帧**的 alt/agl 相减：cur_alt 是渲染延迟后的插值高度，
             * f->agl 是最新帧的离地高，两者跨帧相减时地形估计每帧都在变
             * （AGL 本身带 ±1~3ft 量化噪声），写下去的高度跟着抖、模拟器再把
             * AI 拉回去 —— 落地/滑行时"一上一下"的主因之一。 */
            double terrain = f->alt - f->agl;
            if (fabs(f->agl) < 400.0 / 3.280839895) {
                /* AGL 在 ±400ft 内才 trusting：超出说明遥测基准不对 */
                alt_m = terrain;
            }
        }

        /* 地面低速（滑行/停机）禁止外推，速度也必须归零：断线重连后
         * 残留的旧地速会让模拟器 AI 按最后速度继续滑行，模型慢慢爬出
         * 机位；只写位置不写（正确的）速度又会被当成瞬移而回弹。 */
        {
            double gs_write = f ? f->gs : 0.0;
            double vel_east = 0.0, vel_up = 0.0, vel_south = 0.0;
            int use_real_vel = 0;
            if (ground && gs_write < GROUND_EXTRAP_HOLD_KT) gs_write = 0.0;
            /* 真实速度（`^` 携带）优先：MSFS 在两次写入之间按 VELOCITY WORLD
             * 积分位置，合成爬升率（地速×sin(pitch)）在平飞/下降时是假速度，
             * 锯齿抽搐的根源。可用性判据：水平模长须与地速一致 —— 客户端的
             * 速度只在 `^` 后 2s 内标记有效，服务器 5s 节流下常是旧值；对端
             * 停住后 gs 掉到 0 而旧向量还在，直接沿用会让模拟器两次写入
             * 之间按旧速度漂移再被拉回，照样抽搐。 */
            if (f && f->has_vel && velocity_plausible(f) &&
                !(ground && gs_write < GROUND_EXTRAP_HOLD_KT)) {
                const double v_horiz = sqrt(f->vx * f->vx + f->vz * f->vz);
                const double gs_ms = gs_write * 0.514444;
                if (fabs(v_horiz - gs_ms) <= gs_ms * 0.5 + 5.0) {
                    vel_east = f->vx;
                    vel_up = f->vy;
                    vel_south = f->vz;
                    use_real_vel = 1;
                }
            }
            datadefs_fill_ai_pose(&pose, p->cur_lat, p->cur_lon,
                                  alt_m * 3.280839895,
                                  p->cur_heading, p->cur_pitch, p->cur_roll,
                                  gs_write, ground,
                                  use_real_vel, vel_east, vel_up, vel_south);
        }
    }

    /* 位姿抖动诊断：MSFS 侧"一抖一抖"只能靠现场日志定位。把两类信号打出来：
     *   - 姿态外推跑飞（cur_* 与最新帧差很大，通常是对端角速度异常或轴接错）；
     *   - 高度逐帧跳变（>8ft/帧，地面吸附与模拟器回拉在互相顶）。
     * 每玩家 5s 最多一条，不影响正常日志。 */
    {
        double d_pitch = f ? fabs(p->cur_pitch - f->pitch) : 0.0;
        double d_roll = f ? fabs(p->cur_roll - f->roll) : 0.0;
        double d_alt = (p->last_alt_written > -1.0e8)
                           ? (pose.altitude - p->last_alt_written) : 0.0;
        if ((d_pitch > 15.0 || d_roll > 30.0 || fabs(d_alt) > 8.0) &&
            now - p->last_pose_log > 5.0) {
            p->last_pose_log = now;
            xc_logf("pose: %s d_pitch=%.1fdeg d_roll=%.1fdeg d_alt=%.1fft "
                    "cur=(%.1f,%.1f,%.1f) fix=(%.1f,%.1f,%.1f) "
                    "vel=(%.0f,%.0f,%.0f)fps ground=%d has_vel=%d",
                    p->callsign, d_pitch, d_roll, d_alt,
                    p->cur_pitch, p->cur_roll, p->cur_alt,
                    f ? f->pitch : 0.0, f ? f->roll : 0.0, f ? f->alt : 0.0,
                    pose.velocity_x, pose.velocity_y, pose.velocity_z,
                    f ? f->on_ground : 0, f ? f->has_vel : 0);
        }
        p->last_alt_written = pose.altitude;
    }

    hr = g_sc.SetDataOnSimObject(g_sc_handle, DEF_AI_POS,
                                 p->object_id, SC_DATA_SET_FLAG_DEFAULT, 1,
                                 (DWORD)sizeof(AiPoseRaw), &pose);
    if (FAILED(hr)) {
        /* SIZE_MISMATCH 最常见（定义与结构体不一致），只记一次以免刷日志 */
        if (!p->write_fail_logged) {
            p->write_fail_logged = 1;
            xc_logf("ai: %s SetDataOnSimObject failed hr=0x%08lx(%s) "
                    "(struct=%d bytes)", p->callsign, (unsigned long)hr,
                    ai_hr_name(hr), (int)sizeof(AiPoseRaw));
        }
        /* 任何同步失败都说明对象已经不可写（撞地/超距/桥断），删掉重建。
         * 旧实现只认 E_FAIL，其它失败码让 ACTIVE 对象每帧照写不误 ——
         * 模型原地消失但探针永远等不到回包。重建不动创建失败退避。 */
        ai_rebuild_after_write_failure(p, now, hr, "position");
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
    int evt_all;
    unsigned sent;

    if (!p->has_parts || !g_sc_handle || !p->object_id) return;

    /* vPilot 2.8.4 借鉴（Ross 原话）："if I send the SimConnect command to
     * set the lights immediately after the aircraft model is created, the
     * command seems to be ignored by MSFS. I have to wait a few seconds
     * before sending the command." —— 模型刚创建的 ~5s 内灯光命令被
     * 静默忽略（灯光回读累计千次漂移的机制）。创建后 5s 内不写灯；
     * 到点先全灭、0.1s 后点亮真实状态（OFF→ON 强制翻转，MSFS 需要一次
     * 状态变化才登记），之后周期重申。 */
    if (p->activated_at > 0.0 &&
        now - p->activated_at < AI_LIGHTS_READY_SEC) return;

    /* Phase B：全灭刷新。lights_sent==UNSYNCED 表示从未写成功过
     * （新对象或 grace_flushed 作废后）—— 全灭后 0.1s 进入 Phase C。 */
    if (p->lights_sent == LIGHTS_UNSYNCED && p->lights_refresh_at <= 0.0) {
        ai_light_events_init();
        if (g_ai_light_events_ok && g_sc.TransmitClientEvent) {
            for (i = 0; i < 6; ++i) {
                HRESULT hr = g_sc.TransmitClientEvent(
                    g_sc_handle, p->object_id, kAiLightOn[i] + 1u, 0,
                    SC_GROUP_PRIORITY_HIGHEST,
                    SC_EVENT_FLAG_GROUPID_IS_PRIORITY);
                if (FAILED(hr)) {
                    g_ai_light_events_ok = 0;
                    xc_logf("ai: light event failed hr=0x%08lx on %s "
                            "(lights disabled)", (unsigned long)hr,
                            p->callsign);
                    break;
                }
            }
        }
        p->lights_refresh_at = now + 0.1;   /* 0.1s 后点亮真实状态 */
        return;
    }
    /* Phase C：全灭刷新后的点亮（无视重申节流，evt_all 全量发） */
    if (p->lights_refresh_at > 0.0) {
        if (now < p->lights_refresh_at) return;
        p->lights_refresh_at = 0.0;
        need_all = 1;
        evt_all = 1;
        sent = 0u;
    } else {
        need_all = (p->lights_sent == LIGHTS_UNSYNCED);
        if (!need_all) {
            if (p->lights == p->lights_sent &&
                now - p->last_light_write < AI_LIGHT_REASSERT) return;
            if (now - p->last_light_write < 0.2) return;   /* 同帧内不重复刷 */
        }
        sent = need_all ? 0u : p->lights_sent;
        /* 事件通道每次都全量重申（6 个事件 / 2s，成本可忽略）。
         * 原逻辑只在"掩码通道不可用 / 探针抓到漂移"时才全量发 —— 而探针
         * 在对象刚建、机模不吃 LIGHT ON STATES、或回读定义没注册成功时
         * 根本抓不到漂移，于是 MSFS 自己按昼夜点灯、我们以为已经在管，
         * 用户看到的就是"灯光还是不对"。事件是唯一确定能落到 AI 对象上的
         * 通道，不该让它依赖漂移检测这个间接证据。 */
        evt_all = 1;
    }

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

    /* 通道 B：逐灯事件（掩码不可用 / 回读证明掩码被无视时的权威通道） */
    ai_light_events_init();
    if (g_ai_light_events_ok && g_sc.TransmitClientEvent) {
        for (i = 0; i < 6; ++i) {
            unsigned bit = 1u << i;
            if (!evt_all && (p->lights & bit) == (sent & bit)) continue;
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
    if (evt_all && g_ai_light_mask_ok) {
        /* 首次降级到事件全量时提示一次，便于确认哪个机模的掩码失效 */
        if (p->light_rb_drift == AI_LIGHT_EVT_DRIFT)
            xc_logf("ai: %s 灯光掩码回读持续漂移，事件通道改为全量重申",
                    p->callsign);
    }
    p->lights_sent = p->lights;
    p->last_light_write = now;
}

/* 引擎燃烧位通道能力 */
static int g_ai_engine_ok = 0;
static int g_ai_engine_tried = 0;
/* ENGINE_AUTO_SHUTDOWN/START K 事件兜底（掩码通道被模拟器无视时用） */
#define CEV_AI_ENGINE_AUTO_OFF 320   /* 320/321：与灯光 300..311、control.h 201..220 错开 */
#define CEV_AI_ENGINE_AUTO_ON  321
static int g_ai_engine_evt_ok = 0;
static int g_ai_engine_evt_tried = 0;

static void ai_engine_events_init(void) {
    HRESULT hr;
    if (g_ai_engine_evt_tried) return;
    g_ai_engine_evt_tried = 1;
    if (!g_sc_handle || !g_sc.MapClientEventToSimEvent) return;
    hr = g_sc.MapClientEventToSimEvent(g_sc_handle, CEV_AI_ENGINE_AUTO_OFF,
                                       "ENGINE_AUTO_SHUTDOWN");
    hr |= g_sc.MapClientEventToSimEvent(g_sc_handle, CEV_AI_ENGINE_AUTO_ON,
                                        "ENGINE_AUTO_START");
    if (FAILED(hr)) {
        xc_logf("ai: ENGINE AUTO 事件映射失败 hr=0x%08lx（引擎事件兜底禁用）",
                (unsigned long)hr);
        return;
    }
    g_ai_engine_evt_ok = 1;
}

/* 引擎燃烧位下发（从 ai_write_parts 拆出独立通道）。
 *
 * 三条经验：
 *   1) AICreate 的 AI 引擎默认运转，只写油门杆不会熄火 → 写 COMBUSTION；
 *   2) 只在网络值变化时写一次不够：模拟器 AI 系统会把状态盖回"默认运转"
 *      （与 AI 自动点灯同一类问题，AI_LIGHT_REASSERT 即为此而生），必须
 *      按 AI_ENGINE_REASSERT 周期重申；探针回读漂移时 last_engine_write
 *      被清零 → 下一帧立刻重写；
 *   3) HRESULT S_OK 不代表生效（SetDataOnSimObject 只确认"请求已排入"）：
 *      回读连续漂移 ≥ AI_ENGINE_EVT_DRIFT 或掩码通道不可用时，全关/全开
 *      两个边界态改发 ENGINE_AUTO_SHUTDOWN/START K 事件兜底。 */
static void ai_write_engines(Player* p, double now) {
    int engine_changed;
    int due;

    if (!p->has_parts || !g_sc_handle || !p->object_id) return;

    engine_changed = (!p->parts_sent_valid ||
                      p->parts_sent_engines != p->engines_on ||
                      p->parts_sent_count != p->engine_count);
    due = (engine_changed || p->last_engine_write <= 0.0 ||
           now - p->last_engine_write >= AI_ENGINE_REASSERT);
    if (!due || now - p->last_engine_write < 0.2) return;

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
    /* vPilot 3.12.0 / swift 0.16.0 的转速百分比在 ai_write_parts 里按发
     * 推导成油门杆位（datadefs_fill_ai_parts，swift 已验证"AI 不能直写
     * 转速"），燃烧位开关仍走本函数的独立通道。 */
    if ((!g_ai_engine_ok || p->eng_rb_drift >= AI_ENGINE_EVT_DRIFT) &&
        g_sc.TransmitClientEvent) {
        ai_engine_events_init();
        if (g_ai_engine_evt_ok) {
            DWORD evt = 0;
            if (p->engines_on == 0)
                evt = CEV_AI_ENGINE_AUTO_OFF;
            else if (p->engine_count > 0 &&
                     p->engines_on == ((1u << p->engine_count) - 1u))
                evt = CEV_AI_ENGINE_AUTO_ON;
            if (evt) {
                HRESULT ehr = g_sc.TransmitClientEvent(
                    g_sc_handle, p->object_id, evt, 0,
                    SC_GROUP_PRIORITY_HIGHEST,
                    SC_EVENT_FLAG_GROUPID_IS_PRIORITY);
                if (FAILED(ehr)) {
                    g_ai_engine_evt_ok = 0;
                    xc_logf("ai: ENGINE AUTO 事件失败 hr=0x%08lx "
                            "（引擎事件兜底禁用）", (unsigned long)ehr);
                }
            }
        }
    }
    p->last_engine_write = now;
}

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
    if (!g_sc.SetDataOnSimObject) return;

    /* 宽限期全量重发统一由 ai_grace_flush 完成（update_players 里对
     * 所有 ACTIVE 对象调用，包括 has_parts=0 的落地机组）。这里再调一次
     * 是无害的 no-op，保证任何其它调用路径也不会漏掉。 */
    ai_grace_flush(p, now);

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
    /* 部件结构通道（起落架/襟翼/扰流板/油门杆）：只在值真的变了才写
     * （与本函数头的契约一致）。旧条件 `if (!changed && 距上次 <10Hz)
     * return` 让未变化的部件也被 10Hz 重写：默认机重写同值无副作用，但
     * fycyc C919 这类自定义机模的起落架系统对每次 GEAR HANDLE 写入都会
     * 响应 —— 同值 10Hz 重灌就是"起落架动画一直循环"的根因。
     *
     * ⚠️ 此通道失败只禁用本通道（g_ai_parts_writable=0）。旧实现
     * `if (!g_ai_parts_writable) return` 在函数顶 early-return，会把后面的
     * 引擎燃烧位一起带走：某架机模导致一次写入失败后，**所有**飞机的
     * 引擎开关静默失效 —— 正是"对端熄火、本机引擎照转"的一条根因。 */
    if (changed && g_ai_parts_writable) {
        datadefs_fill_ai_parts(&raw, gear, p->flaps_pct, p->spoilers_out,
                               p->engines_on, p->engine_count, throttle_in,
                               p->rpm_known, p->eng_rpm);
        hr = g_sc.SetDataOnSimObject(g_sc_handle, DEF_AI_PARTS,
                                     p->object_id, SC_DATA_SET_FLAG_DEFAULT, 1,
                                     (DWORD)sizeof(AiPartsRaw), &raw);
        g_ai_parts_write_tried = 1;
        if (SUCCEEDED(hr)) g_ai_parts_write_ok = 1;
        if (FAILED(hr)) {
            g_ai_parts_writable = 0;
            xc_logf("ai: parts SetDataOnSimObject failed hr=0x%08lx(%s) on %s "
                    "(parts disabled, struct=%d)",
                    (unsigned long)hr, ai_hr_name(hr), p->callsign,
                    (int)sizeof(AiPartsRaw));
            /* 对象已失效时禁用通道救不了模型：必须删了重建。 */
            if (hr == (HRESULT)0x80004005L || hr == (HRESULT)0xC000014BL) {
                ai_rebuild_after_write_failure(p, now, hr, "parts");
                return;
            }
        }
    }

    /* 引擎燃烧位是独立定义/独立通道（见 ai_write_engines 注释）：
     * 周期重申 + K 事件兜底，不随部件结构通道的生死起落。 */
    ai_write_engines(p, now);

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
    g_ai_engine_evt_tried = 0;
    g_ai_engine_evt_ok = 0;
    g_ai_probe_tried = 0;
    g_ai_probe_ok = 0;
}
/* ---------------- 主更新循环 ---------------- */

void update_players(double now) {
    int i;
    /* 本机位置在整帧内不变，距离门只算一次。
     * 断线后 g_flight 停在最后一帧（常见 (0,0)），此时若照旧设门，
     * 同机场的落地机组会全被判超距：不建 + 已建被删。 */
    int local_ok = players_local_pos_usable(
        g_flight.valid, g_flight.lat_deg, g_flight.lon_deg,
        datadefs_frame_age());
    static double g_local_gate_log = 0.0;
    LOCK_ENTER(g_players_lock);

    if (!local_ok && g_flight.valid && now - g_local_gate_log > 60.0) {
        g_local_gate_log = now;
        xc_logf("ai: 本机位置无效/过期（lat=%.5f lon=%.5f age=%.1fs），"
                "暂不启用 40nm 距离门", g_flight.lat_deg, g_flight.lon_deg,
                datadefs_frame_age());
    }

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

        /* 创建请求发出后迟迟没有 ASSIGNED_OBJECT_ID：模拟器把请求吞了
         * （title 无效/管道半断/对象上限）。旧实现永远停在 PENDING，
         * 既不重试也不清对象，机组就一直"没有模型"直到 FSD 重连。 */
        if (p->state == AI_STATE_PENDING && !p->object_id &&
            p->pending_since > 0.0 &&
            now - p->pending_since > AI_PENDING_TIMEOUT_SEC) {
            xc_logf("ai: %s 创建超时 %.1fs 未分配对象（req=%lu），重建"
                    "（icao=%s title=\"%s\"）",
                    p->callsign, now - p->pending_since,
                    (unsigned long)p->create_request_id,
                    p->icao[0] ? p->icao : "-", p->model_title);
            p->create_attempts++;
            ai_remove(p);
            p->state = AI_STATE_FAILED;
            p->retry_at = now + 1.0;
            p->last_rebuild = now;
            continue;
        }

        /* 显示范围门（借鉴 vPilot 默认 40nm 绘制距离，见 AI_DRAW_DIST_M）：
         * 本机位置可用时，已建/待建对象超出移除阈值（42nm，含滞回）→
         * 移除（回范围内自动重建，机型匹配缓存保留）；范围外玩家照常
         * 跟踪 roster，只是不建/不画。本机数据无效时不设门（桥刚连上
         * 还没有本机位置时照常渲染，与旧行为一致）。 */
        f = fix_at(p, 0);
        {
            int pos_ok = (f && players_pos_usable(f->lat, f->lon));
            double dist = -1.0;
            if (pos_ok && local_ok)
                dist = dist_m_latlon(f->lat, f->lon,
                                     g_flight.lat_deg, g_flight.lon_deg);
            if (local_ok && pos_ok &&
                (p->state == AI_STATE_ACTIVE || p->state == AI_STATE_PENDING) &&
                dist > AI_DRAW_REMOVE_M) {
                xc_logf("ai: %s 超出绘制距离 %.0fkm（>42nm），移除 AI"
                        "（回范围内自动重建）", p->callsign, dist / 1000.0);
                ai_remove(p);
            }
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

        /* 需要建对象：先判断"外部条件"是否放行。
         * 旧实现只是静默等到条件满足；如果之前在门外/无位置时已经因为
         * 其它原因进入 FAILED 长退避，条件恢复也不会清退避 —— 进港机组
         * 要等完 30s 才可能出模型。现在 block reason 变化时立即清退避。 */
        if (p->state == AI_STATE_IDLE || p->state == AI_STATE_FAILED) {
            int block = AI_BLOCK_NONE;
            double dist = -1.0;
            if (!f || !players_pos_usable(f->lat, f->lon)) {
                block = AI_BLOCK_NO_POS;
            } else if (local_ok) {
                dist = dist_m_latlon(f->lat, f->lon,
                                     g_flight.lat_deg, g_flight.lon_deg);
                if (dist > AI_DRAW_DIST_M) block = AI_BLOCK_RANGE;
            }
            if (block != AI_BLOCK_NONE) {
                ai_mark_blocked(p, block, now, f, local_ok);
            } else {
                ai_unblock(p, now);
                if (p->state == AI_STATE_FAILED && now < p->retry_at) {
                    /* 机型匹配等自身退避：等它到期；外部条件恢复不清它 */
                } else {
                    ai_create(p);
                }
            }
            (void)dist;
        }

        if (p->state != AI_STATE_ACTIVE) continue;

        /* AIReleaseControl 失败重试：不移交控制权时写入会 S_OK 但无效，
         * 对象冻结在出生点 —— 用户看到的就是"落地机组不显示/位置不对"。
         * 旧实现只发一次且不看 HRESULT。 */
        if (g_sc.AIReleaseControl && p->object_id &&
            FAILED(p->release_hr) && p->release_sent > 0.0 &&
            now - p->release_sent >= 1.0) {
            DWORD rel = players_next_request_id();
            HRESULT rhr = g_sc.AIReleaseControl(g_sc_handle, p->object_id, rel);
            p->release_sent = now;
            p->release_hr = rhr;
            if (SUCCEEDED(rhr)) {
                p->released_at = now;
                xc_logf("ai: %s release control retry req=%lu -> S_OK",
                        p->callsign, (unsigned long)rel);
            } else if (g_verbose_flag) {
                xc_logf("ai: %s release control retry req=%lu -> 0x%08lx(%s)",
                        p->callsign, (unsigned long)rel, (unsigned long)rhr,
                        ai_hr_name(rhr));
            }
        }

        /* 存活探针：每 AI_PROBE_INTERVAL 秒一次单次数据请求。
         * 有回包 = 对象还在（players_on_probe_reply 清 pending）；
         * 超时无回包 = 对象已被模拟器回收 → 只重建这一个玩家。
         * 例外：飞行数据帧整体停滞（模拟器卡顿/加载/暂停/管道将断）时
         * 探针发出去也回不来 —— 这是全局问题不是对象死了，静默挂起，
         * 等帧恢复后重发。否则每次数据停滞都会把整个 roster 的 AI
         * 逐个"超时重建"一遍，随后重连又清场再来一轮（双重全量churn）。 */
        if (p->activated_at > 0.0 &&
            now - p->activated_at > AI_SPAWN_SETTLE) {
            double fage = datadefs_frame_age();
            if (fage >= 0.0 && fage > AI_PROBE_TIMEOUT) {
                p->probe_pending = 0;
                p->probe_sent = now;
            } else if (p->probe_pending &&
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
            } else if (!p->probe_pending && g_sc.RequestDataOnSimObject &&
                       now - p->probe_sent > AI_PROBE_INTERVAL) {
                DWORD req = AI_PROBE_REQ_BASE + (DWORD)(p - g_players);
                HRESULT phr = g_sc.RequestDataOnSimObject(
                    g_sc_handle, req, ai_probe_def_id(), p->object_id,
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

        /* 宽限期结束：无条件全量重写（含 has_parts=0 的玩家）。
         * 必须在位置/部件/ATC ID 写入之前，这样同一帧就能补齐。 */
        ai_grace_flush(p, now);
        /* 位置/速度必须在对象分配的**首帧**就开始 50Hz 写入：AIReleaseControl
         * 宽限期不跳过；出生沉降只推迟部件/灯光/标签（它们对 LOD 流式
         * 加载敏感），位置交给模拟器 AI 自己跑 0.6s 就会出现"重连后先
         * 出现在旧位置、再被拉回来"的观感。 */
        ai_write_pose(p, now);
        if (p->activated_at > 0.0 && now - p->activated_at < AI_SPAWN_SETTLE)
            continue;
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