# Particle Device OS Reference Specification & `atom` Parity Map

> **Source baseline:** Upstream [`particle-iot/device-os`](https://github.com/particle-iot/device-os) `develop` branch, commit `230b1f4` (Device OS 6.x). All C++ signatures, enums, limits, diagnostic IDs, and CoAP wire paths in this document are verified directly against `wiring/inc/`, `system/inc/`, `system/src/`, `communication/inc/`, `communication/src/`, `services/inc/`, and `hal/inc/`.

---

## Table of Contents

1. [User-Facing Wiring & Application APIs](#1-user-facing-wiring--application-apis)
   - [1.1 Cloud (`Particle.*`)](#11-cloud-particle)
   - [1.2 System (`System.*`)](#12-system-system)
   - [1.3 Connectivity (`WiFi.*`, `Cellular.*`, `Network.*`, `BLE.*`, Sockets)](#13-connectivity-wifi-cellular-network-ble-sockets)
   - [1.4 Hardware, Timing, Logging & Concurrency](#14-hardware-timing-logging--concurrency)
2. [Cloud Events, Device Vitals & Telemetry Structures](#2-cloud-events-device-vitals--telemetry-structures)
   - [2.1 System / `spark/*` Events](#21-system--spark-events)
   - [2.2 Device Describe Payloads (`DESCRIBE_SYSTEM` & `DESCRIBE_APPLICATION`)](#22-device-describe-payloads-describe_system--describe_application)
   - [2.3 Device Vitals / Diagnostics Schema (`DESCRIBE_METRICS` / `spark/device/diagnostics/update`)](#23-device-vitals--diagnostics-schema-describe_metrics--sparkdevicediagnosticsupdate)
   - [2.4 User / Application Events & `CloudEvent` (Device OS 6.x+)](#24-user--application-events--cloudevent-device-os-6x)
3. [Wire Protocol Summary & `atom` Parity Mapping](#3-wire-protocol-summary--atom-parity-mapping)
   - [3.1 CoAP / DTLS Framing & URI Dispatch Table](#31-coap--dtls-framing--uri-dispatch-table)
   - [3.2 Particle Device OS → `atom` Mapping & Parity Gaps](#32-particle-device-os--atom-mapping--parity-gaps)

---

## 1. User-Facing Wiring & Application APIs

### 1.1 Cloud (`Particle.*`)

Defined in `wiring/inc/spark_wiring_cloud.h`, `wiring/inc/spark_wiring_cloud_event.h`, `wiring/inc/spark_wiring_variant.h`, and `system/inc/system_cloud.h`. Global singleton: `extern CloudClass Particle;` (legacy alias `Spark` is deprecated).

#### Connection Lifecycle & Properties

| Method | Signature | Notes |
| --- | --- | --- |
| `connect()` | `static void connect()` | Sets cloud auto-connect flag; system thread establishes DTLS/CoAP session. |
| `disconnect()` | `static void disconnect(const CloudDisconnectOptions& opts = {})` | Disconnects cloud session; honors graceful/timeout/clearSession/reconnect options. |
| `connected()` | `static bool connected()` | Returns `true` when handshake & session are active. |
| `disconnected()` | `static bool disconnected()` | `!connected()`. |
| `process()` | `static bool process()` | Calls `application_checkin()` and pumps cloud protocol state machine (required in `MANUAL` / non-threaded mode). |
| `deviceID()` | `static String deviceID()` | 24-hex-char device identifier (`System.deviceID()`). |
| `setDisconnectOptions()` | `static void setDisconnectOptions(const CloudDisconnectOptions& opts)` | Sets default options for subsequent disconnects (including sleep/reset). |
| `connectionInterface()` | `spark::NetworkClass& connectionInterface()` | Returns the active `NetworkClass` (`WiFi`, `Cellular`, `Ethernet`) carrying the cloud session. |
| `keepAlive()` | `static void keepAlive(unsigned sec)` / `keepAlive(std::chrono::seconds)` / `keepAlive(unsigned sec, network_interface_t)` | Sets UDP/DTLS NAT keepalive ping interval (`SPARK_CLOUD_PING_INTERVAL`). |
| `getKeepAlive()` | `static int getKeepAlive()` / `getKeepAlive(network_interface_t)` | Returns current keepalive interval in seconds (or negative error). |
| `publishVitals()` | `int publishVitals(system_tick_t period_s = particle::NOW)` / `publishVitals(std::chrono::seconds)` | `particle::NOW` (`-1`): immediate publish; `0`: final publish + disable periodic; `n`: immediate + every `n` seconds. |
| `maxEventDataSize()` | `static int maxEventDataSize()` | Negotiated max event payload size in bytes (negative if disconnected). |
| `maxVariableValueSize()` | `static int maxVariableValueSize()` | Negotiated max variable value size in bytes (negative if disconnected). |
| `maxFunctionArgumentSize()` | `static int maxFunctionArgumentSize()` | Negotiated max function argument size in bytes (negative if disconnected). |

**`CloudDisconnectOptions` builder methods:**
- `.graceful(bool)` — flush pending ACKs and send CoAP Goodbye before closing (`SPARK_CLOUD_DISCONNECT_OPTION_GRACEFUL`).
- `.timeout(system_tick_t ms | std::chrono::milliseconds)` — max wait for ACKs (`SPARK_CLOUD_DISCONNECT_OPTION_TIMEOUT`).
- `.clearSession(bool)` — discard DTLS session resumption state (`SPARK_CLOUD_DISCONNECT_OPTION_CLEAR_SESSION`).
- `.reconnect(bool)` — close socket but keep auto-connect flag enabled (`SPARK_CLOUD_DISCONNECT_OPTION_RECONNECT_IMMEDIATELY`).

#### Publishing Events (`Particle.publish`)

**`PublishFlags`** (`system/inc/system_cloud.h` / `wiring/inc/spark_wiring_cloud.h`):
- `PUBLIC` (`0x00`) — legacy flag; in modern Particle Cloud all device events are scoped to the owning account/product.
- `PRIVATE` (`0x01`) — private event scope (default for modern firmware).
- `NO_ACK` (`0x02`) — send as CoAP `NON` (non-confirmable); future resolves immediately on local enqueue.
- `WITH_ACK` (`0x08`) — send as CoAP `CON` (confirmable); future resolves on CoAP ACK (timeout `SEND_EVENT_ACK_TIMEOUT = 20000 ms`).

**`particle::ContentType`** (mapped to `CoapContentFormat` in `communication/inc/coap_defs.h`):
- `ContentType::TEXT` = `0` (`text/plain; charset=utf-8`)
- `ContentType::JPEG` = `22` (`image/jpeg`)
- `ContentType::PNG` = `23` (`image/png`)
- `ContentType::BINARY` = `42` (`application/octet-stream`)
- `ContentType::STRUCTURED` = `65001` (`application/vnd.particle.json+cbor`)

**Overloads:**
```cpp
// Classic text overloads (return particle::Future<bool>)
Future<bool> publish(const char* name);
Future<bool> publish(const char* name, const char* data);
Future<bool> publish(const char* name, const String& data);
Future<bool> publish(const char* name, const char* data, int ttl);
Future<bool> publish(const char* name, const String& data, int ttl);
Future<bool> publish(const char* name, PublishFlags flags1, PublishFlags flags2 = {});
Future<bool> publish(const char* name, const char* data, PublishFlags flags1, PublishFlags flags2 = {});
Future<bool> publish(const char* name, const String& data, PublishFlags flags1, PublishFlags flags2 = {});
Future<bool> publish(const char* name, const char* data, int ttl, PublishFlags flags1, PublishFlags flags2 = {});

// Content-typed / binary overloads (Device OS 6.x)
Future<bool> publish(const char* name, const char* data, ContentType type, PublishFlags flags = {});
Future<bool> publish(const char* name, const String& data, ContentType type, PublishFlags flags = {});
Future<bool> publish(const char* name, const char* data, size_t size, ContentType type, PublishFlags flags = {});

// Structured Variant (EventData) overload (Device OS 6.x)
Future<bool> publish(const char* name, const particle::EventData& data, PublishFlags flags = {});

// Extended CloudEvent overload (up to 16,384 bytes via CoAP blockwise)
bool publish(particle::CloudEvent event);
```

**Limits & Rate Limiting** (`communication/inc/protocol_defs.h`, `communication/src/publisher.h`):
- Max event name length: `MAX_EVENT_NAME_LENGTH = 64` bytes.
- Max legacy single-message payload: `MAX_EVENT_DATA_LENGTH = 1024` bytes (negotiated dynamically via `maxEventDataSize()`).
- Max `CloudEvent` payload: `CloudEvent::MAX_SIZE = COAP_MAX_PAYLOAD_SIZE = 16384` bytes.
- TTL: default `DEFAULT_CLOUD_EVENT_TTL = 60` s; max `MAX_EVENT_TTL_SECONDS = 16777215` s.
- Application publish rate limit: sliding window of **4 events per 1000 ms** burst (1 event/sec sustained); excess calls increment `DIAG_ID_CLOUD_RATE_LIMITED_EVENTS` and return `BANDWIDTH_EXCEEDED`.
- System (`spark*` / `particle*`) publish rate limit: **255 events per 65.536 s** (`millis >> 16`).

#### Subscribing to Events (`Particle.subscribe` / `Particle.unsubscribe`)

- Prefix-matched on event name; maximum `MAX_SUBSCRIPTIONS = 6` total (**2 system + 4 application**).
- Legacy `MY_DEVICES` / `ALL_DEVICES` and `deviceID` overloads are marked `[[deprecated("Subscription scope has no effect")]]`.
- Supported handler forms:
  - `void (*)(const char* name, const char* data)` (C function pointer)
  - `std::function<void(const char*, const char*)>` (lambda / functor)
  - `void (T::*)(const char*, const char*), T* instance` (member method)
  - `EventHandlerWithContentType` / `EventHandlerWithContentTypeFn`: `void(const char* name, const char* data, size_t size, ContentType type)`
  - `EventHandlerWithVariant` / `EventHandlerWithVariantFn`: `void(const char* name, EventData data)`
  - `EventHandlerWithCloudEvent` (`void(CloudEvent event)`) with `const SubscribeOptions& opts = SubscribeOptions()` (supports `.structured(true)` to request Cloud-side CBOR encoding).
- `void unsubscribe()` — removes all application subscriptions.

#### Cloud Variables (`Particle.variable`)

**Supported wire types (`Spark_Data_TypeDef` in `system/inc/system_cloud.h`):**

| Constant | Wire Type ID | C++ Types Accepted | Notes |
| --- | --- | --- | --- |
| `BOOLEAN` | `1` (`CLOUD_VAR_BOOLEAN`) | `bool` | Explicit `std::is_same<T, bool>` guard prevents function pointers registering as bool. |
| `INT` | `2` (`CLOUD_VAR_INT`) | `int`, `int32_t`, `uint32_t` | 32-bit integer. |
| `STRING` | `4` (`CLOUD_VAR_STRING`) | `String`, `const char*`, `char[N]`, `unsigned char[N]` | Max value `MAX_VARIABLE_VALUE_LENGTH = 1024` bytes. |
| `DOUBLE` | `9` (`CLOUD_VAR_DOUBLE`) | `double` | `float` triggers a compile-time error directing use of `double`. |

- **Max variable name length:** `USER_VAR_KEY_LENGTH` = `MAX_VARIABLE_KEY_LENGTH = 64` chars (enforced by `static_assert` on string literals).
- **Computed / lambda variables:** Any zero-argument callable `T&& fn` returning a type supported by `CloudVariableType<R>` (`bool`, integral `<= sizeof(int)`, floating-point `<= sizeof(double)`, `const char*`, `char*`, `String`) is heap-allocated and invoked on each cloud GET (`spark_variable_t::copy`).
- Cloud variables cannot be unregistered once registered.

#### Cloud Functions (`Particle.function`)

- **Signature:** `int fn(String arg)` (`user_function_int_str_t`), `std::function<int(String)>`, or class method `int (T::*fn)(String), T* instance`.
- **Max function name length:** `USER_FUNC_KEY_LENGTH` = `MAX_FUNCTION_KEY_LENGTH = 64` chars.
- **Max argument length:** `MAX_FUNCTION_ARG_LENGTH = 1024` bytes.
- Return value is a signed 32-bit `int` serialized back in the CoAP `CHANGED` response payload.

#### Time Sync & Ledger

- `bool syncTime()` — sends CoAP time sync request (`GET /t`) if connected.
- `bool syncTimePending()` — `true` while a sync request is in flight.
- `bool syncTimeDone()` — `!syncTimePending() || disconnected()`.
- `system_tick_t timeSyncedLast()` / `timeSyncedLast(time_t& tm)` — returns `millis()` tick of last sync (and optionally Unix timestamp).
- `static particle::Ledger ledger(const char* name)` & `static int useLedgers(names...)` — Device OS 6.x persistent cloud-synced key-value `VariantMap` documents (device-to-cloud or cloud-to-device).

---

### 1.2 System (`System.*`)

Defined in `wiring/inc/spark_wiring_system.h`, `system/inc/system_mode.h`, `system/inc/system_event.h`, `system/inc/system_sleep_configuration.h`, `wiring/inc/spark_wiring_startup.h`, `services/inc/system_defs.h`, and `hal/inc/core_hal.h`.

#### Modes, Threading & Startup Macros

| Macro | Values / Form | Behavior |
| --- | --- | --- |
| `SYSTEM_MODE(mode)` | `AUTOMATIC` (1), `SEMI_AUTOMATIC` (2), `MANUAL` (3), `SAFE_MODE` (4), `DEFAULT` (0) | Controls automatic network/cloud connection before `setup()` and `Particle.process()` pumping. |
| `SYSTEM_THREAD(state)` | `ENABLED`, `DISABLED` | **Enabled by default as of Device OS 6.2.0** (using the macro emits a deprecation warning; non-threaded mode is being phased out). |
| `STARTUP(code)` | `STARTUP(myInit())` | Runs `code` via static constructor before `setup()` (using `__COUNTER__`). |
| `waitFor(cond, timeout)` / `waitUntil(cond)` / `waitForNot(cond, timeout)` / `waitUntilNot(cond)` | Macros over `System.waitCondition(...)` | Spins calling `spark_process()` until condition holds or timeout (ms) expires. |

#### Identity, Version, Memory, Uptime & Resets

- `System.version()` → `String` (e.g. `"6.2.0"`), `System.versionNumber()` → `uint32_t` (`0xMMmmppRR`).
- `System.deviceID()` → `String` (24-char hex ID).
- `System.hardwareInfo()` → `SystemHardwareInfo` (`revision()`, `model()`, `variant()`, `featureFlags()`, `ncp()`).
- `System.freeMemory()` → `uint32_t` free heap bytes.
- `System.uptime()` → `unsigned` seconds since boot (`hal_timer_millis() / 1000`); `System.millis()` → 64-bit `uint64_t` milliseconds.
- `System.reset(flags)` / `System.reset(uint32_t data, flags)` — normal reset (`RESET_NO_WAIT` skips graceful cloud disconnect).
- `System.dfu(flags)` / `System.dfu(bool persist)` — enter USB DFU bootloader (`RESET_PERSIST_DFU` stays in DFU across resets).
- `System.enterSafeMode(flags)` — reboot with user app disabled, cloud-connected for OTA recovery.
- `System.factoryReset(flags)` — restore factory firmware/config.
- `System.resetReason()` → `System_Reset_Reason` enum; `System.resetReasonData()` → `uint32_t` (e.g. panic code or user data).

**`System_Reset_Reason` values (`services/inc/system_defs.h`):**
`NONE` (0), `UNKNOWN` (10), `PIN_RESET` (20), `POWER_MANAGEMENT` (30), `POWER_DOWN` (40), `POWER_BROWNOUT` (50), `WATCHDOG` (60), `UPDATE` (70), `UPDATE_ERROR` (80), `UPDATE_TIMEOUT` (90), `FACTORY_RESET` (100), `SAFE_MODE` (110), `DFU_MODE` (120), `PANIC` (130), `USER` (140), `CONFIG_UPDATE` (150).

#### OTA Updates & Reset Control

- `System.enableUpdates()` / `System.disableUpdates()` / `System.updatesEnabled()` — gate incoming OTA updates.
- `System.updatesPending()` — `true` if cloud has a deferred OTA waiting.
- `System.updatesForced()` — `true` if a forced OTA was flagged.
- `System.updateStatus()` — returns `UpdateStatus` (`UNKNOWN`, `NOT_AVAILABLE`, `PENDING`, `IN_PROGRESS`).
- `System.enableReset()` / `System.disableReset()` / `System.resetEnabled()` / `System.resetPending()` — gate system-initiated resets (e.g. post-OTA reboot).

#### Sleep (`System.sleep` & `SystemSleepConfiguration`)

Modern API: `SystemSleepResult System.sleep(const particle::SystemSleepConfiguration& config);`

**`SystemSleepMode` (`system/inc/system_sleep_configuration.h`):**
- `STOP` — MCU halted, RAM & peripheral state retained, resumes execution at next instruction.
- `ULTRA_LOW_POWER` — deeper power-down than STOP, RAM retained, wakes to next instruction.
- `HIBERNATE` — lowest power; SRAM lost (except retained backup RAM), wakes via full reset.
- `POWER_OFF` — full power-off (platform-dependent).

**`SystemSleepConfiguration` fluent builders:**
- `.mode(SystemSleepMode)`
- `.duration(system_tick_t ms | std::chrono::milliseconds)` — RTC timer wakeup.
- `.gpio(hal_pin_t pin, InterruptMode mode, PinType type = PinType::UNKNOWN)` / `.gpios(...)` — digital pin edge wakeup.
- `.analog(hal_pin_t pin, uint16_t voltage, AnalogInterruptMode trig)` (`ABOVE`, `BELOW`, `CROSS`) — LPCOMP wakeup.
- `.usart(const USARTSerial&)` — UART RX wakeup.
- `.network(network_interface_t, EnumFlags<SystemSleepNetworkFlag>)` — keep network interface alive (`INACTIVE_STANDBY` or active wake-on-packet).
- `.ble()` — wake on BLE activity.
- `.flag(SystemSleepFlag::WAIT_CLOUD)` — wait for cloud messages before sleeping.

**`SystemSleepResult`:** `.wakeupReason()` (`SystemSleepWakeupReason`: `UNKNOWN`, `BY_GPIO`, `BY_ADC`, `BY_DAC`, `BY_RTC`, `BY_LPCOMP`, `BY_USART`, `BY_I2C`, `BY_SPI`, `BY_TIMER`, `BY_CAN`, `BY_USB`, `BY_BLE`, `BY_NFC`, `BY_NETWORK`), `.wakeupPin()`, `.error()`.

#### System Events (`System.on` / `System.off`)

`SystemEventSubscription System.on(system_event_t events, handler)` accepts C function pointers, lambdas (`void()`, `void(system_event_t)`, `void(system_event_t, int)`, `void(system_event_t, int, void*)`), or member methods. Multiple events can be combined with `+` or `|`.

| Event Constant (`system_event_t`) | Bit | `param` Values (`SystemEventsParam`) |
| --- | --- | --- |
| `wifi_listen_begin` / `setup_begin` | `1<<1` | Entered listening/setup mode |
| `wifi_listen_update` / `setup_update` | `1<<2` | Listening mode tick/update |
| `wifi_listen_end` / `setup_end` | `1<<3` | Exited listening/setup mode (`setup_all` / `wifi_listen` = all 3) |
| `network_credentials` | `1<<4` | `network_credentials_added` (1), `network_credentials_cleared` (2) |
| `network_status` | `1<<5` | `powering_off` (2), `off` (3), `powering_on` (4), `on` (5), `connecting` (6), `connected` (7), `disconnecting` (10), `disconnected` (11) |
| `cloud_status` | `1<<6` | `disconnected` (0), `connecting` (1), `handshake` (2), `session_resume` (3), `connected` (8), `disconnecting` (9) |
| `button_status` | `1<<7` | `0` when pressed; `>0` duration in ms when released |
| `firmware_update` | `1<<8` | `begin` (0), `complete` (1), `progress` (2), `failed` (-1) |
| `firmware_update_pending` | `1<<9` | OTA update waiting while `System.disableUpdates()` is active |
| `reset_pending` | `1<<10` | System wants to reset while `System.disableReset()` is active |
| `reset` | `1<<11` | System is resetting immediately upon handler return |
| `button_click` | `1<<12` | Lower 4 bits = click count (`system_button_clicks(param)`) |
| `button_final_click` | `1<<13` | Lower 4 bits = final click count in multi-click series |
| `time_changed` | `1<<14` | `time_changed_manually` (0), `time_changed_sync` (1) |
| `low_battery` | `1<<15` | Low battery threshold crossed |
| `battery_state` | `1<<16` | `battery_state_t` changed |
| `power_source` | `1<<17` | `power_source_t` changed |
| `out_of_memory` | `1<<18` | `param` = requested allocation size that failed |
| `ble_prov_mode` | `1<<19` | `connected` (0), `disconnected` (1), `handshake_failed` (2), `handshake_done` (3) |
| `firmware_update_status` | `1<<20` | `UpdateStatus` changed |
| `aux_power_state` | `1<<21` | Auxiliary power status changed |
| `all_events` | `0xFFFFFFFFFFFFFFFF` | Wildcard for all system events |

#### Features, Power, Security & Env Vars

- `System.enableFeature(HAL_Feature)` / `disableFeature(...)` / `featureEnabled(...)` (`hal/inc/core_hal.h`):
  - `FEATURE_RETAINED_MEMORY`, `FEATURE_WARM_START`, `FEATURE_CLOUD_UDP`, `FEATURE_RESET_INFO`, `FEATURE_WIFI_POWERSAVE_CLOCK`, `FEATURE_ETHERNET_DETECTION`, `FEATURE_LED_OVERRIDDEN`, `FEATURE_DISABLE_EXTERNAL_LOW_SPEED_CLOCK`, `FEATURE_DISABLE_LISTENING_MODE`, plus `FEATURE_CONFIGURABLE_LOGGING`.
- Power management: `setPowerConfiguration(SystemPowerConfiguration)`, `getPowerConfiguration()`, `powerSource()`, `batteryState()`, `batteryCharge()` (UQ8.8 fixed-point percentage).
- Device protection: `System.protectedDevice()`, `System.setControlRequestFilter(...)`.
- Environment variables (Device OS 6.x, `HAL_PLATFORM_ENV`): `getEnv(name)`, `getEnv(name, String& | bool& | int&)`, `hasEnv(name)`, `listEnv()`, `clearEnv(bool reset = true)`.

---

### 1.3 Connectivity (`WiFi.*`, `Cellular.*`, `Network.*`, `BLE.*`, Sockets)

#### `NetworkClass` Abstraction (`wiring/inc/spark_wiring_network.h`)

Base class for `WiFi`, `Cellular`, and `Ethernet`, plus global `Network` (primary interface) and `Network.from(network_interface_t)`:
- Lifecycle: `on()`, `off()`, `isOn()`, `isOff()`, `connect(flags)`, `disconnect()`, `connecting()`, `ready()`, `listen(begin)`, `listening()`, `setListenTimeout(sec)`, `getListenTimeout()`.
- Routing & config: `prefer(bool)`, `isPreferred()`, `resolve(host, flushCache)`, `ping(IPAddress | String, nTries = 1, timeoutMs = 4000)`, `setConfig(NetworkInterfaceConfig)`, `getConfig(profile)`, `getConfigList()`.

#### `WiFi` (`wiring/inc/spark_wiring_wifi.h`)

Inherits `NetworkClass(NETWORK_INTERFACE_WIFI_STA)`:
- Credentials: `setCredentials(ssid)`, `setCredentials(ssid, pass)`, `setCredentials(ssid, pass, security, cipher)`, `setCredentials(WiFiCredentials)`, `hasCredentials()`, `clearCredentials()`, `getCredentials(WiFiAccessPoint* results, size_t count)`.
- Scanning: `scan(callback, cookie)`, `scan(WiFiAccessPoint* results, size_t count)`.
- Status & addressing: `SSID()`, `BSSID(uint8_t[6])`, `RSSI()` (returns `WiFiSignal` with `getStrength()`, `getStrengthValue()`, `getQuality()`, `getQualityValue()`, `getAccessTechnology()`), `localIP()`, `subnetMask()`, `gatewayIP()`, `dnsServerIP()`, `dhcpServerIP()`, `macAddress(uint8_t[6])`, `hostname()` / `setHostname(...)`, `useStaticIP()` / `setStaticIP(...)` / `useDynamicIP()`.
- RF: `selectAntenna(...)`, `getAntenna()`, `setCountryCode(...)`, `getCountryCode()`.

#### `Cellular` (`wiring/inc/spark_wiring_cellular.h`)

Inherits `NetworkClass(NETWORK_INTERFACE_CELLULAR)`:
- APN & SIM: `setCredentials(apn, user, pass)`, `clearCredentials()`, `setActiveSim(SimType)`, `getActiveSim()`.
- Signal & Radio: `RSSI()` / `getSignal()` (`CellularSignal`), `setBandSelect(...)`, `getBandSelect(...)`, `getBandAvailable(...)`.
- Telemetry & AT: `getDataUsage(CellularData&)`, `setDataUsage(...)`, `resetDataUsage()`, `command(fmt, ...)` (raw AT commands with optional callback & timeout), `lock()` / `unlock()`.

#### `BLE` Overview (`wiring/inc/spark_wiring_ble.h`)

Global singleton `BLE` (`BleLocalDevice::getInstance()`):
- Role support: simultaneous Peripheral and Central (nRF52840 / RTL872x).
- Advertising: `setAdvertisingParameters(...)`, `setAdvertisingData(...)`, `setScanResponseData(...)`, `advertise(...)`, `advertise(iBeacon)`, `stopAdvertising()`, `advertising()`.
- Scanning: `setScanParameters(...)`, `scan(...)`, `scanWithFilter(BleScanFilter, ...)`, `stopScanning()`, `scanning()`.
- GATT: `addCharacteristic(BleCharacteristic | desc, properties, charUuid, svcUuid, callback)` (`BleCharacteristic`, `BleService`, `BleUuid`).
- Connections & Security: `connect(BleAddress, ...)`, `disconnect(...)`, `disconnectAll()`, `connected()`, `onConnected(...)`, `onDisconnected(...)`, `peerCentral()`, `setDesiredAttMtu(...)`, `setPairingIoCaps(...)`, `startPairing(...)`, `isPaired(...)`, `onPairingEvent(...)`.
- Provisioning: `setProvisioningCompanyId(...)` + `ble_prov_mode` system events.

#### Sockets (`TCPClient`, `TCPServer`, `UDP`)

- **`TCPClient`** (`spark_wiring_tcpclient.h`, inherits `Client`/`Stream`): `connect(ip|host, port, nif)`, `write(...)`, `available()`, `read(...)`, `peek()`, `flush()`, `stop()`, `connected()`, `status()`, `remoteIP()`. Internal 128-byte RX buffer; default send timeout 30 s.
- **`TCPServer`** (`spark_wiring_tcpserver.h`, inherits `Print`): `TCPServer(port, nif)`, `begin()`, `available()` → `TCPClient`, `write(...)`, `stop()`.
- **`UDP`** (`spark_wiring_udp.h`, inherits `Stream`, `Printable`): `begin(port, nif)`, `stop()`, `setBuffer(size, buf)`, `releaseBuffer()`, `sendPacket(buf, len, ip, port)`, `receivePacket(buf, len)`, `beginPacket(ip, port)` / `write(...)` / `endPacket()`, `parsePacket()`, `remoteIP()`, `remotePort()`.

---

### 1.4 Hardware, Timing, Logging & Concurrency

#### RGB LED & Status Signaling (`spark_wiring_rgb.h`, `spark_wiring_led.h`, `services/inc/led_service.h`)

- **`RGB`**: `control(bool)`, `controlled()`, `color(r, g, b)` / `color(0xRRGGBB)`, `brightness(uint8_t, bool update=true)`, `brightness()`, `onChange(handler)`, `mirrorTo(rpin, gpin, bpin, invert, bootloader)`, `mirrorDisable(bootloader)`.
- **`particle::LEDStatus`**: priority-arbitrated status indicator (`setColor`, `setPattern`, `setSpeed`, `setPeriod`, `setPriority`, `on`/`off`/`toggle`, `setActive`, virtual `update(ticks)` for custom patterns).
  - `LEDPattern`: `LED_PATTERN_SOLID` (1), `LED_PATTERN_BLINK` (2), `LED_PATTERN_FADE` (3), `LED_PATTERN_CUSTOM` (15).
- **`particle::LEDSystemTheme`**: customize system LED signals (`setSignal`, `setColor`, `setPattern`, `setSpeed`/`setPeriod`, `apply(bool save)`, `restoreDefault()`).

#### Time (`spark_wiring_time.h`)

Global `Time` (`TimeClass`):
- Epoch & local: `now()` (UTC `time32_t`), `local()` (zone + DST adjusted), `setTime(time_t)`, `isValid()` / `operator bool()`, `timeSource()` (`DEFAULT`, `INTERNAL`, `EXTERNAL`).
- Timezone & DST: `zone(float gmtOffset)`, `zone()`, `beginDST()`, `endDST()`, `isDST()`, `setDSTOffset(float)`, `getDSTOffset()` (default 1.0 h).
- Components: `year()`, `month()`, `day()`, `weekday()`, `hour()`, `hourFormat12()`, `isAM()`, `isPM()`, `minute()`, `second()` (each optionally taking `time_t`).
- Formatting: `timeStr()` / `timeStr(t)`, `format(spec)` / `format(t, spec)`, `setFormat(spec)`, `TIME_FORMAT_DEFAULT`, `TIME_FORMAT_ISO8601_FULL`.

#### EEPROM (`spark_wiring_eeprom.h`)

Global `EEPROM` (`EEPROMClass`):
- Byte access: `read(idx)`, `write(idx, val)`, `update(idx, val)`, `operator[](idx)`.
- Typed POD access: `get<T>(idx, T&)`, `put<T>(idx, const T&)` (`String` disallowed via `static_assert`).
- Management: `length()`, `clear()`, `hasPendingErase()`, `performPendingErase()`, `begin()`/`end()`.

#### Logging (`spark_wiring_logging.h`, `services/inc/logging.h`)

- **Levels (`LogLevel`):** `LOG_LEVEL_ALL` / `LOG_LEVEL_TRACE` (1), `LOG_LEVEL_INFO` (30), `LOG_LEVEL_WARN` (40), `LOG_LEVEL_ERROR` (50), `LOG_LEVEL_PANIC` (60), `LOG_LEVEL_NONE` (70).
- **Handlers:** `LogHandler`, `StreamLogHandler` (`SerialLogHandler` writes to USB `Serial`), `JSONStreamLogHandler`, `LogManager`.
- **Loggers:** Global `Log` + named `Logger log("app.sensor")` with `.trace()`, `.info()`, `.warn()`, `.error()`, `.print()`, `.dump()`, `.code()`, `.details()`, plus category filters (`LogCategoryFilters`).

#### Software Timers & RTOS Concurrency (`spark_wiring_timer.h`, `spark_wiring_thread.h`)

- **`Timer`**: `Timer(period_ms, callback, one_shot = false)` backed by FreeRTOS timer daemon; `start()`, `stop()`, `reset()`, `changePeriod(ms)`, `isValid()`, `isActive()`, `dispose()`, plus `*FromISR()` variants.
- **`Thread`**: `Thread(name, fn, priority = OS_THREAD_PRIORITY_DEFAULT, stack_size = OS_THREAD_STACK_SIZE_DEFAULT)`, `join()`, `cancel()`, `dispose()`, `isValid()`, `isCurrent()`, `isRunning()`.
- **Synchronization:** `Mutex`, `RecursiveMutex` (`lock`, `trylock`/`try_lock`, `unlock`), `SingleThreadedSection`, macros `SINGLE_THREADED_SECTION()`, `SINGLE_THREADED_BLOCK()`, `WITH_LOCK(lock)`, `TRY_LOCK(lock)`, and HAL `os_queue_*` (`os_queue_create`, `os_queue_put`, `os_queue_take`, `os_queue_destroy`).

#### Serial, Buses & GPIO

- **Serial:** `Serial` (USB CDC `USBSerial`), `Serial1` (primary hardware `USARTSerial`), platform-dependent `Serial2`/`Serial3`/`Serial4`/`Serial5`.
- **I2C (`Wire`, `Wire1`):** `begin()`, `setSpeed()`, `beginTransmission()`, `write()`, `endTransmission()`, `requestFrom()`, `read()`, `lock()`/`unlock()`, `reset()`.
- **SPI (`SPI`, `SPI1`):** `begin()`, `beginTransaction(SPISettings)`, `transfer()`, `endTransaction()`, `setClockSpeed()`, `setBitOrder()`, `setDataMode()`.
- **GPIO & Interrupts:** `pinMode(pin, mode)`, `digitalWrite(pin, val)`, `digitalRead(pin)`, `analogRead(pin)`, `analogWrite(pin, val, freq)`, `attachInterrupt(pin, handler, mode)` (`CHANGE`, `RISING`, `FALLING`), `detachInterrupt(pin)`, `noInterrupts()`, `interrupts()`.

#### Watchdogs (`spark_wiring_watchdog.h`)

- **`ApplicationWatchdog`** (software thread): `ApplicationWatchdog(timeout_ms, callback, stack_size = 512)`, `ApplicationWatchdog::checkin()` (also called automatically by `Particle.process()` and between `loop()` iterations).
- **Hardware `Watchdog` / `ExternalWatchdog`** (`particle::WatchdogClass`): `init(WatchdogConfiguration().timeout(ms).capabilities(caps))`, `start()`, `started()`, `stop()`, `refresh()`, `getInfo(WatchdogInfo&)`, `onExpired(cb)`.
  - `WatchdogCap`: `RESET`, `NOTIFY`, `NOTIFY_ONLY`, `RECONFIGURABLE`, `STOPPABLE`, `SLEEP_RUNNING`, `DEBUG_RUNNING`.

#### Asset OTA (`spark_wiring_asset.h`, `spark_wiring_system.h`)

- Bundled read-only application assets delivered via OTA (e.g. coprocessor firmware, ML models, certs).
- `System.assetsAvailable()` → `Vector<ApplicationAsset>`, `System.assetsRequired()`, `System.assetsHandled(bool = true)`, `System.onAssetOta(cb)` (runs early on boot before `setup()` when assets change).
- `ApplicationAsset` (inherits `Stream`): `name()`, `hash()` (`AssetHash`), `size()`, `storageSize()`, `isValid()`, `isReadable()`, `read(buf, size)`, `peek(buf, size)`, `skip(size)`, `seek(pos)`, `reset()`.

---

## 2. Cloud Events, Device Vitals & Telemetry Structures

### 2.1 System / `spark/*` Events

In Particle's architecture, `spark/*` events come from **two sources**:
1. **Device-emitted** via CoAP `POST /E/<event_name>` directly from `system/src/system_cloud_internal.cpp`.
2. **Cloud-synthesized** by the Particle Cloud Device Service when CoAP session/OTA/describe state transitions occur, then published into the account's SSE event stream under `spark/*`.

> **Atom renames these events.** Atom publishes its own system events under `atom/` (for example `atom/status` in place of `spark/status`) and never publishes `spark/*`. Code ported from Particle must change the event names it subscribes to. [protocol.md](protocol.md#events) lists each Atom event next to the Particle event it replaces.

| Event Name | Origin | Trigger | Payload Format / Values |
| --- | --- | --- | --- |
| `spark/status` | Cloud-synthesized | DTLS/CoAP handshake completes or session disconnects/times out | `"online"` or `"offline"` |
| `spark/status/safe-mode` | Cloud-synthesized | Device connects in Safe Mode (triggered by `spark/device/safemode` or missing dependency) | `""` (empty) or JSON safe-mode metadata |
| `spark/device/safemode` | **Device-emitted** (`system_cloud_internal.cpp:714`) | Connected while `system_mode() == SAFE_MODE` | `""` (empty string) |
| `spark/device/diagnostics/update` | Cloud-synthesized from **device `DESCRIBE_METRICS`** (`POST /d?4`) | Handshake, `Particle.publishVitals()`, periodic vitals timer, or post-panic boot | Expanded JSON object (see Section 2.3) |
| `spark/device/last_reset` | **Device-emitted** (`system_cloud_internal.cpp:731`) | First cloud connect when `SYSTEM_FLAG_PUBLISH_RESET_INFO` is set | `resetReasonString` (e.g. `"pin_reset"`, `"watchdog"`, `"update"`, `"user"`, `"power_brownout"`, `"safe_mode"`, `"dfu_mode"`, `"config_update"`), or `"panic, <panicCode>"` (e.g. `"panic, hard_fault"`, `"panic, out_of_heap"`) |
| `spark/device/app-hash` | Cloud-synthesized | Parsed from `MODULE_FUNCTION_USER_PART` SHA-256 in `DESCRIBE_SYSTEM` | 64-char hex SHA-256 of user binary |
| `spark/device/ip` | Cloud-synthesized / requestable | On connect or when device publishes `spark/device/ip` | Public IPv4/IPv6 address string |
| `spark/device/name` | Cloud-synthesized / requestable | When device publishes `spark/device/name` (Cloud replies with device name) | Device name string |
| `spark/flash/status` | Cloud-synthesized | CoAP OTA update lifecycle (`u`/`c` or v3 `S`/`C`/`F`) | `"started"`, `"success"`, `"failed"` (and progress/error details) |
| `spark/cc3000-patch-version` | Legacy device/cloud | Spark Core (Gen 1) Wi-Fi patch version | Version string (obsolete on Gen 2/3/4) |
| `spark/hardware/max_binary` | Legacy / Hello capability | Legacy event (replaced by `max_binary_size` field in CoAP `HELLO`) | Integer bytes |
| `spark/hardware/ota_chunk_size` | Legacy / Hello capability | Legacy event (replaced by `ota_chunk_size` field in CoAP `HELLO`) | Integer bytes (typically 512) |
| `spark/device/claim/code` | **Device-emitted** (`system_cloud_internal.cpp:1251`) | Device has a pending claim code in DCT on connect | Claim code string (63 chars) |
| `spark/device/ident/0` | Cloud-synthesized | Device identity / ICCID / serial query | Identity string |
| `spark/device/key/error` | **Device-emitted** (`system_cloud_internal.cpp:1287`) | Corrupted server key/address detected and restored from factory defaults | Error description string |
| `spark/device/reset` | Cloud-to-device subscription | Cloud requests remote reset (device subscribes in `system_cloud_internal.cpp:98`) | `"safe mode"` or empty/normal |
| `spark/device/key/restore` | Cloud-to-device subscription | Cloud requests key restore (`system_cloud_internal.cpp:99`) | Empty |
| `spark/sub` / `spark/unsub` | Cloud-synthesized | Device sends CoAP `GET /e/<prefix>` subscription registration | Subscription prefix |
| `spark/describe` | Cloud-synthesized | Device responds to `GET /d` or initiates `POST /d` | System + Application describe JSON |

---

### 2.2 Device Describe Payloads (`DESCRIBE_SYSTEM` & `DESCRIBE_APPLICATION`)

Defined in `communication/src/description.cpp`, `system/src/system_info.cpp`, and `system/src/system_info_encoding.cpp`.

CoAP resource `/d` with 1-byte `Uri-Query` bitmask (`DescriptionType` in `protocol_defs.h`):
- `DESCRIBE_SYSTEM = 1 << 0` (`1`) — Firmware modules, platform ID, IMEI/ICCID, modem FW, assets, protected state, env var hash.
- `DESCRIBE_APPLICATION = 1 << 1` (`2`) — Registered cloud functions and cloud variables.
- `DESCRIBE_METRICS = 1 << 2` (`4`) — Device Vitals diagnostics snapshot.
- `DESCRIBE_DEFAULT = DESCRIBE_SYSTEM | DESCRIBE_APPLICATION` (`3`).

Supports RFC 7959 Block1/Block2 blockwise transfer (block size `512` or `1024` bytes).

#### `DESCRIBE_APPLICATION` Wire Format (JSON)

Produced by `system_app_info()` (`system/src/system_info.cpp:446`):
```json
{
  "f": ["led", "setMode"],
  "v": {
    "temp": 9,
    "count": 2,
    "status": 4,
    "ready": 1
  }
}
```
- `"f"`: array of registered function names (max 64 chars each).
- `"v"`: map of variable name → `Spark_Data_TypeDef` integer (`1` = `BOOLEAN`, `2` = `INT`, `4` = `STRING`, `9` = `DOUBLE`).

#### `DESCRIBE_SYSTEM` Wire Format

1. **Protobuf (Gen 3 / 4, `HAL_PLATFORM_PROTOBUF`, `Content-Format: 42` `application/octet-stream`):**
   Encodes `particle.cloud.SystemDescribe` (`system_module_info_pb()` in `system_info.cpp:473`):
   - `firmware_modules[]` (`FirmwareModule`): `type` (`BOOTLOADER`, `MONO_FIRMWARE`, `SYSTEM_PART`, `USER_PART`, `SETTINGS`, `NCP_FIRMWARE`, `RADIO_STACK`, `ASSET`, `RESOURCE`), `index`, `version`, `store` (`MAIN`, `FACTORY`, `BACKUP`, `SCRATCHPAD`), `max_size`, `size`, `checked_flags`, `passed_flags`, `hash` (SHA-256 for user part), `security.mode` (`PROTECTED`), `dependencies[]`, `asset_dependencies[]`.
   - `protected_state` (`bool`).
   - `imei`, `iccid`, `modem_firmware_version` (`string`).
   - `assets[]` (`FirmwareModuleAsset`: `name`, `hash`, `size`, `storage_size`).
   - `env_vars_hash` (`bytes`).

2. **Legacy JSON (`system_info_to_json()` in `system_info.cpp:367`):**
   ```json
   {
     "p": 13,
     "m": [
       {"s": 16384, "l": "m", "vc": 30, "vv": 30, "f": "b", "n": "0", "v": 1001, "d": []},
       {"s": 131072, "l": "m", "vc": 30, "vv": 30, "u": "<sha256>", "f": "u", "n": "1", "v": 6, "d": [{"f": "s", "n": "1", "v": 6200}]}
     ]
   }
   ```

---

### 2.3 Device Vitals / Diagnostics Schema (`DESCRIBE_METRICS` / `spark/device/diagnostics/update`)

#### Wire Encoding (`communication/src/description.cpp:462`)
When publishing vitals (`POST /d?4` or responding to `GET /d?4`), Device OS prefixes the payload with:
- Byte 0: `0x00` (indicates binary encoding)
- Bytes 1–2: `0x04, 0x00` (`uint16_t` LE `DescriptionType::DESCRIBE_METRICS`)
- Remaining bytes: `BinaryDiagnosticsFormatter` stream of `(diag_id, value)` pairs.

#### Complete Diagnostic Source Table (`services/inc/diagnostics.h`)

| `diag_id` | Enum Constant | Internal Name (`DIAG_NAME_*`) | Cloud JSON Path (`spark/device/diagnostics/update`) | Type / Unit |
| --- | --- | --- | --- | --- |
| `1` | `DIAG_ID_SYSTEM_LAST_RESET_REASON` | `sys:reset` | `device.system.reset_reason` | `int` (`System_Reset_Reason`) |
| `2` | `DIAG_ID_SYSTEM_FREE_MEMORY` | `mem:free` | `device.system.memory.free` | `uint32` bytes (legacy) |
| `3` | `DIAG_ID_SYSTEM_BATTERY_CHARGE` | `batt:soc` | `device.power.battery.charge` | UQ8.8 fixed-point `%` |
| `4` | `DIAG_ID_SYSTEM_SYSTEM_LOOPS` | `sys:loop` | `device.system.loops.system` | `uint32` count |
| `5` | `DIAG_ID_SYSTEM_APPLICATION_LOOPS` | `app:loop` | `device.system.loops.application` | `uint32` count |
| `6` | `DIAG_ID_SYSTEM_UPTIME` | `sys:uptime` | `device.system.uptime` | `uint32` seconds |
| `7` | `DIAG_ID_SYSTEM_BATTERY_STATE` | `batt:state` | `device.power.battery.state` | `int` (`battery_state_t`: 0=unknown, 1=not_charging, 2=charging, 3=charged, 4=discharging, 5=fault, 6=disconnected) |
| `8` | `DIAG_ID_NETWORK_CONNECTION_STATUS` | `net:stat` | `device.network.connection.status` | `int` |
| `9` | `DIAG_ID_NETWORK_CONNECTION_ERROR_CODE` | `net:err` | `device.network.connection.error` | `int` (`system_error_t`) |
| `10` | `DIAG_ID_CLOUD_CONNECTION_STATUS` | `cloud:stat` | `device.cloud.connection.status` | `int` |
| `12` | `DIAG_ID_NETWORK_DISCONNECTS` | `net:dconn` | `device.network.connection.disconnects` | `uint32` count |
| `13` | `DIAG_ID_CLOUD_CONNECTION_ERROR_CODE` | `cloud:err` | `device.cloud.connection.error` | `int` |
| `14` | `DIAG_ID_CLOUD_DISCONNECTS` | `cloud:dconn` | `device.cloud.connection.disconnects` | `uint32` count |
| `15` | `DIAG_ID_NETWORK_IPV4_ADDRESS` | `net:ip:addr` | `device.network.ip.address` | `uint32` IPv4 |
| `16` | `DIAG_ID_NETWORK_IPV4_GATEWAY` | `net:ip:gw` | `device.network.ip.gateway` | `uint32` IPv4 |
| `17` | `DIAG_ID_NETWORK_FLAGS` | `net:flags` | `device.network.flags` | `uint32` bitmask |
| `18` | `DIAG_ID_NETWORK_COUNTRY_CODE` | `net:cntry` | `device.network.country` | `uint32` |
| `19` | `DIAG_ID_NETWORK_RSSI` | `net:rssi` | `device.network.signal.rssi` | `int32` dBm (legacy) |
| `20` | `DIAG_ID_CLOUD_RATE_LIMITED_EVENTS` | `pub:limit` | `device.cloud.publishes.rate_limited` | `uint32` count |
| `21` | `DIAG_ID_CLOUD_RETRANSMITTED_MESSAGES` | `coap:retransmit` | `device.cloud.coap.retransmit` | `uint32` count |
| `22` | `DIAG_ID_CLOUD_UNACKNOWLEDGED_MESSAGES` | `coap:unack` | `device.cloud.coap.unack` | `uint32` count |
| `23` | `DIAG_ID_CLOUD_TRANSMITTED_MESSAGES` | `coap:transmit` | `device.cloud.coap.transmit` | `uint32` count |
| `24` | `DIAG_ID_SYSTEM_POWER_SOURCE` | `pwr:src` | `device.power.source` | `int` (`power_source_t`: 0=unknown, 1=vin, 2=usb_host, 3=usb_adapter, 4=usb_otg, 5=battery) |
| `25` | `DIAG_ID_SYSTEM_TOTAL_RAM` | `sys:tram` | `device.system.memory.total` | `uint32` bytes |
| `26` | `DIAG_ID_SYSTEM_USED_RAM` | `sys:uram` | `device.system.memory.used` | `uint32` bytes |
| `27` | `DIAG_ID_NETWORK_CONNECTION_ATTEMPTS` | `net:connatt` | `device.network.connection.attempts` | `uint32` count |
| `28` | `DIAG_ID_NETWORK_DISCONNECTION_REASON` | `net:dconnrsn` | `device.network.connection.disconnect_reason` | `int` (`network_disconnect_reason`) |
| `29` | `DIAG_ID_CLOUD_CONNECTION_ATTEMPTS` | `cloud:connatt` | `device.cloud.connection.attempts` | `uint32` count |
| `30` | `DIAG_ID_CLOUD_DISCONNECTION_REASON` | `cloud:dconnrsn` | `device.cloud.connection.disconnect_reason` | `int` (`cloud_disconnect_reason`) |
| `31` | `DIAG_ID_CLOUD_COAP_ROUND_TRIP` | `coap:roundtrip` | `device.cloud.coap.round_trip` | `uint32` ms |
| `33` | `DIAG_ID_NETWORK_SIGNAL_STRENGTH` | `net:sigstr` | `device.network.signal.strength` | UQ16.16 `%` (0–100) |
| `34` | `DIAG_ID_NETWORK_SIGNAL_QUALITY` | `net:sigqual` | `device.network.signal.quality` | UQ16.16 `%` (0–100) |
| `35` | `DIAG_ID_NETWORK_SIGNAL_QUALITY_VALUE` | `net:sigqualv` | `device.network.signal.qualityv` | Q16.16 raw (e.g. RSRQ/SNR dB) |
| `36` | `DIAG_ID_NETWORK_ACCESS_TECNHOLOGY` | `net:at` | `device.network.signal.at` | `int` (`hal_net_access_tech_t`: Wi-Fi, LTE, Cat-M1, etc.) |
| `37` | `DIAG_ID_NETWORK_SIGNAL_STRENGTH_VALUE` | `net:sigstrv` | `device.network.signal.strengthv` | Q16.16 raw (e.g. RSSI/RSRP dBm) |
| `40` | `DIAG_ID_NETWORK_CELLULAR_CELL_GLOBAL_IDENTITY_MOBILE_COUNTRY_CODE` | `net:cell:cgi:mcc` | `device.network.cellular.cell_global_identity.mobile_country_code` | `uint16` MCC |
| `41` | `DIAG_ID_NETWORK_CELLULAR_CELL_GLOBAL_IDENTITY_MOBILE_NETWORK_CODE` | `net:cell:cgi:mnc` | `device.network.cellular.cell_global_identity.mobile_network_code` | `uint16` MNC |
| `42` | `DIAG_ID_NETWORK_CELLULAR_CELL_GLOBAL_IDENTITY_LOCATION_AREA_CODE` | `net:cell:cgi:lac` | `device.network.cellular.cell_global_identity.location_area_code` | `uint16` LAC/TAC |
| `43` | `DIAG_ID_NETWORK_CELLULAR_CELL_GLOBAL_IDENTITY_CELL_ID` | `net:cell:cgi:ci` | `device.network.cellular.cell_global_identity.cell_id` | `uint32` Cell ID |
| `44` | `DIAG_ID_CLOUD_CONNECTION_INTERFACE` | `cloud:connif` | `device.cloud.connection.interface` | `int` (`network_interface_index`) |
| `45`–`49` | `DIAG_ID_ALT_NETWORK_SIGNAL_*` / `ACCESS_TECNHOLOGY` | `net:alt:*` | `device.network.alt.signal.*` | Alternate/secondary interface signal metrics |
| `60` | `DIAG_ID_SYSTEM_PROTECTED_STATE` | `sys:protected` | `device.system.protected` | `int` (0/1) |
| `61` | `DIAG_ID_SYSTEM_VERSION` | `sys:version` | `device.system.version` | `uint32` version number |
| `62` | `DIAG_ID_SYSTEM_SYSTEM_PART_HASH` | `sys:sysphash` | `device.system.system_part_hash` | bytes/hash |
| `63` | `DIAG_ID_SYSTEM_USER_PART_HASH` | `sys:userphash` | `device.system.user_part_hash` | bytes/hash |
| `64` | `DIAG_ID_SYSTEM_PANIC_CODE` | `sys:panic:code` | `device.system.panic.code` | `uint32` `ePanicCode` |
| `65` | `DIAG_ID_SYSTEM_PANIC_PC` | `sys:panic:pc` | `device.system.panic.pc` | `uint32` Program Counter |
| `66` | `DIAG_ID_SYSTEM_PANIC_LR` | `sys:panic:lr` | `device.system.panic.lr` | `uint32` Link Register |
| `67` | `DIAG_ID_SYSTEM_PANIC_ASSERTION_STRING` | `sys:panic:assert` | `device.system.panic.assert` | string |
| `32768+` | `DIAG_ID_USER` | user-defined | custom | Application-registered diagnostic sources |

#### Cloud-Expanded `spark/device/diagnostics/update` JSON Example

```json
{
  "device": {
    "network": {
      "signal": { "at": "Wi-Fi", "strength": 78.5, "strengthv": -62.0, "quality": 85.0, "qualityv": 28.0 },
      "connection": { "status": "connected", "error": 0, "disconnects": 1, "attempts": 2, "disconnect_reason": "none" }
    },
    "cloud": {
      "connection": { "status": "connected", "error": 0, "attempts": 1, "disconnects": 0, "interface": 4 },
      "coap": { "transmit": 42, "retransmit": 0, "unack": 0, "round_trip": 115 },
      "publishes": { "rate_limited": 0 }
    },
    "power": {
      "source": "usb_host",
      "battery": { "charge": 98.5, "state": "charged" }
    },
    "system": {
      "uptime": 3642,
      "memory": { "total": 131072, "used": 44032 }
    }
  },
  "service": {
    "device": { "status": "ok" },
    "cloud": { "uptime": 3630, "publish": { "sent": 12 } }
  }
}
```

---

### 2.4 User / Application Events & `CloudEvent` (Device OS 6.x+)

#### Cloud SSE / Webhook Envelope

Every published event delivered by the Particle Cloud SSE stream (`GET /v1/devices/events`) has the envelope:
```json
{
  "name": "sensor/reading",
  "data": "{\"temp\":22.4,\"ok\":true}",
  "ttl": 60,
  "published_at": "2026-12-07T21:40:00.000Z",
  "coreid": "e00fce681234567890abcdef"
}
```
(Extended / binary events also carry `content_type` metadata when not `text/plain`.)

#### `particle::CloudEvent` & `particle::Variant` (`spark_wiring_cloud_event.h`, `spark_wiring_variant.h`)

- **Size limit:** Up to `CloudEvent::MAX_SIZE = 16384` bytes (`COAP_MAX_PAYLOAD_SIZE`), transported over CoAP v2 blockwise transfer (`communication/src/v2/coap_channel.cpp`).
- **RAM management:** `maxDataInRam(size_t)` defaults to `1024` bytes; larger payloads automatically spill to a temporary file in LittleFS flash (`loadData(path)` / `saveData(path)`).
- **Stream interface:** Inherits `Stream` (`read`, `write`, `peek`, `available`, `seek`, `pos`, `setSize`, `size`).
- **Lifecycle states (`CloudEvent::Status`):** `NEW` → `SENDING` → `SENT` | `FAILED` (recoverable, retryable) | `INVALID` (irrecoverable), observable via `onStatusChange(cb)` and `cancel()`.
- **Backpressure:** `CloudEvent::canPublish(size)` checks in-flight byte budget before queuing.
- **Structured data (`EventData` = `Variant`):**
  - `Variant::Type`: `NULL_`, `BOOL`, `INT`, `UINT`, `INT64`, `UINT64`, `DOUBLE`, `STRING`, `BUFFER`, `ARRAY` (`VariantArray`), `MAP` (`VariantMap`).
  - Serialized on the wire as `ContentType::STRUCTURED` (`65001` = `application/vnd.particle.json+cbor`), which the Cloud automatically expands to JSON for webhooks/integrations and re-encodes to CBOR for subscribers using `SubscribeOptions().structured(true)`.

---

## 3. Wire Protocol Summary & `atom` Parity Mapping

### 3.1 CoAP / DTLS Framing & URI Dispatch Table

Particle Device OS uses **CoAP (RFC 7252 + RFC 7959 Blockwise + RFC 7967 No-Response + RFC 9175 Request-Tag)** over **DTLS 1.2 (UDP)** on Gen 2/3/4 devices (with legacy LightSSL/TCP on Spark Core).

Dispatch table directly from `communication/src/messages.cpp` & `communication/src/publisher.cpp`:

| CoAP Method | URI Path | Direction | Message Type (`CoAPMessageType`) | Purpose |
| --- | --- | --- | --- | --- |
| `POST` | `h` | Device → Cloud | `HELLO` | Handshake metadata: platform ID, system version, product ID/version, device ID, max message size, max binary size, OTA chunk size. |
| `GET` / `POST` | `d` | Bidirectional | `DESCRIBE` | Query (`?1` system, `?2` app, `?3` both, `?4` metrics/vitals); supports Block1/Block2. |
| `GET` | `v` | Cloud → Device | `VARIABLE_REQUEST` | Read a registered `Particle.variable` (`Uri-Path: v/<name>`). |
| `POST` | `f` | Cloud → Device | `FUNCTION_CALL` | Invoke a registered `Particle.function` (`Uri-Path: f/<name>`, `Uri-Query: <arg>`); returns 32-bit `int` in `CHANGED` response. |
| `POST` | `E` / `e` | Bidirectional | `EVENT` | Publish event (`Uri-Path: E/<name>`, optional `Content-Format`, `Max-Age` TTL, payload). `E` = private, `e` = public. |
| `GET` | `e` | Device → Cloud | Subscription | Register event subscription (`Uri-Path: e/<prefix>`, optional flags). |
| `POST` | `u` / `c` | Cloud → Device | `UPDATE_BEGIN` / `CHUNK` | Legacy OTA update begin & chunk transfer (`PUT u` = `UPDATE_DONE`). |
| `POST` | `S` / `C` / `F` | Cloud → Device | `UPDATE_START_V3` / `UPDATE_CHUNK_V3` / `UPDATE_FINISH_V3` | V3 resumable/compressed/combined OTA (supports assets & system+user bundles). |
| `PUT` | `s` | Cloud → Device | `SIGNAL_START` / `SIGNAL_STOP` | "Shout rainbows" RGB LED identification signal (VIBGYOR cycle). |
| `GET` | `t` | Device → Cloud | `TIME` | Cloud UTC timestamp synchronization (`CONTENT` response with 32-bit epoch). |
| `PUT` | `k` | Cloud → Device | `KEY_CHANGE` | Rotate/update keys. |
| `POST` | `M` | Cloud → Device | `SERVER_MOVED` | Redirect device to a new cloud server address/public key. |
| `EMPTY` (`CON`) | — | Bidirectional | `PING` / `EMPTY_ACK` | Keepalive heartbeat & CoAP acknowledgement. |
| `POST` | `g` | Device → Cloud | `GOODBYE` | Graceful disconnect carrying `cloud_disconnect_reason`, `System_Reset_Reason`, `sleepDuration`, `network_disconnect_reason`. |

---

### 3.2 Particle Device OS → `atom` Mapping & Parity Gaps

`atom` replaces DTLS+CoAP with a single persistent **JSON-over-WebSocket** (`/api/v1/ws`, `handlers/ws/ws.go`) plus REST + SSE endpoints (`/api/v1/*`, `routes/api.go`) and a C++ Firmware SDK (`firmware/sdk/`).

Frame-level details are in [protocol.md](protocol.md). Device-side names are in `firmware/sdk/README.md`; with `#include <DeviceOS.h>`, `Particle.*` and `System.*` map onto the sketch's `DeviceOS device;`.

| Particle Device OS concept | Atom equivalent | Status |
| --- | --- | --- |
| **Transport & auth** (DTLS 1.2 + device keypair) | `GET /api/v1/ws` (`wss://` in production) + device-scoped bearer token | Implemented; boards with no token show a claim code (`POST /claims`) |
| **`HELLO` + `DESCRIBE`** | `device.hello` with `functions`, `variables`, `variable_types`, `info`/`system` (merged into the device's info), `reset_reason`, `safe_mode`; `device.info` updates and `POST /devices/{id}/info` asks for a fresh report; shown as Device info in the console | Implemented |
| **Presence (`spark/status`)** | `presence` frames plus the `atom/status` event (`online`/`offline`), renamed from `spark/status`; see [protocol.md](protocol.md#events) | Implemented |
| **Keepalive (`Particle.keepAlive`)** | `connected.keepalive_s`, `ping`/`pong`, `keepalive` frame; the server pings a socket quiet for 30 s and drops a device that does not answer | Implemented |
| **Cloud variables** | Pushed with `variable.set`, read live with `variable.get`/`variable.value` (`GET /devices/{id}/variables/{key}`), types reported in hello, 64-byte names, 1 KB values | Implemented |
| **Cloud functions** | `function.call`/`function.result`, 64-byte names, 1 KB arguments, integer return | Implemented |
| **Publish** | `publish` with `ttl`, `content_type` (base64 for binary), `ack_id`→`publish.ack` (`WITH_ACK`), 16 KB data, 4-burst/1 per second limit | Implemented |
| **Subscribe** | `subscribe`/`unsubscribe`, content-type-aware handlers in the SDK | Implemented (no subscription cap) |
| **OTA + `spark/flash/status`** | `ota.update`/`ota.status`, `atom/flash/status`; `disableUpdates()` defers with `deferred`, `force` overrides; ESP32 stages updates (`staged`) until an `UpdatePolicy` (`immediate`, `whenIdle`, `onAcknowledge`, `window`) or `ota.apply` installs them, and falls back to the previous image (`failed`, `rolled back: …`) when the new one never reaches the server | Implemented (no asset OTA) |
| **Device vitals** | `device.vitals`, `publishVitals()`, stored history (`GET /devices/{id}/vitals`), `atom/device/diagnostics/update`, Vitals panel; live memory, signal and uptime also come from the `sys` telemetry channel | Implemented |
| **Time sync** | `time.sync`/`time`, plus `server_time_ms` on connect | Implemented |
| **Goodbye** | `device.goodbye` (`reason`, `sleep_seconds`); the console shows "Asleep until" | Implemented |
| **Signal** | `PUT /devices/{id}/signal` → `device.signal` | Implemented |
| **Reset / safe mode** | `POST /devices/{id}/commands` (`reset`, `safe_mode`, `factory_reset`, `setup`, `vitals`); safe mode keeps the sketch from running while OTA works; `disableReset()` defers | Implemented |
| **Extended events / `Variant`** | 16 KB events with content types; structured data travels as `application/json` instead of CBOR | Partial |
| **Ledger** | Device, fleet and team ledgers, both directions, `ledger.sync`/`ledger.get`/`ledger.set`, REST and console page | Implemented |
| **System events & sleep** | `device.on(...)` system events; `sleep(SystemSleepConfiguration)` with ESP32 light/deep sleep (ESP8266: hibernate only) | Implemented |
| **Not covered** | Environment variables, asset OTA, BLE/cellular APIs, Particle's hardware wiring (Arduino-ESP32 provides its own GPIO, EEPROM, timers, sockets) | Gap |
