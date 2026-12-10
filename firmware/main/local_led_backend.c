#include "local_led_backend.h"

#include <stdbool.h>
#include <math.h>
#include <stdint.h>
#include <string.h>

#include "driver/gpio.h"
#include "driver/spi_master.h"
#include "esp_check.h"
#include "esp_heap_caps.h"
#include "esp_log.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"

#define ARGB_COLOR_ORDER_RGB 0
#define ARGB_COLOR_ORDER_GRB 1
#define ARGB_COLOR_ORDER_BRG 2
#define ARGB_COLOR_ORDER_RBG 3
#define ARGB_COLOR_ORDER_GBR 4
#define ARGB_COLOR_ORDER_BGR 5

#ifndef ARGB_LED_GPIO
#define ARGB_LED_GPIO -1
#endif

#ifndef ARGB_LED_COUNT
#define ARGB_LED_COUNT 12
#endif

#ifndef ARGB_COLOR_ORDER
#define ARGB_COLOR_ORDER ARGB_COLOR_ORDER_GRB
#endif

#ifndef ARGB_COLOR_CORRECTION_ENABLED
#define ARGB_COLOR_CORRECTION_ENABLED 1
#endif

#ifndef ARGB_COLOR_CORRECTION_R
#define ARGB_COLOR_CORRECTION_R 255
#endif
#ifndef ARGB_COLOR_CORRECTION_G
#define ARGB_COLOR_CORRECTION_G 176
#endif
#ifndef ARGB_COLOR_CORRECTION_B
#define ARGB_COLOR_CORRECTION_B 240
#endif

#ifndef ARGB_COLOR_TEMPERATURE_R
#define ARGB_COLOR_TEMPERATURE_R 255
#endif
#ifndef ARGB_COLOR_TEMPERATURE_G
#define ARGB_COLOR_TEMPERATURE_G 147
#endif
#ifndef ARGB_COLOR_TEMPERATURE_B
#define ARGB_COLOR_TEMPERATURE_B 41
#endif

#ifndef ARGB_COLOR_GAIN_R
#define ARGB_COLOR_GAIN_R 1.0
#endif
#ifndef ARGB_COLOR_GAIN_G
#define ARGB_COLOR_GAIN_G 1.0
#endif
#ifndef ARGB_COLOR_GAIN_B
#define ARGB_COLOR_GAIN_B 0.7
#endif

#ifndef ARGB_COLOR_GAMMA_R
#define ARGB_COLOR_GAMMA_R 1.0
#endif
#ifndef ARGB_COLOR_GAMMA_G
#define ARGB_COLOR_GAMMA_G 1.0
#endif
#ifndef ARGB_COLOR_GAMMA_B
#define ARGB_COLOR_GAMMA_B 1.0
#endif

/* Hardware SPI2 + GDMA driver at 3.2 MHz (exact 80 MHz / 25 on ESP32-C6,
 * 32 MHz / 10 on ESP32-H2). Each LED bit is 4 SPI bits (1.25 us total):
 *   WS2812 0-bit = 0b1000 (312.5 ns H, 937.5 ns L)
 *   WS2812 1-bit = 0b1110 (937.5 ns H, 312.5 ns L)
 * Streams the entire frame via GDMA with zero CPU interrupts so Zigbee/802.15.4
 * activity can never cause mid-frame underruns or LED glitches. */
#define ARGB_SPI_CLOCK_HZ     3200000
#define ARGB_SPI_PRE_ZEROS    4
#define ARGB_SPI_RESET_ZEROS  48 /* 48 bytes * 8 / 3.2 MHz = 120 us LOW (>80 us reset) */
#define ARGB_LED_DATA_BYTES   (ARGB_LED_COUNT * 3)
#define ARGB_SPI_TX_BYTES     (ARGB_SPI_PRE_ZEROS + (ARGB_LED_DATA_BYTES * 4) + ARGB_SPI_RESET_ZEROS)

#if ARGB_LED_GPIO < 0
#error ARGB_BACKEND_LOCAL_LED requires ARGB_LED_GPIO
#endif

#if ARGB_LED_COUNT < 1
#error ARGB_BACKEND_LOCAL_LED requires ARGB_LED_COUNT >= 1
#endif

static const char *TAG = "ARGB_LOCAL_LED";

static spi_device_handle_t s_spi_dev;
static uint8_t *s_spi_tx_buf;
static SemaphoreHandle_t s_led_lock;
static bool s_ready;
static bool s_has_flushed;
static uint8_t s_led_bytes[ARGB_LED_DATA_BYTES];
static uint8_t s_last_flushed_bytes[ARGB_LED_DATA_BYTES];

