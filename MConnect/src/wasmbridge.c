/* MConnect — WASM 桥：通过 ClientData 与模拟器内 WASM 模块通信，执行任意 RPN。
 * 见 wasmbridge.h 的协议说明与三条通道的分工。 */
#include "wasmbridge.h"
#include "sc.h"

#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

/* SimConnect 里有三套**互不相干**的 ID 命名空间，混用不会报错但会互相踩：
 *   - ClientDataID  ：MapClientDataNameToID 把"名字"绑到本地 ID
 *   - DefineID      ：AddToClientDataDefinition 描述区域里的字段布局
 *   - RequestID     ：RequestClientData/SetClientData 回包时带回来的标签
 * 下面按 1000/2000/3000 分段，避免再次撞车。 */

/* --- ClientData ID ---
 * 硬约束：**同一个本地 ID 不能改映射到另一个名字**（反过来也一样）。
 * 所以回退前缀（MobiFlight.*）必须换一段 ID，否则 MapClientDataNameToID
 * 会抛 DUPLICATE_ID / ILLEGAL_OPERATION，回退分支 100% 失败。 */
#define CD_ID_CMD      1000   /* <prefix>.Command（默认通道，仅用于注册） */
#define CD_ID_RESP     1001   /* <prefix>.Response */
#define CD_ID_MY_CMD   1010   /* mconnect.Command（注册后用自己的） */
#define CD_ID_MY_RESP  1011   /* mconnect.Response */
#define CD_ID_MY_LVARS 1012   /* mconnect.LVars */
#define CD_ID_FB_CMD   1500   /* 回退前缀的 Command */
#define CD_ID_FB_RESP  1501   /* 回退前缀的 Response */

/* --- 数据定义 ID ---
 * 硬约束：**每条通道必须独占一个 DefineID**。
 * AddToClientDataDefinition 的语义是"往这个定义里**追加**一项"，不是覆盖。
 * 两条通道共用一个 DefineID 就会变成 "2 项 × 1024 字节 = 2048 字节" 的定义，
 * 而区域只有 1024 字节 → SetClientData / RequestClientData 一律返回
 * INVALID_DATA_SIZE(19)，写入被整个丢弃、区域永远全 0。
 * 这个错误 hr 是 S_OK（只从 dispatch 里冒一条 EXCEPTION），极难发现：
 * 现象就是"模块收到了 CLIENT_DATA、内容是空串、永远不回 Finished"。 */
#define CD_DEF_CMD      2000   /* 默认 Command */
#define CD_DEF_RESP     2001   /* 默认 Response */
#define CD_DEF_FB_CMD   2020   /* 回退前缀 Command */
#define CD_DEF_FB_RESP  2021   /* 回退前缀 Response */
#define CD_DEF_MY_CMD   2010   /* mconnect.Command */
#define CD_DEF_MY_RESP  2011   /* mconnect.Response */
#define CD_DEF_MY_LVARS 2012   /* mconnect.LVars */

/* --- 请求 ID（回包时原样带回，用来区分是哪条订阅） --- */
#define CD_REQ_RESP    3000   /* 响应通道订阅 */
#define CD_REQ_PROBE   3001   /* 自检探针的一次性读取（不能与订阅同 ID） */
#define CD_REQ_LVARS   3002

/* --- SIMCONNECT_CLIENT_DATA_PERIOD（SimConnect.h:254）---
 *   0=NEVER  1=ONCE  2=VISUAL_FRAME  3=ON_SET  4=SECOND
 * 以前把 ON_SET 写成了 2 —— 那是"每一帧"，于是响应/命令区每秒被搬 60 次，
 * 日志里满屏 dispatch，还正好把"写入其实失败了、一直在读空串"这个事实
 * 掩盖掉了。 */
#define SC_PERIOD_NEVER     0
#define SC_PERIOD_ONCE      1
#define SC_PERIOD_ON_SET    3

/* 区大小必须与 WASM 侧逐字节一致：两侧都会 CreateClientData 同一个名字，
 * 尺寸不同的一方 Create 会失败（拿不到区域），随后订阅/写入全部落空。
 * 对应 wasm/xflysim-bridge/module.cpp 的 kMsgBytes / kVarsAreaBytes。 */
#define WASM_STR_LEN   1024   /* Command / Response 区字节数 */
#define WASM_LVARS_LEN 4096   /* LVars 区字节数 */
#define WASM_VAR_MAX   32     /* 本客户端最多同时监视 32 个变量 */
/* 只订阅前 32 个 float（128 字节）；区域本身是 4096，剩余部分不需要收回。 */
#define WASM_LVARS_DEF (WASM_VAR_MAX * 4)

/* CreateClientData 标志：必须用 DEFAULT(0)。
 * 头文件里 0x1 是 READ_ONLY —— "只允许创建者写入"。WASM 模块在模拟器启动时
 * 先建好这些区域，MConnect 再以 0x1 去 Create 就成了"非创建者只读"，
 * SetClientData 写命令必然失败（反之亦然）。这是桥一直连不上的原因之一。 */
#define WASM_CREATE_FLAG 0u

