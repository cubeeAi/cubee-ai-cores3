#include "version_telemetry.h"

#include <esp_app_desc.h>
#include <esp_image_format.h>
#include <esp_log.h>
#include <esp_ota_ops.h>
#include <esp_partition.h>
#include <esp_random.h>
#include <esp_secure_boot.h>
#include <esp_system.h>
#include <esp_timer.h>
#include <cJSON.h>
#include <psa/crypto.h>
#include <algorithm>
#include <array>
#include <cstdio>
#include <ctime>
#include <memory>
#include <new>

namespace cubee {
namespace {
constexpr char kTag[] = "CubeeVersion";
constexpr char kHardwareModel[] = "CB-VRB-001";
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

// 真实应用包包含校验尾部；不能用 ELF 标识或 esp_partition_get_sha256 的内嵌校验代替。
bool ReadPackageSha256(const esp_partition_t* partition, std::string& result) {
    if (!partition)
        return false;
    esp_image_metadata_t metadata{};
    const esp_partition_pos_t position{partition->address, partition->size};
#if CONFIG_SECURE_BOOT || CONFIG_SECURE_SIGNED_APPS_NO_SECURE_BOOT
    // 签名配置由 SDK 校验并把签名块计入镜像长度，避免自行猜测尾部格式。
    const auto error = esp_image_verify(ESP_IMAGE_VERIFY_SILENT, &position, &metadata);
#else
    // 已启动的普通镜像只解析长度，不重复整包校验；以下仅为版本协议计算一次摘要。
    const auto error = esp_image_get_metadata(&position, &metadata);
#endif
    if (error != ESP_OK || !metadata.image_len || metadata.image_len > partition->size ||
        psa_crypto_init() != PSA_SUCCESS)
        return false;
    // 一次性 4 KiB 缓冲放堆上，避免占满既有 8 KiB 建会任务栈。
    constexpr size_t kBlockBytes = 4096;
    std::unique_ptr<uint8_t[]> block(new (std::nothrow) uint8_t[kBlockBytes]);
    if (!block)
        return false;
    psa_hash_operation_t operation = PSA_HASH_OPERATION_INIT;
    auto status = psa_hash_setup(&operation, PSA_ALG_SHA_256);
    for (size_t offset = 0; status == PSA_SUCCESS && offset < metadata.image_len;) {
        const size_t length =
            std::min(kBlockBytes, static_cast<size_t>(metadata.image_len) - offset);
        if (esp_partition_read(partition, offset, block.get(), length) != ESP_OK) {
            psa_hash_abort(&operation);
            return false;
        }
        status = psa_hash_update(&operation, block.get(), length);
        offset += length;
    }
    std::array<uint8_t, 32> digest{};
    size_t length = 0;
    if (status == PSA_SUCCESS)
        status = psa_hash_finish(&operation, digest.data(), digest.size(), &length);
    psa_hash_abort(&operation);
    if (status != PSA_SUCCESS || length != digest.size())
        return false;
    result = Hex(digest.data(), digest.size());
    return true;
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

// 只缓存本次物理启动内不变的事实；应用切换和回滚经真实重启后自然重建。
struct InstalledVersion {
    std::string version, build_id, sha256, slot, boot_id;
    const char* boot_reason = BootReason();
    bool secure_boot = esp_secure_boot_enabled();

    InstalledVersion() {
        const auto* description = esp_app_get_description();
        version = description->version;
        build_id = Hex(description->app_elf_sha256, sizeof(description->app_elf_sha256));
        const auto* partition = esp_ota_get_running_partition();
        if (partition)
            slot = partition->label;
        if (!ReadPackageSha256(partition, sha256)) {
            // sha256 在普通版本报告中可省略；失败不得伪造摘要或中断语音业务。
            ESP_LOGW(kTag, "PACKAGE_HASH_UNAVAILABLE sha256=omitted");
        }
        std::array<uint8_t, 16> random{};
        esp_fill_random(random.data(), random.size());
        random[6] = (random[6] & 15) | 0x40;
        random[8] = (random[8] & 63) | 0x80;
        const auto hex = Hex(random.data(), random.size());
        boot_id = hex.substr(0, 8) + "-" + hex.substr(8, 4) + "-" + hex.substr(12, 4) + "-" +
                  hex.substr(16, 4) + "-" + hex.substr(20);
        // 只导出已有安全字段，串口可关联镜像与复位；不增加闪存读取或摘要计算。
        ESP_LOGI(kTag, "BOOT_FACT bootId=%s bootReason=%s buildId=%s version=%s appSlot=%s",
                 boot_id.c_str(), boot_reason, build_id.c_str(), version.c_str(), slot.c_str());
    }
};

// 多次后台重建和 MQTT 重连仍指向同一启动快照，不重复读闪存或生成启动身份。
const InstalledVersion& Installed() {
    static const InstalledVersion installed;
    return installed;
}

// 每次新连接生成实际 UTC 报告时间；入队失败时由调用方保留同一正文重试。
std::string CreateReport() {
    const auto& installed = Installed();
    const time_t now = time(nullptr);
    std::tm utc{};
    char reported_at[24];
    if (now < 1704067200 || !gmtime_r(&now, &utc) ||
        !strftime(reported_at, sizeof(reported_at), "%Y-%m-%dT%H:%M:%SZ", &utc))
        return {};
    std::unique_ptr<cJSON, decltype(&cJSON_Delete)> root(cJSON_CreateObject(), cJSON_Delete);
    if (!root)
        return {};
    auto* info = cJSON_AddObjectToObject(root.get(), "versionInfo");
    if (!info)
        return {};
    auto* hardware = cJSON_AddObjectToObject(info, "hardware");
    auto* boot = cJSON_AddObjectToObject(info, "boot");
    auto* modules = cJSON_AddArrayToObject(info, "modules");
    auto* module = cJSON_CreateObject();
    if (!cJSON_AddItemToArray(modules, module)) {
        cJSON_Delete(module);
        return {};
    }
#if CONFIG_IDF_TARGET_ESP32S3
    constexpr char kChipModel[] = "ESP32-S3";
#else
    constexpr char kChipModel[] = CONFIG_IDF_TARGET;
#endif
    if (!hardware || !boot || !module || !cJSON_AddNumberToObject(root.get(), "schemaVersion", 1) ||
        !cJSON_AddNumberToObject(root.get(), "ts", static_cast<double>(now)) ||
        !cJSON_AddNumberToObject(info, "schemaVersion", 1) ||
        !cJSON_AddStringToObject(hardware, "model", kHardwareModel) ||
        !cJSON_AddStringToObject(hardware, "chipModel", kChipModel) ||
        !cJSON_AddStringToObject(boot, "bootId", installed.boot_id.c_str()) ||
        !cJSON_AddStringToObject(boot, "bootReason", installed.boot_reason) ||
        !cJSON_AddBoolToObject(boot, "secureBoot", installed.secure_boot) ||
        (!installed.slot.empty() &&
         !cJSON_AddStringToObject(boot, "appSlot", installed.slot.c_str())) ||
        !cJSON_AddStringToObject(module, "moduleCode", "MAIN") ||
        !cJSON_AddStringToObject(module, "artifactType", "FIRMWARE") ||
        !cJSON_AddStringToObject(module, "version", installed.version.c_str()) ||
        !cJSON_AddStringToObject(module, "buildId", installed.build_id.c_str()) ||
        (!installed.sha256.empty() &&
         !cJSON_AddStringToObject(module, "sha256", installed.sha256.c_str())) ||
        !cJSON_AddStringToObject(info, "reportedAt", reported_at))
        return {};
    char body[1024];
    return cJSON_PrintPreallocated(root.get(), body, sizeof(body), false) ? body : "";
}
}  // namespace

// 未配置升级公钥时，离线日志也与普通版本报告共用启动身份。
const char* VersionTelemetry::BootId() { return Installed().boot_id.c_str(); }

void VersionTelemetry::Initialize(const std::string& device_id) {
    topic_ = "cubee/" + device_id + "/telemetry";
    Installed();
}

void VersionTelemetry::Connect() {
    connected_ = pending_ = true;
    retry_after_us_ = 0;
    body_.clear();
}

void VersionTelemetry::Disconnect() { connected_ = false; }

void VersionTelemetry::Poll(esp_mqtt_client_handle_t client) {
    if (!connected_ || !pending_ || !client || esp_timer_get_time() < retry_after_us_)
        return;
    if (body_.empty())
        body_ = CreateReport();
    if (body_.empty() || esp_mqtt_client_enqueue(client, topic_.c_str(), body_.c_str(),
                                                 body_.size(), 1, 0, true) < 0) {
        retry_after_us_ = esp_timer_get_time() + kRetryUs;
        return;
    }
    pending_ = false;
    ESP_LOGI(kTag, "VERSION_QUEUED model=%s version=%s", kHardwareModel,
             Installed().version.c_str());
}

uint32_t VersionTelemetry::NextDelayMs() const {
    if (!connected_ || !pending_)
        return 60000;
    return static_cast<uint32_t>(
        std::max<int64_t>(1, (retry_after_us_ - esp_timer_get_time() + 999) / 1000));
}

}  // namespace cubee
