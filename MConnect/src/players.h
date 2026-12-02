/* MConnect — 玩家表、位置时间插值、AI 对象注入与位置驱动。
 *
 * 与 XConnect 的差异（同样是"显示别人"这件事，机制完全不同）：
 *
 *   XConnect: XPLMInstance 加载 CSL 模型 → 每个渲染帧写实例位置。
 *             位置由我们自己完全控制，想放哪就放哪。
 *
 *   MConnect: SimConnect 让模拟器创建**真实的 AI 飞机**（AICreateNonATCAircraft），
 *             然后每帧用 SetDataOnSimObject 改它的位置/姿态/速度。
 *             模拟器自己也在跑 AI 逻辑（会尝试执行飞行计划、撞地处理等），
 *             因此这里必须：
 *               - 每帧都写位置（AI 系统会漂移/回弹）；
 *               - 同时写速度分量（只写位置会被当成瞬移而抖动）；
 *               - 对象 ID 由模拟器异步分配（ASSIGNED_OBJECT_ID），创建请求与
 *                 对象 ID 必须靠 RequestID 配对，不能假设创建立即成功。
 *
 * 平滑沿用 XConnect 的时间插值（环形缓冲 + 自适应渲染滞后 + 最短弧航向），
 * 这部分逻辑与平台无关，直接照搬——它解决的是**网络帧到达不均匀**问题，
 * 与模拟器无关。
 */
#ifndef MCONNECT_PLAYERS_H
#define MCONNECT_PLAYERS_H

#include "mconnect.h"
#include "datadefs.h"
#include "catalog.h"

/* ---------------- 位置平滑插值参数（与 XConnect 一致） ---------------- */

#define RENDER_DELAY          6.0   /* 秒：常规更新渲染滞后 */
#define RENDER_DELAY_FAST     1.5   /* 秒：快速更新（间隔 <1.5s） */
#define RENDER_DELAY_MAX      8.0   /* 秒：自适应上限 */
#define RENDER_DELAY_RESERVE  1.0   /* 秒：期望间隔之外的余量 */
#define EXTRAP_MAX_SEC        3.0   /* 秒：越过最新帧后的短时外推 */
/* FSD 断线/重连造成的位置流中断：超过这个间隔到达的下一包视为"新会话首帧"。
 * 必须清空时间缓冲、复位收敛控制器并直接吸附 —— 否则断线前的旧帧仍留在
 * ring 里，渲染点被拉回旧机场，且 avg_interval 被长间隙污染成 8s 延迟。 */
#define POS_GAP_RESET_SEC     2.0
#define AI_CONVERGE_SEC       2.0   /* 秒：断流恢复误差收敛时间常数（τ）。
                                 * vPilot 3.0.7 "Fix rubber banding bug"/xPilot
                                 * 同款：外推耗尽后渲染点从当前位置向最新帧
                                 * 指数收敛，而不是瞬移 —— 瞬移正是"橡皮筋"。
                                 * 大跳（>SNAP_DIST_M，重连/重生）仍瞬移。 */
#define GROUND_CLAMP_AGL_M    8.0   /* 米：AGL 低于此值视为地面 */

/* MSFS 的 AI 飞机由模拟器持有控制权，长时间不写位置会被 AI 逻辑接管
 * （开始自己飞/滑行）。因此"心跳写入"间隔要远小于 XConnect 的 50ms 节拍
 * 能容忍的范围——这里固定 50Hz（与主循环同频）。 */
#define AI_WRITE_INTERVAL     0.02

#define FIX_MAX 6

/* 跳变判据（与 XConnect 同构）：
 * 只按距离阈值太宽（换机场/重载机模时横穿几十公里被当成正常位移插值过去），
 * 只按速度又会在两帧间隔极小时误判，所以两者取或，且 dt 太小不做速度判定。
 * 1200 m/s ≈ 3.5 马赫，给军机留余量。 */
