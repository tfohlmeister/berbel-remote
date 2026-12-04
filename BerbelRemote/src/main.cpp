/**
 * ============================================================================
 * Berbel BFB 6bT - Remote Control Emulator + Home Assistant Bridge
 * ============================================================================
 *
 * Emulates a Berbel kitchen hood remote control using an ESP32, with
 * WiFi/MQTT bridge to Home Assistant using MQTT Auto-Discovery.
 * Uses NimBLE stack for ~100KB heap savings over Arduino BLE (Bluedroid).
 *
 * BLE Protocol (reverse engineered):
 * - Button press:   [code, 0x00] as 2-byte notification on f004f002
 * - Button release: [0x00, 0x00] as 2-byte notification on f004f002
 * - Hood status:    status writes from hood on f004f001
 * - Sync packet:    all 0x11 (ignored, sent on connect)
 *
 * Hood Status Bytes (bitmask-based):
 *   Byte[0] & 0x10  = Fan Stufe 1
 *   Byte[1] & 0x01  = Fan Stufe 2
 *   Byte[1] & 0x10  = Fan Stufe 3
 *   Byte[2] & 0x01  = Fan Power (0x08 alongside it is a separate unknown flag)
 *   Byte[2] & 0x10  = Oberlicht (upper light)
 *   Byte[4] & 0x10  = Unterlicht (lower light)
 *   Byte[4] & 0x01  = Cover moving up (retracting)
 *   Byte[5] & 0x01  = Deckenlicht (ceiling connection light)
 *   Byte[5] & 0x90  = Nachlauf (afterrun timer active)
 *   Byte[6] & 0x01  = Cover moving down (deploying)
 *
 * Frame length varies by model and not every flag sits in the same place: the
 * BFB 6bT sends 9 bytes, the Skyline Edge Play 13 with the Deckenlicht on
 * byte[9] instead of byte[5]. The positions live in the layout tables in
 * berbel_protocol.h, which are picked by frame length.
 *
 * HA Entities (via MQTT Auto-Discovery):
 *   - Oberlicht       (light)          Toggle upper light
 *   - Unterlicht      (light)          Toggle lower light
 *   - Deckenlicht     (light)          Toggle ceiling connection light (only with HOOD_HAS_CEILING_LIGHT)
 *   - Multifunktion   (button)         Press the multifunction key (only with HOOD_HAS_MULTI_BUTTON)
 *   - Luefter         (select)         Fan speed: Aus, Stufe 1-3, Power
 *   - Ausschalten     (button)         Power off (starts Nachlauf)
 *   - Nachlauf        (switch)         Toggle afterrun timer
 *   - Position        (select)         Oben/Unten (only with HOOD_HAS_LIFT)
 *   - Hochfahren      (button)         Move up unconditionally (only with HOOD_HAS_LIFT)
 *   - Herunterfahren  (button)         Move down unconditionally (only with HOOD_HAS_LIFT)
 *   - BLE Verbindung  (binary_sensor)  BLE connection status
 *   - Cover State     (sensor)         Diagnostic: up/moving up/moving down/down (only with HOOD_HAS_LIFT)
 *   - Status Raw      (sensor)         Raw status frame as hex, for debugging
 *   - Remote Log      (switch)         Mirror firmware log to MQTT (diagnostic)
 *   - Log             (sensor)         Most recent firmware log line (diagnostic, disabled by default)
 *   - Praesenz / Bewegung / Stillstand (binary_sensor)  HLK-LD2410 presence (only with ENABLE_LD2410)
 *   - Erkennungs-/Bewegungs-/Stillstandsdistanz & Energie (sensor)  HLK-LD2410 telemetry (only with ENABLE_LD2410)
 *
 * Critical requirements:
 * 1. MAC must use Texas Instruments OUI (88:01:F9 or 30:AF:7E)
 * 2. Advertising must include Service Data with UUID f000f000-...-berbel
 * 3. GATT services in correct order (DevInfo, Battery, HID, Berbel)
 * 4. Legacy Pairing, LTK only (no IRK)
 * 5. BLE must have radio priority (esp_coex_preference_set)
 *
 * ============================================================================
 */

#include <NimBLEDevice.h>
#include <esp_mac.h>
#include <esp_coexist.h>
#include <WiFi.h>
#include <PubSubClient.h>
#include <ArduinoOTA.h>

#include "config.h"
#include "remote_profile.h"
#include "berbel_protocol.h"

// Feature flags added after the initial release. A config.h from an older
// checkout does not define them, so default them to off here rather than
// relying on the preprocessor treating the unknown name as 0.
#ifndef HOOD_HAS_CEILING_LIGHT
#define HOOD_HAS_CEILING_LIGHT false
#endif

// The lift was called "cover" here, after the Home Assistant domain rather than
// after berbel's own term, and this firmware does not even use that domain. A
// config.h written before the rename still says HOOD_HAS_COVER, so take its
// value and point at the new name once, rather than silently dropping the lift
// entities on the next update.
#ifdef HOOD_HAS_COVER
#warning "config.h: HOOD_HAS_COVER is deprecated, rename it to HOOD_HAS_LIFT"
#ifndef HOOD_HAS_LIFT
#define HOOD_HAS_LIFT HOOD_HAS_COVER
#endif
#endif

#ifndef HOOD_HAS_LIFT
#define HOOD_HAS_LIFT false
#endif

#ifndef HOOD_HAS_MULTI_BUTTON
#define HOOD_HAS_MULTI_BUTTON false
#endif

// Whether remote logging starts enabled. The retained MQTT state overrides this
// on boot, so a device that was switched on stays on across a reboot.
#ifndef REMOTE_LOG_DEFAULT
#define REMOTE_LOG_DEFAULT false
#endif

// Optional HLK-LD2410 24 GHz mmWave presence radar over Serial1. Off by default
// so builds without a sensor compile out the UART driver, parser and polling
// loop (only the retained discovery cleanup entries run on MQTT connect).
#ifndef ENABLE_LD2410
#define ENABLE_LD2410 false
#endif

#if ENABLE_LD2410
#include "ld2410_protocol.h"

#ifndef LD2410_BAUD
#define LD2410_BAUD 256000
#endif

// Default UART1 pins per MCU, avoiding strapping and USB-JTAG pins.
#ifndef LD2410_RX_PIN
#if defined(CONFIG_IDF_TARGET_ESP32C3)
#define LD2410_RX_PIN 4
#elif defined(CONFIG_IDF_TARGET_ESP32S3)
#define LD2410_RX_PIN 18
#else
#define LD2410_RX_PIN 16
#endif
#endif

#ifndef LD2410_TX_PIN
#if defined(CONFIG_IDF_TARGET_ESP32C3)
#define LD2410_TX_PIN 5
#else
#define LD2410_TX_PIN 17
#endif
#endif

#ifndef LD2410_PUBLISH_INTERVAL_MS
#define LD2410_PUBLISH_INTERVAL_MS 1000
#endif

#ifndef LD2410_DISTANCE_DEADBAND_CM
#define LD2410_DISTANCE_DEADBAND_CM 5
#endif

#ifndef LD2410_ENERGY_DEADBAND
#define LD2410_ENERGY_DEADBAND 5
#endif

#ifndef LD2410_TIMEOUT_MS
#define LD2410_TIMEOUT_MS 5000
#endif
#endif

// ============================================================================
// Berbel Custom Service UUIDs
// ============================================================================
#define BERBEL_SERVICE_UUID   "f004f000-5745-4053-8043-62657262656c"
#define BERBEL_NOTIFY_UUID    "f004f002-5745-4053-8043-62657262656c"  // Button events (notify) + hood writes here too
#define BERBEL_WRITE_UUID     "f004f001-5745-4053-8043-62657262656c"  // Status from hood

// ============================================================================
// Button Codes (named after the function in the Berbel BFB 6bT manual)
// ============================================================================
#define BTN_POWER       0x01
#define BTN_FAN_1       0x02
#define BTN_FAN_2       0x03
#define BTN_FAN_3       0x04
#define BTN_FAN_P       0x05
#define BTN_LIGHT_UP    0x06
#define BTN_SYNC        0x07
#define BTN_RECIRC      0x08
#define BTN_MOVE_UP     0x09
#define BTN_LIGHT_DOWN  0x0A
#define BTN_MULTI       0x0B  // does whatever the Berbel app assigned to it
#define BTN_TIMER       0x0C
#define BTN_MOVE_DOWN   0x0D

// Which code the Deckenlicht entity presses. A BFB 6bT hood drives that lamp
// from the multifunction key; a Skyline Edge Play has a dedicated code for it
// (0x12, the Uplight key on a BFB 7bT) and does not use 0x0B. The 7bT profile
// therefore defaults to that code, which is what its own remote sends.
// An explicit BTN_LIGHT_CEILING in config.h still wins, so a checkout that set
// it by hand before this profile existed keeps working.
#ifndef BTN_LIGHT_CEILING
#if REMOTE_HAS_UPLIGHT
#define BTN_LIGHT_CEILING BTN_UPLIGHT
#else
#define BTN_LIGHT_CEILING BTN_MULTI
#endif
#endif

// How long a button is held down. The original remote is not this precise, but
// every function reacts to a short press. The debug topic can override it, for
// hoods whose multifunction button may want a longer one.
#define BTN_HOLD_MS     100
#define BTN_HOLD_MAX_MS 5000

// ============================================================================
// MQTT Topics
// ============================================================================
#define MQTT_BASE           "berbel/hood"
#define MQTT_AVAIL          MQTT_BASE "/available"
#define MQTT_STATE          MQTT_BASE "/state"
#define MQTT_CMD_LIGHT_UP   MQTT_BASE "/light_up/set"
#define MQTT_CMD_LIGHT_DOWN MQTT_BASE "/light_down/set"
#if HOOD_HAS_CEILING_LIGHT
#define MQTT_CMD_LIGHT_CEILING MQTT_BASE "/light_ceiling/set"
#endif
#if HOOD_HAS_MULTI_BUTTON
#define MQTT_CMD_MULTI      MQTT_BASE "/multi/set"
#endif
#define MQTT_CMD_FAN_PRESET MQTT_BASE "/fan/preset/set"
#define MQTT_CMD_POWER      MQTT_BASE "/power/set"
#define MQTT_CMD_NACHLAUF   MQTT_BASE "/nachlauf/set"
#if HOOD_HAS_LIFT
#define MQTT_CMD_POSITION   MQTT_BASE "/position/set"
#define MQTT_CMD_MOVE_UP    MQTT_BASE "/move_up/set"
#define MQTT_CMD_MOVE_DOWN  MQTT_BASE "/move_down/set"
#endif
#if REMOTE_HAS_COLOUR_TEMP
#define MQTT_CMD_TEMP_LIGHT_UP   MQTT_BASE "/temp_light_up/set"
#define MQTT_CMD_TEMP_LIGHT_DOWN MQTT_BASE "/temp_light_down/set"
#define MQTT_CMD_TEMP_UPLIGHT    MQTT_BASE "/temp_uplight/set"
#endif
#if REMOTE_HAS_MOTION_LIGHTS
#define MQTT_CMD_MOTION_LIGHTS   MQTT_BASE "/motion_lights/set"
#define MQTT_CMD_MOTION_NEXT     MQTT_BASE "/motion_next/set"
#endif
#define MQTT_CMD_DEBUG      MQTT_BASE "/debug/send"
#define MQTT_LOG            MQTT_BASE "/log"
#define MQTT_LOG_STATE      MQTT_BASE "/log/state"
#define MQTT_CMD_LOG        MQTT_BASE "/log/set"
#define MQTT_RADAR_STATE    MQTT_BASE "/radar/state"
#define MQTT_RADAR_AVAIL    MQTT_BASE "/radar/available"

