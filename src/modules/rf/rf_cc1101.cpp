#include "rf_cc1101.h"
#include "flipper_sub.h"
#include "../../core/display.h"
#include "../../core/menu.h"
#include "../../core/config.h"
#include "../../globals.h"
#include <M5Unified.h>
#include <LittleFS.h>
#include <SD.h>
#include <SPI.h>
#include <ELECHOUSE_CC1101_SRC_DRV.h>
#include <RF24.h>

RF24 radio(NRF24_CE, NRF24_CS);

// ─── Forward declarations ───────────────────────────────────
static fs::FS& _pick_save_fs(const char*& out_prefix);
static void    _auto_log_capture(const RFCapture& cap);

// ─── Band-aware Presets ──────────────────────────────────────
// Presets are populated at runtime based on detected CC1101 band.
// Each band gets its own set of common frequencies.
static RFPreset s_presets[6];
static int      s_preset_count = 0;

static void populate_rf_presets() {
    s_preset_count = 0;
    switch (g_detected_band) {
        case BAND_915:
            s_presets[s_preset_count++] = {"Garage 915",  915.00f, 0};
            s_presets[s_preset_count++] = {"Car Keyfob",  914.80f, 0};
            s_presets[s_preset_count++] = {"Gate 915",    915.00f, 0};
            s_presets[s_preset_count++] = {"FRS 462",     462.5625f, 0};
            break;
        case BAND_868:
            s_presets[s_preset_count++] = {"SRD 868",     868.00f, 0};
            s_presets[s_preset_count++] = {"Car Keyfob",  868.35f, 0};
            s_presets[s_preset_count++] = {"Gate 868",    868.00f, 0};
            s_presets[s_preset_count++] = {"LoRa 868",    868.10f, 0};
            break;
        case BAND_433:
        default:
            s_presets[s_preset_count++] = {"Garage 433",  433.92f, 0};
            s_presets[s_preset_count++] = {"Car Keyfob",  433.92f, 0};
            s_presets[s_preset_count++] = {"Weather Sen", 433.92f, 0};
            s_presets[s_preset_count++] = {"Gate 433",    433.92f, 0};
            break;
    }
    s_presets[s_preset_count++] = {"Custom", 0.0f, 0};
}

static RFCapture s_cap;

RFCapture& rf_get_capture() { return s_cap; }

// ─── Init ─────────────────────────────────────────────────────
bool rf_init() {
    ELECHOUSE_cc1101.setSpiPin(RF_SPI_SCK, RF_SPI_MISO, RF_SPI_MOSI, CC1101_CS);
    // GDO2 is not connected on RF Pack S3 v1 — pass GDO0 twice as workaround
    ELECHOUSE_cc1101.setGDO(CC1101_GDO0, CC1101_GDO0);

    // Send SRES (reset) strobe first — this also wakes the chip from SPWD sleep.
    // goSleep() puts CC1101 into power-down; getCC1101() reads the version register
    // and fails silently if the chip is still asleep.  Init() → SRES fixes that.
    ELECHOUSE_cc1101.Init();
    delay(10);  // let chip come out of reset

    if (!ELECHOUSE_cc1101.getCC1101()) {
        Serial.println("[RF] CC1101 NOT FOUND — check wiring/pins");
        g_rf_ready = false;
        return false;
    }

    // Init() already set default registers; now apply our config
    ELECHOUSE_cc1101.setMHZ(g_cfg.rf_freq);
    ELECHOUSE_cc1101.setModulation(g_cfg.rf_modulation);  // 0=2-FSK,1=GFSK,2=ASK/OOK,3=4-FSK,4=MSK
    ELECHOUSE_cc1101.setRxBW(g_cfg.rf_bw == 0 ? 203.0f :
                              g_cfg.rf_bw == 1 ? 101.0f : 58.0f);
    // setPA must be called AFTER setMHZ — the library picks the correct
    // PATABLE byte for the active frequency band.  +10 dBm is the CC1101 max.
    // Init() resets PATABLE to chip default (~0 dBm), so set it every init.
    ELECHOUSE_cc1101.setPA(10);
    ELECHOUSE_cc1101.SetRx();

    g_rf_ready = true;
    Serial.printf("[RF] CC1101 ready @ %.2f MHz\n", g_cfg.rf_freq);
    return true;
}

void rf_deinit() {
    // Strobe SIDLE first — takes CC1101 from any state (RX, TX, FSTXON …) to
    // IDLE.  This is the critical step: without it the chip stays in async TX
    // mode after rf_replay_run(), and even with GDO0 pulled LOW via
    // INPUT_PULLDOWN the weak 45kΩ pulldown can be overcome by RF-induced noise
    // or CC1101 internal bus capacitance, causing a continuous carrier until
    // the next SRES resets the chip.  SIDLE stops TX immediately over SPI with
    // no GDO0 interaction, so the order is safe.
    ELECHOUSE_cc1101.SpiStrobe(0x36);   // SIDLE
    delayMicroseconds(150);             // chip needs ~75 µs to settle to IDLE

    // Now release GDO0.  CC1101 is IDLE — no TX, no RX — so GDO0 function
    // reverts to IOCFG0 output (CLK or carrier-sense); the pulldown is safely
    // overridden by CC1101's strong driver and causes no bus conflict.
    // INPUT_PULLDOWN (not plain INPUT) is still used defensively: if an
    // rf_init() hasn't run yet and some code reads the pin, it reads LOW
    // rather than floating.
    pinMode(CC1101_GDO0, INPUT_PULLDOWN);
    g_rf_ready = false;
}

