// ─────────────────────────────────────────────────────────────
//  PINGEQUA Firmware v1.0.0
//  M5Stack Stick S3 + Pingequa RF Pack S3 v1
//  Custom, original firmware — not a fork.
//  (c) hackazillarex / zillastick.com
// ─────────────────────────────────────────────────────────────

#include <Arduino.h>
#include <M5Unified.h>
#include <LittleFS.h>
#include <SPI.h>
#include <SD.h>
#include <ELECHOUSE_CC1101_SRC_DRV.h>

#include "globals.h"
#include "core/display.h"
#include "core/menu.h"
#include "core/config.h"
#include "modules/wifi/wifi_module.h"
#include "modules/ble/ble_module.h"
#include "modules/rf/rf_cc1101.h"
#include "modules/nrf24/nrf24_module.h"
#include "modules/badusb/badusb.h"
#include "modules/files/file_manager.h"
#include "modules/remote/remote_ctrl.h"

// ─── Global variable definitions ────────────────────────────────
// PQConfig g_cfg is defined in config.cpp
AppState  g_state        = STATE_SPLASH;
bool      g_rf_ready     = false;
bool      g_nrf_ready    = false;
bool      g_nrf_detected = false;  // latches true on first confirmed NRF24 init
bool      g_sd_ready     = false;  // external microSD on SD_CS (GPIO 7)
RFBand    g_detected_band = BAND_433;

// ─── Auto-detect: read CC1101 FREQ registers to determine band ──
// Load band from saved config.  Band is set manually by the user via
// Sub-GHz → Config → Band Select and persisted in g_cfg.rf_band.
static RFBand detect_cc1101_band() {
    if (g_cfg.rf_band == 2) { Serial.println("[PQ] Config band: 915 MHz"); return BAND_915; }
    if (g_cfg.rf_band == 1) { Serial.println("[PQ] Config band: 868 MHz"); return BAND_868; }
    Serial.println("[PQ] Config band: 433 MHz");
    return BAND_433;
}

// ─── Auto-detect: probe SD card on GPIO 7 ───────────────────────
// RF Pack 924 and newer boards have a microSD slot wired to GPIO 7 (CS).
// The original RF Pack S3 v1 does not.  We probe by trying SD.begin().
// IMPORTANT: SD and CC1101/NRF24 share the same SPI bus (SCK=5, MISO=4, MOSI=6).
// We must deassert all other CS pins before probing.
static bool probe_sd_card() {
    // Deassert RF chip selects
    digitalWrite(CC1101_CS, HIGH);
    digitalWrite(NRF24_CS, HIGH);

    // Try to init SD on the shared SPI bus
    bool ok = SD.begin(SD_CS, SPI);
    if (ok) {
        uint64_t card_size = SD.cardSize();
        Serial.printf("[PQ] SD card detected: %llu MB\n", card_size / (1024 * 1024));
    } else {
        Serial.println("[PQ] No SD card detected on GPIO 7");
    }
    // Don't SD.end() here — keep it mounted if found
    return ok;
}

// ─── Settings screen ──────────────────────────────────────────
// TX power levels in 20% increments (esp_wifi units = dBm × 4)
static const uint8_t TX_PWR_VALS[5] = { 16, 34, 52, 68, 82 };
static const char*   TX_PWR_LABELS[5] = { "20%  4.0dBm", "40%  8.5dBm",
                                           "60% 13.0dBm", "80% 17.0dBm",
                                          "100% 20.5dBm" };
static uint8_t _tx_pwr_idx() {
    for (uint8_t i = 0; i < 5; i++)
        if (TX_PWR_VALS[i] >= g_cfg.wifi_tx_power) return i;
    return 4;
}

