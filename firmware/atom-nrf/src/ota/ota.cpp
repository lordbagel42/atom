/*
 * The Atom SDK's staged updates (AtomOTA) on the Argon and Xenon. The image
 * arrives in ota.data frames over the board's own Atom connection (a Xenon
 * has no other way out), lands in external flash at 0x289000, where Device
 * OS stages its own updates, and is checked the way the bootloader will
 * check it.
 *
 * Under the Particle bootloader, installing keeps a copy of the running
 * image next to the new one, then queues the new one in the bootloader's DCT
 * slot (particle_dct.h) and restarts; the bootloader copies it into place. A
 * fallback queues the copy the same way. External flash: 0x000000 Device OS
 * filesystem (the DCT), 0x200000 Device OS's factory and reserved areas,
 * 0x289000 the new image, 0x33D000 the previous image. Both slots hold a
 * whole 720 KB application.
 *
 * Under MCUboot (mcuboot_layout.dtsi), 0x289000 is MCUboot's update slot.
 * Installing asks MCUboot for a test swap, which leaves the running image in
 * the update slot; the new image confirms itself with MCUboot once it boots
 * as far as board init, so an image that crashes before then is swapped back
 * by MCUboot alone. After that Atom's own checks below decide, and a
 * fallback asks MCUboot to swap the previous image back for good.
 */
#include <AtomOTA.h>

#include <ArduinoJson.h>

#include <algorithm>
#include <cstdarg>
#include <cctype>
#include <cstring>
#include <deque>
#include <string>

#include <psa/crypto.h>
#include <zephyr/device.h>
#include <zephyr/drivers/flash.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/settings/settings.h>
#include <zephyr/shell/shell.h>
#include <zephyr/sys/base64.h>
#include <zephyr/sys/byteorder.h>
#include <zephyr/sys/crc.h>
#include <zephyr/sys/reboot.h>

#include "AtomJson.h"
#include "link.h"

/* MCUboot images: on an MCUboot board, or one the installer moves to MCUboot. */
#if defined(CONFIG_BOOTLOADER_MCUBOOT) || defined(CONFIG_ATOM_INSTALL_MCUBOOT)
#define ATOM_MCUBOOT_IMAGES 1
#endif

#include <zephyr/devicetree.h>
#ifdef CONFIG_BOOTLOADER_MCUBOOT
#include <zephyr/dfu/mcuboot.h>
#else
#include "particle_dct.h"
#ifdef CONFIG_ATOM_INSTALL_MCUBOOT
#include "install_mcuboot.h"
#endif

extern "C" {
#include "particle.h"
}
#endif

LOG_MODULE_REGISTER(atom_ota, LOG_LEVEL_INF);

