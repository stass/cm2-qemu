# SPDX-License-Identifier: GPL-2.0-or-later
#
# vme-remote's tests (cm2 design-frontend.md 11.5): QEMU forwards the VME
# cycles of its window over the vme-remote protocol, version 1.1 (QEMU's
# docs/interop/vme-remote.rst), to the Ruby server of lib/vme_remote.rb,
# which plays the side cm2 plays and checks every frame.  OpenBIOS's
# Forth makes the guest's accesses: the device's window, A24 supervisor
# data 0x800000, is mapped at virtual 0xfe000000.

require_relative "lib/testing"
require_relative "lib/qemu_run"
require_relative "lib/vme_remote"

module RemoteTests
  AM_MASK = 1 << 0x3d            # A24 supervisor data
  BUS_TIMEOUT = 204_800
  QUANTUM = 10_000_000

  # The device, on the character device QemuRun makes for a policy, or on
  # another one.
  def self.device(quantum: QUANTUM, chardev: "felink", base: 0x80_0000)
    ["-device", "vme-remote,id=vr,bus=vme.0,slot=2,chardev=#{chardev}," \
                "base=0x#{base.to_s(16)},size=0x40000," \
                "am-mask=0x#{AM_MASK.to_s(16)},quantum-ns=#{quantum}"]
  end

  # A vme-testdev at A24 0x900000, outside the session's window.
  def self.testdev(delay: 0)
    ["-device", "vme-testdev,id=td,bus=vme.0,slot=3,base=0x900000," \
                "size=0x1000,delay-ns=#{delay}"]
  end

  # The window at 0xfe000000.  VME A24 0x900000 (the test slave, when
  # there is one) at 0xfe100000, and 0x901000, which no slave answers, at
  # 0xfe101000.  The vector registers (PA 0xF_D000_0000) at 0xfe200000.
  def self.map(r)
    r.forth("ff800000 d fe000000 2000 map-pages")
    r.forth("ff900000 d fe100000 2000 map-pages")
    r.forth("d0000000 f fe200000 1000 map-pages")
  end

  # The register file of lib/vme_remote.rb with hooks.  A hook returns an
  # answer to use instead of the register file's (an Answer, :close or raw
  # bytes), or nil.  'armed' gates hooks the test turns on after the boot.
  class Policy < VmeRemote::Registers
    attr_accessor :on_access, :on_yield, :before, :armed

    def access(peer, f)
      ans = super
      (@on_access && @on_access.call(peer, f)) || ans
    end

    def yield_(peer, f)
      ans = super
      (@on_yield && @on_yield.call(peer, f)) || ans
    end

    def before_reply(peer, f)
      @before&.call(peer, f)
    end
  end

  def self.quit(ctx, r)
    r.hmp_send("quit\n")
    ctx.check(r.wait_exit(30).success?, "QEMU exit status #{r.status}")
  end

  def self.check_peer(ctx, peer)
    ctx.check(peer.errors.empty?, "peer errors: #{peer.errors.first(5)}")
  end

  # The frames after the first one the block selects.
  def self.frames_after(peer)
    fr = peer.frames
    i = fr.index { |f| yield f }
    i ? fr[(i + 1)..] : []
  end

  # The last word Forth printed before its " ok".
  def self.last_word(m) = m.pre_match.split.last

  def self.access?(f, kind) = f.type == VmeRemote::ACCESS && f.kind == kind
end

# HELLO_REPLY refusals and realize refusals.  A refusal of HELLO's major
# version, or of one of its fields, fails realize naming it, after HELLO
# alone.  A refusal of the major carries the server's own major and its
# highest minor under that major, here 2.7, which the message names, and
# the bytes after its field follow that major's layout, which QEMU does
# not check.  Realize refuses, sending no frame: two CPUs, no instruction
# counting, adaptive counting (shift=auto, with sleep=on and with
# sleep=off, which QEMU itself accepts), sleep=on, a character device that
# is not a socket, a listening socket that no client has connected to, a
# client socket that reconnects (it is not yet connected when QEMU creates
# the device), a base that is not a multiple of 4 and a quantum above
# 2^60.
Testing.test("remote-refusal") do |ctx|
  [[1, 0, "does not speak major version 1 (it speaks 2.7)"],
   [2, 20, "does not accept HELLO's instruction_ns (offset 20)"],
   [2, 40, "does not accept HELLO's bus_timeout_ns (offset 40)"],
   [2, 56, "does not accept HELLO's start_ns (offset 56)"]].each do |status, field, msg|
    pol = RemoteTests::Policy.new
    pol.hello_status = status
    pol.hello_field = field
    pol.define_singleton_method(:hello) do |f|
      next super(f) unless status == 1
      raw = VmeRemote.hello_reply(status: 1, major: 2, minor: 7)
      raw[22..] = ("\xa5" * (raw.bytesize - 22)).b
      { raw: raw, status: 1 }
    end
    QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
      st = r.wait_exit(30)
      ctx.check(!st.success?, "status #{status}: QEMU exited with success")
      ctx.check(r.stderr.include?(msg),
                "status #{status}: stderr #{r.stderr.inspect}")
      ctx.check_equal([VmeRemote::HELLO], r.peer.frames.map(&:type),
                      "status #{status}: frames")
    end
  end
  socket = ->(opts) { "socket,id=other,path=#{Dir.tmpdir}/cm2qt-#{$$}.sock,#{opts}" }
  [[{ smp: 2 }, [], "exactly one CPU"],
   [{ icount: false }, [], "needs instruction counting"],
   [{ icount: "shift=auto" }, [], "shift=auto adapts it"],
   [{ icount: "shift=auto,sleep=off" }, [], "shift=auto adapts it"],
   [{ icount: "shift=4,sleep=on,align=off" }, [], "sleep=off"],
   [{}, ["-chardev", "null,id=other"], "must name a socket character device"],
   [{}, ["-chardev", socket.call("server=on,wait=off")], "is not connected"],
   [{}, ["-chardev", socket.call("server=off,reconnect-ms=100")],
    "is not connected"],
   [{ base: 0x80_0002 }, [], "base must be a multiple of 4"],
   [{ quantum: (1 << 60) + 1 }, [], "quantum-ns must be from 1 to"]].each do |opt, extra, msg|
    chardev = extra.empty? ? "felink" : "other"
    dev = RemoteTests.device(chardev: chardev,
                             **opt.slice(:base, :quantum))
    QemuRun.with(qemu: ctx.qemu, policy: RemoteTests::Policy.new,
                 args: extra + dev, **opt.slice(:smp, :icount)) do |r|
      st = r.wait_exit(30)
      ctx.check(!st.success?, "#{opt} #{extra}: QEMU exited with success")
      ctx.check(r.stderr.include?(msg),
                "#{opt} #{extra}: stderr #{r.stderr.inspect}")
      ctx.check(r.peer.frames.empty?, "#{opt} #{extra}: frames sent")
    end
  ensure
    FileUtils.rm_f("#{Dir.tmpdir}/cm2qt-#{$$}.sock")
  end
end

# A DISCONNECT reply ends the exchange; the window then reads the image
# HELLO_REPLY handed over, writes complete, an acknowledge passes, and the
# device sends nothing but BYE.
Testing.test("remote-disconnect") do |ctx|
  pol = RemoteTests::Policy.new
  pol.image = [[0x3fffc, 0x100, 0x1122_3344]]
  pol.image_default = 0xdead_beef
  pol.irq = 1 << 1                # level 2, dropped at the DISCONNECT
  pol.on_access = lambda do |_peer, f|
    next unless f.kind == VmeRemote::READ
    VmeRemote::Answer.new(status: VmeRemote::DISCONNECT, completion: f.stamp)
  end
  QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
    r.boot_to_prompt
    RemoteTests.map(r)
    {
      "fe000000 l@ u." => "deadbeef",
      "fe000100 l@ u." => "11223344",
      "fe000101 c@ u." => "22",
      "fe000102 w@ u." => "3344",
      "fe000104 l@ u." => "deadbeef",
      "5 fe000100 l! fe000100 l@ u." => "11223344",
      # IACK at level 2: the device no longer requests it, so it passes
      # and the bus times out.
      "fe200005 cpeek ." => "0",
    }.each do |line, want|
      ctx.check_equal(want, RemoteTests.last_word(r.forth(line)), line)
    end
    RemoteTests.quit(ctx, r)
    r.peer.wait_for(10, "BYE") { r.peer.ended }
    after = RemoteTests.frames_after(r.peer) do |f|
      RemoteTests.access?(f, VmeRemote::READ)
    end
    ctx.check_equal([:bye], after.map(&:name), "frames after the DISCONNECT")
    ctx.check(r.stderr.include?("the exchange ended: the server ended the exchange"),
              "stderr #{r.stderr.inspect}")
    RemoteTests.check_peer(ctx, r.peer)
  end
end