#define SNAP_DIST_M      60000.0
#define SNAP_SPEED_MPS   1200.0
#define M_PER_DEG_LAT    111320.0

/* ---------------- AI 对象写入节流 / 存活探针 ----------------
 *
 * 为什么需要探针：SetDataOnSimObject **同步只返回"请求已排入"**，
 * 对象被模拟器回收后仍然返回 S_OK，失败只在异步 EXCEPTION 里报
 * UNRECOGNIZED_ID，且异常不带对象 ID —— 无法归属到具体玩家。
 * 旧实现用"全局异常速率 >16/s 就把所有玩家置 FAILED"来代替判断，
 * 结果是：一个对象死了 → 所有人被删了重建 → 丢掉 object_id 却没发
 * AIRemoveObject → 场景里留下永久残影，同时新对象每 3s 重来一次
 * （引擎声每 3s 重启一遍、LOD/贴图重新流式加载，观感就是
 * "引擎一卡一卡 / 机身下半截发糊"）。
 *
 * 现在改成**按对象**探测：每个 ACTIVE 玩家每 2s 发一次单次数据请求，
 * 有回包 = 对象活着；超时无回包 = 只把这个玩家标记重建。
 */
#define AI_PARTS_INTERVAL    0.10  /* 秒：部件/油门写入节流（10Hz，去重后才写） */
#define AI_LIGHT_REASSERT    2.0   /* 秒：灯状态周期重申（对抗模拟器 AI 自动点灯）。
                                    * 5s 实测不够：AI 逻辑在两次重申之间又会把灯
                                    * 改回去，观感就是"灯还是不对"。探针回读
                                    * 漂移也会触发提前重申，这里只是兜底周期。 */
#define AI_LIGHTS_READY_SEC  5.0   /* 秒：模型创建后灯光命令被 MSFS 静默忽略的
                                    * 窗口（vPilot 2.8.4：Ross 实测"创建后立刻
                                    * 发灯命令会被无视，必须等几秒"）。到点后
                                    * 先全灭再点亮（OFF→ON 强制翻转）。 */
#define AI_ENGINE_REASSERT   5.0   /* 秒：引擎燃烧位周期重申。与灯光同理：只在
                                    * 网络值变化时写一次，会被模拟器 AI 系统
                                    * 盖回"默认运转"（对端熄火本机仍听到怠速），
                                    * 必须周期按回去。 */
#define AI_ENGINE_EVT_DRIFT  3     /* 探针回读燃烧位连续漂移次数 ≥ 此值 → 判定
                                    * 掩码写入被模拟器无视，全关/全开改走
                                    * ENGINE_AUTO_SHUTDOWN/START K 事件兜底 */
#define AI_LIGHT_EVT_DRIFT   3     /* 探针回读灯光掩码累计漂移次数 ≥ 此值 → 判定
                                    * 掩码写入被该机模无视（实测 FSLTL A333
                                    * 累计 1000+ 次漂移），事件通道改为每次
                                    * 重申都全量发 6 盏 ON/OFF，而非只在
                                    * 变化时发 —— 掩码失效时事件是唯一活路 */
#define GROUND_EXTRAP_HOLD_KT 20.0 /* 节：地面且地速低于此值时断流不外推。
                                    * 包间隙按最后速度直行外推，滑行转弯中
                                    * 正好切出跑道边（实测 CHH7956 脱离跑道
                                    * 时断流，游戏内直行冲出跑道/上草地）。
                                    * 低速原地保持肉眼无感；着陆滑跑 >此值
                                    * 时跑道是直的，照常外推更自然 */
#define AI_SPAWN_SETTLE      0.6   /* 秒：对象分配后先沉降，再开始写位置 */
#define AI_PROBE_INTERVAL    2.0   /* 秒：每个对象探针间隔 */
#define AI_PROBE_TIMEOUT     2.5   /* 秒：探针无回包 → 判定对象已死 */
#define AI_REBUILD_MIN_GAP   4.0   /* 秒：同一玩家两次重建最小间隔（防抖） */
#define AI_PROBE_REQ_BASE    0x40000000u  /* 探针 RequestID 基址（与 1/3/4 及 1000+ 错开） */

