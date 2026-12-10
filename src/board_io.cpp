#include "boot_guard.hpp"
#include "board_io.hpp"

#include <cstring>

#include "audio.hpp"
#include "config.hpp"
#include "distress.hpp"
#include "driver/gpio.h"
#include "driver/temperature_sensor.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_core_dump.h"
#include "esp_system.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_random.h"
#include "esp_rom_sys.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "led.hpp"
#include "menu.hpp"
#include "nvs.h"
#include "nvs_flash.h"
#include "pairing.hpp"
#include "usb_headset.hpp"
#include "voicemail.hpp"

namespace board_io {
namespace {

const char* TAG = "board";

nvs_handle_t s_nvs = 0;
SemaphoreHandle_t s_mtx = nullptr;
char s_name[12] = "";
bool s_nvs_dirty = false;
uint32_t s_nvs_dirty_ms = 0;

temperature_sensor_handle_t s_temp_sensor = nullptr;
adc_oneshot_unit_handle_t s_volt_adc = nullptr;
adc_cali_handle_t s_volt_cali = nullptr;
adc_channel_t s_volt_chan = ADC_CHANNEL_4;
volatile uint16_t s_voltage_mv = 0;
uint32_t s_last_volt_ms = 0;

uint32_t s_led_distress_flash_ms = 0;
bool s_led_distress_red_on = false;
uint32_t s_led_vm_flash_ms = 0;
bool s_led_vm_amber_on = false;

void init_voltage_adc() {
    adc_unit_t unit = ADC_UNIT_1;
    if (adc_oneshot_io_to_channel(cfg::kPinVoltAdc, &unit, &s_volt_chan) != ESP_OK ||
        unit != ADC_UNIT_1) {
        ESP_LOGW(TAG, "kPinVoltAdc GPIO%d is not ADC1; voltage sense disabled", cfg::kPinVoltAdc);
        return;
    }
    adc_oneshot_unit_init_cfg_t ucfg = {};
    ucfg.unit_id = ADC_UNIT_1;
    if (adc_oneshot_new_unit(&ucfg, &s_volt_adc) != ESP_OK) return;

    adc_oneshot_chan_cfg_t ccfg = {};
    ccfg.bitwidth = ADC_BITWIDTH_DEFAULT;
    ccfg.atten = ADC_ATTEN_DB_12;
    if (adc_oneshot_config_channel(s_volt_adc, s_volt_chan, &ccfg) != ESP_OK) {
        adc_oneshot_del_unit(s_volt_adc);
        s_volt_adc = nullptr;
        return;
    }
    adc_cali_curve_fitting_config_t cal_cfg = {};
    cal_cfg.unit_id = ADC_UNIT_1;
    cal_cfg.chan = s_volt_chan;
    cal_cfg.atten = ADC_ATTEN_DB_12;
    cal_cfg.bitwidth = ADC_BITWIDTH_DEFAULT;
    if (adc_cali_create_scheme_curve_fitting(&cal_cfg, &s_volt_cali) != ESP_OK) {
        s_volt_cali = nullptr;
    }
}

uint16_t read_voltage_mv() {
    if (!s_volt_adc) return 0;
    gpio_pulldown_en(cfg::kPinVoltAdc);
    esp_rom_delay_us(150);
    int raw = 0, mv = 0;
    bool ok = (adc_oneshot_read(s_volt_adc, s_volt_chan, &raw) == ESP_OK);
    if (ok && s_volt_cali) adc_cali_raw_to_voltage(s_volt_cali, raw, &mv);
    else if (ok) mv = (raw * 3100) / 4095;
    gpio_pulldown_dis(cfg::kPinVoltAdc);
    if (!ok || mv < 250) return 0;

    esp_rom_delay_us(300);
    int sum_mv = 0;
    int valid = 0;
    for (int i = 0; i < 8; i++) {
        if (adc_oneshot_read(s_volt_adc, s_volt_chan, &raw) == ESP_OK) {
            int sample_mv = 0;
            if (s_volt_cali) adc_cali_raw_to_voltage(s_volt_cali, raw, &sample_mv);
            else sample_mv = (raw * 3100) / 4095;
            sum_mv += sample_mv;
            valid++;
        }
    }
    if (valid == 0) return 0;
    float scaled = (static_cast<float>(sum_mv) / valid) * cfg::kVoltDividerRatio;
    if (scaled < 0.0f) scaled = 0.0f;
    if (scaled > 65535.0f) scaled = 65535.0f;
    return static_cast<uint16_t>(scaled + 0.5f);
}

BootInfo s_boot;

// Counts this boot; a reset the firmware did not ask for is counted and logged as a crash.
void record_boot() {
    esp_reset_reason_t r = esp_reset_reason();
    s_boot.reason = static_cast<uint8_t>(r);
    s_boot.crashed = r == ESP_RST_PANIC || r == ESP_RST_INT_WDT || r == ESP_RST_TASK_WDT ||
                     r == ESP_RST_WDT || r == ESP_RST_BROWNOUT;
    nvs_get_u32(s_nvs, "boots", &s_boot.boots);
    nvs_get_u32(s_nvs, "crashes", &s_boot.crashes);
    nvs_get_u8(s_nvs, "lastcrash", &s_boot.last_crash);
    s_boot.boots++;
    nvs_set_u32(s_nvs, "boots", s_boot.boots);
    uint8_t run = 0;
    nvs_get_u8(s_nvs, "crashrun", &run);
    s_boot.crash_run = wt::crash_run_next(run, s_boot.crashed);
    s_boot.safe_mode = wt::safe_mode_for(s_boot.crash_run);
    if (s_boot.crash_run != run) nvs_set_u8(s_nvs, "crashrun", s_boot.crash_run);
    if (s_boot.crashed) {
        s_boot.crashes++;
        s_boot.last_crash = s_boot.reason;
        nvs_set_u32(s_nvs, "crashes", s_boot.crashes);
        nvs_set_u8(s_nvs, "lastcrash", s_boot.last_crash);
    }
    nvs_commit(s_nvs);
    esp_err_t dump = esp_core_dump_image_check();
    s_boot.core_dump = dump == ESP_OK;
    // Leftover bytes of an older partition layout are not a dump: clear them once, so the
    // check stops logging an error at every boot.
    if (dump != ESP_OK && dump != ESP_ERR_NOT_FOUND) esp_core_dump_image_erase();
    if (s_boot.safe_mode) {
        ESP_LOGE("boot", "SAFE MODE: %u crashes in a row. Radio and voice only (no relay, menu, "
                 "flight recorder). A power cycle returns to normal.", s_boot.crash_run);
    }
    if (s_boot.crashed) {
        ESP_LOGE("boot", "previous run ended in a %s reset (crash %lu of %lu boots)%s",
                 reset_reason_str(s_boot.reason), (unsigned long)s_boot.crashes,
                 (unsigned long)s_boot.boots, s_boot.core_dump ? ", core dump in flash" : "");
    }
}

}  // namespace

const BootInfo& boot_info() { return s_boot; }

const char* reset_reason_str(uint8_t reason) {
    switch (static_cast<esp_reset_reason_t>(reason)) {
        case ESP_RST_POWERON:  return "power-on";
        case ESP_RST_EXT:      return "reset pin";
        case ESP_RST_SW:       return "software restart";
        case ESP_RST_PANIC:    return "panic";
        case ESP_RST_INT_WDT:  return "interrupt watchdog";
        case ESP_RST_TASK_WDT: return "task watchdog";
        case ESP_RST_WDT:      return "watchdog";
        case ESP_RST_DEEPSLEEP: return "deep sleep";
        case ESP_RST_BROWNOUT: return "brownout";
        case ESP_RST_USB:      return "USB";
        default:               return "unknown";
    }
}

void init() {
    s_mtx = xSemaphoreCreateMutex();
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        nvs_flash_erase();
        e = nvs_flash_init();
    }
    ESP_ERROR_CHECK(e);
    ESP_ERROR_CHECK(nvs_open("wt", NVS_READWRITE, &s_nvs));
    record_boot();

