# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# mod_rb release check (v1 gate item 10): the gate before a tag, repeatable
# by anyone. Builds, checks the format, the Ruby C API boundary and the
# exports, runs the rows on the Windows fixture (also under Rack::Lint), the
# Windows crash rows and the Linux rows (WSL, event and prefork). The Linux run
# with a root parent needs sudo, so it prints that command; feed its output
# back with -RootResult.
#
#   pwsh -File test\release-check.ps1 [-Only s,...] [-Skip s,...] [-NoWsl] [-AllowDirty] [-Tag] [-Out DIR] [-Fns DIR] [-DotEnv SO,...] [-DotEnvLinux SO,...]
#   pwsh -File test\release-check.ps1 -RootResult C:\var\log\mod_rb-release\<run>\linux-root.txt
#
# Steps: preflight build wire host host-asan watch format boundary exports config
#        passenv vhostapp appprocess supervisor handoff applog abort rows-vhost rows-win
#        file-win lint-win crash-win handles-win linux-event linux-prefork (+ linux-root through
#        -RootResult)
# Results: C:\var\log\mod_rb-release\r<rev>-<yyyymmdd-HHmm>\ (each step's log,
# results.json, summary.md). Exit 0 all passed, 1 any FAIL, 2 only the root
# run missing. -Tag: the check for a release (src/version.h without a suffix,
# a clean single-revision working copy; the vault's "mod_rb release").
#
# Rules: reads and runs only; no install, no service, no svn update. Ports
# 8095 (Windows) and 8123 (WSL) only; never 80, 8100 or 8101. Takes the
# machine-wide timing lock (C:\var\lock\timing.lock) for each step, and keeps
# out of the daily run's window (12:20-12:45 up to 2026-12-14: the soak, then
# the 3 clean days).
[CmdletBinding()]
param(
    [string[]]$Only = @(),
    [string[]]$Skip = @(),
    [switch]$NoWsl,
    [switch]$AllowDirty,
    [switch]$Tag,
    [string]$Out,
    [string]$RootResult,
    # The folder holding vsdev.ps1 (the MSVC environment for the build step).
    [string]$Fns = $env:MODRB_FNS,
    # mod_dotenv builds for the passenv step and linux-root, one of each kind at most
    # (default: the one among httpd's modules, if any).
    [string[]]$DotEnv = @(),
    [string[]]$DotEnvLinux = @()
)
$ErrorActionPreference = 'Continue'
$PSNativeCommandUseErrorActionPreference = $false
# pwsh -File hands over a,b as one string.
$DotEnv = @($DotEnv -split ',' | Where-Object { $_ }); $DotEnvLinux = @($DotEnvLinux -split ',' | Where-Object { $_ })
$Root = (Resolve-Path "$PSScriptRoot\..").Path
$WslRoot = '/mnt/' + $Root.Substring(0, 1).ToLower() + ($Root.Substring(2) -replace '\\', '/')
$env:PATH = "C:\opt\ruby\current\bin;$env:PATH"
. "$Root\test\rails\check\fixture.ps1"

$AllSteps = @('preflight', 'build', 'wire', 'host', 'host-asan', 'watch', 'format', 'boundary', 'exports', 'config', 'passenv', 'vhostapp', 'appprocess', 'supervisor', 'handoff', 'applog', 'abort', 'rows-vhost', 'rows-win', 'file-win', 'lint-win', 'crash-win', 'handles-win', 'linux-event', 'linux-prefork')
# Rough durations (s), for the soak window.
$Est = @{ preflight = 10; build = 120; wire = 30; host = 600; 'host-asan' = 180; watch = 660; format = 10; boundary = 60; exports = 5; config = 15; passenv = 60; vhostapp = 60; appprocess = 90; supervisor = 840; handoff = 540; applog = 300; abort = 1200; 'rows-vhost' = 420; 'rows-win' = 240; 'file-win' = 90; 'lint-win' = 240
          'crash-win' = 240; 'handles-win' = 90; 'linux-event' = 600; 'linux-prefork' = 600 }
# The Lint-everything run's known failures: Lint's InputWrapper has no rewind
# (Rack 3 doesn't require it); Rails reads a chunked body whole to learn its
# length and rewinds only if it can, and two rows call rewind themselves.
$LintKnown = @(
    'raw body, chunked 5 MB', 'input 1 B (chunked)', 'input 114687 B (chunked)', 'input 114688 B (chunked)',
    'input 114689 B (chunked)', 'input 344064 B (chunked)', 'input rewind (memory)', 'input rewind (spooled)',
    'heavy: raw body, chunked 50 MB', 'heavy: upload slower than RubyTimeout')
$AbortRow = 'heavy: app output before an abort (RubyAppAbort restart)'

# The version in src/version.h ("0.13.0-dev"; suffix "-dev" or ""), and the
# build's stamp for a revision: "0.13.0-dev r72" or "0.13.0-dev revision unknown".
function Get-ModRbVersion {
    $v = @{}
    Get-Content "$Root\src\version.h" | ForEach-Object {
        if ($_ -match '^#define MODRB_VERSION_(MAJOR|MINOR|PATCH|SUFFIX)\s+"?([^"]*)"?') { $v[$Matches[1]] = $Matches[2].Trim() }
    }
    @{ version = "$($v.MAJOR).$($v.MINOR).$($v.PATCH)$($v.SUFFIX)"; suffix = $v.SUFFIX }
}
function Get-RevLabel([string]$Rev) { if ($Rev -match '^\d+(:\d+)?[MSP]*$') { "r$Rev" } else { 'revision unknown' } }

# --- results -----------------------------------------------------------------
$Results = [ordered]@{}
function Set-Result([string]$Step, [string]$Status, [string]$Detail, [double]$Secs = 0) {
    $Results[$Step] = [ordered]@{ status = $Status; detail = $Detail; secs = [Math]::Round($Secs) }
    "{0,-5} {1,-14} {2}" -f $Status, $Step, $Detail | Write-Host
}
function Save-Results {
    [ordered]@{ rev = $script:Rev; started = $script:Started; out = $Out; steps = $Results } |
        ConvertTo-Json -Depth 5 | Set-Content "$Out\results.json"
    $total = ($Results.Values | Measure-Object -Property secs -Sum).Sum
    $md = @("# mod_rb release check, r$($script:Rev)", '', "Started $($script:Started); steps total $([Math]::Round($total / 60, 1)) min.", '',
            '| step | result | time | detail |', '|---|---|---|---|')
    foreach ($k in $Results.Keys) {
        $r = $Results[$k]
        $md += "| $k | $($r.status) | $([TimeSpan]::FromSeconds($r.secs).ToString('mm\:ss')) | $($r.detail -replace '\|', '/') |"
    }
    $md | Set-Content "$Out\summary.md"
}
function Write-Table {
    Write-Host ''
    Write-Host ("{0,-14} {1,-7} {2,6}  {3}" -f 'step', 'result', 'time', 'detail')
    foreach ($k in $Results.Keys) {
        $r = $Results[$k]
        Write-Host ("{0,-14} {1,-7} {2,6}  {3}" -f $k, $r.status, [TimeSpan]::FromSeconds($r.secs).ToString('mm\:ss'), $r.detail)
    }
}
function Get-ExitCode {
    $s = @($Results.Values | ForEach-Object { $_.status })
    if ($s -contains 'FAIL') { 1 } elseif ($s -contains 'PENDING') { 2 } else { 0 }
}

# --- the root run's result (second invocation) -----------------------------------
function Test-RootResult([string]$File) {
    if (-not (Test-Path $File)) { return @('FAIL', "no file $File") }
    $t = Get-Content $File -Raw
    $rev = if ($t -match 'linux-root: revision (\S+), started') { $Matches[1] } else { '?' }
    $pass = ([regex]::Matches($t, '(?m)^PASS ')).Count
    $fail = ([regex]::Matches($t, '(?m)^FAIL ')).Count
    $fin = if ($t -match '===== linux-root: ([^\r\n]+)') { $Matches[1] } else { 'no final line (still running or stopped)' }
    $ok = $fin -eq 'all passed' -and $fail -eq 0 -and $rev -eq $script:Rev
    $d = "$pass PASS, $fail FAIL, '$fin', revision $rev"
    if ($rev -ne $script:Rev) { $d += " (this run: $($script:Rev))" }
    @($(if ($ok) { 'PASS' } else { 'FAIL' }), $d)
}