module RemoteTests
  # One invalid reply: the device sends DETACH with 'reason', serves the
  # image, and sends nothing after but BYE.  The block sets the policy's
  # hooks; 'trigger' is a Forth line run once the hooks are armed.
  def self.invalid_case(ctx, what, reason, quantum: QUANTUM, trigger: nil)
    pol = Policy.new
    pol.image_default = 0x0bad_f00d
    yield pol
    QemuRun.with(qemu: ctx.qemu, policy: pol,
                 args: device(quantum: quantum)) do |r|
      r.boot_to_prompt
      map(r)
      pol.armed = true
      r.forth(trigger) if trigger
      ctx.check_equal("badf00d", last_word(r.forth("fe000010 l@ u.")),
                      "#{what}: read after the DETACH")
      quit(ctx, r)
      r.peer.wait_for(10, "BYE") { r.peer.ended }
      det = r.peer.frames.select { |f| f.type == VmeRemote::DETACH }
      ctx.check_equal([reason], det.map(&:reason), "#{what}: DETACH reasons")
      after = frames_after(r.peer) { |f| f.type == VmeRemote::DETACH }
      ctx.check_equal([:bye], after.map(&:name), "#{what}: frames after DETACH")
      check_peer(ctx, r.peer)
    end
  end

  # Answer the first read after arming with the block's answer.
  def self.on_first_read(pol, &answer)
    pol.on_access = lambda do |peer, f|
      next unless pol.armed && f.kind == VmeRemote::READ
      pol.armed = false
      answer.call(peer, f)
    end
  end
end

Testing.test("remote-invalid") do |ctx|
  RemoteTests.invalid_case(ctx, "bad magic", 1) do |pol|
    RemoteTests.on_first_read(pol) do |_, f|
      "XMER".b + VmeRemote.reply(f.seq, completion: f.stamp)[4..]
    end
  end
  RemoteTests.invalid_case(ctx, "wrong sequence number", 2) do |pol|
    RemoteTests.on_first_read(pol) do |_, f|
      VmeRemote.reply(f.seq + 1, completion: f.stamp)
    end
  end
  RemoteTests.invalid_case(ctx, "PAUSE on an ACCESS reply", 4) do |pol|
    RemoteTests.on_first_read(pol) do |_, f|
      VmeRemote.reply(f.seq, completion: f.stamp, flags: VmeRemote::PAUSE)
    end
  end
  # A read of an absent address holds the CPU for the bus timeout; the
  # yields that fall due inside the hold are not pausable.
  RemoteTests.invalid_case(ctx, "PAUSE on a yield without PAUSABLE", 4,
                           quantum: 50_000,
                           trigger: "fe101000 cpeek .") do |pol|
    pol.on_yield = lambda do |_, f|
      next unless pol.armed && !f.pausable?
      pol.armed = false
      VmeRemote::Answer.new(status: VmeRemote::OK, completion: f.stamp, pause: true)
    end
  end
end

# A completion past the stamp plus the bus timeout, and a TIMEOUT that does
# not complete exactly at the deadline, detach with reason 3.
Testing.test("remote-deadline") do |ctx|
  RemoteTests.invalid_case(ctx, "completion past the deadline", 3) do |pol|
    RemoteTests.on_first_read(pol) do |peer, f|
      VmeRemote::Answer.new(status: VmeRemote::OK,
                         completion: f.stamp + peer.bus_timeout + 1)
    end
  end
  RemoteTests.invalid_case(ctx, "TIMEOUT before the deadline", 3) do |pol|
    RemoteTests.on_first_read(pol) do |peer, f|
      VmeRemote::Answer.new(status: VmeRemote::TIMEOUT,
                         completion: f.stamp + peer.bus_timeout - 1)
    end
  end
end

module RemoteTests
  # QEMU logs why the exchange ended.
  def self.wait_ended(ctx, r, why, timeout = 10)
    deadline = Time.now + timeout
    until r.stderr.include?("the exchange ended: #{why}")
      ctx.check(Time.now < deadline, "no end \"#{why}\": #{r.stderr.inspect}")
      sleep 0.05
    end
  end

  # The window reads the image, and QEMU runs on until quit.
  def self.check_image_and_quit(ctx, r, image, what)
    2.times do
      ctx.check_equal(image.to_s(16),
                      last_word(r.forth("fe000000 l@ u.")), "#{what}: read")
    end
    quit(ctx, r)
  end
end

# The connection closes; the exchange ends without a frame, the window
# reads the image, and QEMU runs on until quit, so a close event handler
# that called back into the character device, which sends the event with
# its write lock held, would hang QEMU here.  The server closes inside a
# frame; between frames, where the main loop's hang-up watch closes the
# socket first; and during a run of posted writes, so that a write fails
# inside the device's own call.  A listening socket character device that
# accepts a second client after the first closed sends it nothing.
Testing.test("remote-eof") do |ctx|
  image = 0x5555_aaaa
  # Inside a frame: the server closes instead of answering a read.
  pol = RemoteTests::Policy.new
  pol.image_default = image
  RemoteTests.on_first_read(pol) { :close }
  QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
    r.boot_to_prompt
    RemoteTests.map(r)
    pol.armed = true
    RemoteTests.check_image_and_quit(ctx, r, image, "inside a frame")
    RemoteTests.wait_ended(ctx, r, "")
    ctx.check(r.stderr.include?("the exchange ended: end of file") ||
              r.stderr.include?("the exchange ended: the connection closed"),
              "inside a frame: stderr #{r.stderr.inspect}")
    RemoteTests.check_peer(ctx, r.peer)
  end

  # Between frames: no yield is due for a long time.  Where the main
  # loop's hang-up watch sees the close (Linux), it ends the exchange
  # before the read; where poll(2) reports no hang-up for a socket whose
  # peer closed (macOS), the read's write fails and ends it.
  pol = RemoteTests::Policy.new
  pol.image_default = image
  QemuRun.with(qemu: ctx.qemu, policy: pol,
               args: RemoteTests.device(quantum: 10**12)) do |r|
    r.boot_to_prompt
    RemoteTests.map(r)
    n = r.peer.frames.size
    r.peer.close
    sleep 0.5
    RemoteTests.check_image_and_quit(ctx, r, image, "between frames")
    RemoteTests.wait_ended(ctx, r, "the connection closed")
    ctx.check_equal(n, r.peer.frames.size, "between frames: frames")
  end

  # A failed write: the server closes after the fifth of a run of posted
  # writes, which overflows the connection's small buffer, so that QEMU
  # is still writing then.
  pol = RemoteTests::Policy.new
  pol.image_default = image
  pol.windows = [[0x80_0000, 0x1000]]
  pol.credit = 65_535
  posted = 0
  pol.define_singleton_method(:posted) do |peer, f|
    super(peer, f)
    posted += 1
    peer.close if posted == 5
  end
  QemuRun.with(qemu: ctx.qemu, policy: pol, felink_rcvbuf: 1000,
               args: RemoteTests.device(quantum: 10**12)) do |r|
    r.boot_to_prompt
    RemoteTests.map(r)
    r.forth(": pw 0 do i fe000000 l! loop ;")
    r.forth("400 pw")
    RemoteTests.wait_ended(ctx, r, "the connection closed")
    RemoteTests.check_image_and_quit(ctx, r, image, "a failed write")
    ctx.check_equal(5, r.peer.frames.count(&:posted?),
                    "a failed write: posted writes read")
  end

  # A listening character device: the first client carries the exchange,
  # the second receives nothing, BYE included.
  path = "#{Dir.tmpdir}/cm2qt-listen-#{$$}.sock"
  pol = RemoteTests::Policy.new
  pol.image_default = image
  QemuRun.with(qemu: ctx.qemu,
               args: ["-chardev", "socket,id=listen,path=#{path}," \
                                  "server=on,wait=on"] +
                     RemoteTests.device(chardev: "listen")) do |r|
    deadline = Time.now + 30
    sleep 0.02 until File.socket?(path) || Time.now > deadline
    peer = VmeRemote::Peer.new(UNIXSocket.new(path), pol).start
    r.boot_to_prompt
    RemoteTests.map(r)
    ctx.check_equal("0", RemoteTests.last_word(r.forth("fe000000 l@ u.")),
                    "listening: read while attached")
    peer.close
    RemoteTests.wait_ended(ctx, r, "the connection closed")
    second = UNIXSocket.new(path)
    RemoteTests.check_image_and_quit(ctx, r, image, "listening")
    got = second.read
    ctx.check_equal("", got.to_s, "listening: bytes on the second connection")
    second.close
    RemoteTests.check_peer(ctx, peer)
  ensure
    FileUtils.rm_f(path)
  end
end

# With the bus kept busy by a test-slave write past the next yield's time,
# the forwarded read after it is preceded by the yield, stamped at its due
# time and not pausable: the CPU is about to be held, not between
# instructions.
Testing.test("remote-advance") do |ctx|
  quantum = 100_000
  pol = RemoteTests::Policy.new
  QemuRun.with(qemu: ctx.qemu, policy: pol, trace: ["vme_bus_access"],
               args: RemoteTests.device(quantum: quantum) +
                     RemoteTests.testdev(delay: 150_000)) do |r|
    r.boot_to_prompt
    RemoteTests.map(r)
    r.forth(": a fe000000 l@ drop 1 fe100000 l! fe000004 l@ drop ;")
    r.forth("a")
    fr = r.peer.entries
    i = fr.rindex { |f, _| f.type == VmeRemote::ACCESS && f.address == 0x80_0000 }
    first, first_ans = fr[i]
    rest = fr[(i + 1)..].map(&:first)
    yld, rd = rest
    ctx.check_equal(VmeRemote::READ, first.kind, "first frame")
    ctx.check_equal([:yield, :access], [yld&.name, rd&.name],
                    "frames after the first read")
    ctx.check_equal(first_ans.completion + quantum, yld.stamp, "yield stamp")
    ctx.check(!yld.pausable?, "the yield before a held cycle is pausable")
    ctx.check_equal(0x80_0004, rd.address, "the second read")
    w = r.trace_lines("vme_bus_access").select { |t| t[:addr] == 0x90_0000 }.last
    ctx.check_equal(w[:completion], rd.stamp,
                    "read stamp (the test slave's write completion)")
    RemoteTests.check_peer(ctx, r.peer)
  end
