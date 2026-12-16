# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Finding 18 on Windows (v1 gate item 7): the crash rows, one fresh 8095
# fixture per kind (-D CRASH: heavy/crash/:kind), then a crash while the app
# loads (-D CRASH_LOAD). Prints PASS/FAIL lines; exits 1 on any FAIL.
#
#   pwsh -File test\rails\check\win-crash.ps1 [-Kinds segv,abort,null,exit3] [-NoCounter] [-NoLoad]
#
# Expected: segv, abort, null -> AH00428 (status 7, Restarting), a new child
# whose counter line says "(1 in the last 600 s)", /rbtest/ 200. exit3 ->
# AH00427 (Aborting): exit!(2|3|15) stops the server, mpm_winnt's verdict (a
# documented limit). Counter directory (finding 41, -D RUNTIME_ALT): a
# junction there refuses the start; a held lock delays it by about 10 s.
# CRASH_LOAD -> 6 crashes counted, the 7th child "not loading ... aborted too
# often", 503, no restart after it; then a 60 MiB upload with only 64 KiB
# sent gets its 503 at once (finding 44: refused before the body is read).
param([string[]]$Kinds = @('segv', 'abort', 'null', 'exit3'), [switch]$NoCounter, [switch]$NoLoad)
$ErrorActionPreference = 'Continue'
$env:PATH = "C:\opt\ruby\current\bin;$env:PATH" # early_refusal.rb
. "$PSScriptRoot\fixture.ps1"
$fails = 0
function Write-Verdict([bool]$ok, [string]$text) {
    if (-not $ok) { $script:fails++ }
    "$(if ($ok) { 'PASS' } else { 'FAIL' }) $text"
}

"module $((Get-FileHash "$FxRoot\build\mod_rb.so").Hash.Substring(0, 16))"
Stop-Fixture

foreach ($k in $Kinds) {
    $p = Start-Fixture -Defines CRASH
    if (-not $p) { Write-Verdict $false "crash ${k}: the fixture didn't start"; Stop-Fixture; continue }
    $off = Get-FixtureLogSize
    $code = Get-FixtureStatus "/rbtest/heavy/crash/$k" 15
    $sw = [Diagnostics.Stopwatch]::StartNew(); $verdict = ''
    while ($sw.Elapsed.TotalSeconds -lt 90) {
        if ((Read-FixtureLog $off) -match 'AH0042[78][^\r\n]*') { $verdict = $Matches[0]; break }
        Start-Sleep -Milliseconds 200
    }
    if ($k -eq 'exit3') {
        $p.WaitForExit(30000) | Out-Null
        Write-Verdict ($verdict -match 'AH00427' -and $p.HasExited) "crash exit3: $(if ($verdict) { $verdict.Substring(0, 8) } else { 'no AH00427' }), server stopped $($p.HasExited) (documented limit: exit!(2|3|15) stops mpm_winnt)"
        Stop-Fixture
        continue
    }
    $t = 0
    while ((Read-FixtureLog $off) -notmatch 'worker threads' -and $t -lt 240 -and -not $p.HasExited) { Start-Sleep -Milliseconds 500; $t++ }
    $after = Get-FixtureStatus '/rbtest/' 60
    $log = Read-FixtureLog $off
    $counted = $log -match 'counted as an app abort \(1 in the last 600 s\)'
    $bug = ([regex]::Matches($log, '\[BUG\]')).Count
    $ok = ($verdict -match 'AH00428') -and $counted -and ($after -eq 200) -and -not $p.HasExited
    Write-Verdict $ok "crash ${k}: response $code, $(if ($verdict) { $verdict.Substring(0, 8) } else { 'no AH00428' }), counted $counted, [BUG] lines $bug, /rbtest/ $after, parent alive $(-not $p.HasExited)"
    Stop-Fixture
}