// ─── Scan (with inline capture-on-detect) ─────────────────────
// When the sweep finds a signal above SCAN_SIG_THRESH the display freezes and
// offers A:capture / B:skip.  Pressing A jumps straight into the async OOK
// tight capture loop — RSSI already confirmed the signal so there is no wait
// phase.  The result is saved to SPIFFS exactly like a normal capture.
void rf_scan_run() {
    if (!rf_init()) { show_error("CC1101 not found!\nCheck RF Pack wiring."); delay(2000); return; }

    display_clear();
    char scan_hdr[24];
    snprintf(scan_hdr, sizeof(scan_hdr), "RF Scan %s", band_label(g_detected_band));
    draw_header(scan_hdr);
    draw_footer("", "B:stop");

    const float SCAN_FREQ = band_default_freq(g_detected_band);
    uint8_t spinner  = 0;

    // dBm threshold — signals stronger than this trigger the "capture?" prompt.
    // −80 dBm works well for a Flipper held within a few metres.
    static constexpr int SCAN_SIG_THRESH = -80;

    float best_freq = 0;
    int   best_rssi = -120;

    while (true) {
        M5.update();
        if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) break;

        // ── Sweep ±1 MHz around band center frequency ─────────────────────────
        float center = SCAN_FREQ;
        for (float f = center - 1.0f; f <= center + 1.0f; f += 0.1f) {
            ELECHOUSE_cc1101.setMHZ(f);
            ELECHOUSE_cc1101.SetRx();
            delayMicroseconds(2000);
            int rssi = ELECHOUSE_cc1101.getRssi();
            if (rssi > best_rssi) { best_rssi = rssi; best_freq = f; }
        }

        // ── Signal detected? — auto-capture immediately, ask save/discard after ──
        // Do NOT ask the user to press a button before capturing: the Flipper's burst
        // is only ~100–200 ms.  By the time they read "Signal found!" and press A the
        // signal is gone.  Instead, capture first, then show the result and ask.
        if (best_rssi > SCAN_SIG_THRESH) {

            // Show "capturing" instantly — no button wait
            M5.Lcd.fillRect(0, CONTENT_Y, DISP_W, CONTENT_H, CLR_BG);
            M5.Lcd.setTextSize(1);
            M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 2);
            M5.Lcd.printf(">> %.2f MHz  %d dBm", best_freq, best_rssi);
            M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 18);
            M5.Lcd.print("Capturing...");
            draw_footer("", "");

            // Switch to async OOK immediately — RSSI gate already passed
            ELECHOUSE_cc1101.setMHZ(best_freq);
            ELECHOUSE_cc1101.SpiStrobe(0x36);          // SIDLE
            delayMicroseconds(200);
            ELECHOUSE_cc1101.SpiWriteReg(0x12, 0x30); // MDMCFG2: OOK, no sync
            ELECHOUSE_cc1101.SpiWriteReg(0x08, 0x32); // PKTCTRL0: async serial (PKT_FORMAT=11) → GDO0 = raw OOK
            pinMode(CC1101_GDO0, INPUT);
            ELECHOUSE_cc1101.SetRx();
            // Brief settle: the CC1101's OOK amplitude-decision threshold is
            // adapted over a moving average (~128 bytes at the configured rate).
            // Without this delay the threshold hasn't settled and GDO0 outputs
            // garbage transitions → count < 8 → "too short".  15 ms is enough
            // for the threshold to latch on to a moderate-strength signal while
            // still leaving plenty of a 100–200 ms Flipper burst to capture.
            delay(15);

            s_cap.freq  = best_freq;
            s_cap.mod   = 2;
            s_cap.count = 0;

            // Wait for first rising edge — up to 2 s (catches the next Flipper repeat)
            uint32_t edge_dl    = millis() + 2000;
            uint32_t last_us    = 0;
            bool     last_state = false;
            while (millis() < edge_dl) {
                if (digitalRead(CC1101_GDO0) == HIGH) {
                    last_state = true;
                    last_us    = micros();
                    break;
                }
            }

            // Tight capture loop
            uint32_t cap_dl = micros() + 10000000UL;
            while (s_cap.count < RF_CAPTURE_MAX_SAMPLES) {
                bool cur = (digitalRead(CC1101_GDO0) == HIGH);
                if (cur != last_state) {
                    uint32_t now = micros();
                    s_cap.samples[s_cap.count++] = (uint16_t)min(now - last_us, (uint32_t)65535);
                    last_us    = now;
                    last_state = cur;
                }
                if (!last_state && (micros() - last_us) > 20000) break;
                if (micros() > cap_dl) break;
            }

            // ── Result screen — ask save or discard ───────────────────────────
            display_clear();
            if (s_cap.count < 8) {
                // Too short — let user decide whether to keep trying
                draw_header("RF Scan");
                M5.Lcd.setTextSize(1);
                M5.Lcd.setTextColor(CLR_WARN, CLR_BG);
                M5.Lcd.setCursor(4, CONTENT_Y + 2);
                M5.Lcd.printf("%.2f MHz  %d dBm", best_freq, best_rssi);
                M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
                M5.Lcd.setCursor(4, CONTENT_Y + 18);
                M5.Lcd.print("Capture too short.");
                M5.Lcd.setCursor(4, CONTENT_Y + 32);
                M5.Lcd.print("Hold Flipper btn &");
                M5.Lcd.setCursor(4, CONTENT_Y + 46);
                M5.Lcd.print("press A to retry.");
                draw_footer("A:retry", "B:skip");

                bool retry_wait = true;
                while (retry_wait) {
                    M5.update();
                    // Reset best_rssi/best_freq on BOTH paths.  Without the
                    // reset on A:retry the stale RSSI value (e.g. -70 dBm from
                    // the failed attempt) keeps the scan condition
                    // (best_rssi > SCAN_SIG_THRESH) true on the very next
                    // sweep iteration → immediate re-capture → "too short" again
                    // → infinite loop with no way out.
                    if (M5.BtnA.wasPressed()) { retry_wait = false; best_rssi = -120; best_freq = 0; }
                    if (M5.BtnB.wasPressed()) { retry_wait = false; best_rssi = -120; best_freq = 0; }
                    delay(10);
                }
                // Re-init for next sweep iteration
                if (!rf_init()) { rf_deinit(); return; }
                ELECHOUSE_cc1101.setMHZ(SCAN_FREQ);
                ELECHOUSE_cc1101.SetRx();
                display_clear();
                draw_header(scan_hdr);
                draw_footer("", "B:stop");
                continue;
            }

            // Good capture — offer save or discard.
            // Compute total signal duration (sum of all pulse/space widths).
            uint32_t cap_dur_us = 0;
            for (uint32_t ci = 0; ci < s_cap.count; ci++) cap_dur_us += s_cap.samples[ci];

            draw_header("Captured!");
            M5.Lcd.setTextSize(1);
            M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 2);
            M5.Lcd.printf("%.2f MHz  %d dBm", best_freq, best_rssi);
            M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 18);
            // Show transitions and burst length so user can verify capture quality.
            // A typical OOK remote burst: 24-200 transitions, 10-400 ms.
            M5.Lcd.printf("%lu edges  ~%lu ms", s_cap.count, cap_dur_us / 1000UL);
            draw_footer("A:save", "B:discard");

            bool save_wait = true;
            bool do_save   = false;
            while (save_wait) {
                M5.update();
                if (M5.BtnA.wasPressed()) { do_save = true;  save_wait = false; }
                if (M5.BtnB.wasPressed()) { do_save = false; save_wait = false; }
                delay(10);
            }

            // Auto-log to SD regardless of save/discard choice
            _auto_log_capture(s_cap);

            if (do_save) {
                const char* prefix;
                fs::FS& save_fs = _pick_save_fs(prefix);
                char fname[64];
                snprintf(fname, sizeof(fname), "%s/cap_%lu.raw", prefix, millis());
                File fh = save_fs.open(fname, "w");
                if (fh) {
                    fh.write((uint8_t*)&s_cap.freq,  sizeof(float));
                    fh.write(&s_cap.mod, 1);
                    fh.write((uint8_t*)&s_cap.count, sizeof(uint32_t));
                    fh.write((uint8_t*)s_cap.samples, s_cap.count * sizeof(uint16_t));
                    fh.close();
                    strncpy(s_cap.filename, fname, 31);
                }
                M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
                M5.Lcd.setCursor(4, CONTENT_Y + 34);
                M5.Lcd.print("Saved!");
                draw_footer("A:scan more", "B:done");

                bool more_wait = true;
                bool scan_more = false;
                while (more_wait) {
                    M5.update();
                    if (M5.BtnA.wasPressed()) { scan_more = true;  more_wait = false; }
                    if (M5.BtnB.wasPressed()) { scan_more = false; more_wait = false; }
                    delay(10);
                }
                if (!scan_more) { rf_deinit(); return; }
            }
            // else: discarded — just keep scanning

            best_rssi = -120; best_freq = 0;
            if (!rf_init()) { rf_deinit(); return; }
            ELECHOUSE_cc1101.setMHZ(SCAN_FREQ);
            ELECHOUSE_cc1101.SetRx();
            display_clear();
            draw_header(scan_hdr);
            draw_footer("", "B:stop");
            continue;
        }

        // ── Normal sweep redraw ────────────────────────────────────────────────
        M5.Lcd.fillRect(0, CONTENT_Y, DISP_W, CONTENT_H, CLR_BG);
        M5.Lcd.setTextSize(1);
        M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
        M5.Lcd.setCursor(4, CONTENT_Y + 2);
        M5.Lcd.printf("Band:  %s MHz", band_label(g_detected_band));
        M5.Lcd.setCursor(4, CONTENT_Y + 14);
        M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
        M5.Lcd.printf("Best:  %.2f MHz  %d dBm", best_freq, best_rssi);
        M5.Lcd.setCursor(4, CONTENT_Y + 26);
        M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
        M5.Lcd.printf("Current RSSI: %d dBm", ELECHOUSE_cc1101.getRssi());

        int bar_val = map(constrain(best_rssi, -120, -20), -120, -20, 0, DISP_W - 8);
        draw_progress(4, CONTENT_Y + 42, DISP_W - 8, 10, bar_val, CLR_PRIMARY, CLR_DARK);

        draw_spinner(DISP_W - 20, CONTENT_Y + 2, spinner++);
        delay(10);
    }
    rf_deinit();
}

