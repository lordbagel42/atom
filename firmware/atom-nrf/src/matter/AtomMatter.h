// AtomMatter.h — makes an Atom Light a Matter light on an Argon or Xenon built
// with matter.conf, so Apple Home, Google Home and Home Assistant control it
// over Thread while Atom keeps provisioning, updating and watching the board.
//
//   Light lamp("lamp");
//   MatterLight matter(lamp);
//   device.add(lamp);
//   device.add(matter);
//
// The light and Matter's on/off and level follow each other both ways.
// Cloud variables: matter.paired (true once a home app has added the board),
// matter.code (the 11-digit manual pairing code) and matter.qr (the QR code's
// "MT:..." text).

#ifndef ATOM_MATTER_H
#define ATOM_MATTER_H

#include <AtomComponents.h>

namespace atom {

class MatterLight : public Component {
 public:
  explicit MatterLight(Light& light);

  State<bool> paired;
  State<std::string> code;
  State<std::string> qr;

  void attach(ComponentHost& host) override;
  void loop(uint32_t nowMs) override;

 private:
  Light& light_;
  uint32_t lastCheckMs_ = 0;
  bool synced_ = false;
};

}  // namespace atom

using atom::MatterLight;

#endif
