#include "version_telemetry.h"

#include <esp_app_desc.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_random.h>
#include <esp_secure_boot.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <cubee_version.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <memory>
#include <new>
#include "product.h"

namespace cubee {
namespace {
constexpr char kTag[] = "CubeeVersion";
constexpr int64_t kRetryUs = 1000000;

// 二进制标识转为小写十六进制；这里只编码已有元数据或实际产物摘要。
std::string Hex(const uint8_t* bytes, size_t size) {
    constexpr char kDigits[] = "0123456789abcdef";
    std::string text(size * 2, '0');
    for (size_t i = 0; i < size; ++i) {
        text[i * 2] = kDigits[bytes[i] >> 4];
        text[i * 2 + 1] = kDigits[bytes[i] & 15];
    }
    return text;
}

// 启动原因只反映 SDK 返回的实际复位事实，不把所有软件复位标成 OTA。
const char* BootReason() {
    switch (esp_reset_reason()) {
        case ESP_RST_POWERON:
            return "POWERON";
        case ESP_RST_EXT:
            return "EXTERNAL_RESET";
        case ESP_RST_SW:
            return "SOFTWARE_RESET";
        case ESP_RST_PANIC:
            return "PANIC";
        case ESP_RST_INT_WDT:
            return "INTERRUPT_WATCHDOG";
        case ESP_RST_TASK_WDT:
            return "TASK_WATCHDOG";
        case ESP_RST_WDT:
            return "WATCHDOG";
        case ESP_RST_DEEPSLEEP:
            return "DEEP_SLEEP";
        case ESP_RST_BROWNOUT:
            return "BROWNOUT";
        case ESP_RST_SDIO:
            return "SDIO_RESET";
        case ESP_RST_USB:
            return "USB_RESET";
        case ESP_RST_JTAG:
            return "JTAG_RESET";
        case ESP_RST_EFUSE:
            return "EFUSE_ERROR";
        case ESP_RST_PWR_GLITCH:
            return "POWER_GLITCH";
        case ESP_RST_CPU_LOCKUP:
            return "CPU_LOCKUP";
        default:
            return "UNKNOWN";
    }
}

// ELF 标识有 64 个十六进制字符，不能截断写入 SDK 的 64 字节字段。
const std::string& BuildId() {
    const auto* desc = esp_app_get_description();
    static const auto id = Hex(desc->app_elf_sha256, sizeof(desc->app_elf_sha256));
    return id;
}

// OTA 未启动时仍需报告版本。摘要读取失败可以省略 sha256，不能中断语音。
const cubee_version_t& Installed() {
    static const auto snapshot = [] {
        cubee_version_t info{};
        if (!cubee_version_init(&info, kHardwareModel, kChipModel, true)) {
            ESP_LOGW(kTag, "PACKAGE_HASH_UNAVAILABLE sha256=omitted");
            if (!cubee_version_init(&info, kHardwareModel, kChipModel, false)) {
                // 运行分区不可读时 SDK 无法建立快照，只使用内存中的描述与实际复位信息。
                std::strcpy(info.model, kHardwareModel);
                std::strcpy(info.chip, kChipModel);
                const auto* desc = esp_app_get_description();
                std::memcpy(info.version, desc->version, sizeof(info.version) - 1);
                info.secure_boot = esp_secure_boot_enabled();
                std::array<uint8_t, 16> random{};
                esp_fill_random(random.data(), random.size());
                random[6] = (random[6] & 15) | 0x40;
                random[8] = (random[8] & 63) | 0x80;
                const auto hex = Hex(random.data(), random.size());
                std::snprintf(info.boot_id, sizeof(info.boot_id), "%.8s-%.4s-%.4s-%.4s-%.12s",
                              hex.data(), hex.data() + 8, hex.data() + 12, hex.data() + 16,
                              hex.data() + 20);
            }
        }
        std::snprintf(info.boot_reason, sizeof(info.boot_reason), "%s", BootReason());
        ESP_LOGI(kTag, "BOOT_FACT bootId=%s bootReason=%s buildId=%s version=%s appSlot=%s",
                 info.boot_id, info.boot_reason, BuildId().c_str(), info.version, info.slot);
        return info;
    }();
    return snapshot;
}

// 用 SDK 生成版本结构，保留原降级报告的 ELF 标识和缺失分区时省略 appSlot 的约定。
std::string CreateReport() {
    const auto& installed = Installed();
    const time_t now = time(nullptr);
    if (now < 1704067200)
        return {};
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    if (!root || !cubee_version_append(&installed, now, root.get()) ||
        !cJSON_AddNumberToObject(root.get(), "schemaVersion", 1) ||
        !cJSON_AddNumberToObject(root.get(), "ts", static_cast<double>(now)))
        return {};
    auto* info = cJSON_GetObjectItemCaseSensitive(root.get(), "versionInfo");
    if (!installed.slot[0])
        cJSON_DeleteItemFromObjectCaseSensitive(cJSON_GetObjectItemCaseSensitive(info, "boot"),
                                                "appSlot");
    auto* module = cJSON_GetArrayItem(cJSON_GetObjectItemCaseSensitive(info, "modules"), 0);
    if (!cJSON_SetValuestring(cJSON_GetObjectItemCaseSensitive(module, "buildId"),
                              BuildId().c_str()))
        return {};
    char body[1024];
    return cJSON_PrintPreallocated(root.get(), body, sizeof(body), false) ? body : "";
}
}  // namespace

// 未配置升级公钥时，离线日志也与普通版本报告共用启动身份。
const char* VersionTelemetry::BootId() { return Installed().boot_id; }

void VersionTelemetry::Initialize() { Installed(); }

void VersionTelemetry::Connect() {
    connected_ = pending_ = true;
    retry_after_us_ = 0;
    body_.clear();
}

void VersionTelemetry::Disconnect() { connected_ = false; }

void VersionTelemetry::Poll(uint64_t epoch) {
    if (!connected_ || !pending_ || !epoch || esp_timer_get_time() < retry_after_us_)
        return;
    if (body_.empty())
        body_ = CreateReport();
    if (body_.empty() || Send(epoch, CUBEE_CHANNEL_TELEMETRY, body_.c_str()) != CUBEE_OK) {
        retry_after_us_ = esp_timer_get_time() + kRetryUs;
        return;
    }
    pending_ = false;
    ESP_LOGI(kTag, "VERSION_QUEUED model=%s version=%s", kHardwareModel, Installed().version);
}

uint32_t VersionTelemetry::NextDelayMs() const {
    if (!connected_ || !pending_)
        return 60000;
    return static_cast<uint32_t>(
        std::max<int64_t>(1, (retry_after_us_ - esp_timer_get_time() + 999) / 1000));
}

}  // namespace cubee
