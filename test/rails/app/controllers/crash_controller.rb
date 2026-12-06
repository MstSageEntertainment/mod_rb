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
    else
      return head(:not_found)
    end
    render plain: "still here\n"
  end
end
