# SPDX-License-Identifier: GPL-2.0-or-later
#
# A vme-remote 1.1 server for testing QEMU's vme-remote device, written
# from the protocol's specification, QEMU's docs/interop/vme-remote.rst
# (cm2's docs/vme-remote.rst).  It answers QEMU's frames as a policy
# object decides, checks every frame QEMU sends against the protocol's
# rules as a server must (framing, sequence numbers, field rules, time
# bounds), and logs every frame.
#
# Frames are 16-byte little-endian headers (magic "VMER", type, flags,
# length, sequence number) followed by a fixed-size payload.

module VmeRemote
  MAGIC = "VMER".b

  HELLO = 0x01
  ACCESS = 0x02
  YIELD = 0x03
  DETACH = 0x04
  BYE = 0x05
  HELLO_REPLY = 0x81
  REPLY = 0x82

  SIZE = {
    HELLO => 112, ACCESS => 40, YIELD => 24, DETACH => 32, BYE => 24,
    HELLO_REPLY => 296, REPLY => 40,
  }.freeze

  # HELLO's instruction_ns under -icount shift=N: 2^N ns, N from 0 to 10.
  INSTRUCTION_NS = (0..10).map { |n| 1 << n }.freeze

  POSTED = 0x01
  PAUSE = 0x02
  PAUSABLE = 0x04
  RESUME = 0x08

  # Every stamp, HELLO's start_ns and BYE's final_ns lie below 2^62; the
  # quantum and the bus timeout are at most 2^60.
  TIME_LIMIT = 1 << 62
  INTERVAL_MAX = 1 << 60

  READ = 1
  WRITE = 2
  IACK = 3
  RESET = 4

  OK = 0
  BERR = 1
  TIMEOUT = 2
  PASS = 3
  DISCONNECT = 4

  TYPE_NAMES = {
    HELLO => :hello, ACCESS => :access, YIELD => :yield, DETACH => :detach,
    BYE => :bye,
  }.freeze
  KIND_NAMES = { READ => :read, WRITE => :write, IACK => :iack,
                 RESET => :reset }.freeze

  # One frame QEMU sent, decoded.
  Frame = Struct.new(:type, :flags, :seq, :stamp, :kind, :width, :am,
                     :level, :address, :data, :reason, :fields,
                     keyword_init: true) do
    def name = TYPE_NAMES.fetch(type)
    def kind_name = KIND_NAMES[kind]
    def posted? = (flags & POSTED) != 0
    def pausable? = (flags & PAUSABLE) != 0
  end

  # What the peer answered to a frame.
  Answer = Struct.new(:status, :completion, :irq, :data, :credit, :pause,
                      keyword_init: true)

  def self.header(type, flags, seq)
    [MAGIC, type, flags, SIZE.fetch(type), seq].pack("a4CCvQ<")
  end

  # Encode a REPLY.
  def self.reply(seq, completion:, status: OK, irq: 0, data: 0, credit: 0,
                 flags: 0)
    header(REPLY, flags, seq) +
      [completion, status, irq, 0, data, credit, 0].pack("Q<CCvVVV")
  end

  # Encode a HELLO_REPLY.  A refusal (status 1 or 2) carries nothing after
  # its field.
  def self.hello_reply(status: 0, field: 0, major: 1, minor: 1, irq: 0,
                       windows: [], credit: 0, image: [], image_default: 0)
    if status != 0
      return header(HELLO_REPLY, 0, 1) +
             [major, minor, status, field].pack("vvCC") + ("\0" * 274).b
    end
    w = windows.flat_map { |b, s| [b, s] }
    w.fill(0, w.size...16)
    i = image.flat_map { |m, k, v| [m, k, v] }
    i.fill(0, i.size...48)
    header(HELLO_REPLY, 0, 1) +
      [major, minor, status, field, irq, windows.size, image.size, 0, 0, 0,
       credit, image_default, 0].pack("vvCCCCCCCCVVV") +
      w.pack("V16") + i.pack("V48")
  end

  # The peer.  The policy object answers:
  #   hello(frame)            -> hash of hello_reply's keywords
  #   access(peer, frame)     -> Answer, or a Symbol (:close to close the
  #                              channel without answering) or a String of
  #                              raw bytes to send instead of a reply
  #   yield_(peer, frame)     -> the same
  #   before_reply(peer, frame) (optional) -> called before answering, may
  #                              sleep to delay the reply
  class Peer
    attr_reader :log, :errors, :hello, :ended, :quantum, :bus_timeout,
                :last_completion, :last_reply

    def initialize(sock, policy)
      @sock = sock
      @policy = policy
      @log = []                 # [Frame, Answer or nil]
      @errors = []
      @mutex = Mutex.new
      @changed = ConditionVariable.new
      @ended = nil
      @next_seq = 1
      @closing = false
      @reading_held = false
    end

    def start
      @thread = Thread.new do
        run
      rescue IOError, SystemCallError => e
        finish("channel: #{e.class}")
      end
      self
    end

    def join(timeout)
      @thread.join(timeout)
    end

    # Wait until the block, called with the log under the lock, is true.
    def wait_for(timeout, what = "condition")
      deadline = Time.now + timeout
      @mutex.synchronize do
        until yield(@log)
          left = deadline - Time.now
          raise "timeout waiting for #{what}" if left <= 0
          @changed.wait(@mutex, [left, 0.1].min)
        end
      end
    end

    def frames
      @mutex.synchronize { @log.map(&:first) }
    end

    # Drop the log so far, for long runs.
    def clear_log
      @mutex.synchronize { @log.clear }
    end

    def entries
      @mutex.synchronize { @log.dup }
    end

    # Stop reading the channel: QEMU's later frames find no reader.
    def shutdown_read
      @sock.shutdown(Socket::SHUT_RD)
    end

    # Read no further frame until the channel closes, so that QEMU's later
    # frames stay in the socket's buffer and fill it.  Call it from a
    # policy hook to stop after the frame being answered.
    def hold_reading
      @reading_held = true
    end

    def resume_reading
      @reading_held = false
    end

    def close
      @sock.close unless @sock.closed?
    rescue IOError
      nil
    end

    private

    def finish(why)
      @mutex.synchronize do
        @ended ||= why
        @changed.broadcast
      end
    end

    def error(msg)
      @mutex.synchronize { @errors << msg }
    end

    def record(frame, answer)
      @mutex.synchronize do
        @log << [frame, answer]
        @changed.broadcast
      end
    end

    def read_exact(n)
      buf = +"".b
      while buf.bytesize < n
        chunk = @sock.read(n - buf.bytesize)
        return nil if chunk.nil? || chunk.empty?
        buf << chunk
      end
      buf
    end

    def run
      loop do
        sleep 0.01 while @reading_held && !@sock.closed?
        hdr = read_exact(16)
        return finish("eof") unless hdr
        magic, type, flags, length, seq = hdr.unpack("a4CCvQ<")
        unless magic == MAGIC && SIZE.key?(type) && type < 0x80 &&
               SIZE[type] == length
          error("bad header: #{hdr.unpack1('H*')}")
          return finish("bad header")
        end
        payload = read_exact(length - 16)
        return finish("eof in frame") unless payload
        error("sequence #{seq}, expected #{@next_seq}") if seq != @next_seq
        @next_seq = seq + 1
        frame = decode(type, flags, seq, hdr + payload)
        handle(frame)
        return if @ended
      end
    end

    def decode(type, flags, seq, f)
      fr = Frame.new(type: type, flags: flags, seq: seq)
      case type
      when HELLO
        major, minor, instruction_ns, am_mask, base, size, bt, q, start =
          f.unpack("@16vvVQ<VVQ<Q<Q<")
        version = f[64, 48]
        fr.fields = { flags: flags, major: major, minor: minor,
                      instruction_ns: instruction_ns,
                      am_mask: am_mask, base: base, size: size,
                      bus_timeout: bt, quantum: q, start: start,
                      version: version.delete("\0") }
        fr.stamp = start
        check_hello_fields(fr.fields, flags, version)
      when ACCESS
        fr.stamp, fr.kind, fr.width, fr.am, fr.level, fr.address, fr.data,
          rsvd = f.unpack("@16Q<CCCCVVV")
        error("ACCESS reserved bytes") unless rsvd.zero?
      when YIELD, BYE
        fr.stamp = f.unpack1("@16Q<")
      when DETACH
        fr.stamp, fr.reason = f.unpack("@16Q<C")
        error("DETACH reserved bytes") unless f[25, 7] == ("\0" * 7).b
        error("DETACH reason #{fr.reason}") unless (1..4).cover?(fr.reason)
      end
      error("frame #{seq}: time #{fr.stamp} at or past 2^62") if
        fr.stamp >= TIME_LIMIT
      fr
    end

    # HELLO's field rules, which a valid client keeps (vme-remote.rst
    # HELLO).  vme-remote runs only under -icount shift=N here, so its
    # instruction_ns is 2^N; its only flag is RESUME.
    def check_hello_fields(h, flags, version)
      error("HELLO flags 0x#{flags.to_s(16)}") if (flags & ~RESUME) != 0
      error("HELLO version #{h[:major]}.#{h[:minor]}") unless
        h[:major] == 1 && h[:minor] == 1
      error("HELLO instruction_ns #{h[:instruction_ns]} is not 2^N with N " \
            "from 0 to 10") unless INSTRUCTION_NS.include?(h[:instruction_ns])
      error("HELLO am_mask 0") if h[:am_mask].zero?
      error("HELLO window #{h[:base]}+#{h[:size]}") unless
        (h[:base] % 4).zero? && h[:size].positive? &&
        h[:base] + h[:size] <= 1 << 32
      error("HELLO bus_timeout_ns #{h[:bus_timeout]}") unless
        (1..INTERVAL_MAX).cover?(h[:bus_timeout])
      error("HELLO quantum_ns #{h[:quantum]}") unless
        (1..INTERVAL_MAX).cover?(h[:quantum])
      error("HELLO version #{version.inspect} is not printable ASCII " \
            "padded with NUL bytes") unless
        version.match?(/\A[\x20-\x7e]*\0*\z/n)
    end

    def check_flags(frame)
      # Only a full 32-bit write may be posted (design-febi 6.5).
      postable = frame.kind == WRITE && frame.width == 4 && @minor >= 1
      allowed = case frame.type
                when ACCESS then (postable ? POSTED : 0)
                when YIELD then PAUSABLE
                else 0
                end
      error("frame #{frame.seq}: flags 0x#{frame.flags.to_s(16)}") if
        (frame.flags & ~allowed) != 0
    end

    def check_access_fields(f)
      case f.kind
      when READ, WRITE
        ok = [1, 2, 4].include?(f.width) && (@am_mask >> f.am) & 1 == 1 &&
             f.level.zero? && (f.address % f.width).zero? &&
             f.address >= @base && f.address + f.width <= @base + @size &&
             (f.kind == WRITE || f.data.zero?) &&
             (f.data >> (8 * f.width)).zero?
      when IACK
        ok = f.width == 1 && f.am.zero? && (1..7).cover?(f.level) &&
             f.address.zero? && f.data.zero?
      when RESET
        ok = f.width.zero? && f.am.zero? && f.level.zero? &&
             f.address.zero? && f.data.zero?
      else
        ok = false
      end
      error("frame #{f.seq}: field rule (#{f.to_h.compact})") unless ok
    end

    # The time rules of section 5.2, as cm2 checks them: the first rule
    # the frame breaks, or nil.
    def time_breach(f)
      if f.stamp < @last_completion
        "frame #{f.seq}: stamp #{f.stamp} before last completion " \
          "#{@last_completion}"
      elsif f.type == YIELD && f.stamp != @last_reply + @quantum
        "frame #{f.seq}: yield at #{f.stamp}, due #{@last_reply + @quantum}"
      elsif f.stamp > @last_reply + @quantum
        "frame #{f.seq}: stamp #{f.stamp} past one quantum after " \
          "#{@last_reply}"
      end
    end

    def handle(f)
      if f.type == HELLO
        if @hello
          error("second HELLO")
          return finish("second hello")
        end
        @hello = f
        h = f.fields
        @quantum = h[:quantum]
        @bus_timeout = h[:bus_timeout]
        @am_mask = h[:am_mask]
        @base = h[:base]
        @size = h[:size]
        @last_completion = @last_reply = h[:start]
        @high_water = h[:start]
        args = @policy.hello(f)
        @minor = [args.fetch(:minor, 1), h[:minor]].min
        @credit = args.fetch(:credit, 0)
        record(f, nil)
        if args[:raw]
          @sock.write(args[:raw])
        else
          # A refusal of the major carries the server's own highest minor;
          # any other reply, the lower of the two.
          minor = args[:status] == 1 ? args.fetch(:minor, 1) : @minor
          @sock.write(VmeRemote.hello_reply(**args.merge(minor: minor)))
        end
        if args.fetch(:status, 0) != 0
          # A server closes the connection after a refusal.
          @sock.close
          return finish("refused")
        end
        return
      end
      error("frame #{f.seq} before HELLO") unless @hello
      check_flags(f)
      # A fresh exchange's first frame is the RESET of the machine reset
      # that follows HELLO; a resumed one starts with the withheld yields.
      if f.seq == 2 && (@hello.flags & RESUME).zero? &&
         !(f.type == ACCESS && f.kind == RESET)
        error("frame 2 is #{f.kind_name || f.name}, not RESET")
      end

      case f.type
      when DETACH
        # QEMU sends DETACH after rejecting the last reply, whose
        # completion and time it never took: the bounds are those of the
        # reply before it.  BYE comes no earlier than the DETACH.
        error("frame #{f.seq}: DETACH before the last completion") if
          f.stamp < @completion_before_reply
        error("frame #{f.seq}: DETACH past one quantum after the last " \
              "reply") if f.stamp > @reply_before_reply + @quantum
        @high_water = [@high_water_before_reply, f.stamp].max
        record(f, nil)
        @closing = true
        return
      when BYE
        # At or after every completion QEMU took, a DISCONNECT's included,
        # even when a snapshot restore turned its clock back, and after a
        # DETACH; while the exchange runs, no later than the next yield.
        error("frame #{f.seq}: BYE at #{f.stamp}, before " \
              "#{@high_water}") if f.stamp < @high_water
        error("frame #{f.seq}: BYE at #{f.stamp}, past one quantum after " \
              "the last reply") if
          !@closing && f.stamp > @last_reply + @quantum
        record(f, nil)
        return finish("bye")
      end

      if @closing
        error("frame #{f.seq} (#{f.name}) after the exchange ended")
      end
      check_access_fields(f) if f.type == ACCESS
      breach = time_breach(f) unless @closing
      error(breach) if breach

      if f.type == ACCESS && f.posted?
        @credit -= 1
        error("frame #{f.seq}: posted beyond the credit") if @credit.negative?
        @last_completion = f.stamp
        @high_water = [@high_water, f.stamp].max
        @policy.posted(self, f) if @policy.respond_to?(:posted)
        record(f, nil)
        return
      end

      @policy.before_reply(self, f) if @policy.respond_to?(:before_reply)
      ans = f.type == ACCESS ? @policy.access(self, f) : @policy.yield_(self, f)
      case ans
      when :close
        record(f, nil)
        @sock.close
        return finish("closed")
      when String
        # Raw bytes are a reply QEMU may reject: its bounds stay those of
        # the replies before it.
        @completion_before_reply = @last_completion
        @reply_before_reply = @last_reply
        @high_water_before_reply = @high_water
        record(f, nil)
        @sock.write(ans)
        return
      end
      answer(f, ans)
    end

    def answer(f, ans)
      @completion_before_reply = @last_completion
      @reply_before_reply = @last_reply
      @high_water_before_reply = @high_water
      @high_water = [@high_water, ans.completion].max
      @credit = ans.credit || 0
      if ans.status == DISCONNECT
        @closing = true
      else
        @last_completion = @last_reply = ans.completion
      end
      record(f, ans)
      @sock.write(VmeRemote.reply(f.seq, completion: ans.completion,
                               status: ans.status, irq: ans.irq || 0,
                               data: ans.data || 0, credit: ans.credit || 0,
                               flags: ans.pause ? PAUSE : 0))
    end

    public

    def credit=(c)
      @credit = c
    end
  end

  # A FEBI-like register file: each 32-bit word of the window reads back
  # what was last written to it.  Every cycle completes 'delay' ns after
  # its stamp.  Levels and the IACK vector are settable.  Replies depend on
  # the frames alone, so a run is repeatable.
  class Registers
    attr_accessor :delay, :irq, :vector, :credit, :windows, :image,
                  :image_default, :minor, :hello_status, :hello_field,
                  :resume_at

    def initialize(delay: 0)
      @delay = delay
      @irq = 0
      @vector = 0x83
      @credit = 0
      @windows = []
      @image = []
      @image_default = 0
      @minor = 1
      @hello_status = 0
      @hello_field = 0
      @resume_at = nil          # the time of the saved state RESUME expects
      @words = Hash.new(0)
    end

    # Accept HELLO, or refuse it as hello_status and hello_field say.  A
    # server refuses a RESUME it does not expect, or a HELLO without the
    # RESUME it expects, naming the flags, and a resumed start other than
    # its saved state's, naming start_ns (vme-remote.rst Resuming).
    def hello(frame)
      resume = (frame.flags & RESUME) != 0
      return { status: 2, field: 5 } if resume != !@resume_at.nil?
      return { status: 2, field: 56 } if resume && frame.stamp != @resume_at
      return { status: @hello_status, field: @hello_field } if
        @hello_status != 0
      { minor: @minor, irq: @irq, windows: @windows, credit: @credit,
        image: @image, image_default: @image_default }
    end

    def word(addr) = @words[addr & ~3]

    # Set the word at 'addr', as if the peer's side had written it.
    def poke(addr, value)
      @words[addr & ~3] = value
    end

    def posted(_peer, f)
      store(f)
    end

    def store(f)
      shift = 8 * (4 - f.width - (f.address & 3))
      mask = ((1 << (8 * f.width)) - 1) << shift
      w = @words[f.address & ~3]
      @words[f.address & ~3] = (w & ~mask) | ((f.data << shift) & mask)
    end

    def load(f)
      shift = 8 * (4 - f.width - (f.address & 3))
      (@words[f.address & ~3] >> shift) & ((1 << (8 * f.width)) - 1)
    end

    def access(peer, f)
      case f.kind
      when RESET
        Answer.new(status: OK, completion: f.stamp, irq: @irq, credit: @credit)
      when IACK
        if (@irq >> (f.level - 1)) & 1 == 1
          Answer.new(status: OK, completion: f.stamp + @delay, irq: @irq,
                     data: @vector, credit: @credit)
        else
          Answer.new(status: PASS, completion: f.stamp, irq: @irq,
                     credit: @credit)
        end
      when WRITE
        store(f)
        Answer.new(status: OK, completion: f.stamp + @delay, irq: @irq,
                   credit: @credit)
      else
        Answer.new(status: OK, completion: f.stamp + @delay, irq: @irq,
                   data: load(f), credit: @credit)
      end
    end

    def yield_(_peer, f)
      Answer.new(status: OK, completion: f.stamp, irq: @irq, credit: @credit)
    end
  end
end
