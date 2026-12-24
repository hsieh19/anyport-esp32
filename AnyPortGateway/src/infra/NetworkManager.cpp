#include "NetworkManager.h"
#include <esp_mac.h>
#include <esp_wifi.h>

uint8_t g_macAddress[6];

static bool s_tempApActive = false;
static unsigned long s_tempApIdleSinceMs = 0;
static const unsigned long TEMP_AP_IDLE_TIMEOUT_MS = 180000UL; // 无客户端连接持续 3 分钟后关闭临时 AP
static unsigned long s_lastReconnectAttemptMs = 0;
static const unsigned long WIFI_RECONNECT_INTERVAL_MS = 20000UL;    // 纯 STA 断线后台重连间隔 (20s)
static const unsigned long AP_STA_RECONNECT_INTERVAL_MS = 60000UL;  // AP+STA 兜底模式重连冷却间隔 (60s)
static const unsigned long STA_CONNECT_TIMEOUT_MS = 15000UL;        // 开机/后台单次 STA 连接窗口 (15s，覆盖全信道扫描 + 认证 + 慢速 DHCP)
static const unsigned long AP_STA_RECONNECT_WINDOW_MS = STA_CONNECT_TIMEOUT_MS; // AP+STA 单次脉冲重连最大耗时
static const unsigned long AP_FALLBACK_GRACE_MS = 180000UL;         // 回退 AP/BOOT 唤醒后前 3 分钟静默保障配网
static bool s_staRetryActive = false;
static unsigned long s_staRetryStartMs = 0;
static unsigned long s_apFallbackGraceUntilMs = 0;
static bool s_wifiWasConnected = false;

// W5500 异步链路巡检状态
static bool s_ethHardwareReady = false;
static bool s_ethLinkUp = false;
static unsigned long s_ethLastCheckMs = 0;
static unsigned long s_ethLastPhyRetryMs = 0;
static uint8_t s_ethRetryCount = 0; // 连续 PHY 恢复次数 (仅用于决定重试间隔)
static uint8_t s_ethPhyMode = 0;    // 0=HW 自协商, 1=强制 100M FD, 2=回到 HW，循环
static unsigned long s_ethLastProbeMs = 0;
static const unsigned long ETH_HOTPLUG_PROBE_INTERVAL_MS = 3000UL;
static const unsigned long ETH_PHY_SLOW_RETRY_INTERVAL_MS = 15000UL;
static const unsigned long ETH_LINK_POLL_INTERVAL_MS = 500UL;
static const unsigned long ETH_PHY_RETRY_INTERVAL_MS = 4000UL;

// BOOT 键 (GPIO 9) 非阻塞消抖状态
static bool s_bootKeyPressed = false;
static bool s_bootKeyHandled = false;
static unsigned long s_bootKeyDownMs = 0;
static const unsigned long BOOT_KEY_DEBOUNCE_MS = 80UL;

// 统一应用工业级 WiFi 射频与低延迟优化：
// 1. 彻底关闭 Modem Sleep 省电休眠 (WIFI_PS_NONE)，消除数千毫秒的 DTIM 唤醒延迟与弱信号丢包
// 2. W5500 在位时降至 15dBm 降低瞬态峰值电流防止供电跌落；无 W5500 时锁定 19.5dBm 最大功率
// 3. STA 与 SoftAP 均锁定 20MHz 窄频宽 (HT20)，降低 3dB 底噪并提升工业现场抗邻频干扰与终端兼容性
static void applyWifiRfOptimizations() {
  WiFi.setSleep(false);
  esp_wifi_set_ps(WIFI_PS_NONE);
  WiFi.setTxPower(s_ethHardwareReady ? WIFI_POWER_15dBm : WIFI_POWER_19_5dBm);
  wifi_mode_t mode = WiFi.getMode();
  if (mode == WIFI_STA || mode == WIFI_AP_STA) {
    esp_wifi_set_bandwidth(WIFI_IF_STA, WIFI_BW_HT20);
  }
  if (mode == WIFI_AP || mode == WIFI_AP_STA) {
    esp_wifi_set_bandwidth(WIFI_IF_AP, WIFI_BW_HT20);
  }
}

