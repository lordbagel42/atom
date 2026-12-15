#ifndef ATOM_CLIENT_H
#define ATOM_CLIENT_H

#include <Arduino.h>
#include <WebSocketsClient.h>

#include <ctime>
#include <functional>
#include <initializer_list>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "AtomAutomation.h"
#include "AtomComponents.h"
#include "AtomConfig.h"
#include "AtomInputs.h"
#include "AtomLed.h"
#include "AtomOTA.h"
#include "AtomProtocol.h"
#include "AtomScope.h"
#include "AtomSystem.h"
#include "AtomState.h"
#include "AtomTelemetry.h"
#include "AtomUI.h"
#include "AtomWiFi.h"

// Telemetry defaults: modest on ESP8266, whose heap is shared with the TLS stack, and on the
// Particle boards' 32 KB heap, which full ESP32-sized buffers (about 20 KB) would nearly fill.
#if defined(ESP8266) || defined(__ZEPHYR__)
#define ATOM_TELEMETRY_DEFAULT(esp8266, other) esp8266
#else
#define ATOM_TELEMETRY_DEFAULT(esp8266, other) other
#endif
#ifndef ATOM_TELEMETRY_SPANS
#define ATOM_TELEMETRY_SPANS ATOM_TELEMETRY_DEFAULT(12, 32)
#endif
#ifndef ATOM_TELEMETRY_LOGS
#define ATOM_TELEMETRY_LOGS ATOM_TELEMETRY_DEFAULT(12, 32)
#endif
#ifndef ATOM_TELEMETRY_RECORDS
#define ATOM_TELEMETRY_RECORDS ATOM_TELEMETRY_DEFAULT(16, 48)
#endif
#ifndef ATOM_TELEMETRY_FRAME_BYTES
#define ATOM_TELEMETRY_FRAME_BYTES ATOM_TELEMETRY_DEFAULT(3072, 6000)
#endif

// Build flags override both: -DATOM_SERVER_URL=\"http://192.168.1.20:8000\" for a self-hosted
// server, and -DFIRMWARE_VERSION=\"1.2.3\" (which the console's platformio.ini already sets).
#ifndef ATOM_SERVER_URL
#define ATOM_SERVER_URL "https://atom.raygen.dev"
#endif
#ifdef FIRMWARE_VERSION
#define ATOM_FIRMWARE_VERSION FIRMWARE_VERSION
#else
#define ATOM_FIRMWARE_VERSION "1.0.0"
#endif

namespace atom {

struct AtomOptions {
  String firmwareVersion = ATOM_FIRMWARE_VERSION;
  String defaultWifiSsid;
  String defaultWifiPass;
  String defaultServerUrl = ATOM_SERVER_URL;
  String defaultDeviceToken;
  // A fleet's provisioning key. A device with no token trades it for one on first connect and
  // keeps that token; it then waits in quarantine until someone approves it, unless the fleet
  // approves new devices automatically.
  String provisioningKey;
  String defaultFleet;
  String defaultDeviceName;
  bool autoStartPortalIfUnconfigured = true;
  bool enableSerialCli = true;
  bool enableOta = true;
  uint32_t variableSyncIntervalMs = 5000;
  // Ping interval until the server's keepalive_s arrives; Particle.keepAlive() overrides both.
  uint32_t heartbeatIntervalMs = 25000;
  // A changed State is sent on the next loop() pass, but at most this often per state.
  uint32_t stateSyncMinIntervalMs = 100;
  const char* nvsNamespace = "atom";
  Stream* cliStream = &Serial;
  // begin() starts Serial at this rate unless the sketch already did; 0 leaves Serial alone.
  uint32_t serialBaud = 115200;

  // Spans, logs and sensor records, buffered in RAM and flushed over the WebSocket.
  bool enableTelemetry = true;
  uint32_t telemetryFlushMs = 5000;
  uint32_t telemetrySampleMs = 10000;  // "sys" channel and watch() sampling; 0 disables
  uint16_t telemetrySpanCapacity = ATOM_TELEMETRY_SPANS;
  uint16_t telemetryLogCapacity = ATOM_TELEMETRY_LOGS;
  uint16_t telemetryRecordCapacity = ATOM_TELEMETRY_RECORDS;
  uint16_t telemetryMaxFrameBytes = ATOM_TELEMETRY_FRAME_BYTES;
  uint32_t scopeTickMs = 100;  // scope() sampling period

