# Changelog

What changed for somebody who uses mod_rb, newest version first.

## 1.1.0

### Apps in virtual hosts

A `<VirtualHost>` can have an app of its own: put `RubyApp` in it. So one httpd
can run several apps, on Windows and on Linux.
[docs/virtual-hosts.md](docs/virtual-hosts.md) is a complete example.

- **A process for each app,** which httpd starts, watches and stops. If one ends,
  the other apps and httpd aren't affected, and it is started again, with growing
  delays. After the sixth end in 600 seconds it gets 503 until httpd is restarted.
- **Its own settings:** `RubyApp`, `RubyAppDir`, `RubyEnv`, `RubyPassEnv`,
  `RubyThreads`, `RubyTempDir`, `RubyAppAbort` and `RubyOutputLevel` are accepted
  in such a virtual host. The app gets a short list of httpd's environment
  variables and those you name, not all of them.
- **Its own secrets:** two virtual hosts can use one source name for different
  values, and a value that belongs to another virtual host is a config error.
- **Its own log:** what the app writes, and everything about its process, is in
  the virtual host's `ErrorLog`: a file, a log program or, on Linux, syslog.
- **Files** are sent by httpd as before, only from a `RubySendfileRoot` inside
  that `<VirtualHost>`.
- **No request is sent to an app twice.** A 503 that httpd itself gives means
  that the app wasn't called; an app can also answer 503 on its own. After a 502
  or 504 from httpd it may have been called.

All these apps run as one account. Apps that don't trust each other still need an
httpd instance each ([docs/deployment.md](docs/deployment.md)).

### Upgrading from 1.0.0

- **Without a `RubyApp` in a virtual host, your config works as before,** apart
  from the fixes below.
- **Two programs are installed beside `mod_rb.so`:** `modrb_host` and
  `modrb_watch`. Only apps in virtual hosts use them. Keep the three together, from
  the same build.
- **Building on Linux** now needs the development files of the APR and APR-util
  that httpd was built with, including `apr-1-config` and `apu-1-config`.
- **If a virtual host has a `RubyApp`,** the main config's `RubyPassEnv` lines are
  checked more strictly too
  ([rules](docs/directives.md#sources-and-virtual-hosts)).

### Fixed, also for the main config's app

- **An app that hangs as it ends no longer blocks its restart.** If the app ended
  the Ruby VM and an `at_exit` or a request then never finished, no new child
  process was started. Now one is, after 30 seconds, and the old one ends.
- **The same hang no longer blocks httpd.** On Linux a graceful stop never
  finished, and after a graceful restart the old child processes stayed; on
  Windows the old one stayed after a restart. They now end after 30 seconds.
- **A child process that httpd kills while it stops or restarts** is no longer
  counted as an abort of the app (Linux).
- **Downloads are no longer cut off when the app ends the Ruby VM** (Linux, event
  MPM). The child process didn't see that httpd was still sending a file. Now it
  waits up to 30 seconds, as documented, and logs what it cuts after that.
- **A `RubyEnv` or `RubyPassEnv` name or value that is too long for Windows** (over
  32,766 UTF-16 code units) is a config error. It used to end every child process
  at start.
- **The documentation of `RubyPassEnv` was wrong** about the order of lines: in the
  main config, a source that is defined more than once has its last value,
  wherever the `RubyPassEnv` line stands.

## 1.0.0

The first release.
