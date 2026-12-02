/* MConnect — 本机飞行数据：SimConnect 数据定义、读取与 flight_data 构建。
 *
 * 输出报文与 XConnect 的 flight_data **字段、单位、语义完全一致**，
 * XFlySim-Client 无需改动即可识别。差异只在数据来源：
 *   XConnect 读 XPLM dataref；MConnect 读 SimConnect SimVar。
 *
 * 单位约定（与协议一致，避免每帧换算）：
 *   经纬度  → 度（SimVar 原生 Radians，读取时换算）
 *   高度    → 英尺
 *   速度    → 节
 *   垂直速度 → 英尺/分（SimVar 原生 ft/s，读取时 ×60）
 *   频率    → MHz*1000（SimVar Frequency BCD16 → 逐位解码后 ×1000）
 */
#ifndef MCONNECT_DATADEFS_H
#define MCONNECT_DATADEFS_H

#include "mconnect.h"

/* 数据定义 / 请求 ID（客户端自定义，须全局唯一） */
#define DEF_FLIGHT      1    /* 本机飞行数据（5Hz 轮询） */
#define REQ_FLIGHT      1
#define DEF_AI_POS      2    /* AI 飞机的写入用位置定义 */
#define DEF_XPNDR_STATE 3    /* 应答机模式写入（TRANSPONDER STATE，可写 SimVar） */
#define DEF_AI_PARTS    6    /* AI 飞机部件写入（起落架/襟翼/扰流板/油门）
                              * 不能占用 4/5：那两个是 REQ_SYSSTATE/REQ_CPU_LOAD */
#define REQ_SYSSTATE    4
#define REQ_CPU_LOAD    5
/* RequestSystemState("AircraftLoaded")：回包 SC_RECV_SYSTEM_STATE 的
 * szString 是部分路径（SimObjects\Airplanes\<dir>\aircraft.CFG），
 * 由 catalog_resolve_cfg_path() 补全。 */
#define REQ_AIRCRAFT_LOADED  20
/* LIVERY NAME（MSFS2024 涂装名）：注册号的权威来源。
 * 实测 2024 + Fenix：`LIVERY NAME = "Air China 'Standard' B-6236 (2025)"`，
 * 而 `ATC ID = "-"`（用户故意改成标点防覆盖机身注册号）。
 * 独立定义：MSFS2020 不认这个变量时只影响注册号兜底，不连累主遥测。 */
#define DEF_LIVERY_NAME 21
#define REQ_LIVERY_NAME 21
/* AircraftLoaded 系统事件回包（SC_RECV_ID_EVENT_FILENAME=6）。
 * 事件 ID 用 0x1000 段，避免与 control.c 的 SimEvent 映射 ID 冲突。 */
#define EVENT_AIRCRAFT_LOADED  0x1001
/* SimStart / SimStop 系统事件：用户"进入飞行"与"退出飞行回主菜单"的
 * 即时信号。SimConnect 文档明确 "Sim" 系统状态 1=用户在控制飞机、
 * 0=用户在 UI 里，这两个事件订阅的就是同一个状态变化。1Hz 的
 * RequestSystemState("Sim") 是晚启动/漏事件时的兜底。 */
#define EVENT_SIM_START        0x1002
#define EVENT_SIM_STOP         0x1003
/* 辅助遥测（与主遥测分离，**可选**）：flight_id / COM RECEIVE / 扩展灯光。
 * 为什么单独一个定义：AddToDataDefinition 遇到未实现的 SimVar 会整体失败，
 * 混进 DEF_FLIGHT 会连累位置/姿态等核心遥测（旧版模拟器缺变量时全部罢工）。
 * AUX 失败只影响可选字段，主遥测照常。 */
#define DEF_FLIGHT_AUX  7
#define REQ_FLIGHT_AUX  7
/* AI 飞机 ATC ID 写入（呼号标签：MSFS 内置机模标签显示的就是 ATC ID） */
#define DEF_AI_ATCID    8
/* IniBuilds A350 面板灯光 LVar（可选）。
 * **必须从 DEF_FLIGHT 主定义里拆出来**：MSFS 2020 的 SimConnect 不认
 * `(L:..., number)` 这种 calculator 变量名，AddToDataDefinition 虽然返回
 * S_OK，但 SimConnect 会在解析定义时抛 NAME_UNRECOGNIZED，并从发包里
 * 剔除这些字段（7 个 double = 56 字节），导致主遥测包长不匹配被整包丢弃
 * —— 连带 TITLE / ATC TYPE 读不到，本机机型自动识别彻底失效。
 * 拆开后：主包长度固定，LVar 读不到只影响 A350 灯光覆盖。 */
