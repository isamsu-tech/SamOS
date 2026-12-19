#ifdef SAMOS_PRODUCT
#include "SamProgressSync.h"

#include <Arduino.h>
#include <ArduinoJson.h>
#include <Epub.h>
#include <FsHelpers.h>
#include <HalMemory.h>
#include <HalStorage.h>
#include <Logging.h>
#include <MD5Builder.h>
#include <Memory.h>
#include <SecureHttpClient.h>
#include <Xtc.h>
#include <time.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>
#include <vector>

#include "RecentBooksStore.h"
#include "SamWebDavStore.h"
#include "activities/reader/ProgressFile.h"
#include "network/WifiPowerSaveGuard.h"

namespace sam::progress_sync {
namespace {

constexpr char kStatePath[] = "/.crosspoint/samos-sync-state.json";
constexpr size_t kMaxBooks = 64;
constexpr size_t kMaxRemoteBytes = 128 * 1024;
constexpr uint32_t kMinValidUnix = 1704067200;  // 2024-01-01; before this the clock is unset
constexpr int kHttpTimeoutMs = 15000;
// Same TLS heap floor as the KOReader sync client: below this a wolfSSL
// handshake is doomed and would only waste tens of seconds.
constexpr uint32_t kMinFreeForTls = 35000;
constexpr uint32_t kMinBlockForTls = 20000;

struct Entry {
  std::string title;
  std::string file;     // basename only; folders differ per device
  std::string chapter;  // current chapter title, may be empty
  int percentX100 = 0;  // 0..10000
  int spine = -1;
  int spineCount = 0;
  int page = 0;
  int totalPages = 0;
  uint32_t updatedAt = 0;
  std::string localPath;  // local entries only; never serialized
  bool fromRemote = false;
};

uint32_t nowUnix() {
  const time_t now = time(nullptr);
  return now >= static_cast<time_t>(kMinValidUnix) ? static_cast<uint32_t>(now) : 0;
}

std::string trimLower(const std::string& in) {
  std::string out;
  out.reserve(in.size());
  for (const unsigned char c : in) {
    if (c == ' ' || c == '\t' || c == '\r' || c == '\n') continue;
    out.push_back(static_cast<char>(std::tolower(c)));
  }
  return out;
}

// Cross-device identity: title first (the same book may be renamed), file
// name as the fallback when a book carries no title metadata.
std::string keyOf(const Entry& entry) {
  const std::string title = trimLower(entry.title);
  return title.empty() ? trimLower(entry.file) : title;
}

std::string basenameOf(const std::string& path) {
  const size_t slash = path.find_last_of('/');
  return slash == std::string::npos ? path : path.substr(slash + 1);
}

// progress.bin's FAT modification time as Unix seconds (local time), 0 when
// the card carries no usable stamp.
uint32_t fatTimeToUnix(const uint32_t packed) {
  if (packed == 0) return 0;
  const uint16_t date = static_cast<uint16_t>(packed >> 16);
  const uint16_t time = static_cast<uint16_t>(packed & 0xFFFF);
  std::tm local{};
  local.tm_year = ((date >> 9) & 0x7F) + 1980 - 1900;
  local.tm_mon = ((date >> 5) & 0x0F) - 1;
  local.tm_mday = date & 0x1F;
  local.tm_hour = (time >> 11) & 0x1F;
  local.tm_min = (time >> 5) & 0x3F;
  local.tm_sec = (time & 0x1F) * 2;
  if (local.tm_mon < 0 || local.tm_mon > 11 || local.tm_mday < 1 || local.tm_mday > 31 || local.tm_hour > 23 ||
      local.tm_min > 59 || local.tm_sec > 59) {
    return 0;
  }
  const time_t unix = mktime(&local);
  return unix >= static_cast<time_t>(kMinValidUnix) ? static_cast<uint32_t>(unix) : 0;
}

// --- sidecar state -----------------------------------------------------------
// progress.bin has no timestamp, so the last synced snapshot per book lives
// here. A book whose position still matches the snapshot keeps its old
// updatedAt; a moved book takes progress.bin's modification time.

struct State {
  uint32_t lastSyncAt = 0;
  std::vector<Entry> books;  // title/file/percentX100/spine/page/updatedAt only
};

State loadState() {
  State state;
  JsonDocument doc;
  if (!PersistableStoreBase::readDocFromFile(kStatePath, doc)) return state;
  state.lastSyncAt = doc["lastSyncAt"] | 0u;
  for (const JsonObjectConst book : doc["books"].as<JsonArrayConst>()) {
    if (state.books.size() >= kMaxBooks) break;
    Entry entry;
    entry.title = book["title"] | "";
    entry.file = book["file"] | "";
    entry.percentX100 = book["percentX100"] | 0;
    entry.spine = book["spine"] | -1;
    entry.page = book["page"] | 0;
    entry.updatedAt = book["updatedAt"] | 0u;
    state.books.push_back(std::move(entry));
  }
  return state;
}

bool saveState(const State& state) {
  JsonDocument doc;
  doc["lastSyncAt"] = state.lastSyncAt;
  JsonArray books = doc["books"].to<JsonArray>();
  for (const Entry& entry : state.books) {
    JsonObject book = books.add<JsonObject>();
    book["title"] = entry.title;
    book["file"] = entry.file;
    book["percentX100"] = entry.percentX100;
    book["spine"] = entry.spine;
    book["page"] = entry.page;
    book["updatedAt"] = entry.updatedAt;
  }
  return PersistableStoreBase::writeDocToFile(kStatePath, doc);
}

const Entry* findByKey(const std::vector<Entry>& entries, const std::string& key) {
  for (const Entry& entry : entries) {
    if (keyOf(entry) == key) return &entry;
  }
  return nullptr;
}

// Timestamp for a freshly collected local entry.
uint32_t localUpdatedAt(const Entry& entry, const uint32_t progressMtime, const State& state) {
  const Entry* known = findByKey(state.books, keyOf(entry));
  if (known && known->percentX100 == entry.percentX100 && known->spine == entry.spine && known->page == entry.page) {
    return known->updatedAt;  // unmoved since the last sync
  }
  if (progressMtime != 0) return progressMtime;
  if (known) return std::max(known->updatedAt, nowUnix());
  return 0;  // first sight, no stamp: oldest, so a remote entry wins
}

// --- local collection --------------------------------------------------------

bool readProgressBin(const std::string& cachePath, uint8_t* data, const size_t capacity, size_t& size,
                     uint32_t& mtime) {
  HalFile file;
  if (!Storage.openFileForRead("SYNC", cachePath + "/progress.bin", file)) return false;
  mtime = fatTimeToUnix(file.modificationTime());
  const int read = file.read(data, capacity);
  if (read <= 0) return false;
  size = static_cast<size_t>(read);
  return true;
}

std::vector<Entry> collectLocal(const State& state) {
  std::vector<Entry> entries;
  for (const RecentBook& book : RECENT_BOOKS.getBooks()) {
    if (entries.size() >= kMaxBooks) break;
    if (book.path.empty() || !Storage.exists(book.path.c_str())) continue;
    Entry entry;
    entry.title = book.title;
    entry.file = basenameOf(book.path);
    entry.localPath = book.path;
    uint8_t data[10]{};
    size_t size = 0;
    uint32_t mtime = 0;

    if (FsHelpers::hasReflowableBookExtension(book.path)) {
      // Metadata only, never build caches for a sync (BookProgress pattern).
      auto epub = makeUniqueNoThrow<Epub>(book.path, "/.crosspoint");
      if (!epub || !epub->load(false, true)) continue;
      if (!readProgressBin(epub->getCachePath(), data, sizeof(data), size, mtime)) continue;
      if (size != 4 && size != 6 && size != 10) continue;
      entry.spine = data[0] | (data[1] << 8);
      entry.page = data[2] | (data[3] << 8);
      entry.totalPages = size >= 6 ? data[4] | (data[5] << 8) : 0;
      entry.spineCount = epub->getSpineItemsCount();
      if (entry.title.empty()) entry.title = epub->getTitle();
      if (entry.spineCount > 0 && entry.spine >= entry.spineCount) {
        entry.percentX100 = 10000;  // finished marker
      } else if (entry.spineCount > 0 && epub->getBookSize() > 0) {
        const float fraction =
            entry.totalPages > 0 && entry.page != 0xFFFF
                ? std::clamp(static_cast<float>(entry.page) / entry.totalPages, 0.0f, 1.0f)
                : 0.0f;
        entry.percentX100 =
            std::clamp(static_cast<int>(epub->calculateProgress(entry.spine, fraction) * 10000.0f + 0.5f), 0, 10000);
        const int tocIndex = epub->getTocIndexForSpineIndex(entry.spine);
        if (tocIndex >= 0 && tocIndex < epub->getTocItemsCount()) entry.chapter = epub->getTocItem(tocIndex).title;
      } else {
        continue;
      }
    } else if (FsHelpers::hasXtcExtension(book.path)) {
      auto xtc = makeUniqueNoThrow<Xtc>(book.path, "/.crosspoint");
      if (!xtc || !xtc->load() || xtc->getPageCount() == 0) continue;
      if (!readProgressBin(xtc->getCachePath(), data, 4, size, mtime) || size != 4) continue;
      const uint32_t page = data[0] | (data[1] << 8) | (data[2] << 16) | (static_cast<uint32_t>(data[3]) << 24);
      entry.page = static_cast<int>(std::min<uint32_t>(page, xtc->getPageCount()));
      entry.totalPages = static_cast<int>(xtc->getPageCount());
      entry.percentX100 = std::clamp(static_cast<int>(xtc->calculateProgress(page)) * 100, 0, 10000);
    } else {
      continue;
    }
    entry.updatedAt = localUpdatedAt(entry, mtime, state);
    entries.push_back(std::move(entry));
  }
  return entries;
}

// --- applying a remote winner ------------------------------------------------

// On success `applied` describes the position exactly as collectLocal()
// will read it back next sync (chapter-start percent, written page), so the
// state snapshot matches and the book keeps the remote timestamp instead of
// looking locally-moved and winning the next merge with a degraded page.
bool applyRemote(const Entry& remote, const Entry& local, Entry& applied) {
  applied = remote;
  if (FsHelpers::hasXtcExtension(local.localPath)) {
    auto xtc = makeUniqueNoThrow<Xtc>(local.localPath, "/.crosspoint");
    if (!xtc || !xtc->load() || xtc->getPageCount() == 0) return false;
    const uint32_t page =
        std::min<uint32_t>(static_cast<uint32_t>(remote.percentX100) * xtc->getPageCount() / 10000,
                           xtc->getPageCount() - 1);
    const uint8_t data[4] = {static_cast<uint8_t>(page), static_cast<uint8_t>(page >> 8),
                             static_cast<uint8_t>(page >> 16), static_cast<uint8_t>(page >> 24)};
    if (!ProgressFile::writeAtomic(xtc->getCachePath(), data, sizeof(data))) return false;
    applied.spine = -1;
    applied.page = static_cast<int>(page);
    applied.percentX100 = std::clamp(static_cast<int>(xtc->calculateProgress(page)) * 100, 0, 10000);
    return true;
  }

  auto epub = makeUniqueNoThrow<Epub>(local.localPath, "/.crosspoint");
  if (!epub || !epub->load(false, true)) return false;
  const int spineCount = epub->getSpineItemsCount();
  if (spineCount <= 0) return false;

  int spine = -1;
  int page = 0;
  if (remote.percentX100 >= 10000) {
    spine = spineCount;  // finished marker (BookProgress reads this as 100%)
  } else if (remote.spine >= 0 && remote.spineCount == spineCount && remote.spine < spineCount) {
    // Same spine layout: same chapter, and the same page when both devices
    // paginated this chapter identically (scaled, clamped, otherwise).
    spine = remote.spine;
    if (local.spine == spine && remote.totalPages > 0 && local.totalPages > 0) {
      page = std::clamp(remote.page * local.totalPages / remote.totalPages, 0, local.totalPages - 1);
    }
  } else if (!remote.chapter.empty()) {
    const std::string wanted = trimLower(remote.chapter);
    for (int i = 0; i < epub->getTocItemsCount(); ++i) {
      const auto toc = epub->getTocItem(i);
      if (toc.spineIndex >= 0 && toc.spineIndex < spineCount && trimLower(toc.title) == wanted) {
        spine = toc.spineIndex;
        break;
      }
    }
  }
  if (spine < 0) {
    // Percentage fallback: the spine item holding that share of the book.
    const size_t bookSize = epub->getBookSize();
    if (bookSize == 0) return false;
    const size_t target = static_cast<size_t>(remote.percentX100) * bookSize / 10000;
    spine = spineCount - 1;
    for (int i = 0; i < spineCount; ++i) {
      if (epub->getCumulativeSpineItemSize(i) > target) {
        spine = i;
        break;
      }
    }
  }
  // totalPages 0: the reader rebuilds pagination for the chapter on open
  // (the KOReader sync apply does the same).
  const uint8_t data[6] = {static_cast<uint8_t>(spine & 0xFF), static_cast<uint8_t>((spine >> 8) & 0xFF),
                           static_cast<uint8_t>(page & 0xFF),  static_cast<uint8_t>((page >> 8) & 0xFF),
                           0,                                   0};
  if (!ProgressFile::writeAtomic(epub->getCachePath(), data, sizeof(data))) return false;
  applied.spine = spine;
  applied.page = page;
  applied.percentX100 =
      spine >= spineCount
          ? 10000
          : std::clamp(static_cast<int>(epub->calculateProgress(spine, 0.0f) * 10000.0f + 0.5f), 0, 10000);
  return true;
}

// --- WebDAV transport ----------------------------------------------------------

struct HttpResult {
  int status = -1;  // <0: transport failure
  std::string body;
  std::string wwwAuthenticate;
};

std::string md5Hex(const std::string& in) {
  MD5Builder md5;
  md5.begin();
  md5.add(in.c_str());
  md5.calculate();
  return md5.toString().c_str();
}

// Percent-encode spaces and non-ASCII bytes in the URL the user typed (a
// folder named in Chinese is plausible); leave structure and %XX intact.
std::string encodeUrl(const std::string& url) {
  std::string out;
  out.reserve(url.size());
  char hex[4];
  for (const unsigned char c : url) {
    if (c <= 0x20 || c >= 0x7F) {
      snprintf(hex, sizeof(hex), "%%%02X", c);
      out += hex;
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  return out;
}

std::string urlPath(const std::string& url) {
  const size_t scheme = url.find("://");
  const size_t slash = scheme == std::string::npos ? std::string::npos : url.find('/', scheme + 3);
  return slash == std::string::npos ? "/" : url.substr(slash);
}

std::string challengeParam(const std::string& challenge, const char* name) {
  const std::string needle = std::string(name) + "=";
  size_t pos = challenge.find(needle);
  if (pos == std::string::npos) return {};
  pos += needle.size();
  if (pos < challenge.size() && challenge[pos] == '"') {
    const size_t end = challenge.find('"', pos + 1);
    return end == std::string::npos ? std::string{} : challenge.substr(pos + 1, end - pos - 1);
  }
  const size_t end = challenge.find_first_of(", ", pos);
  return challenge.substr(pos, end == std::string::npos ? std::string::npos : end - pos);
}

// Digest (RFC 7616, MD5) for servers that refuse Basic -- some NAS and
// Apache mod_dav setups. Returns "" when the challenge is not usable.
std::string digestAuthorization(const std::string& challenge, const char* method, const std::string& url) {
  if (challenge.find("Digest") == std::string::npos) return {};
  const std::string algorithm = challengeParam(challenge, "algorithm");
  if (!algorithm.empty() && algorithm != "MD5") return {};  // MD5-sess / SHA-256 unsupported
  const std::string realm = challengeParam(challenge, "realm");
  const std::string nonce = challengeParam(challenge, "nonce");
  const std::string opaque = challengeParam(challenge, "opaque");
  const std::string qop = challengeParam(challenge, "qop");
  if (nonce.empty()) return {};
  const bool useQop = qop.find("auth") != std::string::npos;
  if (!qop.empty() && !useQop) return {};

  const std::string& user = SAM_WEBDAV_STORE.getUsername();
  const std::string uri = urlPath(url);
  const std::string ha1 = md5Hex(user + ":" + realm + ":" + SAM_WEBDAV_STORE.getPassword());
  const std::string ha2 = md5Hex(std::string(method) + ":" + uri);
  char cnonceSeed[32];
  snprintf(cnonceSeed, sizeof(cnonceSeed), "%lu-%08lx", static_cast<unsigned long>(millis()),
           static_cast<unsigned long>(ESP.getEfuseMac() & 0xFFFFFFFF));
  const std::string cnonce = md5Hex(cnonceSeed).substr(0, 16);
  const std::string response = useQop ? md5Hex(ha1 + ":" + nonce + ":00000001:" + cnonce + ":auth:" + ha2)
                                      : md5Hex(ha1 + ":" + nonce + ":" + ha2);

  std::string header = "Digest username=\"" + user + "\", realm=\"" + realm + "\", nonce=\"" + nonce +
                       "\", uri=\"" + uri + "\", response=\"" + response + "\"";
  if (useQop) header += ", qop=auth, nc=00000001, cnonce=\"" + cnonce + "\"";
  if (!opaque.empty()) header += ", opaque=\"" + opaque + "\"";
  return header;
}

HttpResult requestOnce(const char* method, const std::string& url, const std::string& body,
                       const std::string& authorization) {
  HttpResult result;
  freeink::SecureHttpClient http;
  http.setInsecure();  // same TLS posture as the other sync/download clients
  http.setTimeout(kHttpTimeoutMs);
  http.setUserAgent("SamOS");
  if (!http.begin(url)) return result;
  http.addHeader("Accept", "application/json");
  if (!authorization.empty()) {
    http.addHeader("Authorization", authorization);
  } else {
    http.setBasicAuth(SAM_WEBDAV_STORE.getUsername(), SAM_WEBDAV_STORE.getPassword());
  }
  if (!body.empty()) http.addHeader("Content-Type", "application/json");
  if (std::strcmp(method, "GET") == 0) http.setFollowRedirects(3);

  bool tooLarge = false;
  result.status = http.sendRequest(
      method, reinterpret_cast<const uint8_t*>(body.data()), body.size(),
      [&result, &tooLarge](const uint8_t* data, const size_t len) {
        if (result.body.size() + len > kMaxRemoteBytes) {
          tooLarge = true;
          return false;
        }
        result.body.append(reinterpret_cast<const char*>(data), len);
        return true;
      },
      nullptr);
  result.wwwAuthenticate = http.getHeader("www-authenticate");
  http.end();
  if (tooLarge) result.status = -2;
  LOG_DBG("SYNC", "WebDAV %s %s -> %d", method, url.c_str(), result.status);
  return result;
}

HttpResult request(const char* method, const std::string& rawUrl, const std::string& body = {}) {
  const std::string url = encodeUrl(rawUrl);
  HttpResult result = requestOnce(method, url, body, "");
  if (result.status == 401 && !result.wwwAuthenticate.empty()) {
    const std::string authorization = digestAuthorization(result.wwwAuthenticate, method, url);
    if (!authorization.empty()) result = requestOnce(method, url, body, authorization);
  }
  return result;
}

bool heapTooLowForTls(const std::string& url) {
  if (url.rfind("https://", 0) != 0) return false;
  const auto heap = HalMemory::getDefaultHeap();
  return heap.freeBytes < kMinFreeForTls || heap.largestBlockBytes < kMinBlockForTls;
}

// --- remote file ---------------------------------------------------------------

bool parseRemote(const std::string& body, std::vector<Entry>& entries) {
  JsonDocument doc;
  if (deserializeJson(doc, body)) return false;
  const JsonArrayConst books = doc["books"].as<JsonArrayConst>();
  if (books.isNull()) return false;
  for (const JsonObjectConst book : books) {
    if (entries.size() >= kMaxBooks) break;
    Entry entry;
    entry.title = book["title"] | "";
    entry.file = book["file"] | "";
    entry.chapter = book["chapter"] | "";
    entry.percentX100 = std::clamp(static_cast<int>((book["percent"] | 0.0f) * 100.0f + 0.5f), 0, 10000);
    entry.spine = book["spine"] | -1;
    entry.spineCount = book["spineCount"] | 0;
    entry.page = std::max(0, book["page"] | 0);
    entry.totalPages = std::max(0, book["totalPages"] | 0);
    entry.updatedAt = book["updatedAt"] | 0u;
    entry.fromRemote = true;
    if (!entry.title.empty() || !entry.file.empty()) entries.push_back(std::move(entry));
  }
  return true;
}

std::string serializeMerged(const std::vector<Entry>& entries) {
  JsonDocument doc;
  doc["app"] = "SamOS";
  doc["version"] = 1;
  doc["updatedAt"] = nowUnix();
  JsonArray books = doc["books"].to<JsonArray>();
  for (const Entry& entry : entries) {
    JsonObject book = books.add<JsonObject>();
    book["title"] = entry.title;
    book["file"] = entry.file;
    book["chapter"] = entry.chapter;
    book["percent"] = entry.percentX100 / 100.0f;
    book["spine"] = entry.spine;
    book["spineCount"] = entry.spineCount;
    book["page"] = entry.page;
    book["totalPages"] = entry.totalPages;
    book["updatedAt"] = entry.updatedAt;
  }
  std::string body;
  serializeJson(doc, body);
  return body;
}

uint32_t cachedLastSyncAt = 0;
bool lastSyncLoaded = false;

}  // namespace

uint32_t lastSyncAt() {
  if (!lastSyncLoaded) {
    cachedLastSyncAt = loadState().lastSyncAt;
    lastSyncLoaded = true;
  }
  return cachedLastSyncAt;
}

Result syncNow() {
  Result result;
  SAM_WEBDAV_STORE.ensureLoaded();
  if (!SAM_WEBDAV_STORE.isConfigured()) {
    result.error = Error::NotConfigured;
    return result;
  }
  const std::string fileUrl = SAM_WEBDAV_STORE.progressFileUrl();
  if (heapTooLowForTls(fileUrl)) {
    result.error = Error::LowMemory;
    return result;
  }
  WifiPowerSaveGuard psGuard;

  // 1. Fetch the remote file. 404 is the first sync, not an error.
  std::vector<Entry> remote;
  const HttpResult get = request("GET", fileUrl);
  result.httpCode = get.status;
  if (get.status == 401 || get.status == 403) {
    result.error = Error::Auth;
    return result;
  }
  if (get.status == -2) {
    result.error = Error::BadData;
    return result;
  }
  if (get.status < 0) {
    result.error = Error::Network;
    return result;
  }
  if (get.status == 200) {
    if (!parseRemote(get.body, remote)) {
      result.error = Error::BadData;
      return result;
    }
  } else if (get.status != 404) {
    result.error = Error::Http;
    return result;
  }

  // 2. Merge: newer updatedAt wins, ties keep the local copy.
  const State state = loadState();
  const std::vector<Entry> local = collectLocal(state);
  std::vector<Entry> merged = local;
  for (const Entry& remoteEntry : remote) {
    const std::string key = keyOf(remoteEntry);
    Entry* match = nullptr;
    for (Entry& candidate : merged) {
      if (keyOf(candidate) == key) {
        match = &candidate;
        break;
      }
    }
    if (!match) {
      if (merged.size() < kMaxBooks) merged.push_back(remoteEntry);
    } else if (remoteEntry.updatedAt > match->updatedAt) {
      const std::string localPath = match->localPath;
      *match = remoteEntry;
      match->localPath = localPath;  // keep where this device holds the book
    }
  }

  // 3. Apply remote winners to the local books.
  std::vector<Entry> appliedStates;
  for (const Entry& entry : merged) {
    if (!entry.fromRemote || entry.localPath.empty()) continue;
    const Entry* localEntry = findByKey(local, keyOf(entry));
    if (!localEntry) continue;
    if (localEntry->percentX100 == entry.percentX100 && localEntry->spine == entry.spine &&
        localEntry->page == entry.page) {
      continue;  // already there
    }
    Entry applied;
    if (applyRemote(entry, *localEntry, applied)) {
      ++result.appliedBooks;
      appliedStates.push_back(std::move(applied));
    } else {
      LOG_ERR("SYNC", "Could not apply remote progress for %s", entry.file.c_str());
    }
  }

  // 4. Upload the merged file, creating samos/ when the server says the
  // parent collection is missing (404/409 on PUT).
  const std::string body = serializeMerged(merged);
  HttpResult put = request("PUT", fileUrl, body);
  if (put.status == 404 || put.status == 409) {
    const HttpResult mkcol = request("MKCOL", SAM_WEBDAV_STORE.progressFolderUrl() + "/");
    LOG_DBG("SYNC", "MKCOL samos/ -> %d", mkcol.status);
    if (mkcol.status == 201 || mkcol.status == 405 || mkcol.status == 301) {
      put = request("PUT", fileUrl, body);
    } else {
      put = mkcol;
    }
  }
  result.httpCode = put.status;
  if (put.status == 401 || put.status == 403) {
    result.error = Error::Auth;
    return result;
  }
  if (put.status < 0) {
    result.error = Error::Network;
    return result;
  }
  if (put.status < 200 || put.status >= 300) {
    result.error = Error::Http;
    return result;
  }
  result.uploadedBooks = static_cast<uint16_t>(merged.size());

  // 5. Remember the synced snapshot so unmoved books keep their timestamps.
  State next;
  next.lastSyncAt = nowUnix();
  next.books = merged;
  for (Entry& book : next.books) {
    if (const Entry* applied = findByKey(appliedStates, keyOf(book))) {
      book.percentX100 = applied->percentX100;
      book.spine = applied->spine;
      book.page = applied->page;
    }
  }
  if (!saveState(next)) LOG_ERR("SYNC", "Could not save sync state");
  cachedLastSyncAt = next.lastSyncAt;
  lastSyncLoaded = true;
  return result;
}

}  // namespace sam::progress_sync
#endif  // SAMOS_PRODUCT
