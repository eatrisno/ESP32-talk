#include "distress.hpp"

#include <cstdio>
#include <cstring>

#include "audio.hpp"
#include "board_io.hpp"
#include "net_ctrl.hpp"
#include "protocol.hpp"
#include "radio.hpp"

namespace distress {
namespace {

volatile bool s_active = false;
uint32_t s_activated_ms = 0;
volatile uint32_t s_peer = 0;
char s_peer_name[12] = "";
uint32_t s_last_tx_ms = 0;
uint32_t s_last_beep_ms = 0;
uint32_t s_last_rx_ms = 0;

void sound_alert() {
    audio::prompt_clear();
    audio::prompt(wt::PROMPT_EMERGENCY_RX);
}

void sound_all_clear() {
    audio::prompt_clear();
    audio::prompt(wt::PROMPT_EMERGENCY_OFF);
}

void send_packet(bool is_active) {
    wt::DistressPayload dp;
    dp.sender = radio::self_id();
    dp.active = is_active ? 1 : 0;
    board_io::copy_node_name(dp.name, sizeof(dp.name));
    radio::send(wt::MSG_DISTRESS, reinterpret_cast<const uint8_t*>(&dp), sizeof(dp));
}

}  // namespace

bool active() { return s_active; }
uint32_t peer_id() { return s_peer; }
uint32_t activated_ms() { return s_activated_ms; }

void toggle() {
    s_active = !s_active;
    send_packet(s_active);
    audio::prompt_clear();
    if (s_active) {
        s_activated_ms = board_io::now_ms();
        printf("\n*** [DISTRESS ACTIVATED] Emergency SOS broadcasting! Click button to cancel. ***\n\n");
        audio::prompt(wt::PROMPT_EMERGENCY_ON);
        audio::set_talking(true);
        net_ctrl::broadcast_state();
    } else {
        printf("\n*** [DISTRESS CANCELLED] All-clear broadcasted. ***\n\n");
        audio::prompt(wt::PROMPT_EMERGENCY_OFF);
        uint8_t mic_saved = board_io::nvs_u8("mic", 0);
        audio::set_talking(!net_ctrl::ptt_mode() && (mic_saved != 0));
        net_ctrl::broadcast_state();
    }
}

void on_rx_packet(const uint8_t* plain, size_t len, int8_t rssi) {
    if (len < sizeof(wt::DistressPayload)) return;
    wt::DistressPayload dp;
    memcpy(&dp, plain, sizeof(dp));
    dp.name[sizeof(dp.name) - 1] = 0;
    if (dp.active) {
        bool is_new = (s_peer != dp.sender);
        s_peer = dp.sender;
        s_last_rx_ms = board_io::now_ms();
        strncpy(s_peer_name, dp.name, sizeof(s_peer_name) - 1);
        s_peer_name[sizeof(s_peer_name) - 1] = 0;
        if (is_new) {
            printf("\n*** [DISTRESS ALERT] Emergency SOS from %s (%08lx)! RSSI: %d dBm ***\n\n",
                   dp.name, (unsigned long)dp.sender, rssi);
            sound_alert();
            s_last_beep_ms = board_io::now_ms();
        }
    } else if (s_peer == dp.sender) {
        s_peer = 0;
        printf("\n[DISTRESS CLEARED] Emergency resolved by %s (%08lx).\n\n",
               dp.name, (unsigned long)dp.sender);
        sound_all_clear();
    }
}

void tick(uint32_t now) {
    if (s_active) {
        if (now - s_last_tx_ms >= 2000) {
            s_last_tx_ms = now;
            send_packet(true);
        }
        if (now - s_last_beep_ms >= 10000) {
            s_last_beep_ms = now;
            audio::tone(800, 30, 250);
        }
    } else if (s_peer != 0) {
        if (now - s_last_rx_ms > 8000) {
            s_peer = 0;
            sound_all_clear();
        } else if (now - s_last_beep_ms >= 12000) {
            s_last_beep_ms = now;
            sound_alert();
        }
    }
}

}  // namespace distress
