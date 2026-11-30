/*
 * xflysim-bridge —— 自研 MSFS WASM 桥（ClientData 协议，全系列 2020 + 2024）
 *
 * 为什么从 CommBus 改成 ClientData（2026-11-29）
 * ------------------------------------------------
 * 早期版本用 MSFS 2024 的 CommBus（fsCommBusRegister/Call）。但 CommBus 是
 * 2024 专属：2020 模拟器与其 SimConnect.dll 里完全没有 CommBus 相关导出
 * （实测 2020 本体 91 导出、SDK 80/91 导出，0 个 CommBus）。要做到
 * "MSFS 全系列用同一个自研桥"，只能走 ClientData —— 这是 MobiFlight 已证实
 * 在 2020 与 2024 的 WASM host 上都可用的通道（其 WASM 导入 env.SimConnect_*
 * 全套函数，包括 CreateClientData / SetClientData / RequestClientData）。
 *
 * 因此本模块兼容 MobiFlight 的 MF.* 文本协议：MConnect/src/wasmbridge.c
 * 本来就是这套协议的客户端，一行都不用改；RPN 由 WASM 侧
 * ExecCalc() 执行，无需在 WASM 里实现 RPN 解析器。
 *
 * 通道（三条，名字固定；客户端 MF.Clients.Add.<name> 后建同名独立通道）
 *   <client>.Command   客户端 -> WASM  写字符串命令
 *   <client>.Response  WASM -> 客户端  写字符串响应
 *   <client>.LVars     WASM -> 客户端  float 数组（按 MF.SimVars.Add 顺序）
 *
 * 实现的命令（MConnect 实际用到的子集）
 *   MF.Ping                          -> MF.Pong
 *   MF.Version.Get                   -> MF.Version.<ver>
 *   MF.Clients.Add.<name>            -> 建独立通道，回 <name> 的 Finished
 *   MF.SimVars.Set.<RPN>             -> ExecCalc(RPN)
 *   MF.SimVars.Add.<calculator>      -> 注册一个监视变量，返回其偏移
 *   MF.SimVars.Clear                 -> 清空已注册变量
 *   MF.Config.MAX_VARS_PER_FRAME.Set.N -> 每帧最多读 N 个变量
 *
 * SimConnect API 以 env 导入声明（2024 SDK 的 WASM include 不含 SimConnect.h，
 * 但 WASM host 在两侧都提供这些导入；签名与 2020 SDK 的 wasm32 版一致，
 * HANDLE/DWORD 在 wasm32 里均为 32 位 int）。
 */

#include <cstdarg>
#include <cstddef>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "MSFS/MSFS.h"

/* ---------------- SimConnect env 导入 ----------------
 *
 * 【HANDLE 必须是 i64，不能是 i32】—— 这是 2026-11-29 定位到的致命坑：
 * MSFS 的 WASM host 按 **自身的原生 x64 签名** 提供这些 env 导入，
 * HANDLE 在 wasm 侧被声明成 i64（见任何已知可用的模块，MobiFlight 的
 * MobiFlightWasmModule.wasm 与 FSUIPC7_WASM.wasm 全是 `(i64, i32, ...)`；
 * 只有 SimConnect_Open 的首参是"指向 64 位句柄的指针"= i32，第 5 参
 * hEventHandle 才是 i64）。
 *
 * 若按 i32 声明，import 的**类型**与宿主提供的函数类型不一致，模块在
 * 实例化阶段就绑定失败：模拟器照样把 wasm AOT 编成 DLL（所以
 * LocalState\packages\<包>\*.dll 有产物），但 module_init 永远不执行、
 * 也不会有任何日志 —— 现象就是"桥永远 failed、连 MobiFlight 都超时"。
 *
 * 校验方式见 tests/test_wasm_bridge_contract.py：直接解析 wasm 导入表，
 * 断言所有 SimConnect_* 的句柄参数都是 i64。 */
typedef long long ScHandle;

