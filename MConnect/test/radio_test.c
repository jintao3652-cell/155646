/* MConnect 无线电报文测试（不需要模拟器）。
 *
 * 验证 flight_data 里无线电相关字段的**输出正确性**：
 *   1. 频率从 Hz/BCO16 转 MHz*1000 的换算
 *   2. 发射台判定（COM TRANSMIT 交叉验证 + 枚举越界处理）
 *   3. 全收 / 面板供电字段
 *   4. JSON 合法性（字段名、类型、数组形态）
 *
 * 这些是"客户端能不能正确显示无线电状态"的直接前提——字段名写错或
 * 换算错一位，前端 RMP 面板就会显示错误频率，属于会被飞行员当真的 bug。
 */
#include "datadefs.h"
#include "sc.h"
#include "mconnect.h"

#include <stdio.h>
#include <string.h>
#include <math.h>
#include <windows.h>

ScApi g_sc;
HANDLE g_sc_handle = NULL;
int g_verbose_flag = 0;
int g_verbose = 0;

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

/* catalog.c 依赖：catalog.c 现已直接链接进来（datadefs 引用
 * catalog_canonical_icao），不再需要 stub。 */

/* sc.c 依赖（报文里带 sim 字段） */
const char* sc_sim_name(void) { return "2020"; }

static void check(int cond, const char* what, const char* detail) {
    if (cond) { g_pass++; printf("  PASS  %s\n", what); }
    else { g_fail++; printf("  FAIL  %s   [%s]\n", what, detail ? detail : ""); }
}

static void check_int(int got, int want, const char* what) {
    char d[128];
    snprintf(d, sizeof(d), "got=%d want=%d", got, want);
    check(got == want, what, d);
}

/* 在 JSON 文本里找 "key":value，取整数 */
static int json_int(const char* js, const char* key, int* out) {
    char pat[64];
    const char* p;
    snprintf(pat, sizeof(pat), "\"%s\":", key);
    p = strstr(js, pat);
    if (!p) return 0;
    p += strlen(pat);
    *out = atoi(p);
    return 1;
}

/* 取 "key":arrayname 里的数值串（用于 com_transmit 数组） */
static int json_arr3(const char* js, const char* key, int v[3]) {
    char pat[64];
    const char* p;
    snprintf(pat, sizeof(pat), "\"%s\":[", key);
    p = strstr(js, pat);
    if (!p) return 0;
    if (sscanf(p + strlen(pat), "%d,%d,%d", &v[0], &v[1], &v[2]) != 3) return 0;
    return 1;
}