end

# quit, SIGTERM and a guest power-off each send BYE with the clock.
Testing.test("remote-bye") do |ctx|
  ways = {
    "quit" => ->(r) { r.hmp_send("quit\n") },
    "SIGTERM" => ->(r) { r.kill("TERM") },
    # The power-off bit of the auxiliary register 2 (PA 0xF_F1A0_1000).
    "power-off" => lambda do |r|
      r.forth("f1a01000 f fe300000 1000 map-pages")
      r.type("1 fe300000 c!")
    end,
  }
  ways.each do |how, stop|
    QemuRun.with(qemu: ctx.qemu, policy: RemoteTests::Policy.new,
                 args: RemoteTests.device) do |r|
      r.boot_to_prompt
      RemoteTests.map(r)
      r.forth("fe000000 l@ drop")
      stop.call(r)
      st = r.wait_exit(30)
      ctx.check(st.success?, "#{how}: exit status #{st}") unless how == "SIGTERM"
      r.peer.wait_for(10, "#{how}: BYE") { r.peer.ended }
      fr = r.peer.frames
      ctx.check_equal(:bye, fr.last.name, "#{how}: last frame")
      ctx.check(fr.last.stamp >= fr[-2].stamp, "#{how}: BYE stamp")
      RemoteTests.check_peer(ctx, r.peer)
    end
  end
  RemoteTests.bye_would_block(ctx)
end

# While forwarding runs, BYE's clock is no later than one quantum after
# the last reply (section 5.2), even when QEMU stops the CPU after the
# instruction that crosses the next yield's time and before the yield
# timer runs, which leaves the clock past that time by less than one
# instruction; vme-remote then caps BYE's clock at the yield's time.  The
# test runs at -icount shift=10 to make that window frequent: a 10 ms
# quantum is then under 10,000 instructions, so the CPU crosses a yield's
# time thousands of times a host second (against 625,000 instructions a
# quantum at shift 4), and a crossing overshoots unless the time falls on
# an instruction boundary.  Quitting after a random number of yields
# during the boot lands in the window in most rounds; the rounds whose
# BYE was capped are counted from the trace.
# BYE_BOUND_ROUNDS sets the number of rounds.
Testing.test("remote-bye-bound") do |ctx|
  rounds = Integer(ENV.fetch("BYE_BOUND_ROUNDS", "40"))
  capped = 0
  rounds.times do |i|
    QemuRun.with(qemu: ctx.qemu, policy: RemoteTests::Policy.new,
                 icount: "shift=10,sleep=off,align=off",
                 trace: ["vme_remote_bye_capped"],
                 args: RemoteTests.device) do |r|
      yields = 1 + rand(300)
      what = "round #{i}, quit after #{yields} yields"
      r.peer.wait_for(60, "#{what}: the yields") do |log|
        log.count { |f, _| f.type == VmeRemote::YIELD } >= yields
      end
      r.hmp_send("quit\n")
      st = r.wait_exit(30)
      ctx.check(st.success?, "#{what}: QEMU exit status #{st}")
      r.peer.wait_for(10, "#{what}: BYE") { r.peer.ended }
      ctx.check_equal(:bye, r.peer.frames.last.name, "#{what}: last frame")
      RemoteTests.check_peer(ctx, r.peer)
      capped += 1 if r.qemu_log.include?("vme_remote_bye_capped")
    end
  end
  puts "    rounds whose BYE was capped: #{capped} of #{rounds}"
end

module RemoteTests
  # A peer that stops reading, with the socket's buffer full: BYE would
  # block, so QEMU drops it and quit still ends QEMU with status 0.  The
  # socket holds 1,000 bytes; the peer stops reading after a marker read,
  # and the guest then makes 25 posted writes of 40 bytes, which fill it.
  # The peer then finds the end of file, or a truncated frame if part of
  # BYE fitted, never a BYE.
  def self.bye_would_block(ctx)
    pol = Policy.new
    pol.windows = [[0x80_0000, 0x1000]]
    QemuRun.with(qemu: ctx.qemu, policy: pol, felink_rcvbuf: 1000,
                 trace: ["vme_remote_bye_dropped"],
                 args: device(quantum: 10**15)) do |r|
      k = r.felink_capacity / 40
      ctx.check_equal(0, r.felink_capacity % 40, "socket capacity")
      pol.credit = k
      pol.on_access = lambda do |peer, f|
        next unless f.kind == VmeRemote::READ && f.address == 0x80_0010
        peer.hold_reading
        nil
      end
      r.boot_to_prompt
      map(r)
      r.forth(": pw 0 do 1 fe000000 l! loop ;")
      r.forth("fe000010 l@ drop")
      r.forth("#{k.to_s(16)} pw")
      quit(ctx, r)
      ctx.check(r.qemu_log.include?("vme_remote_bye_dropped"),
                "BYE was not dropped")
      r.peer.resume_reading
      r.peer.wait_for(10, "the peer's end") { r.peer.ended }
      ctx.check(r.peer.frames.none? { |f| f.type == VmeRemote::BYE },
                "the peer read a BYE")
      ctx.check(["eof", "eof in frame"].include?(r.peer.ended),
                "the channel ended with #{r.peer.ended}")
    end
  end
end

# Under minor 1, full 32-bit writes inside a posting window go out POSTED
# while credit lasts.  A write outside the windows, a narrow write inside
# one (narrow cycles do not post, design-febi 6.5), and a write once the
# credit is spent wait for their replies.  Under minor 0 nothing is posted.
Testing.test("remote-posting") do |ctx|
  addrs = [0x80_0000, 0x80_000c, 0x80_000e, 0x80_0004, 0x80_0008, 0x80_0010,
           0x80_1000]
  [[1, [true, false, false, true, true, false, false]],
   [0, [false] * 7]].each do |minor, want|
    pol = RemoteTests::Policy.new
    pol.minor = minor
    if minor == 1
      pol.windows = [[0x80_0000, 0x1000]]
      pol.credit = 2
    end
    QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
      r.boot_to_prompt
      RemoteTests.map(r)
      # A posted write, leaving a credit of 1; a byte and a halfword
      # write, synchronous although credit remains, each reply restoring
      # the credit of 2; two posted writes; one with the credit spent; one
      # outside the window.
      r.forth(": p 11 fe000000 l! 33 fe00000c c! 4455 fe00000e w! ;")
      r.forth(": q 22 fe000004 l! 66 fe000008 l! 77 fe000010 l! ;")
      r.forth(": s 88 fe001000 l! ;")
      r.forth("p q s")
      writes = r.peer.frames.select { |f| RemoteTests.access?(f, VmeRemote::WRITE) }
      ctx.check_equal(addrs, writes.map(&:address), "minor #{minor}: writes")
      ctx.check_equal(want, writes.map(&:posted?), "minor #{minor}: posted")
      m = r.forth("fe000000 l@ fe000004 l@ fe00000c l@ fe000008 l@ .s")
      ctx.check_equal(%w[11 22 33004455 66], m.pre_match.split.last(4),
                      "minor #{minor}: values read back")
      m = r.forth("fe000010 l@ fe001000 l@ .s")
      ctx.check_equal(%w[77 88], m.pre_match.split.last(2),
                      "minor #{minor}: values read back")
      RemoteTests.check_peer(ctx, r.peer)
    end
  end
end

module RemoteTests
  def self.wait_status(r, want, timeout = 10)
    deadline = Time.now + timeout
    loop do
      st = r.hmp("info status")
      return st if st.include?(want)
      raise "VM status #{st.strip.inspect}, waiting for #{want}" if
        Time.now > deadline
      sleep 0.02
    end
  end

  # The index of the log entry whose reply carried PAUSE.
  def self.pause_index(peer)
    peer.entries.index { |_, a| a&.pause }
  end

  # A policy that PAUSEs the first pausable yield once armed.
  def self.pause_policy
    pol = Policy.new
    pol.on_yield = lambda do |_, f|
      next unless pol.armed && f.pausable?
      pol.armed = false
      VmeRemote::Answer.new(status: VmeRemote::OK, completion: f.stamp, pause: true)
    end
    pol
  end

  # No frame goes out for a while: the VM is stopped and the device
  # withholds its frames.
  def self.check_quiet(ctx, r, what)
    n = r.peer.frames.size
    sleep 0.5
    ctx.check_equal(n, r.peer.frames.size, "#{what}: frames while stopped")
    wait_status(r, "paused")
  end

  # After cont: the frames from the PAUSE reply on, the yields first.
  def self.after_pause(r, i, until_kind: nil)
    r.peer.wait_for(10, "frames after cont") do |log|
      rest = log[(i + 1)..].map(&:first)
      until_kind ? rest.any? { |f| access?(f, until_kind) } : rest.size >= 2
    end
    r.peer.entries[(i + 1)..].map(&:first)
  end
end

module RemoteTests
  # The RESET after the PAUSE reply at log index i, with the frames between,
  # which must be yields due by the reset's time, none pausable.
  def self.check_reset_after_pause(ctx, r, i, what)
    rest = after_pause(r, i, until_kind: VmeRemote::RESET)
    k = rest.index { |f| access?(f, VmeRemote::RESET) }
    ctx.check(rest[0...k].all? { |f| f.type == VmeRemote::YIELD },
              "#{what}: frames before the RESET: #{rest[0...k].map(&:name)}")
    ctx.check(rest[0...k].all? { |f| f.stamp <= rest[k].stamp },
              "#{what}: a yield after the reset's time came first")
    ctx.check(rest[0..k].none?(&:pausable?),
              "#{what}: a withheld yield went out pausable")
  end