/* Asobo 版的 wasi-libc 里有一条**自定义** WASI 扩展 __wasi_commit_pages
 * （wasi-sysroot/include/wasi/api.h:2277），Asobo 的 sbrk/malloc 会调用它。
 * 一旦用到 stdio 的文件缓冲就会把它变成一条 import；MSFS 的 WASM 宿主是否
 * 导出它没有保证（比对过能在 2020 里跑的 MobiFlight 模块，它的导入表里
 * **没有**这一项），缺失就等于模块实例化失败、整条桥静默失效。
 *
 * 不能直接定义 __wasi_commit_pages（与 api.h 的 import 声明冲突），
 * 改定义 libc.a 真正引用的那个导入桩符号（实测 libc.a 里是
 * "__imported_wasi_snapshot_preview1_commit_pages"），把它吃掉即可：
 * 我们只依赖 memory.grow，commit 只是宿主侧的物理页提示，返回成功就行。 */
extern "C" unsigned int
__imported_wasi_snapshot_preview1_commit_pages(unsigned long from,
                                               unsigned long to) {
    (void)from;
    (void)to;
    return 0;
}

extern "C" {
/* Panels API：MobiFlight 的 wasm 直接把它作为 env 导入（import 表里可见，
 * 且不含 PANELSentry 符号）——这里照做，不依赖 gauges.h 的 ImportTable 宏。
 * 签名：ExecCalc(code, *double, *int, **char) -> int */
__attribute__((import_module("env"), import_name("execute_calculator_code")))
int ExecCalc(const char* code, double* fvalue, int* ivalue, char** svalue);

/* stack protector 兜底：MSFS 的 WASM host 不导出 __stack_chk_guard /
 * __stack_chk_fail（比对 MobiFlight 模块的 270 项 env 导入，里面没有），
 * 一旦被当作 import，模块实例化就失败、桥永远连不上。编译时用 /GS- 关掉
 * 检查；这里再给出本地定义，确保即便有库代码引用也不会变成 import。 */
unsigned long __stack_chk_guard = 0x9E3779B9u;
void __stack_chk_fail(void) { for (;;) { } }

__attribute__((import_module("env"), import_name("SimConnect_Open")))
int SC_Open(ScHandle* ph, const char* name, int hwnd, int user_event,
            ScHandle event_handle, int config_index);
__attribute__((import_module("env"), import_name("SimConnect_Close")))
int SC_Close(ScHandle h);
__attribute__((import_module("env"), import_name("SimConnect_CallDispatch")))
int SC_CallDispatch(ScHandle h, void* callback, void* ctx);
__attribute__((import_module("env"), import_name("SimConnect_SubscribeToSystemEvent")))
int SC_SubscribeSystemEvent(ScHandle h, int event_id, const char* event_name);
__attribute__((import_module("env"), import_name("SimConnect_MapClientDataNameToID")))
int SC_MapName(ScHandle h, const char* name, int id);
__attribute__((import_module("env"), import_name("SimConnect_CreateClientData")))
int SC_CreateData(ScHandle h, int id, int size, int flags);
__attribute__((import_module("env"), import_name("SimConnect_AddToClientDataDefinition")))
int SC_AddDef(ScHandle h, int def_id, int offset, int size_or_type, float epsilon,
              int datum_id);
/* SimConnect_RequestClientData：**9 个参数**，没有 cbUnitSize
 * （cbUnitSize 是 SetClientData 的）。已用本机两个确实能在 2020 里跑的模块
 * 交叉核对过：MobiFlightWasmModule.wasm 与 FSUIPC7_WASM.wasm 的导入签名都是
 * (i64, i32×8) -> i32。 */
__attribute__((import_module("env"), import_name("SimConnect_RequestClientData")))
int SC_RequestData(ScHandle h, int id, int req_id, int def_id, int period,
                   int flags, int origin, int interval, int limit);
__attribute__((import_module("env"), import_name("SimConnect_SetClientData")))
int SC_SetData(ScHandle h, int id, int def_id, int flags, int reserved,
               int size, const void* data);
}

