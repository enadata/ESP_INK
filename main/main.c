#include "esp_err.h"
#include "esp_idf_version.h"
#include "esp_log.h"
#include "sdkconfig.h"

#include "epd_demo.h"
#include "epd_gdey0426t82.h"

static const char *s_tag = "app_main";

/* Board wiring comes from Kconfig ("GDEY0426T82 E-Paper Demo" in menuconfig). */
static const epd_gdey0426t82_config_t s_epd_config = {
    .sclk_gpio = CONFIG_GDEY0426T82_SCLK_GPIO,
    .mosi_gpio = CONFIG_GDEY0426T82_MOSI_GPIO,
    .cs_gpio = CONFIG_GDEY0426T82_CS_GPIO,
    .dc_gpio = CONFIG_GDEY0426T82_DC_GPIO,
    .rst_gpio = CONFIG_GDEY0426T82_RST_GPIO,
    .busy_gpio = CONFIG_GDEY0426T82_BUSY_GPIO,
    .spi_clock_hz = CONFIG_GDEY0426T82_SPI_CLOCK_HZ,
    .busy_timeout_ms = CONFIG_GDEY0426T82_BUSY_TIMEOUT_MS,
};

void app_main(void)
{
    epd_gdey0426t82_handle_t epd = NULL;

    ESP_LOGI(s_tag, "GDEY0426T82 480x800 e-paper demo on ESP32-C3 (ESP-IDF %s)",
             esp_get_idf_version());

    esp_err_t err = epd_gdey0426t82_init(&s_epd_config, &epd);
    if (err != ESP_OK) {
        ESP_LOGE(s_tag, "e-paper initialisation failed: %s", esp_err_to_name(err));
        return;
    }

    err = epd_demo_run(epd);
    if (err == ESP_OK) {
        ESP_LOGI(s_tag, "Demo finished");
    } else {
        ESP_LOGE(s_tag, "Demo aborted: %s", esp_err_to_name(err));
    }

    esp_err_t deinit_err = epd_gdey0426t82_deinit(epd);
    if (deinit_err != ESP_OK) {
        ESP_LOGW(s_tag, "e-paper deinit reported: %s", esp_err_to_name(deinit_err));
    }
}
