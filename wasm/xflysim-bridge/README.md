# xflysim-bridge：自研 MSFS WASM 桥（ClientData，全系列）

替代 MobiFlight WASM Module 的最小实现，为 MConnect 提供 **LVar 读写 + 任意 RPN**。
**一份 WASM 同时支持 MSFS 2020 与 2024**，不依赖 MobiFlight / CommBus。

## 为什么从 CommBus 改成 ClientData（2026-11-29）

早期版本走 MSFS 2024 的 CommBus（`fsCommBusRegister/Call`）。但 CommBus 是 2024 专属：

| 事实 | 证据 |
|---|---|
| 2020 模拟器的 SimConnect.dll 没有 CommBus | 2020 本体 91 导出、SDK 80/91 导出，CommBus 相关 **0 个** |
| 2020 模拟器二进制里没有 CommBus 字符串 | 安装树 43 个 dll/exe/wasm 扫描，0 命中 |
| 2020 的 WASM host 提供整套 ClientData | MobiFlight 的 wasm import 表含 `env.SimConnect_*`（Create/Set/Request ClientData 等），实测可在 2020 运行 |

所以全系列统一只能走 ClientData。MConnect 的 `src/wasmbridge.c` 本来就是
MobiFlight ClientData 协议客户端，本桥兼容该协议，**MConnect 侧零改动**。

## 协议（兼容 MobiFlight MF.* 文本命令）

三条共享内存通道。默认客户端名是 **`XFlySimBridge`**（`MF.Clients.Add.<name>`
之后还会建 `<name>.Command/.Response/.LVars` 一套独立通道）：

> **为什么不用 `MobiFlight` 这个名字**：MobiFlight 自己的 WASM 模块注册的正是
> `MobiFlight.Command/Response/LVars`。两个模块同时装在 Community 里时，谁都
> 想把同一块 ClientData 区域按自己的尺寸建出来，后建的一方 `CreateClientData`
> 直接失败，该模块的默认客户端就整体失效 —— 现象就是"模块装了、桥还是
> failed"。所以本桥用自己的前缀，MConnect 侧优先找 `XFlySimBridge.*`，
> 找不到（只装了 MobiFlight 的机器）才回退 `MobiFlight.*`。

| 通道 | 方向 | 内容 |
|---|---|---|
| `<client>.Command` | 客户端 → WASM | 字符串命令 |
| `<client>.Response` | WASM → 客户端 | 字符串响应 |
| `<client>.LVars` | WASM → 客户端 | float 数组（按 `MF.SimVars.Add` 顺序） |

实现的命令（MConnect 实际用到的子集）：

| 命令 | 响应/行为 |
|---|---|
| `MF.Ping` | `MF.Pong` |
| `MF.Version.Get` | `MF.Version.0.0.2` |
| `MF.Clients.Add.<name>` | 建 `<name>.*` 独立通道，回 `MF.Clients.Add.<name>.Finished` |
| `MF.SimVars.Set.<RPN>` | `execute_calculator_code(RPN)`（任意 LVar/K/B 事件写入） |
| `MF.SimVars.Add.<calculator>` | 注册监视变量，回其在数组里的下标 |
| `MF.SimVars.Clear` | 清空已注册变量 |
| `MF.Config.MAX_VARS_PER_FRAME.Set.N` | 每帧最多读 N 个变量（默认 30） |

RPN 由 WASM 侧的 `execute_calculator_code` 执行，不在本模块里实现解析器。

## 构建

```powershell
powershell -ExecutionPolicy Bypass -File wasm\xflysim-bridge\build.ps1
```

