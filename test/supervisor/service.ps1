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
# Prints a line before each step, with the most it may take, PASS and FAIL lines
# and "===== service: all passed (N)", or "N failed". Exits 1 on any FAIL. Takes
# about two minutes. What another program, WMI or the service manager is asked
# has a limit as well; past it the run fails, and removes what it made. The log
# of an earlier run is kept, under a name with its time.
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
if (Test-Path $Log) {
    $f = Get-Item $Log
    Move-Item $Log "$($f.DirectoryName)\$($f.BaseName)-$($f.LastWriteTime.ToString('yyyyMMdd-HHmmss'))$($f.Extension)" -Force
}
Set-Content $Log "service.ps1, $(Get-Date -Format s)"
function Say([string]$Text) { Write-Host $Text; Add-Content $Log $Text }
function Report([string]$Name, [bool]$Ok, [string]$Detail = '') {
    if ($Ok) { $script:pass++ } else { $script:fail++ }
    Say "$(if ($Ok) { 'PASS' } else { 'FAIL' }) ${Name}$(if ($Detail) { " : $Detail" })"
}

# --- limits -------------------------------------------------------------------

# Say what comes next. All of it together may take $Limit seconds.
function Step([string]$Text, [double]$Limit) {
    $script:step = $Text
    $script:until = (Get-Date).AddSeconds($Limit)
    Say "... $Text (at most $Limit s)"
}
# What is left for something that may take $Limit seconds itself.
function Get-Left([double]$Limit) {
    $left = ($script:until - (Get-Date)).TotalSeconds
    if ($left -le 0) { throw "'$($script:step)' took longer than its limit" }
    [Math]::Min($left, $Limit)
}
# Until the block gives something, or the limit in seconds: $null.
function Within([double]$Limit, [scriptblock]$Block) {
    $Limit = Get-Left $Limit
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $next = 10
    do {
        $r = & $Block
        if ($r) { return $r }
        if ($sw.Elapsed.TotalSeconds -ge $next) { Say "    still waiting after $next s"; $next += 10 }
        Start-Sleep -Milliseconds 100
    } while ($sw.Elapsed.TotalSeconds -lt $Limit)
}
# Another program, its output as lines. Past the limit it is ended: an error.
function Invoke-Program([double]$Limit, [string]$File, [string[]]$Arguments) {
    $Limit = Get-Left $Limit
    $info = [Diagnostics.ProcessStartInfo]::new($File)
    foreach ($a in $Arguments) { $info.ArgumentList.Add($a) }
    $info.UseShellExecute = $false
    $info.CreateNoWindow = $true
    $info.RedirectStandardInput = $info.RedirectStandardOutput = $info.RedirectStandardError = $true
    $p = [Diagnostics.Process]::Start($info)
    try {
        $p.StandardInput.Close()
        $text = $p.StandardOutput.ReadToEndAsync(), $p.StandardError.ReadToEndAsync()
        $sw = [Diagnostics.Stopwatch]::StartNew()
        # In short waits, so that Ctrl+C is noticed
        while (-not $p.WaitForExit(100)) {
            if ($sw.Elapsed.TotalSeconds -ge $Limit) {
                $p.Kill($true)
                throw "$(Split-Path $File -Leaf) $($Arguments | Select-Object -First 2) took longer than $([Math]::Round($Limit)) s"
            }
        }
        # Something it started may still hold its output
        foreach ($t in $text) { if ($t.Wait(2000)) { $t.Result -split '\r?\n' | Where-Object { $_ } } }
    } finally { $p.Dispose() }
}
function Invoke-Sc([string[]]$Arguments) { Invoke-Program 40 "$env:SystemRoot\System32\sc.exe" $Arguments }
function Invoke-Icacls([string[]]$Arguments) { Invoke-Program 30 "$env:SystemRoot\System32\icacls.exe" $Arguments }
function Invoke-Curl([string[]]$Arguments) { Invoke-Program 15 "$env:SystemRoot\System32\curl.exe" (@('-s', '-m', '10') + $Arguments) }
# A block that may hang inside PowerShell, in a runspace of its own: it has only
# its arguments, and any error in it is one here. Past the limit it is left behind.
$script:space = $null
function Invoke-Limited([string]$What, [double]$Limit, [scriptblock]$Block, [object[]]$Arguments = @()) {
    $Limit = Get-Left $Limit
    if (-not $script:space) {
        $script:space = [runspacefactory]::CreateRunspace()
        $script:space.Open()
        $script:space.SessionStateProxy.SetVariable('ErrorActionPreference', 'Stop')
    }
    $ps = [powershell]::Create()
    $ps.Runspace = $script:space
    [void]$ps.AddScript($Block.ToString(), $true)
    foreach ($a in $Arguments) { [void]$ps.AddArgument($a) }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $run = $ps.BeginInvoke()
    $done = $false
    try {
        while (-not $run.AsyncWaitHandle.WaitOne(100)) {
            if ($sw.Elapsed.TotalSeconds -ge $Limit) { throw "$What took longer than $([Math]::Round($Limit)) s" }
        }
        $done = $true
        try { $ps.EndInvoke($run) } catch { throw "${What}: $($_.Exception.GetBaseException().Message)" }
    } finally {
        if ($done) { $ps.Dispose() } else { [void]$ps.BeginStop($null, $null); $script:space = $null }
    }
}
function Get-Wmi([string]$Class, [string]$Filter = '') {
    Invoke-Limited "WMI, $Class" 30 {
        param($Class, $Filter)
        $a = if ($Filter) { @{ Filter = $Filter } } else { @{} }
        Get-CimInstance $Class -OperationTimeoutSec 25 @a
    } $Class, $Filter
}