static WasmState g_state = WASM_STATE_OFF;
static char g_version[32];
static double g_register_at = 0.0;   /* 发出注册命令的时刻（超时判断） */
/* 注册后补问版本。start_registration 里的 Ping / Version.Get / Clients.Add
 * 是**同一帧连续三次** SetClientData，而命令区只有一格缓冲区：WASM 侧
 * 每帧只读到最后一个值，前两条被后一条覆盖（MobiFlight 模块同理）。
 * 三次里唯一必须送达的是 Clients.Add，所以注册能成、版本永远是空串。
 * 就绪后单独补问一次（队列空时才发，避免又和自己的命令互相覆盖）。 */
static double g_ver_at = 0.0;
static int g_ver_tries = 0;
/* 就绪后是否要重设模块的每帧读数上限（见 poll 里的说明）。 */
static int g_need_maxvars = 0;
/* 最近一次通道/注册失败的原因（--dump-wasm 直接打出来，省得用户翻日志） */
static char g_last_err[160];

/* 当前这一次尝试所用的默认通道 ID（主前缀 / 回退前缀各一套，
 * 见上面 ClientData ID 的硬约束）。send_cmd / 探针 / 收包解析都用它，
 * 保证"发到哪条通道"和"从哪条通道收"始终是同一组。 */
static DWORD g_id_cmd  = CD_ID_CMD;
static DWORD g_id_rsp  = CD_ID_RESP;
static DWORD g_def_cmd = CD_DEF_CMD;
static DWORD g_def_rsp = CD_DEF_RESP;

static void set_last_err(const char* step, const char* name, HRESULT hr) {
    snprintf(g_last_err, sizeof(g_last_err), "%s \"%s\" hr=0x%08lx", step,
             name ? name : "-", (unsigned long)hr);
}

/* 命令队列 */
static char g_cmdq[WASM_CMD_MAX][160];
static int g_cmd_head = 0;
static int g_cmd_count = 0;

/* 监视的变量：calculator 表达式 + 最近值 */
static char g_watch_expr[WASM_VAR_MAX][128];
static double g_watch_val[WASM_VAR_MAX];
static unsigned char g_watch_set[WASM_VAR_MAX];
static int g_watch_n = 0;
/* 注册映射：WASM 的 LVars 数组按 MF.SimVars.Add 的先后顺序返回，
 * g_reg_slot[i] 表示"返回数组第 i 项对应的槽位"。没有这层映射时，
 * 使用显式槽位（如 30/31）会错误地读到数组第 0/1 项。 */
static int g_reg_n = 0;
static int g_reg_slot[WASM_VAR_MAX];
static int g_need_resync = 0;
static double g_last_req_lvars = 0.0;

static void reset_reg_map(void) {
    int i;
    g_reg_n = 0;
    for (i = 0; i < WASM_VAR_MAX; i++) g_reg_slot[i] = -1;
}

/* ---------------- 工具 ---------------- */

/* 把字符串写进定长缓冲（去掉末尾 NUL/空格） */
static void copy_str(char* dst, int cap, const char* src, int srclen) {
    int n = 0;
    if (cap < 1) return;
    while (n < srclen && n < cap - 1 && src[n]) {
        dst[n] = src[n];
        n++;
    }
    dst[n] = '\0';
    while (n > 0 && dst[n - 1] == ' ') dst[--n] = '\0';
}

const char* wasmbridge_state_name(WasmState s) {
    switch (s) {
    case WASM_STATE_OFF:         return "off";
    case WASM_STATE_REGISTERING: return "registering";
    case WASM_STATE_READY:       return "ready";
    case WASM_STATE_FAILED:      return "failed";
    default:                     return "?";
    }
}

WasmState wasmbridge_state(void) { return g_state; }
int wasmbridge_version(char* out, int cap) {
    if (!out || cap < 1) return 0;
    snprintf(out, (size_t)cap, "%s", g_version);
    return g_version[0] ? 1 : 0;
}

/* ---------------- 通道建立 ---------------- */

/* 映射并创建一条 ClientData 通道，然后订阅。返回 1 成功。
 * area_size：区域字节数（必须与 WASM 侧一致）
 * def_size ：本端数据定义**字节数**（必须与 area_size 一致，且必须 > 11）
 * period   ：SC_PERIOD_NEVER（只写不订阅）/ SC_PERIOD_ON_SET（每次 Set 都推）
 *
 * 【def_size 千万不能传 SIMCONNECT_DATATYPE_*】
 * 那些枚举值都是 1..20 之间的小整数（STRING256 = 9），传进来就变成
 * "这个定义只有 9 个字节"，SimConnect 会把所有写入裁剪到 9 字节 ——
 * 命令被腰斩、响应被腰斩，而 hr 全是 S_OK，完全静默。
 * AddToClientDataDefinition 的第 5 参固定 SC_UNUSED，size 一律按字节解释。 */
