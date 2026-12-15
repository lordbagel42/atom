#ifndef ATOM_PROTOCOL_H
#define ATOM_PROTOCOL_H

#include <cstdint>
#include <limits>
#include <map>
#include <string>
#include <type_traits>
#include <utility>
#include <vector>

namespace atom {

enum class ValueType {
  Null,
  Int,
  Double,
  Bool,
  String
};

struct DeviceValue {
  ValueType type = ValueType::Null;
  int64_t intVal = 0;
  double doubleVal = 0.0;
  bool boolVal = false;
  std::string stringVal;

  DeviceValue() = default;
  DeviceValue(int v) : type(ValueType::Int), intVal(static_cast<int64_t>(v)) {}
  DeviceValue(long v) : type(ValueType::Int), intVal(static_cast<int64_t>(v)) {}
  // long long (not int64_t) so the overload set also compiles on LP64 hosts, where int64_t is long.
  DeviceValue(long long v) : type(ValueType::Int), intVal(static_cast<int64_t>(v)) {}
  DeviceValue(uint32_t v) : type(ValueType::Int), intVal(static_cast<int64_t>(v)) {}
  DeviceValue(float v) : type(ValueType::Double), doubleVal(static_cast<double>(v)) {}
  DeviceValue(double v) : type(ValueType::Double), doubleVal(v) {}
  DeviceValue(bool v) : type(ValueType::Bool), boolVal(v) {}
  DeviceValue(const char* v) : type(ValueType::String), stringVal(v ? v : "") {}
  DeviceValue(std::string v) : type(ValueType::String), stringVal(std::move(v)) {}
  // Arduino String and anything else with c_str().
  template <
      typename S,
      typename = decltype(std::declval<const S&>().c_str()),
      typename = typename std::enable_if<!std::is_same<S, std::string>::value>::type>
  DeviceValue(const S& v) : type(ValueType::String), stringVal(v.c_str()) {}

  // Reads text as a JSON scalar (true, 42, 1.5, "quoted", null). Anything else, such as on, a
  // bare word, or a JSON object, becomes a string holding the text.
  static DeviceValue parse(const std::string& text);
  // Reads text meant as text, such as a name or a PIN: kept exactly as written ("007" stays
  // "007"), except that a JSON string ("quoted") loses its quotes.
  static DeviceValue text(const std::string& raw);

  bool isNull() const { return type == ValueType::Null; }

  // Converts to T, accepting the spellings people send: a bool takes true/false, on/off, yes/no,
  // high/low and 1/0; a number takes "42" or 42.0. Returns false and leaves `out` alone when the
  // value does not convert, so a missing or malformed value never reads as false or 0.
  template <typename T>
  bool to(T& out) const {
    if constexpr (std::is_same<T, bool>::value) {
      return toBool(out);
    } else if constexpr (std::is_integral<T>::value) {
      long long v = 0;
      if (!toInteger(v)) return false;
      if constexpr (std::is_unsigned<T>::value) {
        if (v < 0 || static_cast<unsigned long long>(v) > std::numeric_limits<T>::max()) {
          return false;
        }
      } else {
        if (v < static_cast<long long>(std::numeric_limits<T>::min()) ||
            v > static_cast<long long>(std::numeric_limits<T>::max())) {
          return false;
        }
      }
      out = static_cast<T>(v);
      return true;
    } else if constexpr (std::is_floating_point<T>::value) {
      double v = 0;
      if (!toDouble(v)) return false;
      out = static_cast<T>(v);
      return true;
    } else {
      if (type == ValueType::Null) return false;
      out = T(toText().c_str());
      return true;
    }
  }

  // The value as T, or `fallback` when it does not convert.
  template <typename T>
  T as(T fallback = T()) const {
    to(fallback);
    return fallback;
  }

