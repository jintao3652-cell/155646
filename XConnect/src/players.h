/* XConnect — 玩家表：远程玩家位置历史、时间插值平滑与 CSL 渲染驱动。
 *
 * 参考 swift-project/pilotclient 的插件层设计：网络位置按时间戳进入历史缓冲，
 * 渲染时用「渲染时刻 = now - 延迟」在历史中找包夹该时刻的相邻两帧做线性插值
 * （航向取最短弧）。关键：渲染滞后必须 ≥ 位置更新间隔（+ 余量）。
 */
#ifndef XCONNECT_PLAYERS_H
#define XCONNECT_PLAYERS_H

#include "xconnect.h"

/* ---------------- 位置平滑插值参数 ---------------- */

#define RENDER_DELAY        6.0   /* 秒：常规更新渲染滞后（= 间隔 + 余量） */
#define RENDER_DELAY_FAST   1.5   /* 秒：快速更新（间隔 <1.5s）渲染滞后 */
#define RENDER_DELAY_MAX    8.0   /* 秒：自适应上限 */
#define RENDER_DELAY_RESERVE 1.0  /* 秒：期望间隔之外的余量 */
#define EXTRAP_MAX_SEC      3.0   /* 秒：越过最新帧后继续外推的秒数 */
#define GROUND_EXTRAP_HOLD_KT 20.0 /* 节：地面且地速低于此值时断流不外推（与
                                 * MConnect 同构）：包间隙按最后速度直行外推，滑行
                                 * 转弯中正好切出滑行道边；着陆滑跑 >此值时跑道是
                                 * 直的，照常外推更自然。 */
#define AI_CONVERGE_SEC     2.0   /* 秒：断流恢复误差收敛时间常数（τ）。
                                 * vPilot 3.0.7 "Fix rubber banding bug"/xPilot
                                 * 同款：外推耗尽后渲染点从当前位置向最新帧
                                 * 指数收敛，而不是瞬移。大跳（>SNAP_DIST_M）
                                 * 仍瞬移。 */
#define SNAP_DIST_M         60000.0 /* 米：跳变判定硬上限（相对速度判据的补充） */
/* 跳变判据二：位移速度。60 km 的纯距离阈值太宽——换机场/重载机模时
 * 会横穿 59 km 而不吸附。swift/xPilot 都不按距离，而是按"这个位移在
 * 物理上是否可能"。1200 m/s ≈ 3.5 马赫，给军机留足余量。 */
#define SNAP_SPEED_MPS      1200.0
#define GROUND_CLAMP_AGL_M  8.0   /* 米：AGL 低于此值视为地面（仅用于保底钳制） */

/* ---------------- 模型锚点（替代"把高度压到地形"） ----------------
 *
 * 网络位置是**飞机参考点**（重心附近），CSL 模型原点在**轮胎接地点**，
 * 两者相差一个 CG 高度：窄体 ~2 m、宽体 ~4 m。旧做法是"只要 AGL ≤ 8 m 就把
 * alt 改成地形高度"，代价是着陆最后 26 ft 的垂直轨迹被整段抹平（接地率、
 * 接地点全错），低空通场/悬停还会被吸到地面。
 *
 * 三家都不改高度、只改锚点：vPilot 用 `static_cg_height`（3.3.1 进 ACCONFIG、
 * 3.4.1 用于 ground clamping），swift 用 verticalOffsetsMeters + groundFactor。
 * 我们的做法：**保持上报高度不动**，只在确定在地面时把模型下移一个 CG，
 * 并把地形探针降级为"防下陷保底"。 */
#define GROUND_ANCHOR_CG_M      2.0   /* 米：默认 CG 高度（无对端数据时） */
#define GROUND_ANCHOR_WINDOW_M  4.0   /* 米：|AGL| 在此窗口内才认为"真的贴地" */
#define GROUND_FLOOR_TOL_M      0.5   /* 米：锚点结果低于地形多少就不再下移 */

/* ---------------- 机组显示范围（借鉴 vPilot 默认设置） ----------------
 *
 * vPilot 默认绘制距离 40 NM（Ross Carlson：注入的飞机同时是 TCAS 目标，
 * "many TCAS systems can draw targets out to that distance"）。我们此前
 * roster 全员加载 CSL 实例，满员场景上百个实例拖累帧率。
 *
 * 滞回（+2nm）：贴着 40nm 边界巡航的飞机会反复跨越 → 建了删、删了建的
 * churn。创建门用 40nm，移除门用 42nm。范围外玩家保留在表里（机型/
 * 匹配缓存不动），回范围内自动重载。 */