  // ESP32, Argon and Xenon: a new image from Atom must reach Atom within otaConfirmTimeoutMs of boot, and within
  // otaMaxUnconfirmedBoots boots, or the device falls back to the previous image.
  uint8_t otaMaxUnconfirmedBoots = 3;
  uint32_t otaConfirmTimeoutMs = 5UL * 60UL * 1000UL;
};

using FunctionHandler = std::function<int(const String&)>;

using EventCallback = std::function<void(const DeviceEvent&)>;
// Particle handler forms: (name, data) and (name, data, size, type); binary data is decoded.
using SimpleEventHandler = std::function<void(const char* name, const char* data)>;
using TypedEventHandler =
    std::function<void(const char* name, const char* data, size_t size, ContentType type)>;
using VariableGetter = std::function<DeviceValue()>;
using WatchFn = std::function<float()>;
// Runs once per WITH_ACK publish that publish() accepted: on publish.ack, or after 20 s with
// ok = false, or with ok = false when the connection drops first.
using PublishAckCallback = std::function<void(bool ok, const String& error)>;
// Runs once per call invoke() accepted: on connector.result, or after 45 s with ok = false and
// error "timeout", or with error "disconnected" when the connection drops first.
using InvokeCallback = std::function<void(const ConnectorResult& result)>;
using SystemEventHandler = std::function<void(system_event_t event, int param)>;
using PowerVitalsCallback = std::function<void(PowerVitals& power)>;

class AtomClient;

// Handle to a cloud-synced JSON document (Particle.ledger). Cheap to copy.
class Ledger {
 public:
  enum SetMode { REPLACE, MERGE };
  using SyncCallback = std::function<void(Ledger ledger)>;
  using AckCallback = std::function<void(bool ok, const String& error)>;

  Ledger() = default;
  bool isValid() const { return client_ != nullptr; }
  String name() const { return String(name_.c_str()); }
  // Last synced (or locally set) contents as a JSON object; "{}" before the first sync.
  String get() const;
  // Writes this device's instance of a device-to-cloud ledger. Sent now when connected,
  // otherwise on the next connect. Returns false for invalid JSON or data over max_ledger_data.
  bool set(const String& json, SetMode mode = REPLACE, AckCallback onAck = nullptr);
  void onSync(SyncCallback cb);
  // Unix ms of the last ledger.sync, or 0 if it never synced.
  int64_t lastSynced() const;
  String scope() const;
  String updatedAt() const;

 private:
  friend class AtomClient;
  Ledger(AtomClient* client, const std::string& name) : client_(client), name_(name) {}

  AtomClient* client_ = nullptr;
  std::string name_;
};

// Chainable settings: device.config().server("https://atom.raygen.dev").syncInterval(1000).
// Each sets one AtomOptions field; call them before begin().
class AtomSettings {
 public:
  explicit AtomSettings(AtomOptions& options) : o_(options) {}

  AtomSettings& firmwareVersion(const String& v) { return apply(o_.firmwareVersion, v); }
  AtomSettings& name(const String& v) { return apply(o_.defaultDeviceName, v); }
  AtomSettings& server(const String& v) { return apply(o_.defaultServerUrl, v); }
  AtomSettings& token(const String& v) { return apply(o_.defaultDeviceToken, v); }
  AtomSettings& provisioningKey(const String& v) { return apply(o_.provisioningKey, v); }
  AtomSettings& fleet(const String& v) { return apply(o_.defaultFleet, v); }
  AtomSettings& wifi(const String& ssid, const String& pass) {
    o_.defaultWifiSsid = ssid;
    return apply(o_.defaultWifiPass, pass);
  }
  // Opens the setup portal at boot when there are no Wi-Fi credentials.
  AtomSettings& setupPortal(bool v) { return apply(o_.autoStartPortalIfUnconfigured, v); }
  AtomSettings& serialCli(bool v) { return apply(o_.enableSerialCli, v); }
  AtomSettings& serialBaud(uint32_t v) { return apply(o_.serialBaud, v); }
  AtomSettings& log(Stream& v) { return apply(o_.cliStream, &v); }
  AtomSettings& ota(bool v) { return apply(o_.enableOta, v); }
  // How often variable() pointers and getters are polled.
  AtomSettings& syncInterval(uint32_t ms) { return apply(o_.variableSyncIntervalMs, ms); }
  // The least time between two syncs of one State; raise it on an ESP8266, whose every send
  // waits a round trip.
  AtomSettings& stateSyncInterval(uint32_t ms) { return apply(o_.stateSyncMinIntervalMs, ms); }
  AtomSettings& heartbeatInterval(uint32_t ms) { return apply(o_.heartbeatIntervalMs, ms); }
  AtomSettings& telemetry(bool v) { return apply(o_.enableTelemetry, v); }
  AtomSettings& telemetryFlushInterval(uint32_t ms) { return apply(o_.telemetryFlushMs, ms); }
  AtomSettings& telemetrySampleInterval(uint32_t ms) { return apply(o_.telemetrySampleMs, ms); }

 private:
  template <typename T, typename V>
  AtomSettings& apply(T& field, const V& value) {
    field = value;
    return *this;
  }

  AtomOptions& o_;
};

class AtomClient : public ComponentHost {
 public:
  // `name` is the device name used until Atom or the serial CLI sets another.
  explicit AtomClient(const char* name = nullptr);
  ~AtomClient();