/* ---------------- SimConnect 常量（与 2020/2024 SDK 一致） ---------------- */
namespace sc {
/* SIMCONNECT_RECV_ID 枚举（SimConnect.h:86 起，NULL=0 起算）：
 *   0 NULL / 1 EXCEPTION / 2 OPEN / 3 QUIT / 4 EVENT / 5 EVENT_OBJECT_ADDREMOVE
 *   6 EVENT_FILENAME / 7 EVENT_FRAME / 8 SIMOBJECT_DATA / ... / 16 CLIENT_DATA
 * 之前把 EVENT_FRAME 写成 14（那是 CUSTOM_ACTION），导致"按帧读变量"永远
 * 不触发 —— LVars 区一直不刷新。 */
constexpr int RECV_ID_EVENT          = 4;
constexpr int RECV_ID_EXCEPTION      = 1;
constexpr int RECV_ID_EVENT_FILENAME = 6;
constexpr int RECV_ID_EVENT_FRAME    = 7;
constexpr int RECV_ID_CLIENT_DATA    = 16;
/* SIMCONNECT_CLIENT_DATA_PERIOD（SimConnect.h:254）
 *   0=NEVER  1=ONCE  2=VISUAL_FRAME  3=ON_SET  4=SECOND
 * 曾经把 ON_SET 写成 2，实际订到的是"每一帧"：模块每帧都被叫一次
 * （日志里 dispatch id=16 刷屏就是这个），既浪费又把"写入其实失败了"
 * 掩盖成"一直在收空串"。 */
constexpr int PERIOD_NEVER           = 0;
constexpr int PERIOD_ONCE            = 1;
constexpr int PERIOD_ON_SET          = 3;
constexpr int REQ_FLAG_CHANGED       = 0x1;
/* 必须是 DEFAULT(0)。SimConnect.h 里 0x1 是 READ_ONLY —— "只允许创建者写入"，
 * 用它建出来的区域 MConnect 侧再 SetClientData 写命令会失败（MConnect 先建
 * 时反过来我们写不了 Response），桥就永远停在 failed。 */
constexpr int CREATE_FLAG_DEFAULT    = 0x0;
/* SIMCONNECT_DATATYPE 枚举从 0 起：INVALID=0,INT32=1,INT64=2,FLOAT32=3,
 * FLOAT64=4,STRING8=5,...,STRING128=8,STRING256=9（见 SDK SimConnect.h:136）。 */
constexpr int DATATYPE_STRING256     = 9;
constexpr int DATATYPE_FLOAT32       = 3;
constexpr int MAX_CLIENTDATA         = 8192;
constexpr int UNUSED                 = 0x7FFFFFFF;
constexpr int FRAME_EVENT_ID         = 1;
constexpr int FLIGHT_EVENT_ID        = 0;   /* "FlightLoaded"，与 MobiFlight 同序 */
constexpr int MAX_MSG                = 1024;
}

