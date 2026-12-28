# frozen_string_literal: true

# SPDX-License-Identifier: Apache-2.0
# Copyright 2026 MstSage Entertainment

# The Win32 calls that the tests of modrb_watch and of the supervisor need, their
# app and their stand-in.

require "fiddle"

module Win32
  P, I, L, Q = Fiddle::TYPE_VOIDP, Fiddle::TYPE_INT, Fiddle::TYPE_LONG, Fiddle::TYPE_LONG_LONG
  DLLS = %w[kernel32 kernelbase ntdll psapi shell32].to_h { |n| [n, Fiddle.dlopen("#{n}.dll")] }.freeze
  def self.fn(name, args, ret = I, dll: "kernel32") = define_singleton_method(name, &Fiddle::Function.new(DLLS[dll][name], args, ret))

  # Handles are given and returned as integers.
  fn "OpenProcess", [I, I, I], Q
  fn "CloseHandle", [Q]
  fn "WriteFile", [Q, P, I, P, P]
  fn "CreatePipe", [P, P, P, I]
  fn "WaitForSingleObject", [Q, I]
  fn "TerminateProcess", [Q, I]
  fn "GetExitCodeProcess", [Q, P]
  fn "GetProcessHandleCount", [Q, P]
  fn "GetProcessTimes", [Q, P, P, P, P]
  fn "QueryProcessCycleTime", [Q, P]
  fn "DuplicateHandle", [Q, Q, Q, P, I, I, I]
  fn "CreateEventW", [P, I, I, P], Q
  fn "CreateFileMappingW", [Q, P, I, I, I, P], Q
  fn "MapViewOfFile", [Q, I, I, I, Q], P
  fn "CreateProcessW", [P, P, P, P, I, I, P, P, P, P]
  fn "GetConsoleProcessList", [P, I]
  fn "FreeConsole", []
  fn "AttachConsole", [I]
  fn "SetConsoleCtrlHandler", [P, I]
  fn "GenerateConsoleCtrlEvent", [I, I]
  fn "GetCommandLineW", [], P
  fn "GetEnvironmentStringsW", [], P
  fn "CommandLineToArgvW", [P, P], P, dll: "shell32"
  fn "GetProcessMemoryInfo", [Q, P, I], dll: "psapi"
  fn "CompareObjectHandles", [Q, Q], dll: "kernelbase"
  fn "NtQueryInformationProcess", [Q, I, P, I, P], dll: "ntdll"
  fn "NtQueryObject", [Q, I, P, I, P], dll: "ntdll"
  fn "NtOpenDirectoryObject", [P, I, P], dll: "ntdll"
  fn "NtQueryDirectoryObject", [Q, P, I, I, I, P, P], dll: "ntdll"
  fn "ReadProcessMemory", [Q, Q, P, Q, P]
  fn "CreateToolhelp32Snapshot", [I, I], Q
  fn "Process32FirstW", [Q, P]
  fn "Process32NextW", [Q, P]
  fn "ProcessIdToSessionId", [I, P]
  fn "OpenFileMappingW", [I, I, P], Q
  fn "OpenEventW", [I, I, P], Q
  fn "SetEvent", [Q]

  SELF = -1 # the pseudo handle of this process
  SYNCHRONIZE = 0x100000
  ACCESS_DENIED = 5
  DETACHED_PROCESS = 0x8
  CREATE_BREAKAWAY_FROM_JOB = 0x01000000

  module_function

  # All of it, or false.
  def write(handle, text)
    n = "\0" * 4
    WriteFile(handle, text, text.bytesize, n, nil) != 0 && n.unpack1("L") == text.bytesize
  end

  def alive?(pid)
    h = OpenProcess(SYNCHRONIZE, 0, pid.to_i)
    return false if h.zero?
    WaitForSingleObject(h, 0) == 0x102 # WAIT_TIMEOUT
  ensure
    CloseHandle(h) unless h.nil? || h.zero?
  end

  # A copy of this process's handle in another one, or of its handle here; nil
  # if there is none. access nil: the same.
  def duplicate(from, handle, to, access: nil, inherit: 0)
    out = "\0" * 8
    DuplicateHandle(from, handle, to, out, access || 0, inherit, access ? 0 : 2).zero? ? nil : out.unpack1("q")
  end

  # Start a program with creation flags; returns its pid, or minus the error.
  def create(command, flags)
    si = [104].pack("L").ljust(104, "\0")
    pi = "\0" * 24
    ok = CreateProcessW(nil, "#{command}\0".encode("UTF-16LE"), nil, nil, 0, flags, nil, nil, si, pi)
    return -Fiddle.win32_last_error if ok.zero?
    process, thread, pid = pi.unpack("qqL")
    CloseHandle(process)
    CloseHandle(thread)
    pid
  end

  # Ctrl+C on another process's console, which this one then leaves.
  def ctrl_c(pid)
    FreeConsole()
    ok = AttachConsole(pid) != 0 && SetConsoleCtrlHandler(nil, 1) != 0 && GenerateConsoleCtrlEvent(0, 0) != 0
    sleep 0.5
    FreeConsole()
    ok
  end

  # [[pid, name, parent], ...], every process.
  def processes
    snap = CreateToolhelp32Snapshot(2, 0)
    e = [568].pack("L").ljust(568, "\0")
    all = []
    ok = Process32FirstW(snap, e)
    until ok.zero?
      all << [e[8, 4].unpack1("L"), e[44, 520].force_encoding("UTF-16LE").encode("UTF-8", invalid: :replace)[/\A[^\0]*/], e[32, 4].unpack1("L")]
      ok = Process32NextW(snap, e)
    end
    CloseHandle(snap)
    all
  end

  def opened(pid, access = 0x1fffff)
    h = OpenProcess(access, 0, pid)
    return nil if h.zero?
    yield h
  ensure
    CloseHandle(h) if h && !h.zero?
  end

  # A process's command line, taken apart; [] if there is none.
  def command(pid)
    opened(pid, 0x1000) do |h|
      buf = Fiddle::Pointer.malloc(70_000, Fiddle::RUBY_FREE)
      next [] unless NtQueryInformationProcess(h, 60, buf, 70_000, nil).zero?
      arguments(Fiddle::Pointer.new(buf[8, 8].unpack1("q"))[0, buf[0, 2].unpack1("S")].force_encoding("UTF-16LE").encode("UTF-8"))
    end || []
  end

  # A process's environment block, as it is in its memory: "NAME=value" strings.
  def environment(pid)
    opened(pid) do |h|
      read = ->(at, n) { b = "\0" * n; ReadProcessMemory(h, at, b, n, nil).zero? ? raise("ReadProcessMemory #{Fiddle.win32_last_error}") : b }
      info = "\0" * 48
      NtQueryInformationProcess(h, 0, info, 48, nil)
      params = read.(info[8, 8].unpack1("q") + 0x20, 8).unpack1("q")
      at, size = read.(params + 0x80, 8).unpack1("q"), read.(params + 0x3f0, 8).unpack1("q")
      read.(at, size).force_encoding("UTF-16LE").encode("UTF-8", invalid: :replace).split("\0").reject(&:empty?)
    end
  end

  # The names of this session's kernel objects.
  def object_names
    session = "\0" * 4
    ProcessIdToSessionId($$, session)
    n = session.unpack1("L")
    path = "#{"\\Sessions\\#{n}" unless n.zero?}\\BaseNamedObjects".encode("UTF-16LE")
    name = [path.bytesize, path.bytesize, Fiddle::Pointer[path].to_i].pack("SSx4q")
    attributes = [48, 0, Fiddle::Pointer[name].to_i, 0, 0, 0].pack("Lx4qqLx4qq")
    out = "\0" * 8
    raise "NtOpenDirectoryObject" unless NtOpenDirectoryObject(out, 1, attributes).zero?
    dir = out.unpack1("q")
    buf = Fiddle::Pointer.malloc(65_536, Fiddle::RUBY_FREE)
    at = "\0" * 4
    names = []
    while NtQueryDirectoryObject(dir, buf, 65_536, 1, 0, at, nil).zero?
      names << Fiddle::Pointer.new(buf[8, 8].unpack1("q"))[0, buf[0, 2].unpack1("S")].force_encoding("UTF-16LE").encode("UTF-8")
    end
    CloseHandle(dir)
    names
  end

  # Open a named mapping with this access: 0, or the error.
  def open_mapping(name, access)
    h = OpenFileMappingW(access, 0, "Local\\#{name}\0".encode("UTF-16LE"))
    return Fiddle.win32_last_error if h.zero?
    CloseHandle(h)
    0
  end

  # Set one of httpd's events, "restart" or "shutdown".
  def httpd_event(pid, what)
    h = OpenEventW(2, 0, "ap#{pid}_#{what}\0".encode("UTF-16LE"))
    raise "no #{what} event for #{pid}" if h.zero?
    SetEvent(h)
    CloseHandle(h)
  end

  def handle_count(pid)
    opened(pid, 0x1000) { |h| n = "\0" * 4; GetProcessHandleCount(h, n); n.unpack1("L") }
  end

  # How long ago a process started, in seconds; nil if it is gone.
  def age(pid)
    opened(pid, 0x1000) do |h|
      start, *rest = Array.new(4) { "\0" * 8 }
      GetProcessTimes(h, start, *rest).zero? ? nil : Time.now.to_f - (start.unpack1("Q") / 1e7 - 11_644_473_600)
    end
  end

  # The handles a process has: [[handle, access], ...]
  def handles(process)
    size = 1 << 20
    buf = Fiddle::Pointer.malloc(size, Fiddle::RUBY_FREE)
    raise "NtQueryInformationProcess" unless NtQueryInformationProcess(process, 51, buf, size, nil).zero?
    Array.new(buf[0, 8].unpack1("q")) { |i| buf[16 + 40 * i, 28].unpack("qqqL").values_at(0, 3) }
  end

  # The kind of object: "File", "Event", ...
  def type(handle)
    buf = Fiddle::Pointer.malloc(4096, Fiddle::RUBY_FREE)
    return nil unless NtQueryObject(handle, 2, buf, 4096, nil).zero?
    length = buf[0, 2].unpack1("S")
    Fiddle::Pointer.new(buf[8, 8].unpack1("q"))[0, length].force_encoding("UTF-16LE").encode("UTF-8")
  end

  # A command line taken apart, as a C program does it.
  def arguments(line)
    n = "\0" * 4
    list = CommandLineToArgvW("#{line}\0".encode("UTF-16LE"), n)
    Array.new(n.unpack1("L")) { |i| wide(Fiddle::Pointer.new(list[8 * i, 8].unpack1("q")), "\0\0") }
  end

  # A string of UTF-16 that ends with stop, as UTF-8.
  def wide(pointer, stop)
    n = 0
    n += 2 until pointer[n, stop.bytesize] == stop
    pointer[0, n].force_encoding("UTF-16LE").encode("UTF-8")
  end
end
