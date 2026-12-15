#pragma once

#include <cstdint>
#include <string>

namespace atom {

/* Replaces the Particle bootloader with MCUboot and restarts into it, which
 * swaps in the signed image of this size in MCUboot's update slot. Returns
 * only on failure, which leaves the Particle bootloader in place. */
bool install_mcuboot(uint32_t size, std::string &error);

} // namespace atom
