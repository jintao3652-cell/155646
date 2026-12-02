# Changelog

格式参考 Keep a Changelog / SemVer。

## Unreleased

### Added

- **设置页新增 Model Matching Rule File（模型匹配目录自选，2026-12-02）**。
  用户可自行设置 X-Plane CSL 文件夹、MSFS 2020/2024 Community 路径（分开填）；
  MSFS 侧按关键词自动定位 AIG（aigtech / aig-airtraffic）与 FSLTL 包目录。
  MConnect `--scan` 支持最多 4 个目录；X-Plane 桥支持运行中经 `CSLROOT` 热切换。
- **第三方声明文件 THIRD-PARTY-NOTICES.txt**：Font Awesome Free 6.7.2
  （字体 SIL OFL 1.1 / CSS-JS MIT / 图标 CC BY 4.0）的署名声明，随客户端包分发。
- **`MConnectConsole.exe --wasm-selftest`：WASM 桥端到端自检**。
  `ready` 只证明 `MF.Clients.Add` 的 `Finished` 回包到了（注册握手成功），
  并不证明命令区可写、RPN 会被执行、LVars 数组能读回。自检用自造 LVar
  做闭环：`4242 (>L:XFYSIM_SELFTEST)` → `MF.SimVars.Add.(L:XFYSIM_SELFTEST)`
  → 读回比对，返回码 0/1，可直接用在装机验收与 CI 里。不依赖机模。
  2026-11-30 真机（MSFS 2020 + Fenix A319）：`[√] 自检通过：写 4242 → 读回 4242`。

- **2026-11-30 12:31：MSFS 2024（Steam 侧）同样 ready + 自检通过**，
  同一份 wasm 在两版行为一致（模块日志：`module_init ver=0.0.2`、`SC_Open hr=0`、
  `boot probe hr=0`、`recv[mconnect] "MF.SimVars.Set.4242 (>L:XFYSIM_SELFTEST)"`）。

- **`build_package_dir.py --only client|mconnect|xconnect`**：只重打某个组件。
  客户端正在运行时 `XFlySimClient.exe` 会被锁住导致整包失败，此前只能先关客户端；
  现在可以只补打 mconnect / xconnect。

### Fixed

- **MSFS 侧 AI 机「上下抖 / 鼻轮左右抖 / 灯光不对」（2026-12-02，第二轮）**。
  - **角速度轴位错位（确证，客户端）**：`^` 视觉位置包的线序是
    `pitchRate:headingRate:bankRate`（swift VISUPDATE），但发送端把
    `(p_rate, r_rate, q_rate)` 原样塞进去 —— 对端拿到的 pitchRate 其实是
    滚转率、bankRate 其实是俯仰率。外推时"滚转率驱动俯仰、俯仰率驱动
    滚转"：转弯/颠簸里机头一秒钟上下点几次、机翼反向摆，正是 MSFS 侧看到
    的"整机一抖一抖"。改成 `(q, r, p)`，并补 `tests/test_position_packets.py`
    的往返 + 传参顺序用例。**两端都要升级**：只升一侧时旧端仍按反的收。
  - **姿态外推钳位（两端）**：`RATE_EXTRAP_PITCH_MAX_DEG=6` /
    `ROLL=10`。给还没升级的对端兜底 —— 坏速率顶多让姿态变钝，不会把机头
    掀飞。XConnect / MConnect 的 `extrapolate_by_velocity` 同阈值。
  - **接地高度改用同一帧数据（MConnect）**：旧代码用渲染延迟后的
    `cur_alt` 减最新帧的 `agl` 求地形，跨帧相减 + AGL 量化噪声 → 写下去的
    高度每帧都在变、模拟器再拉回去，落地/滑行时"一上一下"。改为
    `f->alt - f->agl`（同一帧）。
  - **灯光事件无条件全量重申（MConnect）**：旧逻辑只在"掩码通道不可用或
    探针抓到漂移"时才全量发事件；而对象刚建、机模不吃 LIGHT ON STATES、
    回读定义没注册成功时探针根本抓不到漂移 → MSFS 自己按昼夜点灯，用户看到
    "灯光还是不对"。现在每 2s 无条件发 6 盏 ON/OFF（成本可忽略），掩码只作
    加速通道。
  - **新增位姿抖动诊断**：`pose: <呼号> d_pitch=… d_roll=… d_alt=…ft
    cur=(…) fix=(…) vel=(…) ground=… has_vel=…`，每玩家 5s 最多一条，
    专门抓"姿态外推跑飞 / 高度逐帧跳变"，下次现场直接可判。

- **roster 推送「n=0 / n=N 每秒交替」震荡（2026-12-02，根治）**。
  现场 `xconnect.log`：1950 秒里 1869 秒是 **2 帧/秒**，`players updated (n=1)`
  与 `(n=0)` 严格交替；同场还伴随 `parts:` 在 `fsd_parts` / `not_set` 间跳、
  12140km 外的幽灵玩家每帧 load→free 反复。根因在客户端：`NetworkModel.__init__`
  起 `netmodel-push`（1Hz）与 `netmodel-gc`（5s）两个线程，只有 `shutdown()`
  会停它们；而 webapp/gui 的退场路径（用户断开、退出飞行自动断开）只调
  `stop_fsd()` 就把模型引用丢掉 —— 孤儿模型的推送线程继续用**应用级共享的**
  `XConnectClient` 每秒推一帧空名单，新模型同时推真名单，于是插件侧看到
  「空/满」交替（多断几次就 3 帧/秒、4 帧/秒，日志里都有）。最小复现
  `.workbuddy/repro_roster_osc.py` 修复前输出 `[n=0, n=1] × 4`。
  修法分三层：
  1. `NetworkModel` 加 `close()`（停线程、卸 FSD、**不**额外推空名单），
     `_push_loop`/`_gc_loop` 改 `Event.wait` 以便立即退出；
  2. `_push_loop` 加会话门：`fsd is None` 一帧都不推（断线保留 roster 的
     窗口期也不再推旧名单，重连由 `_resync_roster_on_online` 补）；
  3. webapp/gui 的 `disconnect` / `_exit_flight_worker` / `_on_fsd_dropped`
     复用模型与 `close()` 对齐，`close()` 应用退出时也回收 dropped 模型。
  插件侧同时加防御纵深（旧版客户端仍会被兜住）：新增 `roster_guard.c`
  纯状态机 —— 按 `session`（每个模型一个 UUID，新客户端每条 OPD 携带）或
  旧客户端的 `mycid` 认主，非主来源帧丢弃（旧主静默 >2.5s 或挑战者带人
  而旧主在推空名单时换主），并对空名单做 2 帧去抖，单帧 `n=0` 不落缺席。
  另修 `players.c`：没有位置帧的玩家不再建 CSL 实例（`range_ok` 默认 0），
  消掉"加载→释放"每帧抖动。测试：Python 570 全过（含新增
  `tests/test_roster_single_producer.py` 11 条）；C 侧 `ctest` 2/2 通过
  （新增 `roster_guard_test`）。

- **ACC 形状干净了，站点 aircraft 部件区仍全是默认值（2026-11-30，第十七轮）**。
  13:28 真机：`[ACC ] ✓ config 只有白名单七个键`，但站点 `engines=null`、
  `lights` 全 false、`gearDown=false`、`flapsPct=0` —— 整个部件区没被采纳。
  站点匿名接口取样（10 分钟内多次）给出两条硬事实：
  - **数据是活的**：CSC2494 的 `flapsPct` 从 20 变到 80；
  - **engines 与 PI 无关**：CES5012 没有 equipment/livery（没答 PIR）却有
    engines=2；CES5121 的 B738 只有 **1** 台 → 采集端照抄客户端发的台数，
    不做机型推断。

  剩下能改的只有两处结构差异，本轮都改：
  1. **键序**：swift 用 Qt `QJsonObject`，序列化天然按字母序；我们原来插入序
     （`is_full_data` 打头）。服务端是私有实现，若按前缀/字符串取字段就取不到。
     `_acfg_dump()` 改 `sort_keys=True`，与 swift 逐字节同构。
  2. **增量只发 `@94836`，SERVER 只收到 60s 一次的全量**。站点部件字段是活数据，
     说明采集端吃增量流。现在增量也直发 SERVER（`_send_acc()` 统一发全部目标）。
  - 顺带修令牌桶双扣：一条 ACC 原来每个目标各扣一格（5s 桶很快耗尽、后续变化
    被静默丢弃），现在只扣一次。
  - 新增诊断：发往 SERVER 的 ACC 留原文，`$ER` 在 2s 内到达就打印
    `[parts] $ER 004 紧跟 ACC（很可能就是它被拒）：…` —— 服务器拒 ACC 时只说
    "Syntax error"，这是唯一的归因手段。
- **`tools/verify_site_aircraft.py` 打出过期结论，把已修的 bug 当现场问题
  （2026-11-30，第十六轮）**。真机第一次跑这个脚本时，表格里三个字段全是
  「本机没发」、engines 判「服务器未采纳」、结论还在说「需 pyfsd 解析
  config.aircraft.engines」——全是假的：
  - 日志定位按**文件名排序**取 `仓库/logs` 最新，而仓库里只有 11-29 及之前
    的日志；用户实际跑的是发布包，日志在 `打包\client-0.0.2\logs`。改为扫
    仓库/发布包/`dist` 全部候选、**按 mtime** 取最新，并把选中路径打在第一行。
  - PI 只认 `[report] … PI …` 摘要行，默认日志里只有 FSD 原始报文
    `> #SB…:PI:GEN:EQUIPMENT=…`，导致 equipment/airline/livery 被误判
    「本机没发」。增加原始行解析。
  - 结论文案停留在 §12 被推翻的假设上。改为**白名单审计**：
    `[ACC ] ✓ config 只有白名单七个键` 或
    `[ACC ] ✗ config 里有白名单外的键：aircraft, throttle_ratio`。
  - 人不在线（站点查不到该呼号）时不再判「服务器未采纳」，改判「站点无记录」；
    日志超过 10 分钟没写入时提示客户端大概已退出。
  - 脚本随 MConnect 包发布（`tools\verify_site_aircraft.py`）—— 用户手里
    只有发布包，仓库里那份调不到（`python tools\verify_site_aircraft.py`
    直接 `No such file`）。
- **`[parts] full ACC -> SERVER` 日志不带 config 键**。服务器对白名单外的键
  是整条丢弃且不回 `$ER`，出问题时唯一的线索是这行日志，现在补上
  `keys=is_full_data,lights,engines,…`。

- **站点 `aircraft.engines` 恒 null：ACC 里多两个键，被服务器整条丢弃
  （2026-11-30，第十五轮）**。XFlySim 服务器对 `$CQ…:ACC` 的 `config` 按
  **白名单**解析（`is_full_data` / `lights` / `engines` / `gear_down` /
  `flaps_pct` / `spoilers_out` / `on_ground`），多一个未知键就整条丢弃 ——
  症状极具误导性：PI 的 `equipment/airline/livery` 一切正常，只有 ACC 管的
  `engines`（以及 lights/flaps/onGround）停在旧值或 null，`$ER` 里一个字都没有。

  我们多发的正是两个"提高命中率"的经验补丁：
  `config.aircraft.engines` 副本（旧猜想"服务器读 swift 的嵌套位置"）和
  `throttle_ratio`（给对端 AI 油门用）。2026-11-30 12:43 站点实测（匿名
  `/pilot/api/fsd/list/allOnlineUser`）反证了这个猜想：同服务器 5 名在线玩家中
  4 人 `engines` 有值（含 swift 客户端 `CSC2494`，其 ACC 线上形状**只有七个
  顶层键、没有 `aircraft`**），只有本机恒 null。

  修复：
  1. `FsdSession.ACFG_CONFIG_KEYS` 白名单，`_acfg_swift_shape()` 出口一律裁剪
     —— 副本与 `throttle_ratio` 永不上线；
  2. `model.py` 不再把油门注入 ACC（对端油门改由引擎状态推断）；
  3. 登录确认（`STATE_ONLINE`）之前不再发全量 ACC：那时服务器还没建会话，
     且 engines 还是"按台数补的全关占位"，先发只会给出假熄火状态；
  4. 接收侧 `_flatten_swift_acfg` 保留，仍兼容对端带 `aircraft` 副本的老报文。

  测试：`tests/test_acc_norm.py` 白名单用例重写（断言输出 ⊆ 七键、无
  `aircraft`/`throttle_ratio`），`tests/test_report_wire.py` 4 处嵌套断言改为
  白名单断言；Python 454 项全绿。

- **`tools/verify_site_aircraft.py` 认不出站点真实返回结构**。接口实际是
  `{"code":20000,"data":{"pilots":[…]}}`，旧 `pick_player` 只认 `{"data":[…]}`
  → 恒报"结构无法识别"。现在递归查找 `pilots/data/rows/list/result`，
  且匿名即可访问（无需 token），`--online` 直接可用。

