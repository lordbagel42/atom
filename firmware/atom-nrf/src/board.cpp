#include <string.h>

#include <zephyr/drivers/hwinfo.h>
#include <zephyr/fatal.h>
#include <zephyr/linker/section_tags.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/shell/shell.h>

#include <openthread.h>
#include <openthread/thread.h>

#if defined(CONFIG_WIFI)
#include <zephyr/net/net_if.h>
#include <zephyr/net/dhcpv4.h>
#include <zephyr/net/net_mgmt.h>
#include <zephyr/net/wifi_mgmt.h>
#endif


extern "C" {
#include "particle.h"
#if defined(CONFIG_ATOM_ESP32_NCP)
#include "ncp/esp32_ncp.h"
#endif
}

#include "AtomSystem.h"

LOG_MODULE_REGISTER(atom, LOG_LEVEL_INF);

#if defined(CONFIG_WIFI)
static struct net_mgmt_event_callback wifi_cb;
static struct net_mgmt_event_callback ipv4_cb;

static void on_wifi_event(struct net_mgmt_event_callback *cb, uint64_t event,
			  struct net_if *iface)
{
	const auto *status = static_cast<const struct wifi_status *>(cb->info);

	if (event == NET_EVENT_WIFI_CONNECT_RESULT) {
		if (status->status == 0) {
			LOG_INF("Wi-Fi joined, starting DHCP");
			net_dhcpv4_start(iface);
		} else {
			LOG_WRN("Wi-Fi join failed (%d)", status->status);
		}
	} else if (event == NET_EVENT_WIFI_DISCONNECT_RESULT) {
		net_dhcpv4_stop(iface);
	}
}

static void on_ipv4_event(struct net_mgmt_event_callback *cb, uint64_t event,
			  struct net_if *iface)
{
	char addr[NET_IPV4_ADDR_LEN];

	net_addr_ntop(NET_AF_INET, &iface->config.dhcpv4.requested_ip, addr, sizeof(addr));
	LOG_INF("Wi-Fi address %s", addr);
}

static void wifi_events_init()
{
	net_mgmt_init_event_callback(&wifi_cb, on_wifi_event,
				     NET_EVENT_WIFI_CONNECT_RESULT |
					     NET_EVENT_WIFI_DISCONNECT_RESULT);
	net_mgmt_add_event_callback(&wifi_cb);
	net_mgmt_init_event_callback(&ipv4_cb, on_ipv4_event, NET_EVENT_IPV4_DHCP_BOUND);
	net_mgmt_add_event_callback(&ipv4_cb);
}
#endif

static int cmd_atom_dfu(const struct shell *sh, size_t argc, char **argv)
{
	shell_print(sh, "rebooting into Particle DFU");
	particle_enter_dfu();
	return 0;
}

SHELL_SUBCMD_ADD((atom), dfu, NULL, "Reboot into the Particle bootloader's USB DFU mode",
		 cmd_atom_dfu, 0, 0);

/* A fault restarts the board instead of halting it with interrupts off,
 * which would leave it dead to USB and the cloud until power-cycled. The
 * next boot logs what happened and reports reset reason "panic". */
struct FaultRecord {
	uint32_t magic;
	uint32_t reason;
	uint32_t pc;
	uint32_t lr; /* the caller, when pc is a bad jump such as 0 */
	char thread[16];
};
static __noinit FaultRecord last_fault;
static constexpr uint32_t kFaultMagic = 0xFA017ED5; /* changes with FaultRecord's layout */

extern "C" void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	const char *name = k_thread_name_get(k_current_get());
	last_fault = {kFaultMagic, reason, esf ? esf->basic.pc : 0, esf ? esf->basic.lr : 0, {}};
	strncpy(last_fault.thread, name ? name : "?", sizeof(last_fault.thread) - 1);
	atom::retainForNextBoot(atom::particle::RESET_REASON_PANIC, reason, false);
	sys_reboot(SYS_REBOOT_COLD);
}

/* System.sleep() turns the radios off, like Particle's STOP mode: Thread,
 * and on the Argon the ESP32. They rejoin on their own when turned on. */
extern "C" void atom_radios(bool on)
{
	static bool thread_was_on;
	otInstance *ot = openthread_get_default_instance();

	openthread_mutex_lock();
	if (!on) {
		thread_was_on = otThreadGetDeviceRole(ot) != OT_DEVICE_ROLE_DISABLED;
	}
	if (thread_was_on) {
		otThreadSetEnabled(ot, on);
	}
	openthread_mutex_unlock();
#if defined(CONFIG_ATOM_ESP32_NCP)
	esp32_ncp_power(on);
#endif
}

extern "C" void atom_ota_boot(void);

/* Runs before the sketch's setup(): settings, Wi-Fi events, the banner. */
extern "C" void atom_board_init(void)
{
	uint8_t id[8] = {0};

	hwinfo_get_device_id(id, sizeof(id));
	LOG_INF("Atom on Particle %s, id %02x%02x%02x%02x%02x%02x%02x%02x",
		PARTICLE_PLATFORM_NAME, id[0], id[1], id[2], id[3], id[4], id[5], id[6], id[7]);

	if (last_fault.magic == kFaultMagic) {
		LOG_ERR("restarted after a fault: reason %u in thread %s at pc 0x%08x, lr 0x%08x",
			last_fault.reason, last_fault.thread, last_fault.pc, last_fault.lr);
		last_fault.magic = 0;
	}

	settings_subsys_init();
	settings_load();
	atom_ota_boot();

#if defined(CONFIG_WIFI)
	wifi_events_init();
#endif
}
