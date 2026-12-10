#include "input.hpp"

#include <cstdio>
#include <initializer_list>

#include "audio.hpp"
#include "board_io.hpp"
#include "button.hpp"
#include "click_seq.hpp"
#include "config.hpp"
#include "distress.hpp"
#include "driver/gpio.h"
#include "esp_log.h"
#include "flight_rec.hpp"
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
wt::ClickSeq s_boot_clicks;  // menu closed: 1 = menu, 2 = ping, 3 = pair, 5 = SOS
bool s_locked = false;
enum class HoldUsed : uint8_t { No, Select, Unlock };
HoldUsed s_boot_hold_used = HoldUsed::No;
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

// The run of clicks on BOOT has ended (menu closed): do what the count means.
void finish_boot_clicks(uint32_t now) {
    const wt::ClickAction a = s_boot_clicks.poll(now);
    if (a == wt::ClickAction::None) return;
    if (menu::active() || s_locked || distress::active() || distress::armed() || voicemail::recording()) return;
    switch (a) {
        case wt::ClickAction::Menu:
            if (board_io::boot_info().safe_mode) audio::tone(196, 60, 300);  // no menu in safe mode
            else menu::enter();
            break;
        case wt::ClickAction::Ping:
            net_ctrl::send_ping();
            break;
        case wt::ClickAction::Pair:
            ESP_LOGI(TAG, "3 BOOT clicks -> pairing");
            pairing::start(0, false);
            break;
        case wt::ClickAction::Sos:
            ESP_LOGI(TAG, "5 BOOT clicks -> SOS countdown");
            distress::arm();
            break;
        default: break;
    }
}

void handle_press(wt::Press p, int which) {
    if (p == wt::Press::None) return;
    ESP_LOGI(TAG, "Button %d event: %d", which, static_cast<int>(p));

    // An SOS is counting down: any press calls it off (the hold that armed it gives no event
    // on release).
    if (distress::armed()) {
        if (p == wt::Press::Click || p == wt::Press::Long) distress::cancel_arm();
        return;
    }

    // BOOT, menu closed: 1 click = menu, 2 = ping, 3 = pair, 5 = SOS (counted, acting when the
    // clicking stops); hold 2.5 s = SOS as well.
    // In the menu: click = next, hold 0.8 s = select (at once, no need to release); back is the
    // talk button. Locked: hold 0.8 s = unlock.
    if (which == 3) {
        uint32_t now = board_io::now_ms();
        if (distress::active()) {
            s_boot_clicks.reset();
            if (p == wt::Press::Click) distress::toggle();
            return;
        }
        if (voicemail::recording()) {
            s_boot_clicks.reset();
            if (p == wt::Press::Click) voicemail::send();
            return;
        }
        // A hold that already did something (select, unlock) is over: its release, or holding
        // on to 2.5 s, must not also ping, unlock again or start an SOS.
        if (s_boot_hold_used != HoldUsed::No) {
            const HoldUsed used = s_boot_hold_used;
            s_boot_hold_used = HoldUsed::No;
            if (p == wt::Press::LongUp) return;
            if (p == wt::Press::Hold) {
                // Locked buttons never block an SOS: the hold that unlocked, kept to 2.5 s.
                if (used == HoldUsed::Unlock && !menu::active()) distress::arm();
                return;
            }
            // anything else is a new press
        }
        if (s_locked) {
            if (p == wt::Press::Click) {
                audio::prompt_clear();
                audio::prompt(wt::PROMPT_LOCKED);                          // "locked"
            } else if (p == wt::Press::Long) {                             // held 0.8 s = unlock
                set_locked(false);
                s_boot_hold_used = HoldUsed::Unlock;
            }
            return;
        }
        if (!menu::active()) {
            // Clicks are counted and act when the clicking stops (see finish_boot_clicks).
            if (p == wt::Press::Click) s_boot_clicks.click(now);
            else if (p == wt::Press::Hold) distress::arm();                // held 2.5 s = SOS
            return;
        }
        if (p == wt::Press::Click) menu::next();
        else if (p == wt::Press::Long) {                                   // held 0.8 s = select
            menu::select();
            s_boot_hold_used = HoldUsed::Select;
        }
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
        if (menu::active()) {  // in the menu the talk button is "back"
            s_talk_click_count = 0;
            if (p == wt::Press::Click) menu::back();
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

bool locked() { return s_locked; }
void set_locked(bool on) {
    if (on == s_locked) return;
    s_locked = on;
    s_boot_clicks.reset();
    audio::prompt_clear();
    audio::prompt(on ? wt::PROMPT_LOCKED : wt::PROMPT_UNLOCKED);
    flight_rec::event(wt::FEV_LOCK, on ? 1 : 0, 0);
    printf("[Lock] buttons %s\n", on ? "LOCKED (hold the menu button 0.8 s to unlock)" : "unlocked");
}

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
        if (!net_ctrl::ptt_mode() || voicemail::recording() || menu::active()) {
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
    if ((!net_ctrl::ptt_mode() || menu::active()) && cfg::kPinTalk != GPIO_NUM_NC) {
        handle_press(s_headset_btn.update(low(cfg::kPinTalk), now), 0);
    }
    handle_press(s_up_btn.update(low(cfg::kPinVolUp), now), 1);
    handle_press(s_down_btn.update(low(cfg::kPinVolDown), now), 2);

    bool gpio_ptt_down = (cfg::kPinTalk != GPIO_NUM_NC && low(cfg::kPinTalk));
    static bool s_last_gpio_ptt_down = false;
    static uint32_t s_gpio_down_ms = 0;
    if (gpio_ptt_down && !s_last_gpio_ptt_down && distress::armed()) distress::cancel_arm();
    if (net_ctrl::ptt_mode() && !menu::active() && !voicemail::recording() && !distress::active() &&
        !distress::armed()) {
        if (gpio_ptt_down) {
            if (!s_last_gpio_ptt_down) s_gpio_down_ms = now;
            if (!net_ctrl::ptt_active() && (now - s_gpio_down_ms >= 30)) {
                const bool busy = net_ctrl::busy_blip();  // before our own state changes anything
                net_ctrl::set_ptt_active(true);
                net_ctrl::broadcast_state();
                if (!busy) audio::tone(880, 25, 350);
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

    finish_boot_clicks(now);

    if (s_talk_click_count > 0 && (now - s_last_talk_click_ms > kMultiClickWindowMs)) {
        s_talk_click_count = 0;
    }
}

}  // namespace input
