# Installing mod_rb on Windows

The paths in these docs are an example layout, not a requirement: `C:\opt`
for software (`C:\opt\httpd\2.4` for httpd, `C:\opt\ruby\4.0.9` for Ruby),
`C:\etc` for configuration, `C:\var` for logs and `C:\srv` for apps.

## Prerequisites

- **Apache httpd 2.4, x64, built with MSVC,** with its `include\` and `lib\`
  folders (`libhttpd.lib`, `libapr-1.lib`, `libaprutil-1.lib`). A source
  build with CMake has them. mod_rb is tested with httpd 2.4.69 built from
  source.
- **Ruby 4.0, x64, built with MSVC** (the `x64-mswin64_140` platform), with
  its headers and import library. `ruby -e "puts RUBY_PLATFORM"` must print
  `x64-mswin64_140`. Only this build is tested. RubyInstaller's builds are
  MinGW and are not supported.
- **Visual Studio 2022 with the MSVC 14.44 toolset.** Ruby 4.0.9's headers
  need it: an older toolset (14.38, for example) fails to compile them. Open
  an "x64 Native Tools" prompt for 14.44, or load it with
  `vcvars64.bat -vcvars_ver=14.44`.
- **CMake 3.20 or later and Ninja** (both ship with Visual Studio).

## Build

From a developer prompt for x64 and MSVC 14.44, in the source folder:

```powershell
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo `
      -DRUBY_ROOT=C:/opt/ruby/4.0.9 -DHTTPD_ROOT=C:/opt/httpd/2.4
cmake --build build
```

- `RUBY_ROOT` is the Ruby install prefix. Ruby's header and library paths
  come from that Ruby's `RbConfig`.
- `HTTPD_ROOT` is httpd's install prefix.
- Builds inside the source folder are refused; use a separate build folder.
- The output is `build\mod_rb.so` (no `lib` prefix, and `.so` as for every
  httpd module) and the programs for
  [an app in a virtual host](directives.md#an-app-in-a-virtual-host),
  `build\modrb_host.exe` and `build\modrb_watch.exe`.

Checks:

```powershell
dumpbin /nologo /exports build\mod_rb.so            # rb_module only
(Get-Item build\mod_rb.so).VersionInfo.ProductVersion  # e.g. 0.13.0-dev r72
```

The version shows the release (`1.0.0`) or a development build with its
Subversion revision.

## Install

`cmake --install` copies `mod_rb.so`, `modrb_host.exe` and `modrb_watch.exe`
into `HTTPD_ROOT\modules` (`CMAKE_INSTALL_PREFIX` is not used). Keep the three
together, from the same build: mod_rb looks for the two programs beside itself. A
running httpd keeps the module loaded, and an app in a virtual host its programs,
so stop every httpd service that loads it first, and start them again afterwards.
From an elevated developer PowerShell (cmake on PATH):

```powershell
Stop-Service httpd
try {
    cmake --install build
    if ($LASTEXITCODE) { throw 'install failed' }
} finally {
    Start-Service httpd
    Get-Service httpd
}
foreach ($f in 'mod_rb.so', 'modrb_host.exe', 'modrb_watch.exe') {
    (Get-FileHash build\$f).Hash -eq (Get-FileHash C:\opt\httpd\2.4\modules\$f).Hash
}
```

The last lines must print `True` three times. Use your own service names; check
each service's config with `httpd.exe -t -f <its config>` before starting it.

## Load it

```apache
# The service account doesn't have Ruby on PATH: load Ruby's DLL first.
LoadFile   "C:/opt/ruby/4.0.9/bin/x64-vcruntime140-ruby400.dll"
LoadModule rb_module modules/mod_rb.so

RubyApp    "C:/srv/myapp/config.ru"
RubyAppDir "C:/srv/myapp"

<Location "/myapp">
    RubyHandler On
    Require all granted
</Location>
```

- **The DLL's name** comes from `ruby -e "puts RbConfig::CONFIG['LIBRUBY_SO']"`.
- **httpd needs `SystemRoot`** in its environment. A service has it; a
  console started with a stripped environment fails with AH00141.
- **The directives** are described in [directives.md](directives.md).
- **Several apps:** [virtual-hosts.md](virtual-hosts.md) has a complete example.

## First run

1. Check the config with `httpd.exe -t -f C:\path\to\httpd.conf`.
2. Start httpd. The error log shows, from the parent:

   ```
   mod_rb 0.13.0-dev (r72), built <date> with MSVC <version>
   mod_rb: Ruby API 4.0.0, runtime 4.0.9
   ```

   and from the child (the first line only with `RubyEnv`/`RubyPassEnv`,
   and it gives a count, never names or values):

   ```
   mod_rb: environment set: 3 variables
   mod_rb: working directory set to C:/srv/myapp (RubyAppDir)
   mod_rb: large request bodies are spooled to ... (RubyTempDir)
   mod_rb: config.ru mode: C:/srv/myapp/config.ru; Gemfile: ...; working directory: ...
   mod_rb: loaded app from C:/srv/myapp/config.ru
   mod_rb: 4 worker threads
   ```

3. Request `/myapp/`.

If the app fails to load, the error log has the exception and its backtrace,
and every request answers 503 until the cause is fixed and httpd restarted.

For running it as a service in production, see
[deployment.md](deployment.md).