// ============================================================================
// Hood State
// ============================================================================
struct HoodState {
  bool lightUp = false;
  bool lightDown = false;
#if HOOD_HAS_CEILING_LIGHT
  bool lightCeiling = false;
#endif
  uint8_t fanSpeed = 0;  // 0=off, 1-4
  bool nachlauf = false;  // timer/afterrun active
#if HOOD_HAS_LIFT
  const char* position = "Oben";        // Oben, Unten, Fährt hoch, Fährt runter
  // "cover" rather than "lift" throughout the state: the name reaches users as
  // the `cover_state` MQTT field and entity id, so it cannot be changed without
  // breaking their automations.
  const char* coverState = "up";  // up, moving up, moving down, down
#endif
  bool bleConnected = false;
  uint8_t raw[berbel::STATUS_MAX_LEN] = {0};
  size_t rawLen = 9;
};

// ============================================================================
// Onboard LED. Defaults to GPIO 2 (active high) on classic ESP32 dev boards,
// and GPIO 8 (active low) on ESP32-C3 (SuperMini blue LED). Boards that put
// their LED elsewhere - the ESP32-S3-DevKitC-1 has only an addressable RGB
// LED, which this plain digitalWrite cannot drive - override LED_PIN and
// LED_ACTIVE_LOW in config.h.
// ============================================================================
#ifndef LED_PIN
#if defined(CONFIG_IDF_TARGET_ESP32C3)
#define LED_PIN 8
#else
#define LED_PIN 2
#endif
#endif
#ifndef LED_ACTIVE_LOW
#if defined(CONFIG_IDF_TARGET_ESP32C3)
#define LED_ACTIVE_LOW true
#else
#define LED_ACTIVE_LOW false
#endif
#endif
#define LED_ON  (LED_ACTIVE_LOW ? LOW : HIGH)
#define LED_OFF (LED_ACTIVE_LOW ? HIGH : LOW)
#define LED_BLINK_MS 500  // blink interval when disconnected

// ============================================================================
// Globals
// ============================================================================
// BLE
NimBLEServer* pServer = nullptr;
NimBLECharacteristic* pNotifyChar = nullptr;
volatile bool deviceConnected = false;
bool oldDeviceConnected = false;
volatile uint16_t hoodConnHandle = BLE_HS_CONN_HANDLE_NONE;

// A supervision timeout (HCI 0x08) means the hood and the ESP32 lost sight of
// each other for that long. The hood picks the value when it connects and picks
// it short, so a handful of missed connection events is enough to drop the
// link. Ask it for a longer one; it is free to refuse. In 10 ms units, 0 to not
// ask at all.
#ifndef BLE_SUPERVISION_TIMEOUT
#define BLE_SUPERVISION_TIMEOUT 600
#endif
static_assert(BLE_SUPERVISION_TIMEOUT == 0 ||
              (BLE_SUPERVISION_TIMEOUT >= 10 && BLE_SUPERVISION_TIMEOUT <= 3200),
              "BLE_SUPERVISION_TIMEOUT is in 10 ms units, the spec allows 10 to 3200");

// A central may ignore a parameter update that arrives while it is still
// setting the connection up, so the request waits until pairing and the first
// status frame are through.
#define CONN_PARAM_DELAY_MS 3000
#define CONN_PARAM_MAX_TRIES 3
volatile unsigned long connectedAt = 0;
volatile uint8_t connParamTries = 0;

// The raw advertising payload lives only in the controller - NimBLE keeps no
// copy of custom advertising data and does not re-apply it after a host reset,
// which leaves the ESP32 advertising an empty payload the hood cannot match.
// Re-assert it periodically while disconnected.
#define ADV_REASSERT_MS 30000
volatile unsigned long lastAdvReassert = 0;

// WiFi/MQTT
WiFiClient wifiClient;
PubSubClient mqtt(wifiClient);
HoodState hood;
unsigned long lastMqttReconnect = 0;
bool discoveryPublished = false;
bool wifiStarted = false;
bool otaReady = false;
bool hoodStateValid = false;  // true after first real status from hood (not sync)

#if ENABLE_LD2410
ld2410::FrameParser ld2410Parser;
ld2410::PublishTracker ld2410PublishTracker;
ld2410::Reading ld2410Reading;
bool ld2410Valid = false;
bool ld2410OnlinePublished = false;
unsigned long ld2410LastFrameAt = 0;
bool ld2410TimeoutLogged = false;
#endif

// Status update from BLE callback (processed in loop)
volatile bool newStatusReceived = false;
uint8_t pendingStatus[berbel::STATUS_MAX_LEN];
volatile size_t pendingStatusLen = 0;

// Command queue (prevents commands from overlapping when scenes send multiple at once)
struct CmdEntry {
  uint8_t code;
  char name[16];
  uint16_t holdMs;
};
#define CMD_QUEUE_SIZE 16
#define CMD_DELAY_MS 300  // minimum ms between button presses
CmdEntry cmdQueue[CMD_QUEUE_SIZE];
int cmdQueueHead = 0;
int cmdQueueTail = 0;
unsigned long lastCmdSent = 0;

// ============================================================================
// Logging
// ============================================================================
// Log through `Log` rather than `Serial`: it writes to the serial console and,
// when remote logging is on, queues the line for MQTT. The queue exists because
// most log lines are written from the NimBLE host task, while PubSubClient may
// only be touched from loop().
// Long enough for the longest line the firmware writes, the MQTT state echo,
// and still under Home Assistant's 255 character limit for a sensor state.
#define LOG_LINE_MAX 240
#define LOG_QUEUE_SIZE 24

volatile bool remoteLogEnabled = REMOTE_LOG_DEFAULT;
bool logStateRestored = false;
unsigned long mqttConnectedAt = 0;

static char logLines[LOG_QUEUE_SIZE][LOG_LINE_MAX];
static volatile uint8_t logHead = 0;    // next slot to fill
static volatile uint8_t logTail = 0;    // next slot to publish
static volatile uint16_t logDropped = 0;
static portMUX_TYPE logMux = portMUX_INITIALIZER_UNLOCKED;

class LogStream : public Print {
public:
  size_t write(uint8_t c) override { return write(&c, 1); }

  size_t write(const uint8_t* data, size_t len) override {
    Serial.write(data, len);
    if (!remoteLogEnabled) return len;

    // A log line is often several write() calls and the lock is released
    // between them, so close the pending line whenever the writer changes.
    // Without this, a status dump from the BLE task and a heap line from
    // loop() interleave into one unreadable line.
    TaskHandle_t writer = xTaskGetCurrentTaskHandle();

    portENTER_CRITICAL(&logMux);
    if (m_partialLen > 0 && writer != m_owner) queueLine();
    m_owner = writer;

    for (size_t i = 0; i < len; i++) {
      char c = (char)data[i];
      // \r ends a line too: output that only ever returns the cursor would
      // otherwise fill the buffer until the rest is silently dropped.
      if (c == '\n' || c == '\r') {
        queueLine();
      } else if (m_partialLen < LOG_LINE_MAX - 1) {
        m_partial[m_partialLen++] = c;
      }
    }
    portEXIT_CRITICAL(&logMux);
    return len;
  }

  // Caller holds logMux. Drops a half-written line so switching remote logging
  // back on does not start with the tail of an old one.
  void discardPartial() { m_partialLen = 0; }

private:
  char m_partial[LOG_LINE_MAX];
  size_t m_partialLen = 0;
  TaskHandle_t m_owner = nullptr;

  // Caller holds logMux.
  void queueLine() {
    if (m_partialLen == 0) return;
    m_partial[m_partialLen] = '\0';
    uint8_t next = (logHead + 1) % LOG_QUEUE_SIZE;
    if (next == logTail) {
      logDropped++;
    } else {
      memcpy(logLines[logHead], m_partial, m_partialLen + 1);
      logHead = next;
    }
    m_partialLen = 0;
  }
};

LogStream Log;

// Must not log through Log itself, that would feed the queue it is draining.
void publishPendingLogs() {
  if (!mqtt.connected()) return;

  for (int i = 0; i < LOG_QUEUE_SIZE && logTail != logHead; i++) {
    char line[LOG_LINE_MAX];
    portENTER_CRITICAL(&logMux);
    memcpy(line, logLines[logTail], LOG_LINE_MAX);
    logTail = (logTail + 1) % LOG_QUEUE_SIZE;
    portEXIT_CRITICAL(&logMux);
    mqtt.publish(MQTT_LOG, line);
  }

  if (logDropped > 0) {
    char note[64];
    portENTER_CRITICAL(&logMux);
    uint16_t n = logDropped;
    logDropped = 0;
    portEXIT_CRITICAL(&logMux);
    snprintf(note, sizeof(note), "[LOG] %u lines dropped, queue was full", n);
    mqtt.publish(MQTT_LOG, note);
  }
}

// The state topic is retained and we publish to it ourselves, so stop listening
// once the setting is settled, otherwise our own publish comes back as a command.
void stopLogStateRestore() {
  if (logStateRestored) return;
  logStateRestored = true;
  mqtt.unsubscribe(MQTT_LOG_STATE);
}

void setRemoteLog(bool on) {
  if (!on) {
    // Switching off usually follows something interesting, so send what is
    // still queued before going quiet.
    remoteLogEnabled = false;
    publishPendingLogs();
    portENTER_CRITICAL(&logMux);
    Log.discardPartial();
    portEXIT_CRITICAL(&logMux);
  } else {
    remoteLogEnabled = true;
  }
  if (mqtt.connected()) mqtt.publish(MQTT_LOG_STATE, on ? "ON" : "OFF", true);
}