产物：`wasm\xflysim-bridge\package\`（`manifest.json` / `layout.json` /
`modules\xflysim-bridge.wasm`），整个 `package\` 目录内容丢进 Community。

构建脚本用 MSFS 2024 SDK 自带的 clang（`<SDK>\WASM\llvm\bin\clang-cl.exe`），
**参数必须逐字对齐官方工具链** `vs\2022\Microsoft.Cpp.MSFS.Common.targets`
的第 121 行（编译）与第 129 行（链接）。SimConnect API 以 `env.SimConnect_*`
手动导入（与 MobiFlight 的 import 表一致），无需 SDK 里的 SimConnect.h。

> **为什么必须照抄官方参数（2026-11-30 的根因）**
>
> 缺 `-fstack-size-section` / `-mbulk-memory` / 不链 `MSFS_WasmVersions.a` 时，
> wasm **照样会被 AOT 编成 DLL**（`LocalState\packages\<包>\*.dll` 有时间戳），
> 但模拟器**不实例化**它 —— `module_init` 永不执行、日志一片空白、桥永远
> `failed`。极其误导：所有产物看起来都"正常"。
>
> 决定性对比（本机 Community 里 200+ 个 wasm 逐个解析 custom section）：
> 能正常连 SimConnect 的模块（MobiFlight / FSUIPC7 / XVoice / PMDG）导出集里
> **都有 `__wasm_call_ctors` + `malloc` + `free` + `module_init` + `module_deinit`**，
> 且带 `target_features`。修复前的 xflysim-bridge 是整个 Community 里**唯一**
> 一个 `target_features`、`StackSizesSection`、`GuardPages` 三样全无的。

四个容易踩的构建陷阱（都已固化进 build.ps1）：

| 陷阱 | 后果 | 处理 |
|---|---|---|
| 少 `malloc`/`free`/`__wasm_call_ctors` 导出 | 宿主实例化时分配不到运行时内存 / 跑不了静态构造 → 模块静默不加载 | 链接加 `--export=malloc --export=free --export=__wasm_call_ctors` |
| 少 `target_features` / `StackSizesSection` / `GuardPages` | 同上：AOT 出 DLL 但不实例化 | 编译加 `-fstack-size-section -mbulk-memory`，链接加 `--stack-guard-page`；build.ps1 末尾有自检 |
| stack protector 引入 `__stack_chk_fail/_guard` | MSFS 的 WASM host **不导出**这两个符号（比对 MobiFlight 模块 270 项 env 导入，0 命中），模块实例化失败 | 编译加 `-fno-stack-protector`（等价旧 `/GS-`），源码里再给本地定义兜底 |
| `Set-Content -Encoding UTF8` 写 manifest/layout | PS 5.1 会写 UTF-8 **BOM**，MSFS 的包解析器不认 | 用 `UTF8Encoding($false)` 写无 BOM |
| 社区目录里多放 README 等文件 | `layout.json` 没登记它 → 包被判无效、静默不加载 | 社区目录只放 `manifest.json` / `layout.json` / `modules\` |

> `--allow-undefined` 是官方参数集里**本来就有**的。它本身不是问题（官方
> 靠 `-fno-stack-protector` 保证不会漏 stack_chk）；真正要防的是"漏掉的符号
> 变成宿主没有的 import"，所以契约测试改为**直接校验产物导入表**里没有
> `stack_chk` 一类符号，而不是禁用这个开关。

## import 的**类型**必须与宿主一致（最隐蔽的一条）

MSFS 的 WASM host 是按自己的原生 x64 签名提供 `env.SimConnect_*` 的，
其中 **`HANDLE` 在 wasm 侧是 `i64`**，不是 `i32`：

| 函数 | 宿主要求的签名 |
|---|---|
| `SimConnect_Open` | `(i32, i32, i32, i32, i64, i32) -> i32` ← 首参是指向 i64 句柄的**指针**，第 5 参 `hEventHandle` 是 i64 |
| `SimConnect_Close` | `(i64) -> i32` |
| `SimConnect_CallDispatch` | `(i64, i32, i32) -> i32` |
| `SimConnect_MapClientDataNameToID` | `(i64, i32, i32) -> i32` |
| `SimConnect_CreateClientData` | `(i64, i32, i32, i32) -> i32` |
| `SimConnect_AddToClientDataDefinition` | `(i64, i32, i32, i32, f32, i32) -> i32` |
| `SimConnect_RequestClientData` | `(i64, i32×8) -> i32` ← **9 个参数，没有 cbUnitSize** |
| `SimConnect_SetClientData` | `(i64, i32, i32, i32, i32, i32, i32) -> i32` |

签名不一致时的现象极具误导性：模拟器**照样**把 wasm AOT 编译成
`LocalState\packages\<包名>\*.dll`（所以"有 DLL 产物"不等于"模块跑了"），
但 `module_init` 永不执行、模块从不连 SimConnect，日志里只会看到
`注册超时`。本机两个确实能在 2020 里跑的模块（`MobiFlightWasmModule.wasm`
与 `FSUIPC7_WASM.wasm`）的导入表就是这套签名，
`tests/test_wasm_bridge_contract.py::TestWasmImportSignatures` 会逐项比对。

> `SimConnect_RequestClientData` 只有 **9** 个参数（SDK `SimConnect.h:1083`），
> `cbUnitSize` 是 `SimConnect_SetClientData` 的（同文件 1084，7 个参数）。

## 模块侧文件日志（`xflysim-bridge.log`）

模块自己往 WASI 写的日志，是唯一能区分"没被实例化"与"实例化了但某一步失败"的证据
（`fprintf(stderr)` 在模拟器里没有任何出口）。`module_init` 第一句就写文件，
第一行带实际落点：

```
module_init enter ver=0.0.2 log=work/xflysim-bridge.log
SC_Open hr=0 handle=1234
subscribe Frame(id=1) hr=0
subscribe FlightLoaded(id=0) hr=0
CallDispatch hr=0
register("XFlySimBridge") slot=0 lvars=1000 cmd=1001 rsp=1002
  map "XFlySimBridge.LVars" id=1000 size=4096 -> map=0 create=-2147467259（区域已由对端创建，继续）
  ...
  subscribe "XFlySimBridge.Command" req=0 -> hr=0
