#include "services/connectivity/sim4g_module.hpp"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstring>

#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "board/uart_drv.hpp"
#include "common/config.hpp"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "modules/io/io_controller.hpp"

static const char* TAG = "SIM";

const char* Sim4GModule::statusDetail() const {
  return status_detail_;
}

// ============================================================
// Anonymous helpers
// ============================================================
namespace {

// Remaining milliseconds until a tick deadline. Returns 0 if past.
uint32_t msRemaining(TickType_t deadline) {
  TickType_t now = xTaskGetTickCount();
  return (now < deadline) ? pdTICKS_TO_MS(deadline - now) : 0;
}

// Clamp a per-command timeout so it never exceeds the remaining budget.
uint32_t clampTimeout(TickType_t deadline, uint32_t defaultMs) {
  uint32_t rem = msRemaining(deadline);
  return std::min(rem, defaultMs);
}

// Detect real AT error responses (not URCs that happen to contain "ERROR").
bool isAtError(const std::string& s) {
  if (s.find("+CME ERROR") != std::string::npos) return true;
  if (s.find("+CMS ERROR") != std::string::npos) return true;
  // Standalone "ERROR" — check it is not embedded in another word
  size_t pos = 0;
  while ((pos = s.find("ERROR", pos)) != std::string::npos) {
    bool front_ok = (pos == 0 || !std::isalpha((unsigned char)s[pos - 1]));
    bool back_ok  = (pos + 5 >= s.size() || !std::isalpha((unsigned char)s[pos + 5]));
    if (front_ok && back_ok) return true;
    ++pos;
  }
  return false;
}

// Parse +CEREG: <n>,<stat>  or  +CREG: <n>,<stat>
// stat: 0=not registered, 1=home, 2=searching, 3=denied, 5=roaming
bool parseCeregStat(const std::string& data, int& stat) {
  const char* p = strstr(data.c_str(), "+CEREG:");
  if (!p) p = strstr(data.c_str(), "+CREG:");
  if (!p) return false;
  p = strchr(p, ':');
  if (!p) return false;
  int n = 0, s = 0;
  if (std::sscanf(p + 1, " %d,%d", &n, &s) >= 2) {
    stat = s;
    return true;
  }
  return false;
}

const char* regStatStr(int stat) {
  switch (stat) {
    case 0:  return "not_registered";
    case 1:  return "HOME";
    case 2:  return "searching";
    case 3:  return "DENIED";
    case 5:  return "ROAMING";
    default: return "unknown";
  }
}

// Parse +CSQ: <rssi>,<ber>
bool parseCsqRssi(const std::string& data, int& rssi) {
  const char* p = strstr(data.c_str(), "+CSQ:");
  if (!p) return false;
  return std::sscanf(p + 5, " %d", &rssi) == 1;
}

// HTTP helpers (unchanged from original)
struct HttpActionResult {
  int method{0};
  int status{0};
  int body_len{0};
};

bool is2xx(int status) { return status >= 200 && status < 300; }

// Delay (ms) after HTTPINIT before sending HTTPPARA, some modems need settling time.
constexpr uint32_t kHttpInitSettleMs = 300;

bool parseHttpActionLine(const std::string& line, HttpActionResult& out) {
  // Find "+HTTPACTION:" anywhere in the string — the RX chunk from readLineSim
  // may contain leading \r\n or other data before the actual URC.
  const char* p = strstr(line.c_str(), "+HTTPACTION:");
  if (!p) return false;

  int m = 0, s = 0, b = 0;
  if (std::sscanf(p, "+HTTPACTION: %d,%d,%d", &m, &s, &b) == 3 ||
      std::sscanf(p, "+HTTPACTION:%d,%d,%d", &m, &s, &b) == 3) {
    out = {m, s, b};
    return true;
  }
  return false;
}

// Vietnam MCC/MNC table for carrier detection via AT+CIMI
// CIMI returns IMSI string: first 5 digits = MCC(3) + MNC(2)
struct MccMncEntry {
  const char* prefix;   // "452XX" — first 5 digits of IMSI
  const char* carrier;  // human-readable name
  SimApnProfile apn;
};

// Sorted by most common carriers in Vietnam
constexpr MccMncEntry kVnCarriers[] = {
    {"45204", "Viettel",   SimApnProfile::Viettel},
    {"45206", "Viettel",   SimApnProfile::Viettel},    // Viettel alternate MNC
    {"45202", "VinaPhone", SimApnProfile::Vinaphone},
    {"45201", "MobiFone",  SimApnProfile::Vinaphone},  // MobiFone -> use VinaPhone APN as closest match
    {"45208", "iTel",      SimApnProfile::Itel},       // iTel (MVNO on VNPT/VinaPhone)
};
constexpr int kVnCarrierCount = sizeof(kVnCarriers) / sizeof(kVnCarriers[0]);

// Extract standalone IMSI (5..20 consecutive digits on its own line) from AT+CIMI output.
bool extractImsi(const std::string& raw, std::string& imsiOut) {
  size_t i = 0;
  while (i < raw.size()) {
    while (i < raw.size() && (raw[i] == '\r' || raw[i] == '\n' || raw[i] == ' ' || raw[i] == '\t')) {
      ++i;
    }
    size_t start = i;
    while (i < raw.size() && raw[i] != '\r' && raw[i] != '\n') {
      ++i;
    }
    size_t end = i;
    while (end > start && (raw[end - 1] == ' ' || raw[end - 1] == '\t')) {
      --end;
    }
    size_t len = end - start;
    if (len >= 5 && len <= 20) {
      bool allDigits = true;
      for (size_t k = start; k < end; ++k) {
        if (!std::isdigit((unsigned char)raw[k])) {
          allDigits = false;
          break;
        }
      }
      if (allDigits) {
        imsiOut = raw.substr(start, len);
        return true;
      }
    }
  }
  return false;
}

// Extract concise operator name/code from AT+COPS? output for diagnostics.
void parseCopsSummary(const std::string& copsResp, char* out, size_t outSize) {
  if (!out || outSize == 0) return;
  size_t q1 = copsResp.find('"');
  size_t q2 = (q1 != std::string::npos) ? copsResp.find('"', q1 + 1) : std::string::npos;
  if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1 + 1) {
    std::string oper = copsResp.substr(q1 + 1, q2 - q1 - 1);
    std::snprintf(out, outSize, "%s", oper.c_str());
    return;
  }
  if (copsResp.find("+COPS:") != std::string::npos) {
    std::snprintf(out, outSize, "none");
    return;
  }
  std::snprintf(out, outSize, "unknown");
}

} // namespace

// ============================================================
// APN helpers
// ============================================================
const char* Sim4GModule::apnName(SimApnProfile p) const {
  switch (p) {
    case SimApnProfile::Viettel:   return "Viettel";
    case SimApnProfile::Vinaphone: return "VinaPhone";
    case SimApnProfile::Itel:      return "iTel";
    default:                       return "VinaPhone";
  }
}
const char* Sim4GModule::apnString(SimApnProfile p) const {
  switch (p) {
    case SimApnProfile::Viettel:   return cfg::kSimApnViettel;
    case SimApnProfile::Vinaphone: return cfg::kSimApnVinaphone;
    case SimApnProfile::Itel:      return cfg::kSimApnItel;
    default:                       return cfg::kSimApnVinaphone;
  }
}
SimApnProfile Sim4GModule::otherApn(SimApnProfile p) const {
  switch (p) {
    case SimApnProfile::Viettel:   return SimApnProfile::Vinaphone;
    case SimApnProfile::Vinaphone: return SimApnProfile::Viettel;
    case SimApnProfile::Itel:      return SimApnProfile::Vinaphone;
    default:                       return SimApnProfile::Viettel;
  }
}

// Try matching a 5-digit MCC/MNC string against the Vietnam carrier table.
// Returns true and sets `out` if matched.
static bool matchMccMnc(const char* digits5, SimApnProfile& out, const char*& carrierName) {
  for (int i = 0; i < kVnCarrierCount; ++i) {
    if (std::strncmp(digits5, kVnCarriers[i].prefix, 5) == 0) {
      out = kVnCarriers[i].apn;
      carrierName = kVnCarriers[i].carrier;
      return true;
    }
  }
  return false;
}

// Extract MCC/MNC from AT+COPS? response.
// Format: +COPS: <mode>,<format>,"<oper>",<AcT>
// When format=2 (numeric), oper is MCC+MNC string like "45202".
// Some modems return format=0 (long name) — in that case oper won't be numeric.
static bool parseCopsMccMnc(const std::string& copsResponse, std::string& mccmnc) {
  // Find the quoted operator string
  size_t q1 = copsResponse.find('"');
  if (q1 == std::string::npos) return false;
  size_t q2 = copsResponse.find('"', q1 + 1);
  if (q2 == std::string::npos || q2 <= q1 + 1) return false;

  std::string oper = copsResponse.substr(q1 + 1, q2 - q1 - 1);

  // Check if it's numeric (MCC/MNC) — at least 5 digits
  if (oper.size() >= 5 && std::isdigit((unsigned char)oper[0])) {
    mccmnc = oper;
    return true;
  }
  return false;
}

