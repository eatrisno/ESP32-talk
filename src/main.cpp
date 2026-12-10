// ESP32-S3 mesh walkie-talkie: USB-C headset, ESP-NOW, every node in range
// joins one conference automatically. See ARCHITECTURE.md and README.md.
#include <cstdio>

#include "audio.hpp"
#include "board_io.hpp"
#include "config.hpp"
#include "console.hpp"
#include "distress.hpp"
#include "esp_event.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "flight_rec.hpp"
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
    const bool safe = board_io::boot_info().safe_mode;
    if (!safe) flight_rec::init();
    led::start();
    led::set(led::Color::Blue);
    input::init();
    pairing::load();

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

    if (!safe) flight_rec::boot(session);

    ESP_ERROR_CHECK(esp_netif_init());
    ESP_ERROR_CHECK(esp_event_loop_create_default());
    if (!radio::start(ch, session, net_ctrl::on_rx)) {
        led::set(led::Color::Red);
        ESP_LOGE(TAG, "radio failed, halting");
        vTaskDelay(portMAX_DELAY);
    }

    if (safe) radio::set_relay_enabled(false);
    pairing::apply_to_radio();
    net_ctrl::init(ch, backup_ch);
    audio::start();
    range_walk::init(!safe && board_io::nvs_u8("walk", 0) != 0);
    usb_headset::start(input::on_hid_buttons, on_headset_state);
    console::start();
    radio::set_app_ready();

    char name[12];
    board_io::copy_node_name(name, sizeof(name));
    printf("\n%s ready on channel %u (mode: %s, audio: %s). Type 'h' for commands.\n",
           name, ch, net_ctrl::ptt_mode() ? "Classic PTT" : "Hands-Free VOX",
           net_ctrl::debug_audio() ? "Debug" : "Quiet Mode");

    for (;;) {
        uint32_t now = board_io::now_ms();

        static bool s_ready_announced = false;
        if (!s_ready_announced && usb_headset::spk_ready()) {
            s_ready_announced = true;
            // The last run ended in a crash (panic, watchdog, brownout): three low notes first,
            // so it is noticed without a console. `s` and `flog` say more.
            // Safe mode (crash after crash): the three notes twice.
            if (board_io::boot_info().crashed) {
                for (int i = 0; i < (safe ? 6 : 3); i++) {
                    audio::tone(196, 160, 450);
                    audio::tone(0, i == 2 ? 400 : 90);
                }
            }
            audio::prompt(wt::PROMPT_READY);
        }

        board_io::tick(now);
        input::tick(now);
        menu::tick(now);
        voicemail::tick(now);
        net_ctrl::tick(now);
        range_walk::tick(now, audio::talking() || audio::sending() || audio::receiving());
        distress::tick(now);
        if (!safe) flight_rec::tick(now);
        pairing::tick(now);
        board_io::update_led(now);

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
