#include "AtomProtocol.h"

#include <ArduinoJson.h>

#include <cassert>
#include <cmath>
#include <iostream>
#include <map>
#include <string>
#include <vector>

using namespace atom;

namespace {

int testsPassed = 0;

void pass(const char* name) {
  ++testsPassed;
  std::cout << "  [PASS] " << name << "\n";
}

void testProvisioning() {
  const std::string body = buildProvisionBody("3C:71:BF:A2:10:04", "", "esp32", "1.2.0");
  JsonDocument doc;
  assert(!deserializeJson(doc, body));
  assert(std::string(doc["hardware_id"] | "") == "3C:71:BF:A2:10:04");
  assert(doc["name"].isNull());
  assert(std::string(doc["platform"] | "") == "esp32");
  assert(std::string(doc["firmware_version"] | "") == "1.2.0");

  assert(parseProvisionToken(R"({"device":{"id":4},"token":"dos_abc","approval":"quarantined"})") == "dos_abc");
  assert(parseProvisionToken(R"({"message":"This device was denied"})").empty());
  assert(parseProvisionToken("not json").empty());

  const std::string first = buildClaimBody("4ebef8911f7c369e", "", "xenon", "0.3.0", "");
  JsonDocument claim;
  assert(!deserializeJson(claim, first));
  assert(std::string(claim["hardware_id"] | "") == "4ebef8911f7c369e");
  assert(claim["secret"].isNull());
  JsonDocument again;
  assert(!deserializeJson(again, buildClaimBody("4ebef8911f7c369e", "", "xenon", "0.3.0", "clm_1")));
  assert(std::string(again["secret"] | "") == "clm_1");

  const ClaimReply pending = parseClaimReply(
      R"({"claim":{"status":"pending","code":"BCDF-GHJK","secret":"clm_1"},"claim_url":"https://a.test/devices/new?code=BCDF-GHJK"})");
  assert(pending.status == "pending" && pending.code == "BCDF-GHJK" && pending.secret == "clm_1");
  assert(pending.claimUrl == "https://a.test/devices/new?code=BCDF-GHJK" && pending.token.empty());
  const ClaimReply relayed = parseClaimReply(
      R"({"type":"node.claim","node":"4ebe","status":"claimed","token":"dos_abc","device_id":9})");
  assert(relayed.status == "claimed" && relayed.token == "dos_abc" && relayed.deviceId == 9);
  assert(parseClaimReply(R"({"claim":{"status":"claimed"}})").status.empty());
  assert(parseClaimReply(R"({"type":"error","node":"4ebe","message":"claim failed"})").status.empty());
  assert(parseClaimReply("not json").status.empty());

  assert(buildOtaDownloadUrl("wss://atom.raygen.dev/", "/api/v1/provisions") ==
         "https://atom.raygen.dev/api/v1/provisions");
  pass("provisioning body, token, and URL");
}

void testParseServerUrl() {
  {
    auto p = parseServerUrl("http://192.168.1.10:8000", "dos_abc123");
    assert(p.valid);
    assert(p.host == "192.168.1.10");
    assert(p.port == 8000);
    assert(!p.ssl);
    assert(p.wsPath == "/api/v1/ws?token=dos_abc123");
  }
  {
    auto p = parseServerUrl("https://cloud.atom.example", "tok+1/2");
    assert(p.valid);
    assert(p.host == "cloud.atom.example");
    assert(p.port == 443);
    assert(p.ssl);
    assert(p.wsPath == "/api/v1/ws?token=tok%2B1%2F2");
  }
  {
    auto p = parseServerUrl("https://example.com:8443/iot/", "my_token");
    assert(p.valid);
    assert(p.host == "example.com");
    assert(p.port == 8443);
    assert(p.ssl);
    assert(p.wsPath == "/iot/api/v1/ws?token=my_token");
  }
  {
    auto p = parseServerUrl("ws://localhost:9000/api/v1/ws", "t1");
    assert(p.valid);
    assert(p.host == "localhost");
    assert(p.port == 9000);
    assert(!p.ssl);
    assert(p.wsPath == "/api/v1/ws?token=t1");
  }
  {
    auto p = parseServerUrl("", "tok");
    assert(!p.valid);
  }
  {
    auto p = parseServerUrl("ftp://invalid.example", "tok");
    assert(!p.valid);
  }
  {
    auto p = parseServerUrl("http://192.168.1.1:99999", "tok");
    assert(!p.valid);
  }
  pass("testParseServerUrl");
}

void testBuildHelloFrame() {
  std::map<std::string, DeviceValue> vars;
  vars["light"] = DeviceValue(420);
  vars["temp"] = DeviceValue(23.5);
  vars["active"] = DeviceValue(true);
  vars["led_state"] = DeviceValue("cyan");

  std::vector<std::string> funcs = {"rgb", "blink", "reboot"};
  std::string json = buildHelloFrame(vars, funcs, "1.0.0-cyd");

  JsonDocument doc;
  assert(!deserializeJson(doc, json));
  assert(std::string(doc["type"].as<const char*>()) == "device.hello");
  assert(std::string(doc["firmware_version"].as<const char*>()) == "1.0.0-cyd");
  assert(doc["variables"]["light"].as<int>() == 420);
  assert(std::fabs(doc["variables"]["temp"].as<double>() - 23.5) < 1e-6);
  assert(doc["variables"]["active"].as<bool>() == true);
  assert(std::string(doc["variables"]["led_state"].as<const char*>()) == "cyan");
  assert(doc["functions"].size() == 3);
  assert(std::string(doc["functions"][0].as<const char*>()) == "rgb");
  assert(std::string(doc["functions"][1].as<const char*>()) == "blink");
  assert(std::string(doc["functions"][2].as<const char*>()) == "reboot");
  assert(doc["info"].isNull());

  std::map<std::string, DeviceValue> info;
  info["chip"] = DeviceValue("ESP32-S3");
  info["flash_bytes"] = DeviceValue(static_cast<uint32_t>(8388608));
  JsonDocument withInfo;
  assert(!deserializeJson(withInfo, buildHelloFrame(vars, funcs, "1.0.0-cyd", info)));
  assert(std::string(withInfo["info"]["chip"].as<const char*>()) == "ESP32-S3");
  assert(withInfo["info"]["flash_bytes"].as<long long>() == 8388608);
  JsonDocument reply;
  assert(!deserializeJson(reply, buildDeviceInfoFrame(info)));
  assert(std::string(reply["type"].as<const char*>()) == "device.info");
  assert(std::string(reply["info"]["chip"].as<const char*>()) == "ESP32-S3");
  pass("testBuildHelloFrame");
}

void testBuildPublishAndSubscribeFrames() {
  {
    std::string json = buildPublishFrame("cyd/button", "short_press", "lab", true);
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "publish");
    assert(std::string(doc["name"].as<const char*>()) == "cyd/button");
    assert(std::string(doc["data"].as<const char*>()) == "short_press");
    assert(std::string(doc["fleet"].as<const char*>()) == "lab");
    assert(doc["private"].as<bool>() == true);
  }
  {
    std::string json = buildSubscribeFrame("cyd/", "lab");
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "subscribe");
    assert(std::string(doc["prefix"].as<const char*>()) == "cyd/");
    assert(std::string(doc["fleet"].as<const char*>()) == "lab");
  }
  {
    std::string json = buildUnsubscribeFrame("cyd/");
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "unsubscribe");
    assert(std::string(doc["prefix"].as<const char*>()) == "cyd/");
  }
  pass("testBuildPublishAndSubscribeFrames");
}