- **2024 上 `--dump-wasm` 失败时打不出模块日志（2026-11-30，第十四轮）**。
  日志落点随安装方式不同：Store 版在 `%LOCALAPPDATA%\Packages\<包>\LocalState\
  packages\…`，而 Steam 侧 2024 在 `%APPDATA%\Microsoft Flight Simulator 2024\
  WASM\MSFS2020\xflysim-bridge\work\`（子目录名仍是 MSFS2020 —— 2024 跑的还是
  2020 那套 WASI host）。旧实现只查 LOCALAPPDATA，2024 一 failed 就"一个字都
  打不出来"，看起来像模块没加载。现在 7 条候选路径全试，并按修改时间**取最新
  那份**（两版日志会同时存在）；`--wasm-selftest` 失败时也会自动 dump 模块日志。

- **命令区只有一格，同一帧发多条命令会静默丢命令（2026-11-30，第十三轮）**。
  `wasmbridge_poll` 原来每轮最多发 8 条，而 WASM 侧 Command 区是一格
  1024 字节字符串，ON_SET 通知会合并 —— 每帧只有最后一个值被读到。现象：
  桥 `ready` 但 `version=""`；"写 RPN 后紧接着注册监视变量"必然丢一半。
  改为**每次 poll 只发一条**（主循环 10~25ms 一次，仍有 40~100 条/秒），
  版本在就绪后单独补问（队列空时才发，最多 3 次）。

- **退出时把模块全局的 `MAX_VARS_PER_FRAME` 设成 0 → 后续所有运行都读不到值
  （2026-11-30，第十三轮）**。`wasmbridge_shutdown()` 原以
  `MF.Config.MAX_VARS_PER_FRAME.Set.0` 收工，但这是**模块全局**设置、跨进程
  存活：此后模块每帧 `read_vars()` 直接 `n=0`，LVars 区一直停在上一次内容。
  实测表现极具误导性 —— 命令全部收到（模块日志有 `MF.SimVars.Add.…`）、
  就是读不到值，而且跑一次 `--dump-wasm` 就把机器毒化。同一条设置还会连带
  废掉同一模块上的 MobiFlight Connector。现在收工不发该命令，改为**就绪时
  显式设回上限**（`g_need_maxvars`）。

- **版本号永远为空**。注册三连（Ping / Version.Get / Clients.Add）同一帧
  连续三次 `SetClientData`，前两条被覆盖 —— 注册能成只是因为最后一条恰好是
  `Clients.Add`。就绪后补问版本，`shutdown` 同时清掉版本缓存（重启后旧版本
  号会留在日志里，比没有更误导）。

- **DefineID 被多条通道共用 → 定义翻倍成 2048 字节，写入被静默丢弃
  （2026-11-30，第十二轮）**。`AddToClientDataDefinition` 是**追加**语义：
  Command 与 Response 共用 `CD_DEF_STR` 后，定义变成 "2 项 × 1024 字节"，
  而区域只有 1024 字节，于是 `SetClientData` / `RequestClientData` 全部
  `INVALID_DATA_SIZE(19)` —— **返回值是 S_OK**，错误只在 dispatch 里异步
  冒一条 `EXCEPTION`，写入被整个丢掉。模块日志现象：
  `recv[XFlySimBridge] cb=1064 cnt=1 avail=1023 ""`（长度对了、内容是空串）。
  现在 ClientDataID / DefineID / RequestID 三段分开（1000 / 2000 / 3000），
  每条通道独占一个 DefineID，且每次 `AddTo` 前先 `ClearClientDataDefinition`
  （重复初始化 / 回退重试会继续追加）。

- **WASM 模块用"短写"回包 → ack 全部被丢弃（2026-11-30，第十二轮）**。
  `SimConnect_SetClientData` 的 `cbUnitSize` 小于区域尺寸时返回 `S_OK`，
  但异步抛 `INVALID_DATA_SIZE` 并丢弃整次写入，所以 `boot probe hr=0` /
  `ack hr=0` 都是假象。模块侧所有写入改走 `write_area_text()` /
  `write_area_bytes()`，统一补 0 到整块区域尺寸（1024 / 4096）——
  与 MobiFlight 模块按 `MOBIFLIGHT_MESSAGE_SIZE` 整块写一致。

- **`PERIOD_ON_SET` 常量写成 2（那是 `VISUAL_FRAME`）**。SDK 里
  `0=NEVER 1=ONCE 2=VISUAL_FRAME 3=ON_SET 4=SECOND`。写成 2 会订成"每帧"，
  既浪费又把"写入失败"掩盖成"一直在收空串"（日志里 `dispatch id=16` 刷屏
  就是这个）。两侧统一改为 3，并抽成具名常量。

- **回退前缀复用同一批本地 ClientDataID → 回退分支必然失败**。
  同一个 ID 不能改映射到另一个名字，`MapClientDataNameToID` 会抛
  `DUPLICATE_ID` / `ILLEGAL_OPERATION`。回退改用独立的一段（1500/1501 +
  2020/2021）。

- **同名前缀重复注册会分配新槽位 → 区域名换 ID，映射失败**。模块现在
  同名直接复用已有槽位并补发 ack。

- **`reenlist_all()` 每次 `FlightLoaded` 都重新 `AddDef`** → 定义越堆越大，
  之后所有写入 `INVALID_DATA_SIZE`。改为只重映射 + 重订阅（定义是客户端侧
  描述，区域重建不影响它）。

- **异常名表整体错位**：`sc: EXCEPTION 0x19(ALREADY_SUBSCRIBED)` 实际是
  `ILLEGAL_OPERATION`、`0x1d(CLIENT_DATA_NOT_FOUND)` 实际是 `DUPLICATE_ID`
  （后者这个枚举值根本不存在）。旧表抄自 FS2004/ESP 时代，从第 8 项起全错，
  排查时按错名字去猜方向必然跑偏。已按 SDK `SIMCONNECT_EXCEPTION` 逐个对齐。

### Added

- `TestChannelIdInvariants` / `TestWasmWriteSize` 两组契约测试（6 条）：
  DefineID 必须互不相同、AddTo 前必须 Clear、period 不得为 2、
  回退 ID 必须独立、模块不得直接短写、`reenlist` 不得重新 AddDef。

- **`dwDefineCount` 被当成字节数 → 命令永远是空串（2026-11-30，第十一轮）**。
  模块日志现场：

  ```
  recv[XFlySimBridge] def=2001 req=0 cnt=1 ""
  ```

  `SIMCONNECT_RECV_CLIENT_DATA.dwDefineCount` 是"返回的数据**项个数**"。我们的
  数据定义是"offset 0 起 1024 字节的单个项"，所以它恒等于 **1**。旧代码
  `n = dwDefineCount` 只 memcpy 1 个字节，`buf` 永远是空串 → 任何
  `MF.Clients.Add.*` 都匹配不上 → 永不回 `.Finished` → 客户端 5s 超时 → `failed`。

  现在改用 `cbData - offsetof(RecvClientData, dwData)` 推真实可用字节数
  （用 `offsetof` 而非手写 40，结构体一改也不会错位）。

- **`setup_channel` 的 `def_size` 传了 DATATYPE 枚举 → 所有通道定义只有 9 字节**。
  4 处调用点都写成 `SC_DATATYPE_STRING256`，而它等于 **9**，于是
  `AddToClientDataDefinition(def, 0, 9, 0, UNUSED)` 只定义 9 个字节，SimConnect
  把每次写入裁剪到 9 字节，**hr 全是 S_OK、完全静默**。长短命令（尤其
  `MF.SimVars.Set.<RPN>`）会被腰斩。现已全部改为明确字节数
  （`WASM_STR_LEN` / `WASM_LVARS_DEF`），并加契约用例禁止再传 DATATYPE。

- **`--dump-wasm` 只打印日志末尾 12 行 → 关键行永远被冲掉**。模块每秒会产生
  几十条 `dispatch #N id=16` 采样行，末尾 12 行全是它们，`recv` / `EXCEPTION` /
  `hr≠0` 全被挤出窗口。现在按「头 20 行（module_init/SC_Open/注册）+
  关键行（recv/异常/失败，最多 30）+ 尾 3 行」三段摘录。

- **模块补记 SimConnect `EXCEPTION`**（`RECV_ID_EXCEPTION = 1`）。多数 SimConnect
  错误（区域不存在、参数非法）**只**从这条消息报出来，不记就完全静默。

- **wasm 缺官方工具链标记 → AOT 编出 DLL 但模拟器不实例化（2026-11-30，第十轮）**。
  这是"桥永远 `failed`"的真正根因，之前几轮全在协议层排查，都扑空了。

  现象极具误导性：`LocalState\packages\xflysim-bridge\*.dll` **有时间戳**（说明
  包被识别、wasm 被 AOT 编译成功）、`--dump-wasm` 也没有任何 `wasm:` 报错，
  但 `module_init` 一次都没执行、模块日志第一个字节都没写出来。

  把本机 Community 里 200+ 个 `.wasm` 的 custom section 与导出集全解析后对比：

  | 模块 | `target_features` | `StackSizesSection` | `GuardPages` | `malloc`/`free` | `__wasm_call_ctors` |
  |---|---|---|---|---|---|
  | MobiFlight / FSUIPC7 / XVoice / PMDG | ✓ | 部分 | 部分 | ✓ | ✓ |
  | **xflysim-bridge（修复前）** | **✗** | **✗** | **✗** | **✗** | **✗** |

  它是整个 Community 里唯一三样全无的模块。补法就是照抄官方
  `vs\2022\Microsoft.Cpp.MSFS.Common.targets:121/129`：

  - 编译加 `-fstack-size-section`（生成 `StackSizesSection`）、`-mbulk-memory`
    （生成 `target_features`）、`-fvisibility=hidden`、`-ffunction-sections`、
    `-fdata-sections`、`-fno-stack-protector`、`-fno-exceptions`、
    `-fms-extensions`、`-fwritable-strings`，target 改 `wasm32-unknown-wasi`；
  - 链接加 `--stack-guard-page --export-dynamic --export=malloc --export=free
    --export=__wasm_call_ctors --export-table --export=mallinfo --export=mchunkit_begin
    --export=mchunkit_next --export=get_pages_state --export=mark_decommit_pages`，
    并链 `<SDK>\WASM\WasmVersions\MSFS_WasmVersions.a` +
    导出 `GetSimConnectVersion` / `GetExtensionVersion` / `GetExtensionVersionBuffer`。

  产物从 55,586 涨到 **68,766 字节**，导出 16 项，custom section 与官方一致。

  build.ps1 末尾加了自检：缺 `target_features` / `StackSizesSection` /
  `GetSimConnectVersion` 等任一项就直接失败，不再"编出了文件就当成功"。
  契约测试同步新增 `test_build_uses_official_msfs_toolchain_flags`、
  `test_build_output_declares_msfs_sections`、`test_no_stack_protector_symbols_become_imports`。

- **`--allow-undefined` 不是敌人**：它是官方参数集里本来就有的开关。之前把它
  禁掉（想借此抓 `__stack_chk_fail`）方向错了——官方靠 `-fno-stack-protector`
  保证不漏。契约测试改为**直接校验产物导入表**里没有 `stack_chk` 一类符号。

- **`CreateClientData` 失败被当成致命错误 → 注册死锁（2026-11-29 第九轮）**。
  同一个 ClientData 名字只有第一个创建者能建成功：模块在 `module_init` 里建、
  MConnect 启动时又建一遍，后建的一方必然拿到失败码。旧代码两侧都把失败
  直接 `return`：
  - 模块侧 `map_name()`：`Create` 失败即返回 0 → 整个 `register_client`
    放弃 → 模块连默认 `Command` 通道都不订阅，永远收不到命令；
  - 客户端侧 `setup_channel()`：`Create`/`AddToClientDataDefinition` 失败
    即 `return 0` → 通道标记失败 → 不订阅、不写命令。

  于是"谁先建"决定了桥能不能用，随机出现 `failed`。现在两侧都只把失败
  当"区域已存在，按共享区继续"，只有 `MapClientDataNameToID` 才是硬条件
  （MobiFlight 的模块同样不看 `Create` 的返回值）。新增用例
  `MConnect/test/wasmbridge_test.c [11]`（`Create` 故意返回 `E_FAIL`，
  断言仍进入 `REGISTERING` 且照常发出 `MF.Clients.Add.mconnect`）。

- **`.Finished` 回包发错了区域**：MobiFlight 的实际实现是
  `SendNewClientResponse(client, nc)` → `SendResponse(data, client)`，即回给
  **发起注册的客户端**的 `Response` 区；我们之前只写进新客户端自己的
  `Response`，客户端若只订阅默认通道就永远等不到（超时的另一半原因）。
  现在两个区域都写一份，并在日志里分别打 `ack -> requester` / `ack -> self`。

- **`commit_pages` 差点变成 import（模块实例化杀手）**：加文件日志后用上
  stdio 的文件缓冲，Asobo 版 wasi-libc 的 sbrk 会把自定义扩展
  `__wasi_commit_pages`（`wasi/api.h:2277`）拉进导入表。MobiFlight 的模块
  导入表里**没有**它，宿主是否导出无保证 —— 缺一项就整模块静默不实例化。
  在 `module.cpp` 里定义了 `__imported_wasi_snapshot_preview1_commit_pages`
  把引用吃掉（只依赖 `memory.grow`，commit 只是宿主侧物理页提示）。
  `tests/test_wasm_bridge_contract.py` 新增
  `test_no_asobo_only_wasi_extensions` 锁死。

### Added

- **WASM 模块自带文件日志 + 心跳**（`wasm/xflysim-bridge/module.cpp`）：
  `module_init` 第一句就按候选路径开 `xflysim-bridge.log`，逐步记录
  `SC_Open hr=` / `subscribe` / `CallDispatch` / 每个区域 `map`+`create` 的
  返回值 / `boot probe` / 收到的前 40 条命令。`--dump-wasm` 在 `failed` 时
  自动把这份日志末尾 12 行打出来（`wasmbridge_dump_module_log()`），
  省掉"猜是没加载还是没跑通"这一步。
- 模块在还没有真实客户端注册时每 180 次派发往默认 `Response` 写
  `XFYSIM-HB <n>`；客户端识别后打
  `wasm: 模块心跳 "…"（模块在运行，但注册回包没到）`。
- 模块订阅 `FlightLoaded`，收到后重新映射并重新订阅所有客户端通道
  （`reenlist_all()`），避免换机/载入飞行后 ClientData 区被重建导致"连过一次
  就再也不响应"。


- **WASM 桥永远 `failed` 的真根因：import 的 `HANDLE` 类型写成了 i32（2026-11-29
  第八轮，已部署待真机验证）**。真机 `--dump-wasm` 一直报
  `注册超时（WASM 模块未加载/未响应）`，连回退到 `MobiFlight.*` 也超时。
  逐层排查后确认：模拟器**已经把包编译成 DLL**
  （`LocalState\packages\xflysim-bridge\m1cff03aee066f84f_0.dll`，67 KB，
  22:19 生成），说明包被识别、模块被 AOT 编译，但 `module_init` 从未执行、
  `SimConnect_connection` 里也没有本模块的名字。
  比对两个**确实能在 2020 里跑**的模块（`MobiFlightWasmModule.wasm`、
  `FSUIPC7_WASM.wasm`）的导入表发现：MSFS 的 WASM host 按自身原生 x64 签名
  提供 `env.SimConnect_*`，**`HANDLE` 是 `i64` 而不是 `i32`**
  （`SimConnect_Open` 首参是"指向 i64 句柄的指针"= i32、第 5 参
  `hEventHandle` 是 i64）。类型不匹配时导入绑定失败，模块静默不实例化 ——
  这正是"有 DLL 产物、但永不连 SimConnect、且零日志"的原因。
  改法：`module.cpp` 用 `typedef long long ScHandle` 重写 10 个导入声明，
  `g_h` 改 `ScHandle`；并新增
  `tests/test_wasm_bridge_contract.py::TestWasmImportSignatures`（3 项）
  直接解析 wasm 类型段，锁定"句柄必须 i64"并与 MobiFlight 模块逐项比对。
  同时修 `SIMCONNECT_RECV_ID_EVENT_FRAME`：正确值是 **7**（原写 14，那是
  `CUSTOM_ACTION`），导致"按帧读 LVar"永不触发、LVars 区不刷新。