Add-Type -TypeDefinition @'
using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Security.Principal;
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

    [StructLayout(LayoutKind.Sequential)]
    struct WtsProcess { public uint Session, Id; public IntPtr Name, Sid; }
    [DllImport("wtsapi32", SetLastError = true)]
    static extern bool WTSEnumerateProcessesW(IntPtr server, uint reserved, uint version, out IntPtr list, out uint count);
    [DllImport("wtsapi32")]
    static extern void WTSFreeMemory(IntPtr list);

    // Every process's account by process id, "" where Windows doesn't say. One
    // call for all: WMI's GetOwnerSid takes most of a second for each.
    public static Dictionary<int, string> Owners() {
        IntPtr list;
        uint count;
        if (!WTSEnumerateProcessesW(IntPtr.Zero, 0, 1, out list, out count)) throw new Win32Exception(Marshal.GetLastWin32Error());
        try {
            var owners = new Dictionary<int, string>();
            for (int i = 0; i < count; i++) {
                var p = Marshal.PtrToStructure<WtsProcess>(list + i * Marshal.SizeOf<WtsProcess>());
                owners[(int)p.Id] = p.Sid == IntPtr.Zero ? "" : new SecurityIdentifier(p.Sid).Value;
            }
            return owners;
        } finally { WTSFreeMemory(list); }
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
    $text = "$(Invoke-Sc 'showsid', $Name)"
    if ($text -notmatch 'S-1-5-80(-\d+){5}(?![\d-])') { throw "no service SID for ${Name}: $text" }
    $Matches[0]
}
function Get-Owners { Invoke-Limited 'the accounts of all processes' 30 { [ModrbObject]::Owners() } }
function Get-OwnerSid([int]$Id, $Owners) {
    if ($Owners[$Id]) { return $Owners[$Id] }
    $sid = Invoke-Limited "the account of process $Id" 15 {
        param($Id)
        try {
            (Get-CimInstance Win32_Process -Filter "ProcessId=$Id" -OperationTimeoutSec 10 |
                Invoke-CimMethod -MethodName GetOwnerSid -OperationTimeoutSec 10).Sid
        } catch { 'unknown' }
    } $Id
    if ($sid) { "$sid" } else { 'unknown' }
}
# The ids of the processes that run as this account
function Get-Own([string]$Sid) {
    $owners = Get-Owners
    $ask = @($owners.Keys | Where-Object { $_ -notin 0, 4 -and -not $owners[$_] }) # 0, 4: the system's own
    if ($ask) { Say "    asking WMI about $($ask.Count) of $($owners.Count) processes, most of a second each" }
    $sw = [Diagnostics.Stopwatch]::StartNew()
    $asked = 0
    @($owners.Keys | Where-Object { $owners[$_] -eq $Sid }) + @($ask | Where-Object {
            if ($sw.Elapsed.TotalSeconds -ge 10) { Say "    $asked asked"; $sw.Restart() }
            $asked++
            (Get-OwnerSid $_ $owners) -eq $Sid
        })
}
# Running, Stopped, ...; '' if there is no such service
function Get-State([string]$Name) {
    "$(Invoke-Limited "the state of $Name" 20 { param($Name) Get-Service -Name $Name -ErrorAction SilentlyContinue | ForEach-Object { "$($_.Status)" } } $Name)"
}
function Test-Service([string]$Name) { [bool](Get-State $Name) }