end

# A PAUSE on a reply to a pausable yield stops the VM; no frame goes out
# until cont; then the yields that fell due, each one quantum after the
# last reply (the server checks the times).  A PAUSE withholds yields
# alone: a system_reset during the pause, and one sent while the server
# delays its PAUSE reply, which QEMU handles after the stop, end the PAUSE
# and send their RESET at once, after the yields due by then, while the
# VM stays stopped.  quit during the pause sends BYE.
Testing.test("remote-pause") do |ctx|
  [:plain, :reset, :reset_during_reply, :quit].each do |mode|
    pol = RemoteTests.pause_policy
    delaying = Queue.new
    if mode == :reset_during_reply
      pol.before = lambda do |_, f|
        next unless pol.armed && f.type == VmeRemote::YIELD && f.pausable?
        delaying << f.seq
        sleep 0.5
      end
    end
    QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
      r.boot_to_prompt
      r.monitor
      pol.armed = true
      if mode == :reset_during_reply
        Timeout.timeout(10) { delaying.pop }
        r.hmp_send("system_reset\n")
        r.monitor_wait_prompt
      end
      RemoteTests.wait_status(r, "paused")
      i = RemoteTests.pause_index(r.peer)
      paused_at = r.peer.entries[i][0].stamp
      case mode
      when :plain
        RemoteTests.check_quiet(ctx, r, mode)
        r.hmp("cont")
        rest = RemoteTests.after_pause(r, i)
        ctx.check_equal(:yield, rest.first.name, "plain: first frame after cont")
        ctx.check_equal(paused_at + RemoteTests::QUANTUM, rest.first.stamp,
                        "plain: first yield's stamp")
      when :reset, :reset_during_reply
        r.hmp("system_reset") if mode == :reset
        RemoteTests.check_reset_after_pause(ctx, r, i, mode)
        RemoteTests.check_quiet(ctx, r, mode)
        r.hmp("cont")
        r.expect(/0 > /, 60)
      when :quit
        RemoteTests.check_quiet(ctx, r, mode)
        RemoteTests.quit(ctx, r)
        r.peer.wait_for(10, "BYE") { r.peer.ended }
        ctx.check_equal([:bye], r.peer.frames[(i + 1)..].map(&:name),
                        "quit: frames after the PAUSE")
      end
      RemoteTests.check_peer(ctx, r.peer)
    end
  end
end

# With a 50 us quantum, reads of an absent address hold the CPU for the
# bus timeout; the yields inside a hold are not pausable, and a PAUSE on
# the first yield after a hold stops the VM before another cycle starts.
Testing.test("remote-pause-hold") do |ctx|
  quantum = 50_000
  pol = RemoteTests::Policy.new
  held = false
  pol.on_yield = lambda do |_, f|
    next unless pol.armed
    held ||= !f.pausable?
    next unless held && f.pausable?
    pol.armed = false
    VmeRemote::Answer.new(status: VmeRemote::OK, completion: f.stamp, pause: true)
  end
  QemuRun.with(qemu: ctx.qemu, policy: pol, trace: ["vme_bus_access"],
               args: RemoteTests.device(quantum: quantum)) do |r|
    r.boot_to_prompt
    RemoteTests.map(r)
    r.forth(": h 0 do fe101000 cpeek drop loop ;")
    r.monitor
    pol.armed = true
    r.type("20 h")
    RemoteTests.wait_status(r, "paused")
    RemoteTests.check_quiet(ctx, r, "hold")
    i = RemoteTests.pause_index(r.peer)
    paused = r.peer.entries[i][0]
    holds = r.trace_lines("vme_bus_access").select { |t| t[:addr] == 0x90_1000 }
    ctx.check(!holds.empty?, "no absent reads before the PAUSE")
    ctx.check(holds.all? { |t| t[:start] <= paused.stamp },
              "a cycle started after the PAUSE")
    yields = r.peer.frames.select { |f| f.type == VmeRemote::YIELD }
    inside = yields.select do |y|
      holds.any? { |t| y.stamp > t[:start] && y.stamp < t[:completion] }
    end
    ctx.check(!inside.empty?, "no yields inside a hold")
    ctx.check(inside.none?(&:pausable?), "a yield inside a hold is pausable")
    r.hmp("cont")
    r.expect(/ ok\r?\n/, 60)
    RemoteTests.check_peer(ctx, r.peer)
  end
end

# The order of design section 6.4 in which a reset overtakes a PAUSE.  The
# guest, from its NVRAM script, reads the window in a loop with a delay
# between reads, so pausable yields come between the reads.  Each round:
#   1. "device_add nosuch" on monitor A and "system_reset" on monitor B,
#      without their newlines;
#   2. the peer holds its reply to a pausable yield, so the CPU thread
#      holds the BQL;
#   3. one more byte to A and to B, a space, and a wait of 10 to 20 ms,
#      so that the main thread leaves its poll and waits for the BQL.  HMP
#      reads one byte per main-loop pass; with a space on A only, as
#      section 11.5 words step 3, B's newline was read a pass before A's
#      in every one of some 70 rounds on macOS, so the reset never
#      followed the device_add;
#   4. the newlines to A and B;
#   5. the peer answers the held yield without PAUSE, and with PAUSE the
#      first pausable yield after a random delay of up to 0.5 ms.
# The failing device_add drains RCU, which releases the BQL; a PAUSE that
# arrives then is overtaken by the reset system_reset requests in the same
# pass, which ends the PAUSE: the due yields and the RESET follow at once
# and the VM runs on.  A PAUSE outside that wait stops the VM, and the
# reset still sends its RESET at once.  The random delay spreads the
# PAUSE over both cases; with the very next yield, as section 11.5 words
# step 5, the PAUSE landed before the newlines' pass in every round we
# ran, the CPU thread taking the BQL back before the main thread could.
# Either way no guest access comes between the PAUSE reply and the RESET.
#
# A reboot sends a yield every quantum for some 8.5 s of virtual time, so
# rounds do not wait for it: the guest's read loop is waited for before
# the first round and every 25th.
module RemoteTests
  PAUSE_DELAY_MAX = 0.0005
  NVRAM_LOOP = ["use-nvramrc?=true",
                "nvramrc=ff800000 d fe000000 1000 map-pages " \
                ": rdl begin fe000000 l@ drop 400 0 do loop again ; rdl"].freeze

  class HoldingPolicy < Policy
    def initialize
      super
      @held = Queue.new
      @release = Queue.new
      @hold_next = false
      @pause_at = nil
    end

    attr_accessor :hold_next

    # Called on the peer thread before each reply.
    def before_reply(_peer, f)
      return unless @hold_next && f.type == VmeRemote::YIELD && f.pausable?
      @hold_next = false
      @held << f.seq
      @release.pop
    end

    def yield_(peer, f)
      ans = super
      return ans unless @pause_at && f.pausable? && Time.now >= @pause_at
      @pause_at = nil
      VmeRemote::Answer.new(status: VmeRemote::OK, completion: f.stamp, pause: true)
    end

    def wait_held(timeout) = Timeout.timeout(timeout) { @held.pop }

    # Answer the held yield, then PAUSE the first pausable yield 'delay'
    # seconds later.
    def release(delay)
      @pause_at = Time.now + delay
      @release << true
    end
  end

  # Wait until the guest reads the window: it is in its loop.
  def self.wait_guest_reads(r, timeout)
    r.peer.clear_log
    seen = 0
    r.peer.wait_for(timeout, "guest reads") do |log|
      found = (seen...log.size).any? { |j| access?(log[j][0], VmeRemote::READ) }
      seen = log.size
      found
    end
  end

  # One round's outcome, from the frames since the log was cleared:
  # :overtaken (the RESET follows the PAUSE and the VM runs on), :stopped
  # (the RESET follows the PAUSE in a stopped VM) or :reset_first (the
  # reset came before the PAUSE).  Continues a stopped VM.
  def self.round_outcome(ctx, r, n)
    deadline = Time.now + 30
    loop do
      log = r.peer.entries
      pause = log.index { |_, a| a&.pause }
      reset = log.index { |f, _| access?(f, VmeRemote::RESET) }
      if pause && reset && reset > pause
        between = log[(pause + 1)...reset].map(&:first)
        ctx.check(between.all? { |f| f.type == VmeRemote::YIELD },
                  "round #{n}: frames between PAUSE and RESET: " \
                  "#{between.map { |f| f.kind_name || f.name }}")
        # The PAUSE's stop, if it comes, comes within a pass of the main
        # loop.
        sleep 0.05
        return :overtaken unless r.hmp("info status").include?("paused")
        r.hmp("cont")
        return :stopped
      end
      paused = pause && r.hmp("info status").include?("paused")
      r.hmp("cont") if paused && reset
      return :reset_first if reset && pause && reset < pause
      raise "round #{n}: no PAUSE and RESET" if Time.now > deadline
      sleep 0.01
    end
  end
end