/* ---------------- 协议常量 ---------------- */
namespace {
constexpr const char* kVersion       = "0.0.2";
/* 默认客户端名。**不能**用 "MobiFlight"：MobiFlight 的 WASM 模块也注册
 * "MobiFlight.Command/Response/LVars"，两个模块同时装在 Community 里时
 * 会抢同一块 ClientData 区域，后建的一方 Create 失败 → 该模块整体失效。
 * 用自己的前缀彻底隔离；MConnect 侧优先找 "XFlySimBridge.*"，
 * 找不到（只装了 MobiFlight）才回退 "MobiFlight.*"。 */
constexpr const char* kClientName    = "XFlySimBridge";
constexpr int   kNumClients          = 8;      // 默认 1 + 最多 7 个独立客户端
constexpr int   kMaxVars             = 64;     // 每客户端最多监视变量数
constexpr int   kVarsAreaBytes       = 4096;   // LVars ClientData 区大小
constexpr int   kAreaBase            = 1000;   // 与 MConnect CD_ID_* 段一致
constexpr int   kDefBase             = 2000;
constexpr int   kDefVarBase          = 3000;

/* 布局：每个 client 占 4 个 area id（LVars/Command/Response/StringVars）
 * 与 MobiFlight RegisterNewClient 的 4*id 分配同构；起始用 1000 段，
 * 避开 MConnect 自己映射的 1000/1001/1002 —— 两侧 Map 的是同一块区域，
 * 只要名字一致即可，id 只是各自进程内的句柄。 */
struct Var {
    char expr[128];
    bool used;
};

struct Client {
    bool  used;
    int   id;                  // 在数组中的下标（= MobiFlight 的 clientId）
    char  name[64];
    int   area_lvars, area_cmd, area_rsp;
    int   def_rsp, def_cmd, def_lvars;
    Var   vars[kMaxVars];
    int   var_n;
};

Client g_clients[kNumClients];
ScHandle g_h = 0;
int    g_max_vars_per_frame = 30;
double g_frame_count = 0;

/* ---------------- 文件日志（WASI） ----------------
 *
 * 为什么必须自己写日志：WASM 模块的 fprintf(stderr) 在模拟器里**没有出口**
 * （MobiFlight 的 stdout 也不会出现在任何文件里），而 module_init 一旦在
 * SimConnect_Open 处失败就什么都不留 —— 外部只能看到"桥连不上"，无法区分
 * "模块没被实例化" 和 "实例化了但 Open 失败"。
 *
 * MSFS 的 WASI 宿主给模块预先打开了目录：包目录（只读，MobiFlight 就从
 * "modules/events.txt" 读事件表）与 LocalState\packages\<包>\work（可写）。
 * 不同版本映射差别很大，所以按候选列表逐个试，日志第一行会写清用的是哪个
 * 路径 —— 找不到文件时也能反推。 */
FILE* g_log = nullptr;
const char* g_log_path = "";

FILE* log_file() {
    if (g_log || g_log_path[0] == '!') return g_log;
    static const char* kCand[] = {
        "work/xflysim-bridge.log",
        "xflysim-bridge.log",
        "./xflysim-bridge.log",
        "/work/xflysim-bridge.log",
        "modules/../xflysim-bridge.log",
    };
    for (int i = 0; i < (int)(sizeof(kCand) / sizeof(kCand[0])); i++) {
        g_log = fopen(kCand[i], "w");
        if (g_log) { g_log_path = kCand[i]; break; }
    }
    if (!g_log) g_log_path = "!unavailable";
    return g_log;
}

void wlog(const char* fmt, ...) {
    FILE* f = log_file();
    if (!f) return;
    va_list ap;
    va_start(ap, fmt);
    vfprintf(f, fmt, ap);
    va_end(ap);
    fputc('\n', f);
    fflush(f);
}

/* ---------------- 小工具 ---------------- */
/* 映射一个 ClientData 名字并尽力创建区域。
 *
 * **CreateClientData 的返回值必须忽略**：MConnect 会在自己启动时把
 * "<client>.Command/Response/LVars" 也 Create 一遍（它需要先有区域才能订阅），
 * 谁先谁后不确定。一旦本模块把 Create 失败当成致命错误直接 return，就会
 * 出现"MConnect 先建 → 模块建不了 → 模块不订阅 → 永远收不到命令"的死锁，
 * 现象正是桥一直 failed。MobiFlight 的模块同样不看这个返回值。
 * 名字映射成功即可用：两侧按名字共享同一块区域，id 只是各自进程内的句柄。 */
int map_name(const char* name, int id, int size) {
    int mhr = SC_MapName(g_h, name, id);
    int chr = -1;
    if (mhr == 0) chr = SC_CreateData(g_h, id, size, sc::CREATE_FLAG_DEFAULT);
    wlog("  map \"%s\" id=%d size=%d -> map=%d create=%d%s", name, id, size,
         mhr, chr, (chr != 0) ? "（区域已由对端创建，继续）" : "");
    return mhr == 0;
}

/* 往 ClientData 区域写数据，**按整块区域尺寸写**。
 *
 * 【必须写满】SimConnect_SetClientData 的 cbUnitSize 小于区域/定义尺寸时，
 * 返回值仍然是 S_OK，却在 dispatch 里异步抛一条
 *     EXCEPTION code=19 (INVALID_DATA_SIZE)
 * 并且**整个写入被丢弃**。现象就是"模块明明收到了命令、也调了 SetData、
 * 返回值 0，客户端却永远等不到回包" —— 从返回值上完全看不出来。
 * MobiFlight 的模块一律按 MOBIFLIGHT_MESSAGE_SIZE 整块写，原因即在此。
 * 调用方只需给出真实长度，这里负责补 0 到整块尺寸。 */
int write_area_bytes(int area, int def, const void* data, int len, int area_bytes) {
    static char buf[kVarsAreaBytes];   /* 最大的一块区域 */
    if (area_bytes < 1 || area_bytes > (int)sizeof(buf)) return -1;
    if (len < 0) len = 0;
    if (len > area_bytes) len = area_bytes;
    memset(buf, 0, (size_t)area_bytes);
    if (data && len) memcpy(buf, data, (size_t)len);
    return SC_SetData(g_h, area, def, 0, 0, area_bytes, buf);
}

int write_area_text(int area, int def, const char* text) {
    int n = text ? (int)strlen(text) + 1 : 0;
    return write_area_bytes(area, def, text, n, sc::MAX_MSG);
}

void area_names(int client_id, char* lv, char* cmd, char* rsp, int cap) {
    const char* base = (client_id == 0) ? kClientName : g_clients[client_id].name;
    snprintf(lv,  (size_t)cap, "%s.LVars", base);
    snprintf(cmd, (size_t)cap, "%s.Command", base);
    snprintf(rsp, (size_t)cap, "%s.Response", base);
}

/* 建立并注册一个客户端的三条通道。返回 client 下标，-1 失败。
 *
 * requester 非空时，按 MobiFlight 的实际协议把 ".Finished" 回给**发起注册的
 * 那个客户端**的 Response 区（MobiFlight 的最后一行就是 SendResponse(data,
 * client)）。之前回给"新客户端自己"的 Response 区，客户端若只订阅默认
 * Response 通道就永远等不到 —— 也是超时的一个原因。为了两种读法都能通过，
 * 两个区域都写一份。 */
int register_client(const char* name, Client* requester) {
    int i;
    char lv[96], cmd[96], rsp[96];
    /* 同名重复注册：直接复用已有槽位并补发 ack。
     * 绝不能再分配新槽位 —— 新槽位会生成同名区域（如 "mconnect.Command"）
     * 但换了 ID，而 MapClientDataNameToID 不允许同一个名字映射到第二个 ID，
     * 于是注册必然失败、客户端永远等不到 Finished。客户端超时重试、
     * 或多个 MConnect 实例同时连都会走到这里。 */
    for (i = 0; i < kNumClients; i++) {
        if (g_clients[i].used && strcmp(g_clients[i].name, name) == 0) {
            Client& e = g_clients[i];
            char ack[128];
            wlog("register(\"%s\") 已存在 slot=%d，复用并补发 ack", name, i);
            snprintf(ack, sizeof(ack), "MF.Clients.Add.%s.Finished", name);
            write_area_text(e.area_rsp, e.def_rsp, ack);
            if (requester && requester != &e)
                write_area_text(requester->area_rsp, requester->def_rsp, ack);
            return i;
        }
    }
    for (i = 0; i < kNumClients; i++) {
        if (!g_clients[i].used) break;
    }
    if (i >= kNumClients) {
        wlog("  register(\"%s\") 失败：客户端槽位已满", name);
        return -1;
    }
    Client& c = g_clients[i];
    memset(&c, 0, sizeof(c));
    c.used = true;
    c.id = i;
    snprintf(c.name, sizeof(c.name), "%s", name);

    c.area_lvars = kAreaBase + i * 4;
    c.area_cmd   = c.area_lvars + 1;
    c.area_rsp   = c.area_lvars + 2;
    c.def_rsp    = kDefBase + i * 2;
    c.def_cmd    = c.def_rsp + 1;
    c.def_lvars  = kDefVarBase + i;

    area_names(i, lv, cmd, rsp, (int)sizeof(lv));
    wlog("register(\"%s\") slot=%d lvars=%d cmd=%d rsp=%d", name, i,
         c.area_lvars, c.area_cmd, c.area_rsp);

    if (!map_name(lv,  c.area_lvars, kVarsAreaBytes) ||
        !map_name(cmd, c.area_cmd,   sc::MAX_MSG) ||
        !map_name(rsp, c.area_rsp,   sc::MAX_MSG)) {
        wlog("  register(\"%s\") 失败：名字映射失败", name);
        c.used = false;
        return -1;
    }

    SC_AddDef(g_h, c.def_rsp, 0, sc::MAX_MSG, 0.0f, sc::UNUSED);
    SC_AddDef(g_h, c.def_cmd, 0, sc::MAX_MSG, 0.0f, sc::UNUSED);
    /* LVars 区必须按**字节数**定义（kVarsAreaBytes > 任何 SIMCONNECT_DATATYPE
     * 枚举值，SimConnect 就按字节解释）；若传 DATATYPE_FLOAT32 只覆盖 4 字节，
     * 每次只能回读 1 个变量。 */
    SC_AddDef(g_h, c.def_lvars, 0, kVarsAreaBytes, 0.0f, sc::UNUSED);
    /* 订阅 Command 通道：值变化时通知本模块（RequestID = client id）。
     * 刻意**不加** REQ_FLAG_CHANGED：连按同一个按钮会写出两条一模一样的命令，
     * 带 CHANGED 时第二条会被 SimConnect 吞掉；PERIOD_ON_SET + flags=0 是
     * "每次 Set 都通知"。 */
    {
        int hr = SC_RequestData(g_h, c.area_cmd, i, c.def_cmd, sc::PERIOD_ON_SET,
                                0, 0, 0, 0);
        wlog("  subscribe \"%s\" req=%d -> hr=%d%s", cmd, i, hr,
             (hr != 0) ? "（可能已订阅过，忽略）" : "");
    }

    if (requester) {
        char ack[128];
        snprintf(ack, sizeof(ack), "MF.Clients.Add.%s.Finished", name);
        if (requester != &c) {
            int hr = write_area_text(requester->area_rsp, requester->def_rsp, ack);
            wlog("  ack -> requester \"%s\" hr=%d", requester->name, hr);
        }
        {
            int hr = write_area_text(c.area_rsp, c.def_rsp, ack);
            wlog("  ack -> self \"%s\" hr=%d", name, hr);
        }
    }
    return i;
}

void send_response(Client& c, const char* text) {
    write_area_text(c.area_rsp, c.def_rsp, text);
}

/* 从响应/main 命令里取 "MF.SimVars.Set." 之后的 RPN。 */
void handle_command(Client& c, const char* raw) {
    const char* prefix = "MF.SimVars.Set.";
    if (strcmp(raw, "MF.Ping") == 0) {
        send_response(c, "MF.Pong");
        return;
    }
    if (strcmp(raw, "MF.Version.Get") == 0) {
        char v[64];
        snprintf(v, sizeof(v), "MF.Version.%s", kVersion);
        send_response(c, v);
        return;
    }
    if (strcmp(raw, "MF.SimVars.Clear") == 0) {
        c.var_n = 0;
        for (int j = 0; j < kMaxVars; j++) c.vars[j].used = false;
        return;
    }
    if (strncmp(raw, prefix, strlen(prefix)) == 0) {
        const char* rpn = raw + strlen(prefix);
        if (*rpn) ExecCalc(rpn, nullptr, nullptr, nullptr);
        return;
    }
    if (strncmp(raw, "MF.SimVars.Add.", 15) == 0) {
        const char* expr = raw + 15;
        if (c.var_n >= kMaxVars || !*expr) {
            char e[64];
            snprintf(e, sizeof(e), "ERR toomanyvars");
            send_response(c, e);
            return;
        }
        snprintf(c.vars[c.var_n].expr, sizeof(c.vars[c.var_n].expr), "%s", expr);
        c.vars[c.var_n].used = true;
        /* 响应是变量在数组里的下标（MobiFlight 用 SendResponse 回报偏移）。 */
        char off[32];
        snprintf(off, sizeof(off), "%d", c.var_n);
        send_response(c, off);
        c.var_n++;
        return;
    }
    if (strncmp(raw, "MF.Config.MAX_VARS_PER_FRAME.Set.", 33) == 0) {
        int n = atoi(raw + 33);
        if (n >= 0 && n <= kMaxVars) g_max_vars_per_frame = n;
        return;
    }
    if (strncmp(raw, "MF.Clients.Add.", 15) == 0) {
        const char* nm = raw + 15;
        wlog("cmd[%s] MF.Clients.Add.%s", c.name, nm);
        if (*nm && strcmp(nm, "MobiFlight") != 0) {
            register_client(nm, &c);
        }
        return;
    }
}

/* 每个 Frame 事件读一轮已注册变量，写入 LVars ClientData（float 数组）。 */
void read_vars() {
    float values[kMaxVars];
    for (int i = 0; i < kNumClients; i++) {
        Client& c = g_clients[i];
        if (!c.used || c.var_n == 0) continue;
        int n = c.var_n < g_max_vars_per_frame ? c.var_n : g_max_vars_per_frame;
        for (int j = 0; j < n; j++) {
            double v = 0.0;
            if (c.vars[j].used) {
                ExecCalc(c.vars[j].expr, &v, nullptr, nullptr);
            }
            values[j] = (float)v;
        }
        if (n > 0) {
            write_area_bytes(c.area_lvars, c.def_lvars, values, n * 4,
                             kVarsAreaBytes);
        }
    }
}

/* 除默认客户端外还有几个真实客户端（>0 表示注册已生效）。 */
int extra_clients() {
    int n = 0;
    for (int i = 1; i < kNumClients; i++)
        if (g_clients[i].used) n++;
    return n;
}

/* 重新映射并重新订阅所有已注册客户端。
 * 换机 / 载入飞行后模拟器会重建 ClientData 区（订阅失效、区域内容清空），
 * 不重订就会出现"注册过、之后再也收不到命令"的假死。
 *
 * 【绝对不要在这里再 AddDef】AddToClientDataDefinition 是**追加**语义：
 * 每调用一次就给这个定义多加一项，两项 × 1024 字节 = 2048 字节的定义去配
 * 1024 字节的区域，之后每一次 SetClientData/RequestClientData 都是
 * INVALID_DATA_SIZE(19)、写入被整个丢弃。定义是客户端侧的描述，区域重建
 * 不影响它，重映射 + 重订阅就够了。 */
void reenlist_all(const char* why) {
    int i, n = 0;
    wlog("reenlist(%s)：重建 %d 个客户端通道", why, kNumClients);
    for (i = 0; i < kNumClients; i++) {
        Client& c = g_clients[i];
        char lv[96], cmd[96], rsp[96];
        if (!c.used) continue;
        area_names(i, lv, cmd, rsp, (int)sizeof(lv));
        if (!map_name(lv, c.area_lvars, kVarsAreaBytes) ||
            !map_name(cmd, c.area_cmd, sc::MAX_MSG) ||
            !map_name(rsp, c.area_rsp, sc::MAX_MSG))
            continue;
        {
            int hr = SC_RequestData(g_h, c.area_cmd, i, c.def_cmd,
                                    sc::PERIOD_ON_SET, 0, 0, 0, 0);
            wlog("  reenlist subscribe \"%s\" -> hr=%d%s", cmd, hr,
                 (hr != 0) ? "（已订阅，忽略）" : "");
        }
        n++;
    }
    wlog("reenlist(%s)：完成 %d 个", why, n);
}

/* ---------------- SimConnect 回调 ---------------- */
int g_dispatch_n = 0;
int g_cmd_n = 0;
/* SIMCONNECT_RECV 基类是 pack(1) 的 dwSize/dwVersion/dwID（注意顺序！），
 * 其后 SIMCONNECT_RECV_SIMOBJECT_DATA 才是 dwRequestID.../dwData。 */
#pragma pack(push, 1)
struct RecvHeader { int dwSize; int dwVersion; int dwID; };
struct RecvClientData {
    int dwSize; int dwVersion; int dwID;
    int dwRequestID; int dwObjectID; int dwDefineID; int dwFlags;
    int dwentrynumber; int dwoutof; int dwDefineCount; int dwData;
};
#pragma pack(pop)

void dispatch(void* pData, int cbData, void* /*ctx*/) {
    if (!pData) return;
    RecvHeader* h = (RecvHeader*)pData;
    g_dispatch_n++;
    if (g_dispatch_n <= 3 || g_dispatch_n % 1200 == 0)
        wlog("dispatch #%d id=%d", g_dispatch_n, h->dwID);
    if (h->dwID == sc::RECV_ID_CLIENT_DATA) {
        RecvClientData* d = (RecvClientData*)pData;
        int client_id = d->dwRequestID;
        if (client_id < 0 || client_id >= kNumClients || !g_clients[client_id].used)
            return;
        /* 【千万不能拿 dwDefineCount 当字节数】它是"返回的数据**项**个数"。
         * 我们的定义是"offset 0 起 MAX_MSG 字节的单个项"，所以它恒等于 1；
         * 按 1 拷贝只会拿到首字节，命令永远是空串 —— 现象就是"模块明明
         * 收到了 CLIENT_DATA（id=16）、却永远不回 Finished"。
         * 真实可用字节数只能由 cbData 减去报文头长度得到（头 = offsetof(dwData)，
         * 用 offsetof 而不是手写 40，避免结构体一改就错位）。 */
        char buf[sc::MAX_MSG];
        size_t avail = 0;
        if (cbData > (int)offsetof(RecvClientData, dwData))
            avail = (size_t)cbData - (size_t)offsetof(RecvClientData, dwData);
        if (avail > sizeof(buf) - 1) avail = sizeof(buf) - 1;
        memcpy(buf, &d->dwData, avail);
        buf[avail] = '\0';
        if (g_cmd_n < 60) {
            g_cmd_n++;
            wlog("recv[%s] cb=%d cnt=%d avail=%d \"%s\"",
                 g_clients[client_id].name, cbData, d->dwDefineCount,
                 (int)avail, buf);
        }
        if (avail == 0 || buf[0] == '\0') return;
        handle_command(g_clients[client_id], buf);
    } else if (h->dwID == sc::RECV_ID_EVENT_FRAME) {
        read_vars();
        /* 心跳：还没有任何真实客户端注册时，周期性往默认 Response 区写一行，
         * 让外部能区分"模块活着但协议没通"与"模块根本没跑"。注册完成后停写，
         * 免得覆盖 ".Finished" 回包。 */
        if (extra_clients() == 0 && g_clients[0].used &&
            (g_dispatch_n % 180 == 0)) {
            char hb[48];
            snprintf(hb, sizeof(hb), "XFYSIM-HB %d", g_dispatch_n);
            write_area_text(g_clients[0].area_rsp, g_clients[0].def_rsp, hb);
        }
    } else if (h->dwID == sc::RECV_ID_EVENT_FILENAME) {
        reenlist_all("FlightLoaded");
    } else if (h->dwID == sc::RECV_ID_EXCEPTION) {
        /* SIMCONNECT_RECV_EXCEPTION 紧跟基类三个 DWORD：dwException/dwSendID/
         * dwIndex。SimConnect 的多数错误（区域不存在、参数非法）**只**从这里
         * 报出来，不记就完全静默。 */
        const int* p = (const int*)((const char*)pData + sizeof(RecvHeader));
        wlog("EXCEPTION code=%d sendID=%d index=%d", p[0], p[1], p[2]);
    }
}

}  // namespace