  // The first client constructed; Atom.h maps `Particle` and `System` to it.
  static AtomClient& instance();

  AtomSettings config() { return AtomSettings(options_); }
  const AtomOptions& options() const { return options_; }

  // Every device has a status LED: pass the display it lives on, such as
  // StatusNeoPixel(pin, index) or StatusMonoLed(pin). It must outlive the client.
  // Without options, the device uses config(), which defaults to ATOM_SERVER_URL and
  // FIRMWARE_VERSION and takes Wi-Fi and its token from the setup portal or
  // `atom serial provision`. The second form replaces config() with `options`.
  // In safe mode (after enterSafeMode() or the `safe_mode` command) begin() never returns: it
  // runs only the cloud loop (OTA, commands) so the application's setup() and loop() stay off.
  void begin(StatusDisplay& statusDisplay);
  void begin(StatusDisplay& statusDisplay, const AtomOptions& options);
  template <typename Missing = void>
  void begin(const AtomOptions& = AtomOptions()) {
    static_assert(
        sizeof(Missing*) == 0,
        "Atom needs a status LED: device.begin(statusDisplay, options), where statusDisplay "
        "is a StatusNeoPixel, StatusMonoLed or your own StatusDisplay");
  }
  void loop();
  bool process() {
    loop();
    return connected();
  }

  // ---- Cloud (Particle.*) ----
  void connect();
  void disconnect(const CloudDisconnectOptions& options);
  void disconnect() { disconnect(disconnectOptions_); }
  void setDisconnectOptions(const CloudDisconnectOptions& options) {
    disconnectOptions_ = options;
  }
  bool connected() const { return wsConnected_; }
  bool disconnected() const { return !wsConnected_; }
  // Numeric device ID from the `connected` frame; "" until the first connect.
  String deviceID() const;
  // 5..3600 s. Sent to the server now and after every reconnect; returns false out of range.
  bool keepAlive(unsigned seconds);
  int getKeepAlive() const;
  // Server limits; negative while disconnected.
  int maxEventDataSize() const { return wsConnected_ ? limits_.maxEventData : -1; }
  int maxVariableValueSize() const { return wsConnected_ ? limits_.maxVariableValue : -1; }
  int maxFunctionArgumentSize() const { return wsConnected_ ? limits_.maxFunctionArg : -1; }
  // NOW (-1): send now; 0: send now and stop periodic vitals; n: send now and every n seconds.
  // Returns 0, or SYSTEM_ERROR_INVALID_STATE when disconnected (the period is still kept).
  int publishVitals(int periodSeconds = particle::NOW);
  void onPowerVitals(PowerVitalsCallback cb) { powerVitalsCb_ = std::move(cb); }
  bool syncTime();
  bool syncTimePending() const { return timeSyncPending_; }
  bool syncTimeDone() const { return !timeSyncPending_ || !wsConnected_; }
  // millis() of the last time sync, 0 if never.
  uint32_t timeSyncedLast() const { return timeSyncedLastMs_; }
  uint32_t timeSyncedLast(time_t& tm) const {
    tm = static_cast<time_t>(timeSyncedUnixMs_ / 1000);
    return timeSyncedLastMs_;
  }
  Ledger ledger(const char* name);
  // Asks the cloud to run a connector operation the team saved, such as "ai.generate", with
  // argsJson (a JSON object, or "" for none) and calls onResult with what it answered, cut to
  // maxBytes (0: the server's 1024). Returns false when offline, for an empty operation or args
  // that are not a JSON object, and while 4 calls are waiting, the server's limit.
  bool invoke(
      const String& operation,
      const String& argsJson,
      InvokeCallback onResult,
      int maxBytes = 0);
  //   device.invoke("ai.generate", {{"prompt", "Say hi"}}, onReply);
  bool invoke(
      const String& operation,
      const Fields& args,
      InvokeCallback onResult,
      int maxBytes = 0) {
    return invoke(operation, String(buildJsonObject(args).c_str()), std::move(onResult), maxBytes);
  }
  // Called with true when the cloud starts the identify blink and false when it stops.
  void onSignal(std::function<void(bool)> cb) { onSignalCb_ = std::move(cb); }

  // Particle-style cloud variable registration.
  bool variable(const String& key, int* ptr);
  bool variable(const String& key, float* ptr);
  bool variable(const String& key, double* ptr);
  bool variable(const String& key, bool* ptr);
  bool variable(const String& key, String* ptr);
  bool variable(const String& key, VariableGetter getter);

  // Direct variable update (auto-pushes variable.set when connected).
  bool setVariable(const String& key, const DeviceValue& value);
  bool setVariable(const String& key, int value) { return setVariable(key, DeviceValue(value)); }
  bool setVariable(const String& key, float value) { return setVariable(key, DeviceValue(value)); }
  bool setVariable(const String& key, double value) { return setVariable(key, DeviceValue(value)); }
  bool setVariable(const String& key, bool value) { return setVariable(key, DeviceValue(value)); }
  bool setVariable(const String& key, const char* value) { return setVariable(key, DeviceValue(value)); }
  bool setVariable(const String& key, const String& value) {
    return setVariable(key, DeviceValue(std::string(value.c_str())));
  }