# One step of removing: an error in it, a limit too, doesn't stop the others.
function Invoke-Removal([string]$Text, [double]$Limit, [scriptblock]$Block) {
    try {
        Step "remove: $Text" $Limit
        & $Block | Out-Null
    } catch { $script:trouble += "${Text}: $($_.Exception.Message)" }
}
# Everything of one run. Gives what it couldn't remove.
function Remove-All([string]$Name) {
    $dir = Get-Dir $Name
    $script:trouble = @()
    # Without the account's SID nothing says which processes and which profile are
    # its own: then none is touched, and that is reported as left.
    $sid = ''
    $why = 'no SID'
    Step "remove: the SID of NT SERVICE\$Name" 45
    try { $sid = [string](Get-Sid $Name) } catch { $why = $_.Exception.Message }
    $known = $sid -match '^S-1-5-80(-\d+){5}$'
    Invoke-Removal "stop $Name" 110 {
        if (Test-Service $Name) {
            Invoke-Sc 'stop', $Name
            Within 60 { (Get-State $Name) -eq 'Stopped' }
        }
    }
    # Whatever still runs as its account, which no other service has
    if ($known) {
        Invoke-Removal 'processes that still run as its account' 900 {
            Get-Own $sid | ForEach-Object { Stop-Process -Id $_ -Force -ErrorAction SilentlyContinue }
        }
    }
    Invoke-Removal "delete $Name" 70 {
        if (Test-Service $Name) {
            Invoke-Sc 'delete', $Name
            Within 20 { -not (Test-Service $Name) }
        }
    }
    # Windows makes a profile for the account as the service starts
    if ($known) {
        Invoke-Removal "its account's profile" 90 {
            Within 30 {
                Invoke-Limited 'removing the profile' 60 {
                    param($Sid)
                    $p = Get-CimInstance Win32_UserProfile -Filter "SID='$Sid'" -OperationTimeoutSec 25
                    if ($p) { $p | Remove-CimInstance -OperationTimeoutSec 25 -ErrorAction SilentlyContinue }
                } $sid
                -not (Get-Wmi Win32_UserProfile "SID='$sid'")
            }
        }
    }
    Invoke-Removal $dir 60 {
        Within 20 {
            Invoke-Limited "removing $dir" 40 {
                param($Dir)
                if (Test-Path $Dir) { Remove-Item -Recurse -Force $Dir -ErrorAction SilentlyContinue }
            } $dir
            -not (Test-Path $dir)
        }
    }
    Step 'remove: look for what is left' 60
    @(
        $script:trouble
        try {
            if (Test-Service $Name) { "the service $Name" }
            if (Test-Path "HKLM:\SYSTEM\CurrentControlSet\Services\$Name") { "the registry key of $Name" }
            if (-not $known) { "the processes and the profile of NT SERVICE\$Name, not touched ($why)" }
            elseif (Get-Wmi Win32_UserProfile "SID='$sid'") { "the profile of NT SERVICE\$Name" }
            if (Test-Path $dir) { $dir }
        } catch { "not known: $($_.Exception.Message)" }
    )
}

# --- what it asks -------------------------------------------------------------

