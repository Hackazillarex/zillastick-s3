#pragma once
#include "rf_cc1101.h"
#include <FS.h>

// ─────────────────────────────────────────────────────────────
//  Flipper Zero .sub file import/export
//  Reads and writes the Flipper Sub-GHz RAW capture format.
//  Supports both LittleFS and SD card via fs::FS abstraction.
// ─────────────────────────────────────────────────────────────

// Parse a .sub file from the given filesystem into an RFCapture struct.
// Returns true on success, false if the file is missing/corrupt.
bool flipper_sub_import(fs::FS& fs, const char* path, RFCapture& cap);

// Export an RFCapture struct to a .sub file on the given filesystem.
// Returns true on success.
bool flipper_sub_export(fs::FS& fs, const char* path, const RFCapture& cap);

// Browse .sub files from SD card and import the selected one into s_cap
// for immediate replay.  Returns true if a file was loaded.
void flipper_import_menu_run();
