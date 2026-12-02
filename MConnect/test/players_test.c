/* MConnect 玩家表单元测试：HTTP roster 快照 JSON 合法性（不需要模拟器）。
 *
 * 快照是 MSFS 呼号标签 overlay（xflysim-labels 覆盖包）的唯一数据源：
 *   overlay 每 500ms fetch 一次，用 r.json() 解析 —— **一个非法字符就会
 *   让解析抛异常被吞掉，roster 永远是 null，标签永不显示**。
 * 历史事故（2026-11）：逗号判断写成 `off > 40`，而头部实际 64 字节 →
 * 首个玩家也被前置逗号 → `["players":[,{…}` 非法 JSON。
 *
 * 本测试用 json_parse（与 overlay 同语义的严格解析）锁住：
 *   1. 空表 / 单玩家 / 多玩家快照都必须是合法 JSON；
 *   2. 字段值与玩家表内容一致（callsign / lat / count）；
 *   3. labels_on 开关正确回显；
 *   4. 小缓冲截断不越界写。
 *
 * 链接集：players.c + 其依赖（datadefs/catalog/ini/aircraftdb/pmdgbridge/
 * wasmbridge/json），g_sc 全零桩即可（不触发 SimConnect 调用路径）。
 */
#include "players.h"
#include "json.h"
#include "sc.h"
#include "mconnect.h"

#include <stdio.h>
#include <string.h>
#include <windows.h>

ScApi g_sc;
HANDLE g_sc_handle = NULL;
int g_verbose_flag = 0;

static int g_fail = 0;
static int g_pass = 0;

double xc_now_sec(void) {
    static LARGE_INTEGER f;
    static int init = 0;
    LARGE_INTEGER n;
    if (!init) { QueryPerformanceFrequency(&f); init = 1; }
    QueryPerformanceCounter(&n);
    return (double)n.QuadPart / (double)f.QuadPart;
}

