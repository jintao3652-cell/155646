# xflysim-bridge：自研 MSFS WASM 桥（CommBus）

替代 MobiFlight WASM Module 的最小实现，只为 MConnect 提供 **LVar 读写**。

## 为什么不能照抄 MobiFlight 的协议

| 事实 | 证据 |
|---|---|
| MSFS 的 WASM SDK **没有 ClientData API** | 递归搜 `MSFS 2024 SDK\WASM\include` 的 `ClientData` 只命中 gdiplus |
| MobiFlight 的 `MF.Command/Response/LVars` 是 **SimConnect ClientData** | 宿主侧机制，WASM 模块无法创建/读写 |
| WASM 与外部进程通信的正路是 **CommBus** | `MSFS_CommBus.h`：`fsCommBusRegister/Call`，广播标志含 `FsCommBusBroadcast_SimConnect` |
| SimConnect 侧对应 API | `SimConnect_SubscribeToCommBusEvent` / `SimConnect_CallCommBusEvent`（SDK 头文件 1130–1132 行） |

所以本模块走 CommBus，并且**只做 LVar**——K 事件在 SimConnect 侧原生就能发，不需要绕 WASM。

## 协议（ASCII，一行一条，空格分隔）

| 方向 | 报文 | 说明 |
|---|---|---|
| → WASM | `PING` | 探活 |
| ← WASM | `PONG 1` | 协议版本 1 |
| → WASM | `GET <LVarName>` | 读一个 LVar（未注册则先注册） |
| ← WASM | `VAL <LVarName> %.6f` | 成功 |
| ← WASM | `ERR notfound <LVarName>` | 失败 |
| → WASM | `SET <LVarName> <value>` | 写一个 LVar |
| ← WASM | `OK <LVarName>` / `ERR badvalue <LVarName>` | 结果 |

事件名（两端必须一致）：

```
xflysim.bridge.cmd     命令（SimConnect → WASM）
xflysim.bridge.rsp     应答（WASM → SimConnect）
xflysim.bridge.ready   模块加载后广播一次，载荷 "1"
```

## 构建

```powershell
powershell -ExecutionPolicy Bypass -File wasm\xflysim-bridge\build.ps1
```

产物：`wasm\xflysim-bridge\package\modules\xflysim-bridge.wasm`
（连同 `manifest.json` / `layout.json`，整个 `package\` 目录丢进 Community）

本机实测结果：

```
module.o              7,130 字节   （clang-cl --target=wasm32-wasi /std:c++17 /O2）
xflysim-bridge.wasm  34,024 字节   （wasm-ld --no-entry --export=module_init,module_deinit）
导入项已核对：fsCommBusRegister / fsCommBusCall / fsVarsRegisterLVar /
             fsVarsLVarGet / fsVarsLVarSet / xflysim.bridge.cmd / xflysim.bridge.rsp
```

## MConnect 侧接线（下一步）

现在 `MConnect/src/wasmbridge.c` 发的是 RPN（`MF.SimVars.Set.(5 (>L:VAR))`）。接本模块只需：

1. 新增 `commbus.c`：绑定 `SimConnect_SubscribeToCommBusEvent(…, "xflysim.bridge.rsp")` 与
   `SimConnect_CallCommBusEvent(…, "xflysim.bridge.cmd", …)`；
2. 在 `wasmbridge` 之上加一层"后端选择"：`commbus → mobiflight → 标准事件`，
   能力位报 `commbus=1`；
3. 把机型档案里的 RPN 模板翻译成两条命令：
   - `(<v>) (>L:<name>)` → `SET <name> <v>`
   - `(>K:<EVENT>)` → 走标准 SimConnect 事件（不经 WASM）

## 未验证项（必须实测确认）

1. **本模块未在模拟器内跑过**——本机只能编译，不能起 MSFS 验证。
2. **CommBus 的运行时支持范围**：`SimConnect_SubscribeToCommBusEvent` 出现在 *MSFS 2024* SDK 里。
   MSFS 2020 的 SDK 是否提供、运行时是否接受，需要实测；不支持时自动退回 MobiFlight 或标准事件。
3. `fsVarsGetUnitId("number")` 在部分版本可能返回 -1，模块已兜底为 0。
4. LVar 名大小写：MSFS 的 LVar 名区分大小写，档案里写错就是 `ERR notfound`，不会静默。