boot probe "XFYSIM-BOOT ok ver=0.0.2" hr=0
```

候选落点（按顺序尝试，第一个能写成功的生效）：

| 路径 | 说明 |
|---|---|
| `<Community>\xflysim-bridge\work\xflysim-bridge.log` | 包目录下的 `work` |
| `<Community>\xflysim-bridge\xflysim-bridge.log` | 包根 |
| `%LOCALAPPDATA%\Packages\<模拟器包>\LocalState\packages\xflysim-bridge\work\xflysim-bridge.log` | 若宿主把相对路径映射到 LocalState |

`--dump-wasm` 在 `failed` 时会**自动把这份日志的末尾 12 行打出来**，不用自己找。

## 模块自检探针（`XFYSIM-BOOT`）与心跳（`XFYSIM-HB`）

`module_init` 跑通后会往默认 `Response` 区写一行

```
XFYSIM-BOOT ok ver=0.0.2
```

MConnect 建好通道后会用 `PERIOD_ONCE` 读一次这块区域：

- 读到 `wasm: 模块自检 "XFYSIM-BOOT ok ver=0.0.2" → WASM 模块已加载并跑过 module_init`
  → 模块确实在跑，后续若还 failed 就只是协议/时序问题；
- 读不到（区域全 0）→ 模块没被实例化：包没加载、模拟器没重启、或导入签名不匹配。

另外，在还没有真实客户端注册成功时，模块每 180 次派发往同一区域写一次
`XFYSIM-HB <n>`。看到心跳就说明"模块活着、响应区可写"，问题只在注册握手；
连心跳都没有，就只能是模块没加载（或没订阅到 Frame 事件）。

## 两侧必须逐字节对齐的参数（2026-11-29 定位）

MConnect 会 `MapClientDataNameToID` 同一个名字并 `CreateClientData`，两边尺寸
不一致时后建的一方直接失败。契约由 `tests/test_wasm_bridge_contract.py` 锁定：

| 项 | 值 | 两侧位置 |
|---|---|---|
| Command / Response 区 | 1024 字节 | `WASM_STR_LEN` ↔ `sc::MAX_MSG` |
| LVars 区 | 4096 字节 | `WASM_LVARS_LEN` ↔ `kVarsAreaBytes` |
| CreateClientData 标志 | `0`（DEFAULT） | 两处都不能用 `0x1` |
| RequestClientData | origin/interval/limit 全 0 | 只有 `sc.h` 的 9 参数原型 |
| 接收报文头 | 必须含 `dwObjectID` | 漏了会让 `dwDefineID` 后所有字段前移 4 字节 |
| 接收长度 | `cbData - offsetof(dwData)` | **不能用 `dwDefineCount`**（见下） |
| 数据定义尺寸 | 等于区域字节数 | `AddToClientDataDefinition(def, 0,  N, 0, UNUSED)`，不能传 DATATYPE 枚举 |

### `dwDefineCount` 是"项个数"，不是字节数

`SIMCONNECT_RECV_CLIENT_DATA` 里这个字段的语义是 **返回的数据项个数**。我们的
定义是"offset 0 起 1024 字节的**单个**项"，所以它恒等于 `1`。按它去 `memcpy`
只能拿到首字节，命令永远是空串。

现场长这样（模块日志）：

```
recv[XFlySimBridge] def=2001 req=0 cnt=1 ""      ← 收得到 CLIENT_DATA，内容却空
```

于是 `MF.Clients.Add.*` 匹配不上 → 不回 `.Finished` → 客户端 5s 超时 → `failed`。
真实长度只能由 `cbData - offsetof(RecvClientData, dwData)` 得到。

### `def_size` 不能传 `SIMCONNECT_DATATYPE_*`

`SIMCONNECT_DATATYPE_STRING256` 的值是 **9**。把它传给
`AddToClientDataDefinition` 的 size 参数，就变成"这个定义只有 9 个字节"，
SimConnect 会把每次写入裁剪到 9 字节，而 **hr 全部是 S_OK**，完全静默。
`setup_channel()` 的第 6 参一律给字节数（`WASM_STR_LEN` / `WASM_LVARS_DEF`）。

> `SimConnect_CREATE_CLIENT_DATA_FLAG` 里 **没有** `ALLOW_SHARED`；`0x1` 是
> `READ_ONLY`（"只允许创建者写入"）。曾经两侧都按 `0x1` 建区，结果谁也不是
> 稳定的"创建者"，命令/响应单向堵死。

### `CreateClientData` 失败是**正常**的，不能当致命错误

同一个名字只有第一个创建者能建成功。模块和 MConnect 都会尝试创建同一批区域，
谁先谁后取决于启动顺序，后建的一方必然拿到失败码。**两侧都只能把失败当"区域
已存在，按共享区继续用"**：

- 模块侧：`map_name()` 只看 `MapClientDataNameToID` 是否成功，`Create` 的
  返回值只记日志（MobiFlight 的模块同样不看）；
- 客户端侧：`setup_channel()` 里 `Create` / `AddToClientDataDefinition` 失败
  都只记日志、继续订阅。

这条曾是最致命的死锁：模块先建 → 客户端 `Create` 失败 → 旧代码 `return 0` →
客户端从不订阅 → 模块收不到任何命令 → 永远 `failed`。

### 每条通道必须独占一个 DefineID

`SimConnect_AddToClientDataDefinition` 是**追加一项**，不是覆盖。两条通道共用
一个 DefineID，定义就会变成"2 项 × 1024 = 2048 字节"，而区域只有 1024 字节：

- `SetClientData` / `RequestClientData` 一律 `INVALID_DATA_SIZE(19)`；
- **返回值仍是 `S_OK`**，错误只在 `dispatch` 里异步冒一条 `EXCEPTION`，
- 写入被整个丢弃 → 区域永远全 0 → 模块收到的命令是空串 → 永不回 `.Finished`。

实测就是这样：模块日志里 `recv[...] avail=1023 ""`（长度对了、内容是空的），
MConnect 侧对应的 `EXCEPTION 0x19` 还被旧异常名表错译成 `ALREADY_SUBSCRIBED`。
现在 ClientDataID / DefineID / RequestID 三段分开（1000/2000/3000），并且每次
`AddTo` 之前先 `ClearClientDataDefinition`（重复初始化会继续追加）。

### 写回包必须**写满整块区域**

`SimConnect_SetClientData` 的 `cbUnitSize` 小于区域尺寸时，返回值是 `S_OK`，
但 dispatch 里会异步抛 `INVALID_DATA_SIZE(19)` 并**丢弃整次写入**。
所以 `boot probe hr=0` / `ack hr=0` 都是假象，客户端一个字节也收不到。
模块侧所有写入统一走 `write_area_text()` / `write_area_bytes()`，由它们补 0 到
整块尺寸（1024 / 4096）。MobiFlight 的模块一律按 `MOBIFLIGHT_MESSAGE_SIZE`
整块写，所以它从来不受影响。

### period 常量：`ON_SET` 是 **3**，不是 2

`SIMCONNECT_CLIENT_DATA_PERIOD`：`0=NEVER 1=ONCE 2=VISUAL_FRAME 3=ON_SET
4=SECOND`。写 2 会订成"每一帧"，既浪费又把"写入失败"掩盖成"一直在收空串"。

### 一个本地 ClientDataID 不能改映射到另一个名字

回退前缀（`MobiFlight.*`）必须使用独立的一段 ID（1500/1501 + 2020/2021），
否则 `MapClientDataNameToID` 抛 `DUPLICATE_ID` / `ILLEGAL_OPERATION`，
**回退分支在结构上不可能成功**。

## 静态校验（2026-11-30，按官方工具链重编后）

wasm **69,117 字节**（前两版 55,586 / 68,766）。导入/导出与 custom section 已逐项核对：

- env 导入：`SimConnect_Open/Close/CallDispatch/SubscribeToSystemEvent`、
  `MapClientDataNameToID/CreateClientData/AddToClientDataDefinition/`
  `RequestClientData/SetClientData`、`execute_calculator_code` —— 共 10 项，
  与 MobiFlight 模块的 env 导入集合**完全相同**（类型逐个比对过，0 差异）
- wasi 导入：10 项，全部是 MobiFlight 模块导入表里已有的（其子集）
- **`commit_pages` 不能出现在导入表里**：那是 Asobo 版 wasi-libc 的自定义
  扩展（`wasi/api.h:2277`），MobiFlight 的模块没有它，宿主是否导出无保证。
  用 stdio 的文件缓冲会把 Asobo 的 sbrk 一起拉进来，所以 `module.cpp` 里
  定义了 `__imported_wasi_snapshot_preview1_commit_pages` 把它吃掉；
  `tests/test_wasm_bridge_contract.py` 有一条用例专门锁死这一点。
- CommBus / 新 `fsVars*` 导入：**0**（已彻底移除）
- custom section：`target_features` / `StackSizesSection` / `GuardPages` /
  `name` / `producers` / `editandcontinue` / `.debug_*` —— 与官方产物一致
- 导出（16 项）：`memory` / `module_init` / `module_deinit` /
  `__wasm_call_ctors` / `__wasm_call_patched_ctors` / `__indirect_function_table` /
  `malloc` / `free` / `mallinfo` / `mchunkit_begin` / `mchunkit_next` /
  `get_pages_state` / `mark_decommit_pages` /
  `GetSimConnectVersion` / `GetExtensionVersion` / `GetExtensionVersionBuffer`
- 协议字符串：`MF.Ping/Pong/Version/Clients.Add/SimVars.Set/Add/Clear/
  Config.MAX_VARS_PER_FRAME.Set`、`.LVars/.Command/.Response` —— 齐全

## 真机验证（2026-11-30 部分通过）

**已证实正常**（模块日志 `…\LocalState\packages\xflysim-bridge\work\xflysim-bridge.log`）：

```
module_init enter ver=0.0.2 log=work/xflysim-bridge.log
SC_Open hr=0 handle=2532022345728
subscribe Frame(id=1) hr=0
subscribe FlightLoaded(id=0) hr=0
CallDispatch hr=0
register("XFlySimBridge") slot=0 lvars=1000 cmd=1001 rsp=1002
  map "XFlySimBridge.Command" id=1001 size=1024 -> map=0 create=0
  subscribe "XFlySimBridge.Command" req=0 -> hr=0