  // As a person would write it: on stays on, true is true, 1.5 is 1.5. Null is empty.
  std::string toText() const;
  // As JSON: strings are quoted, so parse(toJson()) gives the same value back.
  std::string toJson() const;

  bool operator==(const DeviceValue& other) const;
  bool operator!=(const DeviceValue& other) const { return !(*this == other); }

 private:
  bool toBool(bool& out) const;
  bool toInteger(long long& out) const;
  bool toDouble(double& out) const;
};

// The fields of a JSON object payload, in order: {{"state", "on"}, {"source", "touch"}}.
using Fields = std::vector<std::pair<std::string, DeviceValue>>;

// {"state":"on","source":"touch"}
std::string buildJsonObject(const Fields& fields);

// Reads one field of a JSON payload. `path` names nested fields with dots and array items by
// index ("reading.values.0"); an empty path reads the whole payload, which may also be plain text
// such as "on". Objects and arrays come back as their JSON text. False when the field is missing.
bool readJsonField(const std::string& json, const std::string& path, DeviceValue& out);

// What a component is, sent in device.hello so Atom can show the right controls for it:
//   {"name":"lamp","type":"light","function":"lamp",
//    "states":{"power":"lamp","brightness":"lamp.brightness","color":"lamp.color"},"max":100}
// `states` maps each role to the cloud variable that holds it; `attrs` (unit, min, max, step,
// kind, device class) and `options` are added at the top level.
struct ComponentInfo {
  std::string name;
  std::string type;
  std::string function;
  std::vector<std::pair<std::string, std::string>> states;
  Fields attrs;
  std::vector<std::string> options;

  ComponentInfo& state(const std::string& role, const std::string& key) {
    states.emplace_back(role, key);
    return *this;
  }
  ComponentInfo& attr(const std::string& key, const DeviceValue& value) {
    attrs.emplace_back(key, value);
    return *this;
  }
};

struct ParsedServerURL {
  bool valid = false;
  std::string host;
  uint16_t port = 80;
  bool ssl = false;
  std::string wsPath;
  std::string error;
};

enum class IncomingFrameType {
  Unknown,
  Connected,
  Event,
  FunctionCall,
  Presence,
  Pong,
  Error,
  OtaUpdate,
  InfoRequest,
  VariableGet,
  DeviceSignal,
  DeviceCommand,
  Time,
  LedgerSync,
  LedgerAck,
  PublishAck,
  OtaApply,
  ConnectorResult
};

// Particle's particle::ContentType, with the CoAP content-format numbers as values.
enum class ContentType : uint16_t {
  TEXT = 0,
  JPEG = 22,
  PNG = 23,
  BINARY = 42,
  JSON = 50
};

// Limits from the `connected` frame (docs/protocol.md "Limits"); defaults match the server.
struct ServerLimits {
  int maxEventName = 64;
  int maxEventData = 16384;
  int maxVariableName = 64;
  int maxVariableValue = 1024;
  int maxFunctionName = 64;
  int maxFunctionArg = 1024;
  int maxLedgerData = 16384;
  int publishBurst = 4;
  int publishPerSecond = 1;
};

// W3C trace context carried by server frames: "00-<32 hex trace>-<16 hex span>-<2 hex flags>".
struct TraceParent {
  bool valid = false;
  std::string traceId;   // 32 lowercase hex chars
  std::string parentId;  // 16 lowercase hex chars
  uint8_t flags = 0;
};

struct OtaUpdate {
  int64_t deploymentId = 0;
  std::string version;
  std::string url;
  std::string sha256;
  int64_t sizeBytes = 0;
  bool force = false;
  TraceParent traceparent;
};

// Server -> device "ota.apply": install the staged update with this deployment id now.
struct OtaApplyFrame {
  int64_t deploymentId = 0;
};

struct DeviceEvent {
  int64_t id = 0;
  std::string name;
  std::string data;         // as sent; base64 for binary content types
  std::string contentType;  // MIME type, "text/plain" when the server omits it
  bool hasSourceDeviceId = false;
  int64_t sourceDeviceId = 0;
  std::string sourceName;
  std::string fleet;
  int ttlSeconds = 0;
  bool isPrivate = false;
  std::string publishedAt;

