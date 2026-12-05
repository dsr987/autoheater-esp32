/*
 * Autoheater ESP32
 * FIRMWARE_VERSION: 0.0.9
 * CHANGELOG_START
 * - В шапку веб-интерфейса и favicon добавлена фирменная эмблема Autoheater.
 * - Для pre-release восстановлен штатный режим управления реальным отопителем; demo-режим отключён.
 * - Команды из WebSocket и настройка Wi-Fi обрабатываются в основном цикле ESP32, без изменения UART-очереди из асинхронных callback.
 * - Пуск разрешается только при свежем состоянии ожидания 0x00 и подтверждённом отсутствии ошибки; изменение мощности — только при свежем рабочем состоянии.
 * - Для регистров телеметрии добавлены отдельные признаки актуальности; веб-интерфейс больше не выдаёт нулевые значения за полученные измерения.
 * - Отображаемая ступень мощности синхронизируется с последним актуальным значением мощности штатного пульта или отопителя.
 * CHANGELOG_END
 *
 * Единственный исходник прошивки. index.html в корне репозитория встраивается
 * генератором tools/prepare_sketch.py в web_page.h перед компиляцией.
 *
 * Pinout is selected at compile time:
 * - ESP32: RX16, TX17, OLED SDA21/SCL22; no physical buttons, OLED always on.
 * - ESP32-C3: RX4, TX3, OLED SDA6/SCL7, buttons ADC1 with OLED sleep.
 * RX uses a 10k/20k divider; TX connects to DATA only through 1N4148.
 * Common GND. Never connect the heater's 5V DATA level directly to an ESP32 GPIO.
 */
#define AUTOHEATER_DEMO_MODE 0  // Set to 1 only for standalone demo builds
#define ELEGANTOTA_USE_ASYNC_WEBSERVER 1
#include <Arduino.h>
#include <WiFi.h>
#include <Preferences.h>
#include <freertos/FreeRTOS.h>
#include <freertos/queue.h>
#include <freertos/semphr.h>
#include <AsyncTCP.h>
#include <ESPAsyncWebServer.h>
#include <ElegantOTA.h>
#include <Wire.h>
#include <Adafruit_GFX.h>
#include <Adafruit_SSD1306.h>
#include <U8g2_for_Adafruit_GFX.h>
#include <math.h>
#include <string.h>
#include "web_page.h"

namespace {
constexpr char AP_SSID[] = "Autoheater";
constexpr char AP_PASSWORD[] = "12345678";  // Заменить перед эксплуатацией.
constexpr char OTA_USERNAME[] = "admin";    // Заменить перед эксплуатацией.
constexpr char OTA_PASSWORD[] = "admin";    // Заменить перед эксплуатацией.
// Board-specific pins only; heater protocol and application logic are shared.
#if defined(CONFIG_IDF_TARGET_ESP32C3)
constexpr int PIN_HEATER_RX = 4, PIN_HEATER_TX = 3;
constexpr int PIN_OLED_SDA = 6, PIN_OLED_SCL = 7;
constexpr int BUTTON_ADC_PIN = 1;   // ADC1 on ESP32-C3 SuperMini
#elif defined(CONFIG_IDF_TARGET_ESP32)
constexpr int PIN_HEATER_RX = 16, PIN_HEATER_TX = 17;
constexpr int PIN_OLED_SDA = 21, PIN_OLED_SCL = 22;
#else
#error "Unsupported target: build for classic ESP32 or ESP32-C3"
#endif

// =====================================================
// BUTTON ADC CALIBRATION — measured on the assembled C3 matrix.
// A ~= 3300mV, STOP ~= 1600mV, C ~= 1100mV.
// On classic ESP32 GPIO34 is ADC1; on C3 GPIO1 is ADC1.
// 11dB attenuation may saturate near the top of the range,
// therefore A uses a lower-bound threshold.
// Keep non-overlapping windows with margin for ADC noise.
// =====================================================
constexpr int BUTTON_A_MIN_MV = 2100, BUTTON_A_MAX_MV = 3600;
constexpr int BUTTON_STOP_MIN_MV = 1400, BUTTON_STOP_MAX_MV = 1900;
constexpr int BUTTON_C_MIN_MV = 900, BUTTON_C_MAX_MV = 1250;
constexpr uint32_t BUTTON_DEBOUNCE_MS = 50;
constexpr uint32_t BUTTON_SCAN_INTERVAL_MS = 10;
constexpr uint32_t HEATER_BAUD = 9600;
constexpr uint32_t CONSOLE_BAUD = 115200;
constexpr uint32_t FRAME_INTERBYTE_TIMEOUT_MS = 40;
constexpr uint32_t TX_IDLE_GAP_MS = 25;
constexpr uint32_t TX_REPEAT_GAP_MS = 21;
constexpr uint32_t RESPONSE_TIMEOUT_MS = 80;
constexpr uint32_t PANEL_SILENCE_MS = 2500;
constexpr uint32_t SILENT_POLL_INTERVAL_MS = 250;
constexpr uint32_t TELEMETRY_STALE_MS = 5000;
constexpr uint32_t UI_UPDATE_INTERVAL_MS = 500;
constexpr uint32_t OLED_UPDATE_INTERVAL_MS = 1000;
constexpr uint32_t OLED_SLEEP_TIMEOUT_MS = 5UL * 60UL * 1000UL;
constexpr size_t MAX_FRAME_DATA = 32;
constexpr size_t TX_QUEUE_SIZE = 32;
constexpr float POWER_LEVELS[] = {1000.0f, 1900.0f, 2800.0f, 3700.0f, 4600.0f};
constexpr uint32_t DEMO_STAGE_INTERVAL_MS = 3000;
constexpr uint8_t DEMO_STATES[] = {0x20, 0x24, 0x25, 0x27, 0x2F, 0x2E};
constexpr float DEMO_TEMPERATURES[] = {20.0f, 28.0f, 38.0f, 48.0f, 58.0f, 65.0f};
constexpr uint8_t POLL_REGISTERS[] = {0x50, 0x0C, 0x0B, 0x20, 0x24, 0x16, 0x10, 0x01};

HardwareSerial HeaterSerial(1);
AsyncWebServer server(80);
AsyncWebSocket websocket("/ws");

enum WebCommand : uint8_t { WEB_CMD_START, WEB_CMD_STOP, WEB_CMD_POWER_UP, WEB_CMD_POWER_DOWN, WEB_CMD_WAKE };
enum WifiCommandType : uint8_t { WIFI_CMD_CONFIG = 1, WIFI_CMD_CLEAR = 2 };
struct WifiCommand {
  uint8_t type = 0;
  char ssid[33] = {};
  char password[64] = {};
};
QueueHandle_t webCommandQueue = nullptr;
QueueHandle_t wifiCommandQueue = nullptr;
SemaphoreHandle_t wifiStateMutex = nullptr;
bool wifiConfigured = false;
bool wifiConnecting = false;
String wifiSsid, wifiPassword;
uint32_t wifiConnectStartedMs = 0;
uint32_t lastWifiAttemptMs = 0;
uint32_t wifiRetryDelayMs = 5000;
constexpr uint32_t WIFI_CONNECT_TIMEOUT_MS = 20000;
constexpr uint32_t WIFI_RETRY_MAX_MS = 60000;
Adafruit_SSD1306 display(128, 64, &Wire, -1);
U8G2_FOR_ADAFRUIT_GFX oledFont;

struct HeaterState {
  uint8_t state = 0, step = 0, error = 0xFF;
  float nodeTemperature = NAN, voltage = NAN, panelTemperature = NAN;
  uint32_t fanRpm = 0, fuelDoses = 0, lastResponseMs = 0;
  uint32_t lastStateMs = 0, lastErrorMs = 0, lastStepMs = 0;
  uint32_t lastTemperatureMs = 0, lastVoltageMs = 0, lastPanelTemperatureMs = 0;
  uint32_t lastFanMs = 0, lastFuelDosesMs = 0;
  bool stateReceived = false, errorReceived = false;
  bool stepReceived = false, fanReceived = false, fuelDosesReceived = false;
} heater;

struct ParsedFrame {
  uint8_t sync = 0, command = 0;
  uint16_t length = 0;
  uint8_t data[MAX_FRAME_DATA] = {};
  bool crcOk = false;
};

uint8_t crc8Maxim(const uint8_t *data, size_t length) {
  uint8_t crc = 0;
  while (length--) {
    crc ^= *data++;
    for (uint8_t bit = 0; bit < 8; ++bit)
      crc = (crc & 1) ? uint8_t((crc >> 1) ^ 0x8C) : uint8_t(crc >> 1);
  }
  return crc;
}

class FrameParser {
 public:
  bool feed(uint8_t byte, uint32_t now, ParsedFrame &frame) {
    if (count_ && uint32_t(now - lastByteMs_) > FRAME_INTERBYTE_TIMEOUT_MS) reset();
    if (!count_) {
      if (byte != 0xA5 && byte != 0xA0) return false;
      buffer_[count_++] = byte;
      lastByteMs_ = now;
      return false;
    }
    if (count_ >= sizeof(buffer_)) {
      reset();
      if (byte == 0xA5 || byte == 0xA0) {
        buffer_[count_++] = byte;
        lastByteMs_ = now;
      }
      return false;
    }
    buffer_[count_++] = byte;
    lastByteMs_ = now;
    if (count_ < 4) return false;

    const uint16_t dataLength = (uint16_t(buffer_[2]) << 8) | buffer_[3];
    if (dataLength > MAX_FRAME_DATA) {
      reset();
      if (byte == 0xA5 || byte == 0xA0) {
        buffer_[count_++] = byte;
        lastByteMs_ = now;
      }
      return false;
    }
    const size_t frameLength = 4 + dataLength + 1;
    if (count_ < frameLength) return false;

    frame.sync = buffer_[0];
    frame.command = buffer_[1];
    frame.length = dataLength;
    if (dataLength) memcpy(frame.data, buffer_ + 4, dataLength);
    frame.crcOk = crc8Maxim(buffer_, frameLength - 1) == buffer_[frameLength - 1];
    reset();
    return true;
  }