namespace atom {
namespace {

constexpr uint32_t kSector = 4096;
#ifdef ATOM_MCUBOOT_IMAGES
constexpr uint32_t kSlotNew = DT_REG_ADDR(DT_NODELABEL(slot1_partition));
constexpr uint32_t kSlotSize = DT_REG_SIZE(DT_NODELABEL(slot1_partition));
/* MCUboot's trailer (its magic and swap flags) ends the slot. */
constexpr uint32_t kTrailer = 3 * kSector;
constexpr uint32_t kMaxImage = kSlotSize - kTrailer;
/* A swap leaves the image it replaced in the update slot. The installer
 * keeps nothing to go back to, so a fallback finds no image there. */
constexpr uint32_t kSlotPrevious = kSlotNew;
#else
constexpr uint32_t kMaxImage = 0xB4000; /* 0x30000-0xE4000, below the settings */
constexpr uint32_t kSlotNew = 0x289000; /* Device OS's own OTA staging address */
constexpr uint32_t kSlotPrevious = kSlotNew + kMaxImage;
#endif
#ifdef CONFIG_BOOTLOADER_MCUBOOT
constexpr uint32_t kAppStart = DT_REG_ADDR(DT_NODELABEL(slot0_partition));
constexpr const char *kNotInstalled = "MCUboot did not install the new image, or swapped it back";
#else
constexpr uint32_t kAppStart = 0x30000;
constexpr uint32_t kInfoOffset = 0x200; /* module_info_t, after the vectors */
#ifdef CONFIG_ATOM_INSTALL_MCUBOOT
constexpr const char *kNotInstalled = "MCUboot did not start the new image";
#else
constexpr const char *kNotInstalled = "the bootloader did not install the new image";
#endif
#endif

/* A chunk's base64 must fit the boards' 2 KB frame buffers, wrapped in a
 * node.frame on its way through a gateway. */
constexpr uint32_t kChunk = 1024;
/* Requests in flight. Each answer is a ~1.4 KB frame held in the 32 KB
 * malloc arena until step() takes it, so the window stays small; nodes ask
 * for one at a time through their gateway. */
constexpr uint32_t kWindow = IS_ENABLED(CONFIG_ATOM_CONNECT_NODE) ? 1 : 2;
constexpr uint32_t kRetryMs = 10000;
constexpr uint32_t kTimeoutMs = 60000;
constexpr uint32_t kProgressIntervalMs = 1000;
constexpr int kProgressStepPct = 10;
/* An image that keeps restarting before the sketch calls begin() never
 * reaches checkBoot(); fall back from board init after this many boots. */
constexpr uint8_t kEarlyMaxBoots = 6;
/* An unconfirmed image that keeps running but never reaches Atom (stuck in
 * setup(), never calls begin() or loop()) falls back once this passes. The
 * SDK moves it to its otaConfirmTimeoutMs at begin(). */
constexpr uint32_t kDefaultConfirmDeadlineMs = 5 * 60 * 1000 + 30 * 1000;

const struct device *const ext = DEVICE_DT_GET(DT_NODELABEL(mx25l32));

/* --- settings under atom-ota/ --- */

constexpr const char *kStagedDeployment = "atom-ota/st_dep";
constexpr const char *kStagedVersion = "atom-ota/st_ver";
constexpr const char *kStagedSha = "atom-ota/st_sha";
constexpr const char *kStagedSize = "atom-ota/st_size";
constexpr const char *kStagedForce = "atom-ota/st_force";
/* The installed image that has not reached Atom yet, and the one before it. */
constexpr const char *kUnconfirmedDeployment = "atom-ota/uc_dep";
constexpr const char *kUnconfirmedBoots = "atom-ota/uc_boots";
constexpr const char *kUnconfirmedCrc = "atom-ota/uc_crc";
constexpr const char *kPreviousCrc = "atom-ota/uc_pcrc";
constexpr const char *kPreviousSize = "atom-ota/uc_psize";
constexpr const char *kRollbackDeployment = "atom-ota/rb_dep";
constexpr const char *kRollbackError = "atom-ota/rb_err";
constexpr const char *kLastRolledBack = "atom-ota/rb_last";

/* The sketch's CLI stream; arduino::Stream has no printf. */
__attribute__((format(printf, 2, 3))) void logf(Stream *out, const char *fmt, ...)
{
	char line[128];
	va_list args;
	va_start(args, fmt);
	vsnprintf(line, sizeof(line), fmt, args);
	va_end(args);
	out->print(line);
}

bool load_raw(const char *name, std::string &out)
{
	struct Ctx {
		std::string *out;
		bool found;
	} ctx = {&out, false};
	settings_load_subtree_direct(
		name,
		[](const char *key, size_t len, settings_read_cb read, void *cb_arg,
		   void *param) -> int {
			auto *c = static_cast<Ctx *>(param);
			if (key && *key) {
				return 0;
			}
			c->out->resize(len);
			c->found = read(cb_arg, c->out->data(), len) == (ssize_t)len;
			return 0;
		},
		&ctx);
	return ctx.found;
}

template <typename T> bool load(const char *name, T &out)
{
	std::string raw;
	if (!load_raw(name, raw) || raw.size() != sizeof(T)) {
		return false;
	}
	memcpy(&out, raw.data(), sizeof(T));
	return true;
}

template <typename T> void save(const char *name, const T &value)
{
	settings_save_one(name, &value, sizeof(T));
}

void save_string(const char *name, const std::string &value)
{
	settings_save_one(name, value.data(), value.size());
}

void forget(std::initializer_list<const char *> names)
{
	for (const char *name : names) {
		settings_delete(name);
	}
}

void forget_unconfirmed()
{
	/* The deployment first: without it the rest means nothing. */
	forget({kUnconfirmedDeployment, kUnconfirmedBoots, kUnconfirmedCrc, kPreviousCrc,
		kPreviousSize});
}

void save_rollback_report(int64_t deployment, const std::string &reason)
{
	save_string(kRollbackError, "rolled back: " + reason);
	save(kRollbackDeployment, deployment);
	save(kLastRolledBack, deployment);
}

/* --- images --- */

std::string sha256_hex(const uint8_t digest[32])
{
	static const char kHex[] = "0123456789abcdef";
	std::string out;
	for (int i = 0; i < 32; i++) {
		out += kHex[digest[i] >> 4];
		out += kHex[digest[i] & 15];
	}
	return out;
}

std::string slot_sha256(uint32_t slot, uint32_t size)
{
	psa_crypto_init();
	psa_hash_operation_t op = PSA_HASH_OPERATION_INIT;
	if (psa_hash_setup(&op, PSA_ALG_SHA_256) != PSA_SUCCESS) {
		return {};
	}
	uint8_t buf[256];
	for (uint32_t off = 0; off < size; off += sizeof(buf)) {
		const uint32_t n = std::min<uint32_t>(sizeof(buf), size - off);
		if (flash_read(ext, slot + off, buf, n) || psa_hash_update(&op, buf, n)) {
			psa_hash_abort(&op);
			return {};
		}
	}
	uint8_t digest[32];
	size_t len;
	if (psa_hash_finish(&op, digest, sizeof(digest), &len) != PSA_SUCCESS) {
		return {};
	}
	return sha256_hex(digest);
}

std::string lower(std::string s)
{
	std::transform(s.begin(), s.end(), s.begin(), ::tolower);
	return s;
}

#ifdef ATOM_MCUBOOT_IMAGES

struct ImageHeader {
	uint32_t magic;
	uint32_t load_addr;
	uint16_t hdr_size;
	uint16_t protect_tlv_size;
	uint32_t img_size;
	uint32_t flags;
	uint8_t major;
	uint8_t minor;
	uint16_t revision;
	uint32_t build;
	uint32_t pad;
};
constexpr uint32_t kImageMagic = 0x96f3b83d;
constexpr uint32_t kImageRomFixed = 0x100;
constexpr uint16_t kTlvInfoMagic = 0x6907;
constexpr uint32_t kSlot0 = DT_REG_ADDR(DT_NODELABEL(slot0_partition));

/* The image's length through its signature TLVs, or 0 when there is no
 * MCUboot image. */
template <typename Read> uint32_t image_length(Read read)
{
	ImageHeader h;
	uint16_t info[2]; /* magic, length of the TLVs including this */
	if (read(0, &h, sizeof(h)) || h.magic != kImageMagic) {
		return 0;
	}
	const uint32_t tlvs = h.hdr_size + h.img_size + h.protect_tlv_size;
	if (tlvs > kMaxImage || read(tlvs, info, sizeof(info)) || info[0] != kTlvInfoMagic) {
		return 0;
	}
	return tlvs + info[1];
}

uint32_t slot_length(uint32_t slot)
{
	return image_length(
		[slot](uint32_t off, void *buf, size_t n) { return flash_read(ext, slot + off, buf, n); });
}

uint32_t image_crc(uint32_t slot, uint32_t size)
{
	uint8_t buf[256];
	uint32_t crc = 0;
	for (uint32_t off = 0; off < size; off += sizeof(buf)) {
		const uint32_t n = std::min<uint32_t>(sizeof(buf), size - off);
		if (flash_read(ext, slot + off, buf, n)) {
			return 0;
		}
		crc = crc32_ieee_update(crc, buf, n);
	}
	return crc;
}

/* MCUboot checks the signature itself and leaves an image it refuses where
 * it is, which atom_ota_boot() reports. */
bool check_image(uint32_t slot, uint32_t size, std::string &error)
{
	if (size > kMaxImage) {
		error = "image size " + std::to_string(size) + " does not fit the update slot";
		return false;
	}
	const uint32_t length = slot_length(slot);
	if (length == 0 || length > size) {
		error = "not a signed MCUboot image";
		return false;
	}
	/* imgtool --rom-fixed (mcuboot.conf): an image for another layout
	 * would boot into the wrong addresses. */
	ImageHeader h;
	if (flash_read(ext, slot, &h, sizeof(h)) || !(h.flags & kImageRomFixed) ||
	    h.load_addr != kSlot0) {
		error = "image is not built for this board's slot 0";
		return false;
	}
	return true;
}

#else

struct ImageInfo {
	uint32_t start;
	uint32_t end;
	uint8_t reserved;
	uint8_t flags;
	uint16_t version;
	uint16_t platform;
	uint8_t function;
	uint8_t index;
};

uint32_t image_crc(uint32_t slot, uint32_t size)
{
	uint8_t crc[4];
	return flash_read(ext, slot + size - 4, crc, sizeof(crc)) ? 0 : sys_get_be32(crc);
}

/* What the bootloader checks before it erases anything, so it never
 * refuses an image this passed: platform, start address, function and the
 * CRC over the image. */
bool check_image(uint32_t slot, uint32_t size, std::string &error)
{
	if (size < kInfoOffset + sizeof(ImageInfo) + 4 || size > kMaxImage) {
		error = "image size " + std::to_string(size) + " does not fit the application area";
		return false;
	}
	ImageInfo info;
	if (flash_read(ext, slot + kInfoOffset, &info, sizeof(info))) {
		error = "cannot read external flash";
		return false;
	}
	if (info.platform != PARTICLE_PLATFORM_ID) {
		error = "image is for Particle platform " + std::to_string(info.platform) +
			", this board is " + std::to_string(PARTICLE_PLATFORM_ID);
		return false;
	}
	if (info.start != kAppStart || info.end - info.start + 4 != size || info.function != 3 ||
	    info.flags != 0) {
		error = "not an Atom image for the Particle bootloader";
		return false;
	}
	uint8_t buf[256];
	uint32_t crc = 0;
	for (uint32_t off = 0; off < size - 4; off += sizeof(buf)) {
		const uint32_t n = std::min<uint32_t>(sizeof(buf), size - 4 - off);
		if (flash_read(ext, slot + off, buf, n)) {
			error = "cannot read external flash";
			return false;
		}
		crc = crc32_ieee_update(crc, buf, n);
	}
	if (crc != image_crc(slot, size)) {
		error = "image CRC does not match";
		return false;
	}
	return true;
}

#endif

#ifdef CONFIG_BOOTLOADER_MCUBOOT

/* The running image's length and CRC, which identifies it. */
uint32_t running_size()
{
	return image_length([](uint32_t off, void *buf, size_t n) {
		memcpy(buf, reinterpret_cast<const void *>(kAppStart + off), n);
		return 0;
	});
}

uint32_t running_crc()
{
	return crc32_ieee(reinterpret_cast<const uint8_t *>(kAppStart), running_size());
}

/* The swap keeps the running image in the update slot. */
bool keep_running_image(std::string &)
{
	return true;
}

/* A test swap reverts unless the new image confirms itself; a permanent
 * one stays. */
bool queue_image(uint32_t, uint32_t, bool test, std::string &error)
{
	int err = flash_erase(ext, kSlotNew + kSlotSize - kTrailer, kTrailer);
	if (!err) {
		err = boot_request_upgrade(test ? BOOT_UPGRADE_TEST : BOOT_UPGRADE_PERMANENT);
	}
	error = "cannot request the swap from MCUboot (" + std::to_string(err) + ")";
	return err == 0;
}
#else

#ifdef ATOM_MCUBOOT_IMAGES
struct ImageInfo {
	uint32_t start;
	uint32_t end;
	uint8_t reserved;
	uint8_t flags;
	uint16_t version;
	uint16_t platform;
	uint8_t function;
	uint8_t index;
};

#endif

/* The running image's size (with its CRC) and CRC, which identifies it. */
uint32_t running_size()
{
	const auto *info = reinterpret_cast<const ImageInfo *>(kAppStart + kInfoOffset);
	return info->end - kAppStart + 4;
}

uint32_t running_crc()
{
	return sys_get_be32(reinterpret_cast<const uint8_t *>(kAppStart + running_size() - 4));
}

#ifdef CONFIG_ATOM_INSTALL_MCUBOOT

/* Nothing to keep: the swap replaces the Particle bootloader for good. */
bool keep_running_image(std::string &)
{
	return true;
}

/* Installing replaces the bootloader and restarts; a fallback has nothing
 * to go back to. */
bool queue_image(uint32_t, uint32_t size, bool test, std::string &error)
{
	if (!test) {
		error = "no previous image after moving to MCUboot";
		return false;
	}
	return install_mcuboot(size, error);
}

#else

/* Copies the running image into the previous-image slot, unless it is
 * already there. Takes about 10 s when it copies. */
bool keep_running_image(std::string &error)
{
	const uint32_t size = running_size();
	if (size > kMaxImage) {
		error = "the running image has no valid module header";
		return false;
	}
	std::string ignored;
	if (image_crc(kSlotPrevious, size) == running_crc() &&
	    check_image(kSlotPrevious, size, ignored)) {
		return true;
	}
	LOG_INF("keeping the running image (%u bytes) for a fallback", size);
	if (flash_erase(ext, kSlotPrevious, ROUND_UP(size, kSector))) {
		error = "cannot erase external flash";
		return false;
	}
	uint8_t buf[256];
	for (uint32_t off = 0; off < size; off += sizeof(buf)) {
		const uint32_t n = std::min<uint32_t>(sizeof(buf), size - off);
		memcpy(buf, reinterpret_cast<const void *>(kAppStart + off), n);
		if (flash_write(ext, kSlotPrevious + off, buf, n)) {
			error = "cannot copy the running image to external flash";
			return false;
		}
	}
	if (!check_image(kSlotPrevious, size, error)) {
		error = "copy of the running image: " + error;
		return false;
	}
	return true;
}

/* Whether the bootloader's update slot holds this image, for when
 * queue_update() fails after its write may already have committed. */
bool queued(uint32_t source, uint32_t length)
{
	particle_dct::Module slots[particle_dct::kSlots];
	return particle_dct::read_modules(slots) == 0 && slots[1].magic == 0xABCD &&
	       slots[1].source == source && slots[1].length == length;
}

bool queue_image(uint32_t slot, uint32_t size, bool, std::string &error)
{
	int err = particle_dct::queue_update(slot, size);
	error = "cannot queue the update with the bootloader (" + std::to_string(err) + ")";
	return !err || queued(slot, size);
}

#endif
#endif

/* --- boot state, settled in board init before the sketch runs --- */

bool unconfirmed;
int64_t unconfirmed_deployment;
uint8_t unconfirmed_boots;

bool fall_back(const std::string &reason)
{
	int64_t deployment = 0;
	uint32_t previous_crc = 0, previous_size = 0;
	load(kUnconfirmedDeployment, deployment);
	load(kPreviousCrc, previous_crc);
	load(kPreviousSize, previous_size);

	std::string error;
	if (previous_size == 0 || image_crc(kSlotPrevious, previous_size) != previous_crc ||
	    !check_image(kSlotPrevious, previous_size, error)) {
		LOG_ERR("no previous image to fall back to: %s", error.c_str());
		return false;
	}
	/* The report first, so a power cut after queueing still explains the
	 * fallback; the unconfirmed record stays until the fallback is queued. */
	save_string(kRollbackError, "rolled back: " + reason);
	save(kRollbackDeployment, deployment);
	if (!queue_image(kSlotPrevious, previous_size, false, error)) {
		LOG_ERR("cannot queue the previous image: %s", error.c_str());
		forget({kRollbackDeployment, kRollbackError});
		return false;
	}
	save(kLastRolledBack, deployment);
	forget_unconfirmed();
	unconfirmed = false;
	return true;
}

/* --- download --- */

K_MUTEX_DEFINE(rx_lock);
/* One decoded chunk, used only on the sketch's thread. */
uint8_t chunk[kChunk];
std::deque<std::string> rx;
int64_t receiving; /* deployment being downloaded, 0 when none */

} // namespace

/* Frames arrive on the uplink's thread; step() parses them on the sketch's. */
void link::ota_data(const std::string &frame)
{
	k_mutex_lock(&rx_lock, K_FOREVER);
	if (receiving != 0 && rx.size() < kWindow + 1) {
		rx.push_back(frame);
	}
	k_mutex_unlock(&rx_lock);
}

struct AtomOTA::Download::Impl {
	State state = State::Idle;
	std::string error;
	StagedUpdate staged;
	OtaUpdate update;
	OtaProgressCallback onProgress;
	Stream *log = nullptr;
	psa_hash_operation_t hash = PSA_HASH_OPERATION_INIT;
	uint32_t size = 0;
	uint32_t written = 0;   /* bytes in flash, from the start */
	uint32_t requested = 0; /* next offset to ask for */
	uint32_t erased = 0;
	uint32_t lastDataMs = 0;
	uint32_t lastRequestMs = 0;
	uint32_t lastProgressMs = 0;
	uint32_t lastStepMs = 0;
	int lastReportedPct = 0;