static int setup_channel(const char* name, DWORD id, DWORD def_id, DWORD req_id,
                         DWORD area_size, DWORD def_size, DWORD period) {
    HRESULT hr;

    if (!g_sc.MapClientDataNameToID || !g_sc.CreateClientData) return 0;

    hr = g_sc.MapClientDataNameToID(g_sc_handle, name, id);
    if (FAILED(hr)) {
        xc_logf("wasm: MapClientDataNameToID(\"%s\") hr=0x%08lx", name,
                (unsigned long)hr);
        set_last_err("MapClientDataNameToID", name, hr);
        return 0;
    }
    hr = g_sc.CreateClientData(g_sc_handle, id, area_size, WASM_CREATE_FLAG);
    if (FAILED(hr)) {
        /* **不是错误**：区域通常已经由 WASM 模块在 module_init 里建好了。
         * 同一个名字只有第一个创建者能建成功，后建的一方必然拿到失败码；
         * 名字映射成功就说明两侧已经共享同一块区域，照常订阅/读写即可。
         * 之前把这里当致命错误直接 return，结果"模块先建 → 客户端建不了 →
         * 客户端放弃"，桥永远连不上。 */
        xc_logf("wasm: CreateClientData(\"%s\") hr=0x%08lx"
                "（区域已存在，按共享区继续）", name, (unsigned long)hr);
    }
    if (g_sc.AddToClientDataDefinition) {
        /* 先清空这个 DefineID 已有内容，再添加。
         * AddTo 是"追加一项"：重复初始化（回退前缀、重连）会把同一个定义
         * 越堆越大，最终和区域尺寸不符 → INVALID_DATA_SIZE，写入被静默丢弃。 */
        if (g_sc.ClearClientDataDefinition)
            g_sc.ClearClientDataDefinition(g_sc_handle, def_id);
        hr = g_sc.AddToClientDataDefinition(g_sc_handle, def_id, 0, def_size, 0.0f,
                                            SC_UNUSED);
        if (FAILED(hr)) {
            /* 同一进程内重复初始化（例如先试自研前缀再回退）会重复添加定义，
             * SimConnect 回失败但已有定义可用，不阻断流程。 */
            xc_logf("wasm: AddToClientDataDefinition(%lu) hr=0x%08lx（沿用已有定义）",
                    (unsigned long)def_id, (unsigned long)hr);
        }
    }
    if (g_sc.RequestClientData && period != SC_PERIOD_NEVER) {
        /* SimConnect_RequestClientData 是 9 个参数（SDK SimConnect.h:1083）：
         *   (handle, ClientDataID, RequestID, DefineID, Period, Flags,
         *    origin, interval, limit)   ← 没有 cbUnitSize
         * origin/interval/limit 必须是 0：origin 传 SC_UNUSED(0x7FFFFFFF)
         * 会被判为非法偏移直接 E_FAIL，通道根本没订阅上。 */
        hr = g_sc.RequestClientData(g_sc_handle, id, req_id, def_id, period,
                                    0, 0, 0, 0);
        if (FAILED(hr)) {
            xc_logf("wasm: RequestClientData(%lu) hr=0x%08lx",
                    (unsigned long)id, (unsigned long)hr);
            set_last_err("RequestClientData", name, hr);
            return 0;
        }
    }
    xc_logf("wasm: channel \"%s\" ready (id=%lu area=%lu def=%lu period=%lu)",
            name, (unsigned long)id, (unsigned long)area_size,
            (unsigned long)def_size, (unsigned long)period);
    return 1;
}

/* 注册自己的独立通道（避免与 MobiFlight Connector 抢默认通道）。
 * 注意每条通道的 DefineID 都不同 —— 一张定义描述一块区域的布局，
 * 共用就会互相追加成错误尺寸。 */
static int register_own_channels(void) {
    int ok = 1;
    ok &= setup_channel(WASM_CLIENT_NAME ".Command", CD_ID_MY_CMD,
                        CD_DEF_MY_CMD, 0, WASM_STR_LEN,
                        WASM_STR_LEN, SC_PERIOD_NEVER /* 只写不订阅 */);
    ok &= setup_channel(WASM_CLIENT_NAME ".Response", CD_ID_MY_RESP,
                        CD_DEF_MY_RESP, CD_REQ_RESP, WASM_STR_LEN,
                        WASM_STR_LEN, SC_PERIOD_ON_SET);
    ok &= setup_channel(WASM_CLIENT_NAME ".LVars", CD_ID_MY_LVARS,
                        CD_DEF_MY_LVARS, CD_REQ_LVARS, WASM_LVARS_LEN,
                        WASM_LVARS_DEF, SC_PERIOD_ON_SET);
    return ok;
}

/* 往命令通道写一条字符串命令。 */
static int send_cmd(const char* cmd) {
    char buf[WASM_STR_LEN];
    DWORD id, def;
    HRESULT hr;

    if (!g_sc.SetClientData || !g_sc_handle) return 0;
    memset(buf, 0, sizeof(buf));
    snprintf(buf, sizeof(buf) - 1, "%s", cmd);

    /* 注册阶段走默认通道（自己的还没建好）；就绪后走自己的。
     * 区 ID 与定义 ID 必须成对切换，否则是往 A 区写 B 区的定义。 */
    if (g_state == WASM_STATE_READY) {
        id = CD_ID_MY_CMD;
        def = CD_DEF_MY_CMD;
    } else {
        id = g_id_cmd;
        def = g_def_cmd;
    }
    hr = g_sc.SetClientData(g_sc_handle, id, def, 0, 0,
                            (DWORD)sizeof(buf), buf);
    if (FAILED(hr)) {
        xc_logf("wasm: send \"%s\" failed id=%lu def=%lu hr=0x%08lx", cmd,
                (unsigned long)id, (unsigned long)def, (unsigned long)hr);
        set_last_err("SetClientData(命令区不可写?)", cmd, hr);
        return 0;
    }
    return 1;
}

