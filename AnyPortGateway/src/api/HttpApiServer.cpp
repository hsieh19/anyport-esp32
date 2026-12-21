#include "HttpApiServer.h"
#include "../infra/NetworkManager.h"
#include "ScanController.h"
#include "SimulatorController.h"
#include "SystemController.h"
#include <Ethernet.h>
#include <pgmspace.h>

static WebServer s_wifiHttpServer(80);
static EspEthernetServer s_ethHttpServer(80);
static bool s_ethHttpEnabled = false;

static const char *API_HEADER_KEYS[] = {"Content-Type"};

// 统一路由表（WiFi 与 W5500 共享同一套业务处理器）
struct ApiRouteEntry {
  const char *uri;
  HTTPMethod method;
  ApiHandlerFn handler;
};
static const size_t MAX_API_ROUTES = 32;
static ApiRouteEntry s_routes[MAX_API_ROUTES];
static size_t s_routeCount = 0;

struct ApiUploadRouteEntry {
  const char *uri;
  ApiHandlerFn doneHandler;
  ApiUploadFn uploadHandler;
};
static const size_t MAX_UPLOAD_ROUTES = 2;
static ApiUploadRouteEntry s_uploadRoutes[MAX_UPLOAD_ROUTES];
static size_t s_uploadRouteCount = 0;

// W5500 当前活跃请求上下文（nullptr 表示当前请求来自 WiFi）
static EthernetClient *s_ethClient = nullptr;
static String s_ethContentType;
static String s_ethBody;
static String s_ethQuery;
static bool s_ethHasBody = false;

static const size_t ETH_HTTP_MAX_BODY = 4096;
static const unsigned long ETH_HTTP_TIMEOUT_MS = 300; // 同步处理会阻塞主循环，慢请求尽早放弃
static const unsigned long ETH_UPLOAD_IDLE_TIMEOUT_MS = 4000;

static const char *httpStatusText(int code) {
  switch (code) {
  case 200:
    return "OK";
  case 204:
    return "No Content";
  case 400:
    return "Bad Request";
  case 404:
    return "Not Found";
  case 408:
    return "Request Timeout";
  case 409:
    return "Conflict";
  case 413:
    return "Payload Too Large";
  case 415:
    return "Unsupported Media Type";
  case 500:
    return "Internal Server Error";
  case 502:
    return "Bad Gateway";
  case 503:
    return "Service Unavailable";
  default:
    return "OK";
  }
}

// 每次 write 在 W5500 上都会立即发包：尽量先拼成一个缓冲，再按约 1 个 MSS 分片写出
static const size_t ETH_WRITE_SLICE = 1400;

static void ethWriteAll(EthernetClient &c, const uint8_t *data, size_t len) {
  size_t sent = 0;
  while (sent < len) {
    size_t n = len - sent;
    if (n > ETH_WRITE_SLICE) n = ETH_WRITE_SLICE;
    if (c.write(data + sent, n) == 0) return;
    sent += n;
  }
}

static String ethBuildHeaders(int code, const char *contentType,
                              int contentLength, bool chunked = false) {
  String h;
  h.reserve(256);
  h += "HTTP/1.1 ";
  h += code;
  h += ' ';
  h += httpStatusText(code);
  h += "\r\nAccess-Control-Allow-Origin: *\r\n"
       "Access-Control-Allow-Methods: GET, POST, OPTIONS\r\n"
       "Access-Control-Allow-Headers: Content-Type\r\n"
       "Access-Control-Allow-Private-Network: true\r\n"
       "Cache-Control: no-cache\r\n";
  if (contentType && contentType[0]) {
    h += "Content-Type: ";
    h += contentType;
    h += "\r\n";
  }
  if (chunked) {
    h += "Transfer-Encoding: chunked\r\n";
  } else if (contentLength >= 0) {
    h += "Content-Length: ";
    h += contentLength;
    h += "\r\n";
  }
  h += "Connection: close\r\n\r\n";
  return h;
}

static void ethWriteHeaders(EthernetClient &c, int code, const char *contentType,
                            int contentLength, bool chunked = false) {
  String h = ethBuildHeaders(code, contentType, contentLength, chunked);
  ethWriteAll(c, reinterpret_cast<const uint8_t *>(h.c_str()), h.length());
}
void apiRegisterRoute(const char *uri, HTTPMethod method,
                      ApiHandlerFn handler) {
  s_wifiHttpServer.on(uri, method, handler);
  if (s_routeCount < MAX_API_ROUTES) {
    s_routes[s_routeCount++] = {uri, method, handler};
  }
}

