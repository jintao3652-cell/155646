<#
.SYNOPSIS
  站点安全自测（只读优先的低速率探测）—— 目标：aircraft.cfg 站点。

.DESCRIPTION
  对一个**自有** Web 目标做自测：先建立软 404 基线，再逐类打轻量探针，
  只做「发请求 -> 比对响应」的判定，不投破坏性载荷、不做字典爆破
  （爆破交给 ffuf / sqlmap，命令见 SELFTEST-CHECKLIST.md）。

  覆盖：
    - HTTP 基线：方法、安全响应头、Cookie 标志、CORS、信息泄露头
    - SQL 注入：报错型指纹 + 时间型盲注（单发 5s 延迟）
    - 反射型 XSS、SSTI 反射
    - 命令注入回显（uid=/gid=/Volume Serial 指纹）
    - 路径遍历 / 任意文件读取（含编码、分号、NTFS ADS、尾点绕过）
    - 配置文件与备份泄露（aircraft.cfg / .cfgaig / .cfg.bak / .git / .env）
    - 开放重定向、SSRF 轻探针、XXE
    - 登录端点识别与速率限制观察

.PARAMETER Target
  目标根 URL，例如 https://aircraft.cfg 或 http://127.0.0.1:8080 。

.PARAMETER OutDir
  报告目录。默认 %TEMP%\xfly-security-report-<yyyyMMdd-HHmmss>。

.PARAMETER RateMs
  请求间隔（毫秒）。默认 250（约 4 rps）；生产目标建议 >= 500。

.PARAMETER SkipActive
  只跑被动基线（头 / Cookie / CORS / 软 404），不发注入类探针。

.PARAMETER AuthHeader
  可选：形如 "Bearer xxx"，附加到 Authorization 头（测已登录面）。

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\security\aircraft-cfg-selftest.ps1 -Target https://aircraft.cfg

