# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Start and stop the 8095 console fixture (conf/mod_rb-railstest.conf, the
# build's module). Dot-source it: . test\rails\check\fixture.ps1
# Used by win-crash.ps1 and test\release-check.ps1. Never touches a service.
$FxRoot = (Resolve-Path "$PSScriptRoot\..\..\..").Path
$FxConf = "$FxRoot\conf\mod_rb-railstest.conf"
$FxLog = "$FxRoot\build\mod_rb-railstest.log"
$FxPid = "$FxRoot\build\httpd-railstest.pid"
$FxHttpd = 'C:\opt\httpd\current\bin\httpd.exe'
$FxBase = 'http://127.0.0.1:8095'
# httpd's arguments for the fixture, before any -D. The conf's paths come from
# MODRB_SRC (-C runs before the config is read). Start-Process joins its
# arguments with spaces, so the quotes keep the Define one argument;
# mpm_winnt's child gets the parent's argv.
$FxArgs = @('-C', "`"Define MODRB_SRC $($FxRoot -replace '\\', '/')`"", '-f', $FxConf)

function Get-FixtureLogSize {
    $i = Get-Item $FxLog -ErrorAction SilentlyContinue
    if ($i) { $i.Length } else { 0 }
}

# The error log from byte $Offset on (httpd keeps it open; share it).
function Read-FixtureLog([long]$Offset = 0) {
    if (-not (Test-Path $FxLog)) { return '' }
    $fs = [IO.File]::Open($FxLog, 'Open', 'Read', 'ReadWrite')
    try {
        $fs.Seek($Offset, 'Begin') | Out-Null
        (New-Object IO.StreamReader $fs).ReadToEnd()
    } finally { $fs.Close() }
}

# The parent from the pid file, only if that pid is still this fixture's
# httpd (a stale file's pid may belong to anything by now).
function Get-FixtureParent {
    if (-not (Test-Path $FxPid)) { return $null }
    $id = [int](Get-Content $FxPid)
    $w = Get-CimInstance Win32_Process -Filter "ProcessId=$id" -ErrorAction SilentlyContinue
    if (-not $w -or $w.Name -ne 'httpd.exe' -or $w.CommandLine -notmatch [regex]::Escape('mod_rb-railstest.conf')) { return $null }
    Get-Process -Id $id -ErrorAction SilentlyContinue
}

# Starts httpd with the given -D names and waits for the first VM (up to
# $Wait s). Returns the parent process (or $null if it never came up).
function Start-Fixture([string[]]$Defines = @(), [int]$Wait = 60) {
    foreach ($d in "$FxRoot\build\spool", "$FxRoot\test\rails\tmp\fixtures", "$FxRoot\test\rails\tmp\narrow") {
        New-Item -ItemType Directory -Force $d | Out-Null
    }
    $a = @($FxArgs); foreach ($d in $Defines) { $a += @('-D', $d) }
    $off = Get-FixtureLogSize
    $p = Start-Process -FilePath $FxHttpd -ArgumentList $a -WindowStyle Hidden -PassThru
    $sw = [Diagnostics.Stopwatch]::StartNew()
    while ($sw.Elapsed.TotalSeconds -lt $Wait) {
        Start-Sleep -Milliseconds 300
        if ((Read-FixtureLog $off) -match 'mod_rb: \d+ worker threads') { return $p }
        if ($p.HasExited) { return $null }
    }
    $null
}

# Graceful stop through the parent's shutdown event (what -k shutdown does).
function Stop-Fixture([int]$Wait = 60) {
    $p = Get-FixtureParent
    if (-not $p) { return }
    try {
        $ev = [System.Threading.EventWaitHandle]::OpenExisting("ap$($p.Id)_shutdown")
        $ev.Set() | Out-Null
    } catch { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
    if (-not $p.WaitForExit($Wait * 1000)) { Stop-Process -Id $p.Id -Force -ErrorAction SilentlyContinue }
    # Its child, if the parent had to be killed (children of this parent only).
    Get-CimInstance Win32_Process -Filter "Name='httpd.exe' AND ParentProcessId=$($p.Id)" |
        ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
}

# GET a fixture path; returns the status code, or 0 without a response.
function Get-FixtureStatus([string]$Path, [int]$Timeout = 30) {
    try {
        (Invoke-WebRequest "$FxBase$Path" -UseBasicParsing -TimeoutSec $Timeout -SkipHttpErrorCheck).StatusCode
    } catch { 0 }
}