# The handler modrb-test-app of the test build: what httpd's child has.
function Get-View {
    $text = (Invoke-Curl '-H', 'Host: a.test', "http://127.0.0.1:$port/modrb-test") -join "`n"
    $v = @{}
    [regex]::Matches($text, '(?m)^(\w+) (.*?)\r?$') | ForEach-Object { $v[$_.Groups[1].Value] = $_.Groups[2].Value }
    $v
}
# The app itself, over its socket.
function Test-App($View) {
    $env:MODRB_HOST_PATH = '/get'
    [bool]((Invoke-Program 20 "$Build\modrb_host_test.exe" $View.path, $View.token, 'get') -match 'PASS')
}
function Wait-Ready([string]$NotPath = '') {
    Within 40 { $v = Get-View; if ($v.state -eq '2' -and $v.path -ne $NotPath -and (Test-App $v)) { $v } }
}
function Get-Parent { [int](Get-Wmi Win32_Service "Name='$Name'").ProcessId }
# The processes under httpd's parent: @{ httpd; modrb_watch; modrb_host }
function Get-Tree([int]$Parent) {
    $all = Get-Wmi Win32_Process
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
    $owners = Get-Owners
    $bad = @($l | Where-Object { $_.SessionId -ne 0 -or (Get-OwnerSid $_.ProcessId $owners) -ne $sid })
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
    Invoke-Sc 'stop', $Name | Out-Null
    $stopped = Within 90 { (Get-State $Name) -eq 'Stopped' }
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
    Invoke-Sc 'start', $Name | Out-Null
    $v = Wait-Ready
    $main = Within 30 { (Invoke-Curl '-H', 'Host: main.test', "http://127.0.0.1:$port/") -eq 'main app' }
    @{ view = $v; main = [bool]$main; parent = Get-Parent }
}
function Get-Others {
    @($Others | ForEach-Object { Get-Wmi Win32_Service "Name='$_'" } | ForEach-Object { "$($_.Name) $($_.State) $($_.ProcessId)" }) -join ', '
}

# --- the run ------------------------------------------------------------------

# What an earlier run left, if its window was closed
Step 'look for services left by an earlier run' 30
foreach ($n in @(Invoke-Limited 'the list of services' 25 { param($Pattern) Get-Service -ErrorAction SilentlyContinue | Where-Object Name -Match $Pattern | ForEach-Object Name } $Pattern)) {
    Say "removing $n, left by an earlier run"
    $old = "$(Get-Dir $n)\logs\error.log"
    if (Test-Path $old) {
        $keep = "$(Split-Path $Log)\$n-error.log"
        Copy-Item $old $keep
        Say "  its error log is kept: $keep"
    }
    Remove-All $n | ForEach-Object { Say "  could not remove $_" }
}

