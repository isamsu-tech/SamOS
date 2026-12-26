// Host tests for the Moon+ Reader (靜讀天下) .po helpers in
// src/sam/SamMoonPo.h. Plain asserts, no gtest: this target must build
// standalone (cmake -S test/moon_po_sync) without fetching anything.
#include <cassert>
#include <cstdio>
#include <string>

#define SAMOS_PRODUCT 1
#include "sam/SamMoonPo.h"
#include "sam/SamProgressSync.h"

using sam::moon_po::Position;

namespace {

void testParsePublicSample() {
  // Sample from the SumatraPDF forum feature request (real Moon+ file).
  Position pos;
  assert(sam::moon_po::parse("1502878256645*28@0#15529:12.3%", pos));
  assert(pos.compact);
  assert(pos.stamp == "1502878256645");
  assert(pos.chapter == 28);
  assert(pos.sub == 0);
  assert(pos.offset == 15529);
  assert(pos.percentX100 == 1230);
}

void testRoundTripPreservesStamp() {
  // The v3.5 bug: write-back replaced the stamp with the current time.
  // The stamp is the Moon+ install id and must survive a round trip
  // byte-for-byte, including leading zeros / non-13-digit forms.
  for (const char* body : {"1502878256645*28@0#15529:12.3%", "1682031364441*37@0#1202:100%",
                           "1700000000000*11@0#76306:55.3%", "00123*0@0#0:0.0%"}) {
    Position pos;
    assert(sam::moon_po::parse(body, pos));
    // Exact round trip, including the file ending: none of these
    // bodies ends with a newline, so none is added.
    assert(sam::moon_po::serialize(pos) == std::string(body));
  }
  // Real device TXT sample (2026-12-20): chapter 0, whole-book offset,
  // two-decimal percent, 32 bytes with NO trailing newline (verified
  // against the sample file; <= v3.12 claimed and added one).
  Position real;
  assert(sam::moon_po::parse("1685722166545*0@0#1923202:27.87%", real));
  assert(real.chapter == 0 && real.offset == 1923202 && real.percentX100 == 2787);
  assert(!real.trailingNewline && real.percentDecimals == 2);
  assert(sam::moon_po::serialize(real) == "1685722166545*0@0#1923202:27.87%");
  assert(sam::moon_po::serialize(real).size() == 32u);
  // A file Moon+ wrote WITH a trailing newline keeps it.
  Position withNewline;
  assert(sam::moon_po::parse("1685722166545*0@0#1923202:27.87%\n", withNewline));
  assert(withNewline.trailingNewline);
  assert(sam::moon_po::serialize(withNewline) == "1685722166545*0@0#1923202:27.87%\n");
  Position pos;
  assert(sam::moon_po::parse("  1502878256645*28@0#15529:12.3%\n", pos));
  assert(sam::moon_po::serialize(pos) == "1502878256645*28@0#15529:12.3%\n");
}

void testWriteBackKeepsIdentityChangesPosition() {
  Position pos;
  assert(sam::moon_po::parse("1502878256645*28@0#15529:12.3%", pos));
  pos.chapter = 41;
  pos.offset = 0;
  pos.percentX100 = 4250;  // chapter-start percent, consistent with #0
  const std::string written = sam::moon_po::serialize(pos);
  assert(written == "1502878256645*41@0#0:42.5%");
  Position back;
  assert(sam::moon_po::parse(written, back));
  assert(back.stamp == "1502878256645" && back.chapter == 41 && back.offset == 0 && back.percentX100 == 4250);
}

void testSerializeRefusesInventedStamp() {
  Position pos;  // no stamp: key=value parse result, or never fetched
  pos.chapter = 3;
  pos.percentX100 = 1000;
  assert(sam::moon_po::serialize(pos).empty());
}

void testParseRejectsMalformed() {
  Position pos;
  for (const char* body : {"", "   ", "1502878256645*28@0#15529", "1502878256645*28@0#15529:12.3",
                           "1502878256645*28#15529:12.3%", "*28@0#15529:12.3%", "1502878256645*28@0#15529:12.3%junk",
                           "1502878256645*-1@0#0:0.0%", "not a position"}) {
    assert(!sam::moon_po::parse(body, pos));
  }
}

void testKeyValueVariantIsReadOnly() {
  Position pos;
  assert(sam::moon_po::parse("chapterIndex=7\npercent=33.3\n", pos));
  assert(!pos.compact);
  assert(pos.chapter == 7);
  assert(pos.percentX100 == 3330);
  assert(sam::moon_po::serialize(pos).empty());
}

void testPercentMathDoesNotOverflow32Bit() {
  using sam::moon_po::percentX100Of;
  using sam::moon_po::spineIndexForPercent;
  using sam::moon_po::targetForPercentX100;
  using sam::moon_po::wholeBookInSpineOffset;
  // cumulativeBytes * 10000 wraps 32-bit size_t past ~429 KB; the
  // percent of a mid-book spine in a multi-MB book must stay honest.
  assert(percentX100Of(9000000u, 18000000u) == 5000);
  assert(percentX100Of(1923202u, 6900617u) == 2787);
  assert(percentX100Of(0u, 18000000u) == 0);
  assert(percentX100Of(18000000u, 18000000u) == 10000);
  assert(percentX100Of(5u, 0u) == 0);
  // percentX100 * bookBytes likewise wraps: 50.40% of 18 MB.
  assert(targetForPercentX100(5040, 18000000u) == 9072000u);
  assert(targetForPercentX100(2787, 6900617u) == 1923201u);
  assert(targetForPercentX100(0, 18000000u) == 0);
  assert(targetForPercentX100(10000, 18000000u) == 18000000u);

  // Real-device shape: TXT with a preface spine + 3000 chapter spines
  // of 6000 source bytes each (18 MB book). Phone at chapter 1510
  // (spine 1511, ~50.4%) must land on spine 1511, not an early
  // chapter -- the wrapped 32-bit target put it near chapter 46.
  const int spineCount = 3001;
  const uint32_t bookSize = 3001u * 6000u;
  const auto cumulativeAt = [](const int i) { return static_cast<uint32_t>(i + 1) * 6000u; };
  assert(spineIndexForPercent(spineCount, 5036, bookSize, cumulativeAt) == 1511);
  assert(spineIndexForPercent(spineCount, 2787, bookSize, cumulativeAt) == 836);
  assert(spineIndexForPercent(spineCount, 0, bookSize, cumulativeAt) == 0);
  assert(spineIndexForPercent(spineCount, 9999, bookSize, cumulativeAt) == 3000);
  assert(spineIndexForPercent(0, 5000, bookSize, cumulativeAt) == -1);
  // Chapter percent range validation for spine 1511 contains 5036.
  assert(percentX100Of(cumulativeAt(1510), bookSize) <= 5036);
  assert(percentX100Of(cumulativeAt(1511), bookSize) >= 5036);

  // Whole-book TXT offset -> in-spine offset: Moon+ offset/percent
  // imply ~6.90M total chars; spine starting at 27.50% of the bytes
  // holds the position 27.87% in, a few thousand chars into it.
  const uint32_t inSpine = wholeBookInSpineOffset(1923202u, 2787, 1897669u, 6900617u);
  assert(inSpine > 20000u && inSpine < 30000u);
  assert(wholeBookInSpineOffset(1923202u, 2787, 0u, 6900617u) == 1923202u);
  assert(wholeBookInSpineOffset(0u, 0, 0u, 6900617u) == 0u);
  // Chapter 1510 whole-book shape: offset 3,021,600 chars at 50.36%
  // of a 6.0M-char book, spine 1511 starting at byte 9,066,000 of
  // 18,006,000 -- lands a few hundred chars into that chapter.
  assert(wholeBookInSpineOffset(3021600u, 5036, 9066000u, 18006000u) == 607u);
  // Large chapter numbers survive parse/serialize verbatim (no
  // spine/percent truncation in the .po locator itself).
  Position big;
  assert(sam::moon_po::parse("1685722166545*1510@0#1200:50.36%\n", big));
  assert(big.chapter == 1510 && big.offset == 1200 && big.percentX100 == 5036);
  assert(sam::moon_po::serialize(big) == "1685722166545*1510@0#1200:50.36%\n");
}

void testHttpDate() {
  // WebDAV getlastmodified / Last-Modified is the position's recency.
  assert(sam::moon_po::parseHttpDate("Sun, 20 Dec 2026 10:15:30 GMT") == 1797761730u);
  assert(sam::moon_po::parseHttpDate("Thu, 01 Jan 1970 00:00:00 GMT") == 0u);  // epoch == "unknown" sentinel
  assert(sam::moon_po::parseHttpDate("Fri, 01 Jan 2027 00:00:00 GMT") == 1798761600u);
  assert(sam::moon_po::parseHttpDate("Wed, 01 Jan 2025 08:00:00 GMT") == 1735718400u);
  // ISO 8601 getlastmodified forms some WebDAV servers emit.
  assert(sam::moon_po::parseHttpDate("2026-12-20T10:15:30Z") == 1797761730u);
  assert(sam::moon_po::parseHttpDate("2026-12-20T18:15:30+08:00") == 1797761730u);
  assert(sam::moon_po::parseHttpDate("2026-13-20T10:15:30Z") == 0u);
  assert(sam::moon_po::parseHttpDate("garbage") == 0u);
  assert(sam::moon_po::parseHttpDate("Sun, 20 Foo 2026 10:15:30 GMT") == 0u);
  assert(sam::moon_po::parseHttpDate("") == 0u);
}

void testPropfindChunkParsing() {
  // Jianguoyun-style PROPFIND response chunk: href pairs with its own
  // getlastmodified, which (not the .po stamp) decides recency.
  const std::string chunk =
      "response><d:href>/dav/Apps/Books/.Moon+/Cache/%E5%A4%A9%E5%9C%B0.epub.po</d:href>"
      "<d:propstat><d:prop><d:getlastmodified>Sun, 20 Dec 2026 10:15:30 GMT</d:getlastmodified>"
      "<d:getcontentlength>31</d:getcontentlength></d:prop></d:propstat></d:";
  assert(sam::moon_po::xmlElementText(chunk, "href") == "/dav/Apps/Books/.Moon+/Cache/%E5%A4%A9%E5%9C%B0.epub.po");
  assert(sam::moon_po::parseHttpDate(sam::moon_po::xmlElementText(chunk, "getlastmodified")) == 1797761730u);
  assert(sam::moon_po::xmlElementText(chunk, "missing").empty());
  // No namespace prefix form.
  assert(sam::moon_po::xmlElementText("<response><href>/a/b.txt.po</href></response>", "href") == "/a/b.txt.po");
}

void testPercentRangeDistance() {
  assert(sam::moon_po::percentRangeDistance(4250, 4100, 4400) == 0);
  assert(sam::moon_po::percentRangeDistance(4000, 4100, 4400) == 100);
  assert(sam::moon_po::percentRangeDistance(4700, 4100, 4400) == 300);
}


// --- v3.10: both directions stopped updating on v3.9 -------------------------
// Reproduced paths: a gate false-negative (percent same-place over
// identity evidence, echo window, sub-threshold segment, v3.8 snapshot
// without offset/seen) blocked the transfer, and the snapshot then
// advanced past the segment, so no later sync could ever act on it.


// --- v3.11: position comparison (CrossPoint KOReader smart-sync rule) -------
// v3.5-v3.10 layered snapshot/movement/echo/timestamp gates and both
// directions stopped updating on the real device: (a) phone reads ->
// phone syncs -> reader syncs -> opening the book did not move;
// (b) reader syncs -> phone syncs -> phone landed at chapter 1.
// CrossPoint/RickyOS KOReader sync decides by position only
// (lib/KOReaderSync/ProgressComparison.cpp): furthest wins, equal does
// nothing, no timestamp is even sent. These tests pin that decision
// and simulate both reported flows end to end for the real whole-book
// TXT .po shape (chapter 0, whole-book character offset).

void testDecideSync() {
  using sam::moon_po::decideSync;
  using sam::moon_po::SyncDecision;
  // Phone ahead by a segment (one chapter of a 3000-chapter book is
  // ~3 points): import. Reader ahead likewise: write.
  assert(decideSync(5040, 5043) == SyncDecision::ImportMoon);
  assert(decideSync(5043, 5040) == SyncDecision::WriteLocal);
  assert(decideSync(5040, 5100) == SyncDecision::ImportMoon);
  assert(decideSync(5100, 5040) == SyncDecision::WriteLocal);
  // Same place: touch nothing either side. This is what makes idle
  // syncs, echo re-saves, and progress.bin mtime refreshes harmless
  // -- there is no gate left to misjudge them.
  assert(decideSync(5040, 5040) == SyncDecision::SamePlace);
  // Import side keeps the 2-point epsilon: a phone position a point
  // or two ahead (echo/drift) does not pull the reader around.
  assert(decideSync(5040, 5041) == SyncDecision::SamePlace);
  assert(decideSync(5040, 5042) == SyncDecision::SamePlace);
  // Write side has NO epsilon (v3.12): the local percent is a
  // byte-ratio estimate that lags Moon+'s character ratio by a point
  // or two at the same place, and one chapter of a 3000-chapter book
  // is only ~3 points, so the v3.11 symmetric epsilon swallowed a
  // one-chapter reader segment whole (real device: phone -> reader
  // worked, reader -> phone stayed at the phone's last upload). Any
  // estimated lead writes; the written percent is that lead, so the
  // phone only moves forward, and the next sync is same-place.
  assert(decideSync(5041, 5040) == SyncDecision::WriteLocal);
  assert(decideSync(5042, 5040) == SyncDecision::WriteLocal);
  // Degraded local read-back (0% / chapter start) against a phone
  // position mid-book: import, never write the degraded place over
  // the phone (the v3.7/v3.8 "phone pulled back to page start" bug).
  assert(decideSync(0, 5040) == SyncDecision::ImportMoon);
  assert(decideSync(120, 5040) == SyncDecision::ImportMoon);
  // Stale phone position against newer local reading: write, never
  // import the stale place over it.
  assert(decideSync(5040, 0) == SyncDecision::WriteLocal);
  // Book finished on one side.
  assert(decideSync(9900, 10000) == SyncDecision::ImportMoon);
  assert(decideSync(10000, 9900) == SyncDecision::WriteLocal);
  assert(decideSync(10000, 10000) == SyncDecision::SamePlace);
  // Written-percent guard: a chapter-start percent behind the phone
  // must not be written (wrong model -> phone pulled backward).
  assert(sam::moon_po::writtenPercentAcceptable(5043, 5040));
  assert(sam::moon_po::writtenPercentAcceptable(5038, 5040));
  assert(!sam::moon_po::writtenPercentAcceptable(5030, 5040));
  assert(!sam::moon_po::writtenPercentAcceptable(0, 5040));
}

// Whole-book TXT simulation mirroring syncNow + applyRemote +
// writeMoonPosition for the real .po shape: preface spine + 3000
// chapter spines of 6000 source bytes (18 MB book, chapter 1510 at
// ~50.4%), Moon+ chapter 0 with a whole-book character offset.
struct Sim {
  static constexpr int kSpineCount = 3001;
  static constexpr uint32_t kSpineBytes = 6000;
  static constexpr uint32_t kBookBytes = kSpineCount * kSpineBytes;
  static constexpr uint64_t kTotalChars = 6000000;