Testing.test("remote-pause-reset") do |ctx|
  rounds = Integer(ENV.fetch("PAUSE_RESET_ROUNDS", "200"))
  pol = RemoteTests::HoldingPolicy.new
  rng = Random.new(2)
  outcomes = Hash.new(0)
  QemuRun.with(qemu: ctx.qemu, policy: pol, monitors: 2,
               prom_env: RemoteTests::NVRAM_LOOP,
               args: RemoteTests.device(quantum: 20_000)) do |r|
    r.connect_console
    r.monitor(0)
    r.monitor(1)
    rounds.times do |n|
      RemoteTests.wait_guest_reads(r, 120) if (n % 25).zero?
      r.peer.clear_log
      r.hmp_send("device_add nosuch", 0)
      r.hmp_send("system_reset", 1)
      r.monitor_expect("device_add nosuch", 0)
      r.monitor_expect("system_reset", 1)
      pol.hold_next = true
      pol.wait_held(30)
      r.hmp_send(" ", 0)
      r.hmp_send(" ", 1)
      sleep rng.rand(0.010..0.020)
      r.hmp_send("\n", 0)
      r.hmp_send("\n", 1)
      pol.release(rng.rand(0.0..RemoteTests::PAUSE_DELAY_MAX))
      r.monitor_wait_prompt(0)
      r.monitor_wait_prompt(1)
      outcomes[RemoteTests.round_outcome(ctx, r, n)] += 1
    end
    RemoteTests.check_peer(ctx, r.peer)
  end
  puts "    outcomes of #{rounds} rounds: #{outcomes}"
  ctx.check(outcomes[:overtaken].positive?,
            "no round in which the reset overtook the PAUSE")
end

# The workload of reply-delay and remote-monitor-ops, which the firmware
# runs from its NVRAM, so that a run takes no console input: writes and
# reads in the window, printed; two idle stretches of some 150 yields each;
# then a marker write at the window's last word.
module RemoteTests
  MARKER = 0x80_0ffc
  WORKLOAD = ["use-nvramrc?=true",
              "nvramrc=ff800000 d fe000000 1000 map-pages " \
              ": wr 10 0 do i 3 * fe000000 i 4 * + l! loop ; " \
              ": rd 10 0 do fe000000 i 4 * + l@ . loop cr ; " \
              ": idle 20000 0 do loop ; " \
              "wr rd idle rd idle .\" MARK\" cr 1 fe000ffc l!"].freeze
  WORKLOAD_QUANTUM = 1_000_000

  def self.marker?(f) = access?(f, VmeRemote::WRITE) && f.address == MARKER

  # What two runs must agree on: every field of every frame, stamps
  # included, up to the marker.
  def self.frames_to_marker(peer)
    fr = peer.frames
    fr[0..fr.index { |f| marker?(f) }].map do |f|
      f.to_h.slice(:type, :flags, :seq, :stamp, :kind, :width, :am, :level,
                   :address, :data, :reason)
    end
  end

  def self.transcript_to_marker(r)
    t = r.transcript
    t[0, t.index("MARK") + 4]
  end

  # A register file whose replies are a function of the frames alone, and
  # which delays the host time of chosen replies.  'delays' maps
  # [:read | :write | :yield, n] (the nth such frame from the workload's
  # first write on) to seconds.  Each delayed frame is announced on
  # 'delaying' before the delay; replied_at maps its sequence number to the
  # host time its reply went out.
  class DelayPolicy < Policy
    attr_reader :delaying, :replied_at

    def initialize(delays = {})
      super(delay: 1000)
      @delays = delays
      @counts = Hash.new(0)
      @started = false
      @delaying = Queue.new
      @replied_at = {}
    end

    def before_reply(_peer, f)
      @started ||= RemoteTests.access?(f, VmeRemote::WRITE)
      return unless @started
      key = f.type == VmeRemote::YIELD ? :yield : f.kind_name
      @counts[key] += 1
      d = @delays[[key, @counts[key]]]
      return unless d
      @delaying << f.seq
      sleep d
      @replied_at[f.seq] = Time.now
    end
  end

  # Run the workload to its marker; return its frames and transcript.  The
  # block runs while the workload does.
  def self.workload(ctx, pol, args: [])
    QemuRun.with(qemu: ctx.qemu, policy: pol, prom_env: WORKLOAD,
                 console_wait: true,
                 args: device(quantum: WORKLOAD_QUANTUM) + args) do |r|
      r.connect_console
      yield r if block_given?
      r.peer.wait_for(120, "the marker") { |log| log.any? { |f, _| marker?(f) } }
      r.expect(/MARK/, 30)
      check_peer(ctx, r.peer)
      [frames_to_marker(r.peer), transcript_to_marker(r)]
    end
  end
end

# Invariant I12: delaying replies in host time changes nothing the guest
# or the peer sees.  The second run delays some replies by up to two
# seconds while the harness asks the monitor for the status every 10 ms.
Testing.test("remote-reply-delay") do |ctx|
  prompt = RemoteTests.workload(ctx, RemoteTests::DelayPolicy.new)
  delays = { [:read, 2] => 1.0, [:read, 9] => 0.3, [:write, 5] => 0.2,
             [:yield, 3] => 2.0, [:yield, 20] => 0.5 }
  pol = RemoteTests::DelayPolicy.new(delays)
  delayed = RemoteTests.workload(ctx, pol) do |r|
    r.monitor
    Thread.new do
      loop do
        r.hmp("info status")
        sleep 0.01
      end
    rescue IOError, SystemCallError, RuntimeError
      nil
    end
  end
  ctx.check_equal(delays.size, pol.replied_at.size, "delayed replies")
  ctx.check(prompt[0].size > 100, "too few frames (#{prompt[0].size})")
  ctx.check_equal(prompt[0].size, delayed[0].size, "frame count")
  i = prompt[0].zip(delayed[0]).index { |a, b| a != b }
  ctx.check(i.nil?, "frame #{i}: #{prompt[0][i]} vs #{delayed[0][i]}") if i
  ctx.check(prompt[1] == delayed[1], "the transcripts differ")
end

module RemoteTests
  # The workload with one reply delayed by half a second; the block gets
  # the run and the delayed frame's sequence number once the delay starts.
  def self.delayed_op(ctx, which, args: [])
    pol = DelayPolicy.new(which => 0.5)
    QemuRun.with(qemu: ctx.qemu, policy: pol, prom_env: WORKLOAD,
                 console_wait: true,
                 args: device(quantum: WORKLOAD_QUANTUM) + args) do |r|
      r.connect_console
      r.monitor
      seq = Timeout.timeout(120) { pol.delaying.pop }
      yield r, seq, pol
    end
  end

  # Send a monitor command during the delay and wait for its prompt; the
  # command takes effect only after the delayed reply.
  def self.command_after_reply(ctx, r, pol, seq, cmd)
    r.hmp_send("#{cmd}\n")
    out = r.monitor_wait_prompt(timeout: 60)
    ctx.check(pol.replied_at.key?(seq) && Time.now > pol.replied_at[seq],
              "#{cmd} finished before the delayed reply")
    out
  end

  # qemu-img: QEMU_IMG, else the one built beside qemu-system-sparc, else
  # the PATH's.
  def self.qemu_img(qemu)
    beside = File.join(File.dirname(qemu), "qemu-img")
    ENV.fetch("QEMU_IMG") { File.executable?(beside) ? beside : "qemu-img" }
  end

  # A blank 16 MiB qcow2 disk for snapshots, made within 30 s.
  def self.qcow2(dir, qemu)
    pid = Process.spawn(qemu_img(qemu), "create", "-q", "-f", "qcow2",
                        "#{dir}/snap.qcow2", "16M", in: File::NULL)
    deadline = Time.now + 30
    until (st = Process.waitpid2(pid, Process::WNOHANG)&.last)
      if Time.now > deadline
        Process.kill("KILL", pid)
        Process.wait(pid)
        raise "qemu-img did not finish"
      end
      sleep 0.05
    end
    raise "qemu-img failed" unless st.success?
    "#{dir}/snap.qcow2"
  end
end

