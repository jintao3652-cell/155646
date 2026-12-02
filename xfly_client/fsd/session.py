"""FSD 高层会话：连接握手、登录、位置上报、保活、文本/METAR/机型事件。
- 每 5s 上报位置 @ 包，每 60s 发送保活 ping
"""

from __future__ import annotations

import collections
import json
import math
import os
import threading
import time
from typing import Callable, Optional

from . import packet as pk
from ..aircraft_profile import AircraftParts, SERVER_LIGHT_KEYS, SOURCE_FSD
from ..logutil import redact
from .auth import FsdAuthState
from .link import FsdLink, SERVER_CALLSIGN
from .parser import ParsedPacket, parse, try_get_simdata

STATE_DISCONNECTED = "Disconnected"
STATE_CONNECTING = "Connecting"
STATE_WAIT_LOGIN = "WaitLogin"
STATE_ONLINE = "Online"

POSITION_INTERVAL = 5.0
INTERIM_POSITION_INTERVAL = 1.0   # #SB VI 中间位置（swift 1s）
VISUAL_POSITION_INTERVAL = 0.2    # ^ 视觉位置（swift 200ms）
KEEPALIVE_INTERVAL = 60.0
# Euroscope SIMDATA 订阅（§12.2）：登录完成后向伪呼号 @94835 发一次请求，
# 服务器随后推送 SIMDATA 数据行。XFLYSIM_NO_SIMDATA=1 可关闭。
SIMDATA_ENABLED = os.environ.get("XFLYSIM_NO_SIMDATA", "0") != "1"

# —— swift fsdclient.h 定时器/速率参数（docs/FSD_PROTOCOL.md §13）——
SEND_QUEUE_INTERVAL = 0.010             # c_sendFsdMsgIntervalMsec：发送队列处理周期
PENDING_CONNECTION_TIMEOUT = 7.5        # PendingConnectionTimeoutMs：登录挂起超时
POSITION_TIME_OFFSET_MS = 6000          # c_positionTimeOffsetMsec：@ 位置预估时间偏移
INTERIM_POSITION_TIME_OFFSET_MS = 1500  # c_interimPositionTimeOffsetMsec：高频流偏移
MAX_OFFSET_TIMES = 6                    # c_maxOffsetTimes：每呼号保留的间隔样本数

# 登录包对齐同账号 swift 客户端 643（默认关）。
#
# 2026-12-01 18:33 真机（同 cid=3090 同机双开）：服务器把 swift 3090TEXT 的
# 登录包广播给我们：`#AP3090TEXT:SERVER:***:***:1:1:16`
#   swift: #AP3090TEXT:SERVER:***:***:1:1:16  (protocol=1, simtype=16, 空 real_name)
#   ours:  #APA321:SERVER:***:***:1:9:16:n    (protocol=9, simtype=16, real_name=n)
# simtype 本就相同；真正的差异只有 protocol=1 vs 9 和 real_name 空 vs n。
# 早期记的 1:1:11 来自另一版 swift 643，套到本机一直被 $ER 004 拒，方向错了。
# 站点里 swift 的 name=cid(3090) 而 ours name=n，也印证站点读登录包字段。
# 本开关只替换登录包的 protocol 与 real_name（simtype 保持 16），其它不动。

# 完整克隆同账号 swift 643（默认关）：登录 proto=1/simtype=11/空名 +
# PI 只发 EQUIPMENT 单键 + ACC engines 保留对象形状。三项一次对齐，
# 用于验证"服务器按客户端类型/报文形态分支解析 ACC"这一最后的假设。
CLONE_643 = os.environ.get("XFLYSIM_CLONE_643") == "1"

# 2026-12-01 18:39 实测：protocol=1 登录后服务器立即回
# `$ERserver:unknown:004`，站点在线列表里查不到该呼号 —— 会话根本没建立。
# 日志里的 `< #AP3090TEXT:…:1:1:16` 是服务器广播给其他客户端的包（我方接收），
# 不是服务器接受的登录请求原文，不能照抄。默认恢复 protocol=9。
# XFLYSIM_LOGIN_SWIFT=1 可强制再试（仅用于 A/B）。
LOGIN_SWIFT_STYLE = (
    os.environ.get("XFLYSIM_LOGIN_SWIFT") == "1" or CLONE_643
)
SWIFT_LOGIN_PROTOCOL = 1
# 2026-12-01 18:33 同机 swift 3090TEXT 上线时，服务器广播的登录包原文
# （client-0.0.2 日志 1590 行）：`#AP3090TEXT:SERVER:***:***:1:1:16`
# → protocol=1 / simtype=16 / 无 real_name，站点 engines 有值。
# 旧记录 `1:1:11` 来自另一版 swift 643，套到本机一直被 $ER 004 拒；
# 本机 simtype 本就是 16（ ours `1:9:16:n`），唯一未试的变量是 protocol。
SWIFT_LOGIN_SIMTYPE = 16

# 只改登录包的 simtype 字段，protocol 保持本站要求的 9（1:1:11 会被 $ER 004
# 拒）。2026-12-01 11:50：ACC 已与 swift 逐字节相同、点对点送达采集器，
# 站点仍 null；同场 swift 与本机唯一剩下的系统性差异就是 simtype（11 vs 16）。
# 服务端采集器很可能按客户端类型分支决定是否采纳 ACC。
LOGIN_SIMTYPE_OVERRIDE = os.environ.get("XFLYSIM_SIMTYPE", "").strip()

# 地面时把 PBH 的 pitch/bank 钳为 0（默认关）。
#
# 2026-11-30 21:36 决定性现场：同账号 643（swift）站点坐标有值、
# pbh=4191914（0x003FF6AA，pitch 字段 0）；我们坐标全 null、
# pbh=4290774698（0xFFC006AA，pitch 字段 -1 占满 bit22-31，
# 有符号 int32 = -4192598）。两家 heading/bank/pitch 解码几乎相同，
# 唯一差异就是 pitch 的 -1 让 PBH 溢出符号位。疑似服务器按有符号解析
# 位置包 → 判非法 → 连带丢弃整个动态会话（坐标 + ACC 三字段）。
PBH_FLAT_ON_GROUND = os.environ.get("XFLYSIM_PBH_FLAT", "1") != "0"

# 机模配置 ACC 上报（swift CTokenBucket 同参数）
ACFG_CAPACITY = 10          # 桶容量（突发上限）
ACFG_REFILL_INTERVAL = 5.0  # 每 5s 补 1 token（≈1 条/5s）
ACFG_BROADCAST_TO = "@94836"
# **全量 ACC 同时发给服务器本体**。
#
# 为什么需要：站点的 `aircraft.engines` 只可能来自 ACC（PI 里没有 engines ——
# swift 的 `PlaneInformation::toTokens()` 只发 EQUIPMENT/AIRLINE/LIVERY 三对），
# 而 PI 我们是发给 `SERVER` 的、ACC 过去只发 `@94836` 广播地址。实测站点上
# equipment/airline/livery 有值、engines 恒 null，正好是"发给 SERVER 的通道
# 生效、只发广播的通道没被采纳"的形状。
#
# 只重播全量（登录/60s/对端请求）才走这条，增量仍只发 @94836，流量可忽略；
# 若服务器不认这个目标（回 004），`_maybe_disable_unsupported` 会自动关掉。
ACFG_SERVER_TARGET = "SERVER"
# swift 发送方式 A/B 开关（默认关）。
#
# 同场 DKH7630 / CSN5890 的线上报文与我们的唯一差异：
#   PI 只有 EQUIPMENT/AIRLINE/LIVERY 三对（无 ENGINES=、无 REG=）；
#   ACC 的 engines 值是对象 `{"1":{"on":true}}`，不是布尔；
#   ACC 只发 `@94836`，从不直发 SERVER。
# 打开后三处同时生效，用于一次性排除"私有服务器按槽/按其 schema 取字段"。
SWIFT_MODE = os.environ.get("XFLYSIM_SWIFT_MODE") == "1"
# ===== 完全按 swift 3090TEXT 报文行为重构上报（XFLYSIM_SWIFT_EXACT=1）=====
# 2026-12-01 同 FSD 双开抓包基准：swift 3090TEXT 与本机 SJX110 同 CID 3090、
# ACC 报文逐字节完全相同，但站点 swift engines 有值、本机 null。唯一系统性
# 差异在会话层——swift 只发 `@` 位置包 + **应答式** PI/ACC，从不主动广播；
# 本机每轮主动推 PI 到 SERVER/@94836 + 广播 ACC。该开关一次性对齐：
#   1. PI/ACC 只在收到请求时点对点应答（不主动广播 SERVER/@94836）
#   2. 只发 `@` 位置包，不发 ^ / #SB VI
# ⚠️ 登录包**不**克隆：实测 `#AP…:1:1:11` 后服务器回 $ER 004 Syntax error
#    （本地状态仍显示 Online，但服务器未建会话 → 站点查不到该呼号）。
#    原登录包 `1:9:16:<name>` 才能正常上线。
SWIFT_EXACT = os.environ.get("XFLYSIM_SWIFT_EXACT") == "1"

# 采集器 PIR 应答时，同步把全量 ACC 点对点回给请求者。
#
# 2026-12-01 11:35 站点 A321 记录：equipment/airline/livery 有值（PIR→PI 应答
# 被采纳），但 gearDown=false / onGround=false / lights 全 false —— 全是默认
# 值，即采集器一条 ACC 都没收到。SWIFT_EXACT 把 ACC 也切成纯应答后，采集器
# 只发 PIR、从不问 ACC，于是整个部件区（含 engines）永远停在缺省。
# swift 同场 engines 有值，说明它在 PIR 时应答 PI 的同时把 ACC 一起送了过去
# （swift→atis_collector 的点对点包在我们这侧看不到）。
# 默认在 SWIFT_EXACT 下开；XFLYSIM_ACC_ON_PIR=0 可关，=1 可在其它模式强制开。
_acc_on_pir_env = os.environ.get("XFLYSIM_ACC_ON_PIR")
ACC_ON_PIR = (SWIFT_EXACT if _acc_on_pir_env is None else _acc_on_pir_env == "1")

# 诊断 A/B：完全关闭 `^` 视觉位置 + `#SB VI` 中间位置，只保留 `@` 位置包。
# 2026-12-01 抓包：同场 swift 643（engines 有值）从不发 VI/`^`，只发 `@`。
# 本机每 200ms 一条 `^` + 1s 一条 VI —— 会话级唯一未对齐项。
NO_VISUAL_POS = (os.environ.get("XFLYSIM_NO_VISUAL") == "1" or SWIFT_EXACT)

# 是否额外把 ACC 直发 SERVER 目标（默认关）。
#
# 2026-11-30 真机日志（打包 client-0.0.2，ol.xflysim.com:6809）给的三条硬事实：
#   1. 本服务器对 `$CQ<cs>:SERVER:ACC:…` 不回执、也不报错，15:25~15:30 我们
#      连发 6 条形状完全正确的全量，站点 engines 仍是 null；
#   2. 同一台服务器上 engines 有值的客户端（swift/vPilot 系，如 CSC1123 /
#      CXA2983 / CKJ4090）一律**只发 `@94836` 广播**，没人发 SERVER；
#   3. `$ER 004` 只跟 `^` 视觉位置相关（15:32:11 实测归因），与 ACC 无关。
# 结论：站点采集端吃的是 `@94836` 广播流。SERVER 那条属于"发得对但没人收"，
# 留着只会让自己的 004 归因变糊。要复现旧行为做 A/B 时置 XFLYSIM_ACC_SERVER=1。
ACC_SEND_TO_SERVER = os.environ.get("XFLYSIM_ACC_SERVER") == "1" and not SWIFT_MODE

