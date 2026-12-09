#include "AtomOTA.h"

#include "AtomLed.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <vector>

#ifdef ESP32
#include <HTTPClient.h>
#include <Preferences.h>
#include <Update.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <WiFiClient.h>
#include <WiFiClientSecure.h>
#if defined(__has_include) && __has_include(<mbedtls/sha256.h>)
#include <mbedtls/sha256.h>
#include <mbedtls/version.h>
#define ATOM_OTA_USE_MBEDTLS 1
#elif defined(__has_include) && __has_include(<SHA2Builder.h>)
#include <SHA2Builder.h>
#define ATOM_OTA_USE_SHA2BUILDER 1
#else
#error "No SHA-256 implementation available on this ESP32 core"
#endif
#elif defined(ESP8266)
#include <ESP8266HTTPClient.h>
#include <ESP8266WiFi.h>
#include <Updater.h>
#include <WiFiClientSecure.h>
#include <bearssl/bearssl_hash.h>
#define ATOM_OTA_USE_BEARSSL 1
#endif

#if defined(ESP32) || defined(ESP8266)
#define ATOM_HAS_OTA 1
#endif

namespace atom {

namespace {

void emitProgress(
    const OtaProgressCallback& cb,
    const OtaUpdate& update,
    const std::string& status,
    int progress,
    const std::string& error = "") {
  if (!cb) {
    return;
  }
  OtaProgress p;
  p.deploymentId = update.deploymentId;
  p.version = update.version;
  p.status = status;
  p.progress = progress;
  p.error = error;
  cb(p);
}

#ifdef ATOM_HAS_OTA

// The ESP8266 shares ~40 KB of heap with the WebSocket's TLS session, so it reads smaller chunks.
#ifdef ESP8266
constexpr size_t kOtaChunkSize = 1024;
#else
constexpr size_t kOtaChunkSize = 4096;
#endif
constexpr uint32_t kOtaConnectTimeoutMs = 15000;
constexpr uint32_t kOtaReadTimeoutMs = 15000;
constexpr uint32_t kOtaProgressIntervalMs = 1000;
constexpr int kOtaProgressStepPct = 10;

class Sha256Hasher {
 public:
  Sha256Hasher() {
#if defined(ATOM_OTA_USE_MBEDTLS)
    mbedtls_sha256_init(&ctx_);
#if defined(MBEDTLS_VERSION_MAJOR) && (MBEDTLS_VERSION_MAJOR >= 3)
    mbedtls_sha256_starts(&ctx_, 0);
#else
    mbedtls_sha256_starts_ret(&ctx_, 0);
#endif
#elif defined(ATOM_OTA_USE_SHA2BUILDER)
    builder_.begin();
#elif defined(ATOM_OTA_USE_BEARSSL)
    br_sha256_init(&ctx_);
#endif
  }

  ~Sha256Hasher() {
#if defined(ATOM_OTA_USE_MBEDTLS)
    mbedtls_sha256_free(&ctx_);
#endif
  }

  void update(const uint8_t* data, size_t len) {
#if defined(ATOM_OTA_USE_MBEDTLS)
#if defined(MBEDTLS_VERSION_MAJOR) && (MBEDTLS_VERSION_MAJOR >= 3)
    mbedtls_sha256_update(&ctx_, data, len);
#else
    mbedtls_sha256_update_ret(&ctx_, data, len);
#endif
#elif defined(ATOM_OTA_USE_SHA2BUILDER)
    builder_.add(data, len);
#elif defined(ATOM_OTA_USE_BEARSSL)
    br_sha256_update(&ctx_, data, len);
#endif
  }

  std::string finishHex() {
    uint8_t digest[32];
#if defined(ATOM_OTA_USE_MBEDTLS)
#if defined(MBEDTLS_VERSION_MAJOR) && (MBEDTLS_VERSION_MAJOR >= 3)
    mbedtls_sha256_finish(&ctx_, digest);
#else
    mbedtls_sha256_finish_ret(&ctx_, digest);
#endif
#elif defined(ATOM_OTA_USE_SHA2BUILDER)
    builder_.calculate();
    builder_.getBytes(digest);
#elif defined(ATOM_OTA_USE_BEARSSL)
    br_sha256_out(&ctx_, digest);
#endif
    static constexpr char kHex[] = "0123456789abcdef";
    std::string out;
    out.reserve(64);
    for (uint8_t b : digest) {
      out.push_back(kHex[(b >> 4) & 0x0F]);
      out.push_back(kHex[b & 0x0F]);
    }
    return out;
  }