- **新增 WASM 模块自检探针 `XFYSIM-BOOT`**：`module_init` 成功后往默认
  `Response` 区写 `XFYSIM-BOOT ok ver=0.0.2`；MConnect 建好通道后用
  `PERIOD_ONCE` 读一次，日志打
  `wasm: 模块自检 "…" → WASM 模块已加载并跑过 module_init`。
  这样"模块没加载"与"加载了但 SimConnect 打不开"在日志里能直接区分，
  不用再靠猜。

- 顺带核实并写死两处易错契约（`SimConnect_RequestClientData` 只有 **9** 个
  参数、`cbUnitSize` 属于 `SimConnect_SetClientData`），契约测试会拦住误改。

### Added

- **自研 WASM 桥改为 ClientData 协议，MSFS 2020/2024 全系列通用（2026-11-29，
  真机验证待办）**：原 `xflysim-bridge` 走 CommBus（`fsCommBusRegister/Call`），
  那是 MSFS 2024 专属——2020 模拟器与其 SimConnect.dll 完全没有 CommBus 导出
  （本体 91 导出、SDK 80/91 导出，0 个 CommBus；2020 安装树 CommBus 字符串 0 命中），
  所以 2020 上自研桥根本加载不了，打包说明里那句「2020 仍需 MobiFlight」就是这么来的。
  现在 `wasm/xflysim-bridge/module.cpp` 重写为 **MobiFlight 兼容的 ClientData 协议**：
  `env.SimConnect_*` 手动导入 + `env.execute_calculator_code`（都有 2020 wasm host
  导入表实证），实现 `MF.Ping/Version/Clients.Add/SimVars.Set/Add/Clear/
  Config.MAX_VARS_PER_FRAME.Set` 子集。MConnect 的 `wasmbridge.c` 零改动（本来就是
  这套协议客户端），一份 wasm 通吃 2020+2024，去掉 MobiFlight 依赖。
  修正两个真机会致命的布局错误：`SIMCONNECT_RECV` 基类是 `dwSize/dwVersion/dwID`
  （原写成 `dwID/dwSize`）、`DATATYPE_STRING256=9 / FLOAT32=3`（原用错 0x2A/0x24）。
  静态校验通过（10 个导入齐全、CommBus 导入=0、导出/协议字符串齐全，wasm 29,311B）；
  **真机验证未做**（本机无法启动 MSFS），见 wasm/xflysim-bridge/README.md 待办清单。

- **断流恢复误差收敛控制器（vPilot 3.0.7 "Fix rubber banding bug" 借鉴）**：
  vPilot/xPilot 的核心优点：**绝不瞬移渲染中的飞机**。旧实现外推耗尽后
  直接 `snap_to()`——包间隙恢复的瞬间飞机跳到恢复位置，观感就是橡皮筋。
  现在 MConnect/XConnect 两处兜底路径（渲染点早于缓冲最旧帧 / 外推耗尽
  停在最新帧）改为向目标按 τ=AI_CONVERGE_SEC（2s）**帧率无关指数收敛**
  （alpha = 1-exp(-dt/τ)，dt 按 0.25s 限幅防卡顿帧一步到位）：首步落在
  "外推位置与目标之间"，随后逐帧单调逼近，修复点追上缓冲时位置连续
  无缝交接。大跳（>SNAP_DIST_M，重连/重生）仍瞬移；配合地面低速保持
  （<20kt 不外推），滑行断流不再又冲出跑道又橡皮筋。
  测试：players_test [7] 收敛回归（首步介于中间 / 40 帧后贴住目标）；
  C 10/10、XConnect 编译通过、Python 全绿。
- **机组显示范围对齐 vPilot 默认值（40nm 距离门 + 2nm 滞回）**：
  我们此前没有任何距离门 —— roster 全员建 AI/加载 CSL，满员场景上百个
  对象（模型加载/LOD/物理）白白拖累性能。vPilot 默认绘制距离 40 NM
  （Ross Carlson：注入的飞机同时是 TCAS 目标，"many TCAS systems can
  draw targets out to that distance"；不关心 TCAS 可缩到夜间灯光可见
  距离 ~20nm），数量超限时保留最近的 N 架。
  - **MConnect**：update_players 加距离门 —— 本机位置可用时，创建门
    40nm（AI_DRAW_DIST_M，不消耗创建退避计数），已建/待建对象超出
    42nm（+2nm 滞回防边界抖动）→ 移除 AI，回范围内自动重建（机型
    匹配缓存保留）。范围外玩家照常跟踪 roster，只是不画。本机数据
    无效时不设门（桥刚连上还没有本机位置时照常渲染）。
  - **XConnect**：同构距离门 —— CSL 加载门外不加载（不置 tried、不
    消耗每 tick 加载预算），已加载实例超 42nm 释放（tried 复位，回
    范围自动重载）。
  - 数量上限"最近 N 架"暂不做：40nm 门 + PLAYER_MAX(256) 已覆盖
    vPilot 默认场景，其"最近 N"只在用户把数量上限设得很低时才起作用。
  测试：C 10/10、XConnect 编译通过、Python 全绿。
- **借鉴 vPilot 的模型操控（RPM 油门推导 + CG 精确地面钳制 + 初始加载三修）**：
  vPilot 闭源，但其 ChangeLog、开发者论坛复盘（Ross Carlson 原话）与
  swift 的同协议实现足以还原操控设计：
  1. **发动机转速进 ACC（vPilot 3.12.0 / swift 0.16.0）**：ACC engines
     值带 `rpm_pct`（swift 键名，整数百分比，来源 GENERAL ENG PCT MAX
     RPM，发送端带 -30 怠速偏移）。接收侧宽容解析（rpm_pct/rpm/n1），
     随 roster 透传；**swift 已验证"AI 不能直写转速"，接收端写由 rpm
     推导的油门杆位**（过原点线性 rpm/70 → 0..1，怠速 0、70%+ 满杆）
     —— 引擎声音/转速动画随对端真实状态，取代油门 0.8 恒兜底。⚠️
     我们**上报**的 ACC 不加 rpm_pct —— 服务器多一个未知键整块丢弃。
  2. **static_cg_height + CG 地面钳制（vPilot 3.3.1/3.4.1）**：ACC 可带
     `static_cg_height`（英尺，0..40 合法窗）。地面钳制目标从"场面标高"
     升级为"标高 + CG"—— 轮子精确落地，不再把 CG 当轮子把起落架埋进
     地面一小截（引擎吊舱被地形切掉）。仍是"明显不合理才纠正"
     （±150ft），不引入跳变。
  3. **初始 Airspeed=0（vPilot 3.11.3，"gear not being down for arrivals"
     根因）**：INITPOSITION 的 Airspeed 高于机模上限（FSLTL A320=209kt）
     时，MSFS 2024 之后静默吞掉放轮动作 —— 空中重建的飞机（巡航地速
     400+kt）起落架从此放不下。vPilot 的修复就是初始 Airspeed 改 0；
     运动由 50Hz 位置/速度写入接管。
  4. **灯光就绪窗口 + OFF→ON 刷新（vPilot 2.8.4，Ross 原话）**：模型
     创建后 ~5s 内灯光命令被 MSFS 静默忽略（灯光回读累计千次漂移的
     机制）。创建 5s 内不写灯；到点全灭、0.1s 后点亮真实状态（MSFS
     需要一次状态变化才登记），之后周期重申 + 回读漂移降级事件全量。
  5. **初始加载门（等首选库就位，消除"先建后翻"churn）**：目录增量
     扫描头几秒只有先扫到的库可用 —— 实测偏好 FSLTL 但创建时 FSLTL
     未扫到 → 先建 AIG（含一轮异常风暴），9s 后翻模重建。现在偏好库
     首批条目到达前不创建（1s 重查、不动长退避、上限 15s 超时按现有
     目录建），一次建成正确模型。
  测试：aircraft_profile +4（rpm_pct 解析/越界丢弃/增量合并/上报形状无
  rpm 键）；players_test [8] 油门推导 4 断言；lifecycle 灯光守卫更新；
  C 10/10（players_test 26/26）、Python 全绿。

### Fixed

- **WASM 桥首次真机验证即 `failed`：四处独立致命错，任何一处都足以让桥
  完全连不上，且全都不报错（2026-11-29 第八轮，实测
  `MConnectConsole.exe --dump-wasm` → `WASM 桥状态: failed`；同一份输出里
  `--scan-only` 完全正常，说明与机型匹配无关）**：
  ① **接收报文头漏了 `dwObjectID`**（`wasmbridge.c` 与 `pmdgbridge.c` 各一份
  手写结构）→ `dwDefineID` 及其后所有字段整体前移 4 字节，
  `d->dwDefineID == CD_DEF_STR/CD_DEF_FLOAT` 永远不成立，响应与 LVars 全被
  丢弃，注册 5s 超时判 failed。改为复用 `sc.h` 里已经写对的
  `SC_RECV_SIMOBJECT_DATA`，PMDG 侧补上字段；载荷起点从 `sizeof()-1`
  改为 `offsetof()`（前者算进了尾部对齐补齐）。
  ② **`CreateClientData(..., 0x1)` 把 `READ_ONLY` 当成了 `ALLOW_SHARED`**：
  `SimConnect.h` 里根本没有 ALLOW_SHARED，`0x1` 是"只允许创建者写入"。
  两侧都按 0x1 建区 → 谁也不是稳定创建者 → 命令/响应单向堵死。两侧统一
  改 `DEFAULT(0)`。
  ③ **`RequestClientData` 的 origin 传了 `SC_UNUSED`(0x7FFFFFFF)**（非法偏移，
  SimConnect 直接 E_FAIL，通道根本没订阅上），且 `sc.h` 的函数指针原型
  少两个参数（`dwReserved/cbUnitSize` 实际是 `origin/interval/limit`）。
  原型改成 9 参数，调用点 origin/interval/limit 全 0。
  ④ **两侧区域尺寸不一致**（客户端 256/128 vs WASM 1024/4096）→ 后建一方
  Create 失败。统一 1024/1024/4096，并把客户端 LVars 定义改为按字节
  （原来传 `DATATYPE_FLOAT32` 只覆盖 4 字节，每帧只回读 1 个变量）。

  另外三处"装了模块也不生效"的独立原因一并修掉：
  - **wasm 把 `__stack_chk_fail/_guard` 当成 `env` 导入**：MSFS 的 WASM host
    不导出这两个符号（比对现成可用的 MobiFlight 模块 270 项 env 导入，0 命中），
    模块实例化就失败、连"加载"都没有。编译加 `/GS-` + 源码本地定义兜底；
    **去掉 `--allow-undefined`**，让这类符号在链接期直接报错而不是静默变成
    import（本次就是靠移除它才暴露出这两个符号）。
  - **通道前缀与 MobiFlight 撞名**：MobiFlight 模块注册的正是
    `MobiFlight.Command/Response/LVars`，两者同装时会抢同一块区域。
    自研桥改用 `XFlySimBridge.*`；MConnect 优先用它，5s 无应答再回退
    `MobiFlight.*`（照顾只装了 MobiFlight 的机器），两个都超时才 failed。
  - **社区包不合格**：`manifest.json/layout.json` 被 PowerShell
    `-Encoding UTF8` 写出 UTF-8 **BOM**（能正常工作的 MobiFlight 包是无 BOM 的），
    且包里多放了一个 `layout.json` 未登记的 `README.md` —— 任一都足以让
    MSFS 判包无效、静默不加载。改为无 BOM 写出，README 移出社区目录
    （放 `mconnect-0.0.2\xflysim-bridge-README.md`），打包脚本先清空旧目录；
    `layout.json` 的 `date` 也从 `0` 改为真实 FILETIME（与 SDK PackageTool
    产物一致，`0` 相当于 1601 年，没理由留这个差异）。

  `--dump-wasm` 现在直接打印「失败原因: …」（通道名 + HRESULT 或注册超时），
  并按两类前缀各等 5s；`wasmbridge_dump` 也输出最后错误。
  测试：新增 `tests/test_wasm_bridge_contract.py` 18 项（报文头字段顺序、
  载荷 offsetof、CreateClientData 标志、RequestClientData 9 参数与 origin=0、
  两侧区域尺寸相等、wasm 导入表白名单/无 `__stack_chk_*`、包 layout 与目录
  逐文件一致、尺寸精确、无 BOM）；wasmbridge_test 45/45、pmdgbridge_test
  67/67、players_test 70/70、CTest 10/10、Python 432/432。
  发布包已重打（client 4 / mconnect 11 / xconnect 4，三份 SHA 全通过），
  新 wasm（29,033B，sha256 `5911545e…4a41`）已部署到
  `L:\MSFS\Community\xflysim-bridge`（旧包备份在
  `打包\_backup-xflysim-bridge-1657`）。
- **进港/落地机组不出现，必须重连 FSD 才建模型（2026-11-29 第七轮，
  实测 mconnect.log：CCA1378 在 roster 里存在十几秒，但整份日志只有
  "已从 roster 消失，清理"，从未出现 match/create）**：三段断点同时补。
  ① Python `model.py` 的 `on_roster_changed` 全仓从未赋值，`_on_fsd_packet`
  收到新玩家/位置后只调了一个空回调，完全依赖 1Hz `_push_loop`；现在
  `_notify_roster_changed()` 在「新玩家入表 / 位置无效→有效 / PI 补齐机型
  航司尾号 / 飞行计划补机型 / 玩家离开」时立即 `push_roster()`。新增
  `PlayerTrack.has_pos` 区分"有身份没位置"与真实位置，避免幽灵首包。
  ② MConnect `handle_player_list` 新增新玩家入表日志；身份变化时除清
  `retry_at` 还作废 PENDING 的旧 `create_request_id`（迟到回包不会用旧机型
  建出来）；位置首次有效时清 `create_blocked/retry_at` 立即重试。
  ③ `update_players` 新增创建阻塞原因 `AI_BLOCK_NO_POS / RANGE`：门外/
  无位置时每 10s 打一条含 callsign/icao/airline/reg/dist 的日志；条件恢复
  走 `ai_unblock()` 清退避并立即 `ai_create()`（覆盖"本机位置刚从不可用
  变可用""机组刚进 40nm"）。另加 `AI_PENDING_TIMEOUT_SEC=6s`：创建请求
  被模拟器吞掉时从 PENDING 转 FAILED 重试，旧实现会永久卡 PENDING。
  目录匹配失败不再 `return`，强制 `ZZZZ`/`Generic Airliner Twin Engines
  Asobo 00` 兜底，保证任何机组都有可创建模型；`--scan-only` 增加 A388 抽样，
  实测 CCA+A320/B738/A388 均命中（A388→FSLTL_A388_ZZZZ）。
  测试：players_test 新增 [14] 7 断言（门外→门内、无位置→有位置、PENDING
  超时），70/70；CTest 10/10；Python 414/414（新增新玩家/首次位置/PI 变更
  即时推送 3 例）。
  **发布包已重打（2026-11-29 21:20）**：此前 `打包\mconnect-0.0.2\MConnect.exe`
  停在 18:21（旧），`MConnect/build` 已是 21:15 含修复——这就是"改了没效果"
  的真正原因。结束占用进程后重跑 `tools/build_package_dir.py --version 0.0.2`，
  client 4 / mconnect 11 / xconnect 4 个文件全部重写，三份 `SHA256SUMS.txt`
  逐条 `sha256sum -c` 通过；重打包前先用 `grep` 确认源 exe 内含本轮五条新日志
  文案（创建条件恢复 / 位置首次有效 / 新玩家进入 roster / Generic Airliner
  Twin Engines / 身份更新），避免再拷进旧二进制。
