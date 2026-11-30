# 构建 xflysim-bridge.wasm 并生成 MSFS 社区包（manifest.json + layout.json）
#
# 用 MSFS SDK 自带的工具链（不需要装 LLVM）：
#   <SDK>\WASM\llvm\bin\clang-cl.exe   （--target=wasm32-unknown-wasi）
#   <SDK>\WASM\llvm\bin\wasm-ld.exe
#   <SDK>\WASM\wasi-sysroot            （头文件与 libc/libc++）
#   <SDK>\WASM\WasmVersions\MSFS_WasmVersions.a （SDK 版本/特性声明，必链）
#
# 【参数必须与官方工具链一致】——2026-11-30 定位到的第二个致命坑：
# 官方 vs\2022\Microsoft.Cpp.MSFS.Common.targets:121/129 给出了 MSFS 唯一
# 支持的编译/链接参数集。其中 **-fstack-size-section** 会在 wasm 里生成
# StackSizesSection（模拟器靠它知道每个函数要多少栈），**-mbulk-memory**
# 生成 bulk-memory 目标特性，链接期还要 -lc MSFS_WasmVersions.a 并导出
# GetSimConnectVersion / GetExtensionVersion / GetExtensionVersionBuffer。
# 缺任一项，模块照样会被 AOT 编成 DLL（LocalState\packages\<包>\*.dll 有产物），
# 但模拟器不实例化它 —— module_init 永不执行、零日志、桥永远 failed。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File wasm\xflysim-bridge\build.ps1
#   powershell -ExecutionPolicy Bypass -File wasm\xflysim-bridge\build.ps1 -Sdk "D:\MSFS SDK"
param(
    [string]$Sdk = "G:\MSFS 2024 SDK"
)
$ErrorActionPreference = "Stop"
$here = $PSScriptRoot
$root = Split-Path (Split-Path $here -Parent) -Parent
$out  = Join-Path $here "build"
$pkg  = Join-Path $here "package"
$pkgModules = Join-Path $pkg "modules"

if (-not (Test-Path $Sdk)) { throw "找不到 MSFS SDK：$Sdk（用 -Sdk 指定）" }
$clang = Join-Path $Sdk "WASM\llvm\bin\clang-cl.exe"
$ld    = Join-Path $Sdk "WASM\llvm\bin\wasm-ld.exe"
$sysroot = Join-Path $Sdk "WASM\wasi-sysroot"
$wasmVersions = Join-Path $Sdk "WASM\WasmVersions\MSFS_WasmVersions.a"
foreach ($p in $clang, $ld, $sysroot, $wasmVersions) {
    if (-not (Test-Path $p)) { throw "SDK 里缺少：$p" }
}

New-Item -ItemType Directory -Force $out, $pkgModules | Out-Null
$obj = Join-Path $out "module.o"
$wasmOut = Join-Path $out "xflysim-bridge.wasm"

Write-Host "[1/3] 编译 module.cpp"
# 参数逐字对齐 Microsoft.Cpp.MSFS.Common.targets:121（clang-cl 用 /clang: 前缀
# 传 clang 原生开关）。几个不能省的：
#   -fstack-size-section  生成 StackSizesSection，模拟器据此分配栈；缺了不实例化
#   -mbulk-memory         声明 bulk-memory 目标特性（官方默认开）
#   -fvisibility=hidden   配合 MSFS.h 的 MSFS_CALLBACK(visibility("default"))，
#                         只导出 module_init/module_deinit，其余符号全隐藏
#   -fno-stack-protector  等价于原来的 /GS-，避免 __stack_chk_fail 变成 env 导入
#   -fno-exceptions       官方就是关异常的（wasm 侧无 unwind 支持）
& $clang /Zc:__cplusplus /clang:-fstack-size-section /clang:-mbulk-memory `
    --target=wasm32-unknown-wasi /showFilenames `
    "/clang:--sysroot=$sysroot" `
    /clang:-fvisibility=hidden /clang:-ffunction-sections /clang:-fdata-sections `
    /clang:-fno-stack-protector /clang:-fno-exceptions `
    /clang:-fms-extensions /clang:-fwritable-strings `
    /std:c++17 /O2 /GR- "-Werror=return-type" "-Wno-unused-command-line-argument" /c `
    "/I$sysroot\include" "/I$sysroot\include\c++\v1" `
    "/I$Sdk\WASM\include" "/I$Sdk\SimConnect SDK\include" `
    (Join-Path $here "module.cpp") "/Fo$obj"
if ($LASTEXITCODE -ne 0) { throw "编译失败" }

Write-Host "[2/3] 链接 wasm"
$libdir = Join-Path $sysroot "lib\wasm32-wasi"
$builtins = Join-Path $libdir "libclang_rt.builtins-wasm32.a"
# 参数逐字对齐 targets:129（Release 分支）。核心是最后两段：
#   -lc <MSFS_WasmVersions.a>  + --export GetSimConnectVersion 等三项
# 这三项是模拟器判断"这个 wasm 是不是合法的 MSFS 模块"的依据。
& $ld $obj --no-entry `
    --stack-guard-page --allow-undefined --export-dynamic `
    --export=malloc --export=free --export=__wasm_call_ctors --export-table `
    --export=mallinfo --export=mchunkit_begin --export=mchunkit_next `
    --export=get_pages_state --export=mark_decommit_pages `
    --export=module_init --export=module_deinit `
    -L $libdir -lc++ -lc++abi -lc $builtins -lc $wasmVersions `
    --export=GetSimConnectVersion --export=GetExtensionVersion `
    --export=GetExtensionVersionBuffer `
    --gc-sections -O3 -o $wasmOut