int main(void) {
    static char js[8192];
    int got;

    printf("== MConnect 无线电报文测试 ==\n\n");

    /* --- 1. 基本频率输出 --- */
    printf("[1] 频率输出（MHz*1000）\n");
    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.com1_mhz1000 = 122800;      /* 122.800 */
    g_flight.com2_mhz1000 = 121500;      /* 121.500 */
    g_flight.com3_mhz1000 = 0;           /* 双台机型：3 号台不存在 */
    g_flight.com1_stby_mhz1000 = 118000;
    g_flight.com2_stby_mhz1000 = 136975; /* 8.33kHz 上边界 */
    g_flight.com3_stby_mhz1000 = 0;
    g_flight.num_engines = 2;
    datadefs_build_flight_json(js, sizeof(js));

    check(json_int(js, "com1_freq", &got) && got == 122800,
          "com1_freq = 122800", js);
    check(json_int(js, "com2_freq", &got) && got == 121500, "com2_freq = 121500", NULL);
    check(json_int(js, "com3_freq", &got) && got == 0, "com3_freq = 0（无该台）", NULL);
    check(json_int(js, "com1_standby", &got) && got == 118000,
          "com1_standby = 118000", NULL);
    check(json_int(js, "com2_standby", &got) && got == 136975,
          "com2_standby = 136975（8.33 上边界）", NULL);

    /* --- 2. 发射台推导（纯函数） --- */
    printf("\n[2] 发射台推导\n");
    {
        int t[3];

        t[0] = 0; t[1] = 1; t[2] = 0;
        check_int(datadefs_derive_pilot_xmit(t, 1), 1, "COM2 在发 + 枚举 COM2 → 1");

        t[0] = 0; t[1] = 0; t[2] = 1;
        check_int(datadefs_derive_pilot_xmit(t, 0), 2,
                  "COM3 在发 + 枚举恒 0（机型未实现）→ 2，以 COM TRANSMIT 为准");

        t[0] = 0; t[1] = 0; t[2] = 0;
        check_int(datadefs_derive_pilot_xmit(t, 1), 1,
                  "都没在发 + 枚举 COM2 → 1（选了台未按 PTT）");

        t[0] = 0; t[1] = 0; t[2] = 0;
        check_int(datadefs_derive_pilot_xmit(t, -1), -1, "都未知 → -1");

        t[0] = 1; t[1] = 1; t[2] = 1;
        check_int(datadefs_derive_pilot_xmit(t, 2), 2,
                  "三台同时为真（机型 bug）+ 枚举 COM3 → 取枚举 2");

        t[0] = 1; t[1] = 1; t[2] = 1;
        check_int(datadefs_derive_pilot_xmit(t, -1), 0,
                  "三台为真且枚举无效 → 取第一个 0");

        t[0] = 0; t[1] = 0; t[2] = 1;
        check_int(datadefs_derive_pilot_xmit(t, 99), 2,
                  "枚举越界(99) 视为未知，靠 COM TRANSMIT → 2");

        check_int(datadefs_derive_pilot_xmit(NULL, 1), 1,
                  "com_transmit 为 NULL 时用枚举");
        check_int(datadefs_derive_pilot_xmit(NULL, -1), -1, "NULL + 未知 → -1");
    }

    /* --- 2e. 报文里体现推导结果 --- */
    printf("\n[2e] 报文中的 pilot_xmit\n");
    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.num_engines = 2;
    g_flight.com_transmit[2] = 1;
    g_flight.pilot_xmit_type = 2;
    datadefs_build_flight_json(js, sizeof(js));
    check(json_int(js, "pilot_xmit", &got) && got == 2, "pilot_xmit = 2", NULL);

    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.num_engines = 2;
    g_flight.pilot_xmit_type = -1;
    datadefs_build_flight_json(js, sizeof(js));
    check(json_int(js, "pilot_xmit", &got) && got == -1,
          "pilot_xmit = -1（未选中/未知）", NULL);

    /* --- 3. com_transmit 数组 --- */
    printf("\n[3] com_transmit 数组\n");
    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.num_engines = 2;
    g_flight.com_transmit[0] = 1;
    g_flight.com_transmit[1] = 0;
    g_flight.com_transmit[2] = 1;
    datadefs_build_flight_json(js, sizeof(js));
    {
        int v[3] = { -9, -9, -9 };
        check(json_arr3(js, "com_transmit", v), "数组可解析", js);
        check(v[0] == 1 && v[1] == 0 && v[2] == 1, "[1,0,1] 正确", NULL);
    }

    /* --- 4. 全收 / 面板供电 --- */
    printf("\n[4] 全收与面板供电\n");
    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.num_engines = 2;
    g_flight.com_receive_all = 1;
    g_flight.audio_panel_on = 1;
    datadefs_build_flight_json(js, sizeof(js));
    check(json_int(js, "com_receive_all", &got) && got == 1, "com_receive_all = 1", NULL);
    check(json_int(js, "audio_panel_on", &got) && got == 1, "audio_panel_on = 1", NULL);

    printf("\n[4b] 断电时如实报 0\n");
    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.num_engines = 2;
    g_flight.audio_panel_on = 0;
    datadefs_build_flight_json(js, sizeof(js));
    check(json_int(js, "audio_panel_on", &got) && got == 0,
          "audio_panel_on = 0（无线电不可用）", NULL);

    /* --- 4d. 应答机 S/N/Y 方向 ---
     *
     * FSD `@` 报文第 0 字段只认 S/N/Y：
     *   S = Standby（待机不发射）
     *   N = Normal（正常发射）—— "N" 是 normal，不是 "no"
     *   Y = Ident（TRANSPONDER IDENT:1 脉冲期间且在发射）
     * MSFS 的 TRANSPONDER STATE：0=Off 1=Stby 2=Test 3=On 4=Alt 5=Ground
     * 所以 state<=1 → S，state>=2 → N，ident && 在发射 → Y。
     *
     * 曾写反成 `state >= 2 ? "S" : "N"`，与 XConnect 犯同一个错，
     * 对端与管制员看到的应答机状态永远是反的。 */
    printf("\n[4d] 应答机 S/N/Y 方向\n");
    {
        struct { int state; int code; int ident; const char* want; const char* why; } c[] = {
            { 0, 7000, 0, "N", "Off 但码非零 → 兜底视为发射" },
            { 0,    0, 0, "S", "Off 且码零 → 待机" },
            { 1, 7000, 0, "S", "Stby → 待机" },
            { 2, 7000, 0, "N", "Test → 发射" },
            { 3, 7000, 0, "N", "On → 发射" },
            { 4, 7000, 0, "N", "Alt → 发射" },
            { 5, 7000, 0, "N", "Ground → 发射" },
            { 3, 7000, 1, "Y", "On + IDENT → Y" },
            { 4, 7000, 1, "Y", "Alt + IDENT → Y" },
            { 1, 7000, 1, "S", "Stby + IDENT → 不发射，仍是 S" },
            { 0,    0, 1, "S", "Off 且码零 + IDENT → 仍是 S" },
        };
        size_t k;
        for (k = 0; k < sizeof(c) / sizeof(c[0]); k++) {
            char want[8];
            memset(&g_flight, 0, sizeof(g_flight));
            g_flight.num_engines = 2;
            g_flight.xpdr_state = c[k].state;
            g_flight.transponder = c[k].code;
            g_flight.xpdr_ident = c[k].ident;
            datadefs_build_flight_json(js, sizeof(js));
            snprintf(want, sizeof(want), "\"squark\":\"%s\"", c[k].want);
            check(strstr(js, want) != NULL, c[k].why, want);
        }
    }

    /* --- 4c. engines 必须是 JSON 对象，不是数组 ---
     *
     * swift 的 CAircraftEngineList::toJson() 返回 QJsonObject：
     *   {"1":{"on":false},"2":{"on":false}}
     * 曾发成数组 [{"on":..,"rpm_pct":..}]，服务器类型不匹配 → 整包解析失败，
     * 站点 JSON 里 aircraft.engines 恒为 null（XConnect 侧踩了三次才定位）。
     * 这条断言就是锁住这个格式，防止回退。 */
    printf("\n[4c] engines 格式（必须是对象）\n");
    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.num_engines = 2;
    datadefs_build_flight_json(js, sizeof(js));
    {
        const char* e = strstr(js, "\"engines\":");
        check(e != NULL, "含 engines 字段", NULL);
        if (e) {
            const char* v = e + 10;
            while (*v == ' ') v++;
            check(*v == '{', "engines 是对象（不是数组）", v);
            /* 键必须是 1 基数字 */
            check(strstr(v, "\"1\":{") != NULL, "含键 \"1\"", NULL);
            check(strstr(v, "\"2\":{") != NULL, "含键 \"2\"", NULL);
            /* 不发 rpm_pct（服务器只认它认识的键，多余键会让该台解析失败） */
            check(strstr(v, "rpm_pct") == NULL, "不含 rpm_pct", NULL);
        }
    }

    /* --- 5. JSON 结构合法性 --- */
    /* --- 4d. 台数记忆：模拟器报 0 时按机型码兜底（2026-11-29）---
     *
     * 现象：换涂装/重载飞机时 WASM 机模还没就绪，NUMBER OF ENGINES 先给 0；
     * 旧逻辑据此上报 engine_count=0 并省掉整个 engines 键，客户端只能靠
     * swift 机型库兜底（冷门机型兜不住 → 站点 engines=null）。
     * 台数是机型属性：同一机型本进程读到过真值后必须直接复用。 */
    printf("\n[4f] engines 台数按机型记忆\n");
    datadefs_clear_engine_memo();
    datadefs_remember_engines("A320", 2);
    memset(&g_flight, 0, sizeof(g_flight));
    snprintf(g_flight.icao_type, sizeof(g_flight.icao_type), "A320");
    g_flight.num_engines = 0;                 /* 机模未就绪 */
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"engine_count\":2") != NULL,
          "台数按机型记忆兜底=2", NULL);
    check(strstr(js, "\"engines\":{\"1\":") != NULL,
          "记忆命中时 engines 对象必须输出", NULL);

    /* 没记录过的机型不许编造：仍是 0（= 未知），交给客户端兜底 */
    memset(&g_flight, 0, sizeof(g_flight));
    snprintf(g_flight.icao_type, sizeof(g_flight.icao_type), "ZZZZ");
    g_flight.num_engines = 0;
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"engine_count\":0") != NULL,
          "未记录机型保持 0（不编造）", NULL);

    /* 实测值优先于记忆（模拟器给了 4 台就不要用记忆里的 2） */
    datadefs_remember_engines("B744", 4);
    memset(&g_flight, 0, sizeof(g_flight));
    snprintf(g_flight.icao_type, sizeof(g_flight.icao_type), "B744");
    g_flight.num_engines = 4;
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"engine_count\":4") != NULL,
          "实测值优先于记忆", NULL);

    /* [4g] 采集侧脏数据消毒：NaN 一旦进 JSON，客户端 json.loads 抛异常，
     * 整条 flight_data 被丢弃（位置/PI/ACC 全部停更）。 */
    printf("\n[4g] NaN 消毒与台数记忆防污染\n");
    datadefs_clear_engine_memo();
    memset(&g_flight, 0, sizeof(g_flight));
    snprintf(g_flight.icao_type, sizeof(g_flight.icao_type), "ZZZZ");
    g_flight.num_engines = 2;
    g_flight.throttle_ratio = NAN;
    g_flight.spoilers_ratio = NAN;
    g_flight.gear_ratio = 0.4;
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "nan") == NULL && strstr(js, "inf") == NULL,
          "NaN 油门/扰流板不得污染 JSON", NULL);
    check(strstr(js, "\"throttle_ratio\":0.00") != NULL,
          "NaN 油门消毒为 0", NULL);
    check(strstr(js, "\"gear_deploy\":0.40") != NULL,
          "gear_deploy 是 0..1 连续值（与 XConnect 同义）", NULL);

    /* 偶发的错误低值不得覆盖已记忆的台数（4 发机 WASM 未就绪报 1） */
    datadefs_clear_engine_memo();
    datadefs_remember_engines("B744", 4);
    datadefs_remember_engines("B744", 1);
    memset(&g_flight, 0, sizeof(g_flight));
    snprintf(g_flight.icao_type, sizeof(g_flight.icao_type), "B744");
    g_flight.num_engines = 0;
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"engine_count\":4") != NULL,
          "错误低值不得覆盖已记忆台数", NULL);

    /* 空表首帧的偶发脏值不得写进记忆表：旧实现把第一帧的 1 永久记住，
     * 之后所有真实 0 帧都被兜成 1（4 发机长期少报）。 */
    datadefs_clear_engine_memo();
    memset(&g_flight, 0, sizeof(g_flight));
    snprintf(g_flight.icao_type, sizeof(g_flight.icao_type), "B744");
    g_flight.num_engines = 1;                 /* 偶发一帧 */
    datadefs_build_flight_json(js, sizeof(js));
    g_flight.num_engines = 0;                 /* 真值：机模未就绪 */
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"engine_count\":0") != NULL,
          "空表首帧偶发脏值不得污染机型台数记忆", NULL);
    /* 连续 3 帧稳定读数才写入记忆 */
    {
        int i;
        for (i = 0; i < 3; i++) {
            g_flight.num_engines = 2;
            datadefs_build_flight_json(js, sizeof(js));
        }
    }
    g_flight.num_engines = 0;
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"engine_count\":2") != NULL,
          "连续稳定实测值才写记忆表", NULL);

    printf("\n[5] JSON 结构\n");
    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.num_engines = 2;
    datadefs_build_flight_json(js, sizeof(js));
    {
        int depth = 0, ok = 1, in_str = 0;
        const char* p;
        for (p = js; *p; p++) {
            if (*p == '"' && (p == js || p[-1] != '\\')) in_str = !in_str;
            if (in_str) continue;
            if (*p == '{' || *p == '[') depth++;
            else if (*p == '}' || *p == ']') depth--;
            if (depth < 0) { ok = 0; break; }
        }
        check(ok, "括号配对（无提前闭合）", NULL);
        check(depth == 0, "括号最终闭合平衡", NULL);
        check(js[0] == '{', "以 { 开头", NULL);
        check(js[strlen(js) - 1] == '}', "以 } 结尾", NULL);
    }

    /* --- 4e. 跨平台字段对齐（aircraft_name / avionics_on）---
     * XConnect 早就发 aircraft_name，MConnect 之前缺失 → 客户端在
     * aircraft_icao 为空时无法按机型名去 swift 机型库反查，只能报空机型。 */
    printf("\n[4e] 跨平台字段对齐\n");
    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.num_engines = 2;
    snprintf(g_flight.title, sizeof(g_flight.title), "PMDG 737-800 Lufthansa");
    snprintf(g_flight.icao_type, sizeof(g_flight.icao_type), "B738");
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"aircraft_name\":\"PMDG 737-800") != NULL,
          "aircraft_name 已输出（ICAO 推断兜底用）", NULL);
    check(strstr(js, "\"avionics_on\":") != NULL,
          "avionics_on 已输出（与 XConnect 对齐）", NULL);
    {
        const char* a = strstr(js, "\"aircraft_icao\"");
        const char* b = strstr(js, "\"aircraft_name\"");
        check(a && b && a < b, "aircraft_icao 在 aircraft_name 之前（顺序不乱）", NULL);
    }

    /* --- 4f. 字符串字段 JSON 转义（2026-12-01 MD-11 全字段 null 的根因）---
     * 真实触发是 cfg_path 的 Windows 反斜杠（`F:\...` → 非法 `\C` 转义）。
     * 这里再合成一个带反斜杠/单引号的涂装名，确保任何字符串字段都不会
     * 让客户端 json.loads 静默丢帧（机型/注册号/发动机/部件全部停更）。 */
    printf("\n[4f] 字符串转义（livery_name / cfg_path）\n");
    memset(&g_flight, 0, sizeof(g_flight));
    g_flight.num_engines = 3;
    snprintf(g_flight.title, sizeof(g_flight.title), "TFDi Design MD-11 GE CF6-80c");
    snprintf(g_flight.icao_type, sizeof(g_flight.icao_type), "MD11");
    /* 真实顺序：AircraftLoaded 先到（会清空旧涂装名），LIVERY NAME 回包后到。 */
    datadefs_on_aircraft_loaded("F:\\Community\\tfdidesign\\aircraft.cfg");
    snprintf(g_flight.livery_name, sizeof(g_flight.livery_name),
             "Air China \\'Standard\\' B-6236 (2025)");
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"livery_name\":\"Air China \\\\'Standard\\\\' B-6236 (2025)\"") != NULL,
          "涂装名里的反斜杠被转义为 \\\\（合法 JSON）", js);
    check(strstr(js, "\"cfg_path\":\"F:\\\\Community\\\\tfdidesign\\\\aircraft.cfg\"") != NULL,
          "Windows 路径里的反斜杠被转义为 \\\\", NULL);
    check(strstr(js, "\"engine_count\":3") != NULL,
          "转义后字段未错位（engine_count=3）", NULL);
    /* 同一帧里的注册号提取：括号尾号优先于发动机型号。 */
    snprintf(g_flight.livery_name, sizeof(g_flight.livery_name),
             "CF6-80c EVA Air(B-16101)");
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"registration\":\"B-16101\"") != NULL,
          "涂装名里括号尾号优先于发动机型号 CF6-80C", js);

    /* 退出飞行：flight_data 每帧带 in_flight，状态变化只推一次 */
    datadefs_set_flight_active(0);
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"in_flight\":0") != NULL,
          "退出飞行时 flight_data.in_flight=0", NULL);
    check(datadefs_take_flight_active_change() == -1,
          "退出飞行状态变化只上报一次", NULL);
    check(datadefs_take_flight_active_change() == 0,
          "重复取状态不得再触发断开", NULL);
    datadefs_set_flight_active(1);
    datadefs_build_flight_json(js, sizeof(js));
    check(strstr(js, "\"in_flight\":1") != NULL,
          "重新进入飞行后 in_flight 恢复 1", NULL);
    check(datadefs_take_flight_active_change() == 1,
          "进入飞行状态变化只上报一次", NULL);

    printf("\n[5b] 必需字段齐全\n");
    {
        static const char* need[] = {
            "in_flight", "latitude", "longitude", "altitude_msl", "heading",
            "com1_freq", "com2_freq", "com3_freq",
            "com1_standby", "com2_standby", "com3_standby",
            "com_transmit", "pilot_xmit", "copilot_xmit",
            "com_receive_all", "audio_panel_on",
            "transponder", "xpdr_mode", "squark", "on_ground"
        };
        size_t i;
        for (i = 0; i < sizeof(need) / sizeof(need[0]); i++) {
            char pat[64];
            snprintf(pat, sizeof(pat), "\"%s\":", need[i]);
            if (!strstr(js, pat)) {
                char msg[96];
                snprintf(msg, sizeof(msg), "缺字段 %s", need[i]);
                check(0, msg, NULL);
            }
        }
        check(1, "全部必需字段存在", NULL);
    }

    printf("\n== 结果: %d 通过, %d 失败 ==\n", g_pass, g_fail);
    return g_fail == 0 ? 0 : 1;
}