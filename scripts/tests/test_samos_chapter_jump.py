"""SamOS v2.7 chapter-jump guards: large jumps must not time out, lose
their target, or dead-end on a build failure.

Compiles the production decision snippets (stall guard, explicit-jump
retention on page turn, live-section jump trigger) against stubs; the
rest are source invariants the snippets rely on. Real-device paging is
covered by manual validation, not here.
"""
from pathlib import Path
import unittest

from test_reading_ui_regressions import run_cpp

ROOT = Path(__file__).resolve().parents[2]
READER = ROOT / 'src/activities/reader/EpubReaderActivity.cpp'
READER_H = ROOT / 'src/activities/reader/EpubReaderActivity.h'
SECTION = ROOT / 'lib/Epub/Epub/Section.cpp'


class SamOsChapterJumpTest(unittest.TestCase):
    def test_foreground_build_budget_defers_not_fails(self):
        # v3.6: the foreground build is time-bounded so a giant spine cannot
        # hold the indexing popup for minutes, but expiry only defers --
        # it requires a readable fallback page and the retained target is
        # landed by the background build. The old 120 s hard cap (which
        # failed far jumps outright) must not return.
        self.assertNotIn('FOREGROUND_BUILD_MAX_MS', READER.read_text())
        self.assertNotIn('FOREGROUND_BUILD_MAX_MS', READER_H.read_text())
        source = READER.read_text()
        self.assertIn('FOREGROUND_BUILD_BUDGET_MS', READER_H.read_text())
        self.assertEqual(
            source.count('now - buildStartMs >= FOREGROUND_BUILD_BUDGET_MS && section->pageCount > 0'), 2)
        stall = 'if (now - lastProgressMs >= FOREGROUND_BUILD_STALL_MS)'
        self.assertEqual(source.count(stall), 2)  # chapter + percent builds
        run_cpp(r'''
#include <cassert>
constexpr unsigned long FOREGROUND_BUILD_STALL_MS = 15000;
bool stalled(unsigned long now, unsigned long lastProgressMs) {
''' + stall + r''' return true;
  return false;
}
int main() {
  // Advancing progress for far longer than the old 120 s cap: never stalls.
  unsigned long last = 0;
  for (unsigned long now = 1000; now <= 600000; now += 1000) {
    assert(!stalled(now, last));
    last = now;  // watermark advanced this second
  }
  // No progress for the stall window: stops, landing on the fallback.
  assert(stalled(last + FOREGROUND_BUILD_STALL_MS, last));
  assert(!stalled(last + FOREGROUND_BUILD_STALL_MS - 1, last));
}
''')

    def test_forward_turn_keeps_explicit_jump_target(self):
        source = READER.read_text()
        start = source.index('const bool keepExplicitJump')
        snippet = source[start:source.index('if (keepExplicitJump) {', start)]
        run_cpp(r'''
#include <cassert>
struct Reader {
  bool unresolvedRestore_ = true;
  bool deferredExplicitJump_ = true;
  bool cleared = false;
  void clearDeferredReposition() { cleared = true; unresolvedRestore_ = false; }
  bool turn(bool isForwardTurn) {
''' + snippet + r'''
    return keepExplicitJump;
  }
};
int main() {
  Reader r;
  // Next-page press at the fallback: explicit target survives.
  assert(r.turn(true));
  assert(!r.cleared && r.unresolvedRestore_);
  // Reverse turn supersedes it.
  assert(!r.turn(false));
  assert(r.cleared);
  // A progress restore (not explicit) still cancels on a forward turn.
  Reader restore;
  restore.deferredExplicitJump_ = false;
  assert(!restore.turn(true));
  assert(restore.cleared);
}
''')

    def test_live_section_jump_trigger(self):
        source = READER.read_text()
        start = source.index('const bool liveSectionJump')
        snippet = source[start:source.index(';', start) + 1]
        run_cpp(r'''
#include <cassert>
#include <optional>
#include <string>
struct Section {};
bool live(Section* section, bool pendingPercentJump, std::string pendingAnchor,
          std::optional<unsigned> pendingOffsetJump, std::optional<unsigned> pendingPageJump) {
''' + snippet + r'''
  return liveSectionJump;
}
int main() {
  Section s;
  assert(live(&s, false, "ch-50", {}, {}));        // TXT/EPUB anchor jump
  assert(live(&s, true, "", {}, {}));              // percent jump
  assert(live(&s, false, "", 12345u, {}));         // offset jump
  assert(live(&s, false, "", {}, 0u));             // spine-start chapter
  assert(!live(&s, false, "", {}, {}));            // ordinary render
  assert(!live(nullptr, false, "ch-50", {}, {}));  // fresh section path
}
''')

    def test_jump_entry_points_retain_same_spine_section(self):
        source = READER.read_text()
        # Every explicit jump entry marks itself explicit and only resets
        # the section when the spine actually changes.
        self.assertGreaterEqual(source.count('beginExplicitJump()'), 8)
        self.assertGreaterEqual(source.count('if (!keepSection) section.reset();'), 6)
        # Chapter skip supersedes a deferred target instead of leaving it
        # armed to yank the reader after the skip lands.
        skip = source[source.index('bool EpubReaderActivity::skipPages'):]
        self.assertIn('beginExplicitJump()', skip[:skip.index('if (amount > 0)')])

    def test_build_failure_defers_instead_of_dead_ending(self):
        source = READER.read_text()
        failure = source[source.index('bool EpubReaderActivity::handleBuildFailure'):]
        failure = failure[:failure.index('bool EpubReaderActivity::buildTickHeapGate')]
        # Readable pages + retained target + bounded auto-retry.
        self.assertIn('section->pageCount > 0', failure)
        self.assertIn('deferredExplicitJump_ = deferredExplicitJump_ || explicitJumpInFlight_', failure)
        self.assertIn('MAX_BUILD_FAILURE_AUTO_RETRIES', failure)
        self.assertIn('buildAutoRetryBlocked_ = true', failure)
        # Background restart respects the block; manual turn re-arms it.
        self.assertIn('!buildAutoRetryBlocked_', source)
        # Transient OOM/IO preserves laid-out pages as a partial.
        section = SECTION.read_text()
        self.assertIn('if (buildError_ == BuildError::InvalidData)', section)
        self.assertGreaterEqual(section.count('suspendBuild();'), 2)


if __name__ == '__main__':
    unittest.main()