// ─── Capture ──────────────────────────────────────────────────
void rf_capture_run() {
    if (!rf_init()) { show_error("CC1101 not found!"); delay(2000); return; }

    ELECHOUSE_cc1101.setMHZ(g_cfg.rf_freq);

    // Async OOK mode: PKT_FORMAT=10 forces GDO0 to the raw demodulated OOK signal —
    // HIGH = carrier ON (mark), LOW = carrier OFF (space).  This is the only way to
    // time individual OOK pulses on this board because GDO2 is not connected.
    //
    // Why NOT carrier sense (IOCFG0=0x0E)?
    //   Carrier sense is RSSI-based.  It goes HIGH when the overall signal level
    //   exceeds the threshold and STAYS HIGH for the entire OOK burst — it does NOT
    //   track individual marks/spaces.  The tight capture loop would see 0 transitions
    //   → count stays 0 → "Capture too short".
    //
    // Noise immunity in the wait phase:
    //   At idle the AGC runs at max gain so async GDO0 can randomly toggle.  The wait
    //   loop below reads RSSI via SPI first; only when RSSI confirms a genuine carrier
    //   (> CAPTURE_RSSI_THRESH) does it fast-poll GDO0 for a rising edge.  This
    //   two-gate approach prevents noise spikes from starting a false capture.
    //
    // MDMCFG2=0x30 : OOK, no sync word
    // PKTCTRL0=0x32 : async serial (PKT_FORMAT=11), infinite packet → GDO0 = raw OOK data
    // IOCFG0 not written — async mode overrides it

    ELECHOUSE_cc1101.SpiStrobe(0x36);          // SIDLE — idle before register writes
    delayMicroseconds(200);
    ELECHOUSE_cc1101.SpiWriteReg(0x12, 0x30); // MDMCFG2: OOK, no sync word
    ELECHOUSE_cc1101.SpiWriteReg(0x08, 0x32); // PKTCTRL0: async serial (PKT_FORMAT=11) → GDO0 = raw OOK
    pinMode(CC1101_GDO0, INPUT);
    ELECHOUSE_cc1101.SetRx();
    delay(15);  // let AGC settle

    display_clear();
    draw_header("RF Capture");
    draw_footer("", "B:cancel");

    s_cap.freq  = g_cfg.rf_freq;
    s_cap.mod   = 2;   // OOK — pulse-timing capture only makes sense for OOK/ASK
    s_cap.count = 0;

    // ── Waiting phase: RSSI gate + GDO0 edge detection ──────────────────────────
    // Two-gate trigger for noise immunity:
    //   Gate 1 — RSSI: read via SPI.  If below CAPTURE_RSSI_THRESH we know there is
    //             no real carrier; skip GDO0 entirely.  Noise spikes can't clear this.
    //   Gate 2 — GDO0: once RSSI confirms a carrier, fast-poll GDO0 for up to 5 ms
    //             for a rising edge.  OOK marks at 1–10 kbps are 100–1000 µs wide,
    //             so within 5 ms we catch at least one HIGH period.
    //
    // After trigger: last_us is set to micros() at the exact rising edge; last_state
    // is true (HIGH).  The tight loop below records all subsequent transitions.

    // Raise this toward −70 for a very strong Flipper; lower toward −95 if far away.
    static constexpr int CAPTURE_RSSI_THRESH = -85; // dBm

    uint32_t wait_timeout = millis() + 30000;
    uint32_t last_draw    = 0;
    uint32_t last_us      = 0;
    bool     last_state   = false;
    bool     got_signal   = false;
    int      rssi_now     = -120;

    while (millis() < wait_timeout) {
        M5.update();
        if (M5.BtnB.wasPressed()) { rf_deinit(); return; }

        // Gate 1: is there a real carrier above the noise floor?
        rssi_now = ELECHOUSE_cc1101.getRssi(); // ~50 µs SPI read
        if (rssi_now > CAPTURE_RSSI_THRESH) {
            // Gate 2: fast-poll GDO0 for a rising edge (up to 5 ms)
            uint32_t scan_end = micros() + 5000;
            while (micros() < scan_end) {
                if (digitalRead(CC1101_GDO0) == HIGH) {
                    last_state = true;
                    last_us    = micros();
                    got_signal = true;
                    break;
                }
            }
            if (got_signal) break;
            // RSSI was high but no rising edge yet — update display and retry
        }

        if (millis() - last_draw > 120) {
            last_draw = millis();
            M5.Lcd.fillRect(0, CONTENT_Y, DISP_W, CONTENT_H, CLR_BG);
            M5.Lcd.setTextSize(1);
            M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 2);
            M5.Lcd.printf("%.2f MHz  OOK", g_cfg.rf_freq);

            M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 16);
            M5.Lcd.printf("RSSI: %d dBm", rssi_now);

            int bar = map(constrain(rssi_now, -120, -20), -120, -20, 0, DISP_W - 8);
            draw_progress(4, CONTENT_Y + 30, DISP_W - 8, 10, bar, CLR_PRIMARY, CLR_DARK);

            M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 46);
            M5.Lcd.print("Waiting for signal...");
            uint32_t rem = (wait_timeout - millis()) / 1000;
            M5.Lcd.setCursor(DISP_W - 26, CONTENT_Y + 46);
            M5.Lcd.printf("%lus", rem);
        }
        delay(5);
    }

    if (!got_signal) {
        show_error("No signal detected\n(30s timeout)");
        delay(2000); rf_deinit(); return;
    }

    // ── Tight capture loop — no delays, no display calls, no M5.update ──
    // Runs from the INSTANT the first carrier edge was detected above.
    //
    // *** DO NOT insert any function call here ***
    // Even a single SPI write to the LCD (e.g. draw_status_bar) adds ~3–5 ms,
    // during which OOK pulses keep arriving and are silently lost.  The display
    // update must happen BEFORE the trigger fires, not after.
    //
    // Absolute hang-guard: if GDO0 is stuck HIGH (constant ambient carrier)
    // the state never changes, so the 20 ms end-of-burst check never fires.
    // The deadline below guarantees we always escape within 10 seconds.
    uint32_t cap_deadline = micros() + 10000000UL;  // 10 s max

    while (s_cap.count < RF_CAPTURE_MAX_SAMPLES) {
        bool cur = (digitalRead(CC1101_GDO0) == HIGH);
        if (cur != last_state) {
            uint32_t now = micros();
            s_cap.samples[s_cap.count++] = (uint16_t)min(now - last_us, (uint32_t)65535);
            last_us    = now;
            last_state = cur;
        }
        // End-of-burst: 20 ms of no carrier = transmission is done
        if (!last_state && (micros() - last_us) > 20000) break;
        // Absolute timeout — escape if GDO0 is stuck HIGH (strong constant carrier)
        if (micros() > cap_deadline) break;
    }

    if (s_cap.count < 8) {
        show_error("Capture too short"); delay(2000); rf_deinit(); return;
    }

    // Auto-log to SD if available
    _auto_log_capture(s_cap);

    // Save to chosen filesystem (SD or Device)
    const char* prefix;
    fs::FS& save_fs = _pick_save_fs(prefix);
    char fname[64];
    snprintf(fname, sizeof(fname), "%s/cap_%lu.raw", prefix, millis());
    File f = save_fs.open(fname, "w");
    if (f) {
        f.write((uint8_t*)&s_cap.freq,  sizeof(float));
        f.write(&s_cap.mod, 1);
        f.write((uint8_t*)&s_cap.count, sizeof(uint32_t));
        f.write((uint8_t*)s_cap.samples, s_cap.count * sizeof(uint16_t));
        f.close();
        strncpy(s_cap.filename, fname, 31);
    }

    display_clear();
    draw_header("Captured!");
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
    M5.Lcd.setCursor(4, CONTENT_Y + 2);
    M5.Lcd.printf("Samples: %lu\nFreq: %.2f MHz\nSaved: %s",
        s_cap.count, s_cap.freq, fname);
    draw_footer("", "B:continue");
    while (!M5.BtnB.wasPressed()) { M5.update(); delay(20); }
    rf_deinit();
}