	~Impl()
	{
		psa_hash_abort(&hash);
		k_mutex_lock(&rx_lock, K_FOREVER);
		receiving = 0;
		rx.clear();
		k_mutex_unlock(&rx_lock);
	}

	void emit(const char *status, int pct, const std::string &err = "")
	{
		if (!onProgress) {
			return;
		}
		OtaProgress p;
		p.deploymentId = update.deploymentId;
		p.version = update.version;
		p.status = status;
		p.progress = pct;
		p.error = err;
		onProgress(p);
	}

	State fail(const std::string &reason)
	{
		error = reason;
		state = State::Failed;
		if (log) {
			log->print(F("[Atom][OTA] Failed: "));
			log->println(reason.c_str());
		}
		emit("failed", lastReportedPct, reason);
		return state;
	}

	State finish()
	{
		uint8_t digest[32];
		size_t len;
		if (psa_hash_finish(&hash, digest, sizeof(digest), &len) != PSA_SUCCESS) {
			return fail("cannot hash the image");
		}
		const std::string computed = sha256_hex(digest);
		if (!update.sha256.empty() && computed != lower(update.sha256)) {
			lastReportedPct = 100;
			return fail("sha256 mismatch");
		}
		std::string reason;
		if (!check_image(kSlotNew, size, reason)) {
			return fail("invalid firmware image: " + reason);
		}
		staged.deploymentId = update.deploymentId;
		staged.version = update.version;
		staged.sha256 = computed;
		staged.partition = "external flash";
		staged.sizeBytes = size;
		staged.force = update.force;
		state = State::Done;
		if (log) {
			logf(log, "[Atom][OTA] Staged %u bytes in external flash (sha256=%s).\n",
				    (unsigned)size, computed.c_str());
		}
		return state;
	}