 private:
  uint8_t buffer_[4 + MAX_FRAME_DATA + 1] = {};
  size_t count_ = 0;
  uint32_t lastByteMs_ = 0;
  void reset() { count_ = 0; lastByteMs_ = 0; }
} parser;

struct TxFrame { uint8_t bytes[10] = {}; uint8_t length = 0; };
TxFrame txQueue[TX_QUEUE_SIZE];
size_t txHead = 0, txTail = 0;

float panelPower = NAN, heaterPower = NAN, desiredPower = POWER_LEVELS[0];
uint32_t panelPowerAtMs = 0, heaterPowerAtMs = 0;
bool panelPowerReceived = false, heaterPowerReceived = false;
uint8_t savedProgramLevel = 1;
bool powerOverride = false, oledReady = false;
uint8_t pendingRegister = 0xFF;
bool awaitingResponse = false;
uint32_t responseDeadlineMs = 0;
uint8_t echoBytes[10] = {};
size_t echoLength = 0, echoIndex = 0;
uint32_t echoDeadlineMs = 0;
uint32_t lastRxMs = 0, lastPanelActivityMs = 0, nextTxAtMs = 0;
uint32_t lastSilentPollMs = 0, lastUiUpdateMs = 0, lastOledUpdateMs = 0;
volatile uint32_t lastUserActivityMs = 0;
volatile bool oledWakeRequested = false;
bool oledSleeping = false;
uint32_t validFrames = 0, invalidFrames = 0;
uint8_t silentPollIndex = 0;
bool demoHeating = false;
uint8_t demoStageIndex = 0;
uint32_t demoStageStartedMs = 0;

enum PhysicalButton : uint8_t { BUTTON_NONE, BUTTON_A, BUTTON_STOP, BUTTON_C };
PhysicalButton buttonCandidate = BUTTON_NONE, buttonStable = BUTTON_NONE;
uint32_t buttonCandidateSinceMs = 0, lastButtonScanMs = 0;
int buttonLastMillivolts = 0;
constexpr size_t DIAGNOSTIC_LOG_CAPACITY = 64;
enum DiagnosticKind : uint8_t { DIAG_UNKNOWN_STATE, DIAG_UNKNOWN_ERROR, DIAG_UNKNOWN_REGISTER, DIAG_UNKNOWN_FRAME };
struct DiagnosticEntry {
  uint32_t atMs = 0;
  uint8_t kind = 0, code = 0, reg = 0xFF, sync = 0, command = 0;
  uint16_t length = 0;
};
DiagnosticEntry diagnosticLog[DIAGNOSTIC_LOG_CAPACITY];
size_t diagnosticHead = 0, diagnosticCount = 0;
uint32_t diagnosticDropped = 0;
portMUX_TYPE diagnosticMux = portMUX_INITIALIZER_UNLOCKED;
uint32_t lastUnknownFrameSignature = 0, lastUnknownFrameAtMs = 0;
uint32_t lastUnknownRegisterSignature = 0, lastUnknownRegisterAtMs = 0;

uint32_t readU32LE(const uint8_t *p) {
  return uint32_t(p[0]) | (uint32_t(p[1]) << 8) |
         (uint32_t(p[2]) << 16) | (uint32_t(p[3]) << 24);
}
float readFloatLE(const uint8_t *p) {
  static_assert(sizeof(float) == 4, "Protocol requires float32");
  float value = NAN;
  memcpy(&value, p, sizeof(value));
  return value;
}
bool queueIsEmpty() { return txHead == txTail; }
bool queueIsFull() { return ((txHead + 1) % TX_QUEUE_SIZE) == txTail; }
bool enqueueFrame(const uint8_t *bytes, uint8_t length) {
  if (queueIsFull() || !length || length > sizeof(txQueue[0].bytes)) return false;
  memcpy(txQueue[txHead].bytes, bytes, length);
  txQueue[txHead].length = length;
  txHead = (txHead + 1) % TX_QUEUE_SIZE;
  return true;
}
bool enqueueWriteByte(uint8_t reg, uint8_t value) {
  uint8_t frame[7] = {0xA5, 0x01, 0x00, 0x02, reg, value, 0};
  frame[6] = crc8Maxim(frame, 6);
  return enqueueFrame(frame, sizeof(frame));
}
bool enqueueWriteFloat(uint8_t reg, float value) {
  if (!isfinite(value)) return false;
  uint8_t frame[10] = {0xA5, 0x01, 0x00, 0x05, reg, 0, 0, 0, 0, 0};
  memcpy(frame + 5, &value, sizeof(value));
  frame[9] = crc8Maxim(frame, 9);
  return enqueueFrame(frame, sizeof(frame));
}
bool enqueueRead(uint8_t reg) {
  uint8_t frame[6] = {0xA5, 0x30, 0x00, 0x01, reg, 0};
  frame[5] = crc8Maxim(frame, 5);
  return enqueueFrame(frame, sizeof(frame));
}
bool telemetryIsFresh(uint32_t timestamp) {
  return timestamp && uint32_t(millis() - timestamp) < TELEMETRY_STALE_MS;
}
bool heaterIsLive() {
#if AUTOHEATER_DEMO_MODE
  return true;
#else
  return telemetryIsFresh(heater.lastResponseMs);
#endif
}
bool heaterStateIsFresh() {
#if AUTOHEATER_DEMO_MODE
  return heater.stateReceived;
#else
  return heater.stateReceived && telemetryIsFresh(heater.lastStateMs);
#endif
}
bool heaterErrorIsFresh() {
#if AUTOHEATER_DEMO_MODE
  return heater.errorReceived;
#else
  return heater.errorReceived && telemetryIsFresh(heater.lastErrorMs);
#endif
}
bool heaterCanStart() {
  return heaterIsLive() && heaterStateIsFresh() && heater.state == 0x00 &&
         heaterErrorIsFresh() && heater.error == 0xFF;
}
void requestOledWake();
int selectedPowerLevel(float power);
bool heaterCanAdjustPower() {
  if (!heaterIsLive() || !heaterStateIsFresh() ||
      !heaterErrorIsFresh() || heater.error != 0xFF) return false;
  switch (heater.state) {
    // Allow power changes only after flame detection, during ramp or established burn.
    case 0x25: case 0x27: case 0x2F: case 0x2E:
      return true;
    default:
      return false;
  }
}
float currentPowerValue() {
#if AUTOHEATER_DEMO_MODE
  return desiredPower;
#else
  if (powerOverride && isfinite(desiredPower)) return desiredPower;
  const bool panelFresh = panelPowerReceived && telemetryIsFresh(panelPowerAtMs);
  const bool heaterFresh = heaterPowerReceived && telemetryIsFresh(heaterPowerAtMs);
  if (panelFresh && (!heaterFresh || int32_t(panelPowerAtMs - heaterPowerAtMs) > 0))
    return panelPower;
  if (heaterFresh) return heaterPower;
  return NAN;
#endif
}
void clearPendingResponse() {
  awaitingResponse = false;
  pendingRegister = 0xFF;
  responseDeadlineMs = 0;
}
void expirePendingResponse(uint32_t now) {
  if (awaitingResponse && int32_t(now - responseDeadlineMs) >= 0)
    clearPendingResponse();
}

bool isConfirmedHeaterState(uint8_t state) {
  switch (state) {
    case 0x00: case 0x04: case 0x20: case 0x24: case 0x25: case 0x27: case 0x2F: case 0x38: case 0x2E:
      return true;
    default: // 0x0D remains a hypothesis.
      return false;
  }
}
bool isKnownRegister(uint8_t reg) {
  switch (reg) {
    case 0x50: case 0x0C: case 0x0B: case 0x20: case 0x24: case 0x16: case 0x10: case 0x01:
      return true;
    default: return false;
  }
}
void addDiagnosticEntry(uint8_t kind,uint8_t code,uint8_t reg,uint8_t sync,uint8_t command,uint16_t length) {
  DiagnosticEntry entry;
  entry.atMs=millis();entry.kind=kind;entry.code=code;entry.reg=reg;entry.sync=sync;entry.command=command;entry.length=length;
  portENTER_CRITICAL(&diagnosticMux);
  diagnosticLog[diagnosticHead]=entry;
  diagnosticHead=(diagnosticHead+1)%DIAGNOSTIC_LOG_CAPACITY;
  if(diagnosticCount<DIAGNOSTIC_LOG_CAPACITY)++diagnosticCount;else++diagnosticDropped;
  portEXIT_CRITICAL(&diagnosticMux);
}
void incrementValidFrames(){portENTER_CRITICAL(&diagnosticMux);++validFrames;portEXIT_CRITICAL(&diagnosticMux);}
void incrementCrcErrors(){portENTER_CRITICAL(&diagnosticMux);++invalidFrames;portEXIT_CRITICAL(&diagnosticMux);}
void logUnknownFrame(const ParsedFrame &frame,uint8_t reg) {
  const uint32_t signature=(uint32_t(frame.sync)<<24)|(uint32_t(frame.command)<<16)|(uint32_t(reg)<<8)|frame.length;
  const uint32_t now=millis();
  if(signature==lastUnknownFrameSignature&&uint32_t(now-lastUnknownFrameAtMs)<1000)return;
  lastUnknownFrameSignature=signature;lastUnknownFrameAtMs=now;
  addDiagnosticEntry(DIAG_UNKNOWN_FRAME,0,reg,frame.sync,frame.command,frame.length);
}
void logUnknownRegister(uint8_t reg,const ParsedFrame &frame) {
  const uint32_t signature=(uint32_t(frame.sync)<<24)|(uint32_t(frame.command)<<16)|(uint32_t(reg)<<8)|frame.length;
  const uint32_t now=millis();
  if(signature==lastUnknownRegisterSignature&&uint32_t(now-lastUnknownRegisterAtMs)<1000)return;
  lastUnknownRegisterSignature=signature;lastUnknownRegisterAtMs=now;
  addDiagnosticEntry(DIAG_UNKNOWN_REGISTER,reg,reg,frame.sync,frame.command,frame.length);
}
String buildDiagnosticsReport() {
  DiagnosticEntry snapshot[DIAGNOSTIC_LOG_CAPACITY];
  size_t count=0;uint32_t dropped=0,valid=0,crcErrors=0;
  portENTER_CRITICAL(&diagnosticMux);
  count=diagnosticCount;dropped=diagnosticDropped;valid=validFrames;crcErrors=invalidFrames;
  const size_t first=(diagnosticHead+DIAGNOSTIC_LOG_CAPACITY-count)%DIAGNOSTIC_LOG_CAPACITY;
  for(size_t i=0;i<count;++i)snapshot[i]=diagnosticLog[(first+i)%DIAGNOSTIC_LOG_CAPACITY];
  portEXIT_CRITICAL(&diagnosticMux);
  String report;report.reserve(7500);
  report+="valid_frames=";report+=String(valid);report+="\n";
  report+="crc_errors=";report+=String(crcErrors);report+="\n";
  report+="log_overwritten=";report+=String(dropped);report+="\n";
  report+="timestamp_basis=milliseconds since ESP32 boot\n--- LOG ---\n";
  for(size_t i=0;i<count;++i){
    const DiagnosticEntry &entry=snapshot[i];
    const unsigned long ms=entry.atMs,h=ms/3600000UL,m=(ms/60000UL)%60UL,s=(ms/1000UL)%60UL,frac=ms%1000UL;
    char line[144];
    switch(entry.kind){
      case DIAG_UNKNOWN_STATE:snprintf(line,sizeof(line),"[%lu:%02lu:%02lu.%03lu] UNKNOWN_STATE register=0x%02X code=0x%02X",h,m,s,frac,entry.reg,entry.code);break;
      case DIAG_UNKNOWN_ERROR:snprintf(line,sizeof(line),"[%lu:%02lu:%02lu.%03lu] UNKNOWN_ERROR register=0x%02X code=0x%02X",h,m,s,frac,entry.reg,entry.code);break;
      case DIAG_UNKNOWN_REGISTER:snprintf(line,sizeof(line),"[%lu:%02lu:%02lu.%03lu] UNKNOWN_REGISTER code=0x%02X frame_length=%u",h,m,s,frac,entry.code,entry.length);break;
      default:snprintf(line,sizeof(line),"[%lu:%02lu:%02lu.%03lu] UNKNOWN_FRAME sync=0x%02X command=0x%02X length=%u pending_register=0x%02X",h,m,s,frac,entry.sync,entry.command,entry.length,entry.reg);break;
    }
    report+=line;report+="\n";
  }
  if(!count)report+="Пока неизвестных или неподтверждённых кодов не обнаружено.\n";
  return report;
}

void handlePanelFrame(const ParsedFrame &frame) {
  lastPanelActivityMs=millis();bool recognized=false;
  if(frame.command==0x30&&frame.length==1){
    pendingRegister=frame.data[0];awaitingResponse=true;responseDeadlineMs=millis()+RESPONSE_TIMEOUT_MS;recognized=true;
    if(!isKnownRegister(pendingRegister))logUnknownRegister(pendingRegister,frame);
  }else if(frame.command==0x01&&frame.length==5&&frame.data[0]==0x01){
    const float incomingPower=readFloatLE(frame.data+1);if(!isfinite(incomingPower))return;
    panelPower=incomingPower;panelPowerAtMs=millis();panelPowerReceived=true;recognized=true;
    if(powerOverride&&fabsf(incomingPower-desiredPower)>0.5f)enqueueWriteFloat(0x01,desiredPower);
  }else if(frame.command==0x01&&frame.length==2&&(frame.data[0]==0x02||frame.data[0]==0x03)){recognized=true;}
  else if(frame.command==0x20&&frame.length==5&&(frame.data[0]==0x00||frame.data[0]==0x01)){
    if(frame.data[0]==0x00){const float t=readFloatLE(frame.data+1);if(isfinite(t)){heater.panelTemperature=t;heater.lastPanelTemperatureMs=millis();}}
    recognized=true;
  }
  if(!recognized)logUnknownFrame(frame,0xFF);
}

void handleHeaterFrame(const ParsedFrame &frame) {
  if(frame.command!=0x00){logUnknownFrame(frame,pendingRegister);return;}
  if(!awaitingResponse||int32_t(millis()-responseDeadlineMs)>=0){logUnknownFrame(frame,0xFF);return;}
  if(frame.length!=1&&frame.length!=4){logUnknownFrame(frame,pendingRegister);clearPendingResponse();return;}
  const uint8_t *data=frame.data;bool accepted=false;
  switch(pendingRegister){
    case 0x0B:
      if(frame.length==1){
        if(data[0]!=0xFF&&(!heater.errorReceived||heater.error!=data[0]))addDiagnosticEntry(DIAG_UNKNOWN_ERROR,data[0],0x0B,frame.sync,frame.command,frame.length);
        heater.error=data[0];heater.errorReceived=true;heater.lastErrorMs=millis();accepted=true;
      }break;
    case 0x0C:if(frame.length==4){heater.step=uint8_t(readU32LE(data));heater.stepReceived=true;heater.lastStepMs=millis();accepted=true;}break;
    case 0x50:
      if(frame.length==1){
        if(!isConfirmedHeaterState(data[0])&&(!heater.stateReceived||heater.state!=data[0]))addDiagnosticEntry(DIAG_UNKNOWN_STATE,data[0],0x50,frame.sync,frame.command,frame.length);
        heater.state=data[0];heater.stateReceived=true;heater.lastStateMs=millis();accepted=true;
      }break;
    case 0x20:{if(frame.length==4){const float v=readFloatLE(data);if(isfinite(v)){heater.nodeTemperature=v;heater.lastTemperatureMs=millis();accepted=true;}}break;}
    case 0x24:{if(frame.length==4){const float v=readFloatLE(data);if(isfinite(v)){heater.voltage=v;heater.lastVoltageMs=millis();accepted=true;}}break;}
    case 0x10:if(frame.length==4){heater.fuelDoses=readU32LE(data);heater.fuelDosesReceived=true;heater.lastFuelDosesMs=millis();accepted=true;}break;
    case 0x16:if(frame.length==4){heater.fanRpm=readU32LE(data);heater.fanReceived=true;heater.lastFanMs=millis();accepted=true;}break;
    case 0x01:{if(frame.length==4){const float v=readFloatLE(data);if(isfinite(v)){heaterPower=v;heaterPowerAtMs=millis();heaterPowerReceived=true;accepted=true;}}break;}
    default:logUnknownRegister(pendingRegister,frame);break;
  }
  if(accepted){heater.lastResponseMs=millis();incrementValidFrames();}
  else if(isKnownRegister(pendingRegister))logUnknownFrame(frame,pendingRegister);
  clearPendingResponse();
}

void handleFrame(const ParsedFrame &frame) {
  if(!frame.crcOk){incrementCrcErrors();return;}
  if(frame.sync==0xA5){incrementValidFrames();handlePanelFrame(frame);}
  else if(frame.sync==0xA0){handleHeaterFrame(frame);}
  else logUnknownFrame(frame,0xFF);
}

bool consumeEcho(uint8_t byte, uint32_t now) {
  if (!echoLength) return false;
  if (int32_t(now - echoDeadlineMs) > 0) {
    echoLength = 0;
    echoIndex = 0;
    return false;
  }
  if (byte == echoBytes[echoIndex]) {
    if (++echoIndex >= echoLength) { echoLength = 0; echoIndex = 0; }
    return true;
  }
  echoLength = 0;
  echoIndex = 0;
  return false;
}

void pumpRx() {
  while (HeaterSerial.available() > 0) {
    const int incoming = HeaterSerial.read();
    if (incoming < 0) continue;
    const uint32_t now = millis();
    if (consumeEcho(uint8_t(incoming), now)) continue;
    lastRxMs = now;
    ParsedFrame frame;
    if (parser.feed(uint8_t(incoming), now, frame)) handleFrame(frame);
  }
}

void injectTask() {
  if (queueIsEmpty()) return;
  const uint32_t now = millis();
  expirePendingResponse(now);
  if (awaitingResponse) return;
  if (int32_t(now - nextTxAtMs) < 0) return;
  if (uint32_t(now - lastRxMs) < TX_IDLE_GAP_MS) return;

  TxFrame &frame = txQueue[txTail];
  memcpy(echoBytes, frame.bytes, frame.length);
  echoLength = frame.length;
  echoIndex = 0;
  echoDeadlineMs = now + 30;
  HeaterSerial.write(frame.bytes, frame.length);
  HeaterSerial.flush();

  if (frame.bytes[1] == 0x30 && frame.length == 6) {
    pendingRegister = frame.bytes[4];
    awaitingResponse = true;
    responseDeadlineMs = millis() + RESPONSE_TIMEOUT_MS;
  }
  txTail = (txTail + 1) % TX_QUEUE_SIZE;
  nextTxAtMs = millis() + TX_REPEAT_GAP_MS;
}

bool commandStart() {
  if (!heaterCanStart()) return false;
  const size_t queued = (txHead + TX_QUEUE_SIZE - txTail) % TX_QUEUE_SIZE;
  if (queued + 6 >= TX_QUEUE_SIZE) return false;
  for (uint8_t i = 0; i < 3; ++i)
    if (!enqueueWriteByte(0x02, 0x00)) return false;
  for (uint8_t i = 0; i < 3; ++i)
    if (!enqueueWriteByte(0x03, 0x01)) return false;
  return true;
}
bool commandStop() {
  // Stop supersedes every command that has not yet been transmitted.
  txTail = txHead;
  for (uint8_t i = 0; i < 3; ++i)
    if (!enqueueWriteByte(0x03, 0x00)) return false;
  return true;
}
bool commandPower(int direction) {
  if (!heaterCanAdjustPower()) return false;
  const float current = currentPowerValue();
  if (!isfinite(current)) return false;
  size_t closest = 0;
  float smallestDifference = INFINITY;
  for (size_t i = 0; i < 5; ++i) {
    const float difference = fabsf(POWER_LEVELS[i] - current);
    if (difference < smallestDifference) { smallestDifference = difference; closest = i; }
  }
  const int selected = constrain(int(closest) + direction, 0, 4);
  const float nextPower = POWER_LEVELS[selected];
  // Do not change RAM/NVS state unless the UART command was queued.
  if (!enqueueWriteFloat(0x01, nextPower)) return false;
  desiredPower = nextPower;
  savedProgramLevel = uint8_t(selected + 1);
  powerOverride = true;
  Preferences preferences;
  if (preferences.begin("heater", false)) {
    preferences.putUChar("program", savedProgramLevel);
    preferences.end();
  }
  return true;
}
void processWebCommands() {
  if (!webCommandQueue) return;
  WebCommand command;
  while (xQueueReceive(webCommandQueue, &command, 0) == pdTRUE) {
    switch (command) {
      case WEB_CMD_START:
        if (!commandStart()) Serial.println("[WARN] Start rejected: heater is not confirmed ready or TX queue is full");
        break;
      case WEB_CMD_STOP:
        if (!commandStop()) Serial.println("[WARN] Stop command could not be queued");
        break;
      case WEB_CMD_POWER_UP:
        if (!commandPower(+1)) Serial.println("[WARN] Power-up rejected: heater is not in a confirmed operating state");
        break;
      case WEB_CMD_POWER_DOWN:
        if (!commandPower(-1)) Serial.println("[WARN] Power-down rejected: heater is not in a confirmed operating state");
        break;
      case WEB_CMD_WAKE:
        requestOledWake();
        break;
    }
  }
}

#if defined(CONFIG_IDF_TARGET_ESP32C3)
PhysicalButton readPhysicalButton() {
  const int millivolts = analogReadMilliVolts(BUTTON_ADC_PIN);
  buttonLastMillivolts = millivolts;
  if (millivolts >= BUTTON_A_MIN_MV && millivolts <= BUTTON_A_MAX_MV) return BUTTON_A;
  if (millivolts >= BUTTON_STOP_MIN_MV && millivolts <= BUTTON_STOP_MAX_MV) return BUTTON_STOP;
  if (millivolts >= BUTTON_C_MIN_MV && millivolts <= BUTTON_C_MAX_MV) return BUTTON_C;
  return BUTTON_NONE;
}
#endif


void requestOledWake() {
  lastUserActivityMs = millis();
  oledWakeRequested = true;
}

void oledPowerTask(uint32_t now) {
  if (!oledReady) return;
#if defined(CONFIG_IDF_TARGET_ESP32C3)
  if (oledWakeRequested) {
    oledWakeRequested = false;
    if (oledSleeping) {
      display.ssd1306_command(SSD1306_DISPLAYON);
      oledSleeping = false;
      lastOledUpdateMs = 0;
    }
  }

  if (!oledSleeping &&
      uint32_t(now - lastUserActivityMs) >= OLED_SLEEP_TIMEOUT_MS) {
    display.ssd1306_command(SSD1306_DISPLAYOFF);
    oledSleeping = true;
  }
#else
  // Classic ESP32 has no physical buttons to wake the display: keep OLED on.
  (void)now;
  oledWakeRequested = false;
  oledSleeping = false;
#endif
}

void saveDemoProgram(int direction) {
  savedProgramLevel = uint8_t(constrain(int(savedProgramLevel) + direction, 1, 5));
  desiredPower = POWER_LEVELS[savedProgramLevel - 1];
  Preferences preferences;
  if (preferences.begin("heater", false)) {
    preferences.putUChar("program", savedProgramLevel);
    preferences.end();
  }
}

void startDemoHeating(uint32_t now) {
  demoHeating = true;
  demoStageIndex = 0;
  demoStageStartedMs = now;
  heater.state = DEMO_STATES[0];
  heater.stateReceived = true;
  heater.lastStateMs = now;
  heater.error = 0xFF;
  heater.errorReceived = true;
  heater.lastErrorMs = now;
  heater.nodeTemperature = DEMO_TEMPERATURES[0];
  heater.lastTemperatureMs = now;
  heater.lastResponseMs = now;
}

void stopDemoHeating(uint32_t now) {
  demoHeating = false;
  demoStageIndex = 0;
  heater.state = 0x00;
  heater.stateReceived = true;
  heater.lastStateMs = now;
  heater.error = 0xFF;
  heater.errorReceived = true;
  heater.lastErrorMs = now;
  heater.nodeTemperature = 20.0f;
  heater.lastTemperatureMs = now;
  heater.lastResponseMs = now;
}

void demoTask(uint32_t now) {
  if (!demoHeating) return;
  heater.lastResponseMs = now;
  if (demoStageIndex + 1 >= sizeof(DEMO_STATES) / sizeof(DEMO_STATES[0])) return;
  if (uint32_t(now - demoStageStartedMs) < DEMO_STAGE_INTERVAL_MS) return;
  ++demoStageIndex;
  demoStageStartedMs = now;
  heater.state = DEMO_STATES[demoStageIndex];
  heater.lastStateMs = now;
  heater.nodeTemperature = DEMO_TEMPERATURES[demoStageIndex];
  heater.lastTemperatureMs = now;
}

void handlePhysicalButton(PhysicalButton button) {
  requestOledWake();
#if AUTOHEATER_DEMO_MODE
  switch (button) {
    case BUTTON_A: saveDemoProgram(+1); break;
    case BUTTON_C: saveDemoProgram(-1); break;
    case BUTTON_STOP:
      if (heater.state == 0x00) startDemoHeating(millis());
      else stopDemoHeating(millis());
      break;
    case BUTTON_NONE: break;
  }
#else
  switch (button) {
    case BUTTON_A:
      if (!commandPower(+1)) Serial.println("[BUTTON] A: power-up command rejected");
      break;
    case BUTTON_C:
      if (!commandPower(-1)) Serial.println("[BUTTON] C: power-down command rejected");
      break;
    case BUTTON_STOP:
      // Same protocol actions as the web UI. The heater controller
      // decides what to do after receiving the command.
      if (heaterCanStart()) {
        if (!commandStart()) Serial.println("[BUTTON] STOP: start command rejected");
      } else {
        if (!commandStop()) Serial.println("[BUTTON] STOP: stop command queue full");
      }
      break;
    case BUTTON_NONE:
      break;
  }
#endif
}

#if defined(CONFIG_IDF_TARGET_ESP32C3)
void physicalButtonsTask(uint32_t now) {
  if (uint32_t(now - lastButtonScanMs) < BUTTON_SCAN_INTERVAL_MS) return;
  lastButtonScanMs = now;

  const PhysicalButton reading = readPhysicalButton();
  if (reading != buttonCandidate) {
    buttonCandidate = reading;
    buttonCandidateSinceMs = now;
    Serial.printf("[BUTTON] ADC=%d mV candidate=%u\n", buttonLastMillivolts, unsigned(reading));
    return;
  }

  if (reading != buttonStable &&
      uint32_t(now - buttonCandidateSinceMs) >= BUTTON_DEBOUNCE_MS) {
    const PhysicalButton previous = buttonStable;
    buttonStable = reading;
    // Trigger once on the transition from released to pressed.
    if (previous == BUTTON_NONE && buttonStable != BUTTON_NONE)
      handlePhysicalButton(buttonStable);
  }
}
#endif


void silentPollTask(uint32_t now) {
  if (uint32_t(now - lastPanelActivityMs) < PANEL_SILENCE_MS) return;
  if (awaitingResponse || !queueIsEmpty()) return;
  if (uint32_t(now - lastSilentPollMs) < SILENT_POLL_INTERVAL_MS) return;
  if (enqueueRead(POLL_REGISTERS[silentPollIndex])) {
    silentPollIndex = (silentPollIndex + 1) %
        (sizeof(POLL_REGISTERS) / sizeof(POLL_REGISTERS[0]));
    lastSilentPollMs = now;
  }
}


void broadcastState() {
  if (!websocket.count()) return;
  const bool live = heaterIsLive();
  char json[640];
  char heaterPowerJson[24];
  if (isfinite(heaterPower)) snprintf(heaterPowerJson, sizeof(heaterPowerJson), "%.0f", heaterPower);
  else strcpy(heaterPowerJson, "null");
  const bool staConnected = WiFi.status() == WL_CONNECTED;
  const int wifiRssi = staConnected ? WiFi.RSSI() : -127;
  const float shownPower = currentPowerValue();
  const bool powerValid = isfinite(shownPower) && heaterIsLive();
  const int displayedProgram = powerValid ? selectedPowerLevel(shownPower) : savedProgramLevel;
  const bool stateValid = heaterStateIsFresh();
  const bool errorValid = heaterErrorIsFresh();
  const bool stepValid = heater.stepReceived && telemetryIsFresh(heater.lastStepMs);
  const bool temperatureValid = isfinite(heater.nodeTemperature) && telemetryIsFresh(heater.lastTemperatureMs);
  const bool voltageValid = isfinite(heater.voltage) && telemetryIsFresh(heater.lastVoltageMs);
  const bool fanValid = heater.fanReceived && telemetryIsFresh(heater.lastFanMs);
  const bool doseValid = heater.fuelDosesReceived && telemetryIsFresh(heater.lastFuelDosesMs);
  const bool panelTemperatureValid = isfinite(heater.panelTemperature) && telemetryIsFresh(heater.lastPanelTemperatureMs);
  const bool heaterPowerValid = heaterPowerReceived && telemetryIsFresh(heaterPowerAtMs);
  const bool canStart = heaterCanStart();
  const bool canPower = heaterCanAdjustPower() && powerValid;
  snprintf(json,sizeof(json),
    "{\"st\":%u,\"stateValid\":%s,\"step\":%u,\"stepValid\":%s,\"program\":%d,\"programValid\":%s,"
    "\"err\":\"%02X\",\"errorValid\":%s,\"t\":%.1f,\"temperatureValid\":%s,"
    "\"v\":%.2f,\"voltageValid\":%s,\"fan\":%lu,\"fanValid\":%s,"
    "\"dose\":%lu,\"doseValid\":%s,\"tp\":%.1f,\"panelTemperatureValid\":%s,"
    "\"pw\":%.0f,\"powerValid\":%s,\"hp\":%s,\"heaterPowerValid\":%s,"
    "\"override\":%s,\"live\":%s,\"canStart\":%s,\"canPower\":%s,\"rssi\":%d,\"sta\":%s}",
    heater.state,stateValid?"true":"false",heater.step,stepValid?"true":"false",displayedProgram,powerValid?"true":"false",
    heater.error,errorValid?"true":"false",
    isfinite(heater.nodeTemperature)?heater.nodeTemperature:0.0f,temperatureValid?"true":"false",
    isfinite(heater.voltage)?heater.voltage:0.0f,voltageValid?"true":"false",
    (unsigned long)heater.fanRpm,fanValid?"true":"false",
    (unsigned long)heater.fuelDoses,doseValid?"true":"false",
    isfinite(heater.panelTemperature)?heater.panelTemperature:0.0f,panelTemperatureValid?"true":"false",
    powerValid?shownPower:0.0f,powerValid?"true":"false",heaterPowerJson,heaterPowerValid?"true":"false",
    powerOverride?"true":"false",live?"true":"false",canStart?"true":"false",canPower?"true":"false",
    wifiRssi,staConnected?"true":"false");
  websocket.textAll(json);
}

int selectedPowerLevel(float power) {
  if (!isfinite(power)) return 0;
  size_t closest = 0;
  float smallestDifference = INFINITY;
  for (size_t i = 0; i < sizeof(POWER_LEVELS) / sizeof(POWER_LEVELS[0]); ++i) {
    const float difference = fabsf(POWER_LEVELS[i] - power);
    if (difference < smallestDifference) {
      smallestDifference = difference;
      closest = i;
    }
  }
  return int(closest) + 1;
}

void drawOled() {
  if (!oledReady || oledSleeping) return;

  const float shownPower = currentPowerValue();
  const int programNumber = isfinite(shownPower) ? selectedPowerLevel(shownPower) : savedProgramLevel;
  char status[16];

  if (!heaterStateIsFresh()) {
    strcpy(status, "НЕТ ДАННЫХ");
  } else if (heaterErrorIsFresh() && heater.error != 0xFF) {
    snprintf(status, sizeof(status), "ОШИБКА %02X", heater.error);
  } else {
    switch (heater.state) {
      case 0x00: strcpy(status, "ОЖИДАНИЕ"); break;
      case 0x04: strcpy(status, "ПРОДУВКА"); break;
      case 0x0D: strcpy(status, "ДОЖИГ"); break;
      case 0x20: strcpy(status, "ПРОГРЕВ"); break;
      case 0x24: strcpy(status, "РОЗЖИГ"); break;
      case 0x25: strcpy(status, "ПЛАМЯ"); break;
      case 0x27: strcpy(status, "РАЗГОН"); break;
      case 0x2F: strcpy(status, "НА РЕЖИМЕ"); break;
      case 0x38: strcpy(status, "ПЕРЕХОД"); break;
      case 0x2E: strcpy(status, "РАБОТА"); break;
      default: strcpy(status, "НЕИЗВЕСТНО"); break;
    }
  }

  display.clearDisplay();
  display.setTextColor(SSD1306_WHITE);

  // Four logical areas: full-height program panel on the left,
  // temperature above status on the right.
  display.drawLine(64, 0, 64, 63, SSD1306_WHITE);
  display.drawLine(65, 32, 127, 32, SSD1306_WHITE);

  display.setTextSize(3);
  const int program = constrain(programNumber, 1, 5);
  display.setCursor(8, 20);
  display.print("P");
  display.print(program);

  display.setTextSize(2);
  display.setCursor(70, 8);
  if (isfinite(heater.nodeTemperature)) {
    display.print(int(lroundf(heater.nodeTemperature)));
  } else {
    display.print("--");
  }

  oledFont.setFontMode(1);
  oledFont.setForegroundColor(SSD1306_WHITE);
  oledFont.setFont(u8g2_font_6x12_t_cyrillic);
  oledFont.setCursor(66, 53);
  oledFont.print(status);
  display.display();
}


void loadPowerProgram() {
  Preferences preferences;
  if (!preferences.begin("heater", true)) return;
  savedProgramLevel = preferences.getUChar("program", 1);
  preferences.end();
  if (savedProgramLevel < 1 || savedProgramLevel > 5) savedProgramLevel = 1;
  desiredPower = POWER_LEVELS[savedProgramLevel - 1];
}

void loadWifiCredentials() {
  Preferences preferences;
  if (!preferences.begin("wifi", true)) {
    wifiConfigured = false;
    return;
  }
  wifiSsid = preferences.getString("ssid", "");
  wifiPassword = preferences.getString("password", "");
  preferences.end();
  wifiConfigured = wifiSsid.length() > 0;
}

void startWifiStation() {
  String ssid, password;
  bool configured = false;
  if (wifiStateMutex) xSemaphoreTake(wifiStateMutex, portMAX_DELAY);
  configured = wifiConfigured;
  ssid = wifiSsid;
  password = wifiPassword;
  if (wifiStateMutex) xSemaphoreGive(wifiStateMutex);
  if (!configured || !ssid.length()) return;
  WiFi.begin(ssid.c_str(), password.c_str());
  const uint32_t now = millis();
  if (wifiStateMutex) xSemaphoreTake(wifiStateMutex, portMAX_DELAY);
  wifiConnecting = true;
  wifiConnectStartedMs = now;
  lastWifiAttemptMs = now;
  if (wifiStateMutex) xSemaphoreGive(wifiStateMutex);
}

void wifiTask(uint32_t now) {
  const bool connected = WiFi.status() == WL_CONNECTED;
  bool configured, connecting;
  uint32_t connectStarted, lastAttempt;
  if (wifiStateMutex) xSemaphoreTake(wifiStateMutex, portMAX_DELAY);
  configured = wifiConfigured;
  connecting = wifiConnecting;
  connectStarted = wifiConnectStartedMs;
  lastAttempt = lastWifiAttemptMs;
  if (connected) wifiConnecting = false;
  if (wifiStateMutex) xSemaphoreGive(wifiStateMutex);
  if (connected) {
    wifiRetryDelayMs = 5000;
    return;
  }
  if (!configured) {
    if (wifiStateMutex) xSemaphoreTake(wifiStateMutex, portMAX_DELAY);
    wifiConnecting = false;
    if (wifiStateMutex) xSemaphoreGive(wifiStateMutex);
    return;
  }
  if (connecting && uint32_t(now - connectStarted) >= WIFI_CONNECT_TIMEOUT_MS) {
    if (wifiStateMutex) xSemaphoreTake(wifiStateMutex, portMAX_DELAY);
    wifiConnecting = false;
    lastWifiAttemptMs = now;
    if (wifiStateMutex) xSemaphoreGive(wifiStateMutex);
    wifiRetryDelayMs = wifiRetryDelayMs < WIFI_RETRY_MAX_MS / 2
        ? wifiRetryDelayMs * 2 : WIFI_RETRY_MAX_MS;
    connecting = false;
    lastAttempt = now;
  }
  if (!connecting && uint32_t(now - lastAttempt) >= wifiRetryDelayMs)
    startWifiStation();
}
void processWifiCommands() {
  if (!wifiCommandQueue) return;
  WifiCommand command;
  while (xQueueReceive(wifiCommandQueue, &command, 0) == pdTRUE) {
    Preferences preferences;
    if (!preferences.begin("wifi", false)) {
      Serial.println("[WiFi] Failed to open credential storage");
      continue;
    }
    if (command.type == WIFI_CMD_CONFIG) {
      const size_t ssidWritten = preferences.putString("ssid", command.ssid);
      const size_t passwordWritten = preferences.putString("password", command.password);
      preferences.end();
      if (!ssidWritten || (command.password[0] && !passwordWritten)) {
        Serial.println("[WiFi] Failed to persist credentials");
        continue;
      }
      if (wifiStateMutex) xSemaphoreTake(wifiStateMutex, portMAX_DELAY);
      wifiSsid = command.ssid;
      wifiPassword = command.password;
      wifiConfigured = true;
      wifiConnecting = false;
      if (wifiStateMutex) xSemaphoreGive(wifiStateMutex);
      WiFi.disconnect(false, false);
      wifiRetryDelayMs = 5000;
      lastWifiAttemptMs = millis() - wifiRetryDelayMs;
      startWifiStation();
      Serial.printf("[WiFi] New credentials queued for SSID %s\n", command.ssid);
    } else if (command.type == WIFI_CMD_CLEAR) {
      preferences.clear();
      preferences.end();
      if (wifiStateMutex) xSemaphoreTake(wifiStateMutex, portMAX_DELAY);
      wifiSsid = "";
      wifiPassword = "";
      wifiConfigured = false;
      wifiConnecting = false;
      if (wifiStateMutex) xSemaphoreGive(wifiStateMutex);
      WiFi.disconnect(false, false);
      Serial.println("[WiFi] Stored credentials cleared");
    } else {
      preferences.end();
    }
  }
}

String jsonEscape(const String &value) {
  String escaped;
  escaped.reserve(value.length() + 8);
  for (size_t i = 0; i < value.length(); ++i) {
    const char c = value[i];
    if (c == '\\' || c == '"') {
      escaped += '\\';
      escaped += c;
    } else if (uint8_t(c) >= 0x20) {
      escaped += c;
    }
  }
  return escaped;
}

String buildWifiStatusJson() {
  const bool connected = WiFi.status() == WL_CONNECTED;
  bool configured, connecting;
  String ssid;
  if (wifiStateMutex) xSemaphoreTake(wifiStateMutex, portMAX_DELAY);
  configured = wifiConfigured;
  connecting = wifiConnecting;
  ssid = wifiSsid;
  if (wifiStateMutex) xSemaphoreGive(wifiStateMutex);
  String json;
  json.reserve(220);
  json += "{\"configured\":";
  json += configured ? "true" : "false";
  json += ",\"connecting\":";
  json += connecting ? "true" : "false";
  json += ",\"connected\":";
  json += connected ? "true" : "false";
  json += ",\"ssid\":\"";
  json += jsonEscape(ssid);
  json += "\",\"ip\":\"";
  json += connected ? WiFi.localIP().toString() : "0.0.0.0";
  json += "\",\"rssi\":";
  json += connected ? String(WiFi.RSSI()) : String(-127);
  json += "}";
  return json;
}

void setupDemoOta() {
  WiFi.mode(WIFI_AP);
  if (!WiFi.softAP(AP_SSID, AP_PASSWORD))
    Serial.println("[ERROR] Demo Wi-Fi access point failed");
  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->redirect("/update");
  });
  ElegantOTA.begin(&server, OTA_USERNAME, OTA_PASSWORD);
  server.begin();
  Serial.printf("[WiFi] DEMO AP %s, IP %s; OTA: /update\n",
                AP_SSID, WiFi.softAPIP().toString().c_str());
}