  // One field of the payload, read as described for readJsonField(); null when missing.
  //   event["state"].as<bool>()      event["reading.celsius"].as<float>()
  DeviceValue operator[](const std::string& path) const;
  // The whole payload: a JSON scalar or the plain text published, such as "on".
  DeviceValue value() const { return (*this)[""]; }
  bool has(const std::string& path) const;
  // Sets `out` and returns true only when the field exists and converts to T.
  template <typename T>
  bool read(const std::string& path, T& out) const {
    return (*this)[path].to(out);
  }
};

struct FunctionCallFrame {
  std::string callId;
  std::string name;
  std::string arg;
  TraceParent traceparent;
};

struct PresenceFrame {
  int64_t deviceId = 0;
  std::string uid;
  bool online = false;
};

// variable.get (requestId, key), device.command (requestId = command_id, key = command)
// and time (requestId, unixMs).
struct RequestFrame {
  std::string requestId;
  std::string key;
  int64_t unixMs = 0;
};

struct LedgerSyncFrame {
  std::string name;
  std::string scope;
  std::string data;  // JSON object text
  std::string updatedAt;
};

// publish.ack (id = ack_id, eventId) and ledger.ack (id = request_id, name).
struct AckFrame {
  std::string id;
  std::string name;
  bool ok = false;
  std::string error;
  std::string eventId;
};

// connector.result: what a connector operation answered. `data` is a JSON string's text as is
// and any other JSON value as its JSON text, like DeviceEvent::data; cut to max_bytes when
// `truncated`.
struct ConnectorResult {
  std::string requestId;
  bool ok = false;
  int status = 0;  // the provider's HTTP status, 0 when the call never reached it
  std::string data;
  bool truncated = false;
  std::string error;

  // One field of `data`, read as described for readJsonField(); null when missing.
  //   result["choices.0.message.content"].toText()
  DeviceValue operator[](const std::string& path) const;
};

struct IncomingFrame {
  IncomingFrameType type = IncomingFrameType::Unknown;
  std::string clientId;
  bool hasDeviceId = false;
  int64_t deviceId = 0;
  int64_t serverTimeMs = 0;
  int keepaliveS = 0;
  bool hasLimits = false;
  ServerLimits limits;
  DeviceEvent event;
  FunctionCallFrame functionCall;
  PresenceFrame presence;
  OtaUpdate otaUpdate;
  OtaApplyFrame otaApply;
  RequestFrame request;
  LedgerSyncFrame ledger;
  AckFrame ack;
  ConnectorResult connector;
  bool signal = false;
  std::string errorMessage;
};

struct HelloFrame {
  std::string firmwareVersion;
  std::map<std::string, DeviceValue> variables;
  std::vector<std::string> functions;
  // info: what the console shows under Device info (chip, ip, ...); system: Particle-style
  // describe fields. The server merges both into the device's info.
  std::map<std::string, DeviceValue> info;
  std::map<std::string, DeviceValue> system;
  std::string resetReason;  // empty: omitted (only the first hello after boot carries it)
  uint32_t resetReasonData = 0;
  bool safeMode = false;
  // What the device is made of, so the console can show a control for each part.
  std::vector<ComponentInfo> components;
};

// Optional power source and battery, filled by an application callback.
struct PowerVitals {
  std::string source;  // e.g. "usb_host", "battery"
  bool hasBattery = false;
  double batteryCharge = 0.0;  // percent
  std::string batteryState;    // e.g. "charging", "charged", "discharging"
};

// Snapshot for `device.vitals`. Negative numbers and empty strings are omitted.
struct DeviceVitals {
  int64_t uptime = -1;
  int64_t memoryTotal = -1;
  int64_t memoryUsed = -1;
  int64_t memoryFree = -1;
  std::string resetReason;
  int64_t loopMaxMs = -1;