static void settings_run() {
    Menu m("Settings");
    m.add("RF Frequency",  "R");
    m.add("BadUSB Delay",  "B");
    m.add("Display Bright","D");
    m.add("WiFi TX Power", "T");
    m.add("About",         "?");
    m.add("< Back",        " ");
    m.draw();

    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed()) m.scroll_down();
        if (M5.BtnB.wasPressed()) {
            switch(m.selected()) {
                case 0: {
                    // RF freq — quick nudge up/down (band-aware range)
                    display_clear();
                    char freq_hdr[32];
                    snprintf(freq_hdr, sizeof(freq_hdr), "RF Freq (%s)", band_label(g_detected_band));
                    draw_header(freq_hdr);
                    float freq = g_cfg.rf_freq;
                    float fmin = band_min_freq(g_detected_band);
                    float fmax = band_max_freq(g_detected_band);
                    while (true) {
                        M5.update();
                        M5.Lcd.fillRect(0, CONTENT_Y, DISP_W, CONTENT_H, CLR_BG);
                        M5.Lcd.setTextSize(2);
                        M5.Lcd.setTextColor(CLR_PRIMARY, CLR_BG);
                        M5.Lcd.setCursor(20, CONTENT_Y + 20);
                        M5.Lcd.printf("%.2f MHz", freq);
                        draw_footer("A:+0.1", "B:save");
                        if (M5.BtnA.wasPressed()) {
                            freq += 0.1f;
                            if (freq > fmax) freq = fmin;
                        }
                        if (M5.BtnB.wasPressed()) {
                            g_cfg.rf_freq = freq;
                            config_save();
                            show_success("Saved!");
                            delay(800);
                            break;
                        }
                        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) break;
                        delay(10);
                    }
                    break;
                }
                case 1: {
                    // BadUSB delay
                    display_clear();
                    draw_header("BadUSB Delay");
                    uint16_t dly = g_cfg.badusb_delay;
                    while (true) {
                        M5.update();
                        M5.Lcd.fillRect(0, CONTENT_Y, DISP_W, CONTENT_H, CLR_BG);
                        M5.Lcd.setTextSize(2);
                        M5.Lcd.setTextColor(CLR_PRIMARY, CLR_BG);
                        M5.Lcd.setCursor(30, CONTENT_Y + 20);
                        M5.Lcd.printf("%d ms", dly);
                        draw_footer("A:+10ms", "B:save");
                        if (M5.BtnA.wasPressed()) {
                            dly += 10;
                            if (dly > 500) dly = 10;
                        }
                        if (M5.BtnB.wasPressed()) {
                            g_cfg.badusb_delay = dly;
                            config_save();
                            show_success("Saved!");
                            delay(800);
                            break;
                        }
                        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) break;
                        delay(10);
                    }
                    break;
                }
                case 2: {
                    // Brightness
                    display_clear();
                    draw_header("Brightness");
                    uint8_t bright = g_cfg.brightness;
                    while (true) {
                        M5.update();
                        M5.Lcd.fillRect(0, CONTENT_Y, DISP_W, CONTENT_H, CLR_BG);
                        M5.Lcd.setTextSize(2);
                        M5.Lcd.setTextColor(CLR_PRIMARY, CLR_BG);
                        M5.Lcd.setCursor(50, CONTENT_Y + 20);
                        M5.Lcd.printf("%d%%", (bright * 100) / 255);
                        draw_footer("A:+10", "B:save");
                        M5.Lcd.setBrightness(bright);
                        if (M5.BtnA.wasPressed()) {
                            bright = (bright + 25 > 255) ? 30 : bright + 25;
                            M5.Lcd.setBrightness(bright);
                        }
                        if (M5.BtnB.wasPressed()) {
                            g_cfg.brightness = bright;
                            config_save();
                            show_success("Saved!");
                            delay(800);
                            break;
                        }
                        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) break;
                        delay(10);
                    }
                    break;
                }
                case 3: {
                    // WiFi TX Power
                    display_clear();
                    draw_header("WiFi TX Power");
                    uint8_t pwr_idx = _tx_pwr_idx();
                    while (true) {
                        M5.update();
                        M5.Lcd.fillRect(0, CONTENT_Y, DISP_W, CONTENT_H, CLR_BG);
                        M5.Lcd.setTextSize(2);
                        M5.Lcd.setTextColor(CLR_PRIMARY, CLR_BG);
                        M5.Lcd.setCursor(14, CONTENT_Y + 10);
                        M5.Lcd.printf("%s", TX_PWR_LABELS[pwr_idx]);
                        M5.Lcd.setTextSize(1);
                        M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
                        M5.Lcd.setCursor(4, CONTENT_Y + 40);
                        M5.Lcd.print("Lower = cooler device");
                        M5.Lcd.setCursor(4, CONTENT_Y + 54);
                        M5.Lcd.print("Higher = more range");
                        draw_footer("A:cycle", "B:save");
                        if (M5.BtnA.wasPressed()) {
                            pwr_idx = (pwr_idx + 1) % 5;
                        }
                        if (M5.BtnB.wasPressed()) {
                            g_cfg.wifi_tx_power = TX_PWR_VALS[pwr_idx];
                            config_save();
                            show_success("Saved!");
                            delay(800);
                            break;
                        }
                        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) break;
                        delay(10);
                    }
                    break;
                }
                case 4: {
                    // About
                    display_clear();
                    draw_header("About");
                    M5.Lcd.setTextSize(1);

                    M5.Lcd.setTextColor(CLR_PRIMARY, CLR_BG);
                    M5.Lcd.setCursor(4, CONTENT_Y + 4);
                    M5.Lcd.printf("%s %s", FW_NAME, FW_VERSION);

                    M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
                    M5.Lcd.setCursor(4, CONTENT_Y + 16);
                    M5.Lcd.print(FW_SUBTITLE);

                    M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
                    M5.Lcd.setCursor(4, CONTENT_Y + 28);
                    M5.Lcd.print(FW_AUTHOR);

                    M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
                    M5.Lcd.setCursor(4, CONTENT_Y + 44);
                    M5.Lcd.printf("CC1101:  %s", g_rf_ready ? "OK" : "N/A");
                    M5.Lcd.setCursor(4, CONTENT_Y + 56);
                    M5.Lcd.printf("NRF24:   %s", g_nrf_detected ? "OK" : "N/A");
                    M5.Lcd.setCursor(4, CONTENT_Y + 68);
                    M5.Lcd.printf("SD Card: %s", g_sd_ready ? "OK" : "N/A");

                    // Heap info
                    M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
                    M5.Lcd.setCursor(4, CONTENT_Y + 82);
                    M5.Lcd.printf("Free heap: %luK", ESP.getFreeHeap()/1024);

                    draw_footer("", "Back");
                    while (true) {
                        M5.update();
                        if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) break;
                        delay(10);
                    }
                    break;
                }
                case 5: return;
            }
            m.draw();
        }
        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) return;
        delay(10);
    }
}

