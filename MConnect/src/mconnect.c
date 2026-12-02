/* MConnect — 入口、SimConnect 派发循环、网络线程、客户端协议解析。
 *
 * 线程模型（关键约束：SimConnect 客户端**不是线程安全的**，官方文档明确
 * 指出 "SimConnect clients are not currently thread-safe"）：
 *
 *   主线程（sim 线程）
 *     - 只在这里调用任何 SimConnect_* API（CallDispatch / AICreate / SetData）
 *     - 每循环：CallDispatch → update_players（建/驱动 AI）→ 5Hz 发 flight_data
 *
 *   网络线程（net 线程）
 *     - accept / recv 行、解析 JSON 写玩家表（持 g_players_lock）
 *     - **不碰 SimConnect**：AI 的创建与位置写入全部留给主线程做
 *
 * 这样分工和 XConnect 一致（XConnect 里网络线程也不碰 XPLM），
 * 只是把"渲染"换成了"驱动 AI 对象"。
 */
#include "mconnect.h"
#include "xstr.h"
#include "sc.h"
#include "datadefs.h"
#include "catalog.h"
#include "players.h"
#include "control.h"
#include "inputev.h"
#include "wasmbridge.h"
#include "aircraftcaps.h"
#include "aircraftdb.h"
#include "pmdgbridge.h"
#include "net.h"
#include "json.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

/* ---------------- 全局 ---------------- */

void* g_players_lock = NULL;
void* g_sock_lock = NULL;

static CRITICAL_SECTION g_lock_players;
static CRITICAL_SECTION g_lock_sock;

static char g_log_path[MAX_PATH] = "";
static char g_exe_dir[MAX_PATH] = "";
static net_sock_t g_client_sock = NET_INVALID;
static net_sock_t g_listen_sock = NET_INVALID;
static int  g_listen_port = 0;
static volatile LONG g_running = 1;
static HANDLE g_net_thread = NULL;             /* 退出时等待其结束再销毁锁 */
static volatile LONG g_clear_players_req = 0;  /* 网络线程请求主线程清空 AI */
int g_verbose_flag = 0;   /* 非 static：control.c 也要读 */
static double g_last_send = -1.0;
static double g_last_sysstate = -1.0;
static double g_last_loop_log = -1.0;
static double g_last_csl_status = -1.0;
static char g_title_seen[256] = "";     /* 上一帧的机模 TITLE（换机模时重枚举） */
static char g_csl_loaded[PLAYER_MAX][8];
static char g_csl_missing[PLAYER_MAX][8];
static int  g_csl_loaded_n = 0;
static int  g_csl_missing_n = 0;

/* ---------------- 基础工具 ---------------- */

double xc_now_sec(void) {
    static LARGE_INTEGER freq;
    static int init = 0;
    LARGE_INTEGER now;
    if (!init) {
        QueryPerformanceFrequency(&freq);
        init = 1;
    }
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)freq.QuadPart;
}

const char* xc_exe_dir(void) { return g_exe_dir; }

/* ---------------- 日志（性能） ----------------
 *
 * 旧实现每条日志都 fopen+fprintf+fclose：一次写 = 3 次系统调用起步，
 * 异常风暴时每秒数百条 × 3 就是可观的 CPU/磁盘开销（实测 82151 行日志
 * 里 92.7% 是 EXCEPTION）。改为常开句柄 + 行级 fflush（崩溃不丢现场）；
 * 主线程 / 网络线程 / 目录扫描线程都会写日志，用临界区串行化。
 * 超过 8MB 轮转为 .1/.2/.3（检查节流 5s 一次，不再每条都 stat）。 */
static CRITICAL_SECTION g_lock_log;
static int g_lock_log_init = 0;
static FILE* g_log_fp = NULL;

static void maybe_rotate_log(void) {   /* 持锁调用 */
    static double last_check = 0.0;
    char a[MAX_PATH], b[MAX_PATH];
    double now = xc_now_sec();
    long sz;
    int i;

    if (!g_log_fp) return;
    if (now - last_check < 5.0) return;
    last_check = now;
    if (fseek(g_log_fp, 0, SEEK_END) != 0) return;
    sz = ftell(g_log_fp);
    if (sz < 8L * 1024L * 1024L) return;

    fclose(g_log_fp);
    g_log_fp = NULL;
    snprintf(a, sizeof(a), "%s.3", g_log_path);
    remove(a);
    for (i = 2; i >= 1; i--) {
        snprintf(a, sizeof(a), "%s.%d", g_log_path, i);
        snprintf(b, sizeof(b), "%s.%d", g_log_path, i + 1);
        remove(b);
        rename(a, b);
    }
    snprintf(b, sizeof(b), "%s.1", g_log_path);
    remove(b);
    rename(g_log_path, b);
    g_log_fp = fopen(g_log_path, "a");
}

static void log_write(const char* fmt, va_list ap) {
    char ts[48];
    time_t t;
    struct tm tmv;

    if (!g_log_path[0]) return;
    if (!g_lock_log_init) {
        InitializeCriticalSection(&g_lock_log);
        g_lock_log_init = 1;
    }
    EnterCriticalSection(&g_lock_log);
    if (!g_log_fp) g_log_fp = fopen(g_log_path, "a");
    maybe_rotate_log();
    if (g_log_fp) {
        t = time(NULL);
        localtime_s(&tmv, &t);
        strftime(ts, sizeof(ts), "%H:%M:%S", &tmv);
        fprintf(g_log_fp, "%s ", ts);
        vfprintf(g_log_fp, fmt, ap);
        fputc('\n', g_log_fp);
        fflush(g_log_fp);
    }
    LeaveCriticalSection(&g_lock_log);
}

/* 退出时落盘并关闭日志句柄（main 末尾调用）。 */
static void log_shutdown(void) {
    if (g_lock_log_init) {
        EnterCriticalSection(&g_lock_log);
        if (g_log_fp) {
            fflush(g_log_fp);
            fclose(g_log_fp);
            g_log_fp = NULL;
        }
        LeaveCriticalSection(&g_lock_log);
    }
}

void xc_logf(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    log_write(fmt, ap);
    va_end(ap);
}

void xc_infof(const char* fmt, ...) {
    va_list ap, ap2;
    va_start(ap, fmt);
    log_write(fmt, ap);
    va_end(ap);

    va_start(ap2, fmt);
    vprintf(fmt, ap2);
    va_end(ap2);
    putchar('\n');
    fflush(stdout);
}

/* ---------------- 客户端协议解析（net 线程） ---------------- */

/* 数：JSON_NUM 或 JSON_BOOL 都接受（不同客户端可能发 true/1） */
static int jnum(const Json* obj, const char* key, double* out) {
    const Json* t = json_get(obj, key);
    if (!t) return 0;
    if (t->type == JSON_NUM) { *out = t->num; return 1; }
    if (t->type == JSON_BOOL) { *out = t->bval ? 1.0 : 0.0; return 1; }
    return 0;
}

static void jstr(const Json* obj, const char* key, char* dst, int cap) {
    const Json* t = json_get(obj, key);
    if (dst && cap > 0) dst[0] = '\0';
    if (!dst || cap < 1) return;
    if (t && t->type == JSON_STR)
        snprintf(dst, (size_t)cap, "%s", t->sval);
}

/* 解析客户端下发的 canonical parts（与 XConnect 完全同一 schema）。
 * 只在网络线程调用，持 g_players_lock；不碰 SimConnect。
 *
 * ⚠️ has_parts 只在**真实部件键**（lights/gear_down/flaps_pct/
 * spoilers_out/throttle_ratio/engines）出现时置位。roster 里永远带 parts
 * 对象（guessed 源也有 engine_count/gear_type 这些档案字段）——旧逻辑
 * 无条件 has_parts=1，导致没发 ACC 的机组被按"全 0 部件"写入：灯全灭、
 * 引擎被写熄火、襟翼恒 0。has_parts=0 时部件写入全部跳过，AI 对象由
 * 模拟器自主管理（按飞行阶段自己放起落架/襟翼/灯光），观感正确。 */
static void parse_player_parts(const Json* el, Player* p) {
    const Json* parts = json_get(el, "parts");
    const Json* lights;
    const Json* engines;
    const Json* e;
    double v;
    unsigned mask = 0;
    unsigned emask = 0;
    int real = 0;

    if (!parts || parts->type != JSON_OBJ) return;

    lights = json_get(parts, "lights");
    if (lights && lights->type == JSON_OBJ) {
        if (jnum(lights, "beacon_on", &v) && v != 0.0) mask |= 1u;
        if (jnum(lights, "landing_on", &v) && v != 0.0) mask |= 2u;
        if (jnum(lights, "taxi_on", &v) && v != 0.0) mask |= 4u;
        if (jnum(lights, "nav_on", &v) && v != 0.0) mask |= 8u;
        if (jnum(lights, "strobe_on", &v) && v != 0.0) mask |= 16u;
        if (jnum(lights, "logo_on", &v) && v != 0.0) mask |= 32u;
        p->lights = mask;
        real = 1;
    }
    if (jnum(parts, "gear_down", &v)) {
        p->gear_down = v != 0.0;
        p->has_gear = 1;
        real = 1;
    }
    if (jnum(parts, "flaps_pct", &v)) {
        int fp = (int)(v + 0.5);
        if (fp < 0) fp = 0;
        if (fp > 100) fp = 100;
        p->flaps_pct = fp;
        real = 1;
    }
    if (jnum(parts, "spoilers_out", &v)) {
        p->spoilers_out = v != 0.0;
        real = 1;
    }
    /* 远端油门（ACC throttle_ratio 0..1）：写 AI 引擎油门杆 */
    if (jnum(parts, "throttle_ratio", &v)) {
        if (v < 0.0) v = 0.0;
        if (v > 1.0) v = 1.0;
        p->throttle = v;
        p->has_throttle = 1;
        real = 1;
    }

    engines = json_get(parts, "engines");
    if (engines && engines->type == JSON_OBJ) {
        for (e = engines->child; e; e = e->next) {
            int idx;
            double rpm;
            if (!e->key || e->type != JSON_OBJ) continue;
            idx = atoi(e->key);
            if (idx >= 1 && idx <= 8 &&
                jnum(e, "on", &v) && v != 0.0)
                emask |= 1u << (idx - 1);
            /* vPilot 3.12.0 / swift 0.16.0 起 ACC engines 值带转速百分比
             * （swift 键名 rpm_pct，整数 0..100，来源 GENERAL ENG PCT MAX
             * RPM）。收到就存下 —— 接收端推导油门杆位驱动引擎声音/转速
             * （AI 不能直写转速，swift 已验证路径）；没带的引擎 rpm_known
             * 位不置，该发走油门 0.8 兜底。 */
            if (idx >= 1 && idx <= 4 &&
                (jnum(e, "rpm_pct", &rpm) || jnum(e, "rpm", &rpm) ||
                 jnum(e, "n1", &rpm)) &&
                rpm >= 0.0 && rpm <= 100.0) {
                p->eng_rpm[idx - 1] = rpm;
                p->rpm_known |= 1u << (idx - 1);
            }
        }
        p->engines_on = emask;
        real = 1;
    }
    /* static_cg_height（vPilot 3.3.1 起 ACC 携带，英尺）：地面钳制用
     * CG 高度把轮子精确放到地面（alt = 场面标高 + CG），而不是把 CG
     * 当轮子埋掉起落架下半截。 */
    if (jnum(parts, "static_cg_height", &v) && v > 0.0 && v < 40.0) {
        p->static_cg_height_ft = v;
        p->has_static_cg = 1;
    }
    p->has_parts = real;

    if (jnum(parts, "engine_count", &v)) {
        int n = (int)(v + 0.5);
        p->engine_count = (n >= 0 && n <= 8) ? n : 0;
    }
    jstr(parts, "engine_type", p->engine_type, sizeof(p->engine_type));
    jstr(parts, "gear_type", p->gear_type, sizeof(p->gear_type));
    jstr(parts, "parts_source", p->parts_source, sizeof(p->parts_source));

    if (g_verbose_flag)
        xc_logf("parts: %s src=%s real=%d gear=%d(has=%d) flaps=%d "
                "eng=%d/%d(%s) lights=%u",
                p->callsign, p->parts_source[0] ? p->parts_source : "-",
                real, p->gear_down, p->has_gear, p->flaps_pct,
                (int)p->engines_on, p->engine_count,
                p->engine_type[0] ? p->engine_type : "?", p->lights);
}

