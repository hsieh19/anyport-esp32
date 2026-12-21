#include "ScanController.h"
#include "../domain/AppTypes.h"
#include "../domain/RegisterScanDomain.h"
#include "HttpApiServer.h"
#include <ArduinoJson.h>

static const char *scanStateToStr(ScanState st) {
  switch (st) {
  case ScanState::IDLE:
    return "idle";
  case ScanState::RUNNING:
    return "running";
  case ScanState::COMPLETED:
    return "completed";
  case ScanState::STOPPED:
    return "stopped";
  case ScanState::ERROR:
    return "error";
  default:
    return "idle";
  }
}

static void handleScanStart() {
  if (!apiRequireJson()) return;
  if (!apiHasBody()) {
    apiError(400, "missing_body");
    return;
  }

  if (g_workMode != WorkMode::REGISTER_SCAN) {
    apiError(400, "mode_not_register_scan");
    return;
  }

  if (registerScanGetProgress().state == ScanState::RUNNING) {
    apiError(409, "scan_already_running");
    return;
  }

  StaticJsonDocument<512> doc;
  DeserializationError jsonErr = deserializeJson(doc, apiBody());
  if (jsonErr || !doc.is<JsonObject>()) {
    apiError(400, "invalid_json");
    return;
  }

  JsonObject o = doc.as<JsonObject>();
  ScanConfig cfg = registerScanGetConfig();
  String err;

  uint8_t proto = static_cast<uint8_t>(cfg.protocol);
  if (!apiNum(o, "protocol", 0, 1, proto, err)) {
    apiError(400, err);
    return;
  }
  cfg.protocol = static_cast<ScanProtocol>(proto);

  uint8_t stype = static_cast<uint8_t>(cfg.scanType);
  if (!apiNum(o, "scanType", 0, 1, stype, err)) {
    apiError(400, err);
    return;
  }
  cfg.scanType = static_cast<ScanType>(stype);

  if (!apiStr(o, "targetIp", 64, cfg.targetIp, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "targetPort", 1, 65535, cfg.targetPort, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "netInterface", 0, 2, cfg.netInterface, err)) {
    apiError(400, err);
    return;
  }

  if (!apiNum(o, "startSlaveId", 1, 247, cfg.startSlaveId, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "endSlaveId", 1, 247, cfg.endSlaveId, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "probeFuncCode", 1, 4, cfg.probeFuncCode, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "probeAddr", 0, 65535, cfg.probeAddr, err)) {
    apiError(400, err);
    return;
  }

  if (!apiNum(o, "slaveId", 1, 247, cfg.slaveId, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "funcCode", 1, 4, cfg.funcCode, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "startAddr", 0, 65535, cfg.startAddr, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "endAddr", 0, 65535, cfg.endAddr, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "batchSize", 1, 125, cfg.batchSize, err)) {
    apiError(400, err);
    return;
  }
  if (o.containsKey("adaptiveSplit")) {
    cfg.adaptiveSplit = o["adaptiveSplit"].as<bool>();
  }

  if (!apiNum(o, "timeoutMs", 50, 3000, cfg.timeoutMs, err)) {
    apiError(400, err);
    return;
  }
  if (!apiNum(o, "intervalMs", 0, 1000, cfg.intervalMs, err)) {
    apiError(400, err);
    return;
  }

  if (!registerScanStart(cfg, err)) {
    apiError(400, err);
    return;
  }

  apiOk(false);
}

static void handleScanStop() {
  if (!apiRequireJson()) return;
  registerScanStop();
  apiOk(false);
}

static void handleScanStatus() {
  ScanProgress p = registerScanGetProgress();
  const ScanConfig &cfg = registerScanGetConfig();

  StaticJsonDocument<512> doc;
  doc["state"] = scanStateToStr(p.state);
  doc["protocol"] = static_cast<uint8_t>(cfg.protocol);
  doc["scanType"] = static_cast<uint8_t>(cfg.scanType);
  doc["totalSteps"] = p.totalSteps;
  doc["doneSteps"] = p.doneSteps;
  doc["percent"] = (p.totalSteps > 0)
                       ? static_cast<uint32_t>(
                             (static_cast<uint64_t>(p.doneSteps) * 100) /
                             p.totalSteps)
                       : 0;
  doc["currentTarget"] = p.currentTarget;
  doc["elapsedMs"] = p.elapsedMs;
  doc["timeoutCount"] = p.timeoutCount;
  doc["errorCount"] = p.errorCount;
  doc["truncated"] = p.truncated;
  doc["errorMessage"] = p.errorMessage;
  doc["slaveCount"] = registerScanGetSlaveCount();
  doc["registerCount"] = registerScanGetRegisterCount();

  String out;
  serializeJson(doc, out);
  apiSendJson(200, out);
}

