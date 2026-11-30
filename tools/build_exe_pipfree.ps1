# 无 pip 构建 XFlySimClient.exe / XUpdate.exe
#
# 为什么需要这个脚本：本机两套 Python 的 pip 都被削过
# （site-packages\pip\_vendor\cachecontrol\caches 只剩 __pycache__，
# 任何 `python -m pip ...` 都会 ImportError: SeparateBodyFileCache），
# 装不了 PyInstaller。这里改成"直接从 PyPI 取 wheel、解包、加进
# PYTHONPATH"，绕开 pip 的依赖解析与自身启动逻辑。
#
# 用法：
#   powershell -ExecutionPolicy Bypass -File tools\build_exe_pipfree.ps1
#   powershell -ExecutionPolicy Bypass -File tools\build_exe_pipfree.ps1 -Py C:\path\to\python.exe
#
# 产物：dist\XFlySimClient.exe、dist\XUpdate.exe
# 依赖：WebView2 Runtime（运行时，不是构建时）、网络（首次取 wheel）
param(
    [string]$Py = "python",
    [switch]$SkipClient,
    [switch]$SkipUpdater
)
$ErrorActionPreference = "Stop"
$root = Split-Path $PSScriptRoot -Parent
$libs = Join-Path $root ".pylibs"

function Get-Wheel([string]$name) {
    $j = Invoke-RestMethod "https://pypi.org/pypi/$name/json" -TimeoutSec 30
    $ver = $j.info.version
    $files = @($j.releases.$ver) | Where-Object { $_.filename -like '*.whl' }
    $pick = $files | Where-Object { $_.filename -like '*win_amd64*' } | Select-Object -First 1
    if (-not $pick) { $pick = $files | Where-Object { $_.filename -like '*py3-none-any*' } | Select-Object -First 1 }
    if (-not $pick) { throw "没有可用 wheel：$name" }
    $out = Join-Path $libs $pick.filename
    if (-not (Test-Path $out)) {
        Write-Host ("  fetch {0} {1}" -f $name, $ver)
        Invoke-WebRequest -UseBasicParsing -Uri $pick.url -OutFile $out -TimeoutSec 120
    }
}

New-Item -ItemType Directory -Force $libs | Out-Null
if (-not (Test-Path (Join-Path $libs 'PyInstaller'))) {
    foreach ($p in 'pyinstaller', 'pyinstaller-hooks-contrib', 'altgraph',
                   'pefile', 'pywin32-ctypes', 'packaging') {
        Get-Wheel $p
    }
    foreach ($w in Get-ChildItem $libs -Filter '*.whl') {
        $z = $w.FullName + '.zip'
        Copy-Item $w.FullName $z
        Expand-Archive -Path $z -DestinationPath $libs -Force
        Remove-Item $z, $w.FullName -Force
    }
}

$env:PYTHONPATH = $libs
Push-Location $root
try {
    & $Py -m PyInstaller --version | Out-Host

    if (-not $SkipClient) {
        Write-Host "[1/2] XFlySimClient.exe"
        & $Py -m PyInstaller --onefile --noconfirm --clean `
            --add-data "webui\dist;webui\dist" `
            --add-data "assets;assets" `
            --add-data "xfly_client\aircraft_db.b64;xfly_client" `
            --add-data "xfly_client\_aircraft_ids.b64;xfly_client" `
            --add-data "xfly_client\aircraft_engine_types.b64;xfly_client" `
            --icon "assets\icon.ico" `
            --hidden-import "webview.platforms.edgechromium" `
            --collect-all "webview" `
            --name "XFlySimClient" --distpath "$root\dist" `
            --windowed webapp.py
        if ($LASTEXITCODE -ne 0) { throw "client build failed" }
    }

    if (-not $SkipUpdater) {
        Write-Host "[2/2] XUpdate.exe"
        & $Py -m PyInstaller --onefile --noconfirm --clean `
            --name "XUpdate" --distpath "$root\dist" xupdate.py
        if ($LASTEXITCODE -ne 0) { throw "updater build failed" }
    }

    Get-ChildItem "$root\dist" -Filter *.exe |
        Select-Object Name, @{n = 'MB'; e = { [math]::Round($_.Length / 1MB, 1) } } |
        Format-Table -AutoSize | Out-Host
}
finally {
    Pop-Location
}