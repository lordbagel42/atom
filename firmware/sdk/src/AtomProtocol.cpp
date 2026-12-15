#include "AtomProtocol.h"

#include "AtomJson.h"

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <new>

namespace atom {

// One std::string writer and one char* reader for the whole SDK (see AtomJson.h).
DeserializationError parseJson(JsonDocument& doc, const char* json) {
  return deserializeJson(doc, json);
}

std::string toJson(JsonVariantConst value) {
  std::string out;
  serializeJson(value, out);
  return out;
}

namespace {

std::string trimWhitespace(const std::string& input) {
  size_t start = 0;
  while (start < input.size() && std::isspace(static_cast<unsigned char>(input[start]))) {
    ++start;
  }
  size_t end = input.size();
  while (end > start && std::isspace(static_cast<unsigned char>(input[end - 1]))) {
    --end;
  }
  return input.substr(start, end - start);
}

std::string toLowerAscii(std::string s) {
  std::transform(s.begin(), s.end(), s.begin(), [](unsigned char c) {
    return static_cast<char>(std::tolower(c));
  });
  return s;
}

std::string urlEncode(const std::string& value) {
  std::string encoded;
  encoded.reserve(value.size());
  for (unsigned char c : value) {
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      encoded.push_back(static_cast<char>(c));
    } else {
      char buf[4];
      std::snprintf(buf, sizeof(buf), "%%%02X", c);
      encoded.append(buf);
    }
  }
  return encoded;
}

void writeDeviceValue(JsonVariant dst, const DeviceValue& value) {
  switch (value.type) {
    case ValueType::Null:
      dst.set(nullptr);
      break;
    case ValueType::Int:
      dst.set(value.intVal);
      break;
    case ValueType::Double:
      if (std::isnan(value.doubleVal) || std::isinf(value.doubleVal)) {
        dst.set(0.0);
      } else {
        dst.set(value.doubleVal);
      }
      break;
    case ValueType::Bool:
      dst.set(value.boolVal);
      break;
    case ValueType::String:
      dst.set(value.stringVal);
      break;
  }
}

// Out of line so each field read in parseIncomingFrame is a call, not an inlined lookup.
const char* str(JsonObjectConst obj, const char* key, const char* fallback = "") {
  return obj[key] | fallback;
}

int64_t i64(JsonObjectConst obj, const char* key) {
  return obj[key] | static_cast<int64_t>(0);
}

int i32(JsonObjectConst obj, const char* key, int fallback = 0) {
  return obj[key] | fallback;
}

bool flag(JsonObjectConst obj, const char* key) {
  return obj[key] | false;
}

// A string value as is, anything else (an object, a number) as its JSON text.
std::string textOrJson(JsonVariantConst v) {
  if (v.is<const char*>()) return v.as<const char*>();
  if (v.isNull()) return "";
  return toJson(v);
}

// IDs are strings on the wire; accept numbers too so a server change cannot silently drop replies.
std::string idString(JsonVariantConst v) {
  return textOrJson(v);
}

}  // namespace

bool DeviceValue::operator==(const DeviceValue& other) const {
  if (type != other.type) {
    return false;
  }
  switch (type) {
    case ValueType::Null:
      return true;
    case ValueType::Int:
      return intVal == other.intVal;
    case ValueType::Double:
      return std::fabs(doubleVal - other.doubleVal) < 1e-6;
    case ValueType::Bool:
      return boolVal == other.boolVal;
    case ValueType::String:
      return stringVal == other.stringVal;
  }
  return false;
}

namespace {

DeviceValue fromJson(JsonVariantConst v) {
  if (v.isNull()) return DeviceValue();
  if (v.is<bool>()) return DeviceValue(v.as<bool>());
  if (v.is<long long>()) return DeviceValue(v.as<long long>());
  if (v.is<double>()) return DeviceValue(v.as<double>());
  if (v.is<const char*>()) return DeviceValue(v.as<const char*>());
  return DeviceValue(atom::toJson(v));
}

// Whole-string numbers only, so "12abc" and "" are not numbers.
bool parseWholeInteger(const std::string& text, long long& out) {
  if (text.empty()) return false;
  char* end = nullptr;
  errno = 0;
  const long long v = std::strtoll(text.c_str(), &end, 10);
  if (errno != 0 || end == text.c_str() || *end != '\0') return false;
  out = v;
  return true;
}

bool parseWholeDouble(const std::string& text, double& out) {
  if (text.empty()) return false;
  char* end = nullptr;
  const double v = std::strtod(text.c_str(), &end);
  if (end == text.c_str() || *end != '\0' || !std::isfinite(v)) return false;
  out = v;
  return true;
}

}  // namespace

DeviceValue DeviceValue::parse(const std::string& text) {
  const std::string t = trimWhitespace(text);
  if (t == "true") return DeviceValue(true);
  if (t == "false") return DeviceValue(false);
  if (t == "null") return DeviceValue();
  long long i = 0;
  if (parseWholeInteger(t, i)) return DeviceValue(i);
  double d = 0;
  if (parseWholeDouble(t, d)) return DeviceValue(d);
  if (t.size() >= 2 && t.front() == '"' && t.back() == '"') {
    JsonDocument doc;
    if (!parseJson(doc, t.c_str()) && doc.is<const char*>()) {
      return DeviceValue(doc.as<const char*>());
    }
  }
  return DeviceValue(text);
}

