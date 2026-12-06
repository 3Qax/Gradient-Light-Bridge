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

#define ARGB_COLOR_ORDER_RGB  0
#define ARGB_COLOR_ORDER_GRB  1
#define ARGB_COLOR_ORDER_BRG  2
#define ARGB_COLOR_ORDER_RBG  3
#define ARGB_COLOR_ORDER_GBR  4
#define ARGB_COLOR_ORDER_BGR  5
#define ARGB_COLOR_ORDER_RGBW 6
#define ARGB_COLOR_ORDER_GRBW 7
#define ARGB_COLOR_ORDER_BRGW 8
#define ARGB_COLOR_ORDER_RBGW 9
#define ARGB_COLOR_ORDER_GBRW 10
#define ARGB_COLOR_ORDER_BGRW 11
#define ARGB_COLOR_ORDER_WRGB 12
#define ARGB_COLOR_ORDER_WGRB 13

#define ARGB_LED_CHIPSET_WS2812 0
#define ARGB_LED_CHIPSET_SK6812 1

#define ARGB_RGBW_WHITE_MODE_ACCURATE 0
#define ARGB_RGBW_WHITE_MODE_BRIGHTER 1
#define ARGB_RGBW_WHITE_MODE_NONE     2

#ifndef ARGB_LED_GPIO
#define ARGB_LED_GPIO -1
#endif

#ifndef ARGB_LED_COUNT
#define ARGB_LED_COUNT 12
#endif

#ifndef ARGB_COLOR_ORDER
#define ARGB_COLOR_ORDER ARGB_COLOR_ORDER_GRB
#endif

#ifndef ARGB_IS_RGBW
#define ARGB_IS_RGBW 0
#endif

#ifndef ARGB_LED_CHIPSET
#define ARGB_LED_CHIPSET ARGB_LED_CHIPSET_WS2812
#endif

#ifndef ARGB_RGBW_WHITE_MODE
#define ARGB_RGBW_WHITE_MODE ARGB_RGBW_WHITE_MODE_ACCURATE
#endif

#ifndef ARGB_RGBW_WHITE_R
#define ARGB_RGBW_WHITE_R 255
#endif
#ifndef ARGB_RGBW_WHITE_G
#define ARGB_RGBW_WHITE_G 255
#endif
#ifndef ARGB_RGBW_WHITE_B
#define ARGB_RGBW_WHITE_B 255
#endif

#if ARGB_IS_RGBW
#define ARGB_BYTES_PER_LED 4
#else
#define ARGB_BYTES_PER_LED 3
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

/* Hardware SPI2 + GDMA driver at 3.2 MHz (exact 32 MHz XTAL / 10 on ESP32-H2,
 * 80 MHz / 25 on ESP32-C6). Each LED bit is 4 SPI bits (1.25 us total):
 *   SK6812 0-bit = 0b1000 (312.5 ns H, 937.5 ns L)
 *   SK6812 1-bit = 0b1100 (625.0 ns H, 625.0 ns L)
 *   WS2812 1-bit = 0b1110 (937.5 ns H, 312.5 ns L)
 * Streams the entire frame via GDMA with zero CPU interrupts so Zigbee/802.15.4
 * activity can never cause mid-frame underruns or LED glitches. */
#define ARGB_SPI_CLOCK_HZ     3200000
#define ARGB_SPI_PRE_ZEROS    4
#define ARGB_SPI_RESET_ZEROS  48 /* 48 bytes * 8 / 3.2 MHz = 120 us LOW (>80 us SK6812 spec) */
#define ARGB_LED_DATA_BYTES   (ARGB_LED_COUNT * ARGB_BYTES_PER_LED)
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
#if ARGB_COLOR_CORRECTION_ENABLED
static float s_gamma_lut_r[256];
static float s_gamma_lut_g[256];
static float s_gamma_lut_b[256];
#endif

#if ARGB_LED_CHIPSET == ARGB_LED_CHIPSET_SK6812
#define LED_NIBBLE_ZERO 0x8U /* 0b1000: 312.5ns H, 937.5ns L */
#define LED_NIBBLE_ONE  0xCU /* 0b1100: 625.0ns H, 625.0ns L */
#else
#define LED_NIBBLE_ZERO 0x8U /* 0b1000: 312.5ns H, 937.5ns L */
#define LED_NIBBLE_ONE  0xEU /* 0b1110: 937.5ns H, 312.5ns L */
#endif