// 停止底层 STA 自动重连与扫描，把单射频完全归还给 SoftAP
static void stopStaScanForAp() {
  WiFi.setAutoReconnect(false);
  WiFi.disconnect(false);
  s_staRetryActive = false;
}

// 按 UTF-8 字符边界安全截断字符串至指定字节数以内 (IEEE 802.11 SSID 最大 32 字节)
static String truncateUtf8Bytes(const String &input, size_t maxBytes) {
  if (input.length() <= maxBytes) return input;
  size_t len = maxBytes;
  while (len > 0 && (static_cast<uint8_t>(input[len]) & 0xC0) == 0x80) {
    len--;
  }
  return input.substring(0, len);
}

// 获取芯片 MAC 后 4 位十六进制后缀，用于未改名设备的唯一区分 (如 anyport-A1B2)
static String getMacSuffix4() {
  uint64_t mac = ESP.getEfuseMac();
  uint16_t tail = static_cast<uint16_t>((mac >> 32) & 0xFFFF);
  char buf[5];
  snprintf(buf, sizeof(buf), "%04X", tail);
  return String(buf);
}

// 解析 AP 热点 SSID：优先使用用户自定义的网关设备名称；未改名/为空时回退为 anyport-<MAC后4位>
static String resolveApSsid() {
  String name = g_dualMasterConfig.gatewayName;
  name.trim();
  if (name.length() == 0 || name == "AnyPort 网关") {
    return String(WIFI_AP_SSID) + "-" + getMacSuffix4();
  }
  String ssid = truncateUtf8Bytes(name, 32);
  return ssid.length() > 0 ? ssid : (String(WIFI_AP_SSID) + "-" + getMacSuffix4());
}

// 解析 STA DHCP Hostname (仅保留 ASCII 字母/数字/连字符，便于路由器列表识别 72 台设备)
static String resolveWifiHostname() {
  String name = g_dualMasterConfig.gatewayName;
  name.trim();
  String host;
  if (name.length() > 0 && name != "AnyPort 网关") {
    for (size_t i = 0; i < name.length() && host.length() < 32; i++) {
      char c = name[i];
      if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
          (c >= '0' && c <= '9') || c == '-') {
        host += c;
      } else if (c == '_' || c == ' ') {
        host += '-';
      }
    }
  }
  while (host.startsWith("-")) host.remove(0, 1);
  while (host.endsWith("-")) host.remove(host.length() - 1);
  if (host.length() == 0) {
    host = String(WIFI_AP_SSID) + "-" + getMacSuffix4();
  }
  return host;
}

// 按持久化配置发起一次 STA 连接 (Hostname 已在 initWifi 中于 STA 启动前设置)
static void beginStaConnect() {
  WiFi.setScanMethod(WIFI_ALL_CHANNEL_SCAN);
  WiFi.setSortMethod(WIFI_CONNECT_AP_BY_SIGNAL);
  if (g_wifiStaConfig.staticIp &&
      static_cast<uint32_t>(g_wifiStaConfig.ip) != 0) {
    WiFi.config(g_wifiStaConfig.ip, g_wifiStaConfig.gateway,
                g_wifiStaConfig.subnet, g_wifiStaConfig.dns);
  }
  WiFi.begin(g_wifiStaConfig.ssid.c_str(), g_wifiStaConfig.password.c_str());
}