// ============================================================================
// Raw Advertising Data (must match real remote exactly!)
// ============================================================================
static uint8_t raw_adv_data[] = {
  0x02, 0x01, 0x05,                                      // Flags
  0x12, 0x21,                                             // Service Data 128-bit UUID
  0x6c, 0x65, 0x62, 0x72, 0x65, 0x62, 0x43, 0x80,
  0x53, 0x40, 0x45, 0x57, 0x00, 0xf0, 0x00, 0xf0,
  0x01                                                    // ACTIVE
};

// ============================================================================
// Forward Declarations
// ============================================================================
void sendButton(uint8_t code, const char* name, uint16_t holdMs = BTN_HOLD_MS);
void processHoodStatus();
void queueButton(uint8_t code, const char* name, uint16_t holdMs = BTN_HOLD_MS);
void processCmdQueue();
void publishState();
void publishDiscovery();
void startAdvertising();
#if ENABLE_LD2410
void publishRadarAvailability(bool online);
void publishRadarState();
void pollLd2410(bool allowPublish = true);
#endif

// ============================================================================
// Start BLE Advertising with raw data
// ============================================================================
void startAdvertising() {
  NimBLEAdvertising* pAdvertising = NimBLEDevice::getAdvertising();
  pAdvertising->stop();

  NimBLEAdvertisementData advData;
  advData.addData(std::string(reinterpret_cast<const char*>(raw_adv_data), sizeof(raw_adv_data)));
  pAdvertising->setAdvertisementData(advData);

  // No scan response data
  NimBLEAdvertisementData scanData;
  pAdvertising->setScanResponseData(scanData);

  pAdvertising->setMinInterval(0x20);
  pAdvertising->setMaxInterval(0x40);

  if (pAdvertising->start()) {
    Log.println("[BLE] Advertising started");
  } else {
    Log.println("[BLE] Advertising start failed, retrying via watchdog");
  }
  lastAdvReassert = millis();
}

// ============================================================================
// GAP Event Logging
// ============================================================================
// The server callbacks carry no reason code, so the raw GAP events are needed
// to tell a lost radio link (supervision timeout) from the hood hanging up on
// purpose, and to see whether a reconnect fails on encryption - a missing key
// means the bond is gone and the hood will not come back until it is paired
// again.
static const char* hciReasonName(int code) {
  switch (code) {
    case BLE_ERR_AUTH_FAIL:          return "authentication failure";
    case BLE_ERR_PINKEY_MISSING:     return "key missing, bond lost";
    case BLE_ERR_CONN_SPVN_TMO:      return "supervision timeout, link lost";
    case BLE_ERR_REM_USER_CONN_TERM: return "closed by the hood";
    case BLE_ERR_CONN_TERM_LOCAL:    return "closed locally";
    case BLE_ERR_CONN_ESTABLISHMENT: return "connection establishment failed";
    default:                         return "see BLE_ERR_* in NimBLE ble.h";
  }
}

// NimBLE folds the error class into the numeric range of the status value.
static void logGapStatus(const char* what, int status) {
  if (status >= BLE_HS_ERR_HCI_BASE && status < BLE_HS_ERR_L2C_BASE) {
    int code = status - BLE_HS_ERR_HCI_BASE;
    Log.printf("[BLE] %s: HCI 0x%02X - %s\n", what, code, hciReasonName(code));
  } else if (status >= BLE_HS_ERR_SM_US_BASE && status < BLE_HS_ERR_SM_PEER_BASE) {
    Log.printf("[BLE] %s: local pairing error 0x%02X\n",
                  what, status - BLE_HS_ERR_SM_US_BASE);
  } else if (status >= BLE_HS_ERR_SM_PEER_BASE && status < BLE_HS_ERR_HW_BASE) {
    Log.printf("[BLE] %s: pairing rejected by the hood, error 0x%02X\n",
                  what, status - BLE_HS_ERR_SM_PEER_BASE);
  } else {
    Log.printf("[BLE] %s: host status %d\n", what, status);
  }
}

static int gapEventLogger(ble_gap_event* event, void* arg) {
  switch (event->type) {
    case BLE_GAP_EVENT_DISCONNECT:
      logGapStatus("Disconnect", event->disconnect.reason);
      break;
    case BLE_GAP_EVENT_ENC_CHANGE:
      if (event->enc_change.status != 0) {
        logGapStatus("Encryption failed", event->enc_change.status);
      }
      break;
    case BLE_GAP_EVENT_CONN_UPDATE: {
      ble_gap_conn_desc desc;
      if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0) {
        Log.printf("[BLE] Conn params now: interval %u ms, latency %u, supervision timeout %u ms\n",
                      (unsigned)desc.conn_itvl * 5 / 4, (unsigned)desc.conn_latency,
                      (unsigned)desc.supervision_timeout * 10);
      }
      if (event->conn_update.status != 0) {
        logGapStatus("Conn update rejected", event->conn_update.status);
      }
      break;
    }
    default:
      break;
  }
  return 0;
}

// ============================================================================
// Connection Parameters
// ============================================================================
// Only the supervision timeout is raised; interval and latency stay as the hood
// set them, so its own timing is untouched.
#if BLE_SUPERVISION_TIMEOUT
// Returns false only when the request could not be handed to the stack, which
// is worth another try; the hood's own answer arrives as a GAP event.
static bool requestLongerSupervisionTimeout() {
  ble_gap_conn_desc desc;
  if (ble_gap_conn_find(hoodConnHandle, &desc) != 0) return true;
  if (desc.supervision_timeout >= BLE_SUPERVISION_TIMEOUT) return true;

  ble_gap_upd_params params = {};
  params.itvl_min = desc.conn_itvl;
  params.itvl_max = desc.conn_itvl;
  params.latency = desc.conn_latency;
  params.supervision_timeout = BLE_SUPERVISION_TIMEOUT;
  params.min_ce_len = BLE_GAP_INITIAL_CONN_MIN_CE_LEN;
  params.max_ce_len = BLE_GAP_INITIAL_CONN_MAX_CE_LEN;

  int rc = ble_gap_update_params(hoodConnHandle, &params);
  if (rc == 0) {
    Log.printf("[BLE] Asking for a supervision timeout of %u ms\n",
                  (unsigned)BLE_SUPERVISION_TIMEOUT * 10);
    return true;
  }
  Log.printf("[BLE] Supervision timeout request failed, rc=%d\n", rc);
  return false;
}
#endif

// ============================================================================
// BLE Callbacks
// ============================================================================
class ServerCallbacks : public NimBLEServerCallbacks {
  void onConnect(NimBLEServer* pServer) override {
    deviceConnected = true;
    Log.println("[BLE] Hood connected!");
  }

  void onConnect(NimBLEServer* pServer, ble_gap_conn_desc* desc) override {
    connectedAt = millis();
    connParamTries = 0;
    hoodConnHandle = desc->conn_handle;  // last: gates the request in loop()
    Log.printf("[BLE] Peer %s, encrypted=%d bonded=%d\n",
                  NimBLEAddress(desc->peer_ota_addr).toString().c_str(),
                  desc->sec_state.encrypted, desc->sec_state.bonded);
    Log.printf("[BLE] Conn params: interval %u ms, latency %u, supervision timeout %u ms\n",
                  (unsigned)desc->conn_itvl * 5 / 4, (unsigned)desc->conn_latency,
                  (unsigned)desc->supervision_timeout * 10);
  }

  void onAuthenticationComplete(ble_gap_conn_desc* desc) override {
    Log.printf("[BLE] Authentication complete: encrypted=%d bonded=%d\n",
                  desc->sec_state.encrypted, desc->sec_state.bonded);
  }

  void onDisconnect(NimBLEServer* pServer) override {
    deviceConnected = false;
    hoodConnHandle = BLE_HS_CONN_HANDLE_NONE;
    Log.println("[BLE] Hood disconnected");
    // Leave the restart to the watchdog in loop(): startAdvertising() belongs
    // to that task and must not run in the NimBLE host task at the same time.
    // Due about 100 ms from now, later if the loop is stuck in a blocking
    // reconnect. NimBLE restarts advertising by itself with the payload it
    // cached, so only the re-assert after a host reset waits on this.
    lastAdvReassert = millis() - ADV_REASSERT_MS + 100;
  }
};

class WriteCallbacks : public NimBLECharacteristicCallbacks {
  void onWrite(NimBLECharacteristic* pChar) override {
    std::string value = pChar->getValue();
    Log.printf("[HOOD] Status (%d bytes): ", value.length());
    for (size_t i = 0; i < value.length(); i++) {
      Log.printf("%02X ", (uint8_t)value[i]);
    }
    Log.println();

    // Models differ in frame length and in where they put some of the flags, so
    // the length is kept and the decoder picks its layout from it. A frame longer
    // than any layout covers is taken as the nine bytes every hood agrees on,
    // rather than guessed at with the layout of a different model.
    if (value.length() >= 9) {
      size_t len = value.length() <= berbel::STATUS_MAX_LEN ? value.length() : 9;
      memcpy(pendingStatus, (const uint8_t*)value.data(), len);
      pendingStatusLen = len;
      newStatusReceived = true;
    }
  }
};

// ============================================================================
// Send Button Press/Release via BLE
// ============================================================================
void sendButton(uint8_t code, const char* name, uint16_t holdMs) {
  if (!deviceConnected || !pNotifyChar) {
    Log.printf("[BTN] Cannot send %s - not connected\n", name);
    return;
  }

  Log.printf("[BTN] Sending: %s (0x%02X), holding %u ms\n", name, code, holdMs);

  uint8_t press[] = {code, 0x00};
  pNotifyChar->setValue(press, 2);
  pNotifyChar->notify();

  // Blocks the loop for the hold time, so MQTT and OTA stall meanwhile. Fine at
  // the default; the cap keeps a debug press from stalling them long enough to
  // drop the broker connection. Status frames are drained as they arrive, so a
  // long press does not swallow the transitions it was sent to observe.
  unsigned long holdUntil = millis() + holdMs;
  while ((long)(millis() - holdUntil) < 0) {
    delay(10);
    processHoodStatus();
#if ENABLE_LD2410
    // Drain UART1 only; never publish to MQTT mid-press, otherwise a stalled
    // TCP socket could turn a 100 ms short press into a long press on the hood.
    pollLd2410(false);
#endif
    publishPendingLogs();  // otherwise the whole hold shows up at its end
  }

  uint8_t release[] = {0x00, 0x00};
  pNotifyChar->setValue(release, 2);
  pNotifyChar->notify();
}