void testBuildVariableSetAndFunctionResultAndPing() {
  {
    std::string json = buildVariableSetFrame("rssi", DeviceValue(-58));
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "variable.set");
    assert(std::string(doc["key"].as<const char*>()) == "rssi");
    assert(doc["value"].as<int>() == -58);
  }
  {
    std::string json = buildFunctionResultFrame("call_1234", 1);
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "function.result");
    assert(std::string(doc["call_id"].as<const char*>()) == "call_1234");
    assert(doc["return_value"].as<int>() == 1);
    assert(doc["error"].isNull());
  }
  {
    std::string json = buildFunctionResultFrame("call_5678", -1, "unknown function");
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "function.result");
    assert(std::string(doc["call_id"].as<const char*>()) == "call_5678");
    assert(doc["return_value"].as<int>() == -1);
    assert(std::string(doc["error"].as<const char*>()) == "unknown function");
  }
  {
    std::string json = buildPingFrame();
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "ping");
  }
  pass("testBuildVariableSetAndFunctionResultAndPing");
}

void testParseIncomingFrames() {
  IncomingFrame frame;

  // connected
  assert(parseIncomingFrame(R"({"type":"connected","client_id":"cli_abcd","device_id":42})", frame));
  assert(frame.type == IncomingFrameType::Connected);
  assert(frame.clientId == "cli_abcd");
  assert(frame.hasDeviceId && frame.deviceId == 42);

  // function.call
  assert(parseIncomingFrame(R"({"type":"function.call","call_id":"call_99","name":"rgb","arg":"cyan"})", frame));
  assert(frame.type == IncomingFrameType::FunctionCall);
  assert(frame.functionCall.callId == "call_99");
  assert(frame.functionCall.name == "rgb");
  assert(frame.functionCall.arg == "cyan");
  assert(!frame.functionCall.traceparent.valid);

  // function.call with traceparent
  assert(parseIncomingFrame(
      R"({"type":"function.call","call_id":"c1","name":"rgb","arg":"","traceparent":"00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01"})",
      frame));
  assert(frame.functionCall.traceparent.valid);
  assert(frame.functionCall.traceparent.traceId == "4bf92f3577b34da6a3ce929d0e0e4736");
  assert(frame.functionCall.traceparent.parentId == "00f067aa0ba902b7");
  assert(frame.functionCall.traceparent.flags == 1);

  // malformed traceparent is ignored, not fatal
  assert(parseIncomingFrame(
      R"({"type":"function.call","call_id":"c2","name":"rgb","traceparent":"garbage"})", frame));
  assert(frame.type == IncomingFrameType::FunctionCall);
  assert(!frame.functionCall.traceparent.valid);

  // event
  const std::string eventJson =
      R"({"type":"event","event":{"id":101,"name":"cyd/led","data":"blue","source_device_id":7,"source_name":"dashboard","fleet":"default","ttl_seconds":60,"private":true,"published_at":"2026-12-08T03:00:00Z"}})";
  assert(parseIncomingFrame(eventJson, frame));
  assert(frame.type == IncomingFrameType::Event);
  assert(frame.event.id == 101);
  assert(frame.event.name == "cyd/led");
  assert(frame.event.data == "blue");
  assert(frame.event.hasSourceDeviceId && frame.event.sourceDeviceId == 7);
  assert(frame.event.sourceName == "dashboard");
  assert(frame.event.fleet == "default");
  assert(frame.event.ttlSeconds == 60);
  assert(frame.event.isPrivate == true);
  assert(frame.event.publishedAt == "2026-12-08T03:00:00Z");

  // presence
  assert(parseIncomingFrame(R"({"type":"presence","device_id":7,"uid":"cyd-01","online":true})", frame));
  assert(frame.type == IncomingFrameType::Presence);
  assert(frame.presence.deviceId == 7);
  assert(frame.presence.uid == "cyd-01");
  assert(frame.presence.online == true);

  // pong
  assert(parseIncomingFrame(R"({"type":"pong"})", frame));
  assert(frame.type == IncomingFrameType::Pong);

  // error
  assert(parseIncomingFrame(R"({"type":"error","message":"device not found"})", frame));
  assert(frame.type == IncomingFrameType::Error);
  assert(frame.errorMessage == "device not found");

  // ota.update
  const std::string otaJson =
      R"({"type":"ota.update","deployment_id":1,"version":"0.2.0","url":"/api/v1/releases/1/binary","sha256":"e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855","size_bytes":123456})";
  assert(parseIncomingFrame(otaJson, frame));
  assert(frame.type == IncomingFrameType::OtaUpdate);
  assert(frame.otaUpdate.deploymentId == 1);
  assert(frame.otaUpdate.version == "0.2.0");
  assert(frame.otaUpdate.url == "/api/v1/releases/1/binary");
  assert(frame.otaUpdate.sha256 ==
         "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  assert(frame.otaUpdate.sizeBytes == 123456);
  assert(!frame.otaUpdate.traceparent.valid);

  assert(parseIncomingFrame(
      R"({"type":"ota.update","deployment_id":2,"version":"0.3.0","url":"/x","traceparent":"00-0af7651916cd43dd8448eb211c80319c-b7ad6b7169203331-00"})",
      frame));
  assert(frame.type == IncomingFrameType::OtaUpdate);
  assert(frame.otaUpdate.traceparent.valid);
  assert(frame.otaUpdate.traceparent.traceId == "0af7651916cd43dd8448eb211c80319c");
  assert(frame.otaUpdate.traceparent.parentId == "b7ad6b7169203331");
  assert(frame.otaUpdate.traceparent.flags == 0);

  // ota.apply
  assert(parseIncomingFrame(R"({"type":"ota.apply","deployment_id":123})", frame));
  assert(frame.type == IncomingFrameType::OtaApply);
  assert(frame.otaApply.deploymentId == 123);
  assert(parseIncomingFrame(R"({"type":"ota.apply"})", frame));
  assert(frame.type == IncomingFrameType::OtaApply);
  assert(frame.otaApply.deploymentId == 0);

  assert(parseIncomingFrame(R"({"type":"device.info.request"})", frame));
  assert(frame.type == IncomingFrameType::InfoRequest);

  // invalid json
  assert(!parseIncomingFrame("{broken", frame));

  pass("testParseIncomingFrames");
}

void testParseTraceparent() {
  TraceParent tp;
  assert(parseTraceparent("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", tp));
  assert(tp.valid && tp.flags == 1);
  // Future versions may append fields.
  assert(parseTraceparent("01-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-xyz", tp));
  assert(!parseTraceparent("", tp));
  assert(!tp.valid);
  assert(!parseTraceparent("00-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01-x", tp));
  assert(!parseTraceparent("ff-4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", tp));
  assert(!parseTraceparent("00-4BF92F3577B34DA6A3CE929D0E0E4736-00f067aa0ba902b7-01", tp));
  assert(!parseTraceparent("00-00000000000000000000000000000000-00f067aa0ba902b7-01", tp));
  assert(!parseTraceparent("00-4bf92f3577b34da6a3ce929d0e0e4736-0000000000000000-01", tp));
  assert(!parseTraceparent("00_4bf92f3577b34da6a3ce929d0e0e4736-00f067aa0ba902b7-01", tp));
  pass("testParseTraceparent");
}

void testBuildOtaStatusFrame() {
  {
    std::string json = buildOtaStatusFrame(1, "downloading", 42);
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "ota.status");
    assert(doc["deployment_id"].as<int64_t>() == 1);
    assert(std::string(doc["status"].as<const char*>()) == "downloading");
    assert(doc["progress"].as<int>() == 42);
    assert(std::string(doc["error"].as<const char*>()) == "");
  }
  {
    std::string json = buildOtaStatusFrame(7, "failed", 80, "sha256 mismatch");
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "ota.status");
    assert(doc["deployment_id"].as<int64_t>() == 7);
    assert(std::string(doc["status"].as<const char*>()) == "failed");
    assert(doc["progress"].as<int>() == 80);
    assert(std::string(doc["error"].as<const char*>()) == "sha256 mismatch");
  }
  {
    // Downloaded and verified, waiting for the update policy.
    std::string json = buildOtaStatusFrame(9, "staged", 100, "waiting for idle");
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(std::string(doc["type"].as<const char*>()) == "ota.status");
    assert(doc["deployment_id"].as<int64_t>() == 9);
    assert(std::string(doc["status"].as<const char*>()) == "staged");
    assert(doc["progress"].as<int>() == 100);
    assert(std::string(doc["error"].as<const char*>()) == "waiting for idle");
  }
  {
    // The new image fell back to the previous firmware.
    std::string json =
        buildOtaStatusFrame(10, "failed", 100, "rolled back: not confirmed after 3 boots");
    JsonDocument doc;
    assert(!deserializeJson(doc, json));
    assert(doc["deployment_id"].as<int64_t>() == 10);
    assert(std::string(doc["status"].as<const char*>()) == "failed");
    assert(
        std::string(doc["error"].as<const char*>()) == "rolled back: not confirmed after 3 boots");
  }
  {
    // Progress clamping [0, 100].
    JsonDocument docLow;
    assert(!deserializeJson(docLow, buildOtaStatusFrame(2, "downloading", -5)));
    assert(docLow["progress"].as<int>() == 0);

    JsonDocument docHigh;
    assert(!deserializeJson(docHigh, buildOtaStatusFrame(2, "rebooting", 150)));
    assert(docHigh["progress"].as<int>() == 100);
  }
  pass("testBuildOtaStatusFrame");
}

