#ifndef EPD_DEMO_H
#define EPD_DEMO_H

#include "esp_err.h"
#include "epd_gdey0426t82.h"

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Run one pass of the GDEY0426T82 vendor demo:
 *   clear white -> full refresh -> fast refresh -> base map + clock partial
 *   refresh -> final clear white.
 *
 * The panel must already be initialised with epd_gdey0426t82_init(). The
 * function returns the first ESP-IDF error from the driver, or ESP_OK when the
 * complete sequence has finished and the panel has been put into deep sleep.
 */
esp_err_t epd_demo_run(epd_gdey0426t82_handle_t epd);

#ifdef __cplusplus
}
#endif

#endif /* EPD_DEMO_H */