if ($RootResult) {
    $dir = if ($Out) { $Out } else { Split-Path (Resolve-Path $RootResult).Path }
    $j = Get-Content "$dir\results.json" -Raw | ConvertFrom-Json
    $Out = $dir; $script:Rev = $j.rev; $script:Started = $j.started
    foreach ($p in $j.steps.PSObject.Properties) { $Results[$p.Name] = [ordered]@{ status = $p.Value.status; detail = $p.Value.detail; secs = $p.Value.secs } }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $v = Test-RootResult $RootResult
    $t = Get-Content $RootResult -Raw
    $secs = 0
    if ($t -match 'started (\S+)' -and (Get-Item $RootResult).LastWriteTime) {
        $secs = ((Get-Item $RootResult).LastWriteTime - [DateTimeOffset]::Parse($Matches[1]).LocalDateTime).TotalSeconds
    }
    Set-Result 'linux-root' $v[0] $v[1] $secs
    Save-Results
    Write-Table
    exit (Get-ExitCode)
}

# --- guards ------------------------------------------------------------------
$SoakLastDay = [datetime]'2026-12-14'
function Wait-Soak([int]$Secs) {
    while ($true) {
        $t = Get-Date; $hit = $null
        for ($d = $t.Date; $d -le $t.AddSeconds($Secs).Date; $d = $d.AddDays(1)) {
            if ($d -gt $SoakLastDay) { continue }
            $ws = $d.AddHours(12).AddMinutes(20); $we = $d.AddHours(12).AddMinutes(45)
            if ($t -lt $we -and $t.AddSeconds($Secs) -gt $ws) { $hit = $we }
        }
        if (-not $hit) { return }
        Write-Host "soak window: waiting until $($hit.AddSeconds(5).ToString('HH:mm:ss'))"
        Start-Sleep -Seconds ([Math]::Max(1, ($hit.AddSeconds(5) - (Get-Date)).TotalSeconds))
    }
}

$LockFile = 'C:\var\lock\timing.lock'
$RunId = Get-Date -Format 'yyyyMMdd-HHmmss'
$LockLine = "session=mod_rb-release:$RunId pid=$PID platform=win"
function Enter-TimingLock {
    New-Item -ItemType Directory -Force (Split-Path $LockFile) | Out-Null
    $logged = $false
    while ($true) {
        try {
            $fs = [IO.File]::Open($LockFile, 'CreateNew', 'Write', 'None')
            $b = [Text.Encoding]::UTF8.GetBytes("$LockLine since=$(Get-Date -Format o)`n"); $fs.Write($b, 0, $b.Length); $fs.Close()
            return
        } catch {
            $h = (Get-Content $LockFile -Raw -ErrorAction SilentlyContinue)
            if (-not $h) { Start-Sleep -Milliseconds 200; continue }
            # A dead release check's own lock goes; any other is waited for.
            if ($h -match '^session=mod_rb-release:\S+ pid=(\d+) platform=win' -and -not (Get-Process -Id $Matches[1] -ErrorAction SilentlyContinue)) {
                Write-Host "timing lock: removing a dead release check's lock ($($h.Trim()))"
                Remove-Item $LockFile -Force -ErrorAction SilentlyContinue; continue
            }
            if (-not $logged) { Write-Host "timing lock held by $($h.Trim()); waiting"; $logged = $true }
            Start-Sleep 5
        }
    }
}
function Exit-TimingLock {
    $h = Get-Content $LockFile -Raw -ErrorAction SilentlyContinue
    if ($h -and $h.StartsWith("$LockLine ")) { Remove-Item $LockFile -Force -ErrorAction SilentlyContinue }
}

# --- helpers -----------------------------------------------------------------
function Invoke-Logged([string]$Step, [scriptblock]$Block) {
    $o = & $Block 2>&1 | ForEach-Object { "$_" }
    $o | Set-Content "$Out\$Step.log"
    $o
}
function Get-RowsSummary($lines) { @($lines | Select-String -Pattern '^\d+ pass, \d+ fail, \d+ info' | Select-Object -Last 1).Line }
# A row line is "KIND <name, padded> <status> ..."; a long name is followed
# by one space only, so lines are matched against known names by prefix.
function Get-RowLines($lines, [string]$Kind) { @($lines | Where-Object { $_ -like "$Kind *" }) }
function Test-RowIs([string]$Line, [string[]]$Names) {
    foreach ($n in $Names) { if ($Line.Substring(5).StartsWith("$n ")) { return $true } }
    $false
}
function Get-RowLabel([string]$Line) { ($Line.Substring(5) -split '\s{2,}|\s\d{3}\s')[0].Trim() }
# -Only REGEX: just those rows (rows.rb --only), without the no-root mount,
# the spool checks or the abort row alone.
function Invoke-Rows([string]$Step, [string[]]$Defines, [string]$Only) {
    Stop-Fixture
    $off = Get-FixtureLogSize
    if (-not (Start-Fixture -Defines $Defines)) { return @{ ok = $false; detail = 'the fixture did not start'; lines = @(); log = '' } }
    $lines = Invoke-Logged $Step {
        if ($Only) {
            ruby "$Root\test\rails\check\rows.rb" "$FxBase/rbtest" --heavy --error-log $FxLog --only $Only
        } else {
            ruby "$Root\test\rails\check\rows.rb" "$FxBase/rbtest" --heavy --spool "$Root\build\spool" --noroot "$FxBase/norootrb" --error-log $FxLog
        }
    }
    $alone = @()
    if (-not $Defines -and -not $Only) {
        $alone = ruby "$Root\test\rails\check\rows.rb" "$FxBase/rbtest" --heavy --error-log $FxLog --output-abort --only 'before an abort' 2>&1 | ForEach-Object { "$_" }
        $alone | Add-Content "$Out\$Step.log"
    }
    Stop-Fixture
    $log = Read-FixtureLog $off
    $log | Set-Content "$Out\$Step-error.log"
    @{ lines = $lines; alone = $alone; log = $log }
}

# --- steps -------------------------------------------------------------------
$Steps = [ordered]@{}

$Steps['preflight'] = {
    $bad = @()
    $st = @(svn status -q $Root 2>&1 | ForEach-Object { "$_" } | Where-Object { $_ -match '^\S' })
    $script:Rev = (svnversion $Root).Trim()
    $dirty = ''
    if ($st.Count -or $script:Rev -match '[:MSP]') {
        $dirty = "working copy not clean ($($script:Rev); $(($st | ForEach-Object { ($_ -split '\s+', 2)[1] }) -join ', '))"
        if (-not $AllowDirty) { $bad += $dirty }
    }
    $ver = Get-ModRbVersion
    $script:Version = $ver.version
    if ($Tag) {
        if ($ver.suffix) { $bad += "-Tag: src/version.h has the suffix '$($ver.suffix)' (a tag has none)" }
        if ($script:Rev -notmatch '^\d+$') { $bad += "-Tag: the working copy is r$($script:Rev), not one clean revision" }
        if ($AllowDirty) { $bad += '-Tag and -AllowDirty together' }
    }
    $cl = "$env:VCToolsVersion"
    if (-not $cl.StartsWith('14.44')) { $bad += "MSVC $cl, not 14.44" }
    if (Get-NetTCPConnection -LocalPort 8095 -State Listen -ErrorAction SilentlyContinue) { $bad += 'port 8095 in use' }
    if (-not $NoWsl) {
        $w = @(wsl.exe -d archlinux -- ss -ltnH 2>&1 | Where-Object { "$_" -match ':8123\s' })
        if ($w) { $bad += 'port 8123 in use in WSL' }
    }
    $d = "mod_rb $($script:Version)$(if ($Tag) { ' (tag check)' }), r$($script:Rev), MSVC $cl, ruby $((ruby -e 'print RUBY_VERSION').Trim()), httpd $(((& $FxHttpd -v) -match 'version' -replace '.*Apache/(\S+).*', '$1'))"
    if ($dirty -and $AllowDirty) { $d += "; ALLOWED: $dirty" }
    if ($bad) { @{ status = 'FAIL'; detail = ($bad -join '; ') } } else { @{ status = 'PASS'; detail = $d } }
}