// ─── Replay current capture ───────────────────────────────────
void rf_replay_run() {
    if (s_cap.count == 0) {
        show_error("No capture in memory.\nCapture a signal first.");
        delay(2000); return;
    }

    if (!rf_init()) { show_error("CC1101 not found!"); delay(2000); return; }

    ELECHOUSE_cc1101.setMHZ(s_cap.freq);

    // Async OOK TX: in async serial mode (PKTCTRL0 PKT_FORMAT=11) GDO0 becomes
    // a DATA INPUT — driving it HIGH transmits the carrier, LOW kills it.
    // Without this, SetTx() goes into FIFO mode where GDO0 is a chip output;
    // bit-banging it from the ESP32 does nothing to the RF signal.
    // 0x32 = 0b00110010: no whitening | PKT_FORMAT=11 (async serial) | no CRC | infinite length
    ELECHOUSE_cc1101.SpiWriteReg(0x12, 0x30); // MDMCFG2: OOK, no sync word
    ELECHOUSE_cc1101.SpiWriteReg(0x08, 0x32); // PKTCTRL0: async serial TX (PKT_FORMAT=11), infinite pkt
    pinMode(CC1101_GDO0, OUTPUT);
    digitalWrite(CC1101_GDO0, LOW);           // idle — no carrier before TX starts
    ELECHOUSE_cc1101.SetTx();

    display_clear();
    draw_header("RF Replay");
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
    M5.Lcd.setCursor(4, CONTENT_Y + 2);
    M5.Lcd.printf("%.2f MHz  OOK\nSamples: %lu\nA:replay  B:stop",
        s_cap.freq, s_cap.count);
    draw_footer("A:replay", "B:stop");

    // How many times to repeat the pulse train per button press.
    // Real OOK remotes transmit the same code 3-8× in rapid succession;
    // the receiver confirms the command only after seeing multiple identical
    // packets.  A single transmission is almost always ignored.
#define RF_REPLAY_REPS    5    // repetitions per press
#define RF_REPLAY_GAP_MS  50  // gap between reps (ms) — matches typical remote cadence

    uint32_t tx_count  = 0;
    bool     user_stop = false;

    // Flush any button state carried from menu navigation (e.g. an A-press
    // used to scroll the menu to "Replay last" still pending in wasPressed()).
    // Also waits for A to be physically released if it is still held down
    // from the selection gesture.  500 ms is long enough for any residual
    // M5Unified debounce window; the user will barely notice the pause.
    delay(500);
    M5.update();

    while (!user_stop) {
        M5.update();
        if (M5.BtnA.wasPressed()) {
            for (int rep = 0; rep < RF_REPLAY_REPS && !user_stop; rep++) {
                // Show which repetition we're on (between bursts, not inside them)
                M5.Lcd.setTextColor(CLR_ACCENT, CLR_BG);
                M5.Lcd.setCursor(4, CONTENT_Y + 54);
                M5.Lcd.printf("Burst %d/%d...       ", rep + 1, RF_REPLAY_REPS);

                // ── Tight bit-bang loop — no SPI/display inside ──────────
                // samples[0] = first carrier-ON duration (even indices = ON),
                // samples[1] = first carrier-OFF duration, etc.
                for (uint32_t i = 0; i < s_cap.count; i++) {
                    digitalWrite(CC1101_GDO0, (i % 2 == 0) ? HIGH : LOW);
                    delayMicroseconds(s_cap.samples[i]);
                }
                digitalWrite(CC1101_GDO0, LOW);  // ensure carrier off after burst

                // ── Inter-repetition gap — poll BtnB here so the user can stop ──
                // Plain delay() would block M5.update(), swallowing any button press
                // during the gap.  Instead we loop with short sleeps + M5.update().
                if (rep < RF_REPLAY_REPS - 1) {
                    uint32_t gap_start = millis();
                    while (millis() - gap_start < (uint32_t)RF_REPLAY_GAP_MS) {
                        M5.update();
                        if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) {
                            user_stop = true;
                            break;
                        }
                        delay(5);
                    }
                }
            }
            if (!user_stop) {
                tx_count++;
                M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
                M5.Lcd.setCursor(4, CONTENT_Y + 54);
                M5.Lcd.printf("Sent: %lu x%d      ", tx_count, RF_REPLAY_REPS);
                // Wait until BtnA is physically released (up to 600 ms) before
                // re-enabling replay.  A single M5.update() drain is not enough
                // because some M5Unified builds keep wasPressed() true while the
                // button is held, causing the outer loop to fire another burst
                // the instant it re-checks — making replay appear to loop forever.
                {
                    uint32_t rel_deadline = millis() + 600;
                    while (millis() < rel_deadline) {
                        M5.update();
                        if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) {
                            user_stop = true;
                            break;
                        }
                        if (!M5.BtnA.isPressed()) break;  // A released — safe to continue
                        delay(5);
                    }
                }
                if (!user_stop) M5.update(); // one final clean drain
            }
        }
        if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) user_stop = true;
        if (!user_stop) delay(20);
    }
    rf_deinit();
}

// ─── Replay from file ─────────────────────────────────────────
void rf_replay_file_run() {
    // List capture files
    File dir = LittleFS.open(CAPTURES_DIR);
    if (!dir) { show_error("No captures dir"); delay(2000); return; }

    Menu fm("Captures", "A:scroll", "B:select");
    String files[RF_CAPTURE_MAX_FILES];
    int fcount = 0;

    File entry = dir.openNextFile();
    while (entry && fcount < RF_CAPTURE_MAX_FILES) {
        if (!entry.isDirectory()) {
            // entry.name() on ESP32 SPIFFS returns the bare filename only
            // ("cap_12345.raw"), not the full path.  LittleFS.open() needs the
            // full path or it silently fails.  Build it from CAPTURES_DIR.
            String full = String(CAPTURES_DIR) + "/" + String(entry.name());
            files[fcount] = full;
            fm.add(entry.name(), ">");   // show short name in the menu
            fcount++;
        }
        entry = dir.openNextFile();
    }

    if (!fcount) { show_error("No capture files found"); delay(2000); return; }
    fm.add("< Back", " ");
    fm.draw();

    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed()) fm.scroll_down();
        if (M5.BtnB.wasPressed()) {
            int sel = fm.selected();
            if (sel == fcount) return;
            // Load file into s_cap
            File f = LittleFS.open(files[sel]);
            if (f) {
                f.read((uint8_t*)&s_cap.freq, sizeof(float));
                f.read(&s_cap.mod, 1);
                f.read((uint8_t*)&s_cap.count, sizeof(uint32_t));
                s_cap.count = min(s_cap.count, (uint32_t)RF_CAPTURE_MAX_SAMPLES);
                f.read((uint8_t*)s_cap.samples, s_cap.count * sizeof(uint16_t));
                f.close();
                rf_replay_run();
                fm.draw();
            }
        }
        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) return;
        delay(10);
    }
}

