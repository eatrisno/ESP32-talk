#pragma once
// ESP-NOW transport: authenticated broadcast frames plus flood relay. One task owns the
// radio; the Wi-Fi receive callback only copies frames into a queue.
#include <cstddef>
#include <cstdint>

#include "mesh.hpp"
#include "protocol.hpp"

namespace radio {

struct Rx {
    wt::Header hdr;
    uint8_t    hops;          // kDefaultTtl - ttl
    int8_t     rssi;
    uint8_t    mac[6];        // 6-byte source MAC of transmitter (direct peer or relay)
    uint32_t   relay_id;      // 0 if direct, or ID of intermediate relay node
    uint8_t    plain[wt::kMaxPlain];
    size_t     len;
};

// Called from the radio task for every new authenticated frame (never for duplicates).
using RxHandler = void (*)(const Rx& rx);

enum RateMode {
    RATE_LR_250K = 0,
    RATE_LR_500K = 1,
    RATE_1M_L    = 2
};

bool start(uint8_t channel, uint32_t session, RxHandler on_rx);
bool set_channel(uint8_t channel);
uint8_t channel();
uint32_t self_id();

bool set_rate_mode(RateMode mode);
RateMode rate_mode();
const char* rate_mode_str(RateMode mode);

void set_repeater_mode(bool on);
bool is_repeater_mode();

// Encrypts and transmits. Safe from any task. Returns false if the queue is full.
bool send(wt::MsgType type, const uint8_t* plain, size_t len);
// Targeted unicast delivery with hardware retries and ACKs
bool send_to(wt::MsgType type, const uint8_t* dest_mac, const uint8_t* plain, size_t len);

wt::PeerTable& peers();   // read from the radio task or under peers_lock()
void peers_lock();
void peers_unlock();
void seed_paired_peer(uint32_t id, const uint8_t* mac, const char* name);
void set_group_whitelist(const uint32_t* ids, int count);
bool has_weak_or_remote_peer();

struct Stats {
    uint32_t tx, rx, relayed, auth_fail, dup, rx_drop, tx_fail;
};
Stats stats();

}  // namespace radio