	/* One ota.data frame; false when the download must stop. */
	bool take(const std::string &text)
	{
		JsonDocument doc;
		if (parseJson(doc, text.c_str()) != DeserializationError::Ok ||
		    (doc["deployment_id"] | (int64_t)0) != update.deploymentId) {
			return true;
		}
		if (const char *err = doc["error"]) {
			fail(err);
			return false;
		}
		const int64_t total = doc["size"] | (int64_t)0;
		if (size == 0 && total > 0) {
			if (total > kMaxImage) {
				fail("firmware larger than the OTA slot");
				return false;
			}
			size = total;
		}
		if ((doc["offset"] | (int64_t)-1) != (int64_t)written) {
			return true; /* answer to a request since repeated */
		}
		const char *b64 = doc["data"] | "";
		size_t n = 0;
		if (base64_decode(chunk, sizeof(chunk), &n,
				  reinterpret_cast<const uint8_t *>(b64), strlen(b64)) ||
		    n == 0 || written + n > size) {
			fail("bad image chunk at offset " + std::to_string(written));
			return false;
		}
		while (erased < written + n) {
			if (flash_erase(ext, kSlotNew + erased, kSector)) {
				fail("cannot erase external flash");
				return false;
			}
			erased += kSector;
		}
		if (flash_write(ext, kSlotNew + written, chunk, n) ||
		    psa_hash_update(&hash, chunk, n) != PSA_SUCCESS) {
			fail("cannot write external flash");
			return false;
		}
		written += n;
		lastDataMs = millis();
		return true;
	}

