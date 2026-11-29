/* xflysim-probe —— 最小 SimConnect CommBus 探针
 *
 * 验证「WASM 模块(CommBus) ↔ SimConnect 客户端」双向通：
 *   1) 订阅 xflysim.bridge.ready / xflysim.bridge.rsp
 *   2) 向 xflysim.bridge.cmd 发 PING / GET / SET
 *   3) 期望收到 PONG 1 与 VAL ...
 *
 * 退出码：0 双向通 | 2 连不上模拟器 | 3 连上但无应答
 *
 * 编译：
 *   cl /nologo /EHsc /std:c++17 /utf-8 /O2 /W3 ^
 *      /I"<SDK>\SimConnect SDK\include" probe.cpp ^
 *      /Fe:probe.exe /link /LIBPATH:"<SDK>\SimConnect SDK\lib" SimConnect.lib
 * 运行前把 <SDK>\SimConnect SDK\lib\SimConnect.dll 放到 probe.exe 同目录。
 */
#include <windows.h>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "SimConnect.h"

static const char* kCmdEvent = "xflysim.bridge.cmd";
static const char* kRspEvent = "xflysim.bridge.rsp";
static const char* kReadyEvent = "xflysim.bridge.ready";

static const int EVT_RSP = 1;
static const int EVT_READY = 2;

static int g_got_pong = 0;
static int g_got_ready = 0;
static int g_got_val = 0;

/* SIMCONNECT_STRINGV 展开成 char rgData[1]（扁平字符），一条消息一个 NUL 结尾串 */
static void print_bus(const SIMCONNECT_RECV_COMM_BUS* cb, const char* tag) {
    const char* s;
    if (!cb) return;
    s = cb->rgData;
    if (!s || !s[0]) return;
    printf("[%s] %s\n", tag, s);
    if (strstr(s, "PONG")) g_got_pong = 1;
    if (strstr(s, "VAL ")) g_got_val = 1;
}

static void CALLBACK on_recv(SIMCONNECT_RECV* pData, DWORD, void*) {
    if (!pData) return;
    switch (pData->dwID) {
    case SIMCONNECT_RECV_ID_OPEN:
        printf("[probe] SimConnect 已连接\n");
        break;
    case SIMCONNECT_RECV_ID_COMM_BUS: {
        const SIMCONNECT_RECV_COMM_BUS* cb =
            reinterpret_cast<const SIMCONNECT_RECV_COMM_BUS*>(pData);
        if (cb->uEventID == EVT_READY) {
            g_got_ready = 1;
            print_bus(cb, "ready");
        } else {
            print_bus(cb, "rsp");
        }
        break;
    }
    case SIMCONNECT_RECV_ID_EXCEPTION: {
        const SIMCONNECT_RECV_EXCEPTION* ex =
            reinterpret_cast<const SIMCONNECT_RECV_EXCEPTION*>(pData);
        printf("[probe] EXCEPTION id=%lu index=%lu\n",
               (unsigned long)ex->dwException, (unsigned long)ex->dwIndex);
        break;
    }
    default:
        break;
    }
}

static bool call_bus(HANDLE h, const char* text) {
    HRESULT hr = SimConnect_CallCommBusEvent(
        h, kCmdEvent, SIMCONNECT_COMM_BUS_BROADCAST_TO_WASM,
        (DWORD)(strlen(text) + 1), text);
    if (FAILED(hr)) {
        printf("[probe] CallCommBusEvent(\"%s\") 失败 hr=0x%08lx\n",
               text, (unsigned long)hr);
        return false;
    }
    return true;
}

int main(int argc, char** argv) {
    HANDLE h = nullptr;
    const char* lvar = (argc > 1) ? argv[1] : "L:XMLVAR_Barometer_Setting";
    char buf[256];
    HRESULT hr;

    SetConsoleOutputCP(CP_UTF8);
    setvbuf(stdout, nullptr, _IONBF, 0);

    hr = SimConnect_Open(&h, "XFlySim CommBus Probe", nullptr, 0, 0, 0);
    if (FAILED(hr) || !h) {
        printf("[probe] 连不上模拟器（SimConnect_Open hr=0x%08lx）\n",
               (unsigned long)hr);
        printf("        先启动 MSFS 2020/2024 并进入主菜单，再运行本探针。\n");
        return 2;
    }

    if (FAILED(SimConnect_SubscribeToCommBusEvent(h, EVT_RSP, kRspEvent)) ||
        FAILED(SimConnect_SubscribeToCommBusEvent(h, EVT_READY, kReadyEvent))) {
        printf("[probe] 订阅 CommBus 失败——该版本可能不支持 CommBus\n");
        SimConnect_Close(h);
        return 3;
    }
    printf("[probe] 已订阅 %s / %s\n", kRspEvent, kReadyEvent);

    for (int i = 0; i < 50 && !g_got_ready; ++i) {
        SimConnect_CallDispatch(h, on_recv, nullptr);
        Sleep(100);
    }
    printf("[probe] ready=%d\n", g_got_ready);

    call_bus(h, "PING");
    snprintf(buf, sizeof(buf), "GET %s", lvar);
    call_bus(h, buf);
    snprintf(buf, sizeof(buf), "SET %s 1.0", lvar);
    call_bus(h, buf);

    for (int i = 0; i < 100 && !g_got_pong; ++i) {
        SimConnect_CallDispatch(h, on_recv, nullptr);
        Sleep(100);
    }
    SimConnect_CallDispatch(h, on_recv, nullptr);

    SimConnect_Close(h);

    if (g_got_pong) {
        printf("[probe] 结果：双向通 OK（ready=%d, VAL=%d）\n",
               g_got_ready, g_got_val);
        return 0;
    }
    printf("[probe] 结果：连上了但没有应答\n");
    printf("        可能：包未加载（manifest/layout 不匹配）或该版本运行时无 CommBus\n");
    return 3;
}