DeviceValue DeviceValue::text(const std::string& raw) {
  const std::string t = trimWhitespace(raw);
  if (t.size() >= 2 && t.front() == '"' && t.back() == '"') return parse(t);
  return DeviceValue(raw);
}

bool DeviceValue::toBool(bool& out) const {
  switch (type) {
    case ValueType::Bool:
      out = boolVal;
      return true;
    case ValueType::Int:
      if (intVal != 0 && intVal != 1) return false;
      out = intVal == 1;
      return true;
    case ValueType::Double:
      if (doubleVal != 0.0 && doubleVal != 1.0) return false;
      out = doubleVal == 1.0;
      return true;
    case ValueType::String: {
      const std::string s = toLowerAscii(trimWhitespace(stringVal));
      if (s == "on" || s == "true" || s == "1" || s == "yes" || s == "high") {
        out = true;
        return true;
      }
      if (s == "off" || s == "false" || s == "0" || s == "no" || s == "low") {
        out = false;
        return true;
      }
      return false;
    }
    case ValueType::Null:
      break;
  }
  return false;
}

bool DeviceValue::toInteger(long long& out) const {
  switch (type) {
    case ValueType::Int:
      out = intVal;
      return true;
    case ValueType::Bool:
      out = boolVal ? 1 : 0;
      return true;
    case ValueType::Double:
      if (!std::isfinite(doubleVal) || doubleVal != std::trunc(doubleVal) ||
          std::fabs(doubleVal) > 9.0e18) {
        return false;
      }
      out = static_cast<long long>(doubleVal);
      return true;
    case ValueType::String: {
      const std::string s = trimWhitespace(stringVal);
      if (parseWholeInteger(s, out)) return true;
      double d = 0;
      return parseWholeDouble(s, d) && DeviceValue(d).toInteger(out);
    }
    case ValueType::Null:
      break;
  }
  return false;
}

bool DeviceValue::toDouble(double& out) const {
  switch (type) {
    case ValueType::Int:
      out = static_cast<double>(intVal);
      return true;
    case ValueType::Double:
      out = doubleVal;
      return true;
    case ValueType::Bool:
      out = boolVal ? 1.0 : 0.0;
      return true;
    case ValueType::String:
      return parseWholeDouble(trimWhitespace(stringVal), out);
    case ValueType::Null:
      break;
  }
  return false;
}

std::string DeviceValue::toText() const {
  char buf[32];
  switch (type) {
    case ValueType::Null:
      return "";
    case ValueType::Int:
      std::snprintf(buf, sizeof(buf), "%lld", static_cast<long long>(intVal));
      return buf;
    case ValueType::Double:
      std::snprintf(buf, sizeof(buf), "%.9g", doubleVal);
      return buf;
    case ValueType::Bool:
      return boolVal ? "true" : "false";
    case ValueType::String:
      return stringVal;
  }
  return "";
}

std::string DeviceValue::toJson() const {
  JsonDocument doc;
  writeDeviceValue(doc.to<JsonVariant>(), *this);
  return atom::toJson(doc);
}

std::string buildJsonObject(const Fields& fields) {
  JsonDocument doc;
  doc.to<JsonObject>();
  for (const auto& field : fields) {
    writeDeviceValue(doc[field.first].to<JsonVariant>(), field.second);
  }
  return toJson(doc);
}

bool readJsonField(const std::string& json, const std::string& path, DeviceValue& out) {
  if (path.empty()) {
    if (trimWhitespace(json).empty()) return false;
    out = DeviceValue::parse(json);
    return true;
  }
  JsonDocument doc;
  if (parseJson(doc, json.c_str())) return false;
  JsonVariantConst cur = doc.as<JsonVariantConst>();
  // A key that itself contains dots wins over the nested reading.
  if (cur.is<JsonObjectConst>() && cur[path.c_str()].is<JsonVariantConst>()) {
    out = fromJson(cur[path.c_str()]);
    return true;
  }
  size_t start = 0;
  while (start <= path.size()) {
    const size_t dot = path.find('.', start);
    const std::string part = path.substr(start, dot == std::string::npos ? std::string::npos : dot - start);
    if (cur.is<JsonObjectConst>()) {
      JsonObjectConst obj = cur.as<JsonObjectConst>();
      if (!obj[part.c_str()].is<JsonVariantConst>()) return false;
      cur = obj[part.c_str()];
    } else if (cur.is<JsonArrayConst>()) {
      long long index = 0;
      JsonArrayConst arr = cur.as<JsonArrayConst>();
      if (!parseWholeInteger(part, index) || index < 0 || static_cast<size_t>(index) >= arr.size()) {
        return false;
      }
      cur = arr[static_cast<size_t>(index)];
    } else {
      return false;
    }
    if (dot == std::string::npos) break;
    start = dot + 1;
  }
  out = fromJson(cur);
  return true;
}

DeviceValue DeviceEvent::operator[](const std::string& path) const {
  DeviceValue v;
  return readJsonField(data, path, v) ? v : DeviceValue();
}

bool DeviceEvent::has(const std::string& path) const {
  DeviceValue v;
  return readJsonField(data, path, v);
}

DeviceValue ConnectorResult::operator[](const std::string& path) const {
  DeviceValue v;
  return readJsonField(data, path, v) ? v : DeviceValue();
}

