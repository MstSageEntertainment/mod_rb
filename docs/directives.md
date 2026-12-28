# mod_rb directives

mod_rb has two kinds of directives:

- **Server level:** they set up an app. They go in the main server config,
  outside any `<Location>` or `<Directory>`: one app, one Ruby VM per child
  process and one process environment for the whole httpd instance. Most of
  them are also accepted in a `<VirtualHost>` that has a `RubyApp` of its
  own: see [An app in a virtual host](#an-app-in-a-virtual-host).
- **Per location:** inside `<Location>`, `<Directory>` or `<Files>` sections
  (also those inside a `<VirtualHost>`). Sections merge as usual: an inner
  section's value wins. None of them is allowed in `.htaccess`.

Relative paths resolve against `ServerRoot`, as every httpd path does.

A directive given twice in the same scope follows httpd's convention: the last
line wins. Three exceptions:
- `RubyAppDir` and `RubyTempDir` refuse a second line;
- a variable name set twice by `RubyEnv`/`RubyPassEnv` is an error;
- `RubySendfileRoot` is repeatable by design, each line adding a root.

## An app in a virtual host

A `RubyApp` inside a `<VirtualHost>` gives that virtual host an app of its
own, in a process of its own. Two virtual hosts that name the same app
get one each. A virtual host without a `RubyApp` uses the main config's app; one
with its own is never answered by that. A complete example:
[virtual-hosts.md](virtual-hosts.md).

**`RubySendfileRoot` isn't taken over from the main config:** such an app can only
have files sent from the roots that are set inside its own `<VirtualHost>`. For a
location that has its roots from outside it, the app has none.

| Directive | In a `<VirtualHost>` | Taken from the main config |
|---|---|---|
| `RubyApp` | yes | no: without it, the virtual host uses the main config's app |
| `RubyEnv`, `RubyPassEnv` | with its own `RubyApp` | no |
| `RubyAppDir` | with its own `RubyApp` | no; default: the directory of the `RubyApp` file |
| `RubyThreads`, `RubyTempDir`, `RubyAppAbort`, `RubyOutputLevel` | with its own `RubyApp` | yes, unless set there |
| `RubyStdout`, `RubyStderr` | no | no |
| `RubySendfileRoot` | in its sections | no |
| the other per-location directives | in its sections | yes, as usual |

"With its own `RubyApp`": in a virtual host without one, the line is a config
error. The `RubyApp` line may come before or after it.

`RubyPassEnv` is stricter as soon as any virtual host has an app: see
[Sources and virtual hosts](#sources-and-virtual-hosts).

### The process of a virtual host's app

Such an app runs in a program of its own, `modrb_host`, which `cmake --install`
puts beside `mod_rb.so`. A second one, `modrb_watch`, starts and watches it.
mod_rb looks for them there and nowhere else, not in `PATH`. If a virtual host has
a `RubyApp` and one of the two is missing, that is a config error, which
`httpd -t` reports. Without such a virtual host nothing is looked for.

The process doesn't inherit httpd's environment. It gets these variables, each
only if httpd has it:

| | Variables |
|---|---|
| Windows | `SystemRoot`, `windir`, `SystemDrive`, `ComSpec`, `PATHEXT`, `PATH`, `TEMP`, `TMP`, `USERPROFILE`, `NUMBER_OF_PROCESSORS`, `PROCESSOR_ARCHITECTURE` |
| Linux | `PATH`, `LANG`, `LC_ALL`, `TZ`, `TMPDIR`; and `HOME` and `USER` of the account the app runs as (`User`, if httpd is started by root) |

and the virtual host's own `RubyEnv` and `RubyPassEnv` variables, which win over
the list. Anything else the app needs from httpd's environment must be named:
`RubyPassEnv NAME`.

- **`PATH` on Windows** always starts with the directories of httpd's APR DLL
  and of the Ruby DLL, also when `RubyEnv` sets it: `modrb_host` can't start
  without them.
- **`RubyEnv` and `RubyPassEnv` arrive differently.** `RubyEnv`'s variables are
  there when the process starts, so one that only works then (`LD_PRELOAD`,
  `MALLOC_ARENA_MAX`) belongs there. `RubyPassEnv`'s are handed over separately
  and set before Ruby starts; they are never in the environment the process is
  started with. So secrets belong in `RubyPassEnv`.
- **`RubyEnv` is `modrb_watch`'s environment too,** because it hands its own on
  to the app. So a library in `LD_PRELOAD` is loaded into both.
- **Sizes:** on Linux one `RubyEnv` variable may have at most 131,071 bytes as
  `NAME=value`, the most the system starts a process with; more is a config
  error. If all of them together are too large for the system, or the
  `RubyPassEnv` variables together are over 1 MiB, the app isn't started: one line
  in the error log, and 503 until httpd is restarted.

### Its log lines

Everything about such an app is in the `ErrorLog` of its virtual host, or in the
main one if the virtual host has none: what it writes to stdout and stderr, the
lines of `modrb_host` and `modrb_watch`, and httpd's own about it. Only a watcher
that has to be killed as httpd stops is reported in the main log.

- **stdout and stderr** are logged as the main config's app's are with
  `errorlog` (see [RubyStdout and RubyStderr](#rubystdout-and-rubystderr)): one
  entry per line, at `RubyOutputLevel`, with the app's process id. What the app
  wrote just before it ended is logged too, and so is the output of processes it
  starts. There is no `inherit` for it.
- **The format is always httpd's default one,** without a thread id, also where
  `ErrorLogFormat` sets another: these lines aren't written by httpd. `LogLevel`
  (for `rb`) applies as usual: a file also has every notice, whatever the level.
- **A log program (`ErrorLog "|..."`):** an entry has at most 4,096 bytes there,
  so that those of several processes never mix; longer lines are split.
- **If the log program stops reading,** the app waits as soon as it writes more
  than its pipe holds, as the main config's app does. It is still watched,
  started again and stopped. The two programs' own lines are kept up to 64 KiB;
  beyond that they are lost, and one line says how many. What an app that has
  ended left unread is lost after two seconds, which is logged too.
- **At a restart** httpd ends a virtual host's log program and starts a new one. An
  app from before a graceful restart then finishes its requests, but nothing it
  still writes is logged. The same goes for the last lines as httpd stops.
- **`ErrorLog syslog` (Linux):** an app's lines have the facility and tag that its
  own virtual host names, or else the main config. httpd itself has one connection
  to syslog, so for its own lines the last facility and tag in the config count.
  - A notice has no privilege there, unlike in a file. So with httpd's default
    `LogLevel warn`, output at `RubyOutputLevel notice` doesn't appear, also not
    the main config's app's; `LogLevel rb:notice` lets it through.
  - The process id with the tag is the app's or its watcher's. An entry has at
    most 8,192 bytes; `trace1` to `trace8` are sent as `debug`.
  - While no syslog daemon runs, the lines are lost; once it is back, one line
    says how many.

### How the process runs

- **Start:** httpd's parent starts one `modrb_watch` for each virtual host with
  an app, once the whole config has been accepted, never under `httpd -t`. It
  waits at most 5 seconds for all of them together, and not for the apps to load.
- **Account:** on Linux both programs run as `User` with its groups, never as
  root. If httpd isn't started by root, and on Windows, they run as httpd's own
  account.
- **If the app ends,** however it ends, `modrb_watch` starts it again: at once,
  then after 15, 45, 120 and 240 seconds. The sixth failure within 600 seconds
  marks the app as failed: one line at level `crit`, and 503 until httpd is
  restarted. Other apps and httpd aren't affected.
- **If the app ends the Ruby VM** ([RubyAppAbort](#rubyappabort) `restart`), new
  requests wait for the next process. The running ones have 20 seconds to finish,
  then they are cut off, also if `RubyTimeout` allows more. An `at_exit` that
  doesn't return is ended with the process, 30 seconds after the abort.
- **If `modrb_watch` itself ends,** its app ends with it. On Linux httpd's parent
  starts a new one by the same rule; it looks for that every ten seconds or so, so
  a delay can be that much longer. On Windows nothing does until httpd reads its
  config again, at a restart or after a crash of its child process.
- **Restart** (on Linux a graceful one): the new config's processes start beside
  the old ones. An old one is stopped when the last httpd child from before the
  restart has ended.
- **Stop:** the app has 10 seconds to end, then it and everything it started are
  killed. If httpd's parent is killed, its apps end too. How long a stop of a
  Windows service takes: see [deployment.md](deployment.md#windows).
- **The socket** that the app listens on is in `mod_rb/` under
  `DefaultRuntimeDir`. On Linux the directory is owned by the account that starts
  httpd (mode 0711), the socket by `User` (0600); on Windows only httpd's account
  and administrators have access to them. Its path may have at most 107 bytes (in
  UTF-8); a longer one stops httpd at start. A socket file left behind by a killed
  httpd is removed at the next start.
- **A new httpd child on Windows:** httpd reads its config again for every new
  child process, also when the main config's app crashed, or ended the Ruby VM
  and `RubyAppAbort restart` applies. In those two cases a virtual host's app
  keeps running, and the new child uses it, if nothing it was started with has
  changed: its directives, its variables' values, mod_rb's version, the runtime
  directory and its virtual host's error log. If that is a piped one, it is
  always started again, because httpd then starts a new log program. An
  administrator's restart, and one that `MaxConnectionsPerChild` causes, starts
  new processes.
- **`ChrootDir` isn't supported** with an app in a virtual host.

### What its requests get when the app can't answer

httpd reads the whole request body, then passes the request to the app's process.
What a client gets if no answer comes depends on whether any of the request had
been sent there:

| Status | When |
|---|---|
| 503 | Nothing was sent: the app has failed, waits to be started again, or its `modrb_watch` has ended (these three before the request body is read); it was still loading after `RubyTimeout` (30 seconds if that is 0); or it takes no connection. Also when the app's process refuses the request without calling the app, for the reasons in [the table below](#status-codes-mod_rb-produces) |
| 502 | Some of it was sent, and then the process ended, or the app failed or waits to be started again, or `modrb_watch` ended |
| 504 | Some of it was sent, and the process was silent until 5 seconds after `RubyTimeout`. Never with `RubyTimeout 0` |
| 500 | The request's address and headers together are over 1 MiB; or as for the main config's app |

So after a 503 that httpd itself gives, the app has not been called, and the request
can be sent again. An app can also answer 503 on its own, and then it has been. After
a 502 or 504 from httpd it may have been. mod_rb itself never sends a request twice.

A request that the process had not yet accepted when it ended is answered by the
next one. An app that can't be interrupted at `RubyTimeout` is waited for, as in
the main config: its process says that it is still working.

A 503 of the first kind is logged at most once a minute for each app, reason and
httpd child, with a count; a 502 or 504 each time, in the virtual host's error log.

## Server level

### RubyApp

`RubyApp path`. Default: none; without it, every mod_rb location answers 503.

The Rack application. How the file is loaded depends on its name, by Rack's
own rule:

- **Ending in exactly `.ru`** (case-sensitive): config.ru mode, loaded with
  `Rack::Builder.parse_file`. See [App modes](#app-modes).
- **Anything else** (including `CONFIG.RU`): a Ruby file evaluated at top
  level; its last value is the app.

Either way the app must respond to `call`. The file isn't opened at config
time. A load failure is logged at child start, and requests get 503. In a virtual
host it counts as an end of the app, which is
[started again](#how-the-process-runs).

### RubyThreads

`RubyThreads n`, 1 to 256. Default: 4.

Ruby worker threads per child process. Each request runs on one of them.
Ruby's global VM lock lets only one thread run Ruby code at a time, so more
threads help apps that wait on IO (databases, HTTP calls), not CPU-bound ones.

On Windows, httpd has a single child process, so this is the only concurrency
setting. On Linux, worker, event and prefork give each child process its own
Ruby VM with `RubyThreads` threads. An app in a virtual host has one process, so
`RubyThreads` is all it has, on Linux too.

### RubyEnv

`RubyEnv NAME VALUE`.

Sets an environment variable in the child process before the Ruby VM starts,
so `RUBYOPT`, `RUBYLIB`, `HOME`, `BUNDLE_GEMFILE`, `RAILS_ENV` and the like
take effect for Ruby, Bundler and the app. On every platform the variable is
process-wide: the whole child process sees it (other modules too), and the
processes the app starts inherit it.

**Never put a secret in `RubyEnv`.** httpd stores the config line after
`${...}` expansion, and mod_info's `/server-info?config` shows it. Use
`RubyPassEnv` for secrets.

httpd expands `${X}` over the whole line before splitting it into arguments,
so a value with spaces, `"` or `\"` coming from a `Define` can break or
change. `RubyPassEnv` doesn't have this problem.

### RubyPassEnv

`RubyPassEnv NAME [SOURCE]`. SOURCE defaults to NAME.

Sets `NAME` from the value of `SOURCE`, which mod_rb looks up itself: a
`Define` (including those made by mod_dotenv), otherwise a variable in
httpd's own environment. The value never appears on the config line, so it
arrives intact and no config dump shows it. **This is the way to pass
secrets.**

**In the main config, define each source once.** httpd runs every `Define`
and `DotEnv` line, wherever it stands, before mod_rb looks a source up. So
the source may be defined before or after its `RubyPassEnv` line, and if a
name is defined more than once, every `RubyPassEnv` line gets the last value.
That includes a `Define` or `DotEnv` inside a `<VirtualHost>`: httpd's names
are global, and such a line changes the value for the main config too. For
the same reason, an `UnDefine` anywhere removes the `Define` for every
`RubyPassEnv` line.

Write the source as a name (`RubyPassEnv NAME SOURCE`), not as `${SOURCE}`:
httpd would put the value itself on the line. mod_rb then refuses the line
without printing it, but the error can only give the file and line. The same
goes for NAME in both directives.

#### Sources and virtual hosts

These rules hold in a `<VirtualHost>` with its own `RubyApp`. They exist
because httpd's names are global: without them, a virtual host whose `.env`
file lacks a line would silently get another app's secret.

- **The value is the one the source has at the `RubyPassEnv` line.** So two
  virtual hosts can use one source name for different values, each with its
  own `Define` or `DotEnv` before its `RubyPassEnv` lines. A source that gets
  its value only later is a config error.
- **A source last set inside another `<VirtualHost>` is a config error.** The
  error gives both lines, never the name or the value. httpd ignores case in
  the names of these values, so `Define db_pass` also counts as setting
  `DB_PASS`.
- **To share a value, define it in the main config** (or in httpd's
  environment). Every virtual host may then pass it.
- **The main config's own `RubyPassEnv` lines follow the same rules** when any
  virtual host has a `RubyApp`: the source must have its value before the
  line, keep it, and not get it inside a `<VirtualHost>`. With no such virtual
  host, nothing changes for them.
- **A `DotEnv` source needs a mod_dotenv that passes the directive's place on
  to `Define`.** With an older one, these lines are refused with "update
  mod_dotenv".

What mod_rb can't detect:

- a value copied on purpose with `${...}`, as in `Define MINE ${THEIRS}` or
  `RubyEnv NAME ${THEIRS}`;
- the same secret written in two files;
- a source in the main config that was meant for one app only: it counts as
  shared;
- anything defined before mod_rb is loaded: that counts as shared too, so put
  `LoadModule rb_module` before the first `Define`, `DotEnv` and
  `<VirtualHost>`.

### Checks for RubyEnv and RubyPassEnv

These are config errors:

- a name that isn't a portable variable name: a letter or `_`, then letters,
  digits and `_` (a name written as `${...}` would be a value);
- an empty value (an environment variable can't be empty on Windows);
- on Windows, a name or a value longer than 32,766 UTF-16 code units, the most
  it takes (most characters are one unit, emoji are two);
- on Linux, in a `<VirtualHost>`, a `RubyEnv` variable longer than 131,071 bytes
  as `NAME=value`;
- a name set twice, by either directive (case-insensitive on Windows, where
  `Path` and `PATH` are one variable); the error gives the first line's file
  and line;
- a `RubyEnv` value that still contains `${...}` after expansion (an
  undefined `Define` or variable; httpd names it in AH00111);
- a `RubyPassEnv` source that is undefined, has no value, or whose name
  contains `:`, `{`, `}` or `$` (these errors don't repeat the line's
  arguments, since a mistyped `${SOURCE}` would put a secret there).

At child start, a value that can't be set (for example, one that isn't valid
UTF-8 on Windows) is logged with its directive's file and line, and the app
isn't loaded (503). The startup notice gives only a count
(`environment set: 3 variables`). Neither values nor names are logged or put
into error messages, since a mistyped `${...}` turns either into a secret;
httpd's own error gives the file and line.

### RubyAppDir

`RubyAppDir dir`. Default: the working directory is left alone; for an app in a
virtual host, the directory of its `RubyApp` file.

The child process's working directory, set at child start before the Ruby VM
starts. Without it, a Windows service's child runs in httpd's install
directory and a console httpd in the directory it was started from.

- The directory must exist and be a directory at config time.
- Set twice: config error.
- If the directory can't be entered at child start, the error is logged and
  the app isn't loaded (503).
- The working directory belongs to the whole process, so every module in the
  child sees it.

### RubyTempDir

`RubyTempDir dir`. Default: the process's temp directory.

Where request bodies larger than `RubyInputMemory` are spooled, one file per
request named `mod_rb-` and random characters:

- **On Windows** the file is opened exclusively: while mod_rb holds it, no
  other process can open it, an administrator's included. It is deleted when
  its handle closes (also when the process is killed). It gets the
  directory's access list, and that list still decides who can create or
  delete names in the directory.
- **On Unix** it is created with mode 0600 and unlinked at once.

Rules:

- The directory must exist and be a directory at config time. Set twice:
  config error.
- At child start mod_rb creates and closes a test file there and logs where
  bodies are spooled. If that fails, it logs "cannot create files in ...",
  and requests with large bodies get 500 (others are still served).
- **The directory must be writable only by the server's account and
  administrators.** File names are predictable on Windows; the protection
  comes from exclusive creation plus the directory's access list.

### RubyAppAbort

`RubyAppAbort restart|ignore`. Default: `restart`.

What happens when the app ends the Ruby VM: a thread with
`abort_on_exception`, `exit` in a thread, a `fatal` error, `Thread.main.raise`.

- **`restart`:** mod_rb stops the VM as at shutdown and gets a new child
  process:
  - Windows: a graceful restart of the instance;
  - prefork: the child exits gracefully;
  - worker and event: the child waits up to 30 seconds for its other
    connections, downloads too, then exits. What still runs is cut, with a
    line in the error log. Under event it doesn't wait for idle keep-alive
    connections.

  **Ruby has 30 seconds to stop,** for the requests that are running in the app
  and its `at_exit` code. If it hasn't by then, one line at level `crit` says so,
  and the new child is asked for without waiting any longer. The old one ends
  too, and its other requests (static files, other modules) get the same time as
  after any other abort, so under worker and event it can be there for 60 seconds
  in all. It is still one abort in the count below.

  **Past 5 aborts in 600 seconds the app is failed:** its locations answer
  503 until an administrator restarts, stops or starts httpd (one error line,
  each refused request at debug level). The count survives mod_rb's own
  restarts. A crash of the child (a segfault, `abort`) counts the same way:
  on Windows the next child counts it, and on Unix the parent counts every
  child that ends without a clean exit, except while httpd is stopping or
  restarting.
- **`ignore`:** the exception is logged and the VM keeps running.

**When httpd stops or restarts,** Ruby has the same 30 seconds, with either value.
Then the child ends without it, with a line at level `crit`, and nothing is
counted. On Unix, a stop or restart that isn't graceful is shorter: httpd itself
kills its children after about 10 seconds.

For an app in a virtual host, `restart` ends its own process only, and
`modrb_watch` starts it again and counts
([how the process runs](#how-the-process-runs)). The counter below isn't used for
it.

The counter is set up at startup whether or not the directive is used, and a
failure to set it up stops httpd's start:

- **Unix:** anonymous shared memory created by the parent.
- **Windows:** a file under `<DefaultRuntimeDir>\mod_rb`, with an access list
  for the server's account and administrators only. That directory must be a
  real directory, not a junction or link, owned by the server's account or
  Administrators; otherwise the start is refused. A child waits at most 10 s
  for the counter's lock, then starts with the count reset and logs it.

Any value other than `restart` or `ignore` (case-insensitive) is a config
error.

### RubyStdout and RubyStderr

`RubyStdout errorlog|inherit`, `RubyStderr errorlog|inherit`. Default for
both: `errorlog`.

- **`errorlog`:** the child's standard output (or error) goes into httpd's
  error log, one entry per line:
  - each entry looks like `mod_rb stdout: <line>` or
    `mod_rb stderr: <line>`, at `RubyOutputLevel`;
  - lines longer than 7,680 bytes are split;
  - httpd escapes control characters.

  So a logger writing to STDOUT (Rails' production default) is logged
  instead of lost.
- **`inherit`:** the stream is left as httpd set it up. Under the Windows
  service, stdout is discarded; stderr is the error log itself, raw (no
  timestamp, process id or level).

The capture is process-wide: other modules' output and processes started by
the app land there too. It is set up only when an app is configured. A
failure (a pipe, a thread, duplicating the error log's handle) is logged and
leaves that stream as it was. Any value other than `errorlog` or `inherit`
(case-insensitive) is a config error.

### RubyOutputLevel

`RubyOutputLevel level`. Default: `notice`.

The log level of the app's stdout and stderr lines, as an httpd level name
(`emerg` ... `trace8`). httpd always logs `notice`. Any other level obeys
`LogLevel` for mod_rb (`LogLevel rb:info`, for example).

## Per location

### RubyHandler

`RubyHandler On|Off`. Default: `Off`.

Serves the location with the app.

- **SCRIPT_NAME** is the path of the nearest enclosing literal
  `<Location "/path">`, canonically percent-encoded with uppercase hex
  (`<Location "/my app">` gives `/my%20app`).
- **No mount** (SCRIPT_NAME is empty) for `<Location />`, a regex location
  and a `<Directory>`.
- **PATH_INFO** is the rest of the request path, percent-encoded as the
  client sent it where that is unambiguous.

### RubyTimeout

`RubyTimeout seconds`, 0 to 86400. Default: 30. 0 disables it.

The budget from the end of the request body to the start of the response:

- a request that waited longer than this in the queue gets 503;
- an app that hasn't started its response in time gets 500
  (`ModRb::Timeout`, a `Timeout::Error`, is raised in its thread);
- an app that rescues `ModRb::Timeout` still fails.

Slow uploads are not counted; httpd's mod_reqtimeout handles them.

### RubyIdleTimeout

`RubyIdleTimeout seconds`, 0 to 86400. Default: `RubyTimeout`'s value. 0
disables it.

Once the response has started, the longest the app may go without producing
more of the body. Past it the response is cut off (the client sees an
incomplete response). There is no limit on a streaming body's total length.

### RubyInputMemory

`RubyInputMemory bytes`, 0 to 1073741824. Default: 114688 (112 KiB). 0
spools every body.

Request bodies up to this size stay in memory. A larger one, or one with a
`Content-Length` over it, is written to a file in `RubyTempDir`. Either way
mod_rb reads the whole body before it calls the app. A slow client is bounded
by mod_reqtimeout (408), a large one by `LimitRequestBody` (413).

### RubySendfileRoot

`RubySendfileRoot dir`, repeatable. Default: none.

A directory whose regular files httpd may send for the app. Two cases use it:

- **A body with `to_path`** (Rails' `send_file`, `Rack::Files`), when the
  status is 200 and there is no `Content-Range`. httpd then sends the file
  itself, with sendfile and Range support. Without a matching root the body
  is read through `each` instead.
- **An `X-Sendfile: /absolute/path` response header,** at any status. The
  header is always removed. These are 500 with one log line: no roots, a
  relative path, a path outside every root (whether or not the file exists),
  a directory or other non-regular file, or a 206 / `Content-Range`
  response. A missing file inside a root is 404.

How roots work:

- **Resolved at config time:** each root must exist and be a directory. Its
  final path is also kept (Windows: the handle's final path; Unix:
  `realpath`).
- **Configure a root by the path the app uses to reach it.** A path is
  checked by its name first, before anything is opened: it must lie under a
  root as configured or under the root's final path. A path that reaches a
  root only through another spelling (a junction or symbolic link elsewhere,
  a share, an 8.3 short name on Windows) is refused. So nothing outside the
  roots is ever opened, not a network share, a named pipe, a device or a
  FIFO.
- **How names compare:** `.` and `..` are applied to the name itself, and a
  `..` above the drive or share root is refused. On Windows `/` and `\` are
  the same separator and case doesn't matter. A `\\server\share` path only
  matches a root configured on a share. These are refused: `\\?\` and `\\.\`
  paths, drive-relative paths (`C:file`), alternate data streams (`:`), names
  ending in a dot or space, wildcards, and reserved device names (`CON`,
  `NUL`, `COM1`, `LPT1` and the rest, with or without an extension). On
  Unix the comparison is case-sensitive, and the file is opened without
  waiting, so a FIFO is refused at once.
- **Files are checked again after opening,** on the handle's own final path,
  so a junction or symbolic link that leads out of a root is outside it.
  Other Unix systems than Linux check `realpath` of the name instead, which
  can race with a link swapped after the open.
- **A section that sets any root replaces the list it inherits;** it doesn't
  add to it. So an inner location can narrow the list.
- **An app in a virtual host** uses only roots that are set inside that
  `<VirtualHost>`.
- **Hard links are followed:** a hard link inside a root to a file elsewhere
  is sent like any other file in the root (nginx and mod_xsendfile do the
  same). Don't let other accounts create files in a root.
- **Roots are resolved again at every start and restart.** A root and every
  directory above it must not be writable by the server's account: otherwise
  the app could replace one of them with a link and widen the root at the
  next restart.

## App modes

**Ruby-file mode** evaluates the file at top level. Its value is the app, for
example:

```ruby
# app.rb
->(env) { [200, { "content-type" => "text/plain" }, ["hello\n"]] }
```

**Config.ru mode** follows these steps:

1. **Find the Gemfile:** `BUNDLE_GEMFILE` if set (from `RubyEnv`,
   `RubyPassEnv` or httpd's environment); otherwise `gems.rb`, then
   `Gemfile`, **in the config.ru's own directory only**; otherwise none.
   There is no search upward: a Gemfile is Ruby code that runs inside httpd,
   so a parent directory must not be able to supply one.
2. **Log a notice** with the path, the Gemfile and where it came from, and
   the working directory.
3. **`require "bundler/setup"`** if there is a Gemfile, then
   `require "rack"`.
4. **Check the Rack version.** Rack 3 is required: Rack 2 is refused with a
   message naming its version.
5. **Load the app** with `Rack::Builder.parse_file(path)`.

Without a Gemfile, `rack` must be installed as a gem of the Ruby that mod_rb
was built against.

`ModRb::VERSION` and `ModRb::REVISION` are defined before the app loads.

## Status codes mod_rb produces

| Status | When |
|---|---|
| 503 | No `RubyApp`, or the app failed to load; the request queue is full; `RubyTimeout` ran out while the request was queued; no worker thread is alive; httpd is stopping; the app aborted too often (`RubyAppAbort`). Except for a full queue and a spent `RubyTimeout`, these are answered before the request body is read, and the connection is closed |
| 500 | The app raised, timed out or returned an invalid response before its response started; its worker thread was killed; an `X-Sendfile` outside every root; a request body that couldn't be spooled |
| 404 | An `X-Sendfile` file inside a root that doesn't exist |
| 408, 413 | From httpd while mod_rb reads the body: mod_reqtimeout's limit or `LimitRequestBody` |
| (cut off) | The app failed after its response started: the client gets an incomplete response (HTTP/1.1 chunked without its last chunk, then the connection closes; HTTP/2 resets the stream). The access log keeps the app's status |
