/* MConnect — 本机飞行数据：SimConnect 数据定义、读取与 flight_data 构建。 */
#include "datadefs.h"
#include "sc.h"
#include "catalog.h"
#include "aircraftdb.h"
#include "pmdgbridge.h"
#include "wasmbridge.h"
#include "xstr.h"
#include "ini.h"

#include <stdio.h>
#include <string.h>

FlightRaw g_flight;
static int g_sim_running = 1;
static int g_flight_active_dirty = 0;   /* 状态刚变化，主循环取走后推 flight_status */
static char g_icao[16] = "";
static char g_last_title[256] = "";   /* 上次 TITLE，用于检测换机模并重新识别 ICAO */

/* 当前加载的 aircraft.cfg 里的注册号（尾号），仅作 fallback。
 *
 * 为什么不用 SimVar `ATC ID`：MSFS2024 里 ATC ID 是"ATC 呼号"语义，很多
 * 用户（尤其中国/欧陆涂装玩家）会把它改成 `,`/`.`/`-`/`1` 之类的标点，
 * 防止模拟器用它覆盖涂装画在机身上的注册号。此时 SimVar ATC ID 完全不可信。
 * 注册号的权威来源是 SimVar `LIVERY NAME`（涂装名，如
 * "Air China 'Standard' B-6236 (2025)"）；AircraftLoaded 给的 cfg 只作兜底：
 * 2024 模块化飞机的事件路径常指向 preset cfg（Fenix 默认 G-SMOL），
 * 并非当前涂装的注册号。
 *
 * 只在收到事件时重读；注册表/INI 的 mtime 不追踪（用户不会在飞行中改 cfg）。 */
static char g_cfg_registration[16] = "";
static char g_cfg_path[260] = "";

/* 最近一帧有效 flight_data 的单调时刻（-1 = 从未收到）。
 * 用于断线检测：SimConnect 管道被模拟器重启打断后，进程仍在、socket 仍在，
 * 但再没有 SIMOBJECT_DATA 投递 —— 只有数据新鲜度能发现这种"静默死亡"。 */
static double g_last_frame_tick = -1.0;

/* 本次会话见过的最大发动机台数。
 * `NUMBER OF ENGINES` 在个别 WASM 机模上偶发给 0；没有这个记忆值的话，
 * 冷舱（全部熄火）的 4 发机会被推断成 1 发（见 datadefs_build_flight_json）。
 * 换机模（TITLE 变化）与会话重置时清零。 */
static int g_max_engines_seen = 0;

/* 最近一次有效经纬度。SimConnect 在切机型/机模加载中会给 NaN/Inf，
 * sane() 的 fallback 0.0 会让上报瞬间跳到 (0,0)（几内亚湾）—— 而 Python
 * 侧僵尸帧护栏只在"身份全空"时才拦，带有效尾号的帧会照发到 (0,0)。
 * 这里保留 last-good，无效帧沿用上一帧坐标，会话重置时清空。 */
static double g_last_good_lat = 0.0;
static double g_last_good_lon = 0.0;
static int g_has_good_pos = 0;

/* GENERAL ENG COMBUSTION 是否在本机模上被证实实现。
 * XConnect 对 ENGN_running 是"存在就权威，缺了才退 N1>5"；MConnect
 * 旧代码无条件 `combustion || N1>5`，关车风车（N1>5%）会误报引擎在转。
 * 一旦任一帧看到 combustion=1 就认定该 SimVar 有效，之后只信它；
 * 从未见过的机模（WASM 未实现）继续用 N1 兜底，行为与 XP 侧一致。 */
static int g_combustion_trusted = 0;

/* ---------------- 发动机台数记忆（按 ICAO 机型码） ----------------
 *
 * 为什么还要一张表：`g_max_engines_seen` 只在**本次会话**里记住最大值，
 * 而且 TITLE 一变就清零；但玩家换涂装/重载飞机时 TITLE 会变，而台数是
 * **机型属性**，不该因此重新变成"未知"。真实现象：换到同一架 A320 后
 * WASM 机模还没就绪，`NUMBER OF ENGINES` 先给 0，桥上报 `engine_count=0`
 * 且整键省掉 `engines`，客户端只能靠机型库兜底 —— 这就是
 * "MC 还是没上报 engines" 的最后一段。
 *
 * 这里不内置机型库（那是客户端 swift 库的职责，两处数据会互相漂移），
 * 只记"本进程真读到过的事实"：同一机型第二次加载时直接用上次的值。
 * 表很小（32 条）且不做淘汰 —— 淘汰会让结果依赖加载顺序，反而难查。
 */
#define ENG_MEMO_MAX 32
static struct { char icao[8]; int n; } g_eng_memo[ENG_MEMO_MAX];
static int g_eng_memo_used = 0;

static int engines_memo_get(const char* icao) {
    int i;
    if (!icao || !icao[0]) return 0;
    for (i = 0; i < g_eng_memo_used; i++) {
        if (strcmp(g_eng_memo[i].icao, icao) == 0) return g_eng_memo[i].n;
    }
    return 0;
}

/* 记录"某机型读到过的最大台数"。对外暴露给测试；生产路径在
 * datadefs_build_flight_json() 算出最终台数后调用。
 *
 * 只升不降：台数是机型属性，偶发的偏低读数（WASM 未就绪时 4 发报 1）
 * 一旦覆盖真值，后续所有 0 帧都会被这个 1 兜底，站点长期少报。 */
void datadefs_remember_engines(const char* icao, int n) {
    int i;
    if (!icao || !icao[0] || n <= 0 || n > 4) return;
    for (i = 0; i < g_eng_memo_used; i++) {
        if (strcmp(g_eng_memo[i].icao, icao) == 0) {
            if (n > g_eng_memo[i].n) g_eng_memo[i].n = n;
            return;
        }
    }
    if (g_eng_memo_used >= ENG_MEMO_MAX) return;
    snprintf(g_eng_memo[g_eng_memo_used].icao,
             sizeof(g_eng_memo[0].icao), "%s", icao);
    g_eng_memo[g_eng_memo_used].n = n;
    g_eng_memo_used++;
}

/* 只有**连续若干帧**读到同一个非零台数才写记忆表。
 *
 * 只升不降还不够：若第一帧恰好是 WASM 未就绪的脏值（4 发机报 1），
 * 表里就永久留下 1，之后所有真实 0 帧都被兜成 1，站点 engines 长期少报。
 * 连续帧确认把"偶发一帧"挡在门外；再要求该值不低于本会话见过的最大值
 * （燃烧标志已证明有 4 号机时，脏的 1 永远通不过）。
 * 0 = 未知，不参与确认，也不推翻已记住的值。 */
#define ENG_STABLE_FRAMES 3
static int g_eng_stable_n = 0;
static int g_eng_stable_frames = 0;

static void engine_memo_reset_stability(void) {
    g_eng_stable_n = 0;
    g_eng_stable_frames = 0;
}

static void engine_memo_observe(int raw, int chosen) {
    if (raw <= 0 || raw > 4) return;
    if (raw != g_eng_stable_n) {
        g_eng_stable_n = raw;
        g_eng_stable_frames = 1;
    } else if (g_eng_stable_frames < ENG_STABLE_FRAMES) {
        g_eng_stable_frames++;
    }
    if (g_eng_stable_frames >= ENG_STABLE_FRAMES && chosen == raw &&
        raw >= g_max_engines_seen)
        datadefs_remember_engines(g_flight.icao_type, raw);
}

/* 仅供测试：清空记忆表（生产路径不需要 —— 进程退出即丢弃）。 */
void datadefs_clear_engine_memo(void) {
    memset(g_eng_memo, 0, sizeof(g_eng_memo));
    g_eng_memo_used = 0;
    engine_memo_reset_stability();
}

/* ---------------- 冻结检测（对齐 xPilot simPaused / vPilot frozen） ----------------
 *
 * MSFS 没有跨版本可靠的"暂停"SimVar（`SIM DISABLED` 在部分版本/机模上不可用），
 * 因此改用"位置/姿态/地速在 2 秒内完全不变"来判定冻结。它覆盖暂停、进菜单、
 * 回放、外部插件冻结（GSX 推车）等所有情况；真正静止停机也会命中，但那时
 * 速度本来就该是 0 —— 这恰好是我们想让对端知道的。
 *
 * 为什么必须有这个判据：冻结时 PLANE LATITUDE/VELOCITY 会停在最后一帧，
 * 客户端若照旧按 200ms 发带非零速度的 `^`，对端会一直把飞机往前推，
 * 等下一帧 @ 回来再橡皮筋拉回。vPilot 3.1.0/3.8.0 两次修的都是这个。 */
static double g_frz_sig[7];
static double g_frz_last_change = -1.0;
static int    g_frz_state = 0;

static void update_frozen(double now) {
    const double sig[7] = {
        g_flight.lat_deg, g_flight.lon_deg, g_flight.alt_msl_ft,
        g_flight.pitch_deg, g_flight.bank_deg,
        g_flight.heading_true_deg, g_flight.gs_kt
    };
    int i, changed = 0;

    for (i = 0; i < 7; i++) {
        if (fabs(sig[i] - g_frz_sig[i]) > 1e-6) { changed = 1; break; }
    }
    if (changed) {
        for (i = 0; i < 7; i++) g_frz_sig[i] = sig[i];
        g_frz_last_change = now;
        g_frz_state = 0;
        return;
    }
    if (g_frz_last_change > 0.0 && now - g_frz_last_change >= 2.0)
        g_frz_state = 1;
}

/* 世界速度（ft/s，X 北 / Y 上 / Z 东）→ 协议轴系（m/s，+东 / +上 / +南）。
 * 返回 1 表示可用；任一分量离谱（AUX 未注册、NaN、超 3 马赫）返回 0，
 * 客户端会自动退回"地速×航向"合成，不会把垃圾向量发出去。 */
static int world_velocity_ms(double* vx_east, double* vy_up, double* vz_south) {
    if (!g_flight.aux_valid) return 0;
    if (!(g_flight.vel_wx > -3000.0 && g_flight.vel_wx < 3000.0) ||
        !(g_flight.vel_wy > -3000.0 && g_flight.vel_wy < 3000.0) ||
        !(g_flight.vel_wz > -3000.0 && g_flight.vel_wz < 3000.0))
        return 0;
    *vx_east  =  g_flight.vel_wz * 0.3048;
    *vy_up    =  g_flight.vel_wy * 0.3048;
    *vz_south = -g_flight.vel_wx * 0.3048;
    return 1;
}

/* ---------------- BCD 解码 ---------------- */

/* Frequency BCD16 → MHz*1000。
 * SimConnect 返回 4 位 16 进制 BCD（0x1228 = 122.800 MHz 按 0.025 步进）。
 * 逐位取十进制数字，拼成 "1228" → 122800（MHz*1000）。
 * 注意：不能按整数直接除，BCD 每位是独立的十进制数字。 */
static int bcd16_to_mhz1000(DWORD raw) {
    unsigned d0 = (raw >> 12) & 0xF;
    unsigned d1 = (raw >> 8) & 0xF;
    unsigned d2 = (raw >> 4) & 0xF;
    unsigned d3 = raw & 0xF;
    unsigned v;
    if (d0 > 9 || d1 > 9 || d2 > 9 || d3 > 9) return 0;   /* 非 BCD（机模未提供）
                                                          * 或频率无效 */
    v = d0 * 1000u + d1 * 100u + d2 * 10u + d3;   /* 1228 */
    return (int)(v * 100u);                        /* 122800 = 122.800 MHz */
}

/* BCO16（八进制 BCD）→ 应答机 4 位码。TRANSPONDER CODE 是 BCO16，
 * 每位 3 bit 有效（0..7），0x1200|0x0234 这种字面值直接当十进制读会错。 */
static int bco16_to_squawk(DWORD raw) {
    unsigned d0 = (raw >> 12) & 0x7;
    unsigned d1 = (raw >> 8) & 0x7;
    unsigned d2 = (raw >> 4) & 0x7;
    unsigned d3 = raw & 0x7;
    return (int)(d0 * 1000 + d1 * 100 + d2 * 10 + d3);
}

/* ---------------- 数据定义 ---------------- */

/* 数据定义的字段顺序 = SIMOBJECT_DATA 里 dwData 之后的内存布局。
 * 结构体必须与此完全对应（见 FlightRaw 的读取函数）。
 * 全部使用固定宽度类型：float64（double）/ int32（DWORD）/ STRING256。 */

static HRESULT add(HANDLE h, SIMCONNECT_DATA_DEFINITION_ID def, const char* name,
                   const char* units, DWORD type) {
    return g_sc.AddToDataDefinition(h, def, name, units, type, 0.0f, SC_UNUSED);
}

/* 读字段的小工具：结构体布局与 add() 的调用顺序严格一一对应。
 * 用独立的读取结构体（而非直接 memcpy 到 FlightRaw）的原因是协议侧字段
 * 有换算（弧度→度、ft/s→fpm、BCD），并且顺序与 FlightRaw 字段顺序不同。 */
/* 通用浮点净化：NaN / Inf / 超范围一律钳回 lo..hi。
 *
 * 为什么必须做：SimConnect 在机模未加载完、变量未实现、或刚切换机型时，
 * 会给出 NaN/Inf。用 `%f` 打印出来是 `nan` / `inf` / `-nan(ind)`，
 * **都不是合法 JSON 字面量** → 客户端 `json.loads` 抛异常 → 整条
 * flight_data 被丢弃（连累所有字段）。XConnect 侧因为 NaN 丢过整个 ACC 包。
 *
 * 注意用 `!(v >= lo && v <= hi)` 而不是 `v < lo || v > hi`：
 * 前者能同时捕获 NaN（NaN 参与任何比较都是 false）。 */
static double sane(double v, double lo, double hi, double fallback) {
    if (!(v >= lo && v <= hi)) return fallback;
    return v;
}

#pragma pack(push, 1)
typedef struct {
    double lat_rad;
    double lon_rad;
    double alt_ft;
    double agl_ft;
    double alt_ind_ft;
    double pitch_rad;
    double bank_rad;
    double hdg_true_rad;
    double hdg_mag_rad;
    double gs_kt;
    double ias_kt;
    double vs_fps;
    double com1_bcd;
    double com2_bcd;
    double com3_bcd;
    double com1s_bcd;
    double com2s_bcd;
    double com3s_bcd;
    DWORD  xpdr_code;
    DWORD  xpdr_state;
    DWORD  xpdr_ident;          /* TRANSPONDER IDENT:1（Bool，瞬时脉冲） */
    DWORD  com_xmit_1;
    DWORD  com_xmit_2;
    DWORD  com_xmit_3;
    DWORD  pilot_xmit_type;
    DWORD  copilot_xmit_type;
    DWORD  com_receive_all;
    DWORD  com_status_1;          /* COM STATUS:n：0=OK 1=不存在 2=断电 3=故障 */
    DWORD  com_status_2;
    DWORD  com_status_3;
    DWORD  master_battery;
    double gear_pct;
    /* 襟翼**实际**展开（TRAILING EDGE FLAPS LEFT/RIGHT PERCENT，0..100）。
     * 不用 FLAPS HANDLE PERCENT —— 那是手柄位置，会让对端提前把襟翼画满。 */
    double flaps_left_pct;
    double flaps_right_pct;
    double throttle_pct;
    double spoilers_pct;
    DWORD  lt_landing;
    DWORD  lt_taxi;
    DWORD  lt_nav;
    DWORD  lt_beacon;
    DWORD  lt_strobe;
    DWORD  on_ground;
    DWORD  num_engines;
    double n1_1;
    double n1_2;
    double n1_3;
    double n1_4;
    /* 引擎燃烧标志（GENERAL ENG COMBUSTION:1..4，Bool）。
     * swift（VATSIM 客户端）的引擎开关判定就用它：N1 对活塞机恒 0，
     * 只看 N1 会把活塞机全部报成熄火。 */
    DWORD  eng_comb_1;
    DWORD  eng_comb_2;
    DWORD  eng_comb_3;
    DWORD  eng_comb_4;
    char   title[256];
    char   atc_id[32];
    char   atc_airline[32];
    char   atc_model[32];
    char   atc_type[32];          /* ATC TYPE = 标准 ICAO 机型代码（如 B738） */
    DWORD  parking_brake;
    /* IniBuilds A350 灯光 LVar 已拆到独立定义 DEF_INI_LIGHTS。
     * 绝不能放回这里：MSFS 2020 会从主包剔除这些不被识别的字段
     * （7×double=56 字节），使整包长度校验失败、机型识别失效。 */
    /* 起落架动画位置（GEAR ANIMATION POSITION:0..2，percent 0..100）。
     * Fenix 等深度机模的起落架系统在 WASM 内实现，**只写动画位置**，
     * 不维护 GEAR TOTAL PCT EXTENDED（实测停机坪上 TOTAL 恒 0）→
     * 上报 gear_down=false，对端 CSL 起落架收起。两个来源取最大值兜底。 */
    double gear_anim_0;
    double gear_anim_1;
    double gear_anim_2;
    /* 起落架手柄（GEAR HANDLE POSITION，Bool）。swift 的本机起落架上报
     * 来源：手柄由机模系统维护，是"选择放下/收起"的状态。第三个兜底
     * 来源 —— 有的机模 TOTAL PCT 与动画都不写标准 SimVar。 */
    DWORD  gear_handle;
} FlightPkt;
#pragma pack(pop)