static void handle_player_list(const Json* root) {
    const Json* data = json_get(root, "data");
    int i, n, updated = 0;
    double now = xc_now_sec();

    if (!data || data->type != JSON_ARR) return;
    n = json_len(data);

    LOCK_ENTER(g_players_lock);
    for (i = 0; i < n; i++) {
        const Json* el = json_at(data, i);
        char callsign[24];
        Player* p = NULL;
        int slot;
        int new_player = 0;
        double v;
        double lat = 0, lon = 0, alt_ft = 0, pitch = 0, bank = 0, hdg = 0, gs = 0;
        double agl_ft = -1.0;
        int on_ground = 0;
        /* 对端速度向量/角速度（`^` 携带，协议轴系 +东/+上/+南） */
        double vx = 0, vy = 0, vz = 0;
        double p_rate = 0, q_rate = 0, r_rate = 0;
        int has_vel_seen = 0;

        if (!el) continue;
        jstr(el, "callsign", callsign, sizeof(callsign));
        if (!callsign[0]) continue;

        /* 自己也上报？跳过——否则会在自己飞机上再叠一架 AI 飞机。
         * 客户端已经过滤过（roster 里不含本机），这里再防一层。 */
        if (g_flight.atc_id[0] && _stricmp(callsign, g_flight.atc_id) == 0)
            continue;

        for (slot = 0; slot < PLAYER_MAX; slot++) {
            if (g_players[slot].active &&
                _stricmp(g_players[slot].callsign, callsign) == 0) {
                p = &g_players[slot];
                break;
            }
        }
        if (!p) {
            for (slot = 0; slot < PLAYER_MAX; slot++) {
                if (!g_players[slot].active) {
                    p = &g_players[slot];
                    memset(p, 0, sizeof(*p));
                    p->active = 1;
                    p->state = AI_STATE_IDLE;
                    snprintf(p->callsign, sizeof(p->callsign), "%s", callsign);
                    new_player = 1;
                    break;
                }
            }
        }
        if (!p) continue;

        /* 身份（机型/航司/尾号）变化 → 立刻允许重建。
         *
         * 场景：玩家刚上线时 roster 里 aircraft 为空（客户端还在用 PIR/FP
         * 补机型），MConnect 先按"无机型"失败退避；几秒后客户端补齐机型，
         * 若不重置 retry_at，就要等退避到期才建 —— 用户看到的是
         * "上线一分多钟才出现隔壁机组"。新信息到了就该马上重试。 */
        {
            char new_icao[16] = "", new_air[8] = "", new_reg[16] = "";
            jstr(el, "aircraft", new_icao, sizeof(new_icao));
            jstr(el, "airline", new_air, sizeof(new_air));
            jstr(el, "registration", new_reg, sizeof(new_reg));
            if (_stricmp(new_icao, p->icao) != 0 ||
                _stricmp(new_air, p->airline) != 0 ||
                _stricmp(new_reg, p->reg) != 0) {
                p->catalog_miss_count = 0;
                p->create_attempts = 0;
                p->create_blocked = AI_BLOCK_NONE;
                /* PENDING 但对象还没分配：旧型号的创建请求可能马上回包。
                 * 作废 request_id，让迟到的 ASSIGNED_OBJECT_ID 落空，避免
                 * 用旧机型建出来后才被 model-change 再删一遍。 */
                if (p->state == AI_STATE_PENDING && !p->object_id) {
                    p->create_request_id = 0;
                    p->pending_since = 0.0;
                    p->state = AI_STATE_IDLE;
                }
                if (p->state == AI_STATE_FAILED) {
                    p->retry_at = 0.0;      /* 立即重试 */
                    p->state = AI_STATE_IDLE;
                }
                xc_logf("ai: %s 身份更新 icao=%s airline=%s reg=%s，"
                        "清除创建退避并立即重试",
                        callsign, new_icao[0] ? new_icao : "-",
                        new_air[0] ? new_air : "-", new_reg[0] ? new_reg : "-");
            }
        }

        jstr(el, "aircraft", p->icao, sizeof(p->icao));
        jstr(el, "airline", p->airline, sizeof(p->airline));
        jstr(el, "registration", p->reg, sizeof(p->reg));
        jstr(el, "aircraft_family", p->family, sizeof(p->family));

        jnum(el, "latitude", &lat);
        jnum(el, "longitude", &lon);
        jnum(el, "altitude", &alt_ft);
        jnum(el, "pitch", &pitch);
        jnum(el, "bank", &bank);
        jnum(el, "heading", &hdg);
        jnum(el, "ground_speed", &gs);
        if (jnum(el, "altitude_agl", &v) && v >= 0.0) agl_ft = v;
        if (jnum(el, "on_ground", &v)) on_ground = v != 0.0;
        /* 速度向量与角速度（对端 `^` 携带）。has_vel 必须与三个分量一起看：
         * 只发 @/VI 的对端没有速度，客户端会显式送 has_vel=false。 */
        {
            double nv = 0.0;
            int has_vel = 0;
            if (jnum(el, "has_vel", &v)) has_vel = v != 0.0;
            if (jnum(el, "vx", &nv)) vx = nv;
            if (jnum(el, "vy", &nv)) vy = nv;
            if (jnum(el, "vz", &nv)) vz = nv;
            if (jnum(el, "p_rate", &nv)) p_rate = nv;
            if (jnum(el, "q_rate", &nv)) q_rate = nv;
            if (jnum(el, "r_rate", &nv)) r_rate = nv;
            has_vel_seen = has_vel ? 1 : 0;
        }
        parse_player_parts(el, p);

        /* 机型串清洗：他机可能发 "B738/W"、"b738 " 这类脏值 */
        if (p->icao[0]) {
            char clean[16];
            const char* canon;
            catalog_sanitize_icao(p->icao, clean, sizeof(clean));
            /* 非标码规范化（A350-900→A359）；对端旧版客户端可能上报
             * "ATCCOM" 这类 ATC 通用值 —— 无法映射时按无机型处理 */
            canon = catalog_canonical_icao(clean);
            if (canon) snprintf(p->icao, sizeof(p->icao), "%s", canon);
            else if ((clean[0] | 0x20) == 'a' && (clean[1] | 0x20) == 't' &&
                     (clean[2] | 0x20) == 'c')
                p->icao[0] = '\0';   /* ATCCOM/ATCPVT 等 ATC 通用值 */
            else snprintf(p->icao, sizeof(p->icao), "%s", clean);
        }

        /* 数值消毒：一个 NaN 经度会把 cur_lon 变成 NaN，之后 distance/
         * 漂移/写 SimVar 全失效，模型卡死在最后有效点。 */
        if (!isfinite(alt_ft)) alt_ft = 0.0;
        if (!isfinite(pitch)) pitch = 0.0;
        if (!isfinite(bank)) bank = 0.0;
        if (!isfinite(hdg)) hdg = 0.0;
        if (!isfinite(gs) || gs < 0.0) gs = 0.0;
        if (!isfinite(agl_ft)) agl_ft = -1.0;
        if (!isfinite(vx) || !isfinite(vy) || !isfinite(vz)) has_vel_seen = 0;

        p->roster_mark = 1;          /* 本轮名单里出现过 */
        p->roster_miss = 0;
        p->last_seen = now;
        if (new_player)
            xc_logf("ai: %s 新玩家进入 roster（icao=%s airline=%s reg=%s"
                    " lat=%.5f lon=%.5f alt=%.0fft）",
                    callsign, p->icao[0] ? p->icao : "-",
                    p->airline[0] ? p->airline : "-",
                    p->reg[0] ? p->reg : "-", lat, lon, alt_ft);
        /* 幽灵帧门：FSD 重连后服务器/对端可能重播坐标 ≈0、机型尾号空的
         * 条目；客户端侧也会过滤，但这里必须再挡一层。只跳过位置缓冲，
         * roster 标记与 last_seen 照常更新（对端真离线仍按超时清理）。 */
        {
        int had_pos = p->fix_count > 0;
        if (players_pos_usable(lat, lon) &&
            /* 客户端幽灵门用 0.05°；这里按同一阈值再挡一层"坐标≈0 且
             * 机型/尾号都空"的默认帧，避免重连首帧把 AI 摆到几内亚湾。 */
            !(fabs(lat) <= 0.05 && fabs(lon) <= 0.05 &&
              !p->icao[0] && !p->reg[0])) {
            push_fix(p, lat, lon, alt_ft * 0.3048, hdg, pitch, bank, gs,
                     agl_ft * 0.3048, on_ground,
                     vx, vy, vz, p_rate, q_rate, r_rate, has_vel_seen, now);
        } else if (g_verbose_flag && now - p->last_range_log > 60.0) {
            p->last_range_log = now;
            xc_logf("net: %s 幽灵坐标 %.5f/%.5f（icao=%s reg=%s），跳过位置",
                    callsign, lat, lon, p->icao, p->reg);
        }
        /* 位置从无效→有效：此前可能因"无位置"被挡在创建门外，现在必须
         * 清退避立即重试。旧实现只在新玩家入表时评估一次，首包幽灵坐标
         * 被丢后，后续真实包只更新 fix，不会唤醒创建。 */
        if (!had_pos && p->fix_count > 0) {
            p->create_blocked = AI_BLOCK_NONE;
            if (p->state == AI_STATE_FAILED) {
                p->state = AI_STATE_IDLE;
                p->retry_at = 0.0;
            }
            xc_logf("ai: %s 位置首次有效 %.5f/%.5f，清除创建退避",
                    callsign, lat, lon);
        }
        }
        updated++;
    }
    LOCK_LEAVE(g_players_lock);

    /* 名单是权威的：本轮没出现的玩家记一次缺席，连续 3 帧即清理。
     * 客户端自己也有 30s 超时，两级叠加会让"对端断线后本机还画着他"
     * 持续到 60s；这里把插件侧从 30s 墙钟换成 3 帧名单（≈3s）。 */
    players_roster_frame_end();

    if (updated && g_verbose_flag)
        xc_logf("net: players updated n=%d", updated);
}

