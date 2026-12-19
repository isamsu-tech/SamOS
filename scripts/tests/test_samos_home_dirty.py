"""SamOS home dirty-region invariants (v1.7 blank-below-top-band report).

A queued full redraw must never be downgraded by a later partial mark
(minute/Wi-Fi/BLE poll, focus key, notice): partial redraws assume the
framebuffer still holds the last home frame, which is false after a pushed
screen pops or the framebuffer was lent out for cover generation
(returnBuildStorage memsets it white). Dirty regions therefore merge in an
atomic bitmask instead of overwriting a plain enum.
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]


def read(rel):
    return (ROOT / rel).read_text()


class SamHomeDirtyTest(unittest.TestCase):
    def test_dirty_regions_merge_in_atomic_mask(self):
        header = read("src/activities/home/InxRecentActivity.h")
        self.assertIn("std::atomic<uint8_t> samDirtyMask", header)
        self.assertIn("samDirtyMask.fetch_or(", header)
        for bit in ("Focus", "ClockBand", "Notice", "VocabCard", "Full"):
            self.assertRegex(header, rf"{bit} = 1 << \d+,")
        # Returning from a pushed screen queues the sticky Full bit.
        self.assertIn("markSamDirty(SamDirty::Full)", header)

    def test_no_plain_dirty_assignment_can_downgrade_full(self):
        for rel in ("src/activities/home/InxRecentActivity.cpp",
                    "src/activities/home/InxRecentActivity.h"):
            self.assertNotRegex(read(rel), r"\bsamDirty\s*=")

    def test_render_consumes_mask_and_full_wins(self):
        home = read("src/activities/home/InxRecentActivity.cpp")
        render = home[home.index("void InxRecentActivity::renderSamHome"):]
        render = render[:render.index("void InxRecentActivity::samShowNotice")]
        self.assertIn("samDirtyMask.exchange(0,", render)
        self.assertIn("if (!has(SamDirty::Full) && samRenderedFocus >= 0)", render)
        # The cover-generation loan whites the framebuffer; the frame after
        # it must be a full redraw.
        self.assertIn("prepareNextMissingCover())", render)
        self.assertIn("markSamDirty(SamDirty::Full);", render)


if __name__ == "__main__":
    unittest.main()
