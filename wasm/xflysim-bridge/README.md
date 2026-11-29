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

三条共享内存通道（`<client>` 初始为 `MobiFlight`，`MF.Clients.Add.<name>` 后建同名独立通道）：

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
参数 `--target=wasm32-wasi`。SimConnect API 以 `env.SimConnect_*` 手动导入
（与 MobiFlight 的 import 表一致），无需 SDK 里的 SimConnect.h。

## 静态校验（2026-11-29）

编译通过，wasm 29,311 字节。导入/导出与协议字符串已逐项核对：

- 导入：`SimConnect_Open/Close/CallDispatch/SubscribeToSystemEvent`、
  `MapClientDataNameToID/CreateClientData/AddToClientDataDefinition/`
  `RequestClientData/SetClientData`、`execute_calculator_code` —— 齐全
- CommBus / 新 `fsVars*` 导入：**0**（已彻底移除）
- 导出：`module_init` / `module_deinit`
- 协议字符串：`MF.Ping/Pong/Version/Clients.Add/SimVars.Set/Add/Clear/
  Config.MAX_VARS_PER_FRAME.Set`、`.LVars/.Command/.Response` —— 齐全

## 真机验证（尚待用户在 MSFS 内完成）

本机无法启动 MSFS，以下为待办：

1. 把 `package\` 内容放进 `<MSFS>\Community\xflysim-bridge\`，启动 simulator
2. `MConnectConsole.exe --dump-wasm` 应报 `state=ready`、`version=0.0.2`
3. 日志应出现 `wasm: channel "mconnect.Command" ready` 与
   `wasm: 已请求注册为 "mconnect"`，随后状态变 `ready`
4. 对一台只暴露 LVar 的深度机模（如 Fenix 应答机）做一次写入，确认生效
5. 分别在 MSFS 2020 与 2024 各跑一遍

如果 2020 上 `SimConnect_Open` 失败或等不到注册完成，先查 MConnect 日志里的
`MapClientDataNameToID`/`CreateClientData` HRESULT。
