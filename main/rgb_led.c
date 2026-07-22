#include "sdkconfig.h"

#include "main/rgb_led.h"

#if CONFIG_RGB_STATUS_LED
#include "led_strip.h"

static led_strip_handle_t status_led;
#endif

void rgb_led_init(void)
{
#if CONFIG_RGB_STATUS_LED
    const led_strip_config_t strip_config = {
        .strip_gpio_num = CONFIG_RGB_STATUS_LED_GPIO,
        .max_leds = 1,
        .led_model = LED_MODEL_WS2812,
        .color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB,
    };
    const led_strip_rmt_config_t rmt_config = {
        .resolution_hz = 10 * 1000 * 1000,
    };
    ESP_ERROR_CHECK(led_strip_new_rmt_device(&strip_config, &rmt_config, &status_led));
    rgb_led_set(0, 0, 0);
#endif
}

void rgb_led_set(uint8_t red, uint8_t green, uint8_t blue)
{
#if CONFIG_RGB_STATUS_LED
    if (status_led != NULL) {
        ESP_ERROR_CHECK_WITHOUT_ABORT(led_strip_set_pixel(status_led, 0, red, green, blue));
        ESP_ERROR_CHECK_WITHOUT_ABORT(led_strip_refresh(status_led));
    }
#else
    (void)red;
    (void)green;
    (void)blue;
#endif
}
