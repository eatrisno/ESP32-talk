#include "input.hpp"

#include <initializer_list>

#include "audio.hpp"
#include "ble_link.hpp"
#include "board_io.hpp"
#include "button.hpp"
#include "config.hpp"
#include "distress.hpp"
#include "driver/gpio.h"
#include "esp_log.h"
#include "hid_buttons.hpp"
#include "menu.hpp"
#include "net_ctrl.hpp"
#include "pairing.hpp"
#include "voicemail.hpp"

namespace input {
namespace {

const char* TAG = "input";

volatile uint8_t s_hid_down = 0;
wt::ButtonDetector s_headset_btn, s_boot_btn, s_up_btn, s_down_btn;

uint32_t s_last_talk_click_ms = 0;
uint8_t s_talk_click_count = 0;
uint32_t s_last_boot_click_ms = 0;
uint8_t s_boot_click_count = 0;
constexpr uint32_t kMultiClickWindowMs = 600;

void init_gpio(gpio_num_t pin) {
    if (pin == GPIO_NUM_NC) return;
    gpio_config_t c = {};
    c.pin_bit_mask = 1ULL << pin;
    c.mode = GPIO_MODE_INPUT;
    c.pull_up_en = GPIO_PULLUP_ENABLE;
    gpio_config(&c);
}

bool low(gpio_num_t pin) { return pin != GPIO_NUM_NC && gpio_get_level(pin) == 0; }

void handle_press(wt::Press p, int which) {
    if (p == wt::Press::None) return;
    ESP_LOGI(TAG, "Button %d event: %d", which, static_cast<int>(p));

    if (which == 3) {  // ESP32 BOOT button: 3x rapid click = Pair, 1x click = Menu, Long = Ping
        uint32_t now = board_io::now_ms();
        if (distress::active()) {
            distress::toggle();
            return;
        }
        if (voicemail::recording()) {
            if (p == wt::Press::Click) voicemail::send();
            return;
        }
        if (p == wt::Press::Click) {
            if (s_boot_click_count > 0 && (now - s_last_boot_click_ms <= 550)) {
                s_boot_click_count++;
            } else {
                s_boot_click_count = 1;
            }
            s_last_boot_click_ms = now;
            if (s_boot_click_count >= 3) {
                s_boot_click_count = 0;
                if (menu::active()) menu::exit(false);
                ESP_LOGI(TAG, "3 rapid BOOT clicks -> Pairing Mode activated!");
                pairing::start(0, false);
                ble_link::open_pairing();  // the same gesture lets a new phone bond
                return;
            }
        }
        if (!menu::active()) {
            if (p == wt::Press::Click) menu::enter();
            else if (p == wt::Press::Long) net_ctrl::send_ping();
            return;
        }
        if (p == wt::Press::Click) menu::next();
        else if (p == wt::Press::Long) menu::select();   // fires while held: no release timing
        return;
    }

    if (which == 0) {  // Headset Talk button (HID & kPinTalk)
        uint32_t now = board_io::now_ms();
        if (distress::active()) {
            if (now - distress::activated_ms() < 1500) return;
            s_talk_click_count = 0;
            distress::toggle();
            return;
        }
        if (voicemail::recording()) {
            if (p == wt::Press::Click) {
                s_talk_click_count = 0;
                voicemail::send();
            }
            return;
        }
        if (p == wt::Press::Click) {
            if (s_talk_click_count > 0 && (now - s_last_talk_click_ms <= kMultiClickWindowMs)) {
                s_talk_click_count++;
            } else {
                s_talk_click_count = 1;
            }
            s_last_talk_click_ms = now;
            if (s_talk_click_count >= 5) {
                s_talk_click_count = 0;
                ESP_LOGI(TAG, "5 rapid clicks detected -> Emergency SOS activated!");
                distress::toggle();
                return;
            }
            if (!net_ctrl::ptt_mode()) net_ctrl::toggle_talk();
            else net_ctrl::toggle_ptt();
        }
        return;
    }

    if (p != wt::Press::Click) return;  // long/hold on the volume buttons do nothing (yet)
    if (which == 1) {
        if (menu::active()) menu::prev();
        else net_ctrl::volume_step(+10);
    }
    if (which == 2) {
        if (menu::active()) menu::next();
        else net_ctrl::volume_step(-10);
    }
}

}  // namespace

void init() {
    for (gpio_num_t p : {cfg::kPinBoot, cfg::kPinTalk, cfg::kPinVolUp, cfg::kPinVolDown}) {
        init_gpio(p);
    }
}

void on_hid_buttons(uint8_t down) { s_hid_down = down; }

void tick(uint32_t now) {
    uint8_t hid = s_hid_down;

    uint8_t tog = hid & wt::HID_BTN_TALK_TOGGLE;
    static bool s_first_hid = true;
    static uint8_t s_last_toggle = 0;
    static uint8_t s_last_hid = 0;
    static uint32_t s_hid_talk_start = 0;
    static bool s_hid_talk_long_sent = false;

    if (s_first_hid) {
        s_first_hid = false;
        s_last_toggle = tog;
        s_last_hid = hid;
    } else if (tog != s_last_toggle) {
        s_last_toggle = tog;
        if (!net_ctrl::ptt_mode() || voicemail::recording()) {
            handle_press(wt::Press::Click, 0);
        }
    }

    if ((hid & wt::HID_BTN_VOL_UP) && !(s_last_hid & wt::HID_BTN_VOL_UP)) {
        handle_press(wt::Press::Click, 1);
    }
    if ((hid & wt::HID_BTN_VOL_DOWN) && !(s_last_hid & wt::HID_BTN_VOL_DOWN)) {
        handle_press(wt::Press::Click, 2);
    }

    if ((hid & wt::HID_BTN_TALK) && !(s_last_hid & wt::HID_BTN_TALK)) {
        s_hid_talk_start = now;
        s_hid_talk_long_sent = false;
    }
    if ((hid & wt::HID_BTN_TALK) && !s_hid_talk_long_sent && (now - s_hid_talk_start >= 400)) {
        s_hid_talk_long_sent = true;
    }
    if (!(hid & wt::HID_BTN_TALK) && (s_last_hid & wt::HID_BTN_TALK)) {
        if (!s_hid_talk_long_sent) handle_press(wt::Press::Click, 0);
    }
    s_last_hid = hid;

    handle_press(s_boot_btn.update(low(cfg::kPinBoot), now), 3);
    if (!net_ctrl::ptt_mode() && cfg::kPinTalk != GPIO_NUM_NC) {
        handle_press(s_headset_btn.update(low(cfg::kPinTalk), now), 0);
    }
    handle_press(s_up_btn.update(low(cfg::kPinVolUp), now), 1);
    handle_press(s_down_btn.update(low(cfg::kPinVolDown), now), 2);

    bool gpio_ptt_down = (cfg::kPinTalk != GPIO_NUM_NC && low(cfg::kPinTalk));
    static bool s_last_gpio_ptt_down = false;
    static uint32_t s_gpio_down_ms = 0;
    if (net_ctrl::ptt_mode() && !menu::active() && !voicemail::recording() && !distress::active()) {
        if (gpio_ptt_down) {
            if (!s_last_gpio_ptt_down) s_gpio_down_ms = now;
            if (!net_ctrl::ptt_active() && (now - s_gpio_down_ms >= 30)) {
                net_ctrl::set_ptt_active(true);
                net_ctrl::broadcast_state();
                audio::tone(880, 25, 350);
                ESP_LOGI(TAG, "PTT: TX active (GPIO 4 held)");
            }
        } else if (s_last_gpio_ptt_down && net_ctrl::ptt_active()) {
            net_ctrl::set_ptt_active(false);
            net_ctrl::broadcast_state();
            audio::tone(587, 25, 300);
            audio::tone(0, 10);
            audio::tone(880, 35, 300);
            ESP_LOGI(TAG, "PTT: TX ended (GPIO 4 released - Roger beep)");
        }
    }
    s_last_gpio_ptt_down = gpio_ptt_down;

    if (s_talk_click_count > 0 && (now - s_last_talk_click_ms > kMultiClickWindowMs)) {
        s_talk_click_count = 0;
    }
}

}  // namespace input
