#pragma once
#ifdef SAMOS_PRODUCT
// SamOS WebDAV progress-sync account: server base URL + username + password,
// persisted on SD at /.crosspoint/samos-webdav.json. The password is
// XOR-obfuscated with the device MAC and base64-encoded, exactly like the
// KOReader / Wi-Fi credential stores (casual-reading protection, tied to
// this chip -- not encryption).
//
// The progress file always lives at <base>/samos/progress.json on the
// server; see sam/SamProgressSync.h and docs/file-formats.md.
#include <ArduinoJson.h>
#include <PersistableStore.h>

#include <atomic>
#include <string>

class SamWebDavStore : public PersistableStore<SamWebDavStore> {
 private:
  std::string serverUrl;
  std::string username;
  std::string password;
  // Boot is a chip reset and main.cpp does not load this store; the settings
  // page calls ensureLoaded() before first use (WifiCredentialStore pattern).
  std::atomic<bool> loaded{false};

  SamWebDavStore() = default;
  ~SamWebDavStore() = default;
  friend class PersistableStore<SamWebDavStore>;

 public:
  static const char* getFilePath() { return "/.crosspoint/samos-webdav.json"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  // Load the file once per boot; a missing file counts as loaded.
  void ensureLoaded();

  void setServerUrl(const std::string& url);
  void setCredentials(const std::string& user, const std::string& pass);
  const std::string& getServerUrl() const { return serverUrl; }
  const std::string& getUsername() const { return username; }
  const std::string& getPassword() const { return password; }
  bool isConfigured() const { return !serverUrl.empty() && !username.empty() && !password.empty(); }

  // Normalized base URL: https:// added when no scheme was typed (the
  // password travels with every request), trailing slashes stripped.
  // Empty when no server is set.
  std::string baseUrl() const;
  // Full URL of the progress file / its folder on the server.
  std::string progressFileUrl() const;
  std::string progressFolderUrl() const;
};

#define SAM_WEBDAV_STORE SamWebDavStore::getInstance()
#endif  // SAMOS_PRODUCT