extern "C" MSFS_CALLBACK void module_init() {
    /* 第一件事就是写日志：只要这行出现，就证明"模块被模拟器实例化、
     * module_init 被调用"，后面的每一步失败都能定位。反之文件根本不生成，
     * 就说明模块没被加载（包结构/导入签名/AOT 环节），不必再猜协议。 */
    log_file();   /* 先确定日志落盘位置，下一行才好写出实际路径 */
    wlog("module_init enter ver=%s log=%s", kVersion, g_log_path);
    memset(g_clients, 0, sizeof(g_clients));
    g_frame_count = 0;

    {
        int hr = SC_Open(&g_h, "XFlySimBridge", 0, 0, 0, 0);
        wlog("SC_Open hr=%d handle=%lld", hr, (long long)g_h);
        if (hr != 0) {
            wlog("SC_Open 失败，模块放弃（桥会显示 failed）");
            return;
        }
    }
    {
        int hr = SC_SubscribeSystemEvent(g_h, sc::FRAME_EVENT_ID, "Frame");
        wlog("subscribe Frame(id=%d) hr=%d", sc::FRAME_EVENT_ID, hr);
    }
    {
        /* 与 MobiFlight 一致也订阅 FlightLoaded：换机/载入飞行时模拟器会
         * 重建 ClientData 区，订阅随之失效。收到该事件后重新映射+订阅一次，
         * 桥就不会在"重启后第一次进飞行"这个场景里假死。 */
        int hr = SC_SubscribeSystemEvent(g_h, sc::FLIGHT_EVENT_ID, "FlightLoaded");
        wlog("subscribe FlightLoaded(id=%d) hr=%d", sc::FLIGHT_EVENT_ID, hr);
    }
    {
        int hr = SC_CallDispatch(g_h, (void*)dispatch, nullptr);
        wlog("CallDispatch hr=%d", hr);
    }
    /* 默认客户端（MobiFlight 兼容），供 MConnect 注册阶段使用。 */
    register_client(kClientName, nullptr);

    /* 自检探针：把一行标记写进默认 Response 区。MConnect 建立通道后会做
     * 一次 PERIOD_ONCE 读取，读到 "XFYSIM-BOOT" 就证明模块确实被模拟器
     * 加载、module_init 跑到了这里 —— 否则（读不到）只能是模块没实例化
     * （导入签名不匹配 / 包未加载），不用再靠猜。 */
    if (g_clients[0].used) {
        char boot[64];
        int hr;
        snprintf(boot, sizeof(boot), "XFYSIM-BOOT ok ver=%s", kVersion);
        hr = write_area_text(g_clients[0].area_rsp, g_clients[0].def_rsp, boot);
        wlog("boot probe \"%s\" hr=%d", boot, hr);
    } else {
        wlog("默认客户端注册失败：没有可写的 Response 区");
    }
    wlog("module_init done g_h=%lld", (long long)g_h);
}

extern "C" MSFS_CALLBACK void module_deinit() {
    if (g_h) { SC_Close(g_h); g_h = 0; }
}
