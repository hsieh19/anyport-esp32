#include "OtaService.h"
#include "ConfigStore.h"
#include <Update.h>
#include <ctype.h>
#include <esp_app_format.h>
#include <esp_ota_ops.h>

static const size_t OTA_HEADER_PROBE_LEN = 128;

static bool s_uploading = false;
static bool s_headerChecked = false;
static bool s_updateStarted = false;
static size_t s_expectedSize = 0;
static size_t s_written = 0;
static size_t s_maxPartSize = 0;
static int s_lastPct = -1;
static String s_md5Hex;
static uint8_t s_headerBuf[OTA_HEADER_PROBE_LEN];
static size_t s_headerLen = 0;

static void resetUploadState() {
  s_uploading = false;
  s_headerChecked = false;
  s_updateStarted = false;
  s_expectedSize = 0;
  s_written = 0;
  s_maxPartSize = 0;
  s_lastPct = -1;
  s_md5Hex = "";
  s_headerLen = 0;
}

static bool isValidMd5Hex(const String &hex) {
  if (hex.length() != 32) return false;
  for (size_t i = 0; i < 32; i++) {
    if (!isxdigit(static_cast<unsigned char>(hex[i]))) return false;
  }
  return true;
}

static bool validateAppImageHeader(const uint8_t *buf, size_t len, String &errOut) {
  // 24B esp_image_header + 8B segment_header + 4B esp_app_desc.magic_word
  if (len < 36 || buf[0] != 0xE9) {
    errOut = "invalid_firmware_image";
    return false;
  }
  uint32_t magic = static_cast<uint32_t>(buf[32]) |
                   (static_cast<uint32_t>(buf[33]) << 8) |
                   (static_cast<uint32_t>(buf[34]) << 16) |
                   (static_cast<uint32_t>(buf[35]) << 24);
  if (magic != ESP_APP_DESC_MAGIC_WORD) {
    errOut = "invalid_app_descriptor";
    return false;
  }
  return true;
}

static bool writeToFlash(const uint8_t *data, size_t len, String &errOut) {
  if (len == 0) return true;
  if (s_maxPartSize > 0 && s_written + len > s_maxPartSize) {
    errOut = "firmware_too_large";
    return false;
  }
  size_t w = Update.write(const_cast<uint8_t *>(data), len);
  if (w != len) {
    errOut = String("flash_write_failed: ") + Update.errorString();
    return false;
  }
  s_written += w;
  if (s_expectedSize > 0 && g_workMode != WorkMode::TRANSPARENT) {
    int pct = static_cast<int>((s_written * 100) / s_expectedSize);
    if (pct != s_lastPct) {
      s_lastPct = pct;
      Serial.printf("[OTA] Receiving: %d%%\r", pct);
    }
  }
  return true;
}

void getBackupPartitionInfo(String &label, bool &canRollback) {
  const esp_partition_t *running = esp_ota_get_running_partition();
  const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
  canRollback = false;
  label = "";

  if (running && next && running != next) {
    esp_app_desc_t desc;
    if (esp_ota_get_partition_description(next, &desc) == ESP_OK) {
      label = configGetPrevFirmwareVersion();
      canRollback = (label.length() > 0);
    }
  }
}

bool executeRollback() {
  const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
  if (!next) {
    APP_PRINTLN("[OTA] Rollback failed: no backup partition found");
    return false;
  }

  esp_app_desc_t desc;
  if (esp_ota_get_partition_description(next, &desc) != ESP_OK) {
    APP_PRINTLN("[OTA] Rollback failed: backup partition has no valid app");
    return false;
  }

  APP_LOG("[OTA] Rolling back to: %s (partition: %s)", desc.version,
          next->label);

  if (esp_ota_set_boot_partition(next) != ESP_OK) {
    APP_PRINTLN("[OTA] Rollback failed: could not set boot partition");
    return false;
  }

  APP_PRINTLN("[OTA] Rollback OK. Rebooting...");
  return true;
}

