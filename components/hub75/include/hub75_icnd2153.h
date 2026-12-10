#pragma once

/* Control of the ICND2153 panel stream. */

#include <stdbool.h>

#include "sdkconfig.h"

#ifdef __cplusplus
extern "C" {
#endif

#if defined(CONFIG_HUB75_ICND2153)
/**
 * Hold or release the ICND2153 panel stream.
 *
 * Held, the stream is stopped and the panel is blank. Frames presented in the
 * meantime are kept, and release shows the newest one. Use it around long
 * flash writes such as an OTA update: flash writes block the DMA's PSRAM
 * reads, so the stream would otherwise stall and be restarted over and over.
 * A hold set before the transfer starts delays the start until release.
 * Safe to call from any task; does nothing before the driver is initialized.
 */
void hub75_icnd2153_hold(bool hold);
#else
static inline void hub75_icnd2153_hold(bool hold) { (void)hold; }
#endif

#ifdef __cplusplus
}
#endif