// ============================================================================
// Command Queue (space out BLE commands for reliability)
// ============================================================================
void queueButton(uint8_t code, const char* name, uint16_t holdMs) {
  int next = (cmdQueueHead + 1) % CMD_QUEUE_SIZE;
  if (next == cmdQueueTail) {
    Log.printf("[CMD] Queue full, dropping: %s\n", name);
    return;
  }
  cmdQueue[cmdQueueHead].code = code;
  strncpy(cmdQueue[cmdQueueHead].name, name, sizeof(cmdQueue[cmdQueueHead].name) - 1);
  cmdQueue[cmdQueueHead].name[sizeof(cmdQueue[cmdQueueHead].name) - 1] = '\0';
  cmdQueue[cmdQueueHead].holdMs = holdMs;
  cmdQueueHead = next;
  int pending = (cmdQueueHead - cmdQueueTail + CMD_QUEUE_SIZE) % CMD_QUEUE_SIZE;
  Log.printf("[CMD] Queued: %s (0x%02X), pending: %d\n", name, code, pending);
}

void processCmdQueue() {
  if (cmdQueueHead == cmdQueueTail) return;  // empty
  if (!deviceConnected || !pNotifyChar) return;

  unsigned long now = millis();
  if (now - lastCmdSent < CMD_DELAY_MS) return;  // wait between commands

  CmdEntry& cmd = cmdQueue[cmdQueueTail];
  sendButton(cmd.code, cmd.name, cmd.holdMs);
  cmdQueueTail = (cmdQueueTail + 1) % CMD_QUEUE_SIZE;
  lastCmdSent = millis();  // after sendButton, which includes the hold time
}

// ============================================================================
// Hood Status Processing
// ============================================================================
// `pendingStatus` is a single slot the NimBLE task overwrites, so a frame is
// lost unless this runs between two of them. Called from loop() and from
// sendButton() while a button is held down.
void processHoodStatus() {
  if (!newStatusReceived) return;
  newStatusReceived = false;

  // Skip the sync packet (all 0x11) entirely
  if (berbel::isSyncPacket(pendingStatus)) {
    Log.println("[HOOD] Sync packet ignored");
    return;
  }

  hoodStateValid = true;
  hood.rawLen = pendingStatusLen;
  memcpy(hood.raw, pendingStatus, hood.rawLen);

  berbel::DecodedStatus status = berbel::decodeHoodStatus(hood.raw, hood.rawLen);
  hood.lightUp   = status.lightUp;
  hood.lightDown = status.lightDown;
#if HOOD_HAS_CEILING_LIGHT
  hood.lightCeiling = status.lightCeiling;
#endif
  hood.fanSpeed  = status.fanSpeed;
  hood.nachlauf  = status.nachlauf;

#if HOOD_HAS_LIFT
  berbel::CoverResult cover = berbel::nextCoverState(
    hood.coverState, hood.position, status.movingUp, status.movingDown);
  hood.coverState = cover.state;
  hood.position = cover.position;
#endif

  publishState();
}

// ============================================================================
// MQTT State Publishing
// ============================================================================
void publishState() {
  if (!mqtt.connected()) return;

  // Before first real status from hood, only publish BLE connection state.
  // This avoids overwriting the retained MQTT state with zeroed-out values
  // after a reboot. HA keeps showing the last known hood state.
  if (!hoodStateValid) {
    char json[64];
    snprintf(json, sizeof(json), "{\"ble\":\"%s\"}",
      hood.bleConnected ? "ON" : "OFF");
    mqtt.publish(MQTT_STATE, json, true);
    return;
  }

  char rawHex[berbel::STATUS_MAX_LEN * 3];
  berbel::formatStatusRaw(hood.raw, hood.rawLen, rawHex, sizeof(rawHex));

  char json[384];
  snprintf(json, sizeof(json),
    "{"
    "\"light_up\":\"%s\","
    "\"light_down\":\"%s\","
#if HOOD_HAS_CEILING_LIGHT
    "\"light_ceiling\":\"%s\","
#endif
    "\"fan_preset\":\"%s\","
    "\"nachlauf\":\"%s\","
#if HOOD_HAS_LIFT
    "\"position\":\"%s\","
    "\"cover_state\":\"%s\","
#endif
    "\"ble\":\"%s\","
    "\"status_raw\":\"%s\""
    "}",
    hood.lightUp ? "ON" : "OFF",
    hood.lightDown ? "ON" : "OFF",
#if HOOD_HAS_CEILING_LIGHT
    hood.lightCeiling ? "ON" : "OFF",
#endif
    berbel::fanPresetName(hood.fanSpeed),
    hood.nachlauf ? "ON" : "OFF",
#if HOOD_HAS_LIFT
    hood.position,
    hood.coverState,
#endif
    hood.bleConnected ? "ON" : "OFF",
    rawHex);

  mqtt.publish(MQTT_STATE, json, true);
}

#if ENABLE_LD2410
void publishRadarAvailability(bool online) {
  if (!mqtt.connected()) return;
  if (mqtt.publish(MQTT_RADAR_AVAIL, online ? "online" : "offline", true)) {
    ld2410OnlinePublished = online;
  }
}

void publishRadarState() {
  if (!mqtt.connected() || !ld2410Valid) return;

  if (!ld2410OnlinePublished) {
    publishRadarAvailability(true);
  }

  char json[224];
  snprintf(json, sizeof(json),
    "{"
    "\"presence\":\"%s\","
    "\"moving\":\"%s\","
    "\"stationary\":\"%s\","
    "\"moving_distance\":%u,"
    "\"moving_energy\":%u,"
    "\"still_distance\":%u,"
    "\"still_energy\":%u,"
    "\"detection_distance\":%u"
    "}",
    ld2410Reading.presence() ? "ON" : "OFF",
    ld2410Reading.moving() ? "ON" : "OFF",
    ld2410Reading.stationary() ? "ON" : "OFF",
    (unsigned)ld2410Reading.movingDistanceCm,
    (unsigned)ld2410Reading.movingEnergy,
    (unsigned)ld2410Reading.stillDistanceCm,
    (unsigned)ld2410Reading.stillEnergy,
    (unsigned)ld2410Reading.detectionDistanceCm);

  if (mqtt.publish(MQTT_RADAR_STATE, json, true)) {
    ld2410PublishTracker.markPublished(ld2410Reading, millis());
  }
}

void pollLd2410(bool allowPublish) {
  static const ld2410::PublishConfig publishCfg(
    LD2410_PUBLISH_INTERVAL_MS,
    LD2410_DISTANCE_DEADBAND_CM,
    LD2410_ENERGY_DEADBAND
  );

  // Cap bytes per loop iteration so a noisy or floating RX line cannot starve
  // BLE, MQTT or OTA. Keep the latest decoded frame in a burst so reconnect
  // stalls do not replay stale intermediate states onto MQTT.
  ld2410::Reading decoded;
  bool gotFrame = false;
  int budget = 256;
  while (budget-- > 0 && Serial1.available() > 0) {
    uint8_t b = (uint8_t)Serial1.read();
    if (ld2410Parser.feed(b, &decoded)) {
      gotFrame = true;
    }
  }

  unsigned long now = millis();
  if (gotFrame) {
    bool stateChanged = !ld2410Valid || decoded.targetState != ld2410Reading.targetState;
    ld2410Reading = decoded;
    ld2410Valid = true;
    ld2410LastFrameAt = now;
    if (ld2410TimeoutLogged) {
      ld2410TimeoutLogged = false;
      Log.println("[LD2410] Receiving frames again");
    }
    if (stateChanged) {
      Log.printf("[LD2410] presence=%s moving=%s (%ucm/%u%%) still=%s (%ucm/%u%%) detect=%ucm\n",
                 ld2410Reading.presence() ? "ON" : "OFF",
                 ld2410Reading.moving() ? "ON" : "OFF",
                 (unsigned)ld2410Reading.movingDistanceCm,
                 (unsigned)ld2410Reading.movingEnergy,
                 ld2410Reading.stationary() ? "ON" : "OFF",
                 (unsigned)ld2410Reading.stillDistanceCm,
                 (unsigned)ld2410Reading.stillEnergy,
                 (unsigned)ld2410Reading.detectionDistanceCm);
    }
  } else if (now - ld2410LastFrameAt >= LD2410_TIMEOUT_MS) {
    if (ld2410Valid) {
      ld2410Valid = false;
      ld2410PublishTracker.reset();
    }
    if (allowPublish && ld2410OnlinePublished) {
      publishRadarAvailability(false);
    }
    if (!ld2410TimeoutLogged) {
      ld2410TimeoutLogged = true;
      Log.printf("[LD2410] No valid frames for %u ms (check wiring RX=GPIO%d TX=GPIO%d and %lu baud)\n",
                 (unsigned)LD2410_TIMEOUT_MS, LD2410_RX_PIN, LD2410_TX_PIN,
                 (unsigned long)LD2410_BAUD);
    }
  }

  if (allowPublish && ld2410Valid &&
      ld2410PublishTracker.shouldPublish(ld2410Reading, now, publishCfg)) {
    publishRadarState();
  }
}
#endif

// ============================================================================
// HA MQTT Discovery
// ============================================================================
static const char DISCOVERY_DEVICE[] =
  ",\"avty_t\":\"" MQTT_AVAIL "\""
  ",\"dev\":{\"ids\":[\"berbel_hood\"]"
  ",\"name\":\"Berbel Hood\""
  ",\"mf\":\"Berbel\",\"mdl\":\"" REMOTE_NAME "\"}}";

#if ENABLE_LD2410
// Radar entities depend on both the ESP32 LWT and the sensor's own UART stream,
// so a disconnected or stalled LD2410 turns unavailable instead of freezing on
// its last retained presence value.
static const char DISCOVERY_DEVICE_RADAR[] =
  ",\"avty\":[{\"t\":\"" MQTT_AVAIL "\"},{\"t\":\"" MQTT_RADAR_AVAIL "\"}]"
  ",\"avty_mode\":\"all\""
  ",\"dev\":{\"ids\":[\"berbel_hood\"]"
  ",\"name\":\"Berbel Hood\""
  ",\"mf\":\"Berbel\",\"mdl\":\"" REMOTE_NAME "\"}}";
#endif

void publishDiscoveryMsg(const char* topic, const char* fields,
                         const char* suffix = DISCOVERY_DEVICE) {
  char buf[768];
  snprintf(buf, sizeof(buf), "{%s%s", fields, suffix);
  mqtt.publish(topic, buf, true);
  delay(50);
}