// ─── Config ───────────────────────────────────────────────────
// ─── Band Select ─────────────────────────────────────────────
// Let user pick 433 / 868 / 915 MHz band.  Saves to config,
// updates g_detected_band, re-inits CC1101, and repopulates presets.
static void _band_select_run() {
    const RFBand bands[] = { BAND_433, BAND_868, BAND_915 };
    const int    NUM_BANDS = 3;

    // Find the index of the currently active band
    int sel = 0;
    for (int i = 0; i < NUM_BANDS; i++) {
        if (bands[i] == g_detected_band) { sel = i; break; }
    }

    display_clear();
    draw_header("Band Select");
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
    M5.Lcd.setCursor(4, CONTENT_Y + 2);
    M5.Lcd.print("A: cycle   B: save & apply");

    while (true) {
        // Draw current selection
        M5.Lcd.fillRect(0, CONTENT_Y + 16, DISP_W, 50, CLR_BG);

        for (int i = 0; i < NUM_BANDS; i++) {
            int xpos = 10 + i * 76;
            int ypos = CONTENT_Y + 24;
            if (i == sel) {
                M5.Lcd.setTextSize(3);
                M5.Lcd.setTextColor(CLR_PRIMARY, CLR_BG);
            } else {
                M5.Lcd.setTextSize(2);
                M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
            }
            M5.Lcd.setCursor(xpos, ypos);
            M5.Lcd.print(band_label(bands[i]));
        }

        // Show active indicator
        M5.Lcd.setTextSize(1);
        M5.Lcd.setTextColor(CLR_BRIGHT, CLR_BG);
        M5.Lcd.setCursor(10 + sel * 76, CONTENT_Y + 50);
        M5.Lcd.print("^^^");

        M5.update();
        if (M5.BtnA.wasPressed()) {
            sel = (sel + 1) % NUM_BANDS;
        }
        if (M5.BtnB.wasPressed()) {
            RFBand new_band = bands[sel];
            if (new_band != g_detected_band) {
                // Update globals and config
                g_detected_band      = new_band;
                g_cfg.rf_band        = (uint8_t)new_band;
                g_cfg.rf_freq        = band_default_freq(new_band);
                config_save();

                // Re-init CC1101 at the new frequency
                ELECHOUSE_cc1101.setMHZ(g_cfg.rf_freq);
                ELECHOUSE_cc1101.setPA(10);
                ELECHOUSE_cc1101.SetRx();

                // Re-populate presets for the new band
                populate_rf_presets();

                char msg[40];
                snprintf(msg, sizeof(msg), "Band set: %s MHz", band_label(new_band));
                show_success(msg);
            } else {
                show_success("Band unchanged");
            }
            delay(1200);
            return;
        }
        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) return;
        delay(50);
    }
}

// ─── Frequency Adjust ────────────────────────────────────────
static void _freq_adjust_run() {
    display_clear();
    draw_header("Frequency");

    float freq = g_cfg.rf_freq;
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
    M5.Lcd.setCursor(4, CONTENT_Y + 2);
    M5.Lcd.print("BtnA: +0.1 MHz    B: save");

    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed()) {
            freq += 0.1f;
            if (freq > band_max_freq(g_detected_band)) freq = band_min_freq(g_detected_band);
        }
        if (M5.BtnA.pressedFor(LONG_PRESS_MS)) {
            freq -= 0.1f;
            if (freq < band_min_freq(g_detected_band)) freq = band_max_freq(g_detected_band);
        }
        M5.Lcd.fillRect(0, CONTENT_Y + 16, DISP_W, 30, CLR_BG);
        M5.Lcd.setTextSize(3);
        M5.Lcd.setTextColor(CLR_PRIMARY, CLR_BG);
        M5.Lcd.setCursor(4, CONTENT_Y + 18);
        M5.Lcd.printf("%.2f", freq);
        M5.Lcd.setTextSize(2);
        M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
        M5.Lcd.print(" MHz");

        if (M5.BtnB.wasPressed()) {
            g_cfg.rf_freq = freq;
            config_save();
            show_success("Frequency saved!");
            delay(1200);
            return;
        }
        delay(50);
    }
}

// ─── Config Menu ─────────────────────────────────────────────
void rf_config_run() {
    char cfg_title[32];
    snprintf(cfg_title, sizeof(cfg_title), "Config [%s MHz]", band_label(g_detected_band));
    Menu cm(cfg_title);
    cm.add("Band Select",   "B");
    cm.add("Frequency",     "F");
    cm.add("< Back",        " ");
    cm.draw();

    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed()) cm.scroll_down();
        if (M5.BtnB.wasPressed()) {
            switch(cm.selected()) {
                case 0: _band_select_run(); break;
                case 1: _freq_adjust_run(); break;
                case 2: return;
            }
            delay(350);
            M5.update();
            // Refresh title in case band changed
            snprintf(cfg_title, sizeof(cfg_title), "Config [%s MHz]", band_label(g_detected_band));
            cm.set_title(cfg_title);
            cm.draw();
        }
        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) return;
        delay(10);
    }
}

// ─── Presets ──────────────────────────────────────────────────
void rf_presets_run() {
    populate_rf_presets();
    Menu pm("RF Presets", "A:scroll", "B:select");
    for (int i = 0; i < s_preset_count; i++) pm.add(s_presets[i].name, ">");
    pm.add("< Back", " ");
    pm.draw();

    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed()) pm.scroll_down();
        if (M5.BtnB.wasPressed()) {
            int sel = pm.selected();
            if (sel == s_preset_count) return;
            if (s_presets[sel].freq > 0) {
                g_cfg.rf_freq      = s_presets[sel].freq;
                g_cfg.rf_modulation = s_presets[sel].mod;
                config_save();
                char msg[48];
                snprintf(msg, sizeof(msg), "Set to %.2f MHz", g_cfg.rf_freq);
                show_success(msg);
                delay(1200);
            }
            pm.draw();
        }
        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) return;
        delay(10);
    }
}

// ─── Sub-GHz Jam Detect ───────────────────────────────────────
// Monitors the detected band's default frequency for sustained high signal
// that could indicate a jammer.
#define JAM_RSSI_THRESH  -70   // dBm — above this = strong/suspicious
#define JAM_CONSEC_HITS   3    // sweeps above threshold before alarm

void rf_jam_detect_run() {
    if (!rf_init()) { show_error("CC1101 not found!\nCheck RF Pack wiring."); delay(2000); return; }

    const float jam_freq = band_default_freq(g_detected_band);

    display_clear();
    char jam_hdr[24];
    snprintf(jam_hdr, sizeof(jam_hdr), "Jam Detect %s", band_label(g_detected_band));
    draw_header(jam_hdr);
    draw_footer("", "B:stop");

    int     rssi_avg   = -120;
    int     hot_streak = 0;
    bool    jam_flag   = false;
    uint8_t spinner    = 0;

    ELECHOUSE_cc1101.setMHZ(jam_freq);
    ELECHOUSE_cc1101.SetRx();

    while (true) {
        M5.update();
        if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) break;

        // Sample band center freq (4 readings averaged)
        delayMicroseconds(2500);
        int sum = 0;
        for (int k = 0; k < 4; k++) {
            sum += ELECHOUSE_cc1101.getRssi();
            delayMicroseconds(400);
        }
        rssi_avg = sum / 4;
        if (rssi_avg > JAM_RSSI_THRESH) {
            if (++hot_streak >= JAM_CONSEC_HITS) jam_flag = true;
        } else {
            hot_streak = 0;
            jam_flag   = false;
        }

        uint16_t col = jam_flag    ? CLR_ERR  :
                       rssi_avg > -85 ? CLR_WARN : CLR_PRIMARY;
        int      bar = map(constrain(rssi_avg, -120, -20), -120, -20, 0, DISP_W - 8);

        M5.Lcd.fillRect(0, CONTENT_Y, DISP_W, CONTENT_H, CLR_BG);
        M5.Lcd.setTextSize(2);
        M5.Lcd.setTextColor(col, CLR_BG);
        M5.Lcd.setCursor(4, CONTENT_Y + 4);
        M5.Lcd.printf("%.2f MHz", jam_freq);

        M5.Lcd.setTextSize(3);
        M5.Lcd.setCursor(4, CONTENT_Y + 28);
        M5.Lcd.printf("%d", rssi_avg);
        M5.Lcd.setTextSize(1);
        M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
        M5.Lcd.print(" dBm");

        M5.Lcd.fillRect(4, CONTENT_Y + 60, DISP_W - 8, 10, CLR_DARK);
        if (bar > 0) M5.Lcd.fillRect(4, CONTENT_Y + 60, bar, 10, col);

        M5.Lcd.setTextSize(1);
        M5.Lcd.setCursor(4, CONTENT_Y + 76);
        if (jam_flag) {
            M5.Lcd.setTextColor(CLR_ERR, CLR_BG);
            M5.Lcd.print("!! JAM DETECTED !!");
        } else {
            M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
            M5.Lcd.print("Clear");
        }

        draw_spinner(DISP_W - 20, CONTENT_Y + 2, spinner++);
        delay(20);
    }
    rf_deinit();
}

