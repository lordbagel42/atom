#include "AtomClient.h"

#include <algorithm>
#include <cstring>

#ifdef ESP32
#include <HTTPClient.h>
#include <WiFiClientSecure.h>
#include <driver/gpio.h>
#include <esp_idf_version.h>
#include <esp_sleep.h>
#include <esp_system.h>
#include <soc/soc_caps.h>
#endif
#ifdef ESP8266
#include <ESP8266HTTPClient.h>
#include <Ticker.h>
#include <WiFiClientSecure.h>
#endif
#ifdef __ZEPHYR__
#include <zephyr/kernel.h>
#include <zephyr/sys/reboot.h>
#endif

namespace atom {

namespace {

constexpr size_t kMaxWatches = 16;
constexpr size_t kMaxPendingAcks = 8;
constexpr uint32_t kPublishAckTimeoutMs = 20000;  // Particle's SEND_EVENT_ACK_TIMEOUT
constexpr uint32_t kTimeSyncTimeoutMs = 10000;
// The server gives a provider 30 s, so wait longer than that for connector.result.
constexpr uint32_t kInvokeTimeoutMs = 45000;
constexpr int kMinKeepaliveS = 5;
constexpr int kMaxKeepaliveS = 3600;
constexpr int kMaxEventTtlS = 16777215;
constexpr const char* kReservedEventPrefix = "atom/";
// Ledger names have no server limit in docs/protocol.md; match the other name limits.
constexpr int kMaxNameBytes = 64;

uint32_t randomWord() {
#if defined(ESP32)
  return esp_random();
#elif defined(ESP8266)
  return ESP.random();
#else
  return static_cast<uint32_t>(random(0x7FFFFFFF)) ^ (micros() << 16);
#endif
}

#ifdef ESP32
// Light-sleep GPIO wakeup is level-triggered: RISING/ONHIGH wake on high, FALLING/ONLOW on low,
// CHANGE on the opposite of the pin's level now.
bool wakesOnHigh(int pin, int mode) {
  if (mode == FALLING || mode == ONLOW) return false;
  if (mode == CHANGE) return digitalRead(pin) == LOW;
  return true;
}
#endif

constexpr uint32_t kLedThreadPeriodMs = 10;

// Particle's system thread for the LED: it keeps animating through delay() and long work in
// loop(). ESP32 runs a FreeRTOS task above loop()'s priority; the ESP8266 runs a timer that
// fires whenever the sketch yields (delay(), yield(), the end of loop()).
void startLedThread(const StatusDisplay& display) {
  static bool started = false;
  if (started || !display.threadSafe()) return;
  started = true;
#if defined(ESP32)
  xTaskCreate(
      [](void*) {
        for (;;) {
          LEDService::instance().update(millis());
          vTaskDelay(pdMS_TO_TICKS(kLedThreadPeriodMs));
        }
      },
      "atom-led",
      3072,
      nullptr,
      2,
      nullptr);
#elif defined(ESP8266)
  static Ticker ticker;
  ticker.attach_ms(kLedThreadPeriodMs, []() { LEDService::instance().update(millis()); });
#elif defined(__ZEPHYR__)
  // Runs the sketch's RGB.onChange() handlers and custom patterns; ESP32 gives them 3 KB.
  static K_THREAD_STACK_DEFINE(stack, 2048);
  static k_thread thread;
  k_thread_create(
      &thread,
      stack,
      K_THREAD_STACK_SIZEOF(stack),
      [](void*, void*, void*) {
        for (;;) {
          LEDService::instance().update(millis());
          k_msleep(kLedThreadPeriodMs);
        }
      },
      nullptr,
      nullptr,
      nullptr,
      K_PRIO_PREEMPT(5),
      0,
      K_NO_WAIT);
  k_thread_name_set(&thread, "atom-led");
#endif
}

}  // namespace

AtomClient* AtomClient::instance_ = nullptr;

AtomClient::AtomClient(const char* name) {
  if (!instance_) {
    instance_ = this;
  }
  if (name) options_.defaultDeviceName = name;
  scheduler_.setClock([]() { return static_cast<uint32_t>(millis()); });
}

AtomClient::~AtomClient() {
  if (instance_ == this) {
    instance_ = nullptr;
  }
}

AtomClient& AtomClient::instance() {
  if (!instance_) {
    static AtomClient fallback;
  }
  return *instance_;
}

Trigger& AtomClient::when(StateBase& state, const char* name) {
  ownedTriggers_.push_back(std::unique_ptr<Trigger>(new Trigger(state, name)));
  Trigger& trigger = *ownedTriggers_.back();
  add(trigger);
  return trigger;
}

std::vector<ComponentInfo> AtomClient::describeComponents() const {
  std::vector<ComponentInfo> out;
  std::vector<std::string> covered;
  for (const Component* component : components_) {
    ComponentInfo info;
    info.name = component->name();
    component->describe(info);
    if (info.type.empty()) continue;
    for (const auto& s : info.states) covered.push_back(s.second);
    out.push_back(std::move(info));
  }
  // Writable states of their own become simple controls; one a component shows is left to it.
  for (const ExposedState& entry : states_) {
    const StateBase& state = *entry.state;
    if (!state.isWritable() ||
        std::find(covered.begin(), covered.end(), state.key()) != covered.end()) {
      continue;
    }
    ComponentInfo info;
    state.describe(info);
    out.push_back(std::move(info));
  }
  return out;
}

void AtomClient::begin(StatusDisplay& statusDisplay, const AtomOptions& options) {
  options_ = options;
  begin(statusDisplay);
}

void AtomClient::begin(StatusDisplay& statusDisplay) {
  if (options_.serialBaud > 0 && options_.cliStream == &Serial && !Serial) {
    Serial.begin(options_.serialBaud);
  }
  LEDService::instance().begin(statusDisplay);
  startLedThread(statusDisplay);

  safeMode_ = bootInfo().safeMode;
  if (safeMode_) {
    // The application's registrations are its code; safe mode must not run any of it.
    variables_.clear();
    directVariables_.clear();
    functions_.clear();
    subscriptions_.clear();
    watches_.clear();
    systemHandlers_.clear();
    ledgers_.clear();
    onConnectedCb_ = nullptr;
    onDisconnectedCb_ = nullptr;
    onOtaProgressCb_ = nullptr;
    onUpdateReadyCb_ = nullptr;
    isIdleFn_ = nullptr;
    onSignalCb_ = nullptr;
    powerVitalsCb_ = nullptr;
    scopeEnabled_ = false;
    updatesEnabled_ = true;
    resetEnabled_ = true;
  }

  if (wifi_) {
    delete wifi_;
  }
  wifi_ = new AtomWiFi(options_.nvsNamespace);

  AtomConfigData defaults;
  defaults.wifiSsid = options_.defaultWifiSsid;
  defaults.wifiPass = options_.defaultWifiPass;
  defaults.serverUrl = options_.defaultServerUrl;
  defaults.deviceToken = options_.defaultDeviceToken;
  defaults.fleet = options_.defaultFleet;
  defaults.deviceName = options_.defaultDeviceName;

  AtomCliHooks hooks;
  hooks.onPublish = [this](const String& name, const String& data) {
    return this->publish(name, data);
  };
  hooks.isCloudConnected = [this]() { return this->isConnected(); };
  hooks.onCloudConfigChanged = [this]() { this->stopWebSocket(); };
  wifi_->setCliHooks(hooks);

  beginTelemetry();
  checkUpdatesAtBoot();

  wifi_->begin(
      defaults,
      options_.autoStartPortalIfUnconfigured,
      options_.enableSerialCli,
      options_.cliStream);
  trackWiFiTelemetry();

  begun_ = true;
  for (size_t i = 0; i < states_.size(); ++i) loadPersisted(i);
  showStatus();

  if (safeMode_) {
    if (options_.cliStream) {
      options_.cliStream->println(
          F("[Atom] Safe mode: application paused; cloud, OTA and commands only. "
            "Send the reset command to leave."));
    }
    telemetry_.log(LogLevel::Warn, "safe mode");
    for (;;) {
      loop();
      delay(1);
    }
  }
}

void AtomClient::loop() {
  if (!wifi_) {
    return;
  }

  const uint32_t loopStartMs = millis();
  if (lastLoopMs_ != 0) {
    loopMaxMs_ = std::max(loopMaxMs_, loopStartMs - lastLoopMs_);
    vitalsLoopMaxMs_ = std::max(vitalsLoopMaxMs_, loopStartMs - lastLoopMs_);
  }
  lastLoopMs_ = loopStartMs;
  showStatus();

  if (telemetry_.enabled() && options_.telemetrySampleMs > 0 &&
      loopStartMs - lastSampleMs_ >= options_.telemetrySampleMs) {
    lastSampleMs_ = loopStartMs;
    sampleTelemetry();
  }

  if (scopeEnabled_ && telemetry_.enabled() &&
      loopStartMs - lastScopeMs_ >= options_.scopeTickMs) {
    lastScopeMs_ = loopStartMs;
    scope_.tick(telemetry_, loopStartMs, options_.scopeTickMs);
  }

  scheduler_.tick(loopStartMs);
  // By index: a component may add another from its loop().
  for (size_t i = 0; i < components_.size(); ++i) components_[i]->loop(loopStartMs);
  flushStates(loopStartMs);
  for (ui::Screen* screen : screens_) screen->loop(loopStartMs);

  wifi_->loop();
  trackWiFiTelemetry();
  trackSystemState();

  if (imageUnconfirmed_ && millis() >= options_.otaConfirmTimeoutMs) {
    fallBackToPreviousImage(
        "did not reach Atom within " + std::to_string(options_.otaConfirmTimeoutMs / 1000) + " s");
  }

  if (otaRebootAtMs_ != 0 && static_cast<int32_t>(millis() - otaRebootAtMs_) >= 0) {
    otaRebootAtMs_ = 0;
    restartWith(particle::RESET_REASON_UPDATE, 0, false, "ota");
  }

  if (pendingReset_ != PendingReset::None && (resetEnabled_ || safeMode_)) {
    runPendingReset();
  }

  if (setupRequested_) {
    setupRequested_ = false;
    startSetupPortal();
  }

  if (wifi_->isPortalActive() || !wifi_->isWiFiConnected()) {
    if (wsStarted_) {
      stopWebSocket();
    }
    return;
  }

  if (!wsStarted_ && autoConnect_ && otaRebootAtMs_ == 0) {
    startWebSocketIfReady();
  }

  if (wsStarted_) {
    ws_.loop();
  }

  if (wsConnected_ && telemetry_.enabled()) {
    flushTelemetry(millis());
  }

  if (otaRebootAtMs_ != 0) {
    return;
  }

  if (otaInProgress_) {
    stepOtaDownload();
  } else if (hasPendingOta_) {
    const OtaUpdate ota = pendingOta_;
    hasPendingOta_ = false;
    runPendingOta(ota);
    return;
  }

  if (hasStaged_ && !otaInProgress_ && pendingReset_ == PendingReset::None) {
    runUpdatePolicy(millis());
    if (otaRebootAtMs_ != 0) {
      return;
    }
  }

  const uint32_t now = millis();
  expirePendingAcks(now);
  expireInvokes(now);
  if (timeSyncPending_ && now - timeSyncSentMs_ >= kTimeSyncTimeoutMs) {
    timeSyncPending_ = false;
  }

  if (wsConnected_) {
    if (options_.variableSyncIntervalMs > 0 &&
        now - lastVarSyncMs_ >= options_.variableSyncIntervalMs) {
      lastVarSyncMs_ = now;
      syncVariables(false);
    }
    const uint32_t pingMs = pingIntervalMs();
    if (pingMs > 0 && now - lastPingMs_ >= pingMs) {
      lastPingMs_ = now;
      if (sendRawFrame(buildPingFrame())) {
        awaitingPong_ = true;
        pingSentMs_ = now;
      }
    }
    if (vitalsPeriodS_ > 0 &&
        now - lastVitalsMs_ >= static_cast<uint32_t>(vitalsPeriodS_) * 1000) {
      sendVitals();
    }
  }
}

void AtomClient::connect() {
  autoConnect_ = true;
}

void AtomClient::disconnect(const CloudDisconnectOptions& options) {
  autoConnect_ = options.reconnect();
  closeCloud(options.graceful() ? "user" : nullptr, 0, options.graceful() ? options.timeout() : 0);
}

String AtomClient::deviceID() const {
  if (!hasDeviceId_) {
    return "";
  }
  return String(std::to_string(deviceId_).c_str());
}

bool AtomClient::keepAlive(unsigned seconds) {
  if (seconds < static_cast<unsigned>(kMinKeepaliveS) ||
      seconds > static_cast<unsigned>(kMaxKeepaliveS)) {
    return false;
  }
  userKeepaliveS_ = static_cast<int>(seconds);
  if (wsConnected_) {
    return sendRawFrame(buildKeepaliveFrame(userKeepaliveS_));
  }
  return true;
}

int AtomClient::getKeepAlive() const {
  return static_cast<int>(pingIntervalMs() / 1000);
}

uint32_t AtomClient::pingIntervalMs() const {
  if (userKeepaliveS_ > 0) return static_cast<uint32_t>(userKeepaliveS_) * 1000;
  if (serverKeepaliveS_ > 0) return static_cast<uint32_t>(serverKeepaliveS_) * 1000;
  return options_.heartbeatIntervalMs;
}

int AtomClient::publishVitals(int periodSeconds) {
  if (periodSeconds >= 0) {
    vitalsPeriodS_ = periodSeconds;
  }
  if (!wsConnected_) {
    return particle::SYSTEM_ERROR_INVALID_STATE;
  }
  sendVitals();
  return particle::SYSTEM_ERROR_NONE;
}

bool AtomClient::syncTime() {
  if (!wsConnected_) {
    return false;
  }
  timeRequestId_ = "t" + std::to_string(++nextId_);
  if (!sendRawFrame(buildTimeSyncFrame(timeRequestId_))) {
    return false;
  }
  timeSyncPending_ = true;
  timeSyncSentMs_ = millis();
  return true;
}

Ledger AtomClient::ledger(const char* name) {
  if (!name || !*name || std::strlen(name) > static_cast<size_t>(kMaxNameBytes)) {
    return Ledger();
  }
  const std::string key(name);
  if (ledgers_.find(key) == ledgers_.end()) {
    ledgers_[key] = LedgerState();
    if (wsConnected_) {
      sendRawFrame(buildLedgerGetFrame(key));
    }
  }
  return Ledger(this, key);
}

AtomClient::LedgerState* AtomClient::findLedger(const std::string& name) {
  const auto it = ledgers_.find(name);
  return it == ledgers_.end() ? nullptr : &it->second;
}

bool AtomClient::ledgerSet(
    const std::string& name,
    const String& json,
    Ledger::SetMode mode,
    Ledger::AckCallback onAck) {
  LedgerState* state = findLedger(name);
  if (!state) return false;
  // Compacting checks it is an object; its length is what the server counts.
  const std::string compact = mergeJsonObjects("", json.c_str());
  if (compact.empty() || compact.size() > static_cast<size_t>(limits_.maxLedgerData)) {
    return false;
  }
  const std::string merged =
      mode == Ledger::MERGE ? mergeJsonObjects(state->data, compact) : compact;
  if (merged.empty() || merged.size() > static_cast<size_t>(limits_.maxLedgerData)) {
    return false;
  }
  state->data = merged;
  if (state->hasPending && mode == Ledger::MERGE) {
    state->pending = mergeJsonObjects(state->pending, compact);
  } else {
    state->pending = compact;
    state->pendingMode = mode;
  }
  state->hasPending = true;
  state->onAck = std::move(onAck);
  flushLedger(name, *state);
  return true;
}

void AtomClient::flushLedger(const std::string& name, LedgerState& state) {
  if (!state.hasPending || !wsConnected_) return;
  state.requestId = "l" + std::to_string(++nextId_);
  const std::string frame = buildLedgerSetFrame(
      name, state.pending, state.pendingMode == Ledger::MERGE ? "merge" : "replace",
      state.requestId);
  if (!frame.empty() && sendRawFrame(frame)) {
    state.hasPending = false;
    state.pending.clear();
  }
}

String Ledger::get() const {
  if (!client_) return "{}";
  const AtomClient::LedgerState* state = client_->findLedger(name_);
  return state ? String(state->data.c_str()) : String("{}");
}

bool Ledger::set(const String& json, SetMode mode, AckCallback onAck) {
  return client_ && client_->ledgerSet(name_, json, mode, std::move(onAck));
}

void Ledger::onSync(SyncCallback cb) {
  if (!client_) return;
  AtomClient::LedgerState* state = client_->findLedger(name_);
  if (state) state->onSync = std::move(cb);
}

int64_t Ledger::lastSynced() const {
  const AtomClient::LedgerState* state = client_ ? client_->findLedger(name_) : nullptr;
  return state ? state->lastSyncedMs : 0;
}

String Ledger::scope() const {
  const AtomClient::LedgerState* state = client_ ? client_->findLedger(name_) : nullptr;
  return state ? String(state->scope.c_str()) : String();
}

String Ledger::updatedAt() const {
  const AtomClient::LedgerState* state = client_ ? client_->findLedger(name_) : nullptr;
  return state ? String(state->updatedAt.c_str()) : String();
}

bool AtomClient::variable(const String& key, int* ptr) {
  if (!ptr || key.length() == 0) return false;
  return variable(key, [ptr]() -> DeviceValue { return DeviceValue(*ptr); });
}

bool AtomClient::variable(const String& key, float* ptr) {
  if (!ptr || key.length() == 0) return false;
  return variable(key, [ptr]() -> DeviceValue { return DeviceValue(*ptr); });
}

bool AtomClient::variable(const String& key, double* ptr) {
  if (!ptr || key.length() == 0) return false;
  return variable(key, [ptr]() -> DeviceValue { return DeviceValue(*ptr); });
}

bool AtomClient::variable(const String& key, bool* ptr) {
  if (!ptr || key.length() == 0) return false;
  return variable(key, [ptr]() -> DeviceValue { return DeviceValue(*ptr); });
}

bool AtomClient::variable(const String& key, String* ptr) {
  if (!ptr || key.length() == 0) return false;
  return variable(key, [ptr]() -> DeviceValue { return DeviceValue(std::string(ptr->c_str())); });
}

bool AtomClient::variable(const String& key, VariableGetter getter) {
  if (!getter || !nameFits(key, limits_.maxVariableName)) return false;
  VariableBinding binding;
  binding.getter = std::move(getter);
  variables_[std::string(key.c_str())] = std::move(binding);
  return true;
}

bool AtomClient::setVariable(const String& key, const DeviceValue& value) {
  if (!nameFits(key, limits_.maxVariableName) ||
      jsonValueSize(value) > static_cast<size_t>(limits_.maxVariableValue)) {
    return false;
  }
  const std::string k(key.c_str());
  directVariables_[k] = value;

  // Keep the periodic sync from re-sending a value we're pushing right now.
  auto binding = variables_.find(k);
  if (binding != variables_.end()) {
    binding->second.lastSent = value;
    binding->second.hasLastSent = true;
  }

  if (wsConnected_) {
    return sendRawFrame(buildVariableSetFrame(k, value));
  }
  return true;
}

bool AtomClient::function(const String& name, FunctionHandler handler) {
  if (!handler || !nameFits(name, limits_.maxFunctionName)) return false;
  command(name.c_str(), [handler](const std::string& arg) -> FunctionResult {
    return handler(String(arg.c_str()));
  });
  return true;
}

void AtomClient::command(const std::string& name, CommandHandler handler) {
  if (!handler || name.empty()) return;
  functions_[name] = std::move(handler);
}

void AtomClient::expose(StateBase& state) {
  if (state.key().empty()) {
    warn(std::string("expose() needs a state with a key"));
    return;
  }
  for (const ExposedState& entry : states_) {
    if (entry.state == &state) return;
  }
  states_.push_back(ExposedState{&state});
  const size_t index = states_.size() - 1;
  states_[index].seenRevision = states_[index].savedRevision = state.revision();
  if (begun_) loadPersisted(index);
  // Sent on the next pass when exposed after connecting; the hello sends it otherwise.
  states_[index].syncPending = true;
  state.attach(*this);
}

AtomClient& AtomClient::add(ui::Screen& screen) {
  for (ui::Screen* existing : screens_) {
    if (existing == &screen) return *this;
  }
  screens_.push_back(&screen);
  screen.attach(&screenLink_);
  screen.begin();
  if (wsConnected_) {
    screen.connected();
    sendRawFrame(screen.helloFrame());
  }
  return *this;
}

bool AtomClient::ScreenLink::readValue(const std::string& name, DeviceValue& out) {
  for (const ExposedState& entry : c_.states_) {
    if (entry.state->key() == name) {
      out = entry.state->value();
      return true;
    }
  }
  auto bound = c_.variables_.find(name);
  if (bound != c_.variables_.end()) {
    out = bound->second.getter();
    return true;
  }
  auto direct = c_.directVariables_.find(name);
  if (direct != c_.directVariables_.end()) {
    out = direct->second;
    return true;
  }
  return false;
}

bool AtomClient::ScreenLink::writeValue(const std::string& name, const DeviceValue& value,
                                        std::string* error) {
  for (const ExposedState& entry : c_.states_) {
    if (entry.state->key() == name) return entry.state->assign(value, error);
  }
  if (!c_.setVariable(String(name.c_str()), value)) {
    if (error) *error = "variable not set";
    return false;
  }
  return true;
}

bool AtomClient::ScreenLink::callFunction(const std::string& name, const std::string& arg,
                                          std::string* error) {
  auto it = c_.functions_.find(name);
  if (it == c_.functions_.end()) {
    if (error) *error = "unknown function: " + name;
    return false;
  }
  const CommandHandler handler = it->second;
  const FunctionResult result = handler(arg);
  if (!result.error.empty()) {
    if (error) *error = result.error;
    return false;
  }
  return true;
}

bool AtomClient::ScreenLink::publish(const std::string& name, const std::string& data) {
  return c_.publish(String(name.c_str()), String(data.c_str()));
}

bool AtomClient::ScreenLink::sendFrame(const std::string& json) {
  return c_.wsConnected_ && c_.sendRawFrame(json);
}

bool AtomClient::ScreenLink::online() const { return c_.wsConnected_; }

void AtomClient::handleUiFrame(const std::string& text) {
  JsonDocument doc;
  if (parseJson(doc, text.c_str())) return;
  for (ui::Screen* screen : screens_) {
    if (screen->handleFrame(doc.as<JsonObjectConst>())) return;
  }
}

AtomClient& AtomClient::add(Component& component) {
  for (Component* existing : components_) {
    if (existing == &component) return *this;
  }
  components_.push_back(&component);
  component.attach(*this);
  return *this;
}

// By index, since a listener the restored value runs may expose another state.
void AtomClient::loadPersisted(size_t index) {
  StateBase& state = *states_[index].state;
  std::string json;
  if (!state.isPersistent() || !AtomConfig::loadState(state.key(), json)) return;
  std::string error;
  if (!state.assign(DeviceValue::parse(json), &error)) {
    warn("saved " + state.key() + " not restored: " + error);
  }
  // A restored value is not a change to publish or save again.
  states_[index].seenRevision = states_[index].savedRevision = state.revision();
}

// Sends each changed state on the next pass, at most every stateSyncMinIntervalMs, publishes it
// when it has a publish() event, and saves a persistent one once it has been still for a second.
void AtomClient::flushStates(uint32_t now) {
  for (ExposedState& entry : states_) {
    StateBase& state = *entry.state;
    const uint32_t revision = state.revision();
    if (revision != entry.seenRevision) {
      if (entry.seenRevision == entry.savedRevision) entry.unsavedSinceMs = now;
      entry.seenRevision = revision;
      entry.changedAtMs = now;
      entry.syncPending = true;
      // A value that came from follow() is not published back, so a state that follows and
      // publishes the same event does not echo its own events forever.
      entry.publishPending = !state.publishEvent().empty() && revision != state.followedRevision();
    }

    if (entry.syncPending && wsConnected_ &&
        (!entry.sent || now - entry.lastSentMs >= options_.stateSyncMinIntervalMs)) {
      const DeviceValue v = state.value();
      if (entry.sent && !state.differs(entry.lastSent, v)) {
        entry.syncPending = false;
      } else if (sendRawFrame(buildVariableSetFrame(state.key(), v))) {
        entry.syncPending = false;
        entry.sent = true;
        entry.lastSent = v;
        entry.lastSentMs = now;
      }
    }

    if (entry.publishPending) {
      entry.publishPending = false;
      const DeviceValue v = state.value();
      if (wsConnected_ && (!entry.published || state.differs(entry.lastPublished, v))) {
        const std::string& field = state.publishField();
        const std::string data = field.empty() ? v.toJson() : buildJsonObject({{field, v}});
        if (emit(state.publishEvent(), data)) {
          entry.published = true;
          entry.lastPublished = v;
        }
      }
    }

    // Saved once it has been still for a second, and at least once a minute while it keeps
    // changing (a running meter), so flash is not written on every change.
    if (state.isPersistent() && revision != entry.savedRevision &&
        (now - entry.changedAtMs >= 1000 || now - entry.unsavedSinceMs >= 60000)) {
      entry.savedRevision = revision;
      if (!AtomConfig::saveState(state.key(), state.value().toJson())) {
        warn("could not save " + state.key());
      }
    }
  }
}

void AtomClient::listen(
    const std::string& prefix,
    std::function<void(const DeviceEvent&)> callback) {
  if (!callback) return;
  listeners_.push_back(Listener{prefix, std::move(callback)});
  if (wsConnected_ && !prefixSubscribed(prefix, listeners_.size() - 1)) {
    sendRawFrame(buildSubscribeFrame(prefix));
  }
}

bool AtomClient::prefixSubscribed(const std::string& prefix, size_t exceptListener) const {
  for (const auto& sub : subscriptions_) {
    if (sub.prefix == prefix && sub.fleet.empty()) return true;
  }
  for (size_t i = 0; i < listeners_.size(); ++i) {
    if (i != exceptListener && listeners_[i].prefix == prefix) return true;
  }
  return false;
}

bool AtomClient::emit(const std::string& name, const std::string& data) {
  return publish(String(name.c_str()), String(data.c_str()));
}

void AtomClient::warn(const std::string& text) {
  telemetry_.log(LogLevel::Warn, text);
  if (options_.cliStream) {
    options_.cliStream->print(F("[Atom] "));
    options_.cliStream->println(text.c_str());
  }
}

void AtomClient::record(const std::string& channel, const std::string& field, double value) {
  telemetry_.record(channel.c_str()).set(field.c_str(), value);
}

bool AtomClient::nameFits(const String& name, int limit) const {
  return name.length() > 0 && name.length() <= static_cast<unsigned>(limit);
}

bool AtomClient::publish(
    const String& name,
    const String& data,
    const String& fleet,
    bool isPrivate) {
  PublishFrame frame;
  frame.name = name.c_str();
  frame.data = data.c_str();
  frame.fleet = fleet.c_str();
  return publishEvent(frame, isPrivate ? particle::PRIVATE : PublishFlags(), nullptr);
}

bool AtomClient::publish(const String& name, PublishFlags flags, PublishAckCallback onAck) {
  PublishFrame frame;
  frame.name = name.c_str();
  return publishEvent(frame, flags, std::move(onAck));
}

bool AtomClient::publish(
    const String& name,
    const String& data,
    PublishFlags flags,
    PublishAckCallback onAck) {
  PublishFrame frame;
  frame.name = name.c_str();
  frame.data = data.c_str();
  return publishEvent(frame, flags, std::move(onAck));
}

bool AtomClient::publish(
    const String& name,
    const String& data,
    int ttl,
    PublishFlags flags,
    PublishAckCallback onAck) {
  if (ttl > kMaxEventTtlS) {
    return false;
  }
  PublishFrame frame;
  frame.name = name.c_str();
  frame.data = data.c_str();
  frame.ttl = ttl;
  return publishEvent(frame, flags, std::move(onAck));
}

bool AtomClient::publish(
    const String& name,
    const String& data,
    ContentType type,
    PublishFlags flags,
    PublishAckCallback onAck) {
  PublishFrame frame;
  frame.name = name.c_str();
  frame.data = data.c_str();
  frame.contentType = type;
  return publishEvent(frame, flags, std::move(onAck));
}

bool AtomClient::publish(
    const String& name,
    const uint8_t* data,
    size_t size,
    ContentType type,
    PublishFlags flags,
    PublishAckCallback onAck) {
  if (!data && size > 0) {
    return false;
  }
  PublishFrame frame;
  frame.name = name.c_str();
  if (size > 0) {
    frame.data.assign(reinterpret_cast<const char*>(data), size);
  }
  frame.contentType = type;
  return publishEvent(frame, flags, std::move(onAck));
}

bool AtomClient::publish(
    const String& name,
    const char* data,
    size_t size,
    ContentType type,
    PublishFlags flags,
    PublishAckCallback onAck) {
  return publish(name, reinterpret_cast<const uint8_t*>(data), size, type, flags, std::move(onAck));
}

bool AtomClient::publishEvent(
    PublishFrame& frame,
    PublishFlags flags,
    PublishAckCallback onAck) {
  if (!wsConnected_ || frame.name.empty() ||
      frame.name.size() > static_cast<size_t>(limits_.maxEventName) ||
      frame.name.compare(0, std::strlen(kReservedEventPrefix), kReservedEventPrefix) == 0 ||
      publishDataSize(frame.data.size(), frame.contentType) >
          static_cast<size_t>(limits_.maxEventData)) {
    return false;
  }
  const bool withAck = flags.has(particle::WITH_ACK) || onAck;
  if (withAck && pendingAcks_.size() >= kMaxPendingAcks) {
    return false;
  }
  const uint32_t now = millis();
  if (!publishBucket_.take(now)) {
    ++publishesRateLimited_;
    return false;
  }

  if (frame.fleet.empty() && wifi_) {
    frame.fleet = wifi_->config().fleet.c_str();
  }
  frame.isPrivate = flags.has(particle::PRIVATE);
  if (withAck) {
    frame.ackId = "p" + std::to_string(++nextId_);
  }
  if (!sendRawFrame(buildPublishFrame(frame))) {
    return false;
  }
  ++publishesSent_;
  if (withAck) {
    pendingAcks_.push_back(PendingAck{frame.ackId, now, std::move(onAck)});
  }
  return true;
}

void AtomClient::handlePublishAck(const AckFrame& ack) {
  for (auto it = pendingAcks_.begin(); it != pendingAcks_.end(); ++it) {
    if (it->id == ack.id) {
      PublishAckCallback cb = std::move(it->callback);
      pendingAcks_.erase(it);
      if (cb) cb(ack.ok, String(ack.error.c_str()));
      return;
    }
  }
}

void AtomClient::expirePendingAcks(uint32_t now) {
  while (!pendingAcks_.empty() && now - pendingAcks_.front().sentMs >= kPublishAckTimeoutMs) {
    PublishAckCallback cb = std::move(pendingAcks_.front().callback);
    pendingAcks_.erase(pendingAcks_.begin());
    if (cb) cb(false, "timeout");
  }
}

void AtomClient::failPendingAcks(const char* error) {
  std::vector<PendingAck> failed;
  failed.swap(pendingAcks_);
  for (PendingAck& ack : failed) {
    if (ack.callback) ack.callback(false, error);
  }
}

bool AtomClient::invoke(
    const String& operation,
    const String& argsJson,
    InvokeCallback onResult,
    int maxBytes) {
  if (!wsConnected_ || operation.length() == 0) {
    return false;
  }
  PendingInvoke* slot = nullptr;
  for (PendingInvoke& p : invokes_) {
    if (p.id.empty()) {
      slot = &p;
      break;
    }
  }
  if (!slot) {
    return false;
  }
  const std::string id = "c" + std::to_string(++nextId_);
  const std::string frame =
      buildConnectorInvokeFrame(id, operation.c_str(), argsJson.c_str(), maxBytes);
  if (frame.empty() || !sendRawFrame(frame)) {
    return false;
  }
  slot->id = id;
  slot->sentMs = millis();
  slot->callback = std::move(onResult);
  return true;
}

void AtomClient::handleConnectorResult(const ConnectorResult& result) {
  for (PendingInvoke& p : invokes_) {
    if (!p.id.empty() && p.id == result.requestId) {
      // Free the slot first so the callback can invoke again.
      InvokeCallback cb = std::move(p.callback);
      p.callback = nullptr;
      p.id.clear();
      if (cb) cb(result);
      return;
    }
  }
}

void AtomClient::expireInvokes(uint32_t now) {
  for (PendingInvoke& p : invokes_) {
    if (p.id.empty() || now - p.sentMs < kInvokeTimeoutMs) {
      continue;
    }
    ConnectorResult timedOut;
    timedOut.requestId.swap(p.id);
    timedOut.error = "timeout";
    InvokeCallback cb = std::move(p.callback);
    p.callback = nullptr;
    if (cb) cb(timedOut);
  }
}

void AtomClient::failInvokes(const char* error) {
  for (PendingInvoke& p : invokes_) {
    if (p.id.empty()) {
      continue;
    }
    ConnectorResult failed;
    failed.requestId.swap(p.id);
    failed.error = error;
    InvokeCallback cb = std::move(p.callback);
    p.callback = nullptr;
    if (cb) cb(failed);
  }
}

bool AtomClient::subscribe(
    const String& prefix,
    SimpleEventHandler handler,
    const String& fleet) {
  if (!handler) return false;
  return subscribe(
      prefix,
      [handler](const DeviceEvent& ev) { handler(ev.name.c_str(), ev.data.c_str()); },
      fleet);
}

bool AtomClient::subscribe(
    const String& prefix,
    TypedEventHandler handler,
    const String& fleet) {
  if (!handler) return false;
  return subscribe(
      prefix,
      [handler](const DeviceEvent& ev) {
        const ContentType type = contentTypeFromMime(ev.contentType);
        std::string decoded;
        if (contentTypeIsBinary(type) && base64Decode(ev.data, decoded)) {
          handler(ev.name.c_str(), decoded.c_str(), decoded.size(), type);
        } else {
          handler(ev.name.c_str(), ev.data.c_str(), ev.data.size(), type);
        }
      },
      fleet);
}

bool AtomClient::subscribe(const String& prefix, EventCallback callback, const String& fleet) {
  if (!callback) return false;
  Subscription sub;
  sub.prefix = std::string(prefix.c_str());
  sub.fleet = std::string(fleet.c_str());
  sub.callback = std::move(callback);

  bool replaced = false;
  for (auto& existing : subscriptions_) {
    if (existing.prefix == sub.prefix) {
      existing = sub;
      replaced = true;
      break;
    }
  }
  if (!replaced) {
    subscriptions_.push_back(std::move(sub));
  }

  if (wsConnected_) {
    // The server keeps one fleet per prefix. A follow() on the same prefix needs every fleet, so
    // it stays unscoped and this callback filters by fleet on the device.
    const std::string target(prefix.c_str());
    bool followed = false;
    for (const Listener& l : listeners_) followed = followed || l.prefix == target;
    return sendRawFrame(buildSubscribeFrame(target, followed ? "" : std::string(fleet.c_str())));
  }
  return true;
}

bool AtomClient::unsubscribe(const String& prefix) {
  const std::string target(prefix.c_str());
  subscriptions_.erase(
      std::remove_if(
          subscriptions_.begin(),
          subscriptions_.end(),
          [&target](const Subscription& s) { return s.prefix == target; }),
      subscriptions_.end());
  listeners_.erase(
      std::remove_if(
          listeners_.begin(),
          listeners_.end(),
          [&target](const Listener& l) { return l.prefix == target; }),
      listeners_.end());

  if (wsConnected_) {
    return sendRawFrame(buildUnsubscribeFrame(target));
  }
  return true;
}

bool AtomClient::watch(const char* channel, const char* field, WatchFn fn) {
  if (!channel || !*channel || !field || !*field || !fn || watches_.size() >= kMaxWatches) {
    return false;
  }
  watches_.push_back(Watch{channel, field, std::move(fn)});
  return true;
}

bool AtomClient::setWiFi(const String& ssid, const String& pass) {
  if (!wifi_) return false;
  stopWebSocket();
  return wifi_->setWiFi(ssid, pass);
}

bool AtomClient::setCloud(const String& url, const String& token) {
  if (!wifi_) return false;
  stopWebSocket();
  return wifi_->setCloud(url, token);
}

bool AtomClient::clearCredentials() {
  if (!wifi_) return false;
  stopWebSocket();
  return wifi_->clearCredentials();
}

void AtomClient::startSetupPortal() {
  if (!wifi_) return;
  stopWebSocket();
  wifi_->startSetupPortal();
}

void AtomClient::stopSetupPortal() {
  if (!wifi_) return;
  wifi_->stopSetupPortal();
}

void AtomClient::startWebSocketIfReady() {
  if (!wifi_) return;
  const AtomConfigData& cfg = wifi_->config();
  if (!AtomConfig::hasCloudCredentials(cfg)) {
    if (cfg.deviceToken.length() == 0 && cfg.serverUrl.length() > 0) {
      if (options_.provisioningKey.length() > 0) {
        provision();
      } else {
        claim();
      }
    }
    return;
  }

  const ParsedServerURL parsed = parseServerUrl(
      std::string(cfg.serverUrl.c_str()),
      std::string(cfg.deviceToken.c_str()));

  if (!parsed.valid) {
    if (options_.cliStream) {
      options_.cliStream->print(F("[Atom] Invalid server URL: "));
      options_.cliStream->println(parsed.error.c_str());
    }
    return;
  }

  if (options_.cliStream) {
    options_.cliStream->print(F("[Atom] Connecting WS to "));
    options_.cliStream->print(parsed.ssl ? F("wss://") : F("ws://"));
    options_.cliStream->print(parsed.host.c_str());
    options_.cliStream->print(':');
    options_.cliStream->println(parsed.port);
  }

  ws_.onEvent([this](WStype_t type, uint8_t* payload, size_t length) {
    this->handleWebSocketEvent(type, payload, length);
  });
  ws_.setReconnectInterval(5000);

  if (parsed.ssl) {
#if defined(HAS_SSL)
#ifdef SSL_AXTLS
    ws_.beginSSL(parsed.host.c_str(), parsed.port, parsed.wsPath.c_str(), "", "");
#else
    ws_.beginSSL(parsed.host.c_str(), parsed.port, parsed.wsPath.c_str(), nullptr, "");
#endif
#else
    if (options_.cliStream) {
      options_.cliStream->println(F("[Atom] SSL/TLS WebSocket is not enabled on this target."));
    }
    return;
#endif
  } else {
    ws_.begin(parsed.host.c_str(), parsed.port, parsed.wsPath.c_str(), "");
  }
  wsStarted_ = true;
  serverHost_ = parsed.host;
  serverPort_ = parsed.port;
  serverTls_ = parsed.ssl;
  ++cloudAttempts_;
  setCloudStatus(particle::cloud_status_connecting);
  startCloudConnectSpan();
}

#ifdef __ZEPHYR__
// atom-nrf: POSTs /api/v1/provisions itself (Argon) or through its Thread gateway (Xenon), with the
// board's hardware id. Returns the HTTP status (201 on success) or -1, and fills token.
int platformProvision(const std::string& serverUrl, const std::string& key, const std::string& name,
                      const std::string& platform, const std::string& firmwareVersion,
                      std::string& token);
// atom-nrf: POSTs /api/v1/claims (Argon) or sends node.claim through the gateway (Xenon). Returns
// the HTTP status (200 when answered) or -1, and fills response with the reply.
int platformClaim(const std::string& serverUrl, const std::string& body, std::string& response);
// atom-nrf: the board's hardware id, as it provisions and claims with.
std::string platformHardwareId();
#endif

namespace {

#if defined(ESP32)
constexpr const char* kPlatform = "esp32";
#elif defined(ESP8266)
constexpr const char* kPlatform = "esp8266";
#elif defined(ATOM_PLATFORM)
constexpr const char* kPlatform = ATOM_PLATFORM;
#else
constexpr const char* kPlatform = "";
#endif

#if defined(ESP32) || defined(ESP8266)
// POSTs JSON to url, with a bearer token when there is one. Returns the HTTP status or a negative
// HTTPClient error, and fills response.
int postJson(const std::string& url, const String& bearer, const std::string& body, String& response) {
  HTTPClient http;
  WiFiClient plainClient;
  WiFiClientSecure secureClient;
  bool began = false;
  if (url.rfind("https://", 0) == 0) {
    secureClient.setInsecure();
#ifdef ESP8266
    secureClient.setBufferSizes(16384, 512);
#endif
    began = http.begin(secureClient, url.c_str());
  } else {
    began = http.begin(plainClient, url.c_str());
  }
  if (!began) return -1;

  if (bearer.length() > 0) http.addHeader("Authorization", String("Bearer ") + bearer);
  http.addHeader("Content-Type", "application/json");
  http.addHeader("Accept", "application/json");
  const int status = http.POST(String(body.c_str()));
  response = status > 0 ? http.getString() : String();
  http.end();
  return status;
}
#endif

}  // namespace

// Registers this device with its fleet's provisioning key and stores the device token it gets
// back, like a Particle device coming online in a product. Tried at most every 30 s.
void AtomClient::provision() {
  constexpr uint32_t kProvisionRetryMs = 30000;
  const uint32_t now = millis();
  if (lastProvisionMs_ != 0 && now - lastProvisionMs_ < kProvisionRetryMs) return;
  lastProvisionMs_ = now == 0 ? 1 : now;

  const AtomConfigData& cfg = wifi_->config();
  const std::string serverUrl(cfg.serverUrl.c_str());
  const std::string url = buildOtaDownloadUrl(serverUrl, "/api/v1/provisions");
  if (url.empty()) return;

  const String name = cfg.deviceName.length() > 0 ? cfg.deviceName : options_.defaultDeviceName;
#if defined(ESP32) || defined(ESP8266)
  const std::string body = buildProvisionBody(
      std::string(WiFi.macAddress().c_str()),
      std::string(name.c_str()),
      kPlatform,
      std::string(options_.firmwareVersion.c_str()));
  String response;
  const int status = postJson(url, options_.provisioningKey, body, response);
  const std::string token = status == 201 ? parseProvisionToken(std::string(response.c_str())) : "";
#elif defined(__ZEPHYR__)
  std::string token;
  const int status = platformProvision(serverUrl, std::string(options_.provisioningKey.c_str()),
                                       std::string(name.c_str()), kPlatform,
                                       std::string(options_.firmwareVersion.c_str()), token);
  if (status != 201) token.clear();
#else
  (void)name;
  const int status = -1;
  const std::string token;
#endif
  if (token.empty()) {
    if (options_.cliStream) {
      options_.cliStream->print(F("[Atom] Provisioning failed: HTTP "));
      options_.cliStream->println(status);
    }
    telemetry_.log(LogLevel::Warn, "provisioning failed");
    return;
  }

  if (options_.cliStream) {
    options_.cliStream->println(F("[Atom] Provisioned. Approve this device in its fleet if it waits in quarantine."));
  }
  wifi_->setCloud(cfg.serverUrl, String(token.c_str()));
}

// Asks the server to let someone claim this board, and stores the device token once they do. The
// board shows a code until then: entered in the console, or picked from the boards waiting nearby,
// or accepted by an adopting gateway. Polled every 10 s.
void AtomClient::claim() {
  constexpr uint32_t kClaimPollMs = 10000;
  constexpr uint32_t kClaimNoticeMs = 60000;
  const uint32_t now = millis();
  if (lastProvisionMs_ != 0 && now - lastProvisionMs_ < kClaimPollMs) return;
  lastProvisionMs_ = now == 0 ? 1 : now;

  const AtomConfigData& cfg = wifi_->config();
  const std::string serverUrl(cfg.serverUrl.c_str());
  const String name = cfg.deviceName.length() > 0 ? cfg.deviceName : options_.defaultDeviceName;
#if defined(ESP32) || defined(ESP8266)
  const std::string hardwareId(WiFi.macAddress().c_str());
#elif defined(__ZEPHYR__)
  const std::string hardwareId = platformHardwareId();
#else
  const std::string hardwareId;
#endif
  const std::string body = buildClaimBody(hardwareId, std::string(name.c_str()), kPlatform,
                                          std::string(options_.firmwareVersion.c_str()), claimSecret_);

  std::string response;
#if defined(ESP32) || defined(ESP8266)
  const std::string url = buildOtaDownloadUrl(serverUrl, "/api/v1/claims");
  if (url.empty()) return;
  String raw;
  const int status = postJson(url, String(), body, raw);
  response = raw.c_str();
#elif defined(__ZEPHYR__)
  const int status = platformClaim(serverUrl, body, response);
#else
  (void)body;
  const int status = -1;
#endif
  const ClaimReply reply = status == 200 ? parseClaimReply(response) : ClaimReply{};
  if (reply.status.empty()) {
    if (options_.cliStream && status != claimFailStatus_) {
      options_.cliStream->print(F("[Atom] Claim request failed: HTTP "));
      options_.cliStream->println(status);
    }
    claimFailStatus_ = status;
    return;
  }
  claimFailStatus_ = 0;

  if (reply.status == "claimed") {
    claimSecret_.clear();
    claimCode_.clear();
    if (options_.cliStream) {
      // The console's Add device page reads this line to name the new device.
      options_.cliStream->print(F("[Atom] Claimed as device "));
      options_.cliStream->print(reply.deviceId);
      options_.cliStream->println(F(". Connecting to Atom."));
    }
    wifi_->setCloud(cfg.serverUrl, String(reply.token.c_str()));
    return;
  }

  claimSecret_ = reply.secret;
  if (reply.code != claimCode_ || now - lastClaimNoticeMs_ >= kClaimNoticeMs) {
    claimCode_ = reply.code;
    lastClaimNoticeMs_ = now;
    if (options_.cliStream) {
      const std::string link = !reply.claimUrl.empty()
          ? reply.claimUrl
          : buildOtaDownloadUrl(serverUrl, "/devices/new?code=" + reply.code);
      options_.cliStream->print(F("[Atom] Claim this board with code "));
      options_.cliStream->print(reply.code.c_str());
      options_.cliStream->print(F(" at "));
      options_.cliStream->println(link.c_str());
    }
  }
}

void AtomClient::stopWebSocket() {
  if (!wsStarted_) return;
  ws_.disconnect();
  wsStarted_ = false;
  flushing_ = false;
  awaitingPong_ = false;
  timeSyncPending_ = false;
  if (cloudSpan_.active()) {
    cloudSpan_.fail("connection stopped").end();
  }
  if (wsConnected_) {
    wsConnected_ = false;
    ++cloudDisconnects_;
    telemetry_.log(LogLevel::Warn, "cloud disconnected");
    failPendingAcks("disconnected");
    failInvokes("disconnected");
    if (onDisconnectedCb_) {
      onDisconnectedCb_();
    }
  }
  setCloudStatus(particle::cloud_status_disconnected);
}

void AtomClient::handleWebSocketEvent(WStype_t type, uint8_t* payload, size_t length) {
  switch (type) {
    case WStype_CONNECTED:
      wsConnected_ = true;
      lastVarSyncMs_ = millis();
      lastPingMs_ = millis();
      awaitingPong_ = false;
      limits_ = ServerLimits();
      publishBucket_.reset(limits_.publishBurst, limits_.publishPerSecond, millis());
      if (options_.cliStream) {
        options_.cliStream->println(F("[Atom] Cloud WebSocket connected."));
      }
      cloudSpan_.ok().end();
      sendHelloAndResubscribe();
      if (!pendingOtaStatus_.empty()) {
        sendRawFrame(pendingOtaStatus_);
        pendingOtaStatus_.clear();
      }
      flushing_ = true;
      setCloudStatus(particle::cloud_status_connected);
      if (onConnectedCb_) {
        onConnectedCb_();
      }
      break;

    case WStype_DISCONNECTED:
      if (wsConnected_) {
        wsConnected_ = false;
        flushing_ = false;
        awaitingPong_ = false;
        timeSyncPending_ = false;
        ++cloudDisconnects_;
        ++cloudAttempts_;
        telemetry_.log(LogLevel::Warn, "cloud disconnected");
        failPendingAcks("disconnected");
        failInvokes("disconnected");
        setCloudStatus(particle::cloud_status_disconnected);
        // The WebSocket library reconnects on its own; time that as a new cloud.connect.
        startCloudConnectSpan();
        setCloudStatus(particle::cloud_status_connecting);
        if (options_.cliStream) {
          options_.cliStream->println(F("[Atom] Cloud WebSocket disconnected."));
        }
        if (onDisconnectedCb_) {
          onDisconnectedCb_();
        }
      }
      break;

    case WStype_TEXT:
      if (payload && length > 0) {
        handleIncomingText(std::string(reinterpret_cast<const char*>(payload), length));
      }
      break;

    default:
      break;
  }
}

void AtomClient::handleIncomingText(const std::string& text) {
  // Screen frames (ui.render, ui.patch, ...) go to the screens whole.
  if (!screens_.empty() && text.find("\"type\":\"ui.") != std::string::npos) {
    handleUiFrame(text);
    return;
  }
  IncomingFrame frame;
  if (!parseIncomingFrame(text, frame)) {
    return;
  }
  // While closing, only publish acks matter; anything else could re-enter the close.
  if (closing_ && frame.type != IncomingFrameType::PublishAck) {
    return;
  }

  switch (frame.type) {
    case IncomingFrameType::Connected:
      handleConnectedFrame(frame);
      break;

    case IncomingFrameType::VariableGet:
      handleVariableGet(frame.request);
      break;

    case IncomingFrameType::DeviceSignal:
      setSignal(frame.signal);
      break;

    case IncomingFrameType::DeviceCommand:
      handleCommand(frame.request.requestId, frame.request.key);
      break;

    case IncomingFrameType::Time:
      handleTime(frame.request);
      break;

    case IncomingFrameType::LedgerSync:
      handleLedgerSync(frame.ledger);
      break;

    case IncomingFrameType::LedgerAck:
      handleLedgerAck(frame.ack);
      break;

    case IncomingFrameType::PublishAck:
      handlePublishAck(frame.ack);
      break;

    case IncomingFrameType::ConnectorResult:
      handleConnectorResult(frame.connector);
      break;

    case IncomingFrameType::Pong:
      if (awaitingPong_) {
        awaitingPong_ = false;
        roundTripMs_ = static_cast<int32_t>(millis() - pingSentMs_);
      }
      break;

    case IncomingFrameType::Event:
      // Callbacks run from copies: one may subscribe or unsubscribe, which would otherwise
      // destroy or move the callback while it runs.
      for (size_t i = 0; i < subscriptions_.size(); ++i) {
        const Subscription sub = subscriptions_[i];
        if (!sub.fleet.empty() && frame.event.fleet != sub.fleet) {
          continue;
        }
        if (matchEventPrefix(sub.prefix, frame.event.name)) {
          sub.callback(frame.event);
        }
      }
      for (size_t i = 0; i < listeners_.size(); ++i) {
        if (matchEventPrefix(listeners_[i].prefix, frame.event.name)) {
          const auto callback = listeners_[i].callback;
          callback(frame.event);
        }
      }
      break;

    case IncomingFrameType::FunctionCall: {
      TelemetrySpan span = telemetry_.startSpan(
          "function " + frame.functionCall.name, &frame.functionCall.traceparent);
      span.set("function.name", frame.functionCall.name);
      const auto it = functions_.find(frame.functionCall.name);
      if (it == functions_.end()) {
        const std::string error = "unknown function: " + frame.functionCall.name;
        span.fail(error);
        sendRawFrame(buildFunctionResultFrame(frame.functionCall.callId, -1, error));
        return;
      }
      const CommandHandler handler = it->second;  // it may re-register itself
      const FunctionResult result = handler(frame.functionCall.arg);
      span.set("function.return_value", result.value);
      if (result.error.empty()) {
        span.ok();
      } else {
        span.fail(result.error);
      }
      sendRawFrame(buildFunctionResultFrame(frame.functionCall.callId, result.value, result.error));
      break;
    }

    case IncomingFrameType::Error:
      if (options_.cliStream) {
        options_.cliStream->print(F("[Atom] Server error: "));
        options_.cliStream->println(frame.errorMessage.c_str());
      }
      break;

    case IncomingFrameType::OtaUpdate:
      handleOtaUpdate(frame.otaUpdate);
      break;

    case IncomingFrameType::OtaApply:
      if (hasStaged_ && staged_.deploymentId == frame.otaApply.deploymentId) {
        applyUpdate();
      } else if (options_.cliStream) {
        options_.cliStream->println(F("[Atom][OTA] ota.apply ignored: not staged."));
      }
      break;

    case IncomingFrameType::InfoRequest:
      sendRawFrame(buildDeviceInfoFrame(collectInfo(true)));
      break;

    case IncomingFrameType::Presence:
    case IncomingFrameType::Unknown:
      break;
  }
}

void AtomClient::handleConnectedFrame(const IncomingFrame& frame) {
  if (frame.hasDeviceId) {
    hasDeviceId_ = true;
    deviceId_ = frame.deviceId;
  }
  if (frame.hasLimits) {
    limits_ = frame.limits;
    publishBucket_.reset(limits_.publishBurst, limits_.publishPerSecond, millis());
  }
  if (frame.keepaliveS > 0) {
    serverKeepaliveS_ = frame.keepaliveS;
  }
  // Atom answered, so a new image works: confirm it.
  confirmImage();
  int64_t rolledBackId = 0;
  std::string rollbackError;
  if (AtomOTA::loadRollbackReport(rolledBackId, rollbackError) &&
      sendRawFrame(buildOtaStatusFrame(rolledBackId, "failed", 100, rollbackError))) {
    AtomOTA::clearRollbackReport();
  }
  stagedReportSent_.clear();  // tell this connection about a staged update too
  // Particle syncs time on every connect; the connected frame carries the server clock.
  if (frame.serverTimeMs > 0 && setSystemClockMs(frame.serverTimeMs)) {
    timeSyncedLastMs_ = millis();
    timeSyncedUnixMs_ = frame.serverTimeMs;
    fireSystemEvent(particle::time_changed, particle::time_changed_sync);
  }
}

void AtomClient::handleVariableGet(const RequestFrame& request) {
  DeviceValue value;
  const auto bound = variables_.find(request.key);
  if (bound != variables_.end()) {
    value = bound->second.getter();
  } else {
    const auto direct = directVariables_.find(request.key);
    if (direct == directVariables_.end()) {
      sendRawFrame(buildVariableValueFrame(request.requestId, request.key, value,
                                           "unknown variable: " + request.key));
      return;
    }
    value = direct->second;
  }
  if (jsonValueSize(value) > static_cast<size_t>(limits_.maxVariableValue)) {
    sendRawFrame(buildVariableValueFrame(request.requestId, request.key, value,
                                         "value exceeds max_variable_value"));
    return;
  }
  sendRawFrame(buildVariableValueFrame(request.requestId, request.key, value));
}

void AtomClient::handleOtaUpdate(const OtaUpdate& ota) {
  if (!options_.enableOta) {
    startOtaSpan(ota).fail("OTA disabled on device");
    sendRawFrame(buildOtaStatusFrame(ota.deploymentId, "failed", 0, "OTA disabled on device"));
    return;
  }
#ifdef ATOM_OTA_STAGED
  if (ota.deploymentId != 0 && ota.deploymentId == AtomOTA::lastRolledBack()) {
    const char* error = "rolled back: this deployment already rolled back on this device";
    startOtaSpan(ota).fail(error);
    sendRawFrame(buildOtaStatusFrame(ota.deploymentId, "failed", 0, error));
    return;
  }
#endif
  // An installed update waiting for its reboot owns the spare slot: a new download would
  // overwrite the image the bootloader is about to boot.
  if (otaInProgress_ || hasPendingOta_ || otaRebootAtMs_ != 0 || installAwaitingReboot_) {
    startOtaSpan(ota).fail("OTA already in progress");
    sendRawFrame(buildOtaStatusFrame(ota.deploymentId, "failed", 0, "OTA already in progress"));
    return;
  }
  updatesForced_ = ota.force;
  if (hasStaged_ && staged_.deploymentId == ota.deploymentId) {
    // Already downloaded. A forced offer installs it now; otherwise its status is sent again.
    if (ota.force && !staged_.force) {
      staged_.force = true;
      AtomOTA::saveStaged(staged_);
    }
    hasDeferredOta_ = false;
    stagedReportSent_.clear();
    return;
  }
  if (!updatesEnabled_ && !ota.force && !safeMode_) {
    deferredOta_ = ota;
    hasDeferredOta_ = true;
    sendRawFrame(buildOtaStatusFrame(ota.deploymentId, "deferred", 0));
    fireSystemEvent(particle::firmware_update_pending, 0);
    return;
  }
  hasDeferredOta_ = false;
  pendingOta_ = ota;
  hasPendingOta_ = true;
}

void AtomClient::enableUpdates() {
  updatesEnabled_ = true;
  if (hasDeferredOta_ && !otaInProgress_ && !hasPendingOta_) {
    pendingOta_ = deferredOta_;
    hasPendingOta_ = true;
    hasDeferredOta_ = false;
  }
}

particle::UpdateStatus AtomClient::updateStatus() const {
  if (otaInProgress_ || hasPendingOta_ || otaRebootAtMs_ != 0) {
    return particle::UpdateStatus::IN_PROGRESS;
  }
  if (hasDeferredOta_ || hasStaged_) {
    return particle::UpdateStatus::PENDING;
  }
  return wsConnected_ ? particle::UpdateStatus::NOT_AVAILABLE : particle::UpdateStatus::UNKNOWN;
}

// Boards answer the commands the SDK doesn't know here, such as adopt on an atom-nrf gateway. Returns
// false for a command the board doesn't know either; otherwise sets status (done, failed or
// unsupported) and error.
__attribute__((weak)) bool platformCommand(const std::string& command, std::string& status, std::string& error) {
  (void)command;
  (void)status;
  (void)error;
  return false;
}

void AtomClient::handleCommand(const std::string& commandId, const std::string& command) {
  const auto reply = [&](const char* status, const std::string& error = "") {
    sendRawFrame(buildCommandResultFrame(commandId, command, status, error));
  };

  PendingReset kind = PendingReset::None;
  if (command == "vitals") {
    sendVitals();
    reply("done");
    return;
  } else if (command == "setup") {
#ifdef ESP32
    setupRequested_ = true;
    reply("done");
#else
    // Elsewhere the portal is not implemented; opening it would only take the device offline.
    reply("unsupported", "the setup portal is not available on this chip");
#endif
    return;
  } else if (command == "reset") {
    kind = PendingReset::Reset;
  } else if (command == "safe_mode") {
    kind = PendingReset::SafeMode;
  } else if (command == "factory_reset") {
    kind = PendingReset::FactoryReset;
  } else {
    std::string status;
    std::string error;
    if (platformCommand(command, status, error)) {
      reply(status.c_str(), error);
    } else {
      reply("unsupported", "unknown command");
    }
    return;
  }

  // A later command replaces an earlier one that is still waiting.
  if (!pendingResetCommandId_.empty() && pendingResetCommandId_ != commandId) {
    sendRawFrame(buildCommandResultFrame(
        pendingResetCommandId_, pendingResetCommand_, "failed", "replaced by a later command"));
  }
  pendingResetCommandId_ = commandId;
  pendingResetCommand_ = command;
  requestReset(kind);
  if (!resetEnabled_ && !safeMode_) {
    reply("deferred", "resets are disabled on the device");
  }
}

void AtomClient::requestReset(PendingReset kind) {
  // A later command replaces an earlier one; the reset itself runs from loop().
  const bool wasPending = pendingReset_ != PendingReset::None;
  pendingReset_ = kind;
  if (!resetEnabled_ && !safeMode_ && !wasPending) {
    fireSystemEvent(particle::reset_pending, 0);
  }
}

void AtomClient::runPendingReset() {
  const PendingReset kind = pendingReset_;
  pendingReset_ = PendingReset::None;
  if (!pendingResetCommandId_.empty()) {
    // Sent ahead of the goodbye, so it reaches the cloud before the restart.
    sendRawFrame(buildCommandResultFrame(pendingResetCommandId_, pendingResetCommand_, "done"));
    pendingResetCommandId_.clear();
    pendingResetCommand_.clear();
  }
  switch (kind) {
    case PendingReset::Reset:
      restartWith(particle::RESET_REASON_USER, 0, false, "reset");
    case PendingReset::SafeMode:
      enterSafeMode();
      return;
    case PendingReset::FactoryReset:
      factoryReset();
      return;
    case PendingReset::OtaReboot:
      restartWith(particle::RESET_REASON_UPDATE, 0, false, "ota");
    case PendingReset::None:
      return;
  }
}

void AtomClient::handleTime(const RequestFrame& time) {
  if (!time.requestId.empty() && time.requestId != timeRequestId_) {
    return;
  }
  // Half the round trip approximates the time the reply spent in flight.
  const uint32_t now = millis();
  const int64_t unixMs =
      time.unixMs + (timeSyncPending_ ? static_cast<int64_t>(now - timeSyncSentMs_) / 2 : 0);
  timeSyncPending_ = false;
  if (!setSystemClockMs(unixMs)) {
    return;
  }
  timeSyncedLastMs_ = now;
  timeSyncedUnixMs_ = unixMs;
  fireSystemEvent(particle::time_changed, particle::time_changed_sync);
}

void AtomClient::handleLedgerSync(const LedgerSyncFrame& sync) {
  LedgerState* state = findLedger(sync.name);
  if (!state) {
    return;  // only ledgers the application asked for are kept in RAM
  }
  // Unsent local writes are newer than what the cloud has.
  if (!state->hasPending) {
    state->data = sync.data;
  }
  state->scope = sync.scope;
  state->updatedAt = sync.updatedAt;
  state->lastSyncedMs = systemClockMs();
  if (state->onSync) {
    Ledger::SyncCallback cb = state->onSync;
    cb(Ledger(this, sync.name));
  }
}

void AtomClient::handleLedgerAck(const AckFrame& ack) {
  LedgerState* state = findLedger(ack.name);
  if (!state || state->requestId != ack.id) {
    return;
  }
  state->requestId.clear();
  if (state->onAck) {
    Ledger::AckCallback cb = std::move(state->onAck);
    state->onAck = nullptr;
    cb(ack.ok, String(ack.error.c_str()));
  }
}

void AtomClient::runPendingOta(const OtaUpdate& ota) {
  if (!wifi_) {
    return;
  }

  otaInProgress_ = true;
  LEDService::instance().startSignal(LED_SIGNAL_FIRMWARE_UPDATE);
  otaSpan_ = startOtaSpan(ota);
  const AtomConfigData& cfg = wifi_->config();
  otaBeginFired_ = false;
  auto progressCb = [this](const OtaProgress& p) { reportOtaProgress(p); };

#ifdef ATOM_OTA_STAGED
  // The download overwrites the spare partition, so a staged update gives way to the new offer.
  if (hasStaged_) {
    hasStaged_ = false;
    AtomOTA::clearStaged();
  }
  // Runs a few chunks per loop() pass in stepOtaDownload(); the app keeps running meanwhile.
  otaDownload_.start(
      ota,
      std::string(cfg.serverUrl.c_str()),
      std::string(cfg.deviceToken.c_str()),
      progressCb,
      options_.cliStream);
#else
#ifdef ESP8266
  // The download's TLS session needs ~20 KB, which doesn't fit beside the WebSocket's on the
  // ESP8266, so the socket closes for the download. Atom completes the deployment when the device
  // says hello on the new version; a failure is reported after the socket reconnects.
  sendRawFrame(buildOtaStatusFrame(ota.deploymentId, "downloading", 0, ""));
  stopWebSocket();
#endif

  // The download blocks loop() for a while: stop anything that moves first.
  for (size_t i = 0; i < components_.size(); ++i) components_[i]->halt();

  // The ESP8266 copies the new image over the running sketch at reboot, so it installs at once:
  // there is no staging, update policy or fallback.
  const AtomOTA::Result res = AtomOTA::performUpdate(
      ota,
      std::string(cfg.serverUrl.c_str()),
      std::string(cfg.deviceToken.c_str()),
      progressCb,
      options_.cliStream);

  otaInProgress_ = false;
  if (res.ok) {
    // The LED signal stays on through the reboot.
    otaSpan_.ok();
  } else {
    otaSpan_.fail(res.error);
    LEDService::instance().stopSignal(LED_SIGNAL_FIRMWARE_UPDATE);
  }
  otaSpan_.end();

  if (res.ok) {
    if (!resetEnabled_ && !ota.force && !safeMode_) {
      installAwaitingReboot_ = true;
      requestReset(PendingReset::OtaReboot);
      return;
    }
    // Allow loop() to pump WebSocket traffic briefly so the "rebooting" frame flushes
    // over TCP before calling ESP.restart().
    otaRebootAtMs_ = millis() + 500;
    // Send the ota.update span before the reboot clears RAM.
    flushing_ = true;
  }
#endif
}

void AtomClient::reportOtaProgress(const OtaProgress& p) {
  const std::string frame = buildOtaStatusFrame(p.deploymentId, p.status, p.progress, p.error);
  if (!sendRawFrame(frame) && p.status == "failed") {
    pendingOtaStatus_ = frame;
  }
  if (p.status == "downloading") {
    fireSystemEvent(
        particle::firmware_update,
        otaBeginFired_ ? particle::firmware_update_progress : particle::firmware_update_begin);
    otaBeginFired_ = true;
  } else if (p.status == "rebooting") {
    fireSystemEvent(particle::firmware_update, particle::firmware_update_complete);
  } else if (p.status == "failed") {
    fireSystemEvent(particle::firmware_update, particle::firmware_update_failed);
  }
  if (onOtaProgressCb_) {
    onOtaProgressCb_(p);
  }
}

#ifdef ATOM_OTA_STAGED

void AtomClient::stepOtaDownload() {
  const AtomOTA::Download::State state = otaDownload_.step();
  if (state == AtomOTA::Download::State::Running) {
    return;
  }
  otaInProgress_ = false;
  // A staged update waits quietly; the LED shows "updating" again only while installing.
  LEDService::instance().stopSignal(LED_SIGNAL_FIRMWARE_UPDATE);
  if (state == AtomOTA::Download::State::Done) {
    const StagedUpdate staged = otaDownload_.staged();
    AtomOTA::saveStaged(staged);
    otaSpan_.set("ota.partition", staged.partition).ok().end();
    markStaged(staged);
  } else {
    otaSpan_.fail(otaDownload_.error()).end();
  }
  otaDownload_.reset();
}

// Falls back from an image that keeps failing to reach Atom, and picks up an update staged
// before a power cut once its partition still hashes to what was downloaded.
void AtomClient::checkUpdatesAtBoot() {
  const BootCheck boot = AtomOTA::checkBoot(options_.otaMaxUnconfirmedBoots);
  imageUnconfirmed_ = boot.unconfirmed;
  // loop() falls back at otaConfirmTimeoutMs; the system guard covers a sketch that stops calling it.
  const uint32_t timeout = options_.otaConfirmTimeoutMs;
  AtomOTA::setConfirmDeadline(timeout > UINT32_MAX - 30000 ? UINT32_MAX : timeout + 30000);
  if (boot.fallBack) {
    fallBackToPreviousImage(boot.reason);
  }

  StagedUpdate staged;
  if (!AtomOTA::loadStaged(staged)) {
    return;
  }
  if (AtomOTA::verifyStaged(staged)) {
    markStaged(staged);
  } else {
    telemetry_.log(LogLevel::Warn, "staged update no longer verifies; discarded");
    AtomOTA::clearStaged();
  }
}

void AtomClient::fallBackToPreviousImage(const std::string& reason) {
  if (options_.cliStream) {
    options_.cliStream->print(F("[Atom][OTA] Rolling back to the previous firmware: "));
    options_.cliStream->println(reason.c_str());
  }
  // A fallback ignores disableReset(): this image is the problem.
  if (AtomOTA::fallBack(reason)) {
    restartWith(particle::RESET_REASON_UPDATE_ERROR, 0, false, nullptr);
  }
  // Nothing to go back to: keep this image rather than retrying every boot.
  telemetry_.log(LogLevel::Error, "cannot roll back (" + reason + "); keeping this firmware");
  confirmImage();
}

void AtomClient::confirmImage() {
  if (!imageUnconfirmed_) {
    return;
  }
  imageUnconfirmed_ = false;
  AtomOTA::confirmImage();
  telemetry_.log(LogLevel::Info, "firmware " + std::string(options_.firmwareVersion.c_str()) +
                                     " confirmed");
}

void AtomClient::markStaged(const StagedUpdate& staged) {
  staged_ = staged;
  hasStaged_ = true;
  stagedAnnounced_ = false;
  stagedHeld_ = false;
  stagedReportSent_.clear();
  idleSinceMs_ = 0;
}

void AtomClient::runUpdatePolicy(uint32_t now) {
  // Updates disabled after the offer was accepted: hold the staged image and say "deferred",
  // as for an offer that arrives while disabled. enableUpdates() resumes the policy.
  if (!updatesEnabled_ && !staged_.force && !safeMode_) {
    if (!stagedHeld_) {
      stagedHeld_ = true;
      fireSystemEvent(particle::firmware_update_pending, 0);
    }
    if (wsConnected_ && stagedReportSent_ != "deferred" &&
        sendRawFrame(buildOtaStatusFrame(staged_.deploymentId, "deferred", 0))) {
      stagedReportSent_ = "deferred";
    }
    return;
  }
  stagedHeld_ = false;

  std::string reason;
  if (shouldInstallNow(now, reason)) {
    applyUpdate();
    return;
  }
  if (!stagedAnnounced_) {
    stagedAnnounced_ = true;
    if (options_.cliStream) {
      Stream* out = options_.cliStream;
      out->print(F("[Atom][OTA] Update v"));
      out->print(staged_.version.c_str());
      out->print(F(" ready, "));
      out->print(reason.c_str());
      out->println(F("."));
    }
    if (onUpdateReadyCb_) {
      UpdateOffer offer;
      offer.deploymentId = staged_.deploymentId;
      offer.version = staged_.version;
      onUpdateReadyCb_(offer);
      if (!hasStaged_) {
        return;  // the callback installed it
      }
    }
  }
  const std::string report = "staged " + reason;
  if (wsConnected_ && report != stagedReportSent_ &&
      sendRawFrame(buildOtaStatusFrame(staged_.deploymentId, "staged", 100, reason))) {
    stagedReportSent_ = report;
  }
}

bool AtomClient::shouldInstallNow(uint32_t now, std::string& reason) {
  // A forced update overrides the policy, and safe mode has no application to wait for.
  if (staged_.force || safeMode_) {
    return true;
  }
  switch (updatePolicy_.kind()) {
    case UpdatePolicy::Kind::Immediate:
      return true;

    case UpdatePolicy::Kind::WhenIdle: {
      const bool idle = isIdleFn_ && isIdleFn_();
      if (!idle) {
        idleSinceMs_ = 0;
      } else if (idleSinceMs_ == 0) {
        idleSinceMs_ = now == 0 ? 1 : now;
      }
      if (idle && now - idleSinceMs_ >= updatePolicy_.idleMs()) {
        return true;
      }
      reason = "waiting for idle";
      return false;
    }

    case UpdatePolicy::Kind::OnAcknowledge:
      reason = "waiting for acknowledgement";
      return false;

    case UpdatePolicy::Kind::Window: {
      if (systemClockMs() == 0) {
        reason = "outside update window (device time unknown)";
        return false;
      }
      const time_t t = time(nullptr);
      struct tm local;
      localtime_r(&t, &local);
      if (updatePolicy_.windowOpen(local.tm_hour)) {
        return true;
      }
      reason = "outside update window";
      return false;
    }
  }
  return false;
}

bool AtomClient::applyUpdate() {
  if (!hasStaged_ || otaRebootAtMs_ != 0) {
    return false;
  }
  const StagedUpdate staged = staged_;
  hasStaged_ = false;
  hasDeferredOta_ = false;

  OtaProgress p;
  p.deploymentId = staged.deploymentId;
  p.version = staged.version;
  p.progress = 100;
  std::string error;
  if (!AtomOTA::installStaged(staged, error)) {
    AtomOTA::clearStaged();
    p.status = "failed";
    p.error = error;
    reportOtaProgress(p);
    telemetry_.log(LogLevel::Error, "update install failed: " + error);
    return false;
  }

  // The LED signal stays on through the reboot.
  LEDService::instance().startSignal(LED_SIGNAL_FIRMWARE_UPDATE);
  if (options_.cliStream) {
    Stream* out = options_.cliStream;
    out->print(F("[Atom][OTA] Installing v"));
    out->print(staged.version.c_str());
    out->print(F(" from "));
    out->print(staged.partition.c_str());
    out->println(F(". Rebooting..."));
  }
  p.status = "rebooting";
  reportOtaProgress(p);
  if (!resetEnabled_ && !staged.force && !safeMode_) {
    installAwaitingReboot_ = true;
    requestReset(PendingReset::OtaReboot);
    return true;
  }
  // Let loop() flush the "rebooting" frame and pending telemetry before the restart.
  otaRebootAtMs_ = millis() + 500;
  flushing_ = true;
  return true;
}

#else  // Staged updates, update policies and fallback need a spare slot to download into.

void AtomClient::stepOtaDownload() {}
void AtomClient::checkUpdatesAtBoot() {}
void AtomClient::fallBackToPreviousImage(const std::string&) {}
void AtomClient::confirmImage() {}
void AtomClient::markStaged(const StagedUpdate&) {}
void AtomClient::runUpdatePolicy(uint32_t) {}
bool AtomClient::shouldInstallNow(uint32_t, std::string&) {
  return false;
}
bool AtomClient::applyUpdate() {
  return false;
}

#endif  // ATOM_OTA_STAGED

void AtomClient::sendHelloAndResubscribe() {
  HelloFrame hello;
  hello.firmwareVersion = options_.firmwareVersion.c_str();
  hello.variables = directVariables_;
  for (auto& kv : variables_) {
    const DeviceValue current = kv.second.getter();
    kv.second.lastSent = current;
    kv.second.hasLastSent = true;
    hello.variables[kv.first] = current;
  }
  const uint32_t now = millis();
  for (ExposedState& entry : states_) {
    const DeviceValue current = entry.state->value();
    entry.seenRevision = entry.state->revision();
    entry.syncPending = false;
    entry.sent = true;
    entry.lastSent = current;
    entry.lastSentMs = now;
    hello.variables[entry.state->key()] = current;
  }

  hello.functions.reserve(functions_.size());
  for (const auto& kv : functions_) {
    hello.functions.push_back(kv.first);
  }

  hello.info = collectInfo(false);
  hello.system = systemDescription();
  if (wifi_ && wifi_->config().deviceName.length() > 0) {
    hello.system["device_name"] = DeviceValue(wifi_->config().deviceName.c_str());
  }
  if (!helloSentSinceBoot_) {
    hello.resetReason = bootInfo().wireReason;
    hello.resetReasonData = bootInfo().data;
  }
  hello.safeMode = safeMode_;
  hello.components = describeComponents();
  if (sendRawFrame(buildHelloFrame(hello))) {
    helloSentSinceBoot_ = true;
  }
  for (ui::Screen* screen : screens_) {
    screen->connected();
    sendRawFrame(screen->helloFrame());
  }

  if (userKeepaliveS_ > 0) {
    sendRawFrame(buildKeepaliveFrame(userKeepaliveS_));
  }

  for (const auto& sub : subscriptions_) {
    sendRawFrame(buildSubscribeFrame(sub.prefix, sub.fleet));
  }

  for (auto& kv : ledgers_) {
    sendRawFrame(buildLedgerGetFrame(kv.first));
    flushLedger(kv.first, kv.second);
  }

  sendVitals();
  // Unscoped and after the subscriptions, so a follow() hears every fleet on a prefix the sketch
  // also subscribed to for one fleet.
  for (size_t i = 0; i < listeners_.size(); ++i) {
    bool sent = false;
    for (const auto& sub : subscriptions_) {
      sent = sent || (sub.prefix == listeners_[i].prefix && sub.fleet.empty());
    }
    for (size_t k = 0; k < i; ++k) sent = sent || listeners_[k].prefix == listeners_[i].prefix;
    if (!sent) sendRawFrame(buildSubscribeFrame(listeners_[i].prefix));
  }
}

std::map<std::string, DeviceValue> AtomClient::collectInfo(bool withVitals) {
  std::map<std::string, DeviceValue> info;
  const std::string& reason = bootInfo().wireReason;
  if (!reason.empty()) info["reset_reason"] = DeviceValue(reason.c_str());
#if defined(ESP32)
  info["chip"] = DeviceValue(ESP.getChipModel());
  info["chip_revision"] = DeviceValue(static_cast<int>(ESP.getChipRevision()));
  info["cores"] = DeviceValue(static_cast<int>(ESP.getChipCores()));
  info["cpu_mhz"] = DeviceValue(ESP.getCpuFreqMHz());
  info["flash_bytes"] = DeviceValue(ESP.getFlashChipSize());
  info["heap_total"] = DeviceValue(ESP.getHeapSize());
  info["sdk"] = DeviceValue(ESP.getSdkVersion());
#elif defined(ESP8266)
  info["chip"] = DeviceValue("ESP8266");
  info["cpu_mhz"] = DeviceValue(static_cast<int>(ESP.getCpuFreqMHz()));
  info["flash_bytes"] = DeviceValue(ESP.getFlashChipRealSize());
  info["sdk"] = DeviceValue(ESP.getSdkVersion());
#elif defined(__ZEPHYR__)
  info["chip"] = DeviceValue("nRF52840");
  info["cpu_mhz"] = DeviceValue(64);
  info["flash_bytes"] = DeviceValue(static_cast<uint32_t>(1024 * 1024));
  info["heap_total"] = DeviceValue(systemTotalMemory());
#endif
#ifdef ATOM_HAS_WIFI
  info["mac"] = DeviceValue(WiFi.macAddress().c_str());
  if (wifi_ && wifi_->isWiFiConnected()) {
    info["ip"] = DeviceValue(wifi_->localIP().c_str());
    info["ssid"] = DeviceValue(WiFi.SSID().c_str());
  }
#endif
  if (withVitals) {
#if defined(ESP32) || defined(ESP8266) || defined(__ZEPHYR__)
    info["heap_free"] = DeviceValue(systemFreeMemory());
#endif
#ifdef ESP32
    info["heap_min"] = DeviceValue(ESP.getMinFreeHeap());
#endif
    if (wifi_ && wifi_->isWiFiConnected()) {
      info["rssi"] = DeviceValue(static_cast<int>(wifi_->rssi()));
    }
    info["uptime_s"] = DeviceValue(systemUptimeSeconds());
  }
  return info;
}

void AtomClient::syncVariables(bool forceAll) {
  if (!wsConnected_) return;

  for (auto& kv : variables_) {
    const DeviceValue current = kv.second.getter();
    if (forceAll || !kv.second.hasLastSent || current != kv.second.lastSent) {
      kv.second.lastSent = current;
      kv.second.hasLastSent = true;
      // The server rejects oversized values; variable.get reports the error instead.
      if (current.type == ValueType::String &&
          jsonValueSize(current) > static_cast<size_t>(limits_.maxVariableValue)) {
        continue;
      }
      sendRawFrame(buildVariableSetFrame(kv.first, current));
    }
  }
}

void AtomClient::sendVitals() {
  lastVitalsMs_ = millis();
  if (!wsConnected_) return;

  DeviceVitals v;
  v.uptime = systemUptimeSeconds();
  v.memoryFree = systemFreeMemory();
  const uint32_t total = systemTotalMemory();
  if (total > 0) {
    v.memoryTotal = total;
    v.memoryUsed = total > v.memoryFree ? total - v.memoryFree : 0;
  }
  v.resetReason = bootInfo().wireReason;
  v.loopMaxMs = vitalsLoopMaxMs_;
  vitalsLoopMaxMs_ = 0;

  const bool wifiUp = wifi_ && wifi_->isWiFiConnected();
  v.networkStatus = wifiUp ? "connected" : "disconnected";
  v.networkAttempts = wifi_ ? wifi_->connectAttempts() : 0;
  v.networkDisconnects = wifiDisconnects_;
#ifdef ATOM_HAS_WIFI
  if (wifiUp) {
    v.hasSignal = true;
    v.rssi = WiFi.RSSI();
    v.signalStrength = wifiSignalStrength(v.rssi);
    v.signalQuality = wifiSignalQuality(v.rssi);
    v.ip = WiFi.localIP().toString().c_str();
    v.gateway = WiFi.gatewayIP().toString().c_str();
    v.ssid = WiFi.SSID().c_str();
  }
#endif

  v.cloudStatus = "connected";
  v.cloudAttempts = cloudAttempts_;
  v.cloudDisconnects = cloudDisconnects_;
  v.roundTripMs = roundTripMs_;
  v.publishesSent = publishesSent_;
  v.publishesRateLimited = publishesRateLimited_;
  if (powerVitalsCb_) {
    powerVitalsCb_(v.power);
  }
  sendRawFrame(buildVitalsFrame(v));
}

// Particle's device.signal: the status LED cycles through the rainbow over everything else.
class RainbowStatus : public LEDStatus {
 public:
  RainbowStatus() : LEDStatus(LED_PATTERN_CUSTOM, LED_PRIORITY_CRITICAL) {}