  // Reader state as collectLocal reads it / applyRemote writes it.
  int localPercent = 5040;
  int localSpine = 1511;
  uint32_t localOffset = 1200;  // in-spine visible offset
  // Phone state: the .po on the server.
  Position moon;
  bool imported = false;
  bool wrote = false;

  Sim() {
    sam::moon_po::parse("1685722166545*0@0#3024000:50.40%\n", moon);
  }

  static uint32_t cumulativeAt(const int i) { return static_cast<uint32_t>(i + 1) * kSpineBytes; }

  // Phone reads forward to `percent` and syncs (uploads its .po).
  void phoneReadsTo(const int percent) {
    moon.percentX100 = percent;
    moon.offset = sam::moon_po::wholeBookWrittenOffset(kTotalChars, percent);
  }

  // Reader reads forward to `percent` (spine follows the percent).
  void readerReadsTo(const int percent) {
    localPercent = percent;
    localSpine = sam::moon_po::spineIndexForPercent(kSpineCount, percent, kBookBytes, cumulativeAt);
    localOffset = 1200;
  }

  // One reader sync: decideSync, then apply (import) or write back,
  // using the same pure helpers SamProgressSync uses.
  void sync() {
    imported = wrote = false;
    switch (sam::moon_po::decideSync(localPercent, moon.percentX100)) {
      case sam::moon_po::SyncDecision::ImportMoon: {
        // applyRemote whole-book branch: spine by percent (64-bit),
        // in-spine offset from the whole-book character offset.
        const int spine =
            sam::moon_po::spineIndexForPercent(kSpineCount, moon.percentX100, kBookBytes, cumulativeAt);
        const uint32_t spineStart = spine == 0 ? 0 : cumulativeAt(spine - 1);
        localSpine = spine;
        localOffset = sam::moon_po::wholeBookInSpineOffset(moon.offset, moon.percentX100, spineStart, kBookBytes);
        localPercent = moon.percentX100;
        imported = true;
        break;
      }
      case sam::moon_po::SyncDecision::WriteLocal: {
        // writeMoonPosition whole-book branch: stamp preserved,
        // chapter 0, offset scaled so offset/percent agree, and the
        // written percent never behind the phone's.
        Position pos = moon;
        pos.chapter = 0;
        pos.offset = sam::moon_po::wholeBookWrittenOffset(
            sam::moon_po::totalCharsFromMoon(moon.offset, moon.percentX100), localPercent);
        pos.percentX100 = localPercent;
        assert(sam::moon_po::writtenPercentAcceptable(pos.percentX100, moon.percentX100));
        const std::string body = sam::moon_po::serialize(pos);
        assert(!body.empty());
        Position back;
        assert(sam::moon_po::parse(body, back));  // what the phone downloads
        moon = back;
        wrote = true;
        break;
      }
      case sam::moon_po::SyncDecision::SamePlace:
        break;
    }
  }
};

void testFlowPhoneReadsThenReaderSyncs() {
  // Symptom (a): phone reads a segment, phone syncs, reader syncs,
  // opening the book must land at the phone's new place.
  Sim sim;
  const int spineBefore = sim.localSpine;
  sim.phoneReadsTo(5100);  // +0.60%, ~18 chapters
  sim.sync();
  assert(sim.imported && !sim.wrote);
  assert(sim.localPercent == 5100);
  assert(sim.localSpine > spineBefore);
  assert(sim.localSpine == 1530);  // spine holding 51.00% of 18,006,000 B

  // Small segment: one chapter (+0.03%) also imports -- the old
  // percent/movement gates swallowed exactly this.
  Sim small;
  small.phoneReadsTo(5043);
  small.sync();
  assert(small.imported);
  assert(small.localPercent == 5043);
  assert(small.localSpine >= 1511);

  // Sub-epsilon segment (+0.01%): same place this sync, but nothing
  // is consumed -- after further phone reading it imports, because
  // the decision is stateless and the phone is still furthest.
  Sim tiny;
  tiny.phoneReadsTo(5041);
  tiny.sync();
  assert(!tiny.imported && !tiny.wrote);
  tiny.phoneReadsTo(5044);
  tiny.sync();
  assert(tiny.imported && tiny.localPercent == 5044);
}

void testFlowReaderReadsThenPhoneSyncs() {
  // Symptom (b): reader reads a segment, reader syncs, phone syncs,
  // phone must land at the reader's place -- not chapter 1.
  Sim sim;
  sim.readerReadsTo(5100);
  sim.sync();
  assert(sim.wrote && !sim.imported);
  // The .po the phone downloads: stamp preserved, chapter 0
  // whole-book shape, percent/offset at the reader's place.
  assert(sim.moon.stamp == "1685722166545");
  assert(sim.moon.chapter == 0);
  assert(sim.moon.percentX100 == 5100);
  assert(sim.moon.offset == 3060000u);  // 51.00% of 6,000,000 chars
  // Phone landing chapter from that percent is the reader's chapter
  // region (~1530), nowhere near chapter 1.
  const int phoneSpine =
      sam::moon_po::spineIndexForPercent(Sim::kSpineCount, sim.moon.percentX100, Sim::kBookBytes, Sim::cumulativeAt);
  assert(phoneSpine == sim.localSpine);

  // One-chapter reader segment (+0.03%) writes back too.
  Sim small;
  small.readerReadsTo(5043);
  small.sync();
  assert(small.wrote && small.moon.percentX100 == 5043);
  assert(small.moon.offset > 3024000u);
}

void testIdleSyncNeverMovesEitherSide() {
  // No reading on either side; sync repeatedly (opening the book and
  // menu-save refresh progress.bin's mtime, Moon+ re-saves its page
  // top with a fresh .po mtime -- neither may move anything, and the
  // phone must never be pulled back toward the book start).
  Sim sim;
  for (int i = 0; i < 5; ++i) {
    sim.sync();
    assert(!sim.imported && !sim.wrote);
    assert(sim.localPercent == 5040 && sim.moon.percentX100 == 5040);
    assert(sim.moon.offset == 3024000u);
  }
  // Phone ahead, reader syncs without reading: import the phone
  // place, never overwrite it with the reader's older place.
  Sim phoneAhead;
  phoneAhead.phoneReadsTo(5200);
  phoneAhead.sync();
  assert(phoneAhead.imported && !phoneAhead.wrote);
  assert(phoneAhead.moon.percentX100 == 5200);
  // Degraded local read-back (0%) syncing against a mid-book phone
  // position imports instead of writing the book start over it.
  Sim degraded;
  degraded.localPercent = 0;
  degraded.localSpine = 0;
  degraded.sync();
  assert(degraded.imported && !degraded.wrote);
  assert(degraded.localPercent == 5040);
  assert(degraded.moon.percentX100 == 5040);
}

void testAlternatingReadingConverges() {
  // The user's actual pattern: read on phone, sync both, read on
  // reader, sync both, repeat. Positions converge each round and
  // never regress.
  Sim sim;
  int furthest = 5040;
  for (int round = 0; round < 10; ++round) {
    furthest += 30;  // phone reads +0.30%
    sim.phoneReadsTo(furthest);
    sim.sync();
    assert(sim.imported && sim.localPercent == furthest);
    furthest += 30;  // reader reads +0.30%
    sim.readerReadsTo(furthest);
    sim.sync();
    assert(sim.wrote && sim.moon.percentX100 == furthest);
    sim.sync();  // idle sync in between: stable
    assert(!sim.imported && !sim.wrote);
  }
}

void testBackwardReadingFurthestWins() {
  // Known trade-off, shared with KOReader smart sync: deliberately
  // reading backward on the phone does not propagate; the reader's
  // furthest position is written back and pulls the phone forward.
  // Pinned here so the behavior is a decision, not an accident.
  Sim sim;
  sim.phoneReadsTo(4900);  // phone went back
  sim.sync();
  assert(sim.wrote && !sim.imported);
  assert(sim.moon.percentX100 == 5040);
}


// --- v3.12: reader -> phone failed on the real device ----------------------
// Phone upload -> reader sync landed correctly, but reader reading ->
// reader sync -> phone sync left the phone at its own last upload.
// Auditing the write path against the working import path found four
// write-only asymmetries, each pinned below where it is pure logic:
//  1. symmetric 2-point epsilon vs estimate drift (testDecideSync +
//     testReaderSegmentWithEstimateLagWrites);
//  2. decisions keyed by book, first file's decision read back for
//     every matched .po -- a duplicate shadowed the phone's file
//     (testPlanSyncDuplicateFiles);
//  3. PUT URL reconstructed from the decoded filename while GET
//     follows redirects and PUT does not (testDavUrlForHref);
//  4. write-back ran after the progress.json PUT and was skipped on
//     its failure, and a failed write still reported sync success
//     (SamProgressSync.cpp ordering/status; not pure, pinned by the
//     read-back verification there and the device [SYNC] log).

void testReaderSegmentWithEstimateLagWrites() {
  // The reported flow with realistic numbers: phone at 50.40% uploads;
  // reader imports and lands there, but its byte-ratio estimate of
  // that same place reads 50.38% (2 points of drift). Reader reads
  // one chapter (~+0.03% true): estimate 50.41%. v3.11 needed
  // estimate > moon + 2, i.e. 50.43%, so nothing was written and the
  // phone stayed at 50.40%. Now any estimated lead writes, and the
  // phone lands at the written percent -- forward, within the drift
  // of the reader's true place.
  Sim sim;
  sim.localPercent = 5038;  // estimate lag at the imported place
  sim.sync();
  assert(!sim.imported && !sim.wrote);  // idle at the phone's place
  sim.readerReadsTo(5041);              // one chapter, estimate +0.03%
  sim.sync();
  assert(sim.wrote && !sim.imported);
  assert(sim.moon.percentX100 == 5041);
  assert(sim.moon.offset > 3024000u);  // phone landing moved forward
  sim.sync();                          // converged: idle sync stable
  assert(!sim.imported && !sim.wrote);
  assert(sim.moon.percentX100 == 5041);
}

void testPlanSyncDuplicateFiles() {
  using sam::moon_po::planSync;
  using sam::moon_po::SyncDecision;
  // Two .po files match one book; only one is the phone's. Duplicate
  // listed first at 50.99%, phone's file second at 50.40%, reader
  // estimate 51.00%. v3.11 read back the first file's decision
  // (same-place under its epsilon) for both files and wrote neither.
  {
    const int percents[] = {5099, 5040};
    const auto plan = planSync(5100, percents, 2);
    assert(plan.importIndex == -1);
    assert(plan.perFile[0] == SyncDecision::WriteLocal);
    assert(plan.perFile[1] == SyncDecision::WriteLocal);
    // Whichever file the phone reads, it receives 51.00%.
  }
  // Duplicate exactly at the local percent, phone's file behind:
  // duplicate untouched, phone's file still written.
  {
    const int percents[] = {5100, 5040};
    const auto plan = planSync(5100, percents, 2);
    assert(plan.importIndex == -1);
    assert(plan.perFile[0] == SyncDecision::SamePlace);
    assert(plan.perFile[1] == SyncDecision::WriteLocal);
  }
  // Phone ahead in one file, duplicate behind: import the furthest
  // phone position once, write nothing this sync (the local place is
  // about to be replaced; stamping it into the duplicate would be
  // overwritten next sync anyway).
  {
    const int percents[] = {5040, 5200};
    const auto plan = planSync(5100, percents, 2);
    assert(plan.importIndex == 1);
    assert(plan.perFile[0] == SyncDecision::SamePlace);
    assert(plan.perFile[1] == SyncDecision::ImportMoon);
  }
  // Furthest of several ahead files wins the import.
  {
    const int percents[] = {5150, 5200, 5120};
    const auto plan = planSync(5100, percents, 3);
    assert(plan.importIndex == 1);
  }
  // Single file: plan reduces to decideSync.
  {
    const int percents[] = {5040};
    const auto plan = planSync(5041, percents, 1);
    assert(plan.importIndex == -1);
    assert(plan.perFile[0] == SyncDecision::WriteLocal);
  }
  // No files / cap.
  {
    const auto plan = planSync(5100, nullptr, 0);
    assert(plan.importIndex == -1 && plan.fileCount == 0);
    const int percents[] = {1, 2, 3, 4, 5, 6, 7, 8, 9, 10};
    const auto capped = planSync(5100, percents, 10);
    assert(capped.fileCount == sam::moon_po::SyncPlan::kMaxFiles);
  }
}

void testDavUrlForHref() {
  using sam::moon_po::davUrlForHref;
  const std::string base = "https://dav.jianguoyun.com/dav";
  const std::string folder = base + "/Apps/Books/.Moon+/Cache/";
  const std::string fallback = folder + "天地.epub.po";
  // Absolute-path href: origin + href, base path prefix not doubled,
  // server spelling preserved byte-for-byte (%2B for '+', %23 for
  // '#', %20 for space) instead of the decoded name re-encoded with
  // reserved characters left literal.
  assert(davUrlForHref(base, "/dav/Apps/Books/.Moon+/Cache/A%2BB%20%231.epub.po", folder, fallback) ==
         "https://dav.jianguoyun.com/dav/Apps/Books/.Moon+/Cache/A%2BB%20%231.epub.po");
  assert(davUrlForHref(base, "/dav/Apps/Books/.Moon+/Cache/%E5%A4%A9%E5%9C%B0.epub.po", folder, fallback) ==
         "https://dav.jianguoyun.com/dav/Apps/Books/.Moon+/Cache/%E5%A4%A9%E5%9C%B0.epub.po");
  // Absolute-URL href as listed.
  assert(davUrlForHref(base, "https://dav.jianguoyun.com/dav/Apps/Books/.Moon+/Cache/x.epub.po", folder,
                       fallback) == "https://dav.jianguoyun.com/dav/Apps/Books/.Moon+/Cache/x.epub.po");
  // Relative href resolves under the cache folder.
  assert(davUrlForHref(base, "x.epub.po", folder, fallback) == folder + "x.epub.po");
  // Empty href: reconstructed fallback.
  assert(davUrlForHref(base, "", folder, fallback) == fallback);
  // Base without a path, and with a port.
  assert(davUrlForHref("https://example.com", "/Apps/Books/.Moon+/Cache/x.epub.po", folder, fallback) ==
         "https://example.com/Apps/Books/.Moon+/Cache/x.epub.po");
  assert(davUrlForHref("https://example.com:8443/dav", "/dav/Apps/x.epub.po", folder, fallback) ==
         "https://example.com:8443/dav/Apps/x.epub.po");
}

// --- v3.13: reader -> phone still failed on v3.12 ---------------------------
// Phone upload -> reader landed; reader reading -> reader sync -> phone
// sync left the phone at its own last upload, after v3.12 fixed the
// write epsilon (0), per-file plan, href PUT + read-back, and write
// ordering. None of those changed the comparison scale. Moon+'s
// percent is from its rendered layout and typically sits 0.3-3.5
// percent POINTS (30-350 x100) from a text/byte percentage (MoonSync
// docs/how-it-works.md); v3.11/v3.12 assumed 1-2 x100 points of
// drift. With drift lag larger than a reader segment (~3 x100 for
// one chapter of 3000), the raw comparison never reads "local ahead"
// -- it reads "phone ahead" and re-imports the phone's older place.
// The fix calibrates the scales at a verified same place and freezes
// the pair between transfers.

void testCalibratedDecisionWithLayoutDrift() {
  using sam::moon_po::Calibration;
  using sam::moon_po::decideSync;
  using sam::moon_po::decideSyncCalibrated;
  using sam::moon_po::SyncDecision;
  using sam::moon_po::writtenPercentFor;
  // Same physical place: local byte estimate 50.00%, Moon+ layout
  // percent 51.00% (drift +100, well inside MoonSync's 30-350 range).
  const Calibration calib{5000, 5100};
  assert(calib.valid() && calib.driftX100() == 100);
  // Idle at that place: raw comparison would re-import the phone
  // place over the reader (5100 > 5000+2); calibrated: same place.
  assert(decideSync(5000, 5100) == SyncDecision::ImportMoon);
  assert(decideSyncCalibrated(5000, 5100, calib) == SyncDecision::SamePlace);
  // Reader reads one chapter (+3): raw still never writes (5003 <
  // 5100, the v3.12 real-device failure); calibrated writes, and the
  // written percent is in Moon+'s scale, forward of its last upload.
  assert(decideSync(5003, 5100) == SyncDecision::ImportMoon);
  assert(decideSyncCalibrated(5003, 5100, calib) == SyncDecision::WriteLocal);
  assert(writtenPercentFor(5003, calib) == 5103);
  // Phone reads one chapter instead: import still triggers.
  assert(decideSyncCalibrated(5000, 5103, calib) == SyncDecision::ImportMoon);
  // Both read: furthest in one scale wins.
  assert(decideSyncCalibrated(5010, 5103, calib) == SyncDecision::WriteLocal);
  assert(decideSyncCalibrated(5003, 5110, calib) == SyncDecision::ImportMoon);
  // Negative drift (local estimate ahead at the same place) is
  // symmetric: idle does not write a spurious calibration forward.
  const Calibration negative{5100, 5000};
  assert(decideSyncCalibrated(5100, 5000, negative) == SyncDecision::SamePlace);
  assert(decideSyncCalibrated(5103, 5000, negative) == SyncDecision::WriteLocal);
  assert(writtenPercentFor(5103, negative) == 5003);
  assert(decideSyncCalibrated(5100, 5003, negative) == SyncDecision::ImportMoon);
  // Uncalibrated: exactly the v3.12 raw decision.
  const Calibration none{};
  assert(!none.valid() && none.driftX100() == 0);
  assert(decideSyncCalibrated(5041, 5040, none) == SyncDecision::WriteLocal);
  assert(decideSyncCalibrated(5040, 5043, none) == SyncDecision::ImportMoon);
  assert(writtenPercentFor(5041, none) == 5041);
  // Drift sanity clamp (mismatched edition guard).
  assert(Calibration({0, 9000}).driftX100() == sam::moon_po::kMaxDriftX100);
  assert(Calibration({9000, 0}).driftX100() == -sam::moon_po::kMaxDriftX100);
  assert(!Calibration({-1, 5100}).valid());
}

void testCalibratedFlowReaderSegmentWritesForward() {
  // End to end on the real whole-book TXT shape with layout drift:
  // phone at Moon+ 27.87% (real sample offset), local estimate of
  // that place 26.87% (drift +100). Import establishes the pair;
  // reader reads a chapter; write-back must move the phone forward
  // from 27.87% with a consistent offset, byte-shape preserved.
  using sam::moon_po::Calibration;
  Position moon;
  assert(sam::moon_po::parse("1685722166545*0@0#1923202:27.87%", moon));
  const Calibration calib{2687, moon.percentX100};
  const int localAfterChapter = 2687 + 3;
  assert(sam::moon_po::decideSyncCalibrated(localAfterChapter, moon.percentX100, calib) ==
         sam::moon_po::SyncDecision::WriteLocal);
  Position written = moon;  // stamp/sub/decimals/ending preserved
  written.chapter = 0;
  written.percentX100 = sam::moon_po::writtenPercentFor(localAfterChapter, calib);
  written.offset = sam::moon_po::wholeBookWrittenOffset(
      sam::moon_po::totalCharsFromMoon(moon.offset, moon.percentX100), written.percentX100);
  assert(written.percentX100 == 2790);
  assert(written.offset > moon.offset);
  const std::string body = sam::moon_po::serialize(written);
  // Same shape as the real sample: no trailing newline added.
  assert(body == "1685722166545*0@0#" + std::to_string(written.offset) + ":27.90%");
  Position back;
  assert(sam::moon_po::parse(body, back));
  assert(back.stamp == moon.stamp && back.percentX100 == 2790 && back.offset == written.offset);
  // After the verified write the pair refreshes to the new same
  // place; an idle sync then does nothing either way.
  const Calibration refreshed{localAfterChapter, written.percentX100};
  assert(sam::moon_po::decideSyncCalibrated(localAfterChapter, written.percentX100, refreshed) ==
         sam::moon_po::SyncDecision::SamePlace);
  // Phone then reads a chapter from the written place: import.
  assert(sam::moon_po::decideSyncCalibrated(localAfterChapter, written.percentX100 + 3, refreshed) ==
         sam::moon_po::SyncDecision::ImportMoon);
}

void testSubEpsilonSegmentsAccumulateAgainstFrozenPair() {
  // The pair must not refresh on same-place syncs, or each
  // sub-epsilon segment would be absorbed into the drift. Simulated
  // caller rule (SamProgressSync): pair updates only on verified
  // import/write. Reading +1 three times crosses the band on the
  // third sync; likewise for phone segments.
  using sam::moon_po::Calibration;
  using sam::moon_po::decideSyncCalibrated;
  using sam::moon_po::SyncDecision;
  const Calibration calib{5000, 5100};
  int local = 5000;
  for (int i = 0; i < 2; ++i) {
    ++local;
    assert(decideSyncCalibrated(local, 5100, calib) == SyncDecision::SamePlace);
  }
  ++local;
  assert(decideSyncCalibrated(local, 5100, calib) == SyncDecision::WriteLocal);
  int moonPercent = 5100;
  for (int i = 0; i < 2; ++i) {
    ++moonPercent;
    assert(decideSyncCalibrated(5000, moonPercent, calib) == SyncDecision::SamePlace);
  }
  ++moonPercent;
  assert(decideSyncCalibrated(5000, moonPercent, calib) == SyncDecision::ImportMoon);
}

void testPlanSyncCalibratedDuplicateFiles() {
  using sam::moon_po::Calibration;
  using sam::moon_po::planSyncCalibrated;
  using sam::moon_po::SyncDecision;
  const Calibration calib{5000, 5100};  // drift +100
  // Reader one chapter ahead of the calibrated place; duplicate .po
  // at the phone's percent and the phone's file likewise: both write.
  {
    const int percents[] = {5100, 5100};
    const auto plan = planSyncCalibrated(5003, percents, 2, calib);
    assert(plan.importIndex == -1);
    assert(plan.perFile[0] == SyncDecision::WriteLocal);
    assert(plan.perFile[1] == SyncDecision::WriteLocal);
  }
  // Idle reader, phone ahead in one file: import that file once,
  // write nothing (duplicate behind in local scale is suppressed).
  {
    const int percents[] = {5090, 5110};
    const auto plan = planSyncCalibrated(5000, percents, 2, calib);
    assert(plan.importIndex == 1);
    assert(plan.perFile[0] == SyncDecision::SamePlace);
    assert(plan.perFile[1] == SyncDecision::ImportMoon);
  }
}

void testLocalEstimateAtImport() {
  using sam::moon_po::localEstimatePercentX100;
  // Chapter-spine TXT: spine starting at 26.50% of the bytes, reader
  // 10,000 chars into it, ~6.90M total chars, 18 MB book. Estimate
  // is spine-start ratio + in-spine share, independent of Moon+'s
  // layout percent (27.87% at this place in the real sample shape).
  const uint32_t bookBytes = 18000000u;
  const uint32_t spineStart = static_cast<uint32_t>(static_cast<uint64_t>(bookBytes) * 2650 / 10000);
  const int estimate = localEstimatePercentX100(spineStart, 10000u, 6900617u, bookBytes);
  assert(estimate > 2650 && estimate < 2700);
  assert(localEstimatePercentX100(0u, 0u, 6900617u, bookBytes) == 0);
  assert(localEstimatePercentX100(bookBytes, 10000u, 6900617u, bookBytes) == 10000);
  assert(localEstimatePercentX100(spineStart, 10000u, 0u, bookBytes) == 2650);
  assert(localEstimatePercentX100(spineStart, 10000u, 6900617u, 0u) == 0);
}

void testWholeBookTxtShapeFromRealSamples() {
  using sam::moon_po::isWholeBookTxtShape;
  using sam::moon_po::poNameIsTxtBook;
  // Phone-written real sample (2026-12-20): TXT whole-book shape.
  Position phone;
  assert(sam::moon_po::parse("1685722166545*0@0#1923202:27.87%", phone));
  // v3.15 wrote this into that file; the phone discarded it and
  // opened at chapter 1 (SamOS chapter/offset in Moon+ numbering).
  Position bad;
  assert(sam::moon_po::parse("1685722166545*1492@0#698:49.99%", bad));
  assert(bad.chapter == 1492 && bad.offset == 698 && bad.percentX100 == 4999);
  // Shape follows the existing .po name, not the local copy's type:
  // a local EPUB copy of a phone TXT book is still whole-book.
  assert(poNameIsTxtBook("Some Book.txt.po"));
  assert(poNameIsTxtBook("Some Book.MD.PO"));
  assert(!poNameIsTxtBook("Some Book.epub.po"));
  assert(isWholeBookTxtShape("Some Book.txt.po", false, phone));
  assert(isWholeBookTxtShape("Some Book.txt.po", true, phone));
  assert(isWholeBookTxtShape("Some Book.po", true, phone));    // local TXT, no ext in name
  assert(!isWholeBookTxtShape("Some Book.epub.po", false, phone));  // EPUB chapter 0
  assert(!isWholeBookTxtShape("Some Book.epub.po", true, bad));     // .epub.po: chapter model
  // Shape follows the filename, never the content: the .txt.po that
  // v3.15 poisoned with chapter 1492 is still whole-book (v3.16
  // keyed on chapter 0 in the file, misread it as chapter-model,
  // and wrote chapter 1519 / offset 236 / 50.85% on device).
  assert(isWholeBookTxtShape("Some Book.txt.po", true, bad));
  assert(isWholeBookTxtShape("Some Book.txt.po", false, bad));
  assert(isWholeBookTxtShape("Some Book.md.po", false, bad));
  // No book extension in the name: local copy type decides.
  assert(isWholeBookTxtShape("Some Book.po", true, bad));
  assert(!isWholeBookTxtShape("Some Book.po", false, bad));
  // Writing the reader place (49.99%) into the phone shape keeps the
  // trio consistent by construction: chapter 0, whole-book offset
  // scaled from the file's own offset/percent ratio, same percent.
  const uint64_t totalChars = sam::moon_po::totalCharsFromMoon(phone.offset, phone.percentX100);
  assert(totalChars == 6900617u);
  Position written = phone;
  written.chapter = 0;
  written.percentX100 = 4999;
  written.offset = sam::moon_po::wholeBookWrittenOffset(totalChars, written.percentX100);
  assert(written.offset == 3449618u);
  assert(sam::moon_po::serialize(written) == "1685722166545*0@0#3449618:49.99%");
  // Offset/percent ratio preserved (within rounding): Moon+'s own
  // total implied by the written pair matches the original total.
  const uint64_t implied = sam::moon_po::totalCharsFromMoon(written.offset, written.percentX100);
  assert(implied > totalChars - 2000 && implied < totalChars + 2000);

  // Poisoned .po write-back (the v3.17 device case): existing file
  // is bad (1492@0#698:49.99%), reader place 50.85%, local book
  // ~20.7 MB of converted HTML. The written file must be chapter 0
  // whole-book shape with a plausible offset scale -- not chapter
  // 1519, and not an offset scaled from the poisoned 698/49.99%
  // pair (which implies a 1,396-char book).
  const uint32_t bookBytes = 20701851u;  // ~6.90M chars of UTF-8 CJK HTML
  assert(sam::moon_po::totalCharsFromMoon(bad.offset, bad.percentX100) == 1396u);
  const uint64_t recoveredTotal = sam::moon_po::wholeBookTotalChars(bad, bookBytes, 0);
  assert(recoveredTotal == bookBytes / 3);
  Position rewritten = bad;  // stamp/sub/decimals preserved
  rewritten.chapter = 0;
  rewritten.percentX100 = 5085;
  rewritten.offset = sam::moon_po::wholeBookWrittenOffset(recoveredTotal, rewritten.percentX100);
  assert(rewritten.chapter == 0);
  assert(rewritten.offset > 3000000u && rewritten.offset < 4000000u);
  // Trio consistent: offset/percent implies the recovered total.
  const uint64_t rewrittenImplied =
      sam::moon_po::totalCharsFromMoon(rewritten.offset, rewritten.percentX100);
  assert(rewrittenImplied > recoveredTotal - 2000 && rewrittenImplied < recoveredTotal + 2000);
  assert(sam::moon_po::serialize(rewritten).rfind("1685722166545*0@0#", 0) == 0);
  // A healthy pair keeps its own implied total (no estimation).
  assert(sam::moon_po::wholeBookTotalChars(phone, bookBytes, 12345) == totalChars);
  // Local spine estimate beats the bookBytes/3 fallback: spine
  // 49.70%-50.03% of a 20.7 MB book (~68 KB, ~22.8K chars), reader
  // 13,800 chars in at 49.90% -> total near the true 6.90M.
  const uint64_t estimated = sam::moon_po::estimateTotalCharsFromSpine(
      bookBytes, 68316u, 4970, 5003, 4990, 13800u);
  assert(estimated > 6000000u && estimated < 8000000u);
  assert(sam::moon_po::wholeBookTotalChars(bad, bookBytes, estimated) == estimated);
  // Unusable estimate inputs return 0.
  assert(sam::moon_po::estimateTotalCharsFromSpine(bookBytes, 68316u, 4970, 5003, 4970, 4000u) == 0);
  assert(sam::moon_po::estimateTotalCharsFromSpine(bookBytes, 68316u, 4970, 5003, 4990, 0u) == 0);
}

void testWrittenTrioConsistency() {
  using sam::moon_po::writtenTrioConsistent;
  // Chapter range 49.70%-50.03% (chapter 1492 of ~3000).
  assert(writtenTrioConsistent(4970, 5003, 4999, 698));    // inside, with offset
  assert(writtenTrioConsistent(4970, 5003, 4970, 0));      // chapter start trio
  assert(!writtenTrioConsistent(4970, 5003, 4999, 0));     // offset 0 but mid-chapter percent
  assert(!writtenTrioConsistent(7700, 7733, 4999, 698));   // degraded percent below its chapter
  assert(!writtenTrioConsistent(4970, 5003, 7730, 698));   // percent past chapter end
  assert(!writtenTrioConsistent(-1, 5003, 4999, 698));
  assert(!writtenTrioConsistent(5003, 4970, 4999, 698));
}

void testFurthestCandidateClaimsPo() {
  using sam::moon_po::furthestCandidateIndex;
  // Stale duplicate just ahead of the phone listed before the copy
  // being read at chapter 2319: the furthest copy claims the .po,
  // not the first match.
  {
    const int percents[] = {4950, 7730, 1200};
    const char matches[] = {1, 1, 0};
    assert(furthestCandidateIndex(percents, matches, 3) == 1);
  }
  // Tie keeps the earliest; a non-matching furthest book is ignored;
  // no match at all yields -1.
  {
    const int percents[] = {5000, 5000, 9000};
    const char matches[] = {1, 1, 0};
    assert(furthestCandidateIndex(percents, matches, 3) == 0);
    const char none[] = {0, 0, 0};
    assert(furthestCandidateIndex(percents, none, 3) == -1);
    assert(furthestCandidateIndex(percents, matches, 0) == -1);
  }
}

void testExactCounterConventions() {
  using namespace sam::progress_sync::exact_write;
  // BOM, CRLF, trailing spaces, indent spaces: each convention
  // counts a different total, which is what lets a healthy .po
  // identify Moon+'s convention from its implied total.
  // Text: <BOM> A B \r \n C D "  " \n "  " E F " " \n G H
  Counter counter;
  const uint32_t text[] = {0xFEFF, 'A', 'B', '\r', '\n', 'C', 'D', ' ', ' ', '\n',
                           ' ',    ' ', 'E', 'F', ' ',  '\n', 'G', 'H'};
  for (const uint32_t cp : text) counter.feed(cp);
  const Counts total = counter.totalCounts();
  assert(total.v[Raw] == 17);               // BOM excluded, \r and \n both counted
  assert(total.v[NormalizedNewline] == 16); // CRLF counts once
  assert(total.v[NoNewline] == 13);         // no \r/\n, spaces kept
  assert(total.v[Visible] == 10);           // AB + CD + indent/EF + GH; trailing spaces dropped

  // Spine snapshot + visible target: spine starts at "CD..." line,
  // reader place after 3 visible chars in the spine (C, D, and the
  // first indent space of the next line is NOT visible-consumed
  // until... indent spaces are visible, so target 3 = C,D,space).
  Counter scan;
  const uint32_t before[] = {0xFEFF, 'A', 'B', '\r', '\n'};
  for (const uint32_t cp : before) scan.feed(cp);
  scan.markSpineStart(3);
  const uint32_t spine[] = {'C', 'D', ' ', ' ', '\n', ' ', ' ', 'E', 'F', ' ', '\n'};
  for (const uint32_t cp : spine) scan.feed(cp);
  scan.markSpineEnd();
  for (const uint32_t cp : {'G', 'H'}) scan.feed(cp);
  assert(scan.positionFound());
  const Counts pos = scan.positionCounts();
  // Visible: spine start visible (AB=2) + target 3.
  assert(pos.v[Visible] == 5);
  // Raw/normalized/no-newline snapshot before the codepoint that
  // crossed the target (the first indent space): consumed so far
  // A B \r \n C D "  " \n = raw 9, normalized 8, noNewline 6.
  assert(pos.v[Raw] == 9);
  assert(pos.v[NormalizedNewline] == 8);
  assert(pos.v[NoNewline] == 6);
  assert(scan.spineStartCounts().v[Raw] == 4);
  assert(scan.spineEndCounts().v[Visible] == 8);
  assert(scan.totalCounts().v[Visible] == 10);

  // Target 0 is the spine start; a target past the spine's visible
  // text clamps to the spine end instead of extrapolating.
  Counter atStart;
  atStart.feed('A');
  atStart.markSpineStart(0);
  assert(atStart.positionFound() && atStart.positionCounts().v[Raw] == 1);
  Counter pastEnd;
  pastEnd.markSpineStart(100);
  pastEnd.feed('A');
  pastEnd.feed('B');
  pastEnd.markSpineEnd();
  assert(pastEnd.positionFound() && pastEnd.positionCounts().v[Visible] == 2);

  // Page-fraction interpolation between exact spine snapshots.
  Counts start{}, end{};
  start.v[Raw] = 1000;
  end.v[Raw] = 2000;
  assert(interpolateCounts(start, end, 1, 4).v[Raw] == 1250);
  assert(interpolateCounts(start, end, 0, 4).v[Raw] == 1000);
  assert(interpolateCounts(start, end, 9, 4).v[Raw] == 2000);
  assert(interpolateCounts(start, end, 1, 0).v[Raw] == 1000);
}

void testExactWriteKnownChapterPosition() {
  using namespace sam::progress_sync::exact_write;
  // Known chapter position in a book whose conventions differ by
  // newline counts. Healthy .po: offset 1,750,000 at 25.00% implies
  // exactly the NormalizedNewline total (7,000,000), so that is
  // Moon+'s convention and the written offset is the exact
  // normalized count to the reader's place -- not a percent scaled
  // through an estimated total.
  Counts total{}, position{};
  total.v[Raw] = 7100000;
  total.v[NormalizedNewline] = 7000000;
  total.v[Visible] = 6850000;
  total.v[NoNewline] = 6900000;
  position.v[Raw] = 2430000;
  position.v[NormalizedNewline] = 2400000;
  position.v[Visible] = 2340000;
  position.v[NoNewline] = 2360000;
  const uint32_t bookBytes = 14000000;  // GBK-ish: ~2 bytes/char
  const ExactWrite exact = chooseExactWrite(position, total, 1750000u, 2500, bookBytes);
  assert(exact.useExact);
  assert(exact.convention == NormalizedNewline);
  assert(exact.offset == 2400000u);
  assert(exact.totalChars == 7000000u);
  // Percent derived from offset/total, rounded: 34.2857% -> 34.29%.
  assert(exact.percentX100 == 3429);
  // The v3.17 arithmetic on the same place: local byte percent
  // 34.31% + drift 0.02% scaled through the total overshoots the
  // exact offset by 3,100 chars -- 1-2 chapters of ~1,000-2,000.
  const uint32_t oldOffset = sam::moon_po::wholeBookWrittenOffset(7000000u, 3433);
  assert(oldOffset == 2403100u);
  assert(oldOffset > exact.offset + 3000u);

  // Truncated percent calibration: Moon+ wrote 27.87% for a true
  // 27.879% place; the implied total sits slightly high, but the
  // widened interval still identifies the convention.
  Counts realTotal{}, realPosition{};
  realTotal.v[Raw] = 7050000;
  realTotal.v[NormalizedNewline] = 6900617;
  realTotal.v[Visible] = 6750000;
  realTotal.v[NoNewline] = 6800000;
  realPosition.v[NormalizedNewline] = 2359310 - 2000;  // reader place, 2,000 before the v3.17 write
  const ExactWrite real = chooseExactWrite(realPosition, realTotal, 1923202u, 2787, 13801234u);
  assert(real.useExact && real.convention == NormalizedNewline);
  assert(real.offset == 2357310u);
  assert(real.percentX100 == 3416);  // 2357310/6900617 = 34.16%, not the inflated 34.19%
}

void testExactWriteBadPoFallsBack() {
  using namespace sam::progress_sync::exact_write;
  Counts total{}, position{};
  total.v[Raw] = 7100000;
  total.v[NormalizedNewline] = 7000000;
  total.v[Visible] = 6850000;
  total.v[NoNewline] = 6900000;
  position.v[NormalizedNewline] = 2400000;
  const uint32_t bookBytes = 20701851u;
  // Poisoned .po (v3.15 write): 698 at 49.99% implies 1,396 chars.
  // Not calibration evidence: exact write must refuse, leaving the
  // v3.17 percent-scaled recovery (chapter 0, plausible scale)
  // exactly as it was.
  uint64_t implied = 0;
  assert(!healthyImpliedTotal(698u, 4999, bookBytes, implied));
  assert(!chooseExactWrite(position, total, 698u, 4999, bookBytes).useExact);
  // Healthy-looking pair whose implied total matches no scanned
  // convention (different edition on the phone): refuse rather
  // than write an offset in an unknown convention.
  assert(healthyImpliedTotal(1500000u, 2500, bookBytes, implied) && implied == 6000000u);
  assert(!chooseExactWrite(position, total, 1500000u, 2500, bookBytes).useExact);
  // Degenerate pairs never calibrate.
  assert(!healthyImpliedTotal(0u, 2500, bookBytes, implied));
  assert(!healthyImpliedTotal(1750000u, 0, bookBytes, implied));
  assert(!healthyImpliedTotal(1750000u, 2500, 0u, implied));
  // Position past the convention total is inconsistent: refuse.
  Counts badPosition = position;
  badPosition.v[NormalizedNewline] = 8000000;
  assert(!chooseExactWrite(badPosition, total, 1750000u, 2500, 14000000u).useExact);
}

void testBoundaryWriteAnchorsAtSpine() {
  using namespace sam::progress_sync::exact_write;
  // EPUB local copy / scan failure: spine starting at 26.50% of the
  // bytes, reader 10,000 visible chars in (visibleOffset 10000,
  // first spine char at offset 1), healthy total from the .po.
  const ExactWrite boundary = boundaryWrite(6900617u, 4770000u, 18000000u, 10000u);
  assert(boundary.useExact);
  assert(boundary.offset == 1838662u);  // 6900617*4770000/18000000 + 9999
  assert(boundary.percentX100 == 2664);
  // Chapter start and degenerate inputs.
  assert(boundaryWrite(6900617u, 4770000u, 18000000u, 1u).offset == 1828663u);
  assert(!boundaryWrite(0u, 4770000u, 18000000u, 10000u).useExact);
  assert(!boundaryWrite(6900617u, 18000001u, 18000000u, 10000u).useExact);
  assert(!boundaryWrite(6900617u, 4770000u, 0u, 10000u).useExact);

  // Behind-guard: percent a rounding step behind Moon+'s still
  // writes when the healthy offset is ahead; without a healthy
  // pair the percent guard alone decides.
  assert(writtenAcceptable(3416, 3419, 2357310u, 1923202u, true));
  assert(!writtenAcceptable(3416, 3419, 2357310u, 1923202u, false));
  assert(!writtenAcceptable(3416, 3419, 1900000u, 1923202u, true));
  assert(writtenAcceptable(3417, 3419, 1900000u, 1923202u, false));
}

}  // namespace