ParsedServerURL parseServerUrl(const std::string& serverUrl, const std::string& token) {
  ParsedServerURL result;
  std::string raw = trimWhitespace(serverUrl);
  if (raw.empty()) {
    result.error = "server URL is empty";
    return result;
  }

  std::string scheme = "http";
  size_t pos = raw.find("://");
  std::string remainder = raw;
  if (pos != std::string::npos) {
    scheme = toLowerAscii(raw.substr(0, pos));
    remainder = raw.substr(pos + 3);
  }

  if (scheme == "https" || scheme == "wss") {
    result.ssl = true;
    result.port = 443;
  } else if (scheme == "http" || scheme == "ws") {
    result.ssl = false;
    result.port = 80;
  } else {
    result.error = "unsupported URL scheme: " + scheme;
    return result;
  }

  size_t pathStart = remainder.find('/');
  std::string authority = (pathStart == std::string::npos) ? remainder : remainder.substr(0, pathStart);
  std::string basePath = (pathStart == std::string::npos) ? "" : remainder.substr(pathStart);

  // Strip query/fragment from basePath if present.
  size_t queryPos = basePath.find_first_of("?#");
  if (queryPos != std::string::npos) {
    basePath = basePath.substr(0, queryPos);
  }
  while (!basePath.empty() && basePath.back() == '/') {
    basePath.pop_back();
  }

  if (authority.empty()) {
    result.error = "missing host in server URL";
    return result;
  }

  // Handle optional IPv6 bracketed host or host:port.
  std::string host;
  std::string portStr;
  if (authority.front() == '[') {
    size_t closeBracket = authority.find(']');
    if (closeBracket == std::string::npos) {
      result.error = "malformed IPv6 host";
      return result;
    }
    host = authority.substr(1, closeBracket - 1);
    if (closeBracket + 1 < authority.size()) {
      if (authority[closeBracket + 1] != ':') {
        result.error = "unexpected characters after IPv6 host";
        return result;
      }
      portStr = authority.substr(closeBracket + 2);
    }
  } else {
    size_t colonPos = authority.rfind(':');
    if (colonPos != std::string::npos) {
      host = authority.substr(0, colonPos);
      portStr = authority.substr(colonPos + 1);
    } else {
      host = authority;
    }
  }

  if (host.empty()) {
    result.error = "empty host in server URL";
    return result;
  }

  if (!portStr.empty()) {
    long parsedPort = 0;
    for (char c : portStr) {
      if (!std::isdigit(static_cast<unsigned char>(c))) {
        result.error = "invalid port: " + portStr;
        return result;
      }
      parsedPort = parsedPort * 10 + (c - '0');
      if (parsedPort > 65535) {
        result.error = "port out of range: " + portStr;
        return result;
      }
    }
    if (parsedPort <= 0) {
      result.error = "port must be positive";
      return result;
    }
    result.port = static_cast<uint16_t>(parsedPort);
  }

  result.host = host;

  // Avoid duplicating /api/v1/ws if caller already included it.
  constexpr const char* kWsSuffix = "/api/v1/ws";
  std::string wsEndpoint;
  if (basePath.size() >= 10 &&
      basePath.compare(basePath.size() - 10, 10, kWsSuffix) == 0) {
    wsEndpoint = basePath;
  } else {
    wsEndpoint = basePath + kWsSuffix;
  }

  if (!token.empty()) {
    result.wsPath = wsEndpoint + "?token=" + urlEncode(token);
  } else {
    result.wsPath = wsEndpoint;
  }

  result.valid = true;
  return result;
}

std::string buildProvisionBody(
    const std::string& hardwareId,
    const std::string& name,
    const std::string& platform,
    const std::string& firmwareVersion) {
  JsonDocument doc;
  doc["hardware_id"] = hardwareId;
  if (!name.empty()) doc["name"] = name;
  if (!platform.empty()) doc["platform"] = platform;
  if (!firmwareVersion.empty()) doc["firmware_version"] = firmwareVersion;
  return toJson(doc);
}

std::string parseProvisionToken(const std::string& body) {
  JsonDocument doc;
  if (parseJson(doc, body.c_str())) return "";
  const char* token = doc["token"] | "";
  return token;
}

std::string buildClaimBody(
    const std::string& hardwareId,
    const std::string& name,
    const std::string& platform,
    const std::string& firmwareVersion,
    const std::string& secret) {
  JsonDocument doc;
  doc["hardware_id"] = hardwareId;
  if (!secret.empty()) doc["secret"] = secret;
  if (!name.empty()) doc["name"] = name;
  if (!platform.empty()) doc["platform"] = platform;
  if (!firmwareVersion.empty()) doc["firmware_version"] = firmwareVersion;
  return toJson(doc);
}

ClaimReply parseClaimReply(const std::string& body) {
  ClaimReply reply;
  JsonDocument doc;
  if (parseJson(doc, body.c_str())) return reply;
  JsonVariantConst root = doc.as<JsonVariantConst>();
  JsonVariantConst claim = root["claim"].is<JsonObjectConst>() ? root["claim"] : root;
  const std::string status = claim["status"] | "";
  if (status != "pending" && status != "claimed") return reply;
  reply.status = status;
  reply.code = claim["code"] | "";
  reply.secret = claim["secret"] | "";
  reply.token = claim["token"] | "";
  reply.claimUrl = doc["claim_url"] | "";
  reply.deviceId = claim["device_id"] | 0L;
  if (reply.status == "claimed" && reply.token.empty()) reply.status.clear();
  return reply;
}

