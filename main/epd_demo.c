#include "epd_demo.h"

#include "epd_demo_images.h"

#include "esp_check.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "sdkconfig.h"

#define EPD_DEMO_FRAME_DELAY_MS 2000U
#define EPD_DEMO_CLOCK_FRAME_COUNT 6U
#define EPD_DEMO_CLOCK_FIELD_COUNT 5U
#define EPD_DEMO_CLOCK_X 320U
#define EPD_DEMO_CLOCK_Y_START 124U
#define EPD_DEMO_CLOCK_Y_STEP 48U
#define EPD_DEMO_CLOCK_PARTIAL_WIDTH 104U
#define EPD_DEMO_CLOCK_PARTIAL_HEIGHT 48U

static const char *s_tag = "epd_demo";

/*
 * The five fields of the demo clock, from left to right:
 * "00" + ":" + "00" + changing last digit.
 */
static const epd_gdey0426t82_region_t s_clock_regions[EPD_DEMO_CLOCK_FIELD_COUNT] = {
    {.x = EPD_DEMO_CLOCK_X, .y = EPD_DEMO_CLOCK_Y_START,
     .width = EPD_DEMO_CLOCK_PARTIAL_WIDTH, .height = EPD_DEMO_CLOCK_PARTIAL_HEIGHT},
    {.x = EPD_DEMO_CLOCK_X, .y = EPD_DEMO_CLOCK_Y_START + EPD_DEMO_CLOCK_Y_STEP,
     .width = EPD_DEMO_CLOCK_PARTIAL_WIDTH, .height = EPD_DEMO_CLOCK_PARTIAL_HEIGHT},
    {.x = EPD_DEMO_CLOCK_X, .y = EPD_DEMO_CLOCK_Y_START + 2U * EPD_DEMO_CLOCK_Y_STEP,
     .width = EPD_DEMO_CLOCK_PARTIAL_WIDTH, .height = EPD_DEMO_CLOCK_PARTIAL_HEIGHT},
    {.x = EPD_DEMO_CLOCK_X, .y = EPD_DEMO_CLOCK_Y_START + 3U * EPD_DEMO_CLOCK_Y_STEP,
     .width = EPD_DEMO_CLOCK_PARTIAL_WIDTH, .height = EPD_DEMO_CLOCK_PARTIAL_HEIGHT},
    {.x = EPD_DEMO_CLOCK_X, .y = EPD_DEMO_CLOCK_Y_START + 4U * EPD_DEMO_CLOCK_Y_STEP,
     .width = EPD_DEMO_CLOCK_PARTIAL_WIDTH, .height = EPD_DEMO_CLOCK_PARTIAL_HEIGHT},
};

static void epd_demo_delay_ms(uint32_t ms)
{
    vTaskDelay(pdMS_TO_TICKS(ms));
}

static esp_err_t epd_demo_show_clock_frame(epd_gdey0426t82_handle_t epd, size_t last_digit)
{
    ESP_RETURN_ON_FALSE(last_digit < 10U, ESP_ERR_INVALID_ARG, s_tag,
                        "clock digit must be in range 0..9");

    const uint8_t *const clock_fields[EPD_DEMO_CLOCK_FIELD_COUNT] = {
        epd_demo_clock_digits[1],
        epd_demo_clock_digits[0],
        epd_demo_clock_dot,
        epd_demo_clock_digits[0],
        epd_demo_clock_digits[last_digit],
    };

    for (size_t i = 0; i < EPD_DEMO_CLOCK_FIELD_COUNT; i++) {
        ESP_RETURN_ON_ERROR(
            epd_gdey0426t82_write_partial_window(epd, &s_clock_regions[i], clock_fields[i]),
            s_tag, "stage clock field %u failed", (unsigned)i);
    }
    return epd_gdey0426t82_refresh_partial(epd);
}

static esp_err_t epd_demo_clear_screen(epd_gdey0426t82_handle_t epd)
{
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_prepare_full_refresh(epd), s_tag,
                        "prepare full refresh");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_clear_white(epd), s_tag, "clear white");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_enter_deep_sleep(epd), s_tag, "enter deep sleep");
    epd_demo_delay_ms(EPD_DEMO_FRAME_DELAY_MS);
    return ESP_OK;
}

