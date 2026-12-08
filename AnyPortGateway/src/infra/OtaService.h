#pragma once

#include "../domain/AppTypes.h"

/**
 * @brief 基础设施层：原生 A/B 分区安全回滚与流式 OTA 写入服务
 *
 * OTA 检查与固件下载由外部控制台代理完成，设备仅提供被动流式接收写入与分区回滚能力。
 */

// 获取备用分区信息（用于回滚展示）
void getBackupPartitionInfo(String &label, bool &canRollback);

// 执行固件回滚 - 切换启动分区到上一个版本
bool executeRollback();

// 流式 OTA 写入会话（禁止并发；仅在 Update.end 成功后保存版本快照）
bool otaIsUploading();
bool otaUploadBegin(size_t expectedSize, const String &md5Hex, String &errOut);
bool otaUploadWrite(const uint8_t *data, size_t len, String &errOut);
bool otaUploadFinish(String &errOut);
void otaUploadAbort();