// Detect SIM carrier via AT+CIMI (IMSI), fallback to AT+COPS? (numeric MCC/MNC).
// Returns the matching SimApnProfile, or the NVS-saved default on failure.
SimApnProfile Sim4GModule::detectCarrier(TickType_t deadline, LogBuffer& log, bool* detected) {
  if (detected) *detected = false;
  const SimApnProfile fallback = NvsStore::getLastSimApn();
  ESP_LOGI(TAG, "[CARRIER] detecting carrier (fallback=%s) ...", apnName(fallback));
  log.appendf("[SIM] carrier detect start (fallback=%s)\n", apnName(fallback));

  SimApnProfile result = fallback;
  const char* carrierName = nullptr;

  // ---- Method 1: AT+CIMI (IMSI) ----
  for (int attempt = 0; attempt < 2 && msRemaining(deadline) > 0; ++attempt) {
    uint32_t cimiTmo = clampTimeout(deadline, 3000);
    if (cimiTmo == 0) break;

    std::string rawCimi;
    bool hadError = false;
    UartDrv::flushSim();
    log.appendf("[SIM] AT>AT+CIMI\n");
    if (UartDrv::writeLineSim("AT+CIMI")) {
      uint32_t start = (uint32_t)xTaskGetTickCount();
      while (pdTICKS_TO_MS(xTaskGetTickCount() - start) < cimiTmo) {
        std::string chunk = UartDrv::readLineSim(300);
        if (chunk.empty()) continue;
        log.appendf("[SIM] <%s\n", chunk.c_str());
        rawCimi += chunk;

        if (chunk.find("OK") != std::string::npos) break;
        if (isAtError(chunk)) {
          hadError = true;
          break;
        }
      }

      std::string imsiLine;
      if (extractImsi(rawCimi, imsiLine)) {
        std::strncpy(mccmnc_str_, imsiLine.c_str(), 5);
        mccmnc_str_[5] = '\0';
        log.appendf("[SIM] IMSI: %s\n", imsiLine.c_str());
        if (matchMccMnc(imsiLine.c_str(), result, carrierName)) {
          if (carrierName) {
            std::strncpy(carrier_str_, carrierName, sizeof(carrier_str_) - 1);
            carrier_str_[sizeof(carrier_str_) - 1] = '\0';
          }
          if (detected) *detected = true;
          ESP_LOGI(TAG, "[CARRIER] carrier=%s (%s) APN=%s (via CIMI)",
                   carrierName, mccmnc_str_, apnString(result));
          log.appendf("[SIM] carrier=%s (%s) -> APN=%s (%s)\n",
                      carrierName, mccmnc_str_, apnName(result), apnString(result));
          return result;
        }
        ESP_LOGW(TAG, "[CARRIER] unknown IMSI prefix %s", mccmnc_str_);
        break;  // got a valid IMSI, no need to retry CIMI
      } else {
        log.appendf("[SIM] CIMI: no IMSI returned\n");
      }
    }
    if (!hadError) break;
    uint32_t rem = msRemaining(deadline);
    if (rem > 0) vTaskDelay(pdMS_TO_TICKS(std::min<uint32_t>(300, rem)));
  }

  // ---- Method 2: AT+COPS? (numeric format) ----
  uint32_t copsTmo = clampTimeout(deadline, 3000);
  std::string copsLine;
  if (copsTmo > 0 && sendAtExpect("AT+COPS?", "+COPS:", copsTmo, log, &copsLine)) {
    log.appendf("[SIM] COPS: %s\n", copsLine.c_str());

    std::string mccmnc;
    if (parseCopsMccMnc(copsLine, mccmnc)) {
      std::strncpy(mccmnc_str_, mccmnc.c_str(), 5);
      mccmnc_str_[5] = '\0';
      log.appendf("[SIM] COPS MCC/MNC: %s\n", mccmnc.c_str());
      if (matchMccMnc(mccmnc.c_str(), result, carrierName)) {
        if (carrierName) {
          std::strncpy(carrier_str_, carrierName, sizeof(carrier_str_) - 1);
          carrier_str_[sizeof(carrier_str_) - 1] = '\0';
        }
        if (detected) *detected = true;
        ESP_LOGI(TAG, "[CARRIER] carrier=%s (%s) APN=%s (via COPS)",
                 carrierName, mccmnc_str_, apnString(result));
        log.appendf("[SIM] carrier=%s (%s) -> APN=%s (%s)\n",
                    carrierName, mccmnc_str_, apnName(result), apnString(result));
        return result;
      }
    }
  }

  // ---- Both methods failed -> use NVS fallback ----
  ESP_LOGW(TAG, "[CARRIER] detect FAIL, fallback=%s", apnName(fallback));
  log.appendf("[SIM] carrier detect FAIL, fallback=%s\n", apnName(fallback));
  return fallback;
}

// ============================================================
// Low-level AT communication
// ============================================================
bool Sim4GModule::waitForToken(const char* expect, uint32_t timeoutMs,
                               LogBuffer& log, std::string* matched) {
  uint32_t start = (uint32_t)xTaskGetTickCount();
  while (pdTICKS_TO_MS(xTaskGetTickCount() - start) < timeoutMs) {
    std::string line = UartDrv::readLineSim(200);
    if (line.empty()) continue;

    log.appendf("[SIM] <%s\n", line.c_str());

    if (line.find(expect) != std::string::npos) {
      if (matched) *matched = line;
      return true;
    }
    if (isAtError(line)) {
      ESP_LOGE(TAG, "AT error while waiting '%s': %s", expect, line.c_str());
      log.appendf("[SIM] AT ERROR: %s\n", line.c_str());
      return false;
    }
  }
  ESP_LOGW(TAG, "timeout waiting '%s' (%lu ms)", expect, (unsigned long)timeoutMs);
  log.appendf("[SIM] timeout waiting %s\n", expect);
  return false;
}

bool Sim4GModule::sendAtExpect(const char* cmd, const char* expect,
                               uint32_t timeoutMs, LogBuffer& log,
                               std::string* matched) {
  UartDrv::flushSim();
  log.appendf("[SIM] AT>%s\n", cmd);
  if (!UartDrv::writeLineSim(cmd)) {
    ESP_LOGE(TAG, "uart write FAIL: %s", cmd);
    log.appendf("[SIM] uart write FAIL\n");
    return false;
  }
  return waitForToken(expect, timeoutMs, log, matched);
}

bool Sim4GModule::sendAtOk(const char* cmd, uint32_t timeoutMs, LogBuffer& log) {
  return sendAtExpect(cmd, "OK", timeoutMs, log);
}

// ============================================================
// PHASE 1 — Power on & AT handshake
// ============================================================
void Sim4GModule::powerOnHardware(LogBuffer& log) {
  std::snprintf(status_detail_, sizeof(status_detail_), "SIM: Dang bat nguon phan cung...");
  ESP_LOGI(TAG, "[P1] power ON: GPIO LOW->HIGH edge");
  log.appendf("[SIM] power seq LOW->HIGH\n");

  IoController::instance().setSimPower(false);
  vTaskDelay(pdMS_TO_TICKS(cfg::kSimPowerEdgeDelayMs));
  IoController::instance().setSimPower(true);

  ESP_LOGI(TAG, "[P1] waiting fixed boot %d ms ...", (int)cfg::kSimBootDelayMs);
  log.appendf("[SIM] wait boot %dms\n", (int)cfg::kSimBootDelayMs);
  vTaskDelay(pdMS_TO_TICKS(cfg::kSimBootDelayMs));
}

bool Sim4GModule::waitForAtReady(uint32_t timeoutMs, LogBuffer& log) {
  static bool uart_inited = false;
  if (!uart_inited) {
    uart_inited = UartDrv::initSimUart();
  }
  if (!uart_inited) {
    ESP_LOGE(TAG, "[P1] UART init FAIL");
    log.appendf("[SIM] uart init FAIL\n");
    std::snprintf(status_detail_, sizeof(status_detail_), "SIM: ERROR - Khong khoi tao duoc UART driver");
    return false;
  }

  ESP_LOGI(TAG, "[P1] AT handshake start (timeout %lu ms)", (unsigned long)timeoutMs);
  log.appendf("[SIM] AT handshake start\n");

  const uint32_t start = (uint32_t)xTaskGetTickCount();
  while (pdTICKS_TO_MS(xTaskGetTickCount() - start) < timeoutMs) {
    if (sendAtOk("AT", 1000, log)) {
      ESP_LOGI(TAG, "[P1] AT ready in %d ms",
               (int)pdTICKS_TO_MS(xTaskGetTickCount() - start));
      log.appendf("[SIM] AT ready\n");
      std::snprintf(status_detail_, sizeof(status_detail_), "SIM: Giao tiep AT OK (Dang kiem tra the SIM...)");
      return true;
    }
    vTaskDelay(pdMS_TO_TICKS(cfg::kSimAtRetryDelayMs));
  }

  ESP_LOGW(TAG, "[P1] AT handshake FAIL after %lu ms", (unsigned long)timeoutMs);
  log.appendf("[SIM] AT handshake FAIL\n");
  std::snprintf(status_detail_, sizeof(status_detail_), "SIM: ERROR - Khong giao tiep duoc UART/AT (Module SIM khong phan hoi / Timeout)");
  return false;
}