/* ---------------- 生命周期 ---------------- */

/* 默认通道前缀。自研桥用自己的前缀，避免与 MobiFlight 模块抢
 * "MobiFlight.Command/Response/LVars" 这三块共享区（两者同时装在
 * Community 时会互相 Create 失败）。只装了 MobiFlight 的机器走回退。 */
#define WASM_PREFIX_PRIMARY  "XFlySimBridge"
#define WASM_PREFIX_FALLBACK "MobiFlight"

static const char* g_prefix = WASM_PREFIX_PRIMARY;

const char* wasmbridge_prefix(void) { return g_prefix; }

/* 建立一对默认通道（Command 只写、Response 订阅）。
 * 主前缀与回退前缀必须用**不同的本地 ID**：同一个 ClientDataID 不允许改映射
 * 到另一个名字，否则回退时 MapClientDataNameToID 直接失败（DUPLICATE_ID /
 * ILLEGAL_OPERATION），旧版就是这样让回退分支在结构上不可能成功。 */
static int open_default_channels(const char* prefix) {
    char cmd[64], rsp[64];
    int fallback = (strcmp(prefix, WASM_PREFIX_FALLBACK) == 0);

    g_id_cmd  = fallback ? CD_ID_FB_CMD  : CD_ID_CMD;
    g_id_rsp  = fallback ? CD_ID_FB_RESP : CD_ID_RESP;
    g_def_cmd = fallback ? CD_DEF_FB_CMD  : CD_DEF_CMD;
    g_def_rsp = fallback ? CD_DEF_FB_RESP : CD_DEF_RESP;

    snprintf(cmd, sizeof(cmd), "%s.Command", prefix);
    snprintf(rsp, sizeof(rsp), "%s.Response", prefix);
    if (!setup_channel(cmd, g_id_cmd, g_def_cmd, 0,
                       WASM_STR_LEN, WASM_STR_LEN, SC_PERIOD_NEVER)) {
        xc_logf("wasm: 默认 Command 通道 \"%s\" 建立失败", cmd);
        return 0;
    }
    if (!setup_channel(rsp, g_id_rsp, g_def_rsp, CD_REQ_RESP,
                       WASM_STR_LEN, WASM_STR_LEN, SC_PERIOD_ON_SET)) {
        xc_logf("wasm: 默认 Response 通道 \"%s\" 建立失败", rsp);
        return 0;
    }
    return 1;
}

/* 一次性读取 Response 区当前内容（PERIOD_ONCE=1）。
 * 自研桥模块启动成功会先写一行 "XFYSIM-BOOT ok ver=..."。读到它就能确定
 * "模块确实被模拟器加载、module_init 跑到 register_client 之后"；读不到
 * 则说明模块根本没实例化（导入签名不匹配 / 包未加载 / 模拟器没重启），
 * 这是区分"没装"与"装了没跑"的唯一直接证据。失败不影响正常流程。
 * 必须用**独立的 RequestID**：拿已经 ON_SET 订阅过的 RequestID 再发 ONCE，
 * SimConnect 会判 ILLEGAL_OPERATION / ALREADY_SUBSCRIBED 而不返回数据。 */
static void probe_module_boot(const char* prefix) {
    char rsp[64];
    HRESULT hr;
    if (!g_sc.RequestClientData) return;
    snprintf(rsp, sizeof(rsp), "%s.Response", prefix);
    hr = g_sc.RequestClientData(g_sc_handle, g_id_rsp, CD_REQ_PROBE,
                                g_def_rsp, SC_PERIOD_ONCE, 0, 0, 0, 0);
    if (FAILED(hr)) {
        xc_logf("wasm: 读取 \"%s\" 自检探针失败（不影响注册）", rsp);
    }
}

/* 发探活 + 注册三连（新客户端第一条命令有时被忽略，先 Ping）。 */
static void start_registration(double now) {
    g_state = WASM_STATE_REGISTERING;
    g_register_at = now;
    g_last_err[0] = '\0';
    send_cmd("MF.Ping");
    send_cmd("MF.Version.Get");
    send_cmd("MF.Clients.Add." WASM_CLIENT_NAME);
}

int wasmbridge_init(void) {
    reset_reg_map();
    g_need_resync = 0;
    g_need_maxvars = 0;
    g_last_err[0] = '\0';
    g_prefix = WASM_PREFIX_PRIMARY;
    if (!g_sc_handle) return -1;
    if (!g_sc.SetClientData || !g_sc.CreateClientData) {
        xc_logf("wasm: SimConnect 不支持 ClientData，桥接不可用");
        g_state = WASM_STATE_OFF;
        return -1;
    }

    /* 先建默认通道（用于发注册命令），再请求独立通道 */
    if (!open_default_channels(g_prefix)) {
        xc_logf("wasm: 默认通道建立失败（WASM 模块未安装？）");
        g_state = WASM_STATE_FAILED;
        return -1;
    }
    if (!register_own_channels()) {
        xc_logf("wasm: 独立通道建立失败，将复用过默认通道");
        /* 降级：继续用默认通道 */
    }

    probe_module_boot(g_prefix);
    start_registration(xc_now_sec());

    xc_logf("wasm: 已在 \"%s.*\" 上请求注册为 \"%s\"", g_prefix,
            WASM_CLIENT_NAME);
    return 0;
}