# 是否在每条 ACC 后附带一条「嵌套 engines」形状（`config.aircraft.engines`）。
#
# 2026-11-30 18:43 实测：发了伴随报文，站点 engines 仍是 null → 这台服务器
# **不**从嵌套层取 engines，该实验已否证。默认关，保留开关只用于以后再验。
ACC_NEST_ENGINES = (
    os.environ.get("XFLYSIM_ACC_NEST", "0") != "0" and not SWIFT_MODE
)

# 诊断用：伴随报文把扁平 engines **替换**为 config.aircraft.engines，
# 而不是额外追加第 8 个键（追加会被白名单整包丢弃，2026-11-30 那次实验无效）。
ACC_NEST_ONLY = os.environ.get("XFLYSIM_ACC_NEST_ONLY") == "1" and not SWIFT_MODE

# 是否把 ACC 额外投递一份给 atis_collector 本人（默认关）。
#
# 2026-11-30 20:28 的最后一个未测变量：同服务器上 engines 有值的
# DKH7630/CSN5890 把 ACC 发成点对点（`…:SJX110:ACC:…`），而我们只发
# `@94836` 广播地址。采集器 atis_collector 只向我们发 PIR 问 PI（日志
# 里 7 次），从不问 ACC —— 我们回了 PI 所以身份字段正常，但它并没收到
# 我们任何一条 ACC，站点 engines 只能按缺省写 null；flaps/gear 走另一条
# 通道所以正常。打开后把同一份 ACC 也发给采集器呼号，看它是否采纳。
# 令牌不足时与 SERVER 同等优先（强制发），保证首帧真值就能到达。
ACFG_ATIS_TARGET = "atis_collector"

# 诊断 A/B：把全量 ACC 额外点对点发给一个在线真实客户端（如 CES5121）。
# 2026-12-01 抓包：同场 engines 有值的 643 全靠点对点 ACC（我们请求 full →
# 它回），从不用 @94836 广播。本机只有广播 → 站点可能只采纳点对点流。
ACFG_PEER_TARGET = os.environ.get("XFLYSIM_ACC_PEER", "").strip()
ACC_SEND_TO_ATIS = os.environ.get("XFLYSIM_ACC_ATIS") == "1" and not SWIFT_MODE

# 是否把 ACC 的 engines 值保留为对象形状 `{"1":{"on":true}}`。
#
# 2026-12-01 18:51 用户给出的同机 swift 成功上报原文（站点 engines 有值）：
#   "engines": {"2": {"on": true}, "1": {"on": true}}
# 即对象形状 + on:true。本机此前默认发 `{"1":true}` 布尔（无 on 字段），
# 这是与成功样本最基础、也是唯一从未干净对齐过的差异。
# 2026-11-30 20:44 现场：643/DKH7630/CSN5890 都是对象形状且 engines 有值。
# 之前的对象形状测试混在 swift_mode 里且 on:false（地面未开车），变量不干净。
# 现默认开；XFLYSIM_ACC_ENGINE_OBJ=0 可回退布尔形状做 A/B。
ACC_ENGINE_OBJECT_SHAPE = (
    os.environ.get("XFLYSIM_ACC_ENGINE_OBJ", "1") != "0" or CLONE_643
) and not SWIFT_MODE

# ACC 的 engines 值是否统一报 on=true（默认**关**，上报桥给的真实状态）。
#
# 2026-12-01 20:47 现场纠正：上一轮为了绕过"全 false 掩码疑似无效"而把
# 默认值改成强制 on，导致 MSFS2024 地面已关车（桥发 on:false）时站点仍显示
# on:true。站点同场 AXM2376 的 engines 就是 `{"1":{"on":false},...}`，
# 证明全 false 掩码完全能入库；真正让 engines 变 null 的是 `is_full_data`
# 键（已默认剥离）与 rpm_pct，而不是 on 值。
# 默认保留桥的真实状态；XFLYSIM_ACC_ENGINE_ON=1 可恢复旧强制行为（仅 A/B）。
ACC_ENGINE_FORCE_ON = os.environ.get("XFLYSIM_ACC_ENGINE_ON", "0") == "1"

# 引擎值是否带 rpm_pct（默认关）。
#
# swift 源码的 CAircraftEngine 序列化确实产出 `{"on":bool,"rpm_pct":int}`，
# 但本站点采集器对 ACC 的嵌套对象按严格白名单解析：多一个 rpm_pct 会让
# engines 整块变 null。2026-12-01 19:45 同机 A/B 现场：
#   我方 {"1":{"on":true,"rpm_pct":0}}   → 站点 engines=null
#   KNA1123 {"1":{"on":false}}           → 站点 engines 有值（on:false）
# 用户给出的成功样本也无 rpm_pct。默认只发 on；XFLYSIM_ACC_ENGINE_RPM=1
# 可在别的（完整 VATSIM）服务器上打开。
ACC_ENGINE_RPM_PCT = (
    os.environ.get("XFLYSIM_ACC_ENGINE_RPM") == "1"
    and os.environ.get("XFLYSIM_ACC_ENGINE_NORPM", "0") == "0"
)

# 是否让 PI:GEN 省略 ENGINES= 与 REG= 两个键（默认关，即发 ENGINES=<n>）。
#
# 2026-11-30 20:49 决定性现场：站点 engines 有值的三家客户端，PI 原文全部
# 不带 ENGINES= 键 —— 643 只有 `EQUIPMENT=A320`（单键）；CSN5890 三键；
# DKH7630 三键。而 engines 恒 null 的三家（SJX110/CPA841/CES5121，都是
# 自研客户端）PI 都带 `ENGINES=2` 占第 4 槽。相关性 3:3 完全吻合，且
# 643 单键 EQUIPMENT 就能让站点写入 equipment 与完整 engines，说明站点
# 对 engines 的入库来自 ACC，PI 里的 ENGINES=<n> 反而会覆盖/干扰它。
#
# 与 SWIFT_MODE 的区别：后者同时改 ACC 形状/目标/PI，变量不干净且上次
# PI 只发一轮就被停、站点查得太早；本开关**只动 PI 的这两个键**。
#
# 2026-12-01 19:10 严格对齐 swift 源码：swift `PlaneInformation::toTokens()`
# （src/core/fsd/planeinformation.cpp:15-37）只发 EQUIPMENT/AIRLINE/LIVERY
# 三键，**无任何代码路径产生 ENGINES= 或 REG=**。站点上所有 engines 有值的
# 客户端 PI 都符合这一形状。现默认省略；XFLYSIM_PI_KEEP_ENGINES=1 可回退到
# 旧的五键形状（EQUIPMENT/AIRLINE/LIVERY/ENGINES/REG）。
PI_OMIT_ENGINES = (
    os.environ.get("XFLYSIM_PI_KEEP_ENGINES", "0") == "0" and not SWIFT_MODE
)

# ACC 是否携带 `is_full_data` 键（默认**不发**）。
#
# 2026-12-01 20:00 同机 A/B（唯一变量，站点实时查询）：
#   `{"config":{"engines":{"1":{"on":true},"2":{"on":true}}, ...其余五键,
#     "is_full_data":true}}`  → 站点 engines=null、lights 全 false
#   `{"config":{"engines":{"1":{"on":true},"2":{"on":true}}, ...其余五键}}`
#   （只去掉 is_full_data） → 站点 engines 两台 on:true、lights 与报文一致
#   `is_full_data:false` 同样不行 → 站点看的是**键是否存在**，不是值真假。
# 也就是说本站采集器把带该键的 ACC 当"整块替换"处理，engines/lights
# 反而不入库；swift 的周期性 `@94836` 增量本来就不带这个键。
# 默认从所有出站 ACC 中剥掉该键；`XFLYSIM_ACC_FULL_FLAG=1` 可恢复旧行为。
ACC_SEND_FULL_FLAG = os.environ.get("XFLYSIM_ACC_FULL_FLAG", "0") == "1"

# 是否在桥还没送来真实部件数据时跳过「最小全量占位 ACC」（默认关，即发）。
#
# 2026-11-30 21:00 现场：上线瞬间先发两条
#   `{"config":{"engines":{"1":false,"2":false},"is_full_data":true}}`
# （只有 engines + is_full_data 两键，lights/onGround 全无），随后同一秒才发
# 带齐七键的真值全量。但站点最终存下的是**占位值**：engines/lights/onGround
# 三个字段全停在初值，只有 flapsPct/gearDown 被后续真值覆盖。即占位那条
# 把站点字段钉死了，真值的对象形状 engines 覆盖不上去。
# 对照 643（swift，站点三个字段全对）：它从不发占位，第一条就是真值全量。
# 打开后：没有真实部件帧时一条 ACC 都不发（PI 照常），等桥的真值到达再发，
# 让站点第一次写入的就是正确值。仅用于 A/B 诊断，默认关闭。
ACC_NO_PLACEHOLDER = (
    os.environ.get("XFLYSIM_ACC_NO_PLACEHOLDER") == "1" and not SWIFT_MODE
)

# 我们声明的客户端能力（CAPS 应答）。ACCONFIG 是 ACC 的前提：
# swift/vPilot 系只有在对方声明 ACCONFIG=1 时才给它发机模配置。
CAPABILITIES = ("ATCINFO=1", "SECPOS=1", "MODELDESC=1", "ONGOINGCOORD=1",
                "INTERIMPOS=1", "VISUPDATE=1", "ACCONFIG=1")

# 登录后机型信息（PI）与机模配置（ACC）的重发节奏。
# 原因：登录（#AP）与首条 PI/ACC 几乎同时发出，服务器此时可能还没建立好
# 该呼号的会话，会把它们丢掉；而位置 @ 是每 5s 一包，所以看起来"只有位置
# 正常、equipment/airline/gear/onGround 一直为 null"。登录确认后再补发，
# 并周期性重发，保证最终一定生效。
ACFG_INFO_RETRY_DELAYS = (2.0, 6.0, 12.0)

# 是否在 LIVERY 中附带当前实际尾号，例如 `SWIFT_A685-D-AIKI`。
# swift 的完整格式是 `SWIFT_L<涂装库id>A<机型库id>M<模型库id>`；本项目没有
# swift 的涂装/模型数据库，算不出真实的 L/M，只能给出 `A<id>`。
#
# ⚠️ 2026-11-29 起默认 **关闭**：XFlySim 服务器对 LIVERY 的 `A<id>` 反查
# 使用严格形状（纯 `SWIFT_A<id>`）。带 `-B-8493` 尾号后缀时整条 aircraft
# 段会被静默丢弃 —— equipment/airline/livery/engines 四个字段一起变 null，
# 且服务器不回 $ER。尾号走 `REG=` 键，站点 registration 字段照样有值。
# 只有确认某台服务器容忍后缀时才切回 True（旧日志里的 `SWIFT_A672-B-8493`
# 就是这条路径踩坑留下的）。
LIVERY_INCLUDE_REGISTRATION = False

# A/B：LIVERY 强制为同机 swift 的完整格式 `SWIFT_L<涂装id>A<机型id>M<模型id>`。
# 2026-12-01 18:33 同机 swift 3090TEXT 的 PI：
#   `#SB3090TEXT:A321:PI:GEN:EQUIPMENT=C750:LIVERY=SWIFT_L271A2465M69965`
# 站点它的 engines/lights/onGround 全有值；我们的 `SWIFT_A2509` 三项全默认。
# 服务器可能用完整 L/M 段反查机型的部件配置。设此值（例如
# XFLYSIM_LIVERY=SWIFT_L271A2465M69965）做单变量 A/B。
LIVERY_OVERRIDE = os.environ.get("XFLYSIM_LIVERY", "").strip()

