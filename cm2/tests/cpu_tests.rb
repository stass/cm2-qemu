# SPDX-License-Identifier: GPL-2.0-or-later
#
# The SPARC CPU's synchronous fault registers (cm2 design-frontend.md 15,
# change 2): after an access bus error, SFSR's TO bit (11) says the bus
# timed out and its BE bit (10) that a slave signalled a bus error
# [Sun-4M System Architecture 4.4.1]; SFAR holds the faulting virtual
# address, also after a translation fault [4.4.2].
#
# A load through an MMU-bypass ASI that fails on the bus sets the same
# bits; SFAR then holds the load's 32-bit address, PA<31:0>, the only
# address such an access has.
#
# OpenBIOS's Forth reads SFSR with sfsr@ and skips a faulting load while
# ignore-dfault is set; hand-assembled routines read SFAR (ASI 4, address
# 0x400) and load through ASI 0x2D (PA<35:32> = 0xD, VME supervisor).
#
# LDFSR and STFSR load and store the floating-point state register (FSR)
# whatever their rd field holds (commit 9).  The SPARC V8 manual's
# definitions of both never use rd (B.2 and B.5, pp. 92 and 97), and
# section C.6 (p. 159) says that fields defined to be unused are ignored
# and do not cause traps; that rd is such a field is a reading of the
# manual.  The test checks each rd against the same routine's LDFSR and
# STFSR with rd 0.

require_relative "lib/testing"
require_relative "lib/qemu_run"
require_relative "lib/sparc_code"
require_relative "hold_tests"

module CpuTests
  SFSR_TO = 1 << 11
  SFSR_BE = 1 << 10
  AT_SUPER_LOAD_DATA = 1 << 5
  FT_ACCESS_BUS_ERROR = 5 << 2
  FT_INVALID_ADDRESS = 1 << 2
  FAV = 1 << 1

  # FSR fields [SPARC V8 manual 4.4, Figure 4-8, p. 34].  ver identifies
  # the FPU (p. 35), and LDFSR leaves it unchanged [L.2, p. 290]; ftt and
  # qne read 0 while no floating-point trap is pending.
  FSR_ROUND_PLUS_INF = 2 << 30    # RD, rounding direction: toward +inf
  FSR_VER = 7 << 17
  FSR_FCC_LESS = 1 << 10          # fcc: less than
  FSR_AEXC_SHIFT = 5

  # The instructions' rd values tested: 1 and 3 are the sparc64 encodings
  # of LDXFSR, STXFSR and LDXEFSR, which a sparc32 CPU lacks; 4 is the rd
  # of a SunOS 4 program's STFSR (0xc92ba0e0, st %fsr, [%sp + 0xe0]); 31
  # is the largest.
  INSN_RD_VALUES = [1, 3, 4, 31]

  # Load from 'va' with data faults ignored; return [SFSR, SFAR].
  def self.fault_registers(r, va)
    m = r.forth(format("%x pk2 u. u.", va))
    sfar, sfsr = m.pre_match.split.last(2).map { |v| Integer(v, 16) }
    [sfsr, sfar]
  end

  # Load from PA<31:0> 'pa' through ASI 0x2D with data faults ignored;
  # return [SFSR, SFAR].
  def self.bypass_fault_registers(r, pa)
    m = r.forth(format("%x bpk u. u.", pa))
    sfar, sfsr = m.pre_match.split.last(2).map { |v| Integer(v, 16) }
    [sfsr, sfar]
  end

  def self.setup(r)
    r.forth("100 alloc-mem value code")
    SparcCode.forth_store("code", SparcCode.load(4)).each { |l| r.forth(l) }
    r.forth("400 code 40 + l!")
    r.forth(": sfar code call code 44 + l@ ;")
    r.forth(": pk sfsr@ drop -1 ignore-dfault ! l@ drop 0 ignore-dfault ! ;")
    r.forth(": pk2 pk sfsr@ sfar ;")
    r.forth("100 alloc-mem value bcode")
    SparcCode.forth_store("bcode", SparcCode.load(0x2d)).each { |l| r.forth(l) }
    r.forth(": bld -1 ignore-dfault ! bcode call 0 ignore-dfault ! ;")
    r.forth(": bpk bcode 40 + l! sfsr@ drop bld sfsr@ sfar ;")
  end

  # Run SparcCode.fsr_rd(rd) on 'value'; return the FSR its STFSR with rd
  # stored and the one its STFSR with rd 0 stored.  An illegal_instruction
  # trap stops OpenBIOS ("Unhandled Exception 0x00000002") without its
  # prompt, so the call times out; the failure then names rd.
  def self.fsr_stores(r, rd, value)
    SparcCode.forth_store("fcode", SparcCode.fsr_rd(rd)).each { |l| r.forth(l) }
    r.forth(format("%x fcode 40 + l! 0 fcode 44 + l! 0 fcode 48 + l!", value))
    begin
      m = r.forth("fcode call fcode 44 + l@ u. fcode 48 + l@ u.", 15)
    rescue RuntimeError => e
      raise Testing::Failure, "LDFSR and STFSR with rd #{rd}: #{e.message}"
    end
    m.pre_match.split.last(2).map { |v| Integer(v, 16) }
  end