void xc_logf(const char* fmt, ...) {
    static int v = -1;
    va_list ap;
    if (v < 0) v = getenv("TESTLOG") ? 1 : 0;
    if (!v) return;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

void xc_infof(const char* fmt, ...) {
    va_list ap;
    va_start(ap, fmt);
    vprintf(fmt, ap);
    va_end(ap);
    putchar('\n');
}

static const char* g_exe = ".";
const char* xc_exe_dir(void) { return g_exe; }

/* players.h 声明的共享锁本体（mconnect.c 在正式程序里定义） */
void* g_players_lock = NULL;

/* sc.c 的桩（datadefs_build_flight_json 引用；测试不连模拟器） */
const char* sc_sim_name(void) { return "2020"; }

static void check(int cond, const char* what, const char* detail) {
    if (cond) { g_pass++; printf("  PASS  %s\n", what); }
    else { g_fail++; printf("  FAIL  %s   [%s]\n", what, detail ? detail : ""); }
}

/* ---------------- AI 生命周期桩（不连 SimConnect） ----------------
 * 只替换创建/删除/控制权/写数据四个函数指针，就能在单测里走完整的
 * PENDING → ACTIVE → 宽限期 → 写入失败重建 / 探针漂移重建链路。 */
static int g_ex1_calls, g_base_calls, g_remove_calls, g_release_calls;
static int g_setdata_calls;
static HRESULT g_ex1_hr = E_FAIL, g_base_hr = S_OK;
static HRESULT g_release_hr = S_OK, g_setdata_hr = S_OK;
static SC_DATA_INITPOSITION g_last_pos;
static char g_last_title[112], g_last_livery[64], g_last_tail[24];
static char g_ex1_first_livery[64], g_ex1_second_livery[64];

static HRESULT WINAPI fake_create_ex1(HANDLE h, const char* title,
                                      const char* livery, const char* tail,
                                      SC_DATA_INITPOSITION pos, DWORD req) {
    (void)h; (void)req;
    g_ex1_calls++;
    snprintf(g_last_title, sizeof(g_last_title), "%s", title ? title : "");
    snprintf(g_last_livery, sizeof(g_last_livery), "%s", livery ? livery : "");
    snprintf(g_last_tail, sizeof(g_last_tail), "%s", tail ? tail : "");
    g_last_pos = pos;
    if (g_ex1_calls == 1)
        snprintf(g_ex1_first_livery, sizeof(g_ex1_first_livery), "%s",
                 livery ? livery : "");
    else if (g_ex1_calls == 2)
        snprintf(g_ex1_second_livery, sizeof(g_ex1_second_livery), "%s",
                 livery ? livery : "");
    return g_ex1_hr;
}
static HRESULT WINAPI fake_create_base(HANDLE h, const char* title,
                                       const char* tail,
                                       SC_DATA_INITPOSITION pos, DWORD req) {
    (void)h; (void)req;
    g_base_calls++;
    snprintf(g_last_title, sizeof(g_last_title), "%s", title ? title : "");
    snprintf(g_last_tail, sizeof(g_last_tail), "%s", tail ? tail : "");
    g_last_pos = pos;
    return g_base_hr;
}
static HRESULT WINAPI fake_remove(HANDLE h, DWORD obj, DWORD req) {
    (void)h; (void)obj; (void)req;
    g_remove_calls++;
    return S_OK;
}
static HRESULT WINAPI fake_release(HANDLE h, DWORD obj, DWORD req) {
    (void)h; (void)obj; (void)req;
    g_release_calls++;
    return g_release_hr;
}
static HRESULT WINAPI fake_setdata(HANDLE h, DWORD def, DWORD obj,
                                   DWORD flags, DWORD cnt, DWORD cb, void* data) {
    (void)h; (void)def; (void)obj; (void)flags; (void)cnt; (void)cb; (void)data;
    g_setdata_calls++;
    return g_setdata_hr;
}

static void mkdir_p(const char* path) {
    char tmp[MAX_PATH];
    char* p;
    snprintf(tmp, sizeof(tmp), "%s", path);
    for (p = tmp + 3; *p; p++) {
        if (*p == '\\') {
            *p = '\0';
            CreateDirectoryA(tmp, NULL);
            *p = '\\';
        }
    }
    CreateDirectoryA(tmp, NULL);
}

static char g_catalog_root[MAX_PATH];

/* 一个真实的 B738/CCA 涂装条目：保证创建链拿到 livery，
 * 能覆盖 _EX1(title,livery) → _EX1(title,"") → 基础版三级降级。 */
static void make_ai_catalog(void) {
    char dir[MAX_PATH], cfg[MAX_PATH];
    FILE* f;

    snprintf(g_catalog_root, sizeof(g_catalog_root),
             "%s\\mconnect_players_test_%lu",
             getenv("TEMP") ? getenv("TEMP") : ".",
             (unsigned long)GetCurrentProcessId());
    snprintf(dir, sizeof(dir), "%s\\SimObjects\\Airplanes\\TEST_B738",
             g_catalog_root);
    mkdir_p(dir);
    snprintf(cfg, sizeof(cfg), "%s\\aircraft.cfg", dir);
    f = fopen(cfg, "wb");
    if (f) {
        fputs("[VERSION]\r\nmajor=1\r\nminor=0\r\n\r\n"
              "[GENERAL]\r\nicao_type_designator=\"B738\"\r\n\r\n"
              "[FLTSIM.0]\r\ntitle=\"TEST B738 CCA\"\r\n"
              "texture=\"CCA_LIV\"\r\nicao_airline=\"CCA\"\r\n"
              "atc_id=\"B-1234\"\r\n", f);
        fclose(f);
    }
    catalog_start_scan(g_catalog_root);
    {
        int waited = 0;
        while (!catalog_ready() && waited < 5000) {
            Sleep(50);
            waited += 50;
        }
    }
}

static Player* make_ai_player(int slot) {
    Player* p = &g_players[slot];
    double now = xc_now_sec();
    memset(p, 0, sizeof(*p));
    p->active = 1;
    p->state = AI_STATE_IDLE;
    snprintf(p->callsign, sizeof(p->callsign), "CCA1234");
    snprintf(p->icao, sizeof(p->icao), "B738");
    snprintf(p->airline, sizeof(p->airline), "CCA");
    snprintf(p->reg, sizeof(p->reg), "B-1234");
    snprintf(p->family, sizeof(p->family), "7M8");
    p->last_seen = now;   /* QPC 是开机秒数：不设会被 15s 墙钟立刻清理 */
    /* 落地/滑行：地面、零高、低速 */
    push_fix(p, 31.20, 121.50, 0.0, 90.0, 0.0, 0.0, 8.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now);
    interpolate_player(p, now);
    return p;
}

static void install_ai_stubs(void) {
    memset(&g_sc, 0, sizeof(g_sc));
    g_sc_handle = (HANDLE)0x1234;
    g_sc.supports_modular = 0;          /* 按 MSFS 2020 验证降级链 */
    g_sc.AICreateNonATCAircraft_EX1 = fake_create_ex1;
    g_sc.AICreateNonATCAircraft = fake_create_base;
    g_sc.AIRemoveObject = fake_remove;
    g_sc.AIReleaseControl = fake_release;
    g_sc.SetDataOnSimObject = fake_setdata;
    g_ex1_calls = g_base_calls = g_remove_calls = g_release_calls = 0;
    g_setdata_calls = 0;
    g_ex1_hr = E_FAIL;                  /* EX1 两次都失败 → 走基础版 */
    g_base_hr = S_OK;
    g_release_hr = S_OK;
    g_setdata_hr = S_OK;
    g_ex1_first_livery[0] = g_ex1_second_livery[0] = '\0';
    g_last_title[0] = g_last_livery[0] = g_last_tail[0] = '\0';
}

static void restore_ai_stubs(void) {
    memset(&g_sc, 0, sizeof(g_sc));
    g_sc_handle = NULL;
    g_flight.valid = 0;
}

/* [9] 位置有效性：距离门的输入必须是真的坐标。 */
static void check_pos_gate(void) {
    check(players_pos_usable(31.2, 121.5), "正常坐标可用", NULL);
    check(!players_pos_usable(0.0, 0.0), "0,0 不算有效位置", NULL);
    check(!players_pos_usable(NAN, 121.5), "NaN 维度不算有效位置", NULL);
    check(!players_pos_usable(31.2, INFINITY), "Inf 经度不算有效位置", NULL);
    check(players_local_pos_usable(1, 31.2, 121.5, 0.5),
          "本机帧新鲜且坐标有效 → 允许距离门", NULL);
    check(!players_local_pos_usable(1, 0.0, 0.0, 0.5),
          "本机卡在 0,0 → 不启用距离门", NULL);
    check(!players_local_pos_usable(1, 31.2, 121.5, 10.0),
          "本机帧过期 → 不启用距离门", NULL);
    check(!players_local_pos_usable(0, 31.2, 121.5, 0.5),
          "还没收到本机帧 → 不启用距离门", NULL);
}

/* [10] 创建三级降级 + 初始 Airspeed=0 + 宽限期无 ACC 玩家也重写 ATC ID。 */
static void check_create_chain(void) {
    Player* p;
    double now = xc_now_sec();

    install_ai_stubs();
    make_ai_catalog();
    p = make_ai_player(5);
    update_players(now);
    check(p->state == AI_STATE_PENDING, "创建请求已发出（PENDING）", NULL);
    check(g_ex1_calls == 2 && g_base_calls == 1,
          "降级链 EX1(livery)→EX1(空漆)→基础版各调用一次", NULL);
    check(strcmp(g_ex1_first_livery, "CCA_LIV") == 0 &&
          g_ex1_second_livery[0] == '\0',
          "第二级 EX1 明确传空涂装", g_ex1_first_livery);
    check(strcmp(g_last_title, "TEST B738 CCA") == 0,
          "使用目录匹配到的可创建 title", g_last_title);
    check(g_last_pos.Airspeed == 0, "初始 Airspeed 强制为 0", NULL);

    players_on_assigned_object(p->create_request_id, 4242);
    check(p->state == AI_STATE_ACTIVE && p->object_id == 4242 &&
          g_release_calls == 1,
          "对象分配后立即申请控制权移交", NULL);

    /* 模拟宽限期已过（不真的等 8s） */
    p->activated_at = now - 9.0;
    p->released_at = now - 9.0;
    p->last_write = 0.0;
    update_players(now + 0.1);
    check(p->grace_flushed == 1, "宽限期结束触发全量重写", NULL);
    check(p->atcid_written == 1,
          "无 ACC 的落地机组也在宽限期后重写 ATC ID", NULL);

    /* AIReleaseControl 失败必须重试，否则写入静默无效 */
    g_release_hr = E_FAIL;
    p->release_hr = E_FAIL;            /* 桩返回码要同步进 Player 状态 */
    p->release_sent = now - 2.0;
    {
        int before = g_release_calls;
        update_players(now + 0.2);
        check(g_release_calls > before, "控制权移交失败会重试", NULL);
    }
    g_release_hr = S_OK;
}

/* [11] 创建失败退避 / 距离门 / 写入失败重建 / 探针漂移重建。 */
static void check_lifecycle(void) {
    Player* p;
    double now = xc_now_sec();
    int before;

    /* 整条链都失败才算 1 次创建失败，5s 退避 */
    p = make_ai_player(6);
    g_ex1_hr = E_FAIL;
    g_base_hr = E_FAIL;
    update_players(now);
    check(p->state == AI_STATE_FAILED && p->create_attempts == 1,
          "三次 HR 失败只计一次创建失败", NULL);
    check(p->retry_at >= now + 4.5 && p->retry_at <= now + 5.5,
          "首次创建失败退避 5s", NULL);
    g_base_hr = S_OK;
    g_ex1_hr = E_FAIL;

    /* 本机位置无效/过期时不设距离门：同机场落地机组照常创建 */
    g_flight.valid = 1;
    g_flight.lat_deg = 0.0;
    g_flight.lon_deg = 0.0;
    p = make_ai_player(7);
    before = g_base_calls;
    update_players(now + 0.3);
    check(g_base_calls > before, "本机位置 0,0 时不误判落地机组超距", NULL);

    /* 本机位置有效且对端在 40nm 外 → 不建 */
    datadefs_session_reset();
    g_flight.valid = 1;
    g_flight.lat_deg = 0.1;
    g_flight.lon_deg = 100.0;
    p = make_ai_player(8);
    before = g_base_calls;
    update_players(now + 0.4);
    check(g_base_calls == before, "真实超距时仍不建（40nm 门保留）", NULL);
    g_flight.valid = 0;

    /* 位置写入失败：删对象 + 短退避，且不消耗创建失败计数 */
    p = make_ai_player(9);
    update_players(now + 0.5);
    players_on_assigned_object(p->create_request_id, 4243);
    p->activated_at = now - 9.0;
    p->released_at = now - 9.0;
    p->last_write = 0.0;
    p->create_attempts = 3;
    p->last_rebuild = 0.0;
    g_setdata_hr = E_FAIL;
    before = g_remove_calls;
    update_players(now + 0.6);
    check(p->state == AI_STATE_FAILED && p->object_id == 0 &&
          g_remove_calls == before + 1,
          "SetDataOnSimObject 失败自动删对象并重建", NULL);
    check(p->create_attempts == 3,
          "写入失败重建不消耗创建失败退避计数", NULL);
    check(p->retry_at <= now + 0.6 + 2.5,
          "写入失败用短退避（2s），不是 60s", NULL);
    g_setdata_hr = S_OK;

    /* 探针冻结判据（运动感知）：渲染点在推进而回读原地 = 没跟上，
     * 连续 2 次命中删对象重建；首个回包只建立基线，不判定。 */
    p = make_ai_player(10);
    update_players(now + 0.7);
    players_on_assigned_object(p->create_request_id, 4244);
    p->activated_at = now - 9.0;
    p->released_at = now - 9.0;
    p->cur_lat = 31.2000;
    p->cur_lon = 121.5000;
    {
        AiPoseRaw pose;
        DWORD req = AI_PROBE_REQ_BASE + 10;
        DWORD cb = (DWORD)(sizeof(SC_RECV_SIMOBJECT_DATA) - sizeof(DWORD) +
                           sizeof(AiPoseRaw));
        memset(&pose, 0, sizeof(pose));
        pose.latitude = 31.1900;       /* 偏差 ≈1.1km，且原地不动 */
        pose.longitude = 121.5000;
        players_on_probe_reply(req, &pose, cb);
        check(p->state == AI_STATE_ACTIVE && p->drift_strikes == 0,
              "首个回包只建立基线不判定", NULL);
        p->cur_lat += 0.002;           /* 渲染点推进 ≈220m > 80m 窗口门 */
        players_on_probe_reply(req, &pose, cb);
        check(p->state == AI_STATE_ACTIVE && p->drift_strikes == 1,
              "渲染点推进而回读原地：第一次命中只计数", NULL);
        p->cur_lat += 0.002;
        players_on_probe_reply(req, &pose, cb);
        check(p->state == AI_STATE_FAILED && p->object_id == 0 &&
              p->obj_deaths == 1,
              "连续 2 次没跟上删对象重建", NULL);
    }

    /* 回归（2026-11-29 模型加载不连贯）：快速机型追踪滞后 —— 回读落后
     * 渲染点 ≈2.2km 但与渲染点同步推进 —— 绝不能命中重建。旧固定 1km
     * 偏差阈值把巡航战斗机打成 10s 一轮删建循环（LOD 反复重载）。
     * 顺带覆盖富探针 84B（AiProbeRaw）回包进门控：旧门按
     * sizeof(AiPoseRaw)=104B 判，富探针每帧回包都进不了检测。 */
    p = make_ai_player(11);
    update_players(now + 0.8);
    players_on_assigned_object(p->create_request_id, 4245);
    p->activated_at = now - 9.0;
    p->released_at = now - 9.0;
    p->cur_lat = 22.0000;
    p->cur_lon = 113.4000;
    {
        AiProbeRaw probe;
        DWORD req = AI_PROBE_REQ_BASE + 11;
        DWORD cb = (DWORD)(sizeof(SC_RECV_SIMOBJECT_DATA) - sizeof(DWORD) +
                           sizeof(AiProbeRaw));
        int i;
        memset(&probe, 0, sizeof(probe));
        probe.latitude = 21.9800;      /* 恒定落后渲染点 0.02°（≈2.2km） */
        probe.longitude = 113.3800;
        players_on_probe_reply(req, &probe, cb);   /* 建基线 */
        for (i = 0; i < 4; i++) {
            p->cur_lat += 0.004;
            p->cur_lon += 0.004;
            probe.latitude += 0.004;
            probe.longitude += 0.004;
            players_on_probe_reply(req, &probe, cb);
        }
        check(p->state == AI_STATE_ACTIVE && p->object_id == 4245 &&
              p->drift_strikes == 0 && p->obj_deaths == 0,
              "追踪滞后（回读同步推进）不误报重建", NULL);
    }
}

/* [14] 进港机组重试：门外→门内 / 无位置→有位置 / PENDING 超时。
 *
 * 旧实现只在 roster 解析时按新玩家评估一次；被距离门/无位置挡下后，
 * 条件满足也不会清退避。进港机组于是"重连才出现"或不出现。 */
static void check_create_retry_on_condition_change(void) {
    Player* p;
    double now = xc_now_sec();
    int before;

    install_ai_stubs();
    make_ai_catalog();

    /* 1) 本机在远处：机组被 40nm 门挡住，不创建但必须记录原因 */
    datadefs_session_reset();
    g_flight.valid = 1;
    g_flight.lat_deg = 0.1;
    g_flight.lon_deg = 100.0;
    g_flight.alt_msl_ft = 1000.0;
    p = make_ai_player(13);
    p->state = AI_STATE_IDLE;
    p->retry_at = 0.0;
    p->create_blocked = AI_BLOCK_NONE;
    before = g_base_calls;
    update_players(now + 0.01);
    check(g_base_calls == before && p->state == AI_STATE_IDLE,
          "40nm 门外不创建", NULL);
    check(p->create_blocked == AI_BLOCK_RANGE,
          "门外原因记录为 AI_BLOCK_RANGE", NULL);

    /* 2) 本机移动到机组附近：必须立即清退避并创建 */
    g_flight.lat_deg = 31.2;
    g_flight.lon_deg = 121.5;
    update_players(now + 0.02);
    check(g_base_calls > before,
          "进入 40nm 后立即清退避并创建", NULL);
    check(p->create_blocked == AI_BLOCK_NONE,
          "创建后清除 block 原因", NULL);

    /* 3) PENDING 超时：模拟器吞掉创建请求，不能永远卡住 */
    p->pending_since = now - AI_PENDING_TIMEOUT_SEC - 1.0;
    update_players(now + 0.03);
    check(p->state == AI_STATE_FAILED && p->object_id == 0,
          "PENDING 超时转为 FAILED 并重试", NULL);

    /* 4) 玩家一开始没有位置：先挡住，位置到达后立即创建 */
    datadefs_session_reset();
    g_flight.valid = 1;
    g_flight.lat_deg = 31.2;
    g_flight.lon_deg = 121.5;
    p = &g_players[14];
    memset(p, 0, sizeof(*p));
    p->active = 1;
    p->state = AI_STATE_IDLE;
    p->last_seen = now;
    snprintf(p->callsign, sizeof(p->callsign), "CCA1378");
    snprintf(p->icao, sizeof(p->icao), "A320");
    snprintf(p->airline, sizeof(p->airline), "CCA");
    update_players(now + 0.04);
    check(p->state == AI_STATE_IDLE && p->create_blocked == AI_BLOCK_NO_POS,
          "无位置时记录 AI_BLOCK_NO_POS", NULL);
    before = g_base_calls;
    push_fix(p, 31.201, 121.501, 1000.0, 90.0, 0.0, 0.0, 200.0, -1.0, 0,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now + 0.05);
    p->create_blocked = AI_BLOCK_NONE;   /* mconnect.c 位置门会清 */
    update_players(now + 0.05);
    check(g_base_calls > before,
          "位置首次有效后立即创建", NULL);
    g_flight.valid = 0;
}

/* [12] 断线重连：位置流大间隙必须清缓冲、复位收敛并吸附到新包。
 * 旧实现把 20s 空档喂进 avg_interval（→ 渲染延迟 8s），且 ring 里
 * 断线前旧帧仍在，converge_to(oldest) 把 AI 拉回旧机场后不再跟随。 */
static void check_reconnect_position_reset(void) {
    const double t0 = 5000.0;
    Player p;

    memset(&p, 0, sizeof(p));
    p.active = 1;
    snprintf(p.callsign, sizeof(p.callsign), "RST1");
    push_fix(&p, 31.2000, 121.5000, 0.0, 90.0, 0.0, 0.0, 8.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, t0);
    push_fix(&p, 31.2009, 121.5000, 0.0, 90.0, 0.0, 0.0, 8.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, t0 + 1.0);
    interpolate_player(&p, t0 + 2.0);
    check(p.avg_interval > 0.0, "正常帧建立平均间隔", NULL);

    /* 断线 20s，重连后位置只挪了 100m（远小于 SNAP_DIST_M）：
     * 仍必须直接吸附新包，不能跨断线段插值/向最旧帧收敛。 */
    push_fix(&p, 31.2010, 121.5000, 0.0, 90.0, 0.0, 0.0, 8.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, t0 + 21.0);
    check(p.fix_count == 1 && p.avg_interval == 0.0 && !p.have_first_fix,
          "大间隙到达的下一帧清空 ring/平均间隔/首帧标志", NULL);
    interpolate_player(&p, t0 + 21.0);
    check(fabs(p.cur_lat - 31.2010) < 1e-9 &&
          fabs(p.cur_lon - 121.5000) < 1e-9,
          "重连首帧直接吸附最新网络位置（不追旧帧）", NULL);

    /* 大跳（跨机场/重生）同样必须吸附。 */
    p.cur_lat = 31.2010;
    push_fix(&p, 39.9042, 116.4074, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, t0 + 22.0);
    interpolate_player(&p, t0 + 22.0);
    check(fabs(p.cur_lat - 39.9042) < 1e-9,
          "超过 SNAP_DIST_M 的位置跳变直接吸附", NULL);
}

/* [13] 冻结残影重建后必须用最新网络位置出生，且沉降期也在写位置。 */
static void check_reconnect_rebuild(void) {
    Player* p;
    double now = xc_now_sec();
    int before;

    install_ai_stubs();
    make_ai_catalog();
    p = make_ai_player(12);
    before = g_setdata_calls;
    update_players(now);
    players_on_assigned_object(p->create_request_id, 4200);
    check(p->state == AI_STATE_ACTIVE, "重连重建用例进入 ACTIVE", NULL);
    check(g_setdata_calls > before,
          "出生沉降期仍写位置/速度（50Hz 路径不因宽限期跳过）", NULL);

    p->activated_at = now - 9.0;
    p->released_at = now - 9.0;
    /* 新网络包：落地机组滑行了 0.001° */
    push_fix(p, 31.2010, 121.5010, 0.0, 90.0, 0.0, 0.0, 8.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now + 0.1);
    interpolate_player(p, now + 0.11);
    {
        AiPoseRaw pose;
        DWORD req = AI_PROBE_REQ_BASE + 12;
        DWORD cb = (DWORD)(sizeof(SC_RECV_SIMOBJECT_DATA) - sizeof(DWORD) +
                           sizeof(AiPoseRaw));
        memset(&pose, 0, sizeof(pose));
        pose.latitude = 30.0;        /* 对象冻结在旧残影点 */
        pose.longitude = 120.0;
        players_on_probe_reply(req, &pose, cb);   /* 基线 */
        p->cur_lat += 0.002;         /* 滑行推进 >80m 窗口门 */
        players_on_probe_reply(req, &pose, cb);   /* 命中 1 */
        p->cur_lat += 0.002;
        players_on_probe_reply(req, &pose, cb);   /* 命中 2 → 重建 */
    }
    check(p->state == AI_STATE_FAILED && p->object_id == 0 &&
          p->drift_strikes == 0,
          "连续 2 次没跟上删对象（宽限期缩短后仍可重建）", NULL);
    check(fabs(p->cur_lat - 31.2010) < 1e-9 &&
          fabs(p->cur_lon - 121.5010) < 1e-9 && p->fix_count == 1,
          "重建后渲染点=最新网络包，旧缓冲已清空", NULL);

    p->retry_at = 0.0;
    p->last_rebuild = 0.0;
    update_players(now + 0.2);
    check(fabs(g_last_pos.Latitude - 31.2010) < 1e-9 &&
          fabs(g_last_pos.Longitude - 121.5010) < 1e-9,
          "重建请求用最新网络位置出生（不是旧残影点）", NULL);
}

/* 在玩家表里造一个"有位置"的玩家：push_fix 一帧 + interpolate 一次
 * （interpolate 会置 have_first_fix 并填 cur_*，正是快照读取的字段）。 */
static void make_player(int slot, const char* cs, const char* icao,
                        double lat, double lon, double alt_m) {
    Player* p = &g_players[slot];
    double now = xc_now_sec();
    memset(p, 0, sizeof(*p));
    p->active = 1;
    snprintf(p->callsign, sizeof(p->callsign), "%s", cs);
    snprintf(p->icao, sizeof(p->icao), "%s", icao);
    push_fix(p, lat, lon, alt_m, 90.0, 0.0, 0.0, 250.0, -1.0, 0,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0 /* has_vel: 未知 */, now);
    interpolate_player(p, now);
}

/* 跨 ±180° 经线的插值回归：179.9 → -179.9 必须走最短弧（0.2°），
 * 而不是绕地球 359.8°。旧实现直接 lerp 经度，跨太平洋航段必现"绕球"。
 *
 * 时序设计：帧间隔 1s ⇒ avg_interval≈1 < 1.5 ⇒ 走快速路径，渲染延迟 1.5s，
 * t_render = now-1.5 恰好落在 [now-2, now-1] 段内，而该段跨日界线。
 * 正确结果 ≈ ±180；若回绕失效则插值到 0°（地球另一侧）。 */
static void check_dateline_wrap(void) {
    const double now = 2000.0;
    double mid;
    Player p;

    memset(&p, 0, sizeof(p));
    p.active = 1;
    snprintf(p.callsign, sizeof(p.callsign), "WRAP1");
    push_fix(&p, 10.0, 179.0, 3000.0, 90.0, 0.0, 0.0, 250.0, -1.0, 0,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now - 3.0);
    push_fix(&p, 10.0, 179.9, 3000.0, 90.0, 0.0, 0.0, 250.0, -1.0, 0,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now - 2.0);
    push_fix(&p, 10.0, -179.9, 3000.0, 90.0, 0.0, 0.0, 250.0, -1.0, 0,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now - 1.0);
    push_fix(&p, 10.0, -179.5, 3000.0, 90.0, 0.0, 0.0, 250.0, -1.0, 0,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now);
    interpolate_player(&p, now);        /* 首帧只做 have_first_fix 初始化 */
    /* 第二次调用才会真正走插值分支：t_render = now-1，落在
     * [now-2(179.9E), now-1(179.9W)] 跨日界线段中点。若只调用一次，
     * have_first_fix 分支直接 snap 到最新帧，测试什么都没测到。 */
    interpolate_player(&p, now + 0.5);
    mid = p.cur_lon;
    check(fabs(mid) > 179.0, "跨 ±180° 经线插值不绕球",
          "cur_lon 应接近 ±180，回绕失效时会插到 0 附近");
}

/* 地面低速断流不外推：t_render 越过最新帧后必须原地保持，而不是按最后
 * 速度直行 —— 滑行转弯中直行外推会切出跑道/滑行道边（实测 CHH7956 脱离
 * 跑道时赶上包间隙，游戏内直行冲出跑道，站点航迹却是正常脱离进机位）。
 * 着陆滑跑（>GROUND_EXTRAP_HOLD_KT）跑道是直的，照常外推不受此限。 */
static void check_ground_hold(void) {
    const double now = 3000.0;
    Player p;

    memset(&p, 0, sizeof(p));
    p.active = 1;
    snprintf(p.callsign, sizeof(p.callsign), "HOLD1");
    /* 两帧滑行（地面、10kt 向北），1s 间隔 → 快速路径延迟 1.5s；
     * 在 now+2 插值：t_render = now+0.5，越过最新帧 1.5s（≤外推上限） */
    push_fix(&p, 10.0000, 100.0000, 0.0, 0.0, 0.0, 0.0, 10.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now - 2.0);
    push_fix(&p, 10.0009, 100.0000, 0.0, 0.0, 0.0, 0.0, 10.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now - 1.0);
    interpolate_player(&p, now);        /* 首帧只做 have_first_fix 初始化 */
    interpolate_player(&p, now + 2.0);  /* t_render 越过最新帧 1.5s */
    check(fabs(p.cur_lat - 10.0009) < 1e-9,
          "地面低速断流原地保持（不直行外推）",
          "cur_lat 应等于最新帧纬度，外推失效时会继续向北");
}

/* 着陆滑跑（高速、直跑道）断流仍沿跑道外推：冻结反而突兀。 */
static void check_rollout_extrapolates(void) {
    const double now = 3000.0;
    Player p;

    memset(&p, 0, sizeof(p));
    p.active = 1;
    snprintf(p.callsign, sizeof(p.callsign), "HOLD2");
    push_fix(&p, 10.0000, 100.0000, 0.0, 0.0, 0.0, 0.0, 60.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now - 2.0);
    push_fix(&p, 10.0009, 100.0000, 0.0, 0.0, 0.0, 0.0, 60.0, 0.0, 1,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now - 1.0);
    interpolate_player(&p, now);        /* 首帧只做 have_first_fix 初始化 */
    interpolate_player(&p, now + 2.0);
    check(p.cur_lat > 10.0009,
          "着陆滑跑断流仍沿跑道外推",
          "滑跑速度 > 阈值时应继续外推而非冻结");
}

/* 断流恢复误差收敛（vPilot 3.0.7 "Fix rubber banding bug" 借鉴）：
 * 外推耗尽后渲染点向最新帧按 τ=2s 指数收敛 —— 首步落在"外推位置"与
 * "目标"之间（不瞬移），随后逐帧单调逼近，最终到达目标。旧实现直接
 * snap_to(newest)，观感就是橡皮筋。 */
static void check_gap_convergence(void) {
    const double now = 3000.0;
    const double newest_lat = 10.0009;
    const double extrap_lat = 10.00225;   /* 外推到 1.5s 时的位置 */
    Player p;
    double t;

    memset(&p, 0, sizeof(p));
    p.active = 1;
    snprintf(p.callsign, sizeof(p.callsign), "CONV1");
    push_fix(&p, 10.0000, 100.0000, 3000.0, 0.0, 0.0, 0.0, 100.0, -1.0, 0,
             0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now - 2.0);
    push_fix(&p, newest_lat, 100.0000, 3000.0, 0.0, 0.0, 0.0, 100.0, -1.0,
             0, 0.0, 0.0, 0.0, 0.0, 0.0, 0.0, 0, now - 1.0);
    interpolate_player(&p, now);          /* 首帧只做 have_first_fix 初始化 */
    interpolate_player(&p, now + 1.0);    /* 外推 0.5s */
    interpolate_player(&p, now + 2.0);    /* 外推 1.5s（≈ extrap_lat） */
    interpolate_player(&p, now + 5.0);    /* 外推 4.5s 超限 → 进入收敛路径 */
    check(p.cur_lat > newest_lat && p.cur_lat < extrap_lat - 1e-6,
          "断流恢复收敛而非瞬移（首步介于外推位置与目标之间）",
          "旧实现直接跳到最新帧；新实现应从外推位置向目标渐近");
    /* 逐帧逼近，最终到达目标 */
    for (t = now + 6.0; t <= now + 40.0; t += 1.0)
        interpolate_player(&p, t);
    check(fabs(p.cur_lat - newest_lat) < 2e-5,
          "收敛最终到达最新帧",
          "持续收敛后应贴住目标位置");
}

/* ACC rpm_pct → 油门杆推导（swift 已验证"AI 不能直写转速，接收端写
 * 由 rpm 推导的油门杆"）：已知该发用 rpm/70 过原点线性映射（怠速 0，
 * 70%+ 满杆），未知该发走 throttle_ratio 兜底，掩码关恒 0。 */
static void check_rpm_throttle(void) {
    AiPartsRaw raw;
    double rpm[4] = { 70.0, 35.0, 0.0, 100.0 };

    datadefs_fill_ai_parts(&raw, 0, 0, 0,
                           0xFu /* 4 发全开 */, 4, 0.8,
                           0xBu /* 1/2/4 号发带 rpm，3 号未带 */, rpm);
    check(fabs(raw.throttle[0] - 1.0) < 1e-9, "rpm 70 → 满杆", NULL);
    check(fabs(raw.throttle[1] - 0.5) < 1e-9, "rpm 35 → 半杆", NULL);
    check(fabs(raw.throttle[2] - 0.8) < 1e-9, "rpm 未知的发 → 0.8 兜底", NULL);
    check(fabs(raw.throttle[3] - 1.0) < 1e-9, "rpm 100 → 满杆钳制", NULL);
}

/* 构建快照并用 json_parse 校验（与 overlay 的 r.json() 同为严格解析）。
 * 返回解析出的根，失败返回 NULL（失败已在内部计入 FAIL）。 */
static Json* build_and_parse(int labels_on, int* count_out, char* raw,
                             int rawcap) {
    int off = players_roster_snapshot_json(raw, rawcap, labels_on, count_out);
    Json* root;
    if (off <= 0 || off >= rawcap) {
        check(0, "快照构建返回合法长度", NULL);
        return NULL;
    }
    root = json_parse(raw);
    check(root != NULL, "快照是合法 JSON", raw);
    return root;
}

int main(void) {
    static CRITICAL_SECTION lock;
    char raw[96 * 1024];
    Json* root;
    const Json* players;
    const Json* el;
    const Json* lo;
    int count = -1;

    printf("== MConnect roster 快照 JSON 测试 ==\n\n");
    InitializeCriticalSection(&lock);
    g_players_lock = &lock;

    /* --- 1. 空表 --- */
    printf("[1] 空表快照\n");
    root = build_and_parse(0, &count, raw, (int)sizeof(raw));
    if (root) {
        players = json_get(root, "players");
        check(players != NULL && json_len(players) == 0, "players 空数组", raw);
        check(count == 0, "count=0", NULL);
        lo = json_get(root, "labels_on");
        check(lo && lo->type == JSON_NUM && lo->num == 0.0, "labels_on=0", NULL);
        json_free(root);
    }

    /* --- 2. 单玩家（回归点：首元素不得被前置逗号） --- */
    printf("\n[2] 单玩家快照（首元素逗号回归点）\n");
    make_player(0, "CCA123", "B738", 31.10, 121.20, 9000.0);
    root = build_and_parse(1, &count, raw, (int)sizeof(raw));
    if (root) {
        players = json_get(root, "players");
        check(players != NULL && json_len(players) == 1, "players=1", raw);
        el = json_at(players, 0);
        check(el != NULL, "首元素存在", NULL);
        if (el) {
            const Json* cs = json_get(el, "callsign");
            const Json* lat = json_get(el, "lat");
            check(cs && cs->type == JSON_STR &&
                  strcmp(cs->sval, "CCA123") == 0, "callsign 正确",
                  cs && cs->sval ? cs->sval : "(null)");
            check(lat && lat->type == JSON_NUM &&
                  lat->num > 30.0 && lat->num < 32.0, "lat 正确", NULL);
        }
        check(count == 1, "count=1", NULL);
        lo = json_get(root, "labels_on");
        check(lo && lo->type == JSON_NUM && lo->num == 1.0, "labels_on=1", NULL);
        json_free(root);
    }

    /* --- 3. 多玩家（元素间逗号） --- */
    printf("\n[3] 多玩家快照\n");
    make_player(1, "CSN456", "A20N", 31.20, 121.80, 10000.0);
    root = build_and_parse(1, &count, raw, (int)sizeof(raw));
    if (root) {
        players = json_get(root, "players");
        check(players != NULL && json_len(players) == 2, "players=2", raw);
        check(count == 2, "count=2", NULL);
        el = json_at(players, 1);
        if (el) {
            const Json* cs = json_get(el, "callsign");
            check(cs && cs->type == JSON_STR &&
                  strcmp(cs->sval, "CSN456") == 0, "第二元素内容正确",
                  cs && cs->sval ? cs->sval : "(null)");
        }
        json_free(root);
    }

    /* --- 4. 小缓冲截断：不越界写（合法性由 1-3 保证） --- */
    printf("\n[4] 小缓冲截断安全\n");
    {
        char small[512];
        int off;
        Json* r2;
        memset(small, 0, sizeof(small));
        off = players_roster_snapshot_json(small, (int)sizeof(small), 0, NULL);
        check(off > 0 && off < (int)sizeof(small), "返回长度受缓冲约束", NULL);
        /* 截断后的 JSON 可能不完整（不强求可解析），只验证无越界崩溃 */
        r2 = json_parse(small);
        if (r2) json_free(r2);
        check(1, "小缓冲构建不越界（无崩溃）", NULL);
    }

    printf("\n[5] 跨 ±180° 经线插值（回绕回归）\n");
    check_dateline_wrap();

    printf("\n[6] 地面低速断流保持 / 滑跑外推（防转弯切出跑道）\n");
    check_ground_hold();
    check_rollout_extrapolates();

    printf("\n[7] 断流恢复误差收敛（vPilot 防橡皮筋）\n");
    check_gap_convergence();

    printf("\n[8] ACC rpm_pct → 油门杆推导\n");
    check_rpm_throttle();

    printf("\n[9] 距离门位置有效性（0,0 / NaN / 过期帧）\n");
    check_pos_gate();

    printf("\n[10] AI 创建三级降级 / 初始速度 / 宽限期 / 控制权重试\n");
    check_create_chain();

    printf("\n[11] 创建退避 / 距离门 / 写入失败 / 探针漂移重建\n");
    check_lifecycle();

    printf("\n[12] 断线重连位置复位 / 大跳吸附\n");
    check_reconnect_position_reset();

    printf("\n[13] 冻结重建使用最新网络位置 / 沉降期写位置\n");
    check_reconnect_rebuild();

    printf("\n[14] 进港机组条件恢复重试 / PENDING 超时\n");
    check_create_retry_on_condition_change();

    restore_ai_stubs();
    catalog_stop(2000);
    {
        char cmd[MAX_PATH + 64];
        snprintf(cmd, sizeof(cmd), "cmd /c rmdir /s /q \"%s\"", g_catalog_root);
        system(cmd);
    }

    printf("\n== 结果: %d 通过, %d 失败 ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
