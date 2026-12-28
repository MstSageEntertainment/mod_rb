# Deploying mod_rb

This guide is for running an app on mod_rb in production. It assumes the
module is installed ([Windows](install-windows.md), [Linux](install-linux.md))
and uses the [directives](directives.md).

The paths here are an example layout; see
[install-windows.md](install-windows.md).

## 1. One httpd instance per app, behind a front

There are two ways to run several apps:

- **An httpd instance for each,** as described here. Each app has its own account,
  and can be restarted and upgraded alone. Choose it for apps that don't trust each
  other.
- **Virtual hosts with an app each, in one httpd:** less to set up, one service and
  one account. Each app still has its own process, so one that ends doesn't take
  the others along. The example: [virtual-hosts.md](virtual-hosts.md).

For the first, each instance listens on a loopback address, with a front httpd
that terminates TLS and proxies to it:

```apache
# Front (the public httpd)
<Location "/myapp">
    ProxyPass        "http://127.0.0.1:8200/myapp"
    ProxyPassReverse "http://127.0.0.1:8200/myapp"
    MaxRanges none
</Location>
```

```apache
# The app's instance
Listen 127.0.0.1:8200
LoadModule rb_module modules/mod_rb.so
RubyApp    /srv/myapp/config.ru
RubyAppDir /srv/myapp
<Location "/myapp">
    RubyHandler On
    Require all granted
</Location>
```

Why a separate instance, and not the main config of a shared httpd:

- **An app restart stays inside the instance.** With `RubyAppAbort restart`
  (the default), an app that ends the Ruby VM gets a new child process. In a
  shared httpd that child would also carry other modules and sites:
  - on worker/event it waits up to 30 seconds for its other connections and
    cuts what is left;
  - its exit skips the child pool's cleanups, so `BufferedLogs` entries can
    be lost and mod_dbd connections close uncleanly;
  - the app's requests get 503 while it drains.

  An instance that holds only the app avoids all of this.
- **Its own settings:** the app gets its own service account, environment and
  limits.

**`MaxRanges none` on every proxied Location.** The front's byterange filter
ignores a response's `Accept-Ranges` and would turn the app's small 200 into
a 206 for any request with a `Range` header. The instance still answers
ranges itself for files (`RubySendfileRoot`).