  // Particle-style remote function registration.
  bool function(const String& name, FunctionHandler handler);
  // A remote function whose argument arrives as T. An argument that does not convert is refused
  // with an error the caller sees, so the handler only ever gets a valid value:
  //   device.function<bool>("power", [](bool on) { relay.set(on); return on ? 1 : 0; });
  template <typename T>
  bool function(const String& name, std::function<int(detail::Exactly<T>)> handler) {
    if (!handler || name.length() == 0) return false;
    const std::string fn(name.c_str());
    command(fn, [fn, handler](const std::string& arg) -> FunctionResult {
      using V = typename std::decay<T>::type;
      V value{};
      if (!detail::fromText<V>(arg).to(value)) {
        return FunctionResult::fail(
            fn + ": expected " + detail::expected<typename std::decay<T>::type>() + ", got '" +
            arg + "'");
      }
      return handler(value);
    });
    return true;
  }

  // Reactive state and components (see AtomState.h and AtomComponents.h).
  // expose() makes a State a cloud variable; add() attaches a component's states and function.
  void expose(StateBase& state) override;
  template <typename T>
  State<T>& expose(State<T>& state) {
    expose(static_cast<StateBase&>(state));
    return state;
  }
  AtomClient& add(Component& component);
  // A screen the device draws (AtomUI.h). Atom then sees its spec, can replace or patch it, and
  // agents can fill its generative regions; the screen's buttons run this device's functions and
  // set its states directly, so it keeps working offline. Starts the display.
  AtomClient& add(ui::Screen& screen);

  // Timers, run from loop() (see AtomAutomation.h).
  TimerId every(uint32_t ms, std::function<void()> fn) { return scheduler_.every(ms, std::move(fn)); }
  TimerId after(uint32_t ms, std::function<void()> fn) { return scheduler_.after(ms, std::move(fn)); }
  void cancel(TimerId id) { scheduler_.cancel(id); }
  std::function<void()> debounce(uint32_t ms, std::function<void()> fn) {
    return scheduler_.debounce(ms, std::move(fn));
  }
  std::function<void()> throttle(uint32_t ms, std::function<void()> fn) {
    return scheduler_.throttle(ms, std::move(fn));
  }
  Scheduler& scheduler() { return scheduler_; }

  // A trigger on `state`, owned and run by the device:
  //   device.when(temperature).above(30).forAtLeast(60000).then([] { fan.on(); });
  // Name it to make its active state a cloud variable, or declare a Trigger and add() it.
  Trigger& when(StateBase& state, const char* name = "");
  template <typename T>
  Trigger& when(Sensor<T>& sensor, const char* name = "") {
    return when(sensor.value, name);
  }

  // What the device announces in device.hello: its components and writable states.
  std::vector<ComponentInfo> describeComponents() const;