$Steps['build'] = {
    $o = Invoke-Logged 'build' { cmake --build "$Root\build" }
    $warn = @($o | Select-String -Pattern '\bwarning\b|\berror\b|FAILED')
    $code = $LASTEXITCODE
    $h = (Get-FileHash "$Root\build\mod_rb.so").Hash.Substring(0, 16)
    # Item 12: the DLL's version resource must name this version and revision.
    $want = "$($script:Version) $(Get-RevLabel $script:Rev)"
    $pv = (Get-Item "$Root\build\mod_rb.so").VersionInfo.ProductVersion
    if ($code -or $warn.Count) { @{ status = 'FAIL'; detail = "exit $code, $($warn.Count) warning/error lines" } }
    elseif ($pv -ne $want) { @{ status = 'FAIL'; detail = "mod_rb.so says '$pv', want '$want'" } }
    else { @{ status = 'PASS'; detail = "mod_rb.so $h ($pv), no warnings" } }
}

# Per-vhost apps, finding 3: the wire codec's test program, the Windows build
# (made by the build step) and the Linux one (test/wire/linux-wire.sh).
$Steps['wire'] = {
    $exe = "$Root\build\modrb_wire_test.exe"
    $o = Invoke-Logged 'wire' {
        '== windows'
        if (Test-Path $exe) { & $exe; "exit $LASTEXITCODE" } else { "no $exe" }
        if (-not $NoWsl) {
            '== linux'
            wsl.exe -d archlinux -- bash "$WslRoot/test/wire/linux-wire.sh"
            "exit $LASTEXITCODE"
        }
    }
    $exits = @($o | Select-String '^exit (\d+)$' | ForEach-Object { [int]$_.Matches[0].Groups[1].Value })
    $sums = @($o | Select-String '^(PASS|FAIL): \d+ checks' | ForEach-Object { $_.Line })
    $want = if ($NoWsl) { 1 } else { 2 }
    $names = @('windows', 'linux')
    $d = (@(for ($i = 0; $i -lt $sums.Count; $i++) { "$($names[$i]) $($sums[$i])" }) -join '; ')
    if ($NoWsl) { $d += '; linux skipped (-NoWsl)' }
    if ($exits.Count -eq $want -and -not ($exits -ne 0) -and $sums.Count -eq $want -and -not ($sums -match '^FAIL')) { @{ status = 'PASS'; detail = $d } }
    else { @{ status = 'FAIL'; detail = "$d; exits $($exits -join ', ')$(if (Test-Path $exe) { '' } else { '; no modrb_wire_test.exe' })" } }
}

# Per-vhost apps, finding 4b: the app process's tests (test/host/rows.rb),
# without the load tests: the Windows build (made by the build step) and the
# Linux one (test/host/linux-host.sh).
function Get-HostResult($lines, [string[]]$Names) {
    $exits = @($lines | Select-String '^exit (-?\d+)$' | ForEach-Object { [int]$_.Matches[0].Groups[1].Value })
    $ends = @($lines | Select-String '^(ALL PASS|\d+ FAILED)$' | ForEach-Object { $_.Line })
    $fails = @($lines | Where-Object { $_ -match '^FAIL ' })
    $parts = @(); $n = 0; $i = -1
    foreach ($l in $lines) {
        if ($l -match '^== ') { $i++; $n = 0 }
        elseif ($l -match '^PASS ') { $n++ }
        elseif ($l -match '^exit ' -and $i -ge 0) { $parts += "$($Names[$i]) $n PASS" }
    }
    $d = $parts -join '; '
    if ($fails) { $d += "; $($fails.Count) FAIL: " + (($fails | Select-Object -First 3 | ForEach-Object { $_.Substring(5, [Math]::Min(70, $_.Length - 5)) }) -join '; ') }
    $ok = $exits.Count -eq $Names.Count -and -not ($exits -ne 0) -and $ends.Count -eq $Names.Count -and -not ($ends -ne 'ALL PASS') -and -not $fails
    if (-not $ok) { $d += "; exits $($exits -join ', '); ends '$($ends -join "', '")'" }
    @{ ok = $ok; detail = $d }
}
$Steps['host'] = {
    $exe = "$Root\build\modrb_host.exe"; $client = "$Root\build\modrb_host_test.exe"
    $names = @('windows'); if (-not $NoWsl) { $names += 'linux' }
    $o = Invoke-Logged 'host' {
        '== windows'
        if ((Test-Path $exe) -and (Test-Path $client)) {
            # The APR DLLs are httpd's.
            $path = $env:PATH; $env:PATH = "$(Split-Path $FxHttpd);$path"
            try { ruby "$Root\test\host\rows.rb" $exe $client "$Root\test\host\app.rb"; "exit $LASTEXITCODE" } finally { $env:PATH = $path }
        } else { "no $exe or $client" }
        if (-not $NoWsl) {
            '== linux'
            wsl.exe -d archlinux -- bash "$WslRoot/test/host/linux-host.sh"
            "exit $LASTEXITCODE"
        }
    }
    $r = Get-HostResult $o $names
    if ($NoWsl) { $r.detail += '; linux skipped (-NoWsl)' }
    @{ status = $(if ($r.ok) { 'PASS' } else { 'FAIL' }); detail = $r.detail }
}

# The same tests on Linux with AddressSanitizer (linux-host.sh --asan), without
# slow-client, a 150 s pause. The script's last line says whether ASan reported.
$Steps['host-asan'] = {
    $o = Invoke-Logged 'host-asan' {
        '== linux'
        wsl.exe -d archlinux -- bash "$WslRoot/test/host/linux-host.sh" --asan
        "exit $LASTEXITCODE"
    }
    $r = Get-HostResult $o @('linux')
    $a = @($o | Where-Object { $_ -match '^asan: ' }) | Select-Object -Last 1
    if (-not $a) { $a = 'asan: no result line' }
    @{ status = $(if ($r.ok -and $a -eq 'asan: no reports') { 'PASS' } else { 'FAIL' }); detail = "$($r.detail); $a" }
}

# Per-vhost apps, finding 6: modrb_watch's tests (test/watch/rows.rb): the
# Windows build (made by the build step), the Linux one, and that again with
# AddressSanitizer.
$Steps['watch'] = {
    $programs = @('modrb_watch', 'modrb_watch_test', 'modrb_host', 'modrb_host_test' | ForEach-Object { "$Root\build\$_.exe" })
    $names = @('windows'); if (-not $NoWsl) { $names += 'linux', 'asan' }
    $o = Invoke-Logged 'watch' {
        '== windows'
        if (@($programs | Where-Object { -not (Test-Path $_) })) { "not built: $($programs -join ', ')" }
        else {
            # The APR DLLs are httpd's.
            $path = $env:PATH; $env:PATH = "$(Split-Path $FxHttpd);$path"
            try { ruby "$Root\test\watch\rows.rb" @programs; "exit $LASTEXITCODE" } finally { $env:PATH = $path }
        }
        if (-not $NoWsl) {
            '== linux'
            wsl.exe -d archlinux -- bash "$WslRoot/test/watch/linux-watch.sh"
            "exit $LASTEXITCODE"
            '== asan'
            wsl.exe -d archlinux -- bash "$WslRoot/test/watch/linux-watch.sh" --asan
            "exit $LASTEXITCODE"
        }
    }
    $r = Get-HostResult $o $names
    $m = @($o | Where-Object { $_ -match '^PASS idle: memory : ' } | ForEach-Object { $_ -replace '^.* : ' })
    if ($NoWsl) { return @{ status = $(if ($r.ok) { 'PASS' } else { 'FAIL' }); detail = "$($r.detail); linux skipped (-NoWsl); one idle: $m" } }
    $a = @($o | Where-Object { $_ -match '^asan: ' }) | Select-Object -Last 1
    if (-not $a) { $a = 'asan: no result line' }
    @{ status = $(if ($r.ok -and $a -eq 'asan: no reports') { 'PASS' } else { 'FAIL' }); detail = "$($r.detail); $a; one idle: windows $($m[0]); linux $($m[1])" }
}

