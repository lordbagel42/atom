// The default sketch for Matter builds (matter.conf): a dimmable light named
// "lamp" on the blue D7 LED that Atom and any Matter home app both control.
#include <Atom.h>
#include <AtomMatter.h>

Atom device;
StatusRgbLed statusLed(RGBR, RGBG, RGBB, Polarity::ActiveLow);
PwmOutput blueLed(LED_BUILTIN);
Light lamp("lamp");
MatterLight matter(lamp);

void setup() {
  lamp.bind(blueLed).persistent();  // variables lamp, lamp.brightness; function lamp: on, off, 40%
  device.add(lamp);
  device.add(matter);               // variables matter.paired, matter.code, matter.qr
  device.begin(statusLed);
}

void loop() {
  device.loop();
}