  // Global Event Bus publish / subscribe. Every publish returns false when disconnected, when
  // the name or data breaks the server limits, or when the 4-burst / 1-per-second rate limit
  // is exceeded (counted as rate_limited in vitals). Binary types are sent as base64.
  bool publish(
      const String& name,
      const String& data = "",
      const String& fleet = "",
      bool isPrivate = false);
  bool publish(const String& name, PublishFlags flags, PublishAckCallback onAck = nullptr);
  bool publish(
      const String& name,
      const String& data,
      PublishFlags flags,
      PublishAckCallback onAck = nullptr);
  bool publish(
      const String& name,
      const String& data,
      int ttl,
      PublishFlags flags = PublishFlags(),
      PublishAckCallback onAck = nullptr);
  bool publish(
      const String& name,
      const String& data,
      ContentType type,
      PublishFlags flags = PublishFlags(),
      PublishAckCallback onAck = nullptr);
  bool publish(
      const String& name,
      const uint8_t* data,
      size_t size,
      ContentType type,
      PublishFlags flags = PublishFlags(),
      PublishAckCallback onAck = nullptr);
  bool publish(
      const String& name,
      const char* data,
      size_t size,
      ContentType type,
      PublishFlags flags = PublishFlags(),
      PublishAckCallback onAck = nullptr);
  bool subscribe(const String& prefix, EventCallback callback, const String& fleet = "");
  bool subscribe(const String& prefix, SimpleEventHandler handler, const String& fleet = "");
  bool subscribe(const String& prefix, TypedEventHandler handler, const String& fleet = "");
  // Publishes a JSON object built from fields: device.publish("switch/state", {{"state", "on"}}).
  bool publish(
      const String& name,
      const Fields& fields,
      const String& fleet = "",
      bool isPrivate = false) {
    return publish(name, String(buildJsonObject(fields).c_str()), fleet, isPrivate);
  }
  // Calls `callback` with one field of each event, converted to T. Events without the field, or
  // with a value that does not convert, are logged and skipped. An empty field reads the whole
  // payload. These add to a prefix's callbacks instead of replacing them.
  //   device.subscribe<bool>("switch/state", "state", [](bool on) { relay.set(on); });
  template <typename T>
  bool subscribe(
      const String& prefix,
      const String& field,
      std::function<void(detail::Exactly<T>)> callback) {
    if (!callback) return false;
    const std::string f(field.c_str());
    listen(prefix.c_str(), [this, f, callback](const DeviceEvent& event) {
      using V = typename std::decay<T>::type;
      V value{};
      const bool ok = f.empty() ? detail::fromText<V>(event.data).to(value) : event.read(f, value);
      if (!ok) {
        warn(event.name + ": expected '" + f + "' to be " +
             detail::expected<V>() + ", got '" + event.data + "'");
        return;
      }
      callback(value);
    });
    return true;
  }
  template <typename T>
  bool subscribe(const String& prefix, std::function<void(detail::Exactly<T>)> callback) {
    return subscribe<T>(prefix, "", std::move(callback));
  }
  // Sets `state` from one field of each event: device.subscribe("switch/state", "state", power).
  template <typename T>
  bool subscribe(const String& prefix, const String& field, State<T>& state) {
    const std::string f(field.c_str());
    StateBase* target = &state;
    listen(prefix.c_str(), [this, f, target](const DeviceEvent& event) {
      DeviceValue v;
      std::string error = "no '" + f + "' field";
      const bool ok = f.empty() ? target->assignText(event.data, &error)
                                : readJsonField(event.data, f, v) && target->assign(v, &error);
      if (!ok) warn(event.name + ": " + error);
    });
    return true;
  }
  // Removes every callback for the prefix.
  bool unsubscribe(const String& prefix);

  // ---- System (System.*) ----
  String version() const { return ATOM_SDK_VERSION; }
  uint32_t versionNumber() const { return ATOM_SDK_VERSION_NUMBER; }
  uint32_t freeMemory() const { return systemFreeMemory(); }
  uint32_t uptime() const { return systemUptimeSeconds(); }
  uint64_t millis64() const { return systemMillis64(); }
  // Sends device.goodbye, then restarts. `data` is readable as resetReasonData() after boot.
  void reset(uint32_t data = 0);
  // Restarts into safe mode: the next begin() runs only the cloud loop (see begin()).
  void enterSafeMode();
  // Clears the saved Wi-Fi and cloud credentials, then restarts.
  void factoryReset();
  bool isSafeMode() const { return safeMode_; }
  int resetReason() const { return bootInfo().reason; }
  uint32_t resetReasonData() const { return bootInfo().data; }
  // While updates are disabled, an ota.update without `force` is answered `deferred` and
  // installed once enableUpdates() is called; a staged update (ESP32, Argon, Xenon) is reported `deferred` and
  // waits the same way.
  void enableUpdates();
  void disableUpdates() { updatesEnabled_ = false; }
  bool updatesEnabled() const { return updatesEnabled_; }
  bool updatesPending() const { return hasDeferredOta_ || (hasStaged_ && !updatesEnabled_); }
  bool updatesForced() const { return updatesForced_; }
  particle::UpdateStatus updateStatus() const;
  // When a downloaded update installs (ESP32, Argon, Xenon; the ESP8266 always installs at once). A forced
  // update, and every update in safe mode, installs at once whatever the policy.
  //   device.setUpdatePolicy(UpdatePolicy::whenIdle(5 * 60 * 1000));
  //   device.isIdle([]() { return millis() - lastTouchMs > 1000; });
  void setUpdatePolicy(const UpdatePolicy& policy) { updatePolicy_ = policy; }
  const UpdatePolicy& updatePolicy() const { return updatePolicy_; }
  // Polled by UpdatePolicy::whenIdle(); without it the device is never idle.
  void isIdle(std::function<bool()> fn) { isIdleFn_ = std::move(fn); }
  // Called once when an update is downloaded, verified and waiting to install.
  void onUpdateReady(std::function<void(const UpdateOffer&)> cb) {
    onUpdateReadyCb_ = std::move(cb);
  }
  bool updateReady() const { return hasStaged_; }
  // Installs the staged update now, whatever the policy and updatesEnabled(): switches the boot
  // partition, reports "rebooting" and restarts (after enableReset() if resets are disabled).
  // False when nothing is staged or the switch failed.
  bool applyUpdate();
  // While resets are disabled, the cloud's reset / safe_mode / factory_reset commands and the
  // reboot after an OTA wait until enableReset().
  void enableReset() { resetEnabled_ = true; }
  void disableReset() { resetEnabled_ = false; }
  bool resetEnabled() const { return resetEnabled_; }
  bool resetPending() const { return pendingReset_ != PendingReset::None; }
  // events is a mask such as cloud_status | network_status.
  void on(system_event_t events, SystemEventHandler handler);
  void on(system_event_t events, std::function<void()> handler);
  void off(system_event_t events);
  // STOP / ULTRA_LOW_POWER: ESP32 light sleep, then reconnects. HIBERNATE: deep sleep (resets
  // on wake). Sends device.goodbye with sleep_seconds and closes the cloud first. ESP8266
  // supports HIBERNATE with a duration only (GPIO16 wired to RST).
  SystemSleepResult sleep(const SystemSleepConfiguration& config);

