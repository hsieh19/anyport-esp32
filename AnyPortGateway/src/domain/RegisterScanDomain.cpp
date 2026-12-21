#include "RegisterScanDomain.h"
#include "ProtocolUtils.h"

namespace {

ScanConfig s_cfg = {
    ScanProtocol::RTU, // protocol
    ScanType::REGISTER,// scanType
    "",                // targetIp
    502,               // targetPort
    0,                 // netInterface
    1,                 // startSlaveId
    32,                // endSlaveId
    3,                 // probeFuncCode
    0,                 // probeAddr
    1,                 // slaveId
    3,                 // funcCode
    0,                 // startAddr
    99,                // endAddr
    32,                // batchSize
    true,              // adaptiveSplit
    350,               // timeoutMs
    10                 // intervalMs
};

ScanState s_state = ScanState::IDLE;
unsigned long s_startMs = 0;
unsigned long s_endMs = 0;
uint32_t s_totalSteps = 0;
uint32_t s_doneSteps = 0;
uint32_t s_currentTarget = 0;
uint32_t s_timeoutCount = 0;
uint32_t s_errorCount = 0;
bool s_truncated = false;
String s_errorMessage;

// 当前正在执行中的请求上下文
uint8_t s_activeSlaveId = 1;
uint8_t s_activeFuncCode = 3;
uint32_t s_activeAddr = 0;
uint16_t s_activeCount = 1;

// 游标与三阶降级状态 (Batch -> Pair(2) -> Single(1))
enum class FallbackMode : uint8_t {
  NONE = 0,
  PAIR = 1,
  SINGLE = 2
};

uint32_t s_nextSlaveId = 1;
uint32_t s_nextRegAddr = 0;
FallbackMode s_fbMode = FallbackMode::NONE;
uint32_t s_pairCur = 0;
uint32_t s_pairEnd = 0;
uint32_t s_singleCur = 0;
uint32_t s_singleEnd = 0;

// 最近一次扫描结果快照池
ScanSlaveResult s_slaveResults[MAX_SCAN_SLAVES];
size_t s_slaveCount = 0;

ScanRegisterResult s_regResults[MAX_SCAN_REGISTERS];
size_t s_regCount = 0;

bool isReadFuncCode(uint8_t fc) {
  return fc >= 1 && fc <= 4;
}

void finishScan(ScanState finalState) {
  s_state = finalState;
  s_endMs = millis();
}

void advanceAfterRegBlock() {
  if (s_truncated) {
    finishScan(ScanState::COMPLETED);
    return;
  }
  if (s_fbMode == FallbackMode::NONE && s_nextRegAddr > s_cfg.endAddr) {
    finishScan(ScanState::COMPLETED);
  }
}

void enterPairFallback(uint32_t startAddr, uint16_t count) {
  uint32_t endAddr = startAddr + count - 1;
  // 若起始地址为奇数且长度>=2，先单点探首地址使 Pair 区间偶数对齐 (兼容偶对齐 float32)
  if ((startAddr & 1U) != 0 && count >= 2) {
    s_fbMode = FallbackMode::SINGLE;
    s_singleCur = startAddr;
    s_singleEnd = startAddr;
    s_pairCur = startAddr + 1;
    s_pairEnd = endAddr;
  } else {
    s_fbMode = FallbackMode::PAIR;
    s_pairCur = startAddr;
    s_pairEnd = endAddr;
  }
}

void enterSingleFallback(uint32_t startAddr, uint16_t count) {
  s_fbMode = FallbackMode::SINGLE;
  s_singleCur = startAddr;
  s_singleEnd = startAddr + count - 1;
}

bool appendRegisterResult(uint16_t addr, uint16_t value, uint8_t fc) {
  if (s_regCount >= MAX_SCAN_REGISTERS) {
    s_truncated = true;
    return false;
  }
  s_regResults[s_regCount].addr = addr;
  s_regResults[s_regCount].value = value;
  s_regResults[s_regCount].funcCode = fc;
  s_regCount++;
  return true;
}

void appendSlaveResult(uint8_t slaveId, uint16_t rttMs, uint8_t excCode) {
  if (s_slaveCount >= MAX_SCAN_SLAVES) {
    s_truncated = true;
    return;
  }
  s_slaveResults[s_slaveCount].slaveId = slaveId;
  s_slaveResults[s_slaveCount].rttMs = rttMs;
  s_slaveResults[s_slaveCount].exceptionCode = excCode;
  s_slaveCount++;
}

} // namespace

