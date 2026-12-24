#pragma once

// WiFi
#define WIFI_SSID "your-ssid"
#define WIFI_PASS "your-password"

// MQTT
#define MQTT_HOST "192.168.1.x"
#define MQTT_PORT 1883
#define MQTT_USER "mqtt-user"
#define MQTT_PASS "mqtt-password"

// Status LED. Defaults to GPIO 2 (active high) on classic ESP32 dev boards and
// GPIO 8 (active low) on ESP32-C3 (SuperMini blue onboard LED). The
// ESP32-S3-DevKitC-1 has only an addressable RGB LED, which this firmware
// cannot drive, so there the indicator stays dark unless you wire a plain LED
// to a free pin and name it here.
// #define LED_PIN 2
// #define LED_ACTIVE_LOW false

// Mirror the firmware log to the MQTT topic berbel/hood/log. Off here means the
// log can still be switched on at runtime through the "Remote Log" switch in
// Home Assistant; that choice is retained and survives a reboot.
#define REMOTE_LOG_DEFAULT false

// Which remote to emulate. Four exist across two BLE protocols:
//
//   REMOTE_BFB_5    13 keys, pure BLE HID keyboard, ~2018 hoods (Model 751A,
//                   e.g. Skyline Edge BDL-115-SKE-2-W). Build with
//                   `-e esp32dev-bfb5` / `-e ota-bfb5` so the GAP PPCP flags
//                   line up the fixed GATT handles with the original 751A.
//   REMOTE_BFB_6BT  13 keys, codes 0x01-0x0D (Art. 1090045, discontinued)
//   REMOTE_BFB_8BT  the same 13 codes, the 6bT's replacement (Art. 1090093)
//   REMOTE_BFB_7BT  19 keys, adds colour temperature per lamp, Motion-Lights
//                   and a dedicated Uplight key (Art. 1090084, ships with the
//                   Skyline Edge Base and Play)
//
// Pick the one that came with your hood. The 6bT and 8bT emit an identical set
// of codes, measured on both, so either choice reaches the same hoods. The name
// only decides what this firmware calls itself: in the boot log, and as the model
// of the device Home Assistant creates.
//
// The 7bT profile adds a Motion-Lights light and four Home Assistant buttons for
// the keys the other two do not have, and points the Deckenlicht entity at the
// Uplight code 0x12 instead of the multifunction key. The Uplight and
// Motion-Lights keys have been driven at a Skyline Edge Play. The four buttons
// were read off a real 7bT, and what a hood does with them is untested.
#ifndef REMOTE_PROFILE
#define REMOTE_PROFILE REMOTE_BFB_6BT
#endif

// Hood features
// Set to false if your hood has no lift ("Liftfunktion Heben/Senken").
// When false, Position, Hochfahren, Herunterfahren, and Cover State
// entities will not be created in Home Assistant.
// This flag used to be called HOOD_HAS_COVER. The old name still works and
// prints a compiler warning; rename it here to silence that.
#define HOOD_HAS_LIFT true

// The multifunction button (code 0x0B) does whatever you assigned to it in the
// Berbel app: a light, or a scene that sets height, fan level and lighting at
// once. Set this to true to get a "Multifunktion" button in Home Assistant that
// simply presses it.
#define HOOD_HAS_MULTI_BUTTON false

// Set to true if your hood has a third lamp on a ceiling connection
// ("Deckenanschluss mit Effektbeleuchtung", called Uplight in newer berbel
// manuals), to get a Deckenlicht light entity for it.
//
// A light entity only fits a button that toggles the lamp, since it tracks the
// state and presses the button when that state should change. Which button that
// is depends on the hood, see BTN_LIGHT_CEILING below. On a hood where the lamp
// hangs off the multifunction key, that key must be assigned a toggle in the
// Berbel app; with any other assignment (switching the lamp on without ever
// switching it off, or a scene) the entity gets stuck and you want
// HOOD_HAS_MULTI_BUTTON instead.
#define HOOD_HAS_CEILING_LIGHT false

// Which button code the Deckenlicht entity presses. With REMOTE_BFB_6BT or
// REMOTE_BFB_8BT the default is the multifunction key (0x0B), which is how a
// BFB 6bT hood drives that lamp. With REMOTE_BFB_7BT it is 0x12, the Uplight
// key that remote has for it, verified on a Skyline Edge Play in issue #3 and
// on a BFB 7bT here. Setting it explicitly still overrides both:
//   #define BTN_LIGHT_CEILING 0x12
// If your hood does neither, berbel/hood/debug/send can find the code, see
// the README.

// Optional HLK-LD2410 24 GHz mmWave presence radar over Serial1 (256000 baud).
// Disabled by default so builds without a sensor compile out the UART driver,
// parser and polling loop. Enable it here or build one of the `-ld2410`
// PlatformIO environments (`esp32c3-ld2410`, `ota-c3-ld2410`), which pass
// `-DENABLE_LD2410=1`.
#ifndef ENABLE_LD2410
#define ENABLE_LD2410 false
#endif

// UART1 pins and polling defaults when ENABLE_LD2410 is true.
// Defaults avoid strapping, USB-JTAG and UART0 ROM-boot pins:
//   ESP32-C3: RX=GPIO 4,  TX=GPIO 5   (GPIO 20/21 also work on SuperMini; the
//                                      ROM boot log at 115200 baud on GPIO 21
//                                      is ignored by the LD2410 at 256000 baud)
//   ESP32-S3: RX=GPIO 18, TX=GPIO 17
//   ESP32:    RX=GPIO 16, TX=GPIO 17
// Wire crossover: LD2410 TX -> LD2410_RX_PIN, LD2410 RX -> LD2410_TX_PIN.
// #define LD2410_RX_PIN 4
// #define LD2410_TX_PIN 5
// #define LD2410_BAUD 256000
// #define LD2410_PUBLISH_INTERVAL_MS 1000
// #define LD2410_DISTANCE_DEADBAND_CM 5
// #define LD2410_ENERGY_DEADBAND 5
// #define LD2410_TIMEOUT_MS 5000

// Optional BLE central bridge to the physical BFB 5 (Model 751A) remote so it
// keeps working alongside Home Assistant (REMOTE_BFB_5 only). Disabled by
// default; requires NimBLE central + observer roles and MAX_CONNECTIONS >= 2
// (use `-e esp32dev-bfb5-bridge` / `-e ota-bfb5-bridge`).
#ifndef ENABLE_REMOTE_BRIDGE
#define ENABLE_REMOTE_BRIDGE false
#endif

// Optional local HTTP Web UI (status, buttons, live log, firmware upload, plus
// BFB 5 pairing and remote-bridge controls when enabled) at http://<ip>/.
// Unauthenticated (for trusted LANs only). Disabled by default so standard
// builds compile out WebServer.
#ifndef ENABLE_WEB_UI
#define ENABLE_WEB_UI false
#endif