void setupWeb() {
  WiFi.mode(WIFI_AP_STA);
  WiFi.setAutoReconnect(true);
  if (!WiFi.softAP(AP_SSID, AP_PASSWORD))
    Serial.println("[ERROR] Wi-Fi access point failed");

  loadWifiCredentials();
  if (wifiConfigured) startWifiStation();

  server.on("/", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send_P(200, "text/html; charset=utf-8", PAGE_HTML);
  });
  server.on("/health", HTTP_GET, [](AsyncWebServerRequest *request) {
    request->send(200, "application/json", "{\"ok\":true}");
  });
  server.on("/wifi/status", HTTP_GET, [](AsyncWebServerRequest *request) {
    AsyncWebServerResponse *response = request->beginResponse(200, "application/json", buildWifiStatusJson());
    response->addHeader("Cache-Control", "no-store");
    request->send(response);
  });
  server.on("/wifi/config", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!request->hasParam("ssid", true) || !request->hasParam("password", true)) {
      request->send(400, "application/json", "{\"ok\":false,\"error\":\"Missing SSID or password\"}");
      return;
    }
    const String ssid = request->getParam("ssid", true)->value();
    const String password = request->getParam("password", true)->value();
    if (!ssid.length() || ssid.length() > 32 || password.length() > 63 ||
        (password.length() > 0 && password.length() < 8)) {
      request->send(400, "application/json", "{\"ok\":false,\"error\":\"Invalid SSID or password length\"}");
      return;
    }
    if (!wifiCommandQueue) {
      request->send(503, "application/json", "{\"ok\":false,\"error\":\"Command queue unavailable\"}");
      return;
    }
    WifiCommand command;
    command.type = WIFI_CMD_CONFIG;
    strlcpy(command.ssid, ssid.c_str(), sizeof(command.ssid));
    strlcpy(command.password, password.c_str(), sizeof(command.password));
    if (xQueueSend(wifiCommandQueue, &command, 0) != pdTRUE) {
      request->send(503, "application/json", "{\"ok\":false,\"error\":\"Wi-Fi command queue full\"}");
      return;
    }
    request->send(202, "application/json", "{\"ok\":true}");
  });
  server.on("/wifi/clear", HTTP_POST, [](AsyncWebServerRequest *request) {
    if (!wifiCommandQueue) {
      request->send(503, "application/json", "{\"ok\":false,\"error\":\"Command queue unavailable\"}");
      return;
    }
    WifiCommand command;
    command.type = WIFI_CMD_CLEAR;
    if (xQueueSend(wifiCommandQueue, &command, 0) != pdTRUE) {
      request->send(503, "application/json", "{\"ok\":false,\"error\":\"Wi-Fi command queue full\"}");
      return;
    }
    request->send(202, "application/json", "{\"ok\":true}");
  });
  server.on("/diagnostics", HTTP_GET, [](AsyncWebServerRequest *request) {
    String report=buildDiagnosticsReport();
    AsyncWebServerResponse *response=request->beginResponse(200,"text/plain; charset=utf-8",report);
    response->addHeader("Cache-Control","no-store");
    request->send(response);
  });
  websocket.onEvent([](AsyncWebSocket *, AsyncWebSocketClient *, AwsEventType type,
                       void *arg, uint8_t *data, size_t length) {
    if (type != WS_EVT_DATA) return;
    AwsFrameInfo *info = static_cast<AwsFrameInfo *>(arg);
    if (!info->final || info->index != 0 || info->len != length ||
        info->opcode != WS_TEXT || !length || length > 16) return;
    char value[17] = {};
    memcpy(value, data, length);
    WebCommand command;
    if (strcmp(value, "wake") == 0) command = WEB_CMD_WAKE;
    else if (strcmp(value, "start") == 0) command = WEB_CMD_START;
    else if (strcmp(value, "stop") == 0) command = WEB_CMD_STOP;
    else if (strcmp(value, "pup") == 0) command = WEB_CMD_POWER_UP;
    else if (strcmp(value, "pdown") == 0) command = WEB_CMD_POWER_DOWN;
    else return;
    // AsyncWebServer callbacks only enqueue requests. UART and heater state
    // are owned by loop(), avoiding cross-task queue/state races.
    if (!webCommandQueue || xQueueSend(webCommandQueue, &command, 0) != pdTRUE)
      Serial.println("[WARN] Web command queue full; command dropped");
  });
  server.addHandler(&websocket);
  ElegantOTA.begin(&server, OTA_USERNAME, OTA_PASSWORD);
  server.begin();
  Serial.printf("[WiFi] AP %s, IP %s\n", AP_SSID, WiFi.softAPIP().toString().c_str());
  if (wifiConfigured) Serial.printf("[WiFi] STA credentials loaded for %s\n", wifiSsid.c_str());
}
}  // namespace

