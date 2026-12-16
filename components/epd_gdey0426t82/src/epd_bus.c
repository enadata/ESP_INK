#include "epd_bus.h"

#include <stdbool.h>
#include <stdlib.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"

#define EPD_BUS_SPI_HOST SPI2_HOST
#define EPD_BUS_MAX_TRANSFER_SIZE 4096

static const char *s_tag = "epd_bus";

struct epd_bus_dev {
    spi_device_handle_t spi;
    gpio_num_t cs_gpio;
    gpio_num_t dc_gpio;
    gpio_num_t rst_gpio;
    gpio_num_t busy_gpio;
};

static bool epd_bus_gpios_are_valid(const epd_bus_config_t *config)
{
    const int gpios[] = {
        config->sclk_gpio,
        config->mosi_gpio,
        config->cs_gpio,
        config->dc_gpio,
        config->rst_gpio,
        config->busy_gpio,
    };
    const size_t gpio_count = sizeof(gpios) / sizeof(gpios[0]);

    for (size_t i = 0; i < gpio_count; i++) {
        if (gpios[i] < 0 || gpios[i] >= GPIO_NUM_MAX) {
            ESP_LOGE(s_tag, "GPIO%d is not a valid ESP32-C3 GPIO", gpios[i]);
            return false;
        }
        for (size_t j = i + 1; j < gpio_count; j++) {
            if (gpios[i] == gpios[j]) {
                ESP_LOGE(s_tag, "GPIO%d is assigned to more than one EPD signal", gpios[i]);
                return false;
            }
        }
    }
    return true;
}

static esp_err_t epd_bus_configure_gpios(const struct epd_bus_dev *bus)
{
    /* RST, DC and CS are plain GPIO outputs. CS is toggled manually per byte,
     * exactly like the vendor demo, so the SPI master does not own it. */
    gpio_config_t output_config = {0};
    output_config.pin_bit_mask = (1ULL << bus->rst_gpio) |
                                 (1ULL << bus->dc_gpio) |
                                 (1ULL << bus->cs_gpio);
    output_config.mode = GPIO_MODE_OUTPUT;
    output_config.pull_up_en = GPIO_PULLUP_DISABLE;
    output_config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    output_config.intr_type = GPIO_INTR_DISABLE;

    esp_err_t err = gpio_config(&output_config);
    if (err != ESP_OK) {
        ESP_LOGE(s_tag, "configuring output GPIOs failed: %s", esp_err_to_name(err));
        return err;
    }

    /* BUSY is driven by the e-paper controller (high = busy). The pull-up
     * keeps an unconnected input in the busy state instead of floating. */
    gpio_config_t busy_config = {0};
    busy_config.pin_bit_mask = 1ULL << bus->busy_gpio;
    busy_config.mode = GPIO_MODE_INPUT;
    busy_config.pull_up_en = GPIO_PULLUP_ENABLE;
    busy_config.pull_down_en = GPIO_PULLDOWN_DISABLE;
    busy_config.intr_type = GPIO_INTR_DISABLE;

    err = gpio_config(&busy_config);
    if (err != ESP_OK) {
        ESP_LOGE(s_tag, "configuring BUSY GPIO failed: %s", esp_err_to_name(err));
        return err;
    }

    /* Idle levels: chip select inactive, command/data high, reset released. */
    err = gpio_set_level(bus->cs_gpio, 1);
    if (err != ESP_OK) {
        return err;
    }
    err = gpio_set_level(bus->dc_gpio, 1);
    if (err != ESP_OK) {
        return err;
    }
    return gpio_set_level(bus->rst_gpio, 1);
}

esp_err_t epd_bus_init(const epd_bus_config_t *config, epd_bus_handle_t *out_handle)
{
    ESP_RETURN_ON_FALSE(config != NULL && out_handle != NULL, ESP_ERR_INVALID_ARG,
                        s_tag, "invalid argument");
    *out_handle = NULL;
    ESP_RETURN_ON_FALSE(config->spi_clock_hz > 0, ESP_ERR_INVALID_ARG,
                        s_tag, "invalid SPI clock frequency");
    if (!epd_bus_gpios_are_valid(config)) {
        return ESP_ERR_INVALID_ARG;
    }

    struct epd_bus_dev *bus = calloc(1, sizeof(*bus));
    ESP_RETURN_ON_FALSE(bus != NULL, ESP_ERR_NO_MEM, s_tag,
                        "failed to allocate bus handle");

    bus->cs_gpio = (gpio_num_t)config->cs_gpio;
    bus->dc_gpio = (gpio_num_t)config->dc_gpio;
    bus->rst_gpio = (gpio_num_t)config->rst_gpio;
    bus->busy_gpio = (gpio_num_t)config->busy_gpio;

    esp_err_t err = epd_bus_configure_gpios(bus);
    if (err != ESP_OK) {
        free(bus);
        return err;
    }

    /* ESP32-C3 has one general-purpose SPI host, SPI2_HOST (also called FSPI).
     * Mode 0, MSB first and 10 MHz match the vendor Arduino demo settings. */
    spi_bus_config_t bus_config = {0};
    bus_config.mosi_io_num = config->mosi_gpio;
    bus_config.miso_io_num = -1;              /* panel is write-only */
    bus_config.sclk_io_num = config->sclk_gpio;
    bus_config.quadwp_io_num = -1;
    bus_config.quadhd_io_num = -1;
    bus_config.max_transfer_sz = EPD_BUS_MAX_TRANSFER_SIZE;

    err = spi_bus_initialize(EPD_BUS_SPI_HOST, &bus_config, SPI_DMA_DISABLED);
    if (err != ESP_OK) {
        ESP_LOGE(s_tag, "spi_bus_initialize failed: %s", esp_err_to_name(err));
        free(bus);
        return err;
    }

    spi_device_interface_config_t device_config = {0};
    device_config.clock_speed_hz = config->spi_clock_hz;
    device_config.mode = 0;                   /* CPOL = 0, CPHA = 0 */
    device_config.spics_io_num = -1;          /* CS is controlled by epd_bus_write_byte */
    device_config.queue_size = 1;

    err = spi_bus_add_device(EPD_BUS_SPI_HOST, &device_config, &bus->spi);
    if (err != ESP_OK) {
        ESP_LOGE(s_tag, "spi_bus_add_device failed: %s", esp_err_to_name(err));
        spi_bus_free(EPD_BUS_SPI_HOST);
        free(bus);
        return err;
    }

    ESP_LOGI(s_tag,
             "SPI ready: SCLK=GPIO%d MOSI=GPIO%d CS=GPIO%d DC=GPIO%d RST=GPIO%d BUSY=GPIO%d, %d Hz",
             config->sclk_gpio, config->mosi_gpio, config->cs_gpio,
             config->dc_gpio, config->rst_gpio, config->busy_gpio,
             config->spi_clock_hz);
    *out_handle = bus;
    return ESP_OK;
}

