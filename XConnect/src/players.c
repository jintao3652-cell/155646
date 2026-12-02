/* XConnect — 玩家表与位置时间插值平滑。 */
#include "players.h"

#include "XPLMDataAccess.h"   /* XPLMFindDataRef / XPLMGetDataf */

Player g_players[PLAYER_MAX];

/* ---------------- 平滑插值助手 ---------------- */

/* 角度归一化到 (-180, 180]，用于航向取最短弧插值（等价 Swift 的
 * interpolatorlinearpbh.cpp 中 deltaDeg 的 ±360 修正）。 */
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

/* 经度插值：必须在 [-180,180] 上走最短弧。
 *
 * 旧实现直接 lerp(a->lon, b->lon)，跨 180° 经线（如 179.9 → -179.9）会插出
 * 一条 359.8° 的弧 —— 模型在地球另一侧，5 秒内横穿太平洋再被拉回。
 * great_circle_m() 用的是 haversine，跳变判定本身是对的（不会误吸附），
 * 所以这种航段一定走插值分支，也就一定会看到绕球。
 *
 * swift 用归一化向量空间的样条天然免疫；我们保持线性插值，但把经度差先
 * 归一化到 (-180,180] —— 等价效果，两行代码。 */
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

/* 速度向量 → (dlat, dlon, dalt) 的每秒变化量。
 * X-Plane 轴系：x=+东, y=+上, z=+南。纬度北增 → dlat = -vz；经度东增 → dlon = +vx。
 * 这个换算必须和上行 `^` 包的约定一致，否则对端推算方向会反。 */
#define M_PER_DEG_LAT 111320.0

/* 大圆距离（米），Haversine。用于判定网络跳变。 */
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

/* 取第 i 帧（0 = 最新）；返回 NULL 表示越界。 */
const PositionFix* fix_at(const Player* p, int i) {
    if (i < 0 || i >= p->fix_count) return NULL;
    return &p->fixes[(p->fix_head - i + FIX_MAX * 2) % FIX_MAX];
}

/* 追加一帧到环形缓冲（网络线程，持有 g_players_lock）。
 * 同时间戳的帧直接覆盖（Swift push_frontKeepLatestAdjustedFirst 的行为），
 * 同时以 EWMA 更新帧到达平均间隔（供自适应渲染滞后使用）。 */
void push_fix(Player* p, double lat, double lon, double alt_m,
              double heading, double pitch, double roll, double gs,
              double agl_m, int on_ground,
              double vx, double vy, double vz,
              double p_rate, double q_rate, double r_rate,
              int has_vel, double now) {
    const PositionFix* newest = fix_at(p, 0);
    PositionFix* slot;

    if (newest) {
        /* 位置/姿态未变：只就地刷新动画/地面字段，不新增“零速”帧。
         * roster 现在 1s 一推，而对方位置可能 5s 才有一个 @；若把重复值
         * 当成新帧，插值会变成“零速→跳变→零速”，滑行时就是一顿一顿。 */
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
             * "位置不变但状态变了"的更新，丢掉它就等于让对端一直按旧速度外推。 */
            if (has_vel) {
                n->vx = vx; n->vy = vy; n->vz = vz;
                n->p_rate = p_rate; n->q_rate = q_rate; n->r_rate = r_rate;
                n->has_vel = 1;
            }
            return;
        }
    }

    if (newest && fabs(now - newest->ts) < 1e-3) {
        slot = &p->fixes[p->fix_head];   /* 同刻：就地更新最新帧 */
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
    slot->vx = vx; slot->vy = vy; slot->vz = vz;
    slot->p_rate = p_rate; slot->q_rate = q_rate; slot->r_rate = r_rate;
    slot->has_vel = has_vel;
    slot->ts = now;
}

/* 自适应渲染滞后：间隔 + 余量（≥ RENDER_DELAY），快速更新用 1.5s。
 * 等价 Swift 的 c_positionTimeOffsetMsec（6000ms）/ c_interimPositionTimeOffsetMsec（1500ms）。 */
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

/* 将渲染位置直接对齐到某帧（首次定位、网络跳变、失联超时停住时使用）。 */
static void snap_to(const PositionFix* f, Player* p) {
    p->cur_lat = f->lat;
    p->cur_lon = f->lon;
    p->cur_alt = f->alt;
    p->cur_heading = f->heading;
    p->cur_pitch = f->pitch;
    p->cur_roll = f->roll;
}