void apiRegisterUploadRoute(const char *uri, ApiHandlerFn doneHandler,
                            ApiUploadFn uploadHandler) {
  s_wifiHttpServer.on(uri, HTTP_POST, doneHandler, [uploadHandler]() {
    HTTPUpload &u = s_wifiHttpServer.upload();
    if (u.status == UPLOAD_FILE_START) {
      uploadHandler(ApiUploadPhase::START, nullptr, 0);
    } else if (u.status == UPLOAD_FILE_WRITE) {
      uploadHandler(ApiUploadPhase::WRITE, u.buf, u.currentSize);
    } else if (u.status == UPLOAD_FILE_END) {
      uploadHandler(ApiUploadPhase::END, nullptr, 0);
    } else if (u.status == UPLOAD_FILE_ABORTED) {
      uploadHandler(ApiUploadPhase::ABORT, nullptr, 0);
    }
  });
  if (s_uploadRouteCount < MAX_UPLOAD_ROUTES) {
    s_uploadRoutes[s_uploadRouteCount++] = {uri, doneHandler, uploadHandler};
  }
}

String apiBody() {
  return s_ethClient ? s_ethBody : s_wifiHttpServer.arg("plain");
}

bool apiHasBody() {
  return s_ethClient ? s_ethHasBody : s_wifiHttpServer.hasArg("plain");
}

String apiQueryArg(const char *name) {
  if (!s_ethClient) return s_wifiHttpServer.arg(name);
  String key = String(name) + "=";
  int start = 0;
  while (start < static_cast<int>(s_ethQuery.length())) {
    int amp = s_ethQuery.indexOf('&', start);
    String pair =
        (amp < 0) ? s_ethQuery.substring(start) : s_ethQuery.substring(start, amp);
    if (pair.startsWith(key)) return pair.substring(key.length());
    if (amp < 0) break;
    start = amp + 1;
  }
  return "";
}

void apiSend(int code, const char *contentType, const String &body) {
  if (s_ethClient) {
    String out = ethBuildHeaders(code, contentType, body.length());
    out += body;
    ethWriteAll(*s_ethClient, reinterpret_cast<const uint8_t *>(out.c_str()),
                out.length());
    return;
  }
  s_wifiHttpServer.sendHeader("Cache-Control", "no-cache");
  s_wifiHttpServer.send(code, contentType, body);
}

void apiSendP(int code, const char *contentType, PGM_P body) {
  if (s_ethClient) {
    size_t total = strlen_P(body);
    ethWriteHeaders(*s_ethClient, code, contentType, static_cast<int>(total));
    uint8_t buf[ETH_WRITE_SLICE];
    size_t sent = 0;
    while (sent < total) {
      size_t n = total - sent;
      if (n > sizeof(buf)) n = sizeof(buf);
      memcpy_P(buf, body + sent, n);
      ethWriteAll(*s_ethClient, buf, n);
      sent += n;
    }
    return;
  }
  s_wifiHttpServer.sendHeader("Cache-Control", "no-cache");
  s_wifiHttpServer.send_P(code, contentType, body);
}

void apiChunkBegin(int code, const char *contentType) {
  if (s_ethClient) {
    ethWriteHeaders(*s_ethClient, code, contentType, -1, true);
    return;
  }
  s_wifiHttpServer.sendHeader("Cache-Control", "no-cache");
  s_wifiHttpServer.setContentLength(CONTENT_LENGTH_UNKNOWN);
  s_wifiHttpServer.send(code, contentType, "");
}

void apiChunkSend(const String &chunk) {
  if (chunk.length() == 0) return;
  if (s_ethClient) {
    char head[12];
    int hn = snprintf(head, sizeof(head), "%x\r\n", static_cast<unsigned>(chunk.length()));
    String out;
    out.reserve(hn + chunk.length() + 2);
    out.concat(head, hn);
    out += chunk;
    out += "\r\n";
    ethWriteAll(*s_ethClient, reinterpret_cast<const uint8_t *>(out.c_str()),
                out.length());
    return;
  }
  s_wifiHttpServer.sendContent(chunk);
}

