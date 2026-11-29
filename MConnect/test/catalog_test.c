/* MConnect 机型匹配单元测试（不需要模拟器、不需要 SimConnect.dll）。
 *
 * 覆盖 MSFS 与 X-Plane 差异最大的部分：容器标题 + 涂装的四级匹配。
 * 在临时目录造 4 个假机型包，断言：
 *   1. 尾号精确命中（REG）
 *   2. 同航司命中（AIRLINE），且同航司多套涂装时优先不绑尾号的那套
 *   3. 同机型白机兜底（TYPE）
 *   4. 机型别名 → 同族（FALLBACK）
 *   5. 找不到机型 → 内置通用表
 *   6. 2020 环境下模块化条目被跳过（只能选 legacy）
 *
 * 编译见 CMakeLists.txt 的 catalog_test target；直接运行输出每条断言结果，
 * 全通过退出码 0。
 */
#include "catalog.h"
#include "sc.h"
#include "mconnect.h"

#include <stdio.h>
#include <string.h>
#include <windows.h>

/* catalog.c 引用的外部符号 */
ScApi g_sc;
void* g_players_lock = NULL;
void* g_sock_lock = NULL;

static int g_fail = 0;
static int g_pass = 0;

double xc_now_sec(void) {
    static LARGE_INTEGER freq;
    static int init = 0;
    LARGE_INTEGER now;
    if (!init) { QueryPerformanceFrequency(&freq); init = 1; }
    QueryPerformanceCounter(&now);
    return (double)now.QuadPart / (double)freq.QuadPart;
}