.EXAMPLE
  powershell -ExecutionPolicy Bypass -File .\security\aircraft-cfg-selftest.ps1 `
      -Target https://aircraft.cfg -RateMs 600 -AuthHeader "Bearer <TOKEN>" -OutDir .\security\report

.NOTES
  退出码：0 = 无 High/Critical；1 = 存在 High/Critical；2 = 目标不可达/自身异常。
  兼容 Windows PowerShell 5.1 与 PowerShell 7+。
#>
[CmdletBinding()]
param(
    [Parameter(Mandatory = $true)][string]$Target,
    [string]$OutDir,
    [int]$RateMs = 250,
    [int]$TimeoutSec = 12,
    [switch]$SkipActive,
    [string]$AuthHeader = ""
)

$ErrorActionPreference = 'Continue'
$ProgressPreference = 'SilentlyContinue'
try {
    [Net.ServicePointManager]::SecurityProtocol = [Net.SecurityProtocolType]::Tls12
} catch { }

$script:Base = $Target.TrimEnd('/')
if (-not $OutDir) {
    $OutDir = Join-Path $env:TEMP ("xfly-security-report-" + (Get-Date -Format 'yyyyMMdd-HHmmss'))
}
if (-not (Test-Path $OutDir)) { New-Item -ItemType Directory -Path $OutDir -Force | Out-Null }
$script:RawLog = New-Object System.Collections.ArrayList
$script:Findings = New-Object System.Collections.ArrayList

$script:CommonHeaders = @{}
if ($AuthHeader) { $script:CommonHeaders['Authorization'] = $AuthHeader }

# ============================================================ 基础设施
function Add-Finding {
    param(
        [ValidateSet('Critical', 'High', 'Medium', 'Low', 'Info')][string]$Severity,
        [string]$Category,
        [string]$Title,
        [string]$Evidence,
        [string]$Fix
    )
    [void]$script:Findings.Add([pscustomobject]@{
            Severity = $Severity
            Category = $Category
            Title    = $Title
            Evidence = $Evidence
            Fix      = $Fix
        })
    $color = switch ($Severity) {
        'Critical' { 'Magenta' }
        'High' { 'Red' }
        'Medium' { 'Yellow' }
        'Low' { 'DarkYellow' }
        default { 'Gray' }
    }
    Write-Host ("  [{0,-8}] {1} — {2}" -f $Severity, $Category, $Title) -ForegroundColor $color
}

function Invoke-Probe {
    param(
        [string]$Url,
        [string]$Method = 'GET',
        [string]$Body = $null,
        [hashtable]$ExtraHeaders = @{},
        [switch]$FollowRedirect,
        [string]$ContentType = 'application/x-www-form-urlencoded'
    )
    $r = [ordered]@{
        Url = $Url; Method = $Method; Status = 0; Length = 0; Type = ''
        TimeMs = 0; Body = ''; Headers = @{}; Error = ''
    }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $req = $null
    $res = $null

    # 直接用 HttpWebRequest 而不是 Invoke-WebRequest：
    #   PS5.1 的 Invoke-WebRequest 在 -MaximumRedirection 0 命中 3xx 时抛
    #   InvalidOperationException 且 $_.Exception.Response 为 null —— Location
    #   头彻底丢失，开放重定向 / SSO 跳转类检测会全部漏报；
    #   且 application/octet-stream 响应会把 Content 变成 byte[]，
    #   [string] 只能得到 "System.Byte[]"，.cfg 泄露检测必然漏报。
    try {
        $req = [System.Net.HttpWebRequest]::Create($Url)
        $req.Method = $Method
        $req.Timeout = [int]($TimeoutSec * 1000)
        $req.ReadWriteTimeout = [int]($TimeoutSec * 1000)
        $req.AllowAutoRedirect = [bool]$FollowRedirect
        $req.AutomaticDecompression = [System.Net.DecompressionMethods]::GZip -bor [System.Net.DecompressionMethods]::Deflate
        $req.UserAgent = 'Mozilla/5.0 (Windows NT 10.0; Win64; x64) XFlySelfTest/1.0'
        $req.Accept = 'text/html,application/xhtml+xml,application/xml;q=0.9,*/*;q=0.8'
        $req.KeepAlive = $false
        # 自签证书容忍：仅本次请求、仅本进程（自测环境常见）
        try { $req.ServerCertificateValidationCallback = { param($a, $b, $c, $d) $true } } catch { }

        foreach ($hk in $script:CommonHeaders.Keys) {
            if ($hk -ieq 'Authorization') { $req.Headers['Authorization'] = $script:CommonHeaders[$hk] }
            else { $req.Headers[$hk] = $script:CommonHeaders[$hk] }
        }
        foreach ($hk in $ExtraHeaders.Keys) {
            if ($hk -ieq 'Content-Type') { continue }
            $req.Headers[$hk] = $ExtraHeaders[$hk]
        }
        if ($null -ne $Body -and $Body -ne '') {
            $payloadBytes = [Text.Encoding]::UTF8.GetBytes($Body)
            $req.ContentType = $ContentType
            $req.ContentLength = $payloadBytes.Length
            $rs = $req.GetRequestStream()
            $rs.Write($payloadBytes, 0, $payloadBytes.Length)
            $rs.Close()
        }

        try {
            $res = $req.GetResponse()
        } catch [System.Net.WebException] {
            $res = $_.Exception.Response
            if (-not $res) { $r.Error = $_.Exception.Message }
        }

        if ($res) {
            $r.Status = [int]$res.StatusCode
            $stream = $res.GetResponseStream()
            if ($stream) {
                $ms = New-Object IO.MemoryStream
                $stream.CopyTo($ms)
                $raw = $ms.ToArray()
                if ($raw.Length -gt 0) { $r.Body = [Text.Encoding]::UTF8.GetString($raw) }
                $ms.Dispose()
            }
            $r.Length = $r.Body.Length
            try {
                $r.Type = [string]$res.ContentType
                foreach ($hk in $res.Headers.AllKeys) { $r.Headers[[string]$hk] = [string]$res.Headers[$hk] }
            } catch { }
        }
    } catch {
        $r.Error = $_.Exception.Message
    } finally {
        if ($res) { try { $res.Close() } catch { } }
    }

    $sw.Stop()
    $r.TimeMs = [int]$sw.ElapsedMilliseconds

    [void]$script:RawLog.Add([pscustomobject]@{
            ts     = (Get-Date).ToString('HH:mm:ss')
            method = $Method
            url    = $Url
            status = $r.Status
            ms     = $r.TimeMs
            len    = $r.Length
            err    = $r.Error
        })
    Start-Sleep -Milliseconds $RateMs
    return [pscustomobject]$r
}

function Get-BodySlice {
    param([string]$Body, [int]$Max = 262144)
    if (-not $Body) { return '' }
    if ($Body.Length -le $Max) { return $Body }
    return $Body.Substring(0, $Max)
}

function Test-BodyMatch {
    param([string]$Body, [string[]]$Patterns)
    if (-not $Body) { return $null }
    foreach ($pt in $Patterns) {
        if ($Body -match $pt) { return $pt }
    }
    return $null
}

function Get-HeaderValue {
    param([hashtable]$Map, [string]$Name)
    foreach ($k in $Map.Keys) { if ($k -ieq $Name) { return [string]$Map[$k] } }
    return ''
}

function Test-ParamProbe {
    param([string]$Name, [string]$Payload)
    $u = "$script:Base/?$Name=" + [uri]::EscapeDataString($Payload)
    $resp = Invoke-Probe -Url $u
    $slice = Get-BodySlice $resp.Body
    return [pscustomobject]@{
        Url       = $u
        Status    = $resp.Status
        Length    = $resp.Length
        Body      = $slice
        Reflected = [bool]($slice -and $slice.Contains($Payload))
        Resp      = $resp
    }
}

Write-Host ""
Write-Host "== 站点安全自测 ==" -ForegroundColor Cyan
Write-Host "   目标    : $script:Base"
Write-Host "   报告目录: $OutDir"
Write-Host "   速率    : 1 请求 / $RateMs ms"
Write-Host "   模式    : $(if ($SkipActive) { '只读基线' } else { '基线 + 轻量主动探针' })"
Write-Host ""

# ==================================================== 0. 可达性与软 404 基线
Write-Host "[0] 可达性与软 404 基线" -ForegroundColor Cyan
$root = Invoke-Probe -Url "$script:Base/"
if ($root.Error -and $root.Status -eq 0) {
    Add-Finding -Severity High -Category '可达性' -Title '目标根路径不可达' `
        -Evidence ("{0} -> {1}" -f $script:Base, $root.Error) `
        -Fix '确认 URL / 端口 / 证书；自签证书场景本脚本已容忍。'
    Write-Host "  目标不可达，终止。" -ForegroundColor Red
    exit 2
}
$randPath = "/__selftest_" + ([guid]::NewGuid().ToString('N').Substring(0, 12))
$miss = Invoke-Probe -Url ($script:Base + $randPath)
$softLen = $miss.Length
$softStatus = $miss.Status
Write-Host ("  根: status={0} len={1}  |  软404: status={2} len={3}" -f `
        $root.Status, $root.Length, $softStatus, $softLen)