- **客户端双开导致 roster 双推 / AI 反复删建（2026-11-29 第六轮）**：
  `webapp.py` 入口新增 Windows 命名互斥锁 `Local\XFlySimClient-SingleInstance-<版本>`，
  在 `run_web()` 建窗口、连 FSD、拉 MConnect 之前抢锁；重复启动只写一行
  `[single-instance]` 日志后退出。句柄全局持有到进程退出，崩溃由 OS 自动释放；
  非 Windows / ctypes 异常降级为不保护。实测 `acquire_single_instance()` 连续
  两次 True/False，日志落盘。0.0.2 client 包已用 PyInstaller 重打
  （`XFlySimClient.exe` SHA `fed21223…985e`），三组件 SHA256SUMS 全通过。
  **包内 exe 端到端复验（2026-11-29 21:21）**：外部先 `CreateMutexW` 占住
  `Local\XFlySimClient-SingleInstance-1.0.0`（注意名字用的是 `CLIENT_VERSION`
  1.0.0，不是包版本 0.0.2），再启动包内 `XFlySimClient.exe` → **2.7s 内退出码 0
  自行结束**，不建窗口，`打包\client-0.0.2\logs\xflysim-2026-11-29.log` 落下
  `[WARN] [single-instance] 已有 XFlySimClient 在运行，本次启动已退出`，无进程残留。
  此前用户机器上 20:43 出现的两个 `XFlySimClient.exe` 跑的是**包内 16:59 旧 exe**
  （那时还没有单实例代码，包目录 exe 陈旧），不是保护失效；新包已覆盖。
- **AI 高速机型删建循环 →「模型加载不连贯」（2026-11-29 第五轮，实测日志
  mconnect-0.0.2 18:00~18:01：3 架战斗机 3 分钟内 create×39/remove×30，
  每架 ~10s 一轮删建）**：昨天（第四轮重连修复）给探针加的位置漂移重建
  用「回读 vs 渲染点固定 1km 偏差」判"写入未生效"，但渲染点自带
  RENDER_DELAY（1.5~8s）网络滞后、MSFS AI 对象跟随写入流又有数秒追点
  滞后 —— 巡航机型常态偏差就有 1~3km，任何超过 ~250kt 的飞机都被误判
  成"写入未生效"→ 删对象重建 → 模型 LOD/贴图反复重载、引擎声每轮从头
  起播（用户看到的"模型加载不连贯"）。冻结判据改为**运动感知**：
  比推进量不比绝对位置 —— 渲染点每探针窗推进 `exp_m`、回读自推进
  `got_m`，`偏差>600m 且 got<exp×0.5` 才算"对象没跟上"；滑行/停机慢速
  窗（`exp_m<80m`）不做判据。追踪中的对象 `got≈exp` 与滞后大小无关，
  4 窗连续验证零误报；冻结对象推进≈0 而渲染点照跑，连续 2 次（≈4s）
  仍按时重建（CSN7556 卡 ZBAA 那类残影检测能力保留）。
  同轮修两处探针簿记：①`probe_sent` 在 ai_remove/对象分配时清 0，会让
  新对象首针没发出去就撞超时窗（实测日志「无响应 514463.6s」＝uptime
  级差值）→ 改置当前时刻；②数据帧整体停滞（模拟器卡顿/加载，本轮实测
  4 次停滞重连）期间探针发出去也回不来，旧逻辑把整个 roster 逐个"超时
  重建"、重连后又清场重建一遍（双重全量 churn）→ 帧龄>2.5s 时探针静默
  挂起，帧恢复自动续测。测试：players_test 冻结用例改为运动判据喂帧 +
  新增「追踪滞后（恒差 2.2km 但同步推进）零误报」回归；Python 源码断言
  换 `AI_DRIFT_MAX_M/MIN_ADV_M/MOTION_RATIO`。CTest 10/10、Python 409 全绿。
  修复已编进 `MConnect/build`，0.0.2 发布包随后重打（旧包 exe 停在 16:59，
  用户一直跑到的是旧逻辑）；`build_package_dir.py` 的 SHA 清单排除运行日志。

- **engines 已上报但站点 API 仍为 null（2026-11-29 第四轮）**：
  PI 的 `ENGINES=` 只是第 4 槽占位（服务器/swift 都忽略取值），engines
  唯一来源是 `$CQ…:SERVER:ACC` 的 `config.aircraft.engines`。本轮堵住
  五条"本机日志看着全对、站点仍 null"的残余路径：
  1. `normalize_icao("A33X")` 把库外码模糊匹配成单发 `A33`，台数从 2 掉 1
     → 族前缀表冲突时放弃猜测，保留原码走 heuristic。
  2. 重连/登录后 `_acfg_full=None` 时全量 ACC 直接 return → 无部件帧也
     发最小全量；`model.py` 在 STATE_ONLINE 与身份变化时显式补发。
  3. 004 误归因永久关闭 SERVER ACC 通道 → 60s 后自动重探，日志明确
     区分"本机已发"与"服务器未采纳"。
  4. 增量 ACC 引擎状态未变时不带 engines → 沿用上次真实状态注入，
     不注入"全关"（避免误画对端 AI）。
  5. MConnect 台数记忆表可能被首帧偶发脏值污染 → 连续 3 帧稳定且
     不低于会话最大值的实测才写表。
  另外 `report_identity` 默认不再往 LIVERY 附尾号、`pi_sendable` 要求
  EQUIPMENT+LIVERY 同时在位、`verify_site_aircraft.py` 的 engines 本地
  真值改从 ACC 原文读（`ENGINES=0` 不再判 OK）。
  核对 pyfsd（`tonestory6809/pyfsd` HEAD `fa3cafa`）：本体把
  `$CQ…:SERVER:ACC` 当未知查询静默丢弃、不解析 JSON、无站点 API、
  `Client(slots=True)` 无 engines 字段——最后一跳在服务器/插件侧，
  最小复现报文与服务端补丁建议见 `docs/上报四字段-根因与修复.md` §12。
  测试：新增 `tests/test_verify_site_aircraft.py` 与 8 条 Python/C 回归；
  CTest 10/10、Python 397+ 全绿。

- **断线重连后 AI 模型不跟随真实位置 / 冻结残影（2026-11-29 第三轮）**：
  断线 1~30s 再连后，模型出现在旧位置/0,0、跟随一段后冻结。五条链叠加：
  1. **MConnect 位置缓冲被断线污染**：`push_fix` 把 20s 空档喂进
     `avg_interval` → `player_delay` 冲到 8s，且 ring 里断线前旧帧仍在，
     `converge_to(oldest)` 直接收敛回旧机场。新增 `POS_GAP_RESET_SEC=2s`
     断流识别：下一包清 ring/平均间隔/收敛计时，强制吸附新位置；
     `interpolate_player` 另加"渲染点 vs 最新包 >SNAP_DIST_M"吸附门，
     防止整条 ring 都停在旧机场时被平滑推回去。
  2. **重建后不吸附**：`ai_remove`/`players_on_assigned_object` 都保留
     `have_first_fix`/`cur_*`，新对象在最新包出生后同一帧又被旧插值点
     覆盖。新增 `players_reset_position(p,1)`：只保留最新一帧网络位置，
     旧 ring 全清，首帧写入=出生位置=当前网络位置。
  3. **位置写入被沉降/宽限期跳过**：出生沉降 0.6s 原来整帧 continue，
     期间模拟器 AI 接管。现在位置/速度从对象分配首帧就 50Hz 写，
     沉降只推迟部件/灯光/标签；宽限期从不影响位置。地面低速写零速度，
     避免滑行被旧地速推出跑道。
  4. **冻结残影检测过慢**：位置漂移检测沿用 8s 部件宽限，探针 2s 一次，
     最快 10s 才重建。新增 `AI_DRIFT_GRACE_SEC=2s`（仅位置），连续
     2 次 >0.01° 即删对象重建（≈4s），部件/灯光/呼号仍用 8s 宽限。
  5. **客户端上层绕过"断线保 roster"**：`model._on_fsd_socket_down`
     本身不清 roster，但 gui/webapp 的意外断连回调调用 `stop_fsd()` →
     `_clear_roster()` 推空名单 → 插件 3s 删光 AI。现在 `stop_fsd(
     clear_roster=False)` 只拆 FSD，保留 roster 的模型实例供重连复用；
     `start_fsd(keep_roster=True)` 不清表。登录完成（`on_online`）与
     桥重连都立即推全量 `Send:OPD:FSD9`，并清 PIR/ACC 请求节流；
     桥客户端缓存上一份 roster，重连握手后先补发。远端幽灵坐标
     （≈0,0 + 空机型）在客户端与 C 侧双层门控丢弃。
  测试：`players_test` +9 条（62/62）、`test_mconnect_ai_lifecycle`
  +14 条（42/42）；CTest 10/10、Python 397/397。

- **站点 aircraft 四字段仍为 null + MC 采集侧脏数据（2026-11-29 第二轮）**：
  对照 pyfsd 协议实现与 MC 采集链，定位到十条残余路径：
  1. **LIVERY 带尾号后缀**（`SWIFT_A672-B-8493`）让服务器 `A<id>` 反查失败 →
     整条 aircraft 段静默丢弃、四字段全 null；`LIVERY_INCLUDE_REGISTRATION`
     改为默认 `False`，尾号只走 `REG=`。
  2. **004 误归因**：服务器拒绝 PI 扩展键的 004 被判成"ACC 不支持 SERVER" →
     永久关掉 engines 唯一通道。现在 `_send()` 分别记 PI/VI/^/ACC 时间，
     004 就近归因，PI 在 1.5s 内发过时不关 ACC。
  3. **令牌桶掐断 SERVER 全量 ACC**：`@94836` 先占令牌 → `break` 掉 SERVER。
     `_acfg_targets()` 改为 SERVER 优先且其令牌不足也强制发。
  4. **身份兜底变化不触发 PI 重发**：`refresh_identity()` 暴露
     `_identity_changed` 合并进重发判据；同时把 `aircraft_name` /
     `measured_engines` 透传给 session，`_ensure_engines()` 与
     `resolve_identity()` 四级兜底对齐。
  5. **采集器 PIR 被普通玩家顶掉 / FSIPIR 应答无四字段**：只记录
     `is_pi_collector()` 命中的请求者，FSIPIR 补一条 `PI:GEN`。
  6. `_audit_pi()` 把 `ENGINES=0` 计入 `missing`，自检不再掩盖 null。
  7. **MC NaN 污染整包**：`throttle_ratio`/`spoilers_ratio` 未消毒 →
     `%.2f` 输出 `nan` → 非法 JSON → 客户端整条 flight_data 丢弃；
     已加 `sane()` 并在输出前兜底。
  8. **本机 NaN 坐标消毒成 (0,0)**：带有效尾号的幽灵帧绕过 Python 僵尸护栏；
     改为 last-good 坐标，无效帧沿用上一帧。
  9. **A350 灯光 LVar 无到达标志**：2020 上注册失败时每帧把标准灯清零；
     加 `g_ini_lt_valid`，无数据不覆盖。台数记忆改在三级兜底后写入且只升不降；
     燃烧位以 `g_combustion_trusted` 对齐 XP 的权威来源优先语义；
     `gear_deploy` 从二值改回 0..1 连续值（与 XConnect 同义）。
  10. **富探针长度门错误**：`sizeof(AiPoseRaw)=104B` 挡掉了 84B 的
      `AiProbeRaw` 回包 → 正常路径下冻结检测完全失效；门控改为只需
      `2*sizeof(double)`。`datadefs_write_ai_engines()` 台数未知时从
      `engines_on` 最高位推导，4 发全开不再只写 1 号。
  所有改动**未改任何线上线序**，XC 侧无需改动；文档 `docs/上报四字段-根因与修复.md`
  与 `docs/FSD_PROTOCOL.md` 同步纠正了过时的 LIVERY / ENGINES 结论。
  测试：Python 383/383；C players_test 53/53、radio_test 49/49。
- **落地/滑行机组在 MSFS 场景里不显示（2026-11-29）**：五条独立缺陷叠加，
  任一都能让玩家"有尾号、有航司、有 ICAO"却一架都看不到：
  1. **距离门用了假坐标**：断线后 `g_flight` 停在最后一帧（实测常在 (0,0)
     附近），roster 缺经纬度时也按 0 入队。新增 `players_pos_usable()` /
     `players_local_pos_usable()`：NaN、Inf、(0,0)、>2s 陈旧帧一律不启用
     40nm 创建门 / 42nm 移除门；对端假坐标也绝不拿去建 AI。
  2. **创建降级链不完整且失败日志不可诊断**：旧实现只在有涂装/模块化时
     才走 `_EX1`，2024 上无涂装的 legacy 条目直接掉基础版；现在无条件
     `_EX1(title,livery)` → `_EX1(title,"")` → 基础版，失败时一条日志给全
     title/livery/尾号/HRESULT(数值+可读名)/退避档位。初始 Airspeed 强制 0。
  3. **2020 模块化过滤被变体分绕过**：旧 `-100` 扣分挡不住 REG 100 + 变体
     +8 的条目（仍剩 8 分），选中后 `AICreateNonATCAircraft` 必失败。
     改成打分前硬跳过；冷门机型仍回 41 条 Asobo 内置表。
  4. **宽限期写入丢失**：`ai_grace_flush()` 提到所有 ACTIVE 对象共用，
     不再埋在 `ai_write_parts` 的 `has_parts` early-return 后面；8s 后
     位置/部件/灯光/引擎/ATC ID 全量重写。`AIReleaseControl` 失败会重试，
     宽限期从移交成功时刻起算；`ai_remove` 补清 `atcid_written`。
  5. **失败重建吃满创建退避**：`create_attempts` 改为只统计整条创建链
     都失败的次数；`SetDataOnSimObject` 任何失败都 `ai_remove` + 2s/5s
     短退避重建，不消耗它。探针回读 NaN 按漂移计，连续 2 次 >0.01°
     必定删对象重建。
  测试：players_test 新增 [9]-[11] 26 条（模拟三级降级/退避/宽限期/
  控制权重试/写入失败/探针漂移/距离门）；catalog_test 新增 [18]-[20]
  9 条；CTest 10/10、Python 376/376。