std::string buildOtaDownloadUrl(const std::string& serverUrl, const std::string& otaUrl) {
  std::string target = trimWhitespace(otaUrl);
  if (target.empty()) {
    return "";
  }

  std::string lowerTarget = toLowerAscii(target);
  if (lowerTarget.compare(0, 7, "http://") == 0 ||
      lowerTarget.compare(0, 8, "https://") == 0) {
    return target;
  }

  const ParsedServerURL parsed = parseServerUrl(serverUrl, "");
  if (!parsed.valid) {
    return "";
  }

  std::string base = parsed.ssl ? "https://" : "http://";
  const bool isIpv6 = parsed.host.find(':') != std::string::npos;
  if (isIpv6) {
    base += "[" + parsed.host + "]";
  } else {
    base += parsed.host;
  }

  const bool defaultPort =
      (parsed.ssl && parsed.port == 443) || (!parsed.ssl && parsed.port == 80);
  if (!defaultPort) {
    base += ":" + std::to_string(parsed.port);
  }

  // Extract any basePath before /api/v1/ws from parsed.wsPath.
  std::string basePath;
  constexpr const char* kWsSuffix = "/api/v1/ws";
  const size_t suffixPos = parsed.wsPath.rfind(kWsSuffix);
  if (suffixPos != std::string::npos) {
    basePath = parsed.wsPath.substr(0, suffixPos);
  }
  while (!basePath.empty() && basePath.back() == '/') {
    basePath.pop_back();
  }

  if (target.front() != '/') {
    target.insert(target.begin(), '/');
  }

  return base + basePath + target;
}

std::string buildHelloFrame(
    const std::map<std::string, DeviceValue>& variables,
    const std::vector<std::string>& functions,
    const std::string& firmwareVersion,
    const std::map<std::string, DeviceValue>& info,
    const std::vector<ComponentInfo>& components) {
  HelloFrame hello;
  hello.variables = variables;
  hello.functions = functions;
  hello.firmwareVersion = firmwareVersion;
  hello.info = info;
  hello.components = components;
  return buildHelloFrame(hello);
}

std::string buildHelloFrame(const HelloFrame& hello) {
  JsonDocument doc;
  doc["type"] = "device.hello";

  if (!hello.firmwareVersion.empty()) {
    doc["firmware_version"] = hello.firmwareVersion;
  }

  JsonObject varsObj = doc["variables"].to<JsonObject>();
  JsonObject typesObj = doc["variable_types"].to<JsonObject>();
  for (const auto& kv : hello.variables) {
    writeDeviceValue(varsObj[kv.first].to<JsonVariant>(), kv.second);
    const char* typeName = variableTypeName(kv.second.type);
    if (*typeName) {
      typesObj[kv.first] = typeName;
    }
  }

  JsonArray funcsArr = doc["functions"].to<JsonArray>();
  for (const auto& fn : hello.functions) {
    funcsArr.add(fn);
  }

  if (!hello.info.empty()) {
    JsonObject infoObj = doc["info"].to<JsonObject>();
    for (const auto& kv : hello.info) {
      writeDeviceValue(infoObj[kv.first].to<JsonVariant>(), kv.second);
    }
  }
  if (!hello.system.empty()) {
    JsonObject sys = doc["system"].to<JsonObject>();
    for (const auto& kv : hello.system) {
      writeDeviceValue(sys[kv.first].to<JsonVariant>(), kv.second);
    }
  }
  if (!hello.resetReason.empty()) {
    doc["reset_reason"] = hello.resetReason;
    if (hello.resetReasonData != 0) {
      doc["reset_reason_data"] = hello.resetReasonData;
    }
  }
  if (hello.safeMode) {
    doc["safe_mode"] = true;
  }

  if (!hello.components.empty()) {
    JsonArray list = doc["components"].to<JsonArray>();
    for (const ComponentInfo& c : hello.components) {
      JsonObject obj = list.add<JsonObject>();
      obj["name"] = c.name;
      obj["type"] = c.type;
      if (!c.function.empty()) obj["function"] = c.function;
      JsonObject states = obj["states"].to<JsonObject>();
      for (const auto& s : c.states) states[s.first] = s.second;
      for (const auto& a : c.attrs) writeDeviceValue(obj[a.first].to<JsonVariant>(), a.second);
      if (!c.options.empty()) {
        JsonArray options = obj["options"].to<JsonArray>();
        for (const auto& o : c.options) options.add(o);
      }
    }
  }

  return toJson(doc);
}

std::string buildDeviceInfoFrame(const std::map<std::string, DeviceValue>& info) {
  JsonDocument doc;
  doc["type"] = "device.info";
  JsonObject infoObj = doc["info"].to<JsonObject>();
  for (const auto& kv : info) {
    writeDeviceValue(infoObj[kv.first].to<JsonVariant>(), kv.second);
  }
  return toJson(doc);
}

std::string buildKeepaliveFrame(int seconds) {
  JsonDocument doc;
  doc["type"] = "keepalive";
  doc["seconds"] = seconds;
  return toJson(doc);
}