# stop, system_reset, savevm and quit, each issued while the peer delays a
# reply to an access and, in a second pass, to a yield, take effect only
# after the reply, without deadlock.
Testing.test("remote-monitor-ops") do |ctx|
  baseline = RemoteTests.workload(ctx, RemoteTests::DelayPolicy.new)
  img_dir = Dir.mktmpdir("cm2qt-img")
  begin
    img = RemoteTests.qcow2(img_dir, ctx.qemu)
    [[:read, 3], [:yield, 5]].each do |which|
      # stop and cont: the run equals the undisturbed one.
      pol = RemoteTests::DelayPolicy.new(which => 0.5)
      run = RemoteTests.workload(ctx, pol) do |r|
        r.monitor
        seq = Timeout.timeout(120) { pol.delaying.pop }
        RemoteTests.command_after_reply(ctx, r, pol, seq, "stop")
        RemoteTests.wait_status(r, "paused")
        sleep 0.3
        r.hmp("cont")
      end
      ctx.check(run == baseline, "#{which}: stop and cont changed the run")

      # system_reset: its RESET follows the delayed reply.
      RemoteTests.delayed_op(ctx, which) do |r, seq, p|
        RemoteTests.command_after_reply(ctx, r, p, seq, "system_reset")
        r.peer.wait_for(30, "RESET") do |log|
          log.count { |f, _| RemoteTests.access?(f, VmeRemote::RESET) } >= 2
        end
        fr = r.peer.frames
        delayed = fr.index { |f| f.seq == seq }
        reset = fr.rindex { |f| RemoteTests.access?(f, VmeRemote::RESET) }
        ctx.check(reset > delayed, "#{which}: RESET before the delayed reply")
        RemoteTests.check_peer(ctx, r.peer)
      end

      # savevm finds the link free; a loadvm of its snapshot closes the
      # connection in its reset, without a frame, and QEMU runs on.
      RemoteTests.delayed_op(ctx, which,
                             args: ["-drive", "if=none,id=snap,format=qcow2," \
                                              "file=#{img}"]) do |r, seq, p|
        out = RemoteTests.command_after_reply(ctx, r, p, seq, "savevm s#{which[0]}")
        ctx.check(!out.match?(/error/i), "#{which}: savevm: #{out.strip}")
        n = r.peer.frames.size
        r.peer.wait_for(60, "frames after savevm") { |log| log.size > n + 20 }
        out, = RemoteTests.loadvm(ctx, r, "s#{which[0]}", "#{which}: loadvm")
        ctx.check(!out.match?(/error/i), "#{which}: loadvm: #{out.strip}")
        RemoteTests.quit(ctx, r)
        RemoteTests.check_peer(ctx, r.peer)
      end

      # quit: BYE follows the delayed reply.
      RemoteTests.delayed_op(ctx, which) do |r, seq, _|
        r.hmp_send("quit\n")
        ctx.check(r.wait_exit(30).success?, "#{which}: quit: status #{r.status}")
        r.peer.wait_for(10, "BYE") { r.peer.ended }
        fr = r.peer.frames
        ctx.check_equal(:bye, fr.last.name, "#{which}: last frame")
        ctx.check(fr.index { |f| f.seq == seq } < fr.size - 1,
                  "#{which}: BYE before the delayed frame")
        RemoteTests.check_peer(ctx, r.peer)
      end
    end
  ensure
    FileUtils.rm_rf(img_dir)
  end
end

# More of section 5.2's REPLY rules: each broken rule detaches the device
# with reason 1, a field rule, and the window then reads the image.
Testing.test("remote-reply-rules") do |ctx|
  good = ->(f) { VmeRemote.reply(f.seq, completion: f.stamp) }
  cases = {
    "an unknown flag" =>
      ->(f) { VmeRemote.reply(f.seq, completion: f.stamp, flags: 0x08) },
    "PASS on a read" =>
      ->(f) { VmeRemote.reply(f.seq, completion: f.stamp, status: VmeRemote::PASS) },
    "levels with bit 7" =>
      ->(f) { VmeRemote.reply(f.seq, completion: f.stamp, irq: 0x80) },
    "levels with DISCONNECT" =>
      lambda do |f|
        VmeRemote.reply(f.seq, completion: f.stamp, status: VmeRemote::DISCONNECT,
                     irq: 1)
      end,
    "a credit above 65,535" =>
      ->(f) { VmeRemote.reply(f.seq, completion: f.stamp, credit: 65_536) },
    "a nonzero reserved byte" =>
      ->(f) { good.call(f).tap { |b| b.setbyte(26, 1) } },
    "a reply of the wrong length" =>
      ->(f) { good.call(f).tap { |b| b.setbyte(6, 41) } },
    "a reply of another type" =>
      ->(f) { good.call(f).tap { |b| b.setbyte(4, 0x81) } },
  }
  cases.each do |what, reply|
    RemoteTests.invalid_case(ctx, what, 1) do |pol|
      RemoteTests.on_first_read(pol) { |_, f| reply.call(f) }
    end
  end
  RemoteTests.invalid_case(ctx, "read data wider than the access", 1,
                           trigger: "fe000001 c@ drop") do |pol|
    RemoteTests.on_first_read(pol) do |_, f|
      VmeRemote.reply(f.seq, completion: f.stamp, data: 0x1234)
    end
  end
  RemoteTests.invalid_case(ctx, "a credit under minor 0", 1) do |pol|
    pol.minor = 0
    RemoteTests.on_first_read(pol) do |_, f|
      VmeRemote.reply(f.seq, completion: f.stamp, credit: 1)
    end
  end
end

# HELLO_REPLY's rules: a reply that breaks one fails the device's realize
# with a message naming the rule, and QEMU exits without another frame.
Testing.test("remote-hello-rules") do |ctx|
  hello = ->(**kw) { VmeRemote.hello_reply(**kw) }
  window = [0x80_0000, 0x1000]
  cases = {
    "bad magic" =>
      [hello.call.tap { |b| b.setbyte(0, 0x58) }, "bad header"],
    "a wrong sequence number" =>
      [hello.call.tap { |b| b.setbyte(8, 2) }, "bad header"],
    "a flag" =>
      [hello.call.tap { |b| b.setbyte(5, 1) }, "bad header"],
    "a wrong length" =>
      [hello.call.tap { |b| b.setbyte(6, 0x20) }, "bad header"],
    "an unknown status" =>
      [hello.call.tap { |b| b.setbyte(20, 9) }, "status 9 is unknown"],
    "a field that names no HELLO field" =>
      [hello.call(status: 2, field: 7), "field 7 with status 2"],
    "a field with status 0" =>
      [hello.call.tap { |b| b.setbyte(21, 40) }, "a field with status 0"],
    "a field with status 1" =>
      [hello.call(status: 1, field: 5), "field 5 with status 1"],
    "a nonzero byte after the field of a refusal" =>
      [hello.call(status: 2, field: 48).tap { |b| b.setbyte(295, 1) },
       "a nonzero byte after the field of a refusal"],
    "another major with status 2" =>
      [hello.call(status: 2, field: 48, major: 2),
       "major version 2 with status 2"],
    "a nonzero byte after the field of a major-1 refusal of the major" =>
      [hello.call(status: 1).tap { |b| b.setbyte(22, 1) },
       "a nonzero byte after the field of a refusal"],
    "a minor above the device's" =>
      [hello.call(minor: 2), "invalid HELLO_REPLY: version 1.2"],
    "levels with bit 7" =>
      [hello.call(irq: 0x80), "levels with bit 7"],
    "nine posting windows" =>
      [hello.call(windows: [window] * 8).tap { |b| b.setbyte(23, 9) },
       "9 posting windows"],
    "seventeen image entries" =>
      [hello.call.tap { |b| b.setbyte(24, 17) }, "17 image entries"],
    "a credit above 65,535" =>
      [hello.call(credit: 65_536), "a credit above 65535"],
    "posting under minor 0" =>
      [hello.call(minor: 0, windows: [window]), "posting under minor 0"],
    "a credit under minor 0" =>
      [hello.call(minor: 0, credit: 1), "posting under minor 0"],
    "nonzero reserved bytes" =>
      [hello.call.tap { |b| b.setbyte(37, 1) }, "nonzero reserved bytes"],
    "a posting window outside the device's" =>
      [hello.call(windows: [[0x84_0000, 4]]), "lies outside the device's"],
    "an empty posting window" =>
      [hello.call(windows: [[0x80_0000, 0]]), "lies outside the device's"],
    "a nonzero unused posting window" =>
      [hello.call.tap { |b| b.setbyte(40, 1) }, "unused posting window"],
    "a nonzero unused image entry" =>
      [hello.call.tap { |b| b.setbyte(104, 1) }, "unused image entry"],
  }
  cases.each do |what, (raw, msg)|
    pol = RemoteTests::Policy.new
    pol.define_singleton_method(:hello) { |_| { raw: raw } }
    QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
      st = r.wait_exit(30)
      ctx.check(!st.success?, "#{what}: QEMU exited with success")
      ctx.check(r.stderr.include?(msg), "#{what}: stderr #{r.stderr.inspect}")
      ctx.check_equal([VmeRemote::HELLO], r.peer.frames.map(&:type),
                      "#{what}: frames")
    end
  end
end

module RemoteTests
  # What "QEMU -version" prints after "QEMU emulator version ".
  def self.qemu_version(qemu)
    out = IO.popen([qemu, "-version", { in: File::NULL, err: File::NULL }],
                   &:read)
    out[/\AQEMU emulator version (.*)$/, 1]
  end
end