void cleanupOldDiscovery() {
  // Remove entity configs that should not exist (empty payload = delete).
  // Discovery messages are retained, so an entity a previous build registered
  // outlives the build: turning a feature off again is not enough to make it
  // disappear, someone has to say so. Every optional entity is listed here
  // under the negated flag that creates it.
  const char* oldTopics[] = {
    // Entities from earlier versions of this firmware
    "homeassistant/fan/berbel_hood/fan/config",
    "homeassistant/binary_sensor/berbel_hood/nachlauf/config",
    "homeassistant/cover/berbel_hood/cover/config",
#if !HOOD_HAS_CEILING_LIGHT
    "homeassistant/light/berbel_hood/light_ceiling/config",
#endif
#if !HOOD_HAS_MULTI_BUTTON
    "homeassistant/button/berbel_hood/multi/config",
#endif
#if !REMOTE_HAS_COLOUR_TEMP
    "homeassistant/button/berbel_hood/temp_light_up/config",
    "homeassistant/button/berbel_hood/temp_light_down/config",
    "homeassistant/button/berbel_hood/temp_uplight/config",
#endif
#if !REMOTE_HAS_MOTION_LIGHTS
    "homeassistant/button/berbel_hood/motion_lights/config",
    "homeassistant/button/berbel_hood/motion_next/config",
#endif
#if !HOOD_HAS_LIFT
    "homeassistant/select/berbel_hood/position/config",
    "homeassistant/button/berbel_hood/move_up/config",
    "homeassistant/button/berbel_hood/move_down/config",
    "homeassistant/sensor/berbel_hood/cover_state/config",
#endif
#if !ENABLE_LD2410
    "homeassistant/binary_sensor/berbel_hood/radar_presence/config",
    "homeassistant/binary_sensor/berbel_hood/radar_moving/config",
    "homeassistant/binary_sensor/berbel_hood/radar_stationary/config",
    "homeassistant/sensor/berbel_hood/radar_detection_distance/config",
    "homeassistant/sensor/berbel_hood/radar_moving_distance/config",
    "homeassistant/sensor/berbel_hood/radar_still_distance/config",
    "homeassistant/sensor/berbel_hood/radar_moving_energy/config",
    "homeassistant/sensor/berbel_hood/radar_still_energy/config",
    MQTT_RADAR_STATE,
    MQTT_RADAR_AVAIL,
#endif
    nullptr
  };
  for (int i = 0; oldTopics[i] != nullptr; i++) {
    mqtt.publish(oldTopics[i], "", true);
    delay(50);
  }
}

void publishDiscovery() {
  Log.println("[MQTT] Publishing HA discovery...");
  cleanupOldDiscovery();

  // Light Up (Oberlicht)
  publishDiscoveryMsg(
    "homeassistant/light/berbel_hood/light_up/config",
    "\"name\":\"Oberlicht\","
    "\"uniq_id\":\"berbel_light_up\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"cmd_t\":\"" MQTT_CMD_LIGHT_UP "\","
    "\"stat_val_tpl\":\"{{ value_json.light_up }}\","
    "\"ic\":\"mdi:ceiling-light\""
  );

  // Light Down (Unterlicht)
  publishDiscoveryMsg(
    "homeassistant/light/berbel_hood/light_down/config",
    "\"name\":\"Unterlicht\","
    "\"uniq_id\":\"berbel_light_down\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"cmd_t\":\"" MQTT_CMD_LIGHT_DOWN "\","
    "\"stat_val_tpl\":\"{{ value_json.light_down }}\","
    "\"ic\":\"mdi:desk-lamp\""
  );

#if HOOD_HAS_CEILING_LIGHT
  // Deckenlicht (ceiling connection with effect lighting)
  publishDiscoveryMsg(
    "homeassistant/light/berbel_hood/light_ceiling/config",
    "\"name\":\"Deckenlicht\","
    "\"uniq_id\":\"berbel_light_ceiling\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"cmd_t\":\"" MQTT_CMD_LIGHT_CEILING "\","
    "\"stat_val_tpl\":\"{{ value_json.light_ceiling }}\","
    "\"ic\":\"mdi:led-strip-variant\""
  );
#endif

  // Fan (Luefter) - select entity for 5 speed levels
  publishDiscoveryMsg(
    "homeassistant/select/berbel_hood/fan/config",
    "\"name\":\"L\\u00fcfter\","
    "\"uniq_id\":\"berbel_fan\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"val_tpl\":\"{{ value_json.fan_preset }}\","
    "\"cmd_t\":\"" MQTT_CMD_FAN_PRESET "\","
    "\"ops\":[\"Aus\",\"Stufe 1\",\"Stufe 2\",\"Stufe 3\",\"Power\"],"
    "\"ic\":\"mdi:fan\""
  );

#if HOOD_HAS_LIFT
  // Position (select: Oben/Unten)
  publishDiscoveryMsg(
    "homeassistant/select/berbel_hood/position/config",
    "\"name\":\"Position\","
    "\"uniq_id\":\"berbel_position\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"val_tpl\":\"{{ value_json.position }}\","
    "\"cmd_t\":\"" MQTT_CMD_POSITION "\","
    "\"ops\":[\"Oben\",\"Unten\"],"
    "\"ic\":\"mdi:arrow-up-down\""
  );
#endif

  // BLE Connection Status (diagnostic)
  publishDiscoveryMsg(
    "homeassistant/binary_sensor/berbel_hood/ble/config",
    "\"name\":\"BLE Verbindung\","
    "\"uniq_id\":\"berbel_ble\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"val_tpl\":\"{{ value_json.ble }}\","
    "\"dev_cla\":\"connectivity\","
    "\"ent_cat\":\"diagnostic\""
  );

  // Last log line (diagnostic). Disabled by default: it only carries anything
  // while remote logging is on, and every line would otherwise land in the
  // recorder. force_update so repeated identical lines still show up in the
  // history instead of being collapsed into one.
  publishDiscoveryMsg(
    "homeassistant/sensor/berbel_hood/log/config",
    "\"name\":\"Log\","
    "\"uniq_id\":\"berbel_log\","
    "\"stat_t\":\"" MQTT_LOG "\","
    "\"frc_upd\":true,"
    "\"en\":false,"
    "\"ent_cat\":\"diagnostic\","
    "\"ic\":\"mdi:text-box-outline\""
  );

  // Remote logging (diagnostic)
  publishDiscoveryMsg(
    "homeassistant/switch/berbel_hood/remote_log/config",
    "\"name\":\"Remote Log\","
    "\"uniq_id\":\"berbel_remote_log\","
    "\"stat_t\":\"" MQTT_LOG_STATE "\","
    "\"cmd_t\":\"" MQTT_CMD_LOG "\","
    "\"ent_cat\":\"diagnostic\","
    "\"ic\":\"mdi:text-box-search-outline\""
  );

  // Power button (Ausschalten / Nachlauf starten)
  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/power/config",
    "\"name\":\"Ausschalten\","
    "\"uniq_id\":\"berbel_power\","
    "\"cmd_t\":\"" MQTT_CMD_POWER "\","
    "\"ic\":\"mdi:power\""
  );

  // Nachlauf (timer/afterrun toggle)
  publishDiscoveryMsg(
    "homeassistant/switch/berbel_hood/nachlauf/config",
    "\"name\":\"Nachlauf\","
    "\"uniq_id\":\"berbel_nachlauf\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"val_tpl\":\"{{ value_json.nachlauf }}\","
    "\"cmd_t\":\"" MQTT_CMD_NACHLAUF "\","
    "\"ic\":\"mdi:timer-sand\""
  );

#if HOOD_HAS_MULTI_BUTTON
  // Multifunction key. What it does is configured in the Berbel app, so this is
  // a plain button press with no state attached.
  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/multi/config",
    "\"name\":\"Multifunktion\","
    "\"uniq_id\":\"berbel_multi\","
    "\"cmd_t\":\"" MQTT_CMD_MULTI "\","
    "\"ic\":\"mdi:gesture-tap-button\""
  );
#endif

#if REMOTE_HAS_COLOUR_TEMP
  // Colour temperature, one key per lamp. Button entities rather than lights or
  // selects: a press starts a colour sweep that a second press stops wherever it
  // happens to be, and the status frame carries no field for the result, so
  // there is no state to track and claiming one would be a lie.
  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/temp_light_up/config",
    "\"name\":\"Farbtemperatur Oberlicht\","
    "\"uniq_id\":\"berbel_temp_light_up\","
    "\"cmd_t\":\"" MQTT_CMD_TEMP_LIGHT_UP "\","
    "\"ic\":\"mdi:thermometer\""
  );

  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/temp_light_down/config",
    "\"name\":\"Farbtemperatur Unterlicht\","
    "\"uniq_id\":\"berbel_temp_light_down\","
    "\"cmd_t\":\"" MQTT_CMD_TEMP_LIGHT_DOWN "\","
    "\"ic\":\"mdi:thermometer\""
  );

  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/temp_uplight/config",
    "\"name\":\"Farbtemperatur Deckenlicht\","
    "\"uniq_id\":\"berbel_temp_uplight\","
    "\"cmd_t\":\"" MQTT_CMD_TEMP_UPLIGHT "\","
    "\"ic\":\"mdi:thermometer\""
  );
#endif

#if REMOTE_HAS_MOTION_LIGHTS
  // Motion-Lights. The first key toggles them, the second steps to the next one.
  // Buttons for the same reason as above: the hood reports neither.
  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/motion_lights/config",
    "\"name\":\"Motion-Lights\","
    "\"uniq_id\":\"berbel_motion_lights\","
    "\"cmd_t\":\"" MQTT_CMD_MOTION_LIGHTS "\","
    "\"ic\":\"mdi:motion-sensor\""
  );

  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/motion_next/config",
    "\"name\":\"Motion-Lights weiterschalten\","
    "\"uniq_id\":\"berbel_motion_next\","
    "\"cmd_t\":\"" MQTT_CMD_MOTION_NEXT "\","
    "\"ic\":\"mdi:skip-next-outline\""
  );
#endif

#if HOOD_HAS_LIFT
  // Move Up button (unconditional)
  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/move_up/config",
    "\"name\":\"Hochfahren\","
    "\"uniq_id\":\"berbel_move_up\","
    "\"cmd_t\":\"" MQTT_CMD_MOVE_UP "\","
    "\"ic\":\"mdi:arrow-up\""
  );

  // Move Down button (unconditional)
  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/move_down/config",
    "\"name\":\"Herunterfahren\","
    "\"uniq_id\":\"berbel_move_down\","
    "\"cmd_t\":\"" MQTT_CMD_MOVE_DOWN "\","
    "\"ic\":\"mdi:arrow-down\""
  );

  // Cover State (diagnostic)
  publishDiscoveryMsg(
    "homeassistant/sensor/berbel_hood/cover_state/config",
    "\"name\":\"Cover State\","
    "\"uniq_id\":\"berbel_cover_state\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"val_tpl\":\"{{ value_json.cover_state }}\","
    "\"ent_cat\":\"diagnostic\","
    "\"ic\":\"mdi:arrow-up-down\""
  );
