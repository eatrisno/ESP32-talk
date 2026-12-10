#include "pairing.hpp"

#include <cstdio>
#include <cstring>

#include "audio.hpp"
#include "board_io.hpp"
#include "esp_mac.h"
#include "flight_rec.hpp"
#include "led.hpp"
#include "net_ctrl.hpp"
#include "protocol.hpp"
#include "radio.hpp"

namespace pairing {
namespace {

constexpr uint32_t kPairWindowMs    = 25000;  // 25s window: unhurried multi-node button presses
constexpr uint32_t kSyncGraceMs     = 3000;   // keep gossiping full roster for 3s so last board converges
constexpr uint32_t kBeaconPeriodMs  = 350;
constexpr uint32_t kSonarTickMs     = 2000;

struct PairedPeer {
    uint32_t id;
    uint8_t mac[6];
    char name[16];
};

struct PairingGroup {
    uint8_t count;           // paired remote peers (1..4 -> 2..5 total nodes)
    uint8_t expected_group;  // total nodes in group (including self)
    PairedPeer peers[4];
};

PairingGroup s_group = {};
PairingGroup s_staging = {};
uint8_t s_initial_count = 0;
uint8_t s_new_added = 0;
bool s_active = false;
uint32_t s_start_ms = 0;
uint32_t s_grace_until_ms = 0;
uint32_t s_last_beacon_ms = 0;
uint32_t s_last_tick_tone_ms = 0;
uint8_t s_target_count = 0;  // 0 = flexible additive window

uint32_t s_sync_stamp = 1;
int s_sync_burst_left = 0;
uint32_t s_sync_next_ms = 0;
uint32_t s_celebrate_solid_until_ms = 0;
uint8_t s_celebrate_blink_nodes = 0;

void save() {
    board_io::nvs_save_blob("pair_grp", &s_group, sizeof(s_group));
}

// Highest session each paired peer was heard on, kept in NVS. After a reboot this node has no
// replay window yet; with the floor, a recording from an earlier boot of a peer stays rejected.
// (A recording from the peer's current boot can still play once, until the peer itself is heard.)
struct SessionFloor {
    uint32_t id;
    uint32_t session;
};
SessionFloor s_floors[4] = {};
constexpr uint32_t kFloorCheckMs = 2000;
uint32_t s_floor_check_ms = 0;

void save_floors() {
    board_io::nvs_save_blob("pair_sess", s_floors, sizeof(s_floors));
}

bool in_group(uint32_t id) {
    for (uint8_t i = 0; i < s_group.count && i < 4; i++)
        if (s_group.peers[i].id == id) return true;
    return false;
}

// The entry for a peer; a new one replaces an entry of a node that left the group.
SessionFloor* floor_entry(uint32_t id, bool create) {
    if (id == 0) return nullptr;
    for (auto& f : s_floors)
        if (f.id == id) return &f;
    if (!create) return nullptr;
    for (auto& f : s_floors) {
        if (f.id == 0 || !in_group(f.id)) {
            f.id = id;
            f.session = 0;
            return &f;
        }
    }
    return nullptr;
}

// Records sessions the paired peers moved to (one NVS write per reboot of a peer).
void track_session_floors() {
    bool dirty = false;
    for (uint8_t i = 0; i < s_group.count && i < 4; i++) {
        uint32_t id = s_group.peers[i].id;
        uint32_t heard = radio::heard_session(id);
        if (heard == 0) continue;
        SessionFloor* f = floor_entry(id, true);
        if (!f || heard <= f->session) continue;
        f->session = heard;
        radio::set_session_floor(id, heard);
        dirty = true;
    }
    if (dirty) save_floors();
}

bool upsert_peer(PairingGroup& grp, uint32_t id, const uint8_t mac[6], const char* name) {
    if (id == 0 || id == radio::self_id()) return false;
    for (uint8_t i = 0; i < grp.count; i++) {
        if (grp.peers[i].id == id) {
            bool valid_mac = false;
            for (int k = 0; k < 6; k++) if (mac[k] != 0) valid_mac = true;
            if (valid_mac) memcpy(grp.peers[i].mac, mac, 6);
            if (name && name[0]) {
                strncpy(grp.peers[i].name, name, sizeof(grp.peers[i].name) - 1);
                grp.peers[i].name[sizeof(grp.peers[i].name) - 1] = 0;
            }
            return false;  // already present
        }
    }
    if (grp.count >= 4) return false;
    PairedPeer& p = grp.peers[grp.count++];
    p = {};
    p.id = id;
    if (mac) memcpy(p.mac, mac, 6);
    if (name && name[0]) {
        strncpy(p.name, name, sizeof(p.name) - 1);
        p.name[sizeof(p.name) - 1] = 0;
    }
    return true;
}

void build_pair_payload(wt::PairPayload& pp) {
    memset(&pp, 0, sizeof(pp));
    pp.sender = radio::self_id();
    esp_read_mac(pp.mac, ESP_MAC_WIFI_STA);
    board_io::copy_node_name(pp.name, sizeof(pp.name));
    pp.expected_group = s_target_count ? s_target_count : static_cast<uint8_t>(s_staging.count + 1);
    pp.roster_count = s_staging.count > 4 ? 4 : s_staging.count;
    for (uint8_t i = 0; i < pp.roster_count; i++) {
        pp.roster[i].id = s_staging.peers[i].id;
        memcpy(pp.roster[i].mac, s_staging.peers[i].mac, 6);
        strncpy(pp.roster[i].name, s_staging.peers[i].name, sizeof(pp.roster[i].name) - 1);
    }
}

void send_sync_roster() {
    if (s_group.count == 0) return;
    wt::PairSyncPayload sp = {};
    sp.sender = radio::self_id();
    sp.stamp = ++s_sync_stamp;
    sp.member_count = static_cast<uint8_t>(1 + (s_group.count > 4 ? 4 : s_group.count));
    sp.members[0].id = radio::self_id();
    esp_read_mac(sp.members[0].mac, ESP_MAC_WIFI_STA);
    board_io::copy_node_name(sp.members[0].name, sizeof(sp.members[0].name));
    for (uint8_t i = 0; i < s_group.count && i < 4; i++) {
        sp.members[i + 1].id = s_group.peers[i].id;
        memcpy(sp.members[i + 1].mac, s_group.peers[i].mac, 6);
        strncpy(sp.members[i + 1].name, s_group.peers[i].name, sizeof(sp.members[i + 1].name) - 1);
    }
    radio::send(wt::MSG_PAIR_SYNC, reinterpret_cast<const uint8_t*>(&sp), sizeof(sp));
}

void announce_group_complete(uint8_t total_nodes) {
    // 1. Visual: 2.5s solid bright Green followed by N Green blinks (= total nodes in group)
    led::flash(led::Color::Green, 2500);
    s_celebrate_solid_until_ms = board_io::now_ms() + 2600;
    s_celebrate_blink_nodes = total_nodes;

    // 2. Audio: rising triad chime + "Connected [Two/Three/Four/Five]" (never suppressed by cooldown)
    audio::tone(659, 30, 300);
    audio::tone(880, 30, 300);
    audio::tone(1175, 45, 320);
    audio::prompt_clear();
    audio::prompt(wt::PROMPT_CONNECTED);
    if (total_nodes >= 1 && total_nodes <= 13) {
        audio::prompt(static_cast<wt::PromptId>(wt::PROMPT_NUM_1 + (total_nodes - 1)));
    }
}

void finish(bool success) {
    if (!s_active) return;
    s_active = false;
    s_grace_until_ms = 0;

    if (success && s_staging.count > 0) {
        s_staging.expected_group = static_cast<uint8_t>(s_staging.count + 1);
        s_group = s_staging;
        save();
        apply_to_radio();

        uint8_t total_nodes = static_cast<uint8_t>(s_group.count + 1);
        printf("\n*** [PAIRING COMPLETE] %u-node group active (%u remote peer%s saved to NVS)! ***\n",
               total_nodes, s_group.count, s_group.count == 1 ? "" : "s");
        for (uint8_t i = 0; i < s_group.count; i++) {
            printf("  #%u: [%-12s] (ID %08lx) MAC %02x:%02x:%02x:%02x:%02x:%02x\n",
                   i + 1, s_group.peers[i].name, (unsigned long)s_group.peers[i].id,
                   s_group.peers[i].mac[0], s_group.peers[i].mac[1], s_group.peers[i].mac[2],
                   s_group.peers[i].mac[3], s_group.peers[i].mac[4], s_group.peers[i].mac[5]);
        }
        printf("Zero-Scan Static Lock is ACTIVE. Pushing roster sync to teammates...\n\n");

        // Push updated roster to any existing paired teammates so they learn newly added nodes automatically
        send_sync_roster();
        s_sync_burst_left = 3;
        s_sync_next_ms = board_io::now_ms() + 500;

        announce_group_complete(total_nodes);
        flight_rec::event(wt::FEV_PAIRED, total_nodes);
    } else {
        printf("\n*** [PAIRING TIMEOUT] No new peers discovered. Existing paired peers preserved (%u). ***\n\n",
               s_group.count);
        led::blink(led::Color::Red, 3, 150, 100);
        audio::tone(440, 40, 280);
        audio::tone(0, 20);
        audio::tone(311, 60, 280);
        audio::prompt_clear();
        audio::prompt(wt::PROMPT_DISCONNECTED);
    }
}

void handle_pair_payload(const uint8_t* plain, size_t len, bool send_ack) {
    if (!s_active || len < wt::kLegacyPairPayloadLen) return;
    wt::PairPayload pp = {};
    memcpy(&pp, plain, len >= sizeof(wt::PairPayload) ? sizeof(wt::PairPayload) : wt::kLegacyPairPayloadLen);
    pp.name[sizeof(pp.name) - 1] = 0;
    if (pp.sender == radio::self_id()) return;

    uint32_t now = board_io::now_ms();
    bool added_any = false;

    // A node that is being paired by hand may have had its flash erased (its session restarts
    // at a new random value, possibly lower): forget what was remembered about it.
    if (SessionFloor* f = floor_entry(pp.sender, false)) {
        if (f->session != 0) {
            f->session = 0;
            save_floors();
        }
    }

    if (upsert_peer(s_staging, pp.sender, pp.mac, pp.name)) {
        added_any = true;
        s_new_added++;
        printf("  -> Discovered [%s] (ID %08lx) — group now %u node(s)\n",
               pp.name[0] ? pp.name : "peer", (unsigned long)pp.sender, s_staging.count + 1);
    }

    // Merge gossiped roster entries so 3+ nodes or newly added nodes learn the entire group!
    if (len >= sizeof(wt::PairPayload) && pp.roster_count <= 4) {
        for (uint8_t i = 0; i < pp.roster_count; i++) {
            char rname[13] = {};
            memcpy(rname, pp.roster[i].name, 12);
            if (upsert_peer(s_staging, pp.roster[i].id, pp.roster[i].mac, rname)) {
                added_any = true;
                s_new_added++;
                printf("  -> Merged teammate [%s] (ID %08lx) via [%s] — group now %u node(s)\n",
                       rname[0] ? rname : "peer", (unsigned long)pp.roster[i].id,
                       pp.name[0] ? pp.name : "peer", s_staging.count + 1);
            }
        }
    }

    if (added_any) {
        led::flash(led::Color::Green, 180);
        audio::tone(880, 25, 250);
        audio::tone(1175, 35, 280);
        // Extend/set 3s grace sync whenever a new member joins so every board receives the full roster
        if (s_target_count > 0 && (s_staging.count + 1 >= s_target_count)) {
            s_grace_until_ms = now + kSyncGraceMs;
        } else if (s_target_count == 0 && s_new_added > 0) {
            // In flexible additive mode, finish 4s after the last newly discovered node (or at 25s max)
            // so 2, 3, or 4 nodes clicked within a few seconds of each other all finish cleanly!
            uint32_t candidate_end = now + 4500;
            if (candidate_end > s_grace_until_ms) s_grace_until_ms = candidate_end;
        }
    }

    if (send_ack) {
        wt::PairPayload ack;
        build_pair_payload(ack);
        radio::send(wt::MSG_PAIR_ACK, reinterpret_cast<const uint8_t*>(&ack), sizeof(ack));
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
    len = sizeof(s_floors);
    memset(s_floors, 0, sizeof(s_floors));
    board_io::nvs_get_blob("pair_sess", s_floors, &len);
    if (len != sizeof(s_floors)) memset(s_floors, 0, sizeof(s_floors));
}

void apply_to_radio() {
    uint32_t ids[4] = {};
    for (uint8_t i = 0; i < s_group.count && i < 4; i++) {
        ids[i] = s_group.peers[i].id;
        radio::seed_paired_peer(s_group.peers[i].id, s_group.peers[i].mac, s_group.peers[i].name);
        const SessionFloor* f = floor_entry(s_group.peers[i].id, false);
        radio::set_session_floor(s_group.peers[i].id, f ? f->session : 0);
    }
    radio::set_group_whitelist(ids, s_group.count);
}

bool active() { return s_active; }

void start(uint8_t target_group_size, bool reset_existing) {
    uint32_t now = board_io::now_ms();
    s_active = true;
    s_start_ms = now;
    s_grace_until_ms = 0;
    s_last_beacon_ms = 0;
    s_last_tick_tone_ms = now;
    s_target_count = target_group_size;
    s_new_added = 0;

    if (reset_existing) {
        memset(&s_staging, 0, sizeof(s_staging));
        s_initial_count = 0;
    } else {
        // Additive by default: keep existing paired peers so adding a 3rd/4th node never drops old peers!
        s_staging = s_group;
        s_initial_count = s_group.count;
    }

    // Temporarily open radio whitelist during active pairing window so new nodes' frames are heard cleanly
    radio::set_group_whitelist(nullptr, 0);
    // ... and lift the session floors, so a paired node whose flash was erased is heard again.
    // apply_to_radio() puts them back when the window closes.
    for (uint8_t i = 0; i < s_group.count && i < 4; i++) radio::set_session_floor(s_group.peers[i].id, 0);

    printf("\n===========================================================\n");
    printf("  PAIRING MODE ACTIVE (%s, 25s window)\n",
           reset_existing ? "FRESH RESET" : "ADD / MERGE GROUP");
    if (s_initial_count > 0) {
        printf("  Existing peers kept: %u (new nodes will be added & synced!)\n", s_initial_count);
    }
    printf("  LED: Fast Cyan/Blue blink while searching -> Solid Green when complete.\n");
    printf("  Click Pair (or 3x click BOOT) on the nodes you want to connect...\n");
    printf("===========================================================\n\n");

    audio::prompt_clear();
    audio::prompt(wt::PROMPT_MENU_PAIR);
    audio::tone(880, 40, 260);
}

void clear() {
    s_active = false;
    s_grace_until_ms = 0;
    for (uint8_t i = 0; i < s_group.count && i < 4; i++) radio::set_session_floor(s_group.peers[i].id, 0);
    memset(&s_group, 0, sizeof(s_group));
    memset(&s_staging, 0, sizeof(s_staging));
    memset(s_floors, 0, sizeof(s_floors));
    save();
    save_floors();
    apply_to_radio();
    led::blink(led::Color::Amber, 2, 150, 100);
    audio::tone(600, 35, 260);
    audio::tone(0, 15);
    audio::tone(400, 50, 260);
    printf("\n*** [PAIRING CLEARED] Group erased from NVS. Network is now OPEN MESH. ***\n\n");
}

void tick(uint32_t now) {
    // Post-completion group count blinks (after the 2.5s solid Green confirmation)
    if (s_celebrate_blink_nodes > 0 && static_cast<int32_t>(now - s_celebrate_solid_until_ms) >= 0) {
        uint8_t n = s_celebrate_blink_nodes;
        s_celebrate_blink_nodes = 0;
        led::blink(led::Color::Green, n, 160, 140);
    }

    // Background roster sync repeats to ensure online teammates receive newly added members
    if (!s_active && s_sync_burst_left > 0 && static_cast<int32_t>(now - s_sync_next_ms) >= 0) {
        s_sync_burst_left--;
        s_sync_next_ms = now + 700;
        send_sync_roster();
    }

    if (!s_active && now - s_floor_check_ms >= kFloorCheckMs) {
        s_floor_check_ms = now;
        track_session_floors();
    }

    if (!s_active) return;

    if (wt::age_ms(now, s_last_beacon_ms) >= kBeaconPeriodMs) {
        s_last_beacon_ms = now;
        wt::PairPayload pp;
        build_pair_payload(pp);
        radio::send(wt::MSG_PAIR_BEACON, reinterpret_cast<const uint8_t*>(&pp), sizeof(pp));
    }

    // Soft sonar tick every 2s while searching so headset wearer knows Pairing is still listening
    if (wt::age_ms(now, s_last_tick_tone_ms) >= kSonarTickMs) {
        s_last_tick_tone_ms = now;
        if (!audio::prompt_busy()) {
            audio::tone(740, 18, 150);
        }
    }

    // Complete cleanly once grace sync window elapses after discovering peers
    if (s_grace_until_ms != 0 && static_cast<int32_t>(now - s_grace_until_ms) >= 0) {
        finish(s_new_added > 0 || s_staging.count > 0);
        return;
    }

    // age_ms: start() runs from a button handler with a clock reading that can be a moment after
    // this loop's `now`; the unsigned difference then wrapped and pairing "timed out" at once.
    if (wt::age_ms(now, s_start_ms) >= kPairWindowMs) {
        if (s_new_added > 0) {
            finish(true);
        } else {
            // Restore existing whitelist if nothing new was paired
            apply_to_radio();
            finish(false);
        }
    }
}

void on_rx_beacon(const uint8_t* plain, size_t len) { handle_pair_payload(plain, len, true); }
void on_rx_ack(const uint8_t* plain, size_t len) { handle_pair_payload(plain, len, false); }

void on_rx_sync(uint32_t auth_sender, const uint8_t* plain, size_t len) {
    if (len < sizeof(wt::PairSyncPayload)) return;
    // Security: ONLY accept roster updates from a teammate we are ALREADY paired with!
    if (!is_paired_peer(auth_sender)) return;

    wt::PairSyncPayload sp;
    memcpy(&sp, plain, sizeof(sp));
    if (sp.sender != auth_sender || sp.member_count < 2 || sp.member_count > 5) return;

    bool added = false;
    for (uint8_t i = 0; i < sp.member_count; i++) {
        char mname[13] = {};
        memcpy(mname, sp.members[i].name, 12);
        if (upsert_peer(s_group, sp.members[i].id, sp.members[i].mac, mname)) {
            added = true;
            printf("\n*** [GROUP SYNC] Teammate %08lx added [%s] (ID %08lx) to our paired group! ***\n",
                   (unsigned long)auth_sender, mname[0] ? mname : "peer",
                   (unsigned long)sp.members[i].id);
        }
    }
    if (added) {
        s_group.expected_group = static_cast<uint8_t>(s_group.count + 1);
        save();
        apply_to_radio();
        announce_group_complete(static_cast<uint8_t>(s_group.count + 1));
    }
}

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
            if (!pp || (wt::age_ms(now, pp->last_ms) > 15000) || pp->hops > 0 || pp->rssi < -78) {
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
        if (pp && (wt::age_ms(now, pp->last_ms) <= max_age_ms)) {
            alive = true;
            break;
        }
    }
    radio::peers_unlock();
    return alive;
}

void print_status() {
    printf("\n=== [PAIRING GROUP STATUS] ===\n");
    if (s_active) {
        printf("  State: PAIRING ACTIVE (%lu s remaining, %u peer(s) staged)\n",
               (unsigned long)((kPairWindowMs - (board_io::now_ms() - s_start_ms)) / 1000),
               s_staging.count);
    }
    printf("  Total Paired Peers: %u (Group Size: %u node%s)\n",
           s_group.count, s_group.count ? (s_group.count + 1) : 0,
           (s_group.count + 1) == 1 ? "" : "s");
    if (s_group.count == 0) {
        printf("  Status: OPEN MESH (Not locked to a paired group)\n");
    } else {
        for (uint8_t i = 0; i < s_group.count; i++) {
            printf("  #%u: [%-12s] ID: %08lx  MAC: %02x:%02x:%02x:%02x:%02x:%02x\n",
                   i + 1, s_group.peers[i].name, (unsigned long)s_group.peers[i].id,
                   s_group.peers[i].mac[0], s_group.peers[i].mac[1], s_group.peers[i].mac[2],
                   s_group.peers[i].mac[3], s_group.peers[i].mac[4], s_group.peers[i].mac[5]);
        }
        printf("  Static Lock: ACTIVE (Locked on Ch %u)\n", radio::channel());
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
        printf("  group: OPEN MESH (Type 'pair' or 3x click BOOT to pair nodes)\n");
    }
}

}  // namespace pairing