// ─── Main menu definition ─────────────────────────────────────
// Dynamic menu built at runtime based on detected hardware.
struct MainEntry {
    char        label[20];
    const char* icon;
    AppState    state;
    bool        req_rf;
    bool        req_nrf;
};

#define MAIN_MENU_MAX 12
static MainEntry s_main_entries[MAIN_MENU_MAX];
static int       s_main_entry_count = 0;

static void populate_main_entries() {
    s_main_entry_count = 0;
    auto add = [&](const char* lbl, const char* ico, AppState st, bool rr, bool rn) {
        if (s_main_entry_count >= MAIN_MENU_MAX) return;
        MainEntry& e = s_main_entries[s_main_entry_count++];
        strncpy(e.label, lbl, sizeof(e.label)-1);
        e.label[sizeof(e.label)-1] = 0;
        e.icon = ico; e.state = st; e.req_rf = rr; e.req_nrf = rn;
    };

    add("WiFi",       "W", STATE_WIFI,       false, false);
    add("BLE",        "B", STATE_BLE,        false, false);

    add("Sub-GHz",    "R", STATE_RF,         false, false);

    add("2.4GHz NRF", "N", STATE_NRF24,      false, false);
    add("Bad USB",    "U", STATE_BADUSB,     false, false);
    add("Files",      "F", STATE_FILES,      false, false);
    add("Settings",   "S", STATE_SETTINGS,   false, false);
    add("Remote Ctrl","C", STATE_REMOTE_CTRL,false, false);
    add("Power Off",  "P", STATE_POWER_OFF,  false, false);
}

// ─── Draw main menu ───────────────────────────────────────────
static Menu* s_main_menu = nullptr;

static void build_main_menu() {
    if (!s_main_menu) {
        s_main_menu = new Menu("ZILLASTICK S3");
    }
    s_main_menu->clear();
    for (int i = 0; i < s_main_entry_count; i++) {
        const MainEntry& e = s_main_entries[i];
        bool ena = true;
        if (e.req_rf  && !g_rf_ready)  ena = false;
        if (e.req_nrf && !g_nrf_ready) ena = false;
        s_main_menu->add(e.label, e.icon, ena);
    }
}