static void handleScanResult() {
  ScanProgress p = registerScanGetProgress();
  const ScanConfig &cfg = registerScanGetConfig();

  size_t offset = 0;
  size_t limit = MAX_SCAN_REGISTERS;
  String offArg = apiQueryArg("offset");
  String limArg = apiQueryArg("limit");
  if (offArg.length() > 0) {
    long v = offArg.toInt();
    if (v > 0) offset = static_cast<size_t>(v);
  }
  if (limArg.length() > 0) {
    long v = limArg.toInt();
    if (v > 0) limit = static_cast<size_t>(v);
  }

  apiChunkBegin(200, "application/json");
  String chunk;
  chunk.reserve(1536);

  char headBuf[320];
  snprintf(headBuf, sizeof(headBuf),
           "{\"state\":\"%s\",\"protocol\":%u,\"scanType\":%u,"
           "\"slaveId\":%u,\"funcCode\":%u,\"truncated\":%s,",
           scanStateToStr(p.state), static_cast<unsigned>(cfg.protocol),
           static_cast<unsigned>(cfg.scanType),
           static_cast<unsigned>(cfg.slaveId),
           static_cast<unsigned>(cfg.funcCode),
           p.truncated ? "true" : "false");
  chunk += headBuf;

  // 输出在线从站列表
  size_t totalSlaves = registerScanGetSlaveCount();
  snprintf(headBuf, sizeof(headBuf), "\"slaveTotal\":%u,\"slaves\":[",
           static_cast<unsigned>(totalSlaves));
  chunk += headBuf;

  size_t slaveStart = (cfg.scanType == ScanType::SLAVE_ID) ? offset : 0;
  size_t slaveEnd = (cfg.scanType == ScanType::SLAVE_ID &&
                     slaveStart + limit < totalSlaves)
                        ? (slaveStart + limit)
                        : totalSlaves;

  for (size_t i = slaveStart; i < slaveEnd; i++) {
    const ScanSlaveResult &sr = registerScanGetSlaveAt(i);
    char item[64];
    snprintf(item, sizeof(item), "%s{\"id\":%u,\"rtt\":%u,\"exc\":%u}",
             (i > slaveStart) ? "," : "", static_cast<unsigned>(sr.slaveId),
             static_cast<unsigned>(sr.rttMs),
             static_cast<unsigned>(sr.exceptionCode));
    chunk += item;
    if (chunk.length() >= 1200) {
      apiChunkSend(chunk);
      chunk = "";
    }
  }

  // 输出寄存器扫描结果列表
  size_t totalRegs = registerScanGetRegisterCount();
  snprintf(headBuf, sizeof(headBuf), "],\"registerTotal\":%u,\"registers\":[",
           static_cast<unsigned>(totalRegs));
  chunk += headBuf;

  size_t regStart = (cfg.scanType == ScanType::REGISTER) ? offset : 0;
  size_t regEnd = (cfg.scanType == ScanType::REGISTER &&
                   regStart + limit < totalRegs)
                      ? (regStart + limit)
                      : totalRegs;

  for (size_t i = regStart; i < regEnd; i++) {
    const ScanRegisterResult &rr = registerScanGetRegisterAt(i);
    char item[64];
    snprintf(item, sizeof(item), "%s{\"addr\":%u,\"val\":%u,\"fc\":%u}",
             (i > regStart) ? "," : "", static_cast<unsigned>(rr.addr),
             static_cast<unsigned>(rr.value),
             static_cast<unsigned>(rr.funcCode));
    chunk += item;
    if (chunk.length() >= 1200) {
      apiChunkSend(chunk);
      chunk = "";
    }
  }

  chunk += "]}";
  apiChunkSend(chunk);
  apiChunkEnd();
}

void registerScanRoutes() {
  apiRegisterRoute("/api/scan/start", HTTP_POST, handleScanStart);
  apiRegisterRoute("/api/scan/stop", HTTP_POST, handleScanStop);
  apiRegisterRoute("/api/scan/status", HTTP_GET, handleScanStatus);
  apiRegisterRoute("/api/scan/result", HTTP_GET, handleScanResult);
}