if (-not $NoCounter) {
    # Finding 41: the counter directory (<runtime>\mod_rb) is refused at the
    # start when it is a junction or link, and a held lock delays a child's
    # start by about 10 s, never forever. Both under build\rt-alt
    # (-D RUNTIME_ALT), never the fixture's own counter.
    $alt = "$FxRoot\build\rt-alt"; $target = "$FxRoot\build\rt-alt-target"
    $cdir = "$alt\mod_rb"
    New-Item -ItemType Directory -Force $alt | Out-Null
    function Clear-CounterDir {
        $i = Get-Item -Force $cdir -ErrorAction SilentlyContinue
        if (-not $i) { return }
        # A junction: remove the link only, never what it points to.
        if ($i.Attributes -band [IO.FileAttributes]::ReparsePoint) { [IO.Directory]::Delete($cdir) }
        else { Remove-Item -Recurse -Force $cdir }
    }

    Clear-CounterDir
    if (Test-Path $target) { Remove-Item -Recurse -Force $target }
    New-Item -ItemType Directory $target | Out-Null
    New-Item -ItemType Junction -Path $cdir -Target $target | Out-Null
    $off = Get-FixtureLogSize
    $p = Start-Fixture -Defines RUNTIME_ALT -Wait 30
    $started = [bool]$p
    Stop-Fixture
    $log = Read-FixtureLog $off
    $refused = $log -match 'rt-alt.mod_rb is a junction or link; refusing'
    $written = @(Get-ChildItem -Force $target).Count
    Write-Verdict ((-not $started) -and $refused -and $written -eq 0) "counter junction: started $started, refused $refused, files written through it $written"
    Clear-CounterDir

    # A priming start creates the directory and its lock file.
    $p = Start-Fixture -Defines RUNTIME_ALT
    Stop-Fixture
    $lockf = Get-ChildItem "$cdir\aborts-*.lock" -ErrorAction SilentlyContinue | Select-Object -First 1
    if (-not $p -or -not $lockf) {
        Write-Verdict $false "counter lock: the priming start failed (started $([bool]$p), lock file $([bool]$lockf))"
    } else {
        $fs = [IO.File]::Open($lockf.FullName, 'Open', 'ReadWrite', 'ReadWrite')
        try {
            $fs.Lock(0, 1)
            $off = Get-FixtureLogSize
            $sw = [Diagnostics.Stopwatch]::StartNew()
            $p = Start-Fixture -Defines RUNTIME_ALT -Wait 45
            $secs = [Math]::Round($sw.Elapsed.TotalSeconds, 1)
        } finally { $fs.Unlock(0, 1); $fs.Close() }
        $code = if ($p) { Get-FixtureStatus '/rbtest/' 60 } else { 0 }
        Stop-Fixture
        $lockline = (Read-FixtureLog $off) -match 'could not lock \S*aborts-[0-9a-f]+\.lock'
        Write-Verdict ([bool]$p -and $lockline -and $secs -ge 9 -and $code -eq 200) "counter lock held: started $([bool]$p) after $secs s, lock line $lockline, /rbtest/ $code"
    }
}

if (-not $NoLoad) {
    $off = Get-FixtureLogSize
    $p = Start-Process -FilePath $FxHttpd -ArgumentList (@($FxArgs) + @('-D', 'CRASH_LOAD')) -WindowStyle Hidden -PassThru
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt 300) {
        if ((Read-FixtureLog $off) -match 'AH00427|AH00419|aborted too often' -or $p.HasExited) { break }
        Start-Sleep -Milliseconds 300
    }
    Start-Sleep 3
    $code = Get-FixtureStatus '/rbtest/' 30
    $n1 = ([regex]::Matches((Read-FixtureLog $off), 'AH00428')).Count
    Start-Sleep 8
    $log = Read-FixtureLog $off
    $n2 = ([regex]::Matches($log, 'AH00428')).Count
    $counted = ([regex]::Matches($log, 'counted as an app abort')).Count
    $notload = $log -match 'not loading .*aborted too often'
    $fatal = ([regex]::Matches($log, 'AH00427|AH00419')).Count
    $ok = $notload -and ($counted -ge 6) -and ($code -eq 503) -and ($n1 -eq $n2) -and ($fatal -eq 0) -and -not $p.HasExited
    Write-Verdict $ok "crash load: $n2 children crashed (AH00428), $counted counted, 'not loading' $notload, then no restart in 8 s ($n1 -> $n2), /rbtest/ $code, AH00427/AH00419 $fatal, parent alive $(-not $p.HasExited)"
    # Finding 44: the app is failed now, so an upload gets its 503 before
    # its body is read.
    $o = ruby "$FxRoot\test\rails\check\early_refusal.rb" "$FxBase/rbtest/heavy/raw" "$FxRoot\build\spool" 2>&1
    Write-Verdict ($LASTEXITCODE -eq 0) "early 503 on a failed app (finding 44): $o"
    Stop-Fixture
}

"===== win-crash: $(if ($fails) { "$fails failed" } else { 'all passed' })"
exit [int]($fails -gt 0)
