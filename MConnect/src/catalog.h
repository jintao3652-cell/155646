/* MConnect — 机型/涂装目录与四级匹配。
 *
 * XConnect 用 CSL 包 + `xsb_aircraft.txt` 做机型匹配；MSFS 没有这个概念，
 * 必须换成「容器标题（container title）+ 涂装名（livery）」：
 *
 *   AICreateNonATCAircraft(h, szContainerTitle, ...)          ← 2020 legacy
 *   AICreateNonATCAircraft_EX1(h, szContainerTitle, szLivery, ...)  ← 2024 模块化
 *
 * 目录来源三处，合并去重：
 *   1. 包扫描：Community / Official 下所有 SimObjects/<机型>/aircraft.cfg
 *      每个 [FLTSIM.N] 节 = 一个可创建的条目（2020 与 2024 legacy 包都适用）
 *      ——标题取自 title=，ICAO 取自 icao_type_designator，航司取自 atc_airline/
 *      icao_airline，尾号取自 atc_id。
 *   2. 2024 模块化：livery.cfg 只给涂装名，容器标题靠 EnumerateSimObjectsAndLiveries
 *      在运行时枚举（权限、加密包等情况只有模拟器自己知道）。
 *   3. 内置兜底表：模拟器自带的 Asobo 机型（未装第三方包时也能显示他机）。
 *
 * 匹配沿用 XConnect 的四级规则（REG → AIRLINE → TYPE → FALLBACK），
 * 只是把"变体"换成"容器标题 + 涂装"。
 */
#ifndef MCONNECT_CATALOG_H
#define MCONNECT_CATALOG_H

#include "mconnect.h"

/* AI 模型库来源。扫描时按包名标记，匹配时按用户选择优先使用。
 * 两套库都装了也不冲突：偏好库优先，未命中才回退其他来源，避免白机。 */
typedef enum {
    CAT_SRC_OTHER = 0,   /* 其它包（PMDG/Fenix 涂装等）/ 内置兜底 */
    CAT_SRC_FSLTL = 1,   /* fsltl-* 包 */
    CAT_SRC_AIG   = 2    /* aig-* / aigaim 包 */
} CatalogSource;

/* 模型库偏好（设置项 msfs_traffic_lib 与 --traffic-lib 共用） */
#define CAT_LIB_AUTO  0
#define CAT_LIB_FSLTL 1
#define CAT_LIB_AIG   2

/* 单条目：一个 (容器标题, 涂装) 组合，代表"能创建出来的一架具体飞机" */
typedef struct {
    char title[112];    /* 容器标题（AICreate 的第 1 个参数） */
    char livery[64];    /* 涂装名（2024 模块化机型用；legacy 为空） */
    char icao[8];       /* 机型 ICAO（icao_type_designator） */
    char airline[8];    /* 航司码（atc_airline / icao_airline） */
    char reg[16];       /* 绑定尾号（atc_id，空 = 通用） */
    unsigned char modular;   /* 1 = 需要走 _EX1 + livery */
    unsigned char source;    /* CatalogSource：来自哪套 AI 模型库 */
} CatalogEntry;

/* 匹配结果 */
typedef struct {
    int  found;
    int  level;              /* 1=REG 2=AIRLINE 3=TYPE 4=FALLBACK，0=未命中 */
    int  score;              /* 内部打分明细（越大越可信），日志与诊断用 */
    /* 请求了航司但本机没有任何该航司涂装 → 只能降级成同型通用/替代涂装。
     * 上层据此打一行明确日志（否则用户只会看到"给我画成别家航司"）。 */
    int  airline_missing;
    char title[112];
    char livery[64];
    unsigned char modular;
    unsigned char source;    /* CatalogSource：实际命中的模型库 */
} CatalogMatch;

/* 启动目录扫描（后台线程；非阻塞返回）。dir_override 为空则自动探测。 */
void catalog_start_scan(const char* dir_override);

/* 同上，但显式指定多个机型目录（客户端设置里 2020/2024 Community
 * 分开选择，经 --scan 透传）。dirs 为 NULL 或 n=0 时自动探测。
 * 目录列表会拷贝到静态缓冲，调用后即可释放。 */
void catalog_start_scan_dirs(const char* const* dirs, int n);

