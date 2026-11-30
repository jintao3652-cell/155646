# engines 上报：两条通道、四级兜底与失败模式

> 适用范围：站点在线列表 `aircraft.engines` 为 null，或对端看到本机/他机
> 发动机状态恒为"全关"。XConnect（X-Plane）与 MConnect（MSFS）共用同一条
> Python 上报链路，桥只提供原料，字段拼装全在客户端。
>
> 2026-11-29 修订：补上 MConnect 侧台数记忆与 PI 槽位不变量。

## 1. 一条字段，两条通道

| 通道 | 报文 | 承载键 | 服务器怎么用 |
|---|---|---|---|
| PI（机型信息） | `#SB<cs>:<to>:PI:GEN:EQUIPMENT=…:AIRLINE=…:LIVERY=…:ENGINES=<n>:REG=…` | **第 4 个键** `ENGINES=<n>` | **按位置**取第 4 项当 `engines`；`REG` 必须在它之后 |
| ACC（机模配置） | `$CQ<cs>:<to>:ACC:{"config":{…}}` | `config.engines`（对象，键为 `"1".."n"`） | 合并 `lights/engines/gear_down/flaps_pct/spoilers_out/on_ground` |

两条通道**互相独立**：PI 决定 `equipment/airline/livery/engines(台数)`，
ACC 决定逐台开关与部件。任何一条断掉，表现都是 `engines=null` 或"全关"。

```mermaid
sequenceDiagram
    participant SIM as 模拟器 (MConnect / XConnect)
    participant MEM as MC 台数记忆表
    participant CLI as 客户端 model.py
    participant ID as aircraft_db.resolve_engines
    participant FSD as FsdSession
    participant SRV as FSD 服务器
    participant SITE as 站点 API

    SIM->>MEM: NUMBER OF ENGINES = 0（WASM 未就绪/重载飞机）
    MEM-->>SIM: 同机型上次读到的 2 台
    SIM->>CLI: flight_data {engine_count:2, parts.engines{1,2}}
    CLI->>ID: resolve_engines(icao, name, measured)
    ID-->>CLI: (2, "db")  ← sim > db > name > heuristic
    CLI->>FSD: aircraft_icao / airline / engines
    FSD->>SRV: PI:GEN …:LIVERY=…:ENGINES=2:REG=…   （第 4 槽恒为数字）
    FSD->>SRV: ACC 全量 {@94836 + SERVER}（engines 掩码）
    SRV->>SITE: aircraft{equipment,airline,livery,engines,…}
    SITE-->>CLI: （人工）tools/verify_site_aircraft.py 对照
```

## 2. 台数的四级兜底（`aircraft_db.resolve_engines`）

| 级别 | 来源 | 典型场景 | 审计里写作 |
|---|---|---|---|
| 1 | 模拟器实测 | XConnect `acf_num_engines`；MC `NUMBER OF ENGINES` | `sim` |
| 2 | swift 机型库精确记录 | 正常机型（10 198 条中 10 161 条有值） | `db` |
| 3 | 机模名反查 designator → 库 | `"Boeing 747-8"` → `B748` | `db` |
| 4 | 机型族前缀表 | 库外码 `A32Q`/`B77X`、冷门涂装 | `heuristic` |
| — | 未知 | `SHIP`/`BALL`/`GLID`/`ZZZZ` | `missing` |

硬约束：

* **实测永远优先**，包括 MC 的记忆表与任何前缀表；
* 名称反查**只接受真实机模名**，不许拿 designator 自身做模糊匹配
  （`A33X` 曾被错配到单发机型 → 报 1 台）；
* 真未知保持 0，不许编造。

## 3. 失败模式对照表

| 现象 | 断点 | 判据 |
|---|---|---|
| PI 有 `ENGINES=2`、站点 null | PI 第 4 槽被 `REG=` 顶掉（省略 ENGINES） | 日志 `[report] … PI …` 里 `REG=` 排在第 4 位 |
| 前三个字段有值、仅 engines null | **ACC 被服务器整条丢弃**（config 里有多余键） | 日志 `[parts] acc json` 的 `config` 出现 `aircraft` / `throttle_ratio` / 第 7 个之外的灯 |
| 前三个字段有值、仅 engines null（旧） | ACC 未被服务器采纳 | 日志无 `[parts] full ACC -> SERVER`，或出现 `服务器不接受直发 SERVER 的 ACC` |
| 全部字段 null | 残缺 PI 覆盖 / 机型完全未知（PI 整条不发） | `[report]` 行缺失或只有 `AIRLINE=` |
| 站点有值、对端显示全关 | ACC 增量把 engines 当"未变化"省略 | `[parts] acc json` 里 `is_full_data=false` 且无 `engines` |
| MC 换机模后 `engine_count=0` | 模拟器台数未就绪 | `mconnect.log` 的 `raw: … engN=0` |

> 2026-11-30 更正：服务器**有** ACC 实现，只是按白名单严格解析
> （`is_full_data/lights/engines/gear_down/flaps_pct/spoilers_out/on_ground`），
> 多一个未知键就整条丢。详见 `docs/上报四字段-根因与修复.md` §13。

## 4. 30 秒定位

```bat
:: 1) 本机最近一次 PI（离线）
python tools\verify_site_aircraft.py

:: 2) 与站点对照（需站点登录态）
python tools\verify_site_aircraft.py --online --token <Bearer>

:: 3) 桥侧：台数与引擎标志
findstr /C:"engN=" MConnect\build\mconnect.log

:: 4) 客户端：ACC 全量是否真的进了 SERVER 通道
findstr /C:"full ACC" /C:"acc json" logs\xflysim-*.log
```

## 5. 代码索引

| 文件 | 职责 |
|---|---|
| `MConnect/src/datadefs.c` | `engines_memo_get` / `datadefs_remember_engines`；`datadefs_build_flight_json` 的台数兜底链 |
| `xfly_client/aircraft_db.py` | `resolve_engines`（四级）、`_engines_hint`（族表）、`_des_index`（O(1) 反查） |
| `xfly_client/report_identity.py` | 四字段唯一解析点，engines 来源进审计行 |
| `xfly_client/fsd/packet.py` | `plane_info()` 槽位不变量：LIVERY 在 → 第 4 槽恒为数字 |
| `xfly_client/fsd/session.py` | `_ensure_engines()`、全量 ACC 双目标、004 降级 |
| `tests/test_engines_resolution.py` | 11 条回归（解析级别 + 槽位不变量） |
| `MConnect/test/radio_test.c` | `[4f]` 台数记忆 4 条断言 |

## 6. 仍然依赖服务器的部分

站点 `aircraft.engines` 的最终写入逻辑在服务器。2026-11-30 站点实测确认
**服务器有 ACC 实现**（同服务器 swift 与其他 XFlySim 客户端 engines 均有值），
但 `config` 走白名单严格解析：多一个未知键就整条丢弃，且不回 `$ER`。
所以客户端这边现在只发七个标准键（`ACFG_CONFIG_KEYS`），
任何"提高命中率"的额外副本都不许上线。被 004 拒绝时仍自动降级只发广播。