static void handle_client_line(const char* line) {
    Json* root;
    const Json* jt;

    root = json_parse(line);
    if (!root) return;

    /* 反向控制（Send:RADIO / Send:XPDR）：只入队，实际写操作留给主线程
     * —— SimConnect 非线程安全，网络线程绝不能直接调 TransmitClientEvent。 */
    if (control_handle_message(root, NULL)) {
        json_free(root);
        return;
    }

    jt = json_get(root, "type");
    if (jt && jt->type == JSON_STR) {
        if (strcmp(jt->sval, "Send:TRAFFICLIB") == 0) {
            /* 运行时切换 AI 模型库偏好（FSLTL / AIG / auto）。
             * catalog 内部有锁，网络线程可直接调；players 的 model-change
             * 检测会在下一帧把已创建的 AI 换成新库的涂装。 */
            const Json* jlib = json_get(root, "lib");
            int lib = CAT_LIB_AUTO;
            if (jlib && jlib->type == JSON_STR) {
                if (_stricmp(jlib->sval, "fsltl") == 0) lib = CAT_LIB_FSLTL;
                else if (_stricmp(jlib->sval, "aig") == 0) lib = CAT_LIB_AIG;
            } else if (jlib && jlib->type == JSON_NUM) {
                int v = (int)jlib->num;
                lib = (v == CAT_LIB_FSLTL || v == CAT_LIB_AIG) ? v : CAT_LIB_AUTO;
            }
            catalog_set_lib(lib);
            catalog_dump_stats();
        } else if (strcmp(jt->sval, "Send:OPD:FSD9") == 0) {
            handle_player_list(root);
        } else if (strcmp(jt->sval, "Send:ATC") == 0) {
            /* 管制列表：MSFS 侧没有可渲染的对应物（不能注入塔台模型），
             * 仅记录数量，协议保持兼容。 */
            const Json* data = json_get(root, "data");
            if (data && data->type == JSON_ARR && g_verbose_flag)
                xc_logf("net: ATC list n=%d (ignored on MSFS)", json_len(data));
        } else if (strcmp(jt->sval, "hello") == 0 ||
                   strcmp(jt->sval, "Hello") == 0) {
            /* 桥协议 v1 握手应答（connected 已带同样信息） */
            LOCK_ENTER(g_sock_lock);
            if (g_client_sock != NET_INVALID) {
                net_send_line(g_client_sock,
                    "{\"type\":\"hello_ack\",\"protocol\":1,"
                    "\"plugin\":\"MConnect\",\"version\":\"1.0.0\","
                    "\"capabilities\":[\"csl\",\"parts\",\"controls\","
                    "\"wasm\",\"diagnostics\"]}");
            }
            LOCK_LEAVE(g_sock_lock);
        }
    }
    json_free(root);
}

/* ---------------- HTTP roster 快照（自绘呼号标签数据源） ----------------
 *
 * MSFS 的 html_ui（Coherent JS）读不到注入 AI 的 SimVar，也没有原始 TCP
 * 能力，但可以 fetch() 本机 HTTP。因此在桥接监听端口上做协议嗅探：
 * 首包是 "GET " 等 HTTP 方法 → 应答一份 roster 快照（带 CORS 头，允许
 * sim 内 JS 跨源读取）；否则按桥接协议走（先发 connected 再读行）。
 *
 * 消费方：Community 包 xflysim-labels —— JS overlay 把快照里的 AI 投影成
 * 世界锚定呼号标签。MSFS 20/24 对 SimConnect 注入的 AI 永远不渲染原生
 * Traffic Nameplates（渲染层限制，与铭牌开关无关），这是唯一可行的显示
 * 路径，与 X-Plane 侧 XConnect 自绘标签对齐。
 *
 * 只在 net 线程跑：只读玩家表（持锁），不碰 SimConnect。
 * 标签显隐开关在 control.c（control_labels_overlay_on），--labels /
 * Send:LABELS 控制。 */

static void serve_http_snapshot(net_sock_t sock) {
    static char body[96 * 1024];    /* 256 玩家 × ~170B，留余量 */
    static char head[512];
    int off;
    int n = 0;

    if (net_skip_http_head(sock) != 0) {
        net_close(sock);
        return;
    }

    /* JSON 构建在 players.c（players_roster_snapshot_json），持玩家表锁、
     * 逗号分隔按"已写入元素数"判断——曾因 `off > 40` 阈值（头部实际 64
     * 字节）把首元素也前置逗号，快照 JSON 非法，overlay 标签永不显示。 */
    off = players_roster_snapshot_json(body, (int)sizeof(body),
                                       control_labels_overlay_on(), &n);
    if (off < 0) off = 0;

    {
        int hlen = snprintf(head, sizeof(head),
                            "HTTP/1.1 200 OK\r\n"
                            "Content-Type: application/json; charset=utf-8\r\n"
                            "Access-Control-Allow-Origin: *\r\n"
                            "Access-Control-Allow-Methods: GET, OPTIONS\r\n"
                            "Access-Control-Allow-Headers: Content-Type\r\n"
                            "Cache-Control: no-store\r\n"
                            "Connection: close\r\n"
                            "Content-Length: %d\r\n\r\n", off);
        net_write_all(sock, head, hlen);
        net_write_all(sock, body, off);
    }
    net_close(sock);

    /* 高频轮询（overlay 500ms 一次）不刷日志，仅在变化时打一条 */
    {
        static int s_last_logged = -1;
        static double s_last_log_t = -1;
        if (n != s_last_logged && xc_now_sec() - s_last_log_t > 10.0) {
            xc_logf("http: roster snapshot served players=%d", n);
            s_last_logged = n;
            s_last_log_t = xc_now_sec();
        }
        /* 心跳（60s 一条）：区分"overlay JS 根本没在轮询"（InGameMarkers
         * 覆盖页没被 MSFS 加载 —— layout.json 尺寸/日期不符、MSFS 未重启
         * 都会导致，症状是呼号标签永不显示）和"在轮询但没有玩家"。
         * 排查呼号不显示时先看这条。 */
        {
            static int s_polls_since_beat = 0;
            static double s_last_beat = 0.0;
            s_polls_since_beat++;
            if (s_last_beat <= 0.0 || xc_now_sec() - s_last_beat >= 60.0) {
                if (s_polls_since_beat > 0)
                    xc_logf("http: overlay 轮询存活（60s 内 %d 次，players=%d）",
                            s_polls_since_beat, n);
                else if (control_labels_overlay_on())
                    xc_logf("http: overlay 60s 内零轮询 —— InGameMarkers 页面"
                            "未加载或 MSFS 未重启，呼号标签不会显示");
                s_polls_since_beat = 0;
                s_last_beat = xc_now_sec();
            }
        }
    }
}

/* ---------------- 网络线程 ---------------- */

static THREAD_RET net_thread(THREAD_ARG arg) {
    (void)arg;
    while (g_running) {
        net_sock_t sock = net_accept(g_listen_sock);
        if (sock == NET_INVALID) break;

        /* 同端口双协议：浏览器 fetch（HTTP）与桥接客户端（行 JSON）共用端口。
         * 首包嗅探不消费数据，桥接路径无感知。 */
        if (net_peek_is_http(sock)) {
            serve_http_snapshot(sock);
            continue;
        }

        LOCK_ENTER(g_sock_lock);
        if (g_client_sock != NET_INVALID) net_close(g_client_sock);
        g_client_sock = sock;
        LOCK_LEAVE(g_sock_lock);
        xc_infof("[mconnect] 客户端已连接");

        net_send_line(sock,
            "{\"type\":\"connected\",\"protocol\":1,"
            "\"plugin\":\"MConnect\",\"version\":\"1.0.0\","
            "\"sim\":\"msfs\",\"capabilities\":[\"csl\",\"parts\","
            "\"controls\",\"wasm\",\"diagnostics\"]}");

        {
            /* 按块缓冲的行读取：recv 一次拿满缓冲再逐行消费。
             * 旧实现逐字节 recv —— 一份 256 玩家名单（~40KB JSON）是
             * 4 万次系统调用，客户端 1s 推一次就是纯浪费。 */
            static net_line_reader rx;
            static char line[256 * 1024];   /* 数百玩家的单行 JSON */
            net_reader_reset(&rx);
            for (;;) {
                int n = net_read_line_buf(&rx, sock, line, (int)sizeof(line));
                if (n == -2) continue;
                if (n <= 0) break;
                handle_client_line(line);
            }
        }

        LOCK_ENTER(g_sock_lock);
        if (g_client_sock == sock) g_client_sock = NET_INVALID;
        LOCK_LEAVE(g_sock_lock);
        net_close(sock);
        xc_infof("[mconnect] 客户端已断开");

        /* 客户端走人 → 请求主线程清掉所有 AI 对象。
         * 不能在网络线程直接调用：ai_remove 会调 SimConnect，而 SimConnect
         * 客户端不是线程安全的（见文件头约束）。 */
        InterlockedExchange(&g_clear_players_req, 1);
        g_csl_loaded_n = 0;
        g_csl_missing_n = 0;
    }
    return 0;
}

/* ---------------- 状态上报 ---------------- */

/* csl_status：协议沿用 XConnect 的名字（客户端按 type 处理），
 * 语义改为"已成功注入的机型列表" / "机型目录里找不到的机型"。
 * missing 只收 catalog_miss（catalog_match 彻底未命中）；AI 创建失败、
 * UNRECOGNIZED_ID 风暴等暂态失败会退避重试，不能报成"缺模型"。 */