#define DEF_INI_LIGHTS  9
#define REQ_INI_LIGHTS  9
/* AI 灯光总线（LIGHT ON STATES 掩码写入）。
 * 为什么需要它：按 ObjectID 发 `*_LIGHTS_ON/OFF` 事件在 MSFS 上对注入 AI
 * 不一定生效（事件默认作用于用户机），而模拟器的 AI 逻辑还会按昼夜**自动
 * 点灯**——实测夜里对方上报灯光全灭，本机却看到着陆灯亮着。总线掩码是
 * 权威状态，能把它按回去。与事件通道互为备份，任一可用即可。 */
#define DEF_AI_LIGHTS   10
/* AI 发动机燃烧位（GENERAL ENG COMBUSTION:1..4）。
 * 为什么需要它：AICreate 出来的 AI 飞机**引擎默认就是运转的**，只写油门
 * 杆不会熄火 —— 对方冷舱停着，本机却在听它怠速；对象一旦被重建，声音
 * 立刻从头再来一遍，听起来就是"一卡一卡"。把燃烧位按对端 engines 掩码
 * 写下去，才是真正的引擎开关。 */
#define DEF_AI_ENGINE   11
/* AI 探针回读（存活 + 部件生效性验证）。
 * 探针原本只用 DEF_AI_POS 读回位置判"死对象/冻结"。但 SimConnect 的
 * SetDataOnSimObject **只确认"请求已排入"**（HRESULT S_OK 不代表生效，
 * 见 players.h 探针注释）——燃烧位/灯光掩码写下去到底有没有被 AI 接受，
 * 只有读回来才知道。探针里带上 GENERAL ENG COMBUSTION:1..4 与
 * LIGHT ON STATES：漂移即"写入被模拟器无视/盖回"，触发立刻重写并在
 * 连续漂移时升级到 K 事件兜底。注册失败退回 DEF_AI_POS（仅存活探针）。 */
#define DEF_AI_PROBE    12

/* AI 飞机位置写入结构。**字段顺序必须与 ai_define_position() 完全一致**，
 * 否则 SetDataOnSimObject 会报 SIZE_MISMATCH。
 * 全部用 FLOAT64 以便直接写 double，免去 float/double 转换误差。 */
typedef struct {
    double latitude;      /* degrees */
    double longitude;     /* degrees */
    double altitude;      /* feet */
    double pitch;         /* degrees */
    double bank;          /* degrees */
    double heading;       /* degrees, true */
    double on_ground;     /* 1 = 在地面（0/1） */
    double velocity_x;    /* ft/s，机身右向 */
    double velocity_y;    /* ft/s，机身垂直 */
    double velocity_z;    /* ft/s，机身前向 */
    double vel_body_x;    /* 兼容：同上（部分 SU 需要 VELOCITY BODY 而非 WORLD） */
    double vel_body_y;
    double vel_body_z;
} AiPoseRaw;

/* AI 部件写入结构。字段顺序必须与 datadefs_register_ai_parts() 一致。
 * 全部 FLOAT64；灯走 DEF_AI_LIGHTS 掩码 + TransmitClientEvent 双通道。 */
typedef struct {
    double gear_handle;       /* Bool 0/1 */
    double flaps_left;        /* Percent Over 100, 0..1 */
    double flaps_right;       /* Percent Over 100, 0..1 */
    double spoilers;          /* Percent Over 100, 0..1 */
    double throttle[4];       /* Percent Over 100, 0..1，按引擎掩码 */
} AiPartsRaw;

/* LIGHT ON STATES 掩码写入（INT32，单位 Mask）。
 * 位定义与读取侧一致：0 NAV 1 BEACON 2 LANDING 3 TAXI 4 STROBE 8 LOGO。 */
typedef struct {
    long light_mask;
} AiLightsRaw;