void wasmbridge_shutdown(void) {
    /* 【不要在这里发 MF.Config.MAX_VARS_PER_FRAME.Set.0】
     * 那是模块的**全局**设置，不是本客户端的私有开关：设 0 会让此后所有
     * 客户端（包括同时装着的 MobiFlight Connector）都读不到变量，而且
     * 模块只在模拟器重启时才恢复默认值 —— 一次 --dump-wasm 就能把后续
     * 每次运行都毒化。收工的正确做法是什么都不设，只放弃自己的通道。 */
    g_state = WASM_STATE_OFF;
    g_cmd_count = 0;
    g_need_resync = 0;
    g_need_maxvars = 0;
    reset_reg_map();
    /* 版本缓存必须随通道一起清掉：换机/重启模拟器后旧版本号会一直留着，
     * 日志里就成了"桥 failed 却报着上次的版本"，比不给还误导。 */
    g_version[0] = '\0';
    g_ver_at = 0.0;
    g_ver_tries = 0;
}

/* ---------------- RPN 执行 ---------------- */

int wasmbridge_exec_rpn(const char* rpn) {
    int dropped = 0;
    if (!rpn || !rpn[0]) return -1;
    if (g_state != WASM_STATE_READY) return -1;   /* 未就绪，调用方应回退 */

    /* MobiFlight 的命令格式是 `MF.SimVars.Set.<RPN>`，RPN 直接跟在点后
     * （注意：不是括号；不同版本文档写法略有差异，实测点号后接原文有效）。 */
    if (g_cmd_count >= WASM_CMD_MAX) {
        g_cmd_head = (g_cmd_head + 1) % WASM_CMD_MAX;   /* 丢最旧 */
        g_cmd_count--;
        dropped = 1;
    }
    {
        int slot = g_cmd_head;
        snprintf(g_cmdq[slot], sizeof(g_cmdq[slot]), "MF.SimVars.Set.%s", rpn);
        g_cmd_head = (g_cmd_head + 1) % WASM_CMD_MAX;
        g_cmd_count++;
    }
    if (dropped) xc_logf("wasm: 命令队列满，丢弃最旧");
    return 0;
}

int wasmbridge_watch(const char* calculator, int slot) {
    if (!calculator || !calculator[0]) return -1;
    if (slot < 0) slot = g_watch_n;
    if (slot >= WASM_VAR_MAX) return -1;

    snprintf(g_watch_expr[slot], sizeof(g_watch_expr[slot]), "%s", calculator);
    g_watch_set[slot] = 0;
    if (g_watch_n <= slot) g_watch_n = slot + 1;

    if (g_state != WASM_STATE_READY) return -1;
    /* WASM 的 SimVars 列表只能追加、不能原地替换表达式。表达式变化后旧注册项
     * 仍会占住返回数组前面的位置，因此统一标记 resync：由 poll 先 Clear，
     * 再按槽位顺序重新 Add，并建立 返回下标→槽位 的映射。 */
    g_need_resync = 1;
    return 0;
}

int wasmbridge_get_value(int slot, double* out) {
    if (slot < 0 || slot >= WASM_VAR_MAX || !g_watch_set[slot]) return 0;
    if (out) *out = g_watch_val[slot];
    return 1;
}

/* ---------------- 主循环 ---------------- */

