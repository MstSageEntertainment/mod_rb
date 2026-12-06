# Finding 18 (v1 gate item 7): ways for the app to end its process the way a
# Ruby or C-extension crash does, so a row can see what httpd does next.
# Routed only with RBTEST_CRASH=1 (routes.rb); none of them answers.
#
#   segv   Process.kill(:SEGV, own pid): Ruby's win32 kill calls the CRT's
#          raise(SIGSEGV) on this (worker) thread (win32.c:4944-4946); on
#          Linux it is kill(2), delivered to some thread a moment later, so
#          the action may answer first

#   abort  the C library's abort() through Fiddle, on this thread (Windows:
#          ucrtbase.dll, the process's one UCRT, which Fiddle's DEFAULT handle
#          doesn't find; elsewhere DEFAULT, libc)
#   null   a read from address 16 through Fiddle: an access violation
#   exit3  exit!(3): _exit(3), what MSVC's abort() exits with
#   shm    finding 46 (Linux): code in a compromised child overwrites mod_rb's
#          abort counter segment, which every child shares with the root
#          parent, with 0xFF bytes (every field, every pid, where the table's
#          size once was), then exit!(0). The parent must keep running and
#          start a new child. The segment is found by its layout (APR's
#          8-byte size first, then the table holding this pid); ?dry=1 only
#          reports where it is.
#
# RBTEST_CRASH_LOAD=segv (config/application.rb) crashes while the app loads,
# which under mod_rb is on the VM thread, where ruby_init set Ruby's handlers.
class CrashController < ApplicationController
  def crash
    case params[:kind]
    when "segv"
      Process.kill(:SEGV, Process.pid)
    when "abort"
      require "fiddle"
      lib = Gem.win_platform? ? Fiddle::Handle.new("ucrtbase.dll") : Fiddle::Handle::DEFAULT
      Fiddle::Function.new(lib["abort"], [], Fiddle::TYPE_VOID).call
    when "null"
      require "fiddle"
      Fiddle::Pointer.new(16)[0, 1]
    when "exit3"
      exit!(3)
    when "shm"
      return render(plain: shared_mappings) if params[:dry] == "1"

      seg, size = abort_segment
      return head(:not_found) unless seg

      File.open("/proc/self/mem", "r+b") { |f| f.seek(seg + 8); f.write("\xFF".b * (size - 8)) }
      exit!(0)
    else
      return head(:not_found)
    end
    render plain: "still here\n"
  end

  private

  # ?dry=1: this child's shared mappings, their first words, and the match.
  def shared_mappings
    seg, = abort_segment
    out = +"pid #{Process.pid}, match #{seg ? format('0x%x', seg) : 'none'}\n"
    File.foreach("/proc/self/maps") do |line|
      range, perms = line.split
      next unless perms == "rw-s"

      a, b = range.split("-").map { |x| x.to_i(16) }
      w = File.open("/proc/self/mem", "rb") { |f| f.seek(a); f.read(64) }.unpack("L16")
      out << "#{range} #{b - a}: #{w.join(' ')}\n"
    end
    out
  end

  # The abort counter segment's address and size (Linux), or nil. Not httpd's
  # scoreboard, which also holds this pid: the at[] slots hold 0 or times,
  # APR's size header (word 0) must be the table's size, with the entries
  # (pid, clean) starting at word 11 (or 12 for the layout before finding 46's
  # fix, whose word 11 is the entry count), and this process's pid in one of
  # them with a clean flag of 0 or 1.
  def abort_segment
    return nil unless File.exist?("/proc/self/maps")

    File.foreach("/proc/self/maps") do |line|
      range, perms = line.split
      next unless perms == "rw-s"

      a, b = range.split("-").map { |x| x.to_i(16) }
      next unless b - a <= 65_536

      words = File.open("/proc/self/mem", "rb") { |f| f.seek(a); f.read(b - a) }.unpack("L*")
      # Words 2-10: gen, failed, seq, at[6] (each 0 or a time in seconds).
      next unless words[5..10].all? { |t| t.zero? || t > 1_000_000_000 }

      [11, 12].each do |first|
        n, rest = (words[0] - first * 4).divmod(8)
        next unless rest.zero? && n.positive? && first + 2 * n <= words.size
        next if first == 12 && words[11] != n # the old layout's size field

        if (0...n).any? { |j| words[first + 2 * j] == Process.pid && words[first + 2 * j + 1] <= 1 }
          return [a, words[0]]
        end
      end
    end
    nil
  end
end
