# SPDX-License-Identifier: GPL-2.0-or-later
#
# vme-master (cm2 design-frontend.md 11.5, invariant I13): only the guest
# CPU's own accesses make VME cycles: its loads, stores and fetches
# through its MMU, and its loads and stores through the MMU-bypass ASIs
# 0x21 to 0x2F, which generate a physical address without the MMU
# [Sun-4M System Architecture 3.2.1].  A page-table walk whose table lies
# in the window, and the monitor's x, xp and pmemsave over the window, end
# without a frame, and QEMU keeps running; each master sees the bus error
# in its own way.  A vme-remote server logs every frame.
#
# DMA by the SCSI and Ethernet controllers reaches the window through an
# IOMMU mapping of it, with unspecified transaction attributes; the
# interface refuses it, so DMA reads deliver zeros and DMA writes are
# dropped.

require "tmpdir"
require_relative "lib/testing"
require_relative "lib/qemu_run"
require_relative "lib/sparc_code"
require_relative "remote_tests"

module MasterTests
  ASI_FLUSH = 0x03
  ASI_MMU_REGS = 0x04
  ASI_BYPASS = 0x20
  ASI_BYPASS_D = 0x2d             # PA<35:32> = 0xD: VME A24/A16 supervisor
  ASI_BYPASS_F = 0x2f             # PA<35:32> = 0xF: control space
  WINDOW_PA = 0xd_ff80_0000

  def self.accesses(peer)
    peer.frames.select { |f| f.type == VmeRemote::ACCESS && f.kind != VmeRemote::RESET }
  end

  # Forth words for ASI accesses: 'rd' ( addr code -- value ) and 'wr'
  # ( value addr code -- ) run a routine from lib/sparc_code.rb.
  def self.define_asi_words(r)
    { "mcode" => SparcCode.load(ASI_MMU_REGS),
      "bcode" => SparcCode.load(ASI_BYPASS),
      "scode" => SparcCode.store(ASI_BYPASS),
      "fcode" => SparcCode.store(ASI_FLUSH),
      "vlcode" => SparcCode.load(ASI_BYPASS_D),
      "vscode" => SparcCode.store(ASI_BYPASS_D),
      "clcode" => SparcCode.load(ASI_BYPASS_F),
      "cscode" => SparcCode.store(ASI_BYPASS_F) }.each do |name, words|
      r.forth("100 alloc-mem value #{name}")
      SparcCode.forth_store(name, words).each { |l| r.forth(l) }
    end
    r.forth(": rd ( a c -- v ) >r r@ 40 + l! r@ call r> 44 + l@ ;")
    r.forth(": wr ( v a c -- ) >r r@ 40 + l! r@ 44 + l! r> call ;")
    # Run a word with data faults skipped; leave SFSR.
    r.forth(": quiet sfsr@ drop -1 ignore-dfault ! execute 0 ignore-dfault ! sfsr@ ;")
  end

  def self.sfsr(m) = Integer(m.pre_match.split.last, 16)

  # DMA through the IOMMU.  OpenBIOS enables the IOMMU with a 32 MiB range,
  # DVMA 0xfe000000 up, and uses only its first 16 KiB
  # (roms/openbios/drivers/iommu.c, iommu_init); the test maps the DVMA
  # page DVMA_PAGE to the window's base.  An IOPTE holds PA<35:12> in its
  # bits 31:8, with bit 2 for writable and bit 1 for valid (QEMU
  # hw/sparc/sun4m_iommu.c, IOPTE_PAGE).
  DVMA_PAGE = 0xffff_0000
  IOMMU_CTRL_PA = 0xe000_0000     # with ASI 0x2F: PA 0xF_E000_0000
  IOMMU_BASE_PA = 0xe000_0004
  IOMMU_RANGE_32M_ENABLED = 0x5   # range (bits 4:2) 1: 32 MiB; enable (0)
  IOMMU_RANGE_MASK = 0x1d
  IOMMU_DVMA_START = 0xfe00_0000
  IOPTE_WRITE = 0x4
  IOPTE_VALID = 0x2

  # The SCSI target the DMA case talks to: a disk that reads zeros.
  SCSI_DISK = ["-blockdev", "driver=null-co,node-name=sd0,size=1048576," \
                            "read-zeroes=on",
               "-device", "scsi-hd,drive=sd0,scsi-id=0"]

  DMA_TRACES = %w[espdma_memory_read espdma_memory_write ledma_memory_read
                  sun4m_iommu_translate_pa scsi_req_parsed
                  sun4m_vme_refused].freeze

  # Point the IOPTE of DVMA_PAGE at the window.  'phys!' ( value pa -- )
  # stores to main memory.
  def self.map_dvma_to_window(ctx, r)
    m = r.forth(format("%x clcode rd u. %x clcode rd u.",
                       IOMMU_CTRL_PA, IOMMU_BASE_PA))
    ctrl, base = m.pre_match.split.last(2).map { |w| Integer(w, 16) }
    ctx.check_equal(IOMMU_RANGE_32M_ENABLED, ctrl & IOMMU_RANGE_MASK,
                    format("IOMMU control 0x%x: range and enable", ctrl))
    iopte_pa = (base << 4) + ((DVMA_PAGE - IOMMU_DVMA_START) >> 12) * 4
    iopte = ((WINDOW_PA >> 4) & 0xffff_ff00) | IOPTE_WRITE | IOPTE_VALID
    r.forth(format("%x %x phys!", iopte, iopte_pa))
  end

  # The trace lines of 'event' logged after the first 'skip' of them.
  def self.new_trace_lines(r, event, skip) = r.trace_lines(event)[skip..] || []

  # SCSI DMA through the window.  The ESP selects target 0 with ATN and
  # takes the message byte and a six-byte CDB by DMA from DVMA_PAGE: seven
  # zeros, an identify of LUN 0 and TEST UNIT READY (opcode 0).  Then
  # "initiator command complete" writes the status and message bytes by
  # DMA to the next two DVMA addresses.  The DMA controller's CSR enables
  # DMA (bit 9, DMA_EN in QEMU's model) and leaves its interrupt disabled
  # (bit 4), so OpenBIOS sees no interrupt.  ESP registers are bytes, 4
  # bytes apart.  QEMU hw/dma/sparc32_dma.c, hw/scsi/esp.c.
  def self.scsi_dma(ctx, r)
    seen = DMA_TRACES.to_h { |e| [e, r.trace_lines(e).size] }
    r.forth("f0080000 e fe300000 2000 map-pages")
    r.forth(": esp! ( v reg -- ) 4 * fe300000 + c! ;")
    r.forth(": tc! ( n -- ) dup 0 esp! 8 rshift 1 esp! 0 e esp! ;")
    r.forth(format("%x fe301004 l! 200 fe301000 l!", DVMA_PAGE))
    r.forth("0 4 esp! 7 tc! c2 3 esp!")      # target 0; select with ATN, DMA
    r.forth("2 tc! 91 3 esp!")               # command complete, DMA

    reads = new_trace_lines(r, "espdma_memory_read", seen["espdma_memory_read"])
    ctx.check_equal([[DVMA_PAGE, 7]], reads.map { |h| [h[:addr], h[:len]] },
                    "SCSI DMA reads")
    writes = new_trace_lines(r, "espdma_memory_write",
                             seen["espdma_memory_write"])
    ctx.check_equal([[DVMA_PAGE + 7, 1], [DVMA_PAGE + 8, 1]],
                    writes.map { |h| [h[:addr], h[:len]] }, "SCSI DMA writes")
    cmds = new_trace_lines(r, "scsi_req_parsed", seen["scsi_req_parsed"])
    ctx.check_equal([[0, 0, 0]],
                    cmds.map { |h| [h[:target], h[:lun], h[:command]] },
                    "SCSI command from the DMA read (target, LUN, opcode)")
    check_translations(ctx, r, seen, "SCSI")
    check_refused(ctx, r, seen, 3, "SCSI")
  end

  # Ethernet DMA through the window.  The LANCE, stopped, is told to read
  # its initialization block at DVMA_PAGE: CSR1 and CSR2 hold the block's
  # 24-bit address and the LANCE DMA controller's register 3 supplies
  # address bits 31:24.  The block read from the window is all zeros, so
  # the station address (CSR12 to CSR14) and the mode (CSR15) it loads are
  # zero; CSR0 reports IDON and INIT with STOP clear.  The LANCE registers
  # are RDP at offset 0 and RAP at offset 2.  QEMU hw/net/pcnet.c,
  # pcnet_init; hw/dma/sparc32_dma.c, ledma_memory_read.
  def self.ethernet_dma(ctx, r)
    seen = DMA_TRACES.to_h { |e| [e, r.trace_lines(e).size] }
    r.forth("f0060000 e fe400000 1000 map-pages")
    r.forth(": csr! ( v n -- ) fe400002 w! fe400000 w! ;")
    r.forth(": csr@ ( n -- v ) fe400002 w! fe400000 w@ ;")
    m = r.forth("c csr@ u. d csr@ u. e csr@ u.")
    mac = m.pre_match.split.last(3).map { |w| Integer(w, 16) }
    ctx.check(mac.any?(&:positive?), "station address before: #{mac}")
    # The LANCE DMA controller: interrupt disabled, address bits 31:24.
    r.forth(format("0 fe301010 l! %x fe30101c l!", DVMA_PAGE & 0xff00_0000))
    r.forth(format("4 0 csr! %x 1 csr! %x 2 csr! 1 0 csr!",
                   DVMA_PAGE & 0xffff, (DVMA_PAGE >> 16) & 0xff))
    m = r.forth("0 csr@ u. c csr@ u. d csr@ u. e csr@ u. f csr@ u.")
    csr0, *loaded = m.pre_match.split.last(5).map { |w| Integer(w, 16) }
    ctx.check_equal(0x101, csr0 & 0x105,
                    format("CSR0 0x%x: IDON and INIT, STOP clear", csr0))
    ctx.check_equal([0, 0, 0, 0], loaded, "CSR12 to CSR15 from the window")

    reads = new_trace_lines(r, "ledma_memory_read", seen["ledma_memory_read"])
    ctx.check_equal([DVMA_PAGE], reads.map { |h| h[:addr] },
                    "Ethernet DMA reads")
    check_translations(ctx, r, seen, "Ethernet")
    check_refused(ctx, r, seen, 1, "Ethernet")
  end

  # Every IOMMU translation since 'seen' was of DVMA_PAGE, to the window.
  def self.check_translations(ctx, r, seen, what)
    xl = new_trace_lines(r, "sun4m_iommu_translate_pa",
                         seen["sun4m_iommu_translate_pa"])
    ctx.check(!xl.empty?, "#{what}: no IOMMU translation")
    ctx.check(xl.all? { |h| (h[:dva] & ~0xfff) == DVMA_PAGE &&
                            (h[:pa] & ~0xfff) == WINDOW_PA },
              "#{what}: translations #{xl.map { |h| [h[:dva], h[:pa]] }}")
  end

  # The interface refused at least 'least' accesses since 'seen', one for
  # each DMA transfer.
  def self.check_refused(ctx, r, seen, least, what)
    n = new_trace_lines(r, "sun4m_vme_refused", seen["sun4m_vme_refused"]).size
    ctx.check(n >= least, "#{what}: #{n} refused accesses")
  end
