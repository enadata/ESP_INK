#ifndef EPD_BUS_H
#define EPD_BUS_H

#include <stddef.h>
#include <stdint.h>

#include "esp_err.h"

/* Private SPI/GPIO transport used by the GDEY0426T82 panel driver. */

typedef struct epd_bus_dev *epd_bus_handle_t;

typedef struct {
    int sclk_gpio;
    int mosi_gpio;
    int cs_gpio;
    int dc_gpio;
    int rst_gpio;
    int busy_gpio;
    int spi_clock_hz;
} epd_bus_config_t;

esp_err_t epd_bus_init(const epd_bus_config_t *config, epd_bus_handle_t *out_handle);
esp_err_t epd_bus_deinit(epd_bus_handle_t handle);

esp_err_t epd_bus_reset(epd_bus_handle_t handle, uint32_t low_ms, uint32_t high_ms);
esp_err_t epd_bus_wait_ready(epd_bus_handle_t handle, uint32_t timeout_ms);

esp_err_t epd_bus_write_command(epd_bus_handle_t handle, uint8_t command);
esp_err_t epd_bus_write_data_byte(epd_bus_handle_t handle, uint8_t data);
esp_err_t epd_bus_write_data(epd_bus_handle_t handle, const uint8_t *data, size_t length);

#endif /* EPD_BUS_H */