int main() {
  testParsePublicSample();
  testRoundTripPreservesStamp();
  testWriteBackKeepsIdentityChangesPosition();
  testSerializeRefusesInventedStamp();
  testParseRejectsMalformed();
  testKeyValueVariantIsReadOnly();
  testPercentMathDoesNotOverflow32Bit();
  testHttpDate();
  testPropfindChunkParsing();
  testPercentRangeDistance();
  testDecideSync();
  testFlowPhoneReadsThenReaderSyncs();
  testFlowReaderReadsThenPhoneSyncs();
  testIdleSyncNeverMovesEitherSide();
  testAlternatingReadingConverges();
  testBackwardReadingFurthestWins();
  testReaderSegmentWithEstimateLagWrites();
  testPlanSyncDuplicateFiles();
  testDavUrlForHref();
  testCalibratedDecisionWithLayoutDrift();
  testCalibratedFlowReaderSegmentWritesForward();
  testSubEpsilonSegmentsAccumulateAgainstFrozenPair();
  testPlanSyncCalibratedDuplicateFiles();
  testLocalEstimateAtImport();
  testWholeBookTxtShapeFromRealSamples();
  testWrittenTrioConsistency();
  testFurthestCandidateClaimsPo();
  testExactCounterConventions();
  testExactWriteKnownChapterPosition();
  testExactWriteBadPoFallsBack();
  testBoundaryWriteAnchorsAtSpine();
  std::printf("MoonPoSyncTest: all passed\n");
  return 0;
}