// ─── Dispatch from main menu selection ───────────────────────
static void dispatch(int sel) {
    if (sel < 0 || sel >= s_main_entry_count) return;
    const MainEntry& e = s_main_entries[sel];

    if (e.req_rf && !g_rf_ready) {
        show_error("CC1101 not ready\nCheck RF Pack wiring");
        delay(2000);
        return;
    }
    if (e.req_nrf && !g_nrf_ready) {
        show_error("NRF24 not ready\nCheck RF Pack wiring");
        delay(2000);
        return;
    }

    g_state = e.state;

    switch(e.state) {
        case STATE_WIFI:     wifi_module_run();     break;
        case STATE_BLE:      ble_module_run();      break;
        case STATE_RF:       rf_module_run();       break;
        case STATE_NRF24:    nrf24_module_run();    break;
        case STATE_BADUSB:   badusb_module_run();   break;
        case STATE_FILES:       file_manager_run();   break;
        case STATE_SETTINGS:    settings_run();       break;
        case STATE_REMOTE_CTRL: remote_ctrl_run();    break;
        case STATE_POWER_OFF: {
            display_clear();
            draw_header("Power Off");
            M5.Lcd.setTextSize(1);
            M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 20);
            M5.Lcd.print("Powering off...");
            M5.Lcd.setCursor(4, CONTENT_Y + 36);
            M5.Lcd.print("Hold button to wake");
            delay(1200);
            M5.Power.powerOff();
            break;  // unreachable, but good practice
        }
        default: break;
    }

    g_state = STATE_MAIN_MENU;
}

