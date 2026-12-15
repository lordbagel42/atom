# Atom for Particle Argon and Xenon

Zephyr firmware that runs Atom on Particle's nRF52840 boards without Particle Device OS or a debugger. It flashes over USB with `dfu-util` through the factory Particle bootloader, which stays in place, so a board can always go back to Device OS with Particle's Device Restore.

| Board | Network | Reaches the Atom server through |
| --- | --- | --- |
| Argon | Wi-Fi (ESP32 coprocessor) and Thread | its own WebSocket; it also relays Thread nodes |
| Xenon | Thread | an Argon on the same Thread network (Atom Connect) |

## How it fits together

On the Argon, the ESP32 keeps Particle's factory NCP firmware and only handles Wi-Fi. The nRF52840 talks to it the way Device OS does: AT commands at 921600 baud, then a 27.010 multiplexer whose second channel carries raw Ethernet frames. DHCP, IP, TCP, and the WebSocket all run in Zephyr on the nRF52840 (`src/ncp/`).

Every board also runs OpenThread on the nRF52840 radio. A Xenon has no internet of its own, so it finds a gateway with a UDP probe to `ff03::1` port 4790 and opens a TCP session to it. The gateway attaches each node to the server with the node's own device token over its WebSocket, so every Xenon shows up as its own device, with its own variables, functions, and events (`src/atom/connect_*.cpp`, `handlers/ws` on the server).

The application is an Arduino sketch on the Atom SDK (`firmware/sdk`), the same library the ESP32 and ESP8266 boards run, so functions, variables, components, `State`, telemetry, `scope()`, device info and the serial commands behave the same. `src/arduino/` supplies the Arduino API on Zephyr (pins in Particle's numbering, `Serial`, `WiFi`, `Adafruit_NeoPixel`) and a `WebSocketsClient` that hands the SDK's connection to the board's uplink: the WebSocket on the Argon, the gateway session on the Xenon. The sketch runs on the main thread below the network threads; the status LED is the onboard RGB LED.

The default sketch is `sketch/sketch.cpp`, a switch named `led` on the blue D7 LED. Build your own with `-- -DATOM_SKETCH=/path/to/sketch.cpp`.

## Build

Needs a Zephyr workspace (v4.5) with the `hal_nordic`, `openthread`, `mbedtls`, `tf-psa-crypto`, `cmsis_6`, and `picolibc` modules, plus the Zephyr SDK's `arm-zephyr-eabi` toolchain.

```sh
west build -b particle_argon -d build/argon firmware/atom-nrf
west build -b particle_xenon -d build/xenon firmware/atom-nrf
```

The image to flash is `build/<board>/zephyr/atom-particle_<board>.bin`: `zephyr.bin` with the Particle module header's end address and CRC filled in by `scripts/particle_module.py`.

The normal build leaves out Zephyr's diagnostic shells to save about 80 KB of flash. For `kernel thread stacks`, `device list`, `net ...` and `mbedtls heap` (Xenon only; the Argon's TLS memory shows in `atom mem`), add `debug.conf`:

```sh
west build -b particle_argon -d build/argon-debug firmware/atom-nrf -- -DEXTRA_CONF_FILE=debug.conf
```

## Set up from the browser

In Chrome or Edge, open Add device in the console and choose Set up over USB. The page switches the board into DFU mode, installs the image from `public/firmware` (built by `scripts/build_onboarding.sh`) over WebUSB, and then talks to Atom's serial shell over WebSerial. For an Argon it saves your Wi-Fi network and accepts the claim code the board prints. A Xenon joins an Argon's Thread network and is claimed through it. The rest of this file covers the same steps by hand.

On Linux, Chrome needs write access to the board's USB device: add a udev rule for vendor `2b04` (DFU mode) and `2fe3` (Atom).

## Flash

Put the board in DFU mode (blinking yellow). From Device OS or Atom, open its USB serial port at 14400 baud. From Atom you can also type `atom dfu`. Or hold MODE, tap RESET, and release MODE when the LED blinks yellow. Then:

```sh
dfu-util -d 2b04:d00c -a 0 -s 0x30000:leave -D atom-particle_argon.bin   # Argon
dfu-util -d 2b04:d00e -a 0 -s 0x30000:leave -D atom-particle_xenon.bin   # Xenon
```

The image goes where Device OS keeps its system firmware (0x30000–0xE4000), with settings in 0xE4000–0xF4000. The MBR, SoftDevice, and bootloader are untouched.

## Set up a board

The board shows up as a USB serial port named "Atom" with a shell (`atom>`).

```text
wifi set "<ssid>" <password>                  # Argon: saved and joined at every boot
cloud set https://atom.raygen.dev             # prints a claim code; enter it under Add device
cloud set https://atom.raygen.dev <token>     # or use a device token you created
status
atom nodes                                    # Argon: Xenons it relays
atom mem                                      # heap and per-thread stack use
ot state                                      # Thread role
```

These are the SDK's serial commands, so `atom serial provision` works too. A board with no token asks to be claimed: the Argon over its own connection, a Xenon through its gateway (`node.claim`). While an Argon is adopting, it claims the Xenons that ask through it into its fleet with no code. A Xenon given a token ignores the URL and uses the token through the gateway.

A sketch built with a fleet's `.provisioningKey()` provisions itself on first connect, as on the ESP32. The Argon posts its nRF52840 device ID to `POST /api/v1/provisions`; a Xenon with no token asks its gateway, which provisions it with the key over the gateway's own connection.