#endif

  // Raw Status (diagnostic, for reverse engineering)
  publishDiscoveryMsg(
    "homeassistant/sensor/berbel_hood/status_raw/config",
    "\"name\":\"Status Raw\","
    "\"uniq_id\":\"berbel_status_raw\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"val_tpl\":\"{{ value_json.status_raw }}\","
    "\"ent_cat\":\"diagnostic\","
    "\"ic\":\"mdi:bug\""
  );

#if ENABLE_LD2410
  // HLK-LD2410 presence radar
  publishDiscoveryMsg(
    "homeassistant/binary_sensor/berbel_hood/radar_presence/config",
    "\"name\":\"Pr\\u00e4senz\","
    "\"uniq_id\":\"berbel_radar_presence\","
    "\"stat_t\":\"" MQTT_RADAR_STATE "\","
    "\"val_tpl\":\"{{ value_json.presence }}\","
    "\"dev_cla\":\"occupancy\"",
    DISCOVERY_DEVICE_RADAR
  );

  publishDiscoveryMsg(
    "homeassistant/binary_sensor/berbel_hood/radar_moving/config",
    "\"name\":\"Bewegung\","
    "\"uniq_id\":\"berbel_radar_moving\","
    "\"stat_t\":\"" MQTT_RADAR_STATE "\","
    "\"val_tpl\":\"{{ value_json.moving }}\","
    "\"dev_cla\":\"motion\"",
    DISCOVERY_DEVICE_RADAR
  );

  publishDiscoveryMsg(
    "homeassistant/binary_sensor/berbel_hood/radar_stationary/config",
    "\"name\":\"Stillstand\","
    "\"uniq_id\":\"berbel_radar_stationary\","
    "\"stat_t\":\"" MQTT_RADAR_STATE "\","
    "\"val_tpl\":\"{{ value_json.stationary }}\","
    "\"dev_cla\":\"occupancy\","
    "\"ic\":\"mdi:account\"",
    DISCOVERY_DEVICE_RADAR
  );

  publishDiscoveryMsg(
    "homeassistant/sensor/berbel_hood/radar_detection_distance/config",
    "\"name\":\"Erkennungsdistanz\","
    "\"uniq_id\":\"berbel_radar_detection_distance\","
    "\"stat_t\":\"" MQTT_RADAR_STATE "\","
    "\"val_tpl\":\"{{ value_json.detection_distance }}\","
    "\"dev_cla\":\"distance\","
    "\"unit_of_meas\":\"cm\","
    "\"stat_cla\":\"measurement\"",
    DISCOVERY_DEVICE_RADAR
  );

  publishDiscoveryMsg(
    "homeassistant/sensor/berbel_hood/radar_moving_distance/config",
    "\"name\":\"Bewegungsdistanz\","
    "\"uniq_id\":\"berbel_radar_moving_distance\","
    "\"stat_t\":\"" MQTT_RADAR_STATE "\","
    "\"val_tpl\":\"{{ value_json.moving_distance }}\","
    "\"dev_cla\":\"distance\","
    "\"unit_of_meas\":\"cm\","
    "\"stat_cla\":\"measurement\"",
    DISCOVERY_DEVICE_RADAR
  );

  publishDiscoveryMsg(
    "homeassistant/sensor/berbel_hood/radar_still_distance/config",
    "\"name\":\"Stillstandsdistanz\","
    "\"uniq_id\":\"berbel_radar_still_distance\","
    "\"stat_t\":\"" MQTT_RADAR_STATE "\","
    "\"val_tpl\":\"{{ value_json.still_distance }}\","
    "\"dev_cla\":\"distance\","
    "\"unit_of_meas\":\"cm\","
    "\"stat_cla\":\"measurement\"",
    DISCOVERY_DEVICE_RADAR
  );

  publishDiscoveryMsg(
    "homeassistant/sensor/berbel_hood/radar_moving_energy/config",
    "\"name\":\"Bewegungsenergie\","
    "\"uniq_id\":\"berbel_radar_moving_energy\","
    "\"stat_t\":\"" MQTT_RADAR_STATE "\","
    "\"val_tpl\":\"{{ value_json.moving_energy }}\","
    "\"unit_of_meas\":\"%\","
    "\"stat_cla\":\"measurement\","
    "\"ent_cat\":\"diagnostic\","
    "\"ic\":\"mdi:signal-variant\"",
    DISCOVERY_DEVICE_RADAR
  );

  publishDiscoveryMsg(
    "homeassistant/sensor/berbel_hood/radar_still_energy/config",
    "\"name\":\"Stillstandsenergie\","
    "\"uniq_id\":\"berbel_radar_still_energy\","
    "\"stat_t\":\"" MQTT_RADAR_STATE "\","
    "\"val_tpl\":\"{{ value_json.still_energy }}\","
    "\"unit_of_meas\":\"%\","
    "\"stat_cla\":\"measurement\","
    "\"ent_cat\":\"diagnostic\","
    "\"ic\":\"mdi:signal-variant\"",
    DISCOVERY_DEVICE_RADAR
  );
#endif

  discoveryPublished = true;
  Log.println("[MQTT] Discovery published!");
}

// ============================================================================
// Restore hood state from retained MQTT message (simple JSON parser)
// ============================================================================
void restoreStateFromMqtt(const char* json) {
  // Wide enough for the longest status_raw string (13 bytes as "XX " pairs).
  char val[berbel::STATUS_MAX_LEN * 3];

  if (berbel::jsonGetValue(json, "light_up", val, sizeof(val)))
    hood.lightUp = (strcmp(val, "ON") == 0);
  if (berbel::jsonGetValue(json, "light_down", val, sizeof(val)))
    hood.lightDown = (strcmp(val, "ON") == 0);
#if HOOD_HAS_CEILING_LIGHT
  if (berbel::jsonGetValue(json, "light_ceiling", val, sizeof(val)))
    hood.lightCeiling = (strcmp(val, "ON") == 0);
#endif
  if (berbel::jsonGetValue(json, "nachlauf", val, sizeof(val)))
    hood.nachlauf = (strcmp(val, "ON") == 0);
  if (berbel::jsonGetValue(json, "fan_preset", val, sizeof(val)))
    hood.fanSpeed = berbel::fanPresetToSpeed(val);
  if (berbel::jsonGetValue(json, "status_raw", val, sizeof(val))) {
    size_t len = berbel::parseStatusRaw(val, hood.raw, sizeof(hood.raw));
    if (len > 0) hood.rawLen = len;
  }
#if HOOD_HAS_LIFT
  if (berbel::jsonGetValue(json, "position", val, sizeof(val)))
    hood.position = (strcmp(val, "Unten") == 0) ? "Unten" : "Oben";
  if (berbel::jsonGetValue(json, "cover_state", val, sizeof(val))) {
    if (strcmp(val, "down") == 0)           hood.coverState = "down";
    else if (strcmp(val, "moving up") == 0) hood.coverState = "moving up";
    else if (strcmp(val, "moving down") == 0) hood.coverState = "moving down";
    else                                   hood.coverState = "up";
  }
#endif

  hoodStateValid = true;
  mqtt.unsubscribe(MQTT_STATE);
#if HOOD_HAS_LIFT
  Log.printf("[MQTT] State restored: light_up=%d light_down=%d fan=%d nachlauf=%d pos=%s\n",
    hood.lightUp, hood.lightDown, hood.fanSpeed, hood.nachlauf, hood.position);
#else
  Log.printf("[MQTT] State restored: light_up=%d light_down=%d fan=%d nachlauf=%d\n",
    hood.lightUp, hood.lightDown, hood.fanSpeed, hood.nachlauf);
#endif
}

