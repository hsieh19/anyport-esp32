#pragma once

#include "AppTypes.h"

/**
 * @brief 寄存器扫描领域模型：扫描配置、非阻塞状态机、自适应二分探测与结果快照池
 */

enum class ScanProtocol : uint8_t {
  RTU = 0, // Modbus RTU (复用当前 RS485 通道与全局串口配置)
  TCP = 1  // Modbus TCP (支持 W5500 / WiFi)
};

enum class ScanType : uint8_t {
  SLAVE_ID = 0, // 在线从站 ID 扫描 (1..247)
  REGISTER = 1  // 指定从站只读寄存器/线圈扫描 (FC01..FC04)
};

enum class ScanState : uint8_t {
  IDLE = 0,      // 空闲 (未启动，零总线流量)
  RUNNING = 1,   // 扫描进行中
  COMPLETED = 2, // 扫描完成
  STOPPED = 3,   // 手动停止 (保留已扫结果)
  ERROR = 4      // 传输层初始化或连接失败
};

struct ScanConfig {
  ScanProtocol protocol;
  ScanType scanType;

  // Modbus TCP 目标参数 (protocol == TCP 时生效)
  String targetIp;
  uint16_t targetPort;
  uint8_t netInterface; // 0: Auto, 1: W5500, 2: WiFi

  // 从站 ID 扫描参数 (scanType == SLAVE_ID 时生效)
  uint8_t startSlaveId;
  uint8_t endSlaveId;
  uint8_t probeFuncCode; // 探测功能码 (1/2/3/4，默认 3)
  uint16_t probeAddr;    // 探测寄存器地址 (默认 0)

  // 寄存器扫描参数 (scanType == REGISTER 时生效)
  uint8_t slaveId;
  uint8_t funcCode;   // 1:FC01, 2:FC02, 3:FC03, 4:FC04
  uint16_t startAddr; // 0..65535
  uint16_t endAddr;   // 0..65535
  uint8_t batchSize;  // 单次批量读取数量 (1..125)
  bool adaptiveSplit; // 遇到 0x02/0x03 异常时自动二分缩小块大小

  // 通用时序参数
  uint16_t timeoutMs;  // 单次请求应答超时 (50..3000ms)
  uint16_t intervalMs; // 帧间静默保护间隔 (0..1000ms)
};

struct ScanSlaveResult {
  uint8_t slaveId;
  uint16_t rttMs;
  uint8_t exceptionCode; // 0=正常响应, >0=Modbus 异常码
};

struct ScanRegisterResult {
  uint16_t addr;
  uint16_t value;
  uint8_t funcCode;
};

struct ScanProgress {
  ScanState state;
  uint32_t totalSteps;
  uint32_t doneSteps;
  uint32_t currentTarget; // 当前扫描中的 slaveId 或寄存器地址
  uint32_t elapsedMs;
  uint32_t timeoutCount;
  uint32_t errorCount;
  bool truncated; // 结果达到缓存上限被截断
  String errorMessage;
};

static const size_t MAX_SCAN_SLAVES = 64;
static const size_t MAX_SCAN_REGISTERS = 512;

// 启动一次新的扫描 (清空上次结果，初始化状态机)
bool registerScanStart(const ScanConfig &cfg, String &err);

// 手动停止当前扫描 (保留已获取的扫描结果)
void registerScanStop();

// 标记扫描异常终止 (如 TCP 建链失败)
void registerScanFail(const String &errMsg);

// 获取当前配置、实时进度与状态
const ScanConfig &registerScanGetConfig();
ScanProgress registerScanGetProgress();

// 获取最近一次扫描结果 (从站列表 / 寄存器列表)
size_t registerScanGetSlaveCount();
const ScanSlaveResult &registerScanGetSlaveAt(size_t index);

size_t registerScanGetRegisterCount();
const ScanRegisterResult &registerScanGetRegisterAt(size_t index);

// 状态机驱动接口 (供 RegisterScanMode 调用，完全解耦传输层)
// 生成下一条待发送的纯 Modbus PDU (不含从站地址/CRC/MBAP)
bool registerScanBuildNextPdu(uint8_t &outSlaveId, uint8_t *outPdu,
                              size_t &outPduLen);

// 处理收到的合法 Modbus 响应 PDU (含正常响应与 0x80+ 异常响应)
void registerScanHandleResponse(uint8_t slaveId, const uint8_t *pdu,
                                size_t pduLen, uint16_t rttMs);

// 处理单次请求超时无应答
void registerScanHandleTimeout();