static void enableTempMaintenanceAp(const char *reason) {
  bool staConnected = (WiFi.status() == WL_CONNECTED);
  IPAddress staIp = staConnected ? WiFi.localIP() : IPAddress(0, 0, 0, 0);
  if (staConnected && staIp[0] == 192 && staIp[1] == 168 && staIp[2] == 4) {
    APP_PRINTLN("[WiFi] Warning: STA subnet (192.168.4.x) conflicts with SoftAP, skipping temporary AP");
    s_tempApActive = false;
    return;
  }

  String apSsid = resolveApSsid();
  // 不变量：只要 SoftAP 开启，关闭底层 autoReconnect，防止单射频被 STA 全信道扫描占满
  WiFi.setAutoReconnect(false);
  if (!staConnected && g_wifiStaConfig.valid) {
    stopStaScanForAp();
    delay(50);
  }

  wifi_mode_t curMode = WiFi.getMode();
  if ((curMode & WIFI_AP) == 0) {
    WiFi.mode(g_wifiStaConfig.valid ? WIFI_AP_STA : WIFI_AP);
    applyWifiRfOptimizations();
    delay(50);
    WiFi.softAP(apSsid.c_str(), WIFI_AP_PASSWORD);
  }

  unsigned long now = millis();
  if (staConnected) {
    s_tempApActive = true;
    s_tempApIdleSinceMs = now;
    APP_LOG("[WiFi] Temporary maintenance AP active (%s, SSID: %s, AP IP: %s, STA IP: %s, auto-off after 180s idle)",
            reason, apSsid.c_str(), WiFi.softAPIP().toString().c_str(),
            staIp.toString().c_str());
  } else if (g_wifiStaConfig.valid) {
    // STA 未连接时由维护 AP 兜底，重置 3 分钟静默保护期供现场配网
    s_tempApActive = false;
    s_apFallbackGraceUntilMs = now + AP_FALLBACK_GRACE_MS;
    s_lastReconnectAttemptMs = now;
    APP_LOG("[WiFi] Maintenance AP active (%s, SSID: %s, AP IP: %s, STA disconnected, silent grace 180s)",
            reason, apSsid.c_str(), WiFi.softAPIP().toString().c_str());
  } else {
    s_tempApActive = false;
    APP_LOG("[WiFi] Provisioning AP active (%s, SSID: %s, AP IP: %s, STA not configured)",
            reason, apSsid.c_str(), WiFi.softAPIP().toString().c_str());
  }
}

// -----------------------
// 1. W5500 底层 SPI 寄存器诊断与 PHYCFGR 操作
// -----------------------
static uint8_t readW5500CommonReg(uint16_t addr) {
  uint8_t cmd[3] = {static_cast<uint8_t>(addr >> 8),
                    static_cast<uint8_t>(addr & 0xFF), 0x00};
  SPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  digitalWrite(PIN_W5500_CS, LOW);
  SPI.transfer(cmd, 3);
  uint8_t val = SPI.transfer(0x00);
  digitalWrite(PIN_W5500_CS, HIGH);
  SPI.endTransaction();
  return val;
}

static void writeW5500CommonReg(uint16_t addr, uint8_t value) {
  uint8_t cmd[3] = {static_cast<uint8_t>(addr >> 8),
                    static_cast<uint8_t>(addr & 0xFF), 0x04};
  SPI.beginTransaction(SPISettings(1000000, MSBFIRST, SPI_MODE0));
  digitalWrite(PIN_W5500_CS, LOW);
  SPI.transfer(cmd, 3);
  SPI.transfer(value);
  digitalWrite(PIN_W5500_CS, HIGH);
  SPI.endTransaction();
}

static void writePhyCfgr(uint8_t value) {
  writeW5500CommonReg(0x002E, value);
}

static uint8_t readPhyCfgr() {
  return readW5500CommonReg(0x002E);
}

static void resetW5500Phy(uint8_t opmdc, bool hardwareMode) {
  uint8_t before = readPhyCfgr();
  APP_LOG("[W5500] PHYCFGR before: 0x%02X", before);

  uint8_t opmd = hardwareMode ? 0 : 1;

  // Step 1: 触发 PHY 复位 (RST=0)
  uint8_t resetVal = (0 << 7) | (opmd << 6) | ((opmdc & 0x07) << 3);
  writePhyCfgr(resetVal);
  delay(50);

  // Step 2: 释放复位 (RST=1)
  uint8_t normalVal = (1 << 7) | (opmd << 6) | ((opmdc & 0x07) << 3);
  writePhyCfgr(normalVal);
  delay(10);

  uint8_t after = readPhyCfgr();
  APP_LOG("[W5500] PHYCFGR after:  0x%02X (OPMD=%d, mode: %s)", after, opmd,
          opmdc == 0x07 ? "Auto-Negotiation" : "Forced 100M FD");
}