**Headers the front sets stay the front's.** Request header names with
anything other than letters, digits and `-` are not passed to the app (as
httpd's CGI environment and nginx do), so a client's `X_Forwarded_For` can't
override the `X-Forwarded-For` the front added.

**Mounted under a path.** SCRIPT_NAME is the `<Location>`'s path, but Rails
builds asset URLs from `relative_url_root`, not from SCRIPT_NAME. Set:

```apache
RubyEnv RAILS_RELATIVE_URL_ROOT /myapp
```

## 2. The service and its account

### Windows

Each instance is its own service, running as its own virtual account:

```powershell
httpd.exe -k install -n myapp -f C:\etc\myapp\httpd.conf
sc.exe config myapp obj= "NT SERVICE\myapp"
sc.exe config myapp start= delayed-auto
```

- **No password:** a virtual account takes none; leave `password=` out.
- **One account per service.** A service can't run as another service's
  virtual account (`sc config` fails with 1057). A companion service, such
  as a job runner, gets its own account.
- **Not NetworkService:** under an account other services share, they share
  the instance's abort counter and, without `RubyTempDir`, its spool
  directory.
- **Start order:** Automatic (Delayed Start) brings the instance up after the
  Automatic services (the front httpd, the database), in practice. For a
  strict order, use `sc.exe config myapp depend= Tcpip/httpd/mysql` with your
  service names.
- **`LoadFile`** Ruby's DLL in the instance's config: the account has no Ruby
  on PATH.
- **The abort counter:** the account needs write access to httpd's
  `DefaultRuntimeDir` (by default `logs\`, which httpd also uses for its pid
  file). mod_rb keeps its abort counter in `mod_rb\` there.
- **One runtime directory per instance:** set `DefaultRuntimeDir` for each
  instance. Instances that share a ServerRoot would otherwise share it, and
  a counter directory owned by another account, or a junction or link, is
  refused at start.
- **How long a stop takes:** httpd gives its child process up to 30 seconds for
  the requests it has. With [apps in virtual hosts](directives.md#how-the-process-runs)
  it then waits up to 21 seconds more, for all of them together. Usually a stop
  takes a few seconds, and 10 to 15 if an app doesn't end when asked. httpd tells
  the service manager to expect 30 seconds. If both limits are used up, 51 seconds
  in all, a tool may report that the service didn't stop in time; the stop goes on
  all the same. When Windows shuts down, it waits only `WaitToKillServiceTimeout`
  (by default 5 seconds) and then ends what is left.
- **Never run a service's config from an administrator's console.** An
  elevated `httpd -f <the service's config>` takes over the abort counter's
  directory or file: the service then starts its count again, or refuses to
  start. `httpd -t` is safe.

### Linux

- httpd starts as root and runs its children as `User`/`Group`. Give each
  instance its own account where you can.
- Use your init system's unit for each instance, with its own config
  (`httpd -f`) and pid file.

## 3. Files and permissions

- **The release folder:** deploy an export of a committed revision, owned by
  administrators (root), readable by the service account. Not a working copy
  someone edits.
- **Writable by the service account:** the app's `tmp/` and `log/` (and
  `storage/` for Rails' disk service) only.
- **`RubyTempDir`:** a directory writable only by the service account and
  administrators. On Windows a spool file is opened exclusively, so no
  other process can open it while it is in use; who can create files there
  is still up to the directory's access list.
- **`RubySendfileRoot`:** list only the directories the app really sends
  files from. A junction or symbolic link that leads out of a root is
  refused, but a hard link is followed: don't let other accounts create
  files in a root. A root and every directory above it must not be writable
  by the service account, because roots are resolved again at every
  restart.
- **The installation itself** (httpd, its modules including `mod_rb.so`,
  Ruby and its gems): owned by administrators, read-only for the service
  accounts, so a compromised app can't replace code that runs with the
  instance's secrets.

## 4. Bundler

- **Frozen bundle:** `RubyEnv BUNDLE_FROZEN true`, with the gems installed
  ahead of time (`BUNDLE_PATH`).
- **Every platform in `Gemfile.lock`, with checksums.** A lock without the
  server's platform, or with empty checksums, makes Bundler rewrite it at
  boot, which fails for an account that can't write the app. Run these where
  the lock is kept, and commit the lock:

  ```bash
  bundle lock --add-platform x86_64-linux
  bundle lock --add-checksums
  ```

  Run `bundle lock --add-checksums` again after every Gemfile change.
- **Optional Gemfile groups** (`group :x, optional: true`) are not loaded
  unless the environment asks: `RubyEnv BUNDLE_WITH x`.
- **The Gemfile lookup stays in the app's directory:** `BUNDLE_GEMFILE`, or
  `gems.rb`/`Gemfile` next to `config.ru`. mod_rb never searches parent
  directories.

## 5. Secrets

- **Pass secrets with `RubyPassEnv` only,** from a `Define` or from a `.env`
  file loaded by mod_dotenv:

  ```apache
  DotEnv /etc/myapp/.env
  RubyPassEnv SECRET_KEY_BASE
  RubyPassEnv DATABASE_PASSWORD
  ```

- **Never `RubyEnv X "${SECRET}"`:** httpd keeps the expanded line, and
  mod_info's `/server-info?config` shows it.
- **Protect the `.env` file:** readable by the service account, owned by
  administrators. On Linux, with httpd started by root, make it readable by root
  only (mode 0600): httpd's parent reads it, so the app gets its values but can't
  read the file.
- **Apps in one httpd must trust each other.** Virtual hosts with an
  [app of their own](directives.md#an-app-in-a-virtual-host) run as the same
  account, so one app can end another, connect to it or read its files. On
  Windows an app that means to can also leave a process behind when it is stopped:
  one that it had started by another process, through WMI for example, isn't
  mod_rb's to end. Apps that don't trust each other need an httpd instance and an
  account each.
- **Define each source once in the whole config:** if a name is defined more
  than once, also inside a `<VirtualHost>`, every `RubyPassEnv` line of the
  main config gets the last value ([directives](directives.md#rubypassenv)).
  Virtual hosts with an app of their own have
  [stricter rules](directives.md#sources-and-virtual-hosts).
- **What mod_rb logs:** config file:line and a count of the variables set,
  never names or values (a name mistyped as `${...}` would carry a value).
  The one exception is the Gemfile path in the config.ru startup notice.
  Don't run `httpd -S` or `-D DUMP_RUN_CFG` where others can read the
  output: they print `Define` values.
- **Credentials reach the app:** the `Authorization` and
  `Proxy-Authorization` headers are passed as `HTTP_AUTHORIZATION` and
  `HTTP_PROXY_AUTHORIZATION`, as Puma does (httpd's CGI hides them). Behind
  httpd's own Basic authentication the app therefore sees the password.
  `REMOTE_USER` is not passed.

## 6. Logging

- **The app's output goes to the error log by default:** stdout and stderr
  go to the instance's error log as `mod_rb stdout:` / `mod_rb stderr:`
  lines (`RubyStdout`, `RubyStderr`, `RubyOutputLevel`). A Rails app that
  logs to STDOUT in production is therefore logged.
- **An app of its own in a virtual host** logs to that virtual host's `ErrorLog`,
  its output and everything about its processes: see
  [directives.md](directives.md#its-log-lines).
- **Rails' own log file:** to keep it separate, point Rails' logger at a file
  in `log/` instead.
- **Log rotation:** the error log's is httpd's (e.g. a piped logger). A
  Rails log file needs its own rotation.
- **Who can read the error log:** it holds exception messages,
  `rack.errors` and the app's stdout and stderr. Make it readable by the
  service account and administrators only, not by all users.

## 7. Outgoing TLS from Ruby (Windows)

Ruby's OpenSSL on Windows has no certificate store of its own, so HTTPS calls
from the app fail certificate verification. Point it at a CA bundle:

```apache
RubyEnv SSL_CERT_FILE "C:/opt/ssl/ca-bundle.crt"
```

## 8. Timeouts and limits

- **`RubyTimeout`** (default 30 s): from the end of the request body to the
  start of the response. A request that waits longer than this for a worker
  thread gets 503; an app that is too slow gets 500.
- **`RubyIdleTimeout`:** the longest gap while a response streams. Streaming
  apps (server-sent events) need it above their keep-alive interval, or 0.
- **Uploads:** mod_rb reads the whole body before calling the app. Slow
  clients are stopped by mod_reqtimeout (`RequestReadTimeout`, 408). Large
  bodies are limited by `LimitRequestBody` (413) and spooled to
  `RubyTempDir` past `RubyInputMemory`. A request that can't be served (the
  app failed or isn't loaded, httpd is stopping, no worker thread is alive)
  gets 503 before its body is read.
- **Reading a spooled body line by line is slow:** `rack.input`'s `gets` and
  `each` read it in small pieces, many times slower than from memory (still
  bounded by `RubyTimeout`). `read` is not affected, and Rack's multipart
  parser uses `read`. For an app that reads large bodies line by line, raise
  `RubyInputMemory` or read in blocks.
- **Large generated responses hold a worker thread** while the client reads
  them, and a client that stops reading holds it until httpd's `Timeout`.
  Size `RubyThreads` and `Timeout` for that, and send big files as files
  (`send_file`, `X-Sendfile`): those free the worker at once.
- **`RubyThreads`:** size it for the app's IO waits. Ruby's VM lock runs one
  thread at a time, and on Windows the single child is the whole instance. An app
  in a virtual host has one process on Linux too, so there `RubyThreads` isn't
  multiplied by httpd's children.

## 9. App aborts and crashes

- **`RubyAppAbort restart`** (the default) gets a new child process when the
  app ends the Ruby VM.
- **An `at_exit` or a request that never ends** can't hold that up, or a stop or
  restart of httpd: after 30 seconds the child ends without waiting for Ruby. The
  error log has a line with `Ruby has not stopped`: look for what hangs in the app
  ([directives](directives.md#rubyappabort)).
- **A crash** (segfault, `abort`) gets a new child too, and counts the same
  way.
- **Past 5 in 600 seconds the app is failed:** its locations answer 503 until
  an administrator restarts httpd. The error log says so in one line.

So a crash loop doesn't restart the app forever: watch for that line.

**An app in a virtual host** is started again in its own process, with growing
delays, and is failed after its sixth end in 600 seconds. Any end counts, also a
load that fails. The line is in that virtual host's error log, at level `crit`
([directives](directives.md#how-the-process-runs)).

## 10. WebSockets and Action Cable

mod_rb has no `rack.hijack`, so WebSockets can't be served by the app inside
httpd. Run Action Cable (or any WebSocket server) as its own server behind
the front, and proxy only its path to it:

```apache
<Location "/cable">
    ProxyPass "http://127.0.0.1:8300/cable" upgrade=websocket
</Location>
```

**Size the front for the WebSockets.** On httpd 2.4 every proxied WebSocket
holds one front worker thread for its whole life (both mod_proxy_http's
`upgrade=websocket` and mod_proxy_wstunnel; there is no asynchronous tunnel
in 2.4). So the limit is:

- Windows: `ThreadsPerChild`;
- event and worker: `MaxRequestWorkers`;
- prefork: one process per WebSocket.

Allow for the expected number of open WebSockets plus normal traffic.

## 11. Upgrading mod_rb

1. Build the new module.
2. Stop every instance that loads it, install, and run `httpd -t` on each
   config. `modrb_host` and `modrb_watch` are replaced with the module: an app from
   another build isn't run.
3. Start them again.
4. Check the version line in each error log:

   ```
   mod_rb 1.0.0 (r123), built <date> with <compiler>
   ```

`ModRb::VERSION` and `ModRb::REVISION` give the same from inside the app.
