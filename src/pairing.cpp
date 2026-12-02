#include "pairing.hpp"

#include <cstdio>
#include <cstring>

#include "audio.hpp"
#include "board_io.hpp"
#include "esp_mac.h"
#include "net_ctrl.hpp"
#include "protocol.hpp"
#include "radio.hpp"

namespace pairing {
namespace {

struct PairedPeer {
    uint32_t id;
    uint8_t mac[6];
    char name[16];
};

struct PairingGroup {
    uint8_t count;           // paired remote peers (e.g. 2 for a 3-node group)
    uint8_t expected_group;  // total nodes in group (including self)
    PairedPeer peers[4];
};

PairingGroup s_group = {};
PairingGroup s_staging = {};
bool s_active = false;
uint32_t s_start_ms = 0;
uint8_t s_target_count = 3;

void save() {
    board_io::nvs_save_blob("pair_grp", &s_group, sizeof(s_group));
}

void finish(bool success) {
    if (!s_active) return;
    s_active = false;
    if (success && s_staging.count > 0) {
        s_group = s_staging;
        save();
        apply_to_radio();
        printf("\n*** [PAIRING SUCCESS] %u peer(s) paired and saved to NVS! ***\n", s_group.count);
        for (uint8_t i = 0; i < s_group.count; i++) {
            printf("  #%u: [%s] (ID %08lx) MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
                   i + 1, s_group.peers[i].name, (unsigned long)s_group.peers[i].id,
                   s_group.peers[i].mac[0], s_group.peers[i].mac[1], s_group.peers[i].mac[2],
                   s_group.peers[i].mac[3], s_group.peers[i].mac[4], s_group.peers[i].mac[5]);
        }
        printf("Zero-Scan Static Lock is now ACTIVE. Background scans are permanently OFF.\n\n");
        net_ctrl::notify_connected(true);
    } else {
        printf("\n*** [PAIRING TIMEOUT] No new peers added. Current paired count: %u ***\n\n",
               s_group.count);
        net_ctrl::notify_disconnected();
    }
}

void handle_pair_payload(const uint8_t* plain, size_t len, bool send_ack) {
    if (len < sizeof(wt::PairPayload)) return;
    wt::PairPayload pp;
    memcpy(&pp, plain, sizeof(pp));
    pp.name[sizeof(pp.name) - 1] = 0;
    if (!s_active || pp.sender == radio::self_id()) return;

    for (uint8_t i = 0; i < s_staging.count; i++) {
        if (s_staging.peers[i].id == pp.sender) return;
    }
    if (s_staging.count >= 4) return;

    PairedPeer& p = s_staging.peers[s_staging.count++];
    p.id = pp.sender;
    memcpy(p.mac, pp.mac, 6);
    strncpy(p.name, pp.name, sizeof(p.name) - 1);
    p.name[sizeof(p.name) - 1] = 0;
    printf("  -> %s [%s] (ID %08lx) [%u/%u]\n",
           send_ack ? "Paired with" : "ACK from",
           p.name, (unsigned long)p.id, s_staging.count + 1, s_target_count);
    audio::tone(1046, 30, 200);

    if (send_ack) {
        wt::PairPayload ack;
        ack.sender = radio::self_id();
        esp_read_mac(ack.mac, ESP_MAC_WIFI_STA);
        board_io::copy_node_name(ack.name, sizeof(ack.name));
        ack.expected_group = s_target_count;
        radio::send(wt::MSG_PAIR_ACK, reinterpret_cast<const uint8_t*>(&ack), sizeof(ack));
    }

    if (s_staging.count + 1 >= s_target_count) {
        finish(true);
    }
}

}  // namespace

void load() {
    size_t len = sizeof(s_group);
    memset(&s_group, 0, sizeof(s_group));
    board_io::nvs_get_blob("pair_grp", &s_group, &len);
    if (len != sizeof(s_group) || s_group.count > 4) {
        memset(&s_group, 0, sizeof(s_group));
    }
}

void apply_to_radio() {
    uint32_t ids[4] = {};
    for (uint8_t i = 0; i < s_group.count && i < 4; i++) {
        ids[i] = s_group.peers[i].id;
        radio::seed_paired_peer(s_group.peers[i].id, s_group.peers[i].mac, s_group.peers[i].name);
    }
    radio::set_group_whitelist(ids, s_group.count);
}

void start(uint8_t target_group_size) {
    s_active = true;
    s_start_ms = board_io::now_ms();
    s_target_count = target_group_size;
    memset(&s_staging, 0, sizeof(s_staging));
    s_staging.expected_group = target_group_size;
    printf("\n=======================================================\n");
    printf("  ENTERING PAIRING MODE (Group Size: %u Nodes)\n", target_group_size);
    printf("  Bring all %u nodes close together (< 1m).\n", target_group_size);
    printf("  Pairing beacon active for 10 seconds...\n");
    printf("=======================================================\n\n");
    audio::tone(880, 50, 200);
}

void clear() {
    memset(&s_group, 0, sizeof(s_group));
    save();
    apply_to_radio();
    printf("\n*** [PAIRING] Pairing group cleared. Network set to OPEN Mesh. ***\n\n");
}

void tick(uint32_t now) {
    if (!s_active) return;
    static uint32_t last_pair_beacon = 0;
    if (now - last_pair_beacon >= 400) {
        last_pair_beacon = now;
        wt::PairPayload pp;
        pp.sender = radio::self_id();
        esp_read_mac(pp.mac, ESP_MAC_WIFI_STA);
        board_io::copy_node_name(pp.name, sizeof(pp.name));
        pp.expected_group = s_target_count;
        radio::send(wt::MSG_PAIR_BEACON, reinterpret_cast<const uint8_t*>(&pp), sizeof(pp));
    }
    if (now - s_start_ms >= 10000) {
        finish(s_staging.count > 0);
    }
}

void on_rx_beacon(const uint8_t* plain, size_t len) { handle_pair_payload(plain, len, true); }
void on_rx_ack(const uint8_t* plain, size_t len) { handle_pair_payload(plain, len, false); }

uint8_t count() { return s_group.count; }

bool is_paired_peer(uint32_t id) {
    for (uint8_t i = 0; i < s_group.count; i++) {
        if (s_group.peers[i].id == id) return true;
    }
    return false;
}

bool all_paired_healthy(uint32_t now) {
    if (s_group.count == 0) return false;
    radio::peers_lock();
    bool ok = (radio::peers().count() >= s_group.count);
    if (ok) {
        for (uint8_t i = 0; i < s_group.count; i++) {
            const wt::Peer* pp = radio::peers().find(s_group.peers[i].id);
            if (!pp || (now - pp->last_ms > 15000) || pp->hops > 0 || pp->rssi < -78) {
                ok = false;
                break;
            }
        }
    }
    radio::peers_unlock();
    return ok;
}

bool any_paired_alive(uint32_t now, uint32_t max_age_ms) {
    if (s_group.count == 0) return false;
    bool alive = false;
    radio::peers_lock();
    for (uint8_t i = 0; i < s_group.count; i++) {
        const wt::Peer* pp = radio::peers().find(s_group.peers[i].id);
        if (pp && (now - pp->last_ms <= max_age_ms)) {
            alive = true;
            break;
        }
    }
    radio::peers_unlock();
    return alive;
}

void print_status() {
    printf("\n=== [PAIRING GROUP STATUS] ===\n");
    printf("  Total Paired Peers: %u (Expected Group Size: %u)\n",
           s_group.count, s_group.expected_group ? s_group.expected_group : 3);
    if (s_group.count == 0) {
        printf("  Status: OPEN MESH (Not paired to specific group)\n");
    } else {
        for (uint8_t i = 0; i < s_group.count; i++) {
            printf("  #%u: [%-12s] ID: %08lx  MAC: %02x:%02x:%02x:%02x:%02x:%02x\n",
                   i + 1, s_group.peers[i].name, (unsigned long)s_group.peers[i].id,
                   s_group.peers[i].mac[0], s_group.peers[i].mac[1], s_group.peers[i].mac[2],
                   s_group.peers[i].mac[3], s_group.peers[i].mac[4], s_group.peers[i].mac[5]);
        }
        printf("  Static Lock: ACTIVE (Zero background scanning, locked on Ch %u)\n",
               radio::channel());
    }
    printf("==============================\n\n");
}

void print_summary_line() {
    if (s_group.count > 0) {
        printf("  group: %u-node pairing [", s_group.count + 1);
        for (uint8_t i = 0; i < s_group.count; i++) {
            printf("%s%s", i > 0 ? ", " : "", s_group.peers[i].name);
        }
        printf("] (Zero-Scan Static Lock: ACTIVE)\n");
    } else {
        printf("  group: OPEN MESH (Type 'pair' to bind dedicated 3-node group)\n");
    }
}

}  // namespace pairing
