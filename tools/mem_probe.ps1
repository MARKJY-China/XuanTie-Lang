#requires -Version 5.1
<#
编译期内存采样工具(M1 观测门禁)
用法:
  pwsh -NoProfile -File tools/mem_probe.ps1 -Xtc build/xtc_s4.exe -Scenario min -MaxPrivateMB 256
  pwsh -NoProfile -File tools/mem_probe.ps1 -Xtc build/xtc_s4.exe -Scenario self -JsonPath temp/mem_self.json
场景:
  min  : 编译 `设 x = 1`(最小编译;验证无 2GB Arena 基线)
  self : 用当前 xtc 自编译 xuantie_compiler/玄铁.xt(自举单阶段峰值)
采样:
  每 25ms 轮询 xtc 进程 WorkingSet/Private 与已知编译子进程(clang/gcc/...),取峰值。
  口径与 docs/编译内存优化计划.md 一致:parent WS/Private 峰值 + 同阶段子进程 WS 峰值/叠加。
返回码:
  0 通过; 1 编译失败/未产出/超过 -MaxPrivateMB 或 -MaxWsMB。
#>
param(
    [Parameter(Mandatory = $true)][string]$Xtc,
    [ValidateSet('min', 'self')][string]$Scenario = 'min',
    [int]$MaxPrivateMB = 0,
    [int]$MaxWsMB = 0,
    [int]$SampleMs = 25,
    [string]$WorkDir = '',
    [string]$JsonPath = ''
)

$ErrorActionPreference = 'Stop'
$repo = Split-Path -Parent $PSScriptRoot
if ([string]::IsNullOrWhiteSpace($WorkDir)) {
    $WorkDir = $repo
} else {
    $WorkDir = (Resolve-Path -LiteralPath $WorkDir).Path
}
$xtcPath = if ([System.IO.Path]::IsPathRooted($Xtc)) { $Xtc } else { Join-Path $WorkDir $Xtc }
if (-not (Test-Path -LiteralPath $xtcPath)) {
    Write-Output "[mem_probe] FAIL: xtc 不存在: $xtcPath"
    exit 1
}
$xtcPath = (Resolve-Path -LiteralPath $xtcPath).Path

