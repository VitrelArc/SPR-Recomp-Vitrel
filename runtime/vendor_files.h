// AMD's and NVIDIA's files for frame generation and upscaling, fetched from their makers when the user asks for it in the
// menu (Advanced). Nothing here runs, and nothing connects, before vendor_files_start.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

enum { VENDOR_AMD, VENDOR_NVIDIA, VENDOR_COUNT };
enum { VENDOR_NONE, VENDOR_HERE, VENDOR_LOADING, VENDOR_FAILED };

// VENDOR_HERE: every file is in place. percent (may be NULL) is set while loading. Cheap enough for every menu frame.
int vendor_files_state(int vendor, int *percent);
// Fetches the files that are missing, on a thread of its own. One vendor at a time; 0 when that is not possible now.
int vendor_files_start(int vendor);
void vendor_files_cancel(void);
// Why the last download failed, "" otherwise. English, as in the log.
const char *vendor_files_error(void);
// Shows the maker's licence for these files in the web browser.
void vendor_files_open_licence(int vendor);
// Counts finished downloads, so that whoever looked for the files in vain looks again.
unsigned vendor_files_generation(void);

#ifdef __cplusplus
}
#endif