#define LED_NIBBLE_ZERO 0x8U /* 0b1000: 312.5ns H, 937.5ns L */
#define LED_NIBBLE_ONE  0xEU /* 0b1110: 937.5ns H, 312.5ns L */

static const char *color_order_name(void)
{
#if ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_RGB
    return "RGB";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_GRB
    return "GRB";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_BRG
    return "BRG";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_RBG
    return "RBG";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_GBR
    return "GBR";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_BGR
    return "BGR";
#else
    return "unknown";
#endif
}

#if ARGB_COLOR_CORRECTION_ENABLED
static uint8_t corrected_channel(uint8_t channel, uint8_t correction, uint8_t temperature, float gain, float gamma)
{
    float value = (float)channel / 255.0f;
    if (gamma != 1.0f) {
        value = powf(value, gamma);
    }
    value *= ((float)correction / 255.0f) * ((float)temperature / 255.0f) * gain;
    if (value <= 0.0f) {
        return 0;
    }
    if (value >= 1.0f) {
        return 255;
    }
    return (uint8_t)(value * 255.0f + 0.5f);
}

static rgb_t apply_color_correction(rgb_t color)
{
    rgb_t corrected = {
        .r = corrected_channel(color.r,
                               ARGB_COLOR_CORRECTION_R,
                               ARGB_COLOR_TEMPERATURE_R,
                               (float)ARGB_COLOR_GAIN_R,
                               (float)ARGB_COLOR_GAMMA_R),
        .g = corrected_channel(color.g,
                               ARGB_COLOR_CORRECTION_G,
                               ARGB_COLOR_TEMPERATURE_G,
                               (float)ARGB_COLOR_GAIN_G,
                               (float)ARGB_COLOR_GAMMA_G),
        .b = corrected_channel(color.b,
                               ARGB_COLOR_CORRECTION_B,
                               ARGB_COLOR_TEMPERATURE_B,
                               (float)ARGB_COLOR_GAIN_B,
                               (float)ARGB_COLOR_GAMMA_B),
    };
    return corrected;
}
#else
static rgb_t apply_color_correction(rgb_t color)
{
    return color;
}
#endif

static void encode_color(size_t led, rgb_t color)
{
    color = apply_color_correction(color);

    uint8_t *out = &s_led_bytes[led * 3];
#if ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_RGB
    out[0] = color.r;
    out[1] = color.g;
    out[2] = color.b;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_GRB
    out[0] = color.g;
    out[1] = color.r;
    out[2] = color.b;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_BRG
    out[0] = color.b;
    out[1] = color.r;
    out[2] = color.g;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_RBG
    out[0] = color.r;
    out[1] = color.b;
    out[2] = color.g;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_GBR
    out[0] = color.g;
    out[1] = color.b;
    out[2] = color.r;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_BGR
    out[0] = color.b;
    out[1] = color.g;
    out[2] = color.r;
#else
    out[0] = color.g;
    out[1] = color.r;
    out[2] = color.b;
#endif
}

static esp_err_t flush_pixels(void)
{
    uint8_t *dst = s_spi_tx_buf + ARGB_SPI_PRE_ZEROS;
    for (size_t i = 0; i < sizeof(s_led_bytes); i++) {
        uint8_t b = s_led_bytes[i];
        dst[0] = (uint8_t)((((b & 0x80U) ? LED_NIBBLE_ONE : LED_NIBBLE_ZERO) << 4) |
                           ((b & 0x40U) ? LED_NIBBLE_ONE : LED_NIBBLE_ZERO));
        dst[1] = (uint8_t)((((b & 0x20U) ? LED_NIBBLE_ONE : LED_NIBBLE_ZERO) << 4) |
                           ((b & 0x10U) ? LED_NIBBLE_ONE : LED_NIBBLE_ZERO));
        dst[2] = (uint8_t)((((b & 0x08U) ? LED_NIBBLE_ONE : LED_NIBBLE_ZERO) << 4) |
                           ((b & 0x04U) ? LED_NIBBLE_ONE : LED_NIBBLE_ZERO));
        dst[3] = (uint8_t)((((b & 0x02U) ? LED_NIBBLE_ONE : LED_NIBBLE_ZERO) << 4) |
                           ((b & 0x01U) ? LED_NIBBLE_ONE : LED_NIBBLE_ZERO));
        dst += 4;
    }

    spi_transaction_t trans = {
        .length = ARGB_SPI_TX_BYTES * 8,
        .tx_buffer = s_spi_tx_buf,
    };
    ESP_RETURN_ON_ERROR(spi_device_transmit(s_spi_dev, &trans), TAG, "SPI DMA transmit failed");
    memcpy(s_last_flushed_bytes, s_led_bytes, sizeof(s_led_bytes));
    s_has_flushed = true;
    return ESP_OK;
}

