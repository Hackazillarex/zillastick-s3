#include "flipper_sub.h"
#include "../../core/display.h"
#include "../../core/menu.h"
#include "../../globals.h"
#include <M5Unified.h>
#include <LittleFS.h>
#include <SD.h>
#include <ELECHOUSE_CC1101_SRC_DRV.h>

// ─────────────────────────────────────────────────────────────
//  Flipper Zero .sub RAW Format
//  -------------------------------------------------
//  Filetype: Flipper SubGhz RAW File
//  Version: 1
//  Frequency: 433920000      (Hz)
//  Preset: FuriHalSubGhzPresetOok650Async
//  Protocol: RAW
//  RAW_Data: 350 -400 100 -200 ...   (signed µs: +mark, -space)
//  RAW_Data: ...  (may span multiple lines)
//
//  Our RFCapture.samples[] stores unsigned pulse widths,
//  alternating mark (even index) / space (odd index).
//  Conversion:  samples[i] → positive for even i, negative for odd i.
// ─────────────────────────────────────────────────────────────

// ─── Import ─────────────────────────────────────────────────
bool flipper_sub_import(fs::FS& fs, const char* path, RFCapture& cap) {
    File f = fs.open(path, "r");
    if (!f) return false;

    cap.count = 0;
    cap.mod   = 2;  // OOK
    cap.freq  = 0;
    bool is_raw_protocol = false;

    char line[512];
    while (f.available() && cap.count < RF_CAPTURE_MAX_SAMPLES) {
        int len = f.readBytesUntil('\n', line, sizeof(line) - 1);
        if (len <= 0) continue;
        line[len] = 0;
        // Strip trailing \r
        if (len > 0 && line[len - 1] == '\r') line[--len] = 0;

        // Parse header fields
        if (strncmp(line, "Frequency:", 10) == 0) {
            // "Frequency: 433920000" → Hz → MHz
            long hz = atol(line + 10);
            cap.freq = (float)hz / 1000000.0f;
            continue;
        }

        if (strncmp(line, "Protocol:", 9) == 0) {
            // Skip leading space
            const char* proto = line + 9;
            while (*proto == ' ') proto++;
            if (strcmp(proto, "RAW") == 0) is_raw_protocol = true;
            continue;
        }

        // Parse RAW_Data lines
        if (strncmp(line, "RAW_Data:", 9) == 0) {
            if (!is_raw_protocol) continue;
            const char* p = line + 9;
            while (*p && cap.count < RF_CAPTURE_MAX_SAMPLES) {
                // Skip whitespace
                while (*p == ' ' || *p == '\t') p++;
                if (*p == 0) break;

                // Parse signed integer (Flipper format: +mark, -space)
                // We just need the absolute value — our alternating array
                // already encodes mark/space by even/odd index position.
                bool negative = false;
                if (*p == '-') { negative = true; p++; }
                else if (*p == '+') { p++; }

                long val = 0;
                while (*p >= '0' && *p <= '9') {
                    val = val * 10 + (*p - '0');
                    p++;
                }

                if (val > 0) {
                    // Clamp to uint16_t range (65535 µs = ~65 ms)
                    cap.samples[cap.count++] = (uint16_t)min(val, (long)65535);
                }
            }
        }
    }
    f.close();

    if (cap.count < 4 || cap.freq < 1.0f) return false;
    return true;
}

