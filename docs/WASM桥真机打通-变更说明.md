# WASM 桥真机打通 — 变更说明

- 日期：2026-11-30
- 范围：自研 `xflysim-bridge`（WASM 模块）+ `MConnect` 客户端 WASM 通道
- 结论：**MSFS 2020 与 2024 均已真机打通** —— `WASM 桥状态: ready（通道前缀
  XFlySimBridge.*）`，模块版本 `0.0.2`，端到端自检（写 LVar → 读回）在两版上
  都连续通过。
- 产物：`xflysim-bridge.wasm` 70,628 B / sha256 前缀 `b2af3701`（本次 wasm 未改动，
  修复全在客户端侧与构建记录）；`MConnect.exe` / `MConnectConsole.exe` 已重建并重打包。

---

## 1. 一句话结论

桥连不上的真根因有**五层**，全部已修：构建标记缺失（模块不被实例化）→ ClientData
报文头漏字段（回包被整帧丢弃）→ DefineID 复用（写入被静默丢弃）→ 模块短写回包
（ack 被丢弃）→ 命令区只有一格（同一帧多条命令互相覆盖）。前四层修完后桥能
`ready`，第五层决定"能不能真的写进去"。

## 2. 问题时间线

| 轮次 | 现象 | 定位 |
|---|---|---|
| 1~9 | `--dump-wasm` 一律 `failed`，模块日志空空 | 构建参数没照抄官方 `Microsoft.Cpp.MSFS.Common.targets` → 缺 `target_features`/`StackSizesSection`/`malloc`，AOT 编出 DLL 但模拟器**不实例化** |
| 10 | 模块日志终于有 `module_init`，仍 `failed` | 报文头漏 `dwObjectID` → `dwDefineID` 起整体前移 4 字节，回包匹配不上定义 ID |
| 11 | `recv […] cb=1064 cnt=1 avail=1023 ""` | 把 `dwDefineCount`（数据项个数，恒为 1）当字节数 |
| 12 | `EXCEPTION code=19`（`INVALID_DATA_SIZE`） | Command/Response 共用 DefineID，`AddToClientDataDefinition` 是**追加**语义 → 定义变 2048 字节去配 1024 区域 |
| 12 | 模块 ack 发不出去 | 模块短写 `cbUnitSize` → 返回 `S_OK` 但异步抛 `INVALID_DATA_SIZE` 并丢弃 |
| 13（本次） | `ready` 但 `version=""`、读不到 LVar | 命令区只有一格 + 模块全局 `MAX_VARS_PER_FRAME` 被上一次退出设成 0 |

## 3. 本轮修复清单

### 3.1 命令区只有一格 → 同一帧多条命令静默丢失

- **现象**：桥 `ready`，但 `wasm: state=ready version=""`；"写一条 RPN 紧接着注册
  监视变量"必然只生效一半。
- **根因**：`<client>.Command` 是**一格 1024 字节字符串**，不是队列。同一帧连续
  `SetClientData` 多次，WASM 侧的 ON_SET 通知会合并，每帧只有最后一个值被读到。
  注册三连 `MF.Ping` / `MF.Version.Get` / `MF.Clients.Add.mconnect` 里前两条一直被
  吞掉 —— 注册能成功纯属巧合（最后一条恰好是必须送达的那条）。
- **修法**：`wasmbridge_poll()` 由"每轮最多 8 条"改为**每轮只发一条**。主循环
  10~25 ms 一轮，吞吐仍有 40~100 条/秒，远高于实际写入需求（应答机模式、
  COM 频率）。版本号改为就绪后单独补问（仅在命令队列为空时发，最多 3 次）。
- **验证**：模块日志按序出现 `MF.Ping` → `MF.Version.Get` → `MF.Clients.Add.mconnect`
  （此前只有第三条）；客户端打印 `WASM 模块版本: 0.0.2`。

### 3.2 退出时把模块全局 `MAX_VARS_PER_FRAME` 设成 0 → 毒化后续所有运行

- **现象**：命令全部收到（模块日志有 `MF.SimVars.Add.(L:XFYSIM_SELFTEST)`）、监视
  变量也注册成功，**就是读不到值**；LVars 区停在上一次的内容。
- **根因**：旧 `wasmbridge_shutdown()` 以 `MF.Config.MAX_VARS_PER_FRAME.Set.0`
  当"礼貌退出"。但这是**模块全局**设置，跨客户端、跨进程存活：此后模块每帧
  `read_vars()` 直接 `n=0`，模块只在模拟器重启时才恢复默认值 —— 跑一次
  `--dump-wasm` 就把机器毒化。同一条设置还会连带废掉同一模块上的
  MobiFlight Connector。
- **修法**：收工不再发这条命令；改为**就绪时显式设回上限**
  （`g_need_maxvars` → `MF.Config.MAX_VARS_PER_FRAME.Set.30`）。
- **验证**：自检连续三次通过（此前第一次退出后，后续全部读不到值）。

### 3.3 版本号永远为空 / 重启后残留旧版本

- **修法**：就绪后补问 `MF.Version.Get`；`wasmbridge_shutdown()` 同时清空版本缓存
  （否则换机或重启模拟器后，日志会一直报上次的版本号，比不给更误导）。

### 3.4 2024 的模块日志路径不同 → failed 时一个字都打不出来

- **现象**：2024 上跑 `--dump-wasm` 若失败，控制台里没有 `--- wasm/…log ---`
  段，看起来像"模块根本没加载"。