boot probe "XFYSIM-BOOT ok ver=0.0.2" hr=0
```

即：模块被实例化、SimConnect 打开成功、三个区域映射成功、Command 订阅成功、
自检探针写入成功。**这份日志本身也证明了 WASI 文件写入在该宿主里是可用的。**

**已全通**：`--dump-wasm` 报 `ready`、前缀是 `XFlySimBridge.*`，
端到端自检（写 LVar 再读回）通过。**2020 与 2024 均已真机验证**。详见下面
10:05 / 10:13 / 12:31 三段实测。

### 2026-11-30 09:26 实测：客户端侧已通（回退前缀）

在同一台机器上直接跑新版 `MConnectConsole.exe --dump-wasm`：

```
wasm: channel "XFlySimBridge.Command" ready (id=1000 area=1024 def=1024 period=0)
wasm: channel "XFlySimBridge.Response" ready (id=1001 area=1024 def=1024 period=3)
wasm: "XFlySimBridge.*" 注册超时（5.1s）
wasm: 回退到 "MobiFlight.*" 再试（WASM 模块）
wasm: WASM 模块版本 1.0.1
wasm: 注册完成，独立通道就绪（state=ready）
```

结论有两条，都很重要：

1. **客户端侧的写入链路已经通了** —— 换上 MobiFlight 模块后立刻 `ready`，
   说明 DefineID 分段、`ClearClientDataDefinition`、period=3 这几处修复到位。
2. **本机 MobiFlight 模块其实是好的**（版本 1.0.1）。之前判断"包坏了"是因为
   `layout.json` 登记了不存在的 `modules/events.txt`，那只会让 MobiFlight
   Connector 自己缺事件表，**不影响 WASM 模块加载**。
3. 自研模块那次仍超时，因为模块侧还在用"短写"回 ack → `INVALID_DATA_SIZE`
   被丢弃（见上文"写回包必须写满整块区域"）。该处已修。

### 2026-11-30 10:05 实测：自研前缀首次 ready

MSFS 2020、Fenix A319 在飞行中，直接跑 `MConnectConsole.exe --dump-wasm`：

```
wasm: channel "XFlySimBridge.Command" ready (id=1000 area=1024 def=1024 period=0)
wasm: 已在 "XFlySimBridge.*" 上请求注册为 "mconnect"
wasm: 模块心跳 "XFYSIM-HB 121320"
wasm: 注册完成，独立通道就绪（state=ready）
  WASM 桥状态: ready（通道前缀 XFlySimBridge.*）