	void report()
	{
		const int pct = size ? std::min<int>(99, (uint64_t)written * 100 / size) : 0;
		const uint32_t now = millis();
		if (pct >= lastReportedPct + kProgressStepPct ||
		    now - lastProgressMs >= kProgressIntervalMs) {
			lastReportedPct = pct;
			lastProgressMs = now;
			if (log) {
				logf(log, "[Atom][OTA] Downloading: %d%% (%u / %u bytes)\n", pct,
					    (unsigned)written, (unsigned)size);
			}
			emit("downloading", pct);
		}
	}

	void request()
	{
		const uint32_t now = millis();
		if (now - lastDataMs >= kRetryMs && now - lastRequestMs >= kRetryMs) {
			requested = written; /* lost on a reconnect: ask again */
		}
		const uint32_t limit = size ? size : kChunk;
		while (requested < limit && requested - written < kWindow * kChunk) {
			JsonDocument doc;
			doc["type"] = "ota.chunk";
			doc["deployment_id"] = update.deploymentId;
			doc["offset"] = requested;
			doc["length"] = kChunk;
			if (!link::send(toJson(doc))) {
				return;
			}
			requested += kChunk;
			lastRequestMs = now;
		}
	}
};

AtomOTA::Download::Download() = default;
AtomOTA::Download::~Download() = default;

bool AtomOTA::Download::start(const OtaUpdate &update, const std::string &, const std::string &,
			      OtaProgressCallback onProgress, Stream *logStream)
{
	impl_.reset(new Impl());
	Impl &d = *impl_;
	d.update = update;
	d.onProgress = std::move(onProgress);
	d.log = logStream;
	d.state = State::Running;
	d.size = update.sizeBytes > 0 ? update.sizeBytes : 0;
	d.lastDataMs = d.lastProgressMs = d.lastStepMs = millis();

	if (logStream) {
		logf(logStream, "[Atom][OTA] Downloading v%s over the Atom connection\n",
				  update.version.c_str());
	}
	d.emit("downloading", 0);
	if (!device_is_ready(ext)) {
		d.fail("external flash not ready");
		return false;
	}
	if (update.sizeBytes > (int64_t)kMaxImage) {
		d.fail("firmware larger than the OTA slot");
		return false;
	}
	psa_crypto_init();
	if (psa_hash_setup(&d.hash, PSA_ALG_SHA_256) != PSA_SUCCESS) {
		d.fail("cannot hash the image");
		return false;
	}
	k_mutex_lock(&rx_lock, K_FOREVER);
	rx.clear();
	receiving = update.deploymentId;
	k_mutex_unlock(&rx_lock);
	d.request();
	return true;
}

AtomOTA::Download::State AtomOTA::Download::step()
{
	if (!impl_) {
		return State::Idle;
	}
	Impl &d = *impl_;
	if (d.state != State::Running) {
		return d.state;
	}
	/* loop() skips step() while the board is offline; that time does not
	 * count against the download, which asks again once it is back. */
	const uint32_t now = millis();
	if (now - d.lastStepMs >= kRetryMs) {
		d.lastDataMs = now;
		d.requested = d.written;
	}
	d.lastStepMs = now;
	std::deque<std::string> frames;
	k_mutex_lock(&rx_lock, K_FOREVER);
	frames.swap(rx);
	k_mutex_unlock(&rx_lock);
	for (const auto &frame : frames) {
		if (!d.take(frame)) {
			return d.state;
		}
	}
	if (d.size && d.written == d.size) {
		return d.finish();
	}
	if (millis() - d.lastDataMs >= kTimeoutMs) {
		return d.fail("download timed out");
	}
	if (!frames.empty()) {
		d.report();
	}
	d.request();
	return d.state;
}

const std::string &AtomOTA::Download::error() const
{
	static const std::string none;
	return impl_ ? impl_->error : none;
}

const StagedUpdate &AtomOTA::Download::staged() const
{
	static const StagedUpdate none;
	return impl_ ? impl_->staged : none;
}

void AtomOTA::Download::reset()
{
	impl_.reset();
}

bool AtomOTA::loadStaged(StagedUpdate &out)
{
	int64_t deployment = 0;
	if (!load(kStagedDeployment, deployment)) {
		return false;
	}
	uint8_t force = 0;
	out.deploymentId = deployment;
	load_raw(kStagedVersion, out.version);
	load_raw(kStagedSha, out.sha256);
	load(kStagedSize, out.sizeBytes);
	load(kStagedForce, force);
	out.force = force;
	out.partition = "external flash";
	return true;
}

void AtomOTA::saveStaged(const StagedUpdate &staged)
{
	save_string(kStagedVersion, staged.version);
	save_string(kStagedSha, staged.sha256);
	save(kStagedSize, staged.sizeBytes);
	save(kStagedForce, (uint8_t)staged.force);
	/* Written last: its presence marks a complete record. */
	save(kStagedDeployment, staged.deploymentId);
}

void AtomOTA::clearStaged()
{
	forget({kStagedDeployment, kStagedVersion, kStagedSha, kStagedSize, kStagedForce});
}

bool AtomOTA::verifyStaged(const StagedUpdate &staged)
{
	std::string error;
	return staged.sizeBytes > 0 && check_image(kSlotNew, staged.sizeBytes, error) &&
	       slot_sha256(kSlotNew, staged.sizeBytes) == lower(staged.sha256);
}

bool AtomOTA::installStaged(const StagedUpdate &staged, std::string &error)
{
	if (!check_image(kSlotNew, staged.sizeBytes, error)) {
		error = "staged image: " + error;
		return false;
	}
	if (!keep_running_image(error)) {
		return false;
	}
	save(kUnconfirmedBoots, (uint8_t)0);
	save(kUnconfirmedCrc, image_crc(kSlotNew, staged.sizeBytes));
	save(kPreviousCrc, running_crc());
	save(kPreviousSize, running_size());
	save(kUnconfirmedDeployment, staged.deploymentId);

	/* Before queueing: the installer does not return when it succeeds. */
	clearStaged();
	if (!queue_image(kSlotNew, staged.sizeBytes, true, error)) {
		forget_unconfirmed();
		return false;
	}
	return true;
}

BootCheck AtomOTA::checkBoot(uint8_t maxUnconfirmedBoots)
{
	BootCheck result;
	result.unconfirmed = unconfirmed;
	result.deploymentId = unconfirmed_deployment;
	if (unconfirmed && unconfirmed_boots > maxUnconfirmedBoots) {
		result.fallBack = true;
		result.reason = "not confirmed after " + std::to_string(maxUnconfirmedBoots) + " boots";
	}
	return result;
}

void AtomOTA::confirmImage()
{
	if (unconfirmed) {
		forget_unconfirmed();
		unconfirmed = false;
	}
}

namespace {
atomic_t confirm_deadline_ms = ATOMIC_INIT(kDefaultConfirmDeadlineMs);

/* Above the sketch's main thread (priority 14), so a sketch spinning in
 * setup() cannot starve it. Started only for an unconfirmed image. */
void confirm_guard(void *, void *, void *)
{
	while (unconfirmed) {
		k_sleep(K_SECONDS(1));
		const uint32_t deadline = atomic_get(&confirm_deadline_ms);
		if (!unconfirmed || k_uptime_get() < deadline) {
			continue;
		}
		const std::string reason = "did not reach Atom within " +
					   std::to_string(deadline / 1000) + " s of boot";
		LOG_ERR("%s; falling back to the previous firmware", reason.c_str());
		if (fall_back(reason)) {
			sys_reboot(SYS_REBOOT_COLD);
		}
		LOG_ERR("no previous firmware to fall back to; keeping this one");
		forget_unconfirmed();
		unconfirmed = false;
	}
}

K_THREAD_DEFINE(atom_ota_guard, 3072, confirm_guard, nullptr, nullptr, nullptr,
		K_PRIO_PREEMPT(5), 0, SYS_FOREVER_MS);
} // namespace

void AtomOTA::setConfirmDeadline(uint32_t msSinceBoot)
{
	atomic_set(&confirm_deadline_ms, msSinceBoot);
}

bool AtomOTA::fallBack(const std::string &reason)
{
	return fall_back(reason);
}

bool AtomOTA::loadRollbackReport(int64_t &deploymentId, std::string &error)
{
	if (!load(kRollbackDeployment, deploymentId)) {
		return false;
	}
	if (!load_raw(kRollbackError, error)) {
		error = "rolled back";
	}
	return true;
}

void AtomOTA::clearRollbackReport()
{
	forget({kRollbackDeployment, kRollbackError});
}

int64_t AtomOTA::lastRolledBack()
{
	int64_t deployment = 0;
	load(kLastRolledBack, deployment);
	return deployment;
}

} // namespace atom