bool registerScanStart(const ScanConfig &cfg, String &err) {
  if (cfg.protocol == ScanProtocol::TCP) {
    IPAddress ip;
    if (!parseIpAddress(cfg.targetIp.c_str(), ip)) {
      err = "invalid_target_ip";
      return false;
    }
    if (cfg.targetPort == 0) {
      err = "invalid_target_port";
      return false;
    }
  }

  if (cfg.timeoutMs < 50 || cfg.timeoutMs > 3000) {
    err = "timeout_out_of_range";
    return false;
  }
  if (cfg.intervalMs > 1000) {
    err = "interval_out_of_range";
    return false;
  }

  if (cfg.scanType == ScanType::SLAVE_ID) {
    if (cfg.startSlaveId < 1 || cfg.startSlaveId > 247 ||
        cfg.endSlaveId < 1 || cfg.endSlaveId > 247 ||
        cfg.startSlaveId > cfg.endSlaveId) {
      err = "invalid_slave_id_range";
      return false;
    }
    if (!isReadFuncCode(cfg.probeFuncCode)) {
      err = "invalid_probe_func_code";
      return false;
    }
  } else {
    if (cfg.slaveId < 1 || cfg.slaveId > 247) {
      err = "invalid_slave_id";
      return false;
    }
    if (!isReadFuncCode(cfg.funcCode)) {
      err = "invalid_func_code";
      return false;
    }
    if (cfg.startAddr > cfg.endAddr) {
      err = "invalid_addr_range";
      return false;
    }
    if (cfg.batchSize < 1 || cfg.batchSize > 125) {
      err = "invalid_batch_size";
      return false;
    }
  }

  s_cfg = cfg;
  s_state = ScanState::RUNNING;
  s_startMs = millis();
  s_endMs = 0;
  s_doneSteps = 0;
  s_timeoutCount = 0;
  s_errorCount = 0;
  s_truncated = false;
  s_errorMessage = "";

  s_slaveCount = 0;
  s_regCount = 0;
  s_fbMode = FallbackMode::NONE;
  s_pairCur = 0;
  s_pairEnd = 0;
  s_singleCur = 0;
  s_singleEnd = 0;

  if (s_cfg.scanType == ScanType::SLAVE_ID) {
    s_nextSlaveId = s_cfg.startSlaveId;
    s_totalSteps = static_cast<uint32_t>(s_cfg.endSlaveId - s_cfg.startSlaveId) + 1;
    s_currentTarget = s_nextSlaveId;
  } else {
    s_nextRegAddr = s_cfg.startAddr;
    s_totalSteps = static_cast<uint32_t>(s_cfg.endAddr - s_cfg.startAddr) + 1;
    s_currentTarget = s_nextRegAddr;
  }

  return true;
}

void registerScanStop() {
  if (s_state == ScanState::RUNNING) {
    finishScan(ScanState::STOPPED);
  }
}

void registerScanFail(const String &errMsg) {
  s_errorMessage = errMsg;
  if (s_state == ScanState::RUNNING) {
    finishScan(ScanState::ERROR);
  } else {
    s_state = ScanState::ERROR;
  }
}

const ScanConfig &registerScanGetConfig() {
  return s_cfg;
}