bool Sim4GModule::powerOn(LogBuffer& log) {
  // Step 1: Hardware power sequence + fixed 12s boot
  powerOnHardware(log);

  // Step 2: AT handshake (poll AT until OK)
  if (!waitForAtReady(cfg::kSimAtHandshakeTimeoutMs, log)) {
    ESP_LOGW(TAG, "[P1] power ON FAIL -> idle");
    IoController::instance().setSimPower(false);
    active_ = false;
    return false;
  }

  // Step 3: Configure LTE mode (non-fatal)
  configureLteMode(log);

  active_ = true;
  ESP_LOGI(TAG, "[P1] power ON complete, module ready for network");
  return true;
}

// ============================================================
// PHASE 2 — LTE mode configuration
// ============================================================
bool Sim4GModule::configureLteMode(LogBuffer& log) {
  ESP_LOGI(TAG, "[P2] configure LTE mode");
  log.appendf("[SIM] configure LTE mode\n");

  // Disable echo
  sendAtOk("ATE0", 1000, log);

  // Enable verbose error reporting for better debug
  sendAtOk("AT+CMEE=2", 1000, log);

  // Force LTE-only mode (AT+CNMP=38)
  // 2=Auto, 13=GSM only, 38=LTE only, 51=GSM+LTE
  if (sendAtOk("AT+CNMP=38", 3000, log)) {
    ESP_LOGI(TAG, "[P2] LTE-only mode set OK");
    log.appendf("[SIM] LTE-only mode OK\n");
  } else {
    // Non-fatal: module may not support CNMP, continue with default
    ESP_LOGW(TAG, "[P2] AT+CNMP=38 not supported, using default mode");
    log.appendf("[SIM] CNMP not supported, default mode\n");
  }

  return true;
}

// ============================================================
// PHASE 3 — Network readiness (deadline-based)
// ============================================================

// --- 3a: SIM card ready (poll AT+CPIN? with retry for slow SIM init) ---
bool Sim4GModule::checkSimReady(TickType_t deadline, LogBuffer& log) {
  ESP_LOGI(TAG, "[P3:SIM_READY] checking SIM card ...");
  log.appendf("[SIM] phase: SIM_READY\n");

  const uint32_t cpinBudgetMs = std::min(msRemaining(deadline), cfg::kSimCpinTimeoutMs);
  if (cpinBudgetMs == 0) {
    ESP_LOGW(TAG, "[P3:SIM_READY] FAIL: no time remaining");
    std::snprintf(status_detail_, sizeof(status_detail_), "SIM: ERROR - Het thoi gian kiem tra SIM (Timeout)");
    return false;
  }

  const TickType_t cpinDeadline = xTaskGetTickCount() + pdMS_TO_TICKS(cpinBudgetMs);
  int attempts = 0;

  while (msRemaining(cpinDeadline) > 0) {
    uint32_t tmo = clampTimeout(cpinDeadline, 2500);
    if (tmo == 0) break;
    ++attempts;

    std::string matched;
    if (sendAtExpect("AT+CPIN?", "+CPIN:", tmo, log, &matched)) {
      if (matched.find("READY") == std::string::npos &&
          matched.find("PIN") == std::string::npos &&
          matched.find("PUK") == std::string::npos) {
        std::string tail = UartDrv::readLineSim(100);
        if (!tail.empty()) {
          log.appendf("[SIM] <%s\n", tail.c_str());
          matched += tail;
        }
      }

      if (matched.find("READY") != std::string::npos) {
        ESP_LOGI(TAG, "[P3:SIM_READY] OK (attempt %d)", attempts);
        return true;
      }

      if (matched.find("SIM PIN") != std::string::npos ||
          matched.find("SIM PUK") != std::string::npos) {
        ESP_LOGE(TAG, "[P3:SIM_READY] FAIL: SIM locked (%s)", matched.c_str());
        log.appendf("[SIM] FAIL at phase SIM_READY: PIN/PUK locked\n");
        std::snprintf(status_detail_, sizeof(status_detail_),
                      "SIM: ERROR - The SIM bi khoa PIN hoac PUK");
        return false;
      }
    }

    uint32_t rem = msRemaining(cpinDeadline);
    if (rem == 0) break;
    vTaskDelay(pdMS_TO_TICKS(std::min(rem, cfg::kSimCpinRetryDelayMs)));
  }

  ESP_LOGE(TAG, "[P3:SIM_READY] FAIL after %d attempt(s): SIM not ready or not inserted", attempts);
  log.appendf("[SIM] FAIL at phase SIM_READY (%d tries)\n", attempts);
  std::snprintf(status_detail_, sizeof(status_detail_),
                "SIM: ERROR - Giao tiep OK nhung khong nhan the SIM (Chua cam the SIM / CPIN error)");
  return false;
}

// --- Refresh RF stack (AT+CFUN=0 -> AT+CFUN=1, fallback AT+CGATT=0 -> AT+COPS=0) ---
bool Sim4GModule::resetRadioStack(TickType_t deadline, LogBuffer& log) {
  if (msRemaining(deadline) < 3000) return false;

  ESP_LOGI(TAG, "[P3:RF] resetting radio stack (CFUN=0 -> CFUN=1)");
  log.appendf("[SIM] RF reset CFUN=0->1\n");

  if (sendAtOk("AT+CFUN=0", clampTimeout(deadline, 5000), log)) {
    uint32_t rem = msRemaining(deadline);
    if (rem > 0) vTaskDelay(pdMS_TO_TICKS(std::min<uint32_t>(500, rem)));

    bool cfun1 = (msRemaining(deadline) > 0) &&
                 sendAtOk("AT+CFUN=1", clampTimeout(deadline, 5000), log);
    rem = msRemaining(deadline);
    if (rem > 0) vTaskDelay(pdMS_TO_TICKS(std::min<uint32_t>(1000, rem)));
    return cfun1;
  }

  ESP_LOGW(TAG, "[P3:RF] CFUN=0 failed, fallback CGATT=0 + COPS=0");
  log.appendf("[SIM] RF reset fallback CGATT=0+COPS=0\n");
  if (msRemaining(deadline) > 0) sendAtOk("AT+CGATT=0", clampTimeout(deadline, 3000), log);
  if (msRemaining(deadline) > 0) sendAtOk("AT+COPS=0", clampTimeout(deadline, 8000), log);
  return false;
}

void Sim4GModule::readRegDiagnostics(LogBuffer& log, int& outRssi, char* outOper, size_t outOperSize) {
  outRssi = -1;
  std::string csqLine;
  if (sendAtExpect("AT+CSQ", "+CSQ:", 1500, log, &csqLine) &&
      parseCsqRssi(csqLine, outRssi)) {
    rssi_ = outRssi;
  }

  std::snprintf(outOper, outOperSize, "unknown");
  std::string copsLine;
  if (sendAtExpect("AT+COPS?", "+COPS:", 1500, log, &copsLine)) {
    parseCopsSummary(copsLine, outOper, outOperSize);
  }
}

