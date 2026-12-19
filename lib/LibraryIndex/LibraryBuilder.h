#pragma once

// Builds the CLX1 index by walking the SD card once.
//
// The walk derives filename fallbacks and can read title and author metadata from
// EPUBs. Fresh metadata is reused from the previous index.
//
// Shape of the build, and why:
//
//   * ONE walk. Records go straight into a staging file in discovery order, so
//     nothing proportional to the library stays resident. Phase-local sort arrays
//     are fallible and released before the next large allocation.
//   * Duplicate directory entries are dropped. A damaged FAT can hand the same
//     file out twice — measured on a real card: 6 of 75 entries were duplicate
//     dirents resolving to one inode — and without this the shelf shows phantom
//     books that cannot be opened.
//   * Unreadable entries are skipped, never fatal. The same card had 7 entries
//     whose names enumerate but whose contents cannot be opened.
//   * Install is write-then-rename, so an interrupted build leaves the previous
//     index untouched rather than a half-written one.

#include <cstdint>
#include <string>

#include "LibraryFormat.h"

namespace library {

// SamOS: the shelf lists ONLY the SD card's /books folder (FAT names are
// case-insensitive, so "Books" matches too), recursively into subfolders up
// to LIBRARY_MAX_DEPTH levels below it. Books elsewhere on the card stay
// reachable from the file browser but never enter the library index. Every
// build/refresh caller passes this root; a missing /books folder (with the
// card itself readable) builds a valid empty index so the shelf can show
// its "create books" empty state instead of stale rows.
inline constexpr const char* LIBRARY_BOOKS_ROOT = "/books";

// Directory levels below the scan root that are walked. The measured corpus is
// two deep (genre/author/book); the cap exists because a corrupted FAT can
// contain a directory that contains itself — also measured on the same card —
// and an uncapped walk would never return.
inline constexpr int LIBRARY_MAX_DEPTH = 5;

// Duplicate identities remembered while one directory is enumerated. The
// fixed, fallible allocation is 8 KiB at this cap; unlike std::vector it cannot
// grow into abort() when a damaged or unusually flat directory is scanned.
inline constexpr uint16_t LIBRARY_MAX_DEDUP_KEYS = 1024;

struct BuildStats {
  uint16_t books = 0;
  uint16_t folders = 0;
  uint16_t duplicatesDropped = 0;
  uint16_t unreadableSkipped = 0;
  uint16_t dataFilesSkipped = 0;  // Reader TXT records (progress, readTime, ...), not books.
  uint32_t walkMs = 0;
  // Reconciliation against the previous index. Their sum over a rebuild with no
  // card changes should be: unchanged == books, everything else zero.
  uint16_t unchanged = 0;  // same full path: keeps its place in "Recently added"
  uint16_t added = 0;      // matched nothing, not even by size
  uint16_t renamed = 0;    // matched a leftover entry by size alone
  uint16_t removed = 0;    // previous entry no book claimed
  uint16_t enriched = 0;   // took its title or author from the book rather than the filename
  uint16_t parsed = 0;     // EPUB metadata reads performed by this build
  uint16_t metadataReused = 0;
  bool indexReplaced = false;
  bool ranksDegraded = false;
  bool dedupDegraded = false;
};

// Walk `rootPath`, write `/.crosspoint/library.idx`, and report what happened.
// The previous index, including its monotonic "recently added" counter, is read
// internally so callers cannot accidentally split one rebuild state across two
// file opens.
// `readMetadata` makes the walk prefer the title and author held inside each
// book over its filename. It reads an existing cache when available; otherwise
// it stops the normal EPUB parser at the end of <metadata>, before the manifest,
// without building the reader's spine, TOC, CSS, or section caches.
bool buildLibraryIndex(const char* rootPath, BuildStats& stats, bool readMetadata = false);

// Live index path, shared by the builder and activity.
const char* libraryIndexPath();

// A successful book transfer marks the retained index stale. The next Library
// entry refreshes it through the incremental path below.
bool markLibraryIndexDirty();
bool isLibraryIndexDirty();

// Bumped on every markLibraryIndexDirty() this boot. In-memory caches that
// mirror card contents (the file browser's directory listings) snapshot it
// and drop themselves when it moves, so an upload/rename/delete anywhere
// cannot leave them serving a stale listing. Starts at 0 each boot, when
// those caches are empty anyway.
uint32_t libraryIndexDirtyGeneration();

// Incremental refresh (SamOS v1.2): the cache-first entry point. When a valid
// index with a fingerprint exists and the metadata mode matches, this first
// runs a read-only verify walk — same inclusion rules as the build walk, but
// no staging writes, no metadata parsing, no sort, no index rewrite — and
// compares (book count, fingerprint of path+size+mtime per book). Equal:
// `changed` is false, the dirty marker is cleared, and the existing index
// file is untouched (zero SD writes). Different (added/removed/renamed/
// replaced book, or a pre-fingerprint index): falls through to
// buildLibraryIndex(), whose reconciliation reuses stored metadata for every
// unchanged book and parses only new/changed EPUBs. `onRebuildStart` (may be
// null) fires only when the expensive rebuild actually begins, so callers can
// show a popup then and not during the cheap verify. Returns false only when
// a needed rebuild failed; the previous index is kept in that case.
bool refreshLibraryIndex(const char* rootPath, BuildStats& stats, bool readMetadata, bool& changed,
                         void (*onRebuildStart)(void*) = nullptr, void* onRebuildCtx = nullptr);

// Whether a deferred refresh is worth running now: the index is marked dirty,
// or no verify has run yet this boot (catches books copied on a computer —
// the card swap / USB-drive path reboots, so once per boot sees them), or the
// last verify is over ten minutes old. Callers show the cached index first
// and run refreshLibraryIndex() after the first paint; the verify walk needs
// the card to itself, so it stays on the loop task under the render lock
// rather than racing the render task's font reads on a background thread.
bool libraryIndexVerifyDue();

}  // namespace library