std::string buildVitalsFrame(const DeviceVitals& v) {
  JsonDocument doc;
  doc["type"] = "device.vitals";
  JsonObject vitals = doc["vitals"].to<JsonObject>();

  auto setInt = [](JsonObject obj, const char* key, int64_t value) {
    if (value >= 0) obj[key] = value;
  };
  auto setStr = [](JsonObject obj, const char* key, const std::string& value) {
    if (!value.empty()) obj[key] = value;
  };
  auto pruneEmpty = [](JsonObject parent, const char* key) {
    if (parent[key].size() == 0) parent.remove(key);
  };

  JsonObject system = vitals["system"].to<JsonObject>();
  setInt(system, "uptime", v.uptime);
  JsonObject memory = system["memory"].to<JsonObject>();
  setInt(memory, "total", v.memoryTotal);
  setInt(memory, "used", v.memoryUsed);
  setInt(memory, "free", v.memoryFree);
  pruneEmpty(system, "memory");
  setStr(system, "reset_reason", v.resetReason);
  setInt(system, "loop_max_ms", v.loopMaxMs);
  pruneEmpty(vitals, "system");

  JsonObject network = vitals["network"].to<JsonObject>();
  if (v.hasSignal) {
    JsonObject signal = network["signal"].to<JsonObject>();
    signal["at"] = "Wi-Fi";
    signal["rssi"] = v.rssi;
    signal["strength"] = v.signalStrength;
    signal["quality"] = v.signalQuality;
  }
  JsonObject netConn = network["connection"].to<JsonObject>();
  setStr(netConn, "status", v.networkStatus);
  setInt(netConn, "attempts", v.networkAttempts);
  setInt(netConn, "disconnects", v.networkDisconnects);
  pruneEmpty(network, "connection");
  JsonObject ip = network["ip"].to<JsonObject>();
  setStr(ip, "address", v.ip);
  setStr(ip, "gateway", v.gateway);
  pruneEmpty(network, "ip");
  setStr(network, "ssid", v.ssid);
  pruneEmpty(vitals, "network");

  JsonObject cloud = vitals["cloud"].to<JsonObject>();
  JsonObject cloudConn = cloud["connection"].to<JsonObject>();
  setStr(cloudConn, "status", v.cloudStatus);
  setInt(cloudConn, "attempts", v.cloudAttempts);
  setInt(cloudConn, "disconnects", v.cloudDisconnects);
  pruneEmpty(cloud, "connection");
  if (v.roundTripMs >= 0) {
    cloud["coap"]["round_trip"] = v.roundTripMs;
  }
  JsonObject publishes = cloud["publishes"].to<JsonObject>();
  setInt(publishes, "sent", v.publishesSent);
  setInt(publishes, "rate_limited", v.publishesRateLimited);
  pruneEmpty(cloud, "publishes");
  pruneEmpty(vitals, "cloud");

  if (!v.power.source.empty() || v.power.hasBattery) {
    JsonObject power = vitals["power"].to<JsonObject>();
    setStr(power, "source", v.power.source);
    if (v.power.hasBattery) {
      JsonObject battery = power["battery"].to<JsonObject>();
      battery["charge"] = v.power.batteryCharge;
      setStr(battery, "state", v.power.batteryState);
    }
  }

  return toJson(doc);
}

std::string buildGoodbyeFrame(const std::string& reason, uint32_t sleepSeconds) {
  JsonDocument doc;
  doc["type"] = "device.goodbye";
  doc["reason"] = reason;
  if (sleepSeconds > 0) {
    doc["sleep_seconds"] = sleepSeconds;
  }
  return toJson(doc);
}

std::string buildPublishFrame(const PublishFrame& p) {
  JsonDocument doc;
  doc["type"] = "publish";
  doc["name"] = p.name;
  if (contentTypeIsBinary(p.contentType)) {
    doc["data"] = base64Encode(reinterpret_cast<const uint8_t*>(p.data.data()), p.data.size());
  } else {
    doc["data"] = p.data;
  }
  doc["content_type"] = contentTypeMime(p.contentType);
  if (p.ttl > 0) {
    doc["ttl"] = p.ttl;
  }
  if (!p.fleet.empty()) {
    doc["fleet"] = p.fleet;
  }
  if (p.isPrivate) {
    doc["private"] = true;
  }
  if (!p.ackId.empty()) {
    doc["ack_id"] = p.ackId;
  }
  return toJson(doc);
}

std::string buildCommandResultFrame(
    const std::string& commandId,
    const std::string& command,
    const std::string& status,
    const std::string& error) {
  JsonDocument doc;
  doc["type"] = "device.command.result";
  doc["command_id"] = commandId;
  doc["command"] = command;
  doc["status"] = status;
  if (!error.empty()) {
    doc["error"] = error;
  }
  return toJson(doc);
}

std::string buildVariableValueFrame(
    const std::string& requestId,
    const std::string& key,
    const DeviceValue& value,
    const std::string& error) {
  JsonDocument doc;
  doc["type"] = "variable.value";
  doc["request_id"] = requestId;
  doc["key"] = key;
  if (error.empty()) {
    writeDeviceValue(doc["value"].to<JsonVariant>(), value);
  } else {
    doc["error"] = error;
  }
  return toJson(doc);
}

std::string buildTimeSyncFrame(const std::string& requestId) {
  JsonDocument doc;
  doc["type"] = "time.sync";
  doc["request_id"] = requestId;
  return toJson(doc);
}

std::string buildLedgerGetFrame(const std::string& name) {
  JsonDocument doc;
  doc["type"] = "ledger.get";
  doc["name"] = name;
  return toJson(doc);
}

std::string buildLedgerSetFrame(
    const std::string& name,
    const std::string& dataJson,
    const std::string& setMode,
    const std::string& requestId) {
  JsonDocument doc;
  doc["type"] = "ledger.set";
  doc["name"] = name;
  JsonDocument data;
  if (parseJson(data, dataJson.c_str()) || !data.is<JsonObject>()) {
    return "";
  }
  doc["data"] = data;
  doc["set_mode"] = setMode.empty() ? "replace" : setMode;
  if (!requestId.empty()) {
    doc["request_id"] = requestId;
  }
  return toJson(doc);
}