void xc_logf(const char* fmt, ...) {
    /* 测试时把日志打到 stdout，便于定位失败 */
    va_list ap;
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

/* ---------------- 断言 ---------------- */

static void check(int cond, const char* what, const char* detail) {
    if (cond) {
        g_pass++;
        printf("  PASS  %s\n", what);
    } else {
        g_fail++;
        printf("  FAIL  %s   [%s]\n", what, detail ? detail : "");
    }
}

static void check_str(const char* got, const char* want, const char* what) {
    char d[256];
    int ok = (got && want && _stricmp(got, want) == 0);
    snprintf(d, sizeof(d), "got=\"%s\" want=\"%s\"", got ? got : "(null)",
             want ? want : "(null)");
    check(ok, what, d);
}

/* ---------------- 假机型包 ---------------- */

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

static void write_file(const char* path, const char* text) {
    FILE* f = fopen(path, "wb");
    if (!f) {
        printf("  !! 无法写入 %s\n", path);
        return;
    }
    fputs(text, f);
    fclose(f);
}

/* 造一个 2020 风格机型包：aircraft.cfg 含 [GENERAL] + 多个 [FLTSIM.N] */
static void make_package(const char* root, const char* folder,
                         const char* icao, const char* fltsim_blocks,
                         const char* extra_general) {
    char dir[MAX_PATH], cfg[MAX_PATH], body[8192];

    snprintf(dir, sizeof(dir), "%s\\SimObjects\\Airplanes\\%s", root, folder);
    mkdir_p(dir);
    snprintf(cfg, sizeof(cfg), "%s\\aircraft.cfg", dir);

    snprintf(body, sizeof(body),
             "[VERSION]\r\nmajor = 1\r\nminor = 0\r\n\r\n"
             "[GENERAL]\r\n"
             "atc_model = \"TT:ATCCOM.AC_MODEL_%s.0.text\"\r\n"
             "icao_type_designator = \"%s\"\r\n"
             "%s"
             "\r\n%s",
             icao, icao, extra_general ? extra_general : "", fltsim_blocks);
    write_file(cfg, body);
}

/* 造一个 FLTSIM 节 */
static const char* fltsim(const char* title, const char* texture,
                          const char* icao_airline, const char* atc_id) {
    static char buf[8][1024];
    static int idx = 0;
    char* b = buf[idx % 8];
    idx++;
    snprintf(b, 1024,
             "[FLTSIM.%d]\r\n"
             "title = \"%s\" ; name\r\n"
             "texture = \"%s\" ; tex\r\n"
             "atc_id = \"%s\" ; tail\r\n"
             "icao_airline = \"%s\" ; airline\r\n"
             "ui_variation = \"%s\"\r\n"
             "\r\n",
             idx - 1, title, texture, atc_id ? atc_id : "",
             icao_airline ? icao_airline : "", texture);
    return b;
}

int main(void) {
    char root[MAX_PATH];
    char g[4096];
    CatalogMatch m;

    snprintf(root, sizeof(root), "%s\\mconnect_catalog_test_%lu",
             getenv("TEMP") ? getenv("TEMP") : ".",
             (unsigned long)GetCurrentProcessId());

    printf("== MConnect catalog 匹配测试 ==\n");
    printf("   假包目录: %s\n\n", root);

    /* 包 1：B738，含白机 + 两家航司 + 一个绑定尾号的专属涂装 */
    g[0] = '\0';
    {
        char all[4096] = "";
        strncat(all, fltsim("PMDG 737-800 ZZZZ", "ZZZZ", "", ""),
                sizeof(all) - strlen(all) - 1);
        strncat(all, fltsim("PMDG 737-800 CCA", "CCA", "CCA", ""),
                sizeof(all) - strlen(all) - 1);
        strncat(all, fltsim("PMDG 737-800 CCA B-1234", "CCA_B1234", "CCA", "B-1234"),
                sizeof(all) - strlen(all) - 1);
        strncat(all, fltsim("PMDG 737-800 CES", "CES", "CES", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "PMDG_B738", "B738", all, "");
    }

    /* 包 2：A20N */
    {
        char all[2048] = "";
        strncat(all, fltsim("FSLTL A320 ZZZZ", "ZZZZ", "ZZZZ", ""),
                sizeof(all) - strlen(all) - 1);
        strncat(all, fltsim("FSLTL A320 CSN", "CSN", "CSN", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "FSLTL_A20N", "A20N", all, "");
    }

    /* 包 2b：AIG 同名机型（A20N 的 CCA 涂装），用于验证库偏好 */
    {
        char all[2048] = "";
        strncat(all, fltsim("AIG A320 CCA", "CCA", "CCA", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "AIG_A20N", "A20N", all, "");
    }

    /* 包 3：白机机型（只用于别名回退的落点） */
    {
        char all[1024] = "";
        strncat(all, fltsim("FSLTL E175 ZZZZ", "ZZZZ", "ZZZZ", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "FSLTL_E175", "E175", all, "");
    }

    /* 包 4：2024 模块化机型（只有 livery.cfg，无 FLTSIM）——用于验证
     * 2020 模式下不会被选中 */
    {
        char dir[MAX_PATH], cfg[MAX_PATH];
        snprintf(dir, sizeof(dir), "%s\\SimObjects\\Airplanes\\MODULAR_TEST", root);
        mkdir_p(dir);
        snprintf(cfg, sizeof(cfg), "%s\\aircraft.cfg", dir);
        write_file(cfg,
                   "[VERSION]\r\nmajor = 1\r\nminor = 0\r\n\r\n"
                   "[GENERAL]\r\n"
                   "icao_type_designator = \"A359\"\r\n"
                   "title = \"Modular A350 Test\"\r\n");
    }

    /* 包 5：占位符 ICAO 包 —— 机模作者没写 icao_type_designator 时 MSFS
     * 给的默认值就是 ATCCOM（实测 Fenix A320）。目录条目会原样存下
     * "ATCCOM"，反查时**不能**把它当识别结果返回。 */
    {
        char all[2048] = "";
        strncat(all, fltsim("FenixA320 Placeholder Livery", "PH1", "", ""),
                sizeof(all) - strlen(all) - 1);
        strncat(all, fltsim("No Keyword Placeholder", "PH2", "", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "PLACEHOLDER_TEST", "ATCCOM", all, "");
    }

    /* 包 6/7：B38M 双变体 —— 复现线上真实目录：
     * AIG 的 MAX200 包把 icao_type_designator 也写成 B38M，而它排在
     * MAX 8 前面；旧匹配只会看"第一条 icao 相同的"，于是把对方上报的
     * 737 MAX 8 画成 737 MAX 200（机身长度都不对）。 */
    {
        char all[2048] = "";
        strncat(all, fltsim("AIGAIM_Akasa Air Boeing 737 MAX 200",
                            "AKJ-Akasa Air", "AKJ", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "AAA_AIG_MAX200", "B38M", all, "");
    }
    {
        char all[2048] = "";
        strncat(all, fltsim("AIGAIM_Akasa Air Boeing 737 MAX 8",
                            "AKJ-Akasa Air", "AKJ", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "ZZZ_AIG_MAX8", "B38M", all, "");
    }

    /* 包 8：B739 —— 只有别家航司漆 + 一套通用（ZZZZ）白机。
     * 对端航司在本机没有涂装时，必须挑白机，而不是硬挂别家航司。 */
    {
        char all[2048] = "";
        strncat(all, fltsim("AIGAIM_Akasa Air Boeing 737-900",
                            "AKJ-Akasa Air", "AKJ", ""),
                sizeof(all) - strlen(all) - 1);
        strncat(all, fltsim("AIGAIM_Boeing 737-900 Generic",
                            "ZZZZ", "", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "AIG_B739", "B739", all, "");
    }

    /* 包 9：E190 —— 航司码只出现在涂装名里（AIG/FSLTL 的常见命名），
     * icao_airline 没填。匹配必须能按"词"命中 NSZ。 */
    {
        char all[1024] = "";
        strncat(all, fltsim("Polar Air E190", "NSZ-Polar Air", "", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "TOKEN_E190", "E190", all, "");
    }

    /* 包 10：C919 系列 —— 基础包（有 [GENERAL] icao）+ VARIATION 涂装包
     * （无 [GENERAL]、atc_airline 是航司全名）。复现 fycyc C919 系列的
     * 结构：涂装包必须靠 base_container 继承 icao、靠名称表/包名推断
     * 航司，否则装了航司涂装也只会画基础包默认涂装。 */
    {
        char all[2048] = "";
        strncat(all, fltsim("FYCYC 919 FYCYC Studio (B-1011 | 2023)",
                            "FYCYC", "", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "FYCYC_C919_BASE", "C919", all, "");
    }
    {
        char dir[MAX_PATH], cfg[MAX_PATH];
        snprintf(dir, sizeof(dir), "%s\\SimObjects\\Airplanes\\FYCYC_C919_CCA",
                 root);
        mkdir_p(dir);
        snprintf(cfg, sizeof(cfg), "%s\\aircraft.cfg", dir);
        write_file(cfg,
                   "[VERSION]\r\nmajor=1\r\nminor=0\r\n\r\n"
                   "[VARIATION]\r\nbase_container=\"..\\FYCYC_C919_BASE\"\r\n"
                   "\r\n[FLTSIM.0]\r\n"
                   "title=\"FYCYC C919X Air China B-659T\"\r\n"
                   "texture=\"B659T\"\r\n"
                   "atc_airline=\"Air China\"\r\n"
                   "atc_id=\"B659T\"\r\n");
    }

    /* 包 11：777F 可用的同族模型（B77L）——B77F 货机别名回退的落点。
     * B77L 是客机/货机混装 ICAO：同时造客机（AAL）与货机（FDX Cargo）
     * 两个条目，远端 B77F 必须挑货机、B77L 必须挑客机。 */
    {
        char all[1024] = "";
        strncat(all, fltsim("FSLTL 777-200LR AAL", "AAL", "AAL", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "FSLTL_B77L_AAL", "B77L", all, "");
    }
    {
        char all[1024] = "";
        strncat(all, fltsim("FSLTL_TFS_B77L_FDX-Federal Express_Cargo",
                            "FDX", "FDX", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "FSLTL_B77LF_FDX", "B77L", all, "");
    }
    /* 包 12：2020 模块化竞态回归。两条 legacy"别家航司漆"只值 5 分，
     * 后面 catalog_add_enumerated 造出的模块化条目带精确尾号（100）+变体
     * （+8）。旧逻辑扣 100 后仍剩 8 分 > 5 → 2020 选中模块化 title →
     * AICreateNonATCAircraft 必失败。新逻辑打分前硬跳过。 */
    {
        char all[2048] = "";
        strncat(all, fltsim("LEGACY B738 CES", "CES", "CES", ""),
                sizeof(all) - strlen(all) - 1);
        strncat(all, fltsim("ICAO SOURCE B738", "CES", "CES", ""),
                sizeof(all) - strlen(all) - 1);
        make_package(root, "ZZZ_B738_LEGACY", "B738", all, "");
    }

    /* 包 13：只有 livery.cfg 的 FSLTL 占位（空 title）。偏好库首批条目
     * 门不能把这种占位算成"库已就绪"，否则会先建别家库再翻模。 */
    {
        char dir[MAX_PATH], cfg[MAX_PATH];
        snprintf(dir, sizeof(dir),
                 "%s\\SimObjects\\Airplanes\\FSLTL_LIVERY_PLACEHOLDER", root);
        mkdir_p(dir);
        snprintf(cfg, sizeof(cfg), "%s\\livery.cfg", dir);
        write_file(cfg, "[GENERAL]\r\nname = \"PLACEHOLDER_LIV\"\r\n");
    }

    /* 扫描 */
    g_sc.supports_modular = 0;     /* 先按 2020 测 */
    catalog_start_scan(root);
    {
        int waited = 0;
        while (!catalog_ready() && waited < 5000) {
            Sleep(50);
            waited += 50;
        }
        printf("   扫描完成: 条目数 %d（内置表 %d）\n\n",
               catalog_count(), catalog_builtin_count());
    }
    catalog_dump_stats();

    /* 2024 枚举回包：给"ICAO SOURCE B738"这个 title 配一个模块化涂装。
     * catalog_icao_for_title 会从同名 legacy 条目继承 ICAO=B738。 */
    catalog_add_enumerated("ICAO SOURCE B738", "B-7777");

    /* --- 1. 尾号精确匹配（REG） --- */
    printf("\n[1] 尾号匹配（B738 / CCA / B-1234）\n");
    catalog_match("B738", "CCA", "B-1234", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 1, "级别 = REG(1)", NULL);
    check_str(m.title, "PMDG 737-800 CCA B-1234", "选中绑定尾号的专属涂装");

    /* --- 2. 同航司（AIRLINE） --- */
    printf("\n[2] 同航司匹配（B738 / CCA / 无尾号）\n");
    catalog_match("B738", "CCA", "", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 2, "级别 = AIRLINE(2)", NULL);
    check_str(m.title, "PMDG 737-800 CCA", "同航司多套涂装时优先不绑尾号的那套");

    /* --- 2b. 别的航司不串漆 --- */
    printf("\n[2b] 未知航司不串漆（B738 / XXX）\n");
    catalog_match("B738", "XXX", "", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 3, "级别 = TYPE(3)", NULL);
    check(strcmp(m.title, "PMDG 737-800 CCA") != 0
          && strcmp(m.title, "PMDG 737-800 CES") != 0,
          "未给未知航司挂别家涂装", m.title);

    /* --- 3. 同机型白机（TYPE） --- */
    printf("\n[3] 同机型白机（A20N / 空航司）\n");
    catalog_match("A20N", "", "", &m);
    check(m.found == 1, "命中", NULL);
    check_str(m.title, "FSLTL A320 ZZZZ", "落到白机");

    /* --- 4. 机型别名回退（FALLBACK） --- */
    printf("\n[4] 别名回退（E75L → E175）\n");
    catalog_match("E75L", "", "", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 4, "级别 = FALLBACK(4)", NULL);
    check_str(m.title, "FSLTL E175 ZZZZ", "同族机型");

    /* --- 4b. 别名回退 + 航司保留（B735 → B738，且保留 CCA） --- */
    printf("\n[4b] 别名回退 + 航司保留（B735 / CCA）\n");
    catalog_match("B735", "CCA", "", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 4, "级别 = FALLBACK(4)", NULL);
    check_str(m.title, "PMDG 737-800 CCA", "别名落到 B738 且保留同航司");

    /* --- 4b2. E19L（E190LR 写法）走别名回退到 E195 同族 --- */
    printf("\n[4b2] E19L 别名回退\n");
    catalog_match("E19L", "", "", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 4, "级别 = FALLBACK(4)", NULL);
    check_str(m.title, "Embraer E195 Asobo", "E19L -> E195 同族");

    /* --- 4b3. A343 → A333：MC 侧不应把 A343 报成“缺模型” --- */
    printf("\n[4b3] A343 别名回退（不是缺模型）\n");
    catalog_match("A343", "", "", &m);
    check(m.found == 1, "A343 命中", NULL);
    check(m.level == 4, "级别 = FALLBACK(4)", NULL);

    /* --- 4c. 内置表有精确机型时优于别名（B38M 是 737 MAX 8） --- */
    printf("\n[4c] 精确机型优先于别名（B38M）\n");
    catalog_match("B38M", "CCA", "", &m);
    check(m.found == 1, "命中", NULL);
    /* 目录里已有真实 B38M 条目（AIG MAX 8/MAX 200），重点是不落到
     * 别名回退（level 4）。具体挑哪条由 [11][12] 的变体规则保证。 */
    check(strstr(m.title, "AIGAIM") != NULL,
          "用真实 AI 库机型（不走内置兜底/别名）", m.title);
    check(strstr(m.title, "737 MAX 8") != NULL, "选中的是 MAX 8 家族", m.title);

    /* --- 5. 完全未知机型 → 内置通用表 --- */
    printf("\n[5] 未知机型（XXXX / 空）\n");
    catalog_match("XXXX", "", "", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 4, "级别 = FALLBACK(4)", NULL);
    check(m.title[0] != '\0', "有可创建标题（非空）", m.title);

    /* --- 6. 2020 环境跳过模块化条目 --- */
    printf("\n[6] 2020 环境不选模块化机型（A359）\n");
    catalog_match("A359", "", "", &m);
    if (m.found) {
        check(m.modular == 0 || _stricmp(m.title, "Modular A350 Test") != 0,
              "2020 下不选需要 _EX1 的模块化条目", m.title);
    } else {
        check(1, "未命中模块化机型（可接受）", NULL);
    }

    /* --- 7. 2024 环境可用模块化条目 --- */
    printf("\n[7] 2024 环境可用模块化机型（A359）\n");
    g_sc.supports_modular = 1;
    catalog_match("A359", "", "", &m);
    check(m.found == 1, "命中", NULL);
    check_str(m.title, "Modular A350 Test", "选中模块化机型标题");

    /* --- 8. 机型串清洗 --- */
    printf("\n[8] 机型串清洗\n");
    {
        char out[16];
        catalog_sanitize_icao(" b738/w ", out, sizeof(out));
        check_str(out, "B738", "\" b738/w \" → B738");
        catalog_sanitize_icao("A20N", out, sizeof(out));
        check_str(out, "A20N", "A20N 保持");
        catalog_sanitize_icao("1", out, sizeof(out));
        check_str(out, "", "过短丢弃");
    }

    /* --- 9. 本机 TITLE 反查 ICAO --- */
    printf("\n[9] TITLE 反查 ICAO\n");
    check_str(catalog_icao_for_title("PMDG 737-800 CCA"), "B738",
              "目录条目反查");
    check_str(catalog_icao_for_title("Cessna Skyhawk G1000 Asobo"), "C172",
              "内置表反查");
    /* 关键词兜底：标题连写、涂装名打头时仍要认出机型。
     * 关键词表是大写、title 先转小写，两边都必须归一化（否则永远不命中）。 */
    check_str(catalog_icao_for_title(
                  "FenixA320 IAE SL Anon x Mika TRINITY AIRLINES"), "A320",
              "Fenix A320 连写涂装标题（关键词兜底）");
    check_str(catalog_icao_for_title("iniBuilds A350-900 Air China"), "A359",
              "A350-900 长词优先，不能被 A350/A320 抢先");
    check(catalog_icao_for_title("Unknown Aircraft XYZ") == NULL,
          "未知机型不误判", NULL);

    /* --- 10. AI 模型库偏好 --- */
    printf("\n[10] AI 模型库偏好（FSLTL / AIG / 回退）\n");
    catalog_set_lib(CAT_LIB_FSLTL);
    catalog_match("A20N", "CCA", "", &m);
    check(m.found == 1, "偏好 FSLTL 时命中", NULL);
    check_str(m.title, "FSLTL A320 ZZZZ", "偏好库优先于 AIG 的航司涂装");
    check(m.source == CAT_SRC_FSLTL, "来源标记为 FSLTL", NULL);

    catalog_set_lib(CAT_LIB_AIG);
    catalog_match("A20N", "CCA", "", &m);
    check(m.found == 1, "偏好 AIG 时命中", NULL);
    check_str(m.title, "AIG A320 CCA", "偏好 AIG 时选中 AIG 涂装");
    check(m.source == CAT_SRC_AIG, "来源标记为 AIG", NULL);

    /* 偏好库没有该机型 → 回退另一套库，不能退化成白机 */
    catalog_match("E175", "", "", &m);
    check(m.found == 1, "偏好库缺失时回退命中", NULL);
    check_str(m.title, "FSLTL E175 ZZZZ", "回退到 FSLTL 机型");
    catalog_set_lib(CAT_LIB_AUTO);

    /* --- 11. 变体优先：B38M + family=7M8 必须挑 MAX 8，不能挑 MAX 200 --- */
    printf("\n[11] 变体优先（B38M / 7M8 / 无该航司涂装）\n");
    catalog_match_ex("B38M", "NSZ", "", "7M8", &m);
    check(m.found == 1, "命中", NULL);
    check_str(m.title, "AIGAIM_Akasa Air Boeing 737 MAX 8", "挑中 MAX 8 而非 MAX 200");
    check(m.airline_missing == 1, "标记 airline_missing（本机没有 NSZ 涂装）", NULL);
    check(m.score > 0, "score 有值", NULL);

    /* --- 12. 变体优先：换成 family=MAX 200 时应挑 MAX 200 --- */
    printf("\n[12] 变体优先（B38M / MAX 200）\n");
    catalog_match_ex("B38M", "NSZ", "", "MAX 200", &m);
    check(m.found == 1, "命中", NULL);
    check_str(m.title, "AIGAIM_Akasa Air Boeing 737 MAX 200", "family 指定 MAX 200 时挑 MAX 200");

    /* --- 13. 未知航司 + 有白机 → 白机，不串别家航司 --- */
    printf("\n[13] 未知航司降级到白机（B739 / NSZ）\n");
    catalog_match_ex("B739", "NSZ", "", "", &m);
    check(m.found == 1, "命中", NULL);
    check_str(m.title, "AIGAIM_Boeing 737-900 Generic", "挑同型通用涂装");
    check(m.airline_missing == 1, "标记 airline_missing", NULL);

    /* --- 14. 航司码只出现在涂装名里也能命中 --- */
    printf("\n[14] 涂装名里的航司码（E190 / NSZ）\n");
    catalog_match_ex("E190", "NSZ", "", "", &m);
    check(m.found == 1, "命中", NULL);
    check_str(m.title, "Polar Air E190", "按词命中涂装名里的 NSZ");
    check(m.level == 2, "级别 = AIRLINE(2)", NULL);
    check(m.airline_missing == 0, "不算缺航司涂装", NULL);

    /* --- 15. 近似码不能误命中（NSY ≠ NSZ） --- */
    printf("\n[15] 近似航司码不误命中（E190 / NSY）\n");
    catalog_match_ex("E190", "NSY", "", "", &m);
    check(m.found == 1, "仍有可创建条目（最后兜底）", NULL);
    check(m.airline_missing == 1, "如实标记缺航司涂装", NULL);

    /* --- 16. VARIATION 涂装包：icao 继承 + 航司名表（fycyc C919 复现） --- */
    printf("\n[16] 涂装包 base_container 继承 + 航司名表（C919）\n");
    catalog_match("C919", "CCA", "", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 2, "级别 = AIRLINE(2)", NULL);
    check_str(m.title, "FYCYC C919X Air China B-659T",
              "选中 Air China 涂装包（而非基础包默认涂装）");
    catalog_match("C919", "", "B-659T", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 1, "级别 = REG(1)", NULL);
    check_str(m.title, "FYCYC C919X Air China B-659T", "尾号命中涂装包");
    catalog_match("C919", "XXX", "", &m);
    check_str(m.title, "FYCYC 919 FYCYC Studio (B-1011 | 2023)",
              "未知航司仍回基础包（不串漆）");

    /* --- 17. 货机机型别名（B77F → B77L）+ 客机/货机变体区分 --- */
    printf("\n[17] 货机机型别名（B77F → B77L）与客货机区分\n");
    catalog_match("B77F", "FDX", "", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 4, "级别 = FALLBACK(4)", NULL);
    check(strstr(m.title, "Cargo") != NULL,
          "B77F 挑货机条目（非通用箱体）", m.title);
    catalog_match("B77L", "AAL", "", &m);
    check(m.found == 1, "命中", NULL);
    check(m.level == 2, "级别 = AIRLINE(2)", NULL);
    check(strstr(m.title, "Cargo") == NULL,
          "B77L 客机不串货机条目", m.title);

    /* --- 18. 落地机组必须拿到可创建 title；2020 硬过滤模块化 --- */
    printf("\n[18] 落地机组可创建 title / 2020 模块化硬过滤\n");
    g_sc.supports_modular = 0;
    catalog_match_ex("B738", "CCA", "B-7777", "MAX 200", &m);
    check(m.found == 1 && m.title[0] != '\0',
          "有尾号/航司/ICAO 的落地机组仍有可创建标题", m.title);
    check(m.modular == 0,
          "2020 下 REG+变体高分也不能选中模块化条目（旧 -100 扣分漏网）",
          m.title);
    check(strcmp(m.livery, "B-7777") != 0,
          "不会把模块化涂装传给基础版 AICreate", m.livery);
    g_sc.supports_modular = 1;
    catalog_match_ex("B738", "CCA", "B-7777", "MAX 200", &m);
    check(m.modular == 1 && strcmp(m.livery, "B-7777") == 0,
          "2024 下同一条目仍可正常选中", m.title);

    /* --- 19. 冷门机型 / 内置 41 条兜底 --- */
    printf("\n[19] 内置兜底表（41 条）与冷门机型\n");
    check(catalog_builtin_count() == 41, "内置表 41 条", NULL);
    catalog_match("A60X", "ZZZ", "B-9999", &m);
    check(m.found == 1 && m.title[0] != '\0',
          "库外冷门机型仍返回可创建标题", m.title);
    check(strstr(m.title, "Generic Airliner") != NULL,
          "落到通用双发客机兜底", m.title);

    /* --- 20. 偏好库门只数可创建条目 --- */
    printf("\n[20] 偏好库首批条目门（空标题占位不算）\n");
    {
        char d[64];
        int nfsltl = catalog_source_count(CAT_SRC_FSLTL);
        snprintf(d, sizeof(d), "got=%d want=2", nfsltl);
        check(nfsltl == 5,
              "FSLTL 只算 5 条真实 FLTSIM 条目（livery.cfg 占位不入库）", d);
    }
    g_sc.supports_modular = 1;
    {
        int with_mod = catalog_source_count(CAT_SRC_OTHER);
        g_sc.supports_modular = 0;
        check(catalog_source_count(CAT_SRC_OTHER) < with_mod,
              "2020 下模块化条目不计入可创建数", NULL);
        g_sc.supports_modular = 1;
    }

    /* 汇总 */
    printf("\n== 结果: %d 通过, %d 失败 ==\n", g_pass, g_fail);
    catalog_stop(2000);

    /* 清理临时目录（不递归删除用户目录，仅删除本测试创建的树） */
    {
        char cmd[MAX_PATH + 64];
        snprintf(cmd, sizeof(cmd), "cmd /c rmdir /s /q \"%s\"", root);
        system(cmd);
    }

    return g_fail == 0 ? 0 : 1;
}