// ─── Storage choice helper ────────────────────────────────────
// When SD is available, let user pick save destination.
// Returns pointer to filesystem (LittleFS or SD) and sets out_prefix.
// If SD not available, returns LittleFS immediately with no prompt.
static fs::FS& _pick_save_fs(const char*& out_prefix) {
    if (!g_sd_ready) {
        out_prefix = CAPTURES_DIR;
        return LittleFS;
    }

    display_clear();
    draw_header("Save To?");
    Menu sm("Storage", "A:scroll", "B:select");
    sm.add("SD Card",  "S");
    sm.add("Device",   "D");
    sm.draw();

    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed()) sm.scroll_down();
        if (M5.BtnB.wasPressed()) {
            if (sm.selected() == 0) {
                // Idle CC1101 and deassert all RF CS — 924 has no SPI buffer
                ELECHOUSE_cc1101.SpiStrobe(0x36); // SIDLE
                delay(5);
                digitalWrite(CC1101_CS, HIGH);
                digitalWrite(NRF24_CS, HIGH);
                delay(10);
                // Remount SD — CC1101 driver reconfigures SPI settings
                SD.end();
                SPI.end();
                delay(10);
                SPI.begin(RF_SPI_SCK, RF_SPI_MISO, RF_SPI_MOSI);
                delay(10);
                if (!SD.begin(SD_CS, SPI)) {
                    show_error("SD remount failed");
                    delay(2000);
                    out_prefix = CAPTURES_DIR;
                    return LittleFS; // fallback
                }
                delay(10);
                // SD card — ensure /captures dir exists
                if (!SD.exists("/captures")) SD.mkdir("/captures");
                out_prefix = "/captures";
                return SD;
            } else {
                out_prefix = CAPTURES_DIR;
                return LittleFS;
            }
        }
        delay(10);
    }
}

// ─── Auto-capture logging to SD ──────────────────────────────
// If SD is available, auto-save every capture with timestamp.
// Called after any successful capture.
static void _auto_log_capture(const RFCapture& cap) {
    if (!g_sd_ready) return;

    // Idle CC1101 and deassert all RF CS — 924 has no SPI buffer
    ELECHOUSE_cc1101.SpiStrobe(0x36); // SIDLE
    delay(5);
    digitalWrite(CC1101_CS, HIGH);
    digitalWrite(NRF24_CS, HIGH);
    delay(10);

    // Remount SD — CC1101 driver reconfigures SPI settings
    SD.end();
    SPI.end();
    delay(10);
    SPI.begin(RF_SPI_SCK, RF_SPI_MISO, RF_SPI_MOSI);
    delay(10);
    if (!SD.begin(SD_CS, SPI)) return; // silent fail on auto-log
    delay(10);

    // Ensure /captures dir exists on SD
    if (!SD.exists("/captures")) SD.mkdir("/captures");

    // Build filename with uptime-based timestamp (no RTC on StickS3)
    char fname[64];
    uint32_t sec = millis() / 1000;
    uint32_t hr  = sec / 3600;
    uint32_t mn  = (sec % 3600) / 60;
    uint32_t sc  = sec % 60;
    snprintf(fname, sizeof(fname), "/captures/auto_%02lu-%02lu-%02lu_%.0fMHz.raw",
             hr, mn, sc, cap.freq);

    File f = SD.open(fname, "w");
    if (f) {
        f.write((uint8_t*)&cap.freq, sizeof(float));
        f.write(&cap.mod, 1);
        f.write((uint8_t*)&cap.count, sizeof(uint32_t));
        f.write((uint8_t*)cap.samples, cap.count * sizeof(uint16_t));
        f.close();
        Serial.printf("[RF] Auto-logged capture to SD: %s\n", fname);

        // Also export as .sub for Flipper interop
        char sub_name[64];
        snprintf(sub_name, sizeof(sub_name), "/captures/auto_%02lu-%02lu-%02lu_%.0fMHz.sub",
                 hr, mn, sc, cap.freq);
        flipper_sub_export(SD, sub_name, cap);
        Serial.printf("[RF] Auto-logged .sub to SD: %s\n", sub_name);
    }
}

// ─── Export current capture as .sub ──────────────────────────
static void _export_as_sub() {
    if (s_cap.count < 4) {
        show_error("No capture to export");
        delay(2000);
        return;
    }

    const char* prefix;
    fs::FS& fs = _pick_save_fs(prefix);

    char fname[64];
    snprintf(fname, sizeof(fname), "%s/cap_%lu.sub", prefix, millis());

    if (flipper_sub_export(fs, fname, s_cap)) {
        display_clear();
        draw_header("Exported!");
        M5.Lcd.setTextSize(1);
        M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
        M5.Lcd.setCursor(4, CONTENT_Y + 4);
        M5.Lcd.printf("%.2f MHz  %lu pulses", s_cap.freq, s_cap.count);
        M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
        M5.Lcd.setCursor(4, CONTENT_Y + 20);
        M5.Lcd.print("Flipper .sub saved!");
        M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
        M5.Lcd.setCursor(4, CONTENT_Y + 36);
        M5.Lcd.print(fname);
        draw_footer("", "B:ok");
        while (true) {
            M5.update();
            if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) break;
            delay(10);
        }
    } else {
        show_error("Export failed!");
        delay(2000);
    }
}