static void applyEthConfig() {
  esp_read_mac(g_macAddress, ESP_MAC_WIFI_STA);
  g_macAddress[0] = (g_macAddress[0] & 0xFC) | 0x02;

  if (g_ethConfig.valid) {
    Ethernet.begin(g_macAddress, g_ethConfig.ip, g_ethConfig.dns,
                   g_ethConfig.gateway, g_ethConfig.subnet);
    APP_PRINT("[W5500] Static IP: ");
    APP_PRINTLN(Ethernet.localIP());
  } else {
    Ethernet.begin(g_macAddress, IPAddress(0, 0, 0, 0));
    APP_PRINTLN("[W5500] Initialized (No Static IP configured)");
  }
}

static bool ethChipPresent() {
  return readW5500CommonReg(0x0039) == 0x04; // W5500 VERSIONR
}

static void ethHardwareReset() {
  digitalWrite(PIN_W5500_RST, LOW);
  delay(20);
  digitalWrite(PIN_W5500_RST, HIGH);
  delay(50);
}

// W5500 在位状态切换：同步 WiFi 功率策略 (在位 15dBm / 缺失 19.5dBm)
static void ethSetHardwareReady(bool ready) {
  if (s_ethHardwareReady == ready) return;
  s_ethHardwareReady = ready;
  s_ethLinkUp = false;
  s_ethRetryCount = 0;
  s_ethPhyMode = 0;
  if (WiFi.getMode() != WIFI_OFF) {
    WiFi.setTxPower(ready ? WIFI_POWER_15dBm : WIFI_POWER_19_5dBm);
  }
}

// 热插拔：W5500 缺失时周期探测 VERSIONR，发现后重新初始化
static void ethHotplugProbe(unsigned long now) {
  if (now - s_ethLastProbeMs < ETH_HOTPLUG_PROBE_INTERVAL_MS) return;
  s_ethLastProbeMs = now;
  if (!ethChipPresent()) return;

  APP_PRINTLN("[W5500] Hardware detected (hot-plug), initializing...");
  ethHardwareReset();
  applyEthConfig();
  if (Ethernet.hardwareStatus() == EthernetNoHardware) return;
  s_ethLastCheckMs = s_ethLastPhyRetryMs = now;
  ethSetHardwareReady(true);
  APP_LOG("[W5500] Ready, IP: %s", Ethernet.localIP().toString().c_str());
}

static void ethLinkLoop(unsigned long now) {
  if (!s_ethHardwareReady) {
    ethHotplugProbe(now);
    return;
  }
  if (now - s_ethLastCheckMs < ETH_LINK_POLL_INTERVAL_MS) {
    return;
  }
  s_ethLastCheckMs = now;

  // 芯片被拔出：标记不可用，交由热插拔探测恢复
  if (!ethChipPresent()) {
    APP_PRINTLN("[W5500] Hardware removed");
    ethSetHardwareReady(false);
    return;
  }

  bool linkOn = (Ethernet.linkStatus() == LinkON);
  if (linkOn) {
    if (!s_ethLinkUp) {
      s_ethLinkUp = true;
      s_ethRetryCount = 0;
      s_ethPhyMode = 0;
      APP_PRINTLN("[W5500] Link UP");
    }
    return;
  }

  if (s_ethLinkUp) {
    s_ethLinkUp = false;
    s_ethLastPhyRetryMs = now;
    APP_PRINTLN("[W5500] Link DOWN");
  }

  // 前 3 次每 4s 重试，之后降为每 15s
  unsigned long retryInterval = (s_ethRetryCount < 3)
                                    ? ETH_PHY_RETRY_INTERVAL_MS
                                    : ETH_PHY_SLOW_RETRY_INTERVAL_MS;
  if (now - s_ethLastPhyRetryMs < retryInterval) {
    return;
  }
  s_ethLastPhyRetryMs = now;

  // 非阻塞多轮 PHY 自适应恢复：HW 自协商 -> 强制 100M FD -> 回到 HW 自协商
  uint8_t stage = s_ethPhyMode;
  s_ethPhyMode = (s_ethPhyMode + 1) % 3;
  if (s_ethRetryCount < 3) {
    s_ethRetryCount++;
  }
  if (stage == 0) {
    APP_PRINTLN("[W5500] PHY reset (HW mode)...");
    resetW5500Phy(0x07, true);
  } else if (stage == 1) {
    APP_PRINTLN("[W5500] Forced 100M FD (SW mode)...");
    resetW5500Phy(0x03, false);
  } else {
    APP_PRINTLN("[W5500] Back to HW mode...");
    resetW5500Phy(0x07, true);
  }
}