void testBuildOtaDownloadUrl() {
  assert(buildOtaDownloadUrl("http://192.168.1.10:8000", "/api/v1/releases/1/binary") ==
         "http://192.168.1.10:8000/api/v1/releases/1/binary");
  assert(buildOtaDownloadUrl("http://192.168.1.10:8000/", "/api/v1/releases/1/binary") ==
         "http://192.168.1.10:8000/api/v1/releases/1/binary");
  assert(buildOtaDownloadUrl("ws://192.168.1.10:8000/api/v1/ws", "/api/v1/releases/1/binary") ==
         "http://192.168.1.10:8000/api/v1/releases/1/binary");
  assert(buildOtaDownloadUrl("wss://cloud.atom.example", "/api/v1/releases/2/binary") ==
         "https://cloud.atom.example/api/v1/releases/2/binary");
  assert(buildOtaDownloadUrl("https://example.com:8443/iot/", "/api/v1/releases/3/binary") ==
         "https://example.com:8443/iot/api/v1/releases/3/binary");
  assert(buildOtaDownloadUrl("http://192.168.1.10:8000", "https://cdn.example.com/fw.bin") ==
         "https://cdn.example.com/fw.bin");
  assert(buildOtaDownloadUrl("", "/api/v1/releases/1/binary").empty());
  assert(buildOtaDownloadUrl("http://192.168.1.10:8000", "").empty());
  pass("testBuildOtaDownloadUrl");
}