void wasmbridge_poll(double now) {
    if (g_state == WASM_STATE_OFF) return;

    /* 注册超时：5 秒没等到 Finished 就换前缀再试一次
     * （自研桥未装、只装了 MobiFlight 模块的机器走回退），两个前缀都不行
     * 才判失败。 */
    if (g_state == WASM_STATE_REGISTERING && now - g_register_at > 5.0) {
        xc_logf("wasm: \"%s.*\" 注册超时（%.1fs）", g_prefix,
                now - g_register_at);
        if (g_prefix == WASM_PREFIX_PRIMARY) {
            xc_logf("wasm: 回退到 \"%s.*\" 再试（MobiFlight WASM Module）",
                    WASM_PREFIX_FALLBACK);
            if (open_default_channels(WASM_PREFIX_FALLBACK)) {
                g_prefix = WASM_PREFIX_FALLBACK;
                start_registration(now);
                return;
            }
            xc_logf("wasm: 回退通道建立失败");
        }
        snprintf(g_last_err, sizeof(g_last_err),
                 "注册超时：\"%s.*\" 上 %0.1fs 内没等到 MF.Clients.Add 的"
                 " Finished 回包（WASM 模块未加载/未响应）", g_prefix,
                 now - g_register_at);
        g_state = WASM_STATE_FAILED;
        return;
    }

    /* 恢复每帧读数上限。MAX_VARS_PER_FRAME 是**模块全局**设置，跨客户端、
     * 跨进程存活：早期 shutdown 会把它设成 0，于是下一次运行（哪怕只是
     * 再跑一遍 --dump-wasm）里模块 read_vars() 直接 n=0、LVars 区永远是
     * 上一次的内容 —— 现象是"命令都收到了、监视变量也 Add 了，就是读不到值"。
     * 每次就绪都显式设回来（MobiFlight Connector 也用同一个全局值）。 */
    if (g_state == WASM_STATE_READY && g_need_maxvars &&
        g_cmd_count + 1 <= WASM_CMD_MAX) {
        g_need_maxvars = 0;
        snprintf(g_cmdq[g_cmd_head], sizeof(g_cmdq[g_cmd_head]),
                 "MF.Config.MAX_VARS_PER_FRAME.Set.%d", WASM_VAR_MAX);
        g_cmd_head = (g_cmd_head + 1) % WASM_CMD_MAX;
        g_cmd_count++;
    }

    /* 表达式变化 / 注册完成：Clear 后按槽位顺序重新注册所有 watch。
     * WASM 只按 Add 顺序返回数组，用 g_reg_slot 建立 返回下标→槽位 映射，
     * 修复显式槽位（如 30/31）与数组第 0/1 项错位的问题。 */
    if (g_state == WASM_STATE_READY && g_need_resync) {
        int i, need = 1;   /* Clear 本身占一条 */
        for (i = 0; i < g_watch_n; i++)
            if (g_watch_expr[i][0]) need++;
        /* 队列放不下"Clear + 全部 Add"就本帧跳过，等发送循环排空后重试：
         * 否则 Clear 成功但部分 Add 被丢，返回数组与槽位映射会错乱。 */
        if (g_cmd_count + need <= WASM_CMD_MAX) {
            g_need_resync = 0;
            reset_reg_map();
            snprintf(g_cmdq[g_cmd_head], sizeof(g_cmdq[g_cmd_head]),
                     "%s", "MF.SimVars.Clear");
            g_cmd_head = (g_cmd_head + 1) % WASM_CMD_MAX;
            g_cmd_count++;
            for (i = 0; i < g_watch_n; i++) {
                if (!g_watch_expr[i][0]) continue;
                snprintf(g_cmdq[g_cmd_head], sizeof(g_cmdq[g_cmd_head]),
                         "MF.SimVars.Add.%s", g_watch_expr[i]);
                g_cmd_head = (g_cmd_head + 1) % WASM_CMD_MAX;
                g_cmd_count++;
                if (g_reg_n < WASM_VAR_MAX) g_reg_slot[g_reg_n++] = i;
            }
            xc_logf("wasm: resync %d watch var(s)", g_reg_n);
        }
    }

    /* 命令区是**一格** 1024 字节的字符串缓冲区，不是队列：同一帧写两次，
     * WASM 侧只会读到后一个值（ON_SET 通知会合并），前一条静默丢失。
     * 所以每次 poll 只发一条 —— poll 由主循环按 10~25ms 调用，
     * 仍然有 40~100 条/秒的吞吐，远高于实际写入需求（应答机模式、频率）。
     * 早期一次发 8 条时，"写 LVar 之后紧接着注册监视变量"这种组合必然丢一半。 */
    if (g_cmd_count > 0) {
        int tail = (g_cmd_head - g_cmd_count + WASM_CMD_MAX) % WASM_CMD_MAX;
        if (send_cmd(g_cmdq[tail])) g_cmd_count--;
    }

    /* 就绪后补问版本（只在命令队列空时发，见 g_ver_at 的注释）。 */
    if (g_state == WASM_STATE_READY && !g_version[0] && g_cmd_count == 0 &&
        g_ver_tries < 3 && now - g_ver_at > 0.8) {
        g_ver_tries++;
        g_ver_at = now;
        if (send_cmd("MF.Version.Get"))
            xc_logf("wasm: 补问模块版本（第 %d 次）", g_ver_tries);
    }
}

/* ---------------- 接收解析 ---------------- */

/* SIMCONNECT_RECV_CLIENT_DATA 与 SIMOBJECT_DATA 结构相同（dwData 起是载荷）
 *
 * 字段顺序必须是 SimConnect.h 里的原样：
 *   dwSize/dwVersion/dwID + dwRequestID/dwObjectID/dwDefineID/dwFlags/
 *   dwentrynumber/dwoutof/dwDefineCount + dwData
 * 早期版本漏了 dwObjectID，导致 dwDefineID 及其后所有字段整体前移 4 字节：
 * dwDefineID 实际读到的是 dwObjectID(=0)，永远匹配不上本端的定义 ID，
 * 响应和 LVars 全被丢弃 —— 表现就是"注册超时 → WASM 桥 failed"。
 * 直接复用 sc.h 里已经写对的结构，避免再次跑偏。 */
typedef SC_RECV_SIMOBJECT_DATA TestClientDataHdr;

