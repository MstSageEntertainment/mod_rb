# Two virtual hosts, an app each

A complete example, for Windows and Linux: `shop.example.com` and
`blog.example.com`, both Rails apps, in one httpd. Each app runs in a process of
its own, which httpd starts, watches and stops. This needs mod_rb 1.1.0 or later;
1.0.0 has one app for the whole httpd.

**When to do it this way:** the apps are yours and may run as one account. Apps
that don't trust each other need an httpd instance and an account each, because
one of these apps could end the other or read its files: see
[deployment.md](deployment.md).

mod_rb is installed already ([Windows](install-windows.md),
[Linux](install-linux.md)), with `modrb_host` and `modrb_watch` beside
`mod_rb.so`.

## 1. The folders

| | Linux | Windows | httpd's account needs |
|---|---|---|---|
| The apps | `/srv/shop`, `/srv/blog` | `C:\srv\shop`, `C:\srv\blog` | to read them; to write only their `tmp` and `log`, and `storage` if the app uses it |
| Large request bodies | `/var/spool/httpd/shop`, `.../blog` | `C:\var\spool\httpd\shop`, `...\blog` | to write; no other account may |
| Logs | `/var/log/httpd` | `C:\var\log\httpd` | on Windows, to write; on Linux root opens them |
| Secrets | `/etc/httpd/shop-secrets.conf`, `blog-secrets.conf` | `C:\etc\httpd\shop-secrets.conf`, `blog-secrets.conf` | on Windows, to read; on Linux only root (mode 0600) |

"httpd's account" is `User` on Linux and the service's account on Windows. All of
these must exist before httpd starts.

A secrets file has one line for each secret. Both apps may use the same name:

```apache
# shop-secrets.conf
Define SECRET_KEY_BASE "the-shop's-own-value"
```

## 2. The config

Only the lines at the top differ between the two systems. This is the Linux
version:

```apache
LoadModule rb_module modules/mod_rb.so

Define APPS  "/srv"
Define ETC   "/etc/httpd"
Define LOGS  "/var/log/httpd"
Define SPOOL "/var/spool/httpd"

Listen 80

<VirtualHost *:80>
    ServerName   shop.example.com
    DocumentRoot "${APPS}/shop/public"
    ErrorLog     "${LOGS}/shop-error.log"

    RubyApp      "${APPS}/shop/config.ru"
    RubyThreads  5
    RubyTempDir  "${SPOOL}/shop"
    RubyEnv      RAILS_ENV production
    Include      "${ETC}/shop-secrets.conf"
    RubyPassEnv  SECRET_KEY_BASE

    <Location "/">
        RubyHandler      On
        RubySendfileRoot "${APPS}/shop/downloads"
        Require all granted
    </Location>

    # Files that httpd serves itself, from DocumentRoot
    <Location "/assets">
        RubyHandler Off
    </Location>
</VirtualHost>

<VirtualHost *:80>
    ServerName   blog.example.com
    DocumentRoot "${APPS}/blog/public"
    ErrorLog     "${LOGS}/blog-error.log"

    RubyApp      "${APPS}/blog/config.ru"
    RubyTempDir  "${SPOOL}/blog"
    RubyEnv      RAILS_ENV production
    Include      "${ETC}/blog-secrets.conf"
    RubyPassEnv  SECRET_KEY_BASE

    <Location "/">
        RubyHandler On
        Require all granted
    </Location>
</VirtualHost>
```

On Windows, these lines take the place of those above `Listen`:

```apache
LoadFile   "C:/opt/ruby/4.0.9/bin/x64-vcruntime140-ruby400.dll"
LoadModule rb_module modules/mod_rb.so

Define APPS  "C:/srv"
Define ETC   "C:/etc/httpd"
Define LOGS  "C:/var/log/httpd"
Define SPOOL "C:/var/spool/httpd"
```

What to watch for:

- **`LoadModule rb_module` stands before the first `Define`.** Otherwise mod_rb
  can't tell which virtual host a value belongs to.
- **Secrets go through `RubyPassEnv`, never `RubyEnv`,** and each virtual host
  includes its own file before its `RubyPassEnv` lines. If a line is missing there,
  `httpd -t` reports an error instead of handing over the other app's value. With
  mod_dotenv, `DotEnv` takes the place of `Include`
  ([rules](directives.md#sources-and-virtual-hosts)).
- **The app doesn't get httpd's environment,** only
  [a short list](directives.md#the-process-of-a-virtual-hosts-app) and what
  `RubyEnv` and `RubyPassEnv` name. Gems in a place of their own need
  `RubyEnv BUNDLE_PATH`.
- **`RubySendfileRoot` must be inside the `<VirtualHost>`.** One from the main
  config doesn't count for these apps. httpd's account must not be able to write to
  it or to a folder above it ([why](directives.md#rubysendfileroot)).
- **`RubyThreads` is all an app has.** There is one process for each app, also on
  Linux, however many children httpd starts.
- **HTTPS:** a `<VirtualHost *:443>` with a `RubyApp` line starts a second process
  of that app. Give the app to one of the two and let the other redirect to it.

## 3. Start and check

1. Check the config: `httpd -t`, on Windows `httpd.exe -t -f <the config>`. It
   starts nothing.
2. Start httpd. Each virtual host's error log then shows its app, whatever
   `LogLevel` is:

   ```
   mod_rb: vhost app shop.example.com:80: started modrb_host, pid 4120
   mod_rb: config.ru mode: /srv/shop/config.ru; Gemfile: ...; working directory: /srv/shop
   mod_rb: loaded app from /srv/shop/config.ru
   mod_rb: 5 worker threads
   ```

   The main error log has `mod_rb: no RubyApp configured` from each httpd child.
   That is about the main config, which has no app here, and is no problem.

3. Look at the processes: one `modrb_watch` and one `modrb_host` for each app. On
   Linux: `ps -o user,pid,ppid,args -C modrb_watch,modrb_host`; on Windows:
   `Get-Process modrb_watch, modrb_host`.
4. Ask each app:

   ```
   curl -H "Host: shop.example.com" http://127.0.0.1/
   curl -H "Host: blog.example.com" http://127.0.0.1/
   ```

**If one answers 503,** its own error log says why: the exception from loading the
app, or that it ended and when it is started again. The other app isn't affected.
After six failures in ten minutes an app is left alone until httpd is restarted
([how the process runs](directives.md#how-the-process-runs)).

## 4. Day to day

- **A new version of an app:** restart httpd, on Linux gracefully. That starts new
  processes for both apps; there is no way to restart only one. On Linux the old
  ones finish their requests beside the new ones, so for that time the memory for
  both is needed.
- **The log:** what an app writes to stdout and stderr is in its virtual host's
  error log too ([its log lines](directives.md#its-log-lines)).
- **A new mod_rb:** stop httpd first; the two programs are replaced with the module
  ([upgrading](deployment.md#11-upgrading-mod_rb)).
