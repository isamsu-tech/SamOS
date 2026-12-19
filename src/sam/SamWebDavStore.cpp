#ifdef SAMOS_PRODUCT
#include "SamWebDavStore.h"

#include <Logging.h>
#include <ObfuscationUtils.h>

namespace {
// Fixed location of the progress file under the user's WebDAV base.
constexpr char kProgressFolder[] = "/samos";
constexpr char kProgressFile[] = "/samos/progress.json";

std::string trim(const std::string& in) {
  const size_t first = in.find_first_not_of(" \t\r\n");
  if (first == std::string::npos) return {};
  const size_t last = in.find_last_not_of(" \t\r\n");
  return in.substr(first, last - first + 1);
}
}  // namespace

void SamWebDavStore::ensureLoaded() {
  if (loaded.exchange(true)) return;
  loadFromFile();  // false on first boot (no file) is expected
}

void SamWebDavStore::toJson(JsonDocument& doc) const {
  doc["serverUrl"] = serverUrl;
  doc["username"] = username;
  doc["password_obf"] = obfuscation::obfuscateToBase64(password);
}

bool SamWebDavStore::fromJson(JsonVariantConst doc) {
  serverUrl = trim(doc["serverUrl"] | "");
  username = trim(doc["username"] | "");
  bool needsResave = false;
  password = extractPassword(doc, needsResave);
  if (needsResave) requestResave();
  return true;
}

void SamWebDavStore::setServerUrl(const std::string& url) { serverUrl = trim(url); }

void SamWebDavStore::setCredentials(const std::string& user, const std::string& pass) {
  username = trim(user);
  password = pass;  // passwords may legitimately contain spaces
}

std::string SamWebDavStore::baseUrl() const {
  std::string url = trim(serverUrl);
  if (url.empty()) return {};
  if (url.find("://") == std::string::npos) url = "https://" + url;
  while (url.size() > 8 && url.back() == '/') url.pop_back();
  return url;
}

std::string SamWebDavStore::progressFileUrl() const {
  const std::string base = baseUrl();
  return base.empty() ? base : base + kProgressFile;
}

std::string SamWebDavStore::progressFolderUrl() const {
  const std::string base = baseUrl();
  return base.empty() ? base : base + kProgressFolder;
}
#endif  // SAMOS_PRODUCT