/* 处理响应字符串（来自 XXX.Response 通道） */
static void handle_response(const char* s) {
    if (!s || !s[0]) return;

    /* 模块自检探针（module_init 里写入的，由 probe_module_boot 一次性读到） */
    if (strncmp(s, "XFYSIM-BOOT", 11) == 0) {
        xc_logf("wasm: 模块自检 \"%s\" → WASM 模块已加载并跑过 module_init", s);
        return;
    }
    /* 心跳（模块在还没有真实客户端注册时周期写入）：证明"模块活着、区域可写"，
     * 与"模块根本没跑"区分开。注册失败时这条是唯一能自证的信息。 */
    if (strncmp(s, "XFYSIM-HB", 9) == 0) {
        xc_logf("wasm: 模块心跳 \"%s\"（模块在运行，但注册回包没到）", s);
        return;
    }
    if (strncmp(s, "MF.Version.", 11) == 0) {
        copy_str(g_version, sizeof(g_version), s + 11, (int)strlen(s) - 11);
        xc_logf("wasm: WASM 模块版本 %s", g_version);
        return;
    }
    if (strstr(s, ".Finished") != NULL) {
        /* MF.Clients.Add.mconnect.Finished → 独立通道可用 */
        if (g_state != WASM_STATE_READY) {
            g_state = WASM_STATE_READY;
            xc_logf("wasm: 注册完成，独立通道就绪（state=ready）");
            /* 之前因未就绪而未注册的 watch 由 poll 统一 Clear + 重新 Add */
            g_need_resync = 1;
            /* 同时把每帧读数上限设回来（上一次 shutdown 可能把它清零了） */
            g_need_maxvars = 1;
        }
        return;
    }
    if (strncmp(s, "MF.Pong", 7) == 0) return;
    if (strncmp(s, "MF.LVars.List.Start", 19) == 0) return;
    if (strncmp(s, "MF.LVars.List.End", 17) == 0) return;
    if (strstr(s, "ERROR") || strstr(s, "Error")) {
        xc_logf("wasm: 响应含错误：%s", s);
    }
}

void wasmbridge_on_client_data(const void* pkt, DWORD cbData) {
    const TestClientDataHdr* d = (const TestClientDataHdr*)pkt;
    DWORD hdr = (DWORD)offsetof(TestClientDataHdr, dwData);
    if (!d || cbData < hdr) return;

    /* 响应通道：字符串。定义 ID 有三套（主前缀 / 回退前缀 / 自有通道），
     * 请求 ID 用来区分"ON_SET 订阅回包"与"自检探针的一次性读取"。 */
    if ((d->dwRequestID == CD_REQ_RESP || d->dwRequestID == CD_REQ_PROBE) &&
        (d->dwDefineID == CD_DEF_RESP || d->dwDefineID == CD_DEF_FB_RESP ||
         d->dwDefineID == CD_DEF_MY_RESP)) {
        handle_response((const char*)&d->dwData);
        return;
    }

    /* LVars 通道：float 数组，按 watch 顺序排列 */
    if (d->dwDefineID == CD_DEF_MY_LVARS && d->dwRequestID == CD_REQ_LVARS) {
        DWORD n = (cbData - hdr) / sizeof(float);
        const float* v = (const float*)&d->dwData;
        DWORD i;
        if (n > (DWORD)g_reg_n) n = (DWORD)g_reg_n;
        for (i = 0; i < n; i++) {
            int slot = g_reg_slot[i];
            if (slot < 0 || slot >= WASM_VAR_MAX) continue;
            g_watch_val[slot] = (double)v[i];
            g_watch_set[slot] = 1;
        }
        return;
    }
}

/* 模块日志里值得直接看的行：收到的命令、异常、启动失败点（hr≠0）。
 * 之前只打印"末尾 12 行"，而 dispatch 采样行会以每秒几十条的速度把真正的
 * recv/错误行全冲掉 —— 定位时最需要的那几行永远看不到。 */
static int wasm_log_is_key(const char* s) {
    const char* hr;
    if (!s[0]) return 0;
    if (strncmp(s, "recv[", 5) == 0) return 1;
    if (strncmp(s, "send", 4) == 0) return 1;
    if (strncmp(s, "EXCEPTION", 9) == 0) return 1;
    if (strncmp(s, "boot", 4) == 0) return 1;
    if (strncmp(s, "module_init", 11) == 0) return 1;
    if (strstr(s, "失败") || strstr(s, "缺")) return 1;
    hr = strstr(s, "hr=");
    if (hr) {
        hr += 3;
        /* hr=0 / hr=0 之后就是行尾 → 成功；其余（0x8000xxxx、非 0 数字）→ 关注 */
        if (*hr != '0' || (hr[1] != '\0' && hr[1] != ' ' && hr[1] != '\r'))
            return 1;
    }
    return 0;
}

