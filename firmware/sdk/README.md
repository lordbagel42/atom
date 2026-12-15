# Atom C++ Firmware SDK

A Particle-inspired C++ firmware SDK for **PlatformIO**, **ESP32**, and **Arduino** that connects microcontrollers to the **Atom** cloud over a single persistent WebSocket (`/api/v1/ws`).

## Features

- **Single umbrella header**: `#include <Atom.h>`
- **Components**: `Light`, `Switch`, `Fan`, `Sensor<T>`, `Button`, `Thermostat` and `Cover`, each with standard cloud variables and a remote function, bound to pins with `bind()` and to other devices' events with `follow()`.
- **Reactive state**: `State<T>` holds a typed value, runs listeners and bound outputs when it changes, and syncs, publishes and saves itself from `device.loop()` without blocking.
- **Typed events and functions**: read payload fields with `event["state"].as<bool>()`, subscribe to one converted field, and register functions whose argument arrives as a `bool`, `int`, `float` or `String`. Malformed values are refused instead of read as `false` or `0`.
- **Cloud Variables**: Bind `int*`, `float*`, `double*`, `bool*`, `String*`, or C++ lambdas via `device.variable(...)`, or push ad-hoc updates with `device.setVariable(...)`. Automatically synced on `device.hello` and periodic intervals.
- **Remote Functions**: Register `device.function("rgb", [](const String& arg) -> int { ... })` — declared in `device.hello` and invoked remotely in real time.
- **Global Event Bus**: `device.publish(name, data)` and `device.subscribe(prefix, cb)` with automatic resubscription after reconnects.
- **NVS Credential Persistence**: Stores `wifi_ssid`, `wifi_pass`, `server_url`, `device_token`, `fleet`, and `device_name` in ESP32 `Preferences` (with clean `#ifdef ESP32` fallback for other Arduino targets).
- **Wi-Fi Captive Setup Portal**: Launches `Atom-Setup-XXXX` at `http://192.168.4.1` with Wi-Fi network scanning and credential form.
- **OTA updates**: ESP32 and the Particle Argon and Xenon download updates in the background and installs them when the update policy allows (at once, when idle, on acknowledgement, or in a time window), then falls back to the previous firmware if the new one does not reach Atom. See [OTA updates](#ota-updates).
- **Status LED**: Particle's status LED on a NeoPixel or a single-color LED you choose at `device.begin()`, with Particle's `RGB`, `LEDStatus` and `LEDSystemTheme` APIs.
- **Built-in Serial CLI (115200 baud)**: `help`, `status`, `wifi scan`, `wifi set <ssid> <pass>`, `cloud set <url> [token]`, `portal`, `publish <name> <data>`, `reset`, `reboot`.

## Installation

### PlatformIO

```ini
lib_deps =
  file://../../sdk
```

### Arduino IDE

Copy or symlink `firmware/sdk/` into your Arduino `libraries/Atom/` folder and install `ArduinoJson` (^7), `WebSockets` (by Markus Sattler, ^2.6.1) and `Adafruit NeoPixel` (^1.12) from the Library Manager.

## Quick Start

An ESP8266 whose built-in LED mirrors a light switch elsewhere in the fleet, and that the console can switch, dim and query:

```cpp
#include <Atom.h>

Atom device("desk-lamp");
StatusMonoLed statusLed(LED_BUILTIN, Polarity::ActiveLow);
LEDStatus lamp(Color::White, Pattern::Solid, Priority::Important);
Light light("light");

void setup() {
  lamp.whenConnected();                         // offline, the LED shows the connection instead
  light.bind(lamp).follow("switch/state");      // {"state":"on"} from the switch turns it on
  device.add(light);                            // variables light, light.brightness, light.color
  device.begin(statusLed);                      // function light: on, off, toggle, 40%, red
}

void loop() {
  device.loop();
}
```

The firmware version and server URL come from the build flags `-DFIRMWARE_VERSION=\"1.2.0\"` and `-DATOM_SERVER_URL=\"https://atom.raygen.dev\"`, Serial starts at 115200 baud, and the SDK logs its own connection events, so a sketch needs none of that code. [`examples/room-controller`](../examples/room-controller) uses every component and API below.

The SDK has three layers, and a sketch can mix them:

| Layer | What it gives you |
| --- | --- |
| Components | `Light`, `LedStrip`, `Switch`, `Fan`, `Thermostat`, `Cover`, `Valve`, `ServoMotor`, `Buzzer`, and the inputs `Sensor<T>`, `BinarySensor`, `Battery`, `Counter`, `Encoder`, `Button` |
| Automation | `device.every()`, `after()`, `debounce()`, `throttle()` and `device.when(...)` triggers |
| Reactive | `State<T>`, `Choice`, `derive()`, typed events, typed functions, `bind()` and `follow()` |
| Core | `variable()`, `function()`, `publish()`, `subscribe()`, OTA, Wi-Fi, telemetry, the status LED |

## State

A `State<T>` holds one value of `bool`, any integer type, `float`, `double`, `std::string` or `String`. Assigning it stores the value and runs its listeners and bindings at once; the next `device.loop()` sends it to Atom, publishes it and saves it. An assignment never waits on the network, so it is safe in an event handler or a tight loop.

```cpp
State<int> brightness("brightness", 50);

brightness.range(0, 100)                  // clamps every value
          .writable()                     // `atom call lamp brightness 40` sets it
          .persistent()                   // saved a second after it changes, restored at boot
          .onChange([](int b) { Serial.println(b); });
device.expose(brightness);                // makes it the cloud variable "brightness"

brightness = 80;                          // listeners run now; Atom hears about it next loop()
if (brightness > 50) { /* reads like an int */ }
```

| Method | Does |
| --- | --- |
| `onChange(fn)` | Runs `fn(value)` on every change (not for the current value). |
| `bind(target)` | Calls `target.set(value)` now and on every change: an `Output`, `Relay`, `LEDStatus` or another `State`. A number bound to an `Output` is written as its level from 0 to 1, so scale it with `bind(target, transform)`, which uses `transform(value)`. |
| `follow(state)`, `follow(state, transform)` | Takes this state's value from another state, now and on every change. |
| `follow("event/prefix", "field")` | Takes the value from a field of matching events. An empty field reads the whole payload, such as `on`. A missing or malformed field is logged and ignored. |
| `publish("event", "field")` | Publishes `{"field": value}` (or the bare value) on every change while connected. A change that came from `follow()` is not published back, so following and publishing the same event does not loop. |
| `writable()` | Registers a remote function named after the key; its argument becomes the new value, and a value that does not convert is refused with an error the caller sees. |
| `persistent()` | Saves to NVS (ESP32) or LittleFS (ESP8266) and restores at `begin()`. |
| `range(min, max)` | Clamps numbers. |
| `accept(fn)` | Refuses values `fn` returns false for, such as a mode outside a list. |
| `minChange(delta)` | Sends a number only once it moves by `delta` from the last value sent. |
| `derive(fn, a, b, ...)` | Computes the value from other states with `fn(a, b, ...)`, now and whenever one of them changes. |
| `toggle()` | For `State<bool>`. |

A `Choice` is a text state limited to a list. It refuses anything else, and the console shows it as a dropdown when it is writable:

```cpp
Choice mode("mode", {"eco", "comfort", "boost"}, "comfort");
mode.writable().persistent();
if (mode.is("boost")) { ... }
mode.next();                              // cycles: a button can step through the modes
State<bool> tooHot("too-hot");
tooHot.derive([](float t, float target) { return t > target + 2; }, temperature.value, target);
```

The rule for direction: `bind()` drives something else from this state, and `follow()` sets this state from something else.

A changed state is sent at most every `stateSyncMinIntervalMs` (100 ms; `config().stateSyncInterval()`) and only when its value differs from the one Atom last got; a failed send is retried. Expose states and add components before `begin()`, so their functions are in the list the device announces when it connects. `follow("event")` needs the state exposed (or its component added) so the SDK can subscribe for it; to feed a local state from an event, use `device.subscribe("event", "field", state)`.

## Events, publishing and functions

Every event carries its payload as text. Read fields from it instead of parsing JSON:

```cpp
device.subscribe("switch/", [](const Event& event) {
  bool on;
  if (event.read("state", on)) lamp.set(on);       // only when present and on/off/true/false/1/0
  float c = event["reading.celsius"].as<float>();   // nested fields and array items by index
  String raw = event.value().toText();             // the whole payload, JSON or plain text
});

// One field, converted; bad events are logged and skipped. Adds to a prefix's callbacks.
device.subscribe<bool>("switch/state", "state", [](bool on) { relay.set(on); });
device.subscribe<float>("weather/", "temp", [](float t) { outside = t; });
device.subscribe("switch/state", "state", power);   // straight into a State

// Publish an object without building JSON by hand.
device.publish("switch/state", {{"state", "on"}, {"source", "touch"}});

// Functions whose argument arrives typed; a bad argument returns an error to the caller.
device.function<int>("blink", [](int times) { blink(times); return times; });
device.function<bool>("power", [](bool on) { relay.set(on); return on ? 1 : 0; });

// Or return your own error.
device.command("mode", [](const std::string& arg) -> AtomResult {
  if (arg != "eco" && arg != "boost") return AtomResult::fail("mode: expected eco or boost");
  mode = arg.c_str();
  return 1;
});
```

Values convert the way people write them. A `bool` takes `true`/`false`, `on`/`off`, `yes`/`no`, `high`/`low` and `1`/`0`, in any case. A number takes `42`, `"42"` and `42.0`, but not `42.5` for an integer, `12abc`, or a value out of the type's range. Text takes anything, exactly as sent: a `String` function argument of `007` stays `007`, and only a JSON string such as `"on"` loses its quotes. When a value does not convert, `read()` and `to()` return false and leave the variable alone, and `as<T>(fallback)` returns the fallback.

### Connector operations

A device can ask the cloud to run a connector operation the team saved, such as an AI prompt or a web scrape; the cloud adds the team's credential, so the device never holds it (see [docs/protocol.md](../../docs/protocol.md#connectors)). An ESP32 whose BOOT button asks `ai.generate` for a line of text:

```cpp
Button boot("boot", 0);

void setup() {
  boot.onClick([] {
    bool sent = device.invoke("ai.generate", {{"prompt", "One short tip for a greenhouse"}},
        [](const AtomConnectorResult& r) {
          if (r.ok) Serial.println(r.data.c_str());                 // r["choices.0.text"] reads a field of JSON data
          else Serial.printf("failed (%d): %s\n", r.status, r.error.c_str());
        },
        512);                                                       // max_bytes; 0 keeps the server's 1024
    if (!sent) Serial.println("offline, or 4 calls already waiting");
  });
  device.add(boot);
  device.begin(statusLed);
}
```

`invoke(operation, argsJson, callback, maxBytes)` also takes the arguments as JSON object text (`""` for none). The callback runs once with `ok`, `status` (the provider's HTTP status, 0 when the call never reached it), `data` (a JSON string's text, or other JSON as text), `truncated` (data was cut to `maxBytes`) and `error`: on `connector.result`, after 45 s with `"timeout"`, or with `"disconnected"`. `invoke` returns `false` when offline, for args that are not a JSON object, and while 4 calls are waiting, the server's limit per connection. The 4 slots are fixed in the client, so no buffer grows with use.

## Components

A component declares what a part of the device is. It brings its own cloud variables and one remote function named after it, and its states are public members, so everything in [State](#state) works on them (`lamp.brightness.persistent()`). Add each one with `device.add()`.

| Component | Variables | Function argument |
| --- | --- | --- |
| `Switch pump("pump")` | `pump` (bool) | `on`, `off`, `toggle` (empty toggles) |
| `Light lamp("lamp")` | `lamp`, `lamp.brightness` (0-100), `lamp.color` (`#rrggbb`) | any of `on`, `off`, `toggle`, `40%`, `#ff8800`, `red`, `warm`; returns the brightness while on |
| `Fan fan("fan")` | `fan`, `fan.speed` (0-100) | any of `on`, `off`, `toggle`, `40%`, `low`, `medium`, `high` |
| `Sensor<float> t("temperature", "°C")` | `temperature` (null until the first reading); the unit goes to the console with the component | none |
| `BinarySensor door("door", 14)` | `door` (bool, true while active) | none |
| `Battery battery` | `battery` (percent, null until read), `battery.voltage`, `battery.low`, `battery.charging` | none |
| `Counter rain("rain", "mm")` | `rain` (total), `rain.rate` | `reset`, or a number to set the total |
| `Encoder dial("dial", 32, 33)` | none; `bind()` it to a state, or expose `dial.position` | none |
| `Thermostat th("thermostat")` | `thermostat` (`idle`, `heating`, `cooling`, `off`), `.temperature`, `.target`, `.mode` | `heat`, `cool`, `auto`, `off`, a target such as `21.5`, or both |
| `Cover blinds("blinds")`, `Valve water("water")` | `blinds` (position 0-100, 0 closed), `blinds.motion` | `open`, `close`, `stop`, a position such as `40` |
| `ServoMotor vent("vent", 0, 90)` | `vent` (angle) | an angle, `+10`, `-10`, `min`, `max`, `center` |
| `Buzzer buzzer("buzzer", piezo)` | `buzzer` (true while sounding) | `beep`, `double`, `triple`, `long`, `chirp`, `alarm`, a count such as `3`, `off` |
| `LedStrip lights("lights", pixels)` | as a `Light`, plus `lights.effect` | as a `Light`, plus `solid`, `rainbow`, `chase`, `pulse`, `sparkle` |
| `Button b("boot", 0)` | none | none; `publish("event")` sends its gestures |

For a `Light` or `Fan`, a level above 0 also turns it on, and `0` turns it off but keeps the level for next time. A color turns a `Light` on.

```cpp
Light lamp("lamp");
lamp.bind(pwmPin);                     // an Output: off, or the brightness while on
lamp.bind(statusLedStatus);            // an LEDStatus: the color at the brightness
lamp.bind(redPin, greenPin, bluePin);  // an RGB LED, one Output per channel
lamp.follow("switch/state");           // power from {"state": ...}; field defaults to "state"
lamp.publish("lamp/state");            // {"state": true} on every change
lamp.onChange([](bool on) { ... });    // power changes; onUpdate([] { ... }) for any change

Sensor<float> soil("soil", "%");
soil.read([] { return analogRead(A0); })           // runs from device.loop()
    .every(30000)                                  // first reading at once, then every 30 s
    .calibrate(2900, 0, 1200, 100)                 // raw 2900 is 0 %, raw 1200 is 100 %
    .median(5)                                     // drop spikes: the median of the last 5
    .smooth(0.3)                                   // then an exponential moving average
    .minChange(0.5)                                // ignore jitter
    .record();                                     // also chart it on the Telemetry tab
soil = 42.0f;                                      // or report a reading yourself

BinarySensor door("shed-door", 14);                // to ground: closed contacts read low
door.kind("door")                                  // the console says Open/Closed
    .debounce(50).onActivate(fn).onDeactivate(fn).publish("shed/door");

Battery battery;                                   // "battery"; a one-cell Li-ion curve
battery.read([] { return analogReadMilliVolts(35) * 2 / 1000.0f; })
       .cells(1).lowAt(20).smooth(0.2)             // low below 20 %, clear again above 25 %
       .readCharging([] { return digitalRead(CHG_PIN) == LOW; });

Counter rain("rain", "mm");
rain.countPin(27)                                  // counts edges in an interrupt
    .perPulse(0.2794).ratePer(3600000)             // the rate is mm/h
    .persistent();                                 // the total survives reboots

Encoder dial("dial", 32, 33);
dial.bind(lamp.brightness, 5);                     // each detent is 5 % brighter or dimmer
dial.onTurn([](int detents) { ... }).stepsPerDetent(4).reverse();

ServoMotor vent("vent", 0, 90);
vent.bind(ventServo).speed(30).persistent();       // a ServoOutput; 30° a second, not a jump
vent.moveTo(45);

Buzzer buzzer("buzzer", piezo);                    // a ToneOutput, or any Output for a buzzer
buzzer.play("double");                             // or beep(), beeps(3), alarm(), silence()

LedStrip lights("lights", pixels);                 // a NeoPixelStrip, or any PixelOutput
lights.effect = "rainbow";                         // a Choice; color and brightness as a Light

Thermostat th("thermostat", 21.0f);
th.temperature.follow(roomTemperature.value);      // from a Sensor
th.heating.bind(heaterRelay);                      // heating and cooling are local State<bool>s
th.hysteresis(0.6f).persistent();                  // target and mode survive a reboot

Cover blinds("blinds");
blinds.bind(upRelay, downRelay).travelTime(18000); // estimates the position from time
blinds.onMove([](int direction) { ... });          // or drive a motor yourself: 1, -1, 0
blinds.position = encoderPercent();                // without travelTime(), report the position

Button button("button", 14);                       // to ground: active-low with the pull-up
Button touch("touch", [] { return ts.touched(); }); // anything that can be pressed
button.onClick(fn).onDoubleClick(fn).onHold(3000, fn).onPress(fn).onRelease(fn)
      .debounce(30).doubleClickMs(300).publish("button/gesture");  // {"action":"click"}
```

With `onDoubleClick()` set, a single click waits `doubleClickMs()` for a second one before firing. The release after a hold is not a click.

To write your own component, subclass `Component`, expose its states and register its function in `attach(ComponentHost&)`, do periodic work in `loop(nowMs)`, and stop anything that moves in `halt()`, which runs before an OTA download blocks `loop()`.

### Outputs

| Type | Drives |
| --- | --- |
| `DigitalOutput pin(12)`, `Relay relay(12)` | On or off. |
| `PwmOutput pin(12)`, `DimmableLed led(12)` | A level from 0 to 1 with `analogWrite`. |
| `ToneOutput piezo(19, 2700)` | A passive piezo at a frequency while on. |
| `ServoOutput servo(18, 500, 2500)` | A hobby servo: 0 to 1 is the pulse from 500 to 2500 µs. |
| `NeoPixelStrip pixels(5, 30)` | A `PixelOutput` for WS2812 strips, for `LedStrip`. |

Each takes `Polarity::ActiveLow` for hardware that is on when the pin is low, sets the pin mode on first use, and has `set(bool)`, `on()`, `off()` and `write(level)`. Subclass `Output` and implement `write(float level)` for anything else, such as a motor driver or a pixel on a strip.

### What the console shows

When the device connects it tells Atom what each component is: its type, the variables that hold its state, its function, and attributes such as a unit, a range or a list of options. Atom shows a Controls panel on the device page with a control for each one: a switch and a brightness slider with colors and effects for a light, a position slider with Open, Stop and Close for a cover or valve, a target and mode for a thermostat, patterns for a buzzer, and readings for sensors, batteries and counters. A writable `State` gets a control by its type: a switch for a `bool`, a slider for a number with a `range()`, a dropdown for a `Choice`, and a text box otherwise. The device page updates the controls live as the states change.

## Timers and triggers

Timers run from `device.loop()`, so their callbacks may touch states and components freely. A late loop runs a repeating timer once instead of catching up.

```cpp
device.every(900000, [] { device.publish("garden/report", {{"soil", soil.get()}}); });
TimerId off = device.after(300000, [] { water.close(); });
device.cancel(off);

auto save = device.debounce(2000, [] { ... });  // runs 2 s after the last save() call
auto note = device.throttle(1000, [] { ... });  // at most once a second
```

`device.when(state)` watches a state or a sensor and runs code when a condition starts or stops holding:

```cpp
device.when(temperature).above(30, 1).forAtLeast(60000).then([] { fan.on(); })
      .otherwise([] { fan.off(); });           // off again below 29: 1 degree of hysteresis
device.when(door.active).isTrue().forAtLeast(300000).then([] { buzzer.play("double"); });
device.when(battery.percent).below(10).publish("battery/critical");  // {"active":true,"value":9}
device.when(soil, "dry-soil").below(25).bind(pumpRelay);             // named: shown in Atom
```

Conditions are `above()`, `below()`, `between()`, `equals()`, `isTrue()`, `isFalse()` and `matches(fn)`. A trigger with a name is exposed as a `bool` variable of that name.

## Configuration

Name the device when you declare it, set anything else through `config()` before `begin()`, and pass the status LED to `begin()`:

```cpp
Atom device("greenhouse-1");

device.config()
    .server("https://atom.raygen.dev")    // defaults to -DATOM_SERVER_URL
    .firmwareVersion("1.2.0")             // defaults to -DFIRMWARE_VERSION, else 1.0.0
    .fleet("greenhouse")
    .setupPortal(false)                   // don't open the portal when unconfigured
    .syncInterval(1000);                  // how often variable() pointers are polled
device.begin(statusLed);
```

`config()` also has `token`, `wifi(ssid, pass)`, `serialCli`, `serialBaud` (0 leaves Serial alone), `log(stream)`, `ota`, `stateSyncInterval`, `heartbeatInterval`, `telemetry`, `telemetryFlushInterval` and `telemetrySampleInterval`. The version and server defaults come from build flags; a `#define FIRMWARE_VERSION` in the sketch does not reach the SDK, so in the Arduino IDE set it with `firmwareVersion()`. A `AtomOptions` struct still works: `device.begin(statusLed, opts)` replaces the whole configuration with it.

### Provisioning a fleet of devices

Instead of a token per device, build one firmware for a whole fleet with the fleet's provisioning key, from Team settings → API tokens → Provisioning:

```cpp
device.config()
    .server("https://atom.raygen.dev")
    .provisioningKey("dos_…");
```

A device with no stored token posts its Wi-Fi MAC address to `POST /api/v1/provisions` on first connect and stores the device token it gets back, like a Particle device coming online in a product. Unless the fleet approves new devices automatically, the device then waits in quarantine: the server refuses its socket with 403 until someone approves it on the fleet's page (or `atom fleet approve`). A failed attempt is retried every 30 seconds. A device that provisions again, after its storage was erased, gets a new token and goes back into quarantine; a denied device can't provision again.

### Claiming a board with a code

A board with a server but neither a token nor a provisioning key asks to be claimed. It prints `[Atom] Claim this board with code ABCD-EFGH at https://…/devices/new?code=ABCD-EFGH` on serial and polls `POST /api/v1/claims` every 10 seconds. Enter the code on the console's Add device page, or press Add next to the board in the page's nearby list. The board stores the token on its next poll and connects. `cloud set <url>` with no token starts this from the serial CLI.

To add several boards without typing codes, press Adopt next to a board that is already online. For 5 minutes it claims, into its own fleet, every board that asks from the same network.

If the sketch or another library already defines one of the short names (`State`, `Button` and `Color` are common), add `-DATOM_NO_GLOBAL_NAMES` and write `atom::Button`, `atom::State`, `atom::Color::Red` and so on.

## Core API

The layers above are built on these calls, which stay available:

```cpp
Atom device;
StatusNeoPixel statusLed(48);
int lightLevel = 0;

void setup() {
  device.variable("light", &lightLevel);                   // polled every variableSyncIntervalMs
  device.function("ping_led", [](const String& arg) -> int { return 1; });
  device.subscribe("demo/", [](const AtomEvent& ev) {
    Serial.printf("Event %s = %s\n", ev.name.c_str(), ev.data.c_str());
  });

  device.begin(statusLed);  // connects to https://atom.raygen.dev; -DATOM_SERVER_URL=... overrides it
}
```

## Status LED

Every Atom device has a status LED, as every Particle device does, so `device.begin()` takes the display it lives on and a sketch without one does not compile. The LED shows the same signals as Particle's, in the same colors and timings:

| Signal | Shown | Priority |
| --- | --- | --- |
| No Wi-Fi credentials | Breathing white | Background |
| Joining Wi-Fi | Blinking green | Normal |
| On Wi-Fi, no cloud configured | Breathing green | Background |
| Connecting to Atom | Blinking cyan | Normal |
| Connected to Atom | Breathing cyan | Background |
| Setup portal open | Slow blinking blue | Normal |
| Firmware update | Fast blinking magenta | Critical |

Pick the display when you set up the SDK:

```cpp
StatusNeoPixel statusLed(48);                   // its own NeoPixel on GPIO48
StatusNeoPixel statusLed(16, 3, 8);             // pixel 3 of an 8-pixel strip on GPIO16
StatusNeoPixel statusLed(strip, 0);             // pixel 0 of an Adafruit_NeoPixel the sketch also drives
StatusMonoLed statusLed(LED_BUILTIN, Polarity::ActiveLow);  // a single-color LED, dimmed with PWM

device.begin(statusLed, opts);
```

A single-color LED shows the brightest channel of each color, so the pattern (breathing, slow or fast blinking) tells the signals apart. For other hardware, such as a three-pin RGB LED, subclass `StatusDisplay` and implement `show(r, g, b)`; the CYD examples do this.

The sketch shares the LED with Particle's API. An active `LEDStatus` with a higher priority than the current signal replaces it; at equal priority the system wins, and among the sketch's statuses the most recently activated wins. `RGB.control(true)` takes the LED over completely.

```cpp
LEDStatus alarm(RGB_COLOR_RED, LED_PATTERN_BLINK, LED_SPEED_FAST, LED_PRIORITY_IMPORTANT);
alarm.setActive(true);   // fast blinking red over every connection signal
alarm.setActive(false);  // back to the connection signal

RGB.brightness(64);      // 0-255, default 96
RGB.control(true);
RGB.color(255, 128, 0);
RGB.control(false);

LEDSystemTheme theme;    // recolor a system signal
theme.setColor(LED_SIGNAL_CLOUD_CONNECTED, RGB_COLOR_GREEN);
theme.apply();
```

The constants have readable names: `Color::Red`, `Color::rgb(255, 128, 0)`, `Pattern::Blink`, `Pattern::Breathe`, `Speed::Fast` and `Priority::Important`. The setters chain, and a status can wait for the cloud:

```cpp
LEDStatus light(Color::White, Pattern::Solid, Priority::Important);
light.whenConnected();   // shows only while connected to Atom; activates the status
light.set(on);           // on() / off() / toggle()
alarm.color(Color::Red).pattern(Pattern::Blink).speed(Speed::Fast).activate();  // pattern first
```

`LEDStatus` also supports `setColor`, `setPattern`, `setSpeed`, `setPeriod`, `on`/`off`/`toggle`, and `LED_PATTERN_CUSTOM` through a subclass that overrides `update(ticks)`. `LEDSystemTheme::apply()` lasts until reboot instead of being saved.

Like Particle's, the LED runs on a system thread, so it keeps animating through `delay()` and long work in `loop()`. On ESP32 that is a FreeRTOS task above `loop()`'s priority; on the ESP8266 it is a timer that fires whenever the sketch yields (`delay()`, `yield()`, the end of `loop()`). Custom `update(ticks)` patterns and `RGB.onChange()` handlers run on that thread, so keep them short. Which signal shows is still decided in `device.loop()`, so a connection change during a long `delay()` appears when `loop()` runs again. A `StatusNeoPixel` on a strip the sketch also drives, and any `StatusDisplay` whose `threadSafe()` returns `false`, animates from `device.loop()` instead.

## Particle-style Cloud and System API

Version 1.1 implements the device side of [docs/protocol.md](../../docs/protocol.md) with the names Particle Device OS uses. `Atom.h` brings Particle's constants (`PRIVATE`, `WITH_ACK`, `ContentType::JSON`, `NOW`, `cloud_status`, `RESET_REASON_*`, `SystemSleepConfiguration`, …) into scope and defines `Particle` and `System` as the sketch's `Atom` client, so `Particle.publish(...)`, `System.reset()` and `device.publish(...)` are the same call. Define `ATOM_NO_PARTICLE_ALIASES` before the include to turn the aliases off. There is no automatic mode: call `device.begin(statusLed, opts)` in `setup()` and `device.loop()` (or `Particle.process()`) in `loop()`.

### Cloud (`Particle.*`)

| Call | Behavior |
| --- | --- |
| `connect()`, `disconnect()`, `disconnect(CloudDisconnectOptions().graceful(true).timeout(500).reconnect(false))`, `setDisconnectOptions(opts)` | `disconnect` sends `device.goodbye` (reason `user`) when graceful (the default), waits up to `timeout` ms for outstanding publish acks, and stays offline until `connect()` unless `reconnect(true)`. |
| `connected()`, `disconnected()`, `process()` | `process()` is `loop()` and returns `connected()`. |
| `deviceID()` | The numeric device ID from the `connected` frame, as a string; `""` before the first connect. |
| `keepAlive(seconds)`, `getKeepAlive()` | 5–3600 s, sent as a `keepalive` frame now and after every reconnect. Otherwise the client pings every `keepalive_s` from the server (falling back to `heartbeatIntervalMs`). The ping→pong time is the vitals round trip. |
| `maxEventDataSize()`, `maxVariableValueSize()`, `maxFunctionArgumentSize()` | From the server's `limits`; negative while disconnected. |
| `publish(name, data, ttl, flags)`, `publish(name, data, ContentType::JSON)`, `publish(name, bytes, size, ContentType::BINARY)` | Also `PRIVATE`, `WITH_ACK` and an ack callback `(bool ok, const String& error)` that runs once: on `publish.ack`, after 20 s with `"timeout"`, or on disconnect. Binary, JPEG and PNG data go out as base64. Returns `false` when offline, for names over 64 bytes or starting with `atom/`, for data over 16384 bytes (after base64), for more than 8 outstanding acks, and beyond the server's rate limit of 4 at once and 1 per second (counted as `rate_limited` in vitals). |
| `subscribe(prefix, handler)` | Handlers may take `(const AtomEvent&)` (with `ev.contentType`), `(const char* name, const char* data)`, or `(name, data, size, ContentType)`, which receives decoded bytes for binary types. |
| `variable(...)`, `function(...)` | Names over 64 bytes are refused. `device.hello` now reports each variable's type (`bool`, `int`, `double`, `string`), and a cloud `variable.get` calls the getter right then, so computed variables are read live. The periodic change-only `variable.set` sync is unchanged. |
| `syncTime()`, `syncTimePending()`, `syncTimeDone()`, `timeSyncedLast()`, `timeSyncedLast(time_t&)` | Sets the system clock (`settimeofday`) from the `time` reply, corrected by half the round trip. The clock is also set from `server_time_ms` on every connect. Both fire `time_changed`. |
| `publishVitals(NOW)`, `publishVitals(0)`, `publishVitals(seconds)`, `onPowerVitals(cb)` | `NOW` sends once; `0` sends once and stops the periodic send; `n` sends now and every `n` s. Vitals also go out on connect and on the `vitals` command, with heap, uptime, reset reason, longest loop gap, RSSI with strength and quality, SSID, IP, gateway, Wi-Fi and cloud attempts and disconnects, ping round trip, and publishes sent and rate limited. Fill `power` (source, battery charge and state) from `onPowerVitals`. |
| `ledger("name")` | A `Ledger` with `get()` (JSON object text, `"{}"` before the first sync), `set(json, Ledger::REPLACE or Ledger::MERGE, ackCb)`, `onSync(cb)`, `lastSynced()` (Unix ms), `scope()` and `updatedAt()`. The client sends `ledger.get` for every ledger the sketch asked for after each connect and keeps only those in RAM. `set()` updates `get()` at once and is sent now, or on the next connect when offline. |
| `invoke(operation, args, callback, maxBytes)` | Sends `connector.invoke`; see [Connector operations](#connector-operations). |
| `onSignal(cb)` | The cloud's identify request (`device.signal`) cycles the status LED through the rainbow, as Particle's does, above every other signal until it stops, and calls `cb(true/false)`. |

### System (`System.*`)

| Call | Behavior |
| --- | --- |
| `version()`, `versionNumber()`, `freeMemory()`, `uptime()`, `millis64()` | SDK version `1.1.0` (`0x01010000`), free heap, seconds and milliseconds since boot. |
| `reset(data)`, `enterSafeMode()`, `factoryReset()` | Send `device.goodbye` (`reset`, `safe_mode`), then restart. `data` is `resetReasonData()` after boot. `factoryReset()` clears the saved Wi-Fi and cloud credentials first. |
| `resetReason()`, `resetReasonData()` | `RESET_REASON_POWER_DOWN`, `PIN_RESET`, `WATCHDOG`, `PANIC`, `POWER_BROWNOUT`, `POWER_MANAGEMENT` (deep sleep), and `USER`, `UPDATE`, `SAFE_MODE` or `FACTORY_RESET` for restarts made through this API. The first `device.hello` after boot carries it as `power_on`, `external`, `watchdog`, `task_watchdog`, `panic`, `brownout`, `deep_sleep`, `software`, `user`, `update`, `safe_mode` or `factory_reset`. |
| `disableUpdates()`, `enableUpdates()`, `updatesEnabled()`, `updatesPending()`, `updatesForced()`, `updateStatus()` | While disabled, an `ota.update` without `force` is answered `deferred`, fires `firmware_update_pending`, and installs when updates are enabled again. An update already staged (ESP32, Argon, Xenon) waits the same way. See [OTA updates](#ota-updates) for update policies. |
| `disableReset()`, `enableReset()`, `resetEnabled()`, `resetPending()` | While disabled, the cloud's `reset`, `safe_mode` and `factory_reset` commands and the reboot after an OTA wait (firing `reset_pending`) until resets are enabled. A forced OTA reboots anyway. |
| `on(events, handler)`, `off(events)` | Handlers take `(system_event_t event, int param)` or nothing. Events: `setup_begin`, `setup_end`, `network_status` (`network_status_connecting`, `_connected`, `_disconnected`), `cloud_status` (`cloud_status_connecting`, `_connected`, `_disconnecting`, `_disconnected`), `firmware_update` (`firmware_update_begin`, `_progress`, `_complete`, `_failed`), `firmware_update_pending`, `reset_pending`, `reset`, `time_changed` and `signal_status` (1 on, 0 off; not in Particle). Combine with `|`. |
| `sleep(SystemSleepConfiguration().mode(SystemSleepMode::STOP).duration(30000).gpio(0, FALLING))` | Sends `device.goodbye` (`sleep`, `sleep_seconds`), closes the cloud and Wi-Fi, and sleeps. `STOP` and `ULTRA_LOW_POWER` use ESP32 light sleep and return a `SystemSleepResult` (`wakeupReason()` `BY_RTC` or `BY_GPIO`, `wakeupPin()`, `error()`); Wi-Fi and the cloud reconnect from `loop()`. `HIBERNATE` is deep sleep and wakes through a reset; its GPIOs must all wake on the same level and be RTC-capable. On ESP8266 only `HIBERNATE` with a duration works (wire GPIO16 to RST); everything else returns `SYSTEM_ERROR_NOT_SUPPORTED`. The Argon and Xenon turn their radios off; see [their limits](../atom-nrf/README.md#limits). |
| `isSafeMode()` | See below. |

### Cloud commands and safe mode

The cloud's `device.command` frame runs `reset`, `safe_mode`, `factory_reset`, `vitals`, and `setup` (opens the Wi-Fi setup portal; ESP32 only, since ESP8266 has no portal). `safe_mode` and `enterSafeMode()` set a flag in RTC memory and restart. On the next boot, `begin()` clears the flag and never returns: it drops the sketch's variables, functions, subscriptions and callbacks and runs only the cloud loop, so `device.hello` carries `safe_mode: true`, OTA updates and commands work, and the rest of the sketch's `setup()` and its `loop()` don't run. Keep hardware setup that could crash after `begin()` so safe mode skips it. The `reset` command (or the CLI's `reboot`) leaves safe mode. The flag survives a software restart, not a power cycle.

### Porting from Particle

The cloud's own events use the `atom/` prefix instead of Particle's `spark/`: subscribe to `atom/status`, not `spark/status`. Atom never publishes `spark/*` events, so handlers subscribed to them never run. See [Events in docs/protocol.md](../../docs/protocol.md#events) for the full list of names.

## OTA updates

Atom offers a release with an `ota.update` frame. What happens next depends on the chip.

**ESP32** downloads the image into the spare OTA partition a few chunks per `loop()` pass, so the sketch keeps running, and checks its SHA-256 and image header. The boot partition does not change yet: the update is *staged*. The staged update (deployment id, version, SHA-256, size, partition and `force`) is saved in NVS, so after a power cut the device still runs the old firmware, re-hashes the staged partition at `begin()`, and keeps waiting without downloading again. When the update installs, the SDK switches the boot partition, reports `rebooting` and restarts. The status LED blinks magenta only while downloading and installing, not while an update waits.

**Particle Argon and Xenon** (`firmware/atom-nrf`) stage the same way, into the external flash where Device OS stages its own updates. The image arrives in 1 KB `ota.chunk`/`ota.data` frames over the board's Atom connection, so a Xenon updates through its gateway. Installing saves a copy of the running image in external flash, queues the new one with the Particle bootloader, and restarts; the bootloader checks the image's platform and CRC before it copies it into place. Everything below, from update policies to fallback, works on these boards as on ESP32. An install takes about 10 s longer the first time, while the running image is copied.

The update policy decides when a staged update installs:

```cpp
device.setUpdatePolicy(UpdatePolicy::immediate());        // the default: install once verified
device.setUpdatePolicy(UpdatePolicy::whenIdle(300000));    // once isIdle() holds for 5 min straight
device.setUpdatePolicy(UpdatePolicy::onAcknowledge());     // only on applyUpdate() or ota.apply
device.setUpdatePolicy(UpdatePolicy::window(2, 5));        // between 02:00 and 05:00 local time

device.isIdle([]() { return millis() - lastTouchMs > 1000; });  // without it, never idle
device.onUpdateReady([](const UpdateOffer& offer) {              // once, when an update waits
  Serial.printf("v%s ready (deployment %lld)\n", offer.version.c_str(), (long long)offer.deploymentId);
});
device.updateReady();   // true while an update is staged
device.applyUpdate();   // install the staged update now, whatever the policy
```

While it waits, the device reports `ota.status` `staged` with the reason in `error`: `waiting for idle`, `waiting for acknowledgement`, `outside update window`, or `outside update window (device time unknown)`. It sends the report once, again when the reason changes, and after every reconnect. `window(start, end)` uses `time()` and the sketch's time zone (`configTzTime()`; the clock is also set from the server on every connect); the end hour is exclusive, a window may wrap midnight, and `start == end` means all day. Until the clock is set, the window counts as closed. Policies are checked from `loop()` while on Wi-Fi. `updateStatus()` is `PENDING` while an update is staged.

How the policy fits with `System.disableUpdates()` and `force`:

- While updates are disabled, an `ota.update` without `force` is answered `deferred` and not downloaded, as described under [System](#system-system). After `enableUpdates()` it downloads, stages, and then follows the policy.
- An update staged before `disableUpdates()` waits too: the device reports `deferred` instead of `staged`, fires `firmware_update_pending`, and `updatesPending()` is true. After `enableUpdates()` the policy applies again and the device reports `staged`. If Atom offers the same deployment again, the device does not download it again.
- A forced update (`"force": true`) installs as soon as it is verified, whatever the policy, as does every update in safe mode. A forced offer of a deployment that is already staged installs it at once.
- `applyUpdate()` and the cloud's `ota.apply` install regardless of the policy and of `disableUpdates()`. As with any OTA reboot, a non-forced install waits for `enableReset()` when resets are disabled.

**ESP8266** installs every update at once: its updater copies the new image over the running sketch at reboot, so there is no spare partition to stage into and nothing to fall back to. The update policy, `onUpdateReady()`, `applyUpdate()` (it returns `false`) and the rollback below do nothing there; `disableUpdates()` and `force` work as above. The WebSocket closes for the download, since both TLS sessions do not fit in its heap.

### Confirm or fall back (ESP32, Argon, Xenon)

A new image starts unconfirmed. It is confirmed when Atom answers its WebSocket connection with the `connected` frame. Until then the SDK counts its boots in NVS. If the image boots `otaMaxUnconfirmedBoots` times (3) without confirming, the next boot switches back to the previous image; if it has not reached Atom `otaConfirmTimeoutMs` (5 minutes) after boot, it switches back at once. Both limits are `AtomOptions` fields. A fallback ignores `disableReset()`, and `resetReason()` is then `RESET_REASON_UPDATE_ERROR`. The previous firmware reports the rollback once it connects: `ota.status` `failed` for the rolled-back deployment, with an error starting `rolled back: `, such as `rolled back: not confirmed after 3 boots`, `rolled back: did not reach Atom within 300 s` or `rolled back: new image restarted before it reached Atom`.

When the bootloader has app rollback (the Arduino-ESP32 core the examples build with enables it), the new image also boots in `ESP_OTA_IMG_PENDING_VERIFY`. The SDK takes over the Arduino core's `verifyRollbackLater()` so the image is only marked valid on confirmation, falls back through `esp_ota_mark_app_invalid_rollback_and_reboot()`, and the bootloader itself returns to the previous image if the new one restarts unconfirmed, including a crash before `begin()`. A sketch that defines its own `verifyRollbackLater()` will not link with the SDK. Without bootloader rollback, the SDK's boot counter and timeout run in `begin()` and `loop()`, so an image that crashes before `begin()` runs cannot be caught and keeps rebooting. The previous firmware can only send the rollback report if it was built with this SDK version or later.

On the Argon and Xenon the fallback queues the saved copy of the previous image with the bootloader, which copies it back. Atom's board code also counts boots before the sketch runs, so an image that crashes before `begin()` falls back after 6 boots; this also caps `otaMaxUnconfirmedBoots` at 6 on these boards.

An image that keeps running but never calls `begin()`, or hangs before it reaches Atom, falls back too. On the ESP32, Argon and Xenon a guard thread starts at boot for an unconfirmed image and switches back if it is still unconfirmed 330 seconds after boot. `begin()` moves that deadline to `otaConfirmTimeoutMs` plus 30 seconds. A sketch that sleeps for minutes before it connects needs a longer `otaConfirmTimeoutMs`.

An offer of a deployment this device already rolled back is refused, without downloading, with `failed` and `rolled back: this deployment already rolled back on this device`.

NVS keys, in the `atom_ota` namespace: `st_dep`, `st_ver`, `st_sha`, `st_part`, `st_size`, `st_force` (the staged update); `uc_dep`, `uc_part`, `uc_prev`, `uc_boots` (the unconfirmed image, the one to go back to, and its boot count); `rb_dep`, `rb_err` (the rollback report to send) and `rb_last` (the last deployment rolled back).

The frames are in [docs/protocol.md](../../docs/protocol.md): `ota.update`, `ota.apply` and `ota.status`. The `ota.update` span covers the download and verification; it ends `ok` when the update is staged (or installs, on ESP8266) and carries the error otherwise.

## Screens

A `Screen` draws a JSON spec on any display, from the CYD's 320x240 touch TFT to a 128x64 OLED or a 32x8 LED matrix, and Atom and agents change it in real time. Controls bind straight to the device's variables and `State`s, so the screen keeps working offline.

```cpp
#include <AtomUICYD.h>

CydDisplay display;
Screen screen(display);

void setup() {
  screen.load(R"({"root": "lamp", "elements": {
    "lamp": {"type": "toggle", "props": {"label": "Lamp", "value": {"$bind": "/lamp"}}}}})");
  device.add(lamp).add(screen);
  device.begin();
}
```

`AtomUITFT.h` covers other TFT_eSPI panels, and `AtomUIGFX.h` covers anything with an Adafruit GFX driver (OLEDs, matrices, e-paper). [docs/ui.md](../../docs/ui.md) has the full API, and `examples/esp32-cyd-screen` is a complete sketch.

## Telemetry (spans, logs, sensor records)

Every device produces OpenTelemetry-style telemetry by default, buffered in bounded RAM ring buffers and sent to the server over the same WebSocket as `telemetry` frames. Nothing is written to flash, and nothing blocks `loop()`: while offline, items queue in RAM (the oldest are dropped and counted when a buffer is full) and are flushed after the device reconnects. The device's Telemetry tab in Atom shows them, and the server also exports them as OTLP when `OTEL_EXPORTER_OTLP_ENDPOINT` is set.

Without any user code, the SDK records:

- **Spans**: `wifi.connect` (attrs `wifi.rssi`, `wifi.channel`; never the SSID or password), `cloud.connect` (`server.address`, `server.port`, `tls`), `function <name>` around each remote function call (`function.name`, `function.return_value`; `error` for unknown functions), and `ota.update` (`ota.version`, `ota.size_bytes`, `ota.deployment_id`; `error` with the failure message). Function and OTA spans join the server's trace when the frame carries a `traceparent`.
- **Logs**: an `info` boot log with the firmware version and reset reason, and a `warn` log on each Wi-Fi or cloud disconnect.
- **Records**: a `sys` channel every `telemetrySampleMs` with `heap_free`, `heap_min` (ESP32), `rssi`, `uptime_s` and `loop_max_ms` (the longest `loop()` pass since the previous sample). The console keeps the latest `sys` sample, together with the chip, flash, SDK, MAC, IP, Wi-Fi network and reset reason the SDK sends in `device.hello`, and shows them under Device info on the device page. Its refresh button sends `device.info.request`, and the SDK answers at once with a `device.info` frame.

### API

```cpp
// Sensor records (AlloyLogger-compatible shape). A record commits at the end of the statement.
device.log("bno055").set("heading", h).set("pitch", p);
device.log("battery", volts);  // field "value"

// Auto-sampled every telemetrySampleMs together with "sys". Register before or after begin().
device.watch("adc", "pot", []() -> float { return analogRead(34); });

// RAII spans: end at scope exit or on span.end(). A span started while another is open becomes
// its child, and logs written while a span is open carry its trace and span ids.
{
  auto span = device.span("read_sensor");
  span.set("sensor", "bno055");
  if (!readSensor()) span.fail("timeout");
  else span.ok();
}

// Leveled logs.
device.debug("raw frame decoded");
device.info("calibrated");
device.warn("battery low");
device.error("sensor not found");
```

Record fields are numbers (bools become 1/0). Span attributes may be strings, numbers or bools. Status is `unset` unless you call `ok()` or `fail()`. Names are cut to 48 bytes, text to 192 bytes, and spans, logs and records keep at most 12 attributes or fields.

### GPIO scope

`device.scope()` is AlloyLogger's software oscilloscope. Call it before or after `begin()` and every GPIO the sketch uses streams on the `io` channel as `gpioN` (pad level) and `gpioN_hz` (toggle rate), which the trace viewer shows as one row per pin. It finds pins from the chip's own registers: software outputs, pins routed to a peripheral (I2C, SPI, PWM, UART), and configured inputs. It rescans every 2 s to catch pins configured later, and on ESP32 and ESP8266 never touches flash, PSRAM, console or USB pads.

```cpp
device.scope();
device.begin(statusLed, opts);
```

Pin discovery works on ESP32, ESP32-S2, S3, C3, C5, C6, H2 and P4, ESP8266, nRF52 and RP2040/RP2350. On ESP32 and ESP8266 an input counts once it has a pull; list plain inputs yourself. On nRF52 `N` is the hardware pin, port × 32 + pin, so P1.06 is `gpio38`. On any other chip, list the Arduino pins yourself. Listed pins are added to discovered ones everywhere, and take the first of the 16 slots:

```cpp
device.scope({2, 3, 7});
```

On ESP32 and ESP8266, slow pins are counted by a small edge interrupt. A pin toggling faster than about 1 kHz never gets one: a 1 ms poll burst measures it instead, every 2 s, so a 40 MHz SPI clock is safe. scope() never replaces a sketch's own `attachInterrupt()` handler; it polls that pin instead, as it does ESP8266's GPIO 16, which has no interrupt. For those pins, and every pin on other chips, the burst catches fast pins, and the level seen at each tick counts pins slower than half the tick rate (5 Hz at 100 ms), so rates in between are approximate. Rows go out when a pin changes, at most every 250 ms, and every 6.4 s otherwise; a buffer that fills to half flushes early. Sampling runs every `scopeTickMs` (100 ms) from `loop()`, for up to 16 pins (`-DATOM_SCOPE_MAX_PINS=…`).

### Options

| Option | Default | Notes |
| --- | --- | --- |
| `enableTelemetry` | `true` | `false` turns every telemetry call into a no-op. |
| `telemetryFlushMs` | `5000` | How often buffered telemetry is sent while connected. |
| `telemetrySampleMs` | `10000` | `sys` and `watch()` sampling period; `0` disables sampling. |
| `telemetrySpanCapacity` | 32 (ESP32) / 12 (ESP8266) | Finished spans buffered while waiting to send. |
| `telemetryLogCapacity` | 32 / 12 | Logs buffered. |
| `telemetryRecordCapacity` | 48 / 16 | Records buffered. |
| `telemetryMaxFrameBytes` | 6000 / 3072 | Largest `telemetry` frame; bigger backlogs are split. |
| `scopeTickMs` | `100` | `scope()` sampling period. |

Buffered items are stored as compact JSON (about 120 bytes for a `sys` record, 60–220 bytes for a log, 170–250 bytes for a span), so completely full buffers cost about 20 KB of heap on ESP32 and about 8 KB on ESP8266; while connected the buffers are emptied every flush, and sent items free their memory. The flush sends at most one frame per `loop()` pass. On ESP8266 each TLS write waits for the server's ACK, so expect one round trip of `loop()` latency per frame (normally one frame every few seconds). Override the capacities in `AtomOptions`, or change the compile-time defaults with `-DATOM_TELEMETRY_SPANS=…`, `ATOM_TELEMETRY_LOGS`, `ATOM_TELEMETRY_RECORDS` and `ATOM_TELEMETRY_FRAME_BYTES`.

### Host tests

```sh
curl -sL -o /tmp/ArduinoJson.h https://github.com/bblanchon/ArduinoJson/releases/download/v7.4.2/ArduinoJson-v7.4.2.h
g++ -std=c++17 -Wall -Wextra -I/tmp -Isrc test/test_protocol.cpp src/AtomProtocol.cpp -o /tmp/test_protocol && /tmp/test_protocol
g++ -std=c++17 -Wall -Wextra -I/tmp -Isrc test/test_telemetry.cpp src/AtomTelemetry.cpp src/AtomProtocol.cpp -o /tmp/test_telemetry && /tmp/test_telemetry
g++ -std=c++17 -Wall -Wextra -Isrc test/test_led.cpp src/AtomLed.cpp -o /tmp/test_led && /tmp/test_led
g++ -std=c++17 -Wall -Wextra -I/tmp -Isrc test/test_state.cpp src/AtomState.cpp src/AtomComponents.cpp src/AtomInputs.cpp src/AtomAutomation.cpp src/AtomProtocol.cpp src/AtomLed.cpp -o /tmp/test_state && /tmp/test_state
g++ -std=c++17 -Wall -Wextra -I/tmp -Isrc test/test_ui.cpp src/AtomUI.cpp src/AtomUIPaint.cpp src/AtomUIAssets.cpp src/AtomProtocol.cpp -o /tmp/test_ui && /tmp/test_ui
```

## Credits

The telemetry record API (`log("channel").set(...)`, `watch()`, `scope()`, automatic `sys` stats) and its RAM-buffered store-and-forward design are adapted from [AlloyLogger](https://github.com/alloyrobotics/alloy-logger-arduino) by Hugh Phan, used under the MIT License.
