// ESP32-S3 mesh walkie-talkie: USB-C headset, ESP-NOW, every node in range
// joins one conference automatically. See ARCHITECTURE.md and README.md.
#include <cstdio>

#include "audio.hpp"
#include "ble_link.hpp"
#include "board_io.hpp"
#include "config.hpp"
#include "console.hpp"
#include "distress.hpp"
#include "esp_event.h"

#include "esp_heap_caps.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_task_wdt.h"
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
        // This loop drives buttons, pairing, the phone link and the SOS. If it ever stops for
        // 5 s (a deadlock), the watchdog restarts the node by itself instead of leaving it
        // hung until someone power-cycles it; the next boot's log says "task watchdog".
        static bool s_watched = false;
        if (!s_watched) {
            s_watched = esp_task_wdt_add(nullptr) == ESP_OK;
        }
        if (s_watched) esp_task_wdt_reset();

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
        static uint32_t diag_ms = 0;
        if (now - diag_ms >= 10000) {
            diag_ms = now;
            radio::Stats r = radio::stats();
            audio::Stats a = audio::stats();
            uint32_t mic = 0, bad = 0, spk = 0, fail = 0, gaps = 0;
            ble_link::audio_counts(mic, bad, spk, fail, gaps);
            const board_io::BootInfo& bi = board_io::boot_info();
            if (now < 25000) {  // at the start of every run: how this boot came about
                ESP_LOGW("diag", "boot #%lu after %s; crashes so far %lu (last: %s)%s; free RAM %u B (largest block %u)",
                         (unsigned long)bi.boots, board_io::reset_reason_str(bi.reason), (unsigned long)bi.crashes,
                         bi.crashes ? board_io::reset_reason_str(bi.last_crash) : "none",
                         bi.core_dump ? ", core dump in flash" : "",
                         (unsigned)heap_caps_get_free_size(MALLOC_CAP_INTERNAL),
                         (unsigned)heap_caps_get_largest_free_block(MALLOC_CAP_INTERNAL));
            }
            {
                // On-air rate, measured: average time and size of the broadcasts of the last 10 s,
                // next to what that size should take at LR 250k and at 1 Mbit/s.
                static uint32_t n0 = 0, b0 = 0, u0 = 0;
                uint32_t n = r.tx_timed - n0, b = r.tx_timed_bytes - b0, u = r.tx_timed_us - u0;
                n0 = r.tx_timed; b0 = r.tx_timed_bytes; u0 = r.tx_timed_us;
                if (n > 0) {
                    unsigned avg_b = b / n, avg_us = u / n;
                    ESP_LOGW("diag", "air: rate setting %s; %lu broadcasts, avg %u B in %u.%u ms (LR 250k ~%u.%u ms, 1 Mbit/s ~%u.%u ms)",
                             radio::rate_mode_str(radio::rate_mode()), (unsigned long)n, avg_b, avg_us / 1000, (avg_us % 1000) / 100,
                             (3100 + 32 * avg_b) / 1000, ((3100 + 32 * avg_b) % 1000) / 100,
                             (400 + 8 * avg_b) / 1000, ((400 + 8 * avg_b) % 1000) / 100);
                }
            }
            ESP_LOGW("diag", "up %lus ch %u | radio tx %lu fail %lu heard %lu ok %lu badkey %lu | voice sent %lu played %lu lost %lu late %lu underrun %lu delay %lums opus %d/%d | phone %d mic %lu bad %lu gaps %lu spk %lu fail %lu",
                     (unsigned long)(now / 1000), (unsigned)radio::channel(), (unsigned long)r.tx,
                     (unsigned long)r.tx_fail, (unsigned long)r.heard, (unsigned long)r.rx, (unsigned long)r.auth_fail,
                     (unsigned long)a.frames_sent, (unsigned long)a.frames_played, (unsigned long)a.lost,
                     (unsigned long)a.late, (unsigned long)a.spk_underrun, (unsigned long)a.delay_ms,
                     a.opus_tx ? 1 : 0, a.opus_rx ? 1 : 0, ble_link::connected() ? 1 : 0,
                     (unsigned long)mic, (unsigned long)bad, (unsigned long)gaps, (unsigned long)spk, (unsigned long)fail);
        }
        pairing::tick(now);
        board_io::update_led(now);

        vTaskDelay(pdMS_TO_TICKS(10));
    }
}
