/*
 * gui_browser.h - file browser of the emulator menu (internal to the GUI module).
 */
#pragma once

#include <stdbool.h>
#include <stddef.h>

/** Let the user pick a file below NP2_SD_ROOT.
 *  section:     header text, e.g. "Floppy drive 1"
 *  start_dir:   folder to open first (falls back to NP2_SD_ROOT when it cannot be opened)
 *  select_name: file name to preselect in start_dir (may be NULL)
 *  exts:        NULL-terminated list of lower-case extensions without dot; other files are hidden
 *               unless the user toggles "all files" (Tab)
 *  out:         receives the full path of the chosen file
 *  Returns false when cancelled. */
bool gui_browse_file(const char* section, const char* start_dir, const char* select_name,
                     const char* const* exts, char* out, size_t out_len);

/** True when the file name has one of the extensions (case-insensitive). */
bool gui_has_extension(const char* name, const char* const* exts);
