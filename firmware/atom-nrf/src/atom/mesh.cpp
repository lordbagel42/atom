/*
 * Thread network membership. No key ships in the firmware: a gateway (the
 * Argon) starts on OpenThread's own random key, and its network becomes the
 * site's network. A fresh node (the Xenon) has no network and keeps trying
 * to join one with Thread commissioning; a gateway lets it in while it
 * adopts (`atom mesh adopt`, or Adopt in the console), and then claims it
 * into its fleet. `atom mesh join <key>` still moves a board by hand.
 *
 * Every image shares one joining credential (CONFIG_ATOM_MESH_PSKD), like
 * Zigbee's well-known link key, so adoption is the guard: it lasts minutes,
 * and someone asked for it. Anyone with the network key can answer Atom
 * Connect discovery and collect node tokens, so it is shown only on this
 * USB console.
 *
 * `atom mesh dataset <hex>` joins a network someone else runs, such as Home
 * Assistant's, from its whole operational dataset. A gateway does this to
 * reach Xenons that a Matter home app paired onto that network.
 */

#include <string>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/reboot.h>
#include <zephyr/sys/util.h>

#include <openthread.h>
#include <openthread/commissioner.h>
#include <openthread/dataset.h>
#include <openthread/instance.h>
#include <openthread/ip6.h>
#include <openthread/joiner.h>
#include <openthread/thread.h>

LOG_MODULE_REGISTER(atom_mesh, LOG_LEVEL_INF);

#if defined(CONFIG_OPENTHREAD_JOINER_PSKD)
static constexpr bool same(const char *a, const char *b)
{
	return *a == *b && (*a == '\0' || same(a + 1, b + 1));
}
BUILD_ASSERT(same(CONFIG_OPENTHREAD_JOINER_PSKD, CONFIG_ATOM_MESH_PSKD),
	     "a fresh node joins with CONFIG_OPENTHREAD_JOINER_PSKD; gateways admit CONFIG_ATOM_MESH_PSKD");
#endif

#if defined(CONFIG_OPENTHREAD_COMMISSIONER)
/* Adoption on the gateway: a commissioner that admits any joiner holding
 * the shared credential until the window ends. */
static uint32_t adopt_seconds;

static void admit_joiners(otInstance *ot)
{
	otError err = otCommissionerAddJoiner(ot, nullptr, CONFIG_ATOM_MESH_PSKD, adopt_seconds);
	if (err == OT_ERROR_NONE) {
		LOG_INF("adopting: boards may join this Thread network for %u s", adopt_seconds);
	} else {
		LOG_ERR("could not admit joiners (%d)", err);
	}
}

static void on_commissioner_state(otCommissionerState state, void *)
{
	if (state == OT_COMMISSIONER_STATE_ACTIVE) {
		admit_joiners(openthread_get_default_instance());
	} else if (state == OT_COMMISSIONER_STATE_DISABLED) {
		LOG_INF("stopped adopting");
	}
}

static void on_joiner_event(otCommissionerJoinerEvent event, const otJoinerInfo *,
			    const otExtAddress *id, void *)
{
	if (event == OT_COMMISSIONER_JOINER_FINALIZE && id) {
		LOG_INF("board %02x%02x%02x%02x%02x%02x%02x%02x joined the Thread network", id->m8[0],
			id->m8[1], id->m8[2], id->m8[3], id->m8[4], id->m8[5], id->m8[6], id->m8[7]);
	}
}

static void end_adoption(struct k_work *)
{
	openthread_mutex_lock();
	otCommissionerStop(openthread_get_default_instance());
	openthread_mutex_unlock();
}

static K_WORK_DELAYABLE_DEFINE(adoption_end, end_adoption);

/* Starts (or extends) adoption. The commissioner petitions the leader
 * first, so joiners are admitted once on_commissioner_state hears ACTIVE. */
