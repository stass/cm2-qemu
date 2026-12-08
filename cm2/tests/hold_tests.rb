# SPDX-License-Identifier: GPL-2.0-or-later
#
# Hold tests (cm2 design-frontend.md 11.5): the SS-600MP's VME interface
# holds the guest CPU until a read's completion, or until the write buffer
# is free, against a vme-testdev with a completion delay.  OpenBIOS runs
# Forth loops at its prompt; the bus's trace events give each cycle's
# start and completion on the virtual clock.

require_relative "lib/testing"
require_relative "lib/qemu_run"

module HoldTests
  # vme-testdev at A24 0x800000 (supervisor data), one page.
  def self.testdev(delay: 0, extra: "")
    ["-device", "vme-testdev,id=td,bus=vme.0,slot=2,base=0x800000," \
                "size=0x1000,delay-ns=#{delay}#{extra}"]
  end

  # Map VME A24 0x800000 (PA 0xD_FF80_0000) at 0xfe000000, as research
  # survey section 12 did, and 0x801000, which no slave answers, after it.
  def self.map_window(r)
    r.forth("ff800000 d fe000000 2000 map-pages")
  end

  def self.reads(r)
    r.trace_lines("vme_bus_access").select { |t| t[:write].zero? }
  end

  # The 16 reads of one loop and the gaps from each completion to the next
  # start.
  def self.read_loop(ctx, delay)
    QemuRun.with(qemu: ctx.qemu, trace: ["vme_bus_access"],
                 args: testdev(delay: delay)) do |r|
      r.boot_to_prompt
      map_window(r)
      r.forth(": t 0 do fe000000 l@ drop loop ;")
      r.forth("10 t")
      rd = reads(r)
      ctx.check_equal(16, rd.size, "reads")
      rd.each do |t|
        ctx.check_equal(delay, t[:completion] - t[:start], "read duration")
      end
      rd.each_cons(2).map { |a, b| b[:start] - a[:completion] }
    end
  end
end

Testing.test("hold-gap") do |ctx|
  plain = HoldTests.read_loop(ctx, 0)
  held = HoldTests.read_loop(ctx, 10_000)
  # A firmware interrupt can lengthen a gap; every other gap is the loop's
  # instruction time, with or without the delay.
  modal = lambda do |gaps|
    gap, n = gaps.tally.max_by { |_, c| c }
    ctx.check(n >= gaps.size - 2 && gap.positive?, "gaps: #{gaps.tally}")
    gap
  end
  ctx.check_equal(modal.call(plain), modal.call(held),
                  "gap from each completion to the next start")
end

# A delayed write releases the CPU at once; the read after it starts when
# the write completes, the bus being busy until then.
Testing.test("vme-order") do |ctx|
  QemuRun.with(qemu: ctx.qemu, trace: ["vme_bus_access"],
               args: HoldTests.testdev(delay: 100_000)) do |r|
    r.boot_to_prompt
    HoldTests.map_window(r)
    r.forth(": o 12345678 fe000000 l! fe000000 l@ ;")
    m = r.forth("o .")
    t = r.trace_lines("vme_bus_access")
    ctx.check_equal(2, t.size, "cycles")
    w, rd = t
    ctx.check_equal(1, w[:write], "first cycle is the write")
    ctx.check_equal(w[:start] + 100_000, w[:completion], "write completion")
    ctx.check_equal(w[:completion], rd[:start], "read start")
    ctx.check(m.pre_match.include?("12345678"), "read data")
  end
end