end

Testing.test("vme-master") do |ctx|
  pol = RemoteTests::Policy.new
  QemuRun.with(qemu: ctx.qemu, policy: pol,
               args: RemoteTests.device + MasterTests::SCSI_DISK,
               trace: MasterTests::DMA_TRACES) do |r|
    r.boot_to_prompt
    RemoteTests.map(r)
    MasterTests.define_asi_words(r)
    before = MasterTests.accesses(r.peer).size

    ft = ->(sfsr) { (sfsr >> 2) & 7 }

    # A page-table walk through the window: the level-1 entry for VA
    # 0xe0000000 points to a level-2 table at the window's base.  The
    # walk's read of that table is refused, and the load takes a
    # translation error (fault type 4) at level 2, the SRMMU's fault for a
    # table read that fails.
    r.forth(": mmu@ mcode rd ; : phys@ bcode rd ; : phys! scode wr ;")
    r.forth(": ctxt 100 mmu@ 4 lshift 200 mmu@ 4 * + ;")
    r.forth(": root ctxt phys@ -4 and 4 lshift ;")
    r.forth("root e0 4 * + value ent")
    ptd = (MasterTests::WINDOW_PA >> 6 << 2) | 1
    r.forth(format("%x ent phys! 0 400 fcode wr", ptd))
    r.forth(": walk e0000000 l@ drop ;")
    s = MasterTests.sfsr(r.forth("' walk quiet u."))
    ctx.check_equal([2, 4], [(s >> 8) & 3, ft.call(s)],
                    format("walk: level and fault type (SFSR 0x%x)", s))

    # The monitor's view of the window.
    x = r.hmp("x /1wx 0xfe000000")
    ctx.check(x.include?("Cannot access memory"), "x: #{x.strip}")
    xp = r.hmp("xp /1wx 0x#{MasterTests::WINDOW_PA.to_s(16)}")
    ctx.check(xp.include?("Cannot access memory"), "xp: #{xp.strip}")
    file = "#{r.dir}/window.bin"
    r.hmp("pmemsave 0x#{MasterTests::WINDOW_PA.to_s(16)} 16 \"#{file}\"")
    ctx.check_equal("\0".b * 16, File.binread(file), "pmemsave")

    ctx.check_equal(before, MasterTests.accesses(r.peer).size,
                    "frames from the other masters")
    ctx.check(r.trace_lines("sun4m_vme_refused").size >= 4,
              "refused accesses: #{r.trace_lines('sun4m_vme_refused').size}")
    ctx.check(r.hmp("info status").include?("running"), "QEMU stopped")

    # DMA by the SCSI and Ethernet controllers through an IOMMU mapping of
    # the window.
    MasterTests.map_dvma_to_window(ctx, r)
    MasterTests.scsi_dma(ctx, r)
    MasterTests.ethernet_dma(ctx, r)
    ctx.check_equal(before, MasterTests.accesses(r.peer).size,
                    "frames from DMA")
    ctx.check(r.hmp("info status").include?("running"), "QEMU stopped by DMA")

    # The guest's own load and store through its mapping.
    pol.poke(0x80_0010, 0x1234_5678)
    m = r.forth("fe000010 l@ u. 9 fe000014 l!")
    ctx.check(m.pre_match.include?("12345678"), "guest load")
    acc = MasterTests.accesses(r.peer)[before..]
    ctx.check_equal([[VmeRemote::READ, 0x80_0010], [VmeRemote::WRITE, 0x80_0014]],
                    acc.map { |f| [f.kind, f.address] }, "guest frames")
    RemoteTests.check_peer(ctx, r.peer)
  end