// --- 3b: LTE registration (poll CEREG with active recovery & fail diagnostics) ---
bool Sim4GModule::waitLteRegistration(TickType_t deadline, LogBuffer& log) {
  ESP_LOGI(TAG, "[P3:LTE_REG] waiting for network registration ...");
  log.appendf("[SIM] phase: LTE_REGISTER\n");

  int last_stat = -1;
  int stat0_streak = 0;
  bool cops_sent = false;
  bool rf_reset_sent = false;

  while (msRemaining(deadline) > 0) {
    std::string matched;
    uint32_t tmo = clampTimeout(deadline, 3000);
    if (tmo == 0) break;

    if (sendAtExpect("AT+CEREG?", "+CEREG:", tmo, log, &matched)) {
      int stat = -1;
      if (parseCeregStat(matched, stat)) {
        last_stat = stat;
        log.appendf("[SIM] CEREG stat=%d (%s)\n", stat, regStatStr(stat));

        if (stat == 1 || stat == 5) {
          // Registered home or roaming -> log signal quality and proceed
          std::string csqLine;
          if (sendAtExpect("AT+CSQ", "+CSQ:", 2000, log, &csqLine)) {
            int rssi = 99;
            if (parseCsqRssi(csqLine, rssi)) {
              rssi_ = rssi;
              int dbm = (rssi == 99) ? 0 : (-113 + rssi * 2);
              log.appendf("[SIM] signal rssi=%d (%ddBm)\n", rssi, dbm);
            }
          }
          ESP_LOGI(TAG, "[P3:LTE_REG] OK (%s)", regStatStr(stat));
          return true;
        }

        if (stat == 3) {
          ESP_LOGE(TAG, "[P3:LTE_REG] DENIED");
          log.appendf("[SIM] FAIL at phase LTE_REGISTER: denied\n");
          int diagRssi = -1;
          char operStr[32];
          readRegDiagnostics(log, diagRssi, operStr, sizeof(operStr));
          std::snprintf(status_detail_, sizeof(status_detail_),
                        "SIM: ERROR - Dang ky mang bi tu choi (CEREG denied, CSQ=%d, oper=%s, sim=%s%s%s)",
                        diagRssi, operStr,
                        carrier_str_[0] ? carrier_str_ : "Unknown",
                        mccmnc_str_[0] ? "/" : "",
                        mccmnc_str_[0] ? mccmnc_str_ : "");
          return false;
        }

        if (stat == 0) {
          ++stat0_streak;
          if (stat0_streak >= 3 && !cops_sent) {
            ESP_LOGW(TAG, "[P3:LTE_REG] CEREG stat=0 x%d -> sending AT+COPS=0", stat0_streak);
            log.appendf("[SIM] CEREG stat=0 x%d -> AT+COPS=0\n", stat0_streak);
            sendAtOk("AT+COPS=0", clampTimeout(deadline, 8000), log);
            cops_sent = true;
            stat0_streak = 0;
          } else if (stat0_streak >= 3 && cops_sent && !rf_reset_sent &&
                     msRemaining(deadline) > 10000) {
            ESP_LOGW(TAG, "[P3:LTE_REG] CEREG still stat=0 after COPS=0 -> RF reset");
            log.appendf("[SIM] CEREG still stat=0 -> RF reset\n");
            resetRadioStack(deadline, log);
            rf_reset_sent = true;
            stat0_streak = 0;
          }
        } else {
          // stat == 2 (searching) or other transient state -> do not interrupt
          stat0_streak = 0;
        }
      }
    }

    uint32_t rem = msRemaining(deadline);
    if (rem == 0) break;
    vTaskDelay(pdMS_TO_TICKS(std::min(rem, cfg::kSimRegPollIntervalMs)));
  }

  // Gather RF/operator diagnostics after timeout (short fixed timeouts since deadline is 0)
  int diagRssi = -1;
  char operStr[32];
  readRegDiagnostics(log, diagRssi, operStr, sizeof(operStr));

  ESP_LOGW(TAG, "[P3:LTE_REG] FAIL: timeout (stat=%d, CSQ=%d, oper=%s, sim=%s/%s)",
           last_stat, diagRssi, operStr,
           carrier_str_[0] ? carrier_str_ : "Unknown",
           mccmnc_str_[0] ? mccmnc_str_ : "-");
  log.appendf("[SIM] FAIL at phase LTE_REGISTER: timeout CSQ=%d oper=%s\n",
              diagRssi, operStr);
  std::snprintf(status_detail_, sizeof(status_detail_),
                "SIM: ERROR - Nhan the SIM nhung khong dang ky duoc mang LTE "
                "(CEREG timeout, stat=%d: %s, CSQ=%d, oper=%s, sim=%s%s%s)",
                last_stat, regStatStr(last_stat), diagRssi, operStr,
                carrier_str_[0] ? carrier_str_ : "Unknown",
                mccmnc_str_[0] ? "/" : "",
                mccmnc_str_[0] ? mccmnc_str_ : "");
  return false;
}

// --- 3c: Configure APN ---
bool Sim4GModule::configureApnPhase(SimApnProfile profile,
                                     TickType_t deadline, LogBuffer& log) {
  ESP_LOGI(TAG, "[P3:APN] configure APN=%s (%s)", apnName(profile), apnString(profile));
  log.appendf("[SIM] phase: APN_CONFIG (%s)\n", apnName(profile));

  char cmd[96];
  std::snprintf(cmd, sizeof(cmd), "AT+CGDCONT=1,\"IP\",\"%s\"", apnString(profile));
  if (!sendAtOk(cmd, clampTimeout(deadline, 3000), log)) {
    ESP_LOGW(TAG, "[P3:APN] CGDCONT FAIL");
    log.appendf("[SIM] FAIL at phase APN_CONFIG: CGDCONT\n");
    return false;
  }

  if (!sendAtOk("AT+CGAUTH=1,0", clampTimeout(deadline, 2000), log)) {
    ESP_LOGW(TAG, "[P3:APN] CGAUTH FAIL");
    log.appendf("[SIM] FAIL at phase APN_CONFIG: CGAUTH\n");
    return false;
  }

  ESP_LOGI(TAG, "[P3:APN] OK");
  return true;
}

// --- 3d: Attach PS + activate PDP ---
bool Sim4GModule::attachAndActivateData(TickType_t deadline, LogBuffer& log) {
  ESP_LOGI(TAG, "[P3:ATTACH] packet service attach + PDP activate ...");
  log.appendf("[SIM] phase: ATTACH+PDP\n");

  // Request PS attach
  sendAtOk("AT+CGATT=1", clampTimeout(deadline, 8000), log);

  // Poll AT+CGATT? until attached
  bool attached = false;
  while (msRemaining(deadline) > 0) {
    uint32_t tmo = clampTimeout(deadline, 2000);
    if (tmo == 0) break;

    std::string matched;
    if (sendAtExpect("AT+CGATT?", "+CGATT:", tmo, log, &matched)) {
      if (matched.find("+CGATT: 1") != std::string::npos) {
        attached = true;
        break;
      }
      log.appendf("[SIM] CGATT: not yet, polling ...\n");
    }
    vTaskDelay(pdMS_TO_TICKS(cfg::kSimRegPollIntervalMs));
  }

  if (!attached) {
    ESP_LOGW(TAG, "[P3:ATTACH] FAIL: PS attach timeout");
    log.appendf("[SIM] FAIL at phase ATTACH: timeout\n");
    return false;
  }
  log.appendf("[SIM] PS attached OK\n");

  // Activate PDP context
  if (!sendAtOk("AT+CGACT=1,1", clampTimeout(deadline, 5000), log)) {
    ESP_LOGW(TAG, "[P3:ATTACH] FAIL: PDP activate");
    log.appendf("[SIM] FAIL at phase PDP_ACTIVATE\n");
    return false;
  }

  log.appendf("[SIM] PDP activated OK\n");
  return true;
}

// --- 3e: Verify data is actually usable ---
bool Sim4GModule::verifyDataReady(TickType_t deadline, LogBuffer& log) {
  ESP_LOGI(TAG, "[P3:VERIFY] checking data context ...");
  log.appendf("[SIM] phase: VERIFY_DATA\n");

  // Verify PDP context is active
  uint32_t tmo = clampTimeout(deadline, 3000);
  if (tmo == 0) {
    ESP_LOGW(TAG, "[P3:VERIFY] FAIL: no time remaining");
    return false;
  }

  if (!sendAtExpect("AT+CGACT?", "+CGACT: 1,1", tmo, log)) {
    ESP_LOGW(TAG, "[P3:VERIFY] FAIL: PDP context not active");
    log.appendf("[SIM] FAIL at phase VERIFY_DATA: CGACT\n");
    return false;
  }

  // Verify IP address assigned
  std::string addrLine;
  tmo = clampTimeout(deadline, 3000);
  if (sendAtExpect("AT+CGPADDR=1", "+CGPADDR:", tmo, log, &addrLine)) {
    // Check it's not 0.0.0.0
    if (addrLine.find("0.0.0.0") != std::string::npos) {
      ESP_LOGW(TAG, "[P3:VERIFY] FAIL: IP is 0.0.0.0");
      log.appendf("[SIM] FAIL at phase VERIFY_DATA: no IP\n");
      std::snprintf(status_detail_, sizeof(status_detail_), "SIM: ERROR - Khong nhan duoc IP hop le (IP: 0.0.0.0)");
      return false;
    }
    size_t q1 = addrLine.find('"');
    size_t q2 = (q1 != std::string::npos) ? addrLine.find('"', q1 + 1) : std::string::npos;
    if (q1 != std::string::npos && q2 != std::string::npos && q2 > q1) {
      std::string ip = addrLine.substr(q1 + 1, q2 - q1 - 1);
      std::strncpy(ip_str_, ip.c_str(), sizeof(ip_str_) - 1);
      ip_str_[sizeof(ip_str_) - 1] = '\0';
    } else {
      std::strncpy(ip_str_, "Assigned", sizeof(ip_str_) - 1);
    }
    log.appendf("[SIM] IP: %s\n", addrLine.c_str());
  }

  ESP_LOGI(TAG, "[P3:VERIFY] data ready OK");
  return true;
}

// --- tryApnConnect: APN config + attach + verify (one attempt) ---
bool Sim4GModule::tryApnConnect(SimApnProfile profile,
                                 TickType_t deadline, LogBuffer& log,
                                 bool skipConfig) {
  if (msRemaining(deadline) == 0) return false;

  if (!skipConfig && !configureApnPhase(profile, deadline, log)) return false;
  if (!attachAndActivateData(deadline, log))                     return false;
  if (!verifyDataReady(deadline, log))                            return false;

  return true;
}