// ─── Setup ────────────────────────────────────────────────────
void setup() {
    // M5 init
    auto cfg = M5.config();
    cfg.serial_baudrate = 115200;
    M5.begin(cfg);

    Serial.println("\n\n[ZS] ZILLASTICK S3 firmware starting...");

    // AXP2101 charge current — set explicitly so the device charges properly
    // while running.  Default AXP2101 boot current is 100 mA (too low to keep
    // up with ESP32-S3 + RF draw).  500 mA is the AXP2101/USB-C limit on this
    // board.  M5Unified exposes the M5Stack-tuned setter directly.
    M5.Power.setChargeCurrent(500);   // mA — max safe for the M5Stick S3 USB-C port

    // Display init
    display_init();
    M5.Lcd.setBrightness(200);

    // Config / SPIFFS — config_init() also calls config_load() internally
    config_init();
    M5.Lcd.setBrightness(g_cfg.brightness);

    // Seed default BadUSB payloads on first boot (no uploadfs needed)
    badusb_ensure_defaults();

    // Splash screen — 2 second hold
    g_state = STATE_SPLASH;
    display_splash();
    delay(2000);

    // RF modules share the global SPI object (ELECHOUSE initialises it via
    // setSpiPin; RF24 receives &SPI).  Do NOT create a second SPIClass on the
    // same SPI2_HOST — ESP-IDF rejects a second spi_bus_initialize() call.

    // Auto-detect RF hardware
    Serial.println("[PQ] Probing CC1101...");
    display_clear();
    draw_header("Initializing");
    draw_status_bar("Probing CC1101...", CLR_PRIMARY);
    g_rf_ready = rf_init();
    Serial.printf("[PQ] CC1101: %s\n", g_rf_ready ? "FOUND" : "not found");

    // ── Load RF band from saved config (user sets via Config → Band Select)
    if (g_rf_ready) {
        g_detected_band = detect_cc1101_band();
        Serial.printf("[PQ] Band (from config): %s MHz\n", band_label(g_detected_band));

        // Apply saved frequency (CC1101 defaults to 433.92 after rf_init)
        ELECHOUSE_cc1101.setMHZ(g_cfg.rf_freq);
        ELECHOUSE_cc1101.setPA(10);
        ELECHOUSE_cc1101.SetRx();
        Serial.printf("[PQ] CC1101 freq: %.2f MHz\n", g_cfg.rf_freq);
    }

    // Settle between CC1101 and NRF24 probes.  ELECHOUSE leaves the SPI
    // peripheral configured with CC1101_CS as the hardware CS pin; nrf24_init()
    // deasserts it explicitly, but give the bus a moment to idle first.
    delay(250);

    draw_status_bar("Probing NRF24...", CLR_PRIMARY);
    g_nrf_ready = nrf24_init();
    nrf24_deinit();  // Power down until needed
    Serial.printf("[PQ] NRF24: %s\n", g_nrf_ready ? "FOUND" : "not found");

    // ── Probe for external SD card (RF Pack 924+) ───────────────
    delay(100);
    draw_status_bar("Probing SD card...", CLR_PRIMARY);
    // Ensure SPI is re-initialized for SD probe (nrf24_deinit may have left it in
    // an odd state).  SD.begin() calls SPI.begin() internally but we need the
    // correct pins.
    SPI.end();
    SPI.begin(RF_SPI_SCK, RF_SPI_MISO, RF_SPI_MOSI);
    g_sd_ready = probe_sd_card();

    // Auto-create directories on SD card if present
    if (g_sd_ready) {
        const char* sd_dirs[] = {
            "/captures",    // RF captures (.raw + .sub)
            "/recon",       // Recon sweep CSV logs
            "/payloads",    // BadUSB .txt/.duck scripts
            "/subghz",      // Flipper .sub files (common convention)
        };
        for (auto d : sd_dirs) {
            if (!SD.exists(d)) {
                SD.mkdir(d);
                Serial.printf("[PQ] Created SD dir: %s\n", d);
            }
        }
        Serial.println("[PQ] SD directories verified");
    }

    // Status summary
    display_clear();
    draw_header("Hardware Ready");
    M5.Lcd.setTextSize(1);
    int y = CONTENT_Y + 4;
    auto _status = [&](const char* label, bool ok) {
        M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
        M5.Lcd.setCursor(4, y);
        M5.Lcd.print(label);
        M5.Lcd.setTextColor(ok ? CLR_SUCCESS : CLR_TEXT_DIM, CLR_BG);
        M5.Lcd.setCursor(120, y);
        M5.Lcd.print(ok ? "OK" : "N/A");
        y += 13;
    };
    _status("WiFi",       true);
    _status("BLE",        true);

    _status("CC1101",      g_rf_ready);
    _status("NRF24 2.4G",  g_nrf_detected);
    _status("SD Card",     g_sd_ready);
    _status("Bad USB",     true);
    delay(1200);

    // Populate dynamic main menu entries based on detected hardware
    populate_main_entries();

    // ── BtnA held at boot → jump straight into Remote Ctrl ──
    M5.update();
    if (M5.BtnA.isPressed()) {
        display_clear();
        draw_header("Remote Ctrl");
        M5.Lcd.setTextSize(1);
        M5.Lcd.setTextColor(CLR_WARN, CLR_BG);
        M5.Lcd.setCursor(4, CONTENT_Y + 20);
        M5.Lcd.print("Boot shortcut active");
        M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
        M5.Lcd.setCursor(4, CONTENT_Y + 34);
        M5.Lcd.print("Starting in 1s...");
        delay(1000);
        g_state = STATE_REMOTE_CTRL;
        remote_ctrl_run();
    }

    // Enter main menu
    g_state = STATE_MAIN_MENU;
    build_main_menu();
    s_main_menu->draw();
}

// ─── Loop ────────────────────────────────────────────────────
void loop() {
    M5.update();

    if (g_state != STATE_MAIN_MENU) return;

    if (M5.BtnA.wasPressed()) {
        s_main_menu->scroll_down();
    }

    if (M5.BtnB.wasPressed()) {
        int sel = s_main_menu->selected();
        dispatch(sel);
        // Redraw main menu on return
        build_main_menu();
        s_main_menu->draw();
    }

    // Long-press B on main menu: quick battery check
    if (M5.BtnB.pressedFor(LONG_PRESS_MS)) {
        display_clear();
        draw_header("Power");
        M5.Lcd.setTextSize(2);
        M5.Lcd.setTextColor(CLR_PRIMARY, CLR_BG);
        M5.Lcd.setCursor(30, CONTENT_Y + 20);
        int batt = battery_pct();
        M5.Lcd.printf("Bat: %d%%", batt);
        M5.Lcd.setTextSize(1);
        M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
        M5.Lcd.setCursor(4, CONTENT_Y + 56);
        M5.Lcd.printf("Heap free: %luK", ESP.getFreeHeap()/1024);
        draw_footer("", "Back");
        delay(200);  // Debounce
        while (true) {
            M5.update();
            if (M5.BtnB.wasPressed()) break;
            delay(10);
        }
        build_main_menu();
        s_main_menu->draw();
    }

    delay(10);
}
