#include "xy_to_rgb.h"

#include <math.h>

static float gamma_correct(float c)
{
    if (c <= 0.0f) {
        return 0.0f;
    }
    if (c <= 0.0031308f) {
        return 12.92f * c;
    }
    return 1.055f * powf(c, 1.0f / 2.4f) - 0.055f;
}

rgb_t xy_to_rgb(float x, float y, uint8_t bri)
{
    rgb_t result = {0, 0, 0};

    if (bri == 0 || y <= 0.0f || y > 1.0f || x < 0.0f || x > 1.0f) {
        return result;
    }

    float z = 1.0f - x - y;
    float X = x / y;
    float Y = 1.0f;
    float Z = z / y;

    // sRGB D65 matrix at unit luminance, normalized so saturated colors
    // (blue, violet, red, warm white) never clip prematurely as brightness changes.
    float r_lin =  3.2406f * X - 1.5372f * Y - 0.4986f * Z;
    float g_lin = -0.9689f * X + 1.8758f * Y + 0.0415f * Z;
    float b_lin =  0.0557f * X - 0.2040f * Y + 1.0570f * Z;

    if (r_lin < 0.0f) r_lin = 0.0f;
    if (g_lin < 0.0f) g_lin = 0.0f;
    if (b_lin < 0.0f) b_lin = 0.0f;

    float max_c = r_lin;
    if (g_lin > max_c) max_c = g_lin;
    if (b_lin > max_c) max_c = b_lin;
    if (max_c > 0.0f) {
        r_lin /= max_c;
        g_lin /= max_c;
        b_lin /= max_c;
    }

    // Apply Hue perceptual brightness (0..254) uniformly in linear light
    // so color/CCT stays invariant across the full dimming range.
    float bri_scale = powf((float)bri / 254.0f, 1.8f);
    float r = gamma_correct(r_lin * bri_scale);
    float g = gamma_correct(g_lin * bri_scale);
    float b = gamma_correct(b_lin * bri_scale);

    if (r > 1.0f) r = 1.0f;
    if (g > 1.0f) g = 1.0f;
    if (b > 1.0f) b = 1.0f;

    result.r = (uint8_t)(r * 255.0f + 0.5f);
    result.g = (uint8_t)(g * 255.0f + 0.5f);
    result.b = (uint8_t)(b * 255.0f + 0.5f);

    if (result.r == 0 && result.g == 0 && result.b == 0) {
        if (r_lin >= g_lin && r_lin >= b_lin) {
            result.r = 1;
        } else if (g_lin >= b_lin) {
            result.g = 1;
        } else {
            result.b = 1;
        }
    }

    return result;
}