// --- checkInternet: orchestrate all phase 3 sub-phases ---
bool Sim4GModule::checkInternet(uint32_t timeoutMs, LogBuffer& log) {
  const uint32_t budget = std::min(timeoutMs, cfg::kSimNetworkTimeoutMs);
  const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(budget);

  ip_str_[0] = '\0';
  carrier_str_[0] = '\0';
  mccmnc_str_[0] = '\0';
  rssi_ = 99;

  ESP_LOGI(TAG, "=== checkInternet START (budget %lu ms) ===", (unsigned long)budget);
  log.appendf("[SIM] checkInternet budget=%lums\n", (unsigned long)budget);

  if (!active_) {
    ESP_LOGW(TAG, "checkInternet: module not active (powerOn not called?)");
    log.appendf("[SIM] module not active\n");
    std::snprintf(status_detail_, sizeof(status_detail_), "SIM: ERROR - Module SIM chua duoc bat nguon");
    return false;
  }

  // Phase 3a: SIM ready (with retries for slow SIM startup)
  if (!checkSimReady(deadline, log)) return false;

  // Phase 3b: Detect carrier via IMSI & pre-configure CID=1 BEFORE LTE registration
  // so Default EPS Bearer uses the current SIM's APN during LTE Attach.
  const SimApnProfile prevApn = NvsStore::getLastSimApn();
  bool carrierDetected = false;
  SimApnProfile first  = detectCarrier(deadline, log, &carrierDetected);
  SimApnProfile second = otherApn(first);

  ESP_LOGI(TAG, "[P3] primary APN=%s (prev=%s, fallback=%s)",
           apnName(first), apnName(prevApn), apnName(second));
  log.appendf("[SIM] primary=%s prev=%s\n", apnName(first), apnName(prevApn));

  bool apnPreConfigured = configureApnPhase(first, deadline, log);
  if (carrierDetected && first != prevApn) {
    ESP_LOGI(TAG, "[P3] APN changed (%s -> %s), refreshing radio stack",
             apnName(prevApn), apnName(first));
    log.appendf("[SIM] APN changed %s->%s, refresh RF\n",
                apnName(prevApn), apnName(first));
    resetRadioStack(deadline, log);
    if (!apnPreConfigured && msRemaining(deadline) > 0) {
      apnPreConfigured = configureApnPhase(first, deadline, log);
    }
  }

  // Phase 3c: LTE registration
  if (!waitLteRegistration(deadline, log)) return false;

  // If pre-registration carrier detection fell back to NVS, retry once now that COPS? may be populated
  if (!carrierDetected && msRemaining(deadline) > 0) {
    bool postDetected = false;
    SimApnProfile postProfile = detectCarrier(deadline, log, &postDetected);
    if (postDetected && postProfile != first) {
      first = postProfile;
      second = otherApn(first);
      apnPreConfigured = false;
    }
  }

  if (tryApnConnect(first, deadline, log, /*skipConfig=*/apnPreConfigured)) {
    active_apn_ = first;
    NvsStore::setLastSimApn(active_apn_);
    ESP_LOGI(TAG, "=== checkInternet OK (APN=%s, %lu ms remaining) ===",
             apnName(first), (unsigned long)msRemaining(deadline));
    log.appendf("[SIM] network ready APN=%s\n", apnName(first));
    std::snprintf(status_detail_, sizeof(status_detail_),
                  "SIM: OK (Nha mang: %s, APN: %s, CSQ: %d, IP: %s)",
                  carrier_str_[0] ? carrier_str_ : "Unknown",
                  apnName(first), rssi_,
                  ip_str_[0] ? ip_str_ : "OK");
    return true;
  }

  // Cleanup PDP + detach PS cleanly before fallback APN
  ESP_LOGW(TAG, "[P3] APN %s FAIL -> fallback to %s", apnName(first), apnName(second));
  log.appendf("[SIM] APN %s FAIL -> fallback %s\n", apnName(first), apnName(second));
  sendAtOk("AT+CGACT=0,1", clampTimeout(deadline, 2000), log);
  sendAtOk("AT+CGATT=0", clampTimeout(deadline, 3000), log);

  if (msRemaining(deadline) > 0 && tryApnConnect(second, deadline, log, /*skipConfig=*/false)) {
    active_apn_ = second;
    NvsStore::setLastSimApn(active_apn_);
    ESP_LOGI(TAG, "=== checkInternet OK (APN=%s, %lu ms remaining) ===",
             apnName(second), (unsigned long)msRemaining(deadline));
    log.appendf("[SIM] network ready APN=%s\n", apnName(second));
    std::snprintf(status_detail_, sizeof(status_detail_),
                  "SIM: OK (Nha mang: %s, APN: %s, CSQ: %d, IP: %s)",
                  carrier_str_[0] ? carrier_str_ : "Unknown",
                  apnName(second), rssi_,
                  ip_str_[0] ? ip_str_ : "OK");
    return true;
  }

  ESP_LOGE(TAG, "=== checkInternet FAIL (both APNs, budget exhausted) ===");
  log.appendf("[SIM] checkInternet FAIL: both APNs failed\n");
  std::snprintf(status_detail_, sizeof(status_detail_),
                "SIM: ERROR - Dang ky mang LTE OK nhung khong ket noi duoc APN/Data (%s, %s)",
                apnName(first), apnName(second));
  return false;
}

// ============================================================
// HTTP session helpers
// ============================================================

// Safe HTTP cleanup: only sends HTTPTERM if a session was opened.
// Never treats HTTPTERM failure as fatal.
void Sim4GModule::httpTermSafe(LogBuffer& log) {
  if (!http_inited_) return;

  UartDrv::flushSim();
  log.appendf("[SIM] AT>AT+HTTPTERM (cleanup)\n");
  UartDrv::writeLineSim("AT+HTTPTERM");

  // Best-effort: read response but ignore result
  std::string line = UartDrv::readLineSim(1000);
  if (!line.empty()) {
    log.appendf("[SIM] <%s\n", line.c_str());
  }
  http_inited_ = false;
}

// Verify PDP context 1 is active; re-activate if needed.
// Logs CGACT and CGPADDR state for debugging.
bool Sim4GModule::ensurePdpActive(LogBuffer& log) {
  // Check current PDP state
  std::string cgactLine;
  if (sendAtExpect("AT+CGACT?", "+CGACT:", 3000, log, &cgactLine)) {
    log.appendf("[SIM] PDP state: %s\n", cgactLine.c_str());

    if (cgactLine.find("+CGACT: 1,1") != std::string::npos) {
      std::string addrLine;
      if (sendAtExpect("AT+CGPADDR=1", "+CGPADDR:", 2000, log, &addrLine)) {
        log.appendf("[SIM] PDP IP: %s\n", addrLine.c_str());
      }
      return true;
    }
  }

  // PDP not active — try to re-activate
  ESP_LOGW(TAG, "[HTTP] PDP not active, re-activating");
  log.appendf("[SIM] PDP 1 not active, re-activating\n");

  if (!sendAtOk("AT+CGACT=1,1", 5000, log)) {
    ESP_LOGE(TAG, "[HTTP] PDP re-activate FAIL");
    log.appendf("[SIM] PDP re-activate FAIL\n");
    return false;
  }

  std::string addrLine;
  if (sendAtExpect("AT+CGPADDR=1", "+CGPADDR:", 2000, log, &addrLine)) {
    log.appendf("[SIM] PDP re-activated IP: %s\n", addrLine.c_str());
  }

  return true;
}

// Cleanup stale session + verify PDP + HTTPINIT for A76XX.
// A76XX does NOT use HTTPPARA="CID" — the default PDP context is used automatically.
// `method` is "GET" or "POST" for log tagging.
bool Sim4GModule::httpInitAndSetBearer(const char* method, LogBuffer& log) {
  // Cleanup any stale session
  httpTermSafe(log);

  // Verify data layer before starting HTTP
  if (!ensurePdpActive(log)) {
    ESP_LOGE(TAG, "[HTTP:%s] FAIL: PDP context dead, cannot do HTTP", method);
    log.appendf("[SIM] HTTP %s FAIL: PDP dead\n", method);
    return false;
  }

  // HTTPINIT
  ESP_LOGI(TAG, "[HTTP:%s] HTTPINIT", method);
  if (!sendAtOk("AT+HTTPINIT", 2000, log)) {
    ESP_LOGE(TAG, "[HTTP:%s] FAIL at HTTPINIT", method);
    log.appendf("[SIM] HTTP %s FAIL at HTTPINIT\n", method);
    return false;
  }
  http_inited_ = true;

  // Short settle delay — A76XX needs time after HTTPINIT
  vTaskDelay(pdMS_TO_TICKS(kHttpInitSettleMs));

  return true;
}