std::string buildConnectorInvokeFrame(
    const std::string& requestId,
    const std::string& operation,
    const std::string& argsJson,
    int maxBytes) {
  JsonDocument doc;
  doc["type"] = "connector.invoke";
  doc["request_id"] = requestId;
  doc["operation"] = operation;
  if (argsJson.empty()) {
    doc["args"].to<JsonObject>();
  } else {
    JsonDocument args;
    if (parseJson(args, argsJson.c_str()) || !args.is<JsonObject>()) {
      return "";
    }
    doc["args"] = args;
  }
  if (maxBytes > 0) {
    doc["max_bytes"] = maxBytes;
  }
  return toJson(doc);
}

const char* contentTypeMime(ContentType type) {
  switch (type) {
    case ContentType::JSON:
      return "application/json";
    case ContentType::BINARY:
      return "application/octet-stream";
    case ContentType::JPEG:
      return "image/jpeg";
    case ContentType::PNG:
      return "image/png";
    case ContentType::TEXT:
      break;
  }
  return "text/plain";
}

ContentType contentTypeFromMime(const std::string& mime) {
  // Ignore parameters such as "; charset=utf-8".
  const std::string base = toLowerAscii(trimWhitespace(mime.substr(0, mime.find(';'))));
  if (base == "application/json") return ContentType::JSON;
  if (base == "application/octet-stream") return ContentType::BINARY;
  if (base == "image/jpeg") return ContentType::JPEG;
  if (base == "image/png") return ContentType::PNG;
  return ContentType::TEXT;
}

bool contentTypeIsBinary(ContentType type) {
  return type == ContentType::BINARY || type == ContentType::JPEG || type == ContentType::PNG;
}

size_t publishDataSize(size_t rawSize, ContentType type) {
  return contentTypeIsBinary(type) ? ((rawSize + 2) / 3) * 4 : rawSize;
}

const char* variableTypeName(ValueType type) {
  switch (type) {
    case ValueType::Bool:
      return "bool";
    case ValueType::Int:
      return "int";
    case ValueType::Double:
      return "double";
    case ValueType::String:
      return "string";
    case ValueType::Null:
      break;
  }
  return "";
}

size_t jsonValueSize(const DeviceValue& value) {
  JsonDocument doc;
  writeDeviceValue(doc["v"].to<JsonVariant>(), value);
  return toJson(doc["v"]).size();
}

std::string base64Encode(const uint8_t* data, size_t size) {
  static constexpr char kAlphabet[] =
      "ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789+/";
  std::string out;
  out.reserve(((size + 2) / 3) * 4);
  for (size_t i = 0; i < size; i += 3) {
    const uint32_t b0 = data[i];
    const uint32_t b1 = i + 1 < size ? data[i + 1] : 0;
    const uint32_t b2 = i + 2 < size ? data[i + 2] : 0;
    const uint32_t triple = (b0 << 16) | (b1 << 8) | b2;
    out.push_back(kAlphabet[(triple >> 18) & 0x3F]);
    out.push_back(kAlphabet[(triple >> 12) & 0x3F]);
    out.push_back(i + 1 < size ? kAlphabet[(triple >> 6) & 0x3F] : '=');
    out.push_back(i + 2 < size ? kAlphabet[triple & 0x3F] : '=');
  }
  return out;
}

bool base64Decode(const std::string& in, std::string& out) {
  out.clear();
  out.reserve((in.size() / 4) * 3);
  uint32_t buffer = 0;
  int bits = 0;
  size_t padding = 0;
  for (char c : in) {
    int value;
    if (c >= 'A' && c <= 'Z') value = c - 'A';
    else if (c >= 'a' && c <= 'z') value = c - 'a' + 26;
    else if (c >= '0' && c <= '9') value = c - '0' + 52;
    else if (c == '+' || c == '-') value = 62;
    else if (c == '/' || c == '_') value = 63;
    else if (c == '=') {
      ++padding;
      continue;
    } else if (c == '\r' || c == '\n') continue;
    else return false;
    if (padding > 0) return false;
    buffer = (buffer << 6) | static_cast<uint32_t>(value);
    bits += 6;
    if (bits >= 8) {
      bits -= 8;
      out.push_back(static_cast<char>((buffer >> bits) & 0xFF));
    }
  }
  return padding <= 2 && bits < 6;
}

std::string mergeJsonObjects(const std::string& base, const std::string& patch) {
  JsonDocument baseDoc;
  JsonDocument patchDoc;
  if (base.empty()) {
    baseDoc.to<JsonObject>();
  } else if (parseJson(baseDoc, base.c_str()) || !baseDoc.is<JsonObject>()) {
    return "";
  }
  if (parseJson(patchDoc, patch.c_str()) || !patchDoc.is<JsonObject>()) {
    return "";
  }
  for (JsonPair kv : patchDoc.as<JsonObject>()) {
    baseDoc[kv.key()] = kv.value();
  }
  return toJson(baseDoc);
}

bool jsonObjectSize(const std::string& json, size_t& size) {
  JsonDocument doc;
  if (parseJson(doc, json.c_str()) || !doc.is<JsonObject>()) {
    return false;
  }
  size = toJson(doc).size();
  return true;
}

int wifiSignalStrength(int rssi) {
  return std::max(0, std::min(100, 2 * (rssi + 100)));
}