```

模块日志同一时刻：

```
recv[XFlySimBridge] cb=1064 cnt=1 avail=1023 "MF.Ping"
recv[XFlySimBridge] cb=1064 cnt=1 avail=1023 "MF.Version.Get"
recv[XFlySimBridge] cb=1064 cnt=1 avail=1023 "MF.Clients.Add.mconnect"
cmd[XFlySimBridge] MF.Clients.Add.mconnect
register("mconnect") slot=1 lvars=1004 cmd=1005 rsp=1006
  subscribe "mconnect.Command" req=1 -> hr=0
  ack -> requester "XFlySimBridge" hr=0
```

注意 `version=""`：状态 ready 但版本空。原因见下面第一个坑。

### 2026-11-30 10:13 实测：端到端自检通过

新增 `--wasm-selftest`（写一个 LVar 再读回来，不依赖机模）：

```
  WASM 桥状态: ready（通道前缀 XFlySimBridge.*）
  WASM 模块版本: 0.0.2
  写入: 4242 (>L:XFYSIM_SELFTEST)
[√] 自检通过：写 4242 → 读回 4242（RPN 执行 + 变量回读双向可用）
```

这一条才真正证明 RPN 通道可用：`ready` 只说明注册握手成功，不说明命令区
能写、RPN 会被执行、LVars 数组能读回。

### 2026-11-30 12:31 实测：MSFS 2024（Steam 侧）同样通过

```
  模拟器: MSFS 2024（模块化机型支持: 是）
  WASM 桥状态: ready（通道前缀 XFlySimBridge.*）
  WASM 模块版本: 0.0.2
