#include "epd_gdey0426t82.h"

#include <stdbool.h>
#include <stdlib.h>

#include "epd_bus.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define EPD_RESET_LOW_MS 10U
#define EPD_RESET_HIGH_MS 10U
#define EPD_DEEP_SLEEP_DELAY_MS 100U

typedef enum {
    EPD_CMD_DRIVER_OUTPUT_CONTROL = 0x01,
    EPD_CMD_BOOSTER_SOFT_START = 0x0C,
    EPD_CMD_DEEP_SLEEP = 0x10,
    EPD_CMD_DATA_ENTRY_MODE = 0x11,
    EPD_CMD_SW_RESET = 0x12,
    EPD_CMD_TEMPERATURE_SENSOR_CONTROL = 0x18,
    EPD_CMD_TEMPERATURE_REGISTER = 0x1A,
    EPD_CMD_MASTER_ACTIVATION = 0x20,
    EPD_CMD_DISPLAY_UPDATE_CONTROL = 0x22,
    EPD_CMD_WRITE_RAM = 0x24,
    EPD_CMD_WRITE_RAM_ALT = 0x26,
    EPD_CMD_BORDER_WAVEFORM = 0x3C,
    EPD_CMD_RAM_X_RANGE = 0x44,
    EPD_CMD_RAM_Y_RANGE = 0x45,
    EPD_CMD_RAM_X_COUNTER = 0x4E,
    EPD_CMD_RAM_Y_COUNTER = 0x4F,
} epd_command_t;

typedef enum {
    EPD_UPDATE_FULL = 0xF7,
    EPD_UPDATE_FAST = 0xC7,
    EPD_UPDATE_PARTIAL = 0xFF,
} epd_update_mode_t;

enum {
    EPD_DATA_ENTRY_NORMAL = 0x03,
    EPD_DATA_ENTRY_ROTATED = 0x00,
    EPD_BORDER_WAVEFORM_FULL = 0x01,
    EPD_BORDER_WAVEFORM_PARTIAL = 0x80,
    EPD_FAST_TEMPERATURE = 0x5A,
    EPD_FAST_UPDATE_CONTROL = 0x91,
    EPD_DEEP_SLEEP_MODE = 0x01,
};

static const char *s_tag = "epd_gdey0426t82";

struct epd_gdey0426t82_dev {
    epd_bus_handle_t bus;
    uint32_t busy_timeout_ms;
};

static void epd_delay_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static esp_err_t epd_write_command(epd_gdey0426t82_handle_t handle, uint8_t command)
{
    return epd_bus_write_command(handle->bus, command);
}

static esp_err_t epd_write_data(epd_gdey0426t82_handle_t handle,
                                const uint8_t *data, size_t length)
{
    return epd_bus_write_data(handle->bus, data, length);
}

static esp_err_t epd_write_data_byte(epd_gdey0426t82_handle_t handle, uint8_t data)
{
    return epd_bus_write_data_byte(handle->bus, data);
}

static esp_err_t epd_write_command_data(epd_gdey0426t82_handle_t handle, uint8_t command,
                                        const uint8_t *data, size_t length)
{
    ESP_RETURN_ON_ERROR(epd_write_command(handle, command), s_tag,
                        "write command 0x%02x failed", command);
    return epd_write_data(handle, data, length);
}

static esp_err_t epd_wait_ready(epd_gdey0426t82_handle_t handle)
{
    return epd_bus_wait_ready(handle->bus, handle->busy_timeout_ms);
}

static esp_err_t epd_refresh(epd_gdey0426t82_handle_t handle, uint8_t update_control)
{
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_DISPLAY_UPDATE_CONTROL, &update_control, 1),
        s_tag, "write display update control failed");
    ESP_RETURN_ON_ERROR(epd_write_command(handle, EPD_CMD_MASTER_ACTIVATION), s_tag,
                        "start display update failed");
    return epd_wait_ready(handle);
}