/* 发动机燃烧位写入（INT32 × 4，0/1）。 */
typedef struct {
    long combustion[4];
} AiEngineRaw;

/* 探针回读结构。头部两字段与 AiPoseRaw 的 latitude/longitude 偏移一致
 * （漂移检测共用同一段解析），尾部是部件生效性回读：燃烧位/灯光掩码/
 * 襟翼/扰流板 —— 都是"写下去后有没有被 AI 接受"的直接证据。
 * ⚠️ 必须 pack(1)：SimConnect 回包按声明顺序**紧排**（见 datadefs.c
 * FlightAuxPkt 注释），自然对齐会给 long[4] 后补 4 字节填充（8+8+16+4
 * =36 实际字节 vs sizeof=40），尺寸门控永远不过。追加字段时同步更新
 * datadefs_register_ai_probe() 的声明顺序。 */
#pragma pack(push, 1)
typedef struct {
    double latitude;        /* degrees */
    double longitude;       /* degrees */
    long   combustion[4];   /* GENERAL ENG COMBUSTION:1..4，0/1 */
    long   light_mask;      /* LIGHT ON STATES（LT_BIT_* 位定义） */
    double flaps;           /* TRAILING EDGE FLAPS LEFT PERCENT，0..1 */
    double spoilers;        /* SPOILERS HANDLE POSITION，0..1 */
    char   atc_id[32];      /* ATC ID（String32）—— 呼号标签的数据源 */
} AiProbeRaw;               /* 紧排 8+8+16+4+8+8+32 = 84 字节 */
#pragma pack(pop)