# A read that faults enters the trap handler at its completion: the time
# from the completion to the next cycle is the same for a bus error at
# once, a bus error after a delay, and a bus timeout.  lpeek, which
# OpenBIOS implements by skipping a faulting load in its trap handler,
# makes the faulting reads.
Testing.test("hold-fault") do |ctx|
  gaps = {}
  [[0, "fe000100"], [50_000, "fe000100"], [0, "fe001000"]].each do |delay, addr|
    QemuRun.with(qemu: ctx.qemu, trace: ["vme_bus_access"],
                 args: HoldTests.testdev(delay: delay,
                                         extra: ",berr-addr=0x800100")) do |r|
      r.boot_to_prompt
      HoldTests.map_window(r)
      r.forth(": f 0 do #{addr} lpeek drop loop ;")
      r.forth("8 f")
      rd = HoldTests.reads(r)
      ctx.check_equal(8, rd.size, "faulting reads")
      want = addr == "fe001000" ? [2, 204_800] : [1, delay]
      rd.each do |t|
        ctx.check_equal(want, [t[:result], t[:completion] - t[:start]],
                        "result and duration")
      end
      # The firmware's own interrupts lengthen a few gaps; the rest are
      # the loop's instruction time.
      tally = rd.each_cons(2).map { |a, b| b[:start] - a[:completion] }.tally
      gap, n = tally.max_by { |_, c| c }
      ctx.check(n >= 6, "gaps within one loop: #{tally.inspect}")
      gaps[[delay, addr]] = gap
    end
  end
  ctx.check_equal(1, gaps.values.uniq.size, "gap after each kind of fault " \
                                             "(#{gaps.inspect})")
end

# stop and cont at random host times during a loop of delayed reads.  With
# sleep=on a hold takes host time, so most stops land inside one, and no
# hold may end early.  (That no cycle starts while the VM is stopped needs
# no test here: the virtual clock, and with it every hold timer, stands
# still, and QEMU has paused the CPU.)  The bus timer caps a hold at
# 204.8 us, so the two-second hold of research survey section 12 cannot
# happen; many short holds take its place.  sleep=on also lets the clock
# run on while the CPU wakes from a hold, so gaps are not exact here; but
# a CPU released early would reach its next read before the completion
# and start it at once, so no gap may be shorter than the loop's own
# instruction time, measured on a slave without delay.
Testing.test("hold-cont") do |ctx|
  pairs = Integer(ENV.fetch("HOLD_CONT_PAIRS", "1000"))
  args = HoldTests.testdev(delay: 200_000) +
         ["-device", "vme-testdev,bus=vme.0,slot=3,base=0x900000,size=0x1000",
          "-icount", "shift=4,sleep=on,align=off"]
  QemuRun.with(qemu: ctx.qemu, trace: ["vme_bus_access"], args: args,
               icount: false) do |r|
    r.boot_to_prompt
    HoldTests.map_window(r)
    r.forth("ff900000 d fe100000 1000 map-pages")
    r.forth(": t 0 do fe000000 l@ drop loop ; : u 0 do fe100000 l@ drop loop ;")
    r.forth("10 u")
    fast = HoldTests.reads(r).map { |t| t }
    loop_time = fast.each_cons(2).map { |x, y| y[:start] - x[:completion] }.min
    r.type("100000 t")
    sleep 0.2
    rng = Random.new(1)
    pairs.times do
      sleep rng.rand(0.0005..0.004)
      r.hmp("stop")
      sleep 0.002
      r.hmp("cont")
    end
    r.hmp("stop")
    rd = HoldTests.reads(r).select { |t| t[:addr] == 0x800000 }
    ctx.check(rd.size > 100, "too few reads (#{rd.size})")
    gaps = rd.each_cons(2).map { |x, y| y[:start] - x[:completion] }
    ctx.check(loop_time.positive? && gaps.min >= loop_time,
              "shortest gap #{gaps.min}, loop time #{loop_time}")
  end
end

# system_reset while the CPU is held: the reset cancels the hold and the
# firmware starts again.
Testing.test("hold-reset") do |ctx|
  args = HoldTests.testdev(delay: 200_000) +
         ["-icount", "shift=4,sleep=on,align=off"]
  QemuRun.with(qemu: ctx.qemu, trace: ["sun4m_vme_hold", "vme_bus_reset"],
               args: args, icount: false) do |r|
    r.boot_to_prompt
    HoldTests.map_window(r)
    r.forth(": t 0 do fe000000 l@ drop loop ;")
    r.type("100000 t")
    sleep 0.5
    r.hmp("system_reset")
    r.expect(/0 > /, 60)
    ctx.check(r.trace_lines("vme_bus_reset").size >= 2, "bus resets")
    ctx.check(r.qemu_log.include?("sun4m_vme_hold"), "holds before the reset")
    HoldTests.map_window(r)
    m = r.forth("fe000000 l@ .")
    ctx.check_equal("0", m.pre_match.split.last, "a read after the reset")
  end
end