std::string str(JsonVariantConst v) {
  assert(v.is<const char*>());
  return v.as<const char*>();
}

void testParseConnectedExtended() {
  IncomingFrame frame;
  assert(parseIncomingFrame(
      R"({"type":"connected","client_id":"c1","device_id":9,"server_time_ms":1796000000123,"keepalive_s":40,)"
      R"("limits":{"max_event_name":63,"max_event_data":16000,"max_variable_name":62,"max_variable_value":1000,)"
      R"("max_function_name":61,"max_function_arg":900,"max_ledger_data":12000,"publish_burst":5,"publish_per_second":2}})",
      frame));
  assert(frame.type == IncomingFrameType::Connected);
  assert(frame.hasDeviceId && frame.deviceId == 9);
  assert(frame.serverTimeMs == 1796000000123LL);
  assert(frame.keepaliveS == 40);
  assert(frame.hasLimits);
  assert(frame.limits.maxEventName == 63);
  assert(frame.limits.maxEventData == 16000);
  assert(frame.limits.maxVariableName == 62);
  assert(frame.limits.maxVariableValue == 1000);
  assert(frame.limits.maxFunctionName == 61);
  assert(frame.limits.maxFunctionArg == 900);
  assert(frame.limits.maxLedgerData == 12000);
  assert(frame.limits.publishBurst == 5);
  assert(frame.limits.publishPerSecond == 2);

  // Older servers send no limits: defaults are Particle's.
  assert(parseIncomingFrame(R"({"type":"connected","client_id":"c2"})", frame));
  assert(!frame.hasLimits && !frame.hasDeviceId);
  assert(frame.serverTimeMs == 0 && frame.keepaliveS == 0);
  assert(frame.limits.maxEventData == 16384 && frame.limits.maxVariableValue == 1024);
  assert(frame.limits.publishBurst == 4 && frame.limits.publishPerSecond == 1);

  // A partial limits object keeps the defaults for missing keys.
  assert(parseIncomingFrame(R"({"type":"connected","limits":{"max_event_data":2048}})", frame));
  assert(frame.hasLimits && frame.limits.maxEventData == 2048 && frame.limits.maxEventName == 64);
  pass("testParseConnectedExtended");
}

void testParseNewServerFrames() {
  IncomingFrame frame;

  assert(parseIncomingFrame(R"({"type":"variable.get","request_id":"req_1","key":"temp"})", frame));
  assert(frame.type == IncomingFrameType::VariableGet);
  assert(frame.request.requestId == "req_1");
  assert(frame.request.key == "temp");
  // Numeric IDs are kept as their JSON text.
  assert(parseIncomingFrame(R"({"type":"variable.get","request_id":77,"key":"t"})", frame));
  assert(frame.request.requestId == "77");

  assert(parseIncomingFrame(R"({"type":"device.signal","signal":true})", frame));
  assert(frame.type == IncomingFrameType::DeviceSignal && frame.signal);
  assert(parseIncomingFrame(R"({"type":"device.signal","signal":false})", frame));
  assert(frame.type == IncomingFrameType::DeviceSignal && !frame.signal);

  assert(parseIncomingFrame(
      R"({"type":"device.command","command":"safe_mode","command_id":"cmd_3"})", frame));
  assert(frame.type == IncomingFrameType::DeviceCommand);
  assert(frame.request.key == "safe_mode");
  assert(frame.request.requestId == "cmd_3");

  assert(parseIncomingFrame(R"({"type":"time","unix_ms":1796000000456,"request_id":"t5"})", frame));
  assert(frame.type == IncomingFrameType::Time);
  assert(frame.request.unixMs == 1796000000456LL);
  assert(frame.request.requestId == "t5");

  assert(parseIncomingFrame(
      R"({"type":"ledger.sync","name":"config","scope":"fleet","data":{"mode":"auto","level":3},"updated_at":"2026-12-08T03:00:00Z"})",
      frame));
  assert(frame.type == IncomingFrameType::LedgerSync);
  assert(frame.ledger.name == "config");
  assert(frame.ledger.scope == "fleet");
  assert(frame.ledger.updatedAt == "2026-12-08T03:00:00Z");
  {
    JsonDocument data;
    assert(!deserializeJson(data, frame.ledger.data));
    assert(str(data["mode"]) == "auto");
    assert(data["level"].as<int>() == 3);
  }
  assert(parseIncomingFrame(R"({"type":"ledger.sync","name":"empty","data":null})", frame));
  assert(frame.ledger.data == "{}");

  assert(parseIncomingFrame(
      R"({"type":"ledger.ack","request_id":"l9","name":"status","ok":false,"error":"ledger is cloud_to_device"})",
      frame));
  assert(frame.type == IncomingFrameType::LedgerAck);
  assert(frame.ack.id == "l9");
  assert(frame.ack.name == "status");
  assert(!frame.ack.ok);
  assert(frame.ack.error == "ledger is cloud_to_device");

  assert(parseIncomingFrame(
      R"({"type":"publish.ack","ack_id":"p4","ok":true,"event_id":1234})", frame));
  assert(frame.type == IncomingFrameType::PublishAck);
  assert(frame.ack.id == "p4");
  assert(frame.ack.ok);
  assert(frame.ack.error.empty());
  assert(frame.ack.eventId == "1234");

  assert(parseIncomingFrame(
      R"({"type":"ota.update","deployment_id":3,"version":"1.0.0","url":"/x","force":true})", frame));
  assert(frame.type == IncomingFrameType::OtaUpdate && frame.otaUpdate.force);
  assert(parseIncomingFrame(R"({"type":"ota.update","deployment_id":3,"url":"/x"})", frame));
  assert(!frame.otaUpdate.force);

  assert(parseIncomingFrame(
      R"({"type":"event","event":{"id":1,"name":"cam/shot","data":"AP8Q","content_type":"image/jpeg"}})",
      frame));
  assert(frame.event.contentType == "image/jpeg");
  assert(frame.event.data == "AP8Q");
  assert(parseIncomingFrame(R"({"type":"event","event":{"id":2,"name":"a","data":"b"}})", frame));
  assert(frame.event.contentType == "text/plain");

  assert(parseIncomingFrame(R"({"type":"some.future.frame"})", frame));
  assert(frame.type == IncomingFrameType::Unknown);
  pass("testParseNewServerFrames");
}