bool otaIsUploading() { return s_uploading; }

bool otaUploadBegin(size_t expectedSize, const String &md5Hex, String &errOut) {
  if (s_uploading) {
    errOut = "ota_busy";
    return false;
  }
  if (md5Hex.length() > 0 && !isValidMd5Hex(md5Hex)) {
    errOut = "invalid_md5";
    return false;
  }
  const esp_partition_t *next = esp_ota_get_next_update_partition(NULL);
  if (!next) {
    errOut = "no_ota_partition";
    return false;
  }
  if (expectedSize > 0 && expectedSize > next->size) {
    errOut = "firmware_too_large";
    return false;
  }

  resetUploadState();
  s_uploading = true;
  s_expectedSize = expectedSize;
  s_maxPartSize = next->size;
  s_md5Hex = md5Hex;
  s_md5Hex.toLowerCase();

  APP_LOG("[OTA] Upload session started (expected=%u, md5=%s)",
          static_cast<unsigned>(expectedSize),
          s_md5Hex.length() ? s_md5Hex.c_str() : "none");
  return true;
}

bool otaUploadWrite(const uint8_t *data, size_t len, String &errOut) {
  if (!s_uploading) {
    errOut = "ota_not_started";
    return false;
  }
  if (len == 0) return true;

  if (!s_headerChecked) {
    size_t need = OTA_HEADER_PROBE_LEN - s_headerLen;
    size_t take = (len < need) ? len : need;
    memcpy(s_headerBuf + s_headerLen, data, take);
    s_headerLen += take;
    data += take;
    len -= take;

    if (s_headerLen < OTA_HEADER_PROBE_LEN) {
      return true;
    }

    if (!validateAppImageHeader(s_headerBuf, s_headerLen, errOut)) {
      APP_LOG("[OTA] Rejected image: %s", errOut.c_str());
      otaUploadAbort();
      return false;
    }

    size_t updateSize =
        (s_expectedSize > 0) ? s_expectedSize : UPDATE_SIZE_UNKNOWN;
    if (!Update.begin(updateSize)) {
      errOut = String("update_begin_failed: ") + Update.errorString();
      APP_LOG("[OTA] %s", errOut.c_str());
      otaUploadAbort();
      return false;
    }
    s_updateStarted = true;
    s_headerChecked = true;

    if (s_md5Hex.length() == 32 && !Update.setMD5(s_md5Hex.c_str())) {
      errOut = "set_md5_failed";
      otaUploadAbort();
      return false;
    }

    if (!writeToFlash(s_headerBuf, s_headerLen, errOut)) {
      otaUploadAbort();
      return false;
    }
  }

  if (len > 0 && !writeToFlash(data, len, errOut)) {
    otaUploadAbort();
    return false;
  }
  return true;
}

bool otaUploadFinish(String &errOut) {
  if (!s_uploading) {
    errOut = "ota_not_started";
    return false;
  }
  if (!s_headerChecked || !s_updateStarted) {
    errOut = "firmware_too_small";
    otaUploadAbort();
    return false;
  }
  if (s_expectedSize > 0 && s_written != s_expectedSize) {
    errOut = "incomplete_firmware";
    otaUploadAbort();
    return false;
  }

  if (!Update.end(true)) {
    errOut = String("update_end_failed: ") + Update.errorString();
    APP_LOG("[OTA] %s", errOut.c_str());
    otaUploadAbort();
    return false;
  }

  // 仅在校验并提交成功后，才将当前运行版本记录为备用分区可回滚快照
  configSavePrevFirmwareVersion(FIRMWARE_VERSION);
  APP_LOG("[OTA] Upload complete (%u bytes). Rebooting...",
          static_cast<unsigned>(s_written));
  resetUploadState();
  return true;
}

void otaUploadAbort() {
  if (s_updateStarted) {
    Update.abort();
  }
  resetUploadState();
}