// ============================================================
// HTTP operations (sendPayload / httpGet)
// ============================================================
bool Sim4GModule::sendPayload(const std::string& url, const std::string& json,
                               LogBuffer& log) {
  ESP_LOGI(TAG, "[HTTP:POST] url=%s bytes=%d", url.c_str(), (int)json.size());
  log.appendf("[SIM] HTTP POST url=%s bytes=%d\n", url.c_str(), (int)json.size());

  if (!active_) {
    ESP_LOGW(TAG, "[HTTP:POST] FAIL: module inactive");
    log.appendf("[SIM] HTTP POST FAIL: module inactive\n");
    return false;
  }

  std::string actionLine;
  HttpActionResult result{};
  char cmd[320];

  // --- Step 1-2: Init HTTP + set bearer CID (with PDP verify & retry) ---
  if (!httpInitAndSetBearer("POST", log)) {
    return false;
  }

  // --- Step 3: Set URL ---
  ESP_LOGI(TAG, "[HTTP:POST] step 3/7: HTTPPARA URL");
  std::snprintf(cmd, sizeof(cmd), "AT+HTTPPARA=\"URL\",\"%s\"", url.c_str());
  if (!sendAtOk(cmd, 2000, log)) {
    ESP_LOGE(TAG, "[HTTP:POST] FAIL at step HTTPPARA URL");
    log.appendf("[SIM] HTTP POST FAIL at HTTPPARA URL\n");
    httpTermSafe(log);
    return false;
  }

  // --- Step 4: Set Content-Type ---
  ESP_LOGI(TAG, "[HTTP:POST] step 4/7: HTTPPARA CONTENT");
  if (!sendAtOk("AT+HTTPPARA=\"CONTENT\",\"application/json\"", 1000, log)) {
    ESP_LOGE(TAG, "[HTTP:POST] FAIL at step HTTPPARA CONTENT");
    log.appendf("[SIM] HTTP POST FAIL at HTTPPARA CONTENT\n");
    httpTermSafe(log);
    return false;
  }

  // --- Step 5: Upload body data ---
  ESP_LOGI(TAG, "[HTTP:POST] step 5/7: HTTPDATA (%d bytes)", (int)json.size());
  std::snprintf(cmd, sizeof(cmd), "AT+HTTPDATA=%d,%d",
                (int)json.size(), (int)cfg::kSimHttpDataTimeoutMs);
  if (!sendAtExpect(cmd, "DOWNLOAD", cfg::kSimHttpDataTimeoutMs, log)) {
    ESP_LOGE(TAG, "[HTTP:POST] FAIL at step HTTPDATA (no DOWNLOAD prompt)");
    log.appendf("[SIM] HTTP POST FAIL at HTTPDATA\n");
    httpTermSafe(log);
    return false;
  }

  log.appendf("[SIM] TX payload bytes=%d\n", (int)json.size());
  if (UartDrv::writeSim(reinterpret_cast<const uint8_t*>(json.data()),
                         (int)json.size()) != (int)json.size()) {
    ESP_LOGE(TAG, "[HTTP:POST] FAIL at step HTTPDATA (payload write)");
    log.appendf("[SIM] HTTP POST FAIL: payload write\n");
    httpTermSafe(log);
    return false;
  }
  if (!waitForToken("OK", cfg::kSimHttpDataTimeoutMs, log)) {
    ESP_LOGE(TAG, "[HTTP:POST] FAIL at step HTTPDATA (no OK after payload)");
    log.appendf("[SIM] HTTP POST FAIL: no OK after payload\n");
    httpTermSafe(log);
    return false;
  }

  // --- Step 6: Execute HTTP POST ---
  // NOTE: Do NOT wait for "OK" separately before "+HTTPACTION:".
  // A76XX can send OK and +HTTPACTION in the same UART chunk — waiting for OK
  // first would consume the +HTTPACTION URC, causing a 30s timeout.
  // waitForToken skips non-matching lines (like "OK") and catches ERROR via isAtError().
  ESP_LOGI(TAG, "[HTTP:POST] step 6/7: HTTPACTION=1");
  UartDrv::flushSim();
  log.appendf("[SIM] AT>AT+HTTPACTION=1\n");
  if (!UartDrv::writeLineSim("AT+HTTPACTION=1")) {
    ESP_LOGE(TAG, "[HTTP:POST] FAIL at step HTTPACTION (uart write)");
    log.appendf("[SIM] HTTP POST FAIL: uart write HTTPACTION\n");
    httpTermSafe(log);
    return false;
  }
  if (!waitForToken("+HTTPACTION:", cfg::kSimHttpActionTimeoutMs, log, &actionLine) ||
      !parseHttpActionLine(actionLine, result)) {
    ESP_LOGE(TAG, "[HTTP:POST] FAIL at step HTTPACTION (no +HTTPACTION response)");
    log.appendf("[SIM] HTTP POST FAIL: no +HTTPACTION URC\n");
    httpTermSafe(log);
    return false;
  }

  // --- Step 7: Check result & read response body ---
  ESP_LOGI(TAG, "[HTTP:POST] step 7/7: status=%d body=%d", result.status, result.body_len);
  log.appendf("[SIM] HTTP POST status=%d body=%d\n", result.status, result.body_len);

  // Read and log server response body (for debugging)
  if (is2xx(result.status) && result.body_len > 0) {
    char readCmd[48];
    std::snprintf(readCmd, sizeof(readCmd), "AT+HTTPREAD=0,%d", result.body_len);
    if (sendAtExpect(readCmd, "+HTTPREAD:", 5000, log)) {
      std::string body;
      uint32_t t0 = (uint32_t)xTaskGetTickCount();
      while (pdTICKS_TO_MS(xTaskGetTickCount() - t0) < 5000) {
        std::string line = UartDrv::readLineSim(500);
        if (line.empty()) continue;
        log.appendf("[SIM] <%s\n", line.c_str());
        if (line.find("OK") != std::string::npos) break;
        if (isAtError(line)) break;
        if (!body.empty()) body += '\n';
        body += line;
      }
      if (!body.empty()) {
        ESP_LOGI(TAG, "[HTTP:POST] server response: '%s'", body.c_str());
        log.appendf("[SIM] POST response: %s\n", body.c_str());
      }
    }
  }

  httpTermSafe(log);

  if (!is2xx(result.status)) {
    ESP_LOGW(TAG, "[HTTP:POST] FAIL: server returned %d", result.status);
    log.appendf("[SIM] HTTP POST FAIL: status %d\n", result.status);
    return false;
  }

  ESP_LOGI(TAG, "[HTTP:POST] OK");
  return true;
}

