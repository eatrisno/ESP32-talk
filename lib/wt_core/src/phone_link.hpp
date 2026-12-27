#pragma once
// Phone link: what a node and the phone app say to each other over Bluetooth LE.
// Hardware-free (host-tested); src/ble_link.cpp carries these bytes over GATT and the iOS app
// (ios/TalkCore) implements the same format. All integers are little-endian.
//
// GATT service 8E400001-F315-4F60-9FB8-838830DAEA50, every characteristic needs an encrypted
// (bonded) link:
//   8E400002  control, phone -> node   write / write without response
//   8E400003  events,  node -> phone   notify
//   8E400004  mic,     phone -> node   write without response
//   8E400005  speaker, node -> phone   notify
//
// Control (first byte = type):
//   0x01 HELLO     version(1)                       node answers with STATE and every PEER
//   0x02 PTT       on(1)
//   0x03 POSITION  lat_e7(4) lon_e7(4) alt_m(2) acc_m(2) heading_cdeg(2)
//   0x04 SOS       on(1)
//   0x05 PING
//   0x06 SET_NAME  name(1..11, no terminator)
//   0x07 TEXT      msg_id(4) text(1..160 bytes UTF-8)   msg_id: any number new for each message
// Events:
//   0x81 STATE     version(1) self_id(4) channel(1) flags(1) voltage_mv(2) sos_peer(4) name(12)
//   0x82 PEER      id(4) flags(1) rssi(1) hops(1) age_s(2) voltage_mv(2) name(12)
//                  [lat_e7(4) lon_e7(4) alt_m(2) acc_m(2) heading_cdeg(2) pos_age_s(2)]
//   0x83 PEER_GONE id(4)
//   0x84 PONG      id(4) rtt_ms(2) rssi(1) hops(1)
//   0x85 TEXT      sender(4) msg_id(4) age_s(2) text(1..160)   age: how long the node held it
// Audio, both directions, one 40 ms frame of 8 kHz IMA-ADPCM per message:
//   seq(1) predictor(2) index(1) data(160)
// The codec state travels with every frame, so a dropped message costs 40 ms and nothing more.
// The node transcodes: phone ADPCM -> PCM -> Opus on air, and the mixed speaker output (all
// talkers, beeps, prompts) -> ADPCM to the phone. Needs an ATT MTU of at least 167.
#include <cstddef>
#include <cstdint>

#include "adpcm.hpp"
#include "mesh.hpp"
#include "protocol.hpp"

