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

    printf("\n== 结果: %d 通过, %d 失败 ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}