// ============================================================================
// MQTT Command Callback
// ============================================================================
void mqttCallback(char* topic, byte* payload, unsigned int length) {
  char msg[384];
  unsigned int copyLen = length < sizeof(msg) - 1 ? length : sizeof(msg) - 1;
  memcpy(msg, payload, copyLen);
  msg[copyLen] = '\0';

  Log.printf("[MQTT] %s = %s\n", topic, msg);

  String t(topic);

  // Restore state from retained message on startup
  if (t == MQTT_STATE && !hoodStateValid) {
    restoreStateFromMqtt(msg);
    return;
  }

  // Same for the log switch, so it stays on across the reboot we want logged
  if (t == MQTT_LOG_STATE) {
    if (!logStateRestored) {
      stopLogStateRestore();
      setRemoteLog(strcmp(msg, "ON") == 0);
      Log.printf("[LOG] Remote logging restored: %s\n", remoteLogEnabled ? "on" : "off");
    }
    return;
  }

  // Light Up (Oberlicht) - TOGGLE: check state before sending
  if (t == MQTT_CMD_LIGHT_UP) {
    bool wantOn = (strcmp(msg, "ON") == 0);
    if (wantOn == hood.lightUp) {
      Log.printf("[MQTT] Oberlicht already %s, skipping\n", msg);
      return;
    }
    queueButton(BTN_LIGHT_UP, "Light Up");
  }
  // Light Down (Unterlicht) - TOGGLE: check state before sending
  else if (t == MQTT_CMD_LIGHT_DOWN) {
    bool wantOn = (strcmp(msg, "ON") == 0);
    if (wantOn == hood.lightDown) {
      Log.printf("[MQTT] Unterlicht already %s, skipping\n", msg);
      return;
    }
    queueButton(BTN_LIGHT_DOWN, "Light Down");
  }
#if HOOD_HAS_CEILING_LIGHT
  // Deckenlicht - TOGGLE: check state before sending
  else if (t == MQTT_CMD_LIGHT_CEILING) {
    bool wantOn = (strcmp(msg, "ON") == 0);
    if (wantOn == hood.lightCeiling) {
      Log.printf("[MQTT] Deckenlicht already %s, skipping\n", msg);
      return;
    }
    queueButton(BTN_LIGHT_CEILING, "Light Ceiling");
  }
#endif
#if HOOD_HAS_MULTI_BUTTON
  // The multifunction key does whatever was assigned to it in the Berbel app,
  // which is often a scene rather than a toggle. Nothing to guard against a
  // state with: just press it.
  else if (t == MQTT_CMD_MULTI) {
    queueButton(BTN_MULTI, "Multi");
  }
#endif
#if REMOTE_HAS_COLOUR_TEMP
  // One press starts the colour sweep, the next one picks whatever is showing.
  // Both are the same key, so both are the same press.
  else if (t == MQTT_CMD_TEMP_LIGHT_UP) {
    queueButton(BTN_TEMP_LIGHT_UP, "Temp Oberlicht");
  }
  else if (t == MQTT_CMD_TEMP_LIGHT_DOWN) {
    queueButton(BTN_TEMP_LIGHT_DOWN, "Temp Unterlicht");
  }
  else if (t == MQTT_CMD_TEMP_UPLIGHT) {
    queueButton(BTN_TEMP_UPLIGHT, "Temp Deckenlicht");
  }
#endif
#if REMOTE_HAS_MOTION_LIGHTS
  else if (t == MQTT_CMD_MOTION_LIGHTS) {
    queueButton(BTN_MOTION_LIGHTS, "Motion-Lights");
  }
  else if (t == MQTT_CMD_MOTION_NEXT) {
    queueButton(BTN_MOTION_NEXT, "Motion-Lights weiter");
  }
#endif
  // Power button (Ausschalten)
  else if (t == MQTT_CMD_POWER) {
    queueButton(BTN_POWER, "Power Off");
  }
  // Nachlauf - TOGGLE: check state before sending
  else if (t == MQTT_CMD_NACHLAUF) {
    bool wantOn = (strcmp(msg, "ON") == 0);
    if (wantOn == hood.nachlauf) {
      Log.printf("[MQTT] Nachlauf already %s, skipping\n", msg);
      return;
    }
    queueButton(BTN_TIMER, "Timer");
  }
  // Fan preset - check if already at target speed
  else if (t == MQTT_CMD_FAN_PRESET) {
    uint8_t targetSpeed = 0;
    uint8_t btnCode = BTN_POWER;
    const char* btnName = "Fan Off";

    if (strcmp(msg, "Stufe 1") == 0)      { targetSpeed = 1; btnCode = BTN_FAN_1; btnName = "Fan 1"; }
    else if (strcmp(msg, "Stufe 2") == 0)  { targetSpeed = 2; btnCode = BTN_FAN_2; btnName = "Fan 2"; }
    else if (strcmp(msg, "Stufe 3") == 0)  { targetSpeed = 3; btnCode = BTN_FAN_3; btnName = "Fan 3"; }
    else if (strcmp(msg, "Power") == 0)    { targetSpeed = 4; btnCode = BTN_FAN_P; btnName = "Fan Power"; }

    if (targetSpeed == hood.fanSpeed) {
      Log.printf("[MQTT] Fan already at %s, skipping\n", msg);
      return;
    }
    queueButton(btnCode, btnName);
  }
#if HOOD_HAS_LIFT
  // Position (Oben/Unten)
  else if (t == MQTT_CMD_POSITION) {
    if (strcmp(msg, "Oben") == 0)        queueButton(BTN_MOVE_UP, "Move Up");
    else if (strcmp(msg, "Unten") == 0)  queueButton(BTN_MOVE_DOWN, "Move Down");
  }
  // Move Up button (unconditional, ignores tracked position)
  else if (t == MQTT_CMD_MOVE_UP) {
    queueButton(BTN_MOVE_UP, "Move Up");
  }
  // Move Down button (unconditional, ignores tracked position)
  else if (t == MQTT_CMD_MOVE_DOWN) {
    queueButton(BTN_MOVE_DOWN, "Move Down");
  }
#endif
  // HA restart - re-publish discovery
  else if (t == "homeassistant/status" && strcmp(msg, "online") == 0) {
    Log.println("[MQTT] HA restarted, re-publishing discovery...");
    publishDiscovery();
    publishState();
#if ENABLE_LD2410
    publishRadarAvailability(ld2410Valid);
    publishRadarState();
#endif
  }
  // Remote logging on/off
  else if (t == MQTT_CMD_LOG) {
    stopLogStateRestore();
    setRemoteLog(strcmp(msg, "ON") == 0);
    Log.printf("[LOG] Remote logging %s\n", remoteLogEnabled ? "enabled" : "disabled");
  }
  // Send a raw button code, to find the ones this firmware does not know. Takes
  // "0B" or "0B:2000", the second form holding the button for 2000 ms. Not
  // limited to the codes in the table above: a hood model may well use others,
  // and finding them is what this topic is for.
  else if (t == MQTT_CMD_DEBUG) {
    uint8_t code = 0;
    uint16_t hold = BTN_HOLD_MS;
    if (!berbel::parseDebugCommand(msg, BTN_HOLD_MAX_MS, &code, &hold)) {
      Log.printf("[DBG] Ignored '%s': expected a code 01-FF, optionally :1-%d\n",
                 msg, BTN_HOLD_MAX_MS);
      return;
    }

    char name[16];
    snprintf(name, sizeof(name), "Debug 0x%02X", code);
    queueButton(code, name, hold);
  }
}

// ============================================================================
// WiFi Setup
// ============================================================================
void setupWiFi() {
  Log.printf("[WiFi] Connecting to %s...\n", WIFI_SSID);
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("berbel-remote");
  WiFi.begin(WIFI_SSID, WIFI_PASS);

  int attempts = 0;
  while (WiFi.status() != WL_CONNECTED && attempts < 20) {
    delay(500);
    Log.print(".");
    attempts++;
  }

  // OTA callbacks (set once, begin() called when WiFi is ready)
  ArduinoOTA.setHostname("berbel-remote");
  ArduinoOTA.onStart([]() {
    Log.println("[OTA] Update starting, switching to WiFi priority...");
    esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
  });
  ArduinoOTA.onEnd([]() {
    Log.println("\n[OTA] Update complete, restoring BLE priority...");
    esp_coex_preference_set(ESP_COEX_PREFER_BT);
  });
  ArduinoOTA.onProgress([](unsigned int progress, unsigned int total) {
    // Straight to the console rather than through Log: this fires once per
    // received chunk, and loop() cannot drain the log queue while an update is
    // running, so every one of those lines would land in a queue that overflows
    // and takes the lines worth keeping with it.
    Serial.printf("[OTA] %u%%\r", progress * 100 / total);
  });
  ArduinoOTA.onError([](ota_error_t error) {
    Log.printf("[OTA] Error %u\n", error);
  });

  if (WiFi.status() == WL_CONNECTED) {
    Log.printf("\n[WiFi] Connected! IP: %s\n", WiFi.localIP().toString().c_str());
    ArduinoOTA.begin();
    otaReady = true;
    Log.println("[OTA] Ready");
  } else {
    Log.println("\n[WiFi] Connection failed, will retry in loop");
  }
}

// ============================================================================
// MQTT Reconnect
// ============================================================================
void mqttReconnect() {
  if (WiFi.status() != WL_CONNECTED) return;
  if (mqtt.connected()) return;

  unsigned long now = millis();
  if (now - lastMqttReconnect < 5000) return;
  lastMqttReconnect = now;

  Log.printf("[MQTT] Connecting to %s:%d...\n", MQTT_HOST, MQTT_PORT);

  if (mqtt.connect("berbel-remote", MQTT_USER, MQTT_PASS,
                    MQTT_AVAIL, 0, true, "offline")) {
    Log.println("[MQTT] Connected!");
    mqttConnectedAt = millis();
    mqtt.publish(MQTT_AVAIL, "online", true);

    mqtt.subscribe(MQTT_CMD_LIGHT_UP);
    mqtt.subscribe(MQTT_CMD_LIGHT_DOWN);
#if HOOD_HAS_CEILING_LIGHT
    mqtt.subscribe(MQTT_CMD_LIGHT_CEILING);
#endif
#if HOOD_HAS_MULTI_BUTTON
    mqtt.subscribe(MQTT_CMD_MULTI);
#endif
    mqtt.subscribe(MQTT_CMD_POWER);
    mqtt.subscribe(MQTT_CMD_NACHLAUF);
    mqtt.subscribe(MQTT_CMD_FAN_PRESET);
#if HOOD_HAS_LIFT
    mqtt.subscribe(MQTT_CMD_POSITION);
    mqtt.subscribe(MQTT_CMD_MOVE_UP);
    mqtt.subscribe(MQTT_CMD_MOVE_DOWN);
#endif
#if REMOTE_HAS_COLOUR_TEMP
    mqtt.subscribe(MQTT_CMD_TEMP_LIGHT_UP);
    mqtt.subscribe(MQTT_CMD_TEMP_LIGHT_DOWN);
    mqtt.subscribe(MQTT_CMD_TEMP_UPLIGHT);
#endif
#if REMOTE_HAS_MOTION_LIGHTS
    mqtt.subscribe(MQTT_CMD_MOTION_LIGHTS);
    mqtt.subscribe(MQTT_CMD_MOTION_NEXT);
#endif
    mqtt.subscribe(MQTT_CMD_DEBUG);
    mqtt.subscribe(MQTT_CMD_LOG);
    mqtt.subscribe("homeassistant/status");

    // Subscribe to the retained log switch state so the setting survives a reboot
    if (!logStateRestored) {
      mqtt.subscribe(MQTT_LOG_STATE);
    }

    // Subscribe to own state topic to restore state from retained message
    if (!hoodStateValid) {
      mqtt.subscribe(MQTT_STATE);
      Log.println("[MQTT] Subscribed to state topic for restore...");
    }

    publishDiscovery();
    publishState();
#if ENABLE_LD2410
    publishRadarAvailability(ld2410Valid);
    publishRadarState();
#endif
  } else {
    Log.printf("[MQTT] Failed, rc=%d\n", mqtt.state());
  }
}