ScanProgress registerScanGetProgress() {
  ScanProgress p;
  p.state = s_state;
  p.totalSteps = s_totalSteps;
  p.doneSteps = s_doneSteps;
  p.currentTarget = s_currentTarget;
  if (s_state == ScanState::RUNNING) {
    p.elapsedMs = millis() - s_startMs;
  } else if (s_endMs >= s_startMs && s_startMs > 0) {
    p.elapsedMs = s_endMs - s_startMs;
  } else {
    p.elapsedMs = 0;
  }
  p.timeoutCount = s_timeoutCount;
  p.errorCount = s_errorCount;
  p.truncated = s_truncated;
  p.errorMessage = s_errorMessage;
  return p;
}

size_t registerScanGetSlaveCount() {
  return s_slaveCount;
}

const ScanSlaveResult &registerScanGetSlaveAt(size_t index) {
  return s_slaveResults[index];
}

size_t registerScanGetRegisterCount() {
  return s_regCount;
}

const ScanRegisterResult &registerScanGetRegisterAt(size_t index) {
  return s_regResults[index];
}

bool registerScanBuildNextPdu(uint8_t &outSlaveId, uint8_t *outPdu,
                              size_t &outPduLen) {
  if (s_state != ScanState::RUNNING) return false;

  if (s_cfg.scanType == ScanType::SLAVE_ID) {
    if (s_nextSlaveId > s_cfg.endSlaveId || s_truncated) {
      finishScan(ScanState::COMPLETED);
      return false;
    }
    s_activeSlaveId = static_cast<uint8_t>(s_nextSlaveId);
    s_activeFuncCode = s_cfg.probeFuncCode;
    s_activeAddr = s_cfg.probeAddr;
    s_activeCount = 1;
    s_currentTarget = s_activeSlaveId;
  } else {
    if (s_truncated) {
      finishScan(ScanState::COMPLETED);
      return false;
    }
    if (s_fbMode == FallbackMode::SINGLE) {
      s_activeAddr = s_singleCur++;
      s_activeCount = 1;
      if (s_singleCur > s_singleEnd) {
        s_fbMode =
            (s_pairCur <= s_pairEnd) ? FallbackMode::PAIR : FallbackMode::NONE;
      }
    } else if (s_fbMode == FallbackMode::PAIR) {
      if (s_pairCur < s_pairEnd) {
        s_activeAddr = s_pairCur;
        s_activeCount = 2;
        s_pairCur += 2;
      } else {
        s_activeAddr = s_pairCur;
        s_activeCount = 1;
        s_pairCur += 1;
      }
      if (s_pairCur > s_pairEnd) {
        s_fbMode = FallbackMode::NONE;
      }
    } else if (s_nextRegAddr <= s_cfg.endAddr) {
      uint32_t remain = static_cast<uint32_t>(s_cfg.endAddr) - s_nextRegAddr + 1;
      uint16_t cnt = (remain > s_cfg.batchSize)
                           ? s_cfg.batchSize
                           : static_cast<uint16_t>(remain);
      s_activeAddr = s_nextRegAddr;
      s_activeCount = cnt;
      s_nextRegAddr += cnt;
    } else {
      finishScan(ScanState::COMPLETED);
      return false;
    }
    s_activeSlaveId = s_cfg.slaveId;
    s_activeFuncCode = s_cfg.funcCode;
    s_currentTarget = s_activeAddr;
  }

  outSlaveId = s_activeSlaveId;
  outPdu[0] = s_activeFuncCode;
  outPdu[1] = static_cast<uint8_t>((s_activeAddr >> 8) & 0xFF);
  outPdu[2] = static_cast<uint8_t>(s_activeAddr & 0xFF);
  outPdu[3] = static_cast<uint8_t>((s_activeCount >> 8) & 0xFF);
  outPdu[4] = static_cast<uint8_t>(s_activeCount & 0xFF);
  outPduLen = 5;
  return true;
}