static esp_err_t epd_write_frame(epd_gdey0426t82_handle_t handle, uint8_t ram_command,
                                 const uint8_t *frame)
{
    ESP_RETURN_ON_ERROR(epd_write_command(handle, ram_command), s_tag,
                        "select frame RAM failed");
    return epd_write_data(handle, frame, EPD_GDEY0426T82_FRAME_SIZE);
}

static esp_err_t epd_fill_frame(epd_gdey0426t82_handle_t handle, uint8_t ram_command,
                                uint8_t value)
{
    ESP_RETURN_ON_ERROR(epd_write_command(handle, ram_command), s_tag,
                        "select frame RAM failed");
    for (size_t i = 0; i < EPD_GDEY0426T82_FRAME_SIZE; i++) {
        ESP_RETURN_ON_ERROR(epd_write_data_byte(handle, value), s_tag,
                            "write frame filler byte failed");
    }
    return ESP_OK;
}

static esp_err_t epd_configure(epd_gdey0426t82_handle_t handle, bool rotate_180)
{
    const uint16_t ram_x_end = EPD_GDEY0426T82_HEIGHT - 1;
    const uint16_t ram_y_end = EPD_GDEY0426T82_WIDTH - 1;
    const uint8_t driver_output[] = {
        (uint8_t)((EPD_GDEY0426T82_WIDTH - 1) % 256),
        (uint8_t)((EPD_GDEY0426T82_WIDTH - 1) / 256),
        0x02,
    };
    static const uint8_t booster_soft_start[] = {0xAE, 0xC7, 0xC3, 0xC0, 0x80};
    static const uint8_t ram_counter[] = {0x00, 0x00};
    const uint8_t temperature_sensor_control = 0x80;
    const uint8_t border_waveform = EPD_BORDER_WAVEFORM_FULL;
    const uint8_t data_entry_mode =
        rotate_180 ? EPD_DATA_ENTRY_ROTATED : EPD_DATA_ENTRY_NORMAL;
    uint8_t ram_x_range[4];
    uint8_t ram_y_range[4];

    if (rotate_180) {
        ram_x_range[0] = (uint8_t)(ram_x_end % 256);
        ram_x_range[1] = (uint8_t)(ram_x_end / 256);
        ram_x_range[2] = 0x00;
        ram_x_range[3] = 0x00;
        ram_y_range[0] = (uint8_t)(ram_y_end % 256);
        ram_y_range[1] = (uint8_t)(ram_y_end / 256);
        ram_y_range[2] = 0x00;
        ram_y_range[3] = 0x00;
    } else {
        ram_x_range[0] = 0x00;
        ram_x_range[1] = 0x00;
        ram_x_range[2] = (uint8_t)(ram_x_end % 256);
        ram_x_range[3] = (uint8_t)(ram_x_end / 256);
        ram_y_range[0] = 0x00;
        ram_y_range[1] = 0x00;
        ram_y_range[2] = (uint8_t)(ram_y_end % 256);
        ram_y_range[3] = (uint8_t)(ram_y_end / 256);
    }

    ESP_RETURN_ON_ERROR(epd_bus_reset(handle->bus, EPD_RESET_LOW_MS, EPD_RESET_HIGH_MS),
                        s_tag, "reset panel failed");
    ESP_RETURN_ON_ERROR(epd_wait_ready(handle), s_tag, "wait after reset failed");
    ESP_RETURN_ON_ERROR(epd_write_command(handle, EPD_CMD_SW_RESET), s_tag,
                        "software reset failed");
    ESP_RETURN_ON_ERROR(epd_wait_ready(handle), s_tag, "wait after software reset failed");

    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_TEMPERATURE_SENSOR_CONTROL,
                               &temperature_sensor_control, 1),
        s_tag, "write temperature sensor control failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_BOOSTER_SOFT_START, booster_soft_start,
                               sizeof(booster_soft_start)),
        s_tag, "write booster soft start failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_DRIVER_OUTPUT_CONTROL, driver_output,
                               sizeof(driver_output)),
        s_tag, "write driver output control failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_BORDER_WAVEFORM, &border_waveform, 1),
        s_tag, "write border waveform failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_DATA_ENTRY_MODE, &data_entry_mode, 1),
        s_tag, "write data entry mode failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_RAM_X_RANGE, ram_x_range, sizeof(ram_x_range)),
        s_tag, "write RAM X range failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_RAM_Y_RANGE, ram_y_range, sizeof(ram_y_range)),
        s_tag, "write RAM Y range failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_RAM_X_COUNTER, ram_counter, sizeof(ram_counter)),
        s_tag, "write RAM X counter failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_RAM_Y_COUNTER, ram_counter, sizeof(ram_counter)),
        s_tag, "write RAM Y counter failed");
    return epd_wait_ready(handle);
}

