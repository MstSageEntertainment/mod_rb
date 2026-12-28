# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The supervisor with a real Windows service (per-vhost apps, finding 6): what
# test/supervisor/windows.rb can't show from a console. From an elevated
# PowerShell 7, in the repository, after a build:
#
#   pwsh -NoProfile -File test\supervisor\service.ps1
#
# It makes a service of its own, modrb-test-XXXXXXXX, on a free port of
# 127.0.0.1, under the virtual account NT SERVICE\modrb-test-XXXXXXXX, from
# copies in C:\ProgramData\modrb-test-XXXXXXXX. It checks the accounts, who may
# open the socket and the shared memory, a crash, a restart, stops, httpd's
# parent killed, and that nothing is left. Then, also after a failure or Ctrl+C,
# it removes the service, the directory and the account's profile. What stays:
# the service manager's and httpd's lines in Windows' event logs, and the log of
# this script (-Log).
#
# Other services are only looked at, before and after: they must be as they were
# (-Others). It doesn't start while the timing lock is held.
#
# Prints PASS and FAIL lines and "===== service: all passed (N)", or "N failed".
# Exits 1 on any FAIL. Takes about two minutes.
param(
    [string]$Build = "$PSScriptRoot\..\..\build",
    [string]$HttpdRoot = 'C:\opt\httpd\current',
    [string]$RubyRoot = 'C:\opt\ruby\current',
    [string[]]$Others = @('httpd'),
    [string]$Log = "$env:TEMP\modrb-service.txt"
)
$ErrorActionPreference = 'Stop'
$Expected = 24 # PASS lines
$StopLimit = 30 # s: what mpm_winnt tells the service manager (service.c, 30000)
$Pattern = '^modrb-test-[0-9a-f]{8}$'

$me = [Security.Principal.WindowsPrincipal][Security.Principal.WindowsIdentity]::GetCurrent()
if (-not $me.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)) { 'run it elevated'; exit 1 }
if (Test-Path C:\var\lock\timing.lock) { 'the timing lock is held; try again later'; exit 1 }