/* ---------------- 机组显示范围（借鉴 vPilot 默认设置） ----------------
 *
 * vPilot 默认绘制距离 40 NM（Ross Carlson：注入的飞机同时是 TCAS 目标，
 * "many TCAS systems can draw targets out to that distance"），数量上限
 * 超限时保留最近的 N 架。我们此前没有任何距离门 —— roster 全员建 AI，
 * 满员场景上百个 AI 对象（模型加载/LOD/物理）白白拖累性能。
 *
 * 滞回（+2nm）：贴着 40nm 边界巡航的飞机会反复跨越 → 建了删、删了建的
 * churn。创建门用 40nm，移除门用 42nm。范围外玩家保留在表里（roster/
 * 机型匹配缓存不动），回范围内自动重建。 */
#define AI_DRAW_DIST_M       74080.0   /* 40 nm：绘制距离（创建门） */
#define AI_DRAW_REMOVE_M     77784.0   /* 42 nm：移除阈值（创建门 + 滞回） */
/* 本机位置新鲜度上限。断线后 g_flight 会停在最后一帧，实测常是 (0,0)
 * 附近；此时距离门会把同机场的落地机组全判成超距 → 不建/被删。
 * 超过这个时长（正常 20~50Hz 帧）就当本机位置不可用，**不启用距离门**。 */
#define AI_LOCAL_POS_MAX_AGE 2.0

/* 写入失效检测（冻结对象）。判据是**运动**而不是绝对偏差：渲染点自带
 * RENDER_DELAY（1.5~8s）网络滞后，MSFS AI 对象跟随写入流又有数秒追点
 * 滞后，巡航机型的回读常态偏差就有 1~3km —— 固定 1km 偏差阈值对任何
 * 巡航机型都是全量误报（实测 3 架战斗机 10s 一轮删建循环，模型 LOD/
 * 贴图反复重载、引擎声每轮从头起播）。能区分"冻结"的是推进量：追踪中
 * 的对象每个探针窗自推进 ≈ 渲染点推进（与滞后大小无关），被冻结的
 * 对象推进 ≈ 0 而渲染点照跑，偏差每窗扩大一格。 */
#define AI_DRIFT_MAX_M        600.0 /* 米：回读偏离渲染点超过此值才有嫌疑 */
#define AI_DRIFT_MIN_ADV_M    80.0  /* 米：探针窗内渲染点推进低于此值
                                       * （≈40m/s：滑行/停机/低速抖动）不做判据 */
#define AI_DRIFT_MOTION_RATIO 0.5   /* 回读自推进 < 渲染点推进×此值 = 对象没跟上 */
#define AI_DRIFT_REBUILD_STRIKES 2  /* 连续命中次数（≈4s）：判定写入失效并重建 */
/* 位置漂移的检测宽限比部件短：控制权移交即使需要 8s 才能稳定，
 * 探针每 2s 一次，连续 2 次命中就能在 ~4s 内发现"写入完全无效"的冻结
 * 对象并重建。旧实现整段 8s 都不计数，冻结残影最长挂 12s。 */
#define AI_DRIFT_GRACE_SEC   2.0
/* AIReleaseControl 宽限期：部件/灯光/引擎/呼号在移交完成前写入会被
 * 静默丢弃，8s 后统一作废去重状态全量重发。 */
#define AI_RELEASE_GRACE_SEC 8.0

/* 创建请求发出后等 ASSIGNED_OBJECT_ID 的上限。正常回包是毫秒级；超过这个
 * 时间还停在 PENDING 且没有 object_id，说明创建请求被模拟器吞了（title 无效、
 * 管道半断、对象上限）。旧实现没有超时，PENDING 既不重试也不清理，机组
 * 永远没有模型；只能靠 FSD 重连清空玩家表才会再试。 */
