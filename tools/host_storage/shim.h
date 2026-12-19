#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "esp_err.h"
#include "nvs.h"

struct HostPowerLoss : std::runtime_error {
    explicit HostPowerLoss(const std::string &point) : std::runtime_error(point), point(point) {}
    std::string point;
};

struct HostReboot : std::runtime_error {
    HostReboot() : std::runtime_error("reboot") {}
};

struct HostEvent {
    std::string name;
    long long value;
    std::string text;
};

void hostArmPowerLoss(const std::vector<std::string> &points);
void hostArmFailure(const std::string &point, int count = 1);
void hostClearFaults();

void hostResetNvs();
void hostNvsPutU8(const char *ns, const char *key, uint8_t value);
void hostNvsPutStr(const char *ns, const char *key, const char *value);
void hostNvsPutBlob(const char *ns, const char *key, const void *data, size_t size);
void hostNvsFailNextCommits(int count);
void hostNvsFailCommitsInNamespace(const char *ns, int count);
void hostNvsFailEraseKey(const char *ns, const char *key, int count);
bool hostNvsHas(const char *ns, const char *key);
std::optional<std::vector<uint8_t>> hostNvsGet(const char *ns, const char *key);
std::optional<uint8_t> hostNvsGetU8(const char *ns, const char *key);
std::optional<std::string> hostNvsGetStr(const char *ns, const char *key);
std::vector<std::string> hostNvsKeys(const char *ns);

void hostResetHttp();
void hostSetHttpResponseResult(esp_err_t result);
const std::vector<HostEvent> &hostEvents();
void hostClearEvents();
std::string hostResponseBody();
std::string hostResponseStatus();

void hostAdvanceSeconds(uint32_t seconds);
void hostResetAppState();
void hostSetSdSlotPresent(bool present);
void hostSetSdMountResult(esp_err_t result);
void hostSetSdCardSerial(uint32_t serial);
bool hostFactoryResetCommitted();
int hostFactoryResetCancelCount();
int hostCancelCount();
int hostWifiLoadConfigCount();
int hostWifiStopCount();
int hostBleSuspendCount();
bool hostBootFrozen();

void hostResetEpdFrameProbe();
void hostSetEpdFrameDecodeResult(esp_err_t result);
bool hostEpdFrameDecodeCalled();
const uint8_t *hostEpdFrameDecodePixels();
const uint8_t *hostEpdFrameDecodeCompressed();
bool hostEpdFrameDrawCalled();
const uint8_t *hostEpdFrameDrawRows();

void hostSetHttpResponseStatus(std::string status);
void hostRecordEvent(const std::string &name, long long value = 0, const std::string &text = {});