- **站点 `aircraft.engines` 仍是 null / MC 换机模后报 0 台（2026-11-29）**：
  两条独立缺陷叠加，症状都是"engines 没上报"：
  1. **MConnect 侧台数记忆缺失**：`NUMBER OF ENGINES` 在 WASM 机模未就绪、
     重载飞机/换涂装时先给 0；旧逻辑据此上报 `engine_count=0` 并整键省掉
     `engines`，只能靠客户端机型库兜底。新增**按 ICAO 机型码的进程内记忆表**
     （`datadefs_remember_engines` / `engines_memo_get`）：同一机型本次进程
     读到过真值后，后续帧直接用；实测值永远优先于记忆；未记录过的机型仍报 0
     （= 未知，不编造）。radio_test 新增 4 条断言（含"实测优先"与"不编造"）。
  2. **PI 槽位被 `REG=` 顶掉**：客户端在台数未知时省略 `ENGINES=`，而服务器
     对 PI 组**按位置**取第 4 项 → 拿到 `REG=<尾号>` → 转数字失败 → engines
     恒 null。现在只要 LIVERY 在，第 4 槽永远是数字型 `ENGINES=<n>`（0 = 未知，
     与 ACC `engine_count=0` 同义），`REG` 永远是最后一键。
  3. **台数解析补到四级**：`aircraft_db.resolve_engines()` = 模拟器实测 →
     swift 机型库精确记录 → 机模名反查 → 机型族前缀表（A340/A380/B747=4、
     窄体双发=2、单发活塞/涡桨=1、MD-11/DC-10=3 …）。库外码（如 `A32Q`）
     不再被模型名模糊匹配到错误机型；`SHIP`/`BALL`/`ZZZZ` 仍保持"未知"。
  4. `lookup()` 改为 designator 索引（O(1)）：它是 `_ensure_engines()` 的
     热路径，原来每条 PI/ACC 都全表扫 1 万条。
  测试：Python 370 全过（新增 `tests/test_engines_resolution.py` 11 条）；
  CTest 10/10（radio_test 45 断言）。
- **MSFS 呼号标签依旧不显示（ATC ID 死在宽限期内 + overlay 心跳取证）**：
  两条呼号显示路径、两个问题：
  1. **内置机模标签（ATC ID）只写一次且恰好死在宽限期内**：对象激活后
     ~0.6s（AI_SPAWN_SETTLE）写 ATC ID 并置 `atcid_written=1` —— 而控制权
     移交要 8s，宽限期内的写入被模拟器静默丢弃（位置/襟翼同款病根），
     S_OK 照样返回 → 永不重写 → 标签永不显示。现在宽限期结束随部件/
     灯光/引擎一起重写呼号；探针回读追加 `ATC ID`（String32，AiProbeRaw
     84 字节），漂移即作废 `atcid_written` 触发重写，`atcid_rb_drift`
     节流日志可观测。
  2. **overlay（自绘呼号标签）零轮询无法归因**：实测全天 mconnect.log
     零条 roster snapshot 记录 —— 只在玩家数变化时打日志的设计无法区分
     "InGameMarkers 覆盖页没被 MSFS 加载（layout.json 不符/MSFS 未重启，
     JS 根本没跑）"和"轮询正常但无玩家"。加 60s 心跳：有轮询打
     `overlay 轮询存活（60s 内 N 次）`，开了 labels 却零轮询打
     `overlay 60s 内零轮询 —— 页面未加载或 MSFS 未重启`。
     ⚠️ overlay 属 MSFS 包内容：layout.json 修复后 **MSFS 必须重启**
     才会重新加载 JS —— 若重启后心跳仍报零轮询，查 Community 包是否
     被禁用/排序。
  测试：lifecycle +2 守卫（ATC ID 宽限重写 + 回读自愈、overlay 心跳日志）。
- **断线抖动即全场景消失 / 滑行转弯切出跑道 / 部分机模灯光永远不对（CHH7956 三症状）**：
  mconnect.log 取证（该机 23:42-23:51 会话）：
  1. **FSD 断线 1s 即清空整个场景**：`_on_fsd_socket_down` → `_clear_roster`
     → 插件 roster_miss 3 帧删对象 → 重连后重建（目录匹配 + 出生沉降）。
     实测该机落地正好赶上 23:42:22 断线 —— "落地后飞机消失，重连才回来"。
     断线期间位置包本来就不会更新，现在**保持 roster = 飞机原地保持**
     （对端真离线由 PLAYER_TIMEOUT/ATC_TIMEOUT 自然超时清理，语义不变；
     用户主动 stop_fsd 仍清空）。
  2. **地面低速断流按最后速度直行外推**：脱离跑道时赶上包间隙，直行
     3s 正好切出跑道/滑行道边（站点航迹是正常脱离进机位，游戏内冲出
     跑道）。现在地面且地速 < `GROUND_EXTRAP_HOLD_KT`（20kt）时原地
     保持，不外推；着陆滑跑速度高且跑道是直的，照常外推。
  3. **LIGHT ON STATES 掩码写入被部分机模完全无视**：日志实锤
     CHH7956（FSLTL A333）灯光回读累计 1000+ 次漂移、回读恒为模拟器
     默认灯态 0xF。老逻辑事件通道"只在变化时发"，首轮发完
     `lights_sent == lights` 后再也不发 —— 掩码失效的机模从此保持错误
     灯态。现在回读累计漂移 ≥ `AI_LIGHT_EVT_DRIFT`（3）或掩码通道
     不可用时，事件通道**每次重申（2s）全量发 6 盏 ON/OFF**，事件成为
     该机模的权威通道（与引擎 AUTO 事件兜底同构）。
  测试：lifecycle +3 守卫（断线保 roster / 灯光事件兜底 / 地面保持先于
  速度外推）；players_test +2 插值用例（地面 10kt 原地保持、滑跑 60kt
  照常外推）。
- **落地机襟翼/扰流板不动作（宽限期丢弃 + 部件回读自愈）**：
  站点 ACC 明确 flapsPct=75、spoilersOut=true，游戏内 AI 机翼全收起、
  扰流板不动 —— 与引擎"照转"同一类病根的部件版：
  1. **首份 ACC 恰在 AIReleaseControl 宽限期（8s）内到达**：襟翼/扰流板
     的写入被模拟器静默丢弃，此后对端值不变（巡航中襟翼不变）→ 永不
     重写。位置有探针漂移兜底、引擎/灯光有重申兜底，部件结构没有。
     现在宽限期一过（`grace_flushed` 哨兵）作废一次去重状态，
     **部件/灯光/引擎全量重发一轮**（灯光同样受益：首份 ACC 灯态也会
     被丢弃）。
  2. **探针回读补齐部件**：`DEF_AI_PROBE` 追加
     `TRAILING EDGE FLAPS LEFT PERCENT` 与 `SPOILERS HANDLE POSITION`
     回读（52 字节），漂移即作废去重状态触发下一帧全量重写，并累计
     `flaps_rb_drift`/`spoiler_rb_drift` 节流日志 —— 覆盖"宽限期之外
     的丢弃/盖回"。漂移驱动的重写是 0.5Hz 且只在偏离时发生，不会复发
     fycyc C919 起落架对同值 10Hz 重灌响应的问题。
  测试：lifecycle 新增 `test_parts_grace_flush_and_readback` 锁定宽限期
  重发与部件回读；C 10/10、Python 全绿。
- **对端熄火后 AI 引擎照转 / 灯光仍不对（引擎写入三通道 + 部件回读）**：
  站点 ACC 明确 engines 全关、灯光全灭，游戏内 AI 的风扇仍在转、灯态仍是
  模拟器默认。三个根因，全部在 MConnect 注入侧：
  1. **引擎燃烧位只在网络值变化时写一次** —— 模拟器 AI 系统会把引擎状态
     盖回"默认运转"（与 AI 自动点灯同一类问题，`AI_LIGHT_REASSERT` 就是
     为此而生），盖回后我们永远不会重写。引擎写入从 `ai_write_parts` 拆出
     独立通道 `ai_write_engines`：按 `AI_ENGINE_REASSERT`（5s）周期重申；
     探针回读发现漂移时立即重写；掩码通道失效或回读连续 ≥3 次漂移时，
     全关/全开两个边界态改发 `ENGINE_AUTO_SHUTDOWN/START` K 事件兜底
     （320/321，与灯光 300..311、control.h 201..220 错开）。
  2. **部件结构通道失败连坐引擎通道** —— 旧 `if (!g_ai_parts_writable)
     return` 在函数顶 early-return，某架机模导致一次写入失败后，**所有**
     飞机的引擎开关静默失效。现在该失败只禁用起落架/襟翼/油门杆结构写入，
     引擎燃烧位照常下发；去重语义相应移到通道门上
     （`if (changed && g_ai_parts_writable)`）。
  3. **写入生效性不可观测** —— `SetDataOnSimObject` 的 S_OK 只代表"请求
     已排入"，被模拟器无视时 HRESULT 照样成功。新增 `DEF_AI_PROBE`（12）
     探针富定义：原存活探针（2s/次）在位置回读之外追加
     `GENERAL ENG COMBUSTION:1..4` 与 `LIGHT ON STATES` 回读，漂移即触发
     立刻重写并累计 `eng_rb_drift`/`light_rb_drift`（节流日志），把"写没
     写进去"变成可观测数据。灯光重申周期 5s→2s，缩短 AI 自动点灯的对抗
     窗口。注册失败自动退回 `DEF_AI_POS`（仅存活探针）；`AiProbeRaw`
     必须 pack(1)（SimConnect 回包紧排 36 字节，自然对齐会垫到 40）。
  测试：lifecycle 更新去重守卫（`changed && g_ai_parts_writable` 门 +
  early-return 反断言）并锁定重申/事件兜底/回读；C 10/10、Python 346 全绿。
- **联机渲染四问题修复（日志 + 包结构取证定位）**：
  1. **注入 AI 起落架动画循环**（fycyc C919 等自定义机模）：`ai_write_parts`
     的去重条件写反 —— `!changed && 距上次 <10Hz` 才跳过，未变化的部件被
     10Hz 重写。默认机重写同值无副作用，但自定义机模的起落架系统对每次
     `GEAR HANDLE` 写入都会响应 → 同值 10Hz 重灌 = 动画一直循环。改为
     真去重（只在值变化时写，与函数头契约一致）。
  2. **AI 冻结残影**（机组已飞走、飞机仍停在原机场）：探针回包证实对象
     活着但位置从不跟随写入（`SetDataOnSimObject` S_OK 无效）。旧探针只
     检测"死对象"（无回包），冻结对象永远残留 —— 实测 CSN7556 卡在
     ZBAA，机组飞走后模型与呼号都"不在该在的位置"。现在回读位置连续
     2 次（≈4s）偏离写入值 >0.01°（≈1km）即 `ai_remove` + 重建。
  3. **fycyc C919 永远默认涂装**：涂装包 aircraft.cfg 无 [GENERAL]
     （icao 缺失）、`atc_airline="Air China"` 是全名不是 ICAO 码 →
     目录条目无法参与按机型/航司匹配，只有基础包能命中。扫描时从
     `[VARIATION] base_container` 指向的基准包继承 icao；atc_airline/
     标题/包名经常见航司名表（Air China→CCA 等 18 条）推断 ICAO 码。
     另加"航司未知条目 15 分"中间档：对端报未知航司时，"不知道是谁的
     漆"比"确定是别家的漆"更接近真实，绝不串漆。
  4. **客户端断桥僵尸**：桥断开后 `_has_fix` 不清零，位置上报继续拿
     最后已知位置每 5s 广播 —— 对端看到一架永远停在原地的飞机。
     断桥即 `clear_fix()` 停上报（桥恢复后首帧重新置位）。
  测试：catalog_test +7 断言（VARIATION 涂装包复现场景：icao 继承/
  名称表/尾号匹配/未知航司回基础包）；lifecycle 锁定真去重与漂移重建；
  wire 锁定 `clear_fix`。C 断言 511→518。
- **FDX4599（77F）三症状修复**：
  1. **AI 冻结循环**：创建于空中/移动状态的 AI 对象由模拟器 AI 系统保留
     控制权，`SetDataOnSimObject` 全部 S_OK 但对象不跟随 —— 冻结在出生点，
     靠漂移重建每 45~90s 反复重造（位置自然"不对、刷新慢"）。现在对象
     分配后立即 `SimConnect_AIReleaseControl` 申请控制权移交（vPilot/
     xPilot 注入 AI 的标准流程，函数此前已解析从未调用），并给探针漂移
     检测加 8s 移交宽限期，避免移交窗口内误计。重建仍保留兜底。
  2. **B77F 匹配到通用箱体**：`B77F`（777F 货机）不在别名表也不在内置表
     → 落 ZZZZ 通用箱体。别名表补 `B77F→B77L`（777F 为 77L 衍生）、
     `A33F→A333`。本机 FSLTL 的 77F 机队（FSLTL_B77LF_FDX 等）在
     aircraft.cfg 里声明的是 **B77L**（含 `icao_airline=FDX`），别名命中后
     走航司级匹配（78 分）→ FDX4599 直接上 FedEx 涂装。
     **客货机变体区分**：B77L/A333 是客货混装 ICAO（FSLTL_B77L_AAL 客机
     与 FSLTL_B77LF_FDX 货机同 ICAO）。`VariantRule.want` 扩为列表并新增
     按 ICAO 的货机规则 —— 远端 `B77F`/`A33F` 加分货机特征
     （77f/b77lf/cargo/freight），远端 `B77L`/`A333`/`A332` 反向避开货机
     条目（-18）；同航司只有货机条目时仍优先于通用箱体。
  3. **呼号全部不显示（含本轮所有飞机）**：上一轮更新 overlay JS 后
     未同步 `layout.json` 的文件大小 —— MSFS 按布局清单校验 Community
     包，尺寸不符的脚本被拒载（整个会话零条 roster 快照轮询记录）。
     已更新仓库与 Community 两份 layout.json（12144 字节）。
     **MSFS 必须重启**才重新加载包。
  4. **guessed（没收到 ACC）的机组被按"全 0 部件"渲染** —— 襟翼 0、
     灯全灭、引擎被写熄火。roster 永远带 parts 对象（档案字段就在里面），
     两个插件都无条件 `has_parts=1`；且客户端把真实 ACC 也标成
     guessed（ACC 报文里没有 parts_source 键，沿用"缺键=guessed"旧逻辑）。
     现在：客户端 ACC 收到的数据标 `fsd_parts`；两端 `has_parts` 只在
     真实部件键（lights/gear_down/flaps_pct/spoilers_out/throttle_ratio/
     engines）出现时置位。guessed 的 AI/CSL 交回模拟器自主管理
     （按飞行阶段自己放起落架/襟翼/灯光，XP 侧回落灯光全亮 + 地面启发值）。