 private:
#if defined(ATOM_OTA_USE_MBEDTLS)
  mbedtls_sha256_context ctx_;
#elif defined(ATOM_OTA_USE_SHA2BUILDER)
  SHA256Builder builder_;
#elif defined(ATOM_OTA_USE_BEARSSL)
  br_sha256_context ctx_;
#endif
};

std::string updateError() {
#ifdef ESP32
  return Update.errorString();
#else
  return Update.getErrorString().c_str();
#endif
}

void abortUpdate() {
#ifdef ESP32
  Update.abort();
#else
  // The ESP8266 Updater has no abort(); an MD5 that cannot match makes end() discard the image.
  Update.setMD5("00000000000000000000000000000000");
  Update.end(true);
#endif
}

std::string toLowerAscii(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

bool startsWithIgnoreCase(const std::string& s, const char* prefix) {
  size_t i = 0;
  while (prefix[i] != '\0') {
    if (i >= s.size()) {
      return false;
    }
    if (std::tolower(static_cast<unsigned char>(s[i])) !=
        std::tolower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
    ++i;
  }
  return true;
}

// Starts the GET for a firmware image; on failure fills error and leaves http closed.
bool openDownload(
    HTTPClient& http,
    WiFiClient& plainClient,
    WiFiClientSecure& secureClient,
    const std::string& downloadUrl,
    const std::string& deviceToken,
    std::string& error) {
#ifdef ESP32
  http.setConnectTimeout(kOtaConnectTimeoutMs);
#endif
  http.setTimeout(kOtaReadTimeoutMs);
  http.setFollowRedirects(HTTPC_STRICT_FOLLOW_REDIRECTS);

  const char* headerKeys[] = {"X-Firmware-SHA256"};
  http.collectHeaders(headerKeys, 1);

  bool began = false;
  if (startsWithIgnoreCase(downloadUrl, "https://")) {
    secureClient.setInsecure();
#ifdef ESP8266
    // A 512-byte send buffer instead of 16 KB; the download only sends one GET.
    secureClient.setBufferSizes(16384, 512);
#endif
    began = http.begin(secureClient, downloadUrl.c_str());
  } else {
    began = http.begin(plainClient, downloadUrl.c_str());
  }

  if (!began) {
    error = "failed to initialize HTTP client";
    return false;
  }

  if (!deviceToken.empty()) {
    http.addHeader("Authorization", String("Bearer ") + deviceToken.c_str());
  }

  const int httpCode = http.GET();
  if (httpCode != HTTP_CODE_OK) {
    if (httpCode < 0) {
      error = "HTTP connection error: " + std::string(http.errorToString(httpCode).c_str());
    } else {
      error = "unexpected HTTP status: " + std::to_string(httpCode);
    }
    http.end();
    return false;
  }
  return true;
}

#endif  // ATOM_HAS_OTA

}  // namespace

AtomOTA::Result AtomOTA::performUpdate(
    const OtaUpdate& update,
    const std::string& serverUrl,
    const std::string& deviceToken,
    OtaProgressCallback onProgress,
    Stream* logStream) {
  Result result;

#ifndef ATOM_HAS_OTA
  (void)serverUrl;
  (void)deviceToken;
  result.error = "OTA unsupported on this platform";
  if (logStream) {
    logStream->println(F("[Atom][OTA] OTA unsupported on this platform."));
  }
  emitProgress(onProgress, update, "failed", 0, result.error);
  return result;
#else
  auto fail = [&](const std::string& reason, int pct) -> Result {
    result.ok = false;
    result.error = reason;
    if (logStream) {
      logStream->print(F("[Atom][OTA] Failed: "));
      logStream->println(reason.c_str());
    }
    emitProgress(onProgress, update, "failed", pct, reason);
    return result;
  };

  const std::string downloadUrl = buildOtaDownloadUrl(serverUrl, update.url);
  if (downloadUrl.empty()) {
    return fail("invalid OTA download URL", 0);
  }

  if (logStream) {
    logStream->print(F("[Atom][OTA] Starting update to v"));
    logStream->print(update.version.c_str());
    logStream->print(F(" from "));
    logStream->print(downloadUrl.c_str());
    logStream->print(F(" (free heap "));
    logStream->print(ESP.getFreeHeap());
    logStream->println(F(")"));
  }

  emitProgress(onProgress, update, "downloading", 0);

  HTTPClient http;
  WiFiClient plainClient;
  WiFiClientSecure secureClient;
  std::string httpError;
  if (!openDownload(http, plainClient, secureClient, downloadUrl, deviceToken, httpError)) {
    return fail(httpError, 0);
  }

  const int contentLength = http.getSize();
  size_t expectedTotal = 0;
  if (contentLength > 0) {
    expectedTotal = static_cast<size_t>(contentLength);
  } else if (update.sizeBytes > 0) {
    expectedTotal = static_cast<size_t>(update.sizeBytes);
  }

  std::string expectedSha = update.sha256;
  if (expectedSha.empty() && http.hasHeader("X-Firmware-SHA256")) {
    expectedSha = std::string(http.header("X-Firmware-SHA256").c_str());
  }

#ifdef ESP32
  const size_t updateBeginSize = expectedTotal > 0 ? expectedTotal : UPDATE_SIZE_UNKNOWN;
#else
  const size_t updateBeginSize = expectedTotal > 0 ? expectedTotal : ESP.getFreeSketchSpace();
#endif
  if (!Update.begin(updateBeginSize, U_FLASH)) {
    const std::string err =
        "Update.begin failed: " + updateError();
    http.end();
    return fail(err, 0);
  }

  // Heap-allocate the chunk buffer so we do not overflow ESP32's 8 KB loopTask stack.
  std::vector<uint8_t> buffer(kOtaChunkSize);
  Sha256Hasher hasher;

  WiFiClient* stream = http.getStreamPtr();
  size_t written = 0;
  uint32_t lastDataMs = millis();
  uint32_t lastProgressMs = lastDataMs;
  int lastReportedPct = 0;

  while ((http.connected() || stream->available() > 0) &&
         (expectedTotal == 0 || written < expectedTotal)) {
    // The download blocks loop(), so keep the firmware-update signal blinking from here.
    LEDService::instance().update(millis());
    const size_t available = static_cast<size_t>(stream->available());
    if (available > 0) {
      size_t toRead = std::min(available, buffer.size());
      if (expectedTotal > 0 && written + toRead > expectedTotal) {
        toRead = expectedTotal - written;
      }

      const size_t bytesRead = stream->readBytes(buffer.data(), toRead);
      if (bytesRead > 0) {
        lastDataMs = millis();
        hasher.update(buffer.data(), bytesRead);

        const size_t bytesWritten = Update.write(buffer.data(), bytesRead);
        if (bytesWritten != bytesRead) {
          const std::string err =
              "Update.write failed: " + updateError();
          abortUpdate();
          http.end();
          return fail(err, lastReportedPct);
        }

        written += bytesWritten;

        int pct = 0;
        if (expectedTotal > 0) {
          pct = static_cast<int>((static_cast<uint64_t>(written) * 100ULL) / expectedTotal);
          if (pct > 99) {
            pct = 99;
          }
        }

        const uint32_t now = millis();
        if (pct >= lastReportedPct + kOtaProgressStepPct ||
            (now - lastProgressMs) >= kOtaProgressIntervalMs) {
          lastReportedPct = pct;
          lastProgressMs = now;
          if (logStream) {
            logStream->printf(
                "[Atom][OTA] Downloading: %d%% (%u / %u bytes)\n",
                pct,
                static_cast<unsigned>(written),
                static_cast<unsigned>(expectedTotal));
          }
          emitProgress(onProgress, update, "downloading", pct);
        }
      }
    } else {
      if ((millis() - lastDataMs) >= kOtaReadTimeoutMs) {
        abortUpdate();
        http.end();
        return fail("download timed out", lastReportedPct);
      }
      delay(1);
    }
  }

  http.end();

  if (written == 0) {
    abortUpdate();
    return fail("empty firmware binary", 0);
  }
  if (expectedTotal > 0 && written != expectedTotal) {
    abortUpdate();
    char buf[96];
    std::snprintf(
        buf,
        sizeof(buf),
        "incomplete download: got %u of %u bytes",
        static_cast<unsigned>(written),
        static_cast<unsigned>(expectedTotal));
    return fail(buf, lastReportedPct);
  }

  emitProgress(onProgress, update, "flashing", 100);

  result.computedSha256 = hasher.finishHex();
  if (!expectedSha.empty()) {
    const std::string expectedLower = toLowerAscii(expectedSha);
    if (result.computedSha256 != expectedLower) {
      abortUpdate();
      if (logStream) {
        logStream->print(F("[Atom][OTA] SHA-256 mismatch! expected="));
        logStream->print(expectedLower.c_str());
        logStream->print(F(" got="));
        logStream->println(result.computedSha256.c_str());
      }
      return fail("sha256 mismatch", 100);
    }
  }

  if (!Update.end(true)) {
    const std::string err =
        "Update.end failed: " + updateError();
    abortUpdate();
    return fail(err, 100);
  }

  if (logStream) {
    logStream->printf(
        "[Atom][OTA] Flashed %u bytes successfully (sha256=%s). Rebooting...\n",
        static_cast<unsigned>(written),
        result.computedSha256.c_str());
  }

  result.ok = true;
  emitProgress(onProgress, update, "rebooting", 100);
  return result;
#endif  // ATOM_HAS_OTA
}

#ifdef ESP32

// The bootloader's app rollback, when built in, leaves a new image in ESP_OTA_IMG_PENDING_VERIFY.
// The Arduino core accepts it at startup unless this returns true; the SDK accepts it in
// confirmImage() once Atom answers, and the bootloader rolls back an image that restarts first.
namespace {
void startConfirmGuard();
volatile uint32_t confirmDeadlineMs = (5UL * 60UL + 30UL) * 1000UL;
volatile bool confirmed = false;
}  // namespace

// The core calls this before setup(), which also makes it the place to start the confirm guard.
#ifdef CONFIG_APP_ROLLBACK_ENABLE
extern "C" bool verifyRollbackLater() {
  startConfirmGuard();
  return true;
}
#else
namespace {
// Without rollback the core never calls verifyRollbackLater(), so start the guard before setup().
__attribute__((constructor)) void startConfirmGuardAtBoot() { startConfirmGuard(); }
}  // namespace
#endif

namespace {

constexpr const char* kOtaNamespace = "atom_ota";
// Staged update.
constexpr const char* kKeyStagedDeployment = "st_dep";
constexpr const char* kKeyStagedVersion = "st_ver";
constexpr const char* kKeyStagedSha = "st_sha";
constexpr const char* kKeyStagedPartition = "st_part";
constexpr const char* kKeyStagedSize = "st_size";
constexpr const char* kKeyStagedForce = "st_force";
// Installed image that has not reached Atom yet.
constexpr const char* kKeyUnconfirmedDeployment = "uc_dep";
constexpr const char* kKeyUnconfirmedPartition = "uc_part";
constexpr const char* kKeyUnconfirmedPrevious = "uc_prev";
constexpr const char* kKeyUnconfirmedBoots = "uc_boots";
// Rollback report waiting to be sent, and the last deployment rolled back.
constexpr const char* kKeyRollbackDeployment = "rb_dep";
constexpr const char* kKeyRollbackError = "rb_err";
constexpr const char* kKeyLastRolledBack = "rb_last";

constexpr uint32_t kStepBudgetMs = 20;

const esp_partition_t* appPartition(const std::string& label) {
  if (label.empty()) return nullptr;
  return esp_partition_find_first(ESP_PARTITION_TYPE_APP, ESP_PARTITION_SUBTYPE_ANY, label.c_str());
}

std::string runningLabel() {
  const esp_partition_t* running = esp_ota_get_running_partition();
  return running ? std::string(running->label) : std::string();
}

bool runningPendingVerify() {
  esp_ota_img_states_t state;
  return esp_ota_get_state_partition(esp_ota_get_running_partition(), &state) == ESP_OK &&
         state == ESP_OTA_IMG_PENDING_VERIFY;
}

// Preferences logs an error for a missing key.
void removeKey(Preferences& prefs, const char* key) {
  if (prefs.isKey(key)) prefs.remove(key);
}

void forgetUnconfirmed(Preferences& prefs) {
  removeKey(prefs, kKeyUnconfirmedDeployment);
  removeKey(prefs, kKeyUnconfirmedPartition);
  removeKey(prefs, kKeyUnconfirmedPrevious);
  removeKey(prefs, kKeyUnconfirmedBoots);
}

void saveRollbackReport(Preferences& prefs, int64_t deploymentId, const std::string& reason) {
  prefs.putString(kKeyRollbackError, ("rolled back: " + reason).c_str());
  prefs.putLong64(kKeyRollbackDeployment, deploymentId);
  prefs.putLong64(kKeyLastRolledBack, deploymentId);
}

}  // namespace

struct AtomOTA::Download::Impl {
  State state = State::Idle;
  std::string error;
  StagedUpdate staged;
  OtaUpdate update;
  OtaProgressCallback onProgress;
  Stream* log = nullptr;
  HTTPClient http;
  WiFiClient plainClient;
  WiFiClientSecure secureClient;
  WiFiClient* stream = nullptr;
  const esp_partition_t* partition = nullptr;
  esp_ota_handle_t handle = 0;
  bool otaOpen = false;
  std::vector<uint8_t> buffer;
  Sha256Hasher hasher;
  std::string expectedSha;
  size_t expectedTotal = 0;
  size_t written = 0;
  uint32_t lastDataMs = 0;
  uint32_t lastProgressMs = 0;
  int lastReportedPct = 0;

  State fail(const std::string& reason) {
    if (otaOpen) {
      esp_ota_abort(handle);
      otaOpen = false;
    }
    http.end();
    error = reason;
    state = State::Failed;
    if (log) {
      log->print(F("[Atom][OTA] Failed: "));
      log->println(reason.c_str());
    }
    emitProgress(onProgress, update, "failed", lastReportedPct, reason);
    return state;
  }

  State finish() {
    http.end();
    if (written == 0) return fail("empty firmware binary");
    if (expectedTotal > 0 && written != expectedTotal) {
      char buf[96];
      std::snprintf(
          buf,
          sizeof(buf),
          "incomplete download: got %u of %u bytes",
          static_cast<unsigned>(written),
          static_cast<unsigned>(expectedTotal));
      return fail(buf);
    }
    const std::string computed = hasher.finishHex();
    if (!expectedSha.empty() && computed != toLowerAscii(expectedSha)) {
      lastReportedPct = 100;
      return fail("sha256 mismatch");
    }
    otaOpen = false;
    const esp_err_t err = esp_ota_end(handle);
    if (err != ESP_OK) {
      return fail(std::string("invalid firmware image: ") + esp_err_to_name(err));
    }
    staged.deploymentId = update.deploymentId;
    staged.version = update.version;
    staged.sha256 = computed;
    staged.partition = partition->label;
    staged.sizeBytes = static_cast<uint32_t>(written);
    staged.force = update.force;
    state = State::Done;
    if (log) {
      log->printf(
          "[Atom][OTA] Staged %u bytes in %s (sha256=%s).\n",
          static_cast<unsigned>(written),
          partition->label,
          computed.c_str());
    }
    return state;
  }
};

AtomOTA::Download::Download() = default;
AtomOTA::Download::~Download() = default;

bool AtomOTA::Download::start(
    const OtaUpdate& update,
    const std::string& serverUrl,
    const std::string& deviceToken,
    OtaProgressCallback onProgress,
    Stream* logStream) {
  impl_.reset(new Impl());
  Impl& d = *impl_;
  d.update = update;
  d.onProgress = std::move(onProgress);
  d.log = logStream;
  d.state = State::Running;

  const std::string downloadUrl = buildOtaDownloadUrl(serverUrl, update.url);
  if (downloadUrl.empty()) {
    d.fail("invalid OTA download URL");
    return false;
  }
  if (logStream) {
    logStream->print(F("[Atom][OTA] Downloading v"));
    logStream->print(update.version.c_str());
    logStream->print(F(" from "));
    logStream->println(downloadUrl.c_str());
  }
  emitProgress(d.onProgress, update, "downloading", 0);

  d.partition = esp_ota_get_next_update_partition(nullptr);
  if (!d.partition || d.partition == esp_ota_get_running_partition()) {
    d.fail("no spare OTA partition");
    return false;
  }

  std::string httpError;
  if (!openDownload(d.http, d.plainClient, d.secureClient, downloadUrl, deviceToken, httpError)) {
    d.fail(httpError);
    return false;
  }

  const int contentLength = d.http.getSize();
  if (contentLength > 0) {
    d.expectedTotal = static_cast<size_t>(contentLength);
  } else if (update.sizeBytes > 0) {
    d.expectedTotal = static_cast<size_t>(update.sizeBytes);
  }
  if (d.expectedTotal > d.partition->size) {
    d.fail("firmware larger than the OTA partition");
    return false;
  }
  d.expectedSha = update.sha256;
  if (d.expectedSha.empty() && d.http.hasHeader("X-Firmware-SHA256")) {
    d.expectedSha = std::string(d.http.header("X-Firmware-SHA256").c_str());
  }

  // Erasing sector by sector as the image arrives keeps each step() short.
#ifdef OTA_WITH_SEQUENTIAL_WRITES
  const size_t imageSize = OTA_WITH_SEQUENTIAL_WRITES;
#else
  const size_t imageSize = d.expectedTotal > 0 ? d.expectedTotal : OTA_SIZE_UNKNOWN;
#endif
  const esp_err_t err = esp_ota_begin(d.partition, imageSize, &d.handle);
  if (err != ESP_OK) {
    d.fail(std::string("esp_ota_begin failed: ") + esp_err_to_name(err));
    return false;
  }
  d.otaOpen = true;
  d.buffer.resize(kOtaChunkSize);
  d.stream = d.http.getStreamPtr();
  d.lastDataMs = millis();
  d.lastProgressMs = d.lastDataMs;
  return true;
}

AtomOTA::Download::State AtomOTA::Download::step() {
  if (!impl_) return State::Idle;
  Impl& d = *impl_;
  if (d.state != State::Running) return d.state;

  const uint32_t started = millis();
  while (millis() - started < kStepBudgetMs) {
    if (d.expectedTotal > 0 && d.written >= d.expectedTotal) return d.finish();
    const size_t available = static_cast<size_t>(d.stream->available());
    if (available == 0) {
      if (!d.http.connected()) return d.finish();
      if (millis() - d.lastDataMs >= kOtaReadTimeoutMs) return d.fail("download timed out");
      return d.state;
    }

    size_t toRead = std::min(available, d.buffer.size());
    if (d.expectedTotal > 0 && d.written + toRead > d.expectedTotal) {
      toRead = d.expectedTotal - d.written;
    }
    const size_t bytesRead = d.stream->readBytes(d.buffer.data(), toRead);
    if (bytesRead == 0) continue;
    d.lastDataMs = millis();
    d.hasher.update(d.buffer.data(), bytesRead);
    const esp_err_t err = esp_ota_write(d.handle, d.buffer.data(), bytesRead);
    if (err != ESP_OK) return d.fail(std::string("esp_ota_write failed: ") + esp_err_to_name(err));
    d.written += bytesRead;

    int pct = 0;
    if (d.expectedTotal > 0) {
      pct = static_cast<int>((static_cast<uint64_t>(d.written) * 100ULL) / d.expectedTotal);
      if (pct > 99) pct = 99;
    }
    const uint32_t now = millis();
    if (pct >= d.lastReportedPct + kOtaProgressStepPct ||
        (now - d.lastProgressMs) >= kOtaProgressIntervalMs) {
      d.lastReportedPct = pct;
      d.lastProgressMs = now;
      if (d.log) {
        d.log->printf(
            "[Atom][OTA] Downloading: %d%% (%u / %u bytes)\n",
            pct,
            static_cast<unsigned>(d.written),
            static_cast<unsigned>(d.expectedTotal));
      }
      emitProgress(d.onProgress, d.update, "downloading", pct);
    }
  }
  return d.state;
}

const std::string& AtomOTA::Download::error() const {
  static const std::string none;
  return impl_ ? impl_->error : none;
}

const StagedUpdate& AtomOTA::Download::staged() const {
  static const StagedUpdate none;
  return impl_ ? impl_->staged : none;
}

void AtomOTA::Download::reset() {
  impl_.reset();
}

bool AtomOTA::loadStaged(StagedUpdate& out) {
  Preferences prefs;
  if (!prefs.begin(kOtaNamespace, true)) return false;
  const bool found = prefs.isKey(kKeyStagedDeployment);
  if (found) {
    out.deploymentId = prefs.getLong64(kKeyStagedDeployment, 0);
    out.version = prefs.getString(kKeyStagedVersion, "").c_str();
    out.sha256 = prefs.getString(kKeyStagedSha, "").c_str();
    out.partition = prefs.getString(kKeyStagedPartition, "").c_str();
    out.sizeBytes = prefs.getULong(kKeyStagedSize, 0);
    out.force = prefs.getBool(kKeyStagedForce, false);
  }
  prefs.end();
  return found;
}

void AtomOTA::saveStaged(const StagedUpdate& staged) {
  Preferences prefs;
  if (!prefs.begin(kOtaNamespace, false)) return;
  prefs.putString(kKeyStagedVersion, staged.version.c_str());
  prefs.putString(kKeyStagedSha, staged.sha256.c_str());
  prefs.putString(kKeyStagedPartition, staged.partition.c_str());
  prefs.putULong(kKeyStagedSize, staged.sizeBytes);
  prefs.putBool(kKeyStagedForce, staged.force);
  // Written last: its presence marks a complete record.
  prefs.putLong64(kKeyStagedDeployment, staged.deploymentId);
  prefs.end();
}

void AtomOTA::clearStaged() {
  Preferences prefs;
  if (!prefs.begin(kOtaNamespace, false)) return;
  removeKey(prefs, kKeyStagedDeployment);
  removeKey(prefs, kKeyStagedVersion);
  removeKey(prefs, kKeyStagedSha);
  removeKey(prefs, kKeyStagedPartition);
  removeKey(prefs, kKeyStagedSize);
  removeKey(prefs, kKeyStagedForce);
  prefs.end();
}

bool AtomOTA::verifyStaged(const StagedUpdate& staged) {
  const esp_partition_t* partition = appPartition(staged.partition);
  if (!partition || partition == esp_ota_get_running_partition() || staged.sizeBytes == 0 ||
      staged.sizeBytes > partition->size) {
    return false;
  }
  // esp_partition_get_sha256() hashes the image without its appended digest, so it never matches
  // the hash of the .bin Atom serves; hash the bytes that were written instead.
  std::vector<uint8_t> buffer(kOtaChunkSize);
  Sha256Hasher hasher;
  for (uint32_t offset = 0; offset < staged.sizeBytes;) {
    const size_t len = std::min<size_t>(buffer.size(), staged.sizeBytes - offset);
    if (esp_partition_read(partition, offset, buffer.data(), len) != ESP_OK) return false;
    hasher.update(buffer.data(), len);
    offset += len;
  }
  return hasher.finishHex() == staged.sha256;
}

bool AtomOTA::installStaged(const StagedUpdate& staged, std::string& error) {
  const esp_partition_t* partition = appPartition(staged.partition);
  if (!partition) {
    error = "staged partition not found";
    return false;
  }
  Preferences prefs;
  if (!prefs.begin(kOtaNamespace, false)) {
    error = "cannot open NVS";
    return false;
  }
  prefs.putString(kKeyUnconfirmedPartition, staged.partition.c_str());
  prefs.putString(kKeyUnconfirmedPrevious, runningLabel().c_str());
  prefs.putUChar(kKeyUnconfirmedBoots, 0);
  prefs.putLong64(kKeyUnconfirmedDeployment, staged.deploymentId);
  const esp_err_t err = esp_ota_set_boot_partition(partition);
  if (err != ESP_OK) {
    forgetUnconfirmed(prefs);
    prefs.end();
    error = std::string("esp_ota_set_boot_partition failed: ") + esp_err_to_name(err);
    return false;
  }
  prefs.end();
  clearStaged();
  return true;
}

BootCheck AtomOTA::checkBoot(uint8_t maxUnconfirmedBoots) {
  BootCheck result;
  Preferences prefs;
  if (!prefs.begin(kOtaNamespace, false)) return result;
  if (!prefs.isKey(kKeyUnconfirmedDeployment)) {
    prefs.end();
    // Not an Atom update (a serial flash or the sketch's own OTA): accept it at boot, as the
    // Arduino core would have.
    if (runningPendingVerify()) esp_ota_mark_app_valid_cancel_rollback();
    return result;
  }

  const int64_t deploymentId = prefs.getLong64(kKeyUnconfirmedDeployment, 0);
  const std::string partition = prefs.getString(kKeyUnconfirmedPartition, "").c_str();
  const std::string previous = prefs.getString(kKeyUnconfirmedPrevious, "").c_str();
  const std::string running = runningLabel();

  if (running == partition) {
    const uint8_t boots = prefs.getUChar(kKeyUnconfirmedBoots, 0) + 1;
    prefs.putUChar(kKeyUnconfirmedBoots, boots);
    result.unconfirmed = true;
    result.deploymentId = deploymentId;
    if (boots > maxUnconfirmedBoots) {
      result.fallBack = true;
      result.reason = "not confirmed after " + std::to_string(maxUnconfirmedBoots) + " boots";
    }
  } else if (running == previous) {
    const bool neverSwitched = prefs.isKey(kKeyStagedDeployment) &&
                               prefs.getLong64(kKeyStagedDeployment, 0) == deploymentId;
    if (!neverSwitched) {
      // The bootloader went back to this image after the new one restarted unconfirmed.
      saveRollbackReport(prefs, deploymentId, "new image restarted before it reached Atom");
    }
    forgetUnconfirmed(prefs);
  } else {
    forgetUnconfirmed(prefs);
  }
  prefs.end();
  return result;
}

void AtomOTA::confirmImage() {
  confirmed = true;
  Preferences prefs;
  if (prefs.begin(kOtaNamespace, false)) {
    forgetUnconfirmed(prefs);
    prefs.end();
  }
  if (runningPendingVerify()) esp_ota_mark_app_valid_cancel_rollback();
}

namespace {

// An image that never reaches Atom and never restarts would stay forever, since the bootloader only
// rolls back on a reset. This task, above loopTask's priority, falls back for it.
void confirmGuard(void*) {
  // NVS is not up until initArduino() finishes.
  vTaskDelay(pdMS_TO_TICKS(2000));
  bool unconfirmed = false;
  {
    Preferences prefs;
    if (prefs.begin(kOtaNamespace, true)) {
      unconfirmed = prefs.isKey(kKeyUnconfirmedDeployment) &&
                    std::string(prefs.getString(kKeyUnconfirmedPartition, "").c_str()) ==
                        runningLabel();
      prefs.end();
    }
  }
  while (unconfirmed && !confirmed) {
    const uint32_t deadline = confirmDeadlineMs;
    if (millis() >= deadline) {
      const std::string reason =
          "did not reach Atom within " + std::to_string(deadline / 1000) + " s of boot";
      log_e("[Atom][OTA] %s; falling back to the previous firmware", reason.c_str());
      if (AtomOTA::fallBack(reason)) esp_restart();
      break;
    }
    vTaskDelay(pdMS_TO_TICKS(1000));
  }
  vTaskDelete(nullptr);
}

void startConfirmGuard() {
  xTaskCreate(confirmGuard, "atom_ota_guard", 4096, nullptr, 2, nullptr);
}

}  // namespace

void AtomOTA::setConfirmDeadline(uint32_t msSinceBoot) {
  confirmDeadlineMs = msSinceBoot;
}

bool AtomOTA::fallBack(const std::string& reason) {
  Preferences prefs;
  if (!prefs.begin(kOtaNamespace, false)) return false;
  const int64_t deploymentId = prefs.getLong64(kKeyUnconfirmedDeployment, 0);
  const std::string previous = prefs.getString(kKeyUnconfirmedPrevious, "").c_str();
  saveRollbackReport(prefs, deploymentId, reason);
  forgetUnconfirmed(prefs);
  prefs.end();

  if (runningPendingVerify()) {
    esp_ota_mark_app_invalid_rollback_and_reboot();  // returns only if it could not
  }
  const esp_partition_t* target = appPartition(previous);
  if (target && target != esp_ota_get_running_partition() &&
      esp_ota_set_boot_partition(target) == ESP_OK) {
    return true;
  }
  clearRollbackReport();
  return false;
}

bool AtomOTA::loadRollbackReport(int64_t& deploymentId, std::string& error) {
  Preferences prefs;
  if (!prefs.begin(kOtaNamespace, true)) return false;
  const bool found = prefs.isKey(kKeyRollbackDeployment);
  if (found) {
    deploymentId = prefs.getLong64(kKeyRollbackDeployment, 0);
    error = prefs.getString(kKeyRollbackError, "rolled back").c_str();
  }
  prefs.end();
  return found;
}

void AtomOTA::clearRollbackReport() {
  Preferences prefs;
  if (!prefs.begin(kOtaNamespace, false)) return;
  removeKey(prefs, kKeyRollbackDeployment);
  removeKey(prefs, kKeyRollbackError);
  prefs.end();
}

int64_t AtomOTA::lastRolledBack() {
  Preferences prefs;
  if (!prefs.begin(kOtaNamespace, true)) return 0;
  const int64_t id = prefs.getLong64(kKeyLastRolledBack, 0);
  prefs.end();
  return id;
}

#elif !defined(__ZEPHYR__)  // atom-nrf/src/ota implements staging for Zephyr.
// No spare partition to stage into, so the client installs with performUpdate().

struct AtomOTA::Download::Impl {
  std::string error = "staged updates need an ESP32";
  StagedUpdate staged;
};

AtomOTA::Download::Download() : impl_(new Impl()) {}
AtomOTA::Download::~Download() = default;

bool AtomOTA::Download::start(
    const OtaUpdate&, const std::string&, const std::string&, OtaProgressCallback, Stream*) {
  return false;
}

AtomOTA::Download::State AtomOTA::Download::step() {
  return State::Failed;
}

const std::string& AtomOTA::Download::error() const {
  return impl_->error;
}

const StagedUpdate& AtomOTA::Download::staged() const {
  return impl_->staged;
}

void AtomOTA::Download::reset() {}

bool AtomOTA::loadStaged(StagedUpdate&) {
  return false;
}
void AtomOTA::saveStaged(const StagedUpdate&) {}
void AtomOTA::clearStaged() {}
bool AtomOTA::verifyStaged(const StagedUpdate&) {
  return false;
}
bool AtomOTA::installStaged(const StagedUpdate&, std::string& error) {
  error = "staged updates need an ESP32";
  return false;
}
BootCheck AtomOTA::checkBoot(uint8_t) {
  return BootCheck();
}
void AtomOTA::confirmImage() {}
void AtomOTA::setConfirmDeadline(uint32_t) {}
bool AtomOTA::fallBack(const std::string&) {
  return false;
}
bool AtomOTA::loadRollbackReport(int64_t&, std::string&) {
  return false;
}
void AtomOTA::clearRollbackReport() {}
int64_t AtomOTA::lastRolledBack() {
  return 0;
}

#endif

}  // namespace atom