int wifiSignalQuality(int rssi) {
  constexpr int kNoiseFloorDbm = -94;
  constexpr int kFullQualitySnrDb = 40;
  return std::max(0, std::min(100, (rssi - kNoiseFloorDbm) * 100 / kFullQualitySnrDb));
}

void TokenBucket::reset(int burst, int perSecond, uint32_t nowMs) {
  capacityMilli_ = static_cast<int64_t>(std::max(1, burst)) * 1000;
  refillPerSecond_ = std::max(1, perSecond);
  tokensMilli_ = capacityMilli_;
  lastMs_ = nowMs;
}

bool TokenBucket::take(uint32_t nowMs) {
  const uint32_t elapsed = nowMs - lastMs_;
  lastMs_ = nowMs;
  tokensMilli_ = std::min(
      capacityMilli_, tokensMilli_ + static_cast<int64_t>(elapsed) * refillPerSecond_);
  if (tokensMilli_ < 1000) {
    return false;
  }
  tokensMilli_ -= 1000;
  return true;
}

std::string buildSubscribeFrame(const std::string& prefix, const std::string& fleet) {
  JsonDocument doc;
  doc["type"] = "subscribe";
  doc["prefix"] = prefix;
  if (!fleet.empty()) {
    doc["fleet"] = fleet;
  }
  return toJson(doc);
}

std::string buildUnsubscribeFrame(const std::string& prefix) {
  JsonDocument doc;
  doc["type"] = "unsubscribe";
  doc["prefix"] = prefix;
  return toJson(doc);
}

std::string buildPublishFrame(
    const std::string& name,
    const std::string& data,
    const std::string& fleet,
    bool isPrivate) {
  PublishFrame p;
  p.name = name;
  p.data = data;
  p.fleet = fleet;
  p.isPrivate = isPrivate;
  return buildPublishFrame(p);
}

std::string buildVariableSetFrame(const std::string& key, const DeviceValue& value) {
  JsonDocument doc;
  doc["type"] = "variable.set";
  doc["key"] = key;
  writeDeviceValue(doc["value"].to<JsonVariant>(), value);
  return toJson(doc);
}

std::string buildFunctionResultFrame(
    const std::string& callId,
    int returnValue,
    const std::string& error) {
  JsonDocument doc;
  doc["type"] = "function.result";
  doc["call_id"] = callId;
  doc["return_value"] = returnValue;
  if (!error.empty()) {
    doc["error"] = error;
  }
  return toJson(doc);
}

std::string buildOtaStatusFrame(
    int64_t deploymentId,
    const std::string& status,
    int progress,
    const std::string& error) {
  if (progress < 0) {
    progress = 0;
  } else if (progress > 100) {
    progress = 100;
  }

  JsonDocument doc;
  doc["type"] = "ota.status";
  doc["deployment_id"] = deploymentId;
  doc["status"] = status;
  doc["progress"] = progress;
  doc["error"] = error;
  return toJson(doc);
}

std::string buildPingFrame() {
  return R"({"type":"ping"})";
}

bool parseTraceparent(const std::string& header, TraceParent& out) {
  out = TraceParent{};
  // version(2) - trace-id(32) - parent-id(16) - flags(2); future versions may append "-...".
  if (header.size() < 55 || header[2] != '-' || header[35] != '-' || header[52] != '-') {
    return false;
  }
  const std::string version = header.substr(0, 2);
  if (version == "ff" || (version == "00" && header.size() != 55) ||
      (header.size() > 55 && header[55] != '-')) {
    return false;
  }
  auto isLowerHex = [&header](size_t from, size_t len, bool& allZero) {
    allZero = true;
    for (size_t i = from; i < from + len; ++i) {
      const char c = header[i];
      if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f'))) return false;
      if (c != '0') allZero = false;
    }
    return true;
  };
  bool zero = false;
  if (!isLowerHex(0, 2, zero) || !isLowerHex(53, 2, zero)) return false;
  if (!isLowerHex(3, 32, zero) || zero) return false;
  if (!isLowerHex(36, 16, zero) || zero) return false;

  out.traceId = header.substr(3, 32);
  out.parentId = header.substr(36, 16);
  out.flags = static_cast<uint8_t>(std::strtoul(header.substr(53, 2).c_str(), nullptr, 16));
  out.valid = true;
  return true;
}