#define AI_DRAW_DIST_M       74080.0   /* 40 nm：绘制距离（加载门） */
#define AI_DRAW_REMOVE_M     77784.0   /* 42 nm：释放阈值（创建门 + 滞回） */

/* roster 名单帧缺席删除阈值：客户端 1Hz 推一帧完整名单，连续 3 帧
 * （≈3s）不出现即按断线清理。与 MConnect 插件侧同名机制对齐。 */
#define ROSTER_MISS_REMOVE   3

/* 位置历史环形缓冲：fixes[fix_head] 为最新帧 */
#define FIX_MAX 6

typedef struct {
    double lat, lon;   /* 度（WGS84） */
    double alt;        /* 米（MSL） */
    double heading, pitch, roll; /* 度 */
    double gs;         /* 地速（kt，与协议一致） */
    double agl;        /* 米：遥测离地高度（^/#SL/#ST 携带），<0 表示未知 */
    int    on_ground;  /* 遥测 onGround 标志（PBH bit1 / #SB VI） */
    /* 遥测速度向量（来自 `^`/`#SL`/`#ST`，X-Plane 轴系：x=东, y=上, z=南） */
    double vx, vy, vz;         /* m/s */
    double p_rate, q_rate, r_rate; /* rad/s：滚转/俯仰/偏航 */
    int    has_vel;    /* 该帧是否带速度（`@`/`#SB VI` 不带） */
    double ts;         /* 接收时刻（xc_now_sec） */
} PositionFix;

/* 位置历史环形缓冲：fixes[fix_head] 为最新帧 */
#define FIX_MAX 6

