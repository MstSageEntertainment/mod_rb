# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The mod_rb benchmark (v1 gate item 4): Windows, then WSL, never overlapping.
# Each run opens with its CHECK block and ends with its tables; results go to
# C:\var\log\mod_rb-bench. Default: the lean matrix (rack and hello at c=3
# and 24, 5 s + 20 s cells, 3 rounds; a busy cell runs after 3 min, flagged).
# -Full: every route at c=1/3/12/48, 10 s + 60 s cells. Extra arguments go to
# bench.rb on both platforms (e.g. -- --setups A,B).
param([switch]$Full, [Parameter(ValueFromRemainingArguments)][string[]]$Rest)
$B = $PSScriptRoot
$W = (wsl.exe -d archlinux -- wslpath -a ($B -replace '\\', '/')).Trim()
$benchArgs = if ($Full) { @('--tag', 'full') } else {
    @('--routes', 'rack,hello', '--conc', '3,24', '--warm', '5', '--run', '20', '--rounds', '3', '--load-wait', '180', '--tag', 'lean') }
if ($Rest) { $benchArgs += $Rest }
"$((Get-Date).ToString('yyyy-MM-dd HH:mm:ss')) Windows run"
ruby "$B\bench.rb" win @benchArgs 2>&1
"$((Get-Date).ToString('yyyy-MM-dd HH:mm:ss')) re-syncing the WSL app copy"
wsl.exe -d archlinux -- bash "$W/prep-linux.sh" 2>&1 | Select-Object -First 3
"$((Get-Date).ToString('yyyy-MM-dd HH:mm:ss')) WSL run"
wsl.exe -d archlinux -- /home/example/.local/share/mise/installs/ruby/4.0.9/bin/ruby "$W/bench.rb" linux @benchArgs 2>&1
"$((Get-Date).ToString('yyyy-MM-dd HH:mm:ss')) both runs done"