// ─── Export ─────────────────────────────────────────────────
bool flipper_sub_export(fs::FS& fs, const char* path, const RFCapture& cap) {
    if (cap.count < 4) return false;

    File f = fs.open(path, "w");
    if (!f) return false;

    // Header
    f.println("Filetype: Flipper SubGhz RAW File");
    f.println("Version: 1");

    // Frequency in Hz
    uint32_t freq_hz = (uint32_t)(cap.freq * 1000000.0f + 0.5f);
    f.printf("Frequency: %lu\n", freq_hz);

    // Preset — pick based on frequency band
    if (cap.freq > 800.0f) {
        f.println("Preset: FuriHalSubGhzPresetOok650Async");
    } else {
        f.println("Preset: FuriHalSubGhzPresetOok650Async");
    }

    f.println("Protocol: RAW");

    // RAW_Data lines — Flipper uses signed values: + for mark, - for space.
    // Our samples alternate mark (even) / space (odd).
    // Write up to 512 samples per line to keep lines reasonable.
    uint32_t idx = 0;
    while (idx < cap.count) {
        f.print("RAW_Data:");
        int line_count = 0;
        while (idx < cap.count && line_count < 512) {
            int32_t val = (int32_t)cap.samples[idx];
            // Even index = mark (+), odd index = space (-)
            if (idx % 2 == 0) {
                f.printf(" %ld", val);
            } else {
                f.printf(" -%ld", val);
            }
            idx++;
            line_count++;
        }
        f.println();
    }

    f.close();
    return true;
}

// ─── Import menu: browse SD for .sub files ─────────────────

// Static buffers — keep off the stack to avoid overflow on ESP32
static struct { char path[64]; } s_sub_files[16];
static int s_sub_count = 0;
static RFCapture s_import_cap;

static void _scan_sub_dir(fs::FS& fs, const char* dir_path) {
    File dir = fs.open(dir_path);
    if (!dir || !dir.isDirectory()) return;

    File entry = dir.openNextFile();
    while (entry && s_sub_count < 16) {
        if (!entry.isDirectory()) {
            const char* name = entry.name();
            int nlen = strlen(name);
            if (nlen > 4 && strcasecmp(name + nlen - 4, ".sub") == 0) {
                if (name[0] == '/') {
                    strncpy(s_sub_files[s_sub_count].path, name, 63);
                } else {
                    snprintf(s_sub_files[s_sub_count].path, 64, "%s/%s", dir_path, name);
                }
                s_sub_files[s_sub_count].path[63] = 0;
                s_sub_count++;
            }
        }
        entry = dir.openNextFile();
    }
    dir.close();
}