// ============================================================================
// Setup
// ============================================================================
void setup() {
  Serial.begin(115200);
#if ARDUINO_USB_CDC_ON_BOOT
  // Serial is the USB CDC here. Once a host has enumerated and then stops
  // draining the FIFO, every write blocks until the timeout - long enough to
  // stall the BLE callbacks that log there. Drop output instead.
  Serial.setTxTimeoutMs(0);
#endif
  delay(1000);

  // LED setup - starts blinking (disconnected state)
  pinMode(LED_PIN, OUTPUT);
  digitalWrite(LED_PIN, LED_ON);

  Log.println("\n============================================");
  Log.println("  BERBEL REMOTE - HA Bridge (NimBLE)");
  Log.println("============================================\n");

  // ----- BLE Setup (must come first for MAC spoofing) -----

  Log.println("[MAC] Setting Texas Instruments OUI...");
  uint8_t ti_mac[6] = {0x88, 0x01, 0xF9, 0xAA, 0xBB, 0xCC};
  esp_base_mac_addr_set(ti_mac);

  Log.printf("[BLE] Emulating a %s remote\n", REMOTE_NAME);
  Log.println("[BLE] Initializing NimBLE...");
  NimBLEDevice::init("");

  // The ESP-IDF default is +3 dBm, and a link that dies of a supervision
  // timeout is a link without margin. +9 dBm is the highest level every ESP32
  // variant offers.
  NimBLEDevice::setPower(ESP_PWR_LVL_P9);

  Log.printf("[BLE] MAC: %s, TX power %d dBm\n",
                NimBLEDevice::getAddress().toString().c_str(),
                NimBLEDevice::getPower());

  // Security: Legacy Pairing, LTK only (no IRK)
  NimBLEDevice::setSecurityAuth(BLE_SM_PAIR_AUTHREQ_BOND);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  NimBLEDevice::setSecurityInitKey(BLE_SM_PAIR_KEY_DIST_ENC);
  NimBLEDevice::setSecurityRespKey(BLE_SM_PAIR_KEY_DIST_ENC);

  NimBLEDevice::setCustomGapHandler(gapEventLogger);

  pServer = NimBLEDevice::createServer();
  pServer->setCallbacks(new ServerCallbacks());

  // --- 1. Device Information Service (0x180A) ---
  NimBLEService* pDevInfoService = pServer->createService(NimBLEUUID((uint16_t)0x180A));
  NimBLECharacteristic* pManufacturer = pDevInfoService->createCharacteristic(
      NimBLEUUID((uint16_t)0x2A29), NIMBLE_PROPERTY::READ);
  pManufacturer->setValue("Texas Instruments");
  NimBLECharacteristic* pPnpId = pDevInfoService->createCharacteristic(
      NimBLEUUID((uint16_t)0x2A50), NIMBLE_PROPERTY::READ);
  uint8_t pnpId[] = {0x01, 0x0D, 0x00, 0x00, 0x00, 0x10, 0x00};
  pPnpId->setValue(pnpId, 7);
  pDevInfoService->start();

  // --- 2. Battery Service (0x180F) ---
  NimBLEService* pBatteryService = pServer->createService(NimBLEUUID((uint16_t)0x180F));
  NimBLECharacteristic* pBatteryLevel = pBatteryService->createCharacteristic(
      NimBLEUUID((uint16_t)0x2A19),
      NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  uint8_t batteryLevel = 90;
  pBatteryLevel->setValue(&batteryLevel, 1);
  pBatteryService->start();

  // --- 3. HID Service (0x1812) ---
  NimBLEService* pHidService = pServer->createService(NimBLEUUID((uint16_t)0x1812));

  NimBLECharacteristic* pHidInfo = pHidService->createCharacteristic(
    NimBLEUUID((uint16_t)0x2A4A), NIMBLE_PROPERTY::READ);
  uint8_t hidInfo[] = {0x11, 0x01, 0x00, 0x01};
  pHidInfo->setValue(hidInfo, 4);

  pHidService->createCharacteristic(
    NimBLEUUID((uint16_t)0x2A4C), NIMBLE_PROPERTY::WRITE_NR);

  NimBLECharacteristic* pProtocol = pHidService->createCharacteristic(
    NimBLEUUID((uint16_t)0x2A4E),
    NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE_NR);
  uint8_t protocolMode = 0x01;
  pProtocol->setValue(&protocolMode, 1);

  NimBLECharacteristic* pReportMap = pHidService->createCharacteristic(
    NimBLEUUID((uint16_t)0x2A4B), NIMBLE_PROPERTY::READ);
  const uint8_t reportMap[] = {
    0x05, 0x0C, 0x09, 0x01, 0xA1, 0x01, 0x85, 0x01,
    0x09, 0xE0, 0x15, 0xE8, 0x25, 0x18, 0x75, 0x08,
    0x95, 0x01, 0x81, 0x06, 0xC0
  };
  pReportMap->setValue(reportMap, sizeof(reportMap));

  NimBLECharacteristic* pReport = pHidService->createCharacteristic(
    NimBLEUUID((uint16_t)0x2A4D),
    NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY);
  // Report Reference descriptor
  NimBLEDescriptor* pReportRef = pReport->createDescriptor(
    NimBLEUUID((uint16_t)0x2908), NIMBLE_PROPERTY::READ);
  uint8_t reportRef[] = {0x01, 0x01};
  pReportRef->setValue(reportRef, 2);

  pHidService->start();

  // --- 4. Berbel Custom Service ---
  NimBLEService* pBerbelService = pServer->createService(BERBEL_SERVICE_UUID);

  // f004f002: Button notifications TO hood + hood also writes here (discovered from capture)
  pNotifyChar = pBerbelService->createCharacteristic(
    BERBEL_NOTIFY_UUID,
    NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::NOTIFY | NIMBLE_PROPERTY::WRITE_NR);
  uint8_t initVal[] = {0x00, 0x00};
  pNotifyChar->setValue(initVal, 2);

  // f004f001: Status writes FROM hood
  NimBLECharacteristic* pWriteChar = pBerbelService->createCharacteristic(
    BERBEL_WRITE_UUID,
    NIMBLE_PROPERTY::READ | NIMBLE_PROPERTY::WRITE_NR);
  pWriteChar->setCallbacks(new WriteCallbacks());
  pWriteChar->setValue(initVal, 2);

  pBerbelService->start();

  // Start advertising with raw data
  startAdvertising();
  Log.println("[BLE] Services started, advertising...");

  // Prioritize BLE over WiFi on the shared radio
  esp_coex_preference_set(ESP_COEX_PREFER_BT);

  // WiFi + MQTT - start immediately (NimBLE has enough heap headroom)
  mqtt.setServer(MQTT_HOST, MQTT_PORT);
  mqtt.setBufferSize(1024);
  mqtt.setCallback(mqttCallback);

  Log.printf("[SYS] Free heap before WiFi: %u bytes\n", esp_get_free_heap_size());
  setupWiFi();
  Log.printf("[SYS] Free heap after WiFi: %u bytes\n", esp_get_free_heap_size());
  wifiStarted = true;

#if ENABLE_LD2410
  Serial1.setRxBufferSize(512);
  Serial1.begin(LD2410_BAUD, SERIAL_8N1, LD2410_RX_PIN, LD2410_TX_PIN);
  ld2410LastFrameAt = millis();
  Log.printf("[LD2410] UART1 started at %lu baud (RX=GPIO%d, TX=GPIO%d)\n",
             (unsigned long)LD2410_BAUD, LD2410_RX_PIN, LD2410_TX_PIN);
#endif

  Log.println("\n============================================");
  Log.println("  Ready! Waiting for hood...");
  Log.println("============================================\n");
}

// ============================================================================
// Main Loop
// ============================================================================
void loop() {
  // --- Heap monitoring (every 30s) ---
  static unsigned long lastHeapLog = 0;
  unsigned long now = millis();
  if (now - lastHeapLog > 30000) {
    lastHeapLog = now;
    // The RSSI is what tells a link lost to distance or interference from one
    // lost with the hood in plain sight.
    char rssiText[20] = "";
    int8_t rssi = 0;
    if (deviceConnected && hoodConnHandle != BLE_HS_CONN_HANDLE_NONE &&
        ble_gap_conn_rssi(hoodConnHandle, &rssi) == 0) {
      snprintf(rssiText, sizeof(rssiText), " (%d dBm)", rssi);
    }
    Log.printf("[SYS] Free heap: %u bytes, BLE: %s%s, WiFi: %s\n",
      esp_get_free_heap_size(),
      deviceConnected ? "connected" : "waiting",
      rssiText,
      wifiStarted ? (WiFi.status() == WL_CONNECTED ? "connected" : "disconnected") : "off");
  }

  // --- OTA ---
  if (wifiStarted && WiFi.status() == WL_CONNECTED) {
    if (!otaReady) {
      ArduinoOTA.begin();
      otaReady = true;
      Log.printf("[OTA] Ready (late init), IP: %s\n", WiFi.localIP().toString().c_str());
    }
    ArduinoOTA.handle();
  }

  // --- WiFi reconnect ---
  if (wifiStarted && WiFi.status() != WL_CONNECTED) {
    static unsigned long lastWifiRetry = 0;
    if (now - lastWifiRetry > 30000) {
      lastWifiRetry = now;
      Log.println("[WiFi] Reconnecting...");
      WiFi.reconnect();
    }
  }

  // --- MQTT ---
  if (wifiStarted) {
    if (!mqtt.connected()) {
      mqttReconnect();
    } else {
      mqtt.loop();

      // No retained log state showed up in time, so publish ours and stop
      // waiting. Otherwise the HA switch would sit at unknown forever on a
      // device that has never been toggled.
      if (!logStateRestored && now - mqttConnectedAt > 5000) {
        stopLogStateRestore();
        setRemoteLog(remoteLogEnabled);
      }

      publishPendingLogs();
    }
  }

  // --- LED: off when connected, blink when disconnected ---
  if (deviceConnected) {
    digitalWrite(LED_PIN, LED_OFF);
  } else {
    static unsigned long lastLedToggle = 0;
    if (now - lastLedToggle >= LED_BLINK_MS) {
      lastLedToggle = now;
      digitalWrite(LED_PIN, !digitalRead(LED_PIN));
    }
  }

  // --- BLE connection state change ---
  if (deviceConnected != oldDeviceConnected) {
    hood.bleConnected = deviceConnected;
    if (!deviceConnected) {
      // Keep last known hood state across disconnects - the hood will
      // send a fresh status update after reconnecting (after sync packet).
      // Only flush pending commands since they can't be delivered anyway.
      cmdQueueHead = cmdQueueTail = 0;
    }
    publishState();
    oldDeviceConnected = deviceConnected;
  }

  // --- Connection parameters (once per connection, after it has settled) ---
  // millis() rather than `now`: mqttReconnect() blocks this loop for seconds
  // with the broker down, and a connection that came up during such a stall
  // would look like one that settled long ago.
#if BLE_SUPERVISION_TIMEOUT
  if (deviceConnected && connParamTries < CONN_PARAM_MAX_TRIES &&
      hoodConnHandle != BLE_HS_CONN_HANDLE_NONE &&
      millis() - connectedAt > CONN_PARAM_DELAY_MS) {
    connectedAt = millis();  // space out a retry
    connParamTries++;
    if (requestLongerSupervisionTimeout()) {
      connParamTries = CONN_PARAM_MAX_TRIES;  // nothing left to ask for
    }
  }
#endif

  // --- Advertising watchdog ---
  if (!deviceConnected && now - lastAdvReassert > ADV_REASSERT_MS) {
    startAdvertising();
  }

  // --- Process command queue (spaced out button presses) ---
  processCmdQueue();

  processHoodStatus();

#if ENABLE_LD2410
  pollLd2410();
#endif

  delay(10);
}