bool Sim4GModule::httpGet(const std::string& url, std::string& response,
                           LogBuffer& log) {
  ESP_LOGI(TAG, "[HTTP:GET] url=%s", url.c_str());
  log.appendf("[SIM] HTTP GET url=%s\n", url.c_str());

  if (!active_) {
    ESP_LOGW(TAG, "[HTTP:GET] FAIL: module inactive");
    log.appendf("[SIM] HTTP GET FAIL: module inactive\n");
    return false;
  }

  std::string actionLine;
  HttpActionResult result{};
  char cmd[320];

  // --- Step 1-2: Init HTTP + set bearer CID (with PDP verify & retry) ---
  if (!httpInitAndSetBearer("GET", log)) {
    return false;
  }

  // --- Step 3: Set URL ---
  ESP_LOGI(TAG, "[HTTP:GET] step 3/6: HTTPPARA URL");
  std::snprintf(cmd, sizeof(cmd), "AT+HTTPPARA=\"URL\",\"%s\"", url.c_str());
  if (!sendAtOk(cmd, 2000, log)) {
    ESP_LOGE(TAG, "[HTTP:GET] FAIL at step HTTPPARA URL");
    log.appendf("[SIM] HTTP GET FAIL at HTTPPARA URL\n");
    httpTermSafe(log);
    return false;
  }

  // --- Step 4: Execute HTTP GET ---
  // NOTE: Do NOT wait for "OK" separately before "+HTTPACTION:".
  // A76XX can send OK and +HTTPACTION in the same UART chunk — waiting for OK
  // first would consume the +HTTPACTION URC, causing a 30s timeout.
  ESP_LOGI(TAG, "[HTTP:GET] step 4/6: HTTPACTION=0");
  UartDrv::flushSim();
  log.appendf("[SIM] AT>AT+HTTPACTION=0\n");
  if (!UartDrv::writeLineSim("AT+HTTPACTION=0")) {
    ESP_LOGE(TAG, "[HTTP:GET] FAIL at step HTTPACTION (uart write)");
    log.appendf("[SIM] HTTP GET FAIL: uart write HTTPACTION\n");
    httpTermSafe(log);
    return false;
  }
  if (!waitForToken("+HTTPACTION:", cfg::kSimHttpActionTimeoutMs, log, &actionLine) ||
      !parseHttpActionLine(actionLine, result)) {
    ESP_LOGE(TAG, "[HTTP:GET] FAIL at step HTTPACTION (no +HTTPACTION response)");
    log.appendf("[SIM] HTTP GET FAIL: no +HTTPACTION URC\n");
    httpTermSafe(log);
    return false;
  }

  ESP_LOGI(TAG, "[HTTP:GET] action result: status=%d body=%d", result.status, result.body_len);
  log.appendf("[SIM] HTTP GET status=%d body=%d\n", result.status, result.body_len);
  if (!is2xx(result.status) || result.body_len <= 0) {
    ESP_LOGW(TAG, "[HTTP:GET] FAIL: server returned %d (body=%d)",
             result.status, result.body_len);
    log.appendf("[SIM] HTTP GET FAIL: status %d\n", result.status);
    httpTermSafe(log);
    return false;
  }

  // --- Step 5: Read response body ---
  // NOTE: A76XX often sends +HTTPREAD header, body data, and OK in a single UART
  // chunk. Do NOT use waitForToken("+HTTPREAD:") separately — it would consume
  // the body. Instead, accumulate all raw data then parse out the body.
  ESP_LOGI(TAG, "[HTTP:GET] step 5/6: HTTPREAD (%d bytes)", result.body_len);
  std::snprintf(cmd, sizeof(cmd), "AT+HTTPREAD=0,%d", result.body_len);
  UartDrv::flushSim();
  log.appendf("[SIM] AT>%s\n", cmd);
  if (!UartDrv::writeLineSim(cmd)) {
    ESP_LOGE(TAG, "[HTTP:GET] FAIL at step HTTPREAD (uart write)");
    log.appendf("[SIM] HTTP GET FAIL: uart write HTTPREAD\n");
    httpTermSafe(log);
    return false;
  }

  // Accumulate all HTTPREAD response data into one buffer
  std::string rawRead;
  {
    uint32_t t0 = (uint32_t)xTaskGetTickCount();
    while (pdTICKS_TO_MS(xTaskGetTickCount() - t0) < 5000) {
      std::string chunk = UartDrv::readLineSim(500);
      if (chunk.empty()) continue;
      log.appendf("[SIM] <%s\n", chunk.c_str());
      rawRead += chunk;
      // Stop once we have +HTTPREAD header AND a trailing OK
      if (rawRead.find("+HTTPREAD:") != std::string::npos &&
          rawRead.find("OK") != std::string::npos) {
        break;
      }
      if (isAtError(rawRead)) break;
    }
  }

  // Parse body: everything between the first \n after "+HTTPREAD: <n>" and "OK"
  response.clear();
  size_t hdr = rawRead.find("+HTTPREAD:");
  if (hdr != std::string::npos) {
    size_t bodyStart = rawRead.find('\n', hdr);
    if (bodyStart != std::string::npos) {
      bodyStart++;  // skip the \n
      // Find trailing OK (search backwards for robustness)
      size_t bodyEnd = rawRead.rfind("OK");
      if (bodyEnd != std::string::npos && bodyEnd > bodyStart) {
        response = rawRead.substr(bodyStart, bodyEnd - bodyStart);
      } else {
        // No OK found — take everything after header
        response = rawRead.substr(bodyStart);
      }
      // Trim trailing \r\n whitespace
      while (!response.empty() &&
             (response.back() == '\r' || response.back() == '\n' || response.back() == ' ')) {
        response.pop_back();
      }
    }
  }

  if (!response.empty()) {
    ESP_LOGI(TAG, "[HTTP:GET] parsed body (%d bytes): '%s'",
             (int)response.size(), response.c_str());
    log.appendf("[SIM] GET body: %s\n", response.c_str());
  } else {
    ESP_LOGW(TAG, "[HTTP:GET] HTTPREAD raw: '%s'", rawRead.c_str());
    log.appendf("[SIM] HTTPREAD raw (unparsed): %s\n", rawRead.c_str());
  }

  // --- Step 6: Cleanup ---
  ESP_LOGI(TAG, "[HTTP:GET] step 6/6: cleanup");
  httpTermSafe(log);

  if (response.empty()) {
    ESP_LOGW(TAG, "[HTTP:GET] FAIL: empty response body");
    log.appendf("[SIM] HTTP GET FAIL: empty body\n");
    return false;
  }

  ESP_LOGI(TAG, "[HTTP:GET] OK response='%s'", response.c_str());
  return true;
}

// ============================================================
// OTA — chunked firmware download via AT+HTTPREAD
// ============================================================
namespace {

// Read the "+HTTPREAD: <len>" header line that precedes a data block.
// Reads byte-by-byte so it stops exactly at the newline that terminates the
// header — the next UART byte read after this returns is the first payload
// byte. A leading "OK" line (some A76XX firmwares emit one) is skipped.
// Returns true and sets `len` on success; false on AT error / timeout.
bool readHttpReadLen(int& len, uint32_t timeoutMs) {
  std::string line;
  uint32_t start = (uint32_t)xTaskGetTickCount();
  while (pdTICKS_TO_MS(xTaskGetTickCount() - start) < timeoutMs) {
    uint8_t c;
    if (UartDrv::readSim(&c, 1, 200) != 1) continue;
    if (c == '\n') {
      const char* p = strstr(line.c_str(), "+HTTPREAD:");
      if (p) {
        int n = 0;
        if (std::sscanf(p + 10, " %d", &n) == 1) {
          len = n;
          return true;
        }
      }
      if (isAtError(line)) return false;
      line.clear();
    } else if (c != '\r') {
      line.push_back((char)c);
    }
  }
  return false;
}

// Fast-drain the trailing response (e.g. "\r\n+HTTPREAD: 0\r\nOK\r\n") up to and
// including the final "OK", so the next AT+HTTPREAD response starts clean.
// Returns as soon as "OK" is seen; bounded by timeoutMs.
void drainToOk(uint32_t timeoutMs) {
  std::string s;
  uint32_t start = (uint32_t)xTaskGetTickCount();
  while (pdTICKS_TO_MS(xTaskGetTickCount() - start) < timeoutMs) {
    uint8_t c;
    if (UartDrv::readSim(&c, 1, 100) != 1) continue;
    s.push_back((char)c);
    if (s.size() > 64) s.erase(0, s.size() - 64);
    if (s.find("OK\r") != std::string::npos || s.find("OK\n") != std::string::npos) return;
  }
}

} // namespace