    size_t len = sizeof(s_name);
    if (nvs_get_str(s_nvs, "name", s_name, &len) != ESP_OK || !s_name[0]) {
        uint8_t mac[6];
        esp_read_mac(mac, ESP_MAC_WIFI_STA);
        snprintf(s_name, sizeof(s_name), "wt-%02x%02x", mac[4], mac[5]);
    }

    temperature_sensor_config_t temp_cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(10, 80);
    if (temperature_sensor_install(&temp_cfg, &s_temp_sensor) == ESP_OK) {
        temperature_sensor_enable(s_temp_sensor);
    }
    init_voltage_adc();
    s_voltage_mv = read_voltage_mv();
}

void tick(uint32_t now) {
    // Up for a while without crashing: the run of crashes is over (this boot stays as it is).
    if (s_boot.crash_run && now >= wt::kStableMs) {
        s_boot.crash_run = 0;
        nvs_put_u8("crashrun", 0);
    }
    if (now - s_last_volt_ms >= 10000) {
        s_last_volt_ms = now;
        s_voltage_mv = read_voltage_mv();
    }
    if (s_nvs_dirty && (now - s_nvs_dirty_ms >= 2000)) {
        xSemaphoreTake(s_mtx, portMAX_DELAY);
        nvs_commit(s_nvs);
        s_nvs_dirty = false;
        xSemaphoreGive(s_mtx);
    }
}