using namespace atom;

/* Counts boots of an image installed from Atom until it reaches Atom, and
 * notices when the bootloader did not install it. Runs after settings load,
 * before the sketch. */
extern "C" void atom_ota_boot(void)
{
#ifdef CONFIG_BOOTLOADER_MCUBOOT
	/* Booting this far confirms a test swap; Atom's checks take over. */
	if (!boot_is_img_confirmed()) {
		int err = boot_write_img_confirmed();
		LOG_INF("confirmed the new image with MCUboot (%d)", err);
	}
#endif
	int64_t deployment = 0;
	if (!load(kUnconfirmedDeployment, deployment)) {
		return;
	}
	uint32_t expected = 0, previous = 0;
	uint8_t boots = 0;
	load(kUnconfirmedCrc, expected);
	load(kPreviousCrc, previous);
	load(kUnconfirmedBoots, boots);
	const uint32_t running = running_crc();

	if (running == expected) {
		boots++;
		save(kUnconfirmedBoots, boots);
		unconfirmed = true;
		unconfirmed_deployment = deployment;
		unconfirmed_boots = boots;
		LOG_INF("new firmware from deployment %lld, boot %u until it reaches Atom",
			(long long)deployment, boots);
		k_thread_start(atom_ota_guard);
		if (boots > kEarlyMaxBoots &&
		    fall_back("restarted " + std::to_string(kEarlyMaxBoots) +
			      " times before it reached Atom")) {
			LOG_ERR("falling back to the previous firmware");
			sys_reboot(SYS_REBOOT_COLD);
		}
		return;
	}
	int64_t reported = 0;
	if (running == previous && load(kRollbackDeployment, reported) && reported == deployment) {
		/* A fallback cut short after it was queued. */
		save(kLastRolledBack, reported);
	} else if (running == previous) {
		LOG_ERR("%s (deployment %lld)", kNotInstalled, (long long)deployment);
		save_rollback_report(deployment, kNotInstalled);
	}
	forget_unconfirmed();
}