  // Connection & OTA lifecycle callbacks & state.
  void onConnected(std::function<void()> cb) { onConnectedCb_ = std::move(cb); }
  void onDisconnected(std::function<void()> cb) { onDisconnectedCb_ = std::move(cb); }
  void onOtaProgress(OtaProgressCallback cb) { onOtaProgressCb_ = std::move(cb); }
  bool isConnected() const { return wsConnected_; }
  bool isWiFiConnected() const { return wifi_ ? wifi_->isWiFiConnected() : false; }

  // Wi-Fi & portal convenience wrappers.
  AtomWiFi& wifi() { return *wifi_; }
  bool setWiFi(const String& ssid, const String& pass);
  bool setCloud(const String& url, const String& token);
  bool clearCredentials();
  void startSetupPortal();
  void stopSetupPortal();
  bool isPortalActive() const { return wifi_ ? wifi_->isPortalActive() : false; }

  // Telemetry: sensor records (AlloyLogger-style), RAII spans and leveled logs.
  //   device.log("bno055").set("heading", h).set("pitch", p);  // commits at ';'
  //   device.log("battery", volts);                            // field "value"
  TelemetryRecord log(const char* channel) { return telemetry_.record(channel); }
  void log(const char* channel, float value) { telemetry_.record(channel).set("value", value); }
  // Ends at scope exit or span.end(); spans opened inside it become its children.
  TelemetrySpan span(const String& name) { return telemetry_.startSpan(name.c_str()); }
  void debug(const String& text) { telemetry_.log(LogLevel::Debug, text.c_str()); }
  void info(const String& text) { telemetry_.log(LogLevel::Info, text.c_str()); }
  void warn(const String& text) { telemetry_.log(LogLevel::Warn, text.c_str()); }
  void error(const String& text) { telemetry_.log(LogLevel::Error, text.c_str()); }
  // Sampled into `channel` every telemetrySampleMs alongside "sys".
  bool watch(const char* channel, const char* field, WatchFn fn);
  // AlloyLogger's software oscilloscope: streams every GPIO the sketch configured on the "io"
  // channel (gpioN level, gpioN_hz toggle rate). ESP32, ESP8266, nRF52 and RP2040 find the
  // pins themselves; other chips scope the Arduino pins listed, as in scope({2, 3}).
  AtomClient& scope();
  AtomClient& scope(std::initializer_list<uint8_t> pins);
  Telemetry& telemetry() { return telemetry_; }

  // ComponentHost, for states and components.
  void command(const std::string& name, CommandHandler handler) override;
  void listen(const std::string& prefix, std::function<void(const DeviceEvent&)> cb) override;
  bool emit(const std::string& name, const std::string& data) override;
  void warn(const std::string& text) override;
  void record(const std::string& channel, const std::string& field, double value) override;

 private:
  friend class Ledger;

  // What a screen asks of the device: values, functions, publishes and ui.* frames.
  class ScreenLink : public ui::UiHost {
   public:
    explicit ScreenLink(AtomClient& client) : c_(client) {}
    bool readValue(const std::string& name, DeviceValue& out) override;
    bool writeValue(const std::string& name, const DeviceValue& value, std::string* error) override;
    bool callFunction(const std::string& name, const std::string& arg, std::string* error) override;
    bool publish(const std::string& name, const std::string& data) override;
    bool sendFrame(const std::string& json) override;
    bool online() const override;

   private:
    AtomClient& c_;
  };

  enum class PendingReset : uint8_t { None, Reset, SafeMode, FactoryReset, OtaReboot };

  struct VariableBinding {
    VariableGetter getter;
    DeviceValue lastSent;
    bool hasLastSent = false;
  };

  struct PendingAck {
    std::string id;
    uint32_t sentMs;
    PublishAckCallback callback;
  };

  struct PendingInvoke {
    std::string id;  // empty while the slot is free
    uint32_t sentMs = 0;
    InvokeCallback callback;
  };

  struct SystemHandler {
    system_event_t events;
    SystemEventHandler handler;
  };