void testBuildHelloExtended() {
  HelloFrame hello;
  hello.firmwareVersion = "2.0.0";
  hello.variables["on"] = DeviceValue(true);
  hello.variables["count"] = DeviceValue(7);
  hello.variables["temp"] = DeviceValue(21.5);
  hello.variables["label"] = DeviceValue("x");
  hello.functions = {"toggle"};
  hello.system["platform"] = DeviceValue("esp32");
  hello.system["flash_size"] = DeviceValue(static_cast<uint32_t>(4194304));
  hello.resetReason = "user";
  hello.resetReasonData = 42;
  hello.safeMode = true;

  JsonDocument doc;
  assert(!deserializeJson(doc, buildHelloFrame(hello)));
  assert(str(doc["type"]) == "device.hello");
  assert(str(doc["firmware_version"]) == "2.0.0");
  assert(str(doc["variable_types"]["on"]) == "bool");
  assert(str(doc["variable_types"]["count"]) == "int");
  assert(str(doc["variable_types"]["temp"]) == "double");
  assert(str(doc["variable_types"]["label"]) == "string");
  assert(doc["variables"]["count"].as<int>() == 7);
  assert(str(doc["functions"][0]) == "toggle");
  assert(str(doc["system"]["platform"]) == "esp32");
  assert(doc["system"]["flash_size"].is<int>());
  assert(doc["system"]["flash_size"].as<uint32_t>() == 4194304);
  assert(str(doc["reset_reason"]) == "user");
  assert(doc["reset_reason_data"].is<int>() && doc["reset_reason_data"].as<int>() == 42);
  assert(doc["safe_mode"].is<bool>() && doc["safe_mode"].as<bool>());

  // Reconnect hellos carry no reset reason, no safe_mode flag and no empty system object.
  HelloFrame plain;
  plain.variables["n"] = DeviceValue(1);
  JsonDocument doc2;
  assert(!deserializeJson(doc2, buildHelloFrame(plain)));
  assert(!doc2["reset_reason"].is<const char*>() && doc2["reset_reason"].isNull());
  assert(doc2["reset_reason_data"].isNull());
  assert(doc2["safe_mode"].isNull());
  assert(doc2["system"].isNull());
  assert(str(doc2["variable_types"]["n"]) == "int");

  // reset_reason_data 0 is omitted.
  plain.resetReason = "power_on";
  JsonDocument doc3;
  assert(!deserializeJson(doc3, buildHelloFrame(plain)));
  assert(str(doc3["reset_reason"]) == "power_on");
  assert(doc3["reset_reason_data"].isNull());
  pass("testBuildHelloExtended");
}

void testBuildKeepaliveAndGoodbye() {
  JsonDocument doc;
  assert(!deserializeJson(doc, buildKeepaliveFrame(30)));
  assert(str(doc["type"]) == "keepalive");
  assert(doc["seconds"].is<int>() && doc["seconds"].as<int>() == 30);

  JsonDocument sleep;
  assert(!deserializeJson(sleep, buildGoodbyeFrame("sleep", 600)));
  assert(str(sleep["type"]) == "device.goodbye");
  assert(str(sleep["reason"]) == "sleep");
  assert(sleep["sleep_seconds"].is<int>() && sleep["sleep_seconds"].as<int>() == 600);

  JsonDocument reset;
  assert(!deserializeJson(reset, buildGoodbyeFrame("safe_mode")));
  assert(str(reset["reason"]) == "safe_mode");
  assert(reset["sleep_seconds"].isNull());
  pass("testBuildKeepaliveAndGoodbye");
}

void testBuildVitalsFrame() {
  DeviceVitals v;
  v.uptime = 3642;
  v.memoryTotal = 327680;
  v.memoryUsed = 44032;
  v.memoryFree = 283648;
  v.resetReason = "power_on";
  v.loopMaxMs = 12;
  v.hasSignal = true;
  v.rssi = -62;
  v.signalStrength = 76;
  v.signalQuality = 80;
  v.networkStatus = "connected";
  v.networkAttempts = 1;
  v.networkDisconnects = 0;
  v.ip = "192.168.0.40";
  v.gateway = "192.168.0.1";
  v.ssid = "home";
  v.cloudStatus = "connected";
  v.cloudAttempts = 2;
  v.cloudDisconnects = 1;
  v.roundTripMs = 115;
  v.publishesSent = 12;
  v.publishesRateLimited = 3;
  v.power.source = "usb_host";
  v.power.hasBattery = true;
  v.power.batteryCharge = 98.5;
  v.power.batteryState = "charged";

  JsonDocument doc;
  assert(!deserializeJson(doc, buildVitalsFrame(v)));
  assert(str(doc["type"]) == "device.vitals");
  JsonObjectConst vt = doc["vitals"];
  assert(vt["system"]["uptime"].as<int>() == 3642);
  assert(vt["system"]["memory"]["total"].as<int>() == 327680);
  assert(vt["system"]["memory"]["used"].as<int>() == 44032);
  assert(vt["system"]["memory"]["free"].as<int>() == 283648);
  assert(str(vt["system"]["reset_reason"]) == "power_on");
  assert(vt["system"]["loop_max_ms"].as<int>() == 12);
  assert(str(vt["network"]["signal"]["at"]) == "Wi-Fi");
  assert(vt["network"]["signal"]["rssi"].as<int>() == -62);
  assert(vt["network"]["signal"]["strength"].as<int>() == 76);
  assert(vt["network"]["signal"]["quality"].as<int>() == 80);
  assert(str(vt["network"]["connection"]["status"]) == "connected");
  assert(vt["network"]["connection"]["attempts"].as<int>() == 1);
  assert(vt["network"]["connection"]["disconnects"].is<int>());
  assert(vt["network"]["connection"]["disconnects"].as<int>() == 0);
  assert(str(vt["network"]["ip"]["address"]) == "192.168.0.40");
  assert(str(vt["network"]["ip"]["gateway"]) == "192.168.0.1");
  assert(str(vt["network"]["ssid"]) == "home");
  assert(str(vt["cloud"]["connection"]["status"]) == "connected");
  assert(vt["cloud"]["connection"]["attempts"].as<int>() == 2);
  assert(vt["cloud"]["connection"]["disconnects"].as<int>() == 1);
  assert(vt["cloud"]["coap"]["round_trip"].as<int>() == 115);
  assert(vt["cloud"]["publishes"]["sent"].as<int>() == 12);
  assert(vt["cloud"]["publishes"]["rate_limited"].as<int>() == 3);
  assert(str(vt["power"]["source"]) == "usb_host");
  assert(std::fabs(vt["power"]["battery"]["charge"].as<double>() - 98.5) < 1e-9);
  assert(str(vt["power"]["battery"]["state"]) == "charged");

  // Unknown values are omitted rather than sent as -1 or "".
  DeviceVitals sparse;
  sparse.memoryFree = 30000;
  JsonDocument doc2;
  assert(!deserializeJson(doc2, buildVitalsFrame(sparse)));
  JsonObjectConst sv = doc2["vitals"];
  assert(sv["system"]["memory"]["free"].as<int>() == 30000);
  assert(sv["system"]["memory"]["total"].isNull());
  assert(sv["system"]["uptime"].isNull());
  assert(sv["network"].isNull());
  assert(sv["cloud"].isNull());
  assert(sv["power"].isNull());
  pass("testBuildVitalsFrame");
}