void apiChunkEnd() {
  if (s_ethClient) {
    s_ethClient->print("0\r\n\r\n");
    return;
  }
  s_wifiHttpServer.sendContent("");
}

void apiSendJson(int code, const String &json) {
  apiSend(code, "application/json", json);
}

void apiError(int code, const String &message) {
  StaticJsonDocument<192> doc;
  doc["ok"] = false;
  doc["error"] = message;
  String out;
  serializeJson(doc, out);
  apiSendJson(code, out);
}

void apiOk(bool restart) {
  apiSendJson(200,
              restart ? "{\"ok\":true,\"restart\":true}" : "{\"ok\":true}");
}

bool apiRequireJson() {
  String ct =
      s_ethClient ? s_ethContentType : s_wifiHttpServer.header("Content-Type");
  ct.toLowerCase();
  if (ct.startsWith("application/json")) return true;
  apiError(415, "content_type_must_be_application_json");
  return false;
}

static void apiNotFound() {
  if (s_wifiHttpServer.method() == HTTP_OPTIONS) {
    s_wifiHttpServer.sendHeader("Access-Control-Allow-Private-Network", "true");
    s_wifiHttpServer.sendHeader("Access-Control-Max-Age", "600");
    s_wifiHttpServer.send(204);
    return;
  }
  apiError(404, "not_found");
}

bool apiStr(JsonObject o, const char *k, size_t maxLen, String &out,
            String &err) {
  if (!o.containsKey(k)) return true;
  JsonVariant v = o[k];
  if (!v.is<const char *>()) {
    err = String(k) + "_must_be_string";
    return false;
  }
  String s = v.as<const char *>();
  if (s.length() > maxLen) {
    err = String(k) + "_too_long";
    return false;
  }
  out = s;
  return true;
}

bool apiSecret(JsonObject o, const char *k, size_t maxLen, String &out,
               String &err) {
  String s;
  if (!apiStr(o, k, maxLen, s, err)) return false;
  if (s.length() > 0 && s != API_MASK) out = s;
  return true;
}

bool apiIp(JsonObject o, const char *k, IPAddress &out, bool &present,
           String &err) {
  present = o.containsKey(k);
  if (!present) return true;
  String s;
  if (!apiStr(o, k, 15, s, err)) return false;
  if (s.length() == 0) {
    out = IPAddress(0, 0, 0, 0);
    return true;
  }
  if (!parseIpAddress(s.c_str(), out)) {
    err = String(k) + "_invalid_ip";
    return false;
  }
  return true;
}

static bool ethReadLine(EthernetClient &c, String &line,
                        unsigned long deadlineMs) {
  line = "";
  while (millis() < deadlineMs) {
    if (c.available()) {
      int ch = c.read();
      if (ch < 0) break;
      if (ch == '\n') return true;
      if (ch != '\r' && line.length() < 512) {
        line += static_cast<char>(ch);
      }
    } else if (!c.connected()) {
      return line.length() > 0;
    } else {
      delay(1);
    }
  }
  return false;
}

static String extractBoundary(const String &contentType) {
  int idx = contentType.indexOf("boundary=");
  if (idx < 0) return "";
  String b = contentType.substring(idx + 9);
  int semi = b.indexOf(';');
  if (semi >= 0) b = b.substring(0, semi);
  b.trim();
  if (b.startsWith("\"") && b.endsWith("\"") && b.length() >= 2) {
    b = b.substring(1, b.length() - 1);
  }
  return b;
}

static int findBytes(const uint8_t *hay, size_t hayLen, const uint8_t *needle,
                     size_t needleLen) {
  if (needleLen == 0 || hayLen < needleLen) return -1;
  for (size_t i = 0; i <= hayLen - needleLen; i++) {
    if (hay[i] == needle[0] && memcmp(hay + i, needle, needleLen) == 0) {
      return static_cast<int>(i);
    }
  }
  return -1;
}