esp_err_t epd_gdey0426t82_init(const epd_gdey0426t82_config_t *config,
                               epd_gdey0426t82_handle_t *out_handle)
{
    ESP_RETURN_ON_FALSE(config != NULL && out_handle != NULL, ESP_ERR_INVALID_ARG,
                        s_tag, "invalid argument");
    *out_handle = NULL;
    ESP_RETURN_ON_FALSE(config->busy_timeout_ms > 0, ESP_ERR_INVALID_ARG,
                        s_tag, "busy_timeout_ms must be greater than zero");

    struct epd_gdey0426t82_dev *dev = calloc(1, sizeof(*dev));
    ESP_RETURN_ON_FALSE(dev != NULL, ESP_ERR_NO_MEM, s_tag,
                        "failed to allocate panel handle");

    epd_bus_config_t bus_config = {0};
    bus_config.sclk_gpio = config->sclk_gpio;
    bus_config.mosi_gpio = config->mosi_gpio;
    bus_config.cs_gpio = config->cs_gpio;
    bus_config.dc_gpio = config->dc_gpio;
    bus_config.rst_gpio = config->rst_gpio;
    bus_config.busy_gpio = config->busy_gpio;
    bus_config.spi_clock_hz = config->spi_clock_hz;

    esp_err_t err = epd_bus_init(&bus_config, &dev->bus);
    if (err != ESP_OK) {
        free(dev);
        return err;
    }

    dev->busy_timeout_ms = config->busy_timeout_ms;
    *out_handle = dev;
    ESP_LOGI(s_tag, "GDEY0426T82 ready (%dx%d, BUSY timeout %lu ms)",
             EPD_GDEY0426T82_WIDTH, EPD_GDEY0426T82_HEIGHT,
             (unsigned long)dev->busy_timeout_ms);
    return ESP_OK;
}

esp_err_t epd_gdey0426t82_deinit(epd_gdey0426t82_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    esp_err_t err = epd_bus_deinit(handle->bus);
    free(handle);
    return err;
}

esp_err_t epd_gdey0426t82_prepare_full_refresh(epd_gdey0426t82_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    return epd_configure(handle, false);
}

esp_err_t epd_gdey0426t82_prepare_full_refresh_rotated(epd_gdey0426t82_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    return epd_configure(handle, true);
}

esp_err_t epd_gdey0426t82_prepare_fast_refresh(epd_gdey0426t82_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    ESP_RETURN_ON_ERROR(epd_configure(handle, false), s_tag,
                        "configure panel for fast refresh failed");

    const uint8_t fast_temperature = EPD_FAST_TEMPERATURE;
    const uint8_t fast_update_control = EPD_FAST_UPDATE_CONTROL;
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_TEMPERATURE_REGISTER, &fast_temperature, 1),
        s_tag, "write fast-refresh temperature failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_DISPLAY_UPDATE_CONTROL, &fast_update_control, 1),
        s_tag, "write fast-refresh update control failed");
    ESP_RETURN_ON_ERROR(epd_write_command(handle, EPD_CMD_MASTER_ACTIVATION), s_tag,
                        "start fast-refresh temperature load failed");
    return epd_wait_ready(handle);
}

