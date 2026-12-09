#ifndef ATOM_ESP32_NCP_H
#define ATOM_ESP32_NCP_H

#include <stdbool.h>

enum esp32_ncp_state {
	ESP32_NCP_OFF,
	ESP32_NCP_STARTING,
	ESP32_NCP_READY,
	ESP32_NCP_FAILED,
};

enum esp32_ncp_state esp32_ncp_state(void);
/* Powers the ESP32 off, or lets it start again (System.sleep()). */
void esp32_ncp_power(bool on);

#endif