esp_err_t local_led_backend_init(void)
{
    if (s_ready) {
        return ESP_OK;
    }

    ESP_LOGI(TAG,
             "Initializing local LED backend (SPI2+GDMA): gpio=%d pixels=%d order=%s",
             ARGB_LED_GPIO,
             ARGB_LED_COUNT,
             color_order_name());
#if ARGB_COLOR_CORRECTION_ENABLED
    ESP_LOGI(TAG,
             "Local LED color correction: correction=%u/%u/%u temperature=%u/%u/%u gain=%.3f/%.3f/%.3f gamma=%.3f/%.3f/%.3f",
             (unsigned)ARGB_COLOR_CORRECTION_R,
             (unsigned)ARGB_COLOR_CORRECTION_G,
             (unsigned)ARGB_COLOR_CORRECTION_B,
             (unsigned)ARGB_COLOR_TEMPERATURE_R,
             (unsigned)ARGB_COLOR_TEMPERATURE_G,
             (unsigned)ARGB_COLOR_TEMPERATURE_B,
             (double)ARGB_COLOR_GAIN_R,
             (double)ARGB_COLOR_GAIN_G,
             (double)ARGB_COLOR_GAIN_B,
             (double)ARGB_COLOR_GAMMA_R,
             (double)ARGB_COLOR_GAMMA_G,
             (double)ARGB_COLOR_GAMMA_B);
#else
    ESP_LOGI(TAG, "Local LED color correction disabled");
#endif

    s_led_lock = xSemaphoreCreateMutex();
    ESP_RETURN_ON_FALSE(s_led_lock, ESP_ERR_NO_MEM, TAG, "create LED mutex failed");

    s_spi_tx_buf = heap_caps_calloc(1, ARGB_SPI_TX_BYTES, MALLOC_CAP_DMA);
    ESP_RETURN_ON_FALSE(s_spi_tx_buf, ESP_ERR_NO_MEM, TAG, "allocate SPI DMA buffer failed");

    spi_bus_config_t bus_cfg = {
        .mosi_io_num = ARGB_LED_GPIO,
        .miso_io_num = -1,
        .sclk_io_num = -1,
        .quadwp_io_num = -1,
        .quadhd_io_num = -1,
        .max_transfer_sz = ARGB_SPI_TX_BYTES,
    };
    ESP_RETURN_ON_ERROR(spi_bus_initialize(SPI2_HOST, &bus_cfg, SPI_DMA_CH_AUTO),
                        TAG,
                        "SPI2 bus init failed");

    spi_device_interface_config_t dev_cfg = {
        .clock_speed_hz = ARGB_SPI_CLOCK_HZ,
        .mode = 0,
        .spics_io_num = -1,
        .queue_size = 1,
    };
    ESP_RETURN_ON_ERROR(spi_bus_add_device(SPI2_HOST, &dev_cfg, &s_spi_dev),
                        TAG,
                        "SPI2 add device failed");

    (void)gpio_set_drive_capability(ARGB_LED_GPIO, GPIO_DRIVE_CAP_3);

    s_ready = true;
    s_has_flushed = false;
    memset(s_led_bytes, 0, sizeof(s_led_bytes));
    return flush_pixels();
}

size_t local_led_backend_pixel_count(void)
{
    return ARGB_LED_COUNT;
}

esp_err_t local_led_backend_show_solid(rgb_t color)
{
    ESP_RETURN_ON_ERROR(local_led_backend_init(), TAG, "local LED backend init failed");

    xSemaphoreTake(s_led_lock, portMAX_DELAY);
    for (size_t i = 0; i < ARGB_LED_COUNT; i++) {
        encode_color(i, color);
    }
    esp_err_t err = flush_pixels();
    xSemaphoreGive(s_led_lock);
    return err;
}

esp_err_t local_led_backend_show_pixels(const rgb_t *pixels, size_t count)
{
    if (pixels == NULL && count > 0) {
        return ESP_ERR_INVALID_ARG;
    }

    ESP_RETURN_ON_ERROR(local_led_backend_init(), TAG, "local LED backend init failed");

    xSemaphoreTake(s_led_lock, portMAX_DELAY);
    rgb_t off = {0, 0, 0};
    for (size_t i = 0; i < ARGB_LED_COUNT; i++) {
        encode_color(i, i < count ? pixels[i] : off);
    }
    esp_err_t err = ESP_OK;
    if (!s_has_flushed || memcmp(s_led_bytes, s_last_flushed_bytes, sizeof(s_led_bytes)) != 0) {
        err = flush_pixels();
    }
    xSemaphoreGive(s_led_lock);
    return err;
}
