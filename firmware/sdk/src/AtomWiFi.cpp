#include "AtomWiFi.h"

#include <ArduinoJson.h>

#include "AtomSystem.h"

#ifdef __ZEPHYR__
#include <zephyr/sys/reboot.h>
#endif

namespace atom {

namespace {

constexpr uint32_t kInitialReconnectDelayMs = 2000;
#ifdef ATOM_HAS_WIFI
constexpr uint32_t kMaxReconnectDelayMs = 30000;
constexpr uint32_t kConnectTimeoutMs = 15000;
#endif
#ifdef ESP32
constexpr uint16_t kDnsPort = 53;
#endif

String nextToken(const String& input, int& pos) {
  const int len = input.length();
  while (pos < len && isspace(static_cast<unsigned char>(input[pos]))) {
    ++pos;
  }
  if (pos >= len) {
    return "";
  }

  String token;
  if (input[pos] == '"' || input[pos] == '\'') {
    const char quote = input[pos++];
    while (pos < len && input[pos] != quote) {
      if (input[pos] == '\\' && pos + 1 < len) {
        ++pos;
      }
      token += input[pos++];
    }
    if (pos < len && input[pos] == quote) {
      ++pos;
    }
  } else {
    while (pos < len && !isspace(static_cast<unsigned char>(input[pos]))) {
      token += input[pos++];
    }
  }
  return token;
}

String remainderFrom(const String& input, int pos) {
  const int len = input.length();
  while (pos < len && isspace(static_cast<unsigned char>(input[pos]))) {
    ++pos;
  }
  if (pos >= len) {
    return "";
  }
  String out = input.substring(pos);
  out.trim();
  return out;
}

}  // namespace

AtomWiFi::AtomWiFi(const char* nvsNamespace)
    : configStore_(nvsNamespace) {}

void AtomWiFi::begin(
    const AtomConfigData& defaults,
    bool autoStartPortalIfUnconfigured,
    bool enableSerialCli,
    Stream* cliStream) {
  cliEnabled_ = enableSerialCli;
  cliStream_ = cliStream ? cliStream : &Serial;
  portalSsid_ = buildPortalSsid();

  loadOrApplyDefaults(defaults);

  if (!AtomConfig::hasWiFiCredentials(configData_)) {
    if (autoStartPortalIfUnconfigured) {
      startSetupPortal();
    } else if (cliStream_) {
      cliStream_->println(F("[Atom] No Wi-Fi credentials configured. Run 'wifi set <ssid> <pass>' or 'portal'."));
    }
    return;
  }

  reconnectDelayMs_ = kInitialReconnectDelayMs;
  attemptWiFiConnect();
}

void AtomWiFi::setCliHooks(const AtomCliHooks& hooks) {
  cliHooks_ = hooks;
}

void AtomWiFi::loadOrApplyDefaults(const AtomConfigData& defaults) {
  configStore_.load(configData_);
  if (configData_.wifiSsid.length() == 0 && defaults.wifiSsid.length() > 0) {
    configData_.wifiSsid = defaults.wifiSsid;
    configData_.wifiPass = defaults.wifiPass;
  }
  if (configData_.serverUrl.length() == 0 && defaults.serverUrl.length() > 0) {
    configData_.serverUrl = defaults.serverUrl;
  }
  if (configData_.deviceToken.length() == 0 && defaults.deviceToken.length() > 0) {
    configData_.deviceToken = defaults.deviceToken;
  }
  if (configData_.fleet.length() == 0 && defaults.fleet.length() > 0) {
    configData_.fleet = defaults.fleet;
  }
  if (configData_.deviceName.length() == 0 && defaults.deviceName.length() > 0) {
    configData_.deviceName = defaults.deviceName;
  }
}

void AtomWiFi::loop() {
  if (cliEnabled_) {
    handleSerialCli();
  }

  if (pendingRebootAtMs_ != 0 && static_cast<int32_t>(millis() - pendingRebootAtMs_) >= 0) {
    reboot();
  }

#ifdef ESP32
  if (portalActive_) {
    dnsServer_.processNextRequest();
    if (webServer_) {
      webServer_->handleClient();
    }
    return;
  }
#endif

#ifdef ATOM_HAS_WIFI

  const bool connected = (WiFi.status() == WL_CONNECTED);
  if (connected) {
    if (!wasConnected_) {
      wasConnected_ = true;
      connectInFlight_ = false;
      reconnectDelayMs_ = kInitialReconnectDelayMs;
      if (cliStream_) {
        cliStream_->print(F("[Atom] Wi-Fi connected: "));
        cliStream_->print(WiFi.localIP());
        cliStream_->print(F(" (RSSI "));
        cliStream_->print(WiFi.RSSI());
        cliStream_->println(F(" dBm)"));
      }
    }
    return;
  }

  if (wasConnected_) {
    wasConnected_ = false;
    connectInFlight_ = false;
    lastConnectAttemptMs_ = millis();
    if (cliStream_) {
      cliStream_->println(F("[Atom] Wi-Fi disconnected, scheduling reconnect..."));
    }
  }

  if (!AtomConfig::hasWiFiCredentials(configData_)) {
    return;
  }

  const uint32_t now = millis();
  if (connectInFlight_) {
    if (now - lastConnectAttemptMs_ >= kConnectTimeoutMs) {
      connectInFlight_ = false;
      lastConnectAttemptMs_ = now;
      reconnectDelayMs_ = min(reconnectDelayMs_ * 2, kMaxReconnectDelayMs);
      if (cliStream_) {
        cliStream_->print(F("[Atom] Wi-Fi connect timed out, retrying in "));
        cliStream_->print(reconnectDelayMs_ / 1000);
        cliStream_->println(F("s"));
      }
    }
  } else if (now - lastConnectAttemptMs_ >= reconnectDelayMs_) {
    attemptWiFiConnect();
  }
#endif
}

void AtomWiFi::attemptWiFiConnect() {
#ifdef ATOM_HAS_WIFI
  if (!AtomConfig::hasWiFiCredentials(configData_)) {
    return;
  }
  WiFi.mode(WIFI_STA);
  // Modem power-save delays inbound packets until the next AP beacon (100-300 ms).
#ifdef ESP8266
  WiFi.setSleepMode(WIFI_NONE_SLEEP);
#else
  WiFi.setSleep(false);
#endif
  WiFi.setAutoReconnect(false);
  if (configData_.deviceName.length() > 0) {
#ifdef ESP8266
    WiFi.hostname(configData_.deviceName.c_str());
#else
    WiFi.setHostname(configData_.deviceName.c_str());
#endif
  }
  WiFi.begin(configData_.wifiSsid.c_str(), configData_.wifiPass.c_str());
  ++connectAttempts_;
  connectInFlight_ = true;
  lastConnectAttemptMs_ = millis();
  if (cliStream_) {
    cliStream_->print(F("[Atom] Connecting to Wi-Fi '"));
    cliStream_->print(configData_.wifiSsid);
    cliStream_->println(F("'..."));
  }
#endif
}

bool AtomWiFi::setWiFi(const String& ssid, const String& pass) {
  configData_.wifiSsid = ssid;
  configData_.wifiPass = pass;
  const bool ok = configStore_.save(configData_);
  if (portalActive_) {
    stopSetupPortal();
  }
  wasConnected_ = false;
  connectInFlight_ = false;
  reconnectDelayMs_ = kInitialReconnectDelayMs;
  attemptWiFiConnect();
  return ok;
}

bool AtomWiFi::setCloud(const String& url, const String& token) {
  configData_.serverUrl = url;
  configData_.deviceToken = token;
  const bool ok = configStore_.save(configData_);
  if (cliHooks_.onCloudConfigChanged) {
    cliHooks_.onCloudConfigChanged();
  }
  return ok;
}

bool AtomWiFi::clearCredentials() {
  configData_ = AtomConfigData{};
  const bool ok = configStore_.clear();
#if defined(ESP32) || defined(__ZEPHYR__)
  WiFi.disconnect(true, true);
#elif defined(ESP8266)
  WiFi.disconnect(true);
#endif
  wasConnected_ = false;
  connectInFlight_ = false;
  if (cliHooks_.onCloudConfigChanged) {
    cliHooks_.onCloudConfigChanged();
  }
  return ok;
}

void AtomWiFi::startSetupPortal() {
#ifdef ESP32
  if (portalActive_) {
    return;
  }

  portalSsid_ = buildPortalSsid();
  WiFi.disconnect(true);
  WiFi.mode(WIFI_AP_STA);
  IPAddress apIP(192, 168, 4, 1);
  IPAddress netMask(255, 255, 255, 0);
  WiFi.softAPConfig(apIP, apIP, netMask);
  WiFi.softAP(portalSsid_.c_str());

  dnsServer_.start(kDnsPort, "*", apIP);

  if (!webServer_) {
    webServer_ = new WebServer(80);
  }

  webServer_->on("/", HTTP_GET, [this]() {
    webServer_->send(200, "text/html", renderPortalHtml());
  });

  webServer_->on("/scan", HTTP_GET, [this]() {
    int count = WiFi.scanNetworks();
    JsonDocument doc;
    JsonArray arr = doc.to<JsonArray>();
    for (int i = 0; i < count; ++i) {
      JsonObject obj = arr.add<JsonObject>();
      obj["ssid"] = WiFi.SSID(i).c_str();
      obj["rssi"] = WiFi.RSSI(i);
      obj["open"] = (WiFi.encryptionType(i) == WIFI_AUTH_OPEN);
    }
    WiFi.scanDelete();
    std::string json;
    serializeJson(doc, json);
    webServer_->send(200, "application/json", json.c_str());
  });

  webServer_->on("/save", HTTP_POST, [this]() {
    const String ssid = webServer_->arg("wifi_ssid");
    const String pass = webServer_->arg("wifi_pass");
    const String url = webServer_->arg("server_url");
    const String token = webServer_->arg("device_token");
    const String fleet = webServer_->arg("fleet");
    const String name = webServer_->arg("device_name");

    if (ssid.length() > 0) {
      configData_.wifiSsid = ssid;
      configData_.wifiPass = pass;
    }
    if (url.length() > 0) {
      configData_.serverUrl = url;
    }
    if (token.length() > 0) {
      configData_.deviceToken = token;
    }
    configData_.fleet = fleet;
    configData_.deviceName = name;
    configStore_.save(configData_);

    webServer_->send(
        200,
        "text/html",
        "<!doctype html><html><head><meta charset='utf-8'><meta name='viewport' content='width=device-width,initial-scale=1'>"
        "<title>Atom Saved</title>"
        "<style>body{font-family:system-ui,sans-serif;background:#0f172a;color:#e2e8f0;display:flex;align-items:center;justify-content:center;min-height:100vh;margin:0;padding:1rem;}"
        ".card{background:#1e293b;border:1px solid #334155;border-radius:12px;padding:1.5rem;max-width:420px;text-align:center;}</style></head>"
        "<body><div class='card'><h2>Configuration Saved</h2><p>Rebooting device and connecting to Wi-Fi...</p></div></body></html>");

    pendingRebootAtMs_ = millis() + 1500;
  });

  webServer_->onNotFound([this]() {
    webServer_->sendHeader("Location", "http://192.168.4.1/", true);
    webServer_->send(302, "text/plain", "");
  });

  webServer_->begin();
  portalActive_ = true;

  if (cliStream_) {
    cliStream_->print(F("[Atom] Captive setup portal started: SSID='"));
    cliStream_->print(portalSsid_);
    cliStream_->println(F("' at http://192.168.4.1"));
  }
#elif defined(__ZEPHYR__)
  // No setup portal on these boards: the serial CLI and `atom serial provision` set them up.
  // The Xenon has no Wi-Fi to set up; it reaches Atom over Thread.
  if (IS_ENABLED(CONFIG_WIFI) && cliStream_) {
    cliStream_->println(F("[Atom] No Wi-Fi credentials configured. Run 'wifi set <ssid> <pass>'."));
  }
#else
  portalActive_ = true;
#endif
}

void AtomWiFi::stopSetupPortal() {
#ifdef ESP32
  if (!portalActive_) {
    return;
  }
  dnsServer_.stop();
  if (webServer_) {
    webServer_->stop();
    delete webServer_;
    webServer_ = nullptr;
  }
  WiFi.softAPdisconnect(true);
  WiFi.mode(WIFI_STA);
  portalActive_ = false;
  if (cliStream_) {
    cliStream_->println(F("[Atom] Captive setup portal stopped."));
  }
#else
  portalActive_ = false;
#endif
}

bool AtomWiFi::isWiFiConnected() const {
#ifdef ATOM_HAS_WIFI
  return WiFi.status() == WL_CONNECTED;
#else
  return false;
#endif
}

String AtomWiFi::localIP() const {
#ifdef ATOM_HAS_WIFI
  if (portalActive_) {
    return WiFi.softAPIP().toString();
  }
  return WiFi.localIP().toString();
#else
  return "0.0.0.0";
#endif
}

int32_t AtomWiFi::rssi() const {
#ifdef ATOM_HAS_WIFI
  if (WiFi.status() == WL_CONNECTED) {
    return WiFi.RSSI();
  }
#endif
  return 0;
}

void AtomWiFi::reboot() {
#ifdef ATOM_HAS_WIFI
  if (cliStream_) {
    cliStream_->println(F("[Atom] Rebooting..."));
    cliStream_->flush();
  }
  delay(100);
#ifdef __ZEPHYR__
  sys_reboot(SYS_REBOOT_COLD);
#else
  ESP.restart();
#endif
#endif
}

void AtomWiFi::handleSerialCli() {
  if (!cliStream_) {
    return;
  }
  while (cliStream_->available() > 0) {
    const char c = static_cast<char>(cliStream_->read());
    if (c == '\r' || c == '\n') {
      String line = cliBuffer_;
      cliBuffer_ = "";
      line.trim();
      if (line.length() > 0) {
        processCliLine(line);
      }
    } else if (c == '\b' || static_cast<unsigned char>(c) == 0x7f) {
      if (cliBuffer_.length() > 0) {
        cliBuffer_.remove(cliBuffer_.length() - 1);
      }
    } else if ((c == '\t' || static_cast<unsigned char>(c) >= 0x20) && cliBuffer_.length() < 256) {
      cliBuffer_ += c;
    }
  }
}

void AtomWiFi::processCliLine(const String& rawLine) {
  String line = rawLine;
  line.replace("\r", "");
  line.replace("\n", "");
  line.trim();
  if (line.length() == 0) {
    return;
  }
  int pos = 0;
  const String cmd = nextToken(line, pos);

  if (cmd == "help" || cmd == "?") {
    printHelp();
    return;
  }

  if (cmd == "status") {
    printStatus();
    return;
  }

  if (cmd == "wifi") {
    const String sub = nextToken(line, pos);
    if (sub == "scan") {
      handleWifiScanCommand();
      return;
    }
    if (sub == "set") {
      const String ssid = nextToken(line, pos);
      const String pass = remainderFrom(line, pos);
      if (ssid.length() == 0) {
        if (cliStream_) {
          cliStream_->println(F("Usage: wifi set <ssid> <pass>"));
        }
        return;
      }
      setWiFi(ssid, pass);
      if (cliStream_) {
        cliStream_->print(F("[Atom] Saved Wi-Fi SSID: "));
        cliStream_->println(ssid);
      }
      return;
    }
    if (cliStream_) {
      cliStream_->println(F("Usage: wifi scan | wifi set <ssid> <pass>"));
    }
    return;
  }

  if (cmd == "cloud") {
    const String sub = nextToken(line, pos);
    if (sub == "set") {
      const String url = nextToken(line, pos);
      const String token = nextToken(line, pos);  // without one, the board asks to be claimed
      if (url.length() == 0) {
        if (cliStream_) {
          cliStream_->println(F("Usage: cloud set <url> [token]"));
        }
        return;
      }
      setCloud(url, token);
      if (cliStream_) {
        cliStream_->print(F("[Atom] Saved cloud server: "));
        cliStream_->println(url);
      }
      return;
    }
    if (cliStream_) {
      cliStream_->println(F("Usage: cloud set <url> [token]"));
    }
    return;
  }

  if (cmd == "portal") {
    if (portalActive_) {
      stopSetupPortal();
    } else {
      startSetupPortal();
    }
    return;
  }

  if (cmd == "publish") {
    const String name = nextToken(line, pos);
    const String data = remainderFrom(line, pos);
    if (name.length() == 0) {
      if (cliStream_) {
        cliStream_->println(F("Usage: publish <name> <data>"));
      }
      return;
    }
    if (cliHooks_.onPublish && cliHooks_.onPublish(name, data)) {
      if (cliStream_) {
        cliStream_->print(F("[Atom] Published event: "));
        cliStream_->println(name);
      }
    } else if (cliStream_) {
      cliStream_->println(F("[Atom] Publish failed (not connected to cloud)."));
    }
    return;
  }

  if (cmd == "reset") {
    clearCredentials();
    if (cliStream_) {
      cliStream_->println(F("[Atom] Cleared NVS credentials."));
    }
    return;
  }

  if (cmd == "reboot") {
    reboot();
    return;
  }

  if (cliStream_) {
    cliStream_->print(F("[Atom] Unknown command: '"));
    cliStream_->print(cmd);
    cliStream_->println(F("'. Type 'help' for commands."));
  }
}

void AtomWiFi::printHelp() {
  if (!cliStream_) {
    return;
  }
  cliStream_->println(F("Atom serial CLI:"));
  cliStream_->println(F("  help                     Show this help"));
  cliStream_->println(F("  status                   Show Wi-Fi, cloud, and NVS status"));
  cliStream_->println(F("  wifi scan                Scan nearby Wi-Fi networks"));
  cliStream_->println(F("  wifi set <ssid> <pass>   Save Wi-Fi credentials and connect"));
  cliStream_->println(F("  cloud set <url> [token]  Save Atom server URL and token"));
  cliStream_->println(F("  portal                   Toggle Wi-Fi captive setup portal"));
  cliStream_->println(F("  publish <name> <data>    Publish event to the global event bus"));
  cliStream_->println(F("  reset                    Clear saved NVS credentials"));
  cliStream_->println(F("  reboot                   Restart the device"));
}

void AtomWiFi::printStatus() {
  if (!cliStream_) {
    return;
  }
  cliStream_->println(F("--- Atom Status ---"));
  cliStream_->print(F("Wi-Fi SSID:  "));
  cliStream_->println(configData_.wifiSsid.length() ? configData_.wifiSsid : F("(unset)"));
  cliStream_->print(F("Wi-Fi State: "));
  cliStream_->println(isWiFiConnected() ? F("CONNECTED") : (portalActive_ ? F("PORTAL") : F("DISCONNECTED")));
  cliStream_->print(F("IP Address:  "));
  cliStream_->println(localIP());
  cliStream_->print(F("RSSI:        "));
  cliStream_->print(rssi());
  cliStream_->println(F(" dBm"));
  cliStream_->print(F("Server URL:  "));
  cliStream_->println(configData_.serverUrl.length() ? configData_.serverUrl : F("(unset)"));
  cliStream_->print(F("Token:       "));
  cliStream_->println(configData_.deviceToken.length() ? F("(configured)") : F("(unset)"));
  cliStream_->print(F("Cloud WS:    "));
  const bool cloudOk = cliHooks_.isCloudConnected ? cliHooks_.isCloudConnected() : false;
  cliStream_->println(cloudOk ? F("CONNECTED") : F("DISCONNECTED"));
#ifdef ATOM_HAS_WIFI
  cliStream_->print(F("Free Heap:   "));
  cliStream_->print(systemFreeMemory());
  cliStream_->println(F(" bytes"));
#endif
  cliStream_->println(F("-----------------------"));
}

void AtomWiFi::handleWifiScanCommand() {
#ifdef ATOM_HAS_WIFI
  if (!cliStream_) {
    return;
  }
  cliStream_->println(F("[Atom] Scanning Wi-Fi networks..."));
  const int count = WiFi.scanNetworks();
  if (count <= 0) {
    cliStream_->println(F("[Atom] No networks found."));
    return;
  }
  for (int i = 0; i < count; ++i) {
    cliStream_->print(F("  "));
    cliStream_->print(i + 1);
    cliStream_->print(F(". "));
    cliStream_->print(WiFi.SSID(i));
    cliStream_->print(F(" ("));
    cliStream_->print(WiFi.RSSI(i));
    cliStream_->println(F(" dBm)"));
  }
  WiFi.scanDelete();
#else
  if (cliStream_) {
    cliStream_->println(F("[Atom] Wi-Fi scan is only supported on ESP32/ESP8266."));
  }
#endif
}

String AtomWiFi::buildPortalSsid() const {
#ifdef ESP32
  const uint64_t mac = ESP.getEfuseMac();
  char suffix[5];
  snprintf(suffix, sizeof(suffix), "%04X", static_cast<unsigned int>((mac >> 32) & 0xFFFF));
  return String("Atom-Setup-") + suffix;
#else
  return "Atom-Setup-0000";
#endif
}

String AtomWiFi::htmlEscape(const String& raw) {
  String out;
  out.reserve(raw.length());
  for (size_t i = 0; i < raw.length(); ++i) {
    const char c = raw[i];
    if (c == '&') out += F("&amp;");
    else if (c == '<') out += F("&lt;");
    else if (c == '>') out += F("&gt;");
    else if (c == '"') out += F("&quot;");
    else if (c == '\'') out += F("&#39;");
    else out += c;
  }
  return out;
}

String AtomWiFi::renderPortalHtml() const {
  String html;
  html.reserve(2400);
  html += F("<!doctype html><html><head><meta charset='utf-8'>"
            "<meta name='viewport' content='width=device-width,initial-scale=1'>"
            "<title>Atom Setup</title>"
            "<style>"
            "body{font-family:system-ui,-apple-system,sans-serif;background:#0f172a;color:#e2e8f0;margin:0;padding:1.25rem;}"
            ".wrap{max-width:460px;margin:0 auto;background:#1e293b;border:1px solid #334155;border-radius:14px;padding:1.5rem;}"
            "h1{margin:0 0 .25rem;font-size:1.35rem;color:#38bdf8;}"
            "p.sub{margin:0 0 1.25rem;color:#94a3b8;font-size:.9rem;}"
            "label{display:block;margin:.85rem 0 .3rem;font-size:.85rem;color:#cbd5e1;font-weight:600;}"
            "input{width:100%;box-sizing:border-box;padding:.65rem .75rem;border-radius:8px;border:1px solid #475569;background:#0f172a;color:#f8fafc;font-size:.95rem;}"
            "button{margin-top:1rem;width:100%;padding:.75rem;border:0;border-radius:8px;background:#0284c7;color:#fff;font-size:1rem;font-weight:600;cursor:pointer;}"
            "button.sec{background:#334155;margin-top:.5rem;font-size:.85rem;padding:.55rem;}"
            "#nets{margin-top:.5rem;display:flex;flex-direction:column;gap:.35rem;}"
            ".net{display:flex;justify-content:space-between;background:#0f172a;border:1px solid #334155;border-radius:6px;padding:.45rem .65rem;cursor:pointer;font-size:.85rem;}"
            "</style></head><body><div class='wrap'>"
            "<h1>Atom Setup</h1><p class='sub'>Configure Wi-Fi and Atom cloud credentials.</p>"
            "<button type='button' class='sec' onclick='scan()'>Scan Wi-Fi Networks</button>"
            "<div id='nets'></div>"
            "<form method='POST' action='/save'>"
            "<label>Wi-Fi SSID</label><input id='ssid' name='wifi_ssid' required value='");
  html += htmlEscape(configData_.wifiSsid);
  html += F("'><label>Wi-Fi Password</label><input name='wifi_pass' type='password' value='");
  html += htmlEscape(configData_.wifiPass);
  html += F("'><label>Atom server URL</label><input name='server_url' placeholder='http://192.168.1.10:8000' required value='");
  html += htmlEscape(configData_.serverUrl);
  html += F("'><label>Device Token</label><input name='device_token' placeholder='dos_...' required value='");
  html += htmlEscape(configData_.deviceToken);
  html += F("'><label>Fleet (optional)</label><input name='fleet' value='");
  html += htmlEscape(configData_.fleet);
  html += F("'><label>Device Name (optional)</label><input name='device_name' value='");
  html += htmlEscape(configData_.deviceName);
  html += F("'><button type='submit'>Save &amp; Reboot</button></form>"
            "<script>"
            "async function scan(){"
            "const el=document.getElementById('nets');el.textContent='Scanning...';"
            "try{const r=await fetch('/scan');const list=await r.json();el.innerHTML='';"
            "list.forEach(n=>{const d=document.createElement('div');d.className='net';"
            "d.innerHTML='<span>'+n.ssid+'</span><span>'+n.rssi+' dBm</span>';"
            "d.onclick=()=>{document.getElementById('ssid').value=n.ssid;};el.appendChild(d);});"
            "}catch(e){el.textContent='Scan failed';}}"
            "</script></div></body></html>");
  return html;
}

}  // namespace atom