$Build = (Resolve-Path $Build).Path
$HttpdRoot = (Resolve-Path $HttpdRoot).Path.Replace('\', '/')
$ruby = (Get-ChildItem "$RubyRoot\bin\*-ruby*.dll" | Select-Object -First 1).FullName.Replace('\', '/')
$Name = 'modrb-test-' + [guid]::NewGuid().ToString('N').Substring(0, 8)
$dir = Get-Dir $Name
$conf = $dir.Replace('\', '/')
$listener = [Net.Sockets.TcpListener]::new([Net.IPAddress]::Loopback, 0)
$listener.Start(); $port = $listener.LocalEndpoint.Port; $listener.Stop()
Step 'look at the other services' 100
$before = Get-Others
Say "$Name, 127.0.0.1:$port, $dir"
Say "others: $before"

try {
    # --- make it
    Step 'make the directory and the service' 200
    New-Item -ItemType Directory $dir | Out-Null
    # Nobody but Administrators and SYSTEM; the account is added below
    Invoke-Icacls $dir, '/inheritance:r', '/grant', '*S-1-5-32-544:(OI)(CI)F', '*S-1-5-18:(OI)(CI)F' | Out-Null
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
    $ErrorActionPreference = 'Continue'
    Invoke-Program 60 $httpd '-k', 'install', '-n', $Name, '-f', "$conf/httpd.conf" | ForEach-Object { Say "  $_" }
    Invoke-Sc 'config', $Name, 'obj=', "NT SERVICE\$Name", 'start=', 'demand' | Out-Null
    $sid = Get-Sid $Name
    Invoke-Icacls $dir, '/grant', "*${sid}:(OI)(CI)RX" | Out-Null
    foreach ($d in 'app', 'run', 'logs') { Invoke-Icacls "$dir\$d", '/grant', "*${sid}:(OI)(CI)M" | Out-Null }
    # What -k install's look at the config made, as this administrator
    Get-ChildItem "$dir\run", "$dir\logs" | Remove-Item -Recurse -Force
    $since = Get-Date
    $svc = Get-Wmi Win32_Service "Name='$Name'"
    if ($svc.StartName -ne "NT SERVICE\$Name") { throw "the service's account is $($svc.StartName)" }

    # --- the start
    Step 'start the service and wait for both apps' 120
    $run = Start-It
    Report 'start: the main app and the virtual host''s app answer' ($run.main -and $run.view)
    if (-not $run.view) { throw 'no app: the rest makes no sense' }
    $v = $run.view
    Step 'look at the accounts and at who has access' 90
    $tree = Get-Tree $run.parent
    Report 'start: httpd, its child, the watcher and the app run as the virtual account' (Test-Accounts $tree) "$((Get-Pids $tree).Count) processes"
    Report-Access 'start' $run.parent $v

    # --- httpd's child killed
    Step 'kill httpd''s child and wait for the next one' 150
    Stop-Process -Id $tree.httpd[0].ProcessId -Force
    $new = Within 30 { $t = Get-Tree $run.parent; if ($t.httpd.Count -eq 1 -and $t.httpd[0].ProcessId -ne $tree.httpd[0].ProcessId) { $t } }
    $w = Wait-Ready
    Report 'crash: httpd''s child killed: the app keeps its processes and its socket' `
        ($new -and $w -and $w.path -eq $v.path -and $w.token -eq $v.token -and $new.watch[0].ProcessId -eq $tree.watch[0].ProcessId -and $new.app[0].ProcessId -eq $tree.app[0].ProcessId)
    Report 'crash: the new child has the same account' ($new -and (Test-Accounts $new))

    # --- an administrator's restart
    Step 'restart it and wait for the old processes to go' 240
    $old = Get-Tree $run.parent
    Invoke-Program 60 $httpd '-k', 'restart', '-n', $Name | ForEach-Object { Say "  $_" }
    $w = Wait-Ready $v.path
    Report 'restart: the app has a new process and a new socket' ([bool]$w)
    $gone = Within 40 { -not (Get-Alive @($old.httpd[0].ProcessId, $old.watch[0].ProcessId, $old.app[0].ProcessId)) -and (Get-Sockets).Count -eq 1 }
    Report 'restart: the old processes and their socket have gone' ([bool]$gone) (Get-Sockets | Join-String -Separator ' ')
    $tree = Get-Tree $run.parent
    Report 'restart: the new ones run as the virtual account' (Test-Accounts $tree)
    if ($w) { Report-Access 'restart' $run.parent $w }

    # --- stops
    Step 'stop it' 160
    Report-Stop 'stop' $run.parent (Get-Pids $tree)
    Remove-Item "$dir\app\starts"
    Set-Content "$dir\app\plan" 'hang' # its at_exit never ends
    Step 'start it again, with an app that won''t stop' 120
    $run = Start-It
    Report 'stop: it starts again' ($run.main -and $run.view)
    Step 'stop it with that app' 160
    Report-Stop 'stop, with an app that won''t' $run.parent (Get-Pids (Get-Tree $run.parent))
    Step 'read the service manager''s events' 60
    $bad = @(Invoke-Limited 'reading the event log' 50 {
            param($Since, $Name)
            Get-WinEvent -FilterHashtable @{ LogName = 'System'; ProviderName = 'Service Control Manager'; StartTime = $Since } -ErrorAction SilentlyContinue |
                Where-Object { $_.Level -in 1, 2, 3 -and $_.Message.Contains($Name) } | ForEach-Object { "$($_.Id) $($_.Message)" }
        } $since, $Name)
    Report 'stop: the service manager has no error or warning about it' (-not $bad) ($bad | Select-Object -First 2 | Join-String -Separator ' ')

    # --- httpd's parent killed
    Remove-Item "$dir\app\plan", "$dir\app\starts"
    Step 'start it a third time' 120
    $run = Start-It
    Report 'killed: it starts again' ($run.main -and $run.view)
    Step 'kill httpd''s parent and wait for the rest to go' 100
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
    Step 'look at the other services again' 100
    $after = try { Get-Others } catch { $_.Exception.Message }
    Report "end: $($Others -join ', ') are as they were" ($after -eq $before) $after
    if ($script:fail) { Say "===== service: $script:fail failed" }
    elseif ($script:pass -ne $Expected) { $script:fail = 1; Say "===== service: $script:pass passed, not $Expected" }
    else { Say "===== service: all passed ($script:pass)" }
    Say "log: $Log"
}
exit [int]($script:fail -gt 0)