if ($softStatus -eq 200) {
    Add-Finding -Severity Info -Category '基线' -Title '随机路径返回 200（软 404）' `
        -Evidence ("{0} -> 200, len={1}" -f $randPath, $softLen) `
        -Fix '后续文件探测必须用"内容指纹 + 长度"比对，不能只看状态码。'
}

# ====================================================== 1. HTTP 基线 / 响应头
Write-Host "`n[1] HTTP 基线 / 安全头 / 方法" -ForegroundColor Cyan
$baseHeaders = $root.Headers
$requiredHeaders = @(
    @('Strict-Transport-Security', 'Medium', '缺少 HSTS：协议降级 / SSL-strip 风险'),
    @('Content-Security-Policy', 'Medium', '缺少 CSP：XSS 缓解能力下降'),
    @('X-Frame-Options', 'Low', '缺少 X-Frame-Options（若无 CSP frame-ancestors 则可被点击劫持）'),
    @('X-Content-Type-Options', 'Low', '缺少 nosniff：MIME 嗅探风险'),
    @('Referrer-Policy', 'Low', '缺少 Referrer-Policy：可能泄漏内部 URL / 令牌'),
    @('Permissions-Policy', 'Info', '缺少 Permissions-Policy：浏览器能力未收敛')
)
foreach ($h in $requiredHeaders) {
    if (-not (Get-HeaderValue -Map $baseHeaders -Name $h[0])) {
        Add-Finding -Severity $h[1] -Category '安全配置' -Title ("{0} 缺失" -f $h[0]) `
            -Evidence $h[2] -Fix ("在网关或应用中间件统一注入 {0}。" -f $h[0])
    }
}
foreach ($leak in @('Server', 'X-Powered-By', 'X-AspNet-Version', 'X-AspNetMvc-Version', 'X-Generator', 'X-Drupal-Cache')) {
    $v = Get-HeaderValue -Map $baseHeaders -Name $leak
    if ($v) {
        Add-Finding -Severity Low -Category '信息泄露' -Title ("响应头暴露 {0}" -f $leak) `
            -Evidence ("{0}: {1}" -f $leak, $v) -Fix '移除版本指纹头，或改为泛化值。'
    }
}