// -----------------------
// 2. WiFi / NTP / W5500 初始化接口实现
// -----------------------
void initWifi() {
  pinMode(PIN_BOOT_KEY, INPUT_PULLUP);
  APP_LOG("[WiFi] TX Power policy: %s",
          s_ethHardwareReady ? "15.0dBm (W5500 present)" : "19.5dBm (No W5500)");
  WiFi.persistent(false);
  WiFi.disconnect(true);
  delay(100);

  s_wifiWasConnected = false;
  s_staRetryActive = false;
  s_apFallbackGraceUntilMs = 0;
  String apSsid = resolveApSsid();
  String hostname = resolveWifiHostname();
  if (g_wifiStaConfig.valid) {
    // Hostname 必须在 STA 网卡启动 (WiFi.mode) 前设置才能被 DHCP 上报
    WiFi.setHostname(hostname.c_str());
    WiFi.mode(WIFI_STA);
    applyWifiRfOptimizations();
    WiFi.setAutoReconnect(true);

    if (g_wifiStaConfig.staticIp &&
        static_cast<uint32_t>(g_wifiStaConfig.ip) != 0) {
      APP_PRINT("[WiFi] Static IP configured: ");
      APP_PRINTLN(g_wifiStaConfig.ip);
    }
    APP_PRINT("WiFi Connecting to: ");
    APP_PRINTLN(g_wifiStaConfig.ssid);
    beginStaConnect();

    unsigned long start = millis();
    while (WiFi.status() != WL_CONNECTED && (millis() - start) < STA_CONNECT_TIMEOUT_MS) {
      delay(100);
    }

    if (WiFi.status() != WL_CONNECTED) {
      APP_PRINTLN("WiFi Timed out, falling back to AP+STA (STA scan paused for 180s)");
      stopStaScanForAp();
      delay(50);
      WiFi.mode(WIFI_AP_STA);
      applyWifiRfOptimizations();
      delay(100);
      WiFi.softAP(apSsid.c_str(), WIFI_AP_PASSWORD);
      s_tempApActive = false;
      unsigned long now = millis();
      s_lastReconnectAttemptMs = now;
      s_apFallbackGraceUntilMs = now + AP_FALLBACK_GRACE_MS;
    } else {
      s_wifiWasConnected = true;
      IPAddress staIp = WiFi.localIP();
      APP_LOG("[WiFi] STA connected, IP: %s, Hostname: %s, BSSID: %s, RSSI: %d dBm",
              staIp.toString().c_str(), hostname.c_str(),
              WiFi.BSSIDstr().c_str(), WiFi.RSSI());

      // 无论 DHCP 还是静态 IP，每次开机联网后均开启 3 分钟临时维护 AP，防止 IP 漂移、遗忘或静态 IP 配错失联
      enableTempMaintenanceAp("boot");
    }
  } else {
    WiFi.setAutoReconnect(false);
    WiFi.mode(WIFI_AP);
    applyWifiRfOptimizations();
    delay(100);
    WiFi.softAP(apSsid.c_str(), WIFI_AP_PASSWORD);
    s_tempApActive = false;
  }

  if (WiFi.status() != WL_CONNECTED) {
    APP_PRINT("WiFi AP mode started, SSID: ");
    APP_PRINTLN(apSsid);
    APP_PRINT("AP IP: ");
    APP_PRINTLN(WiFi.softAPIP());
  }
}

