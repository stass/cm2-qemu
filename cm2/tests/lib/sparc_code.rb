# SPDX-License-Identifier: GPL-2.0-or-later
#
# Hand-assembled SPARC V8 routines that OpenBIOS's Forth can run with
# "call", for instructions Forth has no word for: a load or store with an
# alternate address space identifier (ASI), and the loads and stores of
# the floating-point state register (FSR).  OpenBIOS's "call" calls a C
# function pointer, so a routine is a leaf function that uses only the
# caller-saved registers %o2, %o3, %o5 and %o7.
#
# A routine finds its operands beside itself, from byte 0x40 on: for an
# ASI routine, the address to access at byte 0x40 and the value loaded or
# to store at byte 0x44.

module SparcCode
  NOP = 0x0100_0000
  RETL = 0x81c3_e008             # jmpl %o7 + 8, %g0
  MOV_O7_O5 = 0x9a10_000f        # or %g0, %o7, %o5
  MOV_O5_O7 = 0x9e10_000d        # or %g0, %o5, %o7
  CALL_NEXT = 0x4000_0002        # call .+8: %o7 = address of this call
  LD_ADDR = 0xd403_e03c          # ld [%o7 + 0x3c], %o2 (byte 0x40)
  LD_VALUE = 0xd603_e040         # ld [%o7 + 0x40], %o3 (byte 0x44)
  ST_VALUE = 0xd623_e040         # st %o3, [%o7 + 0x40] (byte 0x44)

  def self.lda(asi) = 0xd682_8000 | (asi << 5)   # lda [%o2] asi, %o3
  def self.sta(asi) = 0xd6a2_8000 | (asi << 5)   # sta %o3, [%o2] asi

  def self.load(asi)
    [MOV_O7_O5, CALL_NEXT, NOP, LD_ADDR, lda(asi), ST_VALUE, MOV_O5_O7,
     RETL, NOP]
  end

  def self.store(asi)
    [MOV_O7_O5, CALL_NEXT, NOP, LD_ADDR, LD_VALUE, sta(asi), MOV_O5_O7,
     RETL, NOP]
  end

  RDPSR_O2 = 0x9548_0000         # rd %psr, %o2
  SETHI_EF_O3 = 0x1700_0004      # sethi %hi(0x1000), %o3: PSR.EF, bit 12
  OR_O2_O3_O3 = 0x9612_800b      # or %o2, %o3, %o3
  WRPSR_O3 = 0x818a_e000         # wr %o3, 0, %psr

  # The offset from %o7 of the routine's byte 'byte': after CALL_NEXT,
  # %o7 holds the address of that call, the routine's byte 4.
  def self.o7_offset(byte) = byte - 4

  # ld [%o7 + off], %fsr and st %fsr, [%o7 + off], with rd field 'rd'
  # (0 to 31) and a 13-bit offset 'off' (0 to 0xfff here).
  def self.ldfsr(rd, off) = 0xc10b_e000 | (rd << 25) | off
  def self.stfsr(rd, off) = 0xc12b_e000 | (rd << 25) | off

  # Enable the FPU (PSR.EF), load the FSR from byte 0x40 with an LDFSR
  # whose rd field is 'rd', then store it at byte 0x44 with an STFSR whose
  # rd field is 'rd' and at byte 0x48 with one whose rd field is 0.  The
  # three NOPs let the PSR write take effect: WRPSR may complete as late
  # as the third instruction after it [SPARC V8 manual B.29, p. 134].
  # The routine leaves PSR.EF set and the FSR loaded.
  def self.fsr_rd(rd)
    raise ArgumentError, "rd #{rd} is not 0 to 31" unless (0..31).cover?(rd)
    words = [MOV_O7_O5, CALL_NEXT, NOP, RDPSR_O2, SETHI_EF_O3, OR_O2_O3_O3,
             WRPSR_O3, NOP, NOP, NOP, ldfsr(rd, o7_offset(0x40)),
             stfsr(rd, o7_offset(0x44)), stfsr(0, o7_offset(0x48)),
             MOV_O5_O7, RETL, NOP]
    # The operands begin at byte 0x40; a longer routine would overlap them.
    raise "fsr_rd is #{words.size} words, over 16" if words.size > 16
    words
  end

  # Forth lines that put 'words' at the routine buffer 'buf' (a Forth
  # value naming an address).
  def self.forth_store(buf, words)
    words.each_with_index.map do |w, i|
      format("%x %s %x + l!", w, buf, 4 * i)
    end
  end
end