esp_err_t epd_demo_run(epd_gdey0426t82_handle_t epd)
{
    ESP_RETURN_ON_FALSE(epd != NULL, ESP_ERR_INVALID_ARG, s_tag, "handle is NULL");

    /************ Clear screen: full refresh *******************/
    ESP_LOGI(s_tag, "Clear screen: full refresh");
    ESP_RETURN_ON_ERROR(epd_demo_clear_screen(epd), s_tag, "clear screen demo failed");

    /************ Full display (2s) *******************/
    ESP_LOGI(s_tag, "Full refresh: epd_demo_full_image");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_prepare_full_refresh(epd), s_tag,
                        "prepare full refresh");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_display_full(epd, epd_demo_full_image), s_tag,
                        "display full image");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_enter_deep_sleep(epd), s_tag, "enter deep sleep");
    epd_demo_delay_ms(EPD_DEMO_FRAME_DELAY_MS);

    /************ Fast refresh mode (1.5s) *******************/
    ESP_LOGI(s_tag, "Fast refresh: epd_demo_fast_image");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_prepare_fast_refresh(epd), s_tag,
                        "prepare fast refresh");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_display_fast(epd, epd_demo_fast_image), s_tag,
                        "display fast image");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_enter_deep_sleep(epd), s_tag, "enter deep sleep");
    epd_demo_delay_ms(EPD_DEMO_FRAME_DELAY_MS);

    /************ Partial refresh demonstration *******************/
    /*
     * Show a clock at five locations. After the partial refreshes, run a
     * full-screen refresh to clear the ghosting caused by partial refreshes.
     */
    ESP_LOGI(s_tag, "Partial refresh: base map + %u clock frames",
             (unsigned)EPD_DEMO_CLOCK_FRAME_COUNT);
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_prepare_full_refresh(epd), s_tag,
                        "prepare full refresh for partial demo");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_load_base_map(epd, epd_demo_basemap), s_tag,
                        "load partial-refresh base map");
    for (size_t frame = 0; frame < EPD_DEMO_CLOCK_FRAME_COUNT; frame++) {
        ESP_RETURN_ON_ERROR(epd_demo_show_clock_frame(epd, frame), s_tag,
                            "show clock frame %u failed", (unsigned)frame);
    }
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_enter_deep_sleep(epd), s_tag, "enter deep sleep");
    epd_demo_delay_ms(EPD_DEMO_FRAME_DELAY_MS);

    ESP_LOGI(s_tag, "Final clear screen: full refresh");
    ESP_RETURN_ON_ERROR(epd_demo_clear_screen(epd), s_tag, "final clear screen demo failed");

#ifdef CONFIG_GDEY0426T82_DEMO_PARTIAL_FULLSCREEN
    /************ Optional full-screen partial-refresh demo *******************/
    ESP_LOGI(s_tag, "Optional demo: full-screen partial refresh images");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_prepare_full_refresh(epd), s_tag,
                        "prepare full refresh");
    ESP_RETURN_ON_ERROR(
        epd_gdey0426t82_load_base_map(epd, epd_demo_partial_full_image_1), s_tag,
        "load first optional base map");
    for (size_t i = 0; i < 3; i++) {
        const uint8_t *image = (i == 0) ? epd_demo_partial_full_image_1
                                       : (i == 1) ? epd_demo_partial_full_image_2
                                                  : epd_demo_partial_full_image_3;
        ESP_RETURN_ON_ERROR(epd_gdey0426t82_display_partial_fullscreen(epd, image), s_tag,
                            "display optional partial image %u failed", (unsigned)i);
    }
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_enter_deep_sleep(epd), s_tag, "enter deep sleep");
    epd_demo_delay_ms(EPD_DEMO_FRAME_DELAY_MS);
    ESP_RETURN_ON_ERROR(epd_demo_clear_screen(epd), s_tag, "clear optional images failed");
#endif

#ifdef CONFIG_GDEY0426T82_DEMO_ROTATED_180
    /************ Optional 180-degree rotated full refresh *******************/
    ESP_LOGI(s_tag, "Optional demo: 180-degree rotated full refresh");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_prepare_full_refresh_rotated(epd), s_tag,
                        "prepare rotated full refresh");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_display_full(epd, epd_demo_full_image), s_tag,
                        "display rotated full image");
    ESP_RETURN_ON_ERROR(epd_gdey0426t82_enter_deep_sleep(epd), s_tag, "enter deep sleep");
    epd_demo_delay_ms(EPD_DEMO_FRAME_DELAY_MS);
#endif

    return ESP_OK;
}