# 2026-12-01：MSFS2024 涂装注册号（写在 aircraft.cfg 的 atc_id 里）必须直接
# 作为 LIVERY 上报。A/B（AB_LIVERY=B-1234）已证明站点接受纯注册号 LIVERY，
# 且这正是 swift 等客户端显示涂装号的形态。`SWIFT_A<id>` 只是本项目的机型
# 库 id，站点把它当作 livery 原样存了 → 显示 SWIFT_A672 而不是 B-6236。
# 有有效注册号时优先用它；没有时退回 SWIFT_A<id>（老行为，保底不丢机型）。
# XFLYSIM_LIVERY_REG_ONLY=0 可关掉，回到纯 SWIFT_A<id>。
LIVERY_REGISTRATION_ONLY = os.environ.get("XFLYSIM_LIVERY_REG_ONLY", "1") != "0"

# 真正的服务器采集器呼号特征。只有这类请求者的 PIR 应答会被服务器采纳为
# aircraft 字段；普通玩家请求 PIR 时不能覆盖 `_last_pi_requester`，否则
# 换机型后 PI 会发给普通玩家，站点机型停在登录时的旧值/null。
PI_COLLECTOR_HINTS = ("collector", "atis", "atis_collector")


def is_pi_collector(callsign: str) -> bool:
    """判断 PIR 请求者是否为服务器采集器（大小写不敏感）。"""
    cs = (callsign or "").strip().lower()
    return bool(cs) and any(h in cs for h in PI_COLLECTOR_HINTS)


