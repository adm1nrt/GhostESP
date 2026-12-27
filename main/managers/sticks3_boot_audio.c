#include "managers/sticks3_boot_audio.h"

#include <math.h>
#include <stdint.h>
#include <stddef.h>

#include "driver/gpio.h"
#include "driver/i2s_std.h"
#include "esp_log.h"
#include "esp_rom_sys.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "lvgl_i2c/i2c_manager.h"
#include "sdkconfig.h"
#include "soc/soc_caps.h"

#define STICKS3_I2C_PORT CONFIG_LV_I2C_DISPLAY_PORT
#define STICKS3_PM1_ADDR 0x6E
#define STICKS3_ES8311_ADDR 0x18
#define STICKS3_SAMPLE_RATE 22050
#define STICKS3_PI2 6.28318530718f

static const char *TAG = "StickS3Boot";

static esp_err_t pm1_read(uint8_t reg, uint8_t *value)
{
    esp_err_t ret = lvgl_i2c_read(STICKS3_I2C_PORT, STICKS3_PM1_ADDR, reg, value, 1);
    esp_rom_delay_us(500); /* M5PM1 requires a short I2C read guard interval. */
    return ret;
}

static esp_err_t pm1_write(uint8_t reg, uint8_t value)
{
    esp_err_t ret = lvgl_i2c_write(STICKS3_I2C_PORT, STICKS3_PM1_ADDR, reg, &value, 1);
    esp_rom_delay_us(500); /* M5PM1 write-cycle guard interval. */
    return ret;
}

static esp_err_t pm1_update(uint8_t reg, uint8_t mask, uint8_t value)
{
    uint8_t current = 0;
    esp_err_t ret = pm1_read(reg, &current);
    if (ret != ESP_OK) return ret;
    current = (uint8_t)((current & (uint8_t)~mask) | (value & mask));
    return pm1_write(reg, current);
}

/* PYG2 is the active-low L3B enable used by the LCD and audio hardware.
 * PYG3 controls the onboard speaker amplifier. */
static esp_err_t pm1_gpio_output(uint8_t pin, bool level)
{
    if (pin > 4) return ESP_ERR_INVALID_ARG;

    const uint8_t bit = (uint8_t)(1U << pin);
    const uint8_t func_mask = (uint8_t)(0x03U << (pin * 2U));

    esp_err_t ret = pm1_update(0x16, func_mask, 0x00); /* GPIO function */
    if (ret != ESP_OK) return ret;
    ret = pm1_update(0x10, bit, bit);                  /* output mode */
    if (ret != ESP_OK) return ret;
    ret = pm1_update(0x13, bit, 0x00);                 /* push-pull */
    if (ret != ESP_OK) return ret;
    return pm1_update(0x11, bit, level ? bit : 0x00);  /* output latch */
}

static esp_err_t es8311_write(uint8_t reg, uint8_t value)
{
    return lvgl_i2c_write(STICKS3_I2C_PORT, STICKS3_ES8311_ADDR,
                          reg, &value, 1);
}

static esp_err_t es8311_start(void)
{
    /* Values and order match the M5Stack M5Unified StickS3 ES8311 setup. */
    static const uint8_t init[][2] = {
        {0x00, 0x80}, /* CSM power on / reset */
        {0x01, 0xB5}, /* clock manager */
        {0x02, 0x18}, /* clock multiplier */
        {0x0D, 0x01}, /* power up analog circuitry */
        {0x12, 0x00}, /* power up DAC */
        {0x13, 0x10}, /* enable output drive */
        {0x32, 0xBF}, /* DAC volume: 0 dB; PCM amplitude is kept low */
        {0x37, 0x08}, /* bypass DAC equalizer */
    };

    for (size_t i = 0; i < sizeof(init) / sizeof(init[0]); ++i) {
        esp_err_t ret = es8311_write(init[i][0], init[i][1]);
        if (ret != ESP_OK) {
            ESP_LOGE(TAG, "ES8311 write reg 0x%02X failed: %s",
                     init[i][0], esp_err_to_name(ret));
            return ret;
        }
    }
    return ESP_OK;
}