end

Testing.test("sparc-fault-status") do |ctx|
  QemuRun.with(qemu: ctx.qemu,
               args: HoldTests.testdev(extra: ",berr-addr=0x800100")) do |r|
    r.boot_to_prompt
    HoldTests.map_window(r)
    CpuTests.setup(r)
    base = CpuTests::AT_SUPER_LOAD_DATA | CpuTests::FT_ACCESS_BUS_ERROR |
           CpuTests::FAV

    # A read no VME slave answers: the bus timer ends it.
    ctx.check_equal([base | CpuTests::SFSR_TO, 0xfe00_1008],
                    CpuTests.fault_registers(r, 0xfe00_1008),
                    "SFSR and SFAR after a timeout")
    # A read the test slave answers with a bus error.
    ctx.check_equal([base | CpuTests::SFSR_BE, 0xfe00_0100],
                    CpuTests.fault_registers(r, 0xfe00_0100),
                    "SFSR and SFAR after a bus error")
    # A read of an unmapped virtual address: a translation fault records
    # the whole address, not its page.
    sfsr, sfar = CpuTests.fault_registers(r, 0xe000_000c)
    ctx.check_equal(CpuTests::FT_INVALID_ADDRESS, sfsr & 0x1c,
                    "fault type of a translation fault")
    ctx.check_equal(0xe000_000c, sfar, "SFAR after a translation fault")
    # The same bus responses to loads through the MMU-bypass ASI 0x2D.
    ctx.check_equal([base | CpuTests::SFSR_TO, 0xff80_1008],
                    CpuTests.bypass_fault_registers(r, 0xff80_1008),
                    "SFSR and SFAR after a bypass load's timeout")
    ctx.check_equal([base | CpuTests::SFSR_BE, 0xff80_0100],
                    CpuTests.bypass_fault_registers(r, 0xff80_0100),
                    "SFSR and SFAR after a bypass load's bus error")
  end
end

Testing.test("sparc-fsr-rd") do |ctx|
  QemuRun.with(qemu: ctx.qemu) do |r|
    r.boot_to_prompt
    r.forth("100 alloc-mem value fcode")
    CpuTests::INSN_RD_VALUES.each do |rd|
      # A value of its own for each rd, so an FSR left by the last one
      # cannot pass.
      value = CpuTests::FSR_ROUND_PLUS_INF | CpuTests::FSR_FCC_LESS |
              (rd << CpuTests::FSR_AEXC_SHIFT)
      with_rd, with_0 = CpuTests.fsr_stores(r, rd, value)
      ctx.check_equal(value, with_0 & ~CpuTests::FSR_VER,
                      format("FSR after an LDFSR with rd %d", rd))
      ctx.check_equal(with_0, with_rd,
                      format("FSR stored by an STFSR with rd %d", rd))
    end
  end
end