#define AI_PENDING_TIMEOUT_SEC 6.0

/* 创建被"外部条件"挡住的原因（不是机型匹配失败）。条件恢复时必须清掉
 * retry_at/退避并立即重试，否则进港机组要等完 30s 退避才出现。 */
#define AI_BLOCK_NONE       0
#define AI_BLOCK_NO_POS     1   /* 还没有可用位置（0,0/NaN/首包未到） */
#define AI_BLOCK_RANGE      2   /* 在本机 40nm 绘制门外 */
#define AI_BLOCK_LOCAL_POS  3   /* 本机位置尚不可用（桥刚连/数据停滞） */

/* 灯光同步哨兵：对象新建后必须先全量下发一次真实状态。
 * 旧实现把"已发送状态"初始化成 0，对端灯全灭时 0==0 → 一次事件都不发，
 * 新对象就保留模拟器给它的默认灯态（夜里自动开着陆灯）。 */
#define LIGHTS_UNSYNCED      0xFFFFFFFFu

typedef struct {
    double lat, lon;   /* 度 */
    double alt;        /* 米 MSL（内部统一米，写 SimVar 时换 ft） */
    double heading, pitch, roll;
    double gs;         /* 节 */
    double agl;        /* 米；<0 = 未知 */
    int    on_ground;
    double ts;
    /* 遥测速度向量（m/s，协议轴系 +东/+上/+南）与角速度（rad/s）。
     * 只有对端发 `^` 时才有；has_vel=0 表示未知（不是零速）。 */
    double vx, vy, vz;
    double p_rate, q_rate, r_rate;
    int    has_vel;
} PositionFix;

/* AI 对象的生命周期状态 */
typedef enum {
    AI_STATE_IDLE = 0,      /* 无对象（未请求或已移除） */
    AI_STATE_PENDING,       /* 已发创建请求，等 ASSIGNED_OBJECT_ID */
    AI_STATE_ACTIVE,        /* 有有效 ObjectID，正在每帧驱动 */
    AI_STATE_FAILED         /* 创建被拒（机型不存在等），按退避重试 */
} AiState;

