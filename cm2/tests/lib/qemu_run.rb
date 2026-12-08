# SPDX-License-Identifier: GPL-2.0-or-later
#
# Run qemu-system-sparc on the SS-600MP model for a test: the OpenBIOS
# console, HMP monitors and an optional QMP monitor on private Unix
# sockets, an optional vme-remote connection, a socket pair whose QEMU end
# is descriptor 3 and the socket character device "felink" (-chardev
# socket,id=felink,fd=3, as cm2's launcher gives it), a QEMU log, and
# host-time bounds on every wait.  Every QEMU started here is killed when
# its block ends.

require "fileutils"
require "json"
require "socket"
require "tmpdir"
require "timeout"
require_relative "vme_remote"

class QemuRun
  ICOUNT = "shift=4,sleep=off,align=off"
  NS_PER_INSN = 16

  attr_reader :dir, :pid, :peer, :status, :felink_capacity

  # Options:
  #   qemu:     path of qemu-system-sparc
  #   args:     extra QEMU arguments
  #   policy:   a vme-remote server policy; when given, QEMU gets a socket
  #             pair on descriptor 3 as the character device "felink",
  #             and a server runs in this process
  #   monitors: number of HMP monitors (mon0, mon1, ...)
  #   icount:   false to run without instruction counting, or the -icount
  #             option string to use instead of ICOUNT
  #   trace:    trace event patterns to enable (logged to qemu.log)
  #   prom_env: extra -prom-env values
  #   console_wait: true to have QEMU wait for the console's connection
  #             before it starts, so the transcript is complete
  #   felink_rcvbuf: the socket buffer size in bytes, both ways, to make the
  #             connection fill after a known number of bytes; the run
  #             then measures felink_capacity
  #   qmp:      true to give QEMU a QMP monitor (qmp.sock)
  #   incoming: true to start QEMU with -S and -incoming defer
  def self.with(**opts)
    run = new(**opts)
    begin
      run.start
      yield run
    ensure
      run.cleanup
    end
  end

  def initialize(qemu:, args: [], policy: nil, monitors: 1, icount: true,
                 trace: [], prom_env: [], keep: false, smp: 1,
                 console_wait: false, felink_rcvbuf: nil, qmp: false,
                 incoming: false)
    @qemu = qemu
    @args = args
    @policy = policy
    @nmon = monitors
    @icount = icount
    @trace = trace
    @prom_env = prom_env
    @keep = keep
    @smp = smp
    @console_wait = console_wait
    @felink_rcvbuf = felink_rcvbuf
    @qmp = qmp
    @incoming = incoming
    @dir = Dir.mktmpdir("cm2qt")
    @con_buf = +"".b
    @con_lock = Mutex.new
    @con_cond = ConditionVariable.new
    @mons = []
  end

  def argv
    a = [@qemu, "-machine", "SS-600MP", "-nodefaults", "-m", "64",
         "-smp", @smp.to_s, "-display", "none", "-nic", "none",
         "-prom-env", "auto-boot?=false",
         "-chardev", "socket,id=con,path=#{@dir}/con.sock,server=on," \
                     "wait=#{@console_wait ? 'on' : 'off'}",
         "-serial", "chardev:con", "-D", "#{@dir}/qemu.log",
         # QEMU ends with the harness, should the harness be killed.
         "-run-with", "exit-with-parent=on"]
    a += ["-icount", @icount == true ? ICOUNT : @icount] if @icount
    @prom_env.each { |e| a += ["-prom-env", e] }
    @nmon.times do |i|
      a += ["-monitor", "unix:#{@dir}/mon#{i}.sock,server=on,wait=off"]
    end
    a += ["-qmp", "unix:#{@dir}/qmp.sock,server=on,wait=off"] if @qmp
    a += ["-S", "-incoming", "defer"] if @incoming
    a += ["-chardev", "socket,id=felink,fd=3"] if @policy
    @trace.each { |t| a += ["-trace", t] }
    a + @args
  end

  def start
    redirects = { in: File::NULL, out: "#{@dir}/qemu.out",
                  err: "#{@dir}/qemu.err" }
    if @policy
      mine, theirs = UNIXSocket.pair(:STREAM)
      measure_felink_capacity(mine, theirs) if @felink_rcvbuf
      redirects[3] = theirs
      @peer = VmeRemote::Peer.new(mine, @policy).start
    end
    @pid = Process.spawn(*argv, **redirects, close_others: true)
    theirs&.close
    self
  end

  # Shrink the socket's buffers and count the bytes QEMU's end can write
  # before a write would block; then read them back, so the pair starts
  # empty.  QEMU makes its descriptor blocking again when it takes it.
  def measure_felink_capacity(mine, theirs)
    mine.setsockopt(Socket::SOL_SOCKET, Socket::SO_RCVBUF, @felink_rcvbuf)
    theirs.setsockopt(Socket::SOL_SOCKET, Socket::SO_SNDBUF, @felink_rcvbuf)
    n = 0
    loop do
      n += theirs.write_nonblock("\0".b * 4096)
    rescue IO::WaitWritable
      break
    end
    left = n
    left -= mine.readpartial(left).bytesize while left.positive?
    @felink_capacity = n
  end

  # Wait for QEMU's sockets; false if QEMU exited first.
  def wait_socket(name, timeout = 30)
    path = "#{@dir}/#{name}"
    deadline = Time.now + timeout
    until File.socket?(path)
      return false if exited?
      raise "timeout waiting for #{name}" if Time.now > deadline
      sleep 0.02
    end
    true
  end

  def connect_console
    raise "QEMU exited: #{stderr}" unless wait_socket("con.sock")
    @con = UNIXSocket.new("#{@dir}/con.sock")
    @con_log = File.open("#{@dir}/console.log", "wb")
    @con_thread = Thread.new do
      loop do
        chunk = @con.readpartial(4096)
        @con_log.write(chunk)
        @con_log.flush
        @con_lock.synchronize do
          @con_buf << chunk
          @con_cond.broadcast
        end
      end
    rescue IOError, SystemCallError
      nil
    end
  end

  # Wait for a pattern in the console output; consume up to its end.
  def expect(pat, timeout = 60)
    deadline = Time.now + timeout
    @con_lock.synchronize do
      loop do
        if (m = pat.match(@con_buf))
          @con_buf = m.post_match
          return m
        end
        left = deadline - Time.now
        if left <= 0
          raise "timeout waiting for #{pat.inspect}; console tail: " \
                "#{@con_buf[-300..] || @con_buf}".inspect
        end
        @con_cond.wait(@con_lock, [left, 0.2].min)
      end
    end
  end

  def console_text
    @con_lock.synchronize { @con_buf.dup }
  end

  # Everything the console has sent so far.
  def transcript
    File.binread("#{@dir}/console.log")
  end

  # Type a line at the console, one character at a time.
  def type(line)
    (line + "\r").each_char do |c|
      @con.write(c)
      sleep 0.003
    end
  end

  # Type a Forth line at the OpenBIOS prompt and wait for its " ok".
  # OpenBIOS cuts lines at about 80 characters (research survey 10).
  def forth(line, timeout = 60)
    raise "Forth line too long: #{line}" if line.size > 76
    type(line)
    expect(/ ok\r?\n/, timeout)
  end

  def boot_to_prompt(timeout = 60)
    connect_console
    expect(/0 > /, timeout)
  end

  def monitor(i = 0)
    @mons[i] ||= begin
      raise "QEMU exited: #{stderr}" unless wait_socket("mon#{i}.sock")
      m = UNIXSocket.new("#{@dir}/mon#{i}.sock")
      read_until_prompt(m, 30)
      m
    end
  end

  def read_until_prompt(m, timeout)
    buf = +""
    deadline = Time.now + timeout
    until buf.end_with?("(qemu) ")
      left = deadline - Time.now
      raise "monitor timeout; got #{buf.inspect}" if left <= 0
      if m.wait_readable([left, 0.2].min)
        chunk = m.readpartial(4096)
        buf << chunk
      end
    end
    buf.gsub(/\e\[[0-9;]*[A-Za-z]/, "")
  end

  # Run an HMP command; return its output.
  def hmp(cmd, i = 0, timeout: 30)
    m = monitor(i)
    m.write(cmd + "\n")
    out = read_until_prompt(m, timeout)
    out.sub(/\A.*?\r?\n/, "").sub(/\(qemu\) \z/, "")
  end

  # Wait until monitor i has echoed 'text'; discard what it sent.
  def monitor_expect(text, i = 0, timeout: 30)
    m = monitor(i)
    buf = +""
    deadline = Time.now + timeout
    until buf.include?(text)
      left = deadline - Time.now
      raise "monitor #{i}: no #{text.inspect}; got #{buf.inspect}" if left <= 0
      buf << m.readpartial(4096) if m.wait_readable([left, 0.2].min)
    end
  end

  # Wait for monitor i's prompt after a command sent with hmp_send.
  def monitor_wait_prompt(i = 0, timeout: 30)
    read_until_prompt(monitor(i), timeout)
  end

  # Send a command without waiting for its answer.
  def hmp_send(cmd, i = 0)
    monitor(i).write(cmd)
  end

  # Run a QMP command; return its "return" value, or raise with its error.
  def qmp(cmd, args = {}, timeout: 30)
    unless @qmp_sock
      raise "QEMU exited: #{stderr}" unless wait_socket("qmp.sock")
      @qmp_sock = UNIXSocket.new("#{@dir}/qmp.sock")
      qmp_read(timeout)
      qmp_send("qmp_capabilities")
      qmp_read(timeout)
    end
    qmp_send(cmd, args)
    reply = qmp_read(timeout)
    raise "QMP #{cmd}: #{reply['error']}" if reply["error"]
    reply["return"]
  end

  def qmp_send(cmd, args = {})
    msg = { "execute" => cmd }
    msg["arguments"] = args unless args.empty?
    @qmp_sock.write(JSON.generate(msg) + "\n")
  end

  # The next QMP message that is not an event.
  def qmp_read(timeout)
    deadline = Time.now + timeout
    loop do
      left = deadline - Time.now
      raise "QMP timeout" if left <= 0
      next unless @qmp_sock.wait_readable([left, 0.2].min)
      line = @qmp_sock.gets
      raise "QMP closed" unless line
      msg = JSON.parse(line)
      return msg unless msg.key?("event")
    end
  end

  def qom_get(path, prop)
    hmp("qom-get #{path} #{prop}").strip.to_i
  end

  def exited?
    return true if @status
    _, st = Process.waitpid2(@pid, Process::WNOHANG)
    @status = st if st
    !@status.nil?
  end

  def wait_exit(timeout = 30)
    deadline = Time.now + timeout
    until exited?
      raise "QEMU did not exit" if Time.now > deadline
      sleep 0.02
    end
    @status
  end

  def stderr
    File.read("#{@dir}/qemu.err") rescue ""
  end

  def qemu_log
    File.read("#{@dir}/qemu.log") rescue ""
  end

  def kill(sig = "KILL")
    Process.kill(sig, @pid) unless exited?
  rescue Errno::ESRCH
    nil
  end

  def cleanup
    kill
    begin
      Timeout.timeout(10) { Process.wait(@pid) } unless @status
    rescue Errno::ECHILD, Timeout::Error
      nil
    end
    @peer&.close
    @con&.close rescue nil
    @mons.each { |m| m&.close rescue nil }
    @qmp_sock&.close rescue nil
    @con_log&.close
    if @keep || ENV["KEEP"]
      warn "  run directory kept: #{@dir}"
    else
      FileUtils.rm_rf(@dir)
    end
  end

  # Trace lines of one event from QEMU's log, as hashes of their fields.
  def trace_lines(event)
    qemu_log.each_line.filter_map do |l|
      next unless l.include?("#{event} ")
      rest = l.split("#{event} ", 2)[1]
      h = {}
      rest.scan(/(\w+) (-?(?:0x[0-9a-fA-F]+|\d+))\b/) { |k, v| h[k.to_sym] = Integer(v) }
      h
    end
  end
end