bool parseIncomingFrame(const std::string& json, IncomingFrame& out) {
  // Rebuilt in place: assigning IncomingFrame{} copies every string field, about 1 KB of flash.
  out.~IncomingFrame();
  new (&out) IncomingFrame();
  JsonDocument doc;
  if (parseJson(doc, json.c_str())) {
    return false;
  }
  const JsonObjectConst f = doc.as<JsonObjectConst>();
  const std::string type = str(f, "type");

  if (type == "connected") {
    out.type = IncomingFrameType::Connected;
    out.clientId = str(f, "client_id");
    if (!f["device_id"].isNull()) {
      out.hasDeviceId = true;
      out.deviceId = f["device_id"].as<int64_t>();
    }
    out.serverTimeMs = i64(f, "server_time_ms");
    out.keepaliveS = i32(f, "keepalive_s");
    const JsonObjectConst limits = f["limits"];
    if (!limits.isNull()) {
      out.hasLimits = true;
      ServerLimits& l = out.limits;
      l.maxEventName = i32(limits, "max_event_name", l.maxEventName);
      l.maxEventData = i32(limits, "max_event_data", l.maxEventData);
      l.maxVariableName = i32(limits, "max_variable_name", l.maxVariableName);
      l.maxVariableValue = i32(limits, "max_variable_value", l.maxVariableValue);
      l.maxFunctionName = i32(limits, "max_function_name", l.maxFunctionName);
      l.maxFunctionArg = i32(limits, "max_function_arg", l.maxFunctionArg);
      l.maxLedgerData = i32(limits, "max_ledger_data", l.maxLedgerData);
      l.publishBurst = i32(limits, "publish_burst", l.publishBurst);
      l.publishPerSecond = i32(limits, "publish_per_second", l.publishPerSecond);
    }
    return true;
  }

  if (type == "variable.get") {
    out.type = IncomingFrameType::VariableGet;
    out.request.requestId = idString(f["request_id"]);
    out.request.key = str(f, "key");
    return true;
  }

  if (type == "device.signal") {
    out.type = IncomingFrameType::DeviceSignal;
    out.signal = flag(f, "signal");
    return true;
  }

  if (type == "device.command") {
    out.type = IncomingFrameType::DeviceCommand;
    out.request.key = str(f, "command");
    out.request.requestId = idString(f["command_id"]);
    return true;
  }

  if (type == "time") {
    out.type = IncomingFrameType::Time;
    out.request.unixMs = i64(f, "unix_ms");
    out.request.requestId = idString(f["request_id"]);
    return true;
  }

  if (type == "ledger.sync") {
    out.type = IncomingFrameType::LedgerSync;
    out.ledger.name = str(f, "name");
    out.ledger.scope = str(f, "scope");
    out.ledger.updatedAt = idString(f["updated_at"]);
    const JsonVariantConst data = f["data"];
    out.ledger.data = data.is<JsonObjectConst>() ? toJson(data) : "{}";
    return true;
  }

  if (type == "ledger.ack" || type == "publish.ack") {
    const bool isLedger = type == "ledger.ack";
    out.type = isLedger ? IncomingFrameType::LedgerAck : IncomingFrameType::PublishAck;
    out.ack.id = idString(f[isLedger ? "request_id" : "ack_id"]);
    out.ack.name = str(f, "name");
    out.ack.ok = flag(f, "ok");
    out.ack.error = str(f, "error");
    out.ack.eventId = idString(f["event_id"]);
    return true;
  }

  if (type == "connector.result") {
    out.type = IncomingFrameType::ConnectorResult;
    out.connector.requestId = idString(f["request_id"]);
    out.connector.ok = flag(f, "ok");
    out.connector.status = i32(f, "status");
    out.connector.data = textOrJson(f["data"]);
    out.connector.truncated = flag(f, "truncated");
    out.connector.error = str(f, "error");
    return true;
  }

  if (type == "event") {
    out.type = IncomingFrameType::Event;
    const JsonObjectConst ev = f["event"];
    if (!ev.isNull()) {
      out.event.id = i64(ev, "id");
      out.event.name = str(ev, "name");
      out.event.data = textOrJson(ev["data"]);
      if (!ev["source_device_id"].isNull()) {
        out.event.hasSourceDeviceId = true;
        out.event.sourceDeviceId = ev["source_device_id"].as<int64_t>();
      }
      out.event.contentType = str(ev, "content_type", "text/plain");
      out.event.sourceName = str(ev, "source_name");
      out.event.fleet = str(ev, "fleet");
      out.event.ttlSeconds = i32(ev, "ttl_seconds");
      out.event.isPrivate = flag(ev, "private");
      out.event.publishedAt = str(ev, "published_at");
    }
    return true;
  }

  if (type == "function.call") {
    out.type = IncomingFrameType::FunctionCall;
    out.functionCall.callId = str(f, "call_id");
    out.functionCall.name = str(f, "name");
    out.functionCall.arg = textOrJson(f["arg"]);
    parseTraceparent(str(f, "traceparent"), out.functionCall.traceparent);
    return true;
  }

  if (type == "presence") {
    out.type = IncomingFrameType::Presence;
    out.presence.deviceId = i64(f, "device_id");
    out.presence.uid = str(f, "uid");
    out.presence.online = flag(f, "online");
    return true;
  }

  if (type == "pong") {
    out.type = IncomingFrameType::Pong;
    return true;
  }

  if (type == "error") {
    out.type = IncomingFrameType::Error;
    out.errorMessage = str(f, "message");
    return true;
  }

  if (type == "ota.update") {
    out.type = IncomingFrameType::OtaUpdate;
    out.otaUpdate.deploymentId = i64(f, "deployment_id");
    out.otaUpdate.version = str(f, "version");
    out.otaUpdate.url = str(f, "url");
    out.otaUpdate.sha256 = str(f, "sha256");
    out.otaUpdate.sizeBytes = i64(f, "size_bytes");
    out.otaUpdate.force = flag(f, "force");
    parseTraceparent(str(f, "traceparent"), out.otaUpdate.traceparent);
    return true;
  }

  if (type == "ota.apply") {
    out.type = IncomingFrameType::OtaApply;
    out.otaApply.deploymentId = i64(f, "deployment_id");
    return true;
  }

  if (type == "device.info.request") {
    out.type = IncomingFrameType::InfoRequest;
    return true;
  }

  out.type = IncomingFrameType::Unknown;
  return true;
}

bool matchEventPrefix(const std::string& prefix, const std::string& name) {
  if (prefix.empty() || prefix == "*") {
    return true;
  }
  return name.size() >= prefix.size() && name.compare(0, prefix.size(), prefix) == 0;
}

}  // namespace atom