static esp_err_t write_tone(i2s_chan_handle_t tx, uint16_t frequency,
                            uint32_t duration_ms)
{
    enum { CHUNK_FRAMES = 256 };
    int16_t pcm[CHUNK_FRAMES * 2];
    const uint32_t total_frames =
        (STICKS3_SAMPLE_RATE * duration_ms) / 1000U;
    uint32_t frame = 0;
    const uint32_t fade_frames = STICKS3_SAMPLE_RATE / 200U; /* 5 ms */

    while (frame < total_frames) {
        uint32_t frames = total_frames - frame;
        if (frames > CHUNK_FRAMES) frames = CHUNK_FRAMES;

        for (uint32_t n = 0; n < frames; ++n) {
            const uint32_t position = frame + n;
            float envelope = 1.0f;
            if (position < fade_frames) {
                envelope = (float)position / (float)fade_frames;
            } else if (position + fade_frames > total_frames) {
                envelope = (float)(total_frames - position) / (float)fade_frames;
            }
            const float phase =
                STICKS3_PI2 * (float)frequency * (float)position /
                (float)STICKS3_SAMPLE_RATE;
            /* Quiet original retro chime; no copyrighted Windows audio sample. */
            const int16_t sample = (int16_t)(2800.0f * envelope * sinf(phase));
            pcm[n * 2] = sample;
            pcm[n * 2 + 1] = sample;
        }

        size_t bytes = (size_t)frames * 2U * sizeof(int16_t);
        size_t offset = 0;
        while (offset < bytes) {
            size_t written = 0;
            esp_err_t ret = i2s_channel_write(
                tx, ((const uint8_t *)pcm) + offset, bytes - offset,
                &written, pdMS_TO_TICKS(150));
            if (ret != ESP_OK || written == 0) {
                ESP_LOGE(TAG, "I2S tone write failed: %s",
                         esp_err_to_name(ret));
                return ret == ESP_OK ? ESP_FAIL : ret;
            }
            offset += written;
        }
        frame += frames;
    }
    return ESP_OK;
}