  bool hasSignal = false;
  int rssi = 0;
  int signalStrength = 0;
  int signalQuality = 0;
  std::string networkStatus;
  int64_t networkAttempts = -1;
  int64_t networkDisconnects = -1;
  std::string ip;
  std::string gateway;
  std::string ssid;

  std::string cloudStatus;
  int64_t cloudAttempts = -1;
  int64_t cloudDisconnects = -1;
  int64_t roundTripMs = -1;
  int64_t publishesSent = -1;
  int64_t publishesRateLimited = -1;

  PowerVitals power;
};

struct PublishFrame {
  std::string name;
  std::string data;  // raw bytes; base64-encoded on the wire for binary content types
  ContentType contentType = ContentType::TEXT;
  int ttl = 0;  // seconds; 0 lets the server pick its default
  std::string fleet;
  bool isPrivate = false;
  std::string ackId;
};

// Particle's publish rate limit: `burst` events at once, refilled at `perSecond`.
class TokenBucket {
 public:
  void reset(int burst, int perSecond, uint32_t nowMs);
  bool take(uint32_t nowMs);

 private:
  int64_t capacityMilli_ = 4000;
  int64_t tokensMilli_ = 4000;
  int64_t refillPerSecond_ = 1;
  uint32_t lastMs_ = 0;
};

// Parses http(s):// or ws(s):// URLs into host, port, ssl, and /api/v1/ws?token=...
ParsedServerURL parseServerUrl(const std::string& serverUrl, const std::string& token);

// Resolves an OTA binary URL (relative path or absolute URL) against the configured server URL.
std::string buildOtaDownloadUrl(const std::string& serverUrl, const std::string& otaUrl);

// Body for POST /api/v1/provisions, which trades a fleet's provisioning key for a device token.
std::string buildProvisionBody(
    const std::string& hardwareId,
    const std::string& name,
    const std::string& platform,
    const std::string& firmwareVersion);

// The device token in a provisioning response, or "" when the body has none.
std::string parseProvisionToken(const std::string& body);

// Body for POST /api/v1/claims (and the node.claim frame), which a board with no token and no
// provisioning key sends until someone claims it. secret is "" on the first poll.
std::string buildClaimBody(
    const std::string& hardwareId,
    const std::string& name,
    const std::string& platform,
    const std::string& firmwareVersion,
    const std::string& secret);

// The answer to a claim poll: a code to show while status is "pending", or the device token once
// it is "claimed". status is "" when the body is neither.
struct ClaimReply {
  std::string status;
  std::string code;
  std::string secret;
  std::string token;
  std::string claimUrl;
  long deviceId = 0;
};

// Reads {"claim":{...},"claim_url":...} from POST /api/v1/claims, or a gateway's node.claim frame.
ClaimReply parseClaimReply(const std::string& body);

// Outgoing frame builders matching Go handlers/ws/ws.go wire protocol.
// info is what the console shows under Device info, such as chip, ip, and reset_reason.
std::string buildHelloFrame(
    const std::map<std::string, DeviceValue>& variables,
    const std::vector<std::string>& functions,
    const std::string& firmwareVersion,
    const std::map<std::string, DeviceValue>& info = {},
    const std::vector<ComponentInfo>& components = {});

// Answers a device.info.request with what the console shows under Device info.
std::string buildDeviceInfoFrame(const std::map<std::string, DeviceValue>& info);

std::string buildSubscribeFrame(const std::string& prefix, const std::string& fleet = "");
std::string buildUnsubscribeFrame(const std::string& prefix);
std::string buildPublishFrame(
    const std::string& name,
    const std::string& data,
    const std::string& fleet = "",
    bool isPrivate = false);
std::string buildVariableSetFrame(const std::string& key, const DeviceValue& value);
std::string buildFunctionResultFrame(
    const std::string& callId,
    int returnValue,
    const std::string& error = "");
// status is deferred | downloading | flashing | staged | rebooting | failed. "staged" means
// downloaded and verified, waiting to install, with the reason in error ("waiting for idle"); a
// fallback to the previous firmware is "failed" with an error starting "rolled back: ".
std::string buildOtaStatusFrame(
    int64_t deploymentId,
    const std::string& status,
    int progress,
    const std::string& error = "");
std::string buildPingFrame();

std::string buildHelloFrame(const HelloFrame& hello);
std::string buildKeepaliveFrame(int seconds);
std::string buildVitalsFrame(const DeviceVitals& vitals);
// reason: sleep | reset | ota | user | safe_mode. sleep_seconds is sent only when > 0.
std::string buildGoodbyeFrame(const std::string& reason, uint32_t sleepSeconds = 0);
std::string buildPublishFrame(const PublishFrame& publish);
// Omits `value` when error is set.
// device.command.result: status is done, deferred, failed or unsupported.
std::string buildCommandResultFrame(
    const std::string& commandId,
    const std::string& command,
    const std::string& status,
    const std::string& error = "");
std::string buildVariableValueFrame(
    const std::string& requestId,
    const std::string& key,
    const DeviceValue& value,
    const std::string& error = "");
std::string buildTimeSyncFrame(const std::string& requestId);
std::string buildLedgerGetFrame(const std::string& name);
// dataJson must be a JSON object; returns "" otherwise. setMode: replace | merge.
std::string buildLedgerSetFrame(
    const std::string& name,
    const std::string& dataJson,
    const std::string& setMode,
    const std::string& requestId = "");

// connector.invoke. argsJson must be a JSON object, or empty for {}; returns "" otherwise.
// max_bytes is sent only when maxBytes > 0 (the server defaults to 1024).
std::string buildConnectorInvokeFrame(
    const std::string& requestId,
    const std::string& operation,
    const std::string& argsJson,
    int maxBytes = 0);

const char* contentTypeMime(ContentType type);
ContentType contentTypeFromMime(const std::string& mime);
// Binary content types travel as base64 in `data`.
bool contentTypeIsBinary(ContentType type);
// Size of `data` on the wire (base64 length for binary types), as the server counts it.
size_t publishDataSize(size_t rawSize, ContentType type);
// "bool", "int", "double", "string", or "" for Null.
const char* variableTypeName(ValueType type);
// Bytes `value` takes when serialized as JSON.
size_t jsonValueSize(const DeviceValue& value);

std::string base64Encode(const uint8_t* data, size_t size);
// Returns false on malformed input.
bool base64Decode(const std::string& in, std::string& out);

// Shallow-merges the top-level keys of patch into base; both must be JSON objects.
// Returns "" if either is not an object.
std::string mergeJsonObjects(const std::string& base, const std::string& patch);
// True if json is a JSON object; returns its compact serialized length in size.
bool jsonObjectSize(const std::string& json, size_t& size);

// Particle-style Wi-Fi signal percentages. Strength maps -100..-50 dBm to 0..100; quality is an
// SNR estimate against a nominal -94 dBm noise floor (ESP chips do not report noise).
int wifiSignalStrength(int rssi);
int wifiSignalQuality(int rssi);

// Parses a W3C traceparent header. Returns false (and out.valid = false) when malformed.
bool parseTraceparent(const std::string& header, TraceParent& out);

// Incoming frame parser matching Go handlers/ws/ws.go wire protocol.
bool parseIncomingFrame(const std::string& json, IncomingFrame& out);

// Prefix matcher mirroring Go eventbus.MatchPrefix.
bool matchEventPrefix(const std::string& prefix, const std::string& name);

}  // namespace atom

#endif  // ATOM_PROTOCOL_H
