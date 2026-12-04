require "digest"

# Deterministic files for send_file rows, created on first use in tmp/fixtures:
# "<mb>m.bin" holds <mb> MiB of a repeating 64-byte line.
module Fixtures
  LINE = (("0123456789abcdef" * 4)[0, 63] + "\n").b
  MIB = 1024 * 1024
  LOCK = Mutex.new

  # dir: "fixtures" (under RubySendfileRoot in the mod_rb fixture), "narrow"
  # (the root of /heavy/sf/narrow only) or "outside" (under no root).
  def self.path(mb, dir: "fixtures")
    dir = Rails.root.join("tmp", dir)
    file = dir.join("#{mb}m.bin")
    return file.to_s if file.exist? && file.size == mb * MIB

    LOCK.synchronize do
      return file.to_s if file.exist? && file.size == mb * MIB

      dir.mkpath
      block = LINE * (MIB / LINE.bytesize)
      tmp = dir.join("#{mb}m.bin.#{Process.pid}.tmp")
      File.open(tmp, "wb") { |f| mb.times { f.write(block) } }
      File.rename(tmp, file)
    end
    file.to_s
  end

  # tmp/fixtures/link-out/<mb>m.bin, where link-out is a junction (Windows,
  # mklink /J needs no elevation) or a symlink to tmp/outside: a path that
  # looks inside the root but whose final path is outside it.
  def self.link_path(mb)
    path(mb, dir: "outside")
    link = Rails.root.join("tmp", "fixtures", "link-out")
    LOCK.synchronize do
      unless File.exist?(link)
        target = Rails.root.join("tmp", "outside").to_s
        if Gem.win_platform?
          system("cmd.exe", "/c", "mklink", "/J", link.to_s.tr("/", "\\"), target.tr("/", "\\"),
                 out: File::NULL, exception: true)
        else
          File.symlink(target, link.to_s)
        end
      end
    end
    link.join("#{mb}m.bin").to_s
  end

  # The SHA-256 of n bytes of the repeating content (for the rows).
  def self.sha256(bytes)
    d = Digest::SHA256.new
    block = LINE * (MIB / LINE.bytesize)
    left = bytes
    while left > 0
      n = [left, block.bytesize].min
      d << (n == block.bytesize ? block : block.byteslice(0, n))
      left -= n
    end
    d.hexdigest
  end
end