  struct LedgerState {
    std::string data = "{}";
    std::string scope;
    std::string updatedAt;
    int64_t lastSyncedMs = 0;
    // Local writes not yet sent; a MERGE after a REPLACE stays a REPLACE.
    bool hasPending = false;
    std::string pending;
    Ledger::SetMode pendingMode = Ledger::REPLACE;
    std::string requestId;
    Ledger::AckCallback onAck;
    Ledger::SyncCallback onSync;
  };

  struct Subscription {
    std::string prefix;
    std::string fleet;
    EventCallback callback;
  };

  struct Watch {
    std::string channel;
    std::string field;
    WatchFn fn;
  };

  struct Listener {
    std::string prefix;
    std::function<void(const DeviceEvent&)> callback;
  };

  struct ExposedState {
    StateBase* state;
    uint32_t seenRevision = 0;
    uint32_t savedRevision = 0;
    uint32_t changedAtMs = 0;
    uint32_t unsavedSinceMs = 0;
    bool syncPending = false;
    bool publishPending = false;
    bool sent = false;
    DeviceValue lastSent;
    uint32_t lastSentMs = 0;
    bool published = false;
    DeviceValue lastPublished;
  };

  void startWebSocketIfReady();
  void provision();
  void claim();
  void stopWebSocket();
  void handleWebSocketEvent(WStype_t type, uint8_t* payload, size_t length);
  void handleIncomingText(const std::string& text);
  void handleUiFrame(const std::string& text);
  void handleConnectedFrame(const IncomingFrame& frame);
  void handleVariableGet(const RequestFrame& request);
  void handleOtaUpdate(const OtaUpdate& ota);
  void handleCommand(const std::string& commandId, const std::string& command);
  void handleTime(const RequestFrame& time);
  void handleLedgerSync(const LedgerSyncFrame& sync);
  void handlePublishAck(const AckFrame& ack);
  void handleLedgerAck(const AckFrame& ack);
  void handleConnectorResult(const ConnectorResult& result);
  void runPendingOta(const OtaUpdate& ota);
  void stepOtaDownload();
  void reportOtaProgress(const OtaProgress& p);
  void checkUpdatesAtBoot();
  void fallBackToPreviousImage(const std::string& reason);
  void confirmImage();
  void markStaged(const StagedUpdate& staged);
  void runUpdatePolicy(uint32_t now);
  bool shouldInstallNow(uint32_t now, std::string& reason);
  void sendHelloAndResubscribe();
  // Chip and network facts; withVitals adds the current "sys" readings.
  std::map<std::string, DeviceValue> collectInfo(bool withVitals);
  void syncVariables(bool forceAll);
  bool sendRawFrame(const std::string& json);
  bool publishEvent(PublishFrame& frame, PublishFlags flags, PublishAckCallback onAck);
  void failPendingAcks(const char* error);
  void expirePendingAcks(uint32_t now);
  void failInvokes(const char* error);
  void expireInvokes(uint32_t now);
  void sendVitals();
  void setSignal(bool on);
  void fireSystemEvent(system_event_t event, int param);
  void setCloudStatus(int status);
  void trackSystemState();
  void requestReset(PendingReset kind);
  void runPendingReset();
  // Sends device.goodbye (when reason is set) and closes the WebSocket.
  void closeCloud(const char* reason, uint32_t sleepSeconds, uint32_t ackWaitMs);
  [[noreturn]] void restartWith(int reason, uint32_t data, bool safeMode, const char* goodbye);
  uint32_t pingIntervalMs() const;
  bool nameFits(const String& name, int limit) const;
  LedgerState* findLedger(const std::string& name);
  bool ledgerSet(const std::string& name, const String& json, Ledger::SetMode mode,
                 Ledger::AckCallback onAck);
  void flushLedger(const std::string& name, LedgerState& state);
  void loadPersisted(size_t index);
  void flushStates(uint32_t now);
  bool prefixSubscribed(const std::string& prefix, size_t exceptListener) const;
  void beginTelemetry();
  void trackWiFiTelemetry();
  void startCloudConnectSpan();
  TelemetrySpan startOtaSpan(const OtaUpdate& ota);
  void sampleTelemetry();
  void startScope();
  void flushTelemetry(uint32_t now);
  void showStatus();

  AtomOptions options_;
  AtomWiFi* wifi_ = nullptr;
  WebSocketsClient ws_;

  bool wsStarted_ = false;
  uint32_t lastProvisionMs_ = 0;
  // A board with no token and no provisioning key waits to be claimed with this code.
  std::string claimSecret_;
  std::string claimCode_;
  uint32_t lastClaimNoticeMs_ = 0;
  int claimFailStatus_ = 0;
  bool wsConnected_ = false;
  uint32_t lastVarSyncMs_ = 0;
  uint32_t lastPingMs_ = 0;

