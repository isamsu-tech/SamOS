#pragma once
#ifdef SAMOS_PRODUCT
// SamOS cross-device reading-progress sync over WebDAV (manual, from
// Settings -> Network & Sync -> WebDAV progress sync).
//
// The server holds one small JSON file at <base>/samos/progress.json:
//   {"app":"SamOS","version":1,"updatedAt":<unix>,
//    "books":[{"title":"...","file":"book.epub","chapter":"...",
//              "percent":42.5,"spine":12,"spineCount":80,"page":3,
//              "totalPages":20,"updatedAt":<unix>}, ...]}
// Books match across devices by title (falling back to file name), so the
// same book in a different folder still syncs. Conflicts resolve to the
// newer updatedAt; applying a remote entry lands on the same chapter (and,
// when both devices paginate the same spine, the same page) -- page numbers
// may differ when font settings differ. Full format: docs/file-formats.md.
//
// Scope: the recent-books list (the books actually being read). Local
// timestamps come from a sidecar state file (/.crosspoint/
// samos-sync-state.json) plus progress.bin's modification time, because
// progress.bin itself carries no timestamp.
#include <cstdint>
#include <string>

namespace sam::progress_sync {

enum class Error : uint8_t {
  Ok,
  NotConfigured,  // server / username / password missing
  Network,        // transport failure or timeout
  Auth,           // 401/403 after Basic and Digest attempts
  Http,           // any other HTTP status (see httpCode)
  BadData,        // remote file is not a SamOS progress file
  LowMemory,      // heap too low to risk a TLS handshake
};

struct Result {
  Error error = Error::Ok;
  int httpCode = 0;
  uint16_t uploadedBooks = 0;  // entries in the merged file sent to the server
  uint16_t appliedBooks = 0;   // local books moved to the remote position
};

// One full sync: GET the remote file (404 = first sync), merge with local
// progress (newer wins), apply remote winners locally, PUT the merged file
// back (creating the samos/ folder when needed). Blocking network + SD work;
// call it the way KOReaderAuthActivity calls its client, with a "syncing"
// screen already requested. Never throws and always returns -- failures are
// reported in Result, nothing here can wedge the UI.
Result syncNow();

// Unix time of the last successful sync, 0 when never (settings page row).
uint32_t lastSyncAt();

}  // namespace sam::progress_sync
#endif  // SAMOS_PRODUCT