esp_err_t epd_bus_deinit(epd_bus_handle_t handle)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");

    esp_err_t err = spi_bus_remove_device(handle->spi);
    if (err != ESP_OK) {
        ESP_LOGE(s_tag, "spi_bus_remove_device failed: %s", esp_err_to_name(err));
    }
    esp_err_t free_err = spi_bus_free(EPD_BUS_SPI_HOST);
    if (free_err != ESP_OK) {
        ESP_LOGE(s_tag, "spi_bus_free failed: %s", esp_err_to_name(free_err));
    }
    if (err == ESP_OK) {
        err = free_err;
    }
    free(handle);
    return err;
}

esp_err_t epd_bus_reset(epd_bus_handle_t handle, uint32_t low_ms, uint32_t high_ms)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");

    ESP_RETURN_ON_ERROR(gpio_set_level(handle->rst_gpio, 0), s_tag, "set RST low");
    vTaskDelay(pdMS_TO_TICKS(low_ms));
    ESP_RETURN_ON_ERROR(gpio_set_level(handle->rst_gpio, 1), s_tag, "set RST high");
    vTaskDelay(pdMS_TO_TICKS(high_ms));
    return ESP_OK;
}

esp_err_t epd_bus_wait_ready(epd_bus_handle_t handle, uint32_t timeout_ms)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");

    TickType_t start = xTaskGetTickCount();
    const TickType_t timeout_ticks = pdMS_TO_TICKS(timeout_ms);

    while (gpio_get_level(handle->busy_gpio) != 0) {
        /* Yield to the IDLE task on every poll to avoid task-watchdog resets. */
        if ((xTaskGetTickCount() - start) >= timeout_ticks) {
            ESP_LOGE(s_tag, "EPD BUSY timeout after %lu ms", (unsigned long)timeout_ms);
            return ESP_ERR_TIMEOUT;
        }
        vTaskDelay(1);
    }
    return ESP_OK;
}

static esp_err_t epd_bus_transmit_byte(epd_bus_handle_t handle, uint8_t value)
{
    spi_transaction_t transaction = {0};
    transaction.flags = SPI_TRANS_USE_TXDATA;
    transaction.length = 8;                   /* length is in bits */
    transaction.tx_data[0] = value;
    return spi_device_polling_transmit(handle->spi, &transaction);
}

static esp_err_t epd_bus_write_byte(epd_bus_handle_t handle, uint32_t dc_level, uint8_t value)
{
    ESP_RETURN_ON_ERROR(gpio_set_level(handle->cs_gpio, 0), s_tag, "set CS low");

    esp_err_t err = gpio_set_level(handle->dc_gpio, dc_level);
    if (err == ESP_OK) {
        err = epd_bus_transmit_byte(handle, value);
    }

    /* Always release CS, even when the data/command or SPI transfer failed. */
    esp_err_t release_err = gpio_set_level(handle->cs_gpio, 1);
    if (err == ESP_OK) {
        err = release_err;
    }
    if (err != ESP_OK) {
        ESP_LOGE(s_tag, "byte transfer failed: %s", esp_err_to_name(err));
    }
    return err;
}

esp_err_t epd_bus_write_command(epd_bus_handle_t handle, uint8_t command)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    return epd_bus_write_byte(handle, 0, command);
}

esp_err_t epd_bus_write_data_byte(epd_bus_handle_t handle, uint8_t data)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    return epd_bus_write_byte(handle, 1, data);
}

esp_err_t epd_bus_write_data(epd_bus_handle_t handle, const uint8_t *data, size_t length)
{
    ESP_RETURN_ON_FALSE(handle != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");
    ESP_RETURN_ON_FALSE(data != NULL || length == 0, ESP_ERR_INVALID_ARG, s_tag,
                        "data is NULL");

    for (size_t i = 0; i < length; i++) {
        ESP_RETURN_ON_ERROR(epd_bus_write_data_byte(handle, data[i]), s_tag,
                            "write data byte %u failed", (unsigned)i);
    }
    return ESP_OK;
}