static void refresh_status(void) {
    char loaded[PLAYER_MAX][8];
    char missing[PLAYER_MAX][8];
    int ln = 0, mn = 0, i, ac = 0, pd = 0, changed = 0;
    char line[4096];
    int n;

    memset(loaded, 0, sizeof(loaded));
    memset(missing, 0, sizeof(missing));

    players_stats(&ac, &pd, &ln, loaded, PLAYER_MAX);

    /* 机型目录里真正没有的（catalog_miss）才标为缺模型；暂态失败会重试 */
    LOCK_ENTER(g_players_lock);
    for (i = 0; i < PLAYER_MAX; i++) {
        Player* p = &g_players[i];
        if (!p->active || !p->icao[0]) continue;
        if (p->state == AI_STATE_FAILED && p->catalog_miss) {
            int k, dup = 0;
            for (k = 0; k < mn; k++)
                if (_stricmp(missing[k], p->icao) == 0) { dup = 1; break; }
            if (!dup && mn < PLAYER_MAX)
                snprintf(missing[mn++], 8, "%s", p->icao);
        }
    }
    LOCK_LEAVE(g_players_lock);

    if (ln != g_csl_loaded_n || mn != g_csl_missing_n) changed = 1;
    for (i = 0; i < ln && !changed; i++)
        if (strcmp(loaded[i], g_csl_loaded[i]) != 0) changed = 1;
    for (i = 0; i < mn && !changed; i++)
        if (strcmp(missing[i], g_csl_missing[i]) != 0) changed = 1;
    if (!changed) return;

    memcpy(g_csl_loaded, loaded, sizeof(loaded[0]) * (size_t)ln);
    memcpy(g_csl_missing, missing, sizeof(missing[0]) * (size_t)mn);
    g_csl_loaded_n = ln;
    g_csl_missing_n = mn;

    /* 用 XSTR_APPEND 而非 `n += snprintf(...)`：截断时 snprintf 返回
     * "本应写入的长度"，大于实际剩余空间 → n 越过 sizeof(line) →
     * 下一轮 `sizeof(line) - n` 溢出成巨大 size_t → 越界写。
     * 与 XConnect 的 refresh_csl_status 是同一份逻辑、同一个坑。 */
    n = snprintf(line, sizeof(line),
                 "{\"type\":\"csl_status\",\"sim\":\"msfs\","
                 "\"active\":%d,\"pending\":%d,\"loaded\":[", ac, pd);
    if (n < 0) n = 0;
    if (n >= (int)sizeof(line)) n = (int)sizeof(line) - 1;
    for (i = 0; i < ln; i++)
        XSTR_APPEND(line, n, "%s\"%s\"", i ? "," : "", loaded[i]);
    XSTR_APPEND(line, n, "],\"missing\":[");
    for (i = 0; i < mn; i++)
        XSTR_APPEND(line, n, "%s\"%s\"", i ? "," : "", missing[i]);
    XSTR_APPEND(line, n, "]}");

    LOCK_ENTER(g_sock_lock);
    if (g_client_sock != NET_INVALID) net_send_line(g_client_sock, line);
    LOCK_LEAVE(g_sock_lock);
}

/* ---------------- SimConnect 派发回调 ---------------- */

/* 异常日志限流（性能）：对象被模拟器回收后 50Hz 写全部逐次异步报
 * UNRECOGNIZED_ID，每秒可达数百条。逐条写日志既是磁盘 I/O 热点，也会
 * 把其他诊断行淹没（实测一份 82151 行日志里 92.7% 是 EXCEPTION）。
 * 每个 1s 窗口最多逐条记 3 条，其余聚合计数，由 10s 心跳补一条汇总。
 * players_on_sc_exception 的风暴检测不受影响（时间戳照常入环形缓冲）。 */
#define EXC_LOG_MAX_PER_SEC 3

static double s_exc_win_start = 0.0;
static int    s_exc_win_logged = 0;
static unsigned s_exc_suppressed = 0;

/* 必须与 SDK 的 SIMCONNECT_EXCEPTION 枚举**逐个对齐**（SimConnect.h:162）。
 * 早期这里抄的是一份 FS2004/ESP 时代的老表，从第 8 项起全部错位：真实码
 * 0x19(ILLEGAL_OPERATION) 被印成 "ALREADY_SUBSCRIBED"、0x1d(DUPLICATE_ID)
 * 被印成 "CLIENT_DATA_NOT_FOUND"（这个枚举值根本不存在）—— 排查时按错的
 * 名字去猜，方向必然跑偏。 */
static const char* exc_name(unsigned long code) {
    static const char* kExcNames[] = {
        "NONE", "ERROR", "SIZE_MISMATCH", "UNRECOGNIZED_ID", "UNOPENED",
        "VERSION_MISMATCH", "TOO_MANY_GROUPS", "NAME_UNRECOGNIZED",
        "TOO_MANY_EVENT_NAMES", "EVENT_ID_DUPLICATE", "TOO_MANY_MAPS",
        "TOO_MANY_OBJECTS", "TOO_MANY_REQUESTS", "WEATHER_INVALID_PORT",
        "WEATHER_INVALID_METAR", "WEATHER_UNABLE_TO_GET_OBSERVATION",
        "WEATHER_UNABLE_TO_CREATE_STATION",
        "WEATHER_UNABLE_TO_REMOVE_STATION", "INVALID_DATA_TYPE",
        "INVALID_DATA_SIZE", "DATA_ERROR", "INVALID_ARRAY",
        "CREATE_OBJECT_FAILED", "LOAD_FLIGHTPLAN_FAILED",
        "OPERATION_INVALID_FOR_OBJECT_TYPE", "ILLEGAL_OPERATION",
        "ALREADY_SUBSCRIBED", "INVALID_ENUM", "DEFINITION_ERROR",
        "DUPLICATE_ID", "DATUM_ID", "OUT_OF_BOUNDS", "ALREADY_CREATED",
        "OBJECT_OUTSIDE_REALITY_BUBBLE", "OBJECT_CONTAINER", "OBJECT_AI",
        "OBJECT_ATC", "OBJECT_SCHEDULE", "JETWAY_DATA", "ACTION_NOT_FOUND",
        "NOT_AN_ACTION", "INCORRECT_ACTION_PARAMS",
        "GET_INPUT_EVENT_FAILED", "SET_INPUT_EVENT_FAILED",
        "EVENT_NAME_RESERVED", "INTERNAL", "CAMERA_API"
    };
    if (code < sizeof(kExcNames) / sizeof(kExcNames[0]))
        return kExcNames[code];
    return NULL;
}

static void exc_log_pump(void) {   /* 10s 心跳调用：补汇总行 */
    if (s_exc_suppressed) {
        xc_logf("sc: 过去窗口内另有 %lu 条 EXCEPTION 未逐条记录（限流）",
                (unsigned long)s_exc_suppressed);
        s_exc_suppressed = 0;
    }
}

static void mconnect_log_exception(unsigned long code, unsigned long sendID,
                                   unsigned long index) {
    double now = xc_now_sec();
    if (now - s_exc_win_start >= 1.0) {
        s_exc_win_start = now;
        s_exc_win_logged = 0;
    }
    if (s_exc_win_logged < EXC_LOG_MAX_PER_SEC) {
        const char* nm = exc_name(code);
        s_exc_win_logged++;
        if (nm)
            xc_logf("sc: EXCEPTION 0x%02lx(%s) sendID=%lu index=%lu",
                    code, nm, sendID, index);
        else
            xc_logf("sc: EXCEPTION 0x%02lx sendID=%lu index=%lu",
                    code, sendID, index);
    } else {
        s_exc_suppressed++;
    }
}

static void CALLBACK dispatch_proc(SC_RECV* pData, DWORD cbData, void* ctx) {
    (void)cbData;
    (void)ctx;
    if (!pData) return;

    switch (pData->dwID) {
    case SC_RECV_ID_OPEN:
        sc_on_open_info((const SC_RECV_OPEN*)pData);
        break;

    case SC_RECV_ID_SIMOBJECT_DATA: {
        const SC_RECV_SIMOBJECT_DATA* d = (const SC_RECV_SIMOBJECT_DATA*)pData;
        /* AI 对象存活探针：RequestID 落在 AI_PROBE_REQ_BASE 段。
         * 有回包 = 对象还活着（写入失败/OOM/被回收都能据此区分）。 */
        if (d && d->dwRequestID >= AI_PROBE_REQ_BASE) {
            players_on_probe_reply(d->dwRequestID, &d->dwData, cbData);
            break;
        }
        datadefs_on_simobject_data(pData, cbData);
        break;
    }

    case SC_RECV_ID_ASSIGNED_OBJECT_ID: {
        const SC_RECV_ASSIGNED_OBJECT_ID* a =
            (const SC_RECV_ASSIGNED_OBJECT_ID*)pData;
        players_on_assigned_object(a->dwRequestID, a->dwObjectID);
        break;
    }

    case SC_RECV_ID_SYSTEM_STATE:
        datadefs_on_system_state(pData);
        break;

    case SC_RECV_ID_EVENT: {
        /* SimStart / SimStop：用户进入飞行 / 退出飞行回主菜单的即时信号。
         * SimConnect 的 "Sim" 系统状态与这两个事件同源；事件比 1Hz 轮询快，
         * 用户在主菜单停留多久都不会再多上报一秒的假飞行数据。 */
        const SC_RECV_EVENT* e = (const SC_RECV_EVENT*)pData;
        if (e->dwEventID == EVENT_SIM_START)
            datadefs_set_flight_active(1);
        else if (e->dwEventID == EVENT_SIM_STOP)
            datadefs_set_flight_active(0);
        break;
    }

    case SC_RECV_ID_EVENT_FILENAME: {
        /* AircraftLoaded 事件：szFileName 是当前加载的 aircraft.cfg 完整路径。
         * 注册号的 fallback 来源；权威来源是 SimVar LIVERY NAME（2024 里
         * SimVar ATC ID 常被改成标点，事件路径常只到 preset cfg）。 */
        const SC_RECV_EVENT_FILENAME* f = (const SC_RECV_EVENT_FILENAME*)pData;
        if (f->dwEventID == EVENT_AIRCRAFT_LOADED && f->szFileName[0])
            datadefs_on_aircraft_loaded(f->szFileName);
        break;
    }

    case SC_RECV_ID_EXCEPTION: {
        const SC_RECV_EXCEPTION* e = (const SC_RECV_EXCEPTION*)pData;
        /* UNRECOGNIZED_ID 风暴检测：AI 对象被模拟器回收后 50Hz 写全部
         * 异步报此异常（同步 hr S_OK），players 里按速率判定并重建。 */
        players_on_sc_exception(e->dwException);
        /* 常见有意义的几个：SIZE_MISMATCH(2) / UNRECOGNIZED_ID(3) /
         * CREATE_OBJECT_FAILED(0x16) / NAME_UNRECOGNIZED(7)。
         * 逐条日志限流见 mconnect_log_exception。 */
        mconnect_log_exception((unsigned long)e->dwException,
                               (unsigned long)e->dwSendID,
                               (unsigned long)e->dwIndex);
        break;
    }

    case SC_RECV_ID_QUIT:
        xc_infof("[mconnect] 模拟器已退出");
        InterlockedExchange(&g_running, 0);
        break;

    case SC_RECV_ID_ENUMERATE_INPUT_EVENTS:
        inputev_on_enumerate(pData, cbData);
        break;

    case SC_RECV_ID_CLIENT_DATA:
        /* WASM 桥：响应字符串与 LVar 数组都从这里来 */
        wasmbridge_on_client_data(pData, cbData);
        /* PMDG SDK 桥：二进制数据广播（同一消息类型，按 DefineID 区分） */
        pmdgbridge_on_client_data(pData, cbData);
        break;

    case SC_RECV_ID_ENUMERATE_SIMOBJECT_AND_LIVERY_LIST: {
        const SC_RECV_ENUM_SIMOBJECT_LIVERY_LIST* l =
            (const SC_RECV_ENUM_SIMOBJECT_LIVERY_LIST*)pData;
        DWORD need = (DWORD)(sizeof(SC_RECV_ENUM_SIMOBJECT_LIVERY_LIST) -
                             sizeof(SC_ENUM_SIMOBJECT_LIVERY));
        DWORD i;
        if (cbData < need) break;
        for (i = 0; i < l->dwArraySize; i++) {
            const SC_ENUM_SIMOBJECT_LIVERY* it = &l->rgData[i];
            if (cbData < need + (i + 1) * sizeof(SC_ENUM_SIMOBJECT_LIVERY)) break;
            catalog_add_enumerated(it->AircraftTitle, it->LiveryName);
        }
        if (g_verbose_flag)
            xc_logf("sc: enumerate livery page %lu/%lu n=%lu",
                    (unsigned long)l->dwEntryNumber, (unsigned long)l->dwOutOf,
                    (unsigned long)l->dwArraySize);
        break;
    }

    default:
        break;   /* 2024 新增的其它消息类型：忽略 */
    }
}