void networkLoop() {
  unsigned long now = millis();

  // 0. W5500 异步链路巡检与恢复 (内部 PHY 复位可能耗时 ~60ms，随后刷新 now 防止后续时间差下溢)
  ethLinkLoop(now);
  now = millis();

  // 1. 非阻塞轮询板载 BOOT 键 (GPIO 9，按下为 LOW)，80ms 消抖无条件唤醒/续期维护 AP
  bool isLow = (digitalRead(PIN_BOOT_KEY) == LOW);
  if (isLow) {
    if (!s_bootKeyPressed) {
      s_bootKeyPressed = true;
      s_bootKeyHandled = false;
      s_bootKeyDownMs = now;
    } else if (!s_bootKeyHandled && (now - s_bootKeyDownMs >= BOOT_KEY_DEBOUNCE_MS)) {
      s_bootKeyHandled = true;
      APP_PRINTLN("[WiFi] BOOT key pressed, waking up maintenance AP...");
      enableTempMaintenanceAp("BOOT key wakeup");
      // enableTempMaintenanceAp 内部会阻塞切模式并写入最新 millis()，直接结束本轮防止旧 now 减法下溢触发立即自毁
      return;
    }
  } else {
    s_bootKeyPressed = false;
    s_bootKeyHandled = false;
  }

  // 2. 监听 STA 异步连网状态跃迁与受控断线重连
  bool staConnected = (WiFi.status() == WL_CONNECTED);
  bool apRunning = ((WiFi.getMode() & WIFI_AP) != 0);
  if (staConnected && !s_wifiWasConnected) {
    s_wifiWasConnected = true;
    s_staRetryActive = false;
    IPAddress staIp = WiFi.localIP();
    APP_LOG("[WiFi] STA connected, IP: %s, BSSID: %s, RSSI: %d dBm",
            staIp.toString().c_str(), WiFi.BSSIDstr().c_str(), WiFi.RSSI());
    if (staIp[0] == 192 && staIp[1] == 168 && staIp[2] == 4) {
      APP_PRINTLN("[WiFi] Warning: STA subnet (192.168.4.x) conflicts with SoftAP, shutting down AP");
      WiFi.softAPdisconnect(true);
      WiFi.mode(WIFI_STA);
      WiFi.setAutoReconnect(true);
      applyWifiRfOptimizations();
      s_tempApActive = false;
    } else if (apRunning) {
      // SoftAP 正在运行时，启动 180s 空闲自毁倒计时，保持 autoReconnect=false 直到 AP 关闭
      s_tempApActive = true;
      s_tempApIdleSinceMs = now;
    }
  } else if (!staConnected && s_wifiWasConnected) {
    s_wifiWasConnected = false;
    s_lastReconnectAttemptMs = now;
    if (apRunning) {
      // AP 运行期间若 STA 掉线，立即停掉扫描防止干扰 AP
      stopStaScanForAp();
    }
  }

  // STA 断线重连策略：
  // - AP 运行中 (WIFI_AP_STA)：前 180s 静默保障现场配网；之后仅在无 AP 客户端时每 60s 脉冲尝试 15s，超时或有客户端接入立即停扫归还射频
  // - 纯 STA 模式 (AP 关闭)：底层 autoReconnect=true 已生效，每 20s 兜底一次 reconnect
  if (g_wifiStaConfig.valid && !staConnected) {
    if (apRunning) {
      bool hasApClient = (WiFi.softAPgetStationNum() > 0);
      if (s_staRetryActive) {
        if (hasApClient || (now - s_staRetryStartMs >= AP_STA_RECONNECT_WINDOW_MS)) {
          APP_PRINTLN(hasApClient
                          ? "[WiFi] AP client connected, aborting background STA retry"
                          : "[WiFi] Background STA retry timed out, returning radio to SoftAP");
          stopStaScanForAp();
          s_lastReconnectAttemptMs = now;
        }
      } else if (!hasApClient &&
                 static_cast<long>(now - s_apFallbackGraceUntilMs) >= 0 &&
                 (now - s_lastReconnectAttemptMs >= AP_STA_RECONNECT_INTERVAL_MS)) {
        APP_PRINTLN("[WiFi] Triggering 15s background STA retry pulse...");
        WiFi.setAutoReconnect(false);
        beginStaConnect();
        s_staRetryActive = true;
        s_staRetryStartMs = now;
        s_lastReconnectAttemptMs = now;
      }
    } else {
      if (now - s_lastReconnectAttemptMs >= WIFI_RECONNECT_INTERVAL_MS) {
        s_lastReconnectAttemptMs = now;
        APP_PRINTLN("[WiFi] STA disconnected, triggering background reconnect...");
        WiFi.reconnect();
      }
    }
  }

  // 3. 临时维护 AP 空闲超时自毁巡检
  if (!s_tempApActive) return;

  // 仅在 STA 已连网且 AP 无客户端接入时累计空闲时间；有客户端连接时自动顺延
  if (!staConnected || WiFi.softAPgetStationNum() > 0) {
    s_tempApIdleSinceMs = now;
    return;
  }

  if (now - s_tempApIdleSinceMs >= TEMP_AP_IDLE_TIMEOUT_MS) {
    APP_PRINTLN("[WiFi] Temporary maintenance AP idle for 180s, shutting down SoftAP...");
    WiFi.softAPdisconnect(true);
    WiFi.mode(WIFI_STA);
    WiFi.setAutoReconnect(true);
    applyWifiRfOptimizations();
    s_tempApActive = false;
  }
}