class FsdSession:
    def __init__(self, host: str, port: int, callsign: str, cid: str,
                 credential: str, real_name: str, simulator_type: int,
                 auth_client_id: int = pk.CLIENT_ID,
                 auth_key: str = pk.AUTH_KEY) -> None:
        self._link = FsdLink(host, port)
        self.callsign = callsign
        self.cid = cid
        self.credential = credential
        self.real_name = real_name
        self.simulator_type = simulator_type
        self._auth = FsdAuthState()
        self._auth.init(auth_client_id, auth_key)

        self.aircraft_icao = "A320"
        self.aircraft_name = ""     # 桥上报的机模名（引擎数库外反查的第二把钥匙）
        self.airline_icao = ""
        self.livery_icao = ""
        self.registration = ""      # 本机尾号（PI 的 LIVERY/REG= 扩展字段）
        self.engines = 0            # 发动机数量（PI 的 ENGINES= 扩展键；0 = 未知）
        self.measured_engines = 0   # 桥实测台数（_ensure_engines 的权威输入）

        self.state = STATE_DISCONNECTED

        self._lat = 0.0
        self._lon = 0.0
        self._alt_ft = 0
        self._gs_kt = 0
        self._corr_ft = 0
        self._pbh = 0
        self._xpdr_mode = "S"
        self._squawk = "2000"
        self._has_fix = False
        self._heading_deg = 0.0
        self._alt_agl_ft = -1.0
        self._vs_fpm = 0.0
        self._on_ground = False
        self._gear_deploy = 0.0
        # ---- 位置保真（见 docs/位置保真-三家对拍与整改.md）----
        # 速度向量（m/s，+东/+上/+南）与角速度（rad/s）；冻结时强制清零。
        self._vel_ms = (0.0, 0.0, 0.0)
        self._rates_rad = (0.0, 0.0, 0.0)
        self._vel_valid = False
        self._sim_paused = False
        self._sim_replay = False
        # 前轮实际转角（度）。桥没给时用 gear_deploy 的 0/1 兜底：
        # 1.0 度在视觉上就是直轮，不会把前轮掰歪。
        self._nose_gear_deg = 0.0

        # 服务器不一定支持 ^ / #SB VI；收到 004 Syntax error 时按最近发送的
        # 报文类型自动关闭，避免 5Hz 错误刷屏。
        self._visual_pos_disabled = NO_VISUAL_POS
        self._interim_pos_disabled = NO_VISUAL_POS
        self._last_visual_sent = 0.0
        self._last_interim_sent = 0.0
        self._last_syntax_log_at = 0.0

        self._send_lock = threading.Lock()
        # swift：所有出站报文先入队，由独立发送线程按 10ms 周期批量出队
        # （sendQueuedMessage / c_sendFsdMsgIntervalMsec）。发送线程未运行时
        # （单测、connect 之前的直发）退回同步路径，保持可观察行为不变。
        self._send_queue: "collections.deque[str]" = collections.deque()
        self._send_qlock = threading.Lock()
        self._send_gen = 0            # 会话代数：防旧发送线程摸到新连接
        self._sender_thread: Optional[threading.Thread] = None
        self._login_since = 0.0
        self._rehosting = False   # $XX Rehost 进行中（swift m_rehosting）
        # Ref T297 位置时间偏移：每呼号最近 6 次位置包到达间隔（@6000/高频1500）
        self._offset_times: dict = {}
        self._last_position_fix: dict = {}
        self._time_offset_ms: dict = {}
        self._offset_lock = threading.Lock()
        self._stop = threading.Event()
        self._reporter: Optional[threading.Thread] = None

        self._link.on_line = self._on_line
        self._link.on_disconnected = self._on_socket_down
        self._link.on_error = lambda exc: self._log(f"[fsd] {exc}")

        # 回调
        self.on_log: Optional[Callable[[str], None]] = None
        self.on_state_changed: Optional[Callable[[str], None]] = None
        self.on_error_text: Optional[Callable[[str], None]] = None
        self.on_no_flight_plan: Optional[Callable[[], None]] = None
        self.on_text_received: Optional[Callable[[str, str], None]] = None
        self.on_metar_received: Optional[Callable[[str], None]] = None
        self.on_plane_info_requested: Optional[Callable[[str, str], None]] = None
        self.on_plane_info_received: Optional[Callable[
            [str, str, list[str], str], None]] = None
        self.on_flight_plan_received: Optional[Callable[
            [str, str, list[str], str], None]] = None
        self.on_position_packet: Optional[Callable[[ParsedPacket], None]] = None
        self.on_socket_down_event: Optional[Callable[[], None]] = None
        # 登录完成（STATE_ONLINE）回调：模型层在这里立刻重推完整 roster。
        # 断线重连后只有 1~5s 窗口，不能等 1Hz 推送 tick。
        self.on_online: Optional[Callable[[], None]] = None
        self.on_aircraft_config_received: Optional[Callable[[str, dict], None]] = None
        # Euroscope SIMDATA 数据行（§12.2；SimData，位置+部件+机型涂装）
        self.on_simdata_received: Optional[Callable[[object], None]] = None

        # 机模配置 ACC：上次发送（全量基准）、令牌桶、全量快照
        self._acfg_last_sent: Optional[dict] = None
        self._acfg_full: Optional[dict] = None
        self._acfg_tokens = ACFG_CAPACITY
        self._acfg_refill_at = time.monotonic()
        # 令牌桶会被两个线程用：桥线程（增量部件）与上报线程（全量重播）。
        # `tokens -= 1` 这类读改写不加锁会丢令牌/超额放行，顺手锁上。
        self._acfg_lock = threading.Lock()
        # 服务器是否接受"直发 SERVER 的 ACC"（收到 004 自动关，见
        # `_maybe_disable_unsupported`）
        self._acfg_server_ok = True
        # 004 降级后的重探时刻：永久关掉 SERVER 通道会让 engines 本会话
        # 再也不更新（误归因时尤其致命）。到点重新开启并试发一次全量。
        self._acfg_server_retry_at = 0.0
        self._last_acc_server_sent = 0.0
        self._last_acc_payload = ""     # 上一条发往 SERVER 的 ACC 原文（$ER 归因）
        self._last_pi_sent = 0.0     # 最近一次 PI 上线时刻（004 归因用）
        self._last_pi_audit = ""     # [report] 自检行去重

        # 机型信息/机模配置的重发调度（见 ACFG_INFO_RETRY_DELAYS）
        self._info_next_at = 0.0
        self._info_retries = 0
        self._info_acked = False   # 是否已收到服务器消息（判定登录完成）
        # 最近一次向我们发 PIR 的呼号（通常是服务器采集器 atis_collector）。
        # XFlySim 服务器只从对它的 PIR 应答里采纳机型；切换机模后需要把新 PI
        # 也发给它，否则服务器记录会一直停在登录时的旧机型。
        self._last_pi_requester = ""

    # ---------- 生命周期 ----------

    def connect(self, timeout: float = 5.0) -> None:
        self._set_state(STATE_CONNECTING)
        self._stop.clear()
        self._link.connect(timeout)
        self._log(f"[fsd] connected {self._link.host}:{self._link.port}")
        self._set_state(STATE_WAIT_LOGIN)
        self._login_since = time.monotonic()
        # swift：连接时清空发送队列并启动 10ms 发送线程；登录挂起超时用
        # PendingConnectionTimeoutMs×1.25 的单次定时检查（pendingTimeoutCheck）
        with self._send_qlock:
            self._send_queue.clear()
        self._send_gen += 1
        gen = self._send_gen
        if self._sender_thread is None or not self._sender_thread.is_alive():
            self._sender_thread = threading.Thread(
                target=self._send_queue_loop, args=(gen,),
                name="fsd-sender", daemon=True)
            self._sender_thread.start()
        threading.Thread(target=self._pending_timeout_check,
                         name="fsd-pending-check", daemon=True).start()
        # 复位机模配置上报状态（新会话重新累计）
        self._acfg_last_sent = None
        self._acfg_full = None
        self._acfg_tokens = ACFG_CAPACITY
        self._acfg_refill_at = time.monotonic()
        self._info_next_at = 0.0
        self._info_retries = 0
        self._info_acked = False
        self._last_pi_requester = ""
        self._acfg_server_ok = True
        self._acfg_server_retry_at = 0.0
        self._last_acc_server_sent = 0.0
        self._last_acc_payload = ""     # 上一条发往 SERVER 的 ACC 原文（$ER 归因）
        self._last_pi_sent = 0.0
        self._last_pi_audit = ""
        # 新连接重新探测（服务器可能不同）
        self._visual_pos_disabled = NO_VISUAL_POS
        self._interim_pos_disabled = NO_VISUAL_POS
        self._last_visual_sent = 0.0
        self._last_interim_sent = 0.0
        self._last_syntax_log_at = 0.0
        if LOGIN_SWIFT_STYLE:
            # 对齐同账号 swift 643 的登录包（protocol=1/simtype=11/空名）。
            # 只影响登录包本身，位置/PI/ACC 仍按原逻辑上报。
            self._log(f"[fsd] login swift-style proto={SWIFT_LOGIN_PROTOCOL} "
                      f"simtype={SWIFT_LOGIN_SIMTYPE}")
            self._send(pk.add_pilot(self.callsign, self.cid, self.credential,
                                    pk.NETWORK_RATING, SWIFT_LOGIN_PROTOCOL,
                                    SWIFT_LOGIN_SIMTYPE, "",
                                    omit_real_name=True))
        else:
            simtype = (int(LOGIN_SIMTYPE_OVERRIDE) if LOGIN_SIMTYPE_OVERRIDE.isdigit()
                       else self.simulator_type)
            if simtype != self.simulator_type:
                self._log(f"[fsd] login simtype override {self.simulator_type} -> {simtype}")
            self._send(pk.add_pilot(self.callsign, self.cid, self.credential,
                                    pk.NETWORK_RATING, pk.PROTOCOL_REVISION,
                                    simtype, self.real_name))

    def start_reporting(self) -> None:
        self._set_state(STATE_ONLINE)
        # 登录完成即通知模型层重推 roster（含断线期间保留的位置/机型），
        # 与 PI/ACC 的首包调度相互独立；重连路径必须走这里。
        if self.on_online:
            self.on_online()
        # 订阅 Euroscope SIMDATA 流（swift 在登录流程里发一次同样的请求）。
        # 只依赖已建立的连接，与 PI/ACC 的退避调度互不影响。
        if SIMDATA_ENABLED:
            self._send(pk.simdata_request(self.callsign))
            self._log("[fsd] SIMDATA subscribe -> @94835")
        # 2 秒后再发首轮 PI/ACC（此时服务器多半已完成登录），随后按退避重发。
        # SWIFT_EXACT：swift 不主动推 PI/ACC，设为极大值让循环不再触发，
        # 只保留对 PIR / {"request":"full"} 的应答。
        self._info_next_at = (time.monotonic() + 1e9 if SWIFT_EXACT
                              else time.monotonic() + ACFG_INFO_RETRY_DELAYS[0])
        self._reporter = threading.Thread(
            target=self._report_loop, name="fsd-reporter", daemon=True)
        self._reporter.start()

    def disconnect(self, wait: float = 0.2) -> None:
        try:
            if self._link.connected:
                self._send(pk.delete_pilot(self.callsign, self.cid))
                time.sleep(wait)
                # 发送线程可能已随连接状态停摆，close 前把队列全部排空，
                # 确保 $DP（及存量报文）真正上线。
                self._flush_send_queue()
        except Exception:
            pass
        self._stop.set()
        self._link.close()
        self._set_state(STATE_DISCONNECTED)

    # ---------- 发送 ----------

    def _send(self, line: str) -> None:
        if not line or not self._link.connected:
            return   # 空报文不发送（plane_info 机型未知时返回空串）
        if line.startswith("^"):
            self._last_visual_sent = time.monotonic()
        elif line.startswith("#SB") and ":VI:" in line:
            self._last_interim_sent = time.monotonic()
        elif line.startswith("#SB") and ":PI:" in line:
            # 004 归因必须区分 PI 与 ACC：服务器拒绝 ENGINES=/LIVERY= 时
            # 也会回 004，旧实现把它误判成"ACC 直发 SERVER 不支持"，
            # 永久关掉 ACC 的 SERVER 通道 → engines 从此恒 null。
            self._last_pi_sent = time.monotonic()
        # swift：报文一律入队，发送线程按 10ms 周期出队；线程不在时同步直发
        with self._send_qlock:
            self._send_queue.append(line)
        if self._sender_thread is None or not self._sender_thread.is_alive():
            self._drain_send_queue()

    def _send_direct(self, line: str) -> None:
        with self._send_lock:
            try:
                self._link.send(line)
                self._log(f"> {redact(line)}")
            except Exception as exc:
                self._log(f"[fsd] send failed: {exc}")

    def _drain_send_queue(self) -> None:
        """swift sendQueuedMessage() 的出队节奏：

        每次 1 条起步；队列 >5/10/20/30 条时逐级多出 1 条；
        >50 条按积压严重度批量再出 10/20/30 条。
        """
        with self._send_qlock:
            size = len(self._send_queue)
            batch = 1
            if size > 5:
                batch += 1
            if size > 10:
                batch += 1
            if size > 20:
                batch += 1
            if size > 30:
                batch += 1
            if size > 50:
                batch += 10 if size <= 75 else (20 if size <= 100 else 30)
            for _ in range(batch):
                if not self._send_queue:
                    break
                self._send_direct(self._send_queue.popleft())

    def _flush_send_queue(self) -> None:
        """反复按 swift 节奏出队直到排空（断线前确保 $DP 上线）。"""
        for _ in range(1000):
            with self._send_qlock:
                if not self._send_queue:
                    return
            self._drain_send_queue()

    def _send_queue_loop(self, gen: int) -> None:
        while (gen == self._send_gen and not self._stop.is_set()
               and self._link.connected):
            time.sleep(SEND_QUEUE_INTERVAL)
            try:
                self._drain_send_queue()
            except Exception as exc:
                self._log(f"[fsd] send queue: {exc}")

    def _pending_timeout_check(self) -> None:
        """swift pendingTimeoutCheck()：登录挂起（未收到 #AP 应答）超过
        PendingConnectionTimeoutMs(7.5s) → 断开。swift 在 7.5s×1.25 处单次
        定时触发检查，这里对齐同一节奏。"""
        time.sleep(PENDING_CONNECTION_TIMEOUT * 1.25)
        self._pending_timeout_check_now()

    def _pending_timeout_check_now(self) -> None:
        if self._stop.is_set() or not self._link.connected:
            return
        if self.state != STATE_WAIT_LOGIN:
            return
        age = time.monotonic() - self._login_since
        if age < PENDING_CONNECTION_TIMEOUT:
            return
        self._log("[fsd] timeout on pending connection")
        if self.on_error_text:
            self.on_error_text(
                f"登录挂起超时（{PENDING_CONNECTION_TIMEOUT:g}s 无登录应答），已断开")
        self.disconnect()

    def send_text(self, to: str, message: str) -> None:
        self._send(pk.text_message(self.callsign, to, message))

    def send_frequency_text(self, mhz: float, message: str) -> None:
        self._send(pk.text_message(self.callsign, pk.freq_to_target(mhz), message))

    def request_metar(self, station: str) -> None:
        self._send(pk.metar_request(self.callsign, station))

    def _effective_livery(self) -> str:
        """站点 LIVERY：有涂装注册号时直接用注册号，否则退回 swift A<id>。

        2026-12-01 定案：站点 `aircraft.livery` 应该显示飞机注册号（B-6236），
        而不是本项目的 swift 机型库 id（SWIFT_A672）。A/B 实测纯注册号 LIVERY
        可被站点正常接受并入库；MConnect 现在从 SimVar LIVERY NAME 提取
        注册号（2024 的 SimVar ATC ID 常被改成标点，不可信）。

        优先级：
          1. XFLYSIM_LIVERY 强制覆盖（A/B 用）；
          2. 有效注册号（LIVERY_REGISTRATION_ONLY，默认开）→ 纯注册号；
          3. swift 机型库 A<id>（老兜底，机型反查仍走 EQUIPMENT/ICAO）。
        """
        if LIVERY_OVERRIDE:
            return LIVERY_OVERRIDE
        reg = (self.registration or "").strip()
        if reg and LIVERY_REGISTRATION_ONLY:
            return reg
        from .. import aircraft_db
        lv = self.livery_icao or aircraft_db.swift_livery(self.aircraft_icao)
        if lv and reg and LIVERY_INCLUDE_REGISTRATION:
            return f"{lv}-{reg}"
        return lv

    def _ensure_engines(self) -> int:
        """`engines` 为 0 时逐级兜底到"能识别机型就给得出台数"。

        桥（XConnect/MConnect）在"机型还没加载完"的帧里会报
        `engine_count=0`，旧代码只在 `eng > 0` 时才写回 → 站点 `engines`
        永远缺这一项。现在走 `aircraft_db.resolve_engines`：
        实测 → 机型库精确记录 → 机模名反查 → 机型族前缀表。

        这条链路**必须**在 `_pi_line()` 与 `_broadcast_full_aircraft_config()`
        之前跑完：PI 的第 4 槽位与 ACC 的 `engines` 掩码都依赖它的返回值，
        返回 0 就意味着两条通道同时为 null。
        """
        if self.engines > 0:
            return self.engines
        try:
            from .. import aircraft_db
            # 旧实现只传 icao：库外 designator（如 A350-900）拿不到台数，
            # 即使机模名能反查、桥实测有值也照样返回 0 → PI 的 ENGINES=0、
            # ACC 掩码缺席 → 站点 engines 恒 null。与 report_identity 的
            # 四级兜底对齐，把 name / measured 一起传下去。
            n, _src = aircraft_db.resolve_engines(
                self.aircraft_icao or "", getattr(self, "aircraft_name", "") or "",
                int(getattr(self, "measured_engines", 0) or 0))
        except Exception:                  # 机型库异常不能拖垮上报
            try:
                n = int(getattr(self, "measured_engines", 0) or 0)
            except (TypeError, ValueError):
                n = 0
        if n > 0:
            self.engines = int(n)
        return self.engines

    def _pi_line(self, to: str) -> str:
        self._ensure_engines()
        airline = self.airline_icao
        if not airline:
            # 线级最后一道防线：配置/界面没给航司时按呼号前缀补。
            # 缺 AIRLINE 的 PI 会让站点 aircraft.airline 恒 null。
            from ..report_identity import airline_from_callsign
            airline = airline_from_callsign(self.callsign)
        line = pk.plane_info(self.callsign, to, self.aircraft_icao,
                             airline, self._effective_livery(),
                             self.registration, self.engines,
                             swift_mode=SWIFT_MODE,
                             omit_engines=PI_OMIT_ENGINES,
                             equipment_only=CLONE_643)
        self._audit_pi(line)
        return line

    def _audit_pi(self, line: str) -> None:
        """机型上报自检：内容变化时打一行 `[report]`，便于和站点 JSON 对照。

        只在内容变化时打（三个目标地址共用同一内容），切换机模/尾号才出现，
        不会刷屏。缺失项会带 `⚠ missing=` 前缀，下次出问题一眼定位是哪个字段。
        """
        body = line.split(":PI:GEN:", 1)[1] if ":PI:GEN:" in line else line
        if not body or body == self._last_pi_audit:
            return
        self._last_pi_audit = body
        pairs = [kv for kv in body.split(":") if "=" in kv]
        expected = ("EQUIPMENT", "AIRLINE", "LIVERY") if SWIFT_MODE else (
            "EQUIPMENT", "AIRLINE", "LIVERY", "ENGINES")
        missing = [k for k in expected
                   if not any(p.startswith(k + "=") for p in pairs)]
        # `ENGINES=0` 虽然保住了槽位，但站点仍按 null/0 显示 —— 自检必须
        # 如实报出来，否则日志看着"四字段齐全"，问题被掩盖。
        if any(p == "ENGINES=0" for p in pairs) and "ENGINES" not in missing:
            missing.append("ENGINES")
        # 带呼号：`tools/verify_site_aircraft.py` 靠它把本地发放与站点记录对齐
        text = f"[report] {self.callsign} PI " + " ".join(pairs)
        if missing:
            text += f" ⚠ missing={','.join(missing)}"
        self._log(text)

    def send_capabilities(self, to: str) -> None:
        """CAPS 应答：声明支持 ACC（`ACCONFIG=1`）。

        swift/vPilot 系的约定是"对方声明 ACCONFIG=1 才给它发机模配置"；
        我们不声明，对端就没必要发、服务器也可能据此决定是否采纳我们发的
        ACC（`aircraft.engines` 的唯一来源）。
        """
        self._send(pk.caps_response(self.callsign, to, CAPABILITIES))

    def send_plane_info(self, to: str) -> None:
        """PIR 应答（PI:GEN）。

        ⚠️ 必须带 swift 格式的 `LIVERY=SWIFT_A<id>`：XFlySim 服务器按**位置**
        用第 3 个键（LIVERY）反查机型。若 livery 为空，后面的 `ENGINES=`
        会被顶到 LIVERY 的位置，服务器解析不出机型 → **整条 aircraft 段被
        丢弃**（equipment/airline/livery/engines 全 null）。
        这正是 `atis_collector`（服务器采集器）请求 PIR 后我方应答导致
        equipment 一直为 null 的原因。
        """
        self._send(self._pi_line(to))

    def send_plane_info_fsi(self, to: str) -> None:
        # 末位 model 串是自由描述（"DLH A359 B-1234"）：带上尾号，让 FSInn 系
        # 客户端（以及回读该串的我们）也能拿到注册号
        model = f"{self.airline_icao} {self.aircraft_icao} {self.registration}".strip()
        self._send(pk.plane_info_fsi(self.callsign, to, self.aircraft_icao,
                                     self.airline_icao, model))

    def send_plane_info_request(self, to: str) -> None:
        """机型信息请求（swift/xPilot 系应答 PI:GEN，含机型+航司+涂装）。"""
        self._send(pk.plane_info_request(self.callsign, to))

    def send_plane_info_request_fsi(self, to: str) -> None:
        """FSInn 系机型信息请求（应答 FSIPI，含航司+机型+模型串）。"""
        self._send(pk.plane_info_request_fsi(self.callsign, to))

    def send_aircraft_info(self, to: str = "SERVER") -> None:
        """机型/设备信息推送（#SB PI:GEN），模拟器机型变化时向服务器更新 equipment。

        `LIVERY` 用 **swift 格式**（`SWIFT_A<id>`），因为 XFlySim 服务器
        是从这个字段反查机型的 —— 见 `packet.plane_info` 的说明。
        尾号单独走 `REG=`，不再占用 LIVERY。

        这里**每次现算**而不是缓存一份，是为了避免机型变化时
        `LIVERY` 与 `EQUIPMENT` 不同步（曾因此让服务器把整条 PI 丢掉）。

        ⚠️ XFlySim 服务器**只从对服务器采集器（atis_collector）的 PIR 应答**
        里采纳 aircraft 信息；直接发给 `SERVER` 的 PI 不会更新站点记录。
        因此这里在发给 SERVER 的同时，也发给最近一次发 PIR 的采集器和
        `@94836` 广播地址——切换机模后才能让服务器把 equipment 更新过来
        （否则会一直停在登录时的旧机型）。
        """
        if SWIFT_EXACT:
            # swift 从不主动推 PI；equipment 靠对采集器 PIR 的应答
            # （send_plane_info）写入，那条路径不受影响。
            return
        self._send(self._pi_line(to))
        if to.upper() == "SERVER":
            self._send(self._pi_line(ACFG_BROADCAST_TO))
            req = (self._last_pi_requester or "").strip()
            if req and req.upper() not in ("SERVER", ACFG_BROADCAST_TO.upper()):
                self._send(self._pi_line(req))

    def request_aircraft_config(self, target: str) -> None:
        """向对端请求全量机模配置（$CQ...:ACC:{"request":"full"}）。

        对方会回一条带 is_full_data=true 的 ACC；用于晚加入时补齐
        远端灯光/襟翼/起落架等部件（增量广播可能错过了）。
        """
        self._send(pk.aircraft_config_request(self.callsign, target))

    def request_flight_plan(self, target: str) -> None:
        """向服务器查询某呼号的缓存飞行计划（$CQ ...:SERVER:FP:<target>），
        服务器以 $FP 应答（含机型），用于远程玩家机型识别兜底。"""
        self._send(pk.client_query_fp(self.callsign, target))

    # ---------- 飞行计划 ----------

    def send_flight_plan(self, flight_type: str = "I",
                         aircraft: str | None = None,
                         cruise_speed: str = "450",
                         dep_airport: str = "", plan_time: str = "0000",
                         actual_time: str = "0000", cruise_alt: str = "FL350",
                         dest_airport: str = "",
                         enroute_h: int = 0, enroute_m: int = 0,
                         fuel_h: int = 2, fuel_m: int = 0,
                         alt_airport: str = "", remarks: str = "",
                         route: str = "") -> None:
        self._send(pk.flight_plan(
            self.callsign, flight_type,
            aircraft or self.aircraft_icao, cruise_speed,
            dep_airport, plan_time, actual_time, cruise_alt,
            dest_airport, enroute_h, enroute_m, fuel_h, fuel_m,
            alt_airport, remarks, route))

    # ---------- 飞行状态 ----------

    def update_flight_state(self, lat: float, lon: float, alt_true_ft: int,
                            gs_kt: int, pitch_deg: float, bank_deg: float,
                            heading_deg: float, corr_ft: int,
                            xpdr_mode: str, squawk: str,
                            on_ground: bool = False,
                            alt_agl_ft: float = -1.0, vs_fpm: float = 0.0,
                            gear_deploy: float = 0.0,
                            vel_ms: tuple = (0.0, 0.0, 0.0),
                            rates_rad: tuple = (0.0, 0.0, 0.0),
                            vel_valid: bool = False,
                            paused: bool = False,
                            replay: bool = False,
                            nose_gear_deg: float | None = None) -> None:
        self._lat = lat
        self._lon = lon
        self._alt_ft = alt_true_ft
        self._gs_kt = gs_kt
        self._pbh = pk.encode_pbh(pitch_deg, bank_deg, heading_deg, on_ground,
                                  flat_on_ground=PBH_FLAT_ON_GROUND)
        self._corr_ft = corr_ft
        self._xpdr_mode = xpdr_mode
        self._squawk = squawk
        self._heading_deg = heading_deg
        self._alt_agl_ft = alt_agl_ft
        self._vs_fpm = vs_fpm
        self._on_ground = on_ground
        self._gear_deploy = gear_deploy
        # 速度向量/角速度：只在"模拟器真的在推进"时采信。
        # 冻结（暂停/回放）时模拟器会把 local_v* 停在最后一帧，照抄出去就是
        # 给对端一个"还在飞"的错误依据 —— xPilot 用零速包、vPilot 3.1.0 用
        # "Zero out velocities when paused"，都是同一个修法。
        #
        # vel_valid=False（桥没采到速度）：**退回"地速×航向"合成**，而不是
        # 报零速。零速会被对端当成"它停住了"，比一个近似的方向更糟。
        if paused or replay:
            self._vel_ms = (0.0, 0.0, 0.0)
            self._rates_rad = (0.0, 0.0, 0.0)
            self._vel_valid = True          # "确实没在动"，这是可信的零
        else:
            self._vel_ms = tuple(vel_ms)
            self._rates_rad = tuple(rates_rad)
            self._vel_valid = bool(vel_valid)
        self._sim_paused = bool(paused)
        self._sim_replay = bool(replay)
        if nose_gear_deg is not None:
            # 桥给了真实前轮转角就用它（xPilot 同款字段）；坏值忽略
            v = float(nose_gear_deg)
            if -90.0 < v < 90.0:
                self._nose_gear_deg = v
        self._has_fix = True

    def clear_fix(self) -> None:
        """数据源（桥）断开：停位置上报。

        `@`/`#SB VI`/`^` 都以 _has_fix 为闸。桥断开后模拟器数据不再更新，
        继续上报等于把最后已知位置每 5s 广播一次 —— 对端会看到一架永远
        停在原地的"僵尸飞机"。桥重连后的第一帧飞行数据会重新置位。"""
        self._has_fix = False

    # ---------- 机模配置 ACC 上报（swift 机制） ----------

    def _acfg_take_token(self) -> bool:
        """令牌桶限速：容量 10、每 5s 补 1 token（懒补充）。

        ⚠️ **必须把不足一个周期的余量留在 `_acfg_refill_at` 里**。
        旧实现每次调用都 `_acfg_refill_at = now`，把不足 5s 的余量抹掉：
        只要两次取令牌的间隔 < 5s（飞行中灯/起落架/油门一直在变，这是常态），
        `int(间隔/5)` 恒为 0 → **桶在开局 10 个令牌用完后永不回血**，
        之后的 ACC 增量全被丢弃，对端从此看不到灯光/起落架变化。
        正确做法：只把"整周期"推进到 refill_at，余量继续累计。
        """
        now = time.monotonic()
        lock = getattr(self, "_acfg_lock", None)
        if lock is None:                       # 测试里 __new__ 出来的实例
            lock = threading.Lock()
            self._acfg_lock = lock
        with lock:
            elapsed = now - self._acfg_refill_at
            add = int(elapsed / ACFG_REFILL_INTERVAL)
            if add > 0:
                self._acfg_tokens = min(ACFG_CAPACITY, self._acfg_tokens + add)
                if self._acfg_tokens >= ACFG_CAPACITY:
                    # 桶满：不累计"欠账"，否则下次会瞬间放出一串
                    self._acfg_refill_at = now
                else:
                    self._acfg_refill_at += add * ACFG_REFILL_INTERVAL
            if self._acfg_tokens <= 0:
                return False
            self._acfg_tokens -= 1
            return True

    # 兼容旧调用点；唯一真源在 aircraft_profile。
    _SERVER_LIGHT_KEYS = frozenset(SERVER_LIGHT_KEYS)
    _BOOL_KEYS = frozenset({
        "gear_down", "spoilers_out", "on_ground", "is_full_data",
    })

    @staticmethod
    def _norm_parts(parts) -> dict:
        """模拟器原始部件 → FSD ACC 增量 schema。

        归一化在 aircraft_profile.AircraftParts 完成：三态布尔、9 灯别名、
        1..n 发、flaps 0..100、NaN/Inf 丢弃；这里只做服务器 6 灯裁剪。
        显式带 is_full_data=False，与 swift toIncrementalJson() 契约一致。
        """
        return AircraftParts.from_raw(parts, source=SOURCE_FSD).to_incremental_json()

    @staticmethod
    def _acfg_dump(payload: dict) -> Optional[str]:
        """序列化成线上 JSON，**键按字母序**（sort_keys）。

        swift 用 Qt 的 QJsonObject 序列化，键天然是排序的：
        `{"config":{"engines":…,"flaps_pct":…,"gear_down":…,"is_full_data":…,
        "lights":…,"on_ground":…,"spoilers_out":…}}`

        我们原来是插入序（`is_full_data` 打头）。JSON 语义上等价，但服务器是
        私有实现，2026-11-30 真机一直拿不到 engines（站点恒 null），而
        与参考客户端唯一的剩余差异就是这个键序 —— 服务器若用字符串/前缀
        匹配取字段，插入序会取不到。改成排序输出，做到与 swift 逐字节同构。
        """
        try:
            return json.dumps(payload, separators=(",", ":"),
                              sort_keys=True, allow_nan=False)
        except ValueError:
            return None

    # XFlySim FSD 服务器 ACC 的**严格键集**，与 swift / vPilot 线上报文逐键一致：
    #   is_full_data / lights / engines / gear_down / flaps_pct /
    #   spoilers_out / on_ground
    # 服务器按白名单解析，**多一个未知键就整块丢弃**（见 aircraft_profile 里
    # 6 灯裁剪的同一约束）。整块丢弃的表现很隐蔽：PI 的 equipment/airline/
    # livery 一切正常，只有 ACC 管的 `aircraft.engines` 恒为 null。
    #
    # 2026-11-30 站点实测反证了"冗余副本能提高命中率"的旧猜想：同一服务器
    # 上 swift（CSC2494，livery SWIFT_L1021A672M81002）与其他 XFlySim 客户端
    # engines 全都有值，只有本机恒 null；对照报文只差两个键 —— 我们多发了
    # `config.aircraft.engines` 副本和 `throttle_ratio`。两者都不在白名单里，
    # 于是每条 ACC 都被服务器整块扔掉（连 flap/on_ground 也一起没更新）。
    # 现在发送前一律按白名单裁剪，多余键永不上线。
    ACFG_CONFIG_KEYS = (
        "is_full_data", "lights", "engines", "gear_down",
        "flaps_pct", "spoilers_out", "on_ground",
    )

    @staticmethod
    def _acfg_swift_shape(cfg: dict, engine_count: int = 0,
                          swift_mode: bool = False) -> dict:
        """ACC 的线上形状：服务器严格白名单里的七个顶层键。

        权威格式就是 VATSIM ACC 文档那七个键，swift 与 vPilot 都只发这些；
        服务器严格解析，多余键会让**整条 ACC** 被丢弃。

        `engine_count` > 0 且 `engines` 缺失时（桥当前帧没给引擎状态）
        按台数补一份掩码 —— 站点 `aircraft.engines` 缺键就是 null，
        宁可先报占位让下一帧覆盖，也不要留空。

        全量 **和增量** 都必须带 `engines`（2026-11-29 收敛）：站点只在能读到
        `config.engines` 时才写 engines。但增量绝不能注入"全关"掩码 —— 那样
        襟翼或灯光的一次变化会把对端 AI 的引擎错画成关车。调用方
        （`notify_aircraft_parts`）负责在增量缺 engines 时把**上次已发的真实
        状态**填进来，这里只是兜底形状：仅在调用方也没给状态时才用全关占位。
        """
        out = {k: cfg[k] for k in FsdSession.ACFG_CONFIG_KEYS if k in cfg}
        # 站点采集器：只要 config 里出现 is_full_data（true 或 false），
        # engines 和 lights 就会停在缺省值；去掉该键后同样的部件全部落库。
        # swift 周期广播也是不带这个键的增量形状。
        if not ACC_SEND_FULL_FLAG:
            out.pop("is_full_data", None)
        eng = out.get("engines")
        if not isinstance(eng, dict) or not eng:
            n = int(engine_count or 0)
            if n > 0:
                from ..report_identity import engine_mask
                out["engines"] = engine_mask(n)
        lights = out.get("lights")
        if isinstance(lights, dict):
            # 六灯**整组**输出（缺的补 False）。swift 的 toJson() 永远带全六灯，
            # 严格解析的服务端见到缺灯的 config 会整块不采纳 —— 表现就是
            # "engines 也一起 null、flapsPct 一直是 0"，比多报一个 False 糟得多。
            out["lights"] = {k: bool(lights.get(k, False))
                             for k in SERVER_LIGHT_KEYS}
        eng = out.get("engines")
        if ACC_ENGINE_FORCE_ON and isinstance(eng, dict) and eng:
            # A/B 专用（默认关）：把全部引擎强制成 on:true。
            # 2026-12-01 20:47 证实这会让 MSFS2024 关车仍上报 ON，
            # 仅保留 XFLYSIM_ACC_ENGINE_ON=1 作旧行为回退，勿默认打开。
            out["engines"] = {
                str(k): ({"on": True, "rpm_pct": 0}
                         if (ACC_ENGINE_OBJECT_SHAPE or swift_mode)
                         and ACC_ENGINE_RPM_PCT
                         else ({"on": True} if ACC_ENGINE_OBJECT_SHAPE or swift_mode
                               else True))
                for k in eng
            }
        elif (isinstance(eng, dict) and eng and not swift_mode
                and not ACC_ENGINE_OBJECT_SHAPE):
            # 回退（XFLYSIM_ACC_ENGINE_OBJ=0）：按 VATSIM 规范压成布尔。
            out["engines"] = {
                str(k): bool(v.get("on", v.get("running", False))
                             if isinstance(v, dict) else v)
                for k, v in eng.items()
            }
        elif (isinstance(eng, dict) and eng and ACC_ENGINE_RPM_PCT):
            # 对象形状但 force_on 关（XFLYSIM_ACC_ENGINE_ON=0 A/B）：
            # 保留真实 on，仍补 swift 的 rpm_pct 默认 0。
            out["engines"] = {
                str(k): {"on": bool(v.get("on", v.get("running", False))
                                    if isinstance(v, dict) else v),
                         "rpm_pct": 0}
                for k, v in eng.items()
            }
        return out

    @staticmethod
    def _flatten_swift_acfg(cfg: dict) -> dict:
        """swift 形状 → 内部扁平形状（接收侧）。

        swift 客户端的 engines 嵌在 config.aircraft.engines、襟翼键是
        flapsDown（0..100 百分比）；内部用顶层 engines / flaps_pct。
        灯光的裸键名（beacon/landing…）由 AircraftParts 别名表处理，
        这里不重复。不修改入参。"""
        out = dict(cfg)
        ac = out.get("aircraft")
        if isinstance(ac, dict) and "engines" in ac and "engines" not in out:
            out["engines"] = ac["engines"]
        if "flaps_pct" not in out and "flapsDown" in out:
            out["flaps_pct"] = out["flapsDown"]
        return out

    def notify_aircraft_parts(self, parts: Optional[dict]) -> None:
        """飞行数据中的机模部件变化 → 全量 ACC 上报（$CQ:@94836）。

        与 swift 的**观测行为**对齐：每帧发的是带齐所有部件键的增量 config
        （**不含 `is_full_data`** —— 该键在本站会让 engines/lights 不入库，
        见 ACC_SEND_FULL_FLAG 的实测说明），而不是"只带变化字段"的差分。

        服务端按白名单严格解析：差分报文一旦少 `lights` / `flaps_pct`，
        站点那块就永远不更新（历史表现正是"engines 恒 null，flapsPct 一直是 0"）。

        变更检测仍按原始 parts 做（没变化不发），但发出去的一定是全量：
        状态由 `_acfg_full` 累积，任何一帧都不会把已知字段冲成缺省。
        """
        if not parts or not self._link.connected or self.state != STATE_ONLINE:
            return
        if SWIFT_EXACT:
            # 只更新内部最新状态供应答使用，不主动广播 ACC。
            norm = self._norm_parts(parts)
            if norm and norm != self._acfg_last_sent:
                state = dict(self._acfg_full or {})
                state.update(norm)
                self._acfg_last_sent = norm
                self._acfg_full = state
            return
        norm = self._norm_parts(parts)
        if not norm or norm == self._acfg_last_sent:
            return
        if not self._acfg_take_token():
            return
        state = dict(self._acfg_full or {})
        state.update(norm)
        # 引擎状态没变时沿用上一次的**真实**状态：既保证全量里 engines
        # 永远存在，又不会把对端 AI 的引擎错画成关车。
        eng = state.get("engines")
        if not isinstance(eng, dict) or not eng:
            last_eng = (self._acfg_full or {}).get("engines")
            if isinstance(last_eng, dict) and last_eng:
                state["engines"] = dict(last_eng)
        first_parts_frame = self._acfg_last_sent is None
        self._acfg_last_sent = norm
        self._acfg_full = state
        full = dict(state)
        full["is_full_data"] = True
        payload = self._acfg_dump(
            {"config": self._acfg_swift_shape(full, self._ensure_engines(), SWIFT_MODE)})
        if payload is None:
            return
        # 第 ② 级诊断：组装后的 ACC JSON（与插件 raw/anim 日志对照）
        self._log(f"[parts] acc json: {payload} full_flag="
                  f"{'on' if ACC_SEND_FULL_FLAG else 'off'}")
        self._send_acc(payload, granted=True)   # 令牌已在上面扣过
        if first_parts_frame:
            # 首帧部件到达：站点此时还没有任何 engines，立即再补一条同形状的
            # 全量，不等下一次 60s 重播。
            self._broadcast_full_aircraft_config()

    def _send_acc(self, payload: str, granted: Optional[bool] = None) -> None:
        """把一条 ACC 发到全部目标（SERVER 在前），并记下时刻用于 $ER 关联。

        SERVER 那条是站点 aircraft 字段的唯一来源；广播那条给对端渲染。
        发送后若紧跟一条 `$ER`，`_on_line` 会把两者关联打出来 —— 服务器拒绝
        ACC 时不会指名道姓，这个关联是唯一的线索。

        令牌只扣一次（一条 ACC = 一个节奏单位）。以前每个目标各扣一次，
        增量一次就吃掉两格，后面的变化直接被丢 —— 正是"令牌桶掐断"的老坑。
        """
        granted = self._acfg_take_token() if granted is None else granted
        for target in self._acfg_targets():
            # SERVER / atis_collector 是站点字段的两个候选通道，令牌不足也发；
            # 广播地址那条错过还能靠下一条增量补。
            priority = target == ACFG_SERVER_TARGET or (
                ACC_SEND_TO_ATIS and target == ACFG_ATIS_TARGET)
            if target == ACFG_SERVER_TARGET:
                self._last_acc_server_sent = time.monotonic()
                self._last_acc_payload = payload
            if not granted and not priority:
                continue
            self._send(pk.aircraft_config(self.callsign, target, payload))

        # 伴随一条「嵌套 engines」形状（A/B，默认开，`XFLYSIM_ACC_NEST=0` 关）。
        #
        # 2026-11-30 18:12 现场：站点在**同一秒**吃到了我们的 ACC ——
        # `flapsPct=25`、`gearDown=true` 与我们发的完全一致，但 `engines` 仍是
        # null。同一个 config 里两个键被采纳、一个不被采纳，说明不是整条被丢，
        # 而是服务器**按自己的 schema 取 engines**；而本站服务端实现
        # （`pyfsd/define/aircraft_config.py` 的模块注释）把线上形状写成
        # `{"config": {"aircraft": {"engines": …}}}` —— 嵌套那一层才是它找的位置。
        #
        # 为什么单独发一条而不是塞进主报文：主报文（七个扁平键）已经被证明能
        # 落到站点（flaps/gear 有值）。如果服务器对白名单外的键是"整条丢弃"，
        # 只丢这条伴随报文，主报文的部件不受影响；如果它忽略未知键，这条就
        # 顺手把 engines 补上。两种情况都不会把已经好的部件弄坏。
        nested = self._acfg_nested_payload(payload)
        if nested:
            for target in self._acfg_targets():
                self._send(pk.aircraft_config(self.callsign, target, nested))

    @staticmethod
    def _acfg_nested_payload(payload: str) -> Optional[str]:
        """把扁平 config 复制成「嵌套 engines」形状，作为伴随报文。

        `{"config":{"engines":…}}` → `{"config":{…,"aircraft":{"engines":…}}}`，
        其余键原样保留（这样即便服务器只认这一条，部件也不会丢）。关闭方式：
        `XFLYSIM_ACC_NEST=0`。
        """
        if not ACC_NEST_ENGINES:
            return None
        try:
            obj = json.loads(payload)
        except (TypeError, ValueError):
            return None
        cfg = obj.get("config") if isinstance(obj, dict) else None
        if not isinstance(cfg, dict):
            return None
        eng = cfg.get("engines")
        if not isinstance(eng, dict) or not eng:
            return None
        probe = dict(cfg)
        if ACC_NEST_ONLY:
            # 保持键数仍为 7：用嵌套键取代扁平键，而不是追加白名单外的键。
            probe.pop("engines", None)
        probe["aircraft"] = {"engines": eng}
        nested = FsdSession._acfg_dump({"config": probe})
        return nested if nested and nested != payload else None

    def _send_full_aircraft_config(self, to: str) -> None:
        """对端请求全量（{"request":"full"}）→ 应答完整配置。

        所有部件键一律补齐（含六灯整组）：服务端见到缺键 config 会整块
        不采纳。`is_full_data` 由 `_acfg_swift_shape()` 按 ACC_SEND_FULL_FLAG
        统一处理 —— 本站默认不带该键，否则 engines/lights 不入库。
        """
        full = dict(self._acfg_full or {})
        if not full:
            # 桥还没送来任何部件帧时，采集器的 PIR 仍必须拿到一条**七键全量 ACC**。
            # 旧实现在这里直接 return：PIR→PI 让 equipment/airline/livery 有值，
            # 但整条部件区（engines/lights/gear/onGround）永远停在缺省 → 站点
            # `aircraft.engines` 恒 null。swift 的应答永远带 parts，所以同场
            # swift 有值。台数走四级兜底，状态先给全关占位，真值帧到达后覆盖。
            if ACC_NO_PLACEHOLDER:
                return
            n = self._ensure_engines()
            if n <= 0:
                # 台数完全未知时不编造 engines，避免 null 变成长久的错误台数。
                return
            from ..report_identity import engine_mask
            full = {"engines": engine_mask(n),
                    "lights": {k: False for k in SERVER_LIGHT_KEYS},
                    "flaps_pct": 0, "gear_down": False,
                    "spoilers_out": False, "on_ground": False}
        for key in self.ACFG_CONFIG_KEYS:
            if key not in full or full[key] is None:
                if key == "lights":
                    full[key] = {k: False for k in SERVER_LIGHT_KEYS}
                elif key == "engines":
                    continue                    # 交给 engine_count 掩码兜底
                elif key == "flaps_pct":
                    full[key] = 0
                elif key != "is_full_data":
                    full[key] = False
        full["is_full_data"] = True
        payload = self._acfg_dump(
            {"config": self._acfg_swift_shape(full, self._ensure_engines(), SWIFT_MODE)})
        if payload is None:
            return
        self._send(pk.aircraft_config(self.callsign, to, payload))

    def _acfg_targets(self) -> tuple[str, ...]:
        """全量 ACC 的发送目标：广播地址 + 可选 SERVER + 可选采集器本人。

        默认只有 `@94836` 广播；`XFLYSIM_ACC_SERVER=1` 时前置 SERVER（被
        004 拒绝后自动剔除）；`XFLYSIM_ACC_ATIS=1` 时追加 `atis_collector`
        本人，用于验证站点是否只采纳发给采集器的点对点 ACC。
        """
        targets = [ACFG_BROADCAST_TO]
        if ACC_SEND_TO_SERVER and self._acfg_server_ok:
            # SERVER 放前面：令牌桶被增量 ACC 吃紧时，先保证站点 engines
            # 的唯一来源发出去；广播地址那条错过还能靠下一条增量补。
            targets.insert(0, ACFG_SERVER_TARGET)
        if ACC_SEND_TO_ATIS:
            # 采集器本人：A/B 验证它是否只采纳发给自己的点对点 ACC。
            targets.append(ACFG_ATIS_TARGET)
        if ACFG_PEER_TARGET:
            # 点对点真实客户端：A/B 验证站点是否只采纳客户端间 ACC 流。
            targets.append(ACFG_PEER_TARGET)
        return tuple(targets)

    # ---------- 接收 ----------

    def _on_line(self, line: str) -> None:
        self._log(f"< {redact(line)}")
        p = parse(line)

        # 收到服务器消息（欢迎 #TM / 采集器 PIR / 心跳 #DL 等）说明登录已完成：
        # 立即补发一次 PI + 全量 ACC（登录瞬间发的可能已被服务器丢弃）。
        if (self.state == STATE_ONLINE and not self._info_acked
                and p.kind in ("#TM", "#SB", "#DL", "#AP", "#DA")):
            self._info_acked = True
            if not SWIFT_EXACT:
                self._info_next_at = 0.0
            self._info_retries = len(ACFG_INFO_RETRY_DELAYS)

        if p.kind == "$ZC":
            if p.fields:
                resp = self._auth.respond_to_challenge(p.fields[0])
                self._send(pk.auth_response(self.callsign, SERVER_CALLSIGN, resp))

        elif p.kind == "$ER":
            raw = p.type if p.type else (p.flds[0] if p.flds else "")
            desc = ":".join(p.flds[1:]) if len(p.flds) > 1 else ""
            code = pk.resolve_error_code(raw)
            if self._maybe_disable_unsupported(code):
                return
            # 其它 004 语法错误也节流，避免刷爆 UI/日志
            if code == pk.ERR_SYNTAX:
                now = time.monotonic()
                # 服务器拒 ACC 时只说 "Syntax error"，不点名是哪条报文。
                # ACC 是唯一由我们拼 JSON 的报文，紧跟在 ACC 之后的 004 基本
                # 就是它 —— 把原文打出来，否则只能靠猜（键序、多余键、转义）。
                if now - self._last_acc_server_sent < 2.0 and self._last_acc_payload:
                    self._log(f"[parts] $ER 004 紧跟 ACC（很可能就是它被拒）："
                              f"{self._last_acc_payload}")
                if now - self._last_syntax_log_at < 5.0:
                    return
                self._last_syntax_log_at = now
            if self.on_error_text:
                self.on_error_text(f"服务器错误 {raw}: {desc}")
            # 仅致命错误断链；NoFlightPlan(8)/NoSuchCallsign(7) 等非致命保持连接
            if code < 0 or code in pk.FATAL_ERROR_CODES:
                self._link.close()
            elif code == pk.ERR_NO_FLIGHT_PLAN:
                if self.on_no_flight_plan:
                    self.on_no_flight_plan()

        elif p.kind == "$XX":
            # 服务器迁移（swift handleRehost）：$XX<server>:<newhost>。
            # 端口沿用当前连接（swift initiateConnection 用 m_socket->peerPort()）。
            self._rehost_to(p.to)

        elif p.kind == "$PI":
            ts = p.flds[0] if p.flds else "0"
            if p.from_:
                self._send(pk.pong(self.callsign, p.from_, ts))

        elif p.kind == "#TM":
            # #TM<from>:<to>:<message...> 消息可含冒号 → 从原始行重建
            if self.on_text_received:
                self.on_text_received(p.from_, _join_rest(p.raw, 2))

        elif p.kind == "$AR":
            # $ARSERVER:<me>:<METAR text...>（openfsd 可能以 "METAR:" 开头）
            metar = _join_rest(p.raw, 2)
            if metar.startswith("METAR:"):
                metar = metar[6:]
            if self.on_metar_received:
                self.on_metar_received(metar)

        elif p.kind == "#SB":
            if p.type in ("PIR", "FSIPIR"):
                # 只记录采集器：普通玩家请求 PIR 时若覆盖它，换机型后
                # send_aircraft_info() 会把新 PI 发给该玩家，站点机型
                # 就停在登录时的旧值/null。
                if p.from_ and is_pi_collector(p.from_):
                    self._last_pi_requester = p.from_
                if self.on_plane_info_requested:
                    self.on_plane_info_requested(p.from_, p.type)
                if p.type == "FSIPIR" and p.from_:
                    # FSIPI 线序里没有 EQUIPMENT/LIVERY/ENGINES 键，
                    # 服务器采集器无法据此更新 aircraft 段 —— 补一条
                    # PI:GEN 到同一目标，四字段才不会停在 null。
                    self._send(self._pi_line(p.from_))
                if (ACC_ON_PIR and p.type == "PIR" and p.from_
                        and is_pi_collector(p.from_)):
                    # 采集器来问身份 → 顺手把全量部件（含 engines）点对点
                    # 回给它。它只发 PIR、从不问 ACC，这是它拿到部件的唯一
                    # 机会；swift 同场 engines 有值就是这么送到的。
                    self._send_full_aircraft_config(p.from_)
                    self._log(f"[parts] ACC -> collector {p.from_} on PIR")
            elif p.type in ("PI", "FSIPI"):
                if self.on_plane_info_received:
                    self.on_plane_info_received(p.from_, p.type, p.flds, p.raw)

        elif p.kind == "$FP":
            # $FP<from>:<to>:<type>:... 服务器下发/请求飞行计划
            if self.on_flight_plan_received:
                self.on_flight_plan_received(p.from_, p.type, p.flds, p.raw)

        elif p.kind == "$CQ" and p.type == "ACC":
            # 机模配置：JSON 可能被冒号切开，重拼后解析
            self._on_aircraft_config_query(p.from_, ":".join(p.flds))

        elif p.kind == "$CQ" and p.type == "CAPS":
            # 服务器/对端询问能力：必须声明 ACCONFIG=1，否则对方不会给我们
            # 发机模配置，服务器也可能据此不采纳我们发的 ACC（engines 的
            # 唯一来源，见 ACFG_SERVER_TARGET）。
            if p.from_:
                self.send_capabilities(p.from_)

        elif p.kind == "SIMDATA":
            # Euroscope SIMDATA（§12.2）：位置/姿态/部件 + 机型涂装。
            sd = try_get_simdata(p)
            if sd is not None and self.on_simdata_received:
                self.on_simdata_received(sd)

        # swift Ref T297：远端位置 fix 到达时更新动态时间偏移（@6000/高频1500）
        if (p.from_ and p.from_ != self.callsign
                and (p.kind in ("@", "^", "#SL", "#ST", "SIMDATA")
                     or (p.kind == "#SB" and p.type == "VI"))):
            self._received_position_fix(p.from_)

        if self.on_position_packet:
            self.on_position_packet(p)

    def _received_position_fix(self, callsign: str,
                               now: Optional[float] = None) -> int:
        """swift receivedPositionFixTsAndGetOffsetTime()（Ref T297 动态偏移）。

        记录该呼号位置包的到达间隔（保留最近 MAX_OFFSET_TIMES=6 次），
        返回此 fix 的预估时间偏移：默认 6000ms（@ 5s 周期）；最近样本平均
        间隔 < 1500ms 且样本 ≥3（对端在发 1s VI / 200ms ^）时改用 1500ms。
        消费端：PlayerEntry.time_offset_ms（插件暂未使用，留作按包龄外推）。
        """
        now_ms = int((now if now is not None else time.monotonic()) * 1000)
        with self._offset_lock:
            last = self._last_position_fix.get(callsign)
            self._last_position_fix[callsign] = now_ms
            if last is None:
                offset = POSITION_TIME_OFFSET_MS
            else:
                offsets = self._offset_times.setdefault(
                    callsign, collections.deque(maxlen=MAX_OFFSET_TIMES))
                offsets.appendleft(abs(now_ms - last))
                # swift averageOffsetTimeMs(cs, count, 3)：逐项累加直到
                # count>3 才 break —— 实际最多平均 4 个样本（保留其原行为）。
                count = 0
                total = 0
                for v in offsets:
                    count += 1
                    total += v
                    if count > 3:
                        break
                avg = round(total / count) if count else -1
                offset = POSITION_TIME_OFFSET_MS
                if (avg >= 0 and avg < INTERIM_POSITION_TIME_OFFSET_MS
                        and count >= 3):
                    offset = INTERIM_POSITION_TIME_OFFSET_MS
            self._time_offset_ms[callsign] = offset
            return offset

    def time_offset_ms(self, callsign: str) -> int:
        """该呼号最近一次位置 fix 的预估时间偏移（未知呼号默认 6000）。"""
        return self._time_offset_ms.get(callsign, POSITION_TIME_OFFSET_MS)

    def _on_aircraft_config_query(self, sender: str, raw_json: str) -> None:
        try:
            obj = json.loads(raw_json)
        except ValueError:
            return
        if obj == {"request": "full"}:
            # 请求全量（对端希望拿到我方完整机模配置）
            self._send_full_aircraft_config(sender)
        elif isinstance(obj, dict) and self.on_aircraft_config_received:
            cfg = obj.get("config", obj)
            if isinstance(cfg, dict):
                self.on_aircraft_config_received(
                    sender, self._flatten_swift_acfg(cfg))

    def _maybe_disable_unsupported(self, code: int) -> bool:
        """004 Syntax error 与最近发送的 ^ / VI 相关联 → 关闭对应报文。

        服务器（如当前 XFlySim legacy）不支持 ^ 时会 5Hz 回语法错误；
        自动降级后仍保留 @（5s）与 VI（1s）。
        """
        if code != pk.ERR_SYNTAX:
            return False
        now = time.monotonic()
        if (not self._visual_pos_disabled
                and now - self._last_visual_sent < 1.5):
            self._visual_pos_disabled = True
            self._log("[fsd] 服务器不支持 ^ 视觉位置，已自动关闭（保留 @/VI）")
            return True
        if (not self._interim_pos_disabled
                and now - self._last_interim_sent < 1.5):
            self._interim_pos_disabled = True
            self._log("[fsd] 服务器不支持 #SB VI，已自动关闭（保留 @）")
            return True
        # ACC 直发 SERVER 被拒（服务器不认这个目标）→ 永久退回只发广播。
        # 放在 ^ / VI 之后判定，并额外要求最近没有发过 ^/VI：否则登录时
        # 同时发出的 ^ 引发的 004 会被误记到 ACC 头上。
        if (getattr(self, "_acfg_server_ok", True)
                and now - getattr(self, "_last_acc_server_sent", 0.0) < 2.0
                and now - self._last_visual_sent > 1.5
                and now - self._last_interim_sent > 1.5
                # PI 与 ACC 常在同一轮补发里前后发出。服务器拒绝
                # ENGINES= / LIVERY= 扩展键时回的 004 必须归因到 PI，
                # 不能再把 ACC 的 SERVER 通道永久关掉（这是 engines
                # 从"偶尔 null"变成"恒 null"的关键一步）。
                and now - getattr(self, "_last_pi_sent", 0.0) > 1.5):
            self._acfg_server_ok = False
            # 60s 后重试一次，避免一次误判把 engines 通道永久关掉。
            self._acfg_server_retry_at = now + 60.0
            self._log("[fsd] 服务器不接受直发 SERVER 的 ACC，已退回仅广播"
                      "（本机已发但服务器未采纳；60s 后重试，站点 engines "
                      "可能需要服务器侧支持）")
            return True
        return False

    def _on_socket_down(self) -> None:
        self._stop.set()
        if self.state != STATE_DISCONNECTED:
            self._set_state(STATE_DISCONNECTED)
            self._log("[fsd] disconnected")
            if self.on_socket_down_event:
                self.on_socket_down_event()

    # ---------- $XX Rehost（swift handleRehost） ----------

    def _rehost_to(self, host: str) -> None:
        """服务器要求迁移到新主机。swift 语义：
        - 立即开新 TCP 连接（端口沿用当前连接），成功后无缝换 socket，
          会话状态/呼号/登录态全部保持，**不重发登录**；
        - 新连接失败则留在旧连接上，直到它自己断开；
        - 迁移期间再次收到 $XX 忽略（swift 的 rehosting 审计）。
        连接可能阻塞 5s，放 worker 线程，避免卡死旧链路的接收循环。"""
        if not host or self._rehosting:
            return
        self._rehosting = True
        port = self._link.port
        self._log(f"[fsd] 服务器要求迁移（$XX）→ {host}:{port}")
        threading.Thread(target=self._rehost_worker, args=(host, port),
                         name="fsd-rehost", daemon=True).start()

    def _rehost_worker(self, host: str, port: int) -> None:
        try:
            new_link = FsdLink(host, port)
            new_link.on_line = self._on_line
            new_link.on_disconnected = self._on_socket_down
            new_link.on_error = lambda exc: self._log(f"[fsd] {exc}")
            new_link.connect(timeout=5.0)
        except Exception as exc:
            self._log(f"[fsd] 迁移到 {host}:{port} 失败，保留当前连接：{exc}")
            self._rehosting = False
            return
        # 成功：旧链路先摘掉 on_disconnected 再关，否则旧接收线程退出时
        # 会触发 _on_socket_down，把整个会话判成掉线（真机踩过的坑）。
        old = self._link
        old.on_disconnected = None
        old.close()
        self._link = new_link
        self._rehosting = False
        self._log(f"[fsd] 已迁移到 {host}:{port}（会话状态保持）")
        # swift 靠服务器间会话同步，不重发任何东西；但私有网络未必同步，
        # 复位 PI 应答标志，让主循环在收到新服务器首条消息后补发 PI + 全量 ACC
        #（幂等：内容与已上报的一致）。
        self._info_acked = False
        self._info_next_at = 0.0

    # ---------- 内部 ----------

    def _report_loop(self) -> None:
        next_pos = time.monotonic() + POSITION_INTERVAL
        next_interim = time.monotonic() + INTERIM_POSITION_INTERVAL
        next_vis = time.monotonic() + VISUAL_POSITION_INTERVAL
        next_ka = time.monotonic() + KEEPALIVE_INTERVAL
        while not self._stop.is_set():
            now = time.monotonic()
            # swift 的 ^ 视觉位置：200ms 一次（不判断服务器能力，先发）
            if (self._has_fix and self._link.connected
                    and not self._visual_pos_disabled and now >= next_vis):
                agl = self._alt_agl_ft if self._alt_agl_ft >= 0.0 else 0.0
                # 前轮转角：有真值就用真值（度），否则退回"放下/收起"的 0/1
                if self._nose_gear_deg:
                    nose = self._nose_gear_deg
                else:
                    nose = 1.0 if (self._on_ground or self._gear_deploy > 0.5) else 0.0
                vx, vy, vz = self._vel_ms
                pr, hr, br = self._rates_rad
                # 冻结兜底：update_flight_state 已经清过一次，这里再清一次，
                # 防止"暂停前最后一帧"的速度被留在一个不经过 update 的路径上。
                if self._sim_paused or self._sim_replay:
                    vx = vy = vz = 0.0
                    pr = hr = br = 0.0
                elif not self._vel_valid:
                    # 桥没采到速度（老 XP / MSFS AUX 未注册）：退回"地速×航向"
                    # 合成。方向是近似值（侧风时偏），但**非零**——比报零速好，
                    # 零速会让对端以为飞机原地停住。
                    h = math.radians(self._heading_deg)
                    gs_ms = self._gs_kt * 0.514444
                    vx = gs_ms * math.sin(h)
                    vy = self._vs_fpm * 0.00508
                    vz = -gs_ms * math.cos(h)
                    pr = hr = br = 0.0
                still = (abs(vx) + abs(vy) + abs(vz) < 1e-4
                         and abs(pr) + abs(hr) + abs(br) < 1e-6)
                self._send(pk.visual_position(
                    self.callsign, self._lat, self._lon,
                    float(self._alt_ft), agl, self._pbh,
                    vx, vy, vz, pr, hr, br, nose))
                # 静止时降频到 1 Hz（swift 干脆停发并只发一包 stopped）。
                # 目的不是省带宽，而是让对端明确"最后一个样本就是零速"，
                # 不能靠反复发同样的零速包来维持"在动"的错觉。
                next_vis = now + (1.0 if still else VISUAL_POSITION_INTERVAL)
            # swift 的 #SB VI 中间位置：1s 一次，给对端更密的插值样本
            if (self._has_fix and self._link.connected
                    and not self._interim_pos_disabled and now >= next_interim):
                self._send(pk.interim_position(
                    self.callsign, self._lat, self._lon, self._alt_ft,
                    self._gs_kt, self._pbh))
                next_interim = now + INTERIM_POSITION_INTERVAL
            if (self._has_fix and self._link.connected
                    and now >= next_pos):
                self._send(pk.pilot_position(
                    self.callsign, self._xpdr_mode, self._squawk,
                    pk.NETWORK_RATING, self._lat, self._lon, self._alt_ft,
                    self._gs_kt, self._pbh, self._corr_ft))
                next_pos = now + POSITION_INTERVAL
            if self._link.connected and now >= next_ka:
                # $PI ping 到 SERVER 保持 NAT；服务器无 ping 处理器，
                # 用静默 $PO 回显目标的文本 ping
                self._send(pk.text_message(self.callsign, SERVER_CALLSIGN, "ping"))
                next_ka = now + KEEPALIVE_INTERVAL
            # 登录后补发机型信息 + 机模配置，并周期性重发
            if self._link.connected and now >= self._info_next_at:
                self._resend_aircraft_info()
                delay = (ACFG_INFO_RETRY_DELAYS[self._info_retries]
                         if self._info_retries < len(ACFG_INFO_RETRY_DELAYS)
                         else 60.0)
                self._info_retries += 1
                self._info_next_at = now + delay
            time.sleep(0.05)   # 20Hz，保证 200ms 视觉位置定时精度

    def _resend_aircraft_info(self) -> None:
        """补发机型信息（PI）并重播一次全量机模配置（ACC）。

        登录（#AP）与首条 PI/ACC 几乎同时发出，服务器在会话就绪前可能丢弃；
        位置 @ 每 5s 有包所以正常，但 equipment/gear/lights 会一直是 null。
        """
        if SWIFT_EXACT:
            # swift 从不主动推 PI/ACC，只应答请求。跳过整段主动重播。
            return
        self.send_aircraft_info()
        # 004 降级后的自愈重探：到点重新打开 SERVER 通道再试一次。
        # 若服务器真的不支持，下一轮 004 会再次降级（约 1 次/分钟），
        # 不会刷屏，也不会让误归因永久掐死 engines 的唯一通道。
        now = time.monotonic()
        if (not self._acfg_server_ok and self._acfg_server_retry_at > 0.0
                and now >= self._acfg_server_retry_at):
            self._acfg_server_ok = True
            self._acfg_server_retry_at = 0.0
            self._log("[fsd] 重试 SERVER 全量 ACC 通道（站点 engines 自检）")
        self._broadcast_full_aircraft_config()

    def _broadcast_full_aircraft_config(self) -> None:
        """全量机模配置重播：广播地址 **+ 服务器本体**。

        服务器本体那条是站点 `aircraft.engines` 的唯一可能来源（PI 里没有
        engines；见 `ACFG_SERVER_TARGET`）。SERVER 目标排在前面且**令牌不足
        也强制发**：旧实现让 `@94836` 先吃令牌，首帧部件到达时令牌刚好被
        增量 ACC 用尽 → `break` 掉 SERVER → engines 长时间 null。
        """
        if not self._link.connected:
            return
        if self.state != STATE_ONLINE:
            # 登录确认前不发 ACC：此时服务器还没建好会话，整条会被丢掉；
            # 而且那一帧的 engines 还是"按台数补的全关占位"，先送到站点
            # 反而会给出一份假的熄火状态。等 STATE_ONLINE 与部件帧到达。
            return
        # `_acfg_full` 在 connect() / 重连后是 None：此前这里直接 return，
        # 导致"本机日志有 [report] PI、但一条 SERVER 全量 ACC 都没发过"，
        # 站点 engines 自然恒 null。没有部件帧时也要发一条最小全量
        # （至少含 engines 掩码），真值等下一帧部件到达再覆盖。
        full = dict(self._acfg_full or {})
        if ACC_NO_PLACEHOLDER and not full:
            # 桥还没给真实部件数据：跳过占位全量（它会把站点的
            # engines/lights/onGround 钉死成初值，真值反而覆盖不上去）。
            # PI 已在 _resend_aircraft_info 里照常发出，身份字段不受影响。
            return
        full["is_full_data"] = True       # 重播必须整块覆盖，不能当增量
        if not full.get("engines"):
            mask = self._engine_mask_or_none()
            if mask:
                full["engines"] = mask
            else:
                # 台数完全未知：宁可整键省略，也绝不发 "engines": null 字面量
                #（服务器照抄进站点，反而把已存的引擎状态冲成 null）。
                full.pop("engines", None)
        payload = self._acfg_dump(
            {"config": self._acfg_swift_shape(full, self._ensure_engines(), SWIFT_MODE)})
        if payload is None:
            return
        self._send_acc(payload)
        n_eng = len(full.get("engines") or {})
        if self._acfg_server_ok:
            # 打出 config 的键：服务器对白名单外的键是**整条丢弃且不回 $ER**，
            # 一旦哪天真多了键，这一行是唯一能一眼看出来的地方。
            self._log(f"[parts] full ACC -> SERVER（engines="
                      f"{n_eng if n_eng else '未知(0)'} 台, "
                      f"keys={','.join(full.keys())}）"
                      " —— 本机已发；站点是否采纳请用 "
                      "tools/verify_site_aircraft.py 对照")
        elif n_eng:
            self._log(f"[parts] 全量 ACC 仅发广播（engines={n_eng} 台），"
                      "SERVER 通道已降级 —— 站点可能收不到 engines")

    def send_full_aircraft_config(self) -> None:
        """对外入口：身份/连接变化后立即补发全量 ACC（含 engines）。

        `model.py` 在 STATE_ONLINE 与身份变化时必须调用它 —— 只补发 PI
        不会让 engines 上线，而 `_acfg_full` 此时往往还是 None（等部件帧），
        旧实现会直接 return，站点 engines 会一直 null 到下一次 60s 重播。
        """
        self._ensure_engines()
        self._broadcast_full_aircraft_config()

    def _engine_mask_or_none(self) -> Optional[dict]:
        n = self._ensure_engines()
        if n <= 0:
            return None
        from ..report_identity import engine_mask
        return engine_mask(n)

    def _set_state(self, state: str) -> None:
        self.state = state
        if self.on_state_changed:
            self.on_state_changed(state)

    def _log(self, msg: str) -> None:
        if self.on_log:
            self.on_log(msg)


def _join_rest(raw: str, colons_to_skip: int) -> str:
    idx = raw.find(":")
    for _ in range(1, colons_to_skip):
        if idx < 0:
            break
        idx = raw.find(":", idx + 1)
    return raw[idx + 1:] if idx >= 0 else ""
