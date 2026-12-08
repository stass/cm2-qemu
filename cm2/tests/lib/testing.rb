# SPDX-License-Identifier: GPL-2.0-or-later
#
# A small test registry and runner: tests register under a name, run in
# order, and fail by raising.  Standard library only.

module Testing
  class Failure < StandardError; end

  # What a test gets: where QEMU and its source are, and checks.
  class Context
    attr_reader :qemu, :src

    def initialize(qemu:, src:)
      @qemu = qemu
      @src = src
    end

    def check(cond, msg)
      raise Failure, msg unless cond
    end

    def check_equal(expected, actual, what)
      return if expected == actual
      raise Failure, "#{what}: expected #{expected.inspect}, " \
                     "got #{actual.inspect}"
    end

    def skip(why)
      throw :skip, why
    end
  end

  @tests = []

  def self.test(name, &body)
    @tests << [name, body]
  end

  def self.tests = @tests

  # Run the named tests (all when names is empty); return the failure count.
  def self.run(ctx, names)
    selected = names.empty? ? @tests : @tests.select { |n, _| names.include?(n) }
    unknown = names - @tests.map(&:first)
    abort "unknown tests: #{unknown.join(' ')}" unless unknown.empty?
    failed = 0
    selected.each do |name, body|
      t0 = Time.now
      skipped = catch(:skip) do
        body.call(ctx)
        nil
      end
      dt = format("%.1fs", Time.now - t0)
      if skipped
        puts "SKIP #{name}: #{skipped}"
      else
        puts "PASS #{name} (#{dt})"
      end
    rescue StandardError => e
      failed += 1
      puts "FAIL #{name}: #{e.message}"
      puts e.backtrace.first(6).map { |l| "    #{l}" } if ENV["VERBOSE"]
    end
    failed
  end
end
