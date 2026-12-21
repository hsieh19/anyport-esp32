#include "RegisterScanMode.h"
#include "../domain/AppTypes.h"
#include "../domain/ProtocolUtils.h"
#include "../domain/RegisterScanDomain.h"
#include "../infra/Rs485Driver.h"
#include <Ethernet.h>
#include <WiFi.h>

namespace {

enum class ScanPhase : uint8_t {
  IDLE = 0,
  SEND = 1,
  WAIT_RESP = 2,
  GAP = 3
};

ScanPhase s_phase = ScanPhase::IDLE;
unsigned long s_phaseStartMs = 0;
unsigned long s_lastByteMs = 0;

uint8_t s_rxBuf[264];
size_t s_rxLen = 0;

// Modbus TCP 客户端连接状态
EthernetClient s_ethClient;
WiFiClient s_wifiClient;
IPAddress s_connIp;
uint16_t s_connPort = 0;
uint8_t s_connNetIf = 0xFF;
uint16_t s_tcpTid = 1;
uint16_t s_expectedTid = 0;

unsigned long getRtuInterFrameGapMs() {
  uint32_t baud = g_rs485CurrentBaud > 0 ? g_rs485CurrentBaud : 9600;
  if (baud <= 2400) return 20;
  if (baud <= 4800) return 10;
  if (baud <= 9600) return 6;
  return 4;
}

uint8_t resolveEffectiveNetIf(uint8_t pref) {
  if (pref == 1) return 1; // W5500
  if (pref == 2) return 2; // WiFi
  // Auto: 优先可用且已分配 IP 的 W5500，其次 WiFi
  if (Ethernet.linkStatus() == LinkON &&
      Ethernet.localIP() != IPAddress(0, 0, 0, 0)) {
    return 1;
  }
  return 2;
}

Client *getActiveTcpClient(uint8_t netIf) {
  if (netIf == 1) return &s_ethClient;
  return &s_wifiClient;
}

void closeTcpClients() {
  if (s_ethClient.connected()) s_ethClient.stop();
  if (s_wifiClient.connected()) s_wifiClient.stop();
  s_connNetIf = 0xFF;
}

bool ensureTcpConnected(const ScanConfig &cfg, Client *&outClient) {
  IPAddress targetIp;
  if (!parseIpAddress(cfg.targetIp.c_str(), targetIp)) {
    registerScanFail("invalid_target_ip");
    return false;
  }

  uint8_t effNetIf = resolveEffectiveNetIf(cfg.netInterface);
  Client *client = getActiveTcpClient(effNetIf);

  if (client->connected() && s_connIp == targetIp &&
      s_connPort == cfg.targetPort && s_connNetIf == effNetIf) {
    while (client->available() > 0) client->read();
    outClient = client;
    return true;
  }

  closeTcpClients();
  if (!client->connect(targetIp, cfg.targetPort)) {
    registerScanFail("tcp_connect_failed");
    return false;
  }

  s_connIp = targetIp;
  s_connPort = cfg.targetPort;
  s_connNetIf = effNetIf;
  outClient = client;
  return true;
}

bool sendRequest(const ScanConfig &cfg) {
  uint8_t slaveId = 1;
  uint8_t pdu[16];
  size_t pduLen = 0;

  if (!registerScanBuildNextPdu(slaveId, pdu, pduLen)) {
    return false;
  }

  s_rxLen = 0;

  if (cfg.protocol == ScanProtocol::RTU) {
    uint8_t frame[24];
    frame[0] = slaveId;
    memcpy(&frame[1], pdu, pduLen);
    uint16_t crc = calculateCRC16(frame, 1 + pduLen);
    frame[1 + pduLen] = static_cast<uint8_t>(crc & 0xFF);
    frame[2 + pduLen] = static_cast<uint8_t>((crc >> 8) & 0xFF);

    while (RS485Serial.available() > 0) RS485Serial.read();
    RS485Serial.write(frame, 3 + pduLen);
    RS485Serial.flush();

    s_phaseStartMs = millis();
    s_lastByteMs = s_phaseStartMs;
    return true;
  }

  // Modbus TCP
  Client *client = nullptr;
  if (!ensureTcpConnected(cfg, client)) {
    return false;
  }

  s_expectedTid = s_tcpTid++;
  if (s_tcpTid == 0) s_tcpTid = 1;

  uint8_t tcpFrame[32];
  uint16_t mbapLen = static_cast<uint16_t>(1 + pduLen);
  tcpFrame[0] = static_cast<uint8_t>((s_expectedTid >> 8) & 0xFF);
  tcpFrame[1] = static_cast<uint8_t>(s_expectedTid & 0xFF);
  tcpFrame[2] = 0;
  tcpFrame[3] = 0;
  tcpFrame[4] = static_cast<uint8_t>((mbapLen >> 8) & 0xFF);
  tcpFrame[5] = static_cast<uint8_t>(mbapLen & 0xFF);
  tcpFrame[6] = slaveId;
  memcpy(&tcpFrame[7], pdu, pduLen);

  size_t written = client->write(tcpFrame, 7 + pduLen);
  if (written != (7 + pduLen)) {
    closeTcpClients();
    registerScanFail("tcp_write_failed");
    return false;
  }

  s_phaseStartMs = millis();
  s_lastByteMs = s_phaseStartMs;
  return true;
}

void pollRtuResponse(const ScanConfig &cfg) {
  while (RS485Serial.available() > 0 && s_rxLen < sizeof(s_rxBuf)) {
    int b = RS485Serial.read();
    if (b < 0) break;
    s_rxBuf[s_rxLen++] = static_cast<uint8_t>(b);
    s_lastByteMs = millis();
  }

  unsigned long now = millis();
  if (s_rxLen > 0 &&
      ((now - s_lastByteMs >= getRtuInterFrameGapMs()) ||
       s_rxLen >= sizeof(s_rxBuf))) {
    if (s_rxLen >= 5) {
      uint16_t rxCrc =
          (static_cast<uint16_t>(s_rxBuf[s_rxLen - 1]) << 8) |
          static_cast<uint16_t>(s_rxBuf[s_rxLen - 2]);
      if (calculateCRC16(s_rxBuf, s_rxLen - 2) == rxCrc) {
        uint16_t rtt = static_cast<uint16_t>(now - s_phaseStartMs);
        g_telemetry.lastBusLatencyMs = rtt;
        g_telemetry.master1FrameCount++;
        registerScanHandleResponse(s_rxBuf[0], &s_rxBuf[1], s_rxLen - 3, rtt);
        s_phaseStartMs = now;
        s_phase = ScanPhase::GAP;
        return;
      }
      g_telemetry.busCrcErrorCount++;
    }
    // 残帧或 CRC 错误则清空继续等直到超时
    s_rxLen = 0;
  }

  if (now - s_phaseStartMs >= cfg.timeoutMs) {
    registerScanHandleTimeout();
    s_phaseStartMs = now;
    s_phase = ScanPhase::GAP;
  }
}

void pollTcpResponse(const ScanConfig &cfg) {
  uint8_t effNetIf = resolveEffectiveNetIf(cfg.netInterface);
  Client *client = getActiveTcpClient(effNetIf);

  while (client->available() > 0 && s_rxLen < sizeof(s_rxBuf)) {
    int b = client->read();
    if (b < 0) break;
    s_rxBuf[s_rxLen++] = static_cast<uint8_t>(b);
  }

  unsigned long now = millis();
  if (s_rxLen >= 7) {
    uint16_t tid = (static_cast<uint16_t>(s_rxBuf[0]) << 8) | s_rxBuf[1];
    uint16_t pid = (static_cast<uint16_t>(s_rxBuf[2]) << 8) | s_rxBuf[3];
    uint16_t mbapLen = (static_cast<uint16_t>(s_rxBuf[4]) << 8) | s_rxBuf[5];
    size_t totalFrameLen = static_cast<size_t>(6) + mbapLen;

    if (pid != 0 || mbapLen < 2 || totalFrameLen > sizeof(s_rxBuf)) {
      s_rxLen = 0;
    } else if (s_rxLen >= totalFrameLen) {
      if (tid == s_expectedTid) {
        uint16_t rtt = static_cast<uint16_t>(now - s_phaseStartMs);
        g_telemetry.lastBusLatencyMs = rtt;
        g_telemetry.master2FrameCount++;
        registerScanHandleResponse(s_rxBuf[6], &s_rxBuf[7], mbapLen - 1, rtt);
        s_phaseStartMs = now;
        s_phase = ScanPhase::GAP;
        return;
      }
      // 非本次 TID 的陈旧包，丢弃该帧继续等待
      if (s_rxLen > totalFrameLen) {
        memmove(s_rxBuf, s_rxBuf + totalFrameLen, s_rxLen - totalFrameLen);
        s_rxLen -= totalFrameLen;
      } else {
        s_rxLen = 0;
      }
    }
  }

  if (!client->connected() || (now - s_phaseStartMs >= cfg.timeoutMs)) {
    if (!client->connected()) {
      closeTcpClients();
    }
    registerScanHandleTimeout();
    s_phaseStartMs = now;
    s_phase = ScanPhase::GAP;
  }
}

} // namespace

