# Installing mod_rb on Linux

These steps were measured with httpd 2.4.69 built from source and Ruby 4.0.9,
with a root parent and children running as the `User` account, under the
event and prefork MPMs. The worker MPM shares event's code path in mod_rb but
wasn't run. The paths are examples: `/opt/ruby/4.0.9`, `/srv/myapp`, a `User`
called `www-run`.

## 1. Prerequisites

- **httpd 2.4 with `apxs` and its headers:** your distribution's
  `-devel`/`-dev` package, or a source build. Also the development files
  (headers, libraries, `apr-1-config` and `apu-1-config`) of the APR and
  APR-util that httpd was built with.
- **A C99 compiler, and CMake 3.20 or later** (Ninja or make).
- **Ruby 4.0 built as a shared library.** This must print `"yes"`:

  ```bash
  ruby -e 'p RbConfig::CONFIG["ENABLE_SHARED"]'
  ```

## 2. Ruby, built for its final prefix

Build Ruby where it will run, readable by the `User` account (not under a
private home directory):

```bash
./configure --prefix=/opt/ruby/4.0.9 --enable-shared   # plus your usual options
make
sudo make install
sudo chmod -R u=rwX,go=rX /opt/ruby/4.0.9
```

A Ruby built without `--enable-load-relative` (the default of ruby-build and
mise) has its prefix compiled in, so copying an existing Ruby to another
directory doesn't work: it still loads its standard library from the old
path.

## 3. Build mod_rb

Out of tree (builds inside the source folder are refused):

```bash
cmake -S mod_rb -B build-mod_rb -G Ninja -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DAPXS_EXECUTABLE=/usr/bin/apxs -DRUBY_EXECUTABLE=/opt/ruby/4.0.9/bin/ruby
cmake --build build-mod_rb
```

httpd's paths come from `apxs -q`, Ruby's from that Ruby's `RbConfig`. An
httpd with an APR of its own (`--with-included-apr`, or a private prefix) needs
no option: the build takes the libraries that httpd's own `apr-1-config` and
`apu-1-config` name, and `modrb_host` keeps their path, so it needs no
`LD_LIBRARY_PATH`. Checks:

```bash
nm -D --defined-only build-mod_rb/mod_rb.so   # rb_module only
readelf -d build-mod_rb/mod_rb.so             # NEEDED libruby.so.4.0, RUNPATH /opt/ruby/4.0.9/lib
ldd build-mod_rb/mod_rb.so                    # libruby resolved from /opt/ruby/4.0.9/lib
ldd build-mod_rb/modrb_host                   # that libruby, and httpd's own libapr-1, libaprutil-1
```

## 4. Install

```bash
sudo cmake --install build-mod_rb
```

This copies `mod_rb.so`, `modrb_host` and `modrb_watch` into apxs's
`LIBEXECDIR` (`apxs -q LIBEXECDIR`, httpd's `modules/`); `CMAKE_INSTALL_PREFIX`
is not used. The two programs are for
[an app in a virtual host](directives.md#an-app-in-a-virtual-host):
`modrb_host` runs it, and `modrb_watch` starts `modrb_host`, and starts it again
when it ends. Keep the three together, from the same build: mod_rb looks for them
beside itself. Then stop or gracefully restart httpd.

## 5. Load it

```apache
LoadModule rb_module modules/mod_rb.so

RubyApp    /srv/myapp/config.ru
RubyAppDir /srv/myapp
RubyTempDir /var/lib/myapp/spool

<Location "/myapp">
    RubyHandler On
    Require all granted
</Location>
```

No `LoadFile` for libruby is needed on Linux: the module's RUNPATH finds it.
The directives are described in [directives.md](directives.md). For several apps,
[virtual-hosts.md](virtual-hosts.md) has a complete example.

## 6. Accounts and ownership

httpd is started by root, and its children run as `User`/`Group`.

**Readable by the `User`:**
- Ruby;
- the app directory and its `config.ru`;
- the bundle (`BUNDLE_PATH`, e.g. `RubyPassEnv BUNDLE_PATH`);
- the Gemfile and its lock.

None of these may be under a private home directory. The module itself may
live anywhere root can read: the parent loads it. With an app in a virtual host,
the `User` must also be able to run `modrb_host` and `modrb_watch` beside it.

**A read-only deploy needs its platform in `Gemfile.lock`, with checksums.**
Run these where the lock is kept, and commit the lock:

```bash
bundle lock --add-platform x86_64-linux
bundle lock --add-checksums
```

Otherwise Bundler rewrites the lock at every boot, and the load fails as the
`User` (`Bundler::PermissionError ... Gemfile.lock`), so every request gets
503.

**Writable by the `User`:** the app's `tmp/` and `log/` only. For example,
owned by your account, group the `User`'s, group-writable, setgid.

**`RubyTempDir`:**
- a directory owned by the `User`, mode 0700, not writable by any other
  account;
- if the `User` can't create files there, the child logs "cannot create files
  in ..." at startup, and requests with bodies over `RubyInputMemory` get 500
  (other requests are served).

**`RubyAppDir`:** the app directory.

## 7. DocumentRoot and AllowOverride

httpd still maps every mod_rb request onto `DocumentRoot`, so:

- keep `AllowOverride None` on `<Directory />` (the stock httpd.conf does);
- use a `DocumentRoot` the `User` account can search.

Otherwise httpd answers 403 (AH00529) before mod_rb runs. A config that never
sets `AllowOverride` still looks for `.htaccess` in every parent directory.

## 8. Check

1. `httpd -t`, then start httpd.
2. The error log shows the parent's version line
   (`mod_rb 0.13.0-dev (r72), built ... with gcc ...`), and for each child:
   - `mod_rb: environment set: N variables` (a count only);
   - `working directory set to ...`;
   - `large request bodies are spooled to ...`;
   - `loaded app from ...`;
   - `N worker threads`.
3. `ps -o user,pid,ppid -C httpd` shows root for the parent and the `User` for
   the children.

A graceful restart, a graceful stop and a stop each take about a second.

Each child process has its own Ruby VM with `RubyThreads` threads; an app in a
virtual host has one process for all of them. The app
abort counter (`RubyAppAbort`) is shared memory created by the parent, so it
works across children and across the `User` change.

For running it in production, see [deployment.md](deployment.md).