bool Sim4GModule::downloadOtaImage(const std::string& binUrl, LogBuffer& log) {
  ESP_LOGI(TAG, "[OTA] download via SIM: %s", binUrl.c_str());
  log.appendf("[SIM] OTA download url=%s\n", binUrl.c_str());

  if (!active_) {
    ESP_LOGW(TAG, "[OTA] FAIL: module inactive");
    log.appendf("[SIM] OTA FAIL: module inactive\n");
    return false;
  }

  // --- Target partition ---
  const esp_partition_t* part = esp_ota_get_next_update_partition(nullptr);
  if (!part) {
    ESP_LOGE(TAG, "[OTA] no OTA partition");
    log.appendf("[SIM] OTA FAIL: no OTA partition\n");
    return false;
  }
  log.appendf("[SIM] OTA target=%s size=%uK\n", part->label, (unsigned)(part->size / 1024));

  char cmd[320];

  // --- Step 1: Probe total size with one (non-ranged) HTTPACTION header ---
  // The image is then fetched in small HTTP Range windows (Step 3), each its own
  // GET, so the modem never caches more than one window. A whole-file GET + ranged
  // HTTPREAD is unusable on A76XX: HTTPREAD past ~152 KB returns ERROR (body-cache
  // cap), and accumulating many HTTPACTIONs in one HTTPINIT session also fails.
  if (!httpInitAndSetBearer("OTA", log)) return false;
  std::snprintf(cmd, sizeof(cmd), "AT+HTTPPARA=\"URL\",\"%s\"", binUrl.c_str());
  if (!sendAtOk(cmd, 2000, log)) {
    ESP_LOGE(TAG, "[OTA] FAIL at HTTPPARA URL");
    log.appendf("[SIM] OTA FAIL at HTTPPARA URL\n");
    httpTermSafe(log);
    return false;
  }

  UartDrv::flushSim();
  log.appendf("[SIM] AT>AT+HTTPACTION=0 (size probe)\n");
  if (!UartDrv::writeLineSim("AT+HTTPACTION=0")) {
    ESP_LOGE(TAG, "[OTA] FAIL: write HTTPACTION");
    log.appendf("[SIM] OTA FAIL: write HTTPACTION\n");
    httpTermSafe(log);
    return false;
  }
  std::string actionLine;
  HttpActionResult act{};
  if (!waitForToken("+HTTPACTION:", cfg::kSimHttpActionTimeoutMs, log, &actionLine) ||
      !parseHttpActionLine(actionLine, act)) {
    ESP_LOGE(TAG, "[OTA] FAIL: no +HTTPACTION");
    log.appendf("[SIM] OTA FAIL: no +HTTPACTION URC\n");
    httpTermSafe(log);
    return false;
  }
  if (!is2xx(act.status) || act.body_len <= 0) {
    ESP_LOGW(TAG, "[OTA] FAIL: status=%d len=%d", act.status, act.body_len);
    log.appendf("[SIM] OTA FAIL: status=%d len=%d\n", act.status, act.body_len);
    httpTermSafe(log);
    return false;
  }
  const int total = act.body_len;
  if ((uint32_t)total > part->size) {
    ESP_LOGE(TAG, "[OTA] image %d > partition %u", total, (unsigned)part->size);
    log.appendf("[SIM] OTA FAIL: image %d > part %u\n", total, (unsigned)part->size);
    httpTermSafe(log);
    return false;
  }
  ESP_LOGI(TAG, "[OTA] image size=%d bytes", total);
  log.appendf("[SIM] OTA image=%d B\n", total);
  httpTermSafe(log);

  // --- Step 2: Begin flashing (pre-erases `total` bytes on the partition) ---
  esp_ota_handle_t otaHandle = 0;
  esp_err_t err = esp_ota_begin(part, total, &otaHandle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "[OTA] esp_ota_begin: %s", esp_err_to_name(err));
    log.appendf("[SIM] OTA FAIL: begin %s\n", esp_err_to_name(err));
    return false;
  }

  // --- Step 3: Ranged-window download loop ---
  const TickType_t deadline = xTaskGetTickCount() + pdMS_TO_TICKS(cfg::kOtaSimTotalTimeoutMs);
  const int kWindow = cfg::kOtaSimWindowSize;
  uint8_t buf[256];
  int offset = 0;
  bool ok = true;
  int lastPct = -1;

  while (offset < total) {
    if ((int32_t)(xTaskGetTickCount() - deadline) >= 0) {
      ESP_LOGE(TAG, "[OTA] total timeout at %d/%d", offset, total);
      log.appendf("[SIM] OTA FAIL: timeout %d/%d\n", offset, total);
      ok = false;
      break;
    }

    int win = total - offset;
    if (win > kWindow) win = kWindow;
    const int end = offset + win - 1;

    // Fresh HTTP session per window: the modem accumulates each window's response
    // buffer across HTTPACTIONs within one HTTPINIT session, and after ~10 windows
    // further AT commands return ERROR — so re-INIT to release it.
    httpTermSafe(log);
    if (!sendAtOk("AT+HTTPINIT", 2000, log)) {
      ESP_LOGE(TAG, "[OTA] FAIL: HTTPINIT @%d", offset);
      log.appendf("[SIM] OTA FAIL: HTTPINIT @%d\n", offset);
      ok = false;
      break;
    }
    // Mark the session open so the NEXT window's httpTermSafe() (and the cleanup
    // after the loop) actually sends AT+HTTPTERM. Without this the flag stays
    // false, HTTPTERM is never issued, and the following HTTPINIT returns ERROR
    // because the modem's HTTP service is still initialized.
    http_inited_ = true;
    std::snprintf(cmd, sizeof(cmd), "AT+HTTPPARA=\"URL\",\"%s\"", binUrl.c_str());
    if (!sendAtOk(cmd, 2000, log)) {
      ESP_LOGE(TAG, "[OTA] FAIL: set URL @%d", offset);
      log.appendf("[SIM] OTA FAIL: set URL @%d\n", offset);
      ok = false;
      break;
    }
    std::snprintf(cmd, sizeof(cmd), "AT+HTTPPARA=\"USERDATA\",\"Range: bytes=%d-%d\"", offset, end);
    if (!sendAtOk(cmd, 2000, log)) {
      ESP_LOGE(TAG, "[OTA] FAIL: set Range @%d", offset);
      log.appendf("[SIM] OTA FAIL: set Range @%d\n", offset);
      ok = false;
      break;
    }

    UartDrv::flushSim();
    log.appendf("[SIM] AT>AT+HTTPACTION=0 [%d-%d]\n", offset, end);
    if (!UartDrv::writeLineSim("AT+HTTPACTION=0")) {
      ESP_LOGE(TAG, "[OTA] FAIL: write HTTPACTION @%d", offset);
      log.appendf("[SIM] OTA FAIL: write HTTPACTION @%d\n", offset);
      ok = false;
      break;
    }
    std::string wline;
    HttpActionResult wact{};
    if (!waitForToken("+HTTPACTION:", cfg::kSimHttpActionTimeoutMs, log, &wline) ||
        !parseHttpActionLine(wline, wact)) {
      ESP_LOGE(TAG, "[OTA] FAIL: no +HTTPACTION @%d", offset);
      log.appendf("[SIM] OTA FAIL: no +HTTPACTION @%d\n", offset);
      ok = false;
      break;
    }
    if (wact.status == 200) {  // Range ignored → server would resend the whole file
      ESP_LOGE(TAG, "[OTA] Range not honored @%d (got 200, expected 206)", offset);
      log.appendf("[SIM] OTA FAIL: Range not honored @%d\n", offset);
      ok = false;
      break;
    }
    if (wact.status != 206 || wact.body_len <= 0) {
      ESP_LOGE(TAG, "[OTA] bad window status=%d len=%d @%d", wact.status, wact.body_len, offset);
      log.appendf("[SIM] OTA FAIL: window status=%d len=%d @%d\n", wact.status, wact.body_len, offset);
      ok = false;
      break;
    }
    const int len = wact.body_len;

    // One AT+HTTPREAD=0,<len> makes the modem stream the window body as a run of
    // "+HTTPREAD: <n>" sub-blocks (~1024 B each); consume them all. Do NOT issue
    // another HTTPREAD before the stream ends — a mid-stream HTTPREAD returns ERROR.
    UartDrv::flushSim();
    std::snprintf(cmd, sizeof(cmd), "AT+HTTPREAD=0,%d", len);
    log.appendf("[SIM] AT>%s\n", cmd);
    if (!UartDrv::writeLineSim(cmd)) {
      ESP_LOGE(TAG, "[OTA] FAIL: write HTTPREAD @%d", offset);
      log.appendf("[SIM] OTA FAIL: write HTTPREAD @%d\n", offset);
      ok = false;
      break;
    }

    int wgot = 0;
    while (wgot < len) {
      int blk = 0;
      if (!readHttpReadLen(blk, cfg::kOtaSimReadTimeoutMs)) {
        ESP_LOGE(TAG, "[OTA] no HTTPREAD header @%d+%d", offset, wgot);
        log.appendf("[SIM] OTA FAIL: HTTPREAD hdr @%d+%d\n", offset, wgot);
        ok = false;
        break;
      }
      if (blk <= 0) {
        ESP_LOGE(TAG, "[OTA] HTTPREAD early end @%d+%d", offset, wgot);
        log.appendf("[SIM] OTA FAIL: HTTPREAD early end @%d+%d\n", offset, wgot);
        ok = false;
        break;
      }

      // Read exactly `blk` payload bytes, flushing to flash as they arrive.
      int remaining = blk;
      uint32_t rdStart = (uint32_t)xTaskGetTickCount();
      while (remaining > 0) {
        int chunk = remaining < (int)sizeof(buf) ? remaining : (int)sizeof(buf);
        int n = UartDrv::readSim(buf, chunk, 1000);
        if (n <= 0) {
          if (pdTICKS_TO_MS(xTaskGetTickCount() - rdStart) > cfg::kOtaSimReadTimeoutMs) break;
          continue;
        }
        if (esp_ota_write(otaHandle, buf, n) != ESP_OK) {
          ESP_LOGE(TAG, "[OTA] esp_ota_write FAIL @%d", offset);
          ok = false;
          break;
        }
        remaining -= n;
        rdStart = (uint32_t)xTaskGetTickCount();
      }
      if (!ok) {
        log.appendf("[SIM] OTA FAIL: write @%d+%d\n", offset, wgot);
        break;
      }
      if (remaining != 0) {
        ESP_LOGE(TAG, "[OTA] short read @%d+%d: %d left", offset, wgot, remaining);
        log.appendf("[SIM] OTA FAIL: short read @%d+%d\n", offset, wgot);
        ok = false;
        break;
      }
      wgot += blk;
    }
    if (!ok) break;

    // Consume the trailing "+HTTPREAD: 0" / "OK" that closes the window stream.
    drainToOk(1000);
    offset += wgot;

    int pct = (int)((int64_t)offset * 100 / total);
    if (pct >= lastPct + 10) {
      lastPct = pct;
      ESP_LOGI(TAG, "[OTA] %d%% (%d/%d)", pct, offset, total);
      log.appendf("[SIM] OTA %d%% (%d/%d)\n", pct, offset, total);
    }
  }

  httpTermSafe(log);

  if (!ok || offset != total) {
    esp_ota_abort(otaHandle);
    ESP_LOGE(TAG, "[OTA] aborted at %d/%d", offset, total);
    log.appendf("[SIM] OTA aborted %d/%d\n", offset, total);
    return false;
  }

  // --- Step 6: Finalize (verifies the written image) + set boot partition ---
  err = esp_ota_end(otaHandle);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "[OTA] esp_ota_end: %s", esp_err_to_name(err));
    log.appendf("[SIM] OTA FAIL: end %s\n", esp_err_to_name(err));
    return false;
  }

  err = esp_ota_set_boot_partition(part);
  if (err != ESP_OK) {
    ESP_LOGE(TAG, "[OTA] set_boot_partition: %s", esp_err_to_name(err));
    log.appendf("[SIM] OTA FAIL: setboot %s\n", esp_err_to_name(err));
    return false;
  }

  ESP_LOGI(TAG, "[OTA] success, boot set to %s", part->label);
  log.appendf("[SIM] OTA OK -> reboot to %s\n", part->label);
  return true;
}

// ============================================================
// Power off
// ============================================================
void Sim4GModule::powerOff(LogBuffer& log) {
  ESP_LOGI(TAG, "power OFF");
  log.appendf("[SIM] power idle LOW\n");
  IoController::instance().setSimPower(false);
  active_ = false;
  http_inited_ = false;
}