static int start_adoption(uint32_t seconds)
{
	otInstance *ot = openthread_get_default_instance();
	otError err = OT_ERROR_NONE;

	openthread_mutex_lock();
	adopt_seconds = seconds;
	switch (otCommissionerGetState(ot)) {
	case OT_COMMISSIONER_STATE_ACTIVE:
		admit_joiners(ot);
		break;
	case OT_COMMISSIONER_STATE_DISABLED:
		err = otCommissionerStart(ot, on_commissioner_state, on_joiner_event, nullptr);
		break;
	default:
		break; /* petitioning: admitted once it is active */
	}
	openthread_mutex_unlock();

	if (err != OT_ERROR_NONE) {
		LOG_ERR("could not start adopting (%d): is the Thread network up?", err);
		return -EIO;
	}
	k_work_reschedule(&adoption_end, K_SECONDS(seconds + 5));
	return 0;
}
#endif

#if defined(CONFIG_OPENTHREAD_JOINER)
/* A node with no network asks to join one every so often, since a gateway
 * only admits joiners while it adopts. Zephyr tries once at boot
 * (CONFIG_OPENTHREAD_JOINER_AUTOSTART); this keeps trying. */
static void on_joined(otError err, void *)
{
	if (err == OT_ERROR_NONE) {
		LOG_INF("joined a Thread network");
		otThreadSetEnabled(openthread_get_default_instance(), true);
	}
}

static void try_join(struct k_work *work);
static K_WORK_DELAYABLE_DEFINE(join_retry, try_join);

static void try_join(struct k_work *)
{
	otInstance *ot = openthread_get_default_instance();
	bool member;

	openthread_mutex_lock();
	member = otDatasetIsCommissioned(ot);
	if (!member && otJoinerGetState(ot) == OT_JOINER_STATE_IDLE) {
		otJoinerStart(ot, CONFIG_ATOM_MESH_PSKD, nullptr, "Atom", CONFIG_BOARD,
			      CONFIG_ATOM_FIRMWARE_VERSION, nullptr, on_joined, nullptr);
	}
	openthread_mutex_unlock();

	if (!member) {
		LOG_INF("waiting to join a Thread network: adopt from an Argon in Atom");
		k_work_reschedule(&join_retry, K_SECONDS(20));
	}
}

static int join_init()
{
	k_work_reschedule(&join_retry, K_SECONDS(20));
	return 0;
}

SYS_INIT(join_init, APPLICATION, 99);
#endif

static int parse_key(const char *hex, otNetworkKey &key)
{
	size_t n = 0;

	for (const char *p = hex; *p && n < 2 * OT_NETWORK_KEY_SIZE; p++) {
		if (*p == ':') {
			continue;
		}
		int v = (*p >= '0' && *p <= '9')   ? *p - '0'
			: (*p >= 'a' && *p <= 'f') ? *p - 'a' + 10
			: (*p >= 'A' && *p <= 'F') ? *p - 'A' + 10
						   : -1;
		if (v < 0) {
			return -EINVAL;
		}
		key.m8[n / 2] = (n % 2) ? (key.m8[n / 2] | v) : (v << 4);
		n++;
	}
	return n == 2 * OT_NETWORK_KEY_SIZE ? 0 : -EINVAL;
}

static int cmd_key(const struct shell *sh, size_t argc, char **argv)
{
	otNetworkKey key;
	char hex[2 * OT_NETWORK_KEY_SIZE + 1];

	openthread_mutex_lock();
	otThreadGetNetworkKey(openthread_get_default_instance(), &key);
	openthread_mutex_unlock();
	for (int i = 0; i < OT_NETWORK_KEY_SIZE; i++) {
		snprintk(hex + 2 * i, 3, "%02x", key.m8[i]);
	}
	shell_print(sh, "%s", hex);
	shell_print(sh, "On each node: atom mesh join %s", hex);
	return 0;
}

static int cmd_join(const struct shell *sh, size_t argc, char **argv)
{
	otNetworkKey key = {};
	otInstance *ot = openthread_get_default_instance();

	if (parse_key(argv[1], key)) {
		shell_error(sh, "the key is 32 hex digits");
		return -EINVAL;
	}

	openthread_mutex_lock();
	otThreadSetEnabled(ot, false);
	otError err = otThreadSetNetworkKey(ot, &key);
	if (err == OT_ERROR_NONE) {
		err = otThreadSetEnabled(ot, true);
	}
	openthread_mutex_unlock();

	if (err != OT_ERROR_NONE) {
		shell_error(sh, "could not change the network key (%d)", err);
		return -EIO;
	}
	shell_print(sh, "rejoining with the new key; `ot state` shows child or router once attached");
	return 0;
}