/* 本机数据快照（从 SIMOBJECT_DATA 解析出的原始值，未做协议换算） */
typedef struct {
    int    valid;                 /* 至少收到过一帧 */
    double lat_deg, lon_deg;
    double alt_msl_ft;            /* 真高（PLANE ALTITUDE） */
    double alt_agl_ft;            /* 离地高（PLANE ALT ABOVE GROUND） */
    double alt_indicated_ft;      /* 座舱高度表 */
    double pitch_deg, bank_deg;
    double heading_mag_deg, heading_true_deg;
    double gs_kt, ias_kt, vs_fpm;
    /* 位置保真（见 docs/位置保真-三家对拍与整改.md）：
     *   vel_wx/vy/wz  MSFS 世界速度（ft/s；世界轴 X=北、Y=上、Z=东）。
     *                 真实速度向量，用于 `^` 包——比"地速×航向"合成准，
     *                 侧风/大迎角时方向才是对的。
     *   press_alt_ft 压力高度（PRESSURE ALTITUDE），`@` 第 10 字段
     *                 （压力高−真高）的基准，不能用指示高度冒充。
     * 三个速度 + 压力高度都走 AUX 定义：DEF_FLIGHT 主包有 780/724 字节
     * 硬校验，不能随便加字段。 */
    double vel_wx, vel_wy, vel_wz;
    double press_alt_ft;
    int    com1_mhz1000, com2_mhz1000, com3_mhz1000;
    int    com1_stby_mhz1000, com2_stby_mhz1000, com3_stby_mhz1000;
    /* 发射/接收选择（语音通讯关键状态）。XVoice 用 PILOT/COPILOT TRANSMITTER
     * TYPE + COM TRANSMIT:n 判"飞行员在哪个频率讲话"，MConnect 对齐这套。
     * com_status 对齐 swift（VATSIM 客户端）：COM STATUS:n 枚举
     *   0=OK 1=不存在 2=断电 3=故障 —— 只有 0 的台才真正可用，
     *   transmit/receive 都要 && status==0（swift 同款逻辑）。 */
    int    com_transmit[3];       /* COM TRANSMIT:1..3，各台是否在发（0/1） */
    int    com_status[3];         /* COM STATUS:1..3（0=OK，非 0 = 该台不可用） */
    int    pilot_xmit_type;       /* PILOT TRANSMITTER TYPE: 0=COM1 1=COM2 2=COM3 */
    int    copilot_xmit_type;     /* COPILOT TRANSMITTER TYPE，同上 */
    int    com_receive_all;       /* COM RECEIVE ALL：是否全收 */
    int    audio_panel_on;        /* ELECTRICAL MASTER BATTERY（音频面板供电） */
    /* 辅助遥测（DEF_FLIGHT_AUX，失败时恒 0）：收听与扩展灯光 */
    int    aux_valid;             /* AUX 定义注册+收到过数据 */
    int    com_recv[3];           /* COM RECEIVE:1..3（音频面板收听，0/1） */
    char   flight_id[32];         /* ATC FLIGHT NUMBER（Mode-S 航班标识） */
    int    light_logo, light_wing, light_recog, light_cabin;
    unsigned light_mask;          /* LIGHT ON STATES 位掩码（AUX）。
                                  * 位：0 NAV 1 BEACON 2 LANDING 3 TAXI 4 STROBE
                                  * 6 RECOGNITION 7 WING 8 LOGO 9 CABIN。
                                  * 深度机模只维护这个总线，逐灯 Bool 恒 false。 */
    int    transponder;           /* 4 位八进制码（如 1234） */
    int    xpdr_state;            /* 0=Off 1=Stby 2=Test 3=On 4=Alt 5=Ground */
    int    xpdr_ident;            /* IDENT 脉冲进行中（TRANSPONDER IDENT:1） */
    int    on_ground;
    /* 起落架 0=收起 1=放下，四个来源取最大值：
     *   GEAR TOTAL PCT EXTENDED（系统状态，默认机维护）
     *   GEAR ANIMATION POSITION:0..2 / 100（机模动画，Fenix 等 WASM 起落架
     *     只写这个，TOTAL 恒 0 —— CSN7412 实测）
     *   GEAR HANDLE POSITION（手柄 Bool，swift 的本机起落架上报来源；
     *     部分机模连动画都不维护标准 SimVar，只剩手柄可信） */
    double gear_ratio;            /* 0=收起 1=放下 */
    double flaps_ratio;           /* 0..1 */
    double throttle_ratio;        /* 0..1（1 号发动机） */
    double spoilers_ratio;        /* 0..1 */
    int    light_landing, light_taxi, light_nav, light_beacon, light_strobe;
    int    num_engines;
    double n1_pct[4];             /* 各发 N1（%），不足 4 发填 0 */
    int    eng_on[4];             /* 各发燃烧标志（GENERAL ENG COMBUSTION:1..4）。
                                  * swift 的引擎开关判定来源：N1 只对涡轮机有效，
                                  * 活塞机 N1 恒 0 —— 只看 N1 会把活塞机全部
                                  * 上报成发动机关闭。on = combustion || N1>5。 */
    char   title[256];            /* 机型容器标题（TITLE） */
    char   livery_name[256];      /* LIVERY NAME（2024 涂装名，含注册号 token） */
    char   atc_id[32];            /* 尾号（ATC ID） */
    char   atc_airline[32];       /* 航司（ATC AIRLINE） */
    char   atc_model[32];         /* ATC MODEL（常为机型名而非 ICAO） */
    char   atc_type[16];          /* ATC TYPE（标准 ICAO 机型代码，如 B738/A320）。
                                  * swift 对远端机型的 ICAO 匹配首选来源；
                                  * 本机识别链里排在 TITLE 反查之后、ATC MODEL 之前 */
    char   icao_type[16];         /* 由 catalog 反查得到的 ICAO 机型代码 */
    int    parking_brake;
} FlightRaw;

extern FlightRaw g_flight;

/* 注册本机飞行数据定义并发起周期请求（sc_open 之后调用）。返回 0 成功。 */
int  datadefs_init(void);

/* 注册 AI 位置写入定义。返回 0 成功。 */
int  datadefs_register_ai(void);

/* 注册应答机模式写入定义（反向控制用，可写 SimVar TRANSPONDER STATE）。 */
int  datadefs_register_xpdr(void);

/* 注册辅助遥测定义（flight_id / COM RECEIVE / 扩展灯光）。
 * 可选：失败（旧版模拟器缺变量）只影响这些字段，返回 -1 不影响主遥测。 */
int  datadefs_register_aux(void);

/* 注册 IniBuilds A350 灯光 LVar 定义（可选，见 DEF_INI_LIGHTS 说明）。
 * 与主遥测完全隔离：MSFS 2020 不认 LVar 变量名时只报一次异常，
 * 主飞行数据（含机型识别）照常工作。返回 -1 仅表示灯光覆盖不可用。 */