esp_err_t epd_gdey0426t82_display_full(epd_gdey0426t82_handle_t handle,
                                       const uint8_t *frame)
{
    ESP_RETURN_ON_FALSE(handle != NULL && frame != NULL, ESP_ERR_INVALID_ARG,
                        s_tag, "invalid argument");
    ESP_RETURN_ON_ERROR(epd_write_frame(handle, EPD_CMD_WRITE_RAM, frame), s_tag,
                        "load full-refresh frame failed");
    return epd_refresh(handle, EPD_UPDATE_FULL);
}

esp_err_t epd_gdey0426t82_display_fast(epd_gdey0426t82_handle_t handle,
                                       const uint8_t *frame)
{
    ESP_RETURN_ON_FALSE(handle != NULL && frame != NULL, ESP_ERR_INVALID_ARG,
                        s_tag, "invalid argument");
    ESP_RETURN_ON_ERROR(epd_write_frame(handle, EPD_CMD_WRITE_RAM, frame), s_tag,
                        "load fast-refresh frame failed");
    return epd_refresh(handle, EPD_UPDATE_FAST);
}

esp_err_t epd_gdey0426t82_clear_white(epd_gdey0426t82_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    ESP_RETURN_ON_ERROR(epd_fill_frame(handle, EPD_CMD_WRITE_RAM, 0xFF), s_tag,
                        "fill frame with white failed");
    return epd_refresh(handle, EPD_UPDATE_FULL);
}

esp_err_t epd_gdey0426t82_clear_black(epd_gdey0426t82_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    ESP_RETURN_ON_ERROR(epd_fill_frame(handle, EPD_CMD_WRITE_RAM, 0x00), s_tag,
                        "fill frame with black failed");
    return epd_refresh(handle, EPD_UPDATE_FULL);
}

esp_err_t epd_gdey0426t82_load_base_map(epd_gdey0426t82_handle_t handle,
                                        const uint8_t *frame)
{
    ESP_RETURN_ON_FALSE(handle != NULL && frame != NULL, ESP_ERR_INVALID_ARG,
                        s_tag, "invalid argument");
    ESP_RETURN_ON_ERROR(epd_write_frame(handle, EPD_CMD_WRITE_RAM, frame), s_tag,
                        "write base map RAM 0x24 failed");
    ESP_RETURN_ON_ERROR(epd_write_frame(handle, EPD_CMD_WRITE_RAM_ALT, frame), s_tag,
                        "write base map RAM 0x26 failed");
    return epd_refresh(handle, EPD_UPDATE_FULL);
}

