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
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "MSFS/MSFS.h"

/* ---------------- SimConnect env 导入（wasm32 简化签名） ---------------- */
extern "C" {
/* Panels API：MobiFlight 的 wasm 直接把它作为 env 导入（import 表里可见，
 * 且不含 PANELSentry 符号）——这里照做，不依赖 gauges.h 的 ImportTable 宏。
 * 签名：ExecCalc(code, *float, *int, **char) -> bool */
__attribute__((import_module("env"), import_name("execute_calculator_code")))
int ExecCalc(const char* code, double* fvalue, int* ivalue, char** svalue);

__attribute__((import_module("env"), import_name("SimConnect_Open")))
int SC_Open(int* ph, const char* name, int hwnd, int user_event,
            int event_handle, int config_index);
__attribute__((import_module("env"), import_name("SimConnect_Close")))
int SC_Close(int h);
__attribute__((import_module("env"), import_name("SimConnect_CallDispatch")))
int SC_CallDispatch(int h, void* callback, void* ctx);
__attribute__((import_module("env"), import_name("SimConnect_SubscribeToSystemEvent")))
int SC_SubscribeSystemEvent(int h, int event_id, const char* event_name);
__attribute__((import_module("env"), import_name("SimConnect_MapClientDataNameToID")))
int SC_MapName(int h, const char* name, int id);
__attribute__((import_module("env"), import_name("SimConnect_CreateClientData")))
int SC_CreateData(int h, int id, int size, int flags);
__attribute__((import_module("env"), import_name("SimConnect_AddToClientDataDefinition")))
int SC_AddDef(int h, int def_id, int offset, int size_or_type, float epsilon,
              int datum_id);
__attribute__((import_module("env"), import_name("SimConnect_RequestClientData")))
int SC_RequestData(int h, int id, int req_id, int def_id, int period,
                   int flags, int origin, int interval, int limit);
__attribute__((import_module("env"), import_name("SimConnect_SetClientData")))
int SC_SetData(int h, int id, int def_id, int flags, int reserved,
               int size, const void* data);
}

/* ---------------- SimConnect 常量（与 2020/2024 SDK 一致） ---------------- */
namespace sc {
constexpr int RECV_ID_EVENT          = 2;
constexpr int RECV_ID_EVENT_FRAME    = 14;
constexpr int RECV_ID_CLIENT_DATA    = 16;
constexpr int PERIOD_ON_SET          = 2;
constexpr int REQ_FLAG_CHANGED       = 0x1;
constexpr int CREATE_FLAG_ALLOW_SHARED = 0x1;   // 与 MConnect setup_channel 一致
/* SIMCONNECT_DATATYPE 枚举从 0 起：INVALID=0,INT32=1,INT64=2,FLOAT32=3,
 * FLOAT64=4,STRING8=5,...,STRING128=8,STRING256=9（见 SDK SimConnect.h:136）。 */
constexpr int DATATYPE_STRING256     = 9;
constexpr int DATATYPE_FLOAT32       = 3;
constexpr int MAX_CLIENTDATA         = 8192;
constexpr int UNUSED                 = 0x7FFFFFFF;
constexpr int FRAME_EVENT_ID         = 1;
constexpr int MAX_MSG                = 1024;
}

/* ---------------- 协议常量 ---------------- */
namespace {
constexpr const char* kVersion       = "0.0.2";
constexpr const char* kClientName    = "MobiFlight";  // 默认客户端（与 MobiFlight 兼容）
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
int    g_h   = 0;
int    g_max_vars_per_frame = 30;
double g_frame_count = 0;

/* ---------------- 小工具 ---------------- */
int map_name(const char* name, int id, int size) {
    int hr = SC_MapName(g_h, name, id);
    if (hr != 0) return 0;
    hr = SC_CreateData(g_h, id, size, sc::CREATE_FLAG_ALLOW_SHARED);
    if (hr != 0) return 0;
    return 1;
}

void area_names(int client_id, char* lv, char* cmd, char* rsp, int cap) {
    const char* base = (client_id == 0) ? kClientName : g_clients[client_id].name;
    snprintf(lv,  (size_t)cap, "%s.LVars", base);
    snprintf(cmd, (size_t)cap, "%s.Command", base);
    snprintf(rsp, (size_t)cap, "%s.Response", base);
}

/* 建立并注册一个客户端的三条通道。返回 client 下标，-1 失败。 */
int register_client(const char* name, bool respond) {
    int i;
    char lv[96], cmd[96], rsp[96];
    for (i = 0; i < kNumClients; i++) {
        if (!g_clients[i].used) break;
    }
    if (i >= kNumClients) return -1;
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

    if (!map_name(lv,  c.area_lvars, kVarsAreaBytes) ||
        !map_name(cmd, c.area_cmd,   sc::MAX_MSG) ||
        !map_name(rsp, c.area_rsp,   sc::MAX_MSG)) {
        c.used = false;
        return -1;
    }

    SC_AddDef(g_h, c.def_rsp, 0, sc::MAX_MSG, 0.0f, sc::UNUSED);
    SC_AddDef(g_h, c.def_cmd, 0, sc::MAX_MSG, 0.0f, sc::UNUSED);
    /* 订阅 Command 通道：值变化时通知本模块（RequestID = client id）。 */
    SC_RequestData(g_h, c.area_cmd, i, c.def_cmd, sc::PERIOD_ON_SET,
                   sc::REQ_FLAG_CHANGED, 0, 0, 0);

    if (respond) {
        char ack[128];
        snprintf(ack, sizeof(ack), "MF.Clients.Add.%s.Finished", name);
        SC_SetData(g_h, c.area_rsp, c.def_rsp, 0, 0, (int)strlen(ack) + 1, ack);
    }
    return i;
}

void send_response(Client& c, const char* text) {
    SC_SetData(g_h, c.area_rsp, c.def_rsp, 0, 0, (int)strlen(text) + 1, text);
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
        if (*nm && strcmp(nm, "MobiFlight") != 0) {
            register_client(nm, true);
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
            SC_SetData(g_h, c.area_lvars, c.def_lvars, 0, 0, n * 4, values);
        }
    }
}

/* ---------------- SimConnect 回调 ---------------- */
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
    if (h->dwID == sc::RECV_ID_CLIENT_DATA) {
        RecvClientData* d = (RecvClientData*)pData;
        int client_id = d->dwRequestID;
        if (client_id < 0 || client_id >= kNumClients || !g_clients[client_id].used)
            return;
        char buf[sc::MAX_MSG];
        size_t n = (size_t)d->dwDefineCount;
        if (n == 0 || n > sizeof(buf) - 1) n = sizeof(buf) - 1;
        memcpy(buf, &d->dwData, n);
        buf[n] = '\0';
        handle_command(g_clients[client_id], buf);
    } else if (h->dwID == sc::RECV_ID_EVENT_FRAME) {
        read_vars();
    }
}

}  // namespace

extern "C" MSFS_CALLBACK void module_init() {
    memset(g_clients, 0, sizeof(g_clients));
    g_frame_count = 0;
    if (SC_Open(&g_h, "XFlySimBridge", 0, 0, 0, 0) != 0) return;
    SC_SubscribeSystemEvent(g_h, sc::FRAME_EVENT_ID, "Frame");
    SC_CallDispatch(g_h, (void*)dispatch, nullptr);
    /* 默认客户端（MobiFlight 兼容），供 MConnect 注册阶段使用。 */
    register_client(kClientName, false);
}

extern "C" MSFS_CALLBACK void module_deinit() {
    if (g_h) { SC_Close(g_h); g_h = 0; }
}