void testBuildPublishExtended() {
  {
    PublishFrame p;
    p.name = "t/json";
    p.data = R"({"a":1})";
    p.contentType = ContentType::JSON;
    p.ttl = 120;
    p.isPrivate = true;
    p.ackId = "p7";
    p.fleet = "lab";
    JsonDocument doc;
    assert(!deserializeJson(doc, buildPublishFrame(p)));
    assert(str(doc["type"]) == "publish");
    assert(str(doc["name"]) == "t/json");
    assert(str(doc["data"]) == R"({"a":1})");
    assert(str(doc["content_type"]) == "application/json");
    assert(doc["ttl"].is<int>() && doc["ttl"].as<int>() == 120);
    assert(doc["private"].as<bool>());
    assert(str(doc["ack_id"]) == "p7");
    assert(str(doc["fleet"]) == "lab");
  }
  {
    PublishFrame p;
    p.name = "t/bin";
    p.data = std::string("\x00\xff\x10", 3);
    p.contentType = ContentType::BINARY;
    JsonDocument doc;
    assert(!deserializeJson(doc, buildPublishFrame(p)));
    assert(str(doc["data"]) == "AP8Q");
    assert(str(doc["content_type"]) == "application/octet-stream");
    assert(doc["ttl"].isNull());
    assert(doc["ack_id"].isNull());
    assert(doc["private"].isNull());
  }
  {
    PublishFrame p;
    p.name = "t/png";
    p.data = "ab";
    p.contentType = ContentType::PNG;
    JsonDocument doc;
    assert(!deserializeJson(doc, buildPublishFrame(p)));
    assert(str(doc["data"]) == "YWI=");
    assert(str(doc["content_type"]) == "image/png");
  }
  {
    // Legacy builder: text/plain, unchanged fields.
    JsonDocument doc;
    assert(!deserializeJson(doc, buildPublishFrame("a/b", "hi")));
    assert(str(doc["content_type"]) == "text/plain");
    assert(str(doc["data"]) == "hi");
    assert(doc["fleet"].isNull());
  }
  pass("testBuildPublishExtended");
}

void testBuildRequestFrames() {
  {
    JsonDocument doc;
    assert(!deserializeJson(doc, buildVariableValueFrame("req_1", "temp", DeviceValue(21.5))));
    assert(str(doc["type"]) == "variable.value");
    assert(str(doc["request_id"]) == "req_1");
    assert(str(doc["key"]) == "temp");
    assert(doc["value"].is<double>() && std::fabs(doc["value"].as<double>() - 21.5) < 1e-9);
    assert(doc["error"].isNull());
  }
  {
    JsonDocument doc;
    assert(!deserializeJson(doc, buildVariableValueFrame("req_2", "on", DeviceValue(false))));
    assert(doc["value"].is<bool>() && !doc["value"].as<bool>());
  }
  {
    JsonDocument doc;
    assert(!deserializeJson(
        doc, buildVariableValueFrame("req_3", "nope", DeviceValue(), "unknown variable: nope")));
    assert(str(doc["error"]) == "unknown variable: nope");
    assert(doc["value"].isNull());
  }
  {
    JsonDocument doc;
    assert(!deserializeJson(
        doc, buildCommandResultFrame("cmd_3", "reset", "deferred", "resets are disabled")));
    assert(str(doc["type"]) == "device.command.result");
    assert(str(doc["command_id"]) == "cmd_3");
    assert(str(doc["command"]) == "reset");
    assert(str(doc["status"]) == "deferred");
    assert(str(doc["error"]) == "resets are disabled");
  }
  {
    JsonDocument doc;
    assert(!deserializeJson(doc, buildCommandResultFrame("cmd_4", "vitals", "done")));
    assert(doc["error"].isNull());
  }
  {
    JsonDocument doc;
    assert(!deserializeJson(doc, buildTimeSyncFrame("t1")));
    assert(str(doc["type"]) == "time.sync");
    assert(str(doc["request_id"]) == "t1");
  }
  {
    JsonDocument doc;
    assert(!deserializeJson(doc, buildLedgerGetFrame("config")));
    assert(str(doc["type"]) == "ledger.get");
    assert(str(doc["name"]) == "config");
  }
  {
    JsonDocument doc;
    assert(!deserializeJson(doc, buildLedgerSetFrame("status", R"({"temp":21,"ok":true})", "merge", "l2")));
    assert(str(doc["type"]) == "ledger.set");
    assert(str(doc["name"]) == "status");
    assert(doc["data"].is<JsonObjectConst>());
    assert(doc["data"]["temp"].as<int>() == 21);
    assert(doc["data"]["ok"].as<bool>());
    assert(str(doc["set_mode"]) == "merge");
    assert(str(doc["request_id"]) == "l2");
  }
  {
    JsonDocument doc;
    assert(!deserializeJson(doc, buildLedgerSetFrame("status", "{}", "")));
    assert(str(doc["set_mode"]) == "replace");
    assert(doc["request_id"].isNull());
  }
  // ledger.set data must be an object.
  assert(buildLedgerSetFrame("status", "[1,2]", "replace").empty());
  assert(buildLedgerSetFrame("status", "not json", "replace").empty());
  pass("testBuildRequestFrames");
}