## Thread network

Boards use the Thread network "atom" on channel 15, but no network key ships in the firmware: each board starts on a random key, and the gateway's network becomes the site's network.

A new Xenon joins it through Thread commissioning. Press Add Xenons next to the Argon on the Add device page, or type `atom mesh adopt [seconds]` on the Argon. For that window the Argon accepts any joiner that knows the shared joining passphrase (`CONFIG_ATOM_MESH_PSKD`) and hands it the network key. A Xenon with no network retries joining every 20 seconds, so it joins within that time. `atom mesh leave` erases a board's network and restarts it, ready to join another gateway.

To copy the key by hand instead:

```text
atom mesh key                # on the Argon: prints the key
atom mesh join <32 hex>      # on each Xenon
```

To pick the key yourself, run `atom mesh join <key>` on the Argon too. OpenThread keeps the dataset in flash, so this survives reboots and reflashing.

To join a network someone else runs, such as Home Assistant's, give the board that network's whole operational dataset. Home Assistant shows it as a hex string in its Thread settings:

```text
atom mesh dataset <hex>
```

The joining passphrase is the same in every build, so any Xenon in range can join while a window is open. The Argon would add it to your fleet, and it could watch node traffic. Keep adoption windows short and check the Xenons that appear.

Treat the key like a password. Anyone who has it can answer gateway discovery and collect the device tokens that nodes send in `node.hello`, which travel unencrypted over the Thread link; Thread's own link encryption is the only protection.

## Over-the-air updates

Deploy a release for platform `argon` or `xenon` as for any board. The board downloads the image over its Atom connection into external flash at 0x289000, where Device OS stages its own updates, and keeps the image it is replacing at 0x33D000. To install, it writes slot 1 of the Particle bootloader's update table, which lives in `/sys/dct.bin` on Device OS's LittleFS v1 filesystem in the first 2 MB of external flash, and restarts. The bootloader checks the image's platform, address and CRC before it erases anything, then copies it to 0x30000. The [SDK README](../sdk/README.md#ota-updates) covers update policies, confirmation and fallback.

The filesystem code (`src/ota/littlefs1`, Particle's LittleFS fork) only writes inside that one update, and refuses to touch a filesystem that does not look like the one the bootloader mounts. `atom ota` on the serial console shows the bootloader slots and the staged, running and saved images without writing anything. If a copy is interrupted by a power cut, the board stays in DFU mode, and `dfu-util` recovers it as in [Flash](#flash).

## Matter (in progress)

A Xenon can also be a Matter light that Apple Home, Google Home or Home Assistant pair over Bluetooth and control over Thread, while Atom keeps provisioning, updating and watching it. Matter needs more flash than the Particle bootloader leaves, so these images run under MCUboot instead, which replaces the Particle bootloader at 0xF4000 and gives the app 904 KB from 0x1000 (`mcuboot_layout.dtsi`). Nothing here has run on a board yet, and boards cannot be moved to MCUboot yet.

The build needs nRF Connect SDK 3.4 (Nordic's Zephyr, with the Matter SDK) instead of upstream Zephyr:

```sh
west build -b particle_xenon -d build/xenon-matter firmware/atom-nrf -- \
  -DATOM_BOOTLOADER=mcuboot -DEXTRA_CONF_FILE=matter.conf
west build -b particle_xenon -d build/mcuboot bootloader/mcuboot/boot/zephyr -- \
  -DEXTRA_CONF_FILE=$PWD/firmware/atom-nrf/mcuboot/mcuboot.conf \
  -DEXTRA_DTC_OVERLAY_FILE=$PWD/firmware/atom-nrf/mcuboot/mcuboot.overlay
```

The default Matter sketch, `sketch/matter_light.cpp`, is a dimmable light on D7 whose state follows Matter and Atom both ways through `MatterLight` (`src/matter/AtomMatter.h`). It reports `matter.paired`, `matter.code` (the manual pairing code) and `matter.qr` as variables. Pairing gives the Xenon your home's Thread network, so the Argon that relays it to Atom must join the same network with `atom mesh dataset`.

Under MCUboot, Atom deploys `zephyr.signed.bin` the same way it deploys the Particle images: the download lands in MCUboot's update slot (external flash at 0x289000), MCUboot test-swaps it in, and the new image confirms itself once it reaches board init. A crash before then makes MCUboot swap back; after that, Atom's own fallback asks MCUboot to swap the previous image back for good. `atom ota` shows MCUboot's next swap and both slots. Images are signed with MCUboot's development key for now.

The images use Matter's test vendor ID and example attestation certificate. Apple Home adds them with an "Uncertified Accessory" warning; Home Assistant needs Enable test-net DCL in its Matter Server app.

## Limits

- `https://` and `wss://` servers must chain to ISRG Root X2 (Let's Encrypt's ECDSA root, `src/atom/ca_certs.h`). Certificate dates are not checked, since the board has no clock.
- `analogWrite()` drives up to 8 pins on PWM0 and PWM1 at 1 kHz, `tone()` one pin at a time on PWM2, and `ServoOutput` up to 4 pins at 50 Hz on PWM3.
- `System.sleep()` turns off Thread and, on the Argon, the ESP32, and keeps USB powered. `STOP` and `ULTRA_LOW_POWER` wait for the duration or a wake pin. `HIBERNATE` with only wake pins enters the nRF52840's System OFF; with a duration it sleeps like `STOP` and then resets, since System OFF keeps no timer. An Argon that sleeps takes its Thread nodes offline.