 protected:
  void update(uint32_t ticks) override {
    hue_ = (hue_ + ticks) % kCycleMs;
    const uint32_t sector = hue_ * 6 / kCycleMs;
    const uint8_t rise = static_cast<uint8_t>((hue_ * 6 % kCycleMs) * 255 / kCycleMs);
    const uint8_t fall = 255 - rise;
    static const uint8_t kRgb[6][3] = {{2, 1, 0}, {3, 2, 0}, {0, 2, 1}, {0, 3, 2}, {1, 0, 2}, {2, 0, 3}};
    // 0 = off, 1 = rising, 2 = full, 3 = falling
    uint8_t out[3];
    for (int i = 0; i < 3; i++) {
      const uint8_t k = kRgb[sector][i];
      out[i] = k == 0 ? 0 : k == 1 ? rise : k == 2 ? 255 : fall;
    }
    setColor((uint32_t(out[0]) << 16) | (uint32_t(out[1]) << 8) | out[2]);
  }

 private:
  static constexpr uint32_t kCycleMs = 1500;
  uint32_t hue_ = 0;
};

void AtomClient::setSignal(bool on) {
  if (on == signaling_) return;
  signaling_ = on;
  static RainbowStatus rainbow;
  rainbow.setActive(on);
  if (onSignalCb_) onSignalCb_(on);
  fireSystemEvent(particle::signal_status, on ? 1 : 0);
}

void AtomClient::on(system_event_t events, SystemEventHandler handler) {
  if (!handler || events == 0) return;
  systemHandlers_.push_back(SystemHandler{events, std::move(handler)});
}

void AtomClient::on(system_event_t events, std::function<void()> handler) {
  if (!handler) return;
  on(events, [handler](system_event_t, int) { handler(); });
}

void AtomClient::off(system_event_t events) {
  for (SystemHandler& h : systemHandlers_) {
    h.events &= ~events;
  }
  systemHandlers_.erase(
      std::remove_if(
          systemHandlers_.begin(),
          systemHandlers_.end(),
          [](const SystemHandler& h) { return h.events == 0; }),
      systemHandlers_.end());
}

void AtomClient::fireSystemEvent(system_event_t event, int param) {
  // Index loop: a handler may register another handler.
  for (size_t i = 0; i < systemHandlers_.size(); ++i) {
    if (systemHandlers_[i].events & event) {
      SystemEventHandler handler = systemHandlers_[i].handler;
      handler(event, param);
    }
  }
}

void AtomClient::setCloudStatus(int status) {
  if (status == cloudStatus_) return;
  cloudStatus_ = status;
  fireSystemEvent(particle::cloud_status, status);
}

void AtomClient::trackSystemState() {
  const bool portal = wifi_->isPortalActive();
  if (portal != portalWasActive_) {
    portalWasActive_ = portal;
    fireSystemEvent(portal ? particle::setup_begin : particle::setup_end, 0);
  }

  const bool up = wifi_->isWiFiConnected();
  const uint32_t attempts = wifi_->connectAttempts();
  int status = networkStatus_;
  if (up) {
    status = particle::network_status_connected;
  } else if (attempts != seenWifiAttempts_) {
    status = particle::network_status_connecting;
  } else if (networkStatus_ == particle::network_status_connected || networkStatus_ < 0) {
    status = particle::network_status_disconnected;
  }
  seenWifiAttempts_ = attempts;
  if (status != networkStatus_) {
    if (networkStatus_ == particle::network_status_connected) {
      ++wifiDisconnects_;
    }
    networkStatus_ = status;
    fireSystemEvent(particle::network_status, status);
  }
}

void AtomClient::closeCloud(const char* reason, uint32_t sleepSeconds, uint32_t ackWaitMs) {
  if (!wsStarted_) return;
  if (wsConnected_) {
    closing_ = true;
    setCloudStatus(particle::cloud_status_disconnecting);
    const uint32_t start = millis();
    while (wsConnected_ && !pendingAcks_.empty() && millis() - start < ackWaitMs) {
      ws_.loop();
      delay(1);
    }
    if (reason) {
      sendRawFrame(buildGoodbyeFrame(reason, sleepSeconds));
    }
    closing_ = false;
  }
  stopWebSocket();
  // Give the TCP stack a moment to put the goodbye and the close frame on the air.
  delay(50);
}

void AtomClient::restartWith(int reason, uint32_t data, bool safeMode, const char* goodbye) {
  fireSystemEvent(particle::reset, 0);
  closeCloud(goodbye, 0, disconnectOptions_.timeout());
  retainForNextBoot(reason, data, safeMode);
  if (options_.cliStream) {
    options_.cliStream->println(F("[Atom] Restarting..."));
    options_.cliStream->flush();
  }
  delay(100);
#if defined(ESP32) || defined(ESP8266)
  ESP.restart();
#elif defined(__ZEPHYR__)
  sys_reboot(SYS_REBOOT_COLD);
#endif
  for (;;) {
    delay(1000);
  }
}

void AtomClient::reset(uint32_t data) {
  restartWith(particle::RESET_REASON_USER, data, false, "reset");
}

void AtomClient::enterSafeMode() {
  restartWith(particle::RESET_REASON_SAFE_MODE, 0, true, "safe_mode");
}

void AtomClient::factoryReset() {
  closeCloud("reset", 0, disconnectOptions_.timeout());
  if (wifi_) {
    wifi_->clearCredentials();
  }
  restartWith(particle::RESET_REASON_FACTORY_RESET, 0, false, nullptr);
}

SystemSleepResult AtomClient::sleep(const SystemSleepConfiguration& config) {
  using particle::SystemSleepMode;
  using particle::SystemSleepWakeupReason;
  if (!config.valid()) {
    return SystemSleepResult(
        SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_INVALID_ARGUMENT);
  }
  const uint32_t durationMs = config.sleepDuration();
  const uint32_t sleepSeconds = (durationMs + 999) / 1000;
  const bool deep = config.sleepMode() == SystemSleepMode::HIBERNATE;

#if defined(ESP32)
  uint64_t wakeMask = 0;
  int wakeHighCount = 0;
  bool wakeHigh[SystemSleepConfiguration::kMaxGpios] = {};
  for (uint8_t i = 0; i < config.gpioCount(); ++i) {
    const int pin = config.gpioPin(i);
    if (pin < 0 || pin >= 64 || !esp_sleep_is_valid_wakeup_gpio(static_cast<gpio_num_t>(pin))) {
      return SystemSleepResult(
          SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_INVALID_ARGUMENT);
    }
    wakeMask |= 1ULL << pin;
    wakeHigh[i] = wakesOnHigh(pin, config.gpioMode(i));
    if (wakeHigh[i]) ++wakeHighCount;
  }
  // Deep sleep wakes on one level for all pins.
  if (deep && wakeHighCount != 0 && wakeHighCount != config.gpioCount()) {
    return SystemSleepResult(
        SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_INVALID_ARGUMENT);
  }
#if !(defined(SOC_PM_SUPPORT_EXT1_WAKEUP) && SOC_PM_SUPPORT_EXT1_WAKEUP) && \
    !(defined(SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP) && SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP)
  if (deep && wakeMask != 0) {
    return SystemSleepResult(
        SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_NOT_SUPPORTED);
  }
#endif

  closeCloud("sleep", sleepSeconds, disconnectOptions_.timeout());
  WiFi.disconnect(true);
  WiFi.mode(WIFI_OFF);
  if (options_.cliStream) options_.cliStream->flush();

  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  if (durationMs > 0) {
    esp_sleep_enable_timer_wakeup(static_cast<uint64_t>(durationMs) * 1000ULL);
  }

  if (deep) {
    if (wakeMask != 0) {
      const bool high = wakeHighCount > 0;
#if defined(SOC_PM_SUPPORT_EXT1_WAKEUP) && SOC_PM_SUPPORT_EXT1_WAKEUP
      // 0 is ALL_LOW on the ESP32 and ANY_LOW on later chips; the same for one pin.
      esp_sleep_enable_ext1_wakeup(
          wakeMask, high ? ESP_EXT1_WAKEUP_ANY_HIGH : static_cast<esp_sleep_ext1_wakeup_mode_t>(0));
#elif defined(SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP) && SOC_GPIO_SUPPORT_DEEPSLEEP_WAKEUP
      esp_deep_sleep_enable_gpio_wakeup(
          wakeMask, high ? ESP_GPIO_WAKEUP_GPIO_HIGH : ESP_GPIO_WAKEUP_GPIO_LOW);
#endif
    }
    esp_deep_sleep_start();
  }

  for (uint8_t i = 0; i < config.gpioCount(); ++i) {
    gpio_wakeup_enable(
        static_cast<gpio_num_t>(config.gpioPin(i)),
        wakeHigh[i] ? GPIO_INTR_HIGH_LEVEL : GPIO_INTR_LOW_LEVEL);
  }
  if (config.gpioCount() > 0) {
    esp_sleep_enable_gpio_wakeup();
  }
  const esp_err_t err = esp_light_sleep_start();
#if ESP_IDF_VERSION >= ESP_IDF_VERSION_VAL(6, 0, 0)
  const uint32_t causes = esp_sleep_get_wakeup_causes();
  const bool byTimer = causes & (1u << ESP_SLEEP_WAKEUP_TIMER);
  const bool byGpio = causes & (1u << ESP_SLEEP_WAKEUP_GPIO);
#else
  const esp_sleep_wakeup_cause_t cause = esp_sleep_get_wakeup_cause();
  const bool byTimer = cause == ESP_SLEEP_WAKEUP_TIMER;
  const bool byGpio = cause == ESP_SLEEP_WAKEUP_GPIO;
#endif
  int wakePin = -1;
  for (uint8_t i = 0; i < config.gpioCount(); ++i) {
    const gpio_num_t pin = static_cast<gpio_num_t>(config.gpioPin(i));
    if (byGpio && wakePin < 0 &&
        (gpio_get_level(pin) != 0) == wakeHigh[i]) {
      wakePin = config.gpioPin(i);
    }
    gpio_wakeup_disable(pin);
  }
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
  // Wi-Fi and the cloud reconnect from loop().

  if (err != ESP_OK) {
    return SystemSleepResult(
        SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_INVALID_STATE);
  }
  if (byGpio) {
    return SystemSleepResult(SystemSleepWakeupReason::BY_GPIO, wakePin, particle::SYSTEM_ERROR_NONE);
  }
  if (byTimer) {
    return SystemSleepResult(SystemSleepWakeupReason::BY_RTC, -1, particle::SYSTEM_ERROR_NONE);
  }
  return SystemSleepResult(SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_NONE);
#elif defined(ESP8266)
  if (!deep || config.gpioCount() > 0 || durationMs == 0) {
    return SystemSleepResult(
        SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_NOT_SUPPORTED);
  }
  closeCloud("sleep", sleepSeconds, disconnectOptions_.timeout());
  if (options_.cliStream) options_.cliStream->flush();
  ESP.deepSleep(static_cast<uint64_t>(durationMs) * 1000ULL);
  return SystemSleepResult(SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_NONE);
#elif defined(__ZEPHYR__)
  pin_size_t pins[SystemSleepConfiguration::kMaxGpios];
  int modes[SystemSleepConfiguration::kMaxGpios];
  for (uint8_t i = 0; i < config.gpioCount(); ++i) {
    const int pin = config.gpioPin(i);
    if (pin < 0 || pin >= NUM_DIGITAL_PINS) {
      return SystemSleepResult(
          SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_INVALID_ARGUMENT);
    }
    pins[i] = static_cast<pin_size_t>(pin);
    modes[i] = config.gpioMode(i);
  }

  closeCloud("sleep", sleepSeconds, disconnectOptions_.timeout());
  if (options_.cliStream) options_.cliStream->flush();
  // The goodbye still has to cross the mesh or the Argon's ESP32 before the radios go off.
  delay(250);

  // System OFF keeps no timer running, so a timed hibernate sleeps with the radios off and then
  // resets, which is what waking from it looks like on the ESP32.
  if (deep && durationMs == 0) {
    atomHibernate(pins, modes, config.gpioCount());
    return SystemSleepResult(
        SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_INVALID_ARGUMENT);
  }
  int wakePin = -1;
  const int woke = atomSleep(durationMs, pins, modes, config.gpioCount(), &wakePin);
  if (woke < 0) {
    return SystemSleepResult(
        SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_INVALID_ARGUMENT);
  }
  if (deep) {
    retainForNextBoot(particle::RESET_REASON_POWER_MANAGEMENT, 0, false);
    sys_reboot(SYS_REBOOT_COLD);
  }
  // The radios and the cloud reconnect from loop().
  if (woke) {
    return SystemSleepResult(SystemSleepWakeupReason::BY_GPIO, wakePin, particle::SYSTEM_ERROR_NONE);
  }
  return SystemSleepResult(SystemSleepWakeupReason::BY_RTC, -1, particle::SYSTEM_ERROR_NONE);
#else
  (void)sleepSeconds;
  (void)deep;
  return SystemSleepResult(
      SystemSleepWakeupReason::UNKNOWN, -1, particle::SYSTEM_ERROR_NOT_SUPPORTED);
#endif
}

bool AtomClient::sendRawFrame(const std::string& json) {
  if (!wsConnected_) return false;
  return ws_.sendTXT(json.c_str(), json.length());
}

void AtomClient::beginTelemetry() {
  wifiSpan_.end();
  cloudSpan_.end();
  if (!options_.enableTelemetry) {
    telemetry_.begin(Telemetry::Limits(), nullptr, nullptr);
    return;
  }
  Telemetry::Limits limits;
  limits.spans = options_.telemetrySpanCapacity;
  limits.logs = options_.telemetryLogCapacity;
  limits.records = options_.telemetryRecordCapacity;
  telemetry_.begin(limits, []() { return static_cast<uint32_t>(millis()); }, randomWord);

  const String reason = bootInfo().wireReason.c_str();
  String body = "boot firmware " + options_.firmwareVersion;
  TelemetryAttrs attrs;
  attrs.emplace_back("firmware.version", DeviceValue(options_.firmwareVersion.c_str()));
  if (reason.length() > 0) {
    body += ", reset reason " + reason;
    attrs.emplace_back("reset.reason", DeviceValue(reason.c_str()));
  }
  telemetry_.log(LogLevel::Info, body.c_str(), attrs);
  if (scopeEnabled_) startScope();
}

AtomClient& AtomClient::scope() {
  scopeEnabled_ = true;
  if (telemetry_.enabled()) startScope();
  return *this;
}

AtomClient& AtomClient::scope(std::initializer_list<uint8_t> pins) {
  for (uint8_t pin : pins) scope_.watch(pin);
  return scope();
}

void AtomClient::startScope() {
  if (!AtomScope::discovers() && !scope_.watching()) {
    telemetry_.log(LogLevel::Warn, "scope() can't find pins on this chip; list them: scope({2})");
  }
  scope_.begin();
}

void AtomClient::trackWiFiTelemetry() {
  if (!wifi_ || !telemetry_.enabled()) return;
  const bool up = wifi_->isWiFiConnected();
  if (up && !wifiWasUp_ && wifiSpan_.active()) {
#ifdef ATOM_HAS_WIFI
    wifiSpan_.set("wifi.rssi", static_cast<int>(WiFi.RSSI()));
    wifiSpan_.set("wifi.channel", static_cast<int>(WiFi.channel()));
#endif
    wifiSpan_.ok().end();
  } else if (!up && wifiWasUp_) {
    telemetry_.log(LogLevel::Warn, "wifi disconnected");
  }
  wifiWasUp_ = up;

  if (wifi_->isPortalActive()) {
    if (wifiSpan_.active()) wifiSpan_.fail("setup portal started").end();
    return;
  }
  if (!up && !wifiSpan_.active() && AtomConfig::hasWiFiCredentials(wifi_->config())) {
    wifiSpan_ = telemetry_.startSpan("wifi.connect", nullptr, true);
  }
}

void AtomClient::startCloudConnectSpan() {
  if (cloudSpan_.active()) {
    cloudSpan_.fail("restarted").end();
  }
  cloudSpan_ = telemetry_.startSpan("cloud.connect", nullptr, true);
  cloudSpan_.set("server.address", serverHost_);
  cloudSpan_.set("server.port", static_cast<int>(serverPort_));
  cloudSpan_.set("tls", serverTls_);
}

TelemetrySpan AtomClient::startOtaSpan(const OtaUpdate& ota) {
  // Detached: on ESP32 it stays open across loop() passes while the download runs.
  TelemetrySpan span = telemetry_.startSpan("ota.update", &ota.traceparent, true);
  span.set("ota.version", ota.version);
  span.set("ota.size_bytes", DeviceValue(static_cast<long long>(ota.sizeBytes)));
  span.set("ota.deployment_id", DeviceValue(static_cast<long long>(ota.deploymentId)));
  return span;
}

void AtomClient::sampleTelemetry() {
  {
    TelemetryRecord sys = telemetry_.record("sys");
#if defined(ESP32) || defined(ESP8266) || defined(__ZEPHYR__)
    sys.set("heap_free", systemFreeMemory());
#endif
#ifdef ESP32
    sys.set("heap_min", ESP.getMinFreeHeap());
#endif
    if (wifi_ && wifi_->isWiFiConnected()) {
      sys.set("rssi", wifi_->rssi());
    }
    sys.set("uptime_s", systemUptimeSeconds());
    sys.set("loop_max_ms", loopMaxMs_);
    loopMaxMs_ = 0;
    for (const Watch& w : watches_) {
      if (w.channel == "sys") sys.set(w.field.c_str(), w.fn());
    }
  }

  // One record per distinct watch channel, each channel handled at its first appearance.
  for (size_t i = 0; i < watches_.size(); ++i) {
    const std::string& channel = watches_[i].channel;
    if (channel == "sys") continue;
    bool seen = false;
    for (size_t k = 0; k < i && !seen; ++k) {
      seen = watches_[k].channel == channel;
    }
    if (seen) continue;
    TelemetryRecord record = telemetry_.record(channel.c_str());
    for (size_t j = i; j < watches_.size(); ++j) {
      if (watches_[j].channel == channel) {
        record.set(watches_[j].field.c_str(), watches_[j].fn());
      }
    }
  }
}

// Shows the connection state as one system signal, as Particle does, and redraws the LED.
void AtomClient::showStatus() {
  LEDSignal next = LED_SIGNAL_NETWORK_CONNECTED;
  if (wifi_->isPortalActive()) {
    next = LED_SIGNAL_LISTENING_MODE;
  } else if (!AtomConfig::hasWiFiCredentials(wifi_->config())) {
    next = LED_SIGNAL_NETWORK_OFF;
  } else if (!wifi_->isWiFiConnected()) {
    next = LED_SIGNAL_NETWORK_CONNECTING;
  } else if (wsConnected_) {
    next = LED_SIGNAL_CLOUD_CONNECTED;
  } else if (wsStarted_) {
    next = LED_SIGNAL_CLOUD_CONNECTING;
  }
  LEDService& led = LEDService::instance();
  if (next != statusSignal_) {
    if (statusSignal_ != LED_SIGNAL_COUNT) led.stopSignal(statusSignal_);
    led.startSignal(next);
    statusSignal_ = next;
  }
  led.update(millis());
}

// Sends at most one frame per loop() pass so a backlog never stalls the sketch.
void AtomClient::flushTelemetry(uint32_t now) {
  // A buffer half full (a busy scope() or a fast log() loop) flushes early instead of dropping.
  const auto halfFull = [](const TelemetryRing& ring) { return ring.size() * 2 >= ring.capacity(); };
  if (!flushing_) {
    if (now - lastFlushMs_ < options_.telemetryFlushMs && !halfFull(telemetry_.spans()) &&
        !halfFull(telemetry_.logs()) && !halfFull(telemetry_.records())) {
      return;
    }
    flushing_ = true;
    lastFlushMs_ = now;
  }
  TelemetryFrame frame;
  if (!telemetry_.nextFrame(now, options_.telemetryMaxFrameBytes, frame)) {
    flushing_ = false;
    return;
  }
  if (sendRawFrame(frame.json)) {
    telemetry_.ack(frame);
  } else {
    flushing_ = false;
  }
}

}  // namespace atom