void wasmbridge_dump_module_log(void) {
    /* 模块日志落点随安装方式变化，两条根路径都要试：
     *   MS Store（2020/2024）  %LOCALAPPDATA%\Packages\<包>\LocalState\packages\<模块>\…
     *   Steam / 非打包（2024） %APPDATA%\Microsoft Flight Simulator 2024\WASM\MSFS2020\<模块>\…
     * 2026-11-30 实测：2024（Steam 侧）的日志就在 APPDATA 那条，且子目录名是
     * **MSFS2020**（2024 仍在跑 2020 那套 WASI host）。旧实现只查 LOCALAPPDATA，
     * 于是 2024 一失败就"一个字都打不出来"，看起来像模块没加载。
     *
     * 多处都有日志时按修改时间取**最新**那份：2020 和 2024 的日志会同时存在，
     * 取错就会拿另一个模拟器的日志去解释这次的失败。 */
    static const char* kTpl[] = {
        "%s\\Packages\\Microsoft.FlightSimulator_8wekyb3d8bbwe\\LocalState\\packages"
        "\\xflysim-bridge\\work\\xflysim-bridge.log",
        "%s\\Packages\\Microsoft.FlightSimulator_8wekyb3d8bbwe\\LocalState\\packages"
        "\\xflysim-bridge\\xflysim-bridge.log",
        "%s\\Packages\\Microsoft.Limitless_8wekyb3d8bbwe\\LocalState\\packages"
        "\\xflysim-bridge\\work\\xflysim-bridge.log",
        "%s\\Packages\\Microsoft.Limitless_8wekyb3d8bbwe\\LocalState\\packages"
        "\\xflysim-bridge\\xflysim-bridge.log",
        "%s\\Microsoft Flight Simulator 2024\\WASM\\MSFS2020\\xflysim-bridge\\work"
        "\\xflysim-bridge.log",
        "%s\\Microsoft Flight Simulator 2024\\WASM\\MSFS2024\\xflysim-bridge\\work"
        "\\xflysim-bridge.log",
        "%s\\Microsoft Flight Simulator\\WASM\\MSFS2020\\xflysim-bridge\\work"
        "\\xflysim-bridge.log",
    };
    const char* roots[2];
    char best[MAX_PATH];
    char path[MAX_PATH];
    char line[512];
    int ri, ti, total = 0, shown = 0;
    FILE* f = NULL;
    WIN32_FILE_ATTRIBUTE_DATA best_attr;
    int have_best = 0;

    roots[0] = getenv("LOCALAPPDATA");
    roots[1] = getenv("APPDATA");
    best[0] = '\0';
    memset(&best_attr, 0, sizeof(best_attr));

    for (ri = 0; ri < 2; ri++) {
        if (!roots[ri]) continue;
        for (ti = 0; ti < (int)(sizeof(kTpl) / sizeof(kTpl[0])); ti++) {
            WIN32_FILE_ATTRIBUTE_DATA a;
            char cand[MAX_PATH];
            snprintf(cand, sizeof(cand), kTpl[ti], roots[ri]);
            if (!GetFileAttributesExA(cand, GetFileExInfoStandard, &a)) continue;
            if (have_best &&
                CompareFileTime(&a.ftLastWriteTime, &best_attr.ftLastWriteTime) <= 0)
                continue;
            snprintf(best, sizeof(best), "%s", cand);
            best_attr = a;
            have_best = 1;
        }
    }
    if (!have_best) return;
    f = fopen(best, "rb");
    if (!f) return;
    snprintf(path, sizeof(path), "%s", best);

    while (fgets(line, sizeof(line), f)) total++;
    fclose(f);

    xc_logf("wasm: 模块日志 %s（共 %d 行）", path, total);
    xc_infof("  --- wasm/xflysim-bridge.log ---");

    /* ① 头 20 行：module_init / SC_Open / 订阅 / 注册区域 */
    f = fopen(path, "rb");
    if (f) {
        int i = 0;
        while (i < 20 && fgets(line, sizeof(line), f)) {
            size_t len = strlen(line);
            while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                line[--len] = '\0';
            xc_infof("  %s", line);
            shown++;
            i++;
        }
        fclose(f);
        if (total > 20) xc_infof("  ...（dispatch 采样行省略）...");
    }

    /* ② 关键行：recv / 异常 / hr≠0 / 启动失败 */
    f = fopen(path, "rb");
    if (f) {
        int key = 0;
        while (fgets(line, sizeof(line), f)) {
            size_t len = strlen(line);
            while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                line[--len] = '\0';
            if (!wasm_log_is_key(line)) continue;
            if (key >= 30) { xc_infof("  ...（更多关键行省略）..."); break; }
            xc_infof("  [关键] %s", line);
            key++;
            shown++;
        }
        fclose(f);
    }

    /* ③ 尾 3 行：模块最后一次活动 */
    if (total > 3) {
        f = fopen(path, "rb");
        if (f) {
            char t[3][512];
            int n = 0;
            memset(t, 0, sizeof(t));
            while (fgets(line, sizeof(line), f)) {
                size_t len = strlen(line);
                while (len && (line[len - 1] == '\n' || line[len - 1] == '\r'))
                    line[--len] = '\0';
                snprintf(t[n % 3], sizeof(t[0]), "%s", line);
                n++;
            }
            fclose(f);
            xc_infof("  ...（末尾）...");
            {
                int i;
                for (i = 0; i < 3; i++)
                    xc_infof("  %s", t[(n + i) % 3]);
            }
        }
    }
    xc_infof("  --- 日志结束（共显示 %d 行）---", shown);
}

const char* wasmbridge_last_error(void) { return g_last_err; }

void wasmbridge_dump(void) {
    xc_logf("wasm: state=%s version=\"%s\" watching=%d",
            wasmbridge_state_name(g_state), g_version, g_watch_n);
    if (g_last_err[0]) xc_logf("wasm: 最后错误: %s", g_last_err);
    {
        int i;
        for (i = 0; i < g_watch_n; i++) {
            if (!g_watch_expr[i][0]) continue;
            xc_logf("  watch[%d] %-40s = %.4f%s", i, g_watch_expr[i],
                    g_watch_val[i], g_watch_set[i] ? "" : " (no value)");
        }
    }
}