// ─── Recon Sweep Mode ────────────────────────────────────────
// Automated full-band scan across sub-GHz and 2.4 GHz.
// Logs RSSI readings with timestamps to CSV on SD card.
// Walk through a building → get a complete RF activity map.
static void _recon_sweep_run() {
    if (!g_sd_ready) {
        show_error("Recon requires SD card!\nInsert microSD.");
        delay(2000);
        return;
    }

    if (!rf_init()) {
        show_error("CC1101 not found!");
        delay(2000);
        return;
    }

    // Idle CC1101 and deassert all RF CS — 924 has no SPI buffer
    ELECHOUSE_cc1101.SpiStrobe(0x36); // SIDLE
    delay(5);
    digitalWrite(CC1101_CS, HIGH);
    digitalWrite(NRF24_CS, HIGH);
    delay(10);

    // Remount SD — CC1101 driver reconfigures SPI settings
    SD.end();
    SPI.end();
    delay(10);
    SPI.begin(RF_SPI_SCK, RF_SPI_MISO, RF_SPI_MOSI);
    delay(10);
    if (!SD.begin(SD_CS, SPI)) {
        show_error("SD remount failed");
        delay(2000);
        return;
    }
    delay(10);

    // Create CSV log file
    if (!SD.exists("/recon")) SD.mkdir("/recon");
    char csv_path[64];
    uint32_t sec = millis() / 1000;
    snprintf(csv_path, sizeof(csv_path), "/recon/sweep_%lu.csv", sec);

    File csv = SD.open(csv_path, "w");
    if (!csv) {
        show_error("Can't create log file!");
        delay(2000);
        rf_deinit();
        return;
    }

    // CSV header
    csv.println("time_ms,band,freq_mhz,rssi_dbm,source");

    display_clear();
    draw_header("Recon Sweep");
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
    M5.Lcd.setCursor(4, CONTENT_Y + 2);
    M5.Lcd.print("Scanning all bands...");
    M5.Lcd.setCursor(4, CONTENT_Y + 14);
    M5.Lcd.printf("Log: %s", csv_path);
    draw_footer("", "B:stop");

    // Define sub-GHz sweep ranges based on detected band
    float sub_min, sub_max, sub_step;
    const char* sub_band_name;
    switch (g_detected_band) {
        case BAND_868:
            sub_min = 863.0f; sub_max = 870.0f; sub_step = 0.5f;
            sub_band_name = "868";
            break;
        case BAND_915:
            sub_min = 902.0f; sub_max = 928.0f; sub_step = 1.0f;
            sub_band_name = "915";
            break;
        case BAND_433:
        default:
            sub_min = 300.0f; sub_max = 464.0f; sub_step = 2.0f;
            sub_band_name = "433";
            break;
    }

    // Also scan common specific frequencies for all bands
    // These are the most common frequencies for garage doors, keyfobs, etc.
    float hot_freqs_433[] = { 300.00f, 310.00f, 315.00f, 318.00f, 390.00f,
                              418.00f, 433.42f, 433.92f, 434.42f, 464.00f };
    float hot_freqs_868[] = { 863.00f, 868.00f, 868.10f, 868.35f, 869.50f };
    float hot_freqs_915[] = { 902.00f, 906.00f, 910.00f, 915.00f, 920.00f, 925.00f, 928.00f };

    float* hot_freqs;
    int    hot_count;
    switch (g_detected_band) {
        case BAND_868: hot_freqs = hot_freqs_868; hot_count = 5; break;
        case BAND_915: hot_freqs = hot_freqs_915; hot_count = 7; break;
        default:       hot_freqs = hot_freqs_433; hot_count = 10; break;
    }

    uint32_t sample_count = 0;
    uint32_t sweep_num    = 0;
    int      peak_rssi    = -120;
    float    peak_freq    = 0;
    uint8_t  spinner      = 0;
    bool     running      = true;

    while (running) {
        sweep_num++;

        // ── Sub-GHz sweep: scan hot frequencies ──────────────────
        for (int i = 0; i < hot_count && running; i++) {
            M5.update();
            if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) {
                running = false;
                break;
            }

            ELECHOUSE_cc1101.setMHZ(hot_freqs[i]);
            ELECHOUSE_cc1101.SetRx();
            delayMicroseconds(2500);

            // Average 4 RSSI readings
            int sum = 0;
            for (int r = 0; r < 4; r++) {
                sum += ELECHOUSE_cc1101.getRssi();
                delayMicroseconds(300);
            }
            int rssi = sum / 4;

            // Log to CSV
            csv.printf("%lu,%s,%.2f,%d,CC1101\n", millis(), sub_band_name, hot_freqs[i], rssi);
            sample_count++;

            if (rssi > peak_rssi) {
                peak_rssi = rssi;
                peak_freq = hot_freqs[i];
            }
        }

        // ── 2.4 GHz sweep (NRF24 channels) ──────────────────────
        // NRF24 can scan 2400-2525 MHz in 1 MHz steps via channel register.
        // We need to briefly init NRF24, scan, then give SPI back to CC1101.
        if (g_nrf_detected && running) {
            // De-init CC1101 first (SPI sharing)
            rf_deinit();

            // Quick NRF24 channel scan
            if (radio.begin(&SPI, NRF24_CE, NRF24_CS)) {
                radio.setAutoAck(false);
                radio.stopListening();
                radio.setDataRate(RF24_2MBPS);

                // Scan channels 0-125 (2400-2525 MHz) in steps of 5
                for (int ch = 0; ch <= 125 && running; ch += 5) {
                    M5.update();
                    if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) {
                        running = false;
                        break;
                    }

                    radio.setChannel(ch);
                    radio.startListening();
                    delayMicroseconds(300);
                    bool signal = radio.testRPD();
                    radio.stopListening();

                    float freq_24 = 2400.0f + (float)ch;
                    int rssi_24 = signal ? -30 : -90;  // RPD only gives above/below -64 dBm

                    csv.printf("%lu,2400,%.0f,%d,NRF24\n", millis(), freq_24, rssi_24);
                    sample_count++;
                }

                radio.powerDown();
            }
            g_nrf_ready = false;

            // Re-init CC1101 for next sub-GHz sweep
            if (!rf_init()) {
                running = false;
            }
        }

        // ── Update display ───────────────────────────────────────
        if (running) {
            M5.Lcd.fillRect(0, CONTENT_Y, DISP_W, CONTENT_H, CLR_BG);
            M5.Lcd.setTextSize(1);

            M5.Lcd.setTextColor(CLR_PRIMARY, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 2);
            M5.Lcd.printf("Sweep #%lu", sweep_num);

            M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 16);
            M5.Lcd.printf("Samples: %lu", sample_count);

            M5.Lcd.setCursor(4, CONTENT_Y + 28);
            if (peak_rssi > -100) {
                M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
                M5.Lcd.printf("Peak: %.2f MHz %d dBm", peak_freq, peak_rssi);
            } else {
                M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
                M5.Lcd.print("No strong signals yet");
            }

            // Reset peak each sweep to show current activity
            peak_rssi = -120;
            peak_freq = 0;

            M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 44);
            M5.Lcd.printf("Uptime: %lus", millis() / 1000);

            draw_spinner(DISP_W - 20, CONTENT_Y + 2, spinner++);
            draw_footer("", "B:stop");
        }

        // Flush CSV periodically
        if (sweep_num % 5 == 0) csv.flush();
    }

    csv.close();
    rf_deinit();

    // Final summary
    display_clear();
    draw_header("Recon Complete");
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
    M5.Lcd.setCursor(4, CONTENT_Y + 4);
    M5.Lcd.printf("%lu samples logged", sample_count);
    M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
    M5.Lcd.setCursor(4, CONTENT_Y + 18);
    M5.Lcd.printf("%lu sweeps", sweep_num);
    M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
    M5.Lcd.setCursor(4, CONTENT_Y + 34);
    M5.Lcd.print(csv_path);
    draw_footer("", "B:ok");
    while (true) {
        M5.update();
        if (M5.BtnB.wasPressed() || M5.BtnB.pressedFor(LONG_PRESS_MS)) break;
        delay(10);
    }
}