int datadefs_init(void) {
    HANDLE h = g_sc_handle;
    HRESULT hr = S_OK;

    if (!h) return -1;

    /* 位置与姿态：SimVar 原生是 radians，直接要 degrees 由 SimConnect 换算，
     * 少一次每帧乘法也更不容易写错。单位名 "degrees" 在所有版本都可用。 */
    hr |= add(h, DEF_FLIGHT, "PLANE LATITUDE",  "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "PLANE LONGITUDE", "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "PLANE ALTITUDE",  "feet",    SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "PLANE ALT ABOVE GROUND", "feet", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "INDICATED ALTITUDE", "feet", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "PLANE PITCH DEGREES", "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "PLANE BANK DEGREES",  "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "PLANE HEADING DEGREES TRUE",     "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "PLANE HEADING DEGREES MAGNETIC", "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "GROUND VELOCITY",    "knots",   SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "AIRSPEED INDICATED", "knots",   SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "VERTICAL SPEED",     "feet per minute", SC_DATATYPE_FLOAT64);

    /* 通信/应答机：Frequency 直接要 "MHz"，SimConnect 会做 BCD→十进制换算，
     * 省掉手写 BCD 解码（实测 2020/2024 都支持）。应答机码仍要 BCO16 原值。 */
    hr |= add(h, DEF_FLIGHT, "COM ACTIVE FREQUENCY:1",  "MHz", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "COM ACTIVE FREQUENCY:2",  "MHz", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "COM ACTIVE FREQUENCY:3",  "MHz", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "COM STANDBY FREQUENCY:1", "MHz", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "COM STANDBY FREQUENCY:2", "MHz", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "COM STANDBY FREQUENCY:3", "MHz", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "TRANSPONDER CODE:1", "BCO16", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "TRANSPONDER STATE:1", "Enum", SC_DATATYPE_INT32);
    /* IDENT 脉冲标志（SDK ModelBehaviorDefs 实证：(A:TRANSPONDER IDENT:1, Bool)）。
     * 按下 IDENT 期间为 1，模拟器自动回落（约 18s）；用于 squark 报 "Y"。 */
    hr |= add(h, DEF_FLIGHT, "TRANSPONDER IDENT:1", "Bool", SC_DATATYPE_INT32);

    /* 发射/接收选择：语音通讯必需。XVoice 靠这三组判断"飞行员在哪个频率讲话"：
     *   COM TRANSMIT:n            各台是否处于发射状态（Bool，按 1/2/3 索引）
     *   PILOT TRANSMITTER TYPE    飞行员选定的发射台（0=COM1 1=COM2 2=COM3）
     *   COM RECEIVE ALL           是否全收（部分机型/配置下才有意义） */
    hr |= add(h, DEF_FLIGHT, "COM TRANSMIT:1", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "COM TRANSMIT:2", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "COM TRANSMIT:3", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "PILOT TRANSMITTER TYPE", "Enum", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "COPILOT TRANSMITTER TYPE", "Enum", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "COM RECEIVE ALL", "Bool", SC_DATATYPE_INT32);
    /* COM STATUS:n 枚举（对齐 swift）：0=OK 1=不存在 2=断电 3=故障。
     * transmit/receive 只有在 status==0 时才算真（swift 同款判定），
     * 比 ELECTRICAL MASTER BATTERY 更精确 —— 按台区分。 */
    hr |= add(h, DEF_FLIGHT, "COM STATUS:1", "Enum", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "COM STATUS:2", "Enum", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "COM STATUS:3", "Enum", SC_DATATYPE_INT32);
    /* 音频面板供电：断电时无线电实际不可用，客户端据此显示"离线"而不是
     * 把频率当成可用（XVoice 也是同样的判断逻辑）。 */
    hr |= add(h, DEF_FLIGHT, "ELECTRICAL MASTER BATTERY", "Bool", SC_DATATYPE_INT32);

    /* 构型 */
    /* 起落架：TOTAL PCT EXTENDED 是**实际**放下比例（0..100），与 XConnect
     * 用 flightmodel2/gear/deploy_ratio 的语义一致，可直接当 gear_ratio。 */
    hr |= add(h, DEF_FLIGHT, "GEAR TOTAL PCT EXTENDED", "Percent Over 100", SC_DATATYPE_FLOAT64);
    /* 襟翼：**必须用实际展开，不能用 FLAPS HANDLE PERCENT（手柄位置）**。
     *
     * 手柄一拨到 FULL，`FLAPS HANDLE PERCENT` 立刻变成 100，但襟翼要几秒
     * 才真正放到全展。若报手柄位置，对端 CSL 会在你还没放完时就把襟翼
     * 画到全开，与模拟器画面不符 —— 这与 XConnect 侧同一个问题
     * （那边用的是 X-Plane 的 flap_system_deploy_ratio 而非 flap_handle_*）。
     *
     * MSFS 的 `TRAILING EDGE FLAPS LEFT/RIGHT PERCENT` 才是实际偏转百分比。
     * 取左右平均（多数机型左右同步，某些故障/差动会不同）。 */
    hr |= add(h, DEF_FLIGHT, "TRAILING EDGE FLAPS LEFT PERCENT", "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "TRAILING EDGE FLAPS RIGHT PERCENT", "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "GENERAL ENG THROTTLE LEVER POSITION:1", "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "SPOILERS HANDLE POSITION", "Percent Over 100", SC_DATATYPE_FLOAT64);

    /* 灯光（Bool → int32） */
    hr |= add(h, DEF_FLIGHT, "LIGHT LANDING", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "LIGHT TAXI",    "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "LIGHT NAV",     "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "LIGHT BEACON",  "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "LIGHT STROBE",  "Bool", SC_DATATYPE_INT32);

    hr |= add(h, DEF_FLIGHT, "SIM ON GROUND", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "NUMBER OF ENGINES", "Number", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "TURB ENG N1:1", "Percent", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "TURB ENG N1:2", "Percent", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "TURB ENG N1:3", "Percent", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "TURB ENG N1:4", "Percent", SC_DATATYPE_FLOAT64);
    /* 引擎燃烧标志（Bool）。swift 判引擎开/关用的是它而非 N1 ——
     * N1 只对涡轮机有意义，活塞机 N1 恒 0（只看 N1 全部报熄火）。 */
    hr |= add(h, DEF_FLIGHT, "GENERAL ENG COMBUSTION:1", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "GENERAL ENG COMBUSTION:2", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "GENERAL ENG COMBUSTION:3", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT, "GENERAL ENG COMBUSTION:4", "Bool", SC_DATATYPE_INT32);

    /* 机型/尾号/涂装：字符串必须显式给 STRING256（不同长度会错位）。
     * units 参数：字符串 SimVar **不能传 "NULL" 字符串**——实测 MSFS 2020
     * 真机会抛 NAME_UNRECOGNIZED（官方论坛同例确认），必须传**空串**。
     * 数值字段尺寸不受影响（SimConnect 按变量自身类型返回），但字符串
     * 一旦被拒整个定义的包体就少 352 字节，主遥测直接解析失败。 */
    hr |= add(h, DEF_FLIGHT, "TITLE",       "", SC_DATATYPE_STRING256);
    hr |= add(h, DEF_FLIGHT, "ATC ID",      "", SC_DATATYPE_STRING32);
    hr |= add(h, DEF_FLIGHT, "ATC AIRLINE", "", SC_DATATYPE_STRING32);
    hr |= add(h, DEF_FLIGHT, "ATC MODEL",   "", SC_DATATYPE_STRING32);
    /* ATC TYPE = 标准 ICAO 机型代码（B738/A320…）。swift 的机型匹配首选
     * 来源；识别链里排在 ATC MODEL 之前（ATC MODEL 经常是 "A20N" 这类
     * 非标名或 "ATCCOM" 占位，ATC TYPE 几乎总是规范 ICAO）。 */
    hr |= add(h, DEF_FLIGHT, "ATC TYPE",    "", SC_DATATYPE_STRING32);

    hr |= add(h, DEF_FLIGHT, "BRAKE PARKING POSITION", "Bool", SC_DATATYPE_INT32);

    /* 注意：IniBuilds A350 灯光 LVar 不放在这个定义里，见
     * datadefs_register_ini_lights() / DEF_INI_LIGHTS 的说明。
     * MSFS 2020 的 SimConnect 会从主包剔除 calculator 变量（L:...），
     * 混在这里会让主遥测整包被长度检查丢弃、机型识别失效。 */

    /* 起落架动画位置（0..100，3 个支柱：前/左/右）。
     * 与上面 GEAR TOTAL PCT EXTENDED 互补：Fenix 等 WASM 起落架只写
     * GEAR ANIMATION POSITION，TOTAL PCT 恒 0；默认机两者一致。
     * 合并取最大值，见 on_simobject_data 里的 gear_ratio 计算。
     * 索引比支柱数多的机模恒返回 0，不影响 max。 */
    hr |= add(h, DEF_FLIGHT, "GEAR ANIMATION POSITION:0", "percent", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "GEAR ANIMATION POSITION:1", "percent", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT, "GEAR ANIMATION POSITION:2", "percent", SC_DATATYPE_FLOAT64);
    /* 起落架手柄（Bool，swift 的本机起落架上报来源）。第三个兜底来源。 */
    hr |= add(h, DEF_FLIGHT, "GEAR HANDLE POSITION", "Bool", SC_DATATYPE_INT32);

    if (FAILED(hr)) {
        xc_logf("datadefs: AddToDataDefinition failed hr=0x%08lx",
                (unsigned long)hr);
        return -1;
    }

    /* SIM_FRAME 而非 VISUAL_FRAME：AI 飞机位置也由同一循环驱动，
     * 两者同频才不会出现"本机 60fps、他机 30fps"的错配。
     * 用 CHANGED 会漏掉"数值不变但状态需重发"的场景（例如悬停直升机），
     * 而 5Hz 的数据量（约 400 字节）在本地回环上可忽略，故用 DEFAULT。 */
    hr = g_sc.RequestDataOnSimObject(g_sc_handle, REQ_FLIGHT, DEF_FLIGHT,
                                     SC_OBJECT_ID_USER, SC_PERIOD_SIM_FRAME,
                                     SC_DATA_REQUEST_FLAG_DEFAULT, 0, 0, 0);
    if (FAILED(hr)) {
        xc_logf("datadefs: RequestDataOnSimObject failed hr=0x%08lx",
                (unsigned long)hr);
        return -1;
    }

    xc_logf("datadefs: flight definition ready (%d bytes)", (int)sizeof(FlightPkt));
    return 0;
}

/* ---------------- AI 位置写入定义 ---------------- */

int datadefs_register_ai(void) {
    HANDLE h = g_sc_handle;
    HRESULT hr = S_OK;

    if (!h) return -1;

    /* 直接映射到 SIMCONNECT_DATA_INITPOSITION 之外的运行时位置 SimVar。
     * 写这些变量即可让 AI 飞机移动（aircraft 由 AI 系统持有控制权）。 */
    hr |= add(h, DEF_AI_POS, "PLANE LATITUDE",  "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "PLANE LONGITUDE", "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "PLANE ALTITUDE",  "feet",    SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "PLANE PITCH DEGREES", "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "PLANE BANK DEGREES",  "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "PLANE HEADING DEGREES TRUE", "degrees", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "SIM ON GROUND", "Bool", SC_DATATYPE_FLOAT64);
    /* 速度必须一起写：只改位置不给速度，AI 系统会按"被瞬移"处理并抖动/回跳。
     * 同时给 WORLD 与 BODY 两套，2020/2024 对哪套生效不完全一致，两套都写
     * 能保证任一版本都有平滑运动。 */
    hr |= add(h, DEF_AI_POS, "VELOCITY WORLD X", "feet per second", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "VELOCITY WORLD Y", "feet per second", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "VELOCITY WORLD Z", "feet per second", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "VELOCITY BODY X", "feet per second", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "VELOCITY BODY Y", "feet per second", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_AI_POS, "VELOCITY BODY Z", "feet per second", SC_DATATYPE_FLOAT64);

    if (FAILED(hr)) {
        xc_logf("datadefs: AI definition failed hr=0x%08lx", (unsigned long)hr);
        return -1;
    }
    xc_logf("datadefs: AI pose definition ready (%d bytes)", (int)sizeof(AiPoseRaw));
    return 0;
}

/* ---------------- 应答机模式写入定义 ---------------- */

/* TRANSPONDER STATE 是少数**可写**的无线电类 SimVar（其余频率/码都是只读，
 * 只能走事件）。反向控制设置模式时用 SetDataOnSimObject 写它。
 * 单独一个定义 ID，避免与 AI 位置定义混用（cbUnitSize 不同）。 */
int datadefs_register_xpdr(void) {
    HRESULT hr;

    if (!g_sc_handle) return -1;
    hr = add(g_sc_handle, DEF_XPNDR_STATE, "TRANSPONDER STATE:1", "Enum",
             SC_DATATYPE_FLOAT64);
    if (FAILED(hr)) {
        xc_logf("datadefs: xpdr state definition failed hr=0x%08lx",
                (unsigned long)hr);
        return -1;
    }
    xc_logf("datadefs: xpdr state definition ready");
    return 0;
}

/* ---------------- AI 部件写入定义 ---------------- */

/* 与 XConnect 的 CSL 动画不同，MSFS 的 AI 对象只能通过 SetDataOnSimObject
 * 写少数几个 SimVar。这里选的都是 SimConnect 明确可写的手柄/输入量：
 *   GEAR HANDLE POSITION / TRAILING EDGE FLAPS .. PERCENT /
 *   SPOILERS HANDLE POSITION / GENERAL ENG THROTTLE LEVER POSITION:n
 * 注册成功不等于对某个 AI 对象可写；真正写在 players.c 里检查 HRESULT，
 * 失败一次即全局禁用部件写入并打日志（避免每帧刷屏）。 */
int datadefs_register_ai_parts(void) {
    HRESULT hr = S_OK;

    if (!g_sc_handle) return -1;

    hr |= add(g_sc_handle, DEF_AI_PARTS, "GEAR HANDLE POSITION",
              "Bool", SC_DATATYPE_FLOAT64);
    hr |= add(g_sc_handle, DEF_AI_PARTS, "TRAILING EDGE FLAPS LEFT PERCENT",
              "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(g_sc_handle, DEF_AI_PARTS, "TRAILING EDGE FLAPS RIGHT PERCENT",
              "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(g_sc_handle, DEF_AI_PARTS, "SPOILERS HANDLE POSITION",
              "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(g_sc_handle, DEF_AI_PARTS, "GENERAL ENG THROTTLE LEVER POSITION:1",
              "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(g_sc_handle, DEF_AI_PARTS, "GENERAL ENG THROTTLE LEVER POSITION:2",
              "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(g_sc_handle, DEF_AI_PARTS, "GENERAL ENG THROTTLE LEVER POSITION:3",
              "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(g_sc_handle, DEF_AI_PARTS, "GENERAL ENG THROTTLE LEVER POSITION:4",
              "Percent Over 100", SC_DATATYPE_FLOAT64);

    if (FAILED(hr)) {
        xc_logf("datadefs: AI parts definition failed hr=0x%08lx",
                (unsigned long)hr);
        return -1;
    }
    xc_logf("datadefs: AI parts definition ready (%d bytes)",
            (int)sizeof(AiPartsRaw));
    return 0;
}

void datadefs_fill_ai_parts(AiPartsRaw* out, int gear_down,
                            int flaps_pct, int spoilers_out,
                            unsigned engines_mask, int engine_count,
                            double throttle_ratio,
                            unsigned rpm_known, const double* eng_rpm) {
    int i;
    if (!out) return;
    memset(out, 0, sizeof(*out));
    out->gear_handle = gear_down ? 1.0 : 0.0;
    if (flaps_pct < 0) flaps_pct = 0;
    if (flaps_pct > 100) flaps_pct = 100;
    out->flaps_left = out->flaps_right = (double)flaps_pct / 100.0;
    out->spoilers = spoilers_out ? 1.0 : 0.0;
    /* 远端油门：直接写 AI 的油门杆（对端推油门 → 本端 AI 引擎声音/推力变化）。
     *
     * 每发优先级：ACC 带转速百分比（vPilot 3.12.0 / swift 0.16.0
     * rpm_pct，swift 已验证"AI 不能直写转速，接收端写油门杆推导"）→
     * 按 rpm_pct 过原点线性映射（rpm/70 → 0..1，70%+ 即满杆，怠速为 0
     * 不推油门）；没带 rpm 的发用 throttle_ratio；未上报（<0）维持
     * 0.8 兜底：运转中的引擎有一点推力观感，比恒 0 的"熄火样"合理。 */
    if (throttle_ratio < 0.0) throttle_ratio = 0.8;
    if (throttle_ratio > 1.0) throttle_ratio = 1.0;
    if (engine_count < 1) {
        /* 档案未知时按实测掩码最高位推断，不再默认 2 发 */
        for (i = 4; i >= 1; --i)
            if (engines_mask & (1u << (i - 1))) { engine_count = i; break; }
    }
    if (engine_count > 4) engine_count = 4;
    for (i = 0; i < engine_count; ++i) {
        if (!(engines_mask & (1u << i))) { out->throttle[i] = 0.0; continue; }
        if ((rpm_known & (1u << i)) && eng_rpm) {
            double t = eng_rpm[i] / 70.0;
            if (t < 0.0) t = 0.0;
            if (t > 1.0) t = 1.0;
            out->throttle[i] = t;
        } else {
            out->throttle[i] = throttle_ratio;
        }
    }
}

/* LIGHT ON STATES 位定义（与 SimConnect SDK 的 Lights 枚举一致）。
 * 读写共用：读取侧用于 AUX 遥测，写入侧用于 DEF_AI_LIGHTS 掩码。 */
#define LT_BIT_NAV     0
#define LT_BIT_BEACON  1
#define LT_BIT_LANDING 2
#define LT_BIT_TAXI    3
#define LT_BIT_STROBE  4
#define LT_BIT_RECOG   6
#define LT_BIT_WING    7
#define LT_BIT_LOGO    8
#define LT_BIT_CABIN   9

/* ---------------- AI 灯光总线 / 发动机燃烧位 ---------------- */

/* 本项目的 6 位灯掩码（bit0 beacon … bit5 logo）→ MSFS LIGHT ON STATES 位。
 * 位定义见上方 LT_BIT_*（FSX/MSFS SDK 的 Lights 枚举）。 */
static long lights_to_mask(unsigned light_bits)
{
    long m = 0;
    if (light_bits & (1u << 0)) m |= 1L << LT_BIT_BEACON;
    if (light_bits & (1u << 1)) m |= 1L << LT_BIT_LANDING;
    if (light_bits & (1u << 2)) m |= 1L << LT_BIT_TAXI;
    if (light_bits & (1u << 3)) m |= 1L << LT_BIT_NAV;
    if (light_bits & (1u << 4)) m |= 1L << LT_BIT_STROBE;
    if (light_bits & (1u << 5)) m |= 1L << LT_BIT_LOGO;
    return m;
}

/* LIGHT ON STATES 掩码（LT_BIT_*）→ 本项目 6 位灯掩码（bit0 beacon…bit5 logo）。
 * lights_to_mask 的逆变换，探针回读比对用：只映射我们控制的 6 位，
 * RECOG/WING/CABIN 等机模自设位忽略（否则永远"漂移"）。 */
unsigned datadefs_lights_from_mask(long mask)
{
    unsigned b = 0;
    if (mask & (1L << LT_BIT_BEACON))  b |= 1u << 0;
    if (mask & (1L << LT_BIT_LANDING)) b |= 1u << 1;
    if (mask & (1L << LT_BIT_TAXI))    b |= 1u << 2;
    if (mask & (1L << LT_BIT_NAV))     b |= 1u << 3;
    if (mask & (1L << LT_BIT_STROBE))  b |= 1u << 4;
    if (mask & (1L << LT_BIT_LOGO))    b |= 1u << 5;
    return b;
}

int datadefs_register_ai_lights(void) {
    HRESULT hr;
    if (!g_sc_handle) return -1;
    hr = add(g_sc_handle, DEF_AI_LIGHTS, "LIGHT ON STATES", "Mask",
             SC_DATATYPE_INT32);
    if (FAILED(hr)) {
        xc_logf("datadefs: AI lights definition failed hr=0x%08lx "
                "(light mask channel disabled)", (unsigned long)hr);
        return -1;
    }
    xc_logf("datadefs: AI lights definition ready (%d bytes)",
            (int)sizeof(AiLightsRaw));
    return 0;
}

int datadefs_write_ai_lights(DWORD object_id, unsigned mask) {
    AiLightsRaw raw;
    HRESULT hr;
    if (!g_sc_handle || !g_sc.SetDataOnSimObject || !object_id) return -1;
    raw.light_mask = lights_to_mask(mask);
    hr = g_sc.SetDataOnSimObject(g_sc_handle, DEF_AI_LIGHTS,
                                 object_id, SC_DATA_SET_FLAG_DEFAULT, 1,
                                 (DWORD)sizeof(AiLightsRaw), &raw);
    return SUCCEEDED(hr) ? 0 : 1;
}

int datadefs_register_ai_engine(void) {
    HRESULT hr = S_OK;
    int i;
    if (!g_sc_handle) return -1;
    for (i = 1; i <= 4; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "GENERAL ENG COMBUSTION:%d", i);
        hr |= add(g_sc_handle, DEF_AI_ENGINE, name, "Bool", SC_DATATYPE_INT32);
    }
    if (FAILED(hr)) {
        xc_logf("datadefs: AI engine definition failed hr=0x%08lx "
                "(engine on/off channel disabled)", (unsigned long)hr);
        return -1;
    }
    xc_logf("datadefs: AI engine definition ready (%d bytes)",
            (int)sizeof(AiEngineRaw));
    return 0;
}

int datadefs_write_ai_engines(DWORD object_id, unsigned engines_on,
                              int engine_count) {
    AiEngineRaw raw;
    HRESULT hr;
    int i;
    if (!g_sc_handle || !g_sc.SetDataOnSimObject || !object_id) return -1;
    /* 台数未知时从掩码的最高置位推导：对端 ACC 有 4 发全开（0xF）但
     * engine_count=0 时，旧代码只写 combustion[0]，其余 3 台静默熄火。
     * 与 datadefs_fill_ai_parts() 的推导口径一致。 */
    if (engine_count < 1) {
        int hi = 0, i;
        for (i = 3; i >= 0; --i) {
            if (engines_on & (1u << i)) { hi = i + 1; break; }
        }
        engine_count = hi > 0 ? hi : 1;
    }
    if (engine_count > 4) engine_count = 4;
    memset(&raw, 0, sizeof(raw));
    for (i = 0; i < engine_count; ++i)
        raw.combustion[i] = (engines_on & (1u << i)) ? 1 : 0;
    hr = g_sc.SetDataOnSimObject(g_sc_handle, DEF_AI_ENGINE,
                                 object_id, SC_DATA_SET_FLAG_DEFAULT, 1,
                                 (DWORD)sizeof(AiEngineRaw), &raw);
    return SUCCEEDED(hr) ? 0 : 1;
}

int datadefs_register_ai_probe(void) {
    HRESULT hr = S_OK;
    int i;
    if (!g_sc_handle) return -1;
    hr |= add(g_sc_handle, DEF_AI_PROBE, "PLANE LATITUDE",  "degrees",
              SC_DATATYPE_FLOAT64);
    hr |= add(g_sc_handle, DEF_AI_PROBE, "PLANE LONGITUDE", "degrees",
              SC_DATATYPE_FLOAT64);
    for (i = 1; i <= 4; ++i) {
        char name[64];
        snprintf(name, sizeof(name), "GENERAL ENG COMBUSTION:%d", i);
        hr |= add(g_sc_handle, DEF_AI_PROBE, name, "Bool", SC_DATATYPE_INT32);
    }
    hr |= add(g_sc_handle, DEF_AI_PROBE, "LIGHT ON STATES", "Mask",
              SC_DATATYPE_INT32);
    /* 襟翼/扰流板回读：DEF_AI_PARTS 写入是否生效的直接证据（落地机
     * 襟翼/扰流板全收起 = 首份 ACC 在宽限期内写入被丢弃且永不重写）。
     * 顺序必须与 AiProbeRaw 尾部字段一致。 */
    hr |= add(g_sc_handle, DEF_AI_PROBE, "TRAILING EDGE FLAPS LEFT PERCENT",
              "Percent Over 100", SC_DATATYPE_FLOAT64);
    hr |= add(g_sc_handle, DEF_AI_PROBE, "SPOILERS HANDLE POSITION",
              "Percent Over 100", SC_DATATYPE_FLOAT64);
    /* ATC ID 回读：呼号标签（MSFS 内置机模标签显示的就是它）的生效性验证。
     * ATC ID 只写一次（atcid_written），而首次写入恰在 AIReleaseControl
     * 宽限期内 → 被静默丢弃后永不重写，标签永不显示。回读漂移即重写。 */
    hr |= add(g_sc_handle, DEF_AI_PROBE, "ATC ID",
              "", SC_DATATYPE_STRING32);   /* 字符串 units 必须为空串 */
    if (FAILED(hr)) {
        xc_logf("datadefs: AI probe definition failed hr=0x%08lx "
                "(部件回读不可用，探针退回仅位置)", (unsigned long)hr);
        return -1;
    }
    xc_logf("datadefs: AI probe definition ready (%d bytes)",
            (int)sizeof(AiProbeRaw));
    return 0;
}

/* ---------------- 辅助遥测（可选字段，失败不影响主遥测） ----------------
 *
 * flight_id / COM RECEIVE:n / 扩展灯光（LOGO/WING/RECOGNITION/CABIN）。
 * 与 XConnect flight_data 字段集对齐（功能对等修复）。
 * 全部 Bool/String 类型简单字段；任何一项注册失败则整体放弃 AUX
 * （这些字段在报文里填 0/空串，客户端按"未上报"处理）。 */
#pragma pack(push, 1)
typedef struct {
    char   flight_id[32];    /* ATC FLIGHT NUMBER（String32） */
    DWORD  com_recv_1;
    DWORD  com_recv_2;
    DWORD  com_recv_3;
    DWORD  lt_logo;
    DWORD  lt_wing;
    DWORD  lt_recog;
    DWORD  lt_cabin;
    /* LIGHT ON STATES 位掩码（单位 Mask）。深度机模（PMDG/Fenix/iFly/A2A…）
     * 不维护逐个 `LIGHT LANDING/BEACON…` 的 Bool，但绝大多数会用模拟器
     * 自己的灯光总线（这个掩码）。位定义（FSX/MSFS SDK）：
     *   0 NAV 1 BEACON 2 LANDING 3 TAXI 4 STROBE 5 PANEL
     *   6 RECOGNITION 7 WING 8 LOGO 9 CABIN
     * 放在 AUX 末尾：DEF_FLIGHT 主包长度不变（主包有 780/724 字节硬校验，
     * 不能随便加字段），AUX 失败也只是退回"逐灯 Bool"。 */
    DWORD  lt_states;
    /* ---- 位置保真组（追加在 AUX 末尾，主包长度不变）----
     * VELOCITY WORLD X/Y/Z：MSFS 世界速度 ft/s（X 北 / Y 上 / Z 东）。
     * PRESSURE ALTITUDE：压力高度 ft，`@` 第 10 字段的基准。
     * 注意 #pragma pack(1)：SimConnect 的回包就是"按声明顺序、各类型原长"
     * 紧排，所以这里**不能**插入任何手动对齐填充，否则后续 double 全部
     * 提前 4 字节读到错位数据。 */
    double vel_wx;
    double vel_wy;
    double vel_wz;
    double press_alt_ft;
} FlightAuxPkt;
#pragma pack(pop)

/* LIGHT ON STATES 的位定义已提到文件上方（读写共用，见 LT_BIT_*）。

/* 逐灯 Bool ∨ 掩码位：只增不减。
 * 为什么用"或"而不是"以掩码为准"：掩码在部分机模上恒 0（不实现），
 * 这时必须保留逐灯读数；掩码有效时它比逐灯更接近实际观感。 */
static int light_or_mask(int per_light, int bit) {
    if (per_light) return 1;
    return (g_flight.light_mask >> bit) & 1u;
}

static int g_aux_valid = 0;   /* AUX 注册成功且收到过数据 */
static int g_livery_def_ok = 0; /* LIVERY NAME 定义是否注册成功 */

/* LIVERY NAME 读取（注册号权威来源，MSFS2024 涂装名里带注册号 token）。
 * 独立定义：2020 不认这个 SimVar 时 AddToDataDefinition 只影响本定义，
 * 主遥测 DEF_FLIGHT 完全不受牵连（与 AUX / INI_LIGHTS 同策略）。 */
typedef struct {
    char value[256];
} LiveryNamePkt;

/* 只发一次"读取当前 LIVERY NAME"请求；定义本身不能重复 Add（会追加字段）。
 * 换机模、AircraftLoaded 以及 1Hz 兜底都调它，否则 SC_PERIOD_ONCE 只在
 * 连接时读一次，换机后 g_flight.livery_name 会一直挂着上一架飞机的尾号。 */
void datadefs_refresh_livery_name(void) {
    HRESULT hr;
    if (!g_sc_handle || !g_livery_def_ok || !g_sc.RequestDataOnSimObject)
        return;
    hr = g_sc.RequestDataOnSimObject(g_sc_handle, REQ_LIVERY_NAME,
                                     DEF_LIVERY_NAME, SC_OBJECT_ID_USER,
                                     SC_PERIOD_ONCE,
                                     SC_DATA_REQUEST_FLAG_DEFAULT, 0, 0, 0);
    if (FAILED(hr))
        xc_logf("[reg] LIVERY NAME 请求失败 hr=0x%08lx", (unsigned long)hr);
}

void datadefs_register_livery_name(void) {
    HRESULT hr;
    if (!g_sc_handle) return;
    hr = add(g_sc_handle, DEF_LIVERY_NAME, "LIVERY NAME", "",
             SC_DATATYPE_STRING256);
    if (FAILED(hr)) {
        g_livery_def_ok = 0;
        xc_logf("[reg] LIVERY NAME 定义失败 hr=0x%08lx（退回 cfg/ATC ID）",
                (unsigned long)hr);
        return;
    }
    g_livery_def_ok = 1;
    datadefs_refresh_livery_name();
}
static void on_livery_name(const void* pkt, DWORD cbData) {
    const SC_RECV_SIMOBJECT_DATA* d = (const SC_RECV_SIMOBJECT_DATA*)pkt;
    const LiveryNamePkt* p;
    char buf[256];
    if (cbData < sizeof(SC_RECV_SIMOBJECT_DATA) - sizeof(DWORD) +
                 sizeof(LiveryNamePkt)) return;
    p = (const LiveryNamePkt*)&d->dwData;
    {
        int n = 0;
        while (n < (int)sizeof(p->value) && n < (int)sizeof(buf) - 1 &&
               p->value[n]) { buf[n] = p->value[n]; n++; }
        buf[n] = '\0';
        while (n > 0 && buf[n - 1] == ' ') buf[--n] = '\0';
    }
    if (strcmp(buf, g_flight.livery_name) != 0) {
        snprintf(g_flight.livery_name, sizeof(g_flight.livery_name), "%s", buf);
        xc_infof("[reg] LIVERY NAME = \"%s\"", buf);
    }
}

int datadefs_register_aux(void) {
    HANDLE h = g_sc_handle;
    HRESULT hr = S_OK;

    if (!h) return -1;
    hr |= add(h, DEF_FLIGHT_AUX, "ATC FLIGHT NUMBER", "",
              SC_DATATYPE_STRING32);   /* 字符串 units 必须为空串（见上） */
    hr |= add(h, DEF_FLIGHT_AUX, "COM RECEIVE:1", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT_AUX, "COM RECEIVE:2", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT_AUX, "COM RECEIVE:3", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT_AUX, "LIGHT LOGO",        "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT_AUX, "LIGHT WING",        "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT_AUX, "LIGHT RECOGNITION", "Bool", SC_DATATYPE_INT32);
    hr |= add(h, DEF_FLIGHT_AUX, "LIGHT CABIN",       "Bool", SC_DATATYPE_INT32);
    /* 灯光总线掩码：深度机模的灯只有这里可靠（见 FlightAuxPkt 注释）。 */
    hr |= add(h, DEF_FLIGHT_AUX, "LIGHT ON STATES",   "Mask", SC_DATATYPE_INT32);
    /* ---- 位置保真组（AUX 末尾追加；顺序必须与 FlightAuxPkt 尾部一致）----
     * VELOCITY WORLD：模拟器给的真实速度向量（ft/s），不要用"地速×航向"合成；
     * PRESSURE ALTITUDE：`@` 第 10 字段需要"压力高−真高"，指示高度在 QNH
     * 偏离 1013 时差出几百英尺。AUX 定义失败时这四项恒 0，客户端按未上报处理。 */
    hr |= add(h, DEF_FLIGHT_AUX, "VELOCITY WORLD X", "feet per second", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT_AUX, "VELOCITY WORLD Y", "feet per second", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT_AUX, "VELOCITY WORLD Z", "feet per second", SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_FLIGHT_AUX, "PRESSURE ALTITUDE", "feet", SC_DATATYPE_FLOAT64);
    if (FAILED(hr)) {
        xc_logf("datadefs: AUX definition failed hr=0x%08lx "
                "(flight_id/audio_sel/ext-lights disabled)",
                (unsigned long)hr);
        return -1;
    }
    hr = g_sc.RequestDataOnSimObject(g_sc_handle, REQ_FLIGHT_AUX,
                                     DEF_FLIGHT_AUX, SC_OBJECT_ID_USER,
                                     SC_PERIOD_SIM_FRAME,
                                     SC_DATA_REQUEST_FLAG_DEFAULT, 0, 0, 0);
    if (FAILED(hr)) {
        xc_logf("datadefs: AUX request failed hr=0x%08lx", (unsigned long)hr);
        return -1;
    }
    xc_logf("datadefs: aux definition ready (%d bytes)",
            (int)sizeof(FlightAuxPkt));
    return 0;
}

/* ---------------- AI ATC ID 写入（呼号标签） ---------------- */

int datadefs_register_ai_atcid(void) {
    HRESULT hr;
    if (!g_sc_handle) return -1;
    hr = add(g_sc_handle, DEF_AI_ATCID, "ATC ID", "",
             SC_DATATYPE_STRING32);   /* 字符串 units 必须为空串 */
    if (FAILED(hr)) {
        xc_logf("datadefs: ATC ID definition failed hr=0x%08lx",
                (unsigned long)hr);
        return -1;
    }
    xc_logf("datadefs: AI ATC ID definition ready");
    return 0;
}

int datadefs_write_ai_atcid(DWORD object_id, const char* callsign) {
    char buf[32];
    HRESULT hr;
    if (!g_sc_handle || !g_sc.SetDataOnSimObject || !object_id) return -1;
    memset(buf, 0, sizeof(buf));
    snprintf(buf, sizeof(buf), "%s", callsign ? callsign : "");
    hr = g_sc.SetDataOnSimObject(g_sc_handle, DEF_AI_ATCID,
                                 object_id, SC_DATA_SET_FLAG_DEFAULT, 1,
                                 (DWORD)sizeof(buf), buf);
    if (FAILED(hr)) {
        xc_logf("datadefs: AI ATC ID write failed hr=0x%08lx",
                (unsigned long)hr);
        return -1;
    }
    return 0;
}

/* ---------------- 接收解析 ---------------- */

/* 字符串字段可能不带结尾 0（SimConnect 只保证定长缓冲），统一收尾。 */
static void str_field(char* dst, int cap, const char* src, int src_len) {
    int n = 0;
    if (cap < 1) return;
    while (n < src_len && n < cap - 1 && src[n]) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
    /* 去掉尾部空格（aircraft.cfg 的 title 常带尾随空格） */
    while (n > 0 && (dst[n - 1] == ' ' || dst[n - 1] == '\t')) dst[--n] = '\0';
}

/* 频率 MHz → MHz*1000（协议单位）。3 号台在双台机型上读回 0 或 NaN。 */
static int mhz_to_mhz1000(double mhz) {
    if (!(mhz > 0.0) || mhz > 2000.0) return 0;   /* NaN / 无效 → 0（前端显示 ---） */
    return (int)(mhz * 1000.0 + 0.5);
}

/* A350 灯开关 LVar 暂存（DEF_INI_LIGHTS 每帧更新，apply_ini_lights 消费）。
 * 顺序：0=BEACON 1=LANDING 2=LOGO 3=NAV 4=STROBE 5=WING 6=NOSE */
static double g_ini_lt[7];
/* LVar 包是否真的到过。零初始化的 g_ini_lt[] 与"全部灯关闭"无法区分：
 * 2020 上 DEF_INI_LIGHTS 注册失败（或包还没到）时，旧代码每帧都把
 * 标准 SimVar 读到的灯强制清零 → 深度机模灯光全灭。没有数据就不覆盖。 */
static int g_ini_lt_valid = 0;

/* IniBuilds A350 外部灯开关 LVar（独立定义，见 DEF_INI_LIGHTS 说明）。
 *
 * A350 的灯光系统全部在机模 WASM 内实现，**不写标准 LIGHT SimVar**
 * （实测 BEACON/LOGO/WING/NAV/STROBE 拨到 ON 后标准 SimVar 仍是 false，
 * 只有部分灯走标准通道），导致上报的灯光几乎全灭。这里直接读面板
 * 开关 LVar —— 与 MobiFlight 同款 calculator 语法，无需 WASM 桥。
 *
 * 档位语义经 HubHop 全量预置核对：
 *   BEACON / LANDING / WING: 0=OFF 1=ON（2 态）
 *   LOGO:   0=OFF 1=AUTO 2=ON
 *   NAV:    0=OFF 1=NAV2 2=NAV1（1/2 两档导航灯都亮）
 *   STROBE: 0=OFF 1=AUTO 2=ON（AUTO 空中闪、地面灭）
 *   NOSE:   0=OFF 1=TAXI 2=T.O.（TAXI/T.O. 都归 taxi 位；**不并入
 *           landing**——旧版"TO 位起落架灯亮"的并灯规则会让对端把
 *           鼻灯 T.O. 误画成 LANDING，用户报告"仅开 NOSE TO LIGHT
 *           映射上 LANDING 也亮"，即此规则所致，已撤销）
 *
 * **为什么独立定义**：MSFS 2020 的 SimConnect 对 `(L:..., number)` 返回
 * NAME_UNRECOGNIZED，并从 SIMOBJECT_DATA 里剔除这些字段（7×8=56 字节）。
 * 之前混在 DEF_FLIGHT 里，主包按 780 字节硬校验 → 每帧整包丢弃 →
 * TITLE/ATC TYPE 永远读不到 → 本机机型自动识别完全失效（实测）。
 * 拆开后 LVar 读不到只丢这 7 个灯值，核心遥测与机型识别不受影响。 */
#pragma pack(push, 1)
typedef struct {
    double beacon;
    double landing;
    double logo;
    double nav;
    double strobe;
    double wing;
    double nose;
} IniLightsPkt;
#pragma pack(pop)

int datadefs_register_ini_lights(void) {
    HANDLE h = g_sc_handle;
    HRESULT hr = S_OK;

    if (!h) return -1;
    hr |= add(h, DEF_INI_LIGHTS, "(L:INI_LIGHTS_BEACON, number)",  "number",
              SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_INI_LIGHTS, "(L:INI_LIGHTS_LANDING, number)", "number",
              SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_INI_LIGHTS, "(L:INI_LIGHTS_LOGO, number)",    "number",
              SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_INI_LIGHTS, "(L:INI_LIGHTS_NAV, number)",     "number",
              SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_INI_LIGHTS, "(L:INI_LIGHTS_STROBE, number)",  "number",
              SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_INI_LIGHTS, "(L:INI_LIGHTS_WING, number)",    "number",
              SC_DATATYPE_FLOAT64);
    hr |= add(h, DEF_INI_LIGHTS, "(L:INI_LIGHTS_NOSE, number)",    "number",
              SC_DATATYPE_FLOAT64);
    if (FAILED(hr)) {
        xc_logf("datadefs: IniBuilds lights definition failed hr=0x%08lx "
                "(A350 light override disabled)", (unsigned long)hr);
        return -1;
    }
    hr = g_sc.RequestDataOnSimObject(h, REQ_INI_LIGHTS, DEF_INI_LIGHTS,
                                     SC_OBJECT_ID_USER, SC_PERIOD_SIM_FRAME,
                                     SC_DATA_REQUEST_FLAG_DEFAULT, 0, 0, 0);
    if (FAILED(hr)) {
        xc_logf("datadefs: IniBuilds lights request failed hr=0x%08lx",
                (unsigned long)hr);
        return -1;
    }
    xc_logf("datadefs: IniBuilds lights definition ready (%d bytes)",
            (int)sizeof(IniLightsPkt));
    return 0;
}

/* IniBuilds A350 外部灯覆盖。
 *
 * A350 的外部灯开关（EXT LT 面板）只驱动机模私有 LVar，标准 LIGHT
 * SimVar 大多不更新 —— 默认机/其它机模读标准 SimVar 是对的，A350 会
 * 把几乎全部灯报成 false（用户实测：BEACON/WING/LOGO/NAV/STROBE 全
 * 开，上报仍全 false）。title 含 "iniBuilds" 且 ICAO 为 A35 系
 * （A359/A35K/A35F）时改用 LVar 覆盖。
 *
 * 条件里 title 匹配在前、ICAO 在后：ICAO 反查失败时（新装涂装目录
 * 未被 catalog 收录）title 里也带 "A350" 字样，同样生效。
 *
 * 档位语义见 datadefs_register_ini_lights 的注释（HubHop 核对）。
 * AUX 遥测（LIGHT LOGO/WING 走标准 SimVar）到达时会把覆盖结果冲掉，
 * 因此 AUX 解析分支末尾也要调用本函数。 */

/* 大小写不敏感的定长比较（C 标准库无 strnicmp，自带一个） */
static int strnicmp_chk(const char* s, const char* lit, int n) {
    int i;
    for (i = 0; i < n; i++) {
        if (!s[i]) return -1;
        if ((s[i] | 0x20) != (lit[i] | 0x20)) return 1;
    }
    return 0;
}

static void apply_ini_lights(void) {
    const char* t;
    int is_ini = 0;
    int is_a35 = 0;
    int i;

    t = g_flight.title;
    if (!t[0]) return;
    /* title 含 "inibuilds"（大小写不敏感） */
    for (i = 0; t[i]; i++) {
        if ((t[i] | 0x20) == 'i' && strnicmp_chk(&t[i], "inibuilds", 9) == 0) {
            is_ini = 1;
            break;
        }
    }
    if (!is_ini) return;
    /* ICAO 前缀 A35，或 title 含 "a350"（大小写不敏感） */
    if (g_flight.icao_type[0] == 'A' && g_flight.icao_type[1] == '3' &&
        g_flight.icao_type[2] == '5') {
        is_a35 = 1;
    }
    if (!is_a35) {
        for (i = 0; t[i]; i++) {
            if ((t[i] | 0x20) == 'a' && strnicmp_chk(&t[i], "a350", 4) == 0) {
                is_a35 = 1;
                break;
            }
        }
    }
    if (!is_a35) return;
    /* 没有真实 LVar 数据时绝不覆盖标准 SimVar 的灯态。 */
    if (!g_ini_lt_valid) return;

    g_flight.light_beacon  = g_ini_lt[0] > 0.5;
    g_flight.light_landing = g_ini_lt[1] > 0.5;
    g_flight.light_taxi    = g_ini_lt[6] > 0.5;   /* TAXI 与 T.O. 都亮，不并 landing */
    g_flight.light_nav     = g_ini_lt[3] > 0.5;
    g_flight.light_logo    = g_ini_lt[2] > 0.5;
    g_flight.light_wing    = g_ini_lt[5] > 0.5;
    /* STROBE：ON 常亮；AUTO 空中闪、地面灭（与实机一致） */
    g_flight.light_strobe  = g_ini_lt[4] > 1.5 ||
                             (g_ini_lt[4] > 0.5 && !g_flight.on_ground);
}

void datadefs_on_simobject_data(const void* pkt, DWORD cbData) {
    const SC_RECV_SIMOBJECT_DATA* d = (const SC_RECV_SIMOBJECT_DATA*)pkt;
    if (d->dwRequestID == REQ_LIVERY_NAME) {
        on_livery_name(pkt, cbData);
        return;
    }
    const FlightPkt* p;
    DWORD need = (DWORD)sizeof(FlightPkt);

    if (!d) return;

    /* IniBuilds A350 灯光 LVar（独立可选定义，失败不影响主遥测）。
     * MSFS 2020 不认这些变量名，包可能永远不到达 —— 这没关系。 */
    if (d->dwRequestID == REQ_INI_LIGHTS) {
        const IniLightsPkt* q;
        if (cbData < sizeof(SC_RECV_SIMOBJECT_DATA) - sizeof(DWORD) +
                     sizeof(IniLightsPkt))
            return;
        q = (const IniLightsPkt*)&d->dwData;
        g_ini_lt[0] = sane(q->beacon,  0.0, 3.0, 0.0);
        g_ini_lt[1] = sane(q->landing, 0.0, 3.0, 0.0);
        g_ini_lt[2] = sane(q->logo,    0.0, 3.0, 0.0);
        g_ini_lt[3] = sane(q->nav,     0.0, 3.0, 0.0);
        g_ini_lt[4] = sane(q->strobe,  0.0, 3.0, 0.0);
        g_ini_lt[5] = sane(q->wing,    0.0, 3.0, 0.0);
        g_ini_lt[6] = sane(q->nose,    0.0, 3.0, 0.0);
        g_ini_lt_valid = 1;             /* 真数据到过，才允许覆盖标准灯 */
        apply_ini_lights();
        return;
    }

    /* 辅助遥测（flight_id / 收听 / 扩展灯光）单独解析 */
    if (d->dwRequestID == REQ_FLIGHT_AUX) {
        const FlightAuxPkt* a;
        if (cbData < sizeof(SC_RECV_SIMOBJECT_DATA) - sizeof(DWORD) +
                     sizeof(FlightAuxPkt))
            return;
        a = (const FlightAuxPkt*)&d->dwData;
        str_field(g_flight.flight_id, sizeof(g_flight.flight_id),
                  a->flight_id, (int)sizeof(a->flight_id));
        g_flight.com_recv[0] = a->com_recv_1 != 0;
        g_flight.com_recv[1] = a->com_recv_2 != 0;
        g_flight.com_recv[2] = a->com_recv_3 != 0;
        g_flight.light_logo  = a->lt_logo != 0;
        g_flight.light_wing  = a->lt_wing != 0;
        g_flight.light_recog = a->lt_recog != 0;
        g_flight.light_cabin = a->lt_cabin != 0;
        g_flight.light_mask  = a->lt_states;
        /* 位置保真组：世界速度（ft/s）与压力高度。NaN/离谱值一律归零，
         * 否则会顺着 JSON 流进 `^` 包，对端拿到 NaN 速度后外推直接飞出去。 */
        g_flight.vel_wx = (a->vel_wx > -3000.0 && a->vel_wx < 3000.0) ? a->vel_wx : 0.0;
        g_flight.vel_wy = (a->vel_wy > -3000.0 && a->vel_wy < 3000.0) ? a->vel_wy : 0.0;
        g_flight.vel_wz = (a->vel_wz > -3000.0 && a->vel_wz < 3000.0) ? a->vel_wz : 0.0;
        g_flight.press_alt_ft = (a->press_alt_ft > -3000.0 &&
                                 a->press_alt_ft < 100000.0)
                                    ? a->press_alt_ft : 0.0;
        g_flight.aux_valid = 1;
        /* AUX 的标准 SimVar 会冲掉 A350 LVar 覆盖结果，补一次覆盖 */
        apply_ini_lights();
        return;
    }

    if (d->dwRequestID != REQ_FLIGHT) return;
    if (d->dwDefineID != DEF_FLIGHT) return;
    if (cbData < sizeof(SC_RECV_SIMOBJECT_DATA) - sizeof(DWORD) + need) {
        /* 数据被截断（模拟器版本字段不匹配）→ 记一次日志后忽略，
         * 绝不越界读，否则会读到随机内存并渲染出乱飞的目标。 */
        static int warned = 0;
        if (!warned) {
            warned = 1;
            xc_logf("datadefs: SIMOBJECT_DATA too short (cb=%lu need=%lu)",
                    (unsigned long)cbData, (unsigned long)need);
        }
        return;
    }
    p = (const FlightPkt*)&d->dwData;

    /* 所有浮点字段先经 sane() 消毒。
     *
     * SimConnect 在机模加载中/变量未实现/刚切机型时会吐 NaN 或 Inf。
     * 若原样塞进 `%f`，输出 `nan`/`inf` —— **非法 JSON**，客户端整包丢弃。
     * 范围取物理上可能的宽区间，只为挡住 NaN/Inf 和明显离谱的值，
     * 不做精确校验（那属于上层业务）。 */
    /* 经纬度单独走 last-good：NaN 的 fallback 0.0 与"真在 (0,0)"无法区分，
     * 但后者几乎不存在且 Python 侧本来就把它当僵尸帧 —— 一并排除。 */
    if (p->lat_rad >= -90.0 && p->lat_rad <= 90.0 &&
        p->lon_rad >= -180.0 && p->lon_rad <= 180.0 &&
        (p->lat_rad != 0.0 || p->lon_rad != 0.0)) {
        g_last_good_lat = p->lat_rad;
        g_last_good_lon = p->lon_rad;
        g_has_good_pos = 1;
    }
    if (g_has_good_pos) {
        g_flight.lat_deg = g_last_good_lat;
        g_flight.lon_deg = g_last_good_lon;
    } else {
        g_flight.lat_deg = 0.0;
        g_flight.lon_deg = 0.0;
    }
    g_flight.alt_msl_ft     = sane(p->alt_ft,  -2000.0, 100000.0,   0.0);
    g_flight.alt_agl_ft     = sane(p->agl_ft,  -2000.0, 100000.0,   0.0);
    g_flight.alt_indicated_ft = sane(p->alt_ind_ft, -2000.0, 100000.0, 0.0);
    g_flight.pitch_deg      = sane(p->pitch_rad,  -90.0,     90.0,   0.0);
    g_flight.bank_deg       = sane(p->bank_rad,  -180.0,    180.0,   0.0);
    g_flight.heading_true_deg = sane(p->hdg_true_rad, 0.0,  360.0,   0.0);
    g_flight.heading_mag_deg  = sane(p->hdg_mag_rad,  0.0,  360.0,   0.0);
    g_flight.gs_kt          = sane(p->gs_kt,        0.0,   1000.0,  0.0);
    g_flight.ias_kt         = sane(p->ias_kt,       0.0,   1000.0,  0.0);
    g_flight.vs_fpm         = sane(p->vs_fps,  -30000.0,  30000.0,  0.0);
    g_flight.com1_mhz1000 = mhz_to_mhz1000(p->com1_bcd);
    g_flight.com2_mhz1000 = mhz_to_mhz1000(p->com2_bcd);
    g_flight.com3_mhz1000 = mhz_to_mhz1000(p->com3_bcd);
    g_flight.com1_stby_mhz1000 = mhz_to_mhz1000(p->com1s_bcd);
    g_flight.com2_stby_mhz1000 = mhz_to_mhz1000(p->com2s_bcd);
    g_flight.com3_stby_mhz1000 = mhz_to_mhz1000(p->com3s_bcd);
    g_flight.transponder = bco16_to_squawk(p->xpdr_code);
    /* 应答机模式：标准 SimVar 只对默认机可靠。
     * 深度机模（FBW/Fenix/A220…）不更新 TRANSPONDER STATE，
     * 因此若机型档案给了读取表达式，用 WASM 桥读到的原生档位覆盖。
     * 详见 datadefs_apply_profile_xpdr。 */
    g_flight.xpdr_state = (int)p->xpdr_state;
    g_flight.xpdr_ident = (int)p->xpdr_ident != 0;
    datadefs_apply_profile_xpdr();
    g_flight.com_transmit[0] = p->com_xmit_1 != 0;
    g_flight.com_transmit[1] = p->com_xmit_2 != 0;
    g_flight.com_transmit[2] = p->com_xmit_3 != 0;
    /* COM STATUS:n（0=OK 1=不存在 2=断电 3=故障，对齐 swift）：
     * 只有 status==0 的台才真正可用，发射状态要 && status==0。
     * swift: com.setTransmitEnabled(comStatus == 0 && comTransmit)。
     * 缺该变量的老模拟器返回 0（=OK），不改变行为。 */
    g_flight.com_status[0] = (int)(p->com_status_1 & 0xFFFF);
    g_flight.com_status[1] = (int)(p->com_status_2 & 0xFFFF);
    g_flight.com_status[2] = (int)(p->com_status_3 & 0xFFFF);
    if (g_flight.com_status[0]) g_flight.com_transmit[0] = 0;
    if (g_flight.com_status[1]) g_flight.com_transmit[1] = 0;
    if (g_flight.com_status[2]) g_flight.com_transmit[2] = 0;
    /* 发射台枚举：0=COM1 1=COM2 2=COM3，**-1 = 未选中/未知**（与 XConnect 统一）。
     * 交叉验证逻辑见 datadefs_derive_pilot_xmit。 */
    g_flight.pilot_xmit_type =
        datadefs_derive_pilot_xmit(g_flight.com_transmit,
                                   (int)(p->pilot_xmit_type & 0xFFFF));
    g_flight.copilot_xmit_type = -1;
    {
        /* copilot 没有 COM TRANSMIT 可交叉验证，直接收窄枚举 */
        int c = (int)(p->copilot_xmit_type & 0xFFFF);
        if (c >= 0 && c <= 2) g_flight.copilot_xmit_type = c;
    }
    g_flight.com_receive_all = p->com_receive_all != 0;
    g_flight.audio_panel_on = p->master_battery != 0;
    g_flight.on_ground = p->on_ground != 0;
    /* 起落架：TOTAL PCT EXTENDED（系统状态，0..1）与 GEAR ANIMATION POSITION
     * （机模动画实际位置，percent 0..100）双来源取最大值。
     *
     * 为什么不能只用 TOTAL：Fenix 等 WASM 起落架只写动画位置，TOTAL 恒 0，
     * 停在地面也报 gear_down=false（对端 CSL 起落架收起，CSN7412 实测）。
     * 为什么敢用 max：动画位置就是玩家在模拟器里**看到的**起落架状态，
     * 两来源一致时 max 不改变结果；Fenix 场景下只有动画位置有效。
     * 各来源先过 sane() 挡 NaN/Inf（机模加载中会吐脏数据）。 */
    {
        double g = sane(p->gear_pct, 0.0, 1.0, 0.0);
        double a0 = sane(p->gear_anim_0, 0.0, 100.0, 0.0) / 100.0;
        double a1 = sane(p->gear_anim_1, 0.0, 100.0, 0.0) / 100.0;
        double a2 = sane(p->gear_anim_2, 0.0, 100.0, 0.0) / 100.0;
        double hd = (p->gear_handle != 0) ? 1.0 : 0.0;
        if (a0 > g) g = a0;
        if (a1 > g) g = a1;
        if (a2 > g) g = a2;
        if (hd > g) g = hd;
        g_flight.gear_ratio = g;
    }
    /* 左右平均；某侧缺数据（NaN 或未实现，读 0）时取另一侧。
     * MSFS 里未实现的 SimVar 通常返回 0，所以"两侧都 0"就是真的收起。 */
    {
        double l = p->flaps_left_pct;
        double r = p->flaps_right_pct;
        if (!(l >= 0.0 && l <= 100.0)) l = 0.0;
        if (!(r >= 0.0 && r <= 100.0)) r = 0.0;
        g_flight.flaps_ratio = (l + r) * 0.5;
    }
    /* 油门/扰流板也必须消毒：GENERAL ENG THROTTLE LEVER POSITION 在
     * WASM 机模未就绪时给 NaN → `%.2f` 输出 `nan` → 非法 JSON →
     * 客户端整条 flight_data 丢弃（位置/PI/ACC 全部停更）。 */
    g_flight.throttle_ratio = sane(p->throttle_pct, 0.0, 1.0, 0.0);
    g_flight.spoilers_ratio = sane(p->spoilers_pct, 0.0, 1.0, 0.0);
    g_flight.light_landing = p->lt_landing != 0;
    g_flight.light_taxi = p->lt_taxi != 0;
    g_flight.light_nav = p->lt_nav != 0;
    g_flight.light_beacon = p->lt_beacon != 0;
    g_flight.light_strobe = p->lt_strobe != 0;
    /* A350 灯光 LVar 已由 REQ_INI_LIGHTS 独立包写入 g_ini_lt[]，见文件上方。 */
    g_flight.num_engines = (int)p->num_engines;
    if (g_flight.num_engines < 0) g_flight.num_engines = 0;
    if (g_flight.num_engines > 4) g_flight.num_engines = 4;
    if (g_flight.num_engines > g_max_engines_seen)
        g_max_engines_seen = g_flight.num_engines;
    g_flight.n1_pct[0] = p->n1_1;
    g_flight.n1_pct[1] = p->n1_2;
    g_flight.n1_pct[2] = p->n1_3;
    g_flight.n1_pct[3] = p->n1_4;
    /* 引擎燃烧标志（swift 的判定来源）：N1 对活塞机恒 0，只看 N1 会把
     * 活塞机全部上报熄火。只要任一帧看到 combustion=1，就认定这个 SimVar
     * 在本机模上有效，之后以它为准（对齐 XConnect 的 ENGN_running 语义，
     * 关车风车不再误报 ON）；从未见过的机模继续走 N1>5 兜底。 */
    g_flight.eng_on[0] = p->eng_comb_1 != 0;
    g_flight.eng_on[1] = p->eng_comb_2 != 0;
    g_flight.eng_on[2] = p->eng_comb_3 != 0;
    g_flight.eng_on[3] = p->eng_comb_4 != 0;
    if (g_flight.eng_on[0] || g_flight.eng_on[1] ||
        g_flight.eng_on[2] || g_flight.eng_on[3])
        g_combustion_trusted = 1;
    /* 在转的引擎也参与"最大台数"记忆：个别机模 NUMBER OF ENGINES 恒 0，
     * 但 3/4 号发动机照样会点燃，用最高在转编号兜底。 */
    {
        int ei;
        for (ei = 3; ei >= 0; --ei) {
            if (g_flight.eng_on[ei]) {
                if (ei + 1 > g_max_engines_seen) g_max_engines_seen = ei + 1;
                break;
            }
        }
    }

    str_field(g_flight.title, sizeof(g_flight.title), p->title, sizeof(p->title));
    str_field(g_flight.atc_id, sizeof(g_flight.atc_id), p->atc_id, sizeof(p->atc_id));
    str_field(g_flight.atc_airline, sizeof(g_flight.atc_airline),
              p->atc_airline, sizeof(p->atc_airline));
    str_field(g_flight.atc_model, sizeof(g_flight.atc_model),
              p->atc_model, sizeof(p->atc_model));
    str_field(g_flight.atc_type, sizeof(g_flight.atc_type),
              p->atc_type, sizeof(p->atc_type));
    g_flight.parking_brake = p->parking_brake != 0;

    /* 检测换机模：TITLE 变化时作废上次识别结果并重新反查 ICAO。
     * 之前只在 g_icao 为空时识别，导致同一会话内换机型后 equipment 仍旧值。 */
    if (g_flight.title[0] && strcmp(g_flight.title, g_last_title) != 0) {
        snprintf(g_last_title, sizeof(g_last_title), "%s", g_flight.title);
        g_icao[0] = '\0';
        g_flight.icao_type[0] = '\0';
        g_max_engines_seen = 0;   /* 换机模：台数记忆不能跨机型复用 */
        engine_memo_reset_stability();
        /* LIVERY NAME 是 SC_PERIOD_ONCE，换机后旧值会挂着上一架的注册号。
         * 先清空（宁可暂时无尾号，也不能把旧尾号报给新机），再重新请求。 */
        g_flight.livery_name[0] = '\0';
        datadefs_refresh_livery_name();
        xc_logf("datadefs: aircraft changed -> \"%s\", re-detect ICAO",
                g_flight.title);
    }

    /* ICAO 机型识别，五级来源（逐级回退）：
     *   1. TITLE → 目录精确反查（catalog 里 icao_type_designator）
     *   2. TITLE → 关键词猜测（"FenixA320 IAE ..." 连写涂装也能认出 A320）
     *   3. ATC TYPE（标准 ICAO 代码，swift 的机型匹配首选来源）
     *   4. ATC MODEL（很多机型在这里直接给 "A20N"/"B738"）
     * 任何来源的结果都要过规范化（A350-900 → A359），并且 ATC TYPE/MODEL
     * 的通用值（"ATCCOM"/"ATCPVT"…，机模没设 icao 时 MSFS 给的占位）不算
     * 机型 —— 实测 Fenix A320 就返回 ATCCOM，老代码曾直接上报导致
     * 对端机型/涂装匹配全灭。 */
    {
        char canon[24];
        const char* norm;
        int have = 0;

        if (g_icao[0] && strncmp(g_icao, "?", 1) != 0) {
            /* 已识别（本轮 title 未变）——只需保证规范 */
            snprintf(canon, sizeof(canon), "%s", g_icao);
            have = 1;
        } else {
            const char* by_title = catalog_icao_for_title(g_flight.title);
            if (by_title && by_title[0]) {
                snprintf(canon, sizeof(canon), "%s", by_title);
                have = 1;
            } else if (g_flight.atc_type[0] &&
                       strnicmp_chk(g_flight.atc_type, "ATC", 3) != 0) {
                catalog_sanitize_icao(g_flight.atc_type, canon,
                                      (int)sizeof(canon));
                if (canon[0]) have = 1;
            } else if (g_flight.atc_model[0] &&
                       strnicmp_chk(g_flight.atc_model, "ATC", 3) != 0) {
                catalog_sanitize_icao(g_flight.atc_model, canon,
                                      (int)sizeof(canon));
                if (canon[0]) have = 1;
            }
        }
        if (have) {
            /* 最终防线：无论哪条来源，都不允许 ATC* 占位符漏出去。
             * 之前只挡了 atc_type/atc_model 两个来源，目录/内置表精确
             * 命中存有占位符的条目时会漏（Fenix A320 实测，2026-11-26）；
             * catalog 层已加防护，这里兜底全部路径。 */
            if (strnicmp_chk(canon, "ATC", 3) == 0) have = 0;
        }
        if (have) {
            norm = catalog_canonical_icao(canon);
            if (!norm) norm = canon;
            if (strncmp(g_icao, norm, sizeof(g_icao)) != 0) {
                snprintf(g_icao, sizeof(g_icao), "%s", norm);
                xc_logf("datadefs: local aircraft title=\"%s\" -> ICAO %s",
                        g_flight.title, g_icao);
            }
            snprintf(g_flight.icao_type, sizeof(g_flight.icao_type), "%s", norm);
        }
    }

    /* IniBuilds A350 外部灯 LVar 覆盖（需 ICAO 判定，见函数注释） */
    apply_ini_lights();

    /* 台数记忆已移到 datadefs_build_flight_json()：这里记的是 SimVar
     * 原始值，偶发的错误非零值（4 发机在 WASM 未就绪时报 1）会污染
     * 记忆表，反过来把后面正确的 0 帧钉死在 1 上。只在三级兜底算出的
     * 最终台数落定后才记。 */

    /* 每帧刷新新鲜度时间戳。断线检测完全依赖它 —— 必须在赋值之后、
     * 任何早退之前更新。 */
    g_last_frame_tick = xc_now_sec();

    if (!g_flight.valid) {
        g_flight.valid = 1;
        xc_logf("datadefs: first flight frame lat=%.5f lon=%.5f alt=%.0fft "
                "title=\"%s\"",
                g_flight.lat_deg, g_flight.lon_deg, g_flight.alt_msl_ft,
                g_flight.title);
    }
}

/* 推导飞行员当前发射台。见 datadefs.h 的说明。 */
int datadefs_derive_pilot_xmit(const int com_transmit[3], int raw_enum) {
    int i, active = -1, active_n = 0;

    if (raw_enum < 0 || raw_enum > 2) raw_enum = -1;

    if (com_transmit) {
        for (i = 0; i < 3; i++) {
            if (com_transmit[i]) {
                if (active < 0) active = i;
                active_n++;
            }
        }
    }

    if (active_n == 1) return active;
    if (active_n > 1) {
        if (raw_enum >= 0 && com_transmit[raw_enum]) return raw_enum;
        return active;
    }
    return raw_enum;   /* 含 -1 */
}

/* ---------------- 应答机状态：按机型档案读取 ----------------
 *
 * 问题
 * ----
 * 标准 SimVar `TRANSPONDER STATE:1` 只有**默认机**会维护。深度机模把状态
 * 存在自己的 LVar 里（FBW 的 A32NX_TRANSPONDER_MODE、Fenix 的 S_XPDR_OPERATION、
 * A220 的 A22X Transponder Mode），完全不更新那个 SimVar。
 * 结果：客户端发"设 ON"其实生效了（面板灯亮），但读回来仍是 0=Off，
 * 界面显示与实际相反 —— 这是比"写不进去"更糟的一类 bug，因为用户会以为没成功
 * 而反复点。
 *
 * 解法
 * ----
 * 1. 机型档案里的 xpdr_mode_read 给出读该机模状态的 calculator 表达式
 * 2. 用 WASM 桥的 watch 机制周期读取（槽位固定为 SLOT_XPDR_MODE，
 *    与业务槽位分开，避免冲突）
 * 3. 读到原生档位值后，用 xpdr_mode_native 反解回规范枚举
 *
 * 未装 WASM 模块时无法读取 LVar → 退回标准 SimVar（对默认机正确，
 * 对深度机模会显示过期值，属已知限制，已在档案 note 里注明）。
 */
#define SLOT_XPDR_MODE  30   /* 固定槽位：应答机模式（业务槽位从 0 起） */
#define SLOT_XPDR_CODE  31   /* 固定槽位：应答机码 */

static char g_xpdr_read_expr[2][128];   /* [0]=mode [1]=code，避免重复注册 */

/* 换机型时重置：清掉旧的读取表达式，让下次读取重新注册。 */
void datadefs_reset_profile_reads(void) {
    g_xpdr_read_expr[0][0] = '\0';
    g_xpdr_read_expr[1][0] = '\0';
}

void datadefs_apply_profile_xpdr(void) {
    const AircraftProfile* p = aircraftdb_current();
    double v = 0.0;
    PmdgXpdr pm;

    /* --- PMDG 优先 ---
     * PMDG 没有可读 LVar，也没维护标准 SimVar，唯一来源是官方 SDK 的
     * 二进制 ClientData（见 pmdgbridge.h）。它读到的模式是 SDK 原生枚举，
     * 与规范枚举**顺序不同**，必须重映射：
     *
     *   737: 0=STBY 1=ALT RPTG OFF 2=ON      3=ALT     4=TA/RA
     *   777: 0=STBY 1=ALT RPTG OFF 2=XPNDR   3=TA ONLY 4=TA/RA
     *   规范: 0=OFF  1=STBY        2=ON      3=ALT     4=TEST  5=GND
     *
     * 直接赋值会把 ALT RPTG OFF 显示成 STBY。注意 2 号和 3 号档在 737/777
     * 语义不同，但映射到规范枚举时**恰好一致**（737 的 ON/ALT 与 777 的
     * XPNDR/TA ONLY 都对应规范的 ON/ALT），因此这里无需按机型分支。 */
    if (pmdgbridge_get_xpdr(&pm)) {
        switch (pm.mode) {
        case PMDG_XPDR_STBY:    g_flight.xpdr_state = 1; break;  /* STBY */
        case PMDG_XPDR_ALT_OFF: g_flight.xpdr_state = 5; break;  /* 规范无对应档 → GND */
        case PMDG_XPDR_ON:      g_flight.xpdr_state = 2; break;  /* ON / XPNDR */
        case PMDG_XPDR_ALT:     g_flight.xpdr_state = 3; break;  /* ALT / TA ONLY */
        case PMDG_XPDR_TARA:    g_flight.xpdr_state = 4; break;  /* TA/RA → 用 TEST 档位承载 */
        default: break;
        }
        return;   /* PMDG 有效时不看其他来源，避免被过期值覆盖 */
    }

    if (!p || wasmbridge_state() != WASM_STATE_READY) return;
    if (!aircraftdb_needs_custom_read(p)) return;

    /* --- 模式 --- */
    if (p->xpdr_mode_read && p->xpdr_mode_read[0]) {
        if (strcmp(g_xpdr_read_expr[0], p->xpdr_mode_read) != 0) {
            snprintf(g_xpdr_read_expr[0], sizeof(g_xpdr_read_expr[0]), "%s",
                     p->xpdr_mode_read);
            wasmbridge_watch(p->xpdr_mode_read, SLOT_XPDR_MODE);
            xc_logf("datadefs: 应答机模式改读 %s", p->xpdr_mode_read);
        }
        if (wasmbridge_get_value(SLOT_XPDR_MODE, &v)) {
            int canon = aircraftdb_native_to_canon(p, (int)(v + 0.5));
            if (canon >= 0) {
                g_flight.xpdr_state = canon;
            }
            /* 读到未映射的值（机型档位表没覆盖到）时保留标准 SimVar 的值，
             * 不覆盖 —— 宁可显示旧值也不显示错值。 */
        }
    }

    /* --- 码 --- */
    if (p->xpdr_code_read && p->xpdr_code_read[0]) {
        if (strcmp(g_xpdr_read_expr[1], p->xpdr_code_read) != 0) {
            snprintf(g_xpdr_read_expr[1], sizeof(g_xpdr_read_expr[1]), "%s",
                     p->xpdr_code_read);
            wasmbridge_watch(p->xpdr_code_read, SLOT_XPDR_CODE);
            xc_logf("datadefs: 应答机码改读 %s", p->xpdr_code_read);
        }
        if (wasmbridge_get_value(SLOT_XPDR_CODE, &v) && v > 0.0) {
            /* LVar 里存的是十进制码（如 7000），与 g_flight.transponder 同语义 */
            int code = (int)(v + 0.5);
            if (code >= 0 && code <= 7777) g_flight.transponder = code;
        }
    }
}

/* ---------------- flight_data 构建 ---------------- */

/* N1 消毒：模拟器在发动机关车时可能给 NaN/负数/超量程；
 * JSON 里出现 "NaN" 是非法字面量，会让客户端整条报文解析失败。 */
static double n1_sane(double v) {
    if (!(v > 0.0) || v > 150.0) return 0.0;
    return v;
}

/* ---------------- 注册号（尾号）来源链 ----------------
 *
 * MSFS 侧 `ATC ID` **不是可靠的尾号**，尤其在 MSFS2024：
 *   - 2024 的 ATC ID 是"ATC 呼号"语义，很多用户把它改成 `,`/`.`/`-` 之类
 *     的标点，就是为了防止它覆盖涂装画在机身上的注册号；
 *   - 另一些机模把它留空，或写入呼号（"SJX110"）。
 * 旧代码把 `ATC ID` 直接当 registration 上报 → 站点 livery 显示标点/呼号。
 *
 * 现在的顺序（权威来源优先）：
 *   1) LIVERY NAME 里的尾号 token（src="livery"）—— 2024 涂装名的权威来源。
 *      真机实测：`LIVERY NAME = "Air China 'Standard' B-6236 (2025)"`，
 *      而同一帧 `ATC ID = "-"`（用户故意改成标点），TITLE 也不含注册号。
 *      XConnect 也是从涂装名提取尾号（livery→tailnum），两侧一致。
 *   2) ATC ID —— 形状像尾号才用（src="atc_id"）。2020 里它就是用户输入
 *      的尾号；2024 里用户常填标点，形状检查会把它挡掉；
 *   3) 当前加载 aircraft.cfg 的 [FLTSIM.N] atc_id（src="cfg"）—— 兜底。
 *      ⚠ 2024 的 AircraftLoaded 只给 preset cfg（Fenix 是默认值 G-SMOL），
 *      不是当前涂装的注册号；所以它必须排在 LIVERY NAME 之后，避免误报。
 *   4) TITLE 里的尾号 token —— 涂装标题常写 "... D-AIKI"（src="title"）；
 *   5) 都不像 → 空串，不伪造。
 *
 * 形状判定比较保守：长度 5~10；带 '-' 时短横必须紧跟 1~2 位前缀
 * （B-16101 / D-AIKI / VH-OEI）；不带短横则须同时含字母与数字
 * （N829PL / HL8082）—— "CF6-80C"/"A320NEO"/"Lufthansa" 都不算。
 * 注意 cfg 来源**只做归一化**（去引号/空白），不做 reg_like 形状判定 ——
 * 涂装的 atc_id 就是注册号本身（B-6236 / N829PL / D-AIKN），即便个别
 * 不合规形状也是涂装作者的有意选择，比标点/呼号的 ATC ID 可信得多。 */
static int reg_like(const char* s) {
    int n = 0, digit = 0, alpha = 0, dash = 0, dash_at = -1;
    const char* p = s;
    if (!s || !*s) return 0;
    for (; *p; p++) {
        const unsigned char c = (unsigned char)*p;
        if (isalnum(c)) { n++; if (isdigit(c)) digit++; else alpha++; }
        else if (c == '-') {
            n++; dash++;
            if (dash_at < 0) dash_at = (int)(p - s);
        } else return 0;
    }
    if (n < 5 || n > 10) return 0;
    /* 2026-12-01：注册号的 '-' 紧跟在国家/地区前缀后（最多两位）：
     *   B-16101 / D-AIKN / VH-OEI / 9V-SGA / A6-EQK
     * 发动机型号 `CF6-80C`、机身长度 `737-800` 的 '-' 在第 3 位以后，
     * 旧规则只看"含 '-' + 字母 + 数字"，把 CF6-80C 当成注册号上报。 */
    if (dash) {
        if (dash_at < 1 || dash_at > 2) return 0;
        return alpha > 0;                           /* B-6419 / D-AIKI */
    }
    if (!digit) return 0;
    return alpha > 0;                               /* N829PL / HL8082 */
}

/* 在 [begin,end) 范围内取第一个像尾号的 token（'-' 属于尾号）。 */
static int reg_scan_range(const char* text, size_t begin, size_t end,
                          char* out, int cap) {
    char tok[32];
    int ti = 0;
    size_t i;
    if (!text || !out || cap < 2) return 0;
    out[0] = '\0';
    for (i = begin; i <= end; i++) {
        const char c = (i < end) ? text[i] : '\0';
        const int sep = (c == '\0' || c == ' ' || c == '\t' || c == '_' ||
                         c == '\r' || c == '\n' || c == ',' || c == '(' ||
                         c == ')' || c == '[' || c == ']' || c == '/');
        if (sep) {
            int j;
            tok[ti] = '\0';
            if (reg_like(tok)) {
                for (j = 0; j < ti && j < cap - 1; j++)
                    out[j] = (char)toupper((unsigned char)tok[j]);
                out[j] = '\0';
                return 1;
            }
            ti = 0;
        } else if (ti < (int)sizeof(tok) - 1) {
            tok[ti++] = c;
        }
    }
    return 0;
}

/* 从自由文本里取注册号：先看括号里的内容（涂装名常写 `EVA Air(B-16101)`），
 * 再看整段文本。括号内是涂装作者显式标注的尾号，优先于前面的发动机型号
 * （`CF6-80c EVA Air(B-16101)` 必须取 B-16101，不能取 CF6-80C）。 */
static int reg_from_text(const char* text, char* out, int cap) {
    size_t i, n;
    if (!text || !out || cap < 2) return 0;
    out[0] = '\0';
    n = strlen(text);
    for (i = 0; i < n; i++) {
        char open = text[i];
        char close;
        size_t j;
        if (open == '(') close = ')';
        else if (open == '[') close = ']';
        else continue;
        for (j = i + 1; j < n; j++) {
            if (text[j] == close) break;
        }
        if (j < n && reg_scan_range(text, i + 1, j, out, cap)) return 1;
    }
    return reg_scan_range(text, 0, n, out, cap);
}

/* 归一化注册号：只留 [A-Z0-9-]，转大写，限长。cfg 的 atc_id 可能带
 * 引号/前后空白（ini_get 已去引号），这里再清一遍防止 JSON 转义问题。 */
static int reg_normalize(const char* raw, char* out, int cap) {
    int i, j = 0;
    if (!raw || !out || cap < 2) return 0;
    for (i = 0; raw[i] && j < cap - 1; i++) {
        const unsigned char c = (unsigned char)raw[i];
        if (isalnum(c) || c == '-') out[j++] = (char)toupper(c);
    }
    out[j] = '\0';
    return j >= 3 && j < cap;
}

/* 从 aircraft.cfg 里读涂装注册的 atc_id。
 * 2024 的 VARIATION 包 base_container 指向基准包，但本涂装自己的
 * FLTSIM.N 节就在当前 cfg 里（实测 Fenix：title 含 B-6236、atc_id=B-6236）。
 * 优先取 [FLTSIM.0] 的 atc_id；没有 FLTSIM 节则退回 [GENERAL]。 */
static int reg_from_cfg(const char* cfg_path, char* out, int cap) {
    Ini* ini;
    int found = 0;
    if (!cfg_path || !cfg_path[0] || !out || cap < 2) return 0;
    out[0] = '\0';
    ini = ini_open(cfg_path);
    if (!ini) return 0;

    ini_rewind(ini);
    {
        const char* sec;
        while (!found && (sec = ini_next_section(ini)) != NULL) {
            char raw[64];
            if (_strnicmp(sec, "FLTSIM", 6) != 0) continue;
            if (ini_get(ini, "atc_id", raw, sizeof(raw)) &&
                reg_normalize(raw, out, cap)) found = 1;
        }
    }
    if (!found) {
        char raw[64];
        if (ini_goto(ini, "GENERAL") &&
            ini_get(ini, "atc_id", raw, sizeof(raw)))
            found = reg_normalize(raw, out, cap);
    }
    ini_close(ini);
    if (!found) out[0] = '\0';
    return found;
}

void datadefs_on_aircraft_loaded(const char* cfg_path) {
    char reg[16];
    if (!cfg_path || !cfg_path[0]) return;
    /* 1Hz RequestSystemState 会重复回同一路径：路径没变就不重读文件。 */
    if (_stricmp(g_cfg_path, cfg_path) == 0) return;
    snprintf(g_cfg_path, sizeof(g_cfg_path), "%s", cfg_path);
    g_cfg_registration[0] = '\0';
    /* 换涂装/换机：LIVERY NAME 也跟着换，旧注册号必须立刻作废并重读。 */
    g_flight.livery_name[0] = '\0';
    datadefs_refresh_livery_name();
    if (reg_from_cfg(cfg_path, reg, sizeof(reg)))
        snprintf(g_cfg_registration, sizeof(g_cfg_registration), "%s", reg);
}

/* 生效尾号（静态缓冲，供 JSON 直接 %s）。src 回填来源。 */
static const char* effective_registration(const char** src) {
    static char buf[16];
    char norm[16];
    int i, j = 0;
    buf[0] = '\0';
    if (src) *src = "";

    /* 1) LIVERY NAME 里的尾号 token —— 2024 涂装注册号的权威来源。
     *    实测 "Air China 'Standard' B-6236 (2025)" → B-6236；ATC ID 却是 "-"。 */
    if (reg_from_text(g_flight.livery_name, buf, (int)sizeof(buf))) {
        if (src) *src = "livery";
        return buf;
    }

    /* 2) ATC ID（形状像尾号才用） */
    for (i = 0; g_flight.atc_id[i] && j < (int)sizeof(norm) - 1; i++) {
        const unsigned char c = (unsigned char)g_flight.atc_id[i];
        if (isalnum(c) || c == '-') norm[j++] = (char)toupper(c);
    }
    norm[j] = '\0';
    if (reg_like(norm)) {
        snprintf(buf, sizeof(buf), "%s", norm);
        if (src) *src = "atc_id";
        return buf;
    }

    /* 3) 当前加载 aircraft.cfg 的 atc_id（兜底；2024 仅 preset 默认值） */
    if (g_cfg_registration[0]) {
        snprintf(buf, sizeof(buf), "%s", g_cfg_registration);
        if (src) *src = "cfg";
        return buf;
    }

    /* 4) TITLE 里的尾号（涂装标题 "... Lufthansa D-AIKI"） */
    if (reg_from_text(g_flight.title, buf, (int)sizeof(buf))) {
        if (src) *src = "title";
        return buf;
    }
    return buf;   /* 空串：客户端三级兜底（手动 > 模拟器 > 上次记录） */
}

/* JSON 字符串转义。flight_data 里所有字符串都过这一道：
 *
 * 2026-12-01 实机踩坑：cfg_path 是 Windows 路径（`F:\Community ...`），
 * 以前直接 `%.255s` 拼进 JSON，产出 `\C` 这种**非法 JSON 转义**；
 * LIVERY NAME 里的单引号本身合法，但涂装名也可能带反斜杠，不能假设
 * 字符串里只有字母数字。客户端 `json.loads` 抛 JSONDecodeError 后静默
 * `return`，于是**每一帧 flight_data 都被丢掉** —— 机型/注册号/台数/
 * 部件全停在旧值，站点 aircraft 四字段 null。 */
static void json_escape_field(const char* src, char* out, size_t cap) {
    size_t i, j = 0;
    if (!out || cap < 2) return;
    if (!src) { out[0] = '\0'; return; }
    for (i = 0; src[i]; i++) {
        const unsigned char c = (unsigned char)src[i];
        const char* rep = NULL;
        char uni[7];
        size_t n;
        switch (c) {
        case '"':  rep = "\\\""; break;
        case '\\': rep = "\\\\"; break;
        case '\b': rep = "\\b";  break;
        case '\f': rep = "\\f";  break;
        case '\n': rep = "\\n";  break;
        case '\r': rep = "\\r";  break;
        case '\t': rep = "\\t";  break;
        default: break;
        }
        if (rep) n = 2;
        else if (c < 0x20) {
            snprintf(uni, sizeof(uni), "\\u%04x", c);
            rep = uni;
            n = 6;
        } else {
            rep = (const char*)&src[i];
            n = 1;
        }
        if (j + n + 1 > cap) break;
        memcpy(out + j, rep, n);
        j += n;
    }
    out[j] = '\0';
}

void datadefs_build_flight_json(char* out, int size) {
    int en = g_flight.num_engines;
    /* 位置保真组：冻结判据 + 真实速度向量 + 压力高度基准 */
    double vx_east = 0.0, vy_up = 0.0, vz_south = 0.0;
    int has_vel = 0;
    double press_alt_ft = 0.0;
    int frozen = 0;
    if (en <= 0) {
        /* NUMBER OF ENGINES 缺失（个别 WASM 机模给 0）。
         *
         * ⚠️ 旧逻辑 `for (en=4; en>=1; --en) if (n1||comb) break;` 在**全部
         * 熄火**时把 en 落到 0，然后 `if (en<1) en=1` —— 冷舱的 4 发机被
         * 上报成"1 台发动机"，站点/对端据此把机型判断全搞错（B744 显示
         * 1 发）。现在改为：先看本次会话记得的最大台数，再退"实测在转的
         * 最高编号"；两者都没有就报 0（=未知），由客户端用 swift 机型库
         * 兜底，绝不编造台数。 */
        en = g_max_engines_seen;
        if (en <= 0) {
            int i;
            for (i = 4; i >= 1; --i) {
                if (g_flight.n1_pct[i - 1] > 5.0 || g_flight.eng_on[i - 1]) {
                    en = i;
                    break;
                }
            }
        }
        if (en <= 0) {
            /* 最后一级：按机型码的进程内记忆（见 engines_memo_get）。
             * 重载飞机/换涂装时 WASM 机模未就绪会给 0，但同一机型本进程
             * 已经读到过真值 —— 台数是机型属性，不该在这一帧变成"未知"。 */
            en = engines_memo_get(g_flight.icao_type);
        }
        if (en < 0) en = 0;
        if (en > 4) en = 4;
    }
    /* 只记忆"连续稳定且不低于会话最大值"的实测台数（见
     * engine_memo_observe）：兜底链算出的值、偶发一帧的脏值都不写表。 */
    engine_memo_observe(g_flight.num_engines, en);
    char eng[512];
    int el = 0;
    int ei;
    int flaps_pct;
    int spoilers_out;
    const char* squark;
    const char* reg_src = "";
    const char* reg = effective_registration(&reg_src);
    /* 所有字符串字段先转义再进 snprintf，任何一处漏掉都会让整帧 JSON
     * 被客户端丢弃（见 json_escape_field 注释）。 */
    char j_icao[128], j_title[1104], j_flightid[128], j_reg[80], j_regsrc[80];
    char j_livery[1104], j_cfg[1104], j_squark[64];
    json_escape_field(g_flight.icao_type, j_icao, sizeof(j_icao));
    json_escape_field(g_flight.title, j_title, sizeof(j_title));
    json_escape_field(g_flight.flight_id, j_flightid, sizeof(j_flightid));
    json_escape_field(reg, j_reg, sizeof(j_reg));
    json_escape_field(reg_src, j_regsrc, sizeof(j_regsrc));
    json_escape_field(g_flight.livery_name, j_livery, sizeof(j_livery));
    json_escape_field(g_cfg_path, j_cfg, sizeof(j_cfg));

    if (en > 4) en = 4;
    /* **JSON 对象**，不是数组！键是发动机编号（1 基），值只含 `{on}`。
     *
     * swift 的 `CAircraftEngineList::toJson()` 返回 `QJsonObject`：
     *     map.insert(QString::number(e.getNumber()), e.toJson());
     * 即 `{"1":{"on":false},"2":{"on":false}}`。
     *
     * 曾发成数组 `[{"on":..,"rpm_pct":..}]`，服务器类型不匹配 → **整包解析
     * 失败**，站点 JSON 里 `aircraft.engines` 恒为 null。XConnect 那边同样
     * 踩过这个坑（三次才定位），这里保持一致。
     *
     * `rpm_pct` 也不要发：服务器只认它认识的键，多余键会导致该台引擎
     * 解析失败（实测返回空对象 `{}`）。 */
    XSTR_APPEND(eng, el, "\"engines\":{");
    for (ei = 0; ei < en; ei++) {
        double n1 = n1_sane(g_flight.n1_pct[ei]);
        /* combustion 被证实实现时只信它（对齐 XConnect 的权威来源优先）：
         * 关车风车 N1>5 不再误报 ON；未实现的机模仍用 N1>5 兜底，
         * 活塞机不会因 N1 恒 0 被全报熄火。 */
        int on = g_combustion_trusted
            ? (g_flight.eng_on[ei] != 0)
            : (g_flight.eng_on[ei] || n1 > 5.0);
        XSTR_APPEND(eng, el, "%s\"%d\":{\"on\":%s}",
                    ei ? "," : "", ei + 1, on ? "true" : "false");
    }
    XSTR_APPEND(eng, el, "},");
    if (en <= 0) eng[0] = '\0';   /* 台数未知：整键不发，交给客户端用机型库补 */

    flaps_pct = (int)(g_flight.flaps_ratio * 100.0 + 0.5);
    if (flaps_pct < 0) flaps_pct = 0;
    if (flaps_pct > 100) flaps_pct = 100;
    spoilers_out = g_flight.spoilers_ratio > 0.1 ? 1 : 0;

    /* 第 ① 级诊断：SimConnect 原始读数，值变化时打一行。
     * 与客户端 [parts] acc json / AI anim 日志三级对照。 */
    {
        static char last_key[192] = "";
        char key[192];
        snprintf(key, sizeof(key), "%d/%d/%d/%d/%d/%d/%.2f/%.2f/%d",
                 g_flight.light_nav, g_flight.light_strobe,
                 g_flight.light_landing, g_flight.light_taxi,
                 g_flight.light_beacon, flaps_pct,
                 g_flight.gear_ratio, g_flight.spoilers_ratio,
                 en);
        if (strcmp(key, last_key) != 0) {
            snprintf(last_key, sizeof(last_key), "%s", key);
            xc_logf("raw: nav=%d strobe=%d landing=%d taxi=%d beacon=%d "
                    "gear=%.2f flaps=%d spoiler=%d onGround=%d engN=%d",
                    g_flight.light_nav, g_flight.light_strobe,
                    g_flight.light_landing, g_flight.light_taxi,
                    g_flight.light_beacon, g_flight.gear_ratio,
                    flaps_pct, spoilers_out, g_flight.on_ground, en);
            if (g_flight.title[0] &&
                strnicmp_chk(g_flight.title, "inibuilds", 9) == 0)
                xc_logf("raw: INI lt bc=%.0f ldg=%.0f logo=%.0f nav=%.0f "
                        "str=%.0f wing=%.0f nose=%.0f",
                        g_ini_lt[0], g_ini_lt[1], g_ini_lt[2], g_ini_lt[3],
                        g_ini_lt[4], g_ini_lt[5], g_ini_lt[6]);
        }
    }

    /* squark：FSD `@` 报文的模式字母，**只认三个值**：
     *   S = Standby（待机，不发射）
     *   N = Normal（Mode A/C/S 正常发射）—— "N" 是 normal，不是 "no"
     *   Y = Ident（瞬时脉冲，TRANSPONDER IDENT:1 为真且在发射时报 Y）
     *
     * swift 侧由两段决定（与 XConnect 完全一致）：
     *   ① `simulatorxplane.cpp::xpdrMode()`：mode 0/1 → StateStandby，其余 → ModeC
     *   ② `fsd/serializer.cpp::toQString()`：Standby → "S"，ModeA/C/S → "N"，
     *      StateIdent → "Y"
     *
     * MSFS 的 TRANSPONDER STATE 枚举在 2020/2024 都是
     *   0=Off 1=Stby 2=Test 3=On 4=Alt 5=Ground
     * 所以 **state <= 1 才是 S**，state >= 2 全部是 N。
     * IDENT 期间（TRANSPONDER IDENT:1 = 1，模拟器约 18s 后自动回落）
     * 且在发射 → "Y"；待机时保持 "S"（不发射就没有脉冲）。
     *
     * ⚠️ 之前写反了：`state >= 2 ? "S" : "N"` —— 与 XConnect 犯的是同一个错，
     * 8 个类别的模式全部报反（在发射被说成待机、待机被说成在发射），
     * 对端与管制员看到的应答机状态永远是错的。
     *
     * 部分机型不实现该变量（恒为 0），此时用"码非零即视为已开启"兜底。 */
    {
        int on_air = (g_flight.xpdr_state >= 2) ||
                     (g_flight.xpdr_state == 0 && g_flight.transponder > 0);
        squark = g_flight.xpdr_ident && on_air ? "Y"
               : on_air ? "N" : "S";
    }
    json_escape_field(squark, j_squark, sizeof(j_squark));

    /* ---- 位置保真组取值（见文件头的 update_frozen / world_velocity_ms 注释）---- */
    update_frozen(xc_now_sec());
    frozen = g_frz_state;
    has_vel = world_velocity_ms(&vx_east, &vy_up, &vz_south);
    if (frozen) {
        /* 冻结：位置照发（保持在线与航迹连续），但速度必须是 0。
         * 宁可让对端"停住"，也不能让它按冻结前的速度继续外推。 */
        vx_east = 0.0;
        vy_up = 0.0;
        vz_south = 0.0;
    }
    press_alt_ft = g_flight.press_alt_ft;
    if (press_alt_ft <= -1000.0 || press_alt_ft > 100000.0)
        press_alt_ft = 0.0;   /* 0 = 未上报 → 客户端退回指示高度 */

    snprintf(out, (size_t)size,
        "{\"type\":\"flight_data\","
        "\"sim\":\"msfs%s\","
        /* in_flight：1=用户正在控制飞机，0=已退出飞行回主菜单。
         * 老版插件没有这个字段时客户端按 1 处理，不会被误断开。 */
        "\"in_flight\":%d,"
        "\"aircraft_icao\":\"%s\","
        /* aircraft_name：与 XConnect 对齐。客户端在 aircraft_icao 为空时
         * 会用机型名去 swift 机型库反查（aircraft_db.guess_designator），
         * 缺这个字段就只能上报空机型。MSFS 的 title 通常是
         * "PMDG 737-800 Lufthansa" 这种，含足够的型号信息可反查。 */
        "\"aircraft_name\":\"%s\","
        /* flight_id（Mode-S 航班标识）：XConnect 读
         * sim/cockpit2/radios/actuators/flight_id，MSFS 用 ATC FLIGHT NUMBER。
         * AUX 定义失败时为空串 —— 客户端按"未上报"处理。 */
        "\"flight_id\":\"%s\","
        "\"registration\":\"%s\",\"registration_src\":\"%s\","
        "\"livery_name\":\"%.255s\",\"cfg_path\":\"%.259s\","
        "\"engine_count\":%d,"
        "\"latitude\":%.6f,\"longitude\":%.6f,"
        "\"altitude_msl\":%.1f,\"altitude_agl\":%.1f,\"elevation\":%.1f,"
        "\"altitude_indicated\":%.1f,"
        /* 位置保真组（字段名与 XConnect 完全一致，客户端一套解析）
         *   frozen      位置 2s 未变化（暂停/菜单/回放/外部冻结的统一判据）
         *   pressure_alt `@` 第 10 字段基准；0 = 未上报
         *   has_vel      世界速度是否可用（AUX 未注册时为 0）
         *   vx/vy/vz     m/s，协议轴系 +东/+上/+南 */
        "\"paused\":0,\"replay\":0,\"frozen\":%d,"
        "\"pressure_alt\":%.1f,\"temp_error\":0.0,"
        "\"vx\":%.3f,\"vy\":%.3f,\"vz\":%.3f,\"has_vel\":%d,"
        "\"pitch\":%.2f,\"bank\":%.2f,\"heading\":%.2f,\"true_heading\":%.2f,"
        "\"groundspeed\":%.1f,\"indicated_airspeed\":%.1f,\"vertical_speed\":%.1f,"
        "\"com1_freq\":%d,\"com2_freq\":%d,\"com3_freq\":%d,"
        "\"com1_standby\":%d,\"com2_standby\":%d,\"com3_standby\":%d,"
        "\"com_transmit\":[%d,%d,%d],"
        "\"pilot_xmit\":%d,\"copilot_xmit\":%d,"
        /* 音频面板（与 XConnect 字段集互通）：
         *   com*_power   MSFS 无单台 COM 电源 SimVar，用总电门兜底（同源
         *                audio_panel_on，XConnect 缺 dataref 时也是这么兜底）
         *   audio_sel_*  COM RECEIVE:n（收听，AUX 遥测，失败时恒 0）
         *   audio_vol_*  MSFS 无音量 SimVar → 收听=1.0 否则 0.0
         *   copilot      MSFS 是单音频面板，副驾驶与机长同源
         *   tx_com       1-based 发射台（0=未选中），由 pilot_xmit 派生 */
        "\"com1_power\":%d,\"com2_power\":%d,\"com3_power\":%d,"
        "\"audio_sel_com1\":%d,\"audio_sel_com2\":%d,"
        "\"audio_sel_com3\":%d,\"has_audio_sel_com3\":1,"
        "\"audio_vol_com1\":%.2f,\"audio_vol_com2\":%.2f,"
        "\"audio_sel_com1_copilot\":%d,\"audio_sel_com2_copilot\":%d,"
        "\"audio_vol_com1_copilot\":%.2f,\"audio_vol_com2_copilot\":%.2f,"
        "\"tx_com\":%d,"
        /* 同时发 avionics_on 与 audio_panel_on：两者在 MSFS 侧同源
         * （ELECTRICAL MASTER BATTERY），但字段名不同。
         * XConnect 用 `avionics_on`，MConnect 原来只用 `audio_panel_on`，
         * 客户端要写两套判断。统一成两个都发，客户端任一有值即可。 */
        "\"com_receive_all\":%d,\"audio_panel_on\":%d,\"avionics_on\":%d,"
        "\"transponder\":%d,\"xpdr_mode\":%d,\"squark\":\"%s\","
        /* TCAS：MSFS 2020 没有标准 TCAS 输出 SimVar（XP 侧读真实 TCAS
         * dataref），2024 的 TCAS INTRUDER/MODE 枚举语义未核实 → 发 0。
         * xpdr_sys/pwr/tcas_* 是 X-Plane 机型自定义 dataref（ToLiss 等），
         * MSFS 无对应物 → 发 -1（客户端语义 = 该机型无此字段）。 */
        "\"tcas_filter\":0,\"tcas_alert\":0,\"tcas_advisory\":0,"
        "\"xpdr_sys\":-1,\"xpdr_pwr\":-1,\"xpdr_tcas_mode\":-1,\"xpdr_tcas_alt\":-1,"
        /* gear_deploy 与 XConnect 同义：0..1 连续展开比例，不是二值。
         * 二值化会让放轮过程的中间态丢失，Python 侧的 onGround 兜底
         * （gear_deploy > 0.9）在两侧行为不一致。 */
        "\"gear_deploy\":%.2f,"
        "\"flaps_ratio\":%.2f,\"throttle_ratio\":%.2f,"
        "\"parts\":{\"lights\":{\"strobe_on\":%d,\"landing_on\":%d,\"taxi_on\":%d,"
        "\"beacon_on\":%d,\"nav_on\":%d,\"logo_on\":%d,"
        "\"wing_on\":%d,\"recognition_on\":%d,\"cabin_on\":%d},"
        "\"gear_down\":%d,\"flaps_pct\":%d,"
        "\"spoilers_out\":%d,%s"
        "\"on_ground\":%d}}",
        sc_sim_name(),
        g_sim_running,
        j_icao,
        /* aircraft_name 的实参：用 title（"PMDG 737-800 Lufthansa" 这种）。
         * 必须和上面格式串里新增的 %s 位置严格对应，否则后面全部错位。 */
        j_title,
        j_flightid,
        /* 注册号：LIVERY NAME → ATC ID（形状像尾号才算）
         * → aircraft.cfg 的 atc_id → TITLE 里的尾号 → 空。
         * 2024 中 ATC ID 常被改成标点，见 effective_registration 的来源链说明。 */
        j_reg,
        j_regsrc,
        j_livery,
        j_cfg,
        en,
        g_flight.lat_deg, g_flight.lon_deg,
        g_flight.alt_msl_ft, g_flight.alt_agl_ft,
        /* elevation：协议里是"地面海拔"，MSFS 没有直接等价 SimVar，
         * 用 高度-离地高 推（AGL 有效时准确，无效时退化为 0 而不是乱值）。 */
        (g_flight.alt_agl_ft > -1000.0 && g_flight.alt_agl_ft < 100000.0)
            ? g_flight.alt_msl_ft - g_flight.alt_agl_ft : 0.0,
        g_flight.alt_indicated_ft,
        frozen, press_alt_ft,
        vx_east, vy_up, vz_south, has_vel,
        g_flight.pitch_deg, g_flight.bank_deg,
        g_flight.heading_mag_deg, g_flight.heading_true_deg,
        g_flight.gs_kt, g_flight.ias_kt, g_flight.vs_fpm,
        g_flight.com1_mhz1000, g_flight.com2_mhz1000, g_flight.com3_mhz1000,
        g_flight.com1_stby_mhz1000, g_flight.com2_stby_mhz1000,
        g_flight.com3_stby_mhz1000,
        g_flight.com_transmit[0], g_flight.com_transmit[1],
        g_flight.com_transmit[2],
        g_flight.pilot_xmit_type, g_flight.copilot_xmit_type,
        g_flight.audio_panel_on, g_flight.audio_panel_on,
        g_flight.audio_panel_on,
        g_flight.com_recv[0], g_flight.com_recv[1], g_flight.com_recv[2],
        (double)g_flight.com_recv[0], (double)g_flight.com_recv[1],
        g_flight.com_recv[0], g_flight.com_recv[1],
        (double)g_flight.com_recv[0], (double)g_flight.com_recv[1],
        (g_flight.pilot_xmit_type >= 0) ? g_flight.pilot_xmit_type + 1 : 0,
        g_flight.com_receive_all, g_flight.audio_panel_on, g_flight.audio_panel_on,
        g_flight.transponder, g_flight.xpdr_state, j_squark,
        sane(g_flight.gear_ratio, 0.0, 1.0, 0.0),
        g_flight.flaps_ratio, sane(g_flight.throttle_ratio, 0.0, 1.0, 0.0),
        /* 灯光：逐灯 Bool ∨ LIGHT ON STATES 掩码位。
         * 深度机模（PMDG/Fenix/iFly/A2A）只维护灯光总线，逐灯 SimVar
         * 恒 false —— 之前对端看到的是一架"全灭"的飞机。 */
        light_or_mask(g_flight.light_strobe,  LT_BIT_STROBE),
        light_or_mask(g_flight.light_landing, LT_BIT_LANDING),
        light_or_mask(g_flight.light_taxi,    LT_BIT_TAXI),
        light_or_mask(g_flight.light_beacon,  LT_BIT_BEACON),
        light_or_mask(g_flight.light_nav,     LT_BIT_NAV),
        light_or_mask(g_flight.light_logo,    LT_BIT_LOGO),
        light_or_mask(g_flight.light_wing,    LT_BIT_WING),
        light_or_mask(g_flight.light_recog,   LT_BIT_RECOG),
        light_or_mask(g_flight.light_cabin,   LT_BIT_CABIN),
        g_flight.gear_ratio > 0.5 ? 1 : 0, flaps_pct, spoilers_out,
        eng,
        g_flight.on_ground);
}

/* ---------------- AI 姿态换算 ---------------- */

/* 航向/俯仰/滚转 → WORLD 与 BODY 速度分量（ft/s）。
 * MSFS 的坐标约定：
 *   BODY: X 右、Y 上、Z 前
 *   WORLD: X 北、Y 上、Z 东（注意不是右手系 Y-up/Z-south，官方按 Z=East）
 * 这里只保证**模长与方位一致**，不追求与模拟器内部完全同号——AI 飞机的
 * 真实位移由我们每帧写的 PLANE LATITUDE/LONGITUDE/ALTITUDE 决定，速度分量
 * 只是给 AI 系统一个"我在动"的提示，避免它把每帧瞬移当异常并回弹。
 *
 * ⚠️ 垂直分量绝不能用 pitch 合成：MSFS 会在两次写入之间按 VELOCITY WORLD
 * 积分位置，下个写入再把我们插值出的高度盖回去。合成爬升率 = 地速×sin(pitch)
 * 与真实垂直速度在平飞（pitch≈2.5°、爬升率≈0）和下降（机头抬起、垂直速度为负）
 * 时差出每秒几十英尺 —— 模拟器两次写入之间按假速度爬、写回时又拉下来，
 * 50Hz 锯齿就成了肉眼可见的"整机上下抽搐"（2026-12-02 真机复现）。所以
 * 对端 `^` 携带的真实速度向量（m/s，+东/+上/+南）可用时必须原样使用，
 * 只有 has_vel=0（对端桥没采到）才退回合成。
 *
 * on_ground 时把垂直速度清零，否则地面滑行会因微小爬升率而"跳动"。 */
void datadefs_fill_ai_pose(AiPoseRaw* pose, double lat, double lon, double alt_ft,
                           double heading_deg, double pitch_deg, double bank_deg,
                           double gs_kt, int on_ground,
                           int has_vel, double vel_east_ms, double vel_up_ms,
                           double vel_south_ms) {
    const double d2r = 3.14159265358979323846 / 180.0;
    const double ms_to_fps = 1.0 / 0.3048;
    double gs_fps = gs_kt * 1.6878099;      /* kt → ft/s */
    double hdg = heading_deg * d2r;
    double vz_body = gs_fps * cos(pitch_deg * d2r);
    double north_fps, east_fps, up_fps;

    if (!pose) return;
    memset(pose, 0, sizeof(*pose));
    pose->latitude = lat;
    pose->longitude = lon;
    pose->altitude = alt_ft;
    pose->pitch = pitch_deg;
    pose->bank = bank_deg;
    pose->heading = heading_deg;
    pose->on_ground = on_ground ? 1.0 : 0.0;

    if (has_vel) {
        /* 真实速度：协议轴系（+东/+上/+南 m/s）→ MSFS WORLD（X 北/Y 上/Z 东 ft/s） */
        north_fps = -vel_south_ms * ms_to_fps;
        east_fps  =  vel_east_ms  * ms_to_fps;
        up_fps    =  vel_up_ms    * ms_to_fps;
        vz_body   = sqrt(north_fps * north_fps + east_fps * east_fps);
    } else {
        /* 合成：北向 = cos(hdg)，东向 = sin(hdg)，垂直 = 地速×sin(pitch) */
        north_fps = vz_body * cos(hdg);
        east_fps  = vz_body * sin(hdg);
        up_fps    = vz_body * sin(pitch_deg * d2r);
    }

    /* WORLD：X 北 / Y 上 / Z 东 */
    pose->velocity_x = north_fps;
    pose->velocity_y = on_ground ? 0.0 : up_fps;
    pose->velocity_z = east_fps;

    /* BODY：前向 Z，右向 X */
    pose->vel_body_x = 0.0;
    pose->vel_body_y = on_ground ? 0.0 : up_fps;
    pose->vel_body_z = vz_body;
}

/* ---------------- 系统状态 ---------------- */

int datadefs_sim_running(void) {
    return g_sim_running;
}

void datadefs_set_flight_active(int active) {
    int v = active ? 1 : 0;
    if (g_sim_running == v) return;
    g_sim_running = v;
    g_flight_active_dirty = 1;
    xc_logf("[flight] %s（SimStart/SimStop 或 \"Sim\" 状态）",
            v ? "进入飞行" : "退出飞行→主菜单");
}

int datadefs_take_flight_active_change(void) {
    int d = g_flight_active_dirty;
    if (!d) return 0;
    g_flight_active_dirty = 0;
    return g_sim_running ? 1 : -1;
}

const char* datadefs_icao(void) {
    return g_flight.icao_type;
}

/* 处理 SIMCONNECT_RECV_SYSTEM_STATE（"Sim" 状态 与 "AircraftLoaded" 路径） */
void datadefs_on_system_state(const void* pkt) {
    const SC_RECV_SYSTEM_STATE* s = (const SC_RECV_SYSTEM_STATE*)pkt;
    char full[260];
    if (!s) return;
    if (s->dwRequestID == REQ_SYSSTATE) {
        datadefs_set_flight_active(s->dwInteger != 0);
        return;
    }
    if (s->dwRequestID != REQ_AIRCRAFT_LOADED || !s->szString[0]) return;
    /* RequestSystemState 给的是部分路径（SimObjects\...\aircraft.CFG），
     * 补全成本机完整路径再读 atc_id。补全失败时什么都不做 —— 保留
     * AircraftLoaded 事件（完整路径）已有的结果，不用部分路径覆盖它。 */
    if (catalog_resolve_cfg_path(s->szString, full, sizeof(full)))
        datadefs_on_aircraft_loaded(full);
}

/* 距上一帧有效 flight_data 的秒数（-1 = 从未收到过）。 */
double datadefs_frame_age(void) {
    if (g_last_frame_tick < 0.0) return -1.0;
    return xc_now_sec() - g_last_frame_tick;
}

/* 连接重建后重置本地快照。
 * 不清 g_last_frame_tick：重连后可能还要等 1~2s 才有第一帧，
 * 这段时间的"超时"应该由调用方的冷却期覆盖，而不是立刻再次重连。 */
void datadefs_session_reset(void) {
    memset(&g_flight, 0, sizeof(g_flight));
    g_icao[0] = '\0';
    g_last_title[0] = '\0';
    /* 换会话/重连：旧的 aircraft.cfg 注册号不再属于当前飞机，
     * 等新的 AircraftLoaded 事件带路径来重新解析。 */
    g_cfg_registration[0] = '\0';
    g_cfg_path[0] = '\0';
    g_max_engines_seen = 0;
    engine_memo_reset_stability();
    g_has_good_pos = 0;          /* 新会话不继承上一会话的坐标 */
    g_combustion_trusted = 0;    /* 本机模是否实现 combustion 需重新证实 */
    g_ini_lt_valid = 0;          /* A350 LVar 包需在新会话重新到达 */
    g_sim_running = 1;
    g_flight_active_dirty = 1;   /* 新 SimConnect 会话：把状态同步给客户端 */
    g_aux_valid = 0;
    g_last_frame_tick = xc_now_sec();   /* 给重连后的首帧一个宽限期 */
    datadefs_reset_profile_reads();
}