int  datadefs_register_ini_lights(void);

/* 注册 AI 飞机 ATC ID 写入定义（呼号标签）。 */
int  datadefs_register_ai_atcid(void);

/* 写 AI 飞机 ATC ID（= 呼号）。MSFS 内置"机模标签"（辅助选项里的
 * 飞机标签）显示的就是 ATC ID —— 设成呼号后用户开启标签即可看到呼号。
 * 返回 0 成功。 */
int  datadefs_write_ai_atcid(DWORD object_id, const char* callsign);

/* 注册 AI 部件写入定义。失败时返回 -1，调用方应禁用部件渲染而不是崩溃。 */
int  datadefs_register_ai_parts(void);

/* 把 canonical 部件状态填成 AiPartsRaw。
 * throttle_ratio：远端油门 0..1；<0 = 未上报（运转引擎用 0.8 兜底）。
 * rpm_known/eng_rpm：对端 ACC 转速百分比（rpm_pct，0..100）——已知该发
 * 优先用推导油门（swift 已验证"AI 不能直写转速，接收端写油门杆"）。 */
void datadefs_fill_ai_parts(AiPartsRaw* out, int gear_down,
                            int flaps_pct, int spoilers_out,
                            unsigned engines_mask, int engine_count,
                            double throttle_ratio,
                            unsigned rpm_known, const double* eng_rpm);

/* 注册 AI 灯光总线写入定义（DEF_AI_LIGHTS）。返回 0 成功。 */
int  datadefs_register_ai_lights(void);

/* 注册 AI 发动机燃烧位写入定义（DEF_AI_ENGINE）。返回 0 成功。 */
int  datadefs_register_ai_engine(void);

/* 注册 AI 探针回读定义（DEF_AI_PROBE：位置 + 燃烧位 + 灯光掩码）。
 * 失败返回 -1，调用方退回 DEF_AI_POS（仅存活探针，无部件回读）。 */
int  datadefs_register_ai_probe(void);

/* LIGHT ON STATES 掩码（LT_BIT_*）→ 本项目 6 位灯掩码（bit0 beacon…bit5
 * logo）。lights_to_mask 的逆变换，探针回读比对用；机模自设的
 * RECOG/WING/CABIN 位忽略。 */
unsigned datadefs_lights_from_mask(long mask);

/* 写 AI 对象的 LIGHT ON STATES 掩码。位按 LT_BIT_* 约定。
 * 返回 0 成功；非 0 = 该 SimVar 对 AI 对象不可写（调用方应停用本通道）。 */
int  datadefs_write_ai_lights(DWORD object_id, unsigned mask);

/* 写 AI 对象的发动机燃烧位（engines_on 位0..3 = 1..4 号发）。 */
int  datadefs_write_ai_engines(DWORD object_id, unsigned engines_on,
                               int engine_count);

/* 处理 SIMCONNECT_RECV_SIMOBJECT_DATA（由派发回调转交）。 */
void datadefs_on_simobject_data(const void* pkt, DWORD cbData);

/* 应答机状态：按当前机型档案用 LVar 覆盖标准 SimVar 的读取值。
 * 标准 SimVar TRANSPONDER STATE 只有默认机维护，深度机模（FBW/Fenix/A220）
 * 会一直报 0=Off，导致"写成功但界面显示没生效"。在 on_simobject_data 里调用。 */
void datadefs_apply_profile_xpdr(void);

/* 换机型时调用：清掉旧的 LVar 读取表达式，下次读取重新注册。 */
void datadefs_reset_profile_reads(void);

/* 构建 flight_data JSON 行（写入 out）。 */
void datadefs_build_flight_json(char* out, int size);

/* 发动机台数记忆（按 ICAO 机型码，进程内有效）。
 *
 * `NUMBER OF ENGINES` 在 WASM 机模未就绪/重载飞机会给 0；台数是机型属性，
 * 同一机型本进程读到过真值后就不该再报"未知"。生产路径在 ICAO 识别后自动
 * 调用 remember；clear 仅供测试。 */
void datadefs_remember_engines(const char* icao, int n);
void datadefs_clear_engine_memo(void);