void RegisterScanMode::begin() {
  RS485Serial.flush();
  RS485Serial.end();
  delay(10);

  rs485BeginCurrent();
  const Rs485PortConfig &cfg = getCurrentRs485Config();
  g_rs485CurrentBaud = cfg.baud;

  while (RS485Serial.available() > 0) {
    RS485Serial.read();
  }

  s_phase = ScanPhase::IDLE;
  s_rxLen = 0;
  closeTcpClients();

  APP_LOG("[RegisterScan] Ready on RS485-%d (%u %u%s%u), waiting for start command",
          g_rs485Channel + 1, cfg.baud, cfg.dataBits,
          (cfg.parity == 0 ? "N" : (cfg.parity == 1 ? "E" : "O")), cfg.stopBits);
}

void RegisterScanMode::loop() {
  ScanProgress prog = registerScanGetProgress();

  // 若外部已停止或完成/出错，立即复位本地状态机，确保零总线流量
  if (prog.state != ScanState::RUNNING) {
    if (s_phase != ScanPhase::IDLE) {
      s_phase = ScanPhase::IDLE;
      s_rxLen = 0;
      closeTcpClients();
    }
    return;
  }

  const ScanConfig &cfg = registerScanGetConfig();

  switch (s_phase) {
  case ScanPhase::IDLE:
    s_phase = ScanPhase::SEND;
    break;

  case ScanPhase::SEND:
    if (!sendRequest(cfg)) {
      s_phase = ScanPhase::IDLE;
      closeTcpClients();
      return;
    }
    s_phase = ScanPhase::WAIT_RESP;
    break;

  case ScanPhase::WAIT_RESP:
    if (cfg.protocol == ScanProtocol::RTU) {
      pollRtuResponse(cfg);
    } else {
      pollTcpResponse(cfg);
    }
    break;

  case ScanPhase::GAP:
    if (cfg.intervalMs == 0 || (millis() - s_phaseStartMs >= cfg.intervalMs)) {
      s_phase = ScanPhase::SEND;
    }
    break;
  }
}
