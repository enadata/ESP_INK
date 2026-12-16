#ifndef EPD_GDEY0426T82_H
#define EPD_GDEY0426T82_H

#include <stdint.h>

#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* GDEY0426T82 panel geometry and 1-bit-per-pixel frame-buffer size. */
#define EPD_GDEY0426T82_WIDTH 480
#define EPD_GDEY0426T82_HEIGHT 800
#define EPD_GDEY0426T82_FRAME_SIZE \
    (EPD_GDEY0426T82_WIDTH * EPD_GDEY0426T82_HEIGHT / 8)

/* Opaque panel driver instance. */
typedef struct epd_gdey0426t82_dev *epd_gdey0426t82_handle_t;

/*
 * ESP32-C3 wiring and SPI timing.
 *
 * GPIO numbers are plain integers so this public header has no dependency on
 * the ESP-IDF GPIO driver headers. All six GPIOs must be distinct.
 */
typedef struct {
    int sclk_gpio;             /* SPI clock */
    int mosi_gpio;             /* SPI data out (SDI/SDA) */
    int cs_gpio;               /* chip select, active low */
    int dc_gpio;               /* data/command select: 0 = command, 1 = data */
    int rst_gpio;              /* hardware reset, active low */
    int busy_gpio;             /* busy input: high = busy, low = ready */
    int spi_clock_hz;          /* SPI clock in Hz, the demo uses 10000000 */
    uint32_t busy_timeout_ms;  /* maximum BUSY wait in milliseconds */
} epd_gdey0426t82_config_t;

/*
 * Partial-refresh window.
 *
 * x and y use the same RAM coordinate orientation as the vendor demo. width
 * and height are in pixels; width must be a multiple of 8 and the data buffer
 * must contain (width * height / 8) bytes.
 */
typedef struct {
    uint16_t x;
    uint16_t y;
    uint16_t width;
    uint16_t height;
} epd_gdey0426t82_region_t;

/*
 * Initialise the panel bus and driver instance.
 *
 * The SPI bus is ESP32-C3 SPI2_HOST (FSPI), mode 0, MSB first. On success
 * *out_handle receives an opaque handle that owns the SPI device and GPIO
 * configuration. Call epd_gdey0426t82_deinit() to release it.
 */
esp_err_t epd_gdey0426t82_init(const epd_gdey0426t82_config_t *config,
                               epd_gdey0426t82_handle_t *out_handle);

/* Release the SPI device, SPI bus and GPIO driver resources. */
esp_err_t epd_gdey0426t82_deinit(epd_gdey0426t82_handle_t handle);

/*
 * Prepare the controller for a refresh mode. A prepare call is required
 * before each display or clear operation. prepare_full_refresh_rotated() is
 * equivalent to prepare_full_refresh() with the data-entry direction reversed.
 */
esp_err_t epd_gdey0426t82_prepare_full_refresh(epd_gdey0426t82_handle_t handle);
esp_err_t epd_gdey0426t82_prepare_full_refresh_rotated(epd_gdey0426t82_handle_t handle);
esp_err_t epd_gdey0426t82_prepare_fast_refresh(epd_gdey0426t82_handle_t handle);

/*
 * Load one full-screen frame (EPD_GDEY0426T82_FRAME_SIZE bytes) into RAM and
 * start a full or fast refresh. 1 bits are white and 0 bits are black.
 */
esp_err_t epd_gdey0426t82_display_full(epd_gdey0426t82_handle_t handle,
                                       const uint8_t *frame);
esp_err_t epd_gdey0426t82_display_fast(epd_gdey0426t82_handle_t handle,
                                       const uint8_t *frame);

/* Fill the complete frame with white (0xFF) or black (0x00) and refresh. */
esp_err_t epd_gdey0426t82_clear_white(epd_gdey0426t82_handle_t handle);
esp_err_t epd_gdey0426t82_clear_black(epd_gdey0426t82_handle_t handle);

/*
 * Partial-refresh base map. Writes the frame to both RAM areas (0x24 and
 * 0x26) and performs a full refresh. It is required before partial refresh.
 */
esp_err_t epd_gdey0426t82_load_base_map(epd_gdey0426t82_handle_t handle,
                                        const uint8_t *frame);

/*
 * Stage one window for a partial refresh. This resets the panel and writes
 * the window pixels to RAM, but does not start a refresh. Call
 * epd_gdey0426t82_refresh_partial() once after staging one or more windows.
 */
esp_err_t epd_gdey0426t82_write_partial_window(epd_gdey0426t82_handle_t handle,
                                               const epd_gdey0426t82_region_t *region,
                                               const uint8_t *data);

/* Start a partial refresh (update control 0xFF) and wait until BUSY is low. */
esp_err_t epd_gdey0426t82_refresh_partial(epd_gdey0426t82_handle_t handle);

/*
 * Convenience helpers: stage one window and immediately refresh it, or write
 * a full-screen frame through the partial-refresh path and refresh it.
 */
esp_err_t epd_gdey0426t82_display_partial(epd_gdey0426t82_handle_t handle,
                                          const epd_gdey0426t82_region_t *region,
                                          const uint8_t *data);
esp_err_t epd_gdey0426t82_display_partial_fullscreen(
    epd_gdey0426t82_handle_t handle, const uint8_t *frame);

/* Enter deep sleep (command 0x10, value 0x01) and wait 100 ms. */
esp_err_t epd_gdey0426t82_enter_deep_sleep(epd_gdey0426t82_handle_t handle);

#ifdef __cplusplus
}
#endif

#endif /* EPD_GDEY0426T82_H */