namespace wt {
namespace phone {

constexpr uint8_t kVersion = 1;

enum ToNode : uint8_t {
    CMD_HELLO = 0x01,
    CMD_PTT = 0x02,
    CMD_POSITION = 0x03,
    CMD_SOS = 0x04,
    CMD_PING = 0x05,
    CMD_SET_NAME = 0x06,
    CMD_TEXT = 0x07,
};
enum ToPhone : uint8_t {
    EVT_STATE = 0x81,
    EVT_PEER = 0x82,
    EVT_PEER_GONE = 0x83,
    EVT_PONG = 0x84,
    EVT_TEXT = 0x85,
};

// STATE flags
constexpr uint8_t kStateMicOpen = 0x01;    // the node wants mic audio (PTT held, or SOS)
constexpr uint8_t kStateSos = 0x02;        // this node's SOS is active
constexpr uint8_t kStateSending = 0x04;    // voice is going out on air right now
constexpr uint8_t kStateReceiving = 0x08;  // somebody is being played
constexpr uint8_t kStateHeadset = 0x10;    // a USB headset has the audio; phone audio is unused
// PEER flags
constexpr uint8_t kPeerTalking = 0x01;
constexpr uint8_t kPeerSos = 0x02;
constexpr uint8_t kPeerHasPos = 0x04;
constexpr uint8_t kPeerPaired = 0x08;

constexpr size_t kStateLen = 26;
constexpr size_t kPeerLen = 24;
constexpr size_t kPeerPosLen = kPeerLen + 16;
constexpr size_t kTextEvtHdr = 11;
constexpr size_t kMaxEventLen = kTextEvtHdr + kMaxTextBytes;  // 171: the longest event
constexpr size_t kAudioHdrLen = 4;
constexpr size_t kAudioMsgLen = kAudioHdrLen + kAdpcmBytes;  // 164
constexpr size_t kMinAttMtu = kAudioMsgLen + 3;

struct Fix {
    int32_t  lat_e7 = 0;
    int32_t  lon_e7 = 0;
    int16_t  alt_m = 0;
    uint16_t acc_m = 0xFFFF;
    uint16_t heading_cdeg = kHeadingUnknown;
};

struct Command {
    uint8_t type = 0;
    uint8_t version = 0;  // HELLO
    bool    on = false;   // PTT, SOS
    Fix     fix;          // POSITION
    char    name[12] = {};  // SET_NAME, always terminated
    uint32_t msg_id = 0;    // TEXT
    uint8_t  text_len = 0;
    uint8_t  text[kMaxTextBytes] = {};
};
// False for an unknown type, a wrong length, or a position outside the globe.
bool read_command(const uint8_t* in, size_t len, Command& c);

struct NodeState {
    uint32_t self_id = 0;
    uint8_t  channel = 0;
    uint8_t  flags = 0;
    uint16_t voltage_mv = 0;
    uint32_t sos_peer = 0;  // id of a peer whose SOS is being received, 0 = none
    char     name[12] = {};
};
struct PeerInfo {
    uint32_t id = 0;
    uint8_t  flags = 0;
    int8_t   rssi = 0;
    uint8_t  hops = 0;
    uint16_t age_s = 0;       // since anything was heard from this peer
    uint16_t voltage_mv = 0;
    char     name[12] = {};
    Fix      fix;             // when kPeerHasPos
    uint16_t pos_age_s = 0;
};
// Each returns the bytes written, 0 if `max` is too small.
size_t write_state(const NodeState& s, uint8_t* out, size_t max);
size_t write_peer(const PeerInfo& p, uint8_t* out, size_t max);
size_t write_peer_gone(uint32_t id, uint8_t* out, size_t max);
size_t write_pong(uint32_t id, uint16_t rtt_ms, int8_t rssi, uint8_t hops, uint8_t* out, size_t max);

size_t write_text(uint32_t sender, uint32_t msg_id, uint16_t age_s, const uint8_t* text, size_t len,
                  uint8_t* out, size_t max);
// On-air MSG_TEXT payload. Returns bytes written (0: empty, too long, or `max` too small).
size_t write_text_payload(uint32_t sender, uint32_t msg_id, const uint8_t* text, size_t len,
                          uint8_t* out, size_t max);
// text points into `in`.
bool read_text_payload(const uint8_t* in, size_t len, uint32_t& sender, uint32_t& msg_id,
                       const uint8_t*& text, size_t& text_len);

// `state` is the codec state BEFORE the frame's first sample.
size_t write_audio(uint8_t seq, const AdpcmState& state, const uint8_t* data, uint8_t* out, size_t max);
// data points into `in`.
bool read_audio(const uint8_t* in, size_t len, uint8_t& seq, AdpcmState& state, const uint8_t*& data);

// On-air payload for a fix.
PositionPayload to_payload(uint32_t sender, const Fix& f, bool sos, uint32_t fix_age_ms);

// Last known position of every peer.
class PositionTable {
public:
    struct Entry {
        bool     used = false;
        PositionPayload pos = {};
        uint32_t rx_ms = 0;
    };
    // Stores a valid fix (replacing the sender's older one, or the oldest entry when full).
    bool put(const PositionPayload& p, uint32_t now_ms);
    const Entry* find(uint32_t id) const;
    // Age of the fix itself in seconds: age when sent plus time since it arrived (max 65535).
    static uint16_t age_s(const Entry& e, uint32_t now_ms);
    void forget(uint32_t id);

private:
    Entry e_[kMaxPeers];
};

// Text messages received from the air: drops the repeats every sender transmits, and holds the
// newest messages until a phone takes them (it may connect minutes later).
class TextLog {
public:
    static constexpr int kSeen = 16;
    static constexpr int kInbox = 8;
    struct Msg {
        uint32_t sender = 0, id = 0, rx_ms = 0;
        uint8_t  len = 0;
        uint8_t  text[kMaxTextBytes] = {};
    };
    // True if this message is new (then it is queued for the phone); false for a repeat or an
    // invalid one. When the inbox is full the oldest undelivered message is dropped.
    bool add(uint32_t sender, uint32_t id, const uint8_t* text, size_t len, uint32_t now_ms);
    // Oldest message not yet handed to the phone, nullptr if none. pop() once it was sent.
    const Msg* front() const { return count_ ? &inbox_[head_] : nullptr; }
    void pop();
    int waiting() const { return count_; }
    uint32_t dropped() const { return dropped_; }

private:
    struct Seen { uint32_t sender = 0, id = 0; bool used = false; };
    Seen seen_[kSeen];
    int  seen_next_ = 0;
    Msg  inbox_[kInbox];
    int  head_ = 0, count_ = 0;
    uint32_t dropped_ = 0;
};

// Mic audio from the phone arrives in bursts (one 40 ms frame per message, grouped by the BLE
// connection interval). MicBuffer turns that into the steady stream the voice path expects from
// a microphone: the reader takes 10 ms every 10 ms and gets silence when there is nothing.
// Playback of a burst starts once kStartSamples are buffered, so ordinary jitter does not cause
// gaps; a backlog above kMaxSamples drops the oldest audio so latency cannot build up.
// Not thread-safe: the caller locks.
class MicBuffer {
public:
    static constexpr size_t kChunk = 80;           // 10 ms at 8 kHz
    static constexpr size_t kStartSamples = 480;   // 60 ms
    static constexpr size_t kMaxSamples = 1920;    // 240 ms
    void reset() { head_ = count_ = 0; playing_ = false; }
    void push(const int16_t* pcm, size_t n);
    // Always fills kChunk samples. Returns true if they are phone audio, false if silence.
    bool pull(int16_t out[kChunk]);
    size_t buffered() const { return count_; }
    uint32_t dropped() const { return dropped_; }
    uint32_t underruns() const { return underruns_; }

private:
    static constexpr size_t kCap = 2048;
    int16_t  buf_[kCap] = {};
    size_t   head_ = 0, count_ = 0;
    bool     playing_ = false;
    uint32_t dropped_ = 0, underruns_ = 0;
};

}  // namespace phone
}  // namespace wt
