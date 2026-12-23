/*
 * Matter for Atom on the nRF52840. The Matter server runs on its own thread
 * beside the sketch, with one dimmable light on endpoint 1 (matter/zap).
 * Matter's thread and the sketch never touch each other's state: Matter's
 * changes wait in atomics until MatterLight::loop() applies them, and the
 * sketch's changes reach Matter as work scheduled on Matter's thread.
 */
#include "AtomMatter.h"

#include "app/matter_init.h"
#include "app/task_executor.h"

#include <app-common/zap-generated/attributes/Accessors.h>
#include <app-common/zap-generated/ids/Attributes.h>
#include <app-common/zap-generated/ids/Clusters.h>
#include <app/ConcreteAttributePath.h>
#include <app/server/Server.h>
#include <platform/PlatformManager.h>
#include <setup_payload/OnboardingCodesUtil.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>

#include <algorithm>
#include <atomic>

LOG_MODULE_REGISTER(app, CONFIG_CHIP_APP_LOG_LEVEL);

using namespace chip;
using namespace chip::app::Clusters;

namespace {

constexpr EndpointId kLightEndpoint = 1;
constexpr int kNone = -1;

/* Set once Matter's stack runs; work scheduled before then would be lost. */
std::atomic<bool> sStarted{false};

/* From Matter's thread to the sketch. */
std::atomic<int> sMatterPower{kNone};
std::atomic<int> sMatterLevel{kNone};
std::atomic<bool> sPaired{false};
std::atomic<bool> sCodesReady{false};
char sCode[32];
char sQr[64];

uint8_t toMatterLevel(int percent)
{
	return static_cast<uint8_t>(std::max(1, std::min(254, (percent * 254 + 50) / 100)));
}

int toPercent(uint8_t level)
{
	return (level * 100 + 127) / 254;
}

void setMatterPower(intptr_t on)
{
	OnOff::Attributes::OnOff::Set(kLightEndpoint, on != 0);
}

void setMatterLevel(intptr_t percent)
{
	LevelControl::Attributes::CurrentLevel::Set(kLightEndpoint, toMatterLevel(percent));
}

void schedule(void (*work)(intptr_t), intptr_t arg = 0)
{
	if (sStarted) {
		DeviceLayer::PlatformMgr().ScheduleWork(work, arg);
	}
}

void refresh(intptr_t)
{
	sPaired = Server::GetInstance().GetFabricTable().FabricCount() > 0;
	if (sCodesReady) {
		return;
	}
	MutableCharSpan code(sCode, sizeof(sCode) - 1);
	MutableCharSpan qr(sQr, sizeof(sQr) - 1);
	const auto flags = RendezvousInformationFlags(RendezvousInformationFlag::kBLE);
	if (GetManualPairingCode(code, flags) == CHIP_NO_ERROR && GetQRCode(qr, flags) == CHIP_NO_ERROR) {
		sCode[code.size()] = '\0';
		sQr[qr.size()] = '\0';
		sCodesReady = true;
	}
}

void matterMain(void *, void *, void *)
{
	CHIP_ERROR err = Nrf::Matter::PrepareServer();
	if (err == CHIP_NO_ERROR) {
		err = Nrf::Matter::StartServer();
	}
	if (err != CHIP_NO_ERROR) {
		LOG_ERR("Matter did not start: %" CHIP_ERROR_FORMAT, err.Format());
		return;
	}
	sStarted = true;
	while (true) {
		Nrf::DispatchNextTask();
	}
}

} // namespace

K_THREAD_DEFINE(matter_thread, 4096, matterMain, NULL, NULL, NULL, 10, 0, 1000);

void MatterPostAttributeChangeCallback(const app::ConcreteAttributePath &path, uint8_t, uint16_t, uint8_t *value)
{
	if (path.mEndpointId != kLightEndpoint) {
		return;
	}
	if (path.mClusterId == OnOff::Id && path.mAttributeId == OnOff::Attributes::OnOff::Id) {
		sMatterPower = *value ? 1 : 0;
	} else if (path.mClusterId == LevelControl::Id &&
		   path.mAttributeId == LevelControl::Attributes::CurrentLevel::Id && *value != 0xFF) {
		sMatterLevel = toPercent(*value);
	}
}

namespace atom {

MatterLight::MatterLight(Light &light)
	: Component("matter"), paired("matter.paired", false), code("matter.code", std::string()),
	  qr("matter.qr", std::string()), light_(light)
{
}

void MatterLight::attach(ComponentHost &host)
{
	host.expose(paired);
	host.expose(code);
	host.expose(qr);
	light_.power.onChange([](bool on) { schedule(setMatterPower, on); });
	light_.level.onChange([](int percent) { schedule(setMatterLevel, percent); });
}

void MatterLight::loop(uint32_t nowMs)
{
	/* Atom's state wins at boot: Matter learns it once its stack runs. */
	if (!synced_ && sStarted) {
		synced_ = true;
		schedule(setMatterPower, light_.isOn());
		schedule(setMatterLevel, light_.level);
	}
	const int power = sMatterPower.exchange(kNone);
	if (power != kNone) {
		light_.set(power == 1);
	}
	const int level = sMatterLevel.exchange(kNone);
	if (level != kNone) {
		light_.level = level;
	}

	if (nowMs - lastCheckMs_ >= 2000) {
		lastCheckMs_ = nowMs;
		schedule(refresh);
		paired = sPaired.load();
		if (sCodesReady && code.get().empty()) {
			code = std::string(sCode);
			qr = std::string(sQr);
		}
	}
}

} // namespace atom