/* 订阅 AircraftLoaded 系统事件：拿到当前 aircraft.cfg 的完整路径，
 * 从中读涂装注册的 atc_id。必须在 sc_open 之后调用（首次连接 + 每次重连）。
 *
 * 关键：只在连接建立后订阅，事件是"下次加载飞机时"才投递 —— 如果 MConnect
 * 在用户已经进飞行后才启动，就拿不到事件。因此主循环还每秒用
 * RequestSystemState("AircraftLoaded") 主动补问（见 sim_loop）。两条路互补。 */
static void subscribe_aircraft_loaded(void) {
    HRESULT hr;
    if (!g_sc.SubscribeToSystemEvent) return;
    hr = g_sc.SubscribeToSystemEvent(g_sc_handle, EVENT_AIRCRAFT_LOADED,
                                     "AircraftLoaded");
    if (FAILED(hr))
        xc_logf("[reg] SubscribeToSystemEvent(AircraftLoaded) failed hr=0x%08lx",
                (unsigned long)hr);
}

/* 订阅 SimStart / SimStop：退出飞行（回主菜单）时立刻通知客户端断开 FSD。
 * 事件订阅失败不影响 1Hz 的 RequestSystemState("Sim") 兜底。 */
static void subscribe_flight_events(void) {
    HRESULT hr;
    if (!g_sc.SubscribeToSystemEvent) return;
    hr = g_sc.SubscribeToSystemEvent(g_sc_handle, EVENT_SIM_START, "SimStart");
    if (FAILED(hr))
        xc_logf("[flight] SubscribeToSystemEvent(SimStart) failed hr=0x%08lx",
                (unsigned long)hr);
    hr = g_sc.SubscribeToSystemEvent(g_sc_handle, EVENT_SIM_STOP, "SimStop");
    if (FAILED(hr))
        xc_logf("[flight] SubscribeToSystemEvent(SimStop) failed hr=0x%08lx",
                (unsigned long)hr);
}

/* ---------------- SimConnect 断线重连 ----------------
 *
 * 模拟器被重启（退出再开 / 重新载入飞行）时，旧 SimConnect 管道会被
 * 服务端关闭，但本进程收不到 QUIT（QUIT 只在"正常退出且连接还在"时投递），
 * 于是出现"静默死亡"：
 *   - CallDispatch 不再投递任何 SIMOBJECT_DATA；
 *   - g_flight 停在最后一帧（往往是 0,0 附近的默认值）→ 客户端据此向
 *     服务器上报错误坐标，在线地图看不到自己；
 *   - AICreateNonATCAircraft 返回 0xc000014b (STATUS_PIPE_BROKEN) →
 *     所有他机 AI 创建失败，游戏里看不到其他飞机。
 * 唯一可靠的检测信号是"数据新鲜度"：曾经收到过帧（age>=0），但超过
 * STALE_SEC 秒没有新帧。此时主动 close→load→open 重建会话，并重注册
 * 全部数据定义与事件映射。 */

#define SC_STALE_SEC      8.0    /* 超过 8s 无新帧判定断线（正常 20~50Hz） */
#define SC_RECONNECT_COOL 20.0   /* 两次重连最小间隔，防模拟器未就绪时刷屏 */

static double g_last_reconnect = -1.0;

static void reconnect_simconnect(void) {
    char err[512];
    double age = datadefs_frame_age();

    /* 从未收到过帧：模拟器可能还没进飞行 / 仍在加载，交给初始流程，不重连 */
    if (age < 0.0) return;
    if (age < SC_STALE_SEC) return;
    /* 冷却期：上一次重连还没来得及收到首帧，不要重复折腾 */
    if (g_last_reconnect >= 0.0 &&
        xc_now_sec() - g_last_reconnect < SC_RECONNECT_COOL)
        return;

    g_last_reconnect = xc_now_sec();
    xc_infof("[mconnect] SimConnect 数据停滞 %.1fs，尝试重连…", age);

    /* 1) 先清 AI（旧 handle 上的对象已失效）与各类会话态 */
    players_remove_all();
    wasmbridge_shutdown();
    pmdgbridge_shutdown();
    sc_close();
    datadefs_session_reset();
    g_title_seen[0] = '\0';
    g_last_sysstate = -1.0;
    g_last_csl_status = -1.0;

    /* 2) 重新装载 DLL + 打开连接。
     * sc_load 会 memset g_sc 并重新 LoadLibrary —— 模拟器重启后
     * SimConnect.dll 路径/版本可能变化，必须重新解析所有函数指针。 */
    if (sc_load(err, sizeof(err)) != 0) {
        xc_infof("[x] 重连失败：%s", err);
        return;
    }
    if (sc_open(dispatch_proc, NULL) != 0) {
        xc_infof("[!] 重连暂未成功（模拟器可能仍在启动），%0.fs 后重试",
                 SC_RECONNECT_COOL);
        return;
    }
    xc_infof("  模拟器: MSFS %s（模块化机型支持: %s）",
             sc_sim_name(), g_sc.supports_modular ? "是" : "否");

    /* 3) 新 handle 上重建全部数据定义 / 事件映射 / 能力枚举 */
    datadefs_init();
    datadefs_register_ai();
    datadefs_register_xpdr();
    datadefs_register_ai_parts();
    datadefs_register_aux();
    datadefs_register_ini_lights();
    datadefs_register_ai_atcid();
    players_channels_reset();   /* 新 handle：灯/引擎通道要重新注册 */
    control_init();
    if (g_sc.EnumerateSimObjectsAndLiveries && g_sc.supports_modular)
        g_sc.EnumerateSimObjectsAndLiveries(
            g_sc_handle, players_next_request_id(), SC_SIMOBJECT_TYPE_AIRCRAFT);
    inputev_request_enum();
    wasmbridge_init();
    subscribe_aircraft_loaded();
    subscribe_flight_events();
    datadefs_register_livery_name();
    xc_infof("[mconnect] 重连完成，等待新的飞行数据帧");
}

/* ---------------- 主循环 ---------------- */