esp_err_t sticks3_boot_audio_init_and_play(void)
{
    ESP_LOGI(TAG, "Starting StickS3 power/audio diagnostics");

    esp_err_t ret = lvgl_i2c_init(STICKS3_I2C_PORT);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2C bus init failed: %s", esp_err_to_name(ret));
        return ret;
    }

    /* M5PM1 may be in its low-power state. A START/STOP address probe is the
     * wake signal documented by M5Stack; give the controller time to wake. */
    ret = lvgl_i2c_write(STICKS3_I2C_PORT, STICKS3_PM1_ADDR,
                         I2C_NO_REG, NULL, 0);
    esp_rom_delay_us(10000);
    if (ret != ESP_OK) {
        ESP_LOGW(TAG, "M5PM1 wake probe returned %s; trying register read",
                 esp_err_to_name(ret));
    }

    uint8_t pm1_id = 0;
    ret = pm1_read(0x00, &pm1_id);
    if (ret != ESP_OK) {
        vTaskDelay(pdMS_TO_TICKS(800));
        ret = lvgl_i2c_write(STICKS3_I2C_PORT, STICKS3_PM1_ADDR,
                             I2C_NO_REG, NULL, 0);
        esp_rom_delay_us(10000);
        if (ret == ESP_OK) ret = pm1_read(0x00, &pm1_id);
    }
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "M5PM1 at 0x6E not responding after wake/retry: %s",
                 esp_err_to_name(ret));
        return ret;
    }
    ESP_LOGI(TAG, "M5PM1 detected, device ID=0x%02X", pm1_id);

    /* Turn on L3B first: this powers LCD/backlight and the ES8311 codec. */
    ret = pm1_gpio_output(2, false);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Cannot enable L3B through PM1 PYG2: %s",
                 esp_err_to_name(ret));
        return ret;
    }
    vTaskDelay(pdMS_TO_TICKS(20));
    ESP_LOGI(TAG, "L3B power enabled through PM1 PYG2");

    /* Configure PYG3 as a low push-pull output before enabling the amp. */
    ret = pm1_gpio_output(3, false);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Cannot configure speaker PYG3: %s",
                 esp_err_to_name(ret));
        return ret;
    }

    ret = es8311_start();
    if (ret != ESP_OK) return ret;

    i2s_chan_handle_t tx = NULL;
    i2s_chan_config_t channel_cfg =
        I2S_CHANNEL_DEFAULT_CONFIG(I2S_NUM_0, I2S_ROLE_MASTER);
    channel_cfg.auto_clear = true;
    ret = i2s_new_channel(&channel_cfg, &tx, NULL);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S0 channel creation failed: %s",
                 esp_err_to_name(ret));
        return ret;
    }

    i2s_std_config_t std_cfg = {
        .clk_cfg = I2S_STD_CLK_DEFAULT_CONFIG(STICKS3_SAMPLE_RATE),
        .slot_cfg = I2S_STD_PHILIPS_SLOT_DEFAULT_CONFIG(
            I2S_DATA_BIT_WIDTH_16BIT, I2S_SLOT_MODE_STEREO),
        .gpio_cfg = {
            .mclk = GPIO_NUM_18,
            .bclk = GPIO_NUM_17,
            .ws = GPIO_NUM_15,
            .dout = GPIO_NUM_14,
            .din = I2S_GPIO_UNUSED,
            .invert_flags = {
                .mclk_inv = false,
                .bclk_inv = false,
                .ws_inv = false,
            },
        },
    };
    std_cfg.clk_cfg.mclk_multiple = I2S_MCLK_MULTIPLE_256;
    std_cfg.slot_cfg.slot_mask = I2S_STD_SLOT_BOTH;
    std_cfg.slot_cfg.ws_width = 16;
    std_cfg.slot_cfg.bit_shift = true;
#if !SOC_I2S_HW_VERSION_1
    std_cfg.slot_cfg.left_align = true;
    std_cfg.slot_cfg.big_endian = false;
    std_cfg.slot_cfg.bit_order_lsb = false;
#else
    std_cfg.slot_cfg.msb_right = false;
#endif

    ret = i2s_channel_init_std_mode(tx, &std_cfg);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S0 standard mode init failed: %s",
                 esp_err_to_name(ret));
        i2s_del_channel(tx);
        return ret;
    }

    ret = pm1_gpio_output(3, true);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "Cannot enable speaker amplifier PYG3: %s",
                 esp_err_to_name(ret));
        i2s_del_channel(tx);
        return ret;
    }

    ret = i2s_channel_enable(tx);
    if (ret != ESP_OK) {
        ESP_LOGE(TAG, "I2S0 enable failed: %s", esp_err_to_name(ret));
        (void)pm1_gpio_output(3, false);
        i2s_del_channel(tx);
        return ret;
    }

    /* M5Stack explicitly requires this settling time on StickS3. */
    vTaskDelay(pdMS_TO_TICKS(1000));
    ESP_LOGI(TAG, "Playing original retro startup chime");

    static const uint16_t notes[] = {523, 659, 784, 1047};
    for (size_t i = 0; i < sizeof(notes) / sizeof(notes[0]); ++i) {
        ret = write_tone(tx, notes[i], 125);
        if (ret != ESP_OK) break;
    }

    /* Disable the external amplifier while I2S is still alive. */
    (void)pm1_gpio_output(3, false);
    (void)i2s_channel_disable(tx);
    (void)i2s_del_channel(tx);

    if (ret == ESP_OK) {
        ESP_LOGI(TAG, "StickS3 boot chime completed");
    }
    return ret;
}