esp_err_t epd_gdey0426t82_write_partial_window(epd_gdey0426t82_handle_t handle,
                                               const epd_gdey0426t82_region_t *region,
                                               const uint8_t *data)
{
    ESP_RETURN_ON_FALSE(handle != NULL && region != NULL && data != NULL,
                        ESP_ERR_INVALID_ARG, s_tag, "invalid argument");
    ESP_RETURN_ON_FALSE(region->width > 0 && region->height > 0,
                        ESP_ERR_INVALID_ARG, s_tag, "window must not be empty");
    ESP_RETURN_ON_FALSE((region->width % 8) == 0, ESP_ERR_INVALID_ARG, s_tag,
                        "window width must be a multiple of 8");

    /* RAM X starts at a byte boundary; the vendor demo aligns it down to 8. */
    const uint32_t x_start = region->x - (region->x % 8);
    const uint32_t y_start = region->y;
    const uint32_t x_end = x_start + region->width - 1;
    const uint32_t y_end = y_start + region->height - 1;

    ESP_RETURN_ON_FALSE(x_end < EPD_GDEY0426T82_HEIGHT && y_end < EPD_GDEY0426T82_WIDTH,
                        ESP_ERR_INVALID_ARG, s_tag, "window exceeds panel RAM bounds");

    const uint8_t subset_temperature_control = 0x80;
    const uint8_t partial_border_waveform = EPD_BORDER_WAVEFORM_PARTIAL;
    const uint8_t x_range[] = {
        (uint8_t)(x_start % 256),
        (uint8_t)(x_start / 256),
        (uint8_t)(x_end % 256),
        (uint8_t)(x_end / 256),
    };
    const uint8_t y_range[] = {
        (uint8_t)(y_start % 256),
        (uint8_t)(y_start / 256),
        (uint8_t)(y_end % 256),
        (uint8_t)(y_end / 256),
    };
    const uint8_t x_counter[] = {(uint8_t)(x_start % 256), (uint8_t)(x_start / 256)};
    const uint8_t y_counter[] = {(uint8_t)(y_start % 256), (uint8_t)(y_start / 256)};
    const size_t data_length = (size_t)region->width * region->height / 8;

    ESP_RETURN_ON_ERROR(epd_bus_reset(handle->bus, EPD_RESET_LOW_MS, EPD_RESET_HIGH_MS),
                        s_tag, "reset panel failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_TEMPERATURE_SENSOR_CONTROL,
                               &subset_temperature_control, 1),
        s_tag, "write partial-refresh temperature failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_BORDER_WAVEFORM, &partial_border_waveform, 1),
        s_tag, "write partial-refresh border waveform failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_RAM_X_RANGE, x_range, sizeof(x_range)), s_tag,
        "write partial window X range failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_RAM_Y_RANGE, y_range, sizeof(y_range)), s_tag,
        "write partial window Y range failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_RAM_X_COUNTER, x_counter, sizeof(x_counter)),
        s_tag, "write partial window X counter failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_RAM_Y_COUNTER, y_counter, sizeof(y_counter)),
        s_tag, "write partial window Y counter failed");
    ESP_RETURN_ON_ERROR(epd_write_command(handle, EPD_CMD_WRITE_RAM), s_tag,
                        "select partial window RAM failed");
    return epd_write_data(handle, data, data_length);
}

esp_err_t epd_gdey0426t82_refresh_partial(epd_gdey0426t82_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    return epd_refresh(handle, EPD_UPDATE_PARTIAL);
}

esp_err_t epd_gdey0426t82_display_partial(epd_gdey0426t82_handle_t handle,
                                          const epd_gdey0426t82_region_t *region,
                                          const uint8_t *data)
{
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_write_partial_window(handle, region, data),
                        s_tag, "stage partial window failed");
    return epd_gdey0426t82_refresh_partial(handle);
}

esp_err_t epd_gdey0426t82_display_partial_fullscreen(epd_gdey0426t82_handle_t handle,
                                                     const uint8_t *frame)
{
    ESP_RETURN_ON_FALSE(handle != NULL && frame != NULL, ESP_ERR_INVALID_ARG,
                        s_tag, "invalid argument");
    const uint8_t subset_temperature_control = 0x80;
    const uint8_t partial_border_waveform = EPD_BORDER_WAVEFORM_PARTIAL;

    ESP_RETURN_ON_ERROR(epd_bus_reset(handle->bus, EPD_RESET_LOW_MS, EPD_RESET_HIGH_MS),
                        s_tag, "reset panel failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_TEMPERATURE_SENSOR_CONTROL,
                               &subset_temperature_control, 1),
        s_tag, "write partial-refresh temperature failed");
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_BORDER_WAVEFORM, &partial_border_waveform, 1),
        s_tag, "write partial-refresh border waveform failed");
    ESP_RETURN_ON_ERROR(epd_write_frame(handle, EPD_CMD_WRITE_RAM, frame), s_tag,
                        "load partial-refresh full frame failed");
    return epd_refresh(handle, EPD_UPDATE_PARTIAL);
}

esp_err_t epd_gdey0426t82_enter_deep_sleep(epd_gdey0426t82_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    const uint8_t sleep_mode = EPD_DEEP_SLEEP_MODE;
    ESP_RETURN_ON_ERROR(
        epd_write_command_data(handle, EPD_CMD_DEEP_SLEEP, &sleep_mode, 1),
        s_tag, "enter deep sleep failed");
    epd_delay_ms(EPD_DEEP_SLEEP_DELAY_MS);
    return ESP_OK;
}