/* 由 a→b 按时间分数 t 插值渲染位置；t 允许 >1（外推）。 */
static void lerp_fix_to(const PositionFix* a, const PositionFix* b,
                        double t, Player* p) {
    p->cur_lat = lerp(a->lat, b->lat, t);
    p->cur_lon = lerp_lon(a->lon, b->lon, t);   /* 跨 ±180° 走最短弧 */
    p->cur_alt = lerp(a->alt, b->alt, t);
    p->cur_heading = lerp_angle(a->heading, b->heading, t);
    p->cur_pitch = lerp(a->pitch, b->pitch, t);
    p->cur_roll = lerp(a->roll, b->roll, t);
}

/* vPilot/xPilot 式误差收敛（vPilot 3.0.7 "Fix rubber banding bug"）：
 * 断流恢复/外推耗尽后，渲染点从当前位置向目标按 τ=AI_CONVERGE_SEC
 * 指数收敛（帧率无关：alpha = 1-exp(-dt/τ)，dt 按 0.25s 限幅防卡顿帧
 * 一步到位），而不是瞬移。大跳（>SNAP_DIST_M，重连/重生）仍瞬移。 */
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

/* 速度是否可信：起飞/降落数据、遥测脏值不参与外推。
 * 上限取 400 m/s（≈ 780 kt，协和级余量）与 3 rad/s（≈ 172°/s）。 */
static int velocity_plausible(const PositionFix* f) {
    const double v = fabs(f->vx) + fabs(f->vy) + fabs(f->vz);
    const double r = fabs(f->p_rate) + fabs(f->q_rate) + fabs(f->r_rate);
    return v <= 400.0 * 3.0 && r <= 9.0;
}

/* 用遥测速度向量外推（swift / xPilot 的做法）。
 *
 * 相比"沿最近两帧位移方向匀速外推"，它不把弦当切线：转弯中两帧连线的方向
 * 系统性偏向内侧，速度向量才是真实切线。角速度同理，姿态也能推进。
 *
 * X-Plane 轴系：x=+东, y=+上, z=+南 → dlat = -vz·dt，dlon = +vx·dt。 */
/* 角速度外推钳位（度）：
 * 对端若仍跑旧版客户端，p/q 两个角速度是**反的**（历史 bug：`^` 的
 * pitchRate 被填了滚转率、bankRate 填了俯仰率）。滚转率 0.3 rad/s 外推
 * 1s 就是 17° 假俯仰 —— 机头一秒钟上下点几次，正是"整机一抖一抖"。
 * 客户端修好后这里是兜底：坏数据顶多让姿态变钝，不会抽。 */
#define RATE_EXTRAP_PITCH_MAX_DEG 6.0
#define RATE_EXTRAP_ROLL_MAX_DEG  10.0

static double clamp_deg(double v, double lim) {
    if (v > lim) return lim;
    if (v < -lim) return -lim;
    return v;
}