- **根因**：模块日志落点随安装方式变化。Store 版 2020/2024 在
  `%LOCALAPPDATA%\Packages\<包>\LocalState\packages\xflysim-bridge\work\`，
  而 Steam 侧 2024 在 `%APPDATA%\Microsoft Flight Simulator 2024\WASM\MSFS2020\
  xflysim-bridge\work\`（子目录名仍是 **MSFS2020**：2024 跑的还是 2020 那套
  WASI host）。旧实现只查 LOCALAPPDATA 那一组。
- **修法**：候选路径扩到 7 条（两个根 × Store/Steam、`work\` 与模块根），
  并在多处都存在时按 `ftLastWriteTime` **取最新那份** —— 两版日志会同时存在，
  取错就会拿另一个模拟器的日志去解释这次的失败。
- **验证**：本机 2020 日志 10:45、2024 日志 12:32，选路结果指向 2024 那份。
- 顺带：自检失败时也会自动 dump 模块日志（此前只在 `--dump-wasm` 的 FAILED
  分支里打）。

## 4. 新增能力：`--wasm-selftest`

`ready` 只证明 `MF.Clients.Add` 的 `Finished` 回包到了（注册握手成功），并不证明
命令区可写、RPN 会被执行、LVars 数组能读回。自检用自造 LVar 做闭环，不依赖机模：

```
① MF.SimVars.Set.4242 (>L:XFYSIM_SELFTEST)
② MF.SimVars.Add.(L:XFYSIM_SELFTEST)     → 模块每帧执行并把 float 写回数组
③ 读回 4242                               → 写入 + 读取双向都通
```

返回码 0/1，可直接用于装机验收与 CI。

## 5. 真机验证记录（MSFS 2020 / Fenix A319 飞行中）

**10:05 `--dump-wasm`：自研前缀首次就绪**

```
wasm: 已在 "XFlySimBridge.*" 上请求注册为 "mconnect"
wasm: 模块心跳 "XFYSIM-HB 121320"
wasm: 注册完成，独立通道就绪（state=ready）
  WASM 桥状态: ready（通道前缀 XFlySimBridge.*）
```

**10:13 起 `--wasm-selftest`（连续三次）**

```
  WASM 桥状态: ready（通道前缀 XFlySimBridge.*）
  WASM 模块版本: 0.0.2
  写入: 4242 (>L:XFYSIM_SELFTEST)
[√] 自检通过：写 4242 → 读回 4242（RPN 执行 + 变量回读双向可用）
```

**10:20 发布包内复验**：`G:\XFlySim-Client\打包\mconnect-0.0.2` 下同命令同样通过。

**12:31 MSFS 2024（Steam 侧）**

```
  模拟器: MSFS 2024（模块化机型支持: 是）
  WASM 桥状态: ready（通道前缀 XFlySimBridge.*）
  WASM 模块版本: 0.0.2
[√] 自检通过：写 4242 → 读回 4242（RPN 执行 + 变量回读双向可用）
```

2024 的模块日志同样干净（`%APPDATA%\Microsoft Flight Simulator 2024\WASM\MSFS2020\
xflysim-bridge\work\xflysim-bridge.log`）：

```
module_init enter ver=0.0.2 log=work/xflysim-bridge.log
SC_Open hr=0 handle=2727700791424
subscribe Frame(id=1) hr=0 / subscribe FlightLoaded(id=0) hr=0
boot probe "XFYSIM-BOOT ok ver=0.0.2" hr=0
recv[mconnect] "MF.SimVars.Set.4242 (>L:XFYSIM_SELFTEST)"
recv[mconnect] "MF.SimVars.Add.(L:XFYSIM_SELFTEST)"
```

即：同一份 wasm、同一套协议在 2020 与 2024 上行为一致。

## 6. 影响面与兼容性

- **协议**：仍是 MobiFlight `MF.*` 文本协议，`MConnect` 与 MobiFlight WASM Module
  互相兼容；只装了 MobiFlight 的机器继续走 `MobiFlight.*` 回退（本机实测 1.0.1 可用）。
- **不影响其他客户端**：修复了 3.2 这条"输出时清全局设置"的副作用，同一模块上的
  MobiFlight Connector 不再被我们退出时打断。
- **机模无关**：自检只用自造 LVar；档案层的 RPN 写入路径不变，只是命令发送节奏
  从"爆发"改成"每帧一条"。
- **2020 与 2024 均已真机验证**（2024 为 Steam 侧安装，日志落点不同，见 3.4）。

## 7. 测试

| 套件 | 结果 |
|---|---|
| `MConnect/build/wasmbridge_test.exe` | 60 项全过（新增：一次一条、版本补问、shutdown 不清零全局上限） |
| `ctest`（MConnect） | 10/10 |
| `tests/test_wasm_bridge_contract.py` | 40 项全过（新增 5 条契约：命令区一次一条、版本补问、`MAX_VARS_PER_FRAME` 不清零、自检闭环存在、模块日志覆盖 2024 落点） |
| 全量 Python | 453 项全过 |

## 8. 已知遗留

1. 深度机模（Fenix 应答机等）实测写一次真实控件，确认档案层 RPN 生效。

## 附录：同期在途改动（非本项目，同批提交）

- `MConnect/src/players.c`：冻结对象判定由"绝对偏差 >1 km"改为**按推进量**判定
  （巡航机型回读常态滞后 1~3 km，旧阈值全量误报 → 10 s 一轮删建循环、
  模型与引擎声反复重载）；新增创建请求 `PENDING` 6 s 超时与外部条件阻塞位。
- `MConnect/src/pmdgbridge.c`、`webapp.py`（单实例互斥锁）、`xfly_client/model.py` 及对应测试。