bool ethIsHardwareReady() { return s_ethHardwareReady; }

bool ethIsOnline() {
  return s_ethHardwareReady && Ethernet.linkStatus() == LinkON &&
         static_cast<uint32_t>(Ethernet.localIP()) != 0 &&
         static_cast<uint32_t>(Ethernet.gatewayIP()) != 0;
}

void initSpiAndEthernet() {
  // === 步骤 1: 硬件复位 ===
  pinMode(PIN_W5500_CS, OUTPUT);
  digitalWrite(PIN_W5500_CS, HIGH);
  pinMode(PIN_W5500_RST, OUTPUT);

  digitalWrite(PIN_W5500_RST, LOW);
  delay(20);
  digitalWrite(PIN_W5500_RST, HIGH);
  delay(50);

  // === 步骤 2: 启动 SPI ===
  pinMode(PIN_W5500_INT, INPUT_PULLUP);
  SPI.begin(PIN_W5500_SCK, PIN_W5500_MISO, PIN_W5500_MOSI, -1);
  APP_LOG("[W5500] SPI VERSIONR=0x%02X", readW5500CommonReg(0x0039));

  Ethernet.init(static_cast<uint8_t>(PIN_W5500_CS));

  // === 步骤 3: 初始化 MAC/IP (内部 W5100.init 自带 560ms 复位稳态延时) ===
  applyEthConfig();

  uint8_t hwStatus = Ethernet.hardwareStatus();
  if (hwStatus == EthernetNoHardware) {
    s_ethHardwareReady = false;
    APP_PRINTLN("[W5500] No hardware detected. Skipping Ethernet.");
    return;
  }
  s_ethHardwareReady = true;
  APP_LOG("[W5500] Hardware detected (chip: %d), IP: %s", hwStatus,
          Ethernet.localIP().toString().c_str());

  // === 步骤 4: 快速链路状态检查（未立即建链则交由 networkLoop 异步协商） ===
  s_ethLastCheckMs = millis();
  s_ethLastPhyRetryMs = s_ethLastCheckMs;
  s_ethRetryCount = 0;
  s_ethPhyMode = 0;

  if (Ethernet.linkStatus() == LinkON) {
    s_ethLinkUp = true;
    APP_PRINTLN("[W5500] Link UP");
  } else {
    s_ethLinkUp = false;
    APP_PRINTLN("[W5500] Link pending (async negotiation in loop)");
  }
}