/* 运行时设置 AI 模型库偏好：CAT_LIB_AUTO / FSLTL / AIG。
 * 只影响"优先使用哪套库"，不会丢弃另一套的条目；偏好库无匹配时自动回退。
 * 网络线程可调用（内部原子变量 + 目录锁）。 */
void  catalog_set_lib(int lib);
int   catalog_lib(void);
const char* catalog_lib_name(int lib);
/* 条目来源名（FSLTL / AIG / OTHER），用于 AI 匹配日志。 */
const char* catalog_source_name(int source);

/* 扫描是否完成（未完成时匹配会退到内置兜底表）。 */
int  catalog_ready(void);

/* 条目数量（诊断用）。 */
int  catalog_count(void);

/* 指定来源（CAT_SRC_FSLTL/AIG/OTHER）的**可创建**条目数：
 * 0 = 该库还没有能拿去 AICreate 的标题（空标题占位/2020 下的模块化
 * 条目都不算）。初始加载门用：偏好库一条都没有时不创建 AI，避免
 * "先用别的库建出来、偏好库条目到达后又整架删除重建"的翻模 churn。 */
int  catalog_source_count(int source);

/* 目录内容版本号：任何条目新增/字段补全/模型库偏好变化都会推高。
 * 调用方（players.c 的模型变更检测）用它判断"上次的匹配结果是否仍然
 * 有效"，身份与版本都没变时直接复用，省掉对 1.2 万条目录的重复扫描。 */
unsigned long catalog_version(void);

/* 内置兜底表条目数。 */
int  catalog_builtin_count(void);

/* 四级匹配：为 (icao, airline, registration) 选一个可创建条目。
 * 找不到返回 level=0。线程安全。 */
void catalog_match(const char* icao, const char* airline, const char* reg,
                   CatalogMatch* out);

/* 带机型变体提示的匹配：family 来自对端 PI 的 CSL 包名（如 "7M8"/"B38M"），
 * 用来在同一 ICAO 的多个容器之间挑对变体（B38M 同时存在 737 MAX 8 /
 * MAX 200 / MAX 9 —— MAX200 包把 icao_type_designator 也写成 B38M）。 */
void catalog_match_ex(const char* icao, const char* airline, const char* reg,
                      const char* family, CatalogMatch* out);

/* 由本机 TITLE 反查 ICAO（机型识别用）。找不到返回 NULL。
 * 内部顺序：目录精确匹配 → 内置表 → title 关键词猜测（见下）。 */
const char* catalog_icao_for_title(const char* title);

/* title 关键词机型猜测（子串匹配，处理 FenixA320 这类连写涂装 title）。
 * 精确反查失败时的兜底，独立暴露便于测试与调用方分级打日志。 */
const char* catalog_icao_from_title_keywords(const char* title);

/* 非标准机型码 → 标准 ICAO（A350-900→A359 等）。查不到返回 NULL，
 * 调用者保留原值。上报服务器前必须过一遍。 */
const char* catalog_canonical_icao(const char* icao);

/* 机型串清洗：仅保留字母数字与 '-'，转大写，2~6 位（ICAO 机型代码格式）。 */
void catalog_sanitize_icao(const char* raw, char* out, int cap);

/* 2024：把 EnumerateSimObjectsAndLiveries 的结果并入目录（由派发回调调用）。 */
void catalog_add_enumerated(const char* title, const char* livery);

/* 把 SimConnect RequestSystemState("AircraftLoaded") 返回的**部分路径**
 * （如 `SimObjects\Airplanes\FNX_319_IAE_CCAB6236\aircraft.CFG`）解析成
 * 本机文件系统里的完整路径。catalog 扫描时记录了每个 aircraft.cfg 的完整
 * 路径，按末尾目录段 + 文件名做后缀匹配。找到返回 1，找不到返回 0。
 *
 * 用途：MConnect 晚于用户进飞行启动时收不到 AircraftLoaded 事件，只能靠
 * 1Hz 的 RequestSystemState 补问；那条回包只有部分路径，补全后作为注册号
 * 的 fallback 来源（权威来源仍是 SimVar LIVERY NAME）。 */
int catalog_resolve_cfg_path(const char* partial, char* out, int cap);

/* 让扫描线程退出（程序结束时调用，最多等待 timeout_ms）。 */
void catalog_stop(int timeout_ms);

/* 写诊断：把匹配到的前 N 条与统计写日志（排查"他机不显示"用）。 */
void catalog_dump_stats(void);

#endif /* MCONNECT_CATALOG_H */