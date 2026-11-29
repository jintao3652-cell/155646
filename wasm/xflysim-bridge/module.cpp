/*
 * xflysim-bridge 鈥斺€?鑷爺 MSFS WASM 妗ワ紙CommBus 閫氶亾锛? *
 * 涓轰粈涔堜笉鐢?MobiFlight 閭ｅ ClientData 鍗忚锛? *   MSFS 鐨?WASM SDK锛圙:\MSFS 2024 SDK\WASM\include锛夐噷**娌℃湁 ClientData API**
 *   锛堥€掑綊鎼?ClientData 鍙懡涓?gdiplus锛夈€侻obiFlight 鐨?`MF.Clients.Add.*` /
 *   `MF.SimVars.Set.*` 閫氶亾鏄?SimConnect ClientData锛屽睘浜?*瀹夸富渚?*鏈哄埗锛? *   WASM 妯″潡鏃笉鑳藉垱寤轰篃涓嶈兘璇诲啓瀹冦€傛兂鍦?WASM 閲屽疄鐜板悓娆惧崗璁槸涓嶅彲鑳界殑銆? *
 * 姝ｇ‘鐨勯€氶亾鏄?MSFS 鑷甫鐨?CommBus锛? *   WASM:  fsCommBusRegister(name, cb) / fsCommBusCall(name, buf, len, flags)
 *   SimConnect: SimConnect_SubscribeToCommBusEvent / SimConnect_CallCommBusEvent
 *   涓よ竟閮芥敮鎸侊紝涓?WASM 渚у彲浠ユ樉寮忓箍鎾粰 SimConnect 瀹㈡埛绔? *   锛團sCommBusBroadcast_SimConnect锛夈€? *
 * 鏈ā鍧楀彧鍋氫竴浠朵簨锛氭妸 LVar 鐨勮鍐欐毚闇叉垚"璇锋眰/搴旂瓟"鏂囨湰鍗忚銆? *   MConnect 鐨?wasmbridge.c 鐜板湪鐢?RPN锛坄(x) (>L:VAR)`锛夎〃杈捐繖浜涙搷浣滐紝
 *   鎺ユ湰妯″潡鏃跺彧闇€鎶婃ā鏉跨炕璇戞垚 `SET VAR x` / `GET VAR` 涓ゆ潯鍛戒护锛? *   涓嶉渶瑕佸湪 WASM 閲屽疄鐜?RPN 璁＄畻鍣紙閭ｆ槸鍑犵櫨琛岀殑瑙ｆ瀽鍣紝涓旀瀬鏄撳嚭閿欙級銆? *
 * 鍗忚锛堜竴琛屼竴鏉★紝绌烘牸鍒嗛殧锛屽€肩敤 %.6f 鏍煎紡锛汚SCII锛? *   璇锋眰锛歅ING                搴旂瓟锛歅ONG 1
 *   璇锋眰锛欸ET <LVarName>      搴旂瓟锛歏AL <LVarName> <value>
 *                            澶辫触锛欵RR notfound <LVarName>
 *   璇锋眰锛歋ET <LVarName> <v>  搴旂瓟锛歄K <LVarName>
 *                            澶辫触锛欵RR badvalue <LVarName>
 *
 * 浜嬩欢鍚嶏紙涓ょ蹇呴』涓€鑷达級锛? *   鍛戒护锛歺flysim.bridge.cmd     锛圫imConnect 鈫?WASM锛? *   搴旂瓟锛歺flysim.bridge.rsp     锛圵ASM 鈫?SimConnect锛? *   灏辩华锛歺flysim.bridge.ready   锛堟ā鍧楀姞杞藉悗骞挎挱涓€娆★紝杞借嵎 "1"锛? *
 * 娉ㄦ剰锛欳ommBus 鐨勫洖璋冮噷 buf **涓嶆槸** NUL 缁撳熬锛屽繀椤绘寜 bufSize 鎷疯礉銆? */

#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>

#include "MSFS/MSFS.h"
#include "MSFS/MSFS_Vars.h"
#include "MSFS/MSFS_CommBus.h"