$Steps['format'] = {
    $cf = "$env:VCINSTALLDIR\Tools\Llvm\x64\bin\clang-format.exe"
    if (-not (Test-Path $cf)) { return @{ status = 'FAIL'; detail = "no $cf" } }
    $files = Get-ChildItem "$Root\src\*.c", "$Root\src\*.h", "$Root\test\host\*.c", "$Root\test\config\*.c"
    $o = Invoke-Logged 'format' { foreach ($f in $files) { & $cf --dry-run $f.FullName } }
    $w = @($o | Select-String -Pattern 'warning:')
    $bad = @($w | ForEach-Object { ($_.Line -split ':')[1] } | Sort-Object -Unique)
    if ($w.Count) { @{ status = 'FAIL'; detail = "$($w.Count) clang-format warnings in $($bad -join ', ')" } }
    else { @{ status = 'PASS'; detail = "$($files.Count) files clean ($((& $cf --version) -replace '.*version ', 'clang-format '))" } }
}

$Steps['boundary'] = {
    # The flags of mod_rb.c's compile command, without the output and -c parts.
    $cmd = ((Get-Content "$Root\build\compile_commands.json" -Raw | ConvertFrom-Json) | Where-Object { $_.file -match '\\src\\mod_rb\.c$' }).command
    $f = @($cmd -split '\s+' | Select-Object -Skip 1 | Where-Object { $_ -and $_ -notmatch '^(/Fo|/Fd|/FS$|-c$|/Zi$)' -and $_ -notmatch '\.c$' })
    $tmp = Join-Path $env:TEMP "mod_rb-release-$RunId"; New-Item -ItemType Directory -Force $tmp | Out-Null
    $found = @()
    $o = Invoke-Logged 'boundary' {
        foreach ($s in 'mod_rb', 'app_abort', 'output', 'req_view', 'host_httpd', 'app_proc', 'app_conn', 'app_sup', 'app_sup_win') {
            "== $s"
            $inc = @(cl @f /showIncludes /Zs "$Root\src\$s.c" 2>&1 | Select-String 'including file:.*ruby')
            $inc | ForEach-Object { "ruby header: $($_.Line)" }
            cl @f /P "/Fi$tmp\$s.i" "$Root\src\$s.c" 2>&1 | Out-Null
            # An empty result must not pass: the file must exist and hold httpd's API.
            if (-not (Test-Path "$tmp\$s.i") -or -not (Select-String -Path "$tmp\$s.i" -Pattern 'ap_log_error' -Quiet)) {
                "ruby name: (preprocessing $s.c failed; nothing checked)"; continue
            }
            $names = (Get-Content "$tmp\$s.i" -Raw) -replace '"(?:[^"\\]|\\.)*"', '""' |
                Select-String -CaseSensitive -AllMatches '\b(rb_(?!module\b)\w+|RUBY_\w+|ruby_\w+|VALUE|Qnil|Qtrue|Qfalse|RSTRING_\w+|RB_\w+)\b' |
                ForEach-Object { $_.Matches.Value } | Sort-Object -Unique
            $names | ForEach-Object { "ruby name: $_" }
        }
        # Per-vhost apps, finding 3: wire.c is plain C (it builds into the app
        # process too), so no Ruby name and no httpd or APR name either.
        '== wire'
        cl @f /P "/Fi$tmp\wire.i" "$Root\src\wire.c" 2>&1 | Out-Null
        if (-not (Test-Path "$tmp\wire.i") -or -not (Select-String -Path "$tmp\wire.i" -Pattern 'modrb_wire_order_step' -Quiet)) {
            'wire name: (preprocessing wire.c failed; nothing checked)'
        } else {
            (Get-Content "$tmp\wire.i" -Raw) -replace '"(?:[^"\\]|\\.)*"', '""' |
                Select-String -CaseSensitive -AllMatches '\b(rb_\w+|RUBY_\w+|ruby_\w+|VALUE|Qnil|RSTRING_\w+|RB_\w+|ap_\w+|AP_\w+|apr_\w+|APR_\w+|request_rec|server_rec)\b' |
                ForEach-Object { $_.Matches.Value } | Sort-Object -Unique | ForEach-Object { "wire name: $_" }
        }
        # Only rb_vm.c and rb_rack.c include rb_internal.h.
        Get-ChildItem "$Root\src\*.c", "$Root\src\*.h" | Where-Object { $_.Name -notin 'rb_vm.c', 'rb_rack.c' } |
            Select-String -Pattern '#\s*include\s+"rb_internal\.h"' | ForEach-Object { "rb_internal.h included by $($_.Filename)" }
        # The core (rb_vm.c, rb_rack.c, req_queue.c) builds into the app process
        # too: no httpd header (per-vhost apps F4s; APR's, in the same directory,
        # are allowed), no httpd name after preprocessing, and its objects
        # import no ap_ symbol (finding 2b, 4a) and no longer rb_module (F4s).
        # req_queue.c has no Ruby header or name either.
        $httpdInc = @($f | Where-Object { $_ -match '^[-/]I.*httpd' } | ForEach-Object { [regex]::Escape(($_ -replace '^[-/]I', '').TrimEnd('\', '/')) })
        if (-not $httpdInc) { 'httpd header: (no httpd include directory in the compile command; nothing checked)' }
        foreach ($s in 'rb_vm', 'rb_rack', 'req_queue') {
            "== $s (core)"
            $inc = @(cl @f /showIncludes /Zs "$Root\src\$s.c" 2>&1 | Select-String 'including file:\s*(.*)$' | ForEach-Object { $_.Matches[0].Groups[1].Value.Trim() })
            # An empty result must not pass: the file must reach the core's header.
            if (-not ($inc -match 'modrb_core\.h$')) { "httpd header: (reading $s.c's includes failed; nothing checked)" }
            foreach ($d in $httpdInc) {
                $inc | Where-Object { $_ -match "^$d\\" -and (Split-Path $_ -Leaf) -notmatch '^(apr|apu)' } | ForEach-Object { "httpd header in ${s}.c: $_" }
            }
            if ($s -eq 'req_queue') { $inc | Where-Object { $_ -match 'ruby' } | ForEach-Object { "ruby header: $_" } }
            cl @f /P "/Fi$tmp\$s.i" "$Root\src\$s.c" 2>&1 | Out-Null
            if (-not (Test-Path "$tmp\$s.i") -or -not (Select-String -Path "$tmp\$s.i" -Pattern 'modrb_vm_drain' -Quiet)) {
                "httpd name: (preprocessing $s.c failed; nothing checked)"
            } else {
                $text = (Get-Content "$tmp\$s.i" -Raw) -replace '"(?:[^"\\]|\\.)*"', '""'
                $text | Select-String -CaseSensitive -AllMatches '\b(ap_\w+|AP_\w+|APLOG_\w+|HTTP_\w+|MAX_STRING_LEN|server_rec|request_rec|conn_rec|rb_module)\b' |
                    ForEach-Object { $_.Matches.Value } | Sort-Object -Unique | ForEach-Object { "httpd name in ${s}.c: $_" }
                if ($s -eq 'req_queue') {
                    $text | Select-String -CaseSensitive -AllMatches '\b(rb_\w+|RUBY_\w+|ruby_\w+|VALUE|Qnil|Qtrue|Qfalse|RSTRING_\w+|RB_\w+)\b' |
                        ForEach-Object { $_.Matches.Value } | Sort-Object -Unique | ForEach-Object { "ruby name: $_" }
                }
            }
            $obj = "$Root\build\CMakeFiles\mod_rb.dir\src\$s.c.obj"
            $undef = @(if (Test-Path $obj) { dumpbin /nologo /symbols $obj | Select-String 'UNDEF\s.*External\s+\|\s+(?:__imp_)?(\w+)' |
                    ForEach-Object { $_.Matches[0].Groups[1].Value } })
            # An empty result must not pass: the object must import APR.
            if (-not ($undef -match '^apr_')) { "httpd symbol: (reading $s.c.obj failed; nothing checked)"; continue }
            $undef | Where-Object { $_ -match '^(ap_|rb_module$)' } | Sort-Object -Unique | ForEach-Object { "httpd symbol in ${s}.c: $_" }
        }
        # Per-vhost apps, finding 4b: the app process's own files are plain C
        # with APR: no Ruby and no httpd, by header, name or symbol. wire_sock.c
        # has no APR either (it builds into the test client too).
        $hostFiles = [ordered]@{ host_main = 'modrb_host_stop'; host_conn = 'modrb_wire_order_step'; host_proc = 'modrb_host_stop'
                                 host_view = 'modrb_wire_log_enc'; host_input = 'host_input_read'; wire_sock = 'host_sock_read' }
        foreach ($s in $hostFiles.Keys) {
            "== $s (app process)"
            $inc = @(cl @f /showIncludes /Zs "$Root\src\$s.c" 2>&1 | Select-String 'including file:\s*(.*)$' | ForEach-Object { $_.Matches[0].Groups[1].Value.Trim() })
            # An empty result must not pass: the file must reach its own header.
            if (-not ($inc -match '\\(host|wire_sock)\.h$')) { "host header: (reading $s.c's includes failed; nothing checked)" }
            foreach ($d in $httpdInc) {
                $inc | Where-Object { $_ -match "^$d\\" -and ($s -eq 'wire_sock' -or (Split-Path $_ -Leaf) -notmatch '^(apr|apu)') } |
                    ForEach-Object { "host header in ${s}.c: $_" }
            }
            $inc | Where-Object { $_ -match '\\ruby|\\rb_internal\.h$' } | ForEach-Object { "host header in ${s}.c: $_" }
            cl @f /P "/Fi$tmp\$s.i" "$Root\src\$s.c" 2>&1 | Out-Null
            if (-not (Test-Path "$tmp\$s.i") -or -not (Select-String -Path "$tmp\$s.i" -Pattern $hostFiles[$s] -Quiet)) {
                "host name: (preprocessing $s.c failed; nothing checked)"
            } else {
                $re = 'rb_\w+|RUBY_\w+|ruby_\w+|VALUE|Qnil|Qtrue|Qfalse|RSTRING_\w+|RB_\w+|ap_\w+|AP_\w+|APLOG_\w+|HTTP_\w+|MAX_STRING_LEN|server_rec|request_rec|conn_rec'
                if ($s -eq 'wire_sock') { $re += '|apr_\w+|APR_\w+' }
                (Get-Content "$tmp\$s.i" -Raw) -replace '"(?:[^"\\]|\\.)*"', '""' | Select-String -CaseSensitive -AllMatches "\b($re)\b" |
                    ForEach-Object { $_.Matches.Value } | Sort-Object -Unique | ForEach-Object { "host name in ${s}.c: $_" }
            }
            $obj = "$Root\build\CMakeFiles\modrb_host.dir\src\$s.c.obj"
            $undef = @(if (Test-Path $obj) { dumpbin /nologo /symbols $obj | Select-String 'UNDEF\s.*External\s+\|\s+(?:__imp_)?(\w+)' |
                    ForEach-Object { $_.Matches[0].Groups[1].Value } })
            if (-not $undef) { "host symbol: (reading $s.c.obj failed; nothing checked)"; continue }
            $undef | Where-Object { $_ -match '^(ap_|rb_|ruby_)' -or ($s -eq 'wire_sock' -and $_ -match '^(apr|apu)_') } | Sort-Object -Unique |
                ForEach-Object { "host symbol in ${s}.c: $_" }
        }
        # modrb_watch: nothing of Ruby, httpd or APR, and only Windows' and the C
        # runtime's DLLs. On Linux its own script reads it.
        '== modrb_watch.exe'
        foreach ($s in 'watch', 'watch_out', 'watch_win') {
            $inc = @(cl /nologo /showIncludes /Zs "$Root\src\$s.c" 2>&1 | Select-String 'including file:\s*(.*)$' | ForEach-Object { $_.Matches[0].Groups[1].Value.Trim() })
            if (-not ($inc -match '\\src\\watch_os\.h$')) { "watch header: (reading $s.c's includes failed; nothing checked)" }
            $inc | Where-Object { $_ -match 'ruby|httpd|\\ap[ru]?_|\\apr|\\(modrb_core|host|mod_rb|rb_internal)\.h$' } | ForEach-Object { "watch header in ${s}.c: $_" }
        }
        $dlls = @(dumpbin /nologo /dependents "$Root\build\modrb_watch.exe" | Select-String '^\s+(\S+\.dll)\s*$' | ForEach-Object { $_.Matches[0].Groups[1].Value })
        if (-not ($dlls -match '^KERNEL32')) { 'watch library: (reading modrb_watch.exe failed; nothing checked)' }
        $dlls | Where-Object { $_ -notmatch '^(KERNEL32|WS2_32|VCRUNTIME\d+|api-ms-win-crt-[a-z]+-l\d-\d-\d)\.dll$' } | ForEach-Object { "watch library: $_" }
        if (-not $NoWsl) {
            '== modrb_watch'
            $b = @(wsl.exe -d archlinux -- bash "$WslRoot/test/watch/linux-watch.sh" --boundary)
            $b
            if (-not ($b -match '^PASS boundary: modrb_watch')) { 'watch: (its boundary check did not pass)' }
        }
        # The supervisor's Linux part (its Windows one is in the list above).
        if (-not $NoWsl) {
            '== app_sup'
            $b = @(wsl.exe -d archlinux -- bash "$WslRoot/test/supervisor/linux-supervisor.sh" --boundary)
            $b
            if (-not ($b -match '^PASS boundary: app_sup')) { 'supervisor: (its boundary check did not pass)' }
        }
        '== modrb_host.exe'
        $dlls = @(dumpbin /nologo /dependents "$Root\build\modrb_host.exe" | Select-String '^\s+(\S+\.dll)\s*$' | ForEach-Object { $_.Matches[0].Groups[1].Value })
        if (-not ($dlls -match '^libapr')) { 'host symbol: (reading modrb_host.exe failed; nothing checked)' }
        $dlls | Where-Object { $_ -match '^libhttpd' } | ForEach-Object { "host symbol: modrb_host.exe needs $_" }
    }
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
    $found = @($o | Where-Object { $_ -match '^(ruby header|ruby name|rb_internal\.h included|httpd symbol|httpd header|httpd name|wire name|host header|host name|host symbol|watch|supervisor)' })
    if ($found) { @{ status = 'FAIL'; detail = "$($found.Count) findings: $(($found | Select-Object -First 3) -join '; ')" } }
    else { @{ status = 'PASS'; detail = 'no Ruby header or name in mod_rb, req_queue, app_abort, output, req_view, host_httpd, app_proc, app_conn, app_sup (Windows and Linux); rb_internal.h only in rb_vm.c, rb_rack.c; no httpd header, name or symbol (rb_module included) in rb_vm.c, rb_rack.c, req_queue.c; wire.c plain C (no Ruby, httpd or APR name); no Ruby or httpd header, name or symbol in host_main, host_conn, host_proc, host_view, host_input, wire_sock (wire_sock no APR either); modrb_host.exe does not need libhttpd; modrb_watch no Ruby, httpd or APR, system and C runtime libraries only' } }
}

$Steps['exports'] = {
    $o = Invoke-Logged 'exports' { dumpbin /nologo /exports "$Root\build\mod_rb.so" }
    $names = @($o | Select-String -Pattern '^\s+\d+\s+[0-9A-F]+\s+[0-9A-F]+\s+(\S+)' | ForEach-Object { $_.Matches[0].Groups[1].Value })
    if ($names.Count -eq 1 -and $names[0] -eq 'rb_module') { @{ status = 'PASS'; detail = 'rb_module only' } }
    else { @{ status = 'FAIL'; detail = "exports: $($names -join ', ')" } }
}

# Findings 45 and 48: httpd -t on generated configs, then one started
# instance. httpd expands ${...} before mod_rb sees a line, so a RubyPassEnv
# source or a RubyEnv/RubyPassEnv name written as ${...} arrives as the
# value. It must be refused (or, a name that looks like a variable name,
# set) without the value in httpd's output or log; an undefined source must
# fail; the correct form must pass. The values are random fakes from Defines.
$Steps['config'] = {
    $tmp = Join-Path $env:TEMP "mod_rb-config-$RunId"; New-Item -ItemType Directory -Force $tmp | Out-Null
    $fake = 'modrbfake' + (-join (1..16 | ForEach-Object { '{0:x}' -f (Get-Random -Maximum 16) }))
    $fwd = { param($p) $p -replace '\\', '/' }
    $head = { param($elog) @("ServerRoot `"$(& $fwd (Split-Path (Split-Path $FxHttpd)))`"", 'ServerName localhost',
        'Listen 127.0.0.1:8095', "ErrorLog `"$(& $fwd $elog)`"", "LoadModule rb_module `"$(& $fwd "$Root\build\mod_rb.so")`"",
        "Define MODRB_FAKE_SRC $fake", "Define MODRB_FAKE_ODD $fake-x") }
    # [the line, passes?, what it is]; MODRB_FAKE_ODD's value isn't a variable name
    $cases = @(
        @('RubyPassEnv MODRB_X ${MODRB_FAKE_SRC}', $false, 'source as ${...}'),
        @('RubyPassEnv MODRB_X x${MODRB_FAKE_SRC}x', $false, 'source as text around ${...}'),
        @('RubyPassEnv ${MODRB_FAKE_SRC}', $false, 'one argument as ${...}'),
        @('RubyPassEnv MODRB_X MODRB_NO_SUCH_SRC', $false, 'an undefined source'),
        @('RubyPassEnv ${MODRB_FAKE_ODD} MODRB_FAKE_SRC', $false, 'RubyPassEnv name as ${...}'),
        @('RubyEnv ${MODRB_FAKE_ODD} v', $false, 'RubyEnv name as ${...}'),
        @('RubyPassEnv MODRB_X MODRB_FAKE_SRC', $true, 'the correct form'))
    $o = Invoke-Logged 'config' {
        $i = 0
        foreach ($c in $cases) {
            $i++
            $conf = "$tmp\case$i.conf"; $elog = "$tmp\case$i.log"
            @(& $head $elog) + $c[0] | Set-Content $conf
            $out = @(& $FxHttpd -f $conf -t 2>&1 | ForEach-Object { "$_" })
            $code = $LASTEXITCODE
            $all = ($out + @(if (Test-Path $elog) { Get-Content $elog })) -join "`n"
            "== case $i ($($c[2])): exit $code"
            $out
            if ($all.Contains($fake)) { $script:cfgBad += "case $i ($($c[2])) printed the value" }
            if ($c[1] -and ($code -ne 0 -or $all -notmatch 'Syntax OK')) { $script:cfgBad += "case $i ($($c[2])) did not pass" }
            if (-not $c[1] -and ($code -eq 0 -or $all -notmatch 'Ruby(Pass)?Env\b.*:')) { $script:cfgBad += "case $i ($($c[2])) was not refused" }
        }
        # Finding 48: a name written as ${...} whose value looks like a
        # variable name is set; the child's startup notice must not name it.
        $conf = "$tmp\start.conf"; $elog = "$tmp\start.log"
        @(& $head $elog) + @("PidFile `"$(& $fwd "$tmp\start.pid")`"", "RubyApp `"$(& $fwd "$Root\conf\app.rb")`"",
            'RubyThreads 1', 'RubyPassEnv ${MODRB_FAKE_SRC} MODRB_FAKE_SRC') | Set-Content $conf
        Start-Process $FxHttpd -ArgumentList '-f', $conf -WindowStyle Hidden | Out-Null
        $limit = (Get-Date).AddSeconds(60); $log = ''
        while ((Get-Date) -lt $limit) {
            $log = if (Test-Path $elog) { (Read-Shared $elog) } else { '' }
            if ($log -match 'worker thread|rb:error|AH00\d{3}.*(error|crit)') { break }
            Start-Sleep -Milliseconds 300
        }
        Get-CimInstance Win32_Process -Filter "Name='httpd.exe'" | Where-Object { $_.CommandLine -match [regex]::Escape($conf) } |
            ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
        Start-Sleep 1
        if (Test-Path $elog) { $log = Read-Shared $elog }
        "== start (name as `${...}, a variable-like value)"
        @($log -split "`n" | Where-Object { $_ -match 'environment set|rb:error' }) | ForEach-Object { $_.Replace($fake, '<VALUE>').Trim() }
        if ($log.Contains($fake)) { $script:cfgBad += 'start: the value is in the error log' }
        if ($log -notmatch 'mod_rb: environment set: 1 variable\b') { $script:cfgBad += 'start: no "environment set: 1 variable" notice' }
    }
    Remove-Item -Recurse -Force $tmp -ErrorAction SilentlyContinue
    $bad = @($script:cfgBad); $script:cfgBad = @()
    if ($bad) { @{ status = 'FAIL'; detail = $bad -join '; ' } }
    else { @{ status = 'PASS'; detail = "$($cases.Count) RubyEnv/RubyPassEnv configs under httpd -t: 6 refused and 1 passed; a started instance logged a count; none printed the value" } }
}
$script:cfgBad = @()

# Per-vhost apps, findings 5a, 5b and 6: which value a RubyPassEnv line gets and
# when it is refused (test/config/pass_env.rb), a RubyApp in a <VirtualHost>
# (test/config/vhost_app.rb), and the program and environment for its process
# (test/config/app_process.rb), through the test build, mod_rb_test.so: the
# Windows build (made by the build step) and the Linux one
# (test/config/linux-config.sh).
function Invoke-ConfigTest([string]$Step, [string]$Test) {
    $so = "$Root\build\mod_rb.so"; $lib = "$Root\build\mod_rb_test.so"
    $names = @('windows'); if (-not $NoWsl) { $names += 'linux' }
    $win = @($DotEnv | ForEach-Object { '--dotenv'; $_ }); $lin = @($DotEnvLinux | ForEach-Object { '--dotenv'; $_ })
    $o = Invoke-Logged $Step {
        '== windows'
        if ((Test-Path $so) -and (Test-Path $lib)) { ruby "$Root\test\config\$Test.rb" $FxHttpd $so $lib @win; "exit $LASTEXITCODE" }
        else { "no $so or $lib" }
        if (-not $NoWsl) {
            '== linux'
            wsl.exe -d archlinux -- bash "$WslRoot/test/config/linux-config.sh" $Test @lin
            "exit $LASTEXITCODE"
        }
    }
    $r = Get-HostResult $o $names
    $skip = @($o | Where-Object { $_ -match '^SKIP ' })
    if ($skip) { $r.detail += "; skipped: $($skip -join '; ')" }
    if ($NoWsl) { $r.detail += '; linux skipped (-NoWsl)' }
    @{ status = $(if ($r.ok) { 'PASS' } else { 'FAIL' }); detail = $r.detail }
}
$Steps['passenv'] = { Invoke-ConfigTest 'passenv' 'pass_env' }
$Steps['vhostapp'] = { Invoke-ConfigTest 'vhostapp' 'vhost_app' }
$Steps['appprocess'] = { Invoke-ConfigTest 'appprocess' 'app_process' }

# Per-vhost apps, finding 6: httpd's parent and the processes of its vhosts'
# apps: on Windows (test/supervisor/windows.rb; a real service: service.ps1, by
# hand, elevated), and on Linux under event and prefork (test/supervisor/rows.rb).
$Steps['supervisor'] = {
    $so = "$Root\build\mod_rb.so"; $lib = "$Root\build\mod_rb_test.so"
    $names = @('windows'); if (-not $NoWsl) { $names += 'event', 'prefork' }
    $o = Invoke-Logged 'supervisor' {
        '== windows'
        if ((Test-Path $so) -and (Test-Path $lib)) { ruby "$Root\test\supervisor\windows.rb" $FxHttpd $so $lib; "exit $LASTEXITCODE" }
        else { "no $so or $lib" }
        if (-not $NoWsl) { wsl.exe -d archlinux -- bash "$WslRoot/test/supervisor/linux-supervisor.sh" }
    }
    $r = Get-HostResult $o $names
    if ($NoWsl) { $r.detail += '; linux skipped (-NoWsl)' }
    @{ status = $(if ($r.ok) { 'PASS' } else { 'FAIL' }); detail = $r.detail }
}

# Per-vhost apps, finding 7: requests to those apps (test/handoff/rows.rb).
$Steps['handoff'] = {
    $so = "$Root\build\mod_rb.so"; $lib = "$Root\build\mod_rb_test.so"
    $names = @('windows'); if (-not $NoWsl) { $names += 'event', 'prefork' }
    $o = Invoke-Logged 'handoff' {
        '== windows'
        if ((Test-Path $so) -and (Test-Path $lib)) { ruby "$Root\test\handoff\rows.rb" $FxHttpd $so $lib; "exit $LASTEXITCODE" }
        else { "no $so or $lib" }
        if (-not $NoWsl) { wsl.exe -d archlinux -- bash "$WslRoot/test/supervisor/linux-supervisor.sh" --rows handoff }
    }
    $r = Get-HostResult $o $names
    if ($NoWsl) { $r.detail += '; linux skipped (-NoWsl)' }
    @{ status = $(if ($r.ok) { 'PASS' } else { 'FAIL' }); detail = $r.detail }
}

# Per-vhost apps, finding 8: the log lines of those apps (test/applog/rows.rb).
$Steps['applog'] = {
    $so = "$Root\build\mod_rb.so"; $lib = "$Root\build\mod_rb_test.so"
    $names = @('windows'); if (-not $NoWsl) { $names += 'event', 'prefork' }
    $o = Invoke-Logged 'applog' {
        '== windows'
        if ((Test-Path $so) -and (Test-Path $lib)) { ruby "$Root\test\applog\rows.rb" $FxHttpd $so $lib; "exit $LASTEXITCODE" }
        else { "no $so or $lib" }
        if (-not $NoWsl) { wsl.exe -d archlinux -- bash "$WslRoot/test/supervisor/linux-supervisor.sh" --rows applog }
    }
    $r = Get-HostResult $o $names
    if ($NoWsl) { $r.detail += '; linux skipped (-NoWsl)' }
    @{ status = $(if ($r.ok) { 'PASS' } else { 'FAIL' }); detail = $r.detail }
}

# Findings 56 and 58: how a child ends when the main config's app ends its VM or
# httpd stops, and what it still does for others then (test/abort/rows.rb).
$Steps['abort'] = {
    $so = "$Root\build\mod_rb.so"; $lib = "$Root\build\mod_rb_test.so"
    $names = @('windows'); if (-not $NoWsl) { $names += 'event', 'prefork', 'worker' }
    $o = Invoke-Logged 'abort' {
        '== windows'
        if ((Test-Path $so) -and (Test-Path $lib)) { ruby "$Root\test\abort\rows.rb" $FxHttpd $so $lib; "exit $LASTEXITCODE" }
        else { "no $so or $lib" }
        if (-not $NoWsl) { wsl.exe -d archlinux -- bash "$WslRoot/test/supervisor/linux-supervisor.sh" --rows abort }
    }
    $r = Get-HostResult $o $names
    if ($NoWsl) { $r.detail += '; linux skipped (-NoWsl)' }
    @{ status = $(if ($r.ok) { 'PASS' } else { 'FAIL' }); detail = $r.detail }
}

# Per-vhost apps, finding 9: every row of the Rails test app, heavy ones too,
# against it as a virtual host's app (test/vhost/rows.rb). A row that says INFO
# is a FAIL there, unless the script lists it with the reason.
$Steps['rows-vhost'] = {
    $so = "$Root\build\mod_rb.so"; $lib = "$Root\build\mod_rb_test.so"
    $names = @('windows'); if (-not $NoWsl) { $names += 'event', 'prefork' }
    $o = Invoke-Logged 'rows-vhost' {
        '== windows'
        if ((Test-Path $so) -and (Test-Path $lib)) { ruby "$Root\test\vhost\rows.rb" $FxHttpd $so $lib; "exit $LASTEXITCODE" }
        else { "no $so or $lib" }
        if (-not $NoWsl) { wsl.exe -d archlinux -- bash "$WslRoot/test/supervisor/linux-supervisor.sh" --rows vhost }
    }
    $r = Get-HostResult $o $names
    $not = @($o | Where-Object { $_ -match '^NOT HERE ' }).Count
    if ($not) { $r.detail += "; $not rows can't apply (the log has the reasons)" }
    if ($NoWsl) { $r.detail += '; linux skipped (-NoWsl)' }
    @{ status = $(if ($r.ok) { 'PASS' } else { 'FAIL' }); detail = $r.detail }
}

# A file httpd still holds open (its error log).
function Read-Shared([string]$Path) {
    $fs = [IO.File]::Open($Path, 'Open', 'Read', 'ReadWrite')
    try { (New-Object IO.StreamReader $fs).ReadToEnd() } finally { $fs.Close() }
}

$Steps['rows-win'] = {
    $r = Invoke-Rows 'rows-win' @()
    if (-not $r.lines) { return @{ status = 'FAIL'; detail = $r.detail } }
    $sum = Get-RowsSummary $r.lines
    $fails = Get-RowLines $r.lines 'FAIL'
    $otherInfo = @(Get-RowLines $r.lines 'INFO' | Where-Object { -not (Test-RowIs $_ @($AbortRow)) })
    $alone = @(Get-RowLines $r.alone 'PASS' | Where-Object { Test-RowIs $_ @($AbortRow) }).Count
    $crit = ([regex]::Matches($r.log, ':(crit|alert|emerg)\]')).Count
    # Item 12: this run's startup line names this version and revision.
    $vline = "mod_rb $($script:Version) ($(Get-RevLabel $script:Rev))"
    $started = $r.log.Contains($vline)
    $ok = $sum -and -not $fails -and -not $otherInfo -and $alone -eq 1 -and $crit -eq 0 -and $started
    $d = "$sum; the abort row alone $(if ($alone) { 'PASS' } else { 'not PASS' }); crit $crit; startup line $(if ($started) { 'matches' } else { "lacks '$vline'" })"
    if ($fails) { $d += "; FAIL: $(($fails | ForEach-Object { Get-RowLabel $_ }) -join ', ')" }
    if ($otherInfo) { $d += "; unexpected INFO: $(($otherInfo | ForEach-Object { Get-RowLabel $_ }) -join ', ')" }
    @{ status = $(if ($ok) { 'PASS' } else { 'FAIL' }); detail = $d }
}

# The test app loaded as a Ruby file (-D FILE_MODE: test/rails/file_mode.rb,
# no RubyAppDir), on a subset of the rows: a real Rails app that runs its own
# bundler/setup inside the load (finding 21's path). Every listed row must
# pass, the log must name file_mode.rb and show no config.ru-mode line, and
# the bundle row shows the app's own Gemfile and the working directory.
$FileRows = @('index', 'asset (Propshaft)', 'send_file 1 MiB (to_path)', 'Enumerator, 5 lines 0.5 s apart (stream)',
              'SSE, 6 events 0.5 s apart (Live)', 'env: SCRIPT_NAME and URLs', 'version: ModRb::VERSION, REVISION and the startup line',
              'cookies: plain, signed, encrypted', 'session: counter across requests', 'form: CSRF token, 303, flash',
              'upload: multipart, two files', 'raw body, Content-Length 5 MB', 'heavy: slow action past RubyTimeout',
              'heavy: raise in the action (error page)', 'heavy: kill in the action', "heavy: bundle, the app's own Gemfile")
$BundleRow = "heavy: bundle, the app's own Gemfile"
$Steps['file-win'] = {
    $only = '\A(' + (($FileRows | ForEach-Object { [regex]::Escape($_) }) -join '|') + ')\z'
    $r = Invoke-Rows 'file-win' @('FILE_MODE') $only
    if (-not $r.lines) { return @{ status = 'FAIL'; detail = $r.detail } }
    $sum = Get-RowsSummary $r.lines
    $pass = Get-RowLines $r.lines 'PASS'
    $fails = Get-RowLines $r.lines 'FAIL'
    $info = Get-RowLines $r.lines 'INFO'
    $missing = @($FileRows | Where-Object { $n = $_; -not ($pass | Where-Object { Test-RowIs $_ @($n) }) })
    $crit = ([regex]::Matches($r.log, ':(crit|alert|emerg)\]')).Count
    $vline = "mod_rb $($script:Version) ($(Get-RevLabel $script:Rev))"
    $started = $r.log.Contains($vline)
    $app = ($Root -replace '\\', '/') + '/test/rails/file_mode.rb'
    $loaded = $r.log.Contains("loaded app from $app")
    $rackup = $r.log.Contains('config.ru mode:')
    $shown = @($pass | Where-Object { Test-RowIs $_ @($BundleRow) } | ForEach-Object { if ($_ -match '  \[(.*)\]') { $Matches[1] } })
    $ok = $sum -and $pass.Count -eq $FileRows.Count -and -not $missing -and -not $fails -and -not $info -and $crit -eq 0 -and
          $started -and $loaded -and -not $rackup
    $d = "$sum (of $($FileRows.Count) listed); crit $crit; startup line $(if ($started) { 'matches' } else { "lacks '$vline'" })" +
         "; $(if ($loaded) { 'loaded file_mode.rb' } else { 'no "loaded app from file_mode.rb" line' })" +
         "; $(if ($rackup) { 'a config.ru mode line (not Ruby-file mode)' } else { 'no config.ru mode line' })"
    if ($shown) { $d += "; $($shown[0])" }
    if ($missing) { $d += "; not PASS: $($missing -join ', ')" }
    if ($info) { $d += "; unexpected INFO: $(($info | ForEach-Object { Get-RowLabel $_ }) -join ', ')" }
    @{ status = $(if ($ok) { 'PASS' } else { 'FAIL' }); detail = $d }
}

$Steps['lint-win'] = {
    $r = Invoke-Rows 'lint-win' @('LINT')
    if (-not $r.lines) { return @{ status = 'FAIL'; detail = $r.detail } }
    $sum = Get-RowsSummary $r.lines
    $fails = Get-RowLines $r.lines 'FAIL'
    $unknown = @($fails | Where-Object { -not (Test-RowIs $_ $LintKnown) })
    $fixed = @($LintKnown | Where-Object { $k = $_; -not ($fails | Where-Object { Test-RowIs $_ @($k) }) })
    # Finding 37's rows return a 1xx with a body on purpose; Lint rejects those
    # (content-type in a 1xx), which is the expected answer: 500 either way.
    $lintLines = @($r.log -split "`n" | Where-Object { $_ -match 'LintError' })
    $deliberate = @($lintLines | Where-Object { $_ -match 'content-type header found in 1\d\d response' }).Count
    $lint = $lintLines.Count - $deliberate
    $ok = $sum -and -not $unknown -and $lint -eq 0
    $d = "$sum; $($fails.Count - $unknown.Count) known failures (Lint's input has no rewind); LintError $lint (+$deliberate deliberate: finding 37's 1xx rows)"
    if ($unknown) { $d += "; NEW FAIL: $(($unknown | ForEach-Object { Get-RowLabel $_ }) -join ', ')" }
    if ($fixed) { $d += "; known rows now passing: $($fixed -join ', ')" }
    @{ status = $(if ($ok) { 'PASS' } else { 'FAIL' }); detail = $d }
}

$Steps['crash-win'] = {
    $o = Invoke-Logged 'crash-win' { pwsh -NoProfile -File "$Root\test\rails\check\win-crash.ps1" }
    $code = $LASTEXITCODE
    $p = @($o | Select-String '^PASS ').Count; $f = @($o | Select-String '^FAIL ')
    $d = "$p PASS, $($f.Count) FAIL (segv, abort, null counted and restarted; exit3 stops the server, documented; counter directory: a junction refused, a held lock waited 10 s; crash load capped at 6, then an early 503)"
    if ($f) { $d += "; $(($f | ForEach-Object { $_.Line.Substring(5, [Math]::Min(60, $_.Line.Length - 5)) }) -join '; ')" }
    @{ status = $(if ($code -eq 0 -and $f.Count -eq 0 -and $p -ge 8) { 'PASS' } else { 'FAIL' }); detail = $d }
}

# Finding 51: 20 workers killed on the fixture leave no handle to a dead thread
# (test/rails/check/kill-handles.ps1).
$Steps['handles-win'] = {
    $o = Invoke-Logged 'handles-win' { pwsh -NoProfile -File "$Root\test\rails\check\kill-handles.ps1" -Kills 20 }
    $code = $LASTEXITCODE
    $p = @($o | Select-String '^PASS '); $f = @($o | Select-String '^FAIL ')
    $d = (@($p) + @($f) | ForEach-Object { $_.Line }) -join '; '
    if (-not $d) { $d = 'no verdict lines' }
    @{ status = $(if ($code -eq 0 -and $f.Count -eq 0 -and $p.Count -eq 2) { 'PASS' } else { 'FAIL' }); detail = $d }
}

foreach ($mpm in 'event', 'prefork') {
    $Steps["linux-$mpm"] = [scriptblock]::Create(@"
        `$o = Invoke-Logged 'linux-$mpm' { wsl.exe -d archlinux -- bash "$WslRoot/test/rails/check/linux-rows.sh" $mpm }
        `$code = `$LASTEXITCODE
        `$sum = Get-RowsSummary `$o
        `$p = @(`$o | Select-String '^PASS ').Count; `$f = @(`$o | Select-String '^FAIL ')
        `$d = "`$sum; `$p PASS, `$(`$f.Count) FAIL (exports, abort, crash and item 9 rows)"
        if (`$f) { `$d += "; " + ((`$f | ForEach-Object { `$_.Line.Substring(5, [Math]::Min(60, `$_.Line.Length - 5)) }) -join '; ') }
        @{ status = `$(if (`$code -eq 0 -and `$f.Count -eq 0 -and `$sum -match ', 0 fail,') { 'PASS' } else { 'FAIL' }); detail = `$d }
"@)
}

# --- run ---------------------------------------------------------------------
# Every step after preflight needs the MSVC environment, and preflight checks
# its version, so a missing vsdev.ps1 stops the run before any step.
if (-not $Fns -or -not (Test-Path -LiteralPath (Join-Path $Fns 'vsdev.ps1'))) {
    Write-Host "no vsdev.ps1: pass -Fns DIR or set MODRB_FNS to the folder that holds it (now: '$Fns')"
    exit 1
}
. "$Fns\vsdev.ps1"; vsdev *> $null
$script:Rev = (svnversion $Root).Trim()
$script:Started = Get-Date -Format 'yyyy-MM-dd HH:mm'
if (-not $Out) { $Out = "C:\var\log\mod_rb-release\r$($script:Rev -replace '[^\w]', '_')-$(Get-Date -Format 'yyyyMMdd-HHmm')" }
New-Item -ItemType Directory -Force $Out | Out-Null
Write-Host "mod_rb release check: r$($script:Rev), results in $Out"

# pwsh -File passes "a,b" as one string.
$Only = @($Only | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$Skip = @($Skip | ForEach-Object { $_ -split ',' } | Where-Object { $_ })
$run = $AllSteps
if ($Only) { $run = @($run | Where-Object { $_ -in $Only -or $_ -eq 'preflight' }) }
$run = @($run | Where-Object { $_ -notin $Skip })
if ($NoWsl) { $run = @($run | Where-Object { $_ -notlike 'linux-*' }) }
$wall = [Diagnostics.Stopwatch]::StartNew()
try {
    foreach ($s in $AllSteps) {
        if ($s -notin $run) { Set-Result $s 'SKIP' ''; continue }
        Wait-Soak $Est[$s]
        Enter-TimingLock
        $sw = [Diagnostics.Stopwatch]::StartNew()
        try { $r = & $Steps[$s] } catch { $r = @{ status = 'FAIL'; detail = "error: $($_.Exception.Message)" } }
        finally { Exit-TimingLock }
        Set-Result $s $r.status $r.detail $sw.Elapsed.TotalSeconds
        Save-Results
        if ($s -eq 'preflight' -and $r.status -eq 'FAIL') { Write-Host 'preflight failed; stopping'; break }
    }
} finally {
    Exit-TimingLock
    Stop-Fixture
}

if (-not $NoWsl -and 'linux-root' -notin $Skip -and $Results['preflight'].status -eq 'PASS') {
    $rf = "$Out\linux-root.txt"
    $wf = '/mnt/' + $rf.Substring(0, 1).ToLower() + ($rf.Substring(2) -replace '\\', '/')
    Set-Result 'linux-root' 'PENDING' 'root parent run: needs sudo (command below)'
    Save-Results
    Write-Host ''
    Write-Host 'The root-parent run (event and prefork, about 5 minutes). In a WSL terminal:'
    Write-Host "  sudo bash $WslRoot/test/rails/check/linux-root.sh --out $wf$(($DotEnvLinux | ForEach-Object { " --dotenv $_" }) -join '')"
    Write-Host 'then:'
    Write-Host "  pwsh -File $Root\test\release-check.ps1 -RootResult $rf"
}
Write-Table
Write-Host ("`nwall time {0:hh\:mm\:ss}" -f $wall.Elapsed)
exit (Get-ExitCode)
