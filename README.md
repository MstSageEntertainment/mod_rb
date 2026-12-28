# mod_rb

mod_rb is an Apache httpd 2.4 module that runs a Rack 3 application inside
httpd's own child process, with an embedded Ruby 4.0. There is no separate
application server, so there is nothing else to start, supervise or proxy to.
A virtual host can also have an app of its own, in a process that httpd starts
and watches.

- **One service to run:** httpd is the app server. TLS, logging, access
  control and static files stay httpd's.
- **Files sent by httpd:** `send_file`, `Rack::Files` and `X-Sendfile` go out
  through httpd's own sendfile and Range handling, inside the directories you
  allow.
- **Streaming responses:** response bodies stream (server-sent events,
  `Enumerator` bodies, Rack 3 streaming bodies), with backpressure from slow
  clients.

## Status

The current version is `1.1.0`. Its main addition is apps in virtual hosts;
[CHANGELOG.md](CHANGELOG.md) has the rest. Tested on:

- Windows with mpm_winnt;
- Linux with the event and prefork MPMs (worker shares event's code path; only
  what a child does when its app ends Ruby is tested there);
- httpd 2.4.69 and Ruby 4.0.9;
- Rails 8.1 apps through `config.ru`.

## How it works

- **The VM:** each httpd child process runs one Ruby VM on its own thread,
  with `RubyThreads` Ruby worker threads. httpd's request threads never
  enter Ruby: they hand each request to a worker through a queue.
- **Requests:** mod_rb reads the whole request body first (spooling large
  ones to a file), then calls the app.
- **Responses:** small responses get a `Content-Length`, and larger or
  streamed ones are sent while the app produces them. httpd frames every
  response and manages the connection, so the app's own `Content-Length`
  and hop-by-hop headers (`Connection`, `Keep-Alive`, `Transfer-Encoding`,
  `TE`, `Upgrade`, `Proxy-Connection`) are dropped. A dropped
  `Transfer-Encoding` is logged as a warning, the others at debug.
- **Timeouts:** `RubyTimeout` bounds the time to the start of the response,
  and `RubyIdleTimeout` the gaps while it streams.
- **The GVL:** Ruby's VM lock runs one thread's Ruby code at a time, so
  threads help apps that wait on IO. On Linux, every child process has its
  own VM. On Windows httpd has a single child, so one VM serves the instance.
- **Failures:**
  - a dead worker thread is replaced;
  - an app that ends the VM gets a new child process;
  - an app that keeps doing so is stopped with 503 until an administrator
    restarts httpd.
- **An app in a virtual host** has one process with one VM, also on Linux. If it
  ends, only its virtual host is affected, and it is started again.

## Limits

- **One app in the main config, and one in each virtual host**
  ([example](docs/virtual-hosts.md)). They all run as one account; apps that need
  separate accounts run as several instances behind a front httpd
  ([deployment guide](docs/deployment.md)).
- **No `rack.hijack`,** so WebSockets and Action Cable need their own server
  behind the front.
- **Only builds made with MSVC on Windows** (`x64-mswin64_140` Ruby). The
  MinGW Ruby builds are not supported.
- **On Windows, a thread the app starts keeps one handle after it ends if it
  wrote to `rack.errors`.** httpd's error log opens a handle to each thread
  that logs and never closes it for threads that Apache's runtime (APR)
  didn't start. mod_rb closes it for its own worker threads, not for the
  app's. An app that starts many short-lived threads should write their
  output to stdout or stderr, which mod_rb logs from its own thread.

## Quick start

```apache
LoadModule rb_module modules/mod_rb.so
# Windows only: LoadFile "C:/opt/ruby/4.0.9/bin/x64-vcruntime140-ruby400.dll"

RubyApp    /srv/myapp/config.ru
RubyAppDir /srv/myapp

<Location "/myapp">
    RubyHandler On
    Require all granted
</Location>
```

```ruby
# /srv/myapp/config.ru
run ->(env) { [200, { "content-type" => "text/plain" }, ["hello from #{env["SCRIPT_NAME"]}\n"]] }
```

With a `Gemfile` (or `gems.rb`) next to `config.ru`, mod_rb loads
`bundler/setup` first. Without one, the `rack` gem (3.x) must be installed in
the Ruby that mod_rb was built against.

At startup the error log names the version:
`mod_rb 1.1.0 (r123), built <date> with <compiler>`. The app can read it
as `ModRb::VERSION` and `ModRb::REVISION`.

## Documentation

- [docs/install-windows.md](docs/install-windows.md): building and installing
  on Windows
- [docs/install-linux.md](docs/install-linux.md): building and installing on
  Linux
- [docs/virtual-hosts.md](docs/virtual-hosts.md): two virtual hosts with an app
  each, a complete example
- [docs/directives.md](docs/directives.md): every directive, the app modes
  and the status codes mod_rb produces
- [docs/deployment.md](docs/deployment.md): running apps in production
- [CHANGELOG.md](CHANGELOG.md): what changed in each version
- [RELEASING.md](RELEASING.md): versions, branches and the release procedure

## License

Copyright MstSage Entertainment. Licensed under the Apache License, Version
2.0; see [LICENSE](LICENSE).
