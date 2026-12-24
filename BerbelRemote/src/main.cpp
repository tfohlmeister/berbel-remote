/**
 * ============================================================================
 * Berbel Remote Control Emulator + Home Assistant Bridge (BFB 5/6bT/7bT/8bT)
 * ============================================================================
 *
 * Emulates a Berbel kitchen hood remote control using an ESP32, with
 * WiFi/MQTT bridge to Home Assistant using MQTT Auto-Discovery.
 * Uses NimBLE stack for ~100KB heap savings over Arduino BLE (Bluedroid).
 *
 * Supported BLE protocols (selected via REMOTE_PROFILE):
 * - BFB 6bT / 8bT / 7bT: custom service f004 (2-byte button notifications on
 *   f004f002, 9- or 13-byte bitmask status writes on f004f001, all-0x11 sync).
 * - BFB 5 (Model 751A, ~2018 hoods): pure BLE HID keyboard (8-byte input
 *   reports on report ID 2 / handle 0x24, 3-byte LED output reports on handle
 *   0x28, AA AA AA lamp test). Reverse engineered by @derFrink.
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
 * byte[9] instead of byte[5], and Motion-Lights on byte[11] & 0x01. The
 * positions live in the layout tables in berbel_protocol.h, which are picked by
 * frame length.
 *
 * HA Entities (via MQTT Auto-Discovery):
 *   - Oberlicht       (light)          Toggle upper light
 *   - Unterlicht      (light)          Toggle lower light
 *   - Deckenlicht     (light)          Toggle ceiling connection light (only with HOOD_HAS_CEILING_LIGHT)
 *   - Motion-Lights   (light)          Toggle Motion-Lights (only with REMOTE_BFB_7BT)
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
 *   - Original-FB verbunden / Akku / koppeln / Bridge  BFB 5 remote bridge (only with ENABLE_REMOTE_BRIDGE)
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

#ifndef ENABLE_REMOTE_BRIDGE
#define ENABLE_REMOTE_BRIDGE false
#endif

#ifndef ENABLE_WEB_UI
#define ENABLE_WEB_UI false
#endif

#if ENABLE_WEB_UI
#include <WebServer.h>
#include <Update.h>
#include "web_ui.h"
#endif

#if defined(BFB5_BUILD_ENV) && REMOTE_PROFILE != REMOTE_BFB_5
#error "BFB 5 build env (esp32dev-bfb5 / ota-bfb5 / esp32dev-bfb5-bridge / ota-bfb5-bridge) built with a non-BFB5 REMOTE_PROFILE in config.h (wrap #define REMOTE_PROFILE in #ifndef REMOTE_PROFILE or set it to REMOTE_BFB_5)"
#endif

#if ENABLE_REMOTE_BRIDGE && !REMOTE_IS_HID_751A
#error "ENABLE_REMOTE_BRIDGE is only supported with REMOTE_BFB_5 (Model 751A)"
#endif

#if ENABLE_REMOTE_BRIDGE && (defined(CONFIG_BT_NIMBLE_ROLE_CENTRAL_DISABLED) || \
    defined(CONFIG_BT_NIMBLE_ROLE_OBSERVER_DISABLED) || \
    !defined(CONFIG_BT_NIMBLE_MAX_CONNECTIONS) || CONFIG_BT_NIMBLE_MAX_CONNECTIONS < 2)
#error "ENABLE_REMOTE_BRIDGE requires NimBLE central + observer roles and CONFIG_BT_NIMBLE_MAX_CONNECTIONS>=2 (use -e esp32dev-bfb5-bridge or -e ota-bfb5-bridge)"
#endif

#if REMOTE_IS_HID_751A
#include "bfb5_protocol.h"
#if ENABLE_REMOTE_BRIDGE
#include "bfb5_remote_link.h"
#else
#include <nvs.h>
#endif
#include "nimble/nimble/host/services/gap/include/services/gap/ble_svc_gap.h"
#include "nimble/nimble/host/services/gatt/include/services/gatt/ble_svc_gatt.h"

#if !defined(MYNEWT_VAL_BLE_SVC_GAP_PPCP_MIN_CONN_INTERVAL) || \
    MYNEWT_VAL_BLE_SVC_GAP_PPCP_MIN_CONN_INTERVAL == 0
#error "REMOTE_BFB_5 requires the GAP PPCP build flags so GATT handles match the 751A (use -e esp32dev-bfb5, -e ota-bfb5, -e esp32dev-bfb5-bridge, or -e ota-bfb5-bridge)"
#endif

// The 2018 hood closes the BLE link after ~100 s of idle. An all-zero HID key
// report keeps it open. Set to 0 to disable.
#ifndef BLE_KEEPALIVE_MS
#define BLE_KEEPALIVE_MS 40000
#endif

// Require encrypted BLE links for HID reads/writes (matches the original 751A
// and prevents unbonded peers from injecting fake LED reports).
#ifndef HID_REQUIRE_ENCRYPTION
#define HID_REQUIRE_ENCRYPTION true
#endif

#define PAIRING_MODE_MS      120000  // 2 min pairing window
#define ADV_BURST_PERIOD_MS  5000    // high-duty directed call interval
#define CONN_GUARD_MAX_MS    10000   // max WiFi pause during connect
#define CONN_GUARD_SETTLE_MS 1500    // wait after supervision timeout update
#define CMD_MAX_AGE_MS       10000   // drop stale queued commands after reconnect delay
#endif

// Feature flags added after the initial release. A config.h from an older
// checkout does not define them, so default them to off here rather than
// relying on the preprocessor treating the unknown name as 0.
#ifndef HOOD_HAS_CEILING_LIGHT
#define HOOD_HAS_CEILING_LIGHT false
#endif

#if REMOTE_IS_HID_751A && HOOD_HAS_CEILING_LIGHT
#error "HOOD_HAS_CEILING_LIGHT is not supported with REMOTE_BFB_5 (the 751A LED report has no ceiling light status; use HOOD_HAS_MULTI_BUTTON instead)"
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

#if !REMOTE_IS_HID_751A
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
#else
// ============================================================================
// Button Codes (BFB 5 / Model 751A HID keyboard usages)
// ============================================================================
#define BTN_POWER       bfb5::KEY_POWER
#define BTN_FAN_1       bfb5::KEY_FAN_1
#define BTN_FAN_2       bfb5::KEY_FAN_2
#define BTN_FAN_3       bfb5::KEY_FAN_3
#define BTN_FAN_P       bfb5::KEY_FAN_P
#define BTN_SYNC        bfb5::KEY_SYNC
#define BTN_RECIRC      bfb5::KEY_RECIRC
#define BTN_MOVE_UP     bfb5::KEY_LIFT_UP
#define BTN_LIGHT_UP    bfb5::KEY_LIGHT_UP
#define BTN_LIGHT_DOWN  bfb5::KEY_LIGHT_DOWN
#define BTN_MULTI       bfb5::KEY_MULTI
#define BTN_TIMER       bfb5::KEY_NACHLAUF
#define BTN_MOVE_DOWN   bfb5::KEY_LIFT_DOWN
#endif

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
#if REMOTE_IS_HID_751A
#define MQTT_CMD_PAIR       MQTT_BASE "/pair/set"
#endif
#define MQTT_REMOTE_STATE   MQTT_BASE "/remote/state"
#if ENABLE_REMOTE_BRIDGE
#define MQTT_CMD_REMOTE_PAIR   MQTT_BASE "/remote/pair/set"
#define MQTT_CMD_REMOTE_ENABLE MQTT_BASE "/remote/enable/set"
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
#if REMOTE_HAS_MOTION_LIGHTS
  bool motionLights = false;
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
#if REMOTE_IS_HID_751A
  size_t rawLen = bfb5::LED_REPORT_LEN;
#else
  size_t rawLen = 9;
#endif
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
#if !REMOTE_IS_HID_751A
NimBLEServer* pServer = nullptr;
NimBLECharacteristic* pNotifyChar = nullptr;
#endif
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
static portMUX_TYPE statusMux = portMUX_INITIALIZER_UNLOCKED;
volatile bool newStatusReceived = false;
uint8_t pendingStatus[berbel::STATUS_MAX_LEN];
volatile size_t pendingStatusLen = 0;

// Command queue (prevents commands from overlapping when scenes send multiple at once)
struct CmdEntry {
  uint8_t code;
  char name[16];
  uint16_t holdMs;
  unsigned long queuedAt;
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

#if ENABLE_WEB_UI
#define WEB_LOG_LINES 48
#define WEB_LOG_LEN   180
static char webLogLines[WEB_LOG_LINES][WEB_LOG_LEN];
static volatile uint32_t webLogSeq = 0;
#endif

class LogStream : public Print {
public:
  size_t write(uint8_t c) override { return write(&c, 1); }

  size_t write(const uint8_t* data, size_t len) override {
    Serial.write(data, len);
#if !ENABLE_WEB_UI
    if (!remoteLogEnabled) return len;
#endif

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
#if ENABLE_WEB_UI
    size_t copyLen = m_partialLen < WEB_LOG_LEN - 1 ? m_partialLen : WEB_LOG_LEN - 1;
    memcpy(webLogLines[webLogSeq % WEB_LOG_LINES], m_partial, copyLen);
    webLogLines[webLogSeq % WEB_LOG_LINES][copyLen] = '\0';
    webLogSeq++;
#endif
    if (remoteLogEnabled) {
      uint8_t next = (logHead + 1) % LOG_QUEUE_SIZE;
      if (next == logTail) {
        logDropped++;
      } else {
        memcpy(logLines[logHead], m_partial, m_partialLen + 1);
        logHead = next;
      }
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

#if !REMOTE_IS_HID_751A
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
#endif

// ============================================================================
// Forward Declarations
// ============================================================================
bool sendButton(uint8_t code, const char* name, uint16_t holdMs = BTN_HOLD_MS);
void processHoodStatus();
bool queueButton(uint8_t code, const char* name, uint16_t holdMs = BTN_HOLD_MS);
void processCmdQueue();
void publishState();
void publishDiscovery();
void startAdvertising();
#if ENABLE_LD2410
void publishRadarAvailability(bool online);
void publishRadarState();
void pollLd2410(bool allowPublish = true);
#endif

#if !REMOTE_IS_HID_751A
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
#endif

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

static void logConnParams(const char* prefix, const ble_gap_conn_desc& desc) {
  Log.printf("[BLE] %s: interval %u ms, latency %u, supervision timeout %u ms\n",
             prefix, (unsigned)desc.conn_itvl * 5 / 4, (unsigned)desc.conn_latency,
             (unsigned)desc.supervision_timeout * 10);
}

#if !REMOTE_IS_HID_751A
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
        logConnParams("Conn params now", desc);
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
#endif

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

#if !REMOTE_IS_HID_751A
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
    logConnParams("Conn params", *desc);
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
      portENTER_CRITICAL(&statusMux);
      memcpy(pendingStatus, (const uint8_t*)value.data(), len);
      pendingStatusLen = len;
      newStatusReceived = true;
      portEXIT_CRITICAL(&statusMux);
    }
  }
};
#else
// ============================================================================
// BFB 5 (Model 751A): GATT Table, Advertising & GAP Events
// ============================================================================
// The 2018 hood addresses fixed handles (subscribes to 0x20 and 0x24, writes
// the 3-byte LED output report to 0x28), so the GATT table is registered
// directly with NimBLE to match the original 751A handle for handle.
static const uint8_t BFB5_RX_NONE       = 0;
static const uint8_t BFB5_RX_LED_REPORT = 1;
static const uint8_t BFB5_RX_OTHER      = 2;

struct Bfb5GattValue {
  uint8_t* data;
  uint16_t len;
  uint16_t maxLen;
  uint8_t rxKind;
};

static uint8_t pnpIdValue[7];
static uint8_t batteryLevelValue[1] = {100};
static uint8_t batteryRefValue[2];
static uint8_t hidInfoValue[4];
static uint8_t controlPointValue[1] = {0};
static uint8_t protocolModeValue[1] = {0x01};
static uint8_t reportMapValue[sizeof(bfb5::REPORT_MAP)];
static uint8_t extReportRefValue[2] = {0x19, 0x2A};  // Battery Level 0x2A19

static uint8_t consumerInValue[bfb5::CONSUMER_REPORT_LEN] = {0};
static uint8_t keyInValue[bfb5::KEY_REPORT_LEN] = {0};
static uint8_t ledOutValue[bfb5::LED_REPORT_LEN] = {0x55, 0x55, 0x55};
static uint8_t vendorInValue[bfb5::VENDOR_REPORT_LEN] = {0};
static uint8_t vendorOutValue[bfb5::VENDOR_REPORT_LEN] = {0};

static uint8_t consumerInRef[2] = {bfb5::RID_CONSUMER, bfb5::REPORT_TYPE_INPUT};
static uint8_t keyInRef[2]      = {bfb5::RID_KEYBOARD, bfb5::REPORT_TYPE_INPUT};
static uint8_t ledOutRef[2]     = {bfb5::RID_KEYBOARD, bfb5::REPORT_TYPE_OUTPUT};
static uint8_t vendorInRef[2]   = {bfb5::RID_VENDOR,   bfb5::REPORT_TYPE_INPUT};
static uint8_t vendorOutRef[2]  = {bfb5::RID_VENDOR,   bfb5::REPORT_TYPE_OUTPUT};

static Bfb5GattValue gvPnpId         = {pnpIdValue, sizeof(pnpIdValue), sizeof(pnpIdValue), BFB5_RX_NONE};
static Bfb5GattValue gvBattery       = {batteryLevelValue, 1, 1, BFB5_RX_NONE};
static Bfb5GattValue gvBatteryRef    = {batteryRefValue, 2, 2, BFB5_RX_NONE};
static Bfb5GattValue gvHidInfo       = {hidInfoValue, 4, 4, BFB5_RX_NONE};
static Bfb5GattValue gvControlPoint  = {controlPointValue, 1, 1, BFB5_RX_OTHER};
static Bfb5GattValue gvProtocolMode  = {protocolModeValue, 1, 1, BFB5_RX_OTHER};
static Bfb5GattValue gvReportMap     = {reportMapValue, sizeof(reportMapValue), sizeof(reportMapValue), BFB5_RX_NONE};
static Bfb5GattValue gvExtReportRef  = {extReportRefValue, 2, 2, BFB5_RX_NONE};
static Bfb5GattValue gvConsumerIn    = {consumerInValue, sizeof(consumerInValue), sizeof(consumerInValue), BFB5_RX_NONE};
static Bfb5GattValue gvKeyIn         = {keyInValue, sizeof(keyInValue), sizeof(keyInValue), BFB5_RX_NONE};
static Bfb5GattValue gvLedOut        = {ledOutValue, sizeof(ledOutValue), sizeof(ledOutValue), BFB5_RX_LED_REPORT};
static Bfb5GattValue gvVendorIn      = {vendorInValue, sizeof(vendorInValue), sizeof(vendorInValue), BFB5_RX_NONE};
static Bfb5GattValue gvVendorOut     = {vendorOutValue, sizeof(vendorOutValue), sizeof(vendorOutValue), BFB5_RX_OTHER};
static Bfb5GattValue gvConsumerInRef = {consumerInRef, 2, 2, BFB5_RX_NONE};
static Bfb5GattValue gvKeyInRef      = {keyInRef, 2, 2, BFB5_RX_NONE};
static Bfb5GattValue gvLedOutRef     = {ledOutRef, 2, 2, BFB5_RX_NONE};
static Bfb5GattValue gvVendorInRef   = {vendorInRef, 2, 2, BFB5_RX_NONE};
static Bfb5GattValue gvVendorOutRef  = {vendorOutRef, 2, 2, BFB5_RX_NONE};

static int bfb5GattAccess(uint16_t connHandle, uint16_t attrHandle,
                          ble_gatt_access_ctxt* ctxt, void* arg) {
  Bfb5GattValue* v = static_cast<Bfb5GattValue*>(arg);
  switch (ctxt->op) {
    case BLE_GATT_ACCESS_OP_READ_CHR:
    case BLE_GATT_ACCESS_OP_READ_DSC: {
      uint8_t snap[sizeof(bfb5::REPORT_MAP)];
      uint16_t snapLen = 0;
      portENTER_CRITICAL(&statusMux);
      snapLen = v->len;
      if (snapLen <= sizeof(snap)) memcpy(snap, v->data, snapLen);
      portEXIT_CRITICAL(&statusMux);
      if (snapLen > sizeof(snap)) return BLE_ATT_ERR_UNLIKELY;
      return os_mbuf_append(ctxt->om, snap, snapLen) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
    }

    case BLE_GATT_ACCESS_OP_WRITE_CHR:
    case BLE_GATT_ACCESS_OP_WRITE_DSC: {
      if (v->rxKind == BFB5_RX_NONE) return BLE_ATT_ERR_WRITE_NOT_PERMITTED;
      uint16_t pktLen = OS_MBUF_PKTLEN(ctxt->om);
      if (pktLen > v->maxLen) return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
      if (v->rxKind == BFB5_RX_LED_REPORT && pktLen != bfb5::LED_REPORT_LEN) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
      }
      uint8_t buf[bfb5::VENDOR_REPORT_LEN];
      uint16_t outLen = 0;
      if (ble_hs_mbuf_to_flat(ctxt->om, buf, sizeof(buf), &outLen) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
      }
      portENTER_CRITICAL(&statusMux);
      memcpy(v->data, buf, outLen);
      v->len = outLen;
      if (v->rxKind == BFB5_RX_LED_REPORT) {
        memcpy(pendingStatus, buf, outLen);
        pendingStatusLen = outLen;
        newStatusReceived = true;
      }
      portEXIT_CRITICAL(&statusMux);
      if (v->rxKind == BFB5_RX_LED_REPORT) {
        Log.printf("[HOOD] LED report (%u bytes): ", outLen);
        for (uint16_t i = 0; i < outLen; i++) Log.printf("%02X ", buf[i]);
        Log.println();
      }
      return 0;
    }
  }
  return BLE_ATT_ERR_UNLIKELY;
}

#if HID_REQUIRE_ENCRYPTION
#define HID_READ_ENC  BLE_GATT_CHR_F_READ_ENC
#define HID_WRITE_ENC BLE_GATT_CHR_F_WRITE_ENC
#else
#define HID_READ_ENC  0
#define HID_WRITE_ENC 0
#endif

#define BFB5_UUID16(v) {{BLE_UUID_TYPE_16}, (v)}
static const ble_uuid16_t UUID_DEVINFO        = BFB5_UUID16(0x180A);
static const ble_uuid16_t UUID_PNP_ID         = BFB5_UUID16(0x2A50);
static const ble_uuid16_t UUID_BATTERY        = BFB5_UUID16(0x180F);
static const ble_uuid16_t UUID_BATTERY_LEVEL  = BFB5_UUID16(0x2A19);
static const ble_uuid16_t UUID_HID            = BFB5_UUID16(0x1812);
static const ble_uuid16_t UUID_HID_INFO       = BFB5_UUID16(0x2A4A);
static const ble_uuid16_t UUID_CONTROL_POINT  = BFB5_UUID16(0x2A4C);
static const ble_uuid16_t UUID_PROTOCOL_MODE  = BFB5_UUID16(0x2A4E);
static const ble_uuid16_t UUID_REPORT_MAP     = BFB5_UUID16(0x2A4B);
static const ble_uuid16_t UUID_REPORT         = BFB5_UUID16(0x2A4D);
static const ble_uuid16_t UUID_EXT_REPORT_REF = BFB5_UUID16(0x2907);
static const ble_uuid16_t UUID_REPORT_REF     = BFB5_UUID16(0x2908);

static uint16_t batteryValHandle   = 0;
static uint16_t reportMapValHandle = 0;
static uint16_t keyInValHandle     = 0;
static uint16_t ledOutValHandle    = 0;
static uint16_t vendorOutValHandle = 0;

static const ble_gatt_chr_def devInfoChrs[] = {
  {&UUID_PNP_ID.u, bfb5GattAccess, &gvPnpId, nullptr, BLE_GATT_CHR_F_READ, 0, nullptr},
  {nullptr, nullptr, nullptr, nullptr, 0, 0, nullptr},
};

static ble_gatt_dsc_def batteryDscs[] = {
  {&UUID_REPORT_REF.u, BLE_ATT_F_READ, 0, bfb5GattAccess, &gvBatteryRef},
  {nullptr, 0, 0, nullptr, nullptr},
};
static const ble_gatt_chr_def batteryChrs[] = {
  {&UUID_BATTERY_LEVEL.u, bfb5GattAccess, &gvBattery, batteryDscs,
   BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY, 0, &batteryValHandle},
  {nullptr, nullptr, nullptr, nullptr, 0, 0, nullptr},
};

static ble_gatt_dsc_def reportMapDscs[] = {
  {&UUID_EXT_REPORT_REF.u, BLE_ATT_F_READ, 0, bfb5GattAccess, &gvExtReportRef},
  {nullptr, 0, 0, nullptr, nullptr},
};
static ble_gatt_dsc_def consumerInDscs[] = {
  {&UUID_REPORT_REF.u, BLE_ATT_F_READ, 0, bfb5GattAccess, &gvConsumerInRef},
  {nullptr, 0, 0, nullptr, nullptr},
};
static ble_gatt_dsc_def keyInDscs[] = {
  {&UUID_REPORT_REF.u, BLE_ATT_F_READ, 0, bfb5GattAccess, &gvKeyInRef},
  {nullptr, 0, 0, nullptr, nullptr},
};
static ble_gatt_dsc_def ledOutDscs[] = {
  {&UUID_REPORT_REF.u, BLE_ATT_F_READ, 0, bfb5GattAccess, &gvLedOutRef},
  {nullptr, 0, 0, nullptr, nullptr},
};
static ble_gatt_dsc_def vendorInDscs[] = {
  {&UUID_REPORT_REF.u, BLE_ATT_F_READ, 0, bfb5GattAccess, &gvVendorInRef},
  {nullptr, 0, 0, nullptr, nullptr},
};
static ble_gatt_dsc_def vendorOutDscs[] = {
  {&UUID_REPORT_REF.u, BLE_ATT_F_READ, 0, bfb5GattAccess, &gvVendorOutRef},
  {nullptr, 0, 0, nullptr, nullptr},
};

static const ble_gatt_chr_def hidChrs[] = {
  {&UUID_HID_INFO.u, bfb5GattAccess, &gvHidInfo, nullptr,
   BLE_GATT_CHR_F_READ | HID_READ_ENC, 0, nullptr},
  {&UUID_CONTROL_POINT.u, bfb5GattAccess, &gvControlPoint, nullptr,
   BLE_GATT_CHR_F_WRITE_NO_RSP | HID_WRITE_ENC, 0, nullptr},
  {&UUID_PROTOCOL_MODE.u, bfb5GattAccess, &gvProtocolMode, nullptr,
   BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP | HID_READ_ENC | HID_WRITE_ENC, 0, nullptr},
  {&UUID_REPORT_MAP.u, bfb5GattAccess, &gvReportMap, reportMapDscs,
   BLE_GATT_CHR_F_READ | HID_READ_ENC, 0, &reportMapValHandle},
  // Input, report ID 3 (Consumer Control) - unused, kept so handles match
  {&UUID_REPORT.u, bfb5GattAccess, &gvConsumerIn, consumerInDscs,
   BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY | HID_READ_ENC, 0, nullptr},
  // Input, report ID 2 (keyboard) - button presses go here
  {&UUID_REPORT.u, bfb5GattAccess, &gvKeyIn, keyInDscs,
   BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY | HID_READ_ENC, 0, &keyInValHandle},
  // Output, report ID 2 (LEDs = hood status)
  {&UUID_REPORT.u, bfb5GattAccess, &gvLedOut, ledOutDscs,
   BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE |
   HID_READ_ENC | HID_WRITE_ENC, 0, &ledOutValHandle},
  // Input, report ID 0x0F (vendor) - unused, kept so handles match
  {&UUID_REPORT.u, bfb5GattAccess, &gvVendorIn, vendorInDscs,
   BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_NOTIFY | HID_READ_ENC, 0, nullptr},
  // Output, report ID 0x0F (vendor) - unused, kept so handles match
  {&UUID_REPORT.u, bfb5GattAccess, &gvVendorOut, vendorOutDscs,
   BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_WRITE_NO_RSP | BLE_GATT_CHR_F_WRITE |
   HID_READ_ENC | HID_WRITE_ENC, 0, &vendorOutValHandle},
  {nullptr, nullptr, nullptr, nullptr, 0, 0, nullptr},
};

extern const ble_gatt_svc_def bfb5GattSvcs[];
static const ble_gatt_svc_def* hidIncludes[] = {&bfb5GattSvcs[1], nullptr};

const ble_gatt_svc_def bfb5GattSvcs[] = {
  {BLE_GATT_SVC_TYPE_PRIMARY, &UUID_DEVINFO.u, nullptr, devInfoChrs},
  {BLE_GATT_SVC_TYPE_PRIMARY, &UUID_BATTERY.u, nullptr, batteryChrs},
  {BLE_GATT_SVC_TYPE_PRIMARY, &UUID_HID.u, hidIncludes, hidChrs},
  {0, nullptr, nullptr, nullptr},
};

#define EXPECTED_BATTERY_HANDLE    0x11
#define EXPECTED_REPORT_MAP_HANDLE 0x1D
#define EXPECTED_KEY_IN_HANDLE     0x24
#define EXPECTED_LED_OUT_HANDLE    0x28
#define EXPECTED_VENDOR_OUT_HANDLE 0x2F

volatile bool keySubscribed = false;
volatile bool pairingMode = false;
unsigned long pairingUntil = 0;
bool advertisingPairing = false;
volatile bool advBurst = false;
volatile unsigned long lastBurstAt = 0;
volatile bool burstRequested = false;
volatile bool raisePayloadTimeout = false;
volatile bool connGuardNew = false;

extern "C" int ble_hs_hci_cmd_tx(uint16_t opcode, const void* cmd, uint8_t cmd_len,
                                 void* rsp, uint8_t rsp_len);

static void writeAuthPayloadTimeout(uint16_t connHandle, uint16_t timeout10ms) {
  uint8_t cmd[4] = {(uint8_t)(connHandle & 0xFF), (uint8_t)(connHandle >> 8),
                    (uint8_t)(timeout10ms & 0xFF), (uint8_t)(timeout10ms >> 8)};
  uint8_t rsp[2];
  // HCI_Write_Authenticated_Payload_Timeout (OGF 0x03, OCF 0x07C)
  int rc = ble_hs_hci_cmd_tx((0x03 << 10) | 0x07C, cmd, sizeof(cmd), rsp, sizeof(rsp));
  Log.printf("[BLE] Authenticated payload timeout %u ms: rc=%d\n",
             (unsigned)timeout10ms * 10, rc);
}

#if !ENABLE_REMOTE_BRIDGE
// When downgrading from a bridge build to a standard BFB 5 build, the physical
// remote's bond can still sit in NimBLE's store. Read the NVS entry once at
// boot so hood bond lookup skips it instead of mistaking it for the hood.
static bool hasLegacyRemoteAddr = false;
static ble_addr_t legacyRemoteAddr = {};

static void loadLegacyRemoteAddr() {
  nvs_handle_t h;
  if (nvs_open("fbridge", NVS_READONLY, &h) != ESP_OK) return;
  size_t len = sizeof(legacyRemoteAddr);
  if (nvs_get_blob(h, "addr", &legacyRemoteAddr, &len) == ESP_OK &&
      len == sizeof(legacyRemoteAddr)) {
    hasLegacyRemoteAddr = true;
  }
  nvs_close(h);
}

static bool isStoredRemotePeer(const ble_addr_t& addr) {
  return hasLegacyRemoteAddr && ble_addr_cmp(&addr, &legacyRemoteAddr) == 0;
}
#else
static bool isStoredRemotePeer(const ble_addr_t& addr) {
  return rlink::isRemote(addr);
}
#endif

static bool getBondedHood(ble_addr_t* out) {
  ble_addr_t peers[MYNEWT_VAL(BLE_STORE_MAX_BONDS)];
  int n = 0;
  if (ble_store_util_bonded_peers(peers, &n, MYNEWT_VAL(BLE_STORE_MAX_BONDS)) != 0 || n <= 0) {
    return false;
  }
  for (int i = 0; i < n; i++) {
    if (isStoredRemotePeer(peers[i])) continue;
    if (out) *out = peers[i];
    return true;
  }
  return false;
}

static void pruneOtherBonds(const ble_addr_t& keep) {
  ble_addr_t peers[MYNEWT_VAL(BLE_STORE_MAX_BONDS)];
  int n = 0;
  if (ble_store_util_bonded_peers(peers, &n, MYNEWT_VAL(BLE_STORE_MAX_BONDS)) != 0) return;
  for (int i = 0; i < n; i++) {
    if (isStoredRemotePeer(peers[i])) continue;
    if (ble_addr_cmp(&peers[i], &keep) != 0) {
      ble_store_util_delete_peer(&peers[i]);
    }
  }
}

#if ENABLE_WEB_UI
static int countHoodBonds() {
  ble_addr_t peers[MYNEWT_VAL(BLE_STORE_MAX_BONDS)];
  int n = 0;
  if (ble_store_util_bonded_peers(peers, &n, MYNEWT_VAL(BLE_STORE_MAX_BONDS)) != 0) return 0;
  int count = 0;
  for (int i = 0; i < n; i++) {
    if (!isStoredRemotePeer(peers[i])) count++;
  }
  return count;
}

static void deleteHoodBonds() {
  ble_addr_t peers[MYNEWT_VAL(BLE_STORE_MAX_BONDS)];
  int n = 0;
  if (ble_store_util_bonded_peers(peers, &n, MYNEWT_VAL(BLE_STORE_MAX_BONDS)) != 0) return;
  for (int i = 0; i < n; i++) {
    if (isStoredRemotePeer(peers[i])) continue;
    ble_store_util_delete_peer(&peers[i]);
  }
  if (deviceConnected && hoodConnHandle != BLE_HS_CONN_HANDLE_NONE) {
    ble_gap_terminate(hoodConnHandle, BLE_ERR_REM_USER_CONN_TERM);
  } else {
    lastAdvReassert = 0;
  }
}
#endif

static int bfb5GapEvent(ble_gap_event* event, void* arg) {
  ble_gap_conn_desc desc;
  switch (event->type) {
    case BLE_GAP_EVENT_CONNECT:
      advBurst = false;
      if (event->connect.status != 0) {
        logGapStatus("Connect failed", event->connect.status);
        lastAdvReassert = 0;
        break;
      }
      if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0) {
        ble_addr_t expected;
        if (!pairingMode && getBondedHood(&expected) &&
            ble_addr_cmp(&desc.peer_id_addr, &expected) != 0) {
          Log.printf("[BLE] Rejecting unbonded peer %s (not in pairing mode)\n",
                     NimBLEAddress(desc.peer_ota_addr).toString().c_str());
          ble_gap_terminate(event->connect.conn_handle, BLE_ERR_REM_USER_CONN_TERM);
          break;
        }
      }
      connectedAt = millis();
      connParamTries = 0;
      keySubscribed = false;
      portENTER_CRITICAL(&statusMux);
      hoodConnHandle = event->connect.conn_handle;
      deviceConnected = true;
      connGuardNew = true;  // set last so loop() never sees it before deviceConnected
      portEXIT_CRITICAL(&statusMux);
      Log.println("[BLE] Hood connected!");
#if BLE_SUPERVISION_TIMEOUT
      // Request right away: the 2018 hood starts with a 500 ms supervision timeout.
      connParamTries = 1;
      requestLongerSupervisionTimeout();
#endif
      if (ble_gap_conn_find(event->connect.conn_handle, &desc) == 0) {
        Log.printf("[BLE] Peer %s, encrypted=%d bonded=%d\n",
                   NimBLEAddress(desc.peer_ota_addr).toString().c_str(),
                   desc.sec_state.encrypted, desc.sec_state.bonded);
        logConnParams("Conn params", desc);
      }
      break;

    case BLE_GAP_EVENT_DISCONNECT:
      logGapStatus("Disconnect", event->disconnect.reason);
      portENTER_CRITICAL(&statusMux);
      if (event->disconnect.conn.conn_handle == hoodConnHandle) {
        deviceConnected = false;
        keySubscribed = false;
        hoodConnHandle = BLE_HS_CONN_HANDLE_NONE;
        connGuardNew = false;
        lastBurstAt = 0;
      }
      portEXIT_CRITICAL(&statusMux);
      lastAdvReassert = 0;
      break;

    case BLE_GAP_EVENT_ENC_CHANGE:
      if (event->enc_change.status != 0) {
        logGapStatus("Encryption failed", event->enc_change.status);
      } else if (ble_gap_conn_find(event->enc_change.conn_handle, &desc) == 0) {
        Log.printf("[BLE] Encrypted: bonded=%d, key size %u\n",
                   desc.sec_state.bonded, desc.sec_state.key_size);
        raisePayloadTimeout = true;
        if (desc.sec_state.bonded && pairingMode) {
          // Keep only the newly paired hood bond so directed reconnects target it.
          pruneOtherBonds(desc.peer_id_addr);
          pairingMode = false;
          Log.println("[BLE] Pairing complete, leaving pairing mode");
        }
      }
      break;

    case BLE_GAP_EVENT_REPEAT_PAIRING:
      if (ble_gap_conn_find(event->repeat_pairing.conn_handle, &desc) == 0) {
        Log.println("[BLE] Hood pairing again, replacing old bond");
        ble_store_util_delete_peer(&desc.peer_id_addr);
      }
      return BLE_GAP_REPEAT_PAIRING_RETRY;

    case BLE_GAP_EVENT_SUBSCRIBE:
      Log.printf("[BLE] Subscribe handle 0x%02X: notify=%d indicate=%d\n",
                 event->subscribe.attr_handle, event->subscribe.cur_notify,
                 event->subscribe.cur_indicate);
      if (event->subscribe.attr_handle == keyInValHandle) {
        keySubscribed = event->subscribe.cur_notify;
      }
      break;

    case BLE_GAP_EVENT_CONN_UPDATE:
      if (event->conn_update.status != 0) {
        logGapStatus("Conn update rejected", event->conn_update.status);
      } else if (ble_gap_conn_find(event->conn_update.conn_handle, &desc) == 0) {
        logConnParams("Conn params now", desc);
      }
      break;

    case BLE_GAP_EVENT_ADV_COMPLETE:
      advBurst = false;
      lastAdvReassert = 0;
      break;

    default:
      break;
  }
  return 0;
}

void startAdvertising() {
  if (!ble_hs_synced()) return;
  if (ble_gap_adv_active()) ble_gap_adv_stop();

  ble_addr_t peer;
  bool hasBond = getBondedHood(&peer);
  // Advertise in pairing mode when explicitly requested or while no bond exists.
  bool pairing = pairingMode || !hasBond;

  advBurst = false;
  if (!pairing && hasBond &&
      (burstRequested || lastBurstAt == 0 || millis() - lastBurstAt >= ADV_BURST_PERIOD_MS)) {
#if ENABLE_REMOTE_BRIDGE
    // Pause central scanning before high-duty directed advertising; overlapping
    // the two can stall the ESP32 BLE scanner.
    rlink::stopScan();
#endif
    ble_gap_adv_params hp = {};
    hp.conn_mode = BLE_GAP_CONN_MODE_DIR;
    hp.disc_mode = BLE_GAP_DISC_MODE_NON;
    hp.high_duty_cycle = 1;  // <= 3.75 ms interval, controller stops after 1.28 s
    // Set before ble_gap_adv_start so a fast CONNECT/ADV_COMPLETE on Core 0
    // cannot clear advBurst before Core 1 sets it.
    advBurst = true;
    int hrc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, &peer, BLE_HS_FOREVER, &hp, bfb5GapEvent, nullptr);
    lastBurstAt = millis();
    if (lastBurstAt == 0) lastBurstAt = 1;
    burstRequested = false;
    if (hrc == 0) {
      advertisingPairing = false;
      Log.println("[BLE] High-duty directed call to hood (1.28 s)");
      return;
    }
    advBurst = false;
    Log.printf("[BLE] High-duty directed call failed, rc=%d\n", hrc);
  }

  uint8_t adv[sizeof(bfb5::ADV_TEMPLATE)];
  uint8_t advLen = 0;
  bfb5::buildAdvData(pairing, adv, &advLen);

  int rc = ble_gap_adv_set_data(adv, advLen);
  if (rc != 0) {
    Log.printf("[BLE] Setting advertising data failed, rc=%d\n", rc);
    return;
  }
  rc = ble_gap_adv_rsp_set_data(bfb5::SCAN_RSP, sizeof(bfb5::SCAN_RSP));
  if (rc != 0) {
    Log.printf("[BLE] Setting scan response failed, rc=%d\n", rc);
  }

  ble_gap_adv_params params = {};
  params.conn_mode = BLE_GAP_CONN_MODE_UND;
  params.disc_mode = pairing ? BLE_GAP_DISC_MODE_LTD : BLE_GAP_DISC_MODE_NON;
  params.itvl_min = 0x20;
  params.itvl_max = 0x40;

  rc = ble_gap_adv_start(BLE_OWN_ADDR_PUBLIC, nullptr, BLE_HS_FOREVER, &params, bfb5GapEvent, nullptr);
  if (rc == 0) {
    advertisingPairing = pairing;
    if (pairing) Log.println("[BLE] Advertising started (pairing mode)");
  } else {
    Log.printf("[BLE] Advertising start failed, rc=%d\n", rc);
  }
}

void enterPairingMode() {
  pairingMode = true;
  pairingUntil = millis() + PAIRING_MODE_MS;
  Log.printf("[BLE] Pairing mode for %u s\n",
             (unsigned)(PAIRING_MODE_MS / 1000));
  // Keep any existing bond until a new hood completes pairing so a timed-out
  // pairing window cleanly returns to the previous hood.
  if (deviceConnected && hoodConnHandle != BLE_HS_CONN_HANDLE_NONE) {
    ble_gap_terminate(hoodConnHandle, BLE_ERR_REM_USER_CONN_TERM);
  } else {
    startAdvertising();
  }
}

static bool notifyKeyReport(const uint8_t report[bfb5::KEY_REPORT_LEN]) {
  if (hoodConnHandle == BLE_HS_CONN_HANDLE_NONE) return false;
  portENTER_CRITICAL(&statusMux);
  memcpy(keyInValue, report, bfb5::KEY_REPORT_LEN);
  portEXIT_CRITICAL(&statusMux);
  os_mbuf* om = ble_hs_mbuf_from_flat(report, bfb5::KEY_REPORT_LEN);
  if (!om) return false;
  int rc = ble_gatts_notify_custom(hoodConnHandle, keyInValHandle, om);
  if (rc != 0) {
    Log.printf("[BTN] Notify failed, rc=%d\n", rc);
    return false;
  }
  return true;
}

#if ENABLE_REMOTE_BRIDGE
static bool remoteKeyDown = false;
static bool remoteReleaseNeeded = false;

struct RemoteKeyEvent {
  uint8_t code;
  bool sent;
};
#define REMOTE_KEY_QUEUE_SIZE 8
static RemoteKeyEvent remoteKeyQueue[REMOTE_KEY_QUEUE_SIZE];
static volatile uint8_t remoteKeyHead = 0;
static volatile uint8_t remoteKeyTail = 0;

// Called in the NimBLE host task for every 8-byte key report from the physical
// 751A remote. Forwards immediately while the hood link is ready so long
// presses and key combinations behave identically to direct pairing.
static void forwardRemoteKey(const uint8_t* report, uint16_t len) {
  if (len != bfb5::KEY_REPORT_LEN) return;
  bool sent = false;
  if (deviceConnected && keySubscribed && hoodConnHandle != BLE_HS_CONN_HANDLE_NONE) {
    sent = notifyKeyReport(report);
  }
  bool pressed = false;
  for (uint16_t i = 2; i < len; i++) pressed |= report[i] != 0;

  portENTER_CRITICAL(&statusMux);
  if (pressed) {
    if (sent) {
      remoteKeyDown = true;
      remoteReleaseNeeded = false;
    }
  } else if (remoteKeyDown) {
    if (sent) {
      remoteKeyDown = false;
      remoteReleaseNeeded = false;
    } else {
      // Release notification failed (e.g. mbuf exhaustion); retry from loop().
      remoteReleaseNeeded = true;
    }
  }
  uint8_t next = (remoteKeyHead + 1) % REMOTE_KEY_QUEUE_SIZE;
  if (next != remoteKeyTail) {
    remoteKeyQueue[remoteKeyHead] = {report[2], sent};
    remoteKeyHead = next;
  }
  portEXIT_CRITICAL(&statusMux);
}

static void processRemoteKeys() {
  while (true) {
    RemoteKeyEvent ev;
    portENTER_CRITICAL(&statusMux);
    if (remoteKeyHead == remoteKeyTail) {
      portEXIT_CRITICAL(&statusMux);
      return;
    }
    ev = remoteKeyQueue[remoteKeyTail];
    remoteKeyTail = (remoteKeyTail + 1) % REMOTE_KEY_QUEUE_SIZE;
    portEXIT_CRITICAL(&statusMux);

    if (ev.code == 0) continue;  // key release
    if (ev.sent) {
      Log.printf("[FB] Forwarded key 0x%02X to hood\n", ev.code);
    } else {
      char name[16];
      snprintf(name, sizeof(name), "FB 0x%02X", ev.code);
      queueButton(ev.code, name);
    }
  }
}

static void publishRemoteState(bool force) {
  static int8_t lastConn = -1;
  static int lastBattery = -2;
  static int8_t lastEnabled = -1;
  int8_t conn = rlink::ready() ? 1 : 0;
  int battery = rlink::battery();
  int8_t en = rlink::enabled() ? 1 : 0;
  if (!force && conn == lastConn && battery == lastBattery && en == lastEnabled) return;
  if (!mqtt.connected()) return;
  char json[96];
  if (battery >= 0) {
    snprintf(json, sizeof(json),
             "{\"conn\":\"%s\",\"battery\":%d,\"enabled\":\"%s\"}",
             conn ? "ON" : "OFF", battery, en ? "ON" : "OFF");
  } else {
    snprintf(json, sizeof(json),
             "{\"conn\":\"%s\",\"battery\":null,\"enabled\":\"%s\"}",
             conn ? "ON" : "OFF", en ? "ON" : "OFF");
  }
  if (mqtt.publish(MQTT_REMOTE_STATE, json, true)) {
    lastConn = conn;
    lastBattery = battery;
    lastEnabled = en;
  }
}
#endif
#endif

// ============================================================================
// Send Button Press/Release via BLE
// ============================================================================
bool sendButton(uint8_t code, const char* name, uint16_t holdMs) {
#if !REMOTE_IS_HID_751A
  if (!deviceConnected || !pNotifyChar) {
    Log.printf("[BTN] Cannot send %s - not connected\n", name);
    return false;
  }

  Log.printf("[BTN] Sending: %s (0x%02X), holding %u ms\n", name, code, holdMs);

  uint8_t press[] = {code, 0x00};
  pNotifyChar->setValue(press, 2);
  pNotifyChar->notify();
#else
  if (!deviceConnected || !keySubscribed) {
    Log.printf("[BTN] Cannot send %s - not ready (connected=%d, subscribed=%d)\n",
               name, (int)deviceConnected, (int)keySubscribed);
    return false;
  }

  Log.printf("[BTN] Sending: %s (0x%02X), holding %u ms\n", name, code, holdMs);

  uint8_t pressReport[bfb5::KEY_REPORT_LEN];
  bfb5::buildKeyReport(code, pressReport);
  if (!notifyKeyReport(pressReport)) {
    return false;
  }
#endif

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

#if !REMOTE_IS_HID_751A
  uint8_t release[] = {0x00, 0x00};
  pNotifyChar->setValue(release, 2);
  pNotifyChar->notify();
#else
  bool skipRelease = false;
#if ENABLE_REMOTE_BRIDGE
  portENTER_CRITICAL(&statusMux);
  skipRelease = remoteKeyDown;
  portEXIT_CRITICAL(&statusMux);
#endif
  if (!skipRelease) {
    uint8_t releaseReport[bfb5::KEY_REPORT_LEN] = {0};
    notifyKeyReport(releaseReport);
  }
#endif
  return true;
}

// ============================================================================
// Command Queue (space out BLE commands for reliability)
// ============================================================================
bool queueButton(uint8_t code, const char* name, uint16_t holdMs) {
  int next = (cmdQueueHead + 1) % CMD_QUEUE_SIZE;
  if (next == cmdQueueTail) {
    Log.printf("[CMD] Queue full, dropping: %s\n", name);
    return false;
  }
#if REMOTE_IS_HID_751A
  if (!deviceConnected) {
    burstRequested = true;
    lastAdvReassert = 0;  // wake the hood on the next loop() tick
  }
#endif
  cmdQueue[cmdQueueHead].code = code;
  strncpy(cmdQueue[cmdQueueHead].name, name, sizeof(cmdQueue[cmdQueueHead].name) - 1);
  cmdQueue[cmdQueueHead].name[sizeof(cmdQueue[cmdQueueHead].name) - 1] = '\0';
  cmdQueue[cmdQueueHead].holdMs = holdMs;
  cmdQueue[cmdQueueHead].queuedAt = millis();
  cmdQueueHead = next;
  int pending = (cmdQueueHead - cmdQueueTail + CMD_QUEUE_SIZE) % CMD_QUEUE_SIZE;
  Log.printf("[CMD] Queued: %s (0x%02X), pending: %d\n", name, code, pending);
  return true;
}

void processCmdQueue() {
  if (cmdQueueHead == cmdQueueTail) return;  // empty
#if !REMOTE_IS_HID_751A
  if (!deviceConnected || !pNotifyChar) return;
#else
  unsigned long now = millis();
  // Drop stale entries so a command queued while the hood is powered off never
  // fires unexpectedly hours later on the next connect.
  while (cmdQueueHead != cmdQueueTail &&
         now - cmdQueue[cmdQueueTail].queuedAt > CMD_MAX_AGE_MS) {
    Log.printf("[CMD] Dropped stale command: %s\n", cmdQueue[cmdQueueTail].name);
    cmdQueueTail = (cmdQueueTail + 1) % CMD_QUEUE_SIZE;
  }
  if (cmdQueueHead == cmdQueueTail) return;
  if (!deviceConnected || !keySubscribed) return;
#if ENABLE_REMOTE_BRIDGE
  portENTER_CRITICAL(&statusMux);
  bool held = remoteKeyDown || remoteReleaseNeeded;
  portEXIT_CRITICAL(&statusMux);
  if (held) return;  // do not overwrite a held physical remote key
#endif
#endif

  unsigned long sendNow = millis();
  if (sendNow - lastCmdSent < CMD_DELAY_MS) return;  // wait between commands

  CmdEntry& cmd = cmdQueue[cmdQueueTail];
  if (sendButton(cmd.code, cmd.name, cmd.holdMs)) {
    cmdQueueTail = (cmdQueueTail + 1) % CMD_QUEUE_SIZE;
  }
  lastCmdSent = millis();  // after sendButton (or failed attempt backoff)
}

// ============================================================================
// Hood Status Processing
// ============================================================================
// `pendingStatus` is a single slot the NimBLE task overwrites, so a frame is
// lost unless this runs between two of them. Called from loop() and from
// sendButton() while a button is held down.
void processHoodStatus() {
  uint8_t statusSnap[berbel::STATUS_MAX_LEN];
  size_t statusLen = 0;

  portENTER_CRITICAL(&statusMux);
  if (!newStatusReceived) {
    portEXIT_CRITICAL(&statusMux);
    return;
  }
  statusLen = pendingStatusLen;
  if (statusLen > sizeof(statusSnap)) statusLen = sizeof(statusSnap);
  memcpy(statusSnap, pendingStatus, statusLen);
  newStatusReceived = false;
  portEXIT_CRITICAL(&statusMux);

#if !REMOTE_IS_HID_751A
  // Skip the sync packet (all 0x11) entirely
  if (berbel::isSyncPacket(statusSnap)) {
    Log.println("[HOOD] Sync packet ignored");
    return;
  }

  hoodStateValid = true;
  hood.rawLen = statusLen;
  memcpy(hood.raw, statusSnap, hood.rawLen);

  berbel::DecodedStatus status = berbel::decodeHoodStatus(hood.raw, hood.rawLen);
  hood.lightUp   = status.lightUp;
  hood.lightDown = status.lightDown;
#if HOOD_HAS_CEILING_LIGHT
  hood.lightCeiling = status.lightCeiling;
#endif
#if REMOTE_HAS_MOTION_LIGHTS
  hood.motionLights = status.motionLights;
#endif
  hood.fanSpeed  = status.fanSpeed;
  hood.nachlauf  = status.nachlauf;

#if HOOD_HAS_LIFT
  berbel::CoverResult cover = berbel::nextCoverState(
    hood.coverState, hood.position, status.movingUp, status.movingDown);
  hood.coverState = cover.state;
  hood.position = cover.position;
#endif
#else
  if (statusLen != bfb5::LED_REPORT_LEN) {
    Log.printf("[HOOD] Unexpected LED report length (%u), ignored\n",
               (unsigned)statusLen);
    return;
  }
  bool lampTest = bfb5::isLampTest(statusSnap);
#if ENABLE_REMOTE_BRIDGE
  // Forward LED reports (including the AA AA AA lamp test) to the physical
  // remote so its key LEDs mirror the hood, caching only real status frames.
  rlink::sendLeds(statusSnap, !lampTest);
#endif
  if (lampTest) {
    Log.println("[HOOD] Lamp test ignored");
    return;
  }

  hoodStateValid = true;
  hood.rawLen = bfb5::LED_REPORT_LEN;
  memcpy(hood.raw, statusSnap, bfb5::LED_REPORT_LEN);

  bfb5::DecodedLeds status = bfb5::decodeLeds(hood.raw);
  hood.lightUp   = status.lightUp;
  hood.lightDown = status.lightDown;
  hood.fanSpeed  = status.fanSpeed;
  hood.nachlauf  = status.nachlauf;

#if HOOD_HAS_LIFT
  berbel::CoverResult cover = bfb5::nextLiftState(
    hood.coverState, hood.position, status.liftUp, status.liftDown);
  hood.coverState = cover.state;
  hood.position = cover.position;
#endif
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
#if REMOTE_HAS_MOTION_LIGHTS
    "\"motion_lights\":\"%s\","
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
#if REMOTE_HAS_MOTION_LIGHTS
    hood.motionLights ? "ON" : "OFF",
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
    "homeassistant/button/berbel_hood/motion_lights/config",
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
    "homeassistant/light/berbel_hood/motion_lights/config",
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
#if !REMOTE_IS_HID_751A
    "homeassistant/button/berbel_hood/pair/config",
#endif
#if !ENABLE_REMOTE_BRIDGE
    "homeassistant/binary_sensor/berbel_hood/remote_connected/config",
    "homeassistant/sensor/berbel_hood/remote_battery/config",
    "homeassistant/button/berbel_hood/remote_pair/config",
    "homeassistant/switch/berbel_hood/remote_enable/config",
    MQTT_REMOTE_STATE,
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
  // Motion-Lights. The first key toggles them, and the hood reports whether they
  // run. The second steps to the next one. No status field is known for that, so
  // it stays a button.
  publishDiscoveryMsg(
    "homeassistant/light/berbel_hood/motion_lights/config",
    "\"name\":\"Motion-Lights\","
    "\"uniq_id\":\"berbel_motion_lights\","
    "\"stat_t\":\"" MQTT_STATE "\","
    "\"cmd_t\":\"" MQTT_CMD_MOTION_LIGHTS "\","
    "\"stat_val_tpl\":\"{{ value_json.motion_lights }}\","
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

#if REMOTE_IS_HID_751A
  // Pairing mode trigger (the 2018 hood pairs on power-up via circuit breaker)
  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/pair/config",
    "\"name\":\"Haube koppeln\","
    "\"uniq_id\":\"berbel_pair\","
    "\"cmd_t\":\"" MQTT_CMD_PAIR "\","
    "\"ent_cat\":\"config\","
    "\"ic\":\"mdi:bluetooth-connect\""
  );
#endif

#if ENABLE_REMOTE_BRIDGE
  publishDiscoveryMsg(
    "homeassistant/binary_sensor/berbel_hood/remote_connected/config",
    "\"name\":\"Original-FB verbunden\","
    "\"uniq_id\":\"berbel_remote_connected\","
    "\"stat_t\":\"" MQTT_REMOTE_STATE "\","
    "\"val_tpl\":\"{{ value_json.conn }}\","
    "\"dev_cla\":\"connectivity\","
    "\"ent_cat\":\"diagnostic\""
  );

  publishDiscoveryMsg(
    "homeassistant/sensor/berbel_hood/remote_battery/config",
    "\"name\":\"Original-FB Akku\","
    "\"uniq_id\":\"berbel_remote_battery\","
    "\"stat_t\":\"" MQTT_REMOTE_STATE "\","
    "\"val_tpl\":\"{{ value_json.battery }}\","
    "\"dev_cla\":\"battery\","
    "\"unit_of_meas\":\"%\","
    "\"ent_cat\":\"diagnostic\""
  );

  publishDiscoveryMsg(
    "homeassistant/button/berbel_hood/remote_pair/config",
    "\"name\":\"Original-FB koppeln\","
    "\"uniq_id\":\"berbel_remote_pair\","
    "\"cmd_t\":\"" MQTT_CMD_REMOTE_PAIR "\","
    "\"ent_cat\":\"config\","
    "\"ic\":\"mdi:remote\""
  );

  publishDiscoveryMsg(
    "homeassistant/switch/berbel_hood/remote_enable/config",
    "\"name\":\"Original-FB Bridge\","
    "\"uniq_id\":\"berbel_remote_enable\","
    "\"stat_t\":\"" MQTT_REMOTE_STATE "\","
    "\"val_tpl\":\"{{ value_json.enabled }}\","
    "\"cmd_t\":\"" MQTT_CMD_REMOTE_ENABLE "\","
    "\"ent_cat\":\"config\","
    "\"ic\":\"mdi:remote\""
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
#if REMOTE_IS_HID_751A
    size_t len = berbel::parseStatusRaw(val, hood.raw, sizeof(hood.raw), bfb5::LED_REPORT_LEN);
#else
    size_t len = berbel::parseStatusRaw(val, hood.raw, sizeof(hood.raw));
#endif
    if (len > 0) {
      hood.rawLen = len;
#if REMOTE_HAS_MOTION_LIGHTS
      // From the frame, not from the motion_lights key: a state retained by a
      // build without that key still carries the bit here.
      hood.motionLights = berbel::decodeHoodStatus(hood.raw, len).motionLights;
#endif
    }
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
  // Motion-Lights - TOGGLE: check state before sending. Only ON and OFF name a
  // state to check against. Any other payload, such as PRESS, is a plain key
  // press, which keeps clients working that use this topic as a button.
  else if (t == MQTT_CMD_MOTION_LIGHTS) {
    bool wantOn = (strcmp(msg, "ON") == 0);
    bool wantOff = (strcmp(msg, "OFF") == 0);
    if ((wantOn && hood.motionLights) || (wantOff && !hood.motionLights)) {
      Log.printf("[MQTT] Motion-Lights already %s, skipping\n", msg);
      return;
    }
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
#if REMOTE_IS_HID_751A
    // On the 751A, F8 (KEY_NACHLAUF) does not cancel an active afterrun; only
    // Power ends it (verified on 2018 Skyline Edge).
    if (!wantOn) {
      queueButton(BTN_POWER, "Power Off");
      return;
    }
#endif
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
#if ENABLE_REMOTE_BRIDGE
    publishRemoteState(true);
#endif
  }
#if REMOTE_IS_HID_751A
  else if (t == MQTT_CMD_PAIR) {
    enterPairingMode();
  }
#endif
#if ENABLE_REMOTE_BRIDGE
  else if (t == MQTT_CMD_REMOTE_PAIR) {
    rlink::startPairing();
  }
  else if (t == MQTT_CMD_REMOTE_ENABLE) {
    rlink::setEnabled(strcmp(msg, "ON") == 0);
    publishRemoteState(true);
  }
#endif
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
static void startWiFiSta() {
  WiFi.mode(WIFI_STA);
  WiFi.setHostname("berbel-remote");
  WiFi.begin(WIFI_SSID, WIFI_PASS);
}

void setupWiFi() {
  Log.printf("[WiFi] Connecting to %s...\n", WIFI_SSID);
  startWiFiSta();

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
#if REMOTE_IS_HID_751A
    mqtt.subscribe(MQTT_CMD_PAIR);
#endif
#if ENABLE_REMOTE_BRIDGE
    mqtt.subscribe(MQTT_CMD_REMOTE_PAIR);
    mqtt.subscribe(MQTT_CMD_REMOTE_ENABLE);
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
#if ENABLE_REMOTE_BRIDGE
    publishRemoteState(true);
#endif
  } else {
    Log.printf("[MQTT] Failed, rc=%d\n", mqtt.state());
  }
}

#if ENABLE_WEB_UI
// ============================================================================
// Optional Web UI (http://<ip>/)
// ============================================================================
WebServer web(80);
bool webRoutesReady = false;
bool webStarted = false;
static bool webUpdateOk = false;

static bool requireWebPostHeader() {
  if (web.header("X-Requested-With") == "1") return true;
  web.send(403, "text/plain", "Missing X-Requested-With header");
  return false;
}

static void jsonEscape(String& out, const char* s) {
  out += '"';
  for (; *s; s++) {
    char c = *s;
    if (c == '"' || c == '\\') { out += '\\'; out += c; }
    else if ((uint8_t)c < 0x20) { char b[8]; snprintf(b, sizeof(b), "\\u%04x", c); out += b; }
    else out += c;
  }
  out += '"';
}

static void webState() {
  String j;
  j.reserve(1024);
  j += "{\"profile\":"; jsonEscape(j, REMOTE_NAME);
  j += ",\"is_bfb5\":"; j += REMOTE_IS_HID_751A ? "true" : "false";
  j += ",\"ble\":"; j += deviceConnected ? "true" : "false";
  j += ",\"fan\":"; jsonEscape(j, berbel::fanPresetName(hood.fanSpeed));
  j += ",\"light_up\":"; j += hood.lightUp ? "true" : "false";
  j += ",\"light_down\":"; j += hood.lightDown ? "true" : "false";
  j += ",\"nachlauf\":"; j += hood.nachlauf ? "true" : "false";
#if HOOD_HAS_LIFT
  j += ",\"lift\":"; jsonEscape(j, hood.position);
#else
  j += ",\"lift\":\"-\"";
#endif
  j += ",\"mqtt\":"; j += mqtt.connected() ? "true" : "false";
  j += ",\"wifi_rssi\":"; j += WiFi.RSSI();
  j += ",\"ip\":"; jsonEscape(j, WiFi.localIP().toString().c_str());
  j += ",\"uptime\":"; j += millis() / 1000;
  j += ",\"heap\":"; j += esp_get_free_heap_size();
#if REMOTE_IS_HID_751A
  j += ",\"pairing\":"; j += pairingMode ? "true" : "false";
  j += ",\"bonds\":"; j += countHoodBonds();
  char rawHex[bfb5::LED_REPORT_LEN * 3 + 1] = "";
  bool hasValidLeds = hoodStateValid && hood.rawLen == bfb5::LED_REPORT_LEN;
  if (hasValidLeds) {
    berbel::formatStatusRaw(hood.raw, bfb5::LED_REPORT_LEN, rawHex, sizeof(rawHex));
  }
  j += ",\"raw\":"; jsonEscape(j, rawHex);
  j += ",\"leds\":[";
  for (uint8_t i = 0; i < bfb5::LED_COUNT; i++) {
    uint8_t st = hasValidLeds ? bfb5::ledField(hood.raw, i) : 1;  // 1 = HID Indicator Off
    if (i) j += ',';
    j += st;
  }
  j += "]";
#endif
#if ENABLE_REMOTE_BRIDGE
  rlink::appendJson(j);
#endif
  j += "}";
  web.send(200, "application/json", j);
}

static void webLog() {
  uint32_t since = web.hasArg("since") ? strtoul(web.arg("since").c_str(), nullptr, 10) : 0;
  uint32_t seq = webLogSeq;
  if (since > seq) since = 0;
  if (seq - since > WEB_LOG_LINES) since = seq - WEB_LOG_LINES;
  String j;
  j.reserve(4096);
  j += "{\"seq\":"; j += seq; j += ",\"lines\":[";
  char line[WEB_LOG_LEN];
  for (uint32_t i = since; i < seq; i++) {
    portENTER_CRITICAL(&logMux);
    memcpy(line, webLogLines[i % WEB_LOG_LINES], WEB_LOG_LEN);
    portEXIT_CRITICAL(&logMux);
    line[WEB_LOG_LEN - 1] = '\0';
    if (i != since) j += ',';
    jsonEscape(j, line);
  }
  j += "]}";
  web.send(200, "application/json", j);
}

static void webKey() {
  if (!requireWebPostHeader()) return;
  long code = web.hasArg("c") ? strtol(web.arg("c").c_str(), nullptr, 16) : 0;
  long hold = web.hasArg("hold") ? web.arg("hold").toInt() : BTN_HOLD_MS;
  if (code < 1 || code > 0xFF || hold < 1 || hold > BTN_HOLD_MAX_MS) {
    web.send(400, "text/plain", "Invalid key code or hold time");
    return;
  }
#if !REMOTE_IS_HID_751A
  if (!deviceConnected) {
    web.send(409, "text/plain", "Hood not connected");
    return;
  }
#endif
  char name[16];
  snprintf(name, sizeof(name), "Web 0x%02lX", code);
  if (!queueButton((uint8_t)code, name, (uint16_t)hold)) {
    web.send(503, "text/plain", "Command queue full");
    return;
  }
  char reply[48];
  snprintf(reply, sizeof(reply), "Queued 0x%02lX (%ld ms)", code, hold);
  web.send(200, "text/plain", reply);
}

static void setupWebRoutes() {
  if (webRoutesReady) return;
  const char* headerKeys[] = {"X-Requested-With"};
  web.collectHeaders(headerKeys, 1);
  web.on("/", HTTP_GET, []() { web.send_P(200, "text/html", INDEX_HTML); });
  web.on("/api/state", HTTP_GET, webState);
  web.on("/api/log", HTTP_GET, webLog);
  web.on("/api/key", HTTP_POST, webKey);
#if REMOTE_IS_HID_751A
  web.on("/api/pairing", HTTP_POST, []() {
    if (!requireWebPostHeader()) return;
    enterPairingMode();
    web.send(200, "text/plain", "Pairing mode started (2 min)");
  });
  web.on("/api/unpair", HTTP_POST, []() {
    if (!requireWebPostHeader()) return;
    deleteHoodBonds();
    web.send(200, "text/plain", "Hood bond cleared");
  });
#endif
#if ENABLE_REMOTE_BRIDGE
  web.on("/api/fb", HTTP_POST, []() {
    if (!requireWebPostHeader()) return;
    if (web.hasArg("pair")) {
      rlink::startPairing();
      web.send(200, "text/plain", "Scanning 2 min for remote (hold \"1\" + \"P\" > 3 s)");
    } else if (web.hasArg("unpair")) {
      rlink::unpair();
      publishRemoteState(true);
      web.send(200, "text/plain", "Remote bond cleared");
    } else if (web.hasArg("on")) {
      rlink::setEnabled(web.arg("on") == "1");
      publishRemoteState(true);
      web.send(200, "text/plain", rlink::enabled() ? "Remote bridge enabled" : "Remote bridge disabled");
    } else if (web.hasArg("mode")) {
      long m = web.arg("mode").toInt();
      long win = web.hasArg("win") ? web.arg("win").toInt() : 30;
      long itvl = web.hasArg("itvl") ? web.arg("itvl").toInt() : 150;
      if (m < 0 || m > 1 || win < 3 || itvl < win || itvl > 10000) {
        web.send(400, "text/plain", "Invalid scan parameters (mode 0/1, 3 <= win <= itvl <= 10000)");
        return;
      }
      rlink::setScan((uint8_t)m, (uint16_t)win, (uint16_t)itvl);
      web.send(200, "text/plain", "Scan parameters updated");
    } else {
      web.send(400, "text/plain", "Specify pair, unpair, on, or mode");
    }
  });
#endif
  web.on("/api/update", HTTP_POST, []() {
    if (!requireWebPostHeader()) return;
    bool ok = webUpdateOk && web.upload().totalSize > 0;
    webUpdateOk = false;
    if (!ok || Update.hasError()) {
      esp_coex_preference_set(ESP_COEX_PREFER_BT);
      if (Update.hasError()) {
        web.send(500, "text/plain", String("Update failed: ") + Update.errorString());
      } else {
        web.send(400, "text/plain", "No firmware uploaded");
      }
    } else {
      web.send(200, "text/plain", "Update OK - rebooting...");
      delay(300);
      ESP.restart();
    }
  }, []() {
    if (web.header("X-Requested-With") != "1") return;
    HTTPUpload& up = web.upload();
    if (up.status == UPLOAD_FILE_START) {
      webUpdateOk = false;
      Log.printf("[WEB] OTA upload start: %s\n", up.filename.c_str());
      esp_coex_preference_set(ESP_COEX_PREFER_WIFI);
      if (!Update.begin(UPDATE_SIZE_UNKNOWN)) {
        Log.printf("[WEB] Update.begin failed: %s\n", Update.errorString());
      }
    } else if (up.status == UPLOAD_FILE_WRITE) {
      if (Update.isRunning() && Update.write(up.buf, up.currentSize) != up.currentSize) {
        Log.printf("[WEB] Update.write failed: %s\n", Update.errorString());
      }
    } else if (up.status == UPLOAD_FILE_END) {
      if (Update.isRunning() && Update.end(true)) {
        webUpdateOk = true;
        Log.printf("[WEB] OTA upload finished (%u bytes)\n", up.totalSize);
      } else {
        Log.printf("[WEB] Update.end failed: %s\n", Update.errorString());
      }
    } else if (up.status == UPLOAD_FILE_ABORTED) {
      webUpdateOk = false;
      Update.abort();
      esp_coex_preference_set(ESP_COEX_PREFER_BT);
      Log.println("[WEB] OTA upload aborted");
    }
  });
  webRoutesReady = true;
}
#endif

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

#if !REMOTE_IS_HID_751A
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
#else
  Log.println("[MAC] Setting Texas Instruments OUI (751A)...");
  uint8_t factoryMac[6] = {0};
  esp_efuse_mac_get_default(factoryMac);
  uint8_t btMac[6] = {0xF0, 0x45, 0xDA, factoryMac[3], factoryMac[4], factoryMac[5]};
  // Base MAC is BT MAC minus 2 on ESP32.
  uint8_t baseMac[6];
  memcpy(baseMac, btMac, 6);
  baseMac[5] = (uint8_t)(btMac[5] - 2);
  esp_base_mac_addr_set(baseMac);

  Log.printf("[BLE] Emulating a %s remote\n", REMOTE_NAME);
  Log.println("[BLE] Initializing NimBLE...");
  NimBLEDevice::init(bfb5::DEVICE_NAME);

  // Set +9 dBm across all BLE power domains (DEFAULT alone does not reliably
  // cover advertising and active connections on all ESP32 revisions).
  NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_DEFAULT);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_ADV);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_SCAN);
  NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_CONN_HDL0);
#if ENABLE_REMOTE_BRIDGE
  NimBLEDevice::setPower(ESP_PWR_LVL_P9, ESP_BLE_PWR_TYPE_CONN_HDL1);
#endif

  // Security: Legacy Pairing, Just Works, bonding, LTK only (no IRK)
  NimBLEDevice::setSecurityAuth(BLE_SM_PAIR_AUTHREQ_BOND);
  NimBLEDevice::setSecurityIOCap(BLE_HS_IO_NO_INPUT_OUTPUT);
  NimBLEDevice::setSecurityInitKey(BLE_SM_PAIR_KEY_DIST_ENC);
  NimBLEDevice::setSecurityRespKey(BLE_SM_PAIR_KEY_DIST_ENC);

  memcpy(pnpIdValue, bfb5::PNP_ID, sizeof(pnpIdValue));
  memcpy(batteryRefValue, bfb5::BATTERY_REPORT_REF, sizeof(batteryRefValue));
  memcpy(hidInfoValue, bfb5::HID_INFO, sizeof(hidInfoValue));
  memcpy(reportMapValue, bfb5::REPORT_MAP, sizeof(reportMapValue));

  // Register GATT services directly so handles match the original 751A.
  int rc = ble_gatts_reset();
  if (rc == 0) {
    ble_svc_gap_init();
    ble_svc_gatt_init();
    ble_svc_gap_device_name_set(bfb5::DEVICE_NAME);
    ble_svc_gap_device_appearance_set(bfb5::APPEARANCE);
    rc = ble_gatts_count_cfg(bfb5GattSvcs);
  }
  if (rc == 0) rc = ble_gatts_add_svcs(bfb5GattSvcs);
  if (rc == 0) rc = ble_gatts_start();
  if (rc != 0) {
    Log.printf("[GATT] Registering 751A services failed, rc=%d - restarting\n", rc);
    delay(2000);
    ESP.restart();
  }

  Log.printf("[BLE] MAC: %s, TX power %d dBm, bonds: %d\n",
             NimBLEDevice::getAddress().toString().c_str(),
             NimBLEDevice::getPower(),
             NimBLEDevice::getNumBonds());
  auto checkHandle = [](const char* what, uint16_t actual, uint16_t expected) {
    if (actual != expected) {
      Log.printf("[GATT] WARNING %s handle 0x%02X != expected 0x%02X\n",
                 what, actual, expected);
    }
  };
  checkHandle("Battery Level", batteryValHandle, EXPECTED_BATTERY_HANDLE);
  checkHandle("Report Map", reportMapValHandle, EXPECTED_REPORT_MAP_HANDLE);
  checkHandle("Keyboard Input", keyInValHandle, EXPECTED_KEY_IN_HANDLE);
  checkHandle("LED Output", ledOutValHandle, EXPECTED_LED_OUT_HANDLE);
  checkHandle("Vendor Output", vendorOutValHandle, EXPECTED_VENDOR_OUT_HANDLE);
#if ENABLE_REMOTE_BRIDGE
  rlink::setup(Log, forwardRemoteKey);
#else
  loadLegacyRemoteAddr();
#endif
#endif

  // Start advertising with raw data
#if !REMOTE_IS_HID_751A
  startAdvertising();
  Log.println("[BLE] Services started, advertising...");
#endif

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

#if REMOTE_IS_HID_751A
  // Start BFB 5 advertising after setupWiFi() so the blocking WiFi connect
  // cannot overlap with the 2018 hood's initial 500 ms supervision timeout.
  startAdvertising();
  Log.println("[BLE] Services started, advertising...");
#endif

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
  unsigned long now = millis();

#if REMOTE_IS_HID_751A
  // --- Connection guard: briefly pause WiFi while the 2018 hood's 500 ms ---
  // --- supervision timeout is raised to 6 s and encryption completes.    ---
  // Trade-off: WiFi/MQTT/OTA drop for a few seconds on every BLE connect so
  // shared-antenna WiFi traffic cannot trip the hood's initial 500 ms timeout.
  static bool guardActive = false;
  static bool guardPausedWifi = false;
  static unsigned long guardSince = 0;
  static unsigned long guardSettledAt = 0;
  bool newConn = false;
  bool connectedNow = false;
  portENTER_CRITICAL(&statusMux);
  if (connGuardNew) {
    connGuardNew = false;
    newConn = true;
    connectedNow = deviceConnected;
  }
  portEXIT_CRITICAL(&statusMux);
  if (newConn && connectedNow) {
    guardActive = true;
    guardSince = now;
    guardSettledAt = 0;
    if (wifiStarted) {
      if (otaReady) {
        ArduinoOTA.end();
        otaReady = false;
      }
#if ENABLE_WEB_UI
      if (webStarted) {
        web.stop();
        webStarted = false;
      }
#endif
      // Close the TCP socket without an MQTT DISCONNECT packet so the broker
      // keeps the Last Will ("offline") active if WiFi fails to recover.
      wifiClient.stop();
      WiFi.disconnect(false);
      WiFi.mode(WIFI_OFF);
      wifiStarted = false;
      guardPausedWifi = true;
    }
  }
  if (guardActive) {
    bool done = !deviceConnected || now - guardSince > CONN_GUARD_MAX_MS;
#if BLE_SUPERVISION_TIMEOUT
    ble_gap_conn_desc desc;
    if (!done && guardSettledAt == 0 && hoodConnHandle != BLE_HS_CONN_HANDLE_NONE &&
        ble_gap_conn_find(hoodConnHandle, &desc) == 0 &&
        desc.supervision_timeout >= BLE_SUPERVISION_TIMEOUT) {
      guardSettledAt = now ? now : 1;
    }
#else
    if (!done && guardSettledAt == 0) guardSettledAt = now ? now : 1;
#endif
    if (guardSettledAt != 0 && now - guardSettledAt > CONN_GUARD_SETTLE_MS &&
        (keySubscribed || now - guardSince > 8000)) {
      done = true;
    }
    if (done) {
      guardActive = false;
      if (guardPausedWifi && !wifiStarted) {
        startWiFiSta();
        wifiStarted = true;
      }
      guardPausedWifi = false;
    }
  }

  // --- Pairing mode timeout ---
  if (pairingMode && (long)(now - pairingUntil) >= 0) {
    pairingMode = false;
    lastAdvReassert = 0;
    Log.println("[BLE] Pairing mode expired");
  }

  // --- Authenticated payload timeout (prevents HCI 0x22 on encrypted idle link) ---
  if (raisePayloadTimeout) {
    raisePayloadTimeout = false;
    if (deviceConnected && hoodConnHandle != BLE_HS_CONN_HANDLE_NONE) {
      writeAuthPayloadTimeout(hoodConnHandle, 0xFFFF);
    }
  }

#if BLE_KEEPALIVE_MS
  // --- Keep-alive: the 2018 hood closes the link after ~100 s of idle ---
  static unsigned long lastKeepAlive = 0;
  bool keyHeld = false;
#if ENABLE_REMOTE_BRIDGE
  portENTER_CRITICAL(&statusMux);
  keyHeld = remoteKeyDown || remoteReleaseNeeded;
  portEXIT_CRITICAL(&statusMux);
#endif
  if (!deviceConnected || !keySubscribed || keyHeld) {
    lastKeepAlive = now;
  } else if (now - lastKeepAlive >= BLE_KEEPALIVE_MS && cmdQueueHead == cmdQueueTail) {
    lastKeepAlive = now;
    uint8_t zeroReport[bfb5::KEY_REPORT_LEN] = {0};
    notifyKeyReport(zeroReport);
  }
#endif
#endif

  // --- Heap monitoring (every 30s) ---
  static unsigned long lastHeapLog = 0;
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

  // --- OTA & optional Web UI ---
  if (wifiStarted && WiFi.status() == WL_CONNECTED) {
    if (!otaReady) {
      ArduinoOTA.begin();
      otaReady = true;
      Log.printf("[OTA] Ready (late init), IP: %s\n", WiFi.localIP().toString().c_str());
    }
    ArduinoOTA.handle();
#if ENABLE_WEB_UI
    if (!webStarted) {
      setupWebRoutes();
      web.begin();
      webStarted = true;
      Log.printf("[WEB] UI ready at http://%s/\n", WiFi.localIP().toString().c_str());
    }
    web.handleClient();
#endif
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
#if !REMOTE_IS_HID_751A
    if (!deviceConnected) {
      // Keep last known hood state across disconnects - the hood will
      // send a fresh status update after reconnecting (after sync packet).
      // Only flush pending commands since they can't be delivered anyway.
      cmdQueueHead = cmdQueueTail = 0;
    }
#endif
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
#if !REMOTE_IS_HID_751A
  if (!deviceConnected && now - lastAdvReassert > ADV_REASSERT_MS) {
    startAdvertising();
  }
#else
  if (!deviceConnected && (lastAdvReassert == 0 || now - lastAdvReassert > 1000)) {
    lastAdvReassert = now ? now : 1;
    bool hasBond = getBondedHood(nullptr);
    bool wantPairing = pairingMode || !hasBond;
    bool burstDue = !wantPairing && hasBond && !advBurst &&
                    (burstRequested || lastBurstAt == 0 || now - lastBurstAt >= ADV_BURST_PERIOD_MS);
    if (!ble_gap_adv_active() || advertisingPairing != wantPairing || burstDue) {
      startAdvertising();
    }
  }
#endif

  // --- Process command queue (spaced out button presses) ---
#if ENABLE_REMOTE_BRIDGE
  rlink::loop(pairingMode, advBurst);
  bool remoteDropped = rlink::consumeDisconnected() ||
                       rlink::connHandle() == BLE_HS_CONN_HANDLE_NONE;
  bool needRelease = false;
  portENTER_CRITICAL(&statusMux);
  if (remoteReleaseNeeded || (remoteKeyDown && remoteDropped)) {
    needRelease = true;
    remoteReleaseNeeded = true;
  }
  portEXIT_CRITICAL(&statusMux);
  if (needRelease) {
    if (!deviceConnected || !keySubscribed) {
      portENTER_CRITICAL(&statusMux);
      remoteKeyDown = false;
      remoteReleaseNeeded = false;
      portEXIT_CRITICAL(&statusMux);
    } else {
      uint8_t zeroReport[bfb5::KEY_REPORT_LEN] = {0};
      if (notifyKeyReport(zeroReport)) {
        portENTER_CRITICAL(&statusMux);
        remoteKeyDown = false;
        remoteReleaseNeeded = false;
        portEXIT_CRITICAL(&statusMux);
        Log.println("[FB] Sent fallback key release to hood");
      }
    }
  }
  processRemoteKeys();
  publishRemoteState(false);
#endif
  processCmdQueue();

  processHoodStatus();

#if ENABLE_LD2410
  pollLd2410();
#endif

  delay(10);
}