  bool hasPendingOta_ = false;
  OtaUpdate pendingOta_;
  std::string pendingOtaStatus_;  // an ota.status that failed to send, resent on reconnect
  bool otaInProgress_ = false;
  uint32_t otaRebootAtMs_ = 0;
  // An installed update owns the spare slot until the reboot, whatever reset is pending meanwhile.
  bool installAwaitingReboot_ = false;
  AtomOTA::Download otaDownload_;
  TelemetrySpan otaSpan_;
  UpdatePolicy updatePolicy_ = UpdatePolicy::immediate();
  std::function<bool()> isIdleFn_;
  bool hasStaged_ = false;
  StagedUpdate staged_;
  bool stagedAnnounced_ = false;
  bool stagedHeld_ = false;  // waiting because updates are disabled
  // "<status> <reason>" last reported for the staged update; empty until sent on this connection.
  std::string stagedReportSent_;
  uint32_t idleSinceMs_ = 0;
  bool imageUnconfirmed_ = false;

  std::map<std::string, VariableBinding> variables_;
  std::map<std::string, DeviceValue> directVariables_;
  std::map<std::string, CommandHandler> functions_;
  std::vector<Subscription> subscriptions_;
  std::vector<Listener> listeners_;
  std::vector<ExposedState> states_;
  std::vector<Component*> components_;
  std::vector<ui::Screen*> screens_;
  ScreenLink screenLink_{*this};
  std::vector<std::unique_ptr<Trigger>> ownedTriggers_;
  Scheduler scheduler_;
  bool begun_ = false;

  Telemetry telemetry_;
  std::vector<Watch> watches_;
  TelemetrySpan wifiSpan_;
  TelemetrySpan cloudSpan_;
  bool wifiWasUp_ = false;
  std::string serverHost_;
  uint16_t serverPort_ = 0;
  bool serverTls_ = false;
  uint32_t lastSampleMs_ = 0;
  uint32_t lastFlushMs_ = 0;
  bool flushing_ = false;
  AtomScope scope_;
  bool scopeEnabled_ = false;
  uint32_t lastScopeMs_ = 0;
  uint32_t lastLoopMs_ = 0;
  uint32_t loopMaxMs_ = 0;
  LEDSignal statusSignal_ = LED_SIGNAL_COUNT;

  // Cloud session.
  bool autoConnect_ = true;
  bool closing_ = false;
  CloudDisconnectOptions disconnectOptions_;
  bool hasDeviceId_ = false;
  int64_t deviceId_ = 0;
  ServerLimits limits_;
  TokenBucket publishBucket_;
  int serverKeepaliveS_ = 0;
  int userKeepaliveS_ = 0;
  bool awaitingPong_ = false;
  uint32_t pingSentMs_ = 0;
  int32_t roundTripMs_ = -1;
  uint32_t nextId_ = 0;
  std::vector<PendingAck> pendingAcks_;
  // Fixed slots, one per connector.invoke the server allows in flight on a connection.
  static constexpr size_t kMaxInvokes = 4;
  PendingInvoke invokes_[kMaxInvokes];
  bool helloSentSinceBoot_ = false;

  // Time sync.
  bool timeSyncPending_ = false;
  std::string timeRequestId_;
  uint32_t timeSyncSentMs_ = 0;
  uint32_t timeSyncedLastMs_ = 0;
  int64_t timeSyncedUnixMs_ = 0;

  // Vitals.
  int vitalsPeriodS_ = 0;
  uint32_t lastVitalsMs_ = 0;
  uint32_t vitalsLoopMaxMs_ = 0;
  uint32_t wifiDisconnects_ = 0;
  uint32_t cloudAttempts_ = 0;
  uint32_t cloudDisconnects_ = 0;
  uint32_t publishesSent_ = 0;
  uint32_t publishesRateLimited_ = 0;
  PowerVitalsCallback powerVitalsCb_;

  // System state.
  bool safeMode_ = false;
  bool updatesEnabled_ = true;
  bool updatesForced_ = false;
  bool hasDeferredOta_ = false;
  OtaUpdate deferredOta_;
  bool otaBeginFired_ = false;
  bool resetEnabled_ = true;
  PendingReset pendingReset_ = PendingReset::None;
  // The cloud command behind pendingReset_, answered "done" just before the restart.
  std::string pendingResetCommandId_;
  std::string pendingResetCommand_;
  bool setupRequested_ = false;
  std::vector<SystemHandler> systemHandlers_;
  int cloudStatus_ = -1;
  int networkStatus_ = -1;
  uint32_t seenWifiAttempts_ = 0;
  bool portalWasActive_ = false;

  // Identify blink.
  bool signaling_ = false;
  std::function<void(bool)> onSignalCb_;

  std::map<std::string, LedgerState> ledgers_;

  std::function<void()> onConnectedCb_;
  std::function<void()> onDisconnectedCb_;
  OtaProgressCallback onOtaProgressCb_;
  std::function<void(const UpdateOffer&)> onUpdateReadyCb_;

  static AtomClient* instance_;
};

}  // namespace atom

#endif  // ATOM_CLIENT_H
