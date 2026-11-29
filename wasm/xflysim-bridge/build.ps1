# 构建 xflysim-bridge.wasm 并生成 MSFS 社区包（manifest.json + layout.json）
#
# 用 MSFS SDK 自带的工具链（不需要装 LLVM）：
#   <SDK>\WASM\llvm\bin\clang-cl.exe   （--target=wasm32-wasi）
#   <SDK>\WASM\llvm\bin\wasm-ld.exe
#   <SDK>\WASM\wasi-sysroot            （头文件与 libc/libc++）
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
foreach ($p in $clang, $ld, $sysroot) {
    if (-not (Test-Path $p)) { throw "SDK 里缺少：$p" }
}

New-Item -ItemType Directory -Force $out, $pkgModules | Out-Null
$obj = Join-Path $out "module.o"
$wasmOut = Join-Path $out "xflysim-bridge.wasm"

Write-Host "[1/3] 编译 module.cpp"
& $clang --target=wasm32-wasi /std:c++17 /O2 /EHsc- /GR- /c `
    "/I$sysroot\include" "/I$sysroot\include\c++\v1" `
    "/I$Sdk\WASM\include" "/I$Sdk\SimConnect SDK\include" `
    (Join-Path $here "module.cpp") "/Fo$obj"
if ($LASTEXITCODE -ne 0) { throw "编译失败" }

Write-Host "[2/3] 链接 wasm"
$libdir = Join-Path $sysroot "lib\wasm32-wasi"
& $ld $obj --no-entry --allow-undefined `
    --export=module_init --export=module_deinit `
    -L $libdir -lc++ -lc++abi -lc -lm -o $wasmOut
if ($LASTEXITCODE -ne 0) { throw "链接失败" }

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
Set-Content -Path (Join-Path $pkg "manifest.json") -Value $manifest -Encoding UTF8 -NoNewline

# layout.json 必须列全包内每个文件与**精确字节数**，漏一个包就静默不加载
$entries = @()
foreach ($f in Get-ChildItem $pkg -Recurse -File | Where-Object { $_.Name -ne 'layout.json' }) {
    $rel = $f.FullName.Substring($pkg.Length + 1).Replace('\', '/')
    $entries += [pscustomobject]@{ path = $rel; size = $f.Length; date = 0 }
}
$layout = [pscustomobject]@{ content = $entries } | ConvertTo-Json -Depth 4
Set-Content -Path (Join-Path $pkg "layout.json") -Value $layout -Encoding UTF8

Write-Host ""
Write-Host ("wasm: {0} 字节" -f (Get-Item $wasmOut).Length)
Write-Host ("包目录: {0}" -f $pkg)
Get-ChildItem $pkg -Recurse -File | Select-Object @{n='文件';e={$_.FullName.Substring($pkg.Length+1)}},Length | Format-Table -AutoSize