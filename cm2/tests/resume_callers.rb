# SPDX-License-Identifier: GPL-2.0-or-later
#
# resume-callers (cm2 design-frontend.md 11.5 and 6.3), a check of the
# source tree rather than of a run.  Holds and the PAUSE stop the CPU with
# cpu_pause() and rely on knowing every place that can start it again: the
# callers of cpu_resume() and resume_all_vcpus(), and every assignment to
# a CPU's 'stop' or 'stopped' field.  This test lists them in the patched
# source tree and fails if the list differs from the one recorded in
# resume-callers.txt for this tree, so a new caller, or a resume
# written out by hand, is reviewed before it is accepted.
#
# Each entry is a file path and the trimmed source line; line numbers are
# left out so that unrelated edits do not change the list.  Run with
# RECORD=1 to print the current list for review.

require_relative "lib/testing"

module ResumeCallers
  RECORD = File.join(__dir__, "resume-callers.txt")
  PATTERNS = [
    /\bcpu_resume\s*\(/,
    /\bresume_all_vcpus\s*\(/,
    /(?:->|\.)stop(?:ped)?\s*=(?!=)/,
  ].freeze
  # The tracked C sources, from git, so no build output is ever scanned;
  # of them, the top-level directories that are not part of the emulator
  # (firmware sources, tests, tools) are left out.
  SKIP = %w[tests roms subprojects python scripts docs].freeze
  SOURCE = /\.(?:c|h|c\.inc|h\.inc)\z/

  def self.sources(src)
    out = IO.popen(["git", "-C", src, "ls-files", "-z"], &:read)
    raise "git ls-files failed in #{src}" unless $?.success?

    out.split("\0").select do |rel|
      rel.match?(SOURCE) && !SKIP.include?(rel.split("/", 2).first)
    end.sort
  end

  def self.scan(src)
    sources(src).flat_map do |rel|
      File.foreach(File.join(src, rel), encoding: "BINARY").filter_map do |line|
        text = line.strip
        next if text.start_with?("*", "/*", "//")
        "#{rel}\t#{text}" if PATTERNS.any? { |p| p.match?(text) }
      end
    end
  end
end

Testing.test("resume-callers") do |ctx|
  ctx.skip("needs the source tree (-s)") unless ctx.src
  found = ResumeCallers.scan(ctx.src)
  if ENV["RECORD"]
    puts found
    next
  end
  recorded = File.readlines(ResumeCallers::RECORD, chomp: true)
                 .reject { |l| l.empty? || l.start_with?("#") }
  # Compared as multisets: a file that gains a second identical line, such
  # as another "resume_all_vcpus();", has a new caller too.
  have = found.tally
  want = recorded.tally
  added = have.flat_map { |l, n| [l] * [n - want.fetch(l, 0), 0].max }
  removed = want.flat_map { |l, n| [l] * [n - have.fetch(l, 0), 0].max }
  ctx.check(added.empty? && removed.empty?,
            "the list changed; review and update #{ResumeCallers::RECORD}:\n" +
            added.map { |l| "  + #{l}" }.join("\n") + "\n" +
            removed.map { |l| "  - #{l}" }.join("\n"))
end