end

# A jump into the window fetches the instruction there.  A peer that
# completes the fetch at its stamp lets it run, one frame per execution; a
# peer that completes it later sees the fetch again and again at that
# address, the instruction never runs, and QEMU keeps running.
Testing.test("vme-master-fetch") do |ctx|
  [0, 1000].each do |delay|
    pol = RemoteTests::Policy.new
    pol.delay = delay
    pol.poke(0x80_0000, SparcCode::RETL)
    pol.poke(0x80_0004, SparcCode::NOP)
    QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device) do |r|
      r.boot_to_prompt
      RemoteTests.map(r)
      before = MasterTests.accesses(r.peer).size
      if delay.zero?
        r.forth("fe000000 call fe000000 call fe000000 call")
        acc = MasterTests.accesses(r.peer)[before..]
        ctx.check_equal([0x80_0000, 0x80_0004] * 3, acc.map(&:address),
                        "fetches of three runs")
        ctx.check(acc.all? { |f| f.kind == VmeRemote::READ && f.width == 4 },
                  "fetch frames")
      else
        r.type("fe000000 call")
        r.peer.wait_for(30, "repeated fetches") do |log|
          log.count { |f, _| f.type == VmeRemote::ACCESS && f.address == 0x80_0000 } > 20
        end
        ctx.check(r.hmp("info status").include?("running"), "QEMU stopped")
        n = MasterTests.accesses(r.peer).size
        sleep 0.2
        acc = MasterTests.accesses(r.peer)[before..]
        ctx.check(acc.size > n - before, "fetches stopped")
        ctx.check(acc.all? { |f| f.address == 0x80_0000 },
                  "an address after the held instruction was fetched")
      end
      RemoteTests.check_peer(ctx, r.peer)
    end
  end
