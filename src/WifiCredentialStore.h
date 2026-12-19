#pragma once
#include <ArduinoJson.h>
#include <PersistableStore.h>

#include <atomic>
#include <optional>
#include <string>
#include <vector>

struct WifiCredential {
  std::string ssid;
  std::string password;  // Plaintext in memory; obfuscated with hardware key on disk
};

struct WifiCredentialSummary {
  std::string ssid;
  bool hasPassword = false;
  bool isLastConnected = false;
};

/**
 * Singleton class for storing WiFi credentials on the SD card.
 * Passwords are XOR-obfuscated with the device's unique hardware MAC address
 * and base64-encoded before writing to JSON (not cryptographically secure,
 * but prevents casual reading and ties credentials to the specific device).
 */
class WifiCredentialStore : public PersistableStore<WifiCredentialStore> {
 private:
  std::vector<WifiCredential> credentials;
  std::string lastConnectedSsid;
  // Protects the in-memory strings independently of PersistableStore's file
  // serialization mutex. Readers only hold this briefly and never wait on SD
  // I/O; saveToFile() snapshots under this mutex from toJson().
  mutable std::mutex credentialMutex;
  // True once the on-disk file has been read (or an in-memory mutation has
  // made this copy authoritative). Boot/wake is a chip reset, so without an
  // explicit load the store reads as "no saved networks" even though
  // /.crosspoint/wifi.json exists (SamOS v1.2 report #8).
  std::atomic<bool> loaded{false};

  static constexpr size_t MAX_NETWORKS = 8;

  // Private constructor for singleton
  WifiCredentialStore() = default;

  friend class PersistableStore<WifiCredentialStore>;

 public:
  static const char* getFilePath() { return "/.crosspoint/wifi.json"; }
  void toJson(JsonDocument& doc) const;
  bool fromJson(JsonVariantConst doc);

  // Load /.crosspoint/wifi.json once if it has not been read yet this boot.
  // Cheap no-op afterwards; safe to call before any lookup (boot, home Wi-Fi
  // toggle, sleep-event join). A missing file counts as loaded (first boot).
  void ensureLoaded();

  // Credential management
  bool addCredential(const std::string& ssid, const std::string& password);
  // Persist a just-verified join atomically: credential + lastConnectedSsid
  // in a single save, so no intermediate file ever names a last network
  // whose password was not stored yet. Empty password = open network.
  bool recordConnected(const std::string& ssid, const std::string& password);
  bool removeCredential(const std::string& ssid);
  std::optional<WifiCredential> findCredential(const std::string& ssid) const;
  std::optional<WifiCredential> getCredentialAt(size_t index) const;
  std::optional<std::string> getSsidAt(size_t index) const;
  size_t getCredentialCount() const;
  // Password-free snapshot for display/API consumers.
  std::vector<WifiCredentialSummary> getCredentialSummaries() const;

  // Check if a network is saved
  bool hasSavedCredential(const std::string& ssid) const;

  // Last connected network
  void setLastConnectedSsid(const std::string& ssid);
  std::string getLastConnectedSsid() const;
};

// Helper macro to access credentials store
#define WIFI_STORE WifiCredentialStore::getInstance()