namespace {

constexpr const char* kCmdEvent   = "xflysim.bridge.cmd";
constexpr const char* kRspEvent   = "xflysim.bridge.rsp";
constexpr const char* kReadyEvent = "xflysim.bridge.ready";
constexpr unsigned    kMaxRsp     = 256;   /* 搴旂瓟缂撳啿锛氫竴鏉?VAL 鏈€澶?~80 瀛楄妭 */
constexpr int         kMaxName    = 96;    /* LVar 鍚嶄笂闄愶紙鏈烘ā閲屽皯鏈夎秴杩?60 鐨勶級 */

char g_rsp[kMaxRsp];
FsUnitId g_unit = 0;

/* 缁熶竴鍑哄彛锛氭墍鏈夊簲绛旈兘浠庤繖閲屽箍鎾紝淇濊瘉鏍煎紡涓庨暱搴︾害鏉熶竴鑷?*/
void reply(const char* fmt, ...) {
    va_list ap;
    int n;
    va_start(ap, fmt);
    n = vsnprintf(g_rsp, sizeof(g_rsp), fmt, ap);
    va_end(ap);
    if (n < 0) return;
    if (n >= (int)sizeof(g_rsp)) n = (int)sizeof(g_rsp) - 1;
    /* +1 鎶婄粨灏剧殑 NUL 涔熷甫涓婏細鎺ユ敹绔寜闀垮害瑙ｆ瀽锛屽甫涓嶅甫閮藉畨鍏?*/
    fsCommBusCall(kRspEvent, g_rsp, (unsigned)n + 1,
                  FsCommBusBroadcast_SimConnect);
}

/* 鎶婂洖璋冮噷鐨?(buf, size) 鎷锋垚浠?NUL 缁撳熬鐨勬湰鍦颁覆锛涜秴闀跨洿鎺ユ埅鏂€? * CommBus 涓嶄繚璇?NUL 缁撳熬锛岃繖涓€姝ユ槸蹇呴』鐨勶紝鍚﹀垯 strtok 浼氳瓒婄晫銆?*/
bool copy_cstr(char* dst, int cap, const char* src, unsigned size) {
    if (!dst || cap <= 1 || !src) return false;
    unsigned n = size;
    if (n >= (unsigned)cap) n = (unsigned)cap - 1;
    memcpy(dst, src, n);
    dst[n] = '\0';
    /* 鏈熬鍙兘鏈?\r\n锛屽幓鎺夛紝閬垮厤鍛戒护鍚嶅甫鑴忓瓧绗?*/
    while (n > 0 && (dst[n - 1] == '\n' || dst[n - 1] == '\r')) {
        dst[--n] = '\0';
    }
    return n > 0;
}

/* 鏍￠獙 LVar 鍚嶏細鍙厑璁稿彲鎵撳嵃 ASCII 涓斾笉鍚┖鏍笺€? * 鍚嶅瓧浼氳鍘熸牱浜ょ粰 fsVarsRegisterLVar锛屾贩鍏ユ帶鍒跺瓧绗︽病鏈夋剰涔変笖闅炬帓鏌ャ€?*/
bool valid_name(const char* s) {
    if (!s || !s[0]) return false;
    size_t n = 0;
    for (const unsigned char* p = (const unsigned char*)s; *p; ++p) {
        if (*p <= 0x20 || *p >= 0x7F) return false;
        if (++n > kMaxName) return false;
    }
    return true;
}

void on_command(const char* buf, unsigned int bufSize, void* /*ctx*/) {
    char line[192];
    char* cmd;
    char* arg1;
    char* arg2;
    char* save = nullptr;

    if (!copy_cstr(line, (int)sizeof(line), buf, bufSize)) return;

    cmd  = strtok_r(line, " ", &save);
    arg1 = strtok_r(nullptr, " ", &save);
    arg2 = strtok_r(nullptr, " ", &save);
    if (!cmd) return;

    if (strcmp(cmd, "PING") == 0) {
        reply("PONG 1");
        return;
    }

    if (strcmp(cmd, "GET") == 0) {
        FsLVarId id;
        double v = 0.0;
        if (!valid_name(arg1)) {
            reply("ERR noname");
            return;
        }
        id = fsVarsGetLVarId(arg1);
        if (id < 0) id = fsVarsRegisterLVar(arg1);   /* 鏈敞鍐屽垯鍏堟敞鍐岋紙鐏版満妯′篃甯歌繖鏍凤級 */
        if (id < 0 || fsVarsLVarGet(id, g_unit, &v) != FS_VAR_ERROR_NONE) {
            reply("ERR notfound %s", arg1);
            return;
        }
        reply("VAL %s %.6f", arg1, v);
        return;
    }

    if (strcmp(cmd, "SET") == 0) {
        FsLVarId id;
        double v;
        char* end = nullptr;
        if (!valid_name(arg1) || !arg2) {
            reply("ERR noname");
            return;
        }
        v = strtod(arg2, &end);
        if (end == arg2) {
            reply("ERR badvalue %s", arg1);
            return;
        }
        id = fsVarsGetLVarId(arg1);
        if (id < 0) id = fsVarsRegisterLVar(arg1);
        if (id < 0 || fsVarsLVarSet(id, g_unit, v) != FS_VAR_ERROR_NONE) {
            reply("ERR notfound %s", arg1);
            return;
        }
        reply("OK %s", arg1);
        return;
    }

    reply("ERR unknowncmd");
}

}  // namespace

extern "C" MSFS_CALLBACK bool module_init() {
    g_rsp[0] = '\0';
    /* 鍗曚綅锛歁Connect 鐨?LVar 璇诲啓閮界敤"鏃犲崟浣嶉噺绾插€?锛屼笌 MobiFlight 涓€鑷?*/
    g_unit = fsVarsGetUnitId("number");
    if (g_unit < 0) g_unit = 0;

    if (!fsCommBusRegister(kCmdEvent, on_command, nullptr)) return false;
    fsCommBusCall(kReadyEvent, "1", 2, FsCommBusBroadcast_SimConnect);
    return true;
}

extern "C" MSFS_CALLBACK void module_deinit() {
    fsCommBusUnregisterOneEvent(kCmdEvent, on_command, nullptr);
}