typedef struct {
    char callsign[24];
    char icao[8];
    char airline[8];
    char reg[16];
    char family[64];
    char spawn_tail[24];        /* 创建 AI 时用的尾号（无尾号时退呼号，保证 ATC ID 唯一） */

    /* 已生效的模型选择（用于判断是否需要重建 AI 对象） */
    char model_title[112];
    char model_livery[64];
    char model_icao[8];
    char model_airline[8];

    /* 模型变更检测的匹配缓存：目录有 1.2 万条，update_players 每帧
     * （100Hz）对每个在场玩家做一次四级匹配 —— 旧实现每帧最多 7 遍
     * 全目录扫描，是主循环最大的 CPU 热点。身份（icao/airline/reg/
     * family）与目录版本（catalog_version）都没变时直接复用上次结果。 */
    double lib_wait_since;     /* 初始加载门：开始等首选库首批条目的时刻
                                * （0 = 未在等待；上限 15s 防止干等） */
    CatalogMatch match_cache;
    char match_icao[8];
    char match_airline[8];
    char match_reg[16];
    char match_family[64];
    unsigned long match_ver;    /* 0 = 尚未匹配过（catalog_version 从 1 起） */

    /* 网络位置历史 + 当前渲染位置 */
    PositionFix fixes[FIX_MAX];
    int fix_count;
    int fix_head;
    double avg_interval;
    double cur_lat, cur_lon, cur_alt;
    double cur_heading, cur_pitch, cur_roll;
    int have_first_fix;

    double last_seen;
    double last_write;
    double last_snap_log;
    double last_parts_log;
    double last_parts_write;    /* 部件/油门上次写入时刻（10Hz 节流） */
    double last_light_write;    /* 灯上次下发时刻（周期重申） */
    double lights_refresh_at;   /* OFF→ON 刷新的点亮时刻（vPilot 2.8.4：
                                 * 创建 5s 后全灭、0.1s 后点亮真实状态）*/
    double last_range_log;      /* 上次"绘制距离外"节流日志时刻 */
    int    create_blocked;      /* AI_BLOCK_*：上次因何没创建（0=未挡） */
    double last_block_log;      /* 创建被挡原因日志节流 */
    double pending_since;       /* 创建请求发出时刻（PENDING 超时用） */
    double last_conv_ts;        /* 上次误差收敛步的时刻（帧率无关指数收敛） */
    double last_engine_write;   /* 引擎燃烧位上次下发时刻（周期重申）；
                                 * 探针回读漂移时清零 → 下一帧立刻重写 */
    double activated_at;        /* 对象分配时刻（出生沉降 AI_SPAWN_SETTLE） */
    double release_sent;        /* 上次申请 AIReleaseControl 的时刻（0=未发） */
    double released_at;         /* 移交成功时刻；宽限期以它为准（0=未成功） */
    HRESULT release_hr;         /* 上次 AIReleaseControl 结果（失败则重试） */
    double last_rebuild;        /* 上次重建时刻（AI_REBUILD_MIN_GAP 防抖） */

    /* roster 缺席计数：客户端每秒推一次权威名单，连续 3 次不含该玩家
     * 就立刻删对象（比纯 30s 超时快一个数量级，断线残影不再挂一分钟）。 */
    int    roster_mark;         /* 本轮名单里出现过（mconnect.c 解析时置 1） */
    int    roster_miss;         /* 连续未出现次数 */

    /* 对象存活探针（见文件头 AI_PROBE_* 说明） */
    int    probe_pending;       /* 已发请求、等回包 */
    double probe_sent;
    int    probe_alive_seen;    /* 累计收到的回包数（诊断） */
    int    obj_deaths;          /* 探针判定对象死亡次数（诊断） */
    int    drift_strikes;       /* 连续"对象没跟上"次数（冻结检测） */
    int    drift_ref_valid;     /* 探针窗基线有效（渲染点+回读快照已建立） */
    double drift_ref_lat;       /* 上窗回包时刻的渲染点（算期望推进） */
    double drift_ref_lon;
    double drift_rb_lat;        /* 上窗回读位置（算实际推进） */
    double drift_rb_lon;
    unsigned eng_rb_drift;      /* 累计"燃烧位回读 ≠ 想写值"次数（诊断 +
                                 * ≥AI_ENGINE_EVT_DRIFT 时升级 K 事件兜底） */
    unsigned light_rb_drift;    /* 累计"灯光掩码回读 ≠ 想写值"次数（诊断） */
    unsigned flaps_rb_drift;    /* 累计"襟翼回读 ≠ 想写值"次数（诊断，
                                 * 漂移即置 parts_sent_valid=0 触发重写） */
    unsigned spoiler_rb_drift;  /* 累计"扰流板回读 ≠ 想写值"次数（诊断） */
    unsigned atcid_rb_drift;    /* 累计"ATC ID 回读 ≠ 呼号"次数（诊断，
                                 * 漂移即置 atcid_written=0 触发重写） */

    /* AIReleaseControl 宽限期结束后的"部件/灯光/引擎全量重发"哨兵。
     * 首份 ACC（含襟翼/扰流板）几乎总在宽限期内到达，写入被模拟器静默
     * 丢弃且此后值不变 → 永远不重写（落地机襟翼/扰流板全收起的根因）。
     * 位置有探针漂移兜底，部件没有 —— 过了宽限期补一次全量。 */
    int    grace_flushed;

    /* 部件去重：只在值真的变了才写，避免 100Hz 反复写油门杆让模拟器
     * 的引擎声音不断重新起播（"一卡一卡"的另一条来源）。 */
    int      parts_sent_valid;
    int      parts_sent_gear;
    int      parts_sent_flaps;
    int      parts_sent_spoiler;
    unsigned parts_sent_engines;
    int      parts_sent_count;
    double   parts_sent_throttle;

    /* AI 对象 */
    AiState state;
    DWORD   object_id;
    DWORD   create_request_id;   /* 创建时用的 RequestID，与回包配对 */
    /* 连续「创建调用返回失败」次数（不是调用次数）：_EX1 → _EX1(空漆) →
     * 基础版是**同一次**创建尝试，只在全部失败时 +1。对象被回收/写入失败
     * 后的重建不消耗这个计数（否则暂态故障会吃满 60s 退避）。 */
    int     create_attempts;
    double  retry_at;            /* 下次允许重试的时间 */
    int     write_fail_logged;
    /* 上次 catalog_match 是否彻底未命中。只有它为真时 csl_status 的
     * missing 才算“机型库里没有”；AI 创建失败/对象被回收属暂态，
     * 会退避重试，不应报成缺模型。 */
    int     catalog_miss;
    /* 连续"目录里没匹配到"的次数：用于分级退避（1/2/4/8/15/30s）。
     * 对端机型信息常在几秒后补到，固定 30s 退避会让 AI 迟到半分钟。 */
    int     catalog_miss_count;
    /* 创建时机型目录还没扫完（先建了兜底模型）：仅供日志/诊断使用，
     * 扫完后 update 循环的 model-change 检测会自动换成 AIG/FSLTL。 */
    int     model_provisional;

    /* 远端 canonical 部件（随 roster 下发，与 XConnect 同 schema） */
    int     has_parts;
    int     has_gear;
    int     gear_down;
    int     flaps_pct;
    int     spoilers_out;
    double  throttle;         /* 0..1：远端油门（ACC throttle_ratio） */
    int     has_throttle;     /* 是否收到过 throttle_ratio（0 = 用 0.8 兜底） */
    unsigned lights;          /* bit0 beacon ... bit5 logo */
    unsigned engines_on;      /* bit0..bit7 = 1..8 号发 */
    /* 每发 RPM/N1 百分比（vPilot 3.12.0 ACC rpm；无 rpm 数据的对端
     * rpm_known=0，走油门兜底路径）。写 TURB ENG N1 用真实转速驱动
     * 风扇/螺旋桨动画。 */
    double  eng_rpm[4];       /* 0..100，对应 1..4 号发 */
    unsigned rpm_known;       /* bit0..3：该发的 rpm 已知 */
    double  static_cg_height_ft; /* 对端机模 CG 离地（ACC static_cg_height）*/
    int     has_static_cg;    /* 1 = 收到过 static_cg_height */
    int     engine_count;
    char    engine_type[4];
    char    gear_type[12];
    char    parts_source[16];
    unsigned lights_sent;     /* 已发过的灯状态，只在变化时触发事件 */
    int     parts_write_failed; /* 该 SimVar 对此 AI 不可写 → 全局禁用 */
    int     catalog_wait_logged; /* 已打过"等待机型目录"日志（只打一次，保留字段） */
    int     atcid_written;    /* 已写过 ATC ID（呼号标签，只写一次） */

    int active;
    /* 位姿抖动诊断（节流日志用）：
     *   last_pose_log   上次打 pose: 行的时间
     *   last_alt_written 上次写进 SimConnect 的高度（ft），用于抓"逐帧跳变" */
    double  last_pose_log;
    double  last_alt_written;
} Player;