# HELLO's version string is "QEMU", a space and QEMU's full version, the
# one -version prints (vme-remote.rst QEMU's client); cm2-qemu's build
# makes that "VERSION (cm2-qemu REVISION)".  A QEMU in a cm2-qemu
# installation (cm2 design-frontend 7.4), whose bin/ has share/cm2-qemu
# beside it, must name the revision that the installation's REVISION
# records; a QEMU in a build tree may name any package version.  The
# server checks the field's rule, printable ASCII padded with NUL bytes,
# in every run.
Testing.test("remote-hello-version") do |ctx|
  share = File.expand_path("../share/cm2-qemu",
                           File.dirname(File.realpath(ctx.qemu)))
  if File.directory?(share)
    rev_file = File.join(share, "REVISION")
    ctx.check(File.file?(rev_file), "the installation has no #{rev_file}")
    package = "cm2-qemu #{Regexp.escape(File.read(rev_file).chomp)}"
  else
    package = "[ -~]+"
  end
  expected = /\AQEMU [0-9]+\.[0-9]+\.[0-9]+ \(#{package}\)\z/
  QemuRun.with(qemu: ctx.qemu, policy: RemoteTests::Policy.new,
               args: RemoteTests.device) do |r|
    r.peer.wait_for(30, "HELLO") do |log|
      log.any? { |f, _| f.type == VmeRemote::HELLO }
    end
    version = r.peer.hello.fields[:version]
    ctx.check(version.match?(expected),
              "version #{version.inspect}, expected #{expected.inspect}")
    ctx.check_equal("QEMU #{RemoteTests.qemu_version(ctx.qemu)}", version,
                    "HELLO's version against -version")
    RemoteTests.quit(ctx, r)
    RemoteTests.check_peer(ctx, r.peer)
  end
end

# HELLO's instruction_ns is 2^N under -icount shift=N, for N from 0 to 10
# (section 5.2), and it is the rate of the clock that stamps the frames: in
# a Forth loop of reads in the window, each answered at once, the gap from
# one read's completion to the next read's stamp is a whole number of
# instructions of instruction_ns each, the same number at every shift (a
# firmware interrupt can lengthen a gap, so the most frequent gap counts,
# and two of the fifteen gaps may differ from it).
# So a value that drifts from QEMU's instruction counting fails here, not
# as a refused session or a wrong clock (section 6.6).
Testing.test("remote-hello-icount") do |ctx|
  instructions = {}
  (0..10).each do |n|
    QemuRun.with(qemu: ctx.qemu, policy: RemoteTests::Policy.new,
                 icount: "shift=#{n},sleep=off,align=off",
                 args: RemoteTests.device) do |r|
      r.boot_to_prompt
      ns = r.peer.hello.fields[:instruction_ns]
      ctx.check_equal(1 << n, ns, "shift #{n}: instruction_ns")
      RemoteTests.map(r)
      r.forth(": t 0 do fe000000 l@ drop loop ;")
      r.forth("10 t")
      reads = r.peer.entries.select do |f, _|
        RemoteTests.access?(f, VmeRemote::READ) && f.address == 0x80_0000
      end
      ctx.check_equal(16, reads.size, "shift #{n}: reads")
      gaps = reads.each_cons(2).map do |(_, answer), (next_read, _)|
        next_read.stamp - answer.completion
      end
      gap, count = gaps.tally.max_by { |_, c| c }
      ctx.check(count >= gaps.size - 2, "shift #{n}: gaps #{gaps.tally}")
      ctx.check(gap.positive? && (gap % ns).zero?,
                "shift #{n}: gap #{gap} is not a whole number of " \
                "#{ns} ns instructions")
      instructions[n] = gap / ns
      RemoteTests.quit(ctx, r)
      RemoteTests.check_peer(ctx, r.peer)
    end
  end
  ctx.check_equal(1, instructions.values.uniq.size,
                  "instructions from a read's completion to the next " \
                  "read's stamp, by shift: #{instructions}")
end

module RemoteTests
  # The interrupt controller's pending bits, from the monitor.
  def self.pending(r)
    Integer(r.hmp("info pic")[/master: pending (0x\h+)/, 1], 16)
  end
end

# Levels the peer requests reach the interrupt controller after every
# device's reset: the levels of HELLO_REPLY and of the RESET reply at the
# start, and those of the RESET reply after system_reset.  VME IRQ2 is the
# controller's bit 1.
Testing.test("remote-reset-levels") do |ctx|
  pol = RemoteTests::Policy.new
  pol.irq = 1 << 1
  QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
    r.boot_to_prompt
    ctx.check_equal(0x2, RemoteTests.pending(r) & 0x2, "pending at the start")
    r.hmp("system_reset")
    r.expect(/0 > /, 60)
    ctx.check_equal(0x2, RemoteTests.pending(r) & 0x2,
                    "pending after system_reset")
    RemoteTests.check_peer(ctx, r.peer)
  end
end

module RemoteTests
  # A server that answers the first read after arming with DISCONNECT.
  def self.disconnect_on_read(pol)
    pol.on_access = lambda do |_, f|
      next unless pol.armed && f.kind == VmeRemote::READ
      pol.armed = false
      VmeRemote::Answer.new(status: VmeRemote::DISCONNECT, completion: f.stamp)
    end
  end

  # One loadvm: the server reads end of file, and the frames it reads
  # after the command was typed hold no RESET, so none came from the reset
  # with which the load begins (frames sent after the load would break
  # the time rules, which the server checks); QEMU runs on; once the VM
  # runs, no level is pending at the interrupt controller.  Returns the
  # HMP output and the frames after the command was typed.
  def self.loadvm(ctx, r, name, what)
    n = r.peer.frames.size
    out = r.hmp("loadvm #{name}", timeout: 60)
    r.peer.wait_for(10, "#{what}: end of file") { r.peer.ended }
    ctx.check_equal("eof", r.peer.ended, "#{what}: how the connection ended")
    after = r.peer.frames[n..]
    ctx.check(after.none? { |f| access?(f, VmeRemote::RESET) },
              "#{what}: a RESET after loadvm")
    r.hmp("cont") unless r.hmp("info status").include?("running")
    wait_status(r, "running")
    sleep 0.3
    ctx.check_equal(0, pending(r) & 0x2, "#{what}: level 2 pending")
    [out, after]
  end
end

# A snapshot load ends the exchange in its reset (vme-remote.rst
# Resuming): loadvm of a snapshot taken while the device was attached and
# asserted level 2, typed in a running and in a stopped VM, closes the
# connection with no frame after the load began; no level is pending once
# the restored VM runs; the window reads the image; and quit sends no BYE.
# A snapshot taken after a DISCONNECT, and a loadvm that fails after its
# reset, leave the same, and QEMU never aborts.  The failing load's
# snapshot holds the state of a test slave that its QEMU lacks.
Testing.test("remote-loadvm") do |ctx|
  dir = Dir.mktmpdir("cm2qt-img")
  begin
    img = RemoteTests.qcow2(dir, ctx.qemu)
    drive = ["-drive", "if=none,id=snap,format=qcow2,file=#{img}"]
    # No yield falls due during a test, so the server's log holds the
    # frames of the guest's accesses and of the resets alone.
    device = RemoteTests.device(quantum: 10**12)
    QemuRun.with(qemu: ctx.qemu, policy: RemoteTests::Policy.new,
                 args: device + RemoteTests.testdev + drive) do |r|
      r.boot_to_prompt
      out = r.hmp("savevm other", timeout: 60)
      ctx.check(!out.match?(/error/i), "savevm other: #{out.strip}")
      RemoteTests.quit(ctx, r)
    end
    [[:attached, false], [:attached, true], [:disconnected, false],
     [:failing, false]].each do |snap, stopped|
      what = "#{snap}#{stopped ? ', stopped' : ''}"
      pol = RemoteTests::Policy.new
      pol.irq = 1 << 1
      pol.image_default = 0x1234_5678
      RemoteTests.disconnect_on_read(pol)
      QemuRun.with(qemu: ctx.qemu, policy: pol, args: device + drive) do |r|
        r.boot_to_prompt
        RemoteTests.map(r)
        if snap == :disconnected
          pol.armed = true
          r.forth("fe000000 l@ drop")
        else
          ctx.check_equal(0x2, RemoteTests.pending(r) & 0x2,
                          "#{what}: level 2 pending while attached")
        end
        unless snap == :failing
          out = r.hmp("savevm a", timeout: 60)
          ctx.check(!out.match?(/error/i), "#{what}: savevm: #{out.strip}")
        end
        r.hmp("stop") if stopped
        out, after = RemoteTests.loadvm(ctx, r,
                                        snap == :failing ? "other" : "a", what)
        ctx.check_equal([], after.map(&:name), "#{what}: frames after loadvm")
        if snap == :failing
          ctx.check(out.match?(/error|fail/i), "#{what}: loadvm: #{out.strip}")
        else
          ctx.check(!out.match?(/error/i), "#{what}: loadvm: #{out.strip}")
          ctx.check_equal("12345678",
                          RemoteTests.last_word(r.forth("fe000000 l@ u.")),
                          "#{what}: read after loadvm")
        end
        n = r.peer.frames.size
        RemoteTests.quit(ctx, r)
        ctx.check_equal(n, r.peer.frames.size, "#{what}: frames after quit")
        RemoteTests.check_peer(ctx, r.peer)
      end
    end
  ensure
    FileUtils.rm_rf(dir)
  end
end

module RemoteTests
  # Wait until an incoming migration has loaded.
  def self.wait_incoming(r, timeout = 30)
    deadline = Time.now + timeout
    until r.hmp("info migrate").include?("completed")
      raise "the incoming migration did not complete" if Time.now > deadline
      sleep 0.05
    end
  end

  # A migration file of a QEMU whose exchange is attached; with pause, it
  # is taken while a PAUSE is pending.  Returns the PAUSE's time, or nil.
  def self.migration_file(ctx, path, pause:)
    pol = pause ? pause_policy : Policy.new
    paused_at = nil
    QemuRun.with(qemu: ctx.qemu, policy: pol, args: device) do |r|
      r.boot_to_prompt
      map(r)
      first = r.peer.frames.first(2)
      ctx.check_equal([VmeRemote::HELLO, VmeRemote::RESET],
                      [first[0].type, first[1].kind],
                      "the frames of a QEMU without -incoming")
      if pause
        pol.armed = true
        wait_status(r, "paused")
        paused_at = r.peer.entries[pause_index(r.peer)][0].stamp
      else
        r.hmp("stop")
      end
      out = r.hmp("migrate file:#{path}", timeout: 60)
      ctx.check(!out.match?(/error/i), "migrate: #{out.strip}")
      quit(ctx, r)
      check_peer(ctx, r.peer)
    end
    paused_at
  end
end

# A QEMU started with -S and -incoming defer sends no frame, HELLO
# included, neither for its start-up reset nor for a system_reset before
# migrate-incoming.  After migrate-incoming of a file that a QEMU migrated
# to during a PAUSE, and cont, it sends HELLO with RESUME and start_ns the
# PAUSE's time, and its first frame after HELLO_REPLY is the yield one
# quantum after it.  A file migrated without a PAUSE, and a system_reset
# between the load and cont, each make the device close the connection at
# cont without HELLO; a server that refuses RESUME makes it close after
# HELLO; in each, cont answers with the device's reason, and the window
# then reads 0.  A QEMU started without
# -incoming sends HELLO at realize and its start-up reset's RESET right
# after it (migration_file checks).
Testing.test("remote-resume") do |ctx|
  dir = Dir.mktmpdir("cm2qt-mig")
  begin
    paused_at = RemoteTests.migration_file(ctx, "#{dir}/paused", pause: true)
    RemoteTests.migration_file(ctx, "#{dir}/running", pause: false)

    # Resumed.
    pol = RemoteTests::Policy.new
    pol.resume_at = paused_at
    QemuRun.with(qemu: ctx.qemu, policy: pol, incoming: true,
                 args: RemoteTests.device) do |r|
      r.connect_console
      r.hmp("system_reset")
      r.hmp("migrate_incoming file:#{dir}/paused")
      RemoteTests.wait_incoming(r)
      sleep 0.2
      ctx.check(r.peer.frames.empty?, "resumed: frames before cont")
      r.hmp("cont")
      r.peer.wait_for(30, "resumed: frames after HELLO") { |log| log.size >= 3 }
      hello, first = r.peer.frames
      ctx.check_equal(VmeRemote::RESUME, hello.flags, "resumed: HELLO's flags")
      ctx.check_equal(paused_at, hello.stamp, "resumed: HELLO's start_ns")
      ctx.check_equal([:yield, paused_at + RemoteTests::QUANTUM],
                      [first.name, first.stamp], "resumed: the first frame")
      ctx.check_equal("0", RemoteTests.last_word(r.forth("fe000000 l@ u.")),
                      "resumed: a read")
      RemoteTests.quit(ctx, r)
      r.peer.wait_for(10, "resumed: BYE") { r.peer.ended }
      ctx.check_equal(:bye, r.peer.frames.last.name, "resumed: last frame")
      RemoteTests.check_peer(ctx, r.peer)
    end

    # Closed at cont.
    no_pause = "the loaded state holds no PAUSE to resume from"
    [["no PAUSE", "running", nil, false, no_pause],
     ["a reset after the load", "paused", paused_at, true, no_pause],
     ["RESUME refused", "paused", nil, false,
      "the server refused: it does not accept HELLO's flags (offset 5)"]].each do |what, file, expect, reset, why|
      pol = RemoteTests::Policy.new
      pol.resume_at = expect
      pol.image_default = 0x5a5a_5a5a
      QemuRun.with(qemu: ctx.qemu, policy: pol, incoming: true,
                   args: RemoteTests.device) do |r|
        r.connect_console
        r.hmp("migrate_incoming file:#{dir}/#{file}")
        RemoteTests.wait_incoming(r)
        r.hmp("system_reset") if reset
        # The device ends the exchange inside cont, so its message goes to
        # the monitor.
        out = r.hmp("cont")
        r.peer.wait_for(30, "#{what}: the end") { r.peer.ended }
        want = what == "RESUME refused" ? [:hello] : []
        ctx.check_equal(want, r.peer.frames.map(&:name), "#{what}: frames")
        ctx.check(out.include?("vme-remote: the exchange ended: #{why}\r\n"),
                  "#{what}: cont said #{out.inspect}")
        if reset
          r.expect(/0 > /, 60)
          RemoteTests.map(r)
        end
        ctx.check_equal("0", RemoteTests.last_word(r.forth("fe000000 l@ u.")),
                        "#{what}: a read")
        RemoteTests.quit(ctx, r)
        ctx.check(want.size == r.peer.frames.size, "#{what}: BYE sent")
        RemoteTests.check_peer(ctx, r.peer)
      end
    end
  ensure
    FileUtils.rm_rf(dir)
  end
end

# QMP's xen-save-devices-state, more accesses, a stop and
# xen-load-devices-state turn the clock back under a live exchange; the
# next access starts before the last completion, so the device closes the
# connection without a frame, with no bus abort, and the window then reads
# the image.  QEMU's xen-load-devices-state loads the state and
# then aborts outside Xen: migration_incoming_state_destroy() unregisters
# a yank instance that the command never registered, and
# yank_unregister_instance() asserts that it exists.  The test is skipped
# when QEMU aborts there.
Testing.test("remote-time-limit") do |ctx|
  dir = Dir.mktmpdir("cm2qt-xen")
  begin
    pol = RemoteTests::Policy.new
    pol.image_default = 0x5a5a_5a5a
    pol.poke(0x80_0000, 0x1234)
    QemuRun.with(qemu: ctx.qemu, policy: pol, qmp: true,
                 args: RemoteTests.device) do |r|
      r.boot_to_prompt
      RemoteTests.map(r)
      ctx.check_equal("1234", RemoteTests.last_word(r.forth("fe000000 l@ u.")),
                      "a read while attached")
      r.qmp("xen-save-devices-state",
            { "filename" => "#{dir}/devices", "live" => false })
      r.hmp("cont") unless r.hmp("info status").include?("running")
      5.times { r.forth("fe000000 l@ drop") }
      n = r.peer.frames.size
      r.hmp("stop")
      begin
        r.qmp("xen-load-devices-state", { "filename" => "#{dir}/devices" })
      rescue RuntimeError
        raise unless r.wait_exit(10) &&
                     r.stderr.include?("yank_unregister_instance")
        ctx.skip("xen-load-devices-state aborts this QEMU in " \
                 "yank_unregister_instance()")
      end
      r.hmp("cont")
      r.type("fe000000 l@ u.")
      r.expect(/5a5a5a5a/, 60)
      RemoteTests.wait_ended(ctx, r, "a cycle starts before the last completion")
      r.peer.wait_for(10, "end of file") { r.peer.ended }
      ctx.check_equal(n, r.peer.frames.size, "frames after the load")
      ctx.check(!r.exited?, "QEMU exited: #{r.stderr}")
      RemoteTests.check_peer(ctx, r.peer)
    end
  ensure
    FileUtils.rm_rf(dir)
  end
end

module RemoteTests
  def self.hold_pause_stop(r, on)
    r.hmp("qom-set /machine/peripheral/vr x-hold-pause-stop #{on}")
  end

  # After the PAUSE reply at log index i, the yields that fell due, each
  # one quantum after the last reply (the server checks), and then those
  # of a running guest.
  def self.check_yields_after(ctx, r, i, what)
    r.peer.wait_for(10, "#{what}: yields after the PAUSE") do |log|
      log[(i + 1)..].count { |f, _| f.type == VmeRemote::YIELD } >= 3
    end
    ctx.check(r.peer.frames[(i + 1)..].first(3).all? { |f| f.type == VmeRemote::YIELD },
              "#{what}: frames after the PAUSE")
  end
end

# The launcher's stop against the PAUSE's own (cm2 design-snapshot 6.3).
# (1) The server holds its PAUSE reply while the harness sends stop, and
# stop returns only after the server has sent the PAUSE reply.  (2) With
# x-hold-pause-stop on, the harness takes a PAUSE, sends stop and then
# cont, and only then sets the property off, so the PAUSE's bottom half
# runs after them: the VM keeps running, and the server receives the
# yields that fell due and then those of a running guest.  (3) The same
# with the property set off before stop: the bottom half stops the VM,
# and stop and cont leave it running.
Testing.test("remote-pause-stop") do |ctx|
  # (1)
  pol = RemoteTests.pause_policy
  held = Queue.new
  release = Queue.new
  replied_at = nil
  pol.before = lambda do |_, f|
    next unless pol.armed && f.type == VmeRemote::YIELD && f.pausable?
    held << f.seq
    release.pop
    replied_at = Time.now
  end
  QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
    r.boot_to_prompt
    r.monitor
    pol.armed = true
    Timeout.timeout(30) { held.pop }
    r.hmp_send("stop\n")
    sleep 0.3
    release << true
    r.monitor_wait_prompt
    ctx.check(replied_at && Time.now > replied_at,
              "(1): stop returned before the PAUSE reply")
    RemoteTests.wait_status(r, "paused")
    r.hmp("cont")
    i = RemoteTests.pause_index(r.peer)
    RemoteTests.check_yields_after(ctx, r, i, "(1)")
    RemoteTests.check_peer(ctx, r.peer)
  end

  # (2) and (3)
  [[2, :after], [3, :before]].each do |n, off|
    pol = RemoteTests.pause_policy
    QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
      r.boot_to_prompt
      RemoteTests.hold_pause_stop(r, true)
      pol.armed = true
      r.peer.wait_for(30, "(#{n}): the PAUSE") do |log|
        log.any? { |_, a| a&.pause }
      end
      i = RemoteTests.pause_index(r.peer)
      if off == :before
        RemoteTests.hold_pause_stop(r, false)
        RemoteTests.wait_status(r, "paused")
      end
      r.hmp("stop")
      r.hmp("cont")
      RemoteTests.hold_pause_stop(r, false) if off == :after
      sleep 0.2
      RemoteTests.wait_status(r, "running")
      RemoteTests.check_yields_after(ctx, r, i, "(#{n})")
      RemoteTests.check_peer(ctx, r.peer)
    end
  end
end