/* 供 players.c 使用：把 AiPoseRaw 填成当前要写入的值（角度/速度换算集中在此）。
 * has_vel=1 时 vel_*_ms 为协议轴系真实速度（m/s，+东/+上/+南，roster `^` 携带）；
 * has_vel=0 时退回"地速×航向/俯仰"合成（平飞/下降时会失真，见实现注释）。 */
void datadefs_fill_ai_pose(AiPoseRaw* pose, double lat, double lon, double alt_ft,
                           double heading_deg, double pitch_deg, double bank_deg,
                           double gs_kt, int on_ground,
                           int has_vel, double vel_east_ms, double vel_up_ms,
                           double vel_south_ms);

/* 当前模拟是否已进入飞行（RequestSystemState "Sim" / SimStart/SimStop）。 */
int  datadefs_sim_running(void);

/* 设置"是否在飞行中"，由 SimStart/SimStop 事件与 1Hz "Sim" 状态兜底调用。
 * 只在值真的变化时置脏标记，主循环用 take 取走并推 flight_status 报文。 */
void datadefs_set_flight_active(int active);
/* 返回 -1=刚退出飞行、1=刚进入飞行、0=无变化；读取后清脏标记。 */
int  datadefs_take_flight_active_change(void);

/* 本机机型 ICAO（catelog 反查后填入 g_flight.icao_type 的结果）。 */
const char* datadefs_icao(void);

/* 推导"飞行员当前发射台"，返回 0..2（COM1..3），-1 = 未选中/未知。
 *
 * 为什么需要交叉验证：`PILOT TRANSMITTER TYPE` 在部分机型上没实现（恒为 0），
 * 直接信它会把"实际在 COM3 讲话"误报成 COM1 —— 语音通讯里这是严重错误
 * （管制听到的频率和客户端显示的对不上）。因此同时看 `COM TRANSMIT:n`：
 *   只有一台在发       → 以它为准（最可信）
 *   多台同时为真       → 取枚举指定的那台（枚举可靠时）
 *   都没在发           → 报枚举值（面板选了台但没按 PTT）
 *   两者都不可用       → -1
 * 抽成纯函数是为了能脱离模拟器做单元测试。 */
int datadefs_derive_pilot_xmit(const int com_transmit[3], int raw_enum);

/* 处理 SIMCONNECT_RECV_SYSTEM_STATE（"Sim" 状态）。 */
void datadefs_on_system_state(const void* pkt);

/* 收到 SimConnect "AircraftLoaded" 事件（SC_RECV_ID_EVENT_FILENAME）：
 * path 是当前加载的 aircraft.cfg 完整路径（可能是 \ 分隔的 Windows 路径）。
 * 解析其 [FLTSIM.N] / [GENERAL] 的 atc_id，作为注册号的 fallback ——
 * 权威来源是 SimVar LIVERY NAME；2024 模块化飞机给的事件路径常是 preset cfg，
 * 而 SimVar ATC ID 也常被用户改成标点来防覆盖涂装注册号，二者都不可信。 */
void datadefs_on_aircraft_loaded(const char* cfg_path);

/* 注册 LIVERY NAME 字符串 SimVar 读取（可选，失败不影响主遥测）。 */
void datadefs_register_livery_name(void);
/* 换机模 / 换涂装 / 1Hz 兜底：重新请求一次 LIVERY NAME。
 * 不能重复调注册函数（AddToDataDefinition 是追加语义）。 */
void datadefs_refresh_livery_name(void);

/* 距上一帧有效 flight_data 的秒数（-1 = 从未收到过）。
 * 主循环据此检测 SimConnect 断线：模拟器重启后管道断开，
 * CallDispatch 不再投递数据，但进程还活着、socket 还连着，
 * 若不检测就会一直把最后已知坐标（可能接近 0,0）当实时数据上报，
 * 且 AI 创建全部失败（0xc000014b = STATUS_PIPE_BROKEN）。 */
double datadefs_frame_age(void);

/* 连接重建后重置本地快照（valid/标题/缓存），让下一帧重新走
 * "first flight frame" / 机型重识别流程。不碰 SimConnect 本身。 */
void datadefs_session_reset(void);

#endif /* MCONNECT_DATADEFS_H */