// 有线 W5500 流式 multipart/form-data 解析：不缓存整个固件，边收边喂给 uploadHandler
static void handleEthUpload(EthernetClient &client, size_t contentLen,
                            const ApiUploadRouteEntry &route) {
  String boundary = extractBoundary(s_ethContentType);
  if (boundary.length() == 0 || boundary.length() > 96 || contentLen == 0) {
    ethWriteHeaders(client, 400, "application/json", 38);
    client.print("{\"ok\":false,\"error\":\"invalid_multipart\"}");
    client.flush();
    client.stop();
    return;
  }

  String markerStr = "\r\n--" + boundary;
  const uint8_t *marker = reinterpret_cast<const uint8_t *>(markerStr.c_str());
  const size_t markerLen = markerStr.length();

  uint8_t workBuf[1024 + 128];
  size_t workLen = 0;
  size_t totalRead = 0;
  bool headerDone = false;
  bool fileDone = false;
  unsigned long idleStart = millis();

  s_ethClient = &client;
  while (totalRead < contentLen && !fileDone) {
    int avail = client.available();
    if (avail <= 0) {
      if (!client.connected()) break;
      if (millis() - idleStart > ETH_UPLOAD_IDLE_TIMEOUT_MS) break;
      delay(1);
      continue;
    }
    idleStart = millis();

    size_t canRead = sizeof(workBuf) - workLen;
    size_t remain = contentLen - totalRead;
    if (canRead > remain) canRead = remain;
    if (canRead > static_cast<size_t>(avail)) canRead = avail;
    int n = client.read(workBuf + workLen, canRead);
    if (n <= 0) continue;
    workLen += static_cast<size_t>(n);
    totalRead += static_cast<size_t>(n);

    if (!headerDone) {
      static const uint8_t HDR_END[4] = {'\r', '\n', '\r', '\n'};
      int pos = findBytes(workBuf, workLen, HDR_END, 4);
      if (pos < 0) {
        if (workLen >= 1024) break;
        continue;
      }
      headerDone = true;
      route.uploadHandler(ApiUploadPhase::START, nullptr, 0);
      size_t skip = static_cast<size_t>(pos) + 4;
      workLen -= skip;
      if (workLen > 0) memmove(workBuf, workBuf + skip, workLen);
    }

    if (headerDone && workLen > 0) {
      int mpos = findBytes(workBuf, workLen, marker, markerLen);
      if (mpos >= 0) {
        if (mpos > 0) {
          route.uploadHandler(ApiUploadPhase::WRITE, workBuf,
                              static_cast<size_t>(mpos));
        }
        fileDone = true;
        break;
      }
      // 保留末尾 (markerLen - 1) 字节用于跨块 boundary 拼接检测
      size_t keep = markerLen - 1;
      if (workLen > keep) {
        size_t flushLen = workLen - keep;
        route.uploadHandler(ApiUploadPhase::WRITE, workBuf, flushLen);
        memmove(workBuf, workBuf + flushLen, keep);
        workLen = keep;
      }
    }
  }

  // 排空尾部剩余字节（例如 "--\r\n"）避免客户端 RST
  unsigned long drainStart = millis();
  while (totalRead < contentLen && client.connected() &&
         millis() - drainStart < 500) {
    if (client.available()) {
      uint8_t dump[128];
      int n = client.read(dump, sizeof(dump));
      if (n > 0) totalRead += static_cast<size_t>(n);
    } else {
      delay(1);
    }
  }

  if (!headerDone || !fileDone) {
    route.uploadHandler(ApiUploadPhase::ABORT, nullptr, 0);
    apiError(408, "upload_incomplete");
  } else {
    route.uploadHandler(ApiUploadPhase::END, nullptr, 0);
    route.doneHandler();
  }
  s_ethClient = nullptr;
  s_ethQuery = "";
  s_ethContentType = "";
  client.flush();
  client.stop();
}

