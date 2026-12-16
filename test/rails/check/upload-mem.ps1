# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Peak memory of the server process for one raw upload through heavy/raw
# (finding 30). Windows only; run from any directory.
#   test\rails\check\upload-mem.ps1 -Server mod_rb|puma -Mb 100|1024 [-Installed]
# mod_rb: restarts conf\mod_rb-railstest.conf with -D LONG_TIMEOUT (peaks only
# rise, so each run needs a fresh child) and measures the httpd child; the
# fixture keeps running afterwards. -Installed loads the installed module.
# puma: starts Puma on 127.0.0.1:8102 (-t 3:3, as RubyThreads 3), measures the
# Puma process and stops it afterwards.
# The upload is random data in test\rails\tmp\fixtures\up<Mb>.bin, made on
# first use.
param([ValidateSet('mod_rb', 'puma')][string]$Server = 'mod_rb', [int]$Mb = 100, [switch]$Installed)
$ErrorActionPreference = 'Stop'
$rails = Split-Path (Split-Path $PSCommandPath)
$repo = Split-Path (Split-Path $rails)
$fixtures = Join-Path $rails 'tmp\fixtures'
$null = New-Item -ItemType Directory -Force $fixtures
$data = Join-Path $fixtures "up$Mb.bin"
if (-not (Test-Path $data) -or (Get-Item $data).Length -ne $Mb * 1MB) {
    # Random content in 1 MiB blocks, so no compression or dedup helps.
    $rng = [Security.Cryptography.RandomNumberGenerator]::Create(); $buf = [byte[]]::new(1MB)
    $fs = [IO.File]::Create($data); for ($i = 0; $i -lt $Mb; $i++) { $rng.GetBytes($buf); $fs.Write($buf, 0, $buf.Length) }; $fs.Close()
}
$sha = (Get-FileHash $data -Algorithm SHA256).Hash.ToLower()

function Wait-Up($url) {
    $t0 = Get-Date
    while (((Get-Date) - $t0).TotalSeconds -lt 60) {
        try { $null = Invoke-WebRequest $url -TimeoutSec 30; return } catch { Start-Sleep -Milliseconds 300 }
    }
    throw "not up: $url"
}
function Stop-Puma {
    Get-CimInstance Win32_Process -Filter "Name='ruby.exe'" | Where-Object CommandLine -match 'puma.*8102' | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}

$spool = Join-Path $repo 'build\spool'
if ($Server -eq 'mod_rb') {
    $pidFile = Join-Path $repo 'build\httpd-railstest.pid'
    if (Test-Path $pidFile) {
        $old = Get-Content $pidFile
        Get-CimInstance Win32_Process -Filter "ParentProcessId=$old" | ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
        Stop-Process -Id $old -Force -ErrorAction SilentlyContinue; Start-Sleep 1
    }
    $null = New-Item -ItemType Directory -Force $spool
    $httpdArgs = @('-C', "`"Define MODRB_SRC $($repo -replace '\\', '/')`"", '-D', 'LONG_TIMEOUT') + $(if ($Installed) { @('-D', 'INSTALLED') } else { @() }) + @('-f', (Join-Path $repo 'conf\mod_rb-railstest.conf'))
    $null = Start-Process C:\opt\httpd\current\bin\httpd.exe -ArgumentList $httpdArgs -WindowStyle Hidden -PassThru
    $base = 'http://127.0.0.1:8095/rbtest'
    Wait-Up "$base/"
    $parent = Get-Content $pidFile
    $target = (Get-CimInstance Win32_Process -Filter "ParentProcessId=$parent" | Where-Object Name -eq 'httpd.exe').ProcessId
} else {
    Stop-Puma
    $null = Start-Process ruby -ArgumentList '-S', 'bundle', 'exec', 'puma', '-b', 'tcp://127.0.0.1:8102', '-t', '3:3', 'config.ru' -WorkingDirectory $rails -WindowStyle Hidden -PassThru `
        -RedirectStandardOutput (Join-Path $rails 'tmp\puma-8102.out') -RedirectStandardError (Join-Path $rails 'tmp\puma-8102.err')
    $base = 'http://127.0.0.1:8102'
    Wait-Up "$base/"
    $target = (Get-CimInstance Win32_Process -Filter "Name='ruby.exe'" | Where-Object CommandLine -match 'puma') | Sort-Object CreationDate | Select-Object -Last 1 -ExpandProperty ProcessId
}
# Warm-up: the raw action once with a small body, so its code is loaded.
$null = curl.exe -s -X POST -H 'Content-Type: application/octet-stream' --data-binary 'x' "$base/heavy/raw"
$proc = Get-Process -Id $target
$proc.Refresh()
$before = [pscustomobject]@{ Private = $proc.PrivateMemorySize64; PeakPrivate = $proc.PeakPagedMemorySize64; PeakWS = $proc.PeakWorkingSet64 }
$t0 = Get-Date
$out = curl.exe -s -T $data -X POST -H 'Content-Type: application/octet-stream' "$base/heavy/raw"
$secs = ((Get-Date) - $t0).TotalSeconds
$proc.Refresh()
$j = $out | ConvertFrom-Json
# The spool file goes when the worker has closed the body and then rack.input,
# which can end a little after the response.
$left = ''
if ($Server -eq 'mod_rb') {
    $tw = Get-Date
    while (@(Get-ChildItem $spool).Count -and ((Get-Date) - $tw).TotalSeconds -lt 2) { Start-Sleep -Milliseconds 20 }
    $left = ', spool files left {0} ({1:N0} ms after the response)' -f @(Get-ChildItem $spool).Count, ((Get-Date) - $tw).TotalMilliseconds
}
'{0} {1} MiB: ok={2} in {3:N1}s | private before {4:N0} MiB, peak private {5:N0} -> {6:N0} MiB (+{7:N0}), peak working set {8:N0} -> {9:N0} MiB (+{10:N0}), private after {11:N0} MiB{12}' -f `
    $Server, $Mb, ($j.size -eq $Mb * 1MB -and $j.sha256 -eq $sha), $secs,
    ($before.Private / 1MB), ($before.PeakPrivate / 1MB), ($proc.PeakPagedMemorySize64 / 1MB), (($proc.PeakPagedMemorySize64 - $before.PeakPrivate) / 1MB),
    ($before.PeakWS / 1MB), ($proc.PeakWorkingSet64 / 1MB), (($proc.PeakWorkingSet64 - $before.PeakWS) / 1MB), ($proc.PrivateMemorySize64 / 1MB), $left
if ($Server -eq 'puma') { Stop-Puma }