static int cmd_dataset(const struct shell *sh, size_t argc, char **argv)
{
	otOperationalDatasetTlvs tlvs = {};
	otInstance *ot = openthread_get_default_instance();

	tlvs.mLength = hex2bin(argv[1], strlen(argv[1]), tlvs.mTlvs, sizeof(tlvs.mTlvs));
	if (tlvs.mLength == 0) {
		shell_error(sh, "the dataset is the hex string Home Assistant shows for its Thread network");
		return -EINVAL;
	}

	openthread_mutex_lock();
	otThreadSetEnabled(ot, false);
	otError err = otDatasetSetActiveTlvs(ot, &tlvs);
	if (err == OT_ERROR_NONE) {
		otIp6SetEnabled(ot, true);
		err = otThreadSetEnabled(ot, true);
	}
	openthread_mutex_unlock();

	if (err != OT_ERROR_NONE) {
		shell_error(sh, "could not use that dataset (%d)", err);
		return -EIO;
	}
	shell_print(sh, "joining that network; `ot state` shows child or router once attached");
	return 0;
}

#if defined(CONFIG_OPENTHREAD_COMMISSIONER)
static int cmd_adopt(const struct shell *sh, size_t argc, char **argv)
{
	const uint32_t seconds = argc > 1 ? strtoul(argv[1], nullptr, 10) : 300;

	if (seconds < 30 || seconds > 3600) {
		shell_error(sh, "adopt for 30 to 3600 seconds");
		return -EINVAL;
	}
	if (start_adoption(seconds)) {
		shell_error(sh, "could not start adopting; is the Thread network up? (`ot state`)");
		return -EIO;
	}
	shell_print(sh, "new boards may join this network for %u s", seconds);
	return 0;
}
#endif

/* Forgets the Thread network and restarts: a gateway starts a new one, a
 * node waits to be adopted. */
static int cmd_leave(const struct shell *sh, size_t argc, char **argv)
{
	otInstance *ot = openthread_get_default_instance();

	openthread_mutex_lock();
	otThreadSetEnabled(ot, false);
	otIp6SetEnabled(ot, false);
	otError err = otInstanceErasePersistentInfo(ot);
	openthread_mutex_unlock();

	if (err != OT_ERROR_NONE) {
		shell_error(sh, "could not forget the network (%d)", err);
		return -EIO;
	}
	shell_print(sh, "left the Thread network; restarting");
	k_msleep(100);
	sys_reboot(SYS_REBOOT_COLD);
	return 0;
}

SHELL_STATIC_SUBCMD_SET_CREATE(mesh_cmds,
	SHELL_CMD(key, NULL, "Show this network's key (run on the gateway)", cmd_key),
	SHELL_CMD_ARG(join, NULL, "Join the gateway's network: atom mesh join <key>", cmd_join, 2,
		      0),
	SHELL_CMD_ARG(dataset, NULL,
		      "Join another network, such as Home Assistant's: atom mesh dataset <hex>",
		      cmd_dataset, 2, 0),
#if defined(CONFIG_OPENTHREAD_COMMISSIONER)
	SHELL_CMD_ARG(adopt, NULL, "Let new boards join this network: atom mesh adopt [seconds]",
		      cmd_adopt, 1, 1),
#endif
	SHELL_CMD(leave, NULL, "Forget this Thread network and restart", cmd_leave),
	SHELL_SUBCMD_SET_END);
SHELL_SUBCMD_ADD((atom), mesh, &mesh_cmds, "Thread network", NULL, 0, 0);

namespace atom {

/* The SDK passes on the device commands it doesn't know. */
bool platformCommand(const std::string &command, std::string &status, std::string &error)
{
	if (command != "adopt") {
		return false;
	}
#if defined(CONFIG_OPENTHREAD_COMMISSIONER)
	if (start_adoption(300)) {
		status = "failed";
		error = "the Thread network is not up";
	} else {
		status = "done";
	}
#else
	status = "unsupported";
	error = "only a Thread gateway adopts boards";
#endif
	return true;
}

} // namespace atom