extern Player g_players[PLAYER_MAX];

/* 玩家表锁（CRITICAL_SECTION，由 mconnect.c 初始化）。网络线程与主循环共用。 */
extern void* g_players_lock;

/* 追加一帧位置（网络线程调用，持锁）。
 * vx/vy/vz 与 p/q/r 为对端 `^` 携带的速度向量/角速度（协议轴系），
 * has_vel=0 表示"未知"（不是零速）。 */
void push_fix(Player* p, double lat, double lon, double alt_m,
              double heading, double pitch, double roll, double gs,
              double agl_m, int on_ground,
              double vx, double vy, double vz,
              double p_rate, double q_rate, double r_rate,
              int has_vel, double now);

/* 复位插值状态（重连/对象重建用）。keep_latest=1 时只保留最新一帧网络
 * 位置并把渲染点吸附到它；=0 时清空全部缓冲。重建必须走 keep_latest，
 * 否则 AI 会按旧 cur_* 插值回出生前的坐标。 */
void players_reset_position(Player* p, int keep_latest);

void interpolate_player(Player* p, double now);
const PositionFix* fix_at(const Player* p, int i);

/* 主循环每帧：超时清理 → 建/换 AI 对象 → 插值 → 写位置。持锁。
 * 必须在 SimConnect 派发线程（主线程）调用：SimConnect 非线程安全。 */