$tmp = Join-Path ([System.IO.Path]::GetTempPath()) ('xt_memprobe_' + [guid]::NewGuid().ToString('N').Substring(0, 8))
New-Item -ItemType Directory -Force -Path $tmp | Out-Null
try {
    if ($Scenario -eq 'min') {
        $src = Join-Path $tmp 'min.xt'
        [System.IO.File]::WriteAllText($src, "设 x = 1`n", (New-Object System.Text.UTF8Encoding($false)))
        $out = Join-Path $tmp 'min.exe'
    } else {
        $src = Join-Path $WorkDir 'xuantie_compiler\玄铁.xt'
        if (-not (Test-Path -LiteralPath $src)) { $src = Join-Path $repo 'xuantie_compiler\玄铁.xt' }
        if (-not (Test-Path -LiteralPath $src)) { throw "找不到自举源: $src" }
        $out = Join-Path $tmp 'xtc_self.exe'
    }

    $argLine = '铁 "' + $src + '" -sc "' + $out + '"'
    $psi = [System.Diagnostics.ProcessStartInfo]::new()
    $psi.FileName = $xtcPath
    $psi.Arguments = $argLine
    $psi.WorkingDirectory = $WorkDir
    $psi.UseShellExecute = $false
    $psi.RedirectStandardOutput = $true
    $psi.RedirectStandardError = $true
    $psi.CreateNoWindow = $true
    $t0 = Get-Date
    $p = [System.Diagnostics.Process]::Start($psi)
    $outTask = $p.StandardOutput.ReadToEndAsync()
    $errTask = $p.StandardError.ReadToEndAsync()

    $known = @('clang', 'gcc', 'cc1', 'cc1plus', 'ld', 'as', 'collect2', 'lto1', 'lto-wrapper', 'x86_64-w64-mingw32-gcc')
    $peakWS = 0L; $peakPM = 0L; $combined = 0L; $childPeak = 0L; $childName = ''
    while (-not $p.HasExited) {
        try {
            $p.Refresh()
            if ($p.WorkingSet64 -gt $peakWS) { $peakWS = $p.WorkingSet64 }
            if ($p.PrivateMemorySize64 -gt $peakPM) { $peakPM = $p.PrivateMemorySize64 }
        } catch {}
        try {
            $kids = Get-Process -Name $known -ErrorAction SilentlyContinue
            $sum = 0L
            foreach ($k in $kids) {
                $sum += $k.WorkingSet64
                if ($k.WorkingSet64 -gt $childPeak) { $childPeak = $k.WorkingSet64; $childName = $k.ProcessName }
            }
            if (($sum + $p.WorkingSet64) -gt $combined) { $combined = $sum + $p.WorkingSet64 }
        } catch {}
        Start-Sleep -Milliseconds $SampleMs
    }

    $stdout = $outTask.GetAwaiter().GetResult()
    $stderr = $errTask.GetAwaiter().GetResult()
    $p.WaitForExit()
    $elapsed = ((Get-Date) - $t0).TotalSeconds
    try {
        if ($p.PeakWorkingSet64 -gt $peakWS) { $peakWS = $p.PeakWorkingSet64 }
        if ($p.PeakPagedMemorySize64 -gt $peakPM) { $peakPM = $p.PeakPagedMemorySize64 }
    } catch {}
    $exitCode = $p.ExitCode
    $outExists = Test-Path -LiteralPath $out

    $pass = ($exitCode -eq 0) -and $outExists
    $failReasons = @()
    if ($exitCode -ne 0) { $failReasons += "编译退出码=$exitCode" }
    if (-not $outExists) { $failReasons += '未生成产物' }

    $wsMB = [math]::Round($peakWS / 1MB, 1)
    $pmMB = [math]::Round($peakPM / 1MB, 1)
    $combMB = [math]::Round($combined / 1MB, 1)
    $childMB = [math]::Round($childPeak / 1MB, 1)
    if ($MaxPrivateMB -gt 0 -and $pmMB -gt $MaxPrivateMB) {
        $pass = $false
        $failReasons += "Private ${pmMB}MB > 上限 ${MaxPrivateMB}MB"
    }
    if ($MaxWsMB -gt 0 -and $wsMB -gt $MaxWsMB) {
        $pass = $false
        $failReasons += "WS ${wsMB}MB > 上限 ${MaxWsMB}MB"
    }

    $result = [pscustomobject]@{
        scenario             = $Scenario
        exit                 = $exitCode
        compile_ok           = $outExists
        elapsed_sec          = [math]::Round($elapsed, 1)
        xtc_peak_ws_mb       = $wsMB
        xtc_peak_private_mb  = $pmMB
        combined_peak_ws_mb  = $combMB
        child_peak_ws_mb     = $childMB
        child_peak_name      = $childName
        max_private_mb       = $MaxPrivateMB
        max_ws_mb            = $MaxWsMB
        pass                 = $pass
        reason               = ($failReasons -join '; ')
    }

    "[mem_probe] scenario=$Scenario exit=$exitCode elapsed=$($result.elapsed_sec)s compile_ok=$outExists"
    "[mem_probe] xtc_peak_ws=${wsMB}MB xtc_peak_private=${pmMB}MB combined_peak_ws=${combMB}MB child_peak_ws=${childMB}MB($childName)"
    if ($pass) { '[mem_probe] PASS' } else { "[mem_probe] FAIL: $($result.reason)" }
    if ($stderr -and $stderr.Trim()) {
        $tail = (($stderr -split "`n" | Where-Object { $_.Trim() } | Select-Object -Last 3) -join ' | ')
        "[mem_probe] stderr_tail: $tail"
    }
    if ($JsonPath) {
        $jp = if ([System.IO.Path]::IsPathRooted($JsonPath)) { $JsonPath } else { Join-Path $WorkDir $JsonPath }
        New-Item -ItemType Directory -Force -Path (Split-Path -Parent $jp) | Out-Null
        [System.IO.File]::WriteAllText($jp, ($result | ConvertTo-Json -Depth 4), (New-Object System.Text.UTF8Encoding($false)))
    }
    if (-not $pass) { exit 1 } else { exit 0 }
} finally {
    Remove-Item -LiteralPath $tmp -Recurse -Force -ErrorAction SilentlyContinue
}
