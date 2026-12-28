# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# Finding 51 on Windows: a worker that ends must leave no handle to itself.
# Starts the 8095 fixture (the build's module), kills 20 workers one at a
# time (heavy/kill, each waiting for its replacement), then lists the child's
# Thread handles and asks each one's thread whether it has exited. Prints
# PASS/FAIL lines; exits 1 on any FAIL. Runs as the fixture's own account, so
# it needs no elevation (DuplicateHandle with PROCESS_DUP_HANDLE).
#
#   pwsh -File test\rails\check\kill-handles.ps1 [-Kills 20] [-Installed]
param([int]$Kills = 20, [switch]$Installed)
$ErrorActionPreference = 'Continue'
. "$PSScriptRoot\fixture.ps1"
. "$PSScriptRoot\thread-handles.ps1"

$fails = 0
function Write-Verdict([bool]$ok, [string]$text) {
    if (-not $ok) { $script:fails++ }
    "$(if ($ok) { 'PASS' } else { 'FAIL' }) $text"
}
function Get-Replacements([long]$Off) { ([regex]::Matches((Read-FixtureLog $Off), 'started a replacement for worker')).Count }

$mod = if ($Installed) { 'C:\opt\httpd\current\modules\mod_rb.so' } else { "$FxRoot\build\mod_rb.so" }
"module $((Get-FileHash $mod).Hash.Substring(0, 16))"
Stop-Fixture
$p = Start-Fixture -Defines $(if ($Installed) { @('INSTALLED') } else { @() })
if (-not $p) { Write-Verdict $false 'the fixture did not start'; exit 1 }
try {
    $child = [int](Get-CimInstance Win32_Process -Filter "Name='httpd.exe' AND ParentProcessId=$($p.Id)" | Select-Object -First 1).ProcessId
    foreach ($i in 1..5) { $null = Get-FixtureStatus '/rbtest/' }
    $before = [ModRbKillHandles]::Count($child)
    $off = Get-FixtureLogSize
    $codes = @()
    foreach ($i in 1..$Kills) {
        $codes += Get-FixtureStatus '/rbtest/heavy/kill' 15
        $sw = [Diagnostics.Stopwatch]::StartNew()
        while ((Get-Replacements $off) -lt $i -and $sw.Elapsed.TotalSeconds -lt 30) { Start-Sleep -Milliseconds 250 }
    }
    $replaced = Get-Replacements $off
    Start-Sleep 5
    $after = [ModRbKillHandles]::Count($child)
    $answers = ($codes | Group-Object | ForEach-Object { "$($_.Name) x$($_.Count)" }) -join ', '
    Write-Verdict ($replaced -eq $Kills -and @($codes | Where-Object { $_ -ne 500 }).Count -eq 0) "$Kills kills: answers $answers, $replaced workers replaced"
    Write-Verdict ($after[1] -eq 0) "handles to dead threads after the kills: $($after[1]) (before: $($before[1])); Thread handles $($before[0]) -> $($after[0])"
} finally {
    Stop-Fixture
}
exit $(if ($fails) { 1 } else { 0 })