void registerScanHandleResponse(uint8_t slaveId, const uint8_t *pdu,
                                size_t pduLen, uint16_t rttMs) {
  if (s_state != ScanState::RUNNING || pduLen < 2) return;
  if (slaveId != s_activeSlaveId) return;

  uint8_t fc = pdu[0];
  bool isException = (fc == (s_activeFuncCode | 0x80));

  if (s_cfg.scanType == ScanType::SLAVE_ID) {
    if (fc == s_activeFuncCode || isException) {
      uint8_t excCode = isException ? pdu[1] : 0;
      appendSlaveResult(slaveId, rttMs, excCode);
      s_doneSteps++;
      s_nextSlaveId++;
      if (s_nextSlaveId > s_cfg.endSlaveId || s_truncated) {
        finishScan(ScanState::COMPLETED);
      }
    }
    return;
  }

  // 寄存器扫描响应处理
  if (isException) {
    uint8_t excCode = pdu[1];
    // 0x02(非法数据地址) 或 0x03(非法数据值)：Batch(>2) -> Pair(2) -> Single(1)
    if (s_cfg.adaptiveSplit && (excCode == 0x02 || excCode == 0x03)) {
      if (s_activeCount > 2) {
        enterPairFallback(s_activeAddr, s_activeCount);
        return;
      }
      if (s_activeCount == 2) {
        enterSingleFallback(s_activeAddr, 2);
        return;
      }
    }

    s_errorCount++;
    s_doneSteps += s_activeCount;
    advanceAfterRegBlock();
    return;
  }

  if (fc != s_activeFuncCode) {
    s_errorCount++;
    s_doneSteps += s_activeCount;
    advanceAfterRegBlock();
    return;
  }

  uint8_t byteCount = pdu[1];
  if (fc == 1 || fc == 2) {
    size_t expectedBytes = (s_activeCount + 7) / 8;
    if (byteCount < expectedBytes || pduLen < (2 + expectedBytes)) {
      s_errorCount++;
      s_doneSteps += s_activeCount;
      advanceAfterRegBlock();
      return;
    }
    for (uint16_t i = 0; i < s_activeCount; i++) {
      uint16_t val = (pdu[2 + (i / 8)] >> (i % 8)) & 0x01;
      if (!appendRegisterResult(static_cast<uint16_t>(s_activeAddr + i), val,
                                fc)) {
        break;
      }
    }
  } else {
    size_t expectedBytes = static_cast<size_t>(s_activeCount) * 2;
    if (byteCount < expectedBytes || pduLen < (2 + expectedBytes)) {
      s_errorCount++;
      s_doneSteps += s_activeCount;
      advanceAfterRegBlock();
      return;
    }
    for (uint16_t i = 0; i < s_activeCount; i++) {
      uint16_t val = (static_cast<uint16_t>(pdu[2 + i * 2]) << 8) |
                     static_cast<uint16_t>(pdu[3 + i * 2]);
      if (!appendRegisterResult(static_cast<uint16_t>(s_activeAddr + i), val,
                                fc)) {
        break;
      }
    }
  }

  s_doneSteps += s_activeCount;
  advanceAfterRegBlock();
}

void registerScanHandleTimeout() {
  if (s_state != ScanState::RUNNING) return;

  s_timeoutCount++;
  if (s_cfg.scanType == ScanType::SLAVE_ID) {
    s_doneSteps++;
    s_nextSlaveId++;
    if (s_nextSlaveId > s_cfg.endSlaveId) {
      finishScan(ScanState::COMPLETED);
    }
  } else {
    // 批量块超时时降级探测，避免偶发超时整块漏点；单点超时则直接跳过
    if (s_cfg.adaptiveSplit) {
      if (s_activeCount > 2) {
        enterPairFallback(s_activeAddr, s_activeCount);
        return;
      }
      if (s_activeCount == 2) {
        enterSingleFallback(s_activeAddr, 2);
        return;
      }
    }
    s_doneSteps += s_activeCount;
    advanceAfterRegBlock();
  }
}
