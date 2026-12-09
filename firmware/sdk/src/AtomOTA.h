#ifndef ATOM_OTA_H
#define ATOM_OTA_H

#include <Arduino.h>

#include <cstdint>
#include <functional>
#include <memory>
#include <string>

#include "AtomProtocol.h"

// Platforms that download into a spare slot while the app runs, then install, confirm and roll back.
#if defined(ESP32) || defined(__ZEPHYR__)
#define ATOM_OTA_STAGED 1
#endif

namespace atom {

struct OtaProgress {
  int64_t deploymentId = 0;
  std::string version;
  std::string status;  // downloading | flashing | staged | rebooting | succeeded | failed
  int progress = 0;    // 0..100
  std::string error;
};

using OtaProgressCallback = std::function<void(const OtaProgress&)>;

// A downloaded, verified update waiting to install (ESP32 and nRF52).
struct UpdateOffer {
  int64_t deploymentId = 0;
  std::string version;
};

// When a downloaded update installs, set with device.setUpdatePolicy(). ESP8266 always installs
// immediately: its update copies over the running sketch, so there is nothing to wait in.
class UpdatePolicy {
 public:
  enum class Kind { Immediate, WhenIdle, OnAcknowledge, Window };

  // Install as soon as the download is verified (the default).
  static UpdatePolicy immediate() { return UpdatePolicy(Kind::Immediate); }
  // Install once device.isIdle() has returned true for idleMs without a break.
  static UpdatePolicy whenIdle(uint32_t idleMs) {
    UpdatePolicy p(Kind::WhenIdle);
    p.idleMs_ = idleMs;
    return p;
  }
  // Wait for device.applyUpdate() or an ota.apply frame from Atom.
  static UpdatePolicy onAcknowledge() { return UpdatePolicy(Kind::OnAcknowledge); }
  // Install between startHour (inclusive) and endHour (exclusive), 0-23 local time from time();
  // a window may wrap midnight, and start == end is all day. Closed while the time is unknown.
  static UpdatePolicy window(uint8_t startHourLocal, uint8_t endHourLocal) {
    UpdatePolicy p(Kind::Window);
    p.startHour_ = startHourLocal % 24;
    p.endHour_ = endHourLocal % 24;
    return p;
  }

  Kind kind() const { return kind_; }
  uint32_t idleMs() const { return idleMs_; }
  uint8_t startHour() const { return startHour_; }
  uint8_t endHour() const { return endHour_; }
  bool windowOpen(int hour) const {
    if (startHour_ == endHour_) return true;
    if (startHour_ < endHour_) return hour >= startHour_ && hour < endHour_;
    return hour >= startHour_ || hour < endHour_;
  }

 private:
  explicit UpdatePolicy(Kind kind) : kind_(kind) {}
  Kind kind_;
  uint32_t idleMs_ = 0;
  uint8_t startHour_ = 0;
  uint8_t endHour_ = 0;
};

// An image downloaded into the spare OTA partition, persisted until it installs.
struct StagedUpdate {
  int64_t deploymentId = 0;
  std::string version;
  std::string sha256;
  std::string partition;  // label, such as "app1"
  uint32_t sizeBytes = 0;
  bool force = false;  // from ota.update: installs at once, whatever the policy
};

// What begin() found about the running image.
struct BootCheck {
  bool unconfirmed = false;  // a new image from Atom that has not reached Atom yet
  int64_t deploymentId = 0;
  bool fallBack = false;     // give up on it: switch back to the previous image
  std::string reason;        // why, for "rolled back: <reason>"
};

class AtomOTA {
 public:
  struct Result {
    bool ok = false;
    std::string error;
    std::string computedSha256;
  };

  // Streams the firmware image from serverUrl + update.url, verifies SHA-256 before
  // committing the partition with Update.end(true), and reports status transitions via
  // onProgress. Caller is responsible for flushing WebSocket frames and rebooting.
  static Result performUpdate(
      const OtaUpdate& update,
      const std::string& serverUrl,
      const std::string& deviceToken,
      OtaProgressCallback onProgress = nullptr,
      Stream* logStream = nullptr);

  // Streams the image into the spare slot a few chunks per step() so loop() keeps running, verifies
  // its SHA-256 and the image header, and leaves the running image alone. ESP32 fetches it over
  // HTTP; nRF52 boards fetch it in chunks over the Atom socket (atom-nrf/src/ota).
  class Download {
   public:
    enum class State { Idle, Running, Done, Failed };

    Download();
    ~Download();
    // Reports "failed" through onProgress and returns false when the download cannot start.
    bool start(
        const OtaUpdate& update,
        const std::string& serverUrl,
        const std::string& deviceToken,
        OtaProgressCallback onProgress,
        Stream* logStream);
    State step();
    const std::string& error() const;
    const StagedUpdate& staged() const;
    // Frees the HTTP and TLS buffers once the result has been read.
    void reset();

   private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
  };

  // Staged updates, persisted in NVS (ATOM_OTA_STAGED; elsewhere these do nothing and return false).
  static bool loadStaged(StagedUpdate& out);
  static void saveStaged(const StagedUpdate& staged);
  static void clearStaged();
  // Re-hashes the staged partition; false when it no longer matches.
  static bool verifyStaged(const StagedUpdate& staged);
  // Records the unconfirmed image, then makes the staged partition the boot partition.
  static bool installStaged(const StagedUpdate& staged, std::string& error);

  // Confirm or fall back. checkBoot() counts boots of an unconfirmed image.
  static BootCheck checkBoot(uint8_t maxUnconfirmedBoots);
  static void confirmImage();
  // A system thread falls back from an unconfirmed image once uptime passes this, even when the
  // sketch is stuck before begin() or never calls loop(). It starts before setup() with a 5.5 min
  // default; begin() moves it. Nothing on platforms without staged updates.
  static void setConfirmDeadline(uint32_t msSinceBoot);
  // Persists "rolled back: <reason>" and points the boot partition at the previous image (or
  // reboots through the bootloader's rollback). The caller restarts when it returns true.
  static bool fallBack(const std::string& reason);
  // The rollback report to send once connected, persisted across the fallback reboot.
  static bool loadRollbackReport(int64_t& deploymentId, std::string& error);
  static void clearRollbackReport();
  // The last deployment this device rolled back, so an offer of it again is refused.
  static int64_t lastRolledBack();
};

}  // namespace atom

#endif  // ATOM_OTA_H