static int cmd_ota(const struct shell *sh, size_t argc, char **argv)
{
#ifdef CONFIG_BOOTLOADER_MCUBOOT
	static const char *const kSwap[] = {"?", "none", "test", "permanent", "revert"};
	const int swap = mcuboot_swap_type();
	shell_print(sh, "MCUboot: next swap %s, running image %s",
		    swap >= 1 && swap <= 4 ? kSwap[swap] : kSwap[0],
		    boot_is_img_confirmed() ? "confirmed" : "unconfirmed");
	shell_print(sh, "running: %u bytes, crc %08x", running_size(), running_crc());
	const uint32_t length = slot_length(kSlotNew);
	shell_print(sh, "update slot: %u bytes, crc %08x", length, image_crc(kSlotNew, length));
#else
	uint32_t block_size = 0, block_count = 0, version = 0;
	int err = particle_dct::superblock(&block_size, &block_count, &version);
	if (err) {
		shell_print(sh, "Particle filesystem: not found (%d)", err);
	} else {
		shell_print(sh, "Particle filesystem: %u blocks of %u, version %u.%u", block_count,
			    block_size, version >> 16, version & 0xffff);
	}
	particle_dct::Module slots[particle_dct::kSlots];
	err = particle_dct::read_modules(slots);
	if (err) {
		shell_print(sh, "DCT: unreadable (%d)", err);
	} else {
		for (int i = 0; i < particle_dct::kSlots; i++) {
			const auto &m = slots[i];
			shell_print(sh, "  slot %d: magic %04x %u:%06x -> %u:%06x, %u bytes, flags %02x fn %u",
				    i, m.magic, m.source_device, m.source, m.destination_device,
				    m.destination, m.length, m.flags, m.function);
		}
	}
	shell_print(sh, "running: %u bytes, crc %08x", running_size(), running_crc());
	shell_print(sh, "previous slot: crc %08x", image_crc(kSlotPrevious, running_size()));
#endif

	StagedUpdate staged;
	if (AtomOTA::loadStaged(staged)) {
		shell_print(sh, "staged: deployment %lld, v%s, %u bytes", (long long)staged.deploymentId,
			    staged.version.c_str(), staged.sizeBytes);
	}
	if (unconfirmed) {
		shell_print(sh, "unconfirmed: deployment %lld, boot %u",
			    (long long)unconfirmed_deployment, unconfirmed_boots);
	}
	return 0;
}

SHELL_SUBCMD_ADD((atom), ota, NULL, "Show OTA state: bootloader slots, staged and running images",
		 cmd_ota, 1, 0);