if ($LASTEXITCODE -ne 0) { throw "链接失败（上面应指出是哪个未定义符号）" }

Write-Host "[2.5/3] 校验 wasm 关键段"
$py = @'
import sys
d = open(sys.argv[1], "rb").read()
def uleb(b, i):
    r = s = 0
    while True:
        x = b[i]; i += 1; r |= (x & 0x7f) << s; s += 7
        if not x & 0x80: return r, i
i = 8
customs, exports = [], []
while i < len(d):
    sid = d[i]; i += 1
    sz, i = uleb(d, i); end = i + sz
    if sid == 0:
        ln, j = uleb(d, i); customs.append(d[j:j+ln].decode("utf-8", "replace"))
    elif sid == 7:
        n, j = uleb(d, i)
        for _ in range(n):
            ln, j = uleb(d, j); exports.append(d[j:j+ln].decode()); j += ln
            j += 1; _, j = uleb(d, j)
    i = end
need_custom = {"producers", "target_features"}
need_export = {"module_init", "module_deinit", "GetSimConnectVersion",
               "GetExtensionVersion", "GetExtensionVersionBuffer", "malloc", "free"}
print("  custom:", customs)
print("  exports:", len(exports))
miss_c = need_custom - set(customs)
miss_e = need_export - set(exports)
if miss_c: print("  [!] 缺 custom section:", miss_c)
if miss_e: print("  [!] 缺 export:", miss_e)
if miss_c or miss_e: sys.exit(1)
print("  OK 段与导出齐全")
'@
$tmpPy = Join-Path $out "_check_wasm.py"
[IO.File]::WriteAllText($tmpPy, $py, (New-Object System.Text.UTF8Encoding($false)))
& python $tmpPy $wasmOut
if ($LASTEXITCODE -ne 0) { throw "wasm 自检失败（见上面的 [!] 行）" }

Write-Host "[3/3] 生成社区包"
Copy-Item $wasmOut (Join-Path $pkgModules "xflysim-bridge.wasm") -Force

$manifest = @'
{
  "dependencies": [],
  "content_type": "MISC",
  "title": "XFlySim WASM Bridge",
  "manufacturer": "XFlySim",
  "creator": "XFlySim",
  "package_version": "0.0.2",
  "minimum_game_version": "1.12.13",
  "release_notes": {
    "neutral": {
      "LastUpdate": "0.0.2 - LVar/RPN bridge over ClientData (MSFS 2020 + 2024)",
      "OlderHistory": ""
    }
  }
}
'@
# 必须写成**无 BOM** 的 UTF-8：Windows PowerShell 的 -Encoding UTF8 会带 BOM，
# 而 MSFS 的包解析器对 BOM 不宽容（能正常工作的 MobiFlight 包是无 BOM 的）。
$utf8NoBom = New-Object System.Text.UTF8Encoding($false)
[IO.File]::WriteAllText((Join-Path $pkg "manifest.json"), $manifest, $utf8NoBom)

# layout.json 必须列全包内每个文件与**精确字节数**，漏一个包就静默不加载。
# date 用真实的 FILETIME（SDK 的 PackageTool 也是这么写的；写 0 相当于 1601 年，
# 虽然多数情况能加载，但没理由留这个差异）。
$entries = @()
foreach ($f in Get-ChildItem $pkg -Recurse -File | Where-Object { $_.Name -ne 'layout.json' }) {
    $rel = $f.FullName.Substring($pkg.Length + 1).Replace('\', '/')
    $entries += [pscustomobject]@{
        path = $rel
        size = $f.Length
        date = $f.LastWriteTimeUtc.ToFileTimeUtc()
    }
}
$layout = [pscustomobject]@{ content = $entries } | ConvertTo-Json -Depth 4
[IO.File]::WriteAllText((Join-Path $pkg "layout.json"), $layout, $utf8NoBom)

Write-Host ""
Write-Host ("wasm: {0} 字节" -f (Get-Item $wasmOut).Length)
Write-Host ("包目录: {0}" -f $pkg)
Get-ChildItem $pkg -Recurse -File | Select-Object @{n='文件';e={$_.FullName.Substring($pkg.Length+1)}},Length | Format-Table -AutoSize