- **上报合规审计（对照 pyfsd FSD 服务端实现 + swift ACC 语义）—— engines
  链修复三处**。逐字段核对了 PI（`#SB…:PI:GEN`）与 ACC（`$CQ…:ACC`）两条
  通道的机型/涂装/灯光/engines 上报：
  1. **增量 ACC 不再注入全关 engines 掩码**：`_acfg_swift_shape` 的掩码
     兜底只对 `is_full_data=true`（全量）生效。旧行为下任何襟翼/灯光/
     起落架增量都携带全关 engines（顶层 + `aircraft.engines` 副本），
     swift/vPilot 对端与本客户端按字段合并增量后，会把该机组引擎错画成
     关车 —— 一次非引擎部件变化殃及引擎上报，违反"各字段上报相互独立"。
  2. **首帧部件数据立即向 SERVER 补发全量 ACC**：站点 `aircraft.engines`
     的唯一来源是直发 SERVER 的全量 ACC，此前只走 2/6/12s→60s 的重发
     调度；首帧部件到达后到下一个调度点之间（最长 60s）站点 engines=null。
  3. **全量广播不再发 `"engines": null` 字面量**：台数完全未知时整键省略
     （掩码兜底拿不到值时 pop 掉键），避免服务器照抄 null 冲掉已存状态。
  测试：`test_acc_norm` 形状契约改为"全量注入 / 增量不注入"；
  `test_report_wire` 新增 3 条线序回归（首帧全量进 SERVER、非引擎增量
  不含 engines、引擎变化增量携带真实状态并同步 swift 形状副本）。
- **MConnect：MSFS 呼号名牌（xflysim-labels overlay）永不显示**。根因在
  HTTP roster 快照的 JSON 拼接：逗号判断写成 `off > 40`（误以为报文头部
  不足 40 字节），而头部实际 64 字节 —— 首个玩家也被前置逗号，快照变成
  `["players":[,{…}` 的非法 JSON，overlay 的 `r.json()` 抛异常被静默吞掉，
  `roster` 永远是 null → 只要有玩家在场标签就一张都不出。修复：逗号改按
  "已写入元素数"判断，快照构建提取为 `players_roster_snapshot_json()`
  （players.c），并新增 `players_test`（17 断言）用 `json_parse` 锁住
  空表 / 单玩家 / 多玩家 / 小缓冲截断的合法性。排查记录：用户机 2020
  Community 的覆盖包与仓库逐字节一致、原生 `InGameMarkers.html` 未变
  （仅差 BOM）、`CAMERA STATE == 2`（驾驶舱）与 Asobo 官方代码用法一致、
  `msfs_labels` 设置 → `Send:LABELS` → `labels_on` 链路完好 —— 断点只有
  服务端 JSON 这一处。2024 侧 `fs-base-ui-pages` 为流式包，覆盖页兼容性
  仍以实机为准（README 已有说明）。
- **MConnect：他机残影 / 灯光不跟随 / 引擎声卡顿 / 机身下半截发糊 / 涂装错配**。
  实测日志（2026-11-27 会话 `mconnect.log`）：同一架 AI 在 5 分钟内被重建
  123 次，`UNRECOGNIZED_ID` 约 100 条/秒。
  - **残影**：`ai_remove()` 只在 `state == ACTIVE` 时发 `AIRemoveObject`，而
    "对象被模拟器回收"和"异常风暴重建"两条路径都是先把 `object_id` 清零再置
    FAILED —— 对象没删、ID 也没了，永久留在场景里（22:55:57 断线的机组到
    22:57 还在）。现在只要 `object_id` 非 0 一律先删；断线清理改走 roster
    缺席（连续 3 帧 ≈3s），墙钟超时 30s→12s（旧的两级 30+30 最长挂 60s）。
  - **重建风暴**：删除"异常速率 >16/s 就把所有玩家置 FAILED"的全局逻辑，
    改为**按对象的存活探针**（每 2s 一次 `RequestDataOnSimObject` 单次请求，
    2.5s 无回包才重建这一个）。旧逻辑一次误判就让所有 AI 连环重建：引擎声
    每 3s 从头起播（听感"一卡一卡"）、模型 LOD 与贴图反复重新流式加载
    （观感"机身以下、发动机和起落架发糊"）。
  - **灯光**：新对象的已发送状态从 `LIGHTS_UNSYNCED` 起算，首次必发全量
    （旧实现把已发送状态初始化成 0，对端灯全灭时 0==0 → 一个事件都不发，
    飞机保留模拟器给的默认灯态，夜间 AI 逻辑自动开着陆灯）；新增
    `LIGHT ON STATES` 掩码通道（`DEF_AI_LIGHTS`）与 5s 周期重申；灯事件 ID
    从 220 起改为 300 起 —— 旧值 220 与 `control.h` 的 `CEV_PILOT_XMIT_SET`
    撞号。
  - **引擎/部件**：部件写入改为"值变化才写 + 10Hz 上限"（原来每帧约 100Hz
    反复灌油门杆）；新增 `DEF_AI_ENGINE` 写 `GENERAL ENG COMBUSTION:1..4`，
    对端冷舱时本机不再一直听到怠速；对象分配后 0.6s 沉降再开始写位置，避免
    模型还在流式加载就被连续瞬移。
  - **涂装**：新增 `catalog_match_ex()`（带 `family`：PI 的 CSL 包名，如
    `7M8`）与打分制 —— 尾号 100/90、航司字段 78、**航司码按词出现在涂装名
    或标题里** 70、同型通用（ZZZZ/GENERIC）45、无涂装 35、别家航司 5；
    另加 737 MAX 变体规则（AIG 的 MAX200 包也声明 `icao_type_designator=B38M`，
    旧逻辑把对端的 737 MAX 8 画成 737 MAX 200）。对端航司本机没有涂装时退
    同型通用涂装，并在日志里标 `[本机无该航司涂装，用同型替代]`。
  - **兜底**：`AICreateNonATCAircraft` 尾号为空时退呼号 —— 空 ATC ID 会让
    多个 AI 撞成同一身份，被模拟器当重复项清掉（表现为"建好 1 秒就没了"）。
  - **重连**：`players_channels_reset()` 在 SimConnect 重连后重置灯/引擎通道
    的能力探测，否则重建连接后这两条通道静默失效。

### Changed（性能 / 内存占用）

- **设置界面**：「MSFS 他机模型库」与「界面语言」两个下拉改为"标签左、
  控件右"的行式布局（`.set-row`）；删除服务设置区下的三段长解释文案
  （插件连接说明 / 模型库选择说明 / 呼号标签说明）与语言项的冗余提示，
  相应 i18n 键（`pluginTip` / `msfsTrafficLibTip` / `msfsLabelsTip` /
  `languageTip`）从三个语言包移除。功能不受影响：模型库与标签开关的
  运行时下发逻辑保持不变。
- **设置界面**：移除"导出诊断"按钮及前端 `exportDiagnostics` 死代码与
  三个 i18n 键。诊断导出能力保留：`python -m xfly_client.diagnostics`
  CLI 与后端 `Api.export_diagnostics` 不变。
- **SET 显示页**：删除"客舱"入口 —— LCD 行、左侧 `L6` 按钮目标、
  `/settings/cabin` 路由与 `Settings/Cabin.vue` 组件、`lblCabin` i18n 键
  一并清理；页面剩 账户 / 登录信息 / 返回 三行，左右按钮列同步减为三个。

- **桥接层（MConnect / XConnect）主循环热点消除**。实测一份 82151 行的
  `mconnect.log`：92.7% 是逐条 EXCEPTION 日志；机型目录 12097 条在 100Hz
  主循环里被反复全表扫描；InputEvent 分类（600~1500 条 × 20+ 次 strstr）
  每帧重算；玩家名单逐字节 recv。
  - **异常日志限流**（MConnect）：`dispatch_proc` 每个 1s 窗口最多逐条记
    3 条 EXCEPTION（对象被回收时 UNRECOGNIZED_ID 每秒可达数百条），其余
    聚合计数、由 10s 心跳补一条汇总；风暴检测（`players_on_sc_exception`）
    不受影响。
  - **日志常开句柄**（两侧）：`xc_logf` / `xconnect_logf` 不再每条
    fopen/fclose，改常开句柄 + 行级 fflush + 临界区（多线程都会写日志）；
    >8MB 轮转 `.1/.2/.3`（检查节流）。XConnect 的 `xpdrv` 应答机校准转储
    改为值变化才落行。
  - **InputEvent 分类缓存**（MConnect）：`inputev_classify` 在插入时算一次
    存表，`count/get_category` 改整数比较；`aircaps_tick` 指纹重建节流
    0.5s（事件计数变化仍立即感知）。
  - **机型目录 ICAO 哈希索引**（MConnect）：`match_in_catalog` 从全表线性
    扫描改为按桶直取；新增 `catalog_version()`，players 的模型变更检测按
    "身份 + 目录版本"缓存匹配结果（目录增量扫描 / `Send:TRAFFICLIB` 换库
    都会推高版本触发重匹配）。四级匹配语义与打分不变（catalog_test 全过）。
  - **网络收发**（两侧）：`net_read_line_buf` 按块缓冲行读取替代逐字节
    recv（一份 256 玩家名单从 ~4 万次系统调用降到 ~5 次）；JSON 解析改块
    分配器（arena），一份名单从 ~2.5 万次 malloc/free 降到 O(块数)；
    客户端接收循环消除每行从头 split 的 O(n²) 拷贝。
  - **空闲降频**（MConnect）：无客户端且无 AI 时主循环节拍 10ms→25ms。
- **呼号标签 overlay 支持外部视角**（xflysim-labels v2）：此前仅驾驶舱
  （CAMERA STATE=2）绘制。MSFS SimVar 不暴露外部相机的位置/朝向，按
  "锁定追机位始终注视用户机基准点（基准点在屏幕中心）+ 机头航向 +
  固定俯角（`EXT_PITCH_DEG`，默认 12°）+ 无横滚"近似投影，FOV 用
  `CHASE_CAMERA_ZOOM` 换算（基数 `EXT_FOV_BASE_DEG`，默认 55°，顶部
  常量可校准）。远距离目标（>1km）误差 <3°；近距离（<500m）与自由
  环绕/飞越视角会偏移；Drone/固定机身/Showcase/RTC/回放等相机不注视
  基准点的视角仍不绘制（近似不可靠时宁可不出）。已同步到 Community
  安装副本，重启模拟器生效。

### Added

- `MConnect/src/datadefs.h`：`DEF_AI_LIGHTS`（`LIGHT ON STATES` 掩码写入）、
  `DEF_AI_ENGINE`（发动机燃烧位写入）两个独立数据定义 —— 与位置/部件定义
  隔离，任一通道不可用只影响对应能力。
- 测试：`tests/test_mconnect_ai_lifecycle.py`（15 项源码不变量：对象释放、
  探针、灯光全量同步、事件 ID 不撞号、部件去重、涂装打分）；
  `catalog_test` 新增 5 组断言（变体优先、涂装名里的航司码、未知航司降级到
  白机、近似码不误命中）。
- 测试：`MConnect/test/net_test.c`（回环 socket 锁住缓冲行读取语义：
  多行 / `\r\n` / EOF 半行 / 超长丢弃后不错位 / 跨 8KB 续填 / reset 不串
  连接）；`tests/test_bridge_hotpath.py`（读源码锁定热路径优化：异常限流、
  日志常开句柄、分类缓存、目录哈希索引、匹配缓存、arena JSON、缓冲读取）。

- **启动即检查三个组件的更新（client / XConnect / MConnect）**：新增
  `xfly_client/component_updates.py`；`webapp.Api.__init__` 在拉起窗口后开后台
  线程依次查三个软件 uuid，每组件独立 try（一个失败不影响另外两个），结果写
  日志并推 `components` 事件：
  `[update] MConnect: 有新版本 1.0.0（当前 0.0.0.dev）`。
  - 已装版本读各组件根目录的 `xupdate-installed.json`；读不到（未配 X-Plane
    目录 / 还没跑过一次更新）时只报"最新 X"，**不谎报有更新**，并打出查找路径。
  - 客户端自身沿用 UpdateManager 的配置（`software_api`+`software_uuid`，或旧的
    完整 URL）；未配置就明确跳过、不发请求。
- **兼容线上接口的 `{code,data}` 外壳**：实测 `GET /pilot/api/software/latest/{uuid}`
  返回 `{"code":20000,"message":"操作成功","data":{…}}`，而文档给的是裸对象；
  `parse_release`/`parse_logs` 两种都吃，业务错误码（如 51000 软件不存在）转成
  明确异常，而不是误导性的 "latest response has no version"。
- **下载统一带 User-Agent**：站点前置 Cloudflare 会 403 掉无 UA 请求（实测裸
  `urlopen` → 403、带 UA → 200），`updater.default_fetch` 现在发
  `XFlySim-Client/<版本>`；否则表现为"接口明明在、客户端报检查失败"。
- Bridge Protocol v1：`connected`/`hello`/`hello_ack` 握手、能力位、版本提示。
- 客户端诊断导出：`python -m xfly_client.diagnostics`（日志自动脱敏）。
- `tests/` 单元测试：日志脱敏/轮转、VI/`^` 报文、桥握手、诊断、回放、mock FSD。
- 诊断 UI：设置页“导出诊断”；后端 `Api.diagnostics/export_diagnostics`。
- MConnect 外部机型档案：`MConnect.exe` 同目录 `profiles.json`，2s 热加载，
  外部档案优先于内置表（`docs/MConnect-PROFILES.md`）。
- CI：Windows + Linux XConnect 构建 + CTest；Python unittest + selftest。
  （macOS 暂时搁置，不纳入 CI/发布。）
- 文档：FAQ、支持矩阵、桥协议、贡献指南、变更日志、MConnect 档案格式。
- **MSFS 自绘呼号标签**：研究确认原生铭牌对 SimConnect 注入 AI 永不渲染
  （模拟器硬限制，`TOGGLE_AIRCRAFT_LABELS` 已被官方废弃）。新增：
  - MConnect 同端口 HTTP roster 快照端点（`GET /roster`，CORS，协议嗅探）；
  - Community 覆盖包 `xflysim-labels`：JS overlay 注入飞行标记层，驾驶舱
    视角把注入 AI 投影为世界锚定呼号标签（与 X-Plane 自绘样式一致）；
  - `msfs_toggle_labels` / `Send:LABELS` 语义改为 overlay 显隐开关，运行时
    生效（不再发废弃的铭牌事件）。