static const char *chipset_name(void)
{
#if ARGB_LED_CHIPSET == ARGB_LED_CHIPSET_SK6812
    return "SK6812";
#else
    return "WS2812";
#endif
}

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
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_RGBW
    return "RGBW";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_GRBW
    return "GRBW";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_BRGW
    return "BRGW";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_RBGW
    return "RBGW";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_GBRW
    return "GBRW";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_BGRW
    return "BGRW";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_WRGB
    return "WRGB";
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_WGRB
    return "WGRB";
#else
    return "unknown";
#endif
}

#if ARGB_COLOR_CORRECTION_ENABLED
static void init_gamma_luts(void)
{
    for (int i = 0; i < 256; i++) {
        float x = (float)i / 255.0f;
        float gr = ((float)ARGB_COLOR_GAMMA_R != 1.0f) ? powf(x, (float)ARGB_COLOR_GAMMA_R) : x;
        float gg = ((float)ARGB_COLOR_GAMMA_G != 1.0f) ? powf(x, (float)ARGB_COLOR_GAMMA_G) : x;
        float gb = ((float)ARGB_COLOR_GAMMA_B != 1.0f) ? powf(x, (float)ARGB_COLOR_GAMMA_B) : x;
        s_gamma_lut_r[i] = gr * 255.0f;
        s_gamma_lut_g[i] = gg * 255.0f;
        s_gamma_lut_b[i] = gb * 255.0f;
    }
}

static uint8_t clamp_u8(float value)
{
    if (value <= 0.0f) {
        return 0;
    }
    if (value >= 255.0f) {
        return 255;
    }
    return (uint8_t)(value + 0.5f);
}

#if !ARGB_IS_RGBW
static rgb_t apply_color_correction(rgb_t color)
{
    bool input_nonzero = (color.r | color.g | color.b) != 0;
    const float sr = ((float)ARGB_COLOR_CORRECTION_R / 255.0f) *
                     ((float)ARGB_COLOR_TEMPERATURE_R / 255.0f) * (float)ARGB_COLOR_GAIN_R;
    const float sg = ((float)ARGB_COLOR_CORRECTION_G / 255.0f) *
                     ((float)ARGB_COLOR_TEMPERATURE_G / 255.0f) * (float)ARGB_COLOR_GAIN_G;
    const float sb = ((float)ARGB_COLOR_CORRECTION_B / 255.0f) *
                     ((float)ARGB_COLOR_TEMPERATURE_B / 255.0f) * (float)ARGB_COLOR_GAIN_B;
    rgb_t corrected = {
        .r = clamp_u8(s_gamma_lut_r[color.r] * sr),
        .g = clamp_u8(s_gamma_lut_g[color.g] * sg),
        .b = clamp_u8(s_gamma_lut_b[color.b] * sb),
    };
    /* Keep ultra-low brightness (e.g. 1% nightlight) dimly lit instead of rounding to off. */
    if (input_nonzero && (corrected.r | corrected.g | corrected.b) == 0) {
        if (color.r >= color.g && color.r >= color.b) {
            corrected.r = 1;
        } else if (color.g >= color.b) {
            corrected.g = 1;
        } else {
            corrected.b = 1;
        }
    }
    return corrected;
}
#endif
#else
#if !ARGB_IS_RGBW
static rgb_t apply_color_correction(rgb_t color)
{
    return color;
}
#endif
#endif

