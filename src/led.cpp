#include "led.hpp"

#include "config.hpp"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "led_strip.h"

namespace led {
namespace {

constexpr uint8_t kFlashBrightness = 32;  // clearly visible for short ping/status blinks

led_strip_handle_t s_strip;
volatile Color s_steady = Color::Off, s_flash = Color::Off;
volatile int64_t s_flash_until = 0;
volatile uint8_t s_blink_rem = 0;     // remaining on+off phases (even = off gap, odd = on pulse)
volatile uint16_t s_blink_on_ms = 120;
volatile uint16_t s_blink_off_ms = 80;
volatile int64_t s_blink_phase_until = 0;

void rgb(Color c, uint8_t k, uint8_t& r, uint8_t& g, uint8_t& b) {
    r = g = b = 0;
    switch (c) {
        case Color::Red: r = k; break;
        case Color::Green: g = k; break;
        case Color::Blue: b = k; break;
        case Color::Amber: r = k; g = (k > 1) ? (k / 2) : 1; break;
        case Color::Cyan: g = k; b = k; break;
        case Color::White: r = g = b = k; break;
        case Color::Off: break;
    }
}

void task(void*) {
    Color shown_c = Color::White;
    uint8_t shown_k = 255;
    for (;;) {
        int64_t now_us = esp_timer_get_time();
        Color c = s_steady;
        uint8_t k = cfg::kLedBrightness;

        if (s_blink_rem > 0) {
            if (now_us >= s_blink_phase_until) {
                uint8_t rem = s_blink_rem - 1;
                s_blink_rem = rem;
                if (rem > 0) {
                    uint16_t dur = (rem & 1) ? s_blink_on_ms : s_blink_off_ms;
                    s_blink_phase_until = now_us + static_cast<int64_t>(dur) * 1000;
                }
            }
            if (s_blink_rem > 0) {
                c = (s_blink_rem & 1) ? s_flash : Color::Off;
                k = kFlashBrightness;
            }
        } else if (now_us < s_flash_until) {
            c = s_flash;
            k = kFlashBrightness;
        }

        if (c != shown_c || k != shown_k) {
            uint8_t r, g, b;
            rgb(c, k, r, g, b);
            led_strip_set_pixel(s_strip, 0, r, g, b);
            led_strip_refresh(s_strip);
            shown_c = c;
            shown_k = k;
        }
        vTaskDelay(pdMS_TO_TICKS(20));
    }
}

}  // namespace

void start() {
    led_strip_config_t sc = {};
    sc.strip_gpio_num = cfg::kPinLed;
    sc.max_leds = 1;
    sc.led_model = LED_MODEL_WS2812;
    sc.color_component_format = LED_STRIP_COLOR_COMPONENT_FMT_GRB;
    led_strip_rmt_config_t rc = {};
    rc.resolution_hz = 10 * 1000 * 1000;
    if (led_strip_new_rmt_device(&sc, &rc, &s_strip) != ESP_OK) return;
    led_strip_clear(s_strip);
    xTaskCreatePinnedToCore(task, "led", 2560, nullptr, 2, nullptr, 0);
}

void set(Color c) { s_steady = c; }

void flash(Color c, uint16_t ms) {
    s_blink_rem = 0;
    s_flash = c;
    s_flash_until = esp_timer_get_time() + static_cast<int64_t>(ms) * 1000;
}

void blink(Color c, uint8_t count, uint16_t on_ms, uint16_t off_ms) {
    if (count == 0) return;
    s_flash = c;
    s_blink_on_ms = on_ms;
    s_blink_off_ms = off_ms;
    s_blink_phase_until = esp_timer_get_time() + static_cast<int64_t>(on_ms) * 1000;
    s_blink_rem = static_cast<uint8_t>(count * 2 - 1);  // starts in ON phase (odd)
}

}  // namespace led
