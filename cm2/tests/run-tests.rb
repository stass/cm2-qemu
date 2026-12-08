#!/usr/bin/env ruby
# SPDX-License-Identifier: GPL-2.0-or-later
#
# cm2-qemu's tests of the VME bus, the SS-600MP's VME interface, the SPARC
# fault registers and FSR instructions, and vme-remote (cm2
# docs/design-frontend.md 11.5).
#
#   ruby cm2/tests/run-tests.rb -q QEMU_BINARY [-s QEMU_SOURCE_TREE] [TEST ...]
#
# QEMU_BINARY is a qemu-system-sparc built with the patches: the one in a
# cm2-qemu installation's bin/ (build.sh), or the one in a build tree; it
# must find its bundled OpenBIOS, which both do.  When it is in an
# installation, remote-hello-version checks that HELLO names the
# installation's REVISION.  QEMU_SOURCE_TREE, this source tree, is
# needed by resume-callers only, which is skipped without it.  With no TEST
# named, every test runs.  Set KEEP=1 to keep each run's directory (console
# log, QEMU log), VERBOSE=1 for backtraces.

require "optparse"
require_relative "lib/testing"
require_relative "hold_tests"
require_relative "cpu_tests"
require_relative "remote_tests"
require_relative "master_tests"
require_relative "resume_callers"

opts = {}
OptionParser.new do |o|
  o.banner = "usage: run-tests.rb -q QEMU [-s SRC] [-l] [TEST ...]"
  o.on("-q QEMU", "qemu-system-sparc to test") { |v| opts[:qemu] = v }
  o.on("-s SRC", "the patched QEMU source tree") { |v| opts[:src] = v }
  o.on("-l", "list the tests") { opts[:list] = true }
end.parse!
if opts[:list]
  puts Testing.tests.map(&:first)
  exit 0
end
abort "run-tests.rb: -q QEMU is required" unless opts[:qemu]
qemu = File.expand_path(opts[:qemu])
abort "run-tests.rb: #{qemu} is not executable" unless File.executable?(qemu)
src = opts[:src]
if src
  abort "run-tests.rb: #{src} is not a directory" unless File.directory?(src)
  # Resolved, so that a tree reached through a symlink is searched:
  # Find does not descend into a symlink given as its starting point.
  src = File.realpath(src)
end
ctx = Testing::Context.new(qemu: qemu, src: src)
failed = Testing.run(ctx, ARGV)
puts failed.zero? ? "all passed" : "#{failed} failed"
exit(failed.zero? ? 0 : 1)