void testConnectorFrames() {
  {
    JsonDocument doc;
    assert(!deserializeJson(
        doc, buildConnectorInvokeFrame("c1", "web.scrape", R"({"url":"https://example.com"})", 512)));
    assert(str(doc["type"]) == "connector.invoke");
    assert(str(doc["request_id"]) == "c1");
    assert(str(doc["operation"]) == "web.scrape");
    assert(str(doc["args"]["url"]) == "https://example.com");
    assert(doc["max_bytes"].as<int>() == 512);
  }
  {
    JsonDocument doc;
    assert(!deserializeJson(doc, buildConnectorInvokeFrame("c2", "ai.generate", "")));
    assert(doc["args"].is<JsonObjectConst>() && doc["args"].size() == 0);
    assert(doc["max_bytes"].isNull());
  }
  assert(buildConnectorInvokeFrame("c3", "ai.generate", "[1]").empty());
  assert(buildConnectorInvokeFrame("c3", "ai.generate", "not json").empty());

  IncomingFrame frame;
  assert(parseIncomingFrame(
      R"({"type":"connector.result","request_id":"c1","ok":true,"status":200,"data":{"text":"hi","n":2},"truncated":false,"error":""})",
      frame));
  assert(frame.type == IncomingFrameType::ConnectorResult);
  assert(frame.connector.requestId == "c1");
  assert(frame.connector.ok && frame.connector.status == 200 && !frame.connector.truncated);
  assert(frame.connector.data == R"({"text":"hi","n":2})");
  assert(frame.connector["text"].toText() == "hi");
  assert(frame.connector["n"].as<int>() == 2);
  assert(frame.connector.error.empty());

  assert(parseIncomingFrame(
      R"({"type":"connector.result","request_id":"c2","ok":true,"status":200,"data":"# Example Dom","truncated":true})",
      frame));
  assert(frame.connector.data == "# Example Dom" && frame.connector.truncated);

  assert(parseIncomingFrame(
      R"({"type":"connector.result","request_id":"c3","ok":false,"status":0,"data":null,"truncated":false,"error":"too many connector calls in flight"})",
      frame));
  assert(!frame.connector.ok && frame.connector.status == 0 && frame.connector.data.empty());
  assert(frame.connector.error == "too many connector calls in flight");
  pass("testConnectorFrames");
}

void testHelpers() {
  // Base64 (RFC 4648 vectors).
  const auto enc = [](const std::string& s) {
    return base64Encode(reinterpret_cast<const uint8_t*>(s.data()), s.size());
  };
  assert(enc("") == "");
  assert(enc("f") == "Zg==");
  assert(enc("fo") == "Zm8=");
  assert(enc("foo") == "Zm9v");
  assert(enc("foobar") == "Zm9vYmFy");
  std::string out;
  assert(base64Decode("Zm9vYmFy", out) && out == "foobar");
  assert(base64Decode("Zm8=", out) && out == "fo");
  assert(base64Decode("AP8Q", out) && out == std::string("\x00\xff\x10", 3));
  assert(!base64Decode("Zm9v!", out));
  assert(!base64Decode("Zg==Zg", out));

  assert(std::string(contentTypeMime(ContentType::TEXT)) == "text/plain");
  assert(std::string(contentTypeMime(ContentType::JSON)) == "application/json");
  assert(std::string(contentTypeMime(ContentType::BINARY)) == "application/octet-stream");
  assert(std::string(contentTypeMime(ContentType::JPEG)) == "image/jpeg");
  assert(std::string(contentTypeMime(ContentType::PNG)) == "image/png");
  assert(contentTypeFromMime("application/json; charset=utf-8") == ContentType::JSON);
  assert(contentTypeFromMime("IMAGE/PNG") == ContentType::PNG);
  assert(contentTypeFromMime("text/plain; charset=utf-8") == ContentType::TEXT);
  assert(contentTypeFromMime("") == ContentType::TEXT);
  assert(static_cast<int>(ContentType::BINARY) == 42);  // Particle's value
  assert(contentTypeIsBinary(ContentType::JPEG) && !contentTypeIsBinary(ContentType::JSON));
  assert(publishDataSize(3, ContentType::BINARY) == 4);
  assert(publishDataSize(4, ContentType::BINARY) == 8);
  assert(publishDataSize(4, ContentType::TEXT) == 4);
  // 12288 raw bytes is exactly 16384 after base64: the largest binary event.
  assert(publishDataSize(12288, ContentType::BINARY) == 16384);
  assert(publishDataSize(12289, ContentType::BINARY) > 16384);

  assert(std::string(variableTypeName(ValueType::Bool)) == "bool");
  assert(std::string(variableTypeName(ValueType::Int)) == "int");
  assert(std::string(variableTypeName(ValueType::Double)) == "double");
  assert(std::string(variableTypeName(ValueType::String)) == "string");
  assert(std::string(variableTypeName(ValueType::Null)).empty());
  assert(jsonValueSize(DeviceValue("abc")) == 5);
  assert(jsonValueSize(DeviceValue(1234)) == 4);
  assert(jsonValueSize(DeviceValue(std::string(1022, 'x'))) == 1024);

  {
    JsonDocument doc;
    assert(!deserializeJson(doc, mergeJsonObjects(R"({"a":1,"b":{"c":2}})", R"({"b":3,"d":"x"})")));
    assert(doc["a"].as<int>() == 1 && doc["b"].as<int>() == 3 && str(doc["d"]) == "x");
  }
  assert(mergeJsonObjects("", R"({"a":1})") == R"({"a":1})");
  assert(mergeJsonObjects("[]", R"({"a":1})").empty());
  assert(mergeJsonObjects("{}", "5").empty());
  size_t size = 0;
  assert(jsonObjectSize(R"({ "a" : 1 })", size) && size == 7);
  assert(!jsonObjectSize("[1]", size));

  assert(wifiSignalStrength(-62) == 76);
  assert(wifiSignalQuality(-62) == 80);
  assert(wifiSignalStrength(-40) == 100 && wifiSignalQuality(-40) == 100);
  assert(wifiSignalStrength(-110) == 0 && wifiSignalQuality(-110) == 0);
  pass("testHelpers");
}

void testTokenBucket() {
  TokenBucket bucket;
  bucket.reset(4, 1, 1000);
  // A burst of 4, then refusals until a second has passed.
  assert(bucket.take(1000));
  assert(bucket.take(1000));
  assert(bucket.take(1000));
  assert(bucket.take(1000));
  assert(!bucket.take(1000));
  assert(!bucket.take(1999));
  assert(bucket.take(2000));
  assert(!bucket.take(2500));
  // A long idle period refills to the burst, not beyond.
  const uint32_t later = 60000;
  for (int i = 0; i < 4; ++i) assert(bucket.take(later));
  assert(!bucket.take(later));
  // millis() wraparound.
  TokenBucket wrap;
  wrap.reset(1, 1, 0xFFFFFF00u);
  assert(wrap.take(0xFFFFFF00u));
  assert(!wrap.take(0xFFFFFFFFu));
  assert(wrap.take(0x00000400u));
  pass("testTokenBucket");
}

void testMatchEventPrefix() {
  assert(matchEventPrefix("", "anything/here"));
  assert(matchEventPrefix("*", "anything/here"));
  assert(matchEventPrefix("cyd/", "cyd/led"));
  assert(matchEventPrefix("cyd/", "cyd/button"));
  assert(!matchEventPrefix("cyd/", "other/led"));
  assert(!matchEventPrefix("cyd/led", "cyd/"));
  pass("testMatchEventPrefix");
}

}  // namespace

void testDeviceValueConversions() {
  bool b = true;
  assert(DeviceValue("off").to(b) && !b);
  assert(DeviceValue(" ON ").to(b) && b);
  b = true;
  assert(!DeviceValue("blue").to(b) && b);  // refused, left alone
  assert(!DeviceValue(2).to(b) && !DeviceValue().to(b));

  int i = 7;
  assert(DeviceValue("42").to(i) && i == 42);
  assert(DeviceValue(42.0).to(i) && i == 42);
  assert(!DeviceValue("42.5").to(i) && !DeviceValue("12abc").to(i) && i == 42);
  uint8_t small = 1;
  assert(!DeviceValue(300).to(small) && !DeviceValue(-1).to(small) && small == 1);
  double d = 0;
  assert(DeviceValue("1e3").to(d) && d == 1000.0);
  std::string text;
  assert(DeviceValue(1.5).to(text) && text == "1.5");
  assert(DeviceValue(true).as<std::string>() == "true");
  assert(DeviceValue("x").as<int>(-1) == -1);

  assert(DeviceValue::parse("true").type == ValueType::Bool);
  assert(DeviceValue::parse("-12").intVal == -12);
  assert(DeviceValue::parse("2.5").type == ValueType::Double);
  assert(DeviceValue::parse("\"on\"").stringVal == "on");
  assert(DeviceValue::parse("on").stringVal == "on");
  assert(DeviceValue::parse("12abc").stringVal == "12abc");
  assert(DeviceValue::parse("null").isNull());

  const DeviceValue quoted("say \"hi\"");
  assert(DeviceValue::parse(quoted.toJson()) == quoted);
  ++testsPassed;
  std::cout << "  [PASS] testDeviceValueConversions\n";
}

void testJsonFields() {
  const std::string json =
      R"({"state":"on","reading":{"values":[1.5,2],"ok":true},"gone":null,"a.b":3})";
  DeviceValue v;
  assert(readJsonField(json, "state", v) && v.stringVal == "on");
  assert(readJsonField(json, "reading.values.1", v) && v.intVal == 2);
  assert(readJsonField(json, "reading.ok", v) && v.boolVal);
  assert(readJsonField(json, "reading", v) && v.stringVal == R"({"values":[1.5,2],"ok":true})");
  assert(readJsonField(json, "gone", v) && v.isNull());
  assert(readJsonField(json, "a.b", v) && v.intVal == 3);
  assert(!readJsonField(json, "missing", v));
  assert(!readJsonField(json, "reading.values.5", v));
  assert(!readJsonField("on", "state", v));
  assert(readJsonField("on", "", v) && v.stringVal == "on");
  assert(!readJsonField("", "", v));

  DeviceEvent event;
  event.data = R"({"state":"off","level":40})";
  bool on = true;
  int level = 0;
  assert(event.read("state", on) && !on);
  assert(event.read("level", level) && level == 40);
  assert(event["level"].as<float>() == 40.0f);
  assert(!event.has("source") && event["source"].isNull());

  assert(buildJsonObject({{"state", "on"}, {"level", 40}, {"ok", true}}) ==
         R"({"state":"on","level":40,"ok":true})");
  assert(buildJsonObject({}) == "{}");
  ++testsPassed;
  std::cout << "  [PASS] testJsonFields\n";
}

int main() {
  std::cout << "Running Atom protocol unit tests...\n";
  testParseServerUrl();
  testProvisioning();
  testBuildHelloFrame();
  testBuildPublishAndSubscribeFrames();
  testBuildVariableSetAndFunctionResultAndPing();
  testParseIncomingFrames();
  testParseTraceparent();
  testBuildOtaStatusFrame();
  testBuildOtaDownloadUrl();
  testMatchEventPrefix();
  testParseConnectedExtended();
  testParseNewServerFrames();
  testBuildHelloExtended();
  testBuildKeepaliveAndGoodbye();
  testBuildVitalsFrame();
  testBuildPublishExtended();
  testBuildRequestFrames();
  testConnectorFrames();
  testHelpers();
  testTokenBucket();
  testDeviceValueConversions();
  testJsonFields();
  std::cout << "All " << testsPassed << " test suites passed!\n";
  return 0;
}