end

# The MMU-bypass ASIs are the CPU's own accesses.  ASI 0x2F reaches the VME
# interface's control register at PA 0xF_DF01_0000, as SunOS's kernel does
# early in its boot; ASI 0x2D reaches VME supervisor space, where a load
# and a store each make a frame.  All of it under instruction counting,
# where a register read takes the virtual clock.
Testing.test("vme-master-bypass") do |ctx|
  pol = RemoteTests::Policy.new
  pol.poke(0x80_0020, 0x0bad_cafe)
  QemuRun.with(qemu: ctx.qemu, policy: pol, args: RemoteTests.device,
               trace: ["sun4m_vme_refused"]) do |r|
    r.boot_to_prompt
    MasterTests.define_asi_words(r)
    ft = ->(sfsr) { (sfsr >> 2) & 7 }
    # The control register's C bit (31), then the register and VFSR read
    # back.
    r.forth(": cw 80000000 df010000 cscode wr ;")
    r.forth(": cr df010000 clcode rd ; : fr df010008 clcode rd ;")
    s = MasterTests.sfsr(r.forth("' cw quiet u."))
    ctx.check_equal(0, ft.call(s), format("control store: SFSR 0x%x", s))
    m = r.forth("cr u. fr u.")
    ctx.check_equal(%w[80000000 0], m.pre_match.split.last(2),
                    "control register and VFSR")
    before = MasterTests.accesses(r.peer).size
    m = r.forth("ff800020 vlcode rd u. 1234 ff800024 vscode wr")
    ctx.check_equal("badcafe", m.pre_match.split.last, "bypass load")
    acc = MasterTests.accesses(r.peer)[before..]
    ctx.check_equal([[VmeRemote::READ, 0x80_0020], [VmeRemote::WRITE, 0x80_0024]],
                    acc.map { |f| [f.kind, f.address] }, "bypass frames")
    ctx.check_equal(0x1234, pol.word(0x80_0024), "bypass store")
    ctx.check(r.trace_lines("sun4m_vme_refused").empty?,
              "refused: #{r.trace_lines('sun4m_vme_refused')}")
    RemoteTests.check_peer(ctx, r.peer)
  end
end
