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
#define SNAP_DIST_M           60000.0 /* 米：跳变判定阈值（重连/重生） */
#define GROUND_CLAMP_AGL_M    8.0   /* 米：AGL 低于此值视为地面 */

/* MSFS 的 AI 飞机由模拟器持有控制权，长时间不写位置会被 AI 逻辑接管
 * （开始自己飞/滑行）。因此"心跳写入"间隔要远小于 XConnect 的 50ms 节拍
 * 能容忍的范围——这里固定 50Hz（与主循环同频）。 */
#define AI_WRITE_INTERVAL     0.02

#define FIX_MAX 6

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
#define AI_LIGHT_REASSERT    5.0   /* 秒：灯状态周期重申（对抗模拟器 AI 自动点灯） */
#define AI_SPAWN_SETTLE      0.6   /* 秒：对象分配后先沉降，再开始写位置 */
#define AI_PROBE_INTERVAL    2.0   /* 秒：每个对象探针间隔 */
#define AI_PROBE_TIMEOUT     2.5   /* 秒：探针无回包 → 判定对象已死 */
#define AI_REBUILD_MIN_GAP   4.0   /* 秒：同一玩家两次重建最小间隔（防抖） */
#define AI_PROBE_REQ_BASE    0x40000000u  /* 探针 RequestID 基址（与 1/3/4 及 1000+ 错开） */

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
    double activated_at;        /* 对象分配时刻（出生沉降 AI_SPAWN_SETTLE） */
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
    int     engine_count;
    char    engine_type[4];
    char    gear_type[12];
    char    parts_source[16];
    unsigned lights_sent;     /* 已发过的灯状态，只在变化时触发事件 */
    int     parts_write_failed; /* 该 SimVar 对此 AI 不可写 → 全局禁用 */
    int     catalog_wait_logged; /* 已打过"等待机型目录"日志（只打一次，保留字段） */
    int     atcid_written;    /* 已写过 ATC ID（呼号标签，只写一次） */

    int active;
} Player;

extern Player g_players[PLAYER_MAX];

/* 玩家表锁（CRITICAL_SECTION，由 mconnect.c 初始化）。网络线程与主循环共用。 */
extern void* g_players_lock;

/* 追加一帧位置（网络线程调用，持锁）。 */
void push_fix(Player* p, double lat, double lon, double alt_m,
              double heading, double pitch, double roll, double gs,
              double agl_m, int on_ground, double now);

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