typedef struct {
    char callsign[24];
    char icao[8];
    char airline[8];       /* 航司/涂装码（PI AIRLINE/LIVERY 或呼号前三位） */
    char reg[16];          /* 飞机注册号（尾号）：对端 PI REG= 或本机 acf_tailnum */
    char family[64];
    char model_icao[8];    /* 当前已加载 CSL 模型的机型（icao 变化时换型重载） */
    char model_airline[8]; /* 当前已加载 CSL 涂装码（airline 变化时换漆重载） */
    char model_reg[16];    /* 当前已加载 CSL 注册号（reg 变化时换漆重载） */
    /* 网络位置历史（最新在前）与当前渲染位置（平滑插值输出） */
    PositionFix fixes[FIX_MAX];
    int fix_count;   /* 有效帧数（≤ FIX_MAX） */
    int fix_head;    /* 最新帧下标 */
    double avg_interval;   /* 帧到达平均间隔（EWMA，秒），用于自适应渲染滞后 */
    double cur_lat, cur_lon, cur_alt;
    double cur_heading, cur_pitch, cur_roll;
    int have_first_fix;
    double last_seen;    /* xc_now_sec */
    /* roster 缺席计数：客户端 OPD 名单是权威的（1Hz 一帧），某呼号连续
     * ROSTER_MISS_REMOVE 帧不出现即判定断线删除 —— 旧实现只靠 30s 墙钟，
     * 对端断线后映射残留半分钟（用户报告的"30 秒才删"）。30s 墙钟降级
     * 为兜底（客户端不再推名单时仍能清理）。 */
    int roster_mark;     /* 本帧名单里出现过（players_roster_frame_end 消费） */
    int roster_miss;     /* 连续缺席帧数 */
    double last_snap_log; /* 上次落地吸附诊断日志时间（节流） */
    double last_range_log; /* 上次"绘制距离外"节流日志时间 */
    double last_conv_ts;   /* 上次误差收敛步的时刻（帧率无关指数收敛） */
    /* 地形探针限频：探针有成本（繁忙机场 N 人 × 20Hz 会拖累帧率），
     * 每 PROBE_INTERVAL_SEC 秒探一次，结果缓存在下面两个字段里复用 */
    double last_probe_t;  /* 上次地形探针时刻 */
    double probe_msl;     /* 最近一次探针的地形海拔（米 MSL） */
    int    probe_ok;      /* 最近一次探针是否命中地形 */
    /* 对端自报的模型锚点高度（米）。0/NAN = 未知 → 用 GROUND_ANCHOR_CG_M。
     * 语义对齐 vPilot 的 static_cg_height：对端最清楚自己那套模型的
     * 轮胎接地点离参考点多远，比自己猜准得多。 */
    double cg_height;     /* 米，>0 有效 */
    int    has_cg;
    /* 前轮实际转角（度，左负右正）。来自对端 `^` 的 noseGearAngle
     * （xPilot 3.0.1 "Send nose gear angle"），驱动 CSL
     * libxplanemp/controls/nws_ratio（-1..1，满偏约 ±70°）。 */
    double nose_gear_deg;
    double tire_angle;   /* 轮胎累计转角（由地速积分） */
    double last_anim_t;  /* 上次动画更新时间（积分 dt） */
    /* 远端 ACC 机模部件（客户端合并后随 roster 下发） */
    int has_parts;       /* 是否收到过远端 ACC */
    /* 是否收到过**灯光**字段。ACC 可能只带 gear/flaps 而不带 lights，
     * 此时 p->lights 恒 0 → 整机灯全灭。没有灯光数据时按"未知"处理，
     * 渲染层退回"全亮"启发值（夜里至少看得见），而不是假装它关着。 */
    int has_lights;
    int has_gear;        /* 是否收到过 gear_down（没收到则用地面启发值） */
    int flaps_pct;       /* 0..100 */
    int gear_down;       /* 0/1 */
    int spoilers_out;    /* 0/1 */
    double throttle;     /* 0..1：远端油门（ACC throttle_ratio，驱动 thrust_ratio） */
    int has_throttle;    /* 是否收到过 throttle_ratio（0 = 用默认 0.8 兜底） */
    unsigned lights;     /* bit0 beacon, bit1 landing, bit2 taxi, bit3 nav,
	                      * bit4 strobe, bit5 logo */
    int engines_on;      /* bit0..bit7 = 1..8 号引擎在运转（1-based） */
    /* 每发转速百分比（ACC rpm_pct，vPilot 3.12.0 / swift 0.16.0；0..100）。
     * 已知的发按真实转速驱动扇叶/推力，未知的走类型基准转速。 */
    double eng_rpm[4];   /* 对应 1..4 号发 */
    unsigned rpm_known;  /* bit0..3：该发的 rpm 已知 */
    /* 机型档案（由客户端从 ICAO 库下发，不在这里硬编码机型） */
    int engine_count;    /* 0 = 未知，按实测 mask 决定 */
    char engine_type[4]; /* J/T/P/R/?，驱动螺旋桨 vs 风扇转速 */
    char gear_type[12];  /* fixed | retractable | unknown */
    char parts_source[16]; /* fsd_parts | guessed | not_set */
    int logged_parts;    /* 是否记录过 parts 状态 */
    int parts_log_gear;
    int parts_log_flaps;
    int parts_log_engines;
    unsigned parts_log_lights;
    int logged_anim;     /* 是否记录过动画状态 */
    int anim_log_gear;
    int anim_log_flaps;
    int anim_log_engines;
    unsigned anim_log_lights;
    int active;
    CslNode model;
} Player;

extern Player g_players[PLAYER_MAX];

/* 追加一帧到环形缓冲（网络线程，持有玩家表锁）。
 * 同时间戳的帧直接覆盖，并以 EWMA 更新帧到达平均间隔。
 * agl_m 为遥测 AGL（米），未知填 <0；on_ground 为遥测 onGround 标志。 */
void push_fix(Player* p, double lat, double lon, double alt_m,
              double heading, double pitch, double roll, double gs,
              double agl_m, int on_ground,
              double vx, double vy, double vz,
              double p_rate, double q_rate, double r_rate,
              int has_vel, double now);

/* 核心：按时间轴计算当前渲染位置（插值/外推/停住/吸附） */
void interpolate_player(Player* p, double now);

/* 取第 i 帧（0 = 最新）；返回 NULL 表示越界 */
const PositionFix* fix_at(const Player* p, int i);

/* 每帧：超时清理 → CSL 加载（每 tick 限 1 个新模型）→ 插值 → 写入 CSL 实例。
 * 持有玩家表锁。 */
void update_players(double now);

/* 一帧 roster 名单结束：把缺席计数落账，连续 ROSTER_MISS_REMOVE 帧
 * 缺席的玩家按断线清理（网络线程调用，持 g_players_lock）。 */
void players_roster_frame_end(void);

#endif /* XCONNECT_PLAYERS_H */