static void handleEthHttpClient(EthernetClient &client) {
  unsigned long deadline = millis() + ETH_HTTP_TIMEOUT_MS;
  String reqLine;
  if (!ethReadLine(client, reqLine, deadline) || reqLine.length() == 0) {
    client.stop();
    return;
  }

  int sp1 = reqLine.indexOf(' ');
  int sp2 = (sp1 > 0) ? reqLine.indexOf(' ', sp1 + 1) : -1;
  if (sp1 <= 0 || sp2 <= sp1) {
    client.stop();
    return;
  }

  String methodStr = reqLine.substring(0, sp1);
  String uri = reqLine.substring(sp1 + 1, sp2);
  s_ethQuery = "";
  int qIdx = uri.indexOf('?');
  if (qIdx >= 0) {
    s_ethQuery = uri.substring(qIdx + 1);
    uri = uri.substring(0, qIdx);
  }

  HTTPMethod method = HTTP_ANY;
  if (methodStr == "GET") {
    method = HTTP_GET;
  } else if (methodStr == "POST") {
    method = HTTP_POST;
  } else if (methodStr == "OPTIONS") {
    method = HTTP_OPTIONS;
  }

  s_ethContentType = "";
  s_ethBody = "";
  s_ethHasBody = false;
  size_t contentLen = 0;

  String hdrLine;
  while (ethReadLine(client, hdrLine, deadline)) {
    if (hdrLine.length() == 0) break;
    int colon = hdrLine.indexOf(':');
    if (colon <= 0) continue;
    String key = hdrLine.substring(0, colon);
    key.trim();
    key.toLowerCase();
    String val = hdrLine.substring(colon + 1);
    val.trim();
    if (key == "content-type") {
      s_ethContentType = val;
    } else if (key == "content-length") {
      contentLen = static_cast<size_t>(val.toInt());
    }
  }

  if (method == HTTP_POST) {
    for (size_t i = 0; i < s_uploadRouteCount; i++) {
      if (uri == s_uploadRoutes[i].uri) {
        handleEthUpload(client, contentLen, s_uploadRoutes[i]);
        return;
      }
    }
  }

  if (contentLen > ETH_HTTP_MAX_BODY) {
    ethWriteHeaders(client, 413, "application/json", 32);
    client.print("{\"ok\":false,\"error\":\"too_large\"}");
    client.flush();
    client.stop();
    return;
  }

  if (contentLen > 0) {
    s_ethBody.reserve(contentLen);
    unsigned long bodyDeadline = millis() + ETH_HTTP_TIMEOUT_MS;
    while (s_ethBody.length() < contentLen && millis() < bodyDeadline) {
      while (client.available() && s_ethBody.length() < contentLen) {
        int ch = client.read();
        if (ch < 0) break;
        s_ethBody += static_cast<char>(ch);
        bodyDeadline = millis() + ETH_HTTP_TIMEOUT_MS;
      }
      if (s_ethBody.length() < contentLen) {
        if (!client.connected()) break;
        delay(1);
      }
    }
    if (s_ethBody.length() < contentLen) {
      ethWriteHeaders(client, 408, "application/json", 30);
      client.print("{\"ok\":false,\"error\":\"timeout\"}");
      client.flush();
      client.stop();
      return;
    }
    s_ethHasBody = true;
  }

  if (method == HTTP_OPTIONS) {
    ethWriteHeaders(client, 204, nullptr, 0);
    client.flush();
    client.stop();
    return;
  }

  s_ethClient = &client;
  bool matched = false;
  for (size_t i = 0; i < s_routeCount; i++) {
    if (s_routes[i].method == method && uri == s_routes[i].uri) {
      s_routes[i].handler();
      matched = true;
      break;
    }
  }
  if (!matched) {
    apiError(404, "not_found");
  }
  s_ethClient = nullptr;
  s_ethBody = "";
  s_ethContentType = "";
  s_ethHasBody = false;

  client.flush();
  client.stop();
}

void httpServerInit() {
  s_wifiHttpServer.enableCORS(true);
  s_wifiHttpServer.collectHeaders(API_HEADER_KEYS, 1);
  s_wifiHttpServer.onNotFound(apiNotFound);

  s_routeCount = 0;
  s_uploadRouteCount = 0;
  registerSystemRoutes();
  registerSimulatorRoutes();
  registerScanRoutes();

  s_wifiHttpServer.begin();

  s_ethHttpEnabled = false; // 由 httpServerLoop 按 W5500 在位状态 (含热插拔) 启停
}

void httpServerLoop() {
  s_wifiHttpServer.handleClient();

  bool ethReady = ethIsHardwareReady();
  if (ethReady && !s_ethHttpEnabled) {
    s_ethHttpServer.begin();
    s_ethHttpEnabled = true;
    APP_PRINTLN("[HTTP] Ethernet management API started on port 80");
  } else if (!ethReady && s_ethHttpEnabled) {
    s_ethHttpEnabled = false;
    APP_PRINTLN("[HTTP] Ethernet management API stopped (W5500 removed)");
  }

  if (s_ethHttpEnabled) {
    EthernetClient ethClient = s_ethHttpServer.accept();
    if (ethClient) {
      handleEthHttpClient(ethClient);
    }
  }
}