$opt = Invoke-Probe -Url "$script:Base/" -Method 'OPTIONS'
if ($opt.Status -in 200, 204) {
    $allow = Get-HeaderValue -Map $opt.Headers -Name 'Allow'
    if ($allow -match '(?i)PUT|DELETE|TRACE|CONNECT') {
        Add-Finding -Severity Medium -Category '安全配置' -Title 'OPTIONS 暴露高危方法' `
            -Evidence ("Allow: {0}" -f $allow) -Fix '关闭不需要的动词（PUT / DELETE / TRACE / CONNECT）。'
    }
}
$traceResp = Invoke-Probe -Url "$script:Base/" -Method 'TRACE'
if ($traceResp.Status -eq 200 -and (Get-BodySlice $traceResp.Body 4096) -match '(?i)TRACE / HTTP') {
    Add-Finding -Severity Low -Category '安全配置' -Title 'TRACE 方法启用（Cross-Site Tracing）' `
        -Evidence 'TRACE 回显了请求行' -Fix '禁用 TRACE（Apache: TraceEnable Off；IIS: 请求筛选）。'
}

# CORS
$corsOrigin = 'https://selftest.invalid'
$corsResp = Invoke-Probe -Url "$script:Base/" -ExtraHeaders @{ 'Origin' = $corsOrigin }
$acao = Get-HeaderValue -Map $corsResp.Headers -Name 'Access-Control-Allow-Origin'
$acac = Get-HeaderValue -Map $corsResp.Headers -Name 'Access-Control-Allow-Credentials'
if ($acao -eq $corsOrigin -and $acac -match '(?i)true') {
    Add-Finding -Severity High -Category 'CORS' -Title '任意 Origin 反射 + 允许携带凭证' `
        -Evidence ("ACAO={0}  ACAC={1}" -f $acao, $acac) `
        -Fix '改为 Origin 白名单校验，且不要与 credentials 同时放开。'
} elseif ($acao -eq '*') {
    Add-Finding -Severity Low -Category 'CORS' -Title 'Access-Control-Allow-Origin: *' `
        -Evidence '通配符放开（未携带凭证时风险有限）' -Fix '收敛为白名单。'
}

# Cookie 标志
foreach ($k in $baseHeaders.Keys) {
    if ($k -ieq 'Set-Cookie') {
        foreach ($c in ($baseHeaders[$k] -split ',\s*(?=[^;=]+=)')) {
            $cname = ($c -split '=')[0]
            if ($c -notmatch '(?i)HttpOnly') {
                Add-Finding -Severity Medium -Category '会话' -Title ("Cookie {0} 缺少 HttpOnly" -f $cname) -Evidence $c -Fix '为会话 Cookie 加 HttpOnly。'
            }
            if ($script:Base -like 'https://*' -and $c -notmatch '(?i)Secure') {
                Add-Finding -Severity Medium -Category '会话' -Title ("Cookie {0} 缺少 Secure" -f $cname) -Evidence $c -Fix 'https 站点为会话 Cookie 加 Secure。'
            }
            if ($c -notmatch '(?i)SameSite') {
                Add-Finding -Severity Low -Category '会话' -Title ("Cookie {0} 未声明 SameSite" -f $cname) -Evidence $c -Fix '设置 SameSite=Lax 或 Strict。'
            }
        }
    }
}

# ============================================================ 2. 注入类
$paramNames = @('q', 'id', 'search', 'file', 'page', 'path', 'name', 'url', 'next', 'redirect', 'lang', 'cmd', 'exec', 'ip', 'host', 'template', 'msg')

if (-not $SkipActive) {
    Write-Host "`n[2] SQL 注入（报错型 / 时间型）" -ForegroundColor Cyan
    $sqlErrPatterns = @(
        'SQL syntax.*MySQL', 'Warning.{0,5}mysqli?_', 'valid MySQL result',
        'PostgreSQL.{0,5}ERROR', 'pg_query\(\)', 'SQLite/JDBCDriver', 'SQLite\.Exception',
        'Microsoft OLE DB Provider for SQL Server', 'Unclosed quotation mark',
        'ODBC SQL Server Driver', 'System\.Data\.SQLite', 'ORA-0\d{4,5}',
        'quoted string not properly terminated', 'SQLSTATE\[', 'syntax error at or near'
    )
    foreach ($pn in $paramNames) {
        $sqliDone = $false
        foreach ($pl in @("'", '"', "\", "'||'", "')", "1'")) {
            $pr = Test-ParamProbe -Name $pn -Payload $pl
            $hit = Test-BodyMatch -Body $pr.Body -Patterns $sqlErrPatterns
            if ($hit) {
                Add-Finding -Severity Critical -Category 'SQLi' -Title ("参数 {0} 触发数据库报错" -f $pn) `
                    -Evidence ("payload={0} 指纹={1} url={2}" -f $pl, $hit, $pr.Url) `
                    -Fix '参数化查询 / 预编译语句；关闭详细错误回显。'
                $sqliDone = $true
                break
            }
        }
        if ($sqliDone) { continue }
        # 时间型：单发 5 秒延迟，命中即判盲注
        $tprobe = "$script:Base/?$pn=" + [uri]::EscapeDataString("1';WAITFOR DELAY '0:0:5'--")
        $t = [Diagnostics.Stopwatch]::StartNew()
        $tr = Invoke-Probe -Url $tprobe
        $t.Stop()
        if ($t.ElapsedMilliseconds -ge 4500 -and $tr.Status -in 200, 500) {
            Add-Finding -Severity High -Category 'SQLi' -Title ("参数 {0} 疑似时间型盲注" -f $pn) `
                -Evidence ("延迟 {0}ms url={1}" -f $t.ElapsedMilliseconds, $tprobe) `
                -Fix '参数化查询；对异常延迟做监控（WAITFOR / pg_sleep / SLEEP）。'
        }
    }

    Write-Host "`n[3] 反射型 XSS / SSTI 反射" -ForegroundColor Cyan
    $mark = 'selftest7x' + ([guid]::NewGuid().ToString('N').Substring(0, 6))
    $xssPayloads = @(
        ($mark + '<script>alert(1)</script>'),
        ($mark + '"><img src=x onerror=alert(1)>'),
        ($mark + "';alert(1);//")
    )
    foreach ($pn in @('q', 'search', 'name', 'lang', 'error', 'msg')) {
        foreach ($pl in $xssPayloads) {
            $pr = Test-ParamProbe -Name $pn -Payload $pl
            if ($pr.Reflected) {
                $encoded = ($pr.Body -match [regex]::Escape($mark + '&lt;script&gt;'))
                $sev = if ($encoded) { 'Low' } else { 'High' }
                $note = if ($encoded) { '（已 HTML 编码，仅提示）' } else { '（未编码 -> 反射型 XSS）' }
                Add-Finding -Severity $sev -Category 'XSS' `
                    -Title ("参数 {0} 原样反射{1}" -f $pn, $note) `
                    -Evidence ("payload={0} url={1}" -f $pl, $pr.Url) `
                    -Fix '按输出上下文编码（HTML / 属性 / JS / URL 分开处理）+ CSP。'
                break
            }
        }
    }
    foreach ($pn in @('name', 'q', 'template', 'msg')) {
        foreach ($pl in @('${7*7}', '{{7*7}}', '<%= 7*7 %>', '#{7*7}')) {
            $pr = Test-ParamProbe -Name $pn -Payload $pl
            if ($pr.Reflected -and $pr.Body -match '(^|\D)49(\D|$)') {
                Add-Finding -Severity Critical -Category 'SSTI' -Title ("参数 {0} 疑似模板注入" -f $pn) `
                    -Evidence ("payload={0} 反射且求值出 49 url={1}" -f $pl, $pr.Url) `
                    -Fix '不要把用户输入拼进模板；使用沙箱化模板引擎。'
            }
        }
    }

    Write-Host "`n[4] 命令注入（回显型）" -ForegroundColor Cyan
    $cmdiPatterns = @(
        'uid=\d+\(', 'gid=\d+\(', 'groups=\d+',
        'Volume Serial Number', 'Directory of [A-Za-z]:\\', 'drwxr-xr-x'
    )
    foreach ($pn in @('cmd', 'exec', 'ping', 'host', 'ip', 'file', 'path')) {
        $done = $false
        foreach ($pl in @(';id', '|id', '`$(id)', '%0aid', '&& id', ';whoami')) {
            $pr = Test-ParamProbe -Name $pn -Payload $pl
            $hit = Test-BodyMatch -Body $pr.Body -Patterns $cmdiPatterns
            if ($hit) {
                Add-Finding -Severity Critical -Category '命令注入' -Title ("参数 {0} 疑似命令执行" -f $pn) `
                    -Evidence ("payload={0} 指纹={1} url={2}" -f $pl, $hit, $pr.Url) `
                    -Fix '禁止拼接 shell；用参数化 API（execve 数组）+ 白名单校验。'
                $done = $true
                break
            }
        }
        if ($done) { break }
    }
}

# ======================================== 5. 文件类（重点：.cfg 与其备份）
Write-Host "`n[5] 路径遍历 / 配置文件与备份泄露" -ForegroundColor Cyan
function Test-FilePath {
    param(
        [string]$Path,
        [string[]]$Markers,
        [string]$Why,
        [ValidateSet('High', 'Medium', 'Low', 'Info')][string]$Severity = 'Medium'
    )
    $u = $script:Base + $Path
    $resp = Invoke-Probe -Url $u
    if ($resp.Status -in 200, 206 -and $resp.Length -gt 0) {
        $isSoft = ($resp.Status -eq $softStatus -and [math]::Abs($resp.Length - $softLen) -le 8)
        if (-not $isSoft) {
            $body = Get-BodySlice $resp.Body
            $hit = Test-BodyMatch -Body $body -Patterns $Markers
            if ($hit) {
                Add-Finding -Severity $Severity -Category '文件泄露' `
                    -Title ("可读取 {0}（{1}）" -f $Path, $Why) `
                    -Evidence ("status={0} len={1} 指纹={2} url={3}" -f $resp.Status, $resp.Length, $hit, $u) `
                    -Fix '把配置文件移出 Web 根；服务器层 deny *.cfg / *.ini / *.bak / .git。'
                return $true
            }
            Add-Finding -Severity 'Info' -Category '文件可达' `
                -Title ("{0} 返回 200 但未命中内容指纹（需人工确认）" -f $Path) `
                -Evidence ("status={0} len={1} 类型={2} url={3}" -f $resp.Status, $resp.Length, $resp.Type, $u) `
                -Fix '确认该路径是否本就应公开；否则一律收敛为 404。'
        }
    }
    return $false
}

$cfgMarkers = @('\[GENERAL\]', '\[FLTSIM', 'icao_type_designator', 'atc_model\s*=', '\[VERSION\]')
# 每项：路径 | 说明 | 级别 | 内容指纹（空 = 用 .cfg 指纹）
$fileTargets = @(
    @('/aircraft.cfg', '配置正文', 'High', $null),
    @('/aircraft.CFG', '大小写变体', 'Medium', $null),
    @('/aircraft.cfg.bak', '编辑备份', 'High', $null),
    @('/aircraft.cfgaig', 'AIG 工具生成的旁路配置', 'High', $null),
    @('/aircraft.cfg~', '编辑器波浪备份', 'High', $null),
    @('/aircraft.cfg.old', '历史版本', 'High', $null),
    @('/aircraft.cfg.orig', '原始副本', 'High', $null),
    @('/aircraft.cfg.txt', '改扩展名绕过', 'High', $null),
    @('/aircraft%2ecfg', 'URL 编码点', 'Medium', $null),
    @('/aircraft.cfg::$DATA', 'Windows NTFS 数据流', 'High', $null),
    @('/aircraft.cfg.', '尾点绕过（IIS / nginx 归一化差异）', 'Medium', $null),
    @('/aircraft.cfg%20', '尾空格绕过', 'Medium', $null),
    @('/.git/config', '.git 泄露', 'High', @('\[core\]', 'repositoryformatversion')),
    @('/.git/HEAD', '.git 头部', 'Medium', @('^ref:\s', '[0-9a-f]{40}')),
    @('/.svn/entries', '.svn 泄露', 'Medium', @('svn')),
    @('/.env', '环境变量文件', 'High', @('SECRET=', 'KEY=', 'PASSWORD=', 'TOKEN=', 'DB_PASS')),
    @('/web.config', 'IIS 配置', 'High', @('<configuration', 'connectionString')),
    @('/appsettings.json', '.NET 配置', 'High', @('ConnectionStrings', '"Logging"', 'AllowedHosts')),
    @('/config.php.bak', 'PHP 备份', 'High', @('<\?php')),
    @('/backup.zip', '备份包', 'High', @('PK')),
    @('/robots.txt', '路径线索', 'Info', @('(?i)disallow|sitemap|user-agent')),
    @('/sitemap.xml', '路径线索', 'Info', @('<urlset', 'sitemapindex'))
)
foreach ($t in $fileTargets) {
    $mk = if ($t[3]) { [string[]]$t[3] } else { [string[]]$cfgMarkers }
    [void](Test-FilePath -Path $t[0] -Markers $mk -Why $t[1] -Severity $t[2])
}

$travMarkers = @('root:.*:0:0:', 'daemon:.*:/usr/sbin', '\[fonts\]', '\[extensions\]', 'boot loader')
$travPayloads = @(
    '/../../../../etc/passwd',
    '/..%2f..%2f..%2f..%2fetc/passwd',
    '/%2e%2e/%2e%2e/%2e%2e/%2e%2e/etc/passwd',
    '/....//....//....//etc/passwd',
    '/..;/..;/..;/etc/passwd',
    '/..%252f..%252f..%252fetc/passwd',
    '/..\..\..\..\windows\win.ini',
    '/..%5c..%5c..%5cwindows%5cwin.ini',
    '/%2e%2e%5c%2e%2e%5cwindows/win.ini'
)
foreach ($tp in $travPayloads) {
    $resp = Invoke-Probe -Url ($script:Base + $tp)
    if ($resp.Status -in 200, 206 -and $resp.Length -gt 0) {
        $hit = Test-BodyMatch -Body (Get-BodySlice $resp.Body) -Patterns $travMarkers
        if ($hit) {
            Add-Finding -Severity Critical -Category '路径遍历' -Title '可读取系统文件（LFI / 路径穿越）' `
                -Evidence ("payload={0} 指纹={1} len={2}" -f $tp, $hit, $resp.Length) `
                -Fix '规范化路径后做前缀白名单；禁止 ..、绝对路径、NTFS ADS 与尾点/尾空格。'
        }
    }
}
if (-not $SkipActive) {
    foreach ($pn in @('file', 'path', 'page', 'doc', 'template', 'cfg', 'config')) {
        foreach ($tp in @('../../../../etc/passwd', '..\..\..\..\windows\win.ini')) {
            $u = "$script:Base/?$pn=" + [uri]::EscapeDataString($tp)
            $resp = Invoke-Probe -Url $u
            $hit = Test-BodyMatch -Body (Get-BodySlice $resp.Body) -Patterns $travMarkers
            if ($hit) {
                Add-Finding -Severity Critical -Category '路径遍历' -Title ("参数 {0} 可穿越读取文件" -f $pn) `
                    -Evidence ("指纹={0} url={1}" -f $hit, $u) -Fix '固定目录 + basename 白名单。'
                break
            }
        }
    }
}

# ================================== 6. 开放重定向 / SSRF / XXE
if (-not $SkipActive) {
    Write-Host "`n[6] 开放重定向 / SSRF / XXE" -ForegroundColor Cyan
    $evil = 'https://selftest.invalid/pwn'
    foreach ($pn in @('next', 'url', 'redirect', 'return', 'returnUrl', 'continue', 'dest', 'target', 'callback')) {
        $u = "$script:Base/?$pn=" + [uri]::EscapeDataString($evil)
        $resp = Invoke-Probe -Url $u
        $loc = Get-HeaderValue -Map $resp.Headers -Name 'Location'
        if ($resp.Status -in 301, 302, 303, 307, 308 -and $loc -match 'selftest\.invalid') {
            Add-Finding -Severity Medium -Category '开放重定向' -Title ("参数 {0} 可跳转到外部域" -f $pn) `
                -Evidence ("{0} -> {1} {2}" -f $u, $resp.Status, $loc) `
                -Fix '跳转目标用白名单或相对路径；禁止 //host 与外部绝对 URL。'
        }
        foreach ($iu in @('http://127.0.0.1:80/', 'http://169.254.169.254/latest/meta-data/', 'http://[::1]/')) {
            $su = "$script:Base/?$pn=" + [uri]::EscapeDataString($iu)
            $sr = Invoke-Probe -Url $su
            if ($sr.Status -eq 200 -and $sr.Length -gt 64) {
                $hit = Test-BodyMatch -Body (Get-BodySlice $sr.Body) `
                    -Patterns @('ami-id', 'instance-id', 'security-credentials', '(?i)nginx', '(?i)apache')
                if ($hit) {
                    Add-Finding -Severity High -Category 'SSRF' -Title ("参数 {0} 疑似可打内网 / 元数据" -f $pn) `
                        -Evidence ("url={0} 返回内网特征 len={1} 指纹={2}" -f $su, $sr.Length, $hit) `
                        -Fix '出站白名单 + 拒绝解析私网 / 链路本地地址；关闭不必要的协议。'
                }
            }
        }
    }
    $xxeBody = '<?xml version="1.0"?><!DOCTYPE r [<!ENTITY t SYSTEM "file:///etc/passwd">]><r>&t;</r>'
    foreach ($ep in @('/api', '/xml', '/soap', '/import')) {
        $resp = Invoke-Probe -Url ($script:Base + $ep) -Method 'POST' -Body $xxeBody -ContentType 'application/xml'
        if ($resp.Status -in 200, 400, 500) {
            $hit = Test-BodyMatch -Body (Get-BodySlice $resp.Body) -Patterns @('root:.*:0:0:')
            if ($hit) {
                Add-Finding -Severity Critical -Category 'XXE' -Title ("端点 {0} 存在 XXE" -f $ep) `
                    -Evidence ("外部实体被展开，指纹={0}" -f $hit) `
                    -Fix '禁用外部实体与 DTD（XML 解析器安全配置）。'
            }
        }
    }
}

# ============================================ 7. 认证面与速率限制
Write-Host "`n[7] 认证面与速率限制（观察）" -ForegroundColor Cyan
$loginPaths = @('/login', '/api/login', '/auth', '/signin', '/admin/login')
$loginPath = $null
$loginResp = $null
foreach ($lp in $loginPaths) {
    $resp = Invoke-Probe -Url ($script:Base + $lp)
    if ($resp.Status -in 200, 401, 405) { $loginPath = $lp; $loginResp = $resp; break }
}
if ($loginPath) {
    Add-Finding -Severity Info -Category '认证' -Title ("发现登录端点 {0}" -f $loginPath) `
        -Evidence ("status={0}" -f $loginResp.Status) `
        -Fix '确认是否具备：账号锁定、验证码、MFA、统一失败信息（防用户名枚举）。'
    $codes = @()
    for ($i = 1; $i -le 8; $i++) {
        $rr = Invoke-Probe -Url ($script:Base + $loginPath) -Method 'POST' `
            -Body ("username=selftest&password=wrong-" + $i)
        $codes += $rr.Status
    }
    if ($codes -notcontains 429) {
        Add-Finding -Severity Medium -Category '认证' -Title '登录端点未见速率限制（8 次失败无 429）' `
            -Evidence ("状态序列: {0}" -f ($codes -join ',')) `
            -Fix '失败计数 + 指数退避 + 429 / 锁定；按用户名与 IP 双向限速。'
    } else {
        Add-Finding -Severity Info -Category '认证' -Title '登录端点存在速率限制' `
            -Evidence ("状态序列: {0}" -f ($codes -join ',')) -Fix '-'
    }
} else {
    Add-Finding -Severity Info -Category '认证' -Title '未在常见路径发现登录端点' `
        -Evidence '按实际路由补充：/user/login、SPA 的 /api/auth/* 等' -Fix '-'
}

# ============================================================ 报告输出
Write-Host "`n[8] 生成报告" -ForegroundColor Cyan
$stamp = Get-Date -Format 'yyyy-MM-dd HH:mm:ss'
$order = @{ 'Critical' = 0; 'High' = 1; 'Medium' = 2; 'Low' = 3; 'Info' = 4 }
$sorted = $script:Findings | Sort-Object @{ Expression = { $order[$_.Severity] } }, Category

$md = New-Object System.Text.StringBuilder
[void]$md.AppendLine('# 站点安全自测报告')
[void]$md.AppendLine('')
[void]$md.AppendLine(('- 目标：`' + $script:Base + '`'))
[void]$md.AppendLine(('- 时间：' + $stamp))
[void]$md.AppendLine(('- 模式：' + $(if ($SkipActive) { '只读基线' } else { '基线 + 轻量主动探针' })))
[void]$md.AppendLine(('- 速率：1 请求 / ' + $RateMs + ' ms'))
[void]$md.AppendLine('')
[void]$md.AppendLine('| 级别 | 数量 |')
[void]$md.AppendLine('|---|---|')
foreach ($lv in @('Critical', 'High', 'Medium', 'Low', 'Info')) {
    $n = @($sorted | Where-Object { $_.Severity -eq $lv }).Count
    [void]$md.AppendLine(('| ' + $lv + ' | ' + $n + ' |'))
}
[void]$md.AppendLine('')
[void]$md.AppendLine('## 发现明细')
[void]$md.AppendLine('')
[void]$md.AppendLine('| # | 级别 | 类别 | 标题 | 证据 | 修复建议 |')
[void]$md.AppendLine('|---|---|---|---|---|---|')
$idx = 0
foreach ($f in $sorted) {
    $idx++
    $ev = ([string]$f.Evidence) -replace '\|', '\|'
    $fx = ([string]$f.Fix) -replace '\|', '\|'
    [void]$md.AppendLine(('| {0} | {1} | {2} | {3} | {4} | {5} |' -f $idx, $f.Severity, $f.Category, $f.Title, $ev, $fx))
}

$fence = [string]([char]96) * 3
[void]$md.AppendLine('')
[void]$md.AppendLine('## 请求流水（节选）')
[void]$md.AppendLine('')
[void]$md.AppendLine($fence)
$script:RawLog | Select-Object -First 400 | ForEach-Object {
    [void]$md.AppendLine(('{0} {1,-6} {2} -> {3} ({4}ms, {5}B)' -f $_.ts, $_.method, $_.url, $_.status, $_.ms, $_.len))
}
[void]$md.AppendLine($fence)

$mdPath = Join-Path $OutDir 'report.md'
[IO.File]::WriteAllText($mdPath, $md.ToString(), (New-Object Text.UTF8Encoding($false)))
$jsonPath = Join-Path $OutDir 'findings.json'
($script:Findings | ConvertTo-Json -Depth 6) | Set-Content -Path $jsonPath -Encoding UTF8
$logPath = Join-Path $OutDir 'requests.json'
($script:RawLog | ConvertTo-Json -Depth 4) | Set-Content -Path $logPath -Encoding UTF8

Write-Host ''
Write-Host '发现的级别分布：' -ForegroundColor Cyan
$sorted | Group-Object Severity | Sort-Object @{ Expression = { $order[$_.Name] } } | ForEach-Object {
    Write-Host ("  {0,-8} x{1}" -f $_.Name, $_.Count)
}
Write-Host ''
Write-Host '报告：' -ForegroundColor Green
Write-Host "  $mdPath"
Write-Host "  $jsonPath"
Write-Host "  $logPath"

$crit = @($script:Findings | Where-Object { $_.Severity -in 'Critical', 'High' }).Count
if ($crit -gt 0) { exit 1 }
exit 0