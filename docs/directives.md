# mod_rb directives

mod_rb has two kinds of directives:

- **Server level:** one value for the whole httpd instance. They go in the
  main server config, outside any `<VirtualHost>`, `<Location>` or
  `<Directory>`; inside a `<VirtualHost>` httpd refuses them with "cannot
  occur within <VirtualHost> section". There is one app, one Ruby VM per
  child process and one process environment per instance.
- **Per location:** inside `<Location>`, `<Directory>` or `<Files>` sections
  (also those inside a `<VirtualHost>`). Sections merge as usual: an inner
  section's value wins. None of them is allowed in `.htaccess`.

Relative paths resolve against `ServerRoot`, as every httpd path does.

A directive given twice in the same scope follows httpd's convention: the last
line wins. Three exceptions:
- `RubyAppDir` and `RubyTempDir` refuse a second line;
- a variable name set twice by `RubyEnv`/`RubyPassEnv` is an error;
- `RubySendfileRoot` is repeatable by design, each line adding a root.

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
time. A load failure is logged at child start, and requests get 503.

### RubyThreads

`RubyThreads n`, 1 to 256. Default: 4.

Ruby worker threads per child process. Each request runs on one of them.
Ruby's global VM lock lets only one thread run Ruby code at a time, so more
threads help apps that wait on IO (databases, HTTP calls), not CPU-bound ones.

On Windows, httpd has a single child process, so this is the only concurrency
setting. On Linux, worker, event and prefork give each child process its own
Ruby VM with `RubyThreads` threads.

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

Sets `NAME` from the value of `SOURCE`, which mod_rb looks up itself when the
line is read: a `Define` (including those made by mod_dotenv), otherwise a
variable in httpd's own environment. The value never appears on the config
line, so it arrives intact and no config dump shows it. **This is the way to
pass secrets.**

A `RubyPassEnv` line must come after the `Define` or `DotEnv` line that
supplies its source. Write the source as a name (`RubyPassEnv NAME SOURCE`),
not as `${SOURCE}`: httpd would put the value itself on the line. mod_rb
then refuses the line without printing it, but the error can only give the
file and line. The same goes for NAME in both directives.

### Checks for RubyEnv and RubyPassEnv

These are config errors:

- a name that isn't a portable variable name: a letter or `_`, then letters,
  digits and `_` (a name written as `${...}` would be a value);
- an empty value (an environment variable can't be empty on Windows);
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

`RubyAppDir dir`. Default: the working directory is left alone.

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
    connections, then exits.

  **Past 5 aborts in 600 seconds the app is failed:** its locations answer
  503 until an administrator restarts, stops or starts httpd (one error line,
  each refused request at debug level). The count survives mod_rb's own
  restarts. A crash of the child (a segfault, `abort`) counts the same way:
  on Windows the next child counts it, and on Unix the parent counts every
  child that ends without a clean exit.
- **`ignore`:** the exception is logged and the VM keeps running.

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

The log level of the captured stdout and stderr lines, as an httpd level name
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