void setup() {
  Serial.begin(CONSOLE_BAUD);
  delay(200);
  Serial.println("\nAutoheater ESP32 v0.0.9");
#if defined(CONFIG_IDF_TARGET_ESP32C3)
  pinMode(BUTTON_ADC_PIN, INPUT);
  analogReadResolution(12);
  analogSetPinAttenuation(BUTTON_ADC_PIN, ADC_11db);
#endif

  Wire.begin(PIN_OLED_SDA, PIN_OLED_SCL);
  Wire.setClock(400000);
  oledReady = display.begin(SSD1306_SWITCHCAPVCC, 0x3C);
  if (oledReady) oledFont.begin(display);
  if (!oledReady) Serial.println("[OLED] Display not found at 0x3C");

#if !AUTOHEATER_DEMO_MODE
  HeaterSerial.setRxBufferSize(1024);
  HeaterSerial.begin(HEATER_BAUD, SERIAL_8N1, PIN_HEATER_RX, PIN_HEATER_TX);
#endif

  wifiStateMutex = xSemaphoreCreateMutex();
  webCommandQueue = xQueueCreate(8, sizeof(WebCommand));
  wifiCommandQueue = xQueueCreate(2, sizeof(WifiCommand));
  if (!wifiStateMutex || !webCommandQueue || !wifiCommandQueue)
    Serial.println("[ERROR] Failed to initialize command queues or Wi-Fi mutex");

  const uint32_t now = millis();
  lastUserActivityMs = now;
  lastRxMs = now;
  lastPanelActivityMs = now;
  lastSilentPollMs = now - SILENT_POLL_INTERVAL_MS;
  loadPowerProgram();
#if AUTOHEATER_DEMO_MODE
  heater.state = 0x00;
  heater.stateReceived = true;
  heater.error = 0xFF;
  heater.errorReceived = true;
  heater.nodeTemperature = 20.0f;
  heater.lastTemperatureMs = now;
  heater.lastStateMs = now;
  heater.lastErrorMs = now;
  heater.lastResponseMs = now;
  setupDemoOta();
#else
  setupWeb();
#endif
}

void loop() {
#if !AUTOHEATER_DEMO_MODE
  pumpRx();
#endif
  const uint32_t now = millis();
#if !AUTOHEATER_DEMO_MODE
  processWifiCommands();
  processWebCommands();
  wifiTask(now);
#endif
#if defined(CONFIG_IDF_TARGET_ESP32C3)
  physicalButtonsTask(now);
#endif
  oledPowerTask(now);
#if AUTOHEATER_DEMO_MODE
  demoTask(now);
#else
  expirePendingResponse(now);
  silentPollTask(now);
  injectTask();
#endif

  if (uint32_t(now - lastUiUpdateMs) >= UI_UPDATE_INTERVAL_MS) {
    lastUiUpdateMs = now;
    broadcastState();
  }
  if (!oledSleeping && uint32_t(now - lastOledUpdateMs) >= OLED_UPDATE_INTERVAL_MS) {
    lastOledUpdateMs = now;
    drawOled();
  }
  websocket.cleanupClients();
  ElegantOTA.loop();
}
