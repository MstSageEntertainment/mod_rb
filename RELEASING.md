# Releasing mod_rb

mod_rb is kept in Subversion. In the commands below, `^/` is the repository
root.

## Version scheme

- **`src/version.h`** is the one place the version is set
  (`MODRB_VERSION_MAJOR`, `_MINOR`, `_PATCH`, `MODRB_VERSION_SUFFIX`).
- **The revision:** at every build, `cmake/revision.cmake` adds the
  Subversion revision of the source tree to `build/modrb_build.h`:
  - `64`: a clean single revision;
  - `64M`: local changes;
  - `63:64`: a mixed working copy;
  - `unknown`: an export, or no `svnversion`.
- **A `-dev` suffix** marks a development build, never a release; the
  revision tells such builds apart. Only a tag has no suffix.
- **Semantic versioning:** after v1.0.0, MAJOR for breaking changes, MINOR
  for new features (performance work included), PATCH for fixes only.
- **Before v1.0.0** the version is `0.y.z`:
  - y counts the finished items of the v1 gate (the list of what v1 must
    have);
  - z stays 0, because a patch fixes a released version;
  - trunk carries the coming minor with `-dev` (`0.13.0-dev` while the
    13th item is open);
  - when that item is finished, trunk is released and tagged as `0.y.0`
    ([below](#releasing-a-0y-version-before-v100));
  - v1.0.0 is tagged once the whole gate is met.

  Versions before `0.13.0` were never tagged, and no tags are made for them
  afterwards.

The version shows in three places. It is never in the `Server` header,
because httpd's default `ServerTokens Full` would advertise it to every
client.

- **The startup notice** in the error log, from the parent:
  `mod_rb 0.13.0-dev (r72), built <date> with <compiler>`.
- **`ModRb::VERSION` and `ModRb::REVISION`:** frozen Strings, defined before
  the app loads.
- **On Windows, the DLL's version resource:**
  - FileVersion and ProductVersion `0.13.0-dev r72`;
  - numeric `0.13.0.72`;
  - flags: prerelease for a suffix, private build for a modified, mixed or
    unknown tree.

## Branches

**Until v1.0.0** everything is committed to trunk, at the next `0.y.0-dev`.
The `0.y.0` tags are copied from trunk.

**After v1.0.0:**

- `trunk`: production releases only. It holds the last released version
  (`1.0.0`), or the next patch with `-dev` (`1.0.1-dev`) while a fix is being
  prepared.
- `branches/develop`: active development, at the next feature release with
  `-dev` (`1.1.0-dev`).
- `branches/features/<name>`: one branch per piece of work, copied from
  develop and merged back into it.
- `tags/vX.Y.Z`: copied from trunk only, never changed afterwards.

## The release check

`test/release-check.ps1` is the gate for every tag:

```powershell
pwsh -File test\release-check.ps1 [-Only s,...] [-Skip s,...] [-NoWsl] [-AllowDirty] [-Tag] [-Out DIR] [-Fns DIR]
```

`-Fns` names the folder that holds `vsdev.ps1`, the script that sets up the
MSVC environment; without it, the `MODRB_FNS` environment variable is used.
If neither leads to a `vsdev.ps1`, the check stops before its first step.

It runs these steps, one at a time:

| Step | What it checks |
|---|---|
| preflight | a clean working copy and the toolchain; with `-Tag`, also no version suffix and a single clean revision |
| build | no warnings; the DLL's ProductVersion matches `version.h` and `svnversion` |
| wire | the wire codec's test program (`modrb_wire_test`) passes, built on Windows and on Linux with no warnings |
| host | the app process's tests (`modrb_host`, `test/host/rows.rb`) pass on Windows and on Linux; without the load tests, which run only with `--load SECS` |
| host-asan | the same tests pass on Linux with AddressSanitizer and it reports nothing; without `slow-client`, a 150 s pause, and without the memory limits, which would measure AddressSanitizer itself |
| watch | `modrb_watch`'s tests (`test/watch/rows.rb`) pass on Windows and on Linux, there also with AddressSanitizer: the app is started again after every kind of end, at the documented delays, until it is given up; nothing it started is left before the next start or at the end; the startup input, another build of `modrb_host` and the end of httpd's parent; and no secret in an environment block, a command line or the log. On Windows also: the messages of httpd's parent, malformed ones too; the app stays while an httpd child of its generation lives; no child can leave the job object; no handle but the intended ones reaches the app; and no handle is lost in 50 restarts |
| format | the sources, the app process's test programs and the module's test build match `.clang-format` |
| boundary | the Ruby C API stays in `rb_vm.c` and `rb_rack.c`; the core (`rb_vm.c`, `rb_rack.c`, `req_queue.c`, through `modrb_core.h`) reaches no httpd header and uses no httpd name or symbol; `wire.c` is plain C, with no Ruby, httpd or APR name; the app process's own files (`host_*.c` but `host_httpd.c`, and `wire_sock.c`) reach no Ruby or httpd header, name or symbol, and `modrb_host` does not need `libhttpd`; `modrb_watch` has nothing of Ruby, httpd or APR and needs only libc, on Windows only the system's and the C runtime's DLLs; the supervisor (`app_sup*.c`) and the handoff (`app_conn.c`) reach no Ruby header, name or symbol |
| exports | the module exports `rb_module` only |
| config | `httpd -t` on generated configs: a `RubyPassEnv` source written as `${...}` or undefined, or a `RubyEnv`/`RubyPassEnv` name written as `${...}`, is refused without printing the value; the correct form passes; a started instance logs a count of variables, never a name |
| passenv | which value a `RubyPassEnv` line gets, and when it is refused: in a `<VirtualHost>` the value its source has at that line, unless another virtual host set it; in the main config the last one in the whole config, unless a virtual host has an app; also in included files, containers and macros, with names in another case, from `.htaccess`, after a graceful restart, and never printed or shown by mod_info; on Windows, that a name or value over its length limit is refused and one at the limit reaches the app; on Windows and on Linux, through `mod_rb_test.so`. The mod_dotenv tests use httpd's own copy, or `-DotEnv`/`-DotEnvLinux`; without one of the kind a test needs (one that tells `Define` where its line stands, or an older one) they say SKIP |
| vhostapp | a `RubyApp` in a `<VirtualHost>`: which directives it takes there, what it gets from the main config, what is refused, and that its locations are answered by it, never by the main config's app; on Windows and on Linux |
| appprocess | what mod_rb needs to start a virtual host's app: `cmake --install` puts `modrb_host` and `modrb_watch` beside `mod_rb.so`, mod_rb finds it there and nowhere else, and a missing one is a config error only when a `<VirtualHost>` has an app; the environment built for it is exactly the documented list plus the app's `RubyEnv`, holds no `RubyPassEnv` value, and a real `modrb_host` starts with it; on Windows and on Linux |
| supervisor | httpd's parent and the processes of its virtual hosts' apps (`test/supervisor`), on Windows and on Linux, there under event and prefork: each app gets its own process and variables, nothing starts under `httpd -t`; the app or its watcher killed, exit codes that would end httpd, a failed load and the sixth failure, while the other apps answer; restarts with a request running, SIGHUP, stop, a killed parent, `httpd -X` and mod_rb taken out of the config leave no process and no socket file behind; a watcher that hangs doesn't hold httpd up; httpd's children can't write an app's state; and no secret in a command line, an environment block, a file or the log. On Windows also: the apps keep their processes over a crash of the main app and over an abort, unless a setting or a variable's value changed; restarts while a child is starting; no handle too many in a watcher, an app or httpd's child, and none lost in 50 restarts; a live socket file is never removed |
| handoff | requests to a virtual host's app (`test/handoff/rows.rb`), on Windows and on Linux, there under event and prefork: the same answers as from the same app in the main config, uploads, streams and files too, with the same log lines for files; no file from a `RubySendfileRoot` set outside its virtual host; a stream that a graceful restart doesn't cut; 503 only while nothing was sent, 502 and 504 after that, each with the app called at most once; a process that ends while it is sent the request body; a client that has gone; and no token or secret in the logs |
| applog | the log lines of virtual hosts' apps (`test/applog/rows.rb`), on Windows and on Linux, there under event and prefork: each in its own virtual host's log and in no other, the same text as from the main config's app, what an app wrote just before its end, `RubyOutputLevel` against `LogLevel`; and a log program: entries that can't mix, one that reads nothing, one that httpd has ended; on Linux syslog, read back from the journal: facility, tag, level and process id; no token or secret in the logs |
| abort | how an httpd child ends when the main config's app ends its Ruby VM and when httpd stops or restarts (`test/abort/rows.rb`), on Windows and on Linux, there under event and prefork, and under worker what differs: also with an `at_exit` that never returns, the child ends within its limit, a new one serves, and one abort is counted. On Linux with threads: a slow download is finished, one that takes too long is cut with a log line; under event an idle connection doesn't delay the new child, and connections of every kind are counted once |
| rows-vhost | every row of the test app, heavy ones too, against it as a virtual host's app (`test/vhost/rows.rb`), with the main app's config lines moved into the `<VirtualHost>`; on Windows and on Linux, there under event and prefork; a row that wasn't tested is a failure, unless the script lists it with the reason |
| rows-win | the test app's rows on Windows, plus the startup version line |
| file-win | the test app loaded as a Ruby file (`-D FILE_MODE`) on a subset of the rows: each passes, the log names the Ruby file and shows no config.ru-mode line, and the app's own Gemfile is the one in use |
| lint-win | the rows under `Rack::Lint` |
| crash-win | crash counting on Windows; the counter directory refused as a junction, and a held lock waited for 10 s at most |
| handles-win | 20 workers killed on the Windows fixture leave no handle to a thread that has ended |
| linux-event, linux-prefork | the rows on Linux under both MPMs |

Then it prints a `sudo` command for `test/rails/check/linux-root.sh`: the
Linux rows with a root parent and an unprivileged `User`, under both MPMs, and
the account of a virtual host's app, its watcher and its socket. Its row with a
`.env` that only root can read needs a mod_dotenv: `-DotEnvLinux` puts it into
the command.
Run that command, then feed its output back:

```powershell
pwsh -File test\release-check.ps1 -RootResult <file>
```

This also checks that the root run was made on the same revision. The exit
codes:

- 0: every step passed;
- 1: any step failed;
- 2: only the root run is missing.

`test/supervisor/service.ps1` is run by hand after a change to the supervisor on
Windows, from an elevated PowerShell. It makes a service of its own under a virtual
account, checks the accounts, who may open the sockets and the shared memory, a
restart and the stops, and removes everything again:

```powershell
pwsh -NoProfile -File test\supervisor\service.ps1
```

The release check assumes the project's test machine: a WSL distribution named
`archlinux` for the Linux steps, results under `C:\var\log\mod_rb-release\`,
and a machine-wide timing lock. Adjust those before using it elsewhere.

## Releasing a 0.y version (before v1.0.0)

When a v1 gate item is finished, after its last commit:

1. **Set the version:** in `src/version.h`, drop the suffix (`""`), so
   `0.13.0-dev` becomes `0.13.0` when the 13th item closes; commit
   "Version 0.13.0".
2. **Release check** on that revision: `release-check.ps1 -Tag`, then the
   root run and `-RootResult`. Every step must pass; keep the run's results
   folder.
3. **Tag:**

   ```
   svn copy ^/trunk@<rev> ^/tags/v0.13.0 -m "Tag v0.13.0"
   ```

4. **Trunk:** set the next minor with `-dev` (`0.14.0-dev`); commit "Trunk
   is 0.14.0-dev".
5. **Record** the tag, its revision, the release-check folder and each
   platform's module hash.

The item that completes the gate is released as v1.0.0 instead (below).

## Tagging v1.0.0 (from trunk, once)

1. **Set the version:** in `src/version.h`, `MODRB_VERSION_MAJOR 1`,
   `_MINOR 0`, `_PATCH 0` and `MODRB_VERSION_SUFFIX ""`; commit
   "Version 1.0.0".
2. **Release check** on that revision: `release-check.ps1 -Tag`, then the
   root run and `-RootResult`. Every step must pass; keep the run's results
   folder.
3. **Tag:**

   ```
   svn copy ^/trunk@<rev> ^/tags/v1.0.0 -m "Tag v1.0.0"
   ```

4. **Open develop:**

   ```
   svn copy ^/trunk ^/branches/develop -m "Branch develop from v1.0.0"
   svn switch ^/branches/develop
   ```

   Set the version to `1.1.0-dev`; commit "develop is 1.1.0-dev". Trunk
   stays at `1.0.0`.
5. **Record** the tag, its revision, the release-check folder and each
   platform's module hash.

## Day-to-day work after v1.0.0

1. **Start a piece of work:**

   ```
   svn copy ^/branches/develop ^/branches/features/<name> -m "Feature <name> from develop"
   svn switch ^/branches/features/<name>
   ```

   Commit there. While the branch lives, keep it current with
   `svn merge ^/branches/develop`.
2. **When it is done,** in a develop working copy:
   - `svn merge ^/branches/features/<name>`;
   - build, run the release check;
   - commit "Merge feature <name> into develop";
   - `svn delete ^/branches/features/<name>`.
3. **Small changes** that need no branch may go straight to develop.

## A feature release (e.g. 1.1.0)

1. **Merge develop into trunk:** in a trunk working copy,
   `svn merge ^/branches/develop`. In `src/version.h` take the release
   version, `1.1.0` with suffix `""`. Commit "Merge develop into trunk for
   1.1.0".
2. **Release check** on that trunk revision: `-Tag` plus the root run. Every
   step must pass.
3. **Tag:** `svn copy ^/trunk@<rev> ^/tags/v1.1.0 -m "Tag v1.1.0"`.
4. **Develop:** set `1.2.0-dev` on develop; commit. Record as for v1.0.0.

## A fix to a release (e.g. 1.0.1)

1. **On trunk** (or a short branch copied from trunk and merged back into
   it): set `1.0.1-dev` first, make the fix, build and check, commit.
2. **Release:**
   - set the suffix to `""` (`1.0.1`); commit "Version 1.0.1";
   - `release-check.ps1 -Tag` plus the root run;
   - `svn copy ^/trunk@<rev> ^/tags/v1.0.1 -m "Tag v1.0.1"`.
3. **Merge back into develop:** in a develop working copy,
   `svn merge ^/trunk` (or `-c` the fix's revisions). Keep develop's own
   version in `src/version.h` (`1.x.0-dev`). Build, run the release check,
   commit "Merge 1.0.1 fixes into develop".