static void sim_loop(void) {
    while (g_running) {
        double now;
        int has_client;

        /* 1) 派发：把这一帧模拟器发来的所有消息处理掉 */
        g_sc.CallDispatch(g_sc_handle, dispatch_proc, NULL);

        now = xc_now_sec();

        /* 1a) 断线检测与自动重连（必须在派发之后、使用 g_sc_handle 之前） */
        reconnect_simconnect();

        /* 1b) 外部机型档案热加载（每 2s 检查 profiles.json） */
        aircraftdb_tick();

        /* 2) 驱动 AI 对象（建/换/写位置）—— 必须在本线程 */
        update_players(now);
        /* 网络线程请求的"客户端断开 → 清空 AI"也放到本线程执行 */
        if (InterlockedExchange(&g_clear_players_req, 0))
            players_remove_all();

        /* 2b) 执行客户端的反向控制命令（应答机/频率）。
         * 网络线程只入队；真正 TransmitClientEvent 必须在本线程。 */
        control_drain();

        /* 2c) WASM 桥状态机 + 命令发送（ClientData 只能在主线程碰） */
        wasmbridge_poll(now);
        /* PMDG SDK 桥状态机（超时判定：没开 EnableDataBroadcast 会停在这里） */
        pmdgbridge_poll(now);

        /* 2d) 换机模后重新枚举 Input Events。
         * InputEvent 表是**每个机模独有**的，换机模（或首次进座舱）后
         * 旧表全部失效，不重枚举的话深度机模写入会一直失败。 */
        if (g_flight.title[0] && strcmp(g_flight.title, g_title_seen) != 0) {
            snprintf(g_title_seen, sizeof(g_title_seen), "%s", g_flight.title);
            xc_logf("inputev: aircraft changed -> \"%s\", re-enumerate",
                    g_title_seen);
            /* 换机模：旧机型的能力表全部作废，等新机模枚举回来再报 */
            aircaps_on_aircraft_change(g_title_seen);
            /* 解析该机型用哪套写法（FBW 写 LVar / PMDG 旋钮 / 默认机走标准事件） */
            control_set_aircraft(g_title_seen, datadefs_icao());
            /* PMDG 机型才初始化 SDK 桥（通道名是 PMDG 专属的，
             * 非 PMDG 机模上请求会失败，没必要制造日志噪音）。
             * 737 和 777 的通道名/ID/偏移/事件号**全都不同**，
             * 必须按档案 id 区分（见 pmdgbridge.h 的协议对照表）。 */
            if (aircraftdb_current() &&
                strncmp(aircraftdb_current()->id, "pmdg-", 5) == 0) {
                PmdgType pt = PMDG_TYPE_NONE;
                if (strncmp(aircraftdb_current()->id, "pmdg-777", 8) == 0)
                    pt = PMDG_TYPE_777;
                else if (strncmp(aircraftdb_current()->id, "pmdg-737", 8) == 0)
                    pt = PMDG_TYPE_737;
                pmdgbridge_shutdown();
                if (pt != PMDG_TYPE_NONE) pmdgbridge_init(pt);
            }
            inputev_request_enum();
        }

        /* 2e) 机型能力变化时主动推给客户端（客户端据此渲染可选项） */
        if (aircaps_tick()) {
            char caps[4096];
            LOCK_ENTER(g_sock_lock);
            if (g_client_sock != NET_INVALID &&
                aircaps_build_json(caps, sizeof(caps)) > 0) {
                net_send_line(g_client_sock, caps);
                if (g_verbose_flag)
                    xc_logf("net: aircraft_caps pushed (%d bytes)",
                            (int)strlen(caps));
            }
            LOCK_LEAVE(g_sock_lock);
        }

        /* 3) 飞行状态变化：推送 flight_status，客户端据此在退出飞行后
         * 自动断开 FSD。独立于 5Hz flight_data，保证主菜单里也能立刻收到。 */
        LOCK_ENTER(g_sock_lock);
        has_client = (g_client_sock != NET_INVALID);
        LOCK_LEAVE(g_sock_lock);
        {
            int chg = datadefs_take_flight_active_change();
            if (chg && has_client) {
                char status[160];
                snprintf(status, sizeof(status),
                         "{\"type\":\"flight_status\",\"in_flight\":%d,"
                         "\"reason\":\"%s\"}",
                         chg > 0 ? 1 : 0,
                         chg > 0 ? "sim_start" : "sim_stop");
                LOCK_ENTER(g_sock_lock);
                if (g_client_sock != NET_INVALID)
                    net_send_line(g_client_sock, status);
                LOCK_LEAVE(g_sock_lock);
            }
        }

        if (has_client && now - g_last_send >= DATA_INTERVAL) {
            char line[4096];
            int rc;
            datadefs_build_flight_json(line, sizeof(line));
            LOCK_ENTER(g_sock_lock);
            rc = (g_client_sock != NET_INVALID)
                 ? net_send_line(g_client_sock, line) : 1;
            LOCK_LEAVE(g_sock_lock);
            if (rc != 0) {
                /* 发送失败通常是客户端断开，net 线程会回收 socket */
                xc_logf("send flight_data failed");
            }
            g_last_send = now;
        }

        /* 4) 状态上报（变化时） */
        if (has_client && now - g_last_csl_status >= 1.0) {
            g_last_csl_status = now;
            refresh_status();
        }

        /* 5) 系统状态轮询（1Hz）：模拟器是否在飞行中 + 当前 aircraft.cfg 路径。
         * AircraftLoaded 事件只在订阅后"下次加载飞机"时投递；MConnect 晚于
         * 进飞行启动时收不到，用 RequestSystemState 补问（回包是部分路径，
         * 由 catalog_resolve_cfg_path 补全后读 atc_id）。 */
        if (now - g_last_sysstate >= 1.0 && g_sc.RequestSystemState) {
            g_last_sysstate = now;
            g_sc.RequestSystemState(g_sc_handle, REQ_SYSSTATE, "Sim");
            g_sc.RequestSystemState(g_sc_handle, REQ_AIRCRAFT_LOADED,
                                    "AircraftLoaded");
            /* LIVERY NAME 是 ONCE 请求：换机/换涂装时事件可能收不到，
             * 1Hz 补问一次，避免注册号一直停在上一架飞机。 */
            datadefs_refresh_livery_name();
        }

        /* 6) 心跳日志（10s），便于确认线程活着；顺带补异常日志限流的汇总行 */
        if (now - g_last_loop_log >= 10.0) {
            int ac = 0, pd = 0;
            g_last_loop_log = now;
            players_stats(&ac, &pd, NULL, NULL, 0);
            xc_logf("loop alive: ai_active=%d pending=%d client=%d catalog=%d",
                    ac, pd, has_client, catalog_count());
            exc_log_pump();
        }

        /* 空闲降频：无客户端且无 AI 时主循环没有实时职责（断线检测看的是
         * 数据新鲜度，25ms 的派发节奏足够），把唤醒频率从 100Hz 降到 40Hz。
         * 有客户端（要 5Hz 发 flight_data、20Hz 驱动 AI）时保持 10ms。 */
        {
            int ac = 0, pd = 0;
            players_stats(&ac, &pd, NULL, NULL, 0);
            Sleep((has_client || ac || pd) ? 10 : 25);
        }
    }
}

/* ---------------- 入口 ---------------- */

static void init_paths(void) {
    char* p;
    GetModuleFileNameA(NULL, g_exe_dir, sizeof(g_exe_dir));
    p = strrchr(g_exe_dir, '\\');
    if (p) *p = '\0';
    snprintf(g_log_path, sizeof(g_log_path), "%s\\mconnect.log", g_exe_dir);
}

/* 选监听端口。默认 51002（避开 X-Plane XConnect 的 51001），被占用再退到
 * 51003/51004。客户端可用 mconnect_port 配置，所以换端口不会连不上——
 * 只是需要用户改配置，因此在 stdout 与日志里明确打印实际端口。 */
static int bind_listen(void) {
    static const int kPorts[] = { LISTEN_PORT, LISTEN_PORT_ALT1, LISTEN_PORT_ALT2 };
    size_t i;
    for (i = 0; i < sizeof(kPorts) / sizeof(kPorts[0]); i++) {
        g_listen_sock = net_listen(kPorts[i]);
        if (g_listen_sock != NET_INVALID) {
            g_listen_port = kPorts[i];
            return 1;
        }
        xc_logf("net: port %d busy", kPorts[i]);
    }
    return 0;
}

/* --scan 显式机型目录（可重复：2020/2024 Community 分开传）。
 * 静态存储：catalog 扫描线程异步读取。 */
#define SCAN_DIRS_MAX 4
static char g_scan_dirs[SCAN_DIRS_MAX][MAX_PATH];
static int  g_n_scan_dirs = 0;

static void catalog_start_from_args(void) {
    const char* dirs[SCAN_DIRS_MAX];
    int i;
    for (i = 0; i < g_n_scan_dirs; i++) dirs[i] = g_scan_dirs[i];
    catalog_start_scan_dirs(g_n_scan_dirs ? dirs : NULL, g_n_scan_dirs);
}