void update_led(uint32_t now) {
    using led::Color;
    if (distress::active() || distress::peer_id() != 0) {
        if (now - s_led_distress_flash_ms >= 250) {
            s_led_distress_flash_ms = now;
            s_led_distress_red_on = !s_led_distress_red_on;
        }
        led::set(s_led_distress_red_on ? Color::Red : Color::Off);
        return;
    }
    if (pairing::active()) {
        static uint32_t s_pair_led_ms = 0;
        static bool s_pair_cyan = false;
        if (now - s_pair_led_ms >= 220) {
            s_pair_led_ms = now;
            s_pair_cyan = !s_pair_cyan;
            led::flash(s_pair_cyan ? Color::Cyan : Color::Blue, 180);
        }
        return;
    }
    if (menu::active()) {
        led::set(Color::White);
        return;
    }
    if (voicemail::recording()) {
        if (now - s_led_vm_flash_ms >= 300) {
            s_led_vm_flash_ms = now;
            s_led_vm_amber_on = !s_led_vm_amber_on;
        }
        led::set(s_led_vm_amber_on ? Color::Amber : Color::Off);
        return;
    }

    static bool s_was_sending = false;
    static bool s_was_receiving = false;
    bool sending = audio::sending();
    bool receiving = audio::receiving();
    if (sending && !s_was_sending) led::flash(Color::Red, 70);
    if (receiving && !s_was_receiving) led::flash(Color::Green, 70);
    s_was_sending = sending;
    s_was_receiving = receiving;

    if (audio::loopback()) led::set(Color::White);
    else if (audio::talking()) led::set(Color::Red);   // solid red = mic open
    else if (!usb_headset::spk_ready()) led::set(Color::Blue);
    else led::set(Color::Off);
}

uint32_t now_ms() { return static_cast<uint32_t>(esp_timer_get_time() / 1000); }

uint32_t next_session() {
    uint32_t s = 0;
    if (nvs_get_u32(s_nvs, "session", &s) != ESP_OK || s == 0)
        s = (1u << 30) + (esp_random() & ((1u << 30) - 1));
    if (s >= UINT32_MAX - 1)
        s = (1u << 30) + (esp_random() & ((1u << 30) - 1));
    s++;
    if (nvs_set_u32(s_nvs, "session", s) != ESP_OK || nvs_commit(s_nvs) != ESP_OK)
        return 0;
    return s;
}

uint8_t nvs_u8(const char* key, uint8_t def) {
    uint8_t v = def;
    nvs_get_u8(s_nvs, key, &v);
    return v;
}

void nvs_put_u8(const char* key, uint8_t value) {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    nvs_set_u8(s_nvs, key, value);
    s_nvs_dirty = true;
    s_nvs_dirty_ms = now_ms();
    xSemaphoreGive(s_mtx);
}

void nvs_get_blob(const char* key, void* out, size_t* len) {
    ::nvs_get_blob(s_nvs, key, out, len);
}

void nvs_save_blob(const char* key, const void* data, size_t len) {
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    nvs_set_blob(s_nvs, key, data, len);
    nvs_commit(s_nvs);
    xSemaphoreGive(s_mtx);
}

void set_node_name(const char* name) {
    if (!name) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    strncpy(s_name, name, sizeof(s_name) - 1);
    s_name[sizeof(s_name) - 1] = 0;
    nvs_set_str(s_nvs, "name", s_name);
    s_nvs_dirty = true;
    s_nvs_dirty_ms = now_ms();
    xSemaphoreGive(s_mtx);
}

void copy_node_name(char* out, size_t max_len) {
    if (!out || max_len == 0) return;
    xSemaphoreTake(s_mtx, portMAX_DELAY);
    strncpy(out, s_name, max_len - 1);
    out[max_len - 1] = 0;
    xSemaphoreGive(s_mtx);
}

uint16_t voltage_mv() { return s_voltage_mv; }

float temperature_c() {
    float t = 0.0f;
    if (s_temp_sensor) temperature_sensor_get_celsius(s_temp_sensor, &t);
    return t;
}

}  // namespace board_io
