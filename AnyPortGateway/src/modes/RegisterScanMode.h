#pragma once

#include "IWorkMode.h"

/**
 * @brief 应用业务层：Mode 7 - 寄存器扫描模式 (非阻塞 Modbus RTU/TCP 主动探测)
 */
class RegisterScanMode : public IWorkMode {
public:
  void begin() override;
  void loop() override;
};
