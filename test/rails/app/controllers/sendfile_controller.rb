# Step 5c rows: file bodies (send_file's to_path) and X-Sendfile headers.
# Reachable under /heavy/sf only. The fixture's RubySendfileRoot is
# tmp/fixtures (and tmp/narrow alone under /heavy/sf/narrow); tmp/outside is
# outside every root. Paths are chosen by ?kind=, never taken from the client.
class SendfileController < ApplicationController
  # X-Sendfile with no body of its own (head), as Rack::Sendfile would send it.
  # ?kind= inside | narrow | outside | relative | missing | dir | link, and
  # finding 39's: outside_missing (a missing file under no root), dotdot
  # (inside/../outside), case and backslash (Windows: the inside file spelled
  # in upper case, or with backslashes), unc_missing and pipe (Windows: a
  # missing file through \\127.0.0.1\c$, a named pipe nobody serves), fifo
  # (Unix: a FIFO with no writer inside the root; a thread opens it for
  # writing after 8 s and deletes it, so a blocked open ends then).
  # ?kind=h_<name> is one of HOSTILE's spellings. ?status= the response
  # status (default 200); ?cr=1 adds a Content-Range.
  def xsendfile
    mb = int_param(:mb, 1, RbTest::HEAVY_MAX_MB)
    kind = params[:kind].to_s
    if (h = kind.start_with?("h_") && HOSTILE[kind.delete_prefix("h_")])
      Fixtures.path(mb, dir: "outside") # made on first use
      path = h.call(Fixtures.path(mb), self)
      return head(409) unless path # no 8.3 name to try: the row is INFO

      response.headers["X-Sendfile"] = path
      return head(200)
    end
    path =
      case kind
      when "narrow" then Fixtures.path(mb, dir: "narrow")
      when "outside" then Fixtures.path(mb, dir: "outside")
      when "relative" then "tmp/fixtures/#{mb}m.bin"
      when "missing" then Rails.root.join("tmp", "fixtures", "missing.bin").to_s
      when "dir" then Rails.root.join("tmp", "fixtures").to_s
      when "link" then Fixtures.link_path(mb)
      when "outside_missing" then Rails.root.join("tmp", "outside", "missing.bin").to_s
      when "dotdot"
        Fixtures.path(mb, dir: "outside") # made on first use
        Fixtures.path(mb).sub("/tmp/fixtures/", "/tmp/fixtures/../outside/")
      when "case" then Fixtures.path(mb).upcase
      when "backslash" then Fixtures.path(mb).tr("/", "\\")
      when "unc_missing" then "\\\\127.0.0.1\\#{Rails.root.to_s[0].downcase}$#{Rails.root.join('tmp', 'outside', 'missing.bin').to_s[2..].tr('/', '\\')}"
      when "pipe" then "\\\\127.0.0.1\\pipe\\modrb-test-#{SecureRandom.hex(4)}"
      when "fifo" then fifo_path
      else Fixtures.path(mb)
      end
    response.headers["X-Sendfile"] = path
    response.headers["Content-Range"] = "bytes 0-9/#{mb * Fixtures::MIB}" if params[:cr] == "1"
    head(params.key?(:status) ? int_param(:status, 100, 599) : 200)
  end

  # Finding 39: hostile spellings of a path, built from the inside file f
  # (X:/.../tmp/fixtures/1m.bin or /.../tmp/fixtures/1m.bin); rows.rb's table
  # says which platform each is for and what mod_rb must answer.
  WIN_SEP = ->(f) { f.tr("/", "\\") }
  UNC = ->(f) { "\\\\127.0.0.1\\#{f[0].downcase}$#{WIN_SEP.(f[2..])}" }
  HOSTILE = {
    "dot" => ->(f, _) { f.sub("/fixtures/", "/fixtures/./") },
    "double_sep" => ->(f, _) { f.sub("/fixtures/", "/fixtures//") },
    "dotdot_back" => ->(f, _) { f.sub("/fixtures/", "/fixtures/../fixtures/") },
    "root_dotdot" => ->(f, _) { f.sub(%r{\A([A-Za-z]:)?/}, "\\1/../") },
    "mixed_in" => ->(f, _) { f.sub("/tmp/fixtures/", "\\tmp/fixtures\\") },
    "mixed_out" => ->(f, _) { f.sub("/tmp/fixtures/", "\\tmp/fixtures\\..\\outside/") },
    "unc_inside" => ->(f, _) { UNC.(f) },
    "share_dotdot" => ->(f, _) { UNC.(f).sub(/\A(\\\\[^\\]+\\([^\\]+))\\/) { "#{$1}\\..\\#{$2}\\" } },
    "trailing_dot" => ->(f, _) { "#{f}." },
    "trailing_space" => ->(f, _) { "#{f} " },
    "dir_dot" => ->(f, _) { f.sub("/fixtures/", "/fixtures./") },
    "ads_data" => ->(f, _) { "#{f}::$DATA" },
    "ads_named" => ->(f, _) { "#{f}:x" },
    "verbatim" => ->(f, _) { "\\\\?\\#{WIN_SEP.(f)}" },
    "verbatim_fwd" => ->(f, _) { "//?/#{f}" },
    "device_ns" => ->(f, _) { "\\\\.\\#{WIN_SEP.(f)}" },
    "drive_relative" => ->(f, _) { "#{f[0, 2]}tmp/fixtures/#{File.basename(f)}" },
    "rooted" => ->(f, _) { f[2..] },
    "nul_ext" => ->(f, _) { "#{File.dirname(f)}/NUL.txt" },
    "con" => ->(f, _) { "#{File.dirname(f)}/con" },
    "com1_ext" => ->(f, _) { "#{File.dirname(f)}/COM1.bin" },
    "lpt_sup" => ->(f, _) { "#{File.dirname(f)}/LPT\u00B9" },
    "nul_space_ext" => ->(f, _) { "#{File.dirname(f)}/Nul .txt" },
    "aux_dir" => ->(f, _) { "#{File.dirname(f)}/AUX/#{File.basename(f)}" },
    "conin" => ->(f, _) { "#{File.dirname(f)}/CONIN$" },
    "wildcard" => ->(f, _) { "#{File.dirname(f)}/*.bin" },
    "short" => ->(f, c) { c.send(:short_path, f) }
  }.freeze

  # The 8.3 spelling of f (cmd's %~s), or nil when it has none that differs
  # (8.3 names off on the volume).
  private def short_path(f)
    out = IO.popen(%(cmd.exe /d /c for %I in ("#{WIN_SEP.(f)}") do @echo %~sI), &:read).to_s.strip
    out.empty? || out.casecmp?(WIN_SEP.(f)) ? nil : out
  end

  # Finding 39: a FIFO with no writer in tmp/fixtures. The thread ends a
  # blocked open after 8 s (opening for writing wakes the reader) and removes
  # the FIFO either way.
  private def fifo_path
    path = Rails.root.join("tmp", "fixtures", "fifo-#{SecureRandom.hex(4)}").to_s
    File.mkfifo(path)
    Thread.new do
      sleep 8
      begin
        File.open(path, File::WRONLY | File::NONBLOCK).close
      rescue SystemCallError
        nil # no reader any more (ENXIO): nothing to wake
      end
      File.delete(path)
    rescue SystemCallError => e
      Rails.logger.warn("sendfile/fifo: #{e.class}")
    end
    path
  end

  # send_file of a file under no root: to_path is refused, each sends it.
  def outside
    send_file Fixtures.path(int_param(:mb, 1, RbTest::HEAVY_MAX_MB), dir: "outside"),
              type: "application/octet-stream", disposition: "inline"
  end

  # send_file through a junction (Windows) or symlink inside tmp/fixtures that
  # points to tmp/outside: the final path is outside, so each sends it.
  def via_link
    send_file Fixtures.link_path(int_param(:mb, 1, RbTest::HEAVY_MAX_MB)),
              type: "application/octet-stream", disposition: "inline"
  end

  # send_file of a fresh copy that the app deletes 0.3 s later, while httpd is
  # still sending it. X-Fixture-Name says which, so a row can check it's gone.
  def deleted
    mb = int_param(:mb, 1, RbTest::HEAVY_MAX_MB)
    name = "del-#{SecureRandom.hex(6)}.bin"
    copy = Rails.root.join("tmp", "fixtures", name).to_s
    FileUtils.cp(Fixtures.path(mb), copy)
    Thread.new do
      sleep 0.3
      File.delete(copy)
    rescue SystemCallError => e
      Rails.logger.warn("sendfile/deleted: #{e.class}")
    end
    response.headers["X-Fixture-Name"] = name
    send_file copy, type: "application/octet-stream", disposition: "inline"
  end
end