int main(int argc, char** argv) {
    char err[512];
    const char* arg;
    int i;
    int port_arg = 0;
    int scan_only = 0;
    int dump_input = 0;
    int dump_wasm = 0;
    int wasm_selftest = 0;
    int dump_profiles = 0;
    int parts_probe = 0;
    int toggle_labels = 0;

    init_paths();

#ifdef MCONNECT_GUI
    /* GUI 子系统（无控制台）：stdout 不可见。诊断类参数改从 MConnectConsole.exe
     * 运行才能看到输出；这里先写日志，避免用户以为命令没生效。 */
    {
        int k;
        int diagnostic = 0;
        for (k = 1; k < argc; k++) {
            if (_stricmp(argv[k], "--help") == 0 || _stricmp(argv[k], "-h") == 0 ||
                _stricmp(argv[k], "--dump-input") == 0 ||
                _stricmp(argv[k], "--dump-wasm") == 0 ||
                _stricmp(argv[k], "--wasm-selftest") == 0 ||
                _stricmp(argv[k], "--dump-profiles") == 0 ||
                _stricmp(argv[k], "--parts-probe") == 0 ||
                _stricmp(argv[k], "--scan-only") == 0)
                diagnostic = 1;
        }
        if (diagnostic) {
            /* init_paths() 已完成，日志路径可用 */
            xc_logf("提示：本程序为无窗口模式，诊断输出请改用 "
                    "MConnectConsole.exe（同目录）运行相同参数。");
        }
    }
#else
    SetConsoleOutputCP(CP_UTF8);
#endif

    /* 参数：--port N / --scan <dir> / --simconnect <dll|dir> / --verbose */
    for (i = 1; i < argc; i++) {
        arg = argv[i];
        if (_stricmp(arg, "--port") == 0 && i + 1 < argc) {
            port_arg = atoi(argv[++i]);
        } else if (_stricmp(arg, "--scan") == 0 && i + 1 < argc) {
            /* 可重复：客户端设置里 2020/2024 Community 分开选择，逐个透传 */
            if (g_n_scan_dirs < SCAN_DIRS_MAX) {
                snprintf(g_scan_dirs[g_n_scan_dirs], MAX_PATH, "%s", argv[++i]);
                g_n_scan_dirs++;
            } else {
                xc_logf("mconnect: --scan 超过 %d 个，忽略 %s",
                        SCAN_DIRS_MAX, argv[++i]);
            }
        } else if (_stricmp(arg, "--simconnect") == 0 && i + 1 < argc) {
            SetEnvironmentVariableA("MCONNECT_SIMCONNECT", argv[++i]);
        } else if (_stricmp(arg, "--verbose") == 0 || _stricmp(arg, "-v") == 0) {
            g_verbose_flag = 1;
        } else if (_stricmp(arg, "--scan-only") == 0) {
            /* 只扫描机型目录并打印统计，不连模拟器、不监听端口。
             * 用于装机后确认"他机模型能不能被找到"，也可在 CI 里跑。 */
            scan_only = 1;
        } else if (_stricmp(arg, "--dump-input") == 0) {
            /* 连上模拟器后把当前机模的 Input Events 全部写进日志，
             * 用来查"我要按的按钮到底叫什么名字"（深度机模调试必备）。 */
            dump_input = 1;
        } else if (_stricmp(arg, "--dump-wasm") == 0) {
            /* 检查 WASM 桥是否可用（是否装了 MobiFlight WASM 模块）。 */
            dump_wasm = 1;
        } else if (_stricmp(arg, "--wasm-selftest") == 0) {
            /* 端到端自检：写一个 LVar 再读回来。状态 ready 只证明"注册握手成功"，
             * 不证明 RPN 真的被执行 —— 这条命令才证明写入链路可用。
             * 需要在飞行中运行（LVar 只在载入飞行后存在）。 */
            wasm_selftest = 1;
        } else if (_stricmp(arg, "--dump-profiles") == 0) {
            /* 打印机型档案表（不连模拟器）。用于确认某机型被哪个档案命中、
             * 该档案支持哪些操作，以及各机模的已知限制。 */
            dump_profiles = 1;
        } else if (_stricmp(arg, "--parts-probe") == 0) {
            /* 真机能力探针：注入一架带完整 canonical parts 的临时 AI 飞机，
             * 观察 SimVar 写入与灯光事件在当前 MSFS 版本是否被接受，打印结论后退出。 */
            parts_probe = 1;
        } else if (_stricmp(arg, "--traffic-lib") == 0 && i + 1 < argc) {
            /* 启动时指定 AI 模型库偏好：auto / fsltl / aig。
             * 与设置里的 msfs_traffic_lib 等价，launcher 会透传。 */
            const char* v = argv[++i];
            int lib = CAT_LIB_AUTO;
            if (_stricmp(v, "fsltl") == 0) lib = CAT_LIB_FSLTL;
            else if (_stricmp(v, "aig") == 0) lib = CAT_LIB_AIG;
            catalog_set_lib(lib);
        } else if (_stricmp(arg, "--labels") == 0) {
            /* 连上后翻转一次 MSFS 内置"机模标签"（显示的是 AI 的 ATC ID，
             * 本插件把它写成远端呼号）。toggle 语义：标签已开启时会被关闭。 */
            toggle_labels = 1;
        } else if (_stricmp(arg, "--help") == 0 || _stricmp(arg, "-h") == 0) {
            printf("MConnect %s — XFlySim MSFS 数据桥接 + AI 交通渲染\n\n"
                   "  MConnect.exe [选项]\n\n"
                   "  --port <n>         TCP 监听端口（默认 51002，占用时自动换 51003/51004）\n"
                   "  --scan <dir>       只用指定目录作为机型目录，可重复（默认自动探测 Community/Official）\n"
                   "  --scan-only        只扫描机型目录并打印统计，不连模拟器（排查机型匹配用）\n"
                   "  --dump-input       把当前机模的 Input Events 表写入日志（调试深度机模用）\n"
                   "  --dump-wasm        检查 WASM 桥（xflysim-bridge / MobiFlight）是否可用\n"
                   "  --wasm-selftest    WASM 桥端到端自检：写一个 LVar 再读回（需在飞行中）\n"
                   "  --dump-profiles    打印机型档案表（各机模的实测写法与限制）\n"
                   "  --parts-probe      真机探针：注入临时 AI 飞机，检测部件 SimVar/灯光事件是否可写\n"
                   "  --labels           翻转 MSFS 内置机模标签（标签显示 AI 呼号，toggle 语义）\n"
                   "  --traffic-lib <s>  AI 模型库偏好：auto（默认）/ fsltl / aig\n"
                   "  --simconnect <p>   指定 SimConnect.dll 路径（或所在目录）\n"
                   "  --verbose, -v      详细日志（打印每批玩家/枚举分页）\n"
                   "  --help, -h         显示本帮助\n",
                   MCONNECT_VER);
            return 0;
        }
    }
    (void)port_arg;   /* 端口目前固定序列，保留参数位以便将来支持 */

    xc_infof("MConnect %s (%s %s)", MCONNECT_VER, __DATE__, __TIME__);
    xc_infof("  日志: %s", g_log_path);
    xc_logf("==== MConnect start ====");
    xc_logf("exe dir: %s", g_exe_dir);
    xc_logf("catalog: AI 模型库偏好 = %s", catalog_lib_name(catalog_lib()));
    /* 外部机型档案：MConnect.exe 同目录 profiles.json（热加载） */
    aircraftdb_init();

    /* 1. 锁 */
    InitializeCriticalSection(&g_lock_players);
    InitializeCriticalSection(&g_lock_sock);
    g_players_lock = &g_lock_players;
    g_sock_lock = &g_lock_sock;

    /* 2. 网络 */
    if (net_init() != 0) {
        xc_infof("[x] 网络初始化失败");
        return 1;
    }

    /* --dump-profiles：打印机型档案表，无需模拟器 */
    if (dump_profiles) {
        aircraftdb_dump();
        printf("机型档案: %d 个（详见日志 %s）\n", aircraftdb_count(), g_log_path);
        return 0;
    }

    /* --scan-only：只扫描机型目录，无需模拟器与端口 */
    if (scan_only) {
        CatalogMatch sample;
        int waited = 0;

        catalog_start_from_args();
        while (!catalog_ready() && waited < 60000) {
            Sleep(100);
            waited += 100;
        }
        catalog_dump_stats();
        printf("机型目录条目数: %d（内置兜底表 %d 条）\n",
               catalog_count(), catalog_builtin_count());

        /* 抽样验证：用几个常见机型看能否匹配到可创建的标题 */
        {
            static const char* kSamples[] = {
                "B738", "A20N", "A320", "A388", "B77W", "A359", "E190",
                "C172", "XXXX"
            };
            size_t k;
            printf("\n抽样匹配（机型 / 航司 / 尾号 → 容器标题 + 涂装）：\n");
            for (k = 0; k < sizeof(kSamples) / sizeof(kSamples[0]); k++) {
                catalog_match(kSamples[k], "CCA", "", &sample);
                if (sample.found)
                    printf("  %-6s -> level=%d  \"%s\"  livery=\"%s\"%s\n",
                           kSamples[k], sample.level, sample.title,
                           sample.livery, sample.modular ? "  [modular]" : "");
                else
                    printf("  %-6s -> 未匹配\n", kSamples[k]);
            }
        }
        catalog_stop(2000);
        return 0;
    }

    if (!bind_listen()) {
        xc_infof("[x] 端口 %d/%d/%d 全部被占用，无法监听",
                 LISTEN_PORT, LISTEN_PORT_ALT1, LISTEN_PORT_ALT2);
        return 1;
    }
    xc_infof("  监听: 127.0.0.1:%d", g_listen_port);
    xc_logf("net: listening on %d", g_listen_port);

    /* 3. SimConnect 装载与连接 */
    if (sc_load(err, sizeof(err)) != 0) {
        xc_infof("[x] %s", err);
        xc_infof("    请确认已安装 Microsoft Flight Simulator 2020 或 2024。");
        return 1;
    }
    if (sc_open(dispatch_proc, NULL) != 0) {
        xc_infof("[x] 无法连接模拟器（SimConnect_Open 失败）");
        xc_infof("    请先启动 MSFS 并进入主菜单或飞行，再运行 MConnect。");
        return 1;
    }
    xc_infof("  模拟器: MSFS %s（模块化机型支持: %s）",
             sc_sim_name(), g_sc.supports_modular ? "是" : "否");

    /* 4. 数据定义 */
    if (datadefs_init() != 0) {
        xc_infof("[x] SimConnect 数据定义创建失败（详见日志）");
        return 1;
    }
    if (datadefs_register_ai() != 0) {
        xc_infof("[!] AI 位置定义创建失败，他机将无法显示");
    }
    if (datadefs_register_xpdr() != 0) {
        xc_infof("[!] 应答机模式写入不可用（频率/码仍可设置）");
    }
    if (datadefs_register_ai_parts() != 0) {
        xc_infof("[!] AI 部件写入不可用（位置/其余功能正常）");
    }
    if (datadefs_register_aux() != 0) {
        xc_infof("[!] 辅助遥测不可用（flight_id/收听状态/扩展灯光不上报）");
    }
    /* 可选：MSFS 2020 的 SimConnect 不认 LVar calculator 变量，这里会失败，
     * 但已与 DEF_FLIGHT 主遥测隔离 —— 机型识别/位置/姿态全部照常。 */
    if (datadefs_register_ini_lights() != 0) {
        xc_infof("[!] IniBuilds A350 灯光覆盖不可用（不影响飞行数据）");
    }
    if (datadefs_register_ai_atcid() != 0) {
        xc_infof("[!] AI 呼号标签（ATC ID）不可用");
    }

    /* 4a. 订阅 AircraftLoaded：当前 aircraft.cfg 路径 → 涂装注册号 */
    subscribe_aircraft_loaded();
    subscribe_flight_events();
    datadefs_register_livery_name();

    /* 4b. 反向控制事件映射（应答机/频率设置） */
    if (control_init() != 0) {
        xc_infof("[!] 反向控制事件注册不完整，部分写入可能无效（详见日志）");
    } else {
        xc_infof("  反向控制: 应答机 / COM1-3 频率 可写");
    }
    if (toggle_labels) {
        control_set_labels_overlay(1);
        xc_infof("  --labels: 自绘呼号标签 overlay 已开启（roster 快照 labels_on=1）");
    }

    /* 4c. 真机能力探针：用一架临时 AI 飞机把 canonical parts 完整走一遍。
     * CI 无法验证"SimVar 对 AI 对象是否真的可写"，只能在真机跑这个开关。
     * 不启动网络线程，12 秒后打印结论并退出。 */
    if (parts_probe) {
        char probe_json[1200];
        Json* probe_root;
        int waited = 0;
        int active = 0, pending = 0, loaded_n = 0;
        char loaded[8][8] = { { 0 } };
        int pw = 0, pt = 0, lo = 0, lt = 0;
        double lat = g_flight.valid ? g_flight.lat_deg : 0.0;
        double lon = g_flight.valid ? g_flight.lon_deg : 0.0;
        double alt = g_flight.valid ? g_flight.alt_msl_ft : 0.0;

        xc_infof("  parts 探针：注入临时 AI 飞机 XPROBE1，约 12 秒后输出结论");
        /* 探针提前返回，不会走到下面正常的后台扫描；这里先启动以便匹配 C172 容器标题 */
        catalog_start_from_args();
        players_set_probe_mode(1);   /* 探针不等扫描：12s 窗口，用内置 C172 */
        snprintf(probe_json, sizeof(probe_json),
                 "{\"data\":[{\"callsign\":\"XPROBE1\",\"aircraft\":\"C172\","
                 "\"latitude\":%.7f,\"longitude\":%.7f,\"altitude\":%.1f,"
                 "\"heading\":0,\"ground_speed\":0,\"on_ground\":1,"
                 "\"parts\":{\"gear_down\":1,\"flaps_pct\":0,\"spoilers_out\":0,"
                 "\"on_ground\":1,\"engine_count\":1,\"engine_type\":\"P\","
                 "\"gear_type\":\"fixed\",\"parts_source\":\"fsd_parts\","
                 "\"engines\":{\"1\":{\"on\":0}},"
                 "\"lights\":{\"beacon_on\":1,\"landing_on\":1,\"taxi_on\":1,"
                 "\"nav_on\":1,\"strobe_on\":1,\"logo_on\":1}}}]}",
                 lat, lon, alt);
        probe_root = json_parse(probe_json);
        if (probe_root) {
            handle_player_list(probe_root);
            json_free(probe_root);
        } else {
            xc_infof("[x] 探针 JSON 构造失败");
        }
        while (waited < 12000) {
            g_sc.CallDispatch(g_sc_handle, dispatch_proc, NULL);
            update_players(xc_now_sec());
            Sleep(100);
            waited += 100;
        }
        players_stats(&active, &pending, &loaded_n, loaded, 8);
        players_parts_status(&pw, &pt, &lo, &lt);
        xc_infof("parts probe: ai_objects=%d pending=%d "
                 "parts_setdata=%s light_events=%s",
                 active, pending,
                 pt ? (pw ? "OK" : "FAILED") : "NOT_TRIED",
                 lt ? (lo ? "OK" : "FAILED") : "NOT_TRIED");
        if (active == 0)
            xc_infof("[!] 未创建出 AI 对象：确认已进入飞行（不是主菜单），并检查机型目录");
        players_remove_all();
        catalog_stop(500);
        sc_close();
        return 0;
    }

    /* 5. 机型目录（后台扫描，不阻塞） */
    catalog_start_from_args();

    /* 6. 2024：请求机型+涂装枚举（能力探测到的才发） */
    if (g_sc.EnumerateSimObjectsAndLiveries && g_sc.supports_modular) {
        HRESULT hr = g_sc.EnumerateSimObjectsAndLiveries(
            g_sc_handle, players_next_request_id(), SC_SIMOBJECT_TYPE_AIRCRAFT);
        xc_logf("sc: EnumerateSimObjectsAndLiveries hr=0x%08lx",
                (unsigned long)hr);
    }

    /* 6b. Input Events 枚举：拿到当前机模的自定义输入事件表。
     * 这是深度机模（Fenix/PMDG）唯一可写的通道——标准 SimConnect 事件
     * 对它们无效。枚举异步分页返回，由派发回调填充。
     * 机模切换后需要重新枚举（这里在检测到 TITLE 变化时重发，见主循环）。 */
    if (inputev_request_enum() == 0) {
        xc_infof("  Input Events: 已请求枚举（深度机模写入通道）");
    } else {
        xc_infof("[!] 当前 SimConnect 不支持 Input Events（深度机模无法写入）");
    }
    if (dump_input) {
        int waited = 0;
        while (waited < 8000) {
            Sleep(500);
            waited += 500;
            g_sc.CallDispatch(g_sc_handle, dispatch_proc, NULL);
            if (inputev_count() > 0 && waited > 3000) break;
        }
        inputev_dump(400);
        xc_infof("  Input Events 已写入日志（共 %d 条）", inputev_count());
        if (inputev_count() == 0) {
            xc_infof("[!] 未收到任何 Input Event：确认已载入飞行（不是主菜单）");
        }
        sc_close();
        return 0;
    }

    /* 6c. WASM 桥：执行任意 RPN 的通道。自研 xflysim-bridge（2020+2024）
     * 与 MobiFlight WASM Module 都兼容同一套 MF.* 协议，装任一个即可。
     * 未装 WASM 模块时会停在 FAILED，不影响其他功能。 */
    if (wasmbridge_init() == 0) {
        xc_infof("  WASM 桥: 已请求注册（RPN 通道，装 xflysim-bridge 或 "
                 "MobiFlight WASM 模块均可）");
    } else {
        xc_infof("  WASM 桥: 不可用（未装 WASM 模块，RPN 通道关闭）");
    }

    if (dump_wasm) {
        /* 两个前缀各给 5s（自研桥优先，失败回退 MobiFlight），留点余量 */
        int waited = 0;
        while (waited < 14000) {
            Sleep(500);
            waited += 500;
            g_sc.CallDispatch(g_sc_handle, dispatch_proc, NULL);
            wasmbridge_poll(xc_now_sec());
            if (wasmbridge_state() == WASM_STATE_READY ||
                wasmbridge_state() == WASM_STATE_FAILED) break;
        }
        /* 就绪后还要等补问的版本号回来（命令区一格，一次一条）：不等就
         * 永远打印空版本，容易让人以为模块版本没读到。 */
        if (wasmbridge_state() == WASM_STATE_READY) {
            char v[32];
            int k;
            for (k = 0; k < 15; k++) {
                if (wasmbridge_version(v, sizeof(v))) break;
                Sleep(100);
                g_sc.CallDispatch(g_sc_handle, dispatch_proc, NULL);
                wasmbridge_poll(xc_now_sec());
            }
        }
        wasmbridge_dump();
        xc_infof("  WASM 桥状态: %s（通道前缀 %s.*）",
                 wasmbridge_state_name(wasmbridge_state()), wasmbridge_prefix());
        {
            char v[32];
            if (wasmbridge_version(v, sizeof(v)))
                xc_infof("  WASM 模块版本: %s", v);
        }
        if (wasmbridge_state() == WASM_STATE_FAILED) {
            const char* why = wasmbridge_last_error();
            if (why && why[0]) xc_infof("  失败原因: %s", why);
            /* 模块自己写的日志比任何猜测都准：有文件 → 看 SC_Open /
             * 名字映射 / 订阅各步的返回值；没文件 → 模块根本没被实例化。 */
            wasmbridge_dump_module_log();
            xc_infof("[!] 未连上 WASM 模块。请把随包的 community\\xflysim-bridge "
                     "整个目录拷进 MSFS Community（2020/2024 通用），"
                     "**完全退出并重启**模拟器（WASM 只在启动时加载），再进飞行后重试；");
            xc_infof("    或安装 MobiFlight WASM Module：");
            xc_infof("    https://github.com/MobiFlight/MobiFlight-WASM-Module");
        }
        wasmbridge_shutdown();
        sc_close();
        return 0;
    }

    /* 6d. --wasm-selftest：端到端验证"RPN 写进去真的生效"。
     *
     * 状态 ready 只说明 MF.Clients.Add 的 Finished 回包到了（注册握手成功），
     * 命令区能不能写、RPN 会不会被执行、LVars 数组能不能读回，都不在它的
     * 证明范围内。这里用一个自造的 LVar 做闭环：
     *   ① MF.SimVars.Set.4242 (>L:XFYSIM_SELFTEST)
     *   ② MF.SimVars.Add.(L:XFYSIM_SELFTEST)  → 模块每帧执行并把 float 写回数组
     *   ③ 读回 4242 → 写入 + 读取双向都通
     * 不依赖任何机模，2020/2024 通用。 */
    if (wasm_selftest) {
        const char* kProbe = "XFYSIM_SELFTEST";
        const double kWant = 4242.0;
        char rpn[96];
        char calc[64];
        double got = 0.0;
        int waited = 0;
        int pass = 0;

        while (waited < 14000) {
            Sleep(200);
            waited += 200;
            g_sc.CallDispatch(g_sc_handle, dispatch_proc, NULL);
            wasmbridge_poll(xc_now_sec());
            if (wasmbridge_state() == WASM_STATE_READY ||
                wasmbridge_state() == WASM_STATE_FAILED) break;
        }
        xc_infof("  WASM 桥状态: %s（通道前缀 %s.*）",
                 wasmbridge_state_name(wasmbridge_state()), wasmbridge_prefix());
        {
            char v[32];
            int k;
            for (k = 0; k < 15; k++) {
                if (wasmbridge_version(v, sizeof(v))) break;
                Sleep(100);
                g_sc.CallDispatch(g_sc_handle, dispatch_proc, NULL);
                wasmbridge_poll(xc_now_sec());
            }
            if (wasmbridge_version(v, sizeof(v)))
                xc_infof("  WASM 模块版本: %s", v);
            else
                xc_infof("  WASM 模块版本: （未取到，不影响自检）");
        }

        if (wasmbridge_state() != WASM_STATE_READY) {
            xc_infof("[x] 自检失败：桥未就绪，先跑 --dump-wasm 看原因");
            if (wasmbridge_last_error()[0])
                xc_infof("    失败原因: %s", wasmbridge_last_error());
            wasmbridge_shutdown();
            sc_close();
            return 1;
        }

        /* ① 写：RPN 先入队，泵几帧让它真正发出去并被 WASM 执行 */
        snprintf(rpn, sizeof(rpn), "%.0f (>L:%s)", kWant, kProbe);
        if (wasmbridge_exec_rpn(rpn) != 0) {
            xc_infof("[x] 自检失败：RPN 入队失败（桥未就绪？）");
            wasmbridge_shutdown();
            sc_close();
            return 1;
        }
        xc_infof("  写入: %s", rpn);
        {
            int i;
            for (i = 0; i < 6; i++) {   /* ~600ms：命令一帧一条，足够排空 */
                Sleep(100);
                g_sc.CallDispatch(g_sc_handle, dispatch_proc, NULL);
                wasmbridge_poll(xc_now_sec());
            }
        }

        /* ② 读：注册监视变量，等 LVars 通道回值 */
        snprintf(calc, sizeof(calc), "(L:%s)", kProbe);
        if (wasmbridge_watch(calc, 0) != 0) {
            xc_infof("[x] 自检失败：注册监视变量失败");
            wasmbridge_shutdown();
            sc_close();
            return 1;
        }
        waited = 0;
        while (waited < 8000) {
            Sleep(100);
            waited += 100;
            g_sc.CallDispatch(g_sc_handle, dispatch_proc, NULL);
            wasmbridge_poll(xc_now_sec());
            if (wasmbridge_get_value(0, &got)) break;
        }

        if (!wasmbridge_get_value(0, &got)) {
            xc_infof("[x] 自检失败：8s 内没读到 (L:%s) 的值"
                     "（LVars 通道无数据）", kProbe);
        } else if (got == kWant) {
            pass = 1;
            xc_infof("[√] 自检通过：写 %.0f → 读回 %.0f（RPN 执行 + 变量回读双向可用）",
                     kWant, got);
        } else {
            xc_infof("[x] 自检失败：写入 %.0f，读回 %.0f（RPN 未生效）",
                     kWant, got);
        }
        if (!pass) {
            /* 自检失败必须给出模块侧证据：命令到没到、RPN 有没有被执行、
             * 异常码是多少，全在模块日志里（2020 与 2024 落点不同，由
             * wasmbridge_dump_module_log 自己挑最新那份）。 */
            wasmbridge_dump_module_log();
        }
        wasmbridge_shutdown();
        sc_close();
        return pass ? 0 : 1;
    }

    /* 7. 网络线程（句柄保留到退出，清理时等待其结束） */
    g_net_thread = CreateThread(NULL, 0, net_thread, NULL, 0, NULL);
    if (!g_net_thread) {
        xc_infof("[x] 无法创建网络线程");
        return 1;
    }

    xc_infof("  就绪：等待 XFlySim-Client 连接（Ctrl+C 退出）");

    /* 8. 主循环：派发 + 驱动 AI + 发送（本线程独占 SimConnect） */
    sim_loop();

    /* 9. 清理 */
    xc_infof("[mconnect] 正在退出…");
    InterlockedExchange(&g_running, 0);
    net_shutdown_listen(g_listen_sock);
    g_listen_sock = NET_INVALID;
    /* 只 shutdown 客户端 socket 唤醒 recv，由网络线程自己关闭 */
    LOCK_ENTER(g_sock_lock);
    if (g_client_sock != NET_INVALID) net_shutdown(g_client_sock);
    LOCK_LEAVE(g_sock_lock);
    /* 等网络线程退出后再清 AI / 销毁锁，避免它访问已释放资源 */
    if (g_net_thread) {
        WaitForSingleObject(g_net_thread, 3000);
        CloseHandle(g_net_thread);
        g_net_thread = NULL;
    }
    g_client_sock = NET_INVALID;
    players_remove_all();
    catalog_stop(3000);
    sc_close();
    DeleteCriticalSection(&g_lock_players);
    DeleteCriticalSection(&g_lock_sock);
    xc_logf("==== MConnect end ====");
    log_shutdown();
    return 0;
}

#ifdef MCONNECT_GUI
/* GUI 子系统（/SUBSYSTEM:WINDOWS）的 CRT 入口是 WinMain，不是 main。
 * 这里把命令行原样转给 main，业务逻辑只有一份。 */
int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance,
                   LPSTR lpCmdLine, int nCmdShow) {
    (void)hInstance; (void)hPrevInstance; (void)lpCmdLine; (void)nCmdShow;
    return main(__argc, __argv);
}
#endif