static void encode_color(size_t led, rgb_t color)
{
    uint8_t *out = &s_led_bytes[led * ARGB_BYTES_PER_LED];
#if ARGB_IS_RGBW
    bool input_nonzero = (color.r | color.g | color.b) != 0;
#if ARGB_COLOR_CORRECTION_ENABLED
    /* Use precomputed sRGB -> linear float LUT (zero per-frame powf on FPU-less ESP32-H2)
     * and keep float precision through W extraction and RGB gain scaling. */
    float rf = s_gamma_lut_r[color.r];
    float gf_in = s_gamma_lut_g[color.g];
    float bf_in = s_gamma_lut_b[color.b];
#else
    float rf = (float)color.r;
    float gf_in = (float)color.g;
    float bf_in = (float)color.b;
#endif
    uint8_t w = 0;

#if ARGB_RGBW_WHITE_MODE == ARGB_RGBW_WHITE_MODE_ACCURATE || ARGB_RGBW_WHITE_MODE == ARGB_RGBW_WHITE_MODE_BRIGHTER
    /* Calibrated white extraction against the physical W diode's white point (WW/NW/CW). */
    const float wr = (float)ARGB_RGBW_WHITE_R / 255.0f;
    const float wg = (float)ARGB_RGBW_WHITE_G / 255.0f;
    const float wb = (float)ARGB_RGBW_WHITE_B / 255.0f;
    float wf = (wr > 0.0f) ? (rf / wr) : 0.0f;
    float gf = (wg > 0.0f) ? (gf_in / wg) : 0.0f;
    float bf = (wb > 0.0f) ? (bf_in / wb) : 0.0f;
    if (gf < wf) {
        wf = gf;
    }
    if (bf < wf) {
        wf = bf;
    }
    if (wf < 0.0f) {
        wf = 0.0f;
    } else if (wf > 255.0f) {
        wf = 255.0f;
    }
    w = (uint8_t)(wf + 0.5f);

#if ARGB_RGBW_WHITE_MODE == ARGB_RGBW_WHITE_MODE_ACCURATE
    rf -= wf * wr;
    gf_in -= wf * wg;
    bf_in -= wf * wb;
    if (rf < 0.0f) rf = 0.0f;
    if (gf_in < 0.0f) gf_in = 0.0f;
    if (bf_in < 0.0f) bf_in = 0.0f;
#endif
#else
    w = 0;
#endif

#if ARGB_COLOR_CORRECTION_ENABLED
    /* Balance optical efficiency of the remaining R, G, B dies without tinting pure W. */
    const float sr = ((float)ARGB_COLOR_CORRECTION_R / 255.0f) *
                     ((float)ARGB_COLOR_TEMPERATURE_R / 255.0f) * (float)ARGB_COLOR_GAIN_R;
    const float sg = ((float)ARGB_COLOR_CORRECTION_G / 255.0f) *
                     ((float)ARGB_COLOR_TEMPERATURE_G / 255.0f) * (float)ARGB_COLOR_GAIN_G;
    const float sb = ((float)ARGB_COLOR_CORRECTION_B / 255.0f) *
                     ((float)ARGB_COLOR_TEMPERATURE_B / 255.0f) * (float)ARGB_COLOR_GAIN_B;
    uint8_t r = clamp_u8(rf * sr);
    uint8_t g = clamp_u8(gf_in * sg);
    uint8_t b = clamp_u8(bf_in * sb);
    if (input_nonzero && (r | g | b | w) == 0) {
        if (color.r >= color.g && color.r >= color.b) {
            r = 1;
        } else if (color.g >= color.b) {
            g = 1;
        } else {
            b = 1;
        }
    }
#else
    uint8_t r = (uint8_t)(rf + 0.5f);
    uint8_t g = (uint8_t)(gf_in + 0.5f);
    uint8_t b = (uint8_t)(bf_in + 0.5f);
#endif

#if ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_RGBW
    out[0] = r;
    out[1] = g;
    out[2] = b;
    out[3] = w;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_GRBW
    out[0] = g;
    out[1] = r;
    out[2] = b;
    out[3] = w;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_BRGW
    out[0] = b;
    out[1] = r;
    out[2] = g;
    out[3] = w;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_RBGW
    out[0] = r;
    out[1] = b;
    out[2] = g;
    out[3] = w;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_GBRW
    out[0] = g;
    out[1] = b;
    out[2] = r;
    out[3] = w;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_BGRW
    out[0] = b;
    out[1] = g;
    out[2] = r;
    out[3] = w;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_WRGB
    out[0] = w;
    out[1] = r;
    out[2] = g;
    out[3] = b;
#elif ARGB_COLOR_ORDER == ARGB_COLOR_ORDER_WGRB
    out[0] = w;
    out[1] = g;
    out[2] = r;
    out[3] = b;
#else
    out[0] = g;
    out[1] = r;
    out[2] = b;
    out[3] = w;
#endif
#else
    color = apply_color_correction(color);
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
             "Initializing local LED backend (SPI2+GDMA): gpio=%d pixels=%d order=%s chipset=%s bytes_per_led=%d",
             ARGB_LED_GPIO,
             ARGB_LED_COUNT,
             color_order_name(),
             chipset_name(),
             ARGB_BYTES_PER_LED);
#if ARGB_IS_RGBW
    ESP_LOGI(TAG,
             "RGBW white calibration: mode=%d white_point=%u/%u/%u",
             ARGB_RGBW_WHITE_MODE,
             (unsigned)ARGB_RGBW_WHITE_R,
             (unsigned)ARGB_RGBW_WHITE_G,
             (unsigned)ARGB_RGBW_WHITE_B);
#endif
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

#if ARGB_COLOR_CORRECTION_ENABLED
    init_gamma_luts();
#endif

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