- **MSFS AI 模型库选择**：设置新增 `msfs_traffic_lib`（自动 / FSLTL / AIG）。
  扫描时按包名给每条目录条目标记来源（`fsltl-*` / `aig-*`），匹配时优先
  使用所选库，缺失机型或涂装才回退另一套；`Send:TRAFFICLIB` 运行时切换，
  下一帧重建他机模型。`--traffic-lib <auto|fsltl|aig>` 供启动与诊断使用。
  `catalog_dump_stats()` 按来源计数，`--scan-only` 可直接确认两库都读到。
  X-Plane 侧固定使用 X-CSL，不受该项影响。
- **他机资源层**：CSL / FSLTL / AIG 从主程序更新通道拆出，按「机型包 / 航司包」
  增量更新。启动只查目录存在性与小清单版本（零文件遍历、零哈希）；完整校验
  需用户主动触发，支持按包过滤、限速、取消。详见 `docs/资源层更新设计.md`；
  `xfly_client/resources.py` 提供 `quick_check` / `verify`，资源摘要进入诊断导出。
- **XUpdate.exe 独立更新器**：客户端 / XConnect / MConnect 的版本检查与更新
  统一到 `xupdate.py` + `xfly_client/updater.py`。默认 `--check` 只读，
  `--apply` 才写盘；按 sha256 增量下载、下载后校验、替换前备份、失败整体
  回滚，检测 exe/xpl 被客户端或模拟器占用（退出码 3）。日志独立写入
  `logs/xupdate-YYYY-MM-DD.log`；`build_exe.ps1` 同步产出 XUpdate.exe。
  CSL / FSLTL / AIG 仍走独立资源层，不在此更新器内。
- **客户端在线更新（整包自更新）**：启动自动检查更新接口（只比版本号），
  有新版本时在 LCD 主屏右侧提示，点进更新小屏。流程按"不会自覆盖"设计：
  下载到 `%TEMP%\XFlySimUpdate\<version>\*.part`（HTTP Range 断点续传、边下边算
  MD5）→ 校验 → **先拉起独立助手 XUpdate.exe 再退出主程序** → 助手等进程退出
  后备份 `.bak`、同卷原子替换、失败回滚、写回版本号并重启。接口字段
  `softwareName/version/logs/link/md5/createdTime`，地址在
  `xfly_client/update_service.py::UPDATE_API_URL`（留空即关闭）。插件仍走清单
  通道；详见 `docs/客户端在线更新.md`。

- **软件中心更新通道落地（管理中心 → 数据中心 → 版本管理）**：
  - 新增 `xfly_client/software_center.py`：组件目录（`client/mconnect/xconnect/
    xshare` → uuid + 落盘根目录）、双前缀端点（`/softwareVersion/…` 与
    `/software/…` 旧别名）、一条龙的 `check / history / update`；内置
    MConnect / XConnect / XShare 三个已建好的 uuid（可用
    `XFLYSIM_SOFTWARE_UUID_<组件>` 覆盖）。
  - `xupdate.py` 新增 `--software-component <组件>` 与 `--xshare-dir`：按组件
    自动取 uuid 与根目录；`--software-uuid` 显式给出时优先。
  - `apply_package()` 新增 `component` 参数：版本写进
    `xupdate-installed.json` 的对应键（旧实现硬编码 `client`，用同一条流水线
    更新 MC/XC 会把版本号记到客户端名下）；成功后清理 `.xupdate-bak`。
  - 客户端在线更新支持"软件中心 base + uuid"：设置页新增「在线更新」
    （`software_api` / `software_uuid`），保存后立即重建更新状态机并重新检查；
    `update_service.resolve_api_url()` 统一解析"完整地址 / base+uuid / 未配置"。
  - 新增 `tests/test_software_center.py`（25 例：组件目录与覆盖、双前缀 URL、
    各组件根目录、zip 平铺落盘、非 zip 按链接文件名、md5 不符不落盘、
    同版本跳过、`--force` 重放、logs 端点、客户端 URL 解析、CLI 端到端）。

### Security

- 诊断导出强化脱敏：`#AP` 登录报文的 CID 与密码、`#DP` 的 CID、通用
  `key=value` 凭据字段均遮蔽；`extra` 递归脱敏并隐藏用户目录。
  `.gitignore` 新增 `*diagnostics*.json`，已有诊断包从索引移除。

### Changed

- **文档补全与纠错**：新增 `docs/MC-XC字段手册.md`，逐字段说明两桥握手、
  `flight_data` / `parts` / `csl_status` / `aircraft_caps`、全部 `Send:*` 命令、
  配置/CLI 与关键 C 结构体，并标注单位、取值、来源和两桥差异；修正三份协议文档中
  `capabilities`、`hello_ack`、`engines.rpm_pct`、XPDR 状态枚举、`elevation`/IAS
  单位、`--port` 无效等多处与代码不符的描述；README 增加文档索引。
- **文档目录收敛**：除根目录 `README.md` / `CHANGELOG.md` 外，所有项目文档
  统一放入 `docs/`（贡献指南、打包说明、MC/XC 协议与 dataref、机型档案、
  FSD 协议参考等）；同名协议文档加桥名前缀区分，全仓引用同步更新。
- **日志改为独立目录 + 按北京时间分日**：`logs/xflysim-YYYY-MM-DD.log`，
  每天一个新文件（按 UTC+8 日切），启动与日切时自动删除早于 7 天窗口的
  `<prefix>-YYYY-MM-DD.log`（保留今天及前 6 天），其它文件不动。
  日志行时间戳同为北京时间；诊断导出优先读今天/最近的分日日志，旧 `fsd.log`
  仅作回退且不再写入。支持 `XFLYSIM_LOG_DIR` 覆盖目录；打包后日志落在 exe
  同级 `logs/`（不写 `sys._MEIPASS` 临时目录）。
- **可观测性统一**：客户端日志统一 `DEBUG/INFO/WARN/ERROR` 四级标签，
  前端按标签着色（DEBUG 淡显），桥日志转发时也带标签；诊断导出升级为
  `xflysim-diagnostics` schema v1，附 `redaction` 标记与 `extra.log`
  结构化日志（级别计数 + 最近 200 条脱敏记录），便于用户反馈时直接附上。
- **本机字段读取对齐 swift（VATSIM 客户端）的 MSFS 2020/2024 实践**：
  - 引擎开关判定改为 `GENERAL ENG COMBUSTION`（|| N1>5 兜底）——N1 对
    活塞机恒 0，只看 N1 会把活塞机全部上报熄火；
  - ICAO 机型识别链新增 `ATC TYPE` 来源（标准 ICAO 代码，swift 的机型
    匹配首选；排在 TITLE 反查之后、ATC MODEL 之前）；
  - 起落架新增第三来源 `GEAR HANDLE POSITION`（swift 的本机起落架上
    报来源；TOTAL PCT ∪ 动画位置 ∪ 手柄取最大值）；
  - COM 可用性判定新增 `COM STATUS:n`（0=OK 1=不存在 2=断电 3=故障，
    swift 同款：transmit && status==0）。
- 远端全量 ACC 轮询：50km 内每 2s（全部请求），50km 外 30s（每轮最多 10 个）。
- `fsd.log` 10MB×3、`xconnect.log` 8MB×3 滚动；`#AP` 密码统一替换为 `***`。
- XConnect 降低高频日志（`send flight_data` 30s、`players updated` 仅变化时）。
- 桥接握手信息写入客户端状态，便于诊断版本/能力不一致。
- **MSFS 铭牌开关改为运行时生效**：新增 `Send:LABELS` 桥命令，设置里改开关
  并保存时立即下发切换，不再要求重启 MConnect（见 Added：语义已改为自绘
  overlay 显隐，废弃的铭牌事件不再发送）。
- **软件中心发布包解析器**：XUpdate 新增 `--software-api` / `--software-uuid`
  （或对应环境变量）模式，按 `/softwareVersion/latest|logs/{uuid}` 取版本与
  更新记录，下载后校验服务端 md5；**非 zip 直接放根目录，zip 解压后按包内
  相对路径放根目录**，带 zip slip 防护、备份与失败回滚。原清单模式不变。

### Fixed

- **MSFS 上线一分多钟才看到隔壁机组（AI 创建延迟）**：两个延迟源叠加。
  ① `ai_create()` 在 `catalog_ready()` 之前 `return`，即等 FSLTL/AIG 全量扫描
  （实测 12097 条、40s+，最长等 90s）才建任何 AI；现在**有位置就立即创建**
  （用扫描中已入库的条目 + 内置兜底表），扫完后由 update 循环的 model-change
  检测自动换成 AIG/FSLTL 模型（`model_provisional` 只用于日志）。
  ② "目录里没匹配到"固定退避 30s，而对端机型常在几秒后才由客户端补齐：
  改为分级退避 1/2/4/8/15/30s，并且**机型/航司/尾号一变就清零退避、回到
  IDLE 立即重试**（`mconnect.c::handle_player_list`）。新增 4 条源码级回归
  （`tests/test_mconnect_ai_latency.py`）；MConnect 已重编、CTest 8/8 通过。
- **客户端自更新只认"单个 exe"，软件中心的全量 zip 包必然失败**（真机弹窗三次）：
  助手原按 PE 头校验整包，zip 会被直接拒绝；现在作业文件新增
  `mode/root/component/link`，`mode=package` 时按 `software_update` 规则解压覆盖
  安装目录（zip 丢根目录、套一层目录自动剥、逐文件备份+原子替换+失败回滚、
  单文件 ≤512MB / 总量 ≤2GB 防炸弹），并支持**部分包**（只带 `webui/dist` 时
  保留旧 exe 照常重启）。
- **失败弹窗只会说"不是有效的 Windows 程序"**：现在会给出真实原因 ——
  0 字节 / 开头不是 MZ（附前 8 字节十六进制）/ e_lfanew 异常 / 缺 PE 签名，
  并附文件大小与包内前几项文件名。实测三种坏包分别是：16 字节的 `<html>40…`
  被存成 exe、0 字节 exe、只有 `webui/dist/index.html`。
- **新增 `tools/pack_release.py`**：`pack` 从 `dist/` + `webui/dist` 打整包
  （exe 放包根、禁止 `dist/` 前缀），`check` 在上传前拦住伪 PE / 0 字节 /
  zip slip / 越界成员，并输出可直接粘贴到管理中心的接口 JSON。
  新增 7 条测试覆盖三种坏包与打包路径。
- **软件中心端点点错了前缀（实测线上 404）**：契约给的是
  `/softwareVersion/latest/{uuid}`，但线上部署的是
  `/pilot/api/software/latest/{uuid}`（200），前者 404。`software_center`
  现在按"给定前缀 → 404 自动换旧前缀"取数，报告里用 `path` 标出实际命中的
  一套；设置页占位符改成实测可用的 `https://api.xflysim.com/pilot/api`。
  新增 2 条回归（404 回退、非 404 不回退）。
- **ACC 令牌桶永不回血（飞行中对端再也看不到灯光/起落架变化）**：懒补充每次都
  把不足 5s 的余量抹掉（`refill_at = now`），而飞行中部件变化间隔恒 < 5s，
  `int(间隔/5)` 永远是 0 —— 开局 10 个令牌用完后 **桶再也不补**，之后的 ACC
  增量全被 `_acfg_take_token()` 拒绝。改为只推进"整周期"、余量继续累计；
  并给令牌桶加锁（桥线程 + 上报线程都会取令牌）。新增 3 条回归测试。
- **FSD / 桥接链路没有单行上限（对端可控内存 DoS）**：`FsdLink._receive_loop`
  用 `self._rx += text` 累积，对端持续发不含 `\n` 的数据即可让缓冲无上限增长
  （O(n²) 拼接）。抽 `split_lines()` 加 8 KiB 上限 + 超限丢弃并重新同步，
  首次丢弃记一条日志；`xconnect/client.py` 里只定义没用的 `RX_LINE_LIMIT`
  现在真正生效。
- **对端可控字符串未收窄（单人即可让所有人的交通显示消失）**：呼号、PI 的
  `CSL=` 族名、`#AP` 真实姓名、以及远端 `ACC` 的 parts 都会随 roster 下发，
  插件的行上限是 64 KiB —— 一个玩家塞超长值就能让**整份 roster** 被丢。
  现在：呼号白名单 `^[A-Za-z0-9_-]{1,16}$`（位置/ATC/PI/FP 全部过滤）、
  族名 ≤8 字符、姓名 ≤64 字符且去控制字符、远端 ACC 合并后过
  `AircraftParts` 归一化（只留协议字段/灯白名单/1..8 发）。
- **roster 清理漏项**：`_clear_roster()` 没清 `_pl_first_seen` / `_model_req_at`
  （同名呼号重连后"在线时长"从上次起点算、"30s 内不重复请求机型"误抑制），
  模块级 `_parts_log_at` 也只增不减。
- **MSFS 把呼号当尾号上报（注册号 / LIVERY 双重污染）**：`ATC ID` 在不少机模/
  涂装里被写成呼号（`SJX110`）或留空，MConnect 直接当 registration 上报 →
  站点显示呼号、PI 变成 `LIVERY=SWIFT_A672-SJX110`（对端按这个变体码匹配
  涂装必然失败）。现在 MConnect 走"ATC ID（形状像尾号才算）→ TITLE 里的尾号
  → 空"的来源链（`src=atc_id/title`），客户端再加一道"模拟器值 == 本机呼号
  一律丢弃"的护栏。形状判定保守到能挡住 `B738`/`A320NEO`/`Lufthansa`。
- **深度机模（PMDG/Fenix/iFly/A2A）灯光全灭**：这些机模不维护逐个
  `LIGHT LANDING/BEACON/…` 的 Bool，只驱动模拟器自己的灯光总线。MConnect
  AUX 包新增 `LIGHT ON STATES`（Mask）并按位与逐灯读数**取并集**
  （NAV/BEACON/LANDING/TAXI/STROBE/RECOGNITION/WING/LOGO/CABIN），
  掩码恒 0 的机模行为不变。掩码放 AUX 而非主包：主包有字节数硬校验。
- **冷舱多发动机机型被报成"1 台"**：两侧桥的"台数未知"兜底是
  `en = 0 → 1`，于是 `NUMBER OF ENGINES`/`acf_num_engines` 缺失且全部熄火时，
  B744 之类被上报成 1 发（站点/对端据此误判机型）。改为"本次会话见过的最大
  台数 → 实测在转的最高编号 → 0（未知，整键不发）"，由客户端用 swift 机型库
  兜底；XConnect 的 `engine_count` 与 `parts.engines` 条目数同步一致。