$script:pass = 0
$script:fail = 0
Set-Content $Log "service.ps1, $(Get-Date -Format s)"
function Say([string]$Text) { Write-Host $Text; Add-Content $Log $Text }
function Report([string]$Name, [bool]$Ok, [string]$Detail = '') {
    if ($Ok) { $script:pass++ } else { $script:fail++ }
    Say "$(if ($Ok) { 'PASS' } else { 'FAIL' }) ${Name}$(if ($Detail) { " : $Detail" })"
}
# Until the block gives something, or the limit in seconds: $null.
function Within([double]$Limit, [scriptblock]$Block) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    do {
        $r = & $Block
        if ($r) { return $r }
        Start-Sleep -Milliseconds 100
    } while ($sw.Elapsed.TotalSeconds -lt $Limit)
}

Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
public static class ModrbObject {
    [DllImport("kernel32", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr OpenFileMappingW(uint access, bool inherit, string name);
    [DllImport("kernel32", SetLastError = true)]
    static extern bool CloseHandle(IntPtr h);
    [DllImport("advapi32", SetLastError = true)]
    static extern bool GetKernelObjectSecurity(IntPtr h, uint what, byte[] sd, uint size, out uint need);

    // 0, or the error of opening it with this access.
    public static int Open(string name, uint access) {
        IntPtr h = OpenFileMappingW(access, false, name);
        if (h == IntPtr.Zero) return Marshal.GetLastWin32Error();
        CloseHandle(h);
        return 0;
    }
    // Its access list, as Windows has it.
    public static byte[] Access(string name) {
        IntPtr h = OpenFileMappingW(0x20000, false, name); // READ_CONTROL
        if (h == IntPtr.Zero) throw new Win32Exception(Marshal.GetLastWin32Error());
        try {
            uint need;
            GetKernelObjectSecurity(h, 4, null, 0, out need); // the DACL
            byte[] sd = new byte[need];
            if (!GetKernelObjectSecurity(h, 4, sd, need, out need)) throw new Win32Exception(Marshal.GetLastWin32Error());
            return sd;
        } finally { CloseHandle(h); }
    }
}
'@

# --- what it makes, and its end -----------------------------------------------

function Get-Dir([string]$Name) {
    if ($Name -notmatch $Pattern) { throw "not one of mine: $Name" }
    "$env:ProgramData\$Name"
}
function Get-Sid([string]$Name) {
    # An error here ends the function and reaches the caller, whatever the script
    # has set: with SilentlyContinue even a throw would go on to the next line.
    $ErrorActionPreference = 'Stop'
    # A service's SID is computed from its name; the service needn't be there.
    $text = "$(sc.exe showsid $Name 2>&1)"
    if ($text -notmatch 'S-1-5-80(-\d+){5}(?![\d-])') { throw "no service SID for ${Name}: $text" }
    $Matches[0]
}
function Get-OwnerSid($Process) {
    try { (Invoke-CimMethod -InputObject $Process -MethodName GetOwnerSid -ErrorAction Stop).Sid } catch { 'unknown' }
}
function Test-Service([string]$Name) { [bool](Get-Service -Name $Name -ErrorAction SilentlyContinue) }

# Everything of one run. Gives what it couldn't remove.
function Remove-All([string]$Name) {
    $dir = Get-Dir $Name
    # Without the account's SID nothing says which processes and which profile are
    # its own: then none is touched, and that is reported as left.
    $sid = ''
    $why = 'no SID'
    try { $sid = [string](Get-Sid $Name) } catch { $why = $_.Exception.Message }
    $known = $sid -match '^S-1-5-80(-\d+){5}$'
    if (Test-Service $Name) {
        sc.exe stop $Name | Out-Null
        [void](Within 60 { (Get-Service $Name).Status -eq 'Stopped' })
    }
    # Whatever still runs as its account, which no other service has
    if ($known) {
        Get-CimInstance Win32_Process | Where-Object { (Get-OwnerSid $_) -eq $sid } |
            ForEach-Object { Stop-Process -Id $_.ProcessId -Force -ErrorAction SilentlyContinue }
    }
    if (Test-Service $Name) {
        sc.exe delete $Name | Out-Null
        [void](Within 20 { -not (Test-Service $Name) })
    }
    # Windows makes a profile for the account as the service starts
    if ($known) {
        [void](Within 30 {
                $p = Get-CimInstance Win32_UserProfile -Filter "SID='$sid'"
                if ($p) { $p | Remove-CimInstance -ErrorAction SilentlyContinue }
                -not (Get-CimInstance Win32_UserProfile -Filter "SID='$sid'")
            })
    }
    [void](Within 20 {
            if (Test-Path $dir) { Remove-Item -Recurse -Force $dir -ErrorAction SilentlyContinue }
            -not (Test-Path $dir)
        })
    @(
        if (Test-Service $Name) { "the service $Name" }
        if (Test-Path "HKLM:\SYSTEM\CurrentControlSet\Services\$Name") { "the registry key of $Name" }
        if (-not $known) { "the processes and the profile of NT SERVICE\$Name, not touched ($why)" }
        elseif (Get-CimInstance Win32_UserProfile -Filter "SID='$sid'") { "the profile of NT SERVICE\$Name" }
        if (Test-Path $dir) { $dir }
    )
}

# --- what it asks -------------------------------------------------------------

# The handler modrb-test-app of the test build: what httpd's child has.
function Get-View {
    $text = (curl.exe -s -m 10 -H 'Host: a.test' "http://127.0.0.1:$port/modrb-test") -join "`n"
    $v = @{}
    [regex]::Matches($text, '(?m)^(\w+) (.*?)\r?$') | ForEach-Object { $v[$_.Groups[1].Value] = $_.Groups[2].Value }
    $v
}
# The app itself, over its socket.
function Test-App($View) {
    $env:MODRB_HOST_PATH = '/get'
    [bool]((& "$Build\modrb_host_test.exe" $View.path $View.token get) -match 'PASS')
}
function Wait-Ready([string]$NotPath = '') {
    Within 40 { $v = Get-View; if ($v.state -eq '2' -and $v.path -ne $NotPath -and (Test-App $v)) { $v } }
}
function Get-Parent { [int](Get-CimInstance Win32_Service -Filter "Name='$Name'").ProcessId }
# The processes under httpd's parent: @{ httpd; modrb_watch; modrb_host }
function Get-Tree([int]$Parent) {
    $all = Get-CimInstance Win32_Process
    $kids = @($all | Where-Object ParentProcessId -EQ $Parent)
    $watch = @($kids | Where-Object Name -EQ 'modrb_watch.exe')
    @{
        parent = @($all | Where-Object ProcessId -EQ $Parent)
        httpd  = @($kids | Where-Object Name -EQ 'httpd.exe')
        watch  = $watch
        app    = @($all | Where-Object { $_.Name -eq 'modrb_host.exe' -and $_.ParentProcessId -in $watch.ProcessId })
    }
}
function Get-Pids($Tree) { @($Tree.Values | ForEach-Object { $_ } | ForEach-Object { [int]$_.ProcessId }) }
function Get-Alive([int[]]$Pids) { @($Pids | Where-Object { Get-Process -Id $_ -ErrorAction SilentlyContinue }) }

# Every process is the account's, in the services' session.
function Test-Accounts($Tree) {
    $l = @($Tree.Values | ForEach-Object { $_ })
    $bad = @($l | Where-Object { $_.SessionId -ne 0 -or (Get-OwnerSid $_) -ne $sid })
    $l.Count -eq 4 -and $Tree.httpd.Count -eq 1 -and $Tree.watch.Count -eq 1 -and $Tree.app.Count -eq 1 -and -not $bad
}

$Admins = 'S-1-5-32-544'
# "SID=rights" of each entry, sorted, the inherited ones too.
function Get-FileAccess([string]$Path) {
    $sd = [Security.AccessControl.RawSecurityDescriptor]::new((Get-Acl -LiteralPath $Path).Sddl)
    (@($sd.DiscretionaryAcl | ForEach-Object { "$($_.SecurityIdentifier)=$('{0:x}' -f $_.AccessMask)" }) | Sort-Object -Unique) -join ' '
}
function Get-ObjectAccess([string]$Object) {
    try { $sd = [Security.AccessControl.RawSecurityDescriptor]::new([ModrbObject]::Access($Object), 0) } catch { return $_.Exception.Message }
    (@($sd.DiscretionaryAcl | ForEach-Object { "$($_.SecurityIdentifier)=$('{0:x}' -f $_.AccessMask)" }) | Sort-Object) -join ' '
}
# The shared memory of this httpd that is there: the services' session has its
# names in Global\ for everybody else.
function Get-Objects([int]$Parent) {
    @(foreach ($i in 0..9) { "Global\mod_rb-$Parent-app-$i"; "Global\mod_rb-$Parent-$i" }) | Where-Object { [ModrbObject]::Open($_, 0x20000) -ne 2 }
}
function Get-Sockets { @(Get-ChildItem "$dir\run\mod_rb" -Filter 'app-*' -ErrorAction SilentlyContinue | ForEach-Object Name) }

# Who may open the socket, its directory and the shared memory.
function Report-Access([string]$When, [int]$Parent, $View) {
    $full = (@("$sid=1f01ff", "$Admins=1f01ff") | Sort-Object) -join ' '
    $got = Get-FileAccess "$dir\run\mod_rb"
    Report "${When}: only the account and Administrators have access to the sockets' directory" ($got -eq $full) $got
    $got = Get-FileAccess $View.path
    Report "${When}: and to the socket" ($got -eq $full) $got
    # S-1-3-4: OWNER RIGHTS, READ_CONTROL only
    $want = (@("$sid=20005", "$Admins=20005", 'S-1-3-4=20000') | Sort-Object) -join ' '
    $objects = @(Get-Objects $Parent)
    $got = @($objects | ForEach-Object { Get-ObjectAccess $_ } | Sort-Object -Unique)
    # FILE_MAP_WRITE, WRITE_DAC
    $open = @($objects | ForEach-Object { [ModrbObject]::Open($_, 2); [ModrbObject]::Open($_, 0x40000) } | Sort-Object -Unique)
    Report "${When}: they can read the shared memory, and nobody can open it to write" `
        ($objects.Count -eq 2 -and ($got -join '|') -eq $want -and ($open -join ' ') -eq '5') "$($objects.Count) objects, $($got -join ' | '), error $($open -join ' ')"
}

# Stop it as services.msc does. Then, at once: is anything left?
function Report-Stop([string]$When, [int]$Parent, [int[]]$Pids) {
    $sw = [Diagnostics.Stopwatch]::StartNew()
    sc.exe stop $Name | Out-Null
    $stopped = Within 90 { (Get-Service $Name).Status -eq 'Stopped' }
    $s = [math]::Round($sw.Elapsed.TotalSeconds, 1)
    Report "${When}: within the service manager's limit of $StopLimit s" ($stopped -and $s -lt $StopLimit) "$s s"
    Report-Nothing $When $Parent $Pids 1
}
function Report-Nothing([string]$When, [int]$Parent, [int[]]$Pids, [double]$Limit) {
    [void](Within $Limit { -not (Get-Alive $Pids) -and -not (Get-Sockets) -and -not (Get-Objects $Parent) })
    $left = @(Get-Alive $Pids) + @(Get-Sockets) + @(Get-Objects $Parent)
    Report "${When}: no process, socket file or shared memory is left" ($Pids.Count -ge 4 -and -not $left) ($left -join ' ')
}
function Start-It {
    sc.exe start $Name | Out-Null
    $v = Wait-Ready
    $main = Within 30 { (curl.exe -s -m 10 -H 'Host: main.test' "http://127.0.0.1:$port/") -eq 'main app' }
    @{ view = $v; main = [bool]$main; parent = Get-Parent }
}
function Get-Others {
    @($Others | ForEach-Object { Get-CimInstance Win32_Service -Filter "Name='$_'" } | ForEach-Object { "$($_.Name) $($_.State) $($_.ProcessId)" }) -join ', '
}

# --- the run ------------------------------------------------------------------

# What an earlier run left, if its window was closed
Get-Service | Where-Object Name -Match $Pattern | ForEach-Object {
    Say "removing $($_.Name), left by an earlier run"
    Remove-All $_.Name | ForEach-Object { Say "  could not remove $_" }
}

$Build = (Resolve-Path $Build).Path
$HttpdRoot = (Resolve-Path $HttpdRoot).Path.Replace('\', '/')
$ruby = (Get-ChildItem "$RubyRoot\bin\*-ruby*.dll" | Select-Object -First 1).FullName.Replace('\', '/')
$Name = 'modrb-test-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
$dir = Get-Dir $Name
$conf = $dir.Replace('\', '/')
$listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
$listener.Start(); $port = $listener.LocalEndpoint.Port; $listener.Stop()
$before = Get-Others
Say "$Name, 127.0.0.1:$port, $dir"
Say "others: $before"

try {
    # --- make it
    New-Item -ItemType Directory $dir | Out-Null
    # Nobody but Administrators and SYSTEM; the account is added below
    icacls.exe $dir /inheritance:r /grant '*S-1-5-32-544:(OI)(CI)F' '*S-1-5-18:(OI)(CI)F' | Out-Null
    foreach ($d in 'bin', 'app', 'run', 'logs', 'htdocs') { New-Item -ItemType Directory "$dir\$d" | Out-Null }
    Copy-Item "$Build\mod_rb_test.so", "$Build\modrb_host.exe", "$Build\modrb_watch.exe" "$dir\bin"
    Copy-Item "$PSScriptRoot\..\watch\app.rb", "$PSScriptRoot\..\watch\win32.rb" "$dir\bin"
    Set-Content "$dir\bin\main.rb" '->(env) { [200, { "content-type" => "text/plain" }, ["main app"]] }'
    Set-Content "$dir\httpd.conf" @"
ServerRoot "$HttpdRoot"
ServerName localhost
Listen 127.0.0.1:$port
PidFile "$conf/logs/httpd.pid"
DefaultRuntimeDir "$conf/run"
DocumentRoot "$conf/htdocs"
ErrorLog "$conf/logs/error.log"
LoadModule authz_core_module modules/mod_authz_core.so
LoadFile "$ruby"
LoadModule rb_module "$conf/bin/mod_rb_test.so"
LoadModule rb_test_module "$conf/bin/mod_rb_test.so"
RubyApp "$conf/bin/main.rb"
<Location />
    Require all granted
    RubyHandler On
</Location>
<VirtualHost 127.0.0.1:$port>
    ServerName main.test
</VirtualHost>
<VirtualHost 127.0.0.1:$port>
    ServerName a.test
    RubyApp "$conf/bin/app.rb"
    RubyEnv MODRB_T_DIR "$conf/app"
    <Location /modrb-test>
        RubyHandler Off
        SetHandler modrb-test-app
    </Location>
</VirtualHost>
"@
    $httpd = "$HttpdRoot/bin/httpd.exe"
    $ErrorActionPreference = 'Continue' # httpd writes to stderr
    & $httpd -k install -n $Name -f "$conf/httpd.conf" 2>&1 | ForEach-Object { Say "  $_" }
    sc.exe config $Name obj= "NT SERVICE\$Name" start= demand | Out-Null
    $sid = Get-Sid $Name
    icacls.exe $dir /grant "*${sid}:(OI)(CI)RX" | Out-Null
    foreach ($d in 'app', 'run', 'logs') { icacls.exe "$dir\$d" /grant "*${sid}:(OI)(CI)M" | Out-Null }
    # What -k install's look at the config made, as this administrator
    Get-ChildItem "$dir\run", "$dir\logs" | Remove-Item -Recurse -Force
    $since = Get-Date
    $svc = Get-CimInstance Win32_Service -Filter "Name='$Name'"
    if ($svc.StartName -ne "NT SERVICE\$Name") { throw "the service's account is $($svc.StartName)" }

    # --- the start
    $run = Start-It
    Report 'start: the main app and the virtual host''s app answer' ($run.main -and $run.view)
    if (-not $run.view) { throw 'no app: the rest makes no sense' }
    $v = $run.view
    $tree = Get-Tree $run.parent
    Report 'start: httpd, its child, the watcher and the app run as the virtual account' (Test-Accounts $tree) "$((Get-Pids $tree).Count) processes"
    Report-Access 'start' $run.parent $v

    # --- httpd's child killed
    Stop-Process -Id $tree.httpd[0].ProcessId -Force
    $new = Within 30 { $t = Get-Tree $run.parent; if ($t.httpd.Count -eq 1 -and $t.httpd[0].ProcessId -ne $tree.httpd[0].ProcessId) { $t } }
    $w = Wait-Ready
    Report 'crash: httpd''s child killed: the app keeps its processes and its socket' `
        ($new -and $w -and $w.path -eq $v.path -and $w.token -eq $v.token -and $new.watch[0].ProcessId -eq $tree.watch[0].ProcessId -and $new.app[0].ProcessId -eq $tree.app[0].ProcessId)
    Report 'crash: the new child has the same account' ($new -and (Test-Accounts $new))

    # --- an administrator's restart
    $old = Get-Tree $run.parent
    & $httpd -k restart -n $Name 2>&1 | ForEach-Object { Say "  $_" }
    $w = Wait-Ready $v.path
    Report 'restart: the app has a new process and a new socket' ([bool]$w)
    $gone = Within 40 { -not (Get-Alive @($old.httpd[0].ProcessId, $old.watch[0].ProcessId, $old.app[0].ProcessId)) -and (Get-Sockets).Count -eq 1 }
    Report 'restart: the old processes and their socket have gone' ([bool]$gone) (Get-Sockets | Join-String -Separator ' ')
    $tree = Get-Tree $run.parent
    Report 'restart: the new ones run as the virtual account' (Test-Accounts $tree)
    if ($w) { Report-Access 'restart' $run.parent $w }

    # --- stops
    Report-Stop 'stop' $run.parent (Get-Pids $tree)
    Remove-Item "$dir\app\starts"
    Set-Content "$dir\app\plan" 'hang' # its at_exit never ends
    $run = Start-It
    Report 'stop: it starts again' ($run.main -and $run.view)
    Report-Stop 'stop, with an app that won''t' $run.parent (Get-Pids (Get-Tree $run.parent))
    $bad = @(Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Service Control Manager'; StartTime = $since } -ErrorAction SilentlyContinue |
            Where-Object { $_.Level -in 1, 2, 3 -and $_.Message.Contains($Name) })
    Report 'stop: the service manager has no error or warning about it' (-not $bad) ($bad | ForEach-Object { "$($_.Id) $($_.Message)" } | Select-Object -First 2 | Join-String -Separator ' ')

    # --- httpd's parent killed
    Remove-Item "$dir\app\plan", "$dir\app\starts"
    $run = Start-It
    Report 'killed: it starts again' ($run.main -and $run.view)
    $pids = Get-Pids (Get-Tree $run.parent)
    Stop-Process -Id $run.parent -Force
    Report-Nothing 'killed: httpd''s parent' $run.parent $pids 60

    $text = Get-Content "$dir\logs\error.log"
    $bad = @($text | Where-Object { $_ -match 'rb:(crit|alert|emerg)\]' })
    Report 'log: no line above error' (-not $bad -and $text) ($bad | Select-Object -First 1)
} catch {
    Report 'the run' $false "$($_.Exception.Message) (line $($_.InvocationInfo.ScriptLineNumber))"
} finally {
    if ($script:fail -and (Test-Path "$dir\logs\error.log")) {
        Say '--- the last lines of its error log'
        Get-Content "$dir\logs\error.log" -Tail 25 | ForEach-Object { Say "  $_" }
        Say '---'
    }
    $ErrorActionPreference = 'Continue'
    $left = @(Remove-All $Name)
    Report 'end: the service, its directory and its account''s profile are removed' (-not $left) ($left -join ', ')
    $after = Get-Others
    Report "end: $($Others -join ', ') are as they were" ($after -eq $before) $after
    if ($script:fail) { Say "===== service: $script:fail failed" }
    elseif ($script:pass -ne $Expected) { $script:fail = 1; Say "===== service: $script:pass passed, not $Expected" }
    else { Say "===== service: all passed ($script:pass)" }
    Say "log: $Log"
}
exit [int]($script:fail -gt 0)