[√] 自检通过：写 4242 → 读回 4242（RPN 执行 + 变量回读双向可用）
```

同一份 wasm、同一套协议，2020 与 2024 行为一致。**但 2024 的模块日志落点不同**：

| 安装方式 | 日志路径 |
|---|---|
| MS Store（2020 / 2024） | `%LOCALAPPDATA%\Packages\<包>\LocalState\packages\xflysim-bridge\work\xflysim-bridge.log` |
| **Steam 侧 2024（实测）** | `%APPDATA%\Microsoft Flight Simulator 2024\WASM\MSFS2020\xflysim-bridge\work\xflysim-bridge.log` |

注意 2024 的子目录名仍是 **MSFS2020**（2024 跑的还是 2020 那套 WASI host）。
`--dump-wasm` 现在会把这 7 条候选都试一遍，并在多处都存在时**取修改时间最新
的那份**（两版日志会同时存在，取错就会拿另一个模拟器的日志解释这次失败）；
自检失败时也会自动 dump 模块日志。

### 本轮新增的两个坑（都不报错，只表现为"读不到值"）

| 坑 | 现象 | 原因与修法 |
|---|---|---|
| **命令区只有一格** | 桥 ready 但 `version=""`；"写 RPN 后紧接着注册监视变量"丢一半 | Command 区是一格 1024 字节缓冲区，同一帧连续 `SetClientData` 多次只会留下最后一个值（ON_SET 通知会合并）。`wasmbridge_poll` 改为**每次只发一条**（10~25ms 一次，仍有 40~100 条/秒），版本在就绪后单独补问（最多 3 次） |
| **`MAX_VARS_PER_FRAME` 是模块全局设置** | 命令全收到、变量也 Add 了，就是读不到值；模块日志末尾是上一次运行退出时写的 `…Set.0` | 旧 `wasmbridge_shutdown()` 会发 `MF.Config.MAX_VARS_PER_FRAME.Set.0` 当"礼貌退出"，但模块此后每帧 `read_vars()` 直接 `n=0`，LVars 区一直停在上一次内容 —— 一次 `--dump-wasm` 就毒化后续所有运行（还会连带废掉同一模块上的 MobiFlight Connector）。现在收工不发这条命令，改为**就绪时显式设回上限** |

步骤：

1. 换过 wasm 之后**完全退出**模拟器，并删掉 AOT 缓存
   `%LOCALAPPDATA%\Packages\Microsoft.FlightSimulator_8wekyb3d8bbwe\LocalState\packages\xflysim-bridge\`
   （缓存命中的话模拟器会继续跑旧的 `m*.dll`，改了 wasm 也看不到变化）
2. 启动 → **进入飞行** → 在 MConnect 包根目录执行 `MConnectConsole.exe --dump-wasm`
3. 应报 `WASM 桥状态: ready（通道前缀 XFlySimBridge.*）`，日志里有
   `recv[XFlySimBridge] cb=… avail=… "MF.Clients.Add.mconnect"`
4. 同一目录跑 `MConnectConsole.exe --wasm-selftest`，应打出
   `[√] 自检通过：写 4242 → 读回 4242`（2020 / 2024 均已通过）
5. 对一台只暴露 LVar 的深度机模（如 Fenix 应答机）做一次写入，确认生效

### `failed` 的排查顺序

`--dump-wasm` 现在会直接打出 `失败原因:`，对应下面几类：

| 现象 | 含义 | 处理 |
|---|---|---|
| `--dump-wasm` 打出 `--- wasm/xflysim-bridge.log ---` 且有 `module_init enter …` | 模块被实例化并跑到了 init，失败点就在日志里（`SC_Open hr=…` / `map …` / `subscribe …`） | 按日志里第一个 `hr≠0` 的步骤处理 |
| **没有**日志文件（`--dump-wasm` 也不打 `--- wasm/… ---`） | `module_init` 根本没被调用 → 模块没实例化 | ①先确认 `modules\xflysim-bridge.wasm` 是 **≥69,117 字节**的新版（旧版缺 `malloc`/`free`/`target_features`，必失败）；②退出模拟器、删掉 AOT 缓存目录 `…\LocalState\packages\xflysim-bridge\`、重启并进飞行 |
| `失败原因: 注册超时：… 没等到 … Finished 回包` + 日志里有 `XFYSIM-HB` | 模块活着、区域可写，只是注册握手没通 | 看日志里 `recv[…]` 有没有收到 `MF.Clients.Add`；没有就是 Command 订阅没生效 |
| `失败原因: 注册超时：… 没等到 … Finished 回包`（无心跳无日志） | 模块没加载 | 确认包在 Community、模拟器**重启过**、进的是飞行不是主菜单 |
| `失败原因: CreateClientData … hr=0x…` | 旧版行为（已改为非致命） | 更新到本版 |
| `失败原因: MapClientDataNameToID … hr=0x…` | SimConnect 没起来 / 版本太老 | 先看 `--scan-only` 能否列出机型 |
| 日志里完全没有 `wasm:` 行 | 客户端根本没连上模拟器 | 确认 MSFS 已进飞行、MConnect 与客户端用的是同一端口 |

两个前缀各给 5 秒：`XFlySimBridge.*` 超时会自动回退 `MobiFlight.*`（只装了
MobiFlight 模块的机器），两个都超时才判 `failed`。