// ─── Replay from file (SD or Device) ─────────────────────────
// Enhanced version that browses both SD and LittleFS for .raw files.
static void _replay_file_with_choice() {
    // Let user pick source if SD available
    bool use_sd = false;

    if (g_sd_ready) {
        Menu src("Load From", "A:scroll", "B:select");
        src.add("SD Card",  "S");
        src.add("Device",   "D");
        src.add("< Back",   " ");
        src.draw();

        while (true) {
            M5.update();
            if (M5.BtnA.wasPressed()) src.scroll_down();
            if (M5.BtnB.wasPressed()) {
                if (src.selected() == 0)      { use_sd = true;  break; }
                else if (src.selected() == 1) { use_sd = false; break; }
                else return;
            }
            if (M5.BtnB.pressedFor(LONG_PRESS_MS)) return;
            delay(10);
        }
    }

    // Idle CC1101 and release SPI before filesystem access
    ELECHOUSE_cc1101.SpiStrobe(0x36); // SIDLE
    delay(5);
    digitalWrite(CC1101_CS, HIGH);
    digitalWrite(NRF24_CS, HIGH);
    delay(10);

    // If using SD, remount it — the CC1101 driver reconfigures SPI settings
    // (clock, mode) and a simple CS toggle isn't enough to restore SD comms.
    // Must SD.end() first to avoid ESP32 Arduino core 3.x double-mount bug.
    if (use_sd) {
        SD.end();
        SPI.end();
        delay(10);
        SPI.begin(RF_SPI_SCK, RF_SPI_MISO, RF_SPI_MOSI);
        delay(10);
        if (!SD.begin(SD_CS, SPI)) {
            show_error("SD remount failed");
            delay(2000);
            return;
        }
        delay(10);
    }

    fs::FS& fs = use_sd ? (fs::FS&)SD : (fs::FS&)LittleFS;
    const char* scan_dir = use_sd ? "/subghz" : CAPTURES_DIR;

    // ── Collect ALL matching filenames into a dynamic list ───────
    // We scan the directory once and store every .raw / .sub path,
    // then paginate the menu display (14 files per page).

    // Count files first to size the array
    File dir = fs.open(scan_dir);
    if (!dir) { show_error("No files dir"); delay(2000); return; }

    int total_files = 0;
    File entry = dir.openNextFile();
    while (entry) {
        if (!entry.isDirectory()) {
            const char* raw = entry.name();
            int nlen = strlen(raw);
            if ((nlen > 4 && strcasecmp(raw + nlen - 4, ".raw") == 0) ||
                (nlen > 4 && strcasecmp(raw + nlen - 4, ".sub") == 0)) {
                total_files++;
            }
        }
        entry = dir.openNextFile();
    }
    dir.close();

    if (!total_files) { show_error("No capture files found"); delay(2000); return; }

    // Allocate and fill the path array
    String* all_files = new String[total_files];
    if (!all_files) { show_error("Out of memory"); delay(2000); return; }

    dir = fs.open(scan_dir);
    int idx = 0;
    entry = dir.openNextFile();
    while (entry && idx < total_files) {
        if (!entry.isDirectory()) {
            const char* raw = entry.name();
            int nlen = strlen(raw);
            if ((nlen > 4 && strcasecmp(raw + nlen - 4, ".raw") == 0) ||
                (nlen > 4 && strcasecmp(raw + nlen - 4, ".sub") == 0)) {
                if (raw[0] == '/') {
                    all_files[idx] = String(raw);
                } else {
                    all_files[idx] = String(scan_dir) + "/" + String(raw);
                }
                idx++;
            }
        }
        entry = dir.openNextFile();
    }
    dir.close();

    // ── Paginated file browser ──────────────────────────────────
    #define FILES_PER_PAGE 14   // 16 menu slots minus "Next >" and "< Back"

    int page = 0;

    while (true) {
        int page_start = page * FILES_PER_PAGE;
        int page_count = min(FILES_PER_PAGE, total_files - page_start);
        bool has_next = (page_start + page_count) < total_files;
        bool has_prev = page > 0;

        // Build page title with count
        char page_title[32];
        if (total_files <= FILES_PER_PAGE) {
            snprintf(page_title, sizeof(page_title), "Files (%d)", total_files);
        } else {
            snprintf(page_title, sizeof(page_title), "Files %d-%d/%d",
                     page_start + 1, page_start + page_count, total_files);
        }

        Menu fm(page_title, "A:scroll", "B:select");

        for (int i = 0; i < page_count; i++) {
            const char* short_name = strrchr(all_files[page_start + i].c_str(), '/');
            fm.add(short_name ? short_name + 1 : all_files[page_start + i].c_str(), ">");
        }

        if (has_next) fm.add("Next >",  "+");
        if (has_prev) fm.add("< Prev",  "-");
        fm.add("< Back",  " ");
        fm.draw();

        bool rebuild = false;
        while (!rebuild) {
            M5.update();
            if (M5.BtnA.wasPressed()) fm.scroll_down();
            if (M5.BtnB.wasPressed()) {
                int sel = fm.selected();

                // Figure out which action this slot maps to
                if (sel < page_count) {
                    // It's a file
                    int file_idx = page_start + sel;
                    const char* fpath = all_files[file_idx].c_str();
                    int plen = strlen(fpath);

                    if (plen > 4 && strcasecmp(fpath + plen - 4, ".sub") == 0) {
                        if (flipper_sub_import(fs, fpath, s_cap)) {
                            rf_replay_run();
                        } else {
                            show_error("Failed to parse .sub");
                            delay(2000);
                        }
                    } else {
                        File f = fs.open(fpath);
                        if (f) {
                            f.read((uint8_t*)&s_cap.freq, sizeof(float));
                            f.read(&s_cap.mod, 1);
                            f.read((uint8_t*)&s_cap.count, sizeof(uint32_t));
                            s_cap.count = min(s_cap.count, (uint32_t)RF_CAPTURE_MAX_SAMPLES);
                            f.read((uint8_t*)s_cap.samples, s_cap.count * sizeof(uint16_t));
                            f.close();
                            rf_replay_run();
                        }
                    }
                    fm.draw();
                } else {
                    // Navigation item — figure out which one
                    int nav_idx = sel - page_count;
                    int nav_slot = 0;
                    if (has_next && nav_idx == nav_slot) { page++; rebuild = true; nav_slot++; }
                    else {
                        if (has_next) nav_slot++;
                        if (has_prev && nav_idx == nav_slot) { page--; rebuild = true; nav_slot++; }
                        else {
                            // Must be "< Back"
                            delete[] all_files;
                            return;
                        }
                    }
                }
            }
            if (M5.BtnB.pressedFor(LONG_PRESS_MS)) {
                delete[] all_files;
                return;
            }
            delay(10);
        }
    }
    // (unreachable, but clean up for safety)
    delete[] all_files;
}

// ─── Entry point ──────────────────────────────────────────────
void rf_module_run() {
    char rf_title[24];
    snprintf(rf_title, sizeof(rf_title), "Sub-GHz");
    Menu m(rf_title);
    m.add("Scan",           "S");
    m.add("Replay Last",    "R");
    m.add("Replay File",    "F");
    m.add("Export .sub",    "<");
    m.add("Recon Sweep",    "~");
    m.add("Presets",        "P");
    m.add("Config",         "*");
    m.add("Jam Detect",     "J");
    m.add("< Back",         " ");
    m.draw();

    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed()) m.scroll_down();
        if (M5.BtnB.wasPressed()) {
            switch(m.selected()) {
                case 0: rf_scan_run();              break;
                case 1: rf_replay_run();            break;
                case 2: _replay_file_with_choice(); break;
                case 3: _export_as_sub();           break;
                case 4: _recon_sweep_run();         break;
                case 5: rf_presets_run();           break;
                case 6: rf_config_run();            break;
                case 7: rf_jam_detect_run();        break;
                case 8: return;
            }
            // Flush any long-press / residual button event that may have fired
            // inside the sub-function.  Without this, the outer loop can see a
            // stale wasPressed() or pressedFor() and immediately fire another
            // selection or exit the RF module entirely (phantom press).
            delay(350);
            M5.update();
            // Refresh title in case band changed via Config → Band Select
            m.draw();
        }
        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) return;
        delay(10);
    }
}

// ─── Headless RSSI (used by remote_ctrl web panel) ────────────
int rf_rssi() {
    if (!g_rf_ready) return -120;
    return ELECHOUSE_cc1101.getRssi();
}
