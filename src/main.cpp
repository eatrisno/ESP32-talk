// ESP32-S3 mesh walkie-talkie: USB-C headset, ESP-NOW, every node in range
// joins one conference automatically. See ARCHITECTURE.md and README.md.
#include <cstdio>

#include "audio.hpp"
#include "ble_link.hpp"
#include "board_io.hpp"
#include "config.hpp"
#include "console.hpp"
#include "distress.hpp"
#include "esp_coexist.h"
#include "esp_event.h"
#include "esp_now.h"
#include "esp_wifi.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "input.hpp"
#include "led.hpp"
#include "menu.hpp"
#include "net_ctrl.hpp"
#include "pairing.hpp"
#include "radio.hpp"
#include "range_walk.hpp"
#include "usb_headset.hpp"
#include "voicemail.hpp"

namespace {

const char* TAG = "app";

void on_headset_state(bool connected) {
    if (connected) {
        audio::tone(523, 35, 300);
        audio::tone(659, 45, 300);
    }
    ESP_LOGI(TAG, "headset %s", connected ? "ready" : "removed");
}

}  // namespace

extern "C" void app_main() {
    board_io::init();
    led::start();
    led::set(led::Color::Blue);
    input::init();
    pairing::load();
    ble_link::start();  // before the radio: see ble_link.hpp

    uint8_t ch = cfg::kDefaultChannel;
    uint8_t backup_ch = cfg::kDefaultBackupChannel;
    audio::set_volume(board_io::nvs_u8("vol", cfg::kDefaultVolume));
    audio::set_prompt_volume(board_io::nvs_u8("pvol", cfg::kDefaultPromptVolume));

    uint32_t session = board_io::next_session();
    if (!session) {
        led::set(led::Color::Red);
        ESP_LOGE(TAG, "cannot write session to NVS, radio stays off");
        vTaskDelay(portMAX_DELAY);
    }

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    if (!radio::start(ch, session, net_ctrl::on_rx)) {
        led::set(led::Color::Red);
        ESP_LOGE(TAG, "radio failed, halting");
        vTaskDelay(portMAX_DELAY);
    }

    pairing::apply_to_radio();
    net_ctrl::init(ch, backup_ch);
    audio::start();
    range_walk::init(board_io::nvs_u8("walk", 0) != 0);
    usb_headset::start(input::on_hid_buttons, on_headset_state);
    ble_link::open();
    console::start();

    char name[12];
    board_io::copy_node_name(name, sizeof(name));
    printf("\n%s ready on channel %u (mode: %s, audio: %s). Type 'h' for commands.\n",
           name, ch, net_ctrl::ptt_mode() ? "Classic PTT" : "Hands-Free VOX",
           net_ctrl::debug_audio() ? "Debug" : "Quiet Mode");

    for (;;) {
        uint32_t now = board_io::now_ms();

        static bool s_ready_announced = false;
        if (!s_ready_announced && (usb_headset::spk_ready() || ble_link::spk_ready())) {
            s_ready_announced = true;
            audio::prompt(wt::PROMPT_READY);
        }

        board_io::tick(now);
        input::tick(now);
        menu::tick(now);
        voicemail::tick(now);
        net_ctrl::tick(now);
        range_walk::tick(now, audio::talking() || audio::sending() || audio::receiving());
        distress::tick(now);
        ble_link::tick(now);
        // One line every 10 s that says whether the radio hears anything and why not. Printed
        // as a warning so it shows at the default log level; flash.command keeps it in flash.log.
        // Radio probe, once after boot: try each way of sharing the antenna with Bluetooth for
        // 30 s, count what the radio hears in each, keep the best. Results are in the log.
        {
            static const char* const kModes[] = {"as built", "prefer wifi", "window 100/100 ms",
                                                 "window 70/100 ms", "advertising off"};
            constexpr int kN = 5;
            static int mode = -1, best = 0;
            static uint32_t mode_ms = 0, base = 0, got[kN] = {};
            auto apply = [](int m) {
                esp_coex_preference_set(m == 1 ? ESP_COEX_PREFER_WIFI : ESP_COEX_PREFER_BALANCE);
                esp_wifi_connectionless_module_set_wake_interval(m == 2 || m == 3 ? 100 : ESP_WIFI_CONNECTIONLESS_INTERVAL_DEFAULT_MODE);
                esp_now_set_wake_window(m == 2 ? 100 : (m == 3 ? 70 : 65535));
                ble_link::probe_hold_adv(m == 4 && !ble_link::connected());
            };
            if (mode < kN && now >= 15000 && (mode < 0 || now - mode_ms >= 30000)) {
                uint32_t heard = radio::stats().heard;
                if (mode >= 0) {
                    got[mode] = heard - base;
                    ESP_LOGW("probe", "mode %d (%s): heard %lu in 30 s", mode, kModes[mode], (unsigned long)got[mode]);
                }
                mode++;
                mode_ms = now;
                base = heard;
                if (mode < kN) {
                    apply(mode);
                } else {
                    for (int i = 1; i < kN - 1; i++) {  // "advertising off" is a measurement, not a setting to keep
                        if (got[i] > got[best]) best = i;
                    }
                    apply(best);
                    ESP_LOGW("probe", "done: %lu %lu %lu %lu %lu -> keeping mode %d (%s)", (unsigned long)got[0],
                             (unsigned long)got[1], (unsigned long)got[2], (unsigned long)got[3], (unsigned long)got[4],
                             best, kModes[best]);
                }
            }
        }
        static uint32_t diag_ms = 0;
        if (now - diag_ms >= 10000) {
            diag_ms = now;
            radio::Stats r = radio::stats();
            ESP_LOGW("diag", "up %lus ch %u paired %u | tx %lu fail %lu | heard %lu other-group %lu bad-key %lu ok %lu dup %lu | phones %d",
                     (unsigned long)(now / 1000), (unsigned)radio::channel(), (unsigned)pairing::count(),
                     (unsigned long)r.tx, (unsigned long)r.tx_fail, (unsigned long)r.heard,
                     (unsigned long)r.not_allowed, (unsigned long)r.auth_fail, (unsigned long)r.rx,
                     (unsigned long)r.dup, ble_link::connected() ? 1 : 0);
        }
        pairing::tick(now);
        board_io::update_led(now);

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