void update_players(double now);

/* 处理 ASSIGNED_OBJECT_ID（创建成功回包）。 */
void players_on_assigned_object(DWORD request_id, DWORD object_id);

/* 处理存活探针回包（SIMOBJECT_DATA，RequestID 落在 AI_PROBE_REQ_BASE 段）。
 * 有回包 = 该玩家 AI 对象仍然存在；同时用回包里的实际位置做漂移诊断。 */
void players_on_probe_reply(DWORD request_id, const void* data, DWORD cbData);

/* 网络线程解析完一份 roster 后调用：把本轮没出现过的玩家记一次缺席。
 * 连续缺席达到阈值即立刻删对象（不等 30s 超时）。 */
void players_roster_frame_end(void);

/* SimConnect 重连后调用：灯/引擎等"能力探测"结果全部作废，重新注册。
 * 旧实现把 tried 标记留在 1，重连后永远不会再注册 → 灯和引擎状态静默失效。 */
void players_channels_reset(void);

/* SimConnect 异步异常回调（UNRECOGNIZED_ID 风暴检测入口）。
 * 在 SimConnect 派发线程调用，非阻塞。 */
void players_on_sc_exception(unsigned long exc);

/* 移除全部 AI 对象（断开连接/退出时）。 */
void players_remove_all(void);

/* 统计：已激活对象数 / 待创建数（状态上报用）。 */
void players_stats(int* active, int* pending, int* loaded_icao_n,
                   char loaded[][8], int cap);

/* 分配一个新的创建 RequestID（全局单调，避免与回包错配）。 */
DWORD players_next_request_id(void);

/* 探针模式：--parts-probe 跳过机型目录等待门（窗口只有 12s）。 */
void players_set_probe_mode(int on);

/* 位置有效性判定（纯函数，单测直接调用）：
 * 0,0 / NaN / Inf 都是"还没拿到真实位置"，不能拿去算距离门，更不能
 * 把 AI 创建到几内亚湾。落地机组在机场附近时距离门才允许生效。 */
int players_pos_usable(double lat, double lon);
/* 本机位置是否可用于距离门：收到过帧、不过期、坐标有效。
 * age 由调用方传 datadefs_frame_age()，便于单测直接覆盖陈旧场景。 */
int players_local_pos_usable(int valid, double lat, double lon, double age);

/* AI 部件/灯光写入能力探测结果（--parts-probe 用）。 */
void players_parts_status(int* parts_writable, int* parts_tried,
                          int* lights_ok, int* lights_tried);

/* 构建 HTTP roster 快照 JSON（呼号标签 overlay 数据源，完整报文含
 * labels_on / sim / players / count），返回写入字节数。
 * players 表持锁读取；labels_on 由调用方传入（control.c 的 overlay 开关）；
 * count_out 可为 NULL。独立成函数以便用 json_parse 做合法性单元测试。 */
int players_roster_snapshot_json(char* out, int cap, int labels_on,
                                 int* count_out);

#endif /* MCONNECT_PLAYERS_H */