static void extrapolate_by_velocity(const PositionFix* f, double ahead, Player* p) {
    const double d2r = 3.14159265358979323846 / 180.0;
    const double coslat = cos(f->lat * d2r);
    double dlon = 0.0;

    if (fabs(coslat) > 1e-6)
        dlon = f->vx * ahead / (M_PER_DEG_LAT * coslat);

    p->cur_lat = f->lat - f->vz * ahead / M_PER_DEG_LAT;
    p->cur_lon = lerp_lon(f->lon, f->lon + dlon, 1.0);
    /* 在地面时不按垂直速度推算高度：轮挡/滑行时 vy 是噪声，推出去就是"陷地/悬空" */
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

/* 核心：按时间轴计算当前渲染位置。
 *
 * 1) 首帧直接定位，避免从 (0,0) 平滑飞过来；
 * 2) 新旧帧距离超阈值判定为网络跳变/重生 → 直接吸附；
 * 3) 渲染时刻 t = now - delay 落在历史窗口内 → 找包夹 t 的相邻两帧做
 *    线性插值（Swift 的 Spline/Linear 段内插值思想；本插件为 C，采用
 *    线性，航向走最短弧）。delay 自适应 ≥ 帧到达间隔（详见 player_delay），
 *    保证 t 总是在最后两帧之间，从而**永不外推、永不回跳**；
 * 4) 例外一：t 早于历史最旧帧（刚出现/启动期）→ 停在最旧帧，等 t 进入
 *    窗口再动，防止瞬移回跳；
 * 5) 例外二：t 越过最新帧（下一帧迟到）→ 沿最近两帧匀速外推，最多
 *    EXTRAP_MAX_SEC；数据停滞则停在最新帧（Swift 失联后的行为）。
 *
 * 全程基于绝对时间戳，与主循环帧率无关。
 */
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
    if (older) {
        const double d = great_circle_m(older, newest);
        const double dt = newest->ts - older->ts;
        /* 跳变判据：纯距离阈值 + 物理速度阈值。
         * 只按距离（原 60 km）会把"换机场/重载机模前移动 59 km"当成正常位移
         * 一路插值过去；只按速度又会在两帧间隔极小时误判，所以 dt 太小不做
         * 速度判定。 */
        if (d > SNAP_DIST_M || (dt >= 0.05 && d / dt > SNAP_SPEED_MPS)) {
            snap_to(newest, p);   /* 网络跳变/重生：不做长距离滑行 */
            return;
        }
    }
    if (!older) {
        snap_to(newest, p);
        return;
    }

    /* 渲染时刻（滞后于真实时间：滞后 ≥ 帧到达间隔 ⇒ 总落在已知两帧之间） */
    t_render = now - player_delay(p);

    /* 3) 在历史中找包夹 t_render 的相邻两帧（fixes 最新在前 → 时间递增） */
    for (i = 0; i + 1 < p->fix_count; i++) {
        seg_b = fix_at(p, i);       /* 较晚 */
        seg_a = fix_at(p, i + 1);   /* 较早 */
        seg_dt = seg_b->ts - seg_a->ts;
        if (seg_dt <= 1e-6) continue;
        if (t_render >= seg_a->ts && t_render <= seg_b->ts) {
            t = (t_render - seg_a->ts) / seg_dt;
            lerp_fix_to(seg_a, seg_b, t, p);
            return;
        }
    }

    /* 4) t_render 早于最旧帧：断流恢复 → 向最旧帧收敛而非瞬移
     *    （不向过去外推，避免倒跳） */
    oldest = fix_at(p, p->fix_count - 1);
    if (oldest && t_render < oldest->ts) {
        converge_to(p, oldest, now);
        return;
    }

    /* 5) t_render 越过最新帧（下一帧迟到）：短时外推，超过 EXTRAP_MAX_SEC
     *    视为数据停滞 → 停在最新帧。
     *
     *    优先用遥测速度向量（`^` 携带）。没有速度（对端只发 @/VI）才退回
     *    "最近两帧匀速外推"。两者都不做无界外推 —— swift 失联后也是停住。 */
    if (t_render > newest->ts &&
        t_render - newest->ts <= EXTRAP_MAX_SEC) {
        /* 地面低速不外推（与 MConnect 同构）：滑行转弯中直行外推会切出
         * 滑行道边。低速原地保持肉眼无感；着陆滑跑不受此限。 */
        if (newest->on_ground && newest->gs < GROUND_EXTRAP_HOLD_KT) {
            snap_to(newest, p);
            p->last_conv_ts = now;
            return;
        }
        const double ahead = t_render - newest->ts;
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

    /* 数据停滞：向最新帧收敛，不做无界外推（vPilot 式防橡皮筋） */
    converge_to(p, newest, now);
}

/* ---------------- roster 名单帧缺席清理 ---------------- */

/* 客户端每秒推一帧**完整** OPD 名单（名单是权威的），本函数在每帧处理完
 * 后调用：本帧出现过的玩家缺席计数清零，没出现的累计，连续
 * ROSTER_MISS_REMOVE 帧（≈3s）即按断线删除。
 *
 * 旧实现只靠 30s 墙钟（PLAYER_TIMEOUT），对端断线/退出后映射残留半分钟
 * ——玩家看不到对端消失，30 秒后模型才凭空蒸发（用户报告的 bug 1）。
 * 30s 墙钟保留为兜底：客户端停止推名单（FSD 掉线等）时名单帧不再到达，
 * 缺席计数无从更新，靠 update_players 的墙钟清理。
 *
 * 网络线程调用，调用方持有 g_players_lock。 */
void players_roster_frame_end(void) {
    int i;
    for (i = 0; i < PLAYER_MAX; i++) {
        Player* p = &g_players[i];
        if (!p->active) continue;
        if (p->roster_mark) {
            p->roster_mark = 0;
            p->roster_miss = 0;
            continue;
        }
        p->roster_miss++;
        if (p->roster_miss >= ROSTER_MISS_REMOVE) {
            xconnect_logf("csl: %s 连续 %d 帧不在 roster 名单，删除映射"
                          "（last_seen %.1fs 前）",
                          p->callsign, p->roster_miss,
                          xc_now_sec() - p->last_seen);
            csl_release_node(&p->model);
            p->active = 0;
        }
    }
}

/* ---------------- CSL 渲染驱动 ---------------- */

void update_players(double now) {
    float anim[CSL_MAX_DATAREFS];
    double sim_time;
    int i;
    /* 每 tick 最多加载 1 个新玩家模型：XPLMLoadObject 是同步解析+纹理上传，
     * 一次加载几十~几百毫秒。roster 一次性到达几十人时，旧实现会在同一个
     * tick 里全部同步加载 → XP 冻结数秒（分发的用户反馈"卡爆"的主因）。
     * 限流后玩家模型在 ~2 秒内陆续出现（20Hz），单帧最多卡一次；
     * 同变体的 OBJ 又有缓存（csl.c obj cache），实际大多数是缓存命中秒开。 */
    int new_loads = 0;
    /* 本机位置 dataref（显示范围门用；缓存 FindDataRef 结果） */
    static XPLMDataRef s_own_lat_ref = NULL, s_own_lon_ref = NULL;
    if (!s_own_lat_ref) {
        s_own_lat_ref = XPLMFindDataRef("sim/flightmodel/position/latitude");
        s_own_lon_ref = XPLMFindDataRef("sim/flightmodel/position/longitude");
    }
    static XPLMDataRef s_sim_time_ref = NULL;
    static XPLMDataTypeID s_sim_time_type = xplmType_Unknown;
    if (!s_sim_time_ref) {
        s_sim_time_ref = XPLMFindDataRef("sim/time/total_running_time_sec");
        if (s_sim_time_ref) s_sim_time_type = XPLMGetDataRefTypes(s_sim_time_ref);
    }
    /* XP12 的 sim/time/total_running_time_sec 实际是 **float**（DataRefs.txt
     * 确认），旧代码固定用 XPLMGetDatad 读它 → 恒返回 0 → anim[34]=0 →
     * OBJ 的 ANIM_rotate(...sim/time/total_running_time_sec) 扇叶不转、
     * 频闪 fmod(0,...) 恒灭。这里按运行时实际类型选 getter。 */
    if (!s_sim_time_ref) {
        sim_time = now;
    } else if (s_sim_time_type & xplmType_Double) {
        sim_time = XPLMGetDatad(s_sim_time_ref);
    } else if (s_sim_time_type & xplmType_Float) {
        sim_time = XPLMGetDataf(s_sim_time_ref);
    } else if (s_sim_time_type & xplmType_Int) {
        sim_time = XPLMGetDatai(s_sim_time_ref);
    } else {
        sim_time = now;
    }
    if (sim_time <= 0.0) sim_time = now;   /* 类型不符/未初始化时兜底 */
    LOCK_ENTER(g_players_lock);
    for (i = 0; i < PLAYER_MAX; i++) {
        Player* p = &g_players[i];
        const PositionFix* f;
        /* 默认**不**允许建实例：连一帧位置都没有的玩家（刚 memset 出来的
         * 空槽、孤立的幽灵条目）建了也摆不出去。旧实现默认 1，于是
         * "本帧无 fix → 放行加载 → 下一帧按范围释放"每帧来回一次，
         * 现场日志里就是 12140km 外那架每秒几十次 load/释放的抖动。 */
        int range_ok = 0;
        if (!p->active) continue;

        /* 超时清理：无活跃玩家时循环体为空，遍历开销可忽略 */
        if (now - p->last_seen > PLAYER_TIMEOUT) {
            csl_release_node(&p->model);
            p->active = 0;
            continue;
        }

        /* 显示范围门（借鉴 vPilot 默认 40nm 绘制距离，见 AI_DRAW_DIST_M）：
         * 已加载实例超出释放阈值（42nm，含滞回）→ 释放（回范围内自动
         * 重载）；未加载的在创建门外不加载。玩家表项保留，机型/涂装
         * 缓存不动。 */
        f = fix_at(p, 0);
        range_ok = (f != NULL);   /* 有位置帧才有资格建实例 */
        if (s_own_lat_ref && s_own_lon_ref && f) {
            PositionFix own;
            double dist;
            memset(&own, 0, sizeof(own));
            own.lat = XPLMGetDatad(s_own_lat_ref);
            own.lon = XPLMGetDatad(s_own_lon_ref);
            dist = great_circle_m(f, &own);
            if (p->model.inst_count > 0 && dist > AI_DRAW_REMOVE_M) {
                xconnect_logf("csl: %s 超出绘制距离 %.0fkm（>40nm），"
                              "释放实例（回范围内自动重载）",
                              p->callsign, dist / 1000.0);
                csl_release_node(&p->model);
                p->model.tried = 0;
            } else if (p->model.inst_count <= 0 &&
                       dist > AI_DRAW_DIST_M &&
                       now - p->last_range_log > 60.0) {
                p->last_range_log = now;
                xconnect_logf("csl: %s 在绘制距离外 %.0fkm，不加载 CSL",
                              p->callsign, dist / 1000.0);
            }
            range_ok = (dist <= AI_DRAW_DIST_M);
        }

        if (p->model.inst_count <= 0) {
            if (!p->model.tried) {
                if (!range_ok) {
                    /* 绘制距离外：不加载也不置 tried，回范围自动重载 */
                } else if (new_loads >= 1) continue;   /* 本 tick 加载预算已用完，下帧再试 */
                new_loads++;
                csl_load(&p->model, p->icao, p->family, p->airline, p->reg,
                         p->callsign);
                if (p->model.inst_count > 0) {
                    strncpy(p->model_icao, p->icao, sizeof(p->model_icao) - 1);
                    p->model_icao[sizeof(p->model_icao) - 1] = '\0';
                    strncpy(p->model_airline, p->airline,
                            sizeof(p->model_airline) - 1);
                    p->model_airline[sizeof(p->model_airline) - 1] = '\0';
                    strncpy(p->model_reg, p->reg, sizeof(p->model_reg) - 1);
                    p->model_reg[sizeof(p->model_reg) - 1] = '\0';
                    xconnect_logf("csl: %s loaded icao=%s airline=%s reg=%s "
                                  "variant=%s objs=%d",
                                  p->callsign, p->icao, p->airline,
                                  p->reg[0] ? p->reg : "-",
                                  p->model.variant, p->model.inst_count);
                } else {
                    xconnect_logf("csl: %s LOAD FAILED icao=%s airline=%s",
                                  p->callsign, p->icao, p->airline);
                }
            }
        } else if (strncmp(p->model_icao, p->icao,
                           sizeof(p->model_icao)) != 0 ||
                   (p->airline[0] &&
                    strncmp(p->model_airline, p->airline,
                            sizeof(p->model_airline)) != 0) ||
                   (p->reg[0] &&
                    strncmp(p->model_reg, p->reg,
                            sizeof(p->model_reg)) != 0)) {
            /* 机型 / 涂装 / 注册号变化：释放旧模型并重载 */
            if (new_loads >= 1) continue;       /* 重载同样受每 tick 预算限制 */
            new_loads++;
            xconnect_logf("csl: %s icao %s->%s airline %s->%s reg %s->%s (reload)",
                          p->callsign, p->model_icao, p->icao,
                          p->model_airline, p->airline,
                          p->model_reg[0] ? p->model_reg : "-",
                          p->reg[0] ? p->reg : "-");
            csl_release_node(&p->model);
            p->model_icao[0] = '\0';
            p->model_airline[0] = '\0';
            p->model_reg[0] = '\0';
            csl_load(&p->model, p->icao, p->family, p->airline, p->reg,
                     p->callsign);
            if (p->model.inst_count > 0) {
                strncpy(p->model_icao, p->icao, sizeof(p->model_icao) - 1);
                p->model_icao[sizeof(p->model_icao) - 1] = '\0';
                strncpy(p->model_airline, p->airline,
                        sizeof(p->model_airline) - 1);
                p->model_airline[sizeof(p->model_airline) - 1] = '\0';
                strncpy(p->model_reg, p->reg, sizeof(p->model_reg) - 1);
                p->model_reg[sizeof(p->model_reg) - 1] = '\0';
                xconnect_logf("csl: %s loaded icao=%s airline=%s reg=%s variant=%s (reloaded)",
                              p->callsign, p->icao, p->airline,
                              p->reg[0] ? p->reg : "-", p->model.variant);
            } else {
                xconnect_logf("csl: %s RELOAD FAILED icao=%s",
                              p->callsign, p->icao);
            }
        }
        if (p->model.inst_count <= 0) continue;

        /* 时间插值：按历史帧与当前时间计算渲染位置（详见 interpolate_player） */
        interpolate_player(p, now);
        f = fix_at(p, 0);   /* 最新网络帧，用于动画判断 */
        if (!f) continue;

        /* 动画积分用的 dt（轮胎转动） */
        {
            double dt = 0.0;
            if (p->last_anim_t > 0.0) {
                dt = now - p->last_anim_t;
                if (dt < 0.0 || dt > 1.0) dt = 0.0;
            }
            p->last_anim_t = now;
            if (f->on_ground) {
                /* 地速 kt → m/s，轮胎半径约 0.5m，转成角度 */
                const double mps = f->gs * 0.514444;
                p->tire_angle = fmod(
                    p->tire_angle + mps * dt / 0.5 * 57.2957795, 360.0);
            }
        }

        /* 动画值按 csl.c::kCslDataRefs 索引顺序填写（与模型 OBJ 键一一对应）。
         * 远端 ACC 部件（灯光/襟翼/起落架/扰流板）优先；没有 ACC 的客户端
         * 用启发值，其余（操纵面/油门/轮胎）保持 0。 */
        memset(anim, 0, sizeof(anim));
        {
            /* 优先用远端 ACC 的真实部件；没有 ACC 的客户端保留启发值。 */
            float gear;
            float spoiler;
            if (p->has_parts && p->has_gear) {
                gear = p->gear_down ? 1.0f : 0.0f;
            } else if (p->gear_type[0] == 'f') {
                gear = 1.0f;              /* 固定起落架：任何阶段都视为放下 */
            } else {
                /* 旧代码用 MSL 高度 <60ft 判断在地面：高原机场（如 Denver
                 * 5400ft）永远不成立，且巡航 140kt 也会被误判成放下。
                 * 改用 AGL；无 AGL 时才退回低地速启发值。 */
                int agl_known = (f->agl >= 0.0);
                gear = (f->on_ground ||
                        (agl_known && f->agl < 18.0) ||
                        (!agl_known && f->gs < 40.0)) ? 1.0f : 0.0f;
            }
            anim[0] = gear;   /* gear_ratio      */
            anim[1] = gear;   /* gear_ratio[0]   */
            anim[2] = gear;   /* gear_ratio[1]   */
            anim[3] = gear;   /* gear_ratio[2]   */
            /* 襟翼实际展开比例（ACC flaps_pct 0..100） */
            anim[4] = p->has_parts ? ((float)p->flaps_pct / 100.0f) : 0.0f;
            /* 缝翼跟随襟翼（ACC 没有独立 slat 字段） */
            anim[7] = anim[4];
            /* 扰流板：spoiler_ratio 与 speed_brake_ratio 同步 */
            spoiler = (p->has_parts && p->spoilers_out) ? 1.0f : 0.0f;
            anim[5] = spoiler;
            anim[6] = spoiler;
            if (p->has_parts && p->has_lights) {
                anim[14] = (p->lights & 4u) ? 1.0f : 0.0f;   /* taxi    */
                anim[15] = (p->lights & 2u) ? 1.0f : 0.0f;   /* landing */
                /* 防撞灯/频闪灯由插件闪烁：CSL 的灯对象只跟随开关，
                 * 常亮看起来不对。 */
                anim[16] = ((p->lights & 1u) &&
                            fmod(sim_time, 1.2) < 0.6) ? 1.0f : 0.0f;
                anim[17] = ((p->lights & 16u) &&
                            fmod(sim_time, 1.0) < 0.08) ? 1.0f : 0.0f;
                anim[18] = (p->lights & 8u) ? 1.0f : 0.0f;   /* nav     */
                anim[35] = (p->lights & 32u) ? 1.0f : 0.0f;  /* logo    */
            } else {
                /* 没有 ACC/灯光数据的客户端：维持原启发值（全亮），至少夜里可见 */
                anim[14] = 1.0f;
                anim[15] = 1.0f;
                anim[16] = 1.0f;
                anim[17] = 1.0f;
                anim[18] = 1.0f;
                anim[35] = 1.0f;
            }
            /* 前轮转向：libxplanemp/controls/nws_ratio 是 -1..1 的比例，
             * 满偏约 ±70°（xPilot 发的是度，这里换算成比例给 CSL）。 */
            {
                double nws = p->nose_gear_deg / 70.0;
                if (nws > 1.0) nws = 1.0;
                if (nws < -1.0) nws = -1.0;
                anim[19] = (float)nws;
            }

            /* 轮胎转动/压缩/触地：由地速与 on_ground 驱动 */
            anim[26] = anim[27] = anim[28] = anim[29] =
                (float)p->tire_angle;
            anim[30] = anim[31] = anim[32] =
                f->on_ground ? 0.03f : 0.0f;
            anim[33] = f->on_ground ? 1.0f : 0.0f;

            /* 引擎风扇/螺旋桨旋转：X-CSL 的 OBJ 使用
             * engine_rotation_angle_deg[0] / engine_rotation_speed_rad_sec[0]
             * （部分模型用 prop_rotation_angle_deg）。
             *
             * 之前这些值恒为 0，所以即使对端双发已启动，扇叶也不转。
             * 转角用单调时间计算（与帧率无关），引擎在转时持续累加。 */
            {
                int i, n, any_engine;
                double rpm;
                if (p->has_parts)
                    any_engine = p->engines_on != 0;
                else
                    /* 没有 ACC：起飞/滑行中的飞机默认引擎在转，停机不转 */
                    any_engine = (!f->on_ground || f->gs > 10.0);

                /* 引擎数来自机型档案（客户端查 ICAO 库），档案未知时按实测
                 * 掩码最高位推断，最后才退回 1。绝不按"固定 2 发"写死。 */
                n = p->engine_count;
                if (n <= 0) {
                    for (i = 8; i >= 1; --i)
                        if (p->engines_on & (1u << (i - 1))) { n = i; break; }
                }
                if (n < 1) n = 1;
                if (n > 8) n = 8;

                /* 引擎类型决定动画语义：J=风扇、T/P=螺旋桨、R=旋翼。
                 * 类型同样来自档案，不在渲染处按机型名特判。 */
                switch (p->engine_type[0]) {
                case 'T': rpm = 2400.0; break;
                case 'P': rpm = 3000.0; break;
                case 'R': rpm = 1200.0; break;
                default:  rpm = 1200.0; break;
                }

                /* 推力比例：优先用远端 ACC 的转速百分比（rpm_pct）推导
                 * （rpm/70 → 0..1，与 MConnect 同一映射；swift 已验证的
                 * 接收端做法），其次 throttle_ratio，都未上报时维持 0.8 兜底。
                 * 只有当**所有运转中的**引擎都带 rpm 时才启用 —— 半真半假
                 * （有的发真实、有的发兜底）比统一兜底更糟。 */
                {
                    unsigned running = p->has_parts
                                           ? ((unsigned)p->engines_on & 0xFFu) : 0u;
                    double thrust = -1.0;
                    if (p->has_parts && running != 0 &&
                        (p->rpm_known & running) == running) {
                        double t = 0.0;
                        for (i = 0; i < 4; ++i) {
                            if (!(running & (1u << i))) continue;
                            double ti = p->eng_rpm[i] / 70.0;
                            if (ti > t) t = ti;
                        }
                        if (t < 0.0) t = 0.0;
                        if (t > 1.0) t = 1.0;
                        thrust = t;
                    }
                    anim[9] = any_engine
                                  ? (float)((thrust >= 0.0) ? thrust
                                            : ((p->has_parts && p->has_throttle)
                                                   ? p->throttle : 0.8))
                                  : 0.0f;
                }
                /* CSL OBJ 的 ANIM_rotate 周期有 0.1/0.9/1/5s 多种，
                 * 必须传累计运行时间让 OBJ 自己取模。 */
                anim[34] = any_engine ? (float)sim_time : 0.0f;

                for (i = 0; i < n; ++i) {
                    int on = p->has_parts
                                 ? ((p->engines_on >> i) & 1)
                                 : any_engine;
                    /* 转速缩放：该发带 rpm_pct 时按真实转速缩放扇叶速度
                     * （怠速慢转、起飞全速）。角度仍按类型基准计算 ——
                     * 扇叶在这个转速区间本就是糊的，缩放角度没有视觉收益，
                     * 反而会在 rpm 变化时因为非积分而跳变。 */
                    float scale = 1.0f;
                    if (on && i < 4 && (p->rpm_known & (1u << i))) {
                        double r = p->eng_rpm[i];
                        if (r < 0.0) r = 0.0;
                        if (r > 100.0) r = 100.0;
                        scale = (float)(0.2 + 0.8 * (r / 100.0));
                    }
                    float ang = on ? (float)fmod(now * rpm, 360.0) : 0.0f;
                    float spd = on ? (float)(rpm / 60.0) * scale : 0.0f;
                    int ai, si, pi;
                    if (i == 0) {
                        ai = 23; si = 25; pi = 21;   /* [0] 与通用键 */
                        anim[22] = ang;              /* engine_rotation_angle_deg */
                        anim[24] = spd;
                    } else {
                        /* 三组各自连续排布，绝不能让 4 号引擎串到
                         * prop_rotation_angle_deg[1] 上（旧映射的 bug）。 */
                        ai = CSL_DREF_ENG_ANGLE_N1 + (i - 1);
                        si = CSL_DREF_ENG_SPEED_N1 + (i - 1);
                        pi = CSL_DREF_PROP_ANGLE_N1 + (i - 1);
                    }
                    anim[ai] = ang;
                    anim[si] = spd;
                    anim[pi] = ang;
                }
                /* 未启动的引擎清掉索引动画（>1 号的索引在上方循环已置 0） */
                if (!any_engine && !p->has_parts) {
                    anim[21] = anim[22] = anim[23] = 0.0f;
                    anim[24] = anim[25] = 0.0f;
                }
            }
        }
        /* 4-13 操纵面/推力/反推、19-33 轮胎/风扇/触地：保持 0 */

        /* 模型锚点：远程上报的高度是**飞机参考点**（重心）海拔，而 CSL 模型
         * 原点在**轮胎接地点**，两者差一个 CG 高度（窄体 ~2 m、宽体 ~4 m）。
         *
         * 旧做法是"只要 AGL ≤ 8 m 就把高度改成地形高度"，能治悬空，但把着陆
         * 最后 26 ft 的垂直轨迹整段抹平（接地率、接地点、拉平曲线全错），低空
         * 通场/悬停还会被吸到地面。三家都不这么做：
         *   - vPilot：static_cg_height 进 ACCONFIG，ground clamping 用 AGL + CG；
         *   - swift ：verticalOffsetsMeters + groundFactor，向模拟器要地形与 CG。
         * 现在改成：**上报高度不动**，只在确定在地面时把模型下移一个 CG；
         * 地形探针降级为"防下陷保底"（alt 低于地形才抬），不再改写正常高度。 */
        {
            double alt = p->cur_alt;
            int ground = f->on_ground ? 1 : 0;
            if (!ground && f->agl >= 0.0 && f->agl <= 1.5) ground = 1;

            /* CG 高度：优先用对端自报的 AGL —— 它表示"对端参考点离地多高"，
             * 停机时恰好等于**它那套 CSL 模型**的轮胎接地点偏移，比任何静态表准。
             * 其次用 roster 的 cg_height（vPilot static_cg_height 语义），
             * 都没有才回退默认值。 */
            if (ground) {
                double cg;
                if (f->agl > 0.05 && f->agl < 12.0) {
                    cg = f->agl;
                } else if (p->has_cg && p->cg_height > 0.0) {
                    cg = p->cg_height;
                } else {
                    cg = GROUND_ANCHOR_CG_M;
                }
                alt -= cg;
            }

            if (ground || f->gs < 80.0 || p->cur_alt < 300.0) {
                int hit;
                double terrain;
                /* 探针限频：地面/近地玩家每 tick 都探会很贵（繁忙机场
                 * N 人 × 20Hz）；0.5s 探一次，间隔内复用缓存值。
                 * 地面玩家位置变化慢，0.5s 的地形高度不会过时。 */
                if (now - p->last_probe_t >= 0.5) {
                    p->last_probe_t = now;
                    p->probe_msl = csl_terrain_msl(p->cur_lat, p->cur_lon,
                                                   alt, &hit);
                    p->probe_ok = hit;
                } else {
                    hit = p->probe_ok;
                }
                /* 新探针与缓存分支都要取缓存值：此前仅在 else 里赋值，
                 * 首次探针成功时 terrain 未初始化，AGL/贴地判断读到随机值。 */
                terrain = p->probe_msl;
                if (hit) {
                    /* 保底钳制：锚点后仍明显穿地才抬到地形。
                     * 不再"无条件 alt = terrain" —— 那会吃掉真实垂直轨迹。 */
                    double sunk = terrain - alt;
                    if (sunk > GROUND_FLOOR_TOL_M) {
                        alt = terrain;
                        if (now - p->last_snap_log > 10.0) {
                            p->last_snap_log = now;
                            xconnect_logf("ground-floor %s sunk=%.1fm "
                                          "(onGround=%d gs=%.0f cg=%.1f)",
                                          p->callsign, sunk, ground, f->gs,
                                          (p->has_cg ? p->cg_height
                                                     : GROUND_ANCHOR_CG_M));
                        }
                    }
                }
            }
            if (p->has_parts &&
                (!p->logged_anim || p->anim_log_gear != p->gear_down ||
                 p->anim_log_flaps != p->flaps_pct ||
                 p->anim_log_engines != p->engines_on ||
                 p->anim_log_lights != p->lights)) {
                p->logged_anim = 1;
                p->anim_log_gear = p->gear_down;
                p->anim_log_flaps = p->flaps_pct;
                p->anim_log_engines = p->engines_on;
                p->anim_log_lights = p->lights;
                xconnect_logf("anim: %s gear=%.0f flap=%.0f%% spoiler=%.0f "
                              "lights=%u logo=%.0f eng=%d/%d(%s) "
                              "fan0=%.0f fan1=%.0f thrust=%.1f sim=%.3f",
                              p->callsign, anim[0], anim[4] * 100.0f,
                              anim[5], p->lights, anim[35],
                              p->engines_on, p->engine_count,
                              p->engine_type[0] ? p->engine_type : "?",
                              anim[23], anim[36], anim[9], anim[34]);
            }
            csl_set_position(&p->model, p->cur_lat, p->cur_lon, alt,
                             p->cur_heading, p->cur_pitch, p->cur_roll,
                             anim, csl_dataref_count());
        }
    }
    LOCK_LEAVE(g_players_lock);
}