void flipper_import_menu_run() {
    bool has_sd = g_sd_ready;

    // Let user pick source
    Menu src("Import .sub", "A:scroll", "B:select");
    if (has_sd)  src.add("SD Card",    "S");
    src.add("Device",    "D");
    src.add("< Back",    " ");
    src.draw();

    bool use_sd = false;

    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed()) src.scroll_down();
        if (M5.BtnB.wasPressed()) {
            int sel = src.selected();
            if (has_sd && sel == 0) {
                use_sd = true;
                break;
            } else if ((!has_sd && sel == 0) || (has_sd && sel == 1)) {
                use_sd = false;
                break;
            } else {
                return;
            }
        }
        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) return;
        delay(10);
    }

    // Idle CC1101 and release SPI bus before any filesystem access
    ELECHOUSE_cc1101.SpiStrobe(0x36); // SIDLE
    delay(5);
    digitalWrite(CC1101_CS, HIGH);
    digitalWrite(NRF24_CS, HIGH);
    delay(5);

    display_clear();
    draw_header("Scanning...");
    M5.Lcd.setTextSize(1);
    M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
    M5.Lcd.setCursor(4, CONTENT_Y + 10);
    M5.Lcd.print("Looking for .sub files...");

    // Scan for .sub files
    s_sub_count = 0;
    if (use_sd) {
        _scan_sub_dir(SD, "/subghz");
    } else {
        _scan_sub_dir(LittleFS, CAPTURES_DIR);
    }

    if (s_sub_count == 0) {
        show_error("No .sub files found");
        delay(2000);
        return;
    }

    // Show menu of .sub files
    Menu fm(".sub Files", "A:scroll", "B:load");
    for (int i = 0; i < s_sub_count; i++) {
        const char* short_name = strrchr(s_sub_files[i].path, '/');
        if (short_name) short_name++; else short_name = s_sub_files[i].path;
        fm.add(short_name, ">");
    }
    fm.add("< Back", " ");
    fm.draw();

    while (true) {
        M5.update();
        if (M5.BtnA.wasPressed()) fm.scroll_down();
        if (M5.BtnB.wasPressed()) {
            int sel = fm.selected();
            if (sel == s_sub_count) return;

            memset(&s_import_cap, 0, sizeof(s_import_cap));

            display_clear();
            draw_header("Importing...");
            M5.Lcd.setTextSize(1);
            M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
            M5.Lcd.setCursor(4, CONTENT_Y + 10);
            M5.Lcd.print("Parsing .sub file...");

            fs::FS& fs = use_sd ? (fs::FS&)SD : (fs::FS&)LittleFS;
            if (flipper_sub_import(fs, s_sub_files[sel].path, s_import_cap)) {
                display_clear();
                draw_header("Imported!");
                M5.Lcd.setTextSize(1);
                M5.Lcd.setTextColor(CLR_SUCCESS, CLR_BG);
                M5.Lcd.setCursor(4, CONTENT_Y + 2);
                M5.Lcd.printf("%.2f MHz  OOK", s_import_cap.freq);
                M5.Lcd.setTextColor(CLR_TEXT, CLR_BG);
                M5.Lcd.setCursor(4, CONTENT_Y + 16);
                M5.Lcd.printf("%lu pulses", s_import_cap.count);

                uint32_t dur_us = 0;
                for (uint32_t i = 0; i < s_import_cap.count; i++) dur_us += s_import_cap.samples[i];
                M5.Lcd.setCursor(4, CONTENT_Y + 28);
                M5.Lcd.printf("~%lu ms duration", dur_us / 1000);

                M5.Lcd.setTextColor(CLR_TEXT_DIM, CLR_BG);
                M5.Lcd.setCursor(4, CONTENT_Y + 44);
                M5.Lcd.print("A:save to device");
                M5.Lcd.setCursor(4, CONTENT_Y + 56);
                M5.Lcd.print("B:load for replay");
                draw_footer("A:save", "B:replay");

                while (true) {
                    M5.update();
                    if (M5.BtnA.wasPressed()) {
                        char fname[48];
                        snprintf(fname, sizeof(fname), "%s/imp_%lu.raw", CAPTURES_DIR, millis());
                        File out = LittleFS.open(fname, "w");
                        if (out) {
                            out.write((uint8_t*)&s_import_cap.freq, sizeof(float));
                            out.write(&s_import_cap.mod, 1);
                            out.write((uint8_t*)&s_import_cap.count, sizeof(uint32_t));
                            out.write((uint8_t*)s_import_cap.samples, s_import_cap.count * sizeof(uint16_t));
                            out.close();
                            show_success("Saved to device!");
                        } else {
                            show_error("Save failed!");
                        }
                        delay(1500);
                        break;
                    }
                    if (M5.BtnB.wasPressed()) {
                        char fname[48];
                        snprintf(fname, sizeof(fname), "%s/imp_%lu.raw", CAPTURES_DIR, millis());
                        File out = LittleFS.open(fname, "w");
                        if (out) {
                            out.write((uint8_t*)&s_import_cap.freq, sizeof(float));
                            out.write(&s_import_cap.mod, 1);
                            out.write((uint8_t*)&s_import_cap.count, sizeof(uint32_t));
                            out.write((uint8_t*)s_import_cap.samples, s_import_cap.count * sizeof(uint16_t));
                            out.close();
                        }
                        show_success("Loaded for replay!");
                        delay(1200);
                        return;
                    }
                    if (M5.BtnB.pressedFor(LONG_PRESS_MS)) break;
                    delay(10);
                }
            } else {
                show_error("Failed to parse\n.sub file!");
                delay(2000);
            }
            fm.draw();
        }
        if (M5.BtnB.pressedFor(LONG_PRESS_MS)) return;
        delay(10);
    }
}