- 站点 `aircraft.engines` 恒 null（ACC 只发广播地址，从未进服务器）：
  站点那四个字段分属两条通道——`equipment/airline/livery` 走 PI
  （`#SB…:PI:GEN`），`engines` **只能**走 ACC（`$CQ…:ACC`；swift 的
  `PlaneInformation::toTokens()` 只发三对键，PI 里根本没有 engines）。
  而 PI 我们发给 `SERVER`、ACC 只发 `@94836` 广播地址 —— 正好解释"前三个
  有值、engines 恒 null"。修复：
  - 全量 ACC 现在同时发给 `@94836` **和 `SERVER`**（增量仍只发广播）；
    若服务器回 004，自动退回仅广播并打日志（自愈，不刷屏）。
  - `_acfg_swift_shape()` 在桥当前帧未给 `engines` 时按台数补"全关"掩码
    （站点缺键就是 null，下一帧真实值覆盖）。
  - 新增 CAPS 应答：声明 `ACCONFIG=1`（swift/vPilot 只给声明了该能力的
    客户端发 ACC；不声明服务器也可能不采纳我们发的 ACC）。
  - `tools/verify_site_aircraft.py`：把"日志里实际发出的 PI"与"站点返回的
    aircraft 对象"并排成一张表，逐字段判定是本机没发还是服务器没采纳。
- **`equipment`/`airline`/`livery`/`engines` 由四处各自维护 → 收敛为一个解析点**：
  新增 `xfly_client/report_identity.py`（值对象 + 纯函数）。固定兜底顺序：
  equipment（手填 → 桥值规范化 → 机模名反查）、airline（配置 → 呼号前缀）、
  livery（swift 机型库 `A<id>` + 尾号）、engines（桥实测 → 机型库台数）。
  过去桥报 `engine_count=0`（机型未加载完）时 `if eng > 0` 分支直接跳过，
  PI/ACC 双双缺 engines —— 现在按机型库兜底，首包就有值。
  PI 线级再加一道防线：`airline_icao` 为空时按呼号补 `AIRLINE=`。
- **断线幽灵帧判据太窄，实测那帧仍被放过**：MConnect 卡死时的坐标不是
  精确 `0,0`，而是 `(0.0004150, 0.0139740)`；`|lon| < 0.01` 刚好放过它，
  于是 `PI:GEN:AIRLINE=SJX` 照发（这正是"以为修好、其实还在覆盖"的原因）。
  阈值放到 0.05° 并要求机型/机模名/尾号三者全空才判废；同时不再让"机型
  识别为空"的帧清空 `aircraft_icao`（清空即产出残缺 PI）。
- 站点在线用户 `equipment`/`livery`/`engines` 变 null（断线幽灵帧覆盖）：
  SimConnect 断线重连期间插件推来一帧全默认 flight_data（位置 0,0、机型空、
  尾号空），客户端据此触发 PI 重发，发出残缺报文 `PI:GEN:AIRLINE=SJX`；
  服务器按位置解析后把站点已正确的 aircraft 段整块覆盖成 null（fsd.log
  18:17:29 会话实证）。三层防御：① `model.py` 帧门控——机型未知且位置 0,0
  的幽灵帧直接丢弃，不更新 FSD 状态/PI/ACC；② `packet.plane_info()` 在
  EQUIPMENT 与 LIVERY 都为空时返回空串；③ `_send()` 跳过空报文。补 8 条
  回归测试（幽灵帧不触碰 FSD、只提示一次、正常帧不误杀、残缺 PI 不生成）。
  注：`controller`/`isVirtual` 对站点所有用户都是 null，属服务端管制员字段，
  客户端无上报路径，非本 bug。
- **启动后误报「MConnect 未编译，跳过自动启动」**：`webapp.py` 位于仓库根目录，
  却对 `__file__` 做了两层 `dirname`（那是 `xfly_client/` 子目录模块的写法），
  把启动器根目录指到了仓库上一级，永远找不到 `MConnect/build/MConnect.exe`。
  改用 `app_base_dir()`（源码=仓库根，打包=exe 同目录），并给启动器加候选
  路径搜索（含子目录/父目录，兼容 build-vs2026）。实测能定位到已编译的 exe。
- **MSFS 重启后在线地图不显示自己 / 游戏内看不到其他飞机（SimConnect 断线不重连）**：
  模拟器退出再开时旧 SimConnect 管道被服务端关闭，但本进程收不到 QUIT，
  陷入"静默死亡"：`CallDispatch` 不再投递数据，位置停在默认值
  `0.00042:0.01397`（约 0°,0°）被上报到服务器，`AICreateNonATCAircraft`
  持续返回 `0xc000014b`（STATUS_PIPE_BROKEN）导致所有他机 AI 创建失败。
  MConnect 现在用 flight_data 新鲜度检测断线（超过 8s 无新帧），自动
  `close → load → open` 重建会话、重注册全部数据定义/事件映射/能力枚举，
  并有 20s 冷却防模拟器未就绪时反复重试。实测重启后新进程读到正常坐标。
- **MAIN 屏右侧 MSG 键点了没反应**：该键原先错误地跳到日志屏（`/log`），
  而消息抽屉 `MsgDrawer` 由 `store.overlays.msg` 控制、没有任何入口打开它。
  现在 MSG 键直接打开消息抽屉并清除 NEW MSG 提示。
- **MSFS（MC）下误报 X-Plane CSL 缺失模型**：MConnect 借用 `csl_status`
  通道上报 AI 模型注入状态（报文中带 `sim:"msfs"`），前端原先不区分来源，
  把 MSFS 的 AI 失败显示成「CSL 缺失模型（放入 plugins/XConnect/CSL/）」。
  前端现在按 `sim` 分流文案与状态标签（MC 显示 `AI x/y`，XC 才显示 CSL）；
  MC 侧 `missing` 只统计 `catalog_match` 彻底未命中的机型，AI 创建失败、
  对象被回收等暂态问题会退避重试，不再误报。实测 A343 本就有
  `A343 → A333` 别名，之前的提示是误报，已补回归断言。
- **设置保存后同一条日志打印两次**：后端 `set_msfs_traffic_lib()` /
  `toggle_msfs_labels()` 已通过 `_push("log")` 推送并落盘，前端保存流程又
  用 `message()` 打印同一句话。去掉前端重复提示，并补齐后端日志的
  en / zh-TW 翻译，保证只有一条且按界面语言显示。
- **X-Plane CSL 缺失 E19L**：`E19L` 是 E190LR 在部分 VATSIM/航司数据里的
  写法，别名表里只有 `E190`。XConnect 补 `E19L -> E190`，MConnect 同步补
  `E19L -> E195`（与现有 E190 映射一致）；两侧各加一条回归测试。
  注意这条日志来自 X-Plane 侧 CSL，与 MSFS 的模型库偏好（FSLTL/AIG）无关。
- **MSFS 侧本机机型无法自动识别（Fenix A320 实测）**：两处独立 bug 叠加。
  1. `DEF_FLIGHT` 主数据定义里混入 7 个 IniBuilds A350 灯光 LVar
     `(L:INI_LIGHTS_*, number)`，MSFS 2020 的 SimConnect 不认 calculator
     变量名，抛 `NAME_UNRECOGNIZED` ×7 并从发包中剔除这些字段（56 字节），
     主包按 780 字节硬校验 → 每帧整包丢弃 → `TITLE`/`ATC TYPE` 永远读不到。
     拆成独立可选定义 `DEF_INI_LIGHTS`/`REQ_INI_LIGHTS`，主包降到 724 字节，
     LVar 读不到只影响 A350 灯光覆盖。
  2. `catalog_icao_from_title_keywords()` 把 title 转小写后，却拿**大写**
     关键词表去做 `strstr`，大小写不敏感匹配永远失败 —— Fenix 连写涂装
     标题（无精确目录条目、ATC TYPE 又是 `ATCCOM` 占位符）因此认不出机型。
     关键词同样转小写后再比较。
  实测：`local aircraft title="FenixA320..." -> ICAO A320`，不再出现
  `SIMOBJECT_DATA too short`；新增 3 条目录回归测试，CTest 8/8。
- **设置里手填机型保存失败，连线仍报「机型 ICAO 缺失」**：`openSettings()`
  用旧字段名 `host/port/xphost/xpport` 初始化设置对象，而模板与
  `saveSettings()` 用的是 `server_host/server_port/xconnect_host/xconnect_port`，
  点保存时 `.trim()` 抛异常，手填机型等设置全部没写入配置。统一字段名，
  并对旧内存状态做兼容；插件地址/端口缺省回填 `127.0.0.1` / `51001`，
  避免配置缺字段时输入框留空；手填机型增加 2~4 位字母数字前端校验，
  非法值直接提示，不再静默回退自动识别。
- **XConnect Linux CI 编译失败**：`labels.c` 的呼号字号放大依赖
  `glPushMatrix/glScalef`，GitHub runner 缺 `GL/gl.h` 与链接用的
  `libGL.so`。CI 在 Ubuntu 构建前安装 `libgl1-mesa-dev`；Apple 平台改用
  `<OpenGL/gl.h>`。顺带修复地形探针首次命中时 `terrain` 未初始化的真实
  bug（AGL/贴地判断此前会读到随机值），并消除 `csl.c` 的嵌套注释告警。
- **站点 JSON 里 `livery` 恒为 null（IniBuilds A350 实测）**：机型推断
  原来只在 ICAO 为空（或 `ATC*` 占位符）时触发，而 IniBuilds A350 上报的
  ICAO 是非标准码 `A350-900`（标准码 A359）——非空、非占位，直接穿透护栏
  进入 PI；`swift_livery("A350-900")` 在 swift 机型库查不到 id →
  `LIVERY` 键不发 → 站点 livery 恒 null。修复：新增
  `aircraft_db.normalize_icao()`（库内码原样保留；库外码按机模名称/码本身
  重推，`A350-900` → A359；推不出保留原值保底 equipment），
  `model.py`/`webapp.py` 两条上报路径统一走规范化
  （回归测试 `tests/test_normalize_icao.py`）。
- **站点 JSON 里 `engines` 恒为 null（第二条实测路径）**：机型 ICAO 反查
  不到 swift id（如 MSFS 老插件的 `ATCCOM` 占位符）时 PI 缺 `LIVERY` 键，
  `ENGINES=` 顶到 LIVERY 的槽位，服务器按位置取第 4 键拿到 `REG=` →
  engines null（PI 里明明有 ENGINES=2）。修复：
  - `packet.plane_info`：LIVERY 缺失时连带省略 ENGINES（保证槽位）；
  - `model.py`/`webapp.py`：`ATC*` 占位符当**未知机型**走名称推断
    （Fenix 连写 title → A320），equipment/livery/engines 三链一起恢复。
- MConnect 起落架识别：Fenix 等 WASM 起落架机模只写 `GEAR ANIMATION POSITION`
  而不维护 `GEAR TOTAL PCT EXTENDED`（停在地面上仍报 0），对端 CSL 起落架
  显示收起。现按两个来源取最大值上报。
- 服务器不支持 `^` 视觉位置时返回 `$ER 004 Syntax error` 刷屏：按最近发送的
  `^`/`#SB VI` 自动关闭对应报文（保留 `@`），并节流其它 004 日志。
- ACC 部件规范化：只发送服务器认识的 6 个灯光键（去掉 recognition/cabin/wing），
  并把 gear_down/on_ground/lights/engines.on 统一为 true/false。修复服务端
  `engines=null`、`gearDown=false`、灯光全空的问题。

- 远端呼号标签：改用 `xplm_Phase_Window`，修正 FOV dataref
  （`vertical_field_of_view_deg`）与航向/横滚基向量。
- 滑行卡顿：补 `#SB VI`(1s)、`^`(200ms)、roster 1s、重复位置帧去重。
- 远端 CSL：ACC 灯光/襟翼/起落架/扰流板；引擎风扇使用
  `sim/time/total_running_time_sec`；GEAR 跟随 `gear_down`。
- 涂装回退：不再固定 AAF；按呼号哈希随机同机型真实航司，且不优先白机。
- ACC 增加 `logo_on/recognition_on/cabin_on/wing_on`（X-Plane 无独立 dataref，
  按现有灯光派生；cabin 暂报 false）。

### 2026-11-26

#### Added

- **油门全链路**：ACC 新增 `throttle_ratio`（客户端 5% 量化防令牌桶耗尽）
  → XConnect 写 `libxplanemp/controls/thrust_ratio`、MConnect 写 AI 的
  `GENERAL ENG THROTTLE LEVER POSITION`（仅引擎运转时上报）。
- **音频面板互通**：MConnect 上行 `flight_id`/发射台/收听/音量/
  logo/wing/recognition/cabin 灯（独立 AUX 定义，失败不影响主遥测）；
  双平台新增发射台切换与按台收听反向控制。
- **XConnect 自绘呼号标签**（`labels.c`）：世界坐标投影、距离自适应高度、
  琥珀色无描边。
- **设置界面新增"MSFS 呼号铭牌"开关**（`msfs_toggle_labels`，三语文案，
  写明 2020 事件废弃/铭牌无法贴机身等限制）。
- MConnect 呼号标签：AI 的 ATC ID 写成远端呼号，配合内置交通铭牌显示。

#### Fixed

- **MSFS 2020 兼容三处**：字符串 SimVar units 必须空串（原 `"NULL"` 导致
  NAME_UNRECOGNIZED ×6、主遥测包体缺 352 字节）；`COMn_TRANSMIT_SELECT`
  已废弃 → `PILOT_TRANSMITTER_SET`；`TOGGLE_AIRCRAFT_LABELS` 已废弃
  （2020 无效，保留映射仅 2024 可用）。
- **ACC engines 丢失**：服务器只认 swift 的 `config.aircraft.engines`
  嵌套形状；发送侧统一包装、接收侧提升到顶层（`flapsDown` 别名一并补）。
- **XP12 灯光识别**：改读泛化灯亮度数组（权威状态），logo/wing 从 737 系
  槽位真实读取、turnoff 归并 taxi、landing 按实际亮度判定。
- **XP 部件动画失效**：注册 `libxplanemp/*` 自定义 dataref（必须先于任何
  `XPLMLoadObject`）；`sim/time/total_running_time_sec` 是 float，按实际
  类型读取（原 GetData 恒 0 导致风扇/strobe 不动）。

## 1.0.0

- 初始版本：XFlySim-Client + XConnect（X-Plane）+ MConnect（MSFS）。
