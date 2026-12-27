#pragma once
// Phone link: what a node and the phone app say to each other over Bluetooth LE.
// Hardware-free (host-tested); src/ble_link.cpp carries these bytes over GATT and the iOS app
// (ios/TalkCore) implements the same format. All integers are little-endian.
//
// Up to kMaxPhones phones share one node. Each phone is one member of the group: it picks a
// random member id once and tells the node its id and name in HELLO. Positions, SOS and text
// messages belong to the member, not to the node.
//
// GATT service 8E400001-F315-4F60-9FB8-838830DAEA50, every characteristic needs an encrypted
// (bonded) link:
//   8E400002  control, phone -> node   write / write without response
//   8E400003  events,  node -> phone   notify
//   8E400004  mic,     phone -> node   write without response
//   8E400005  speaker, node -> phone   notify
//
// Control (first byte = type):
//   0x01 HELLO     version(1) member(4) name(1..11)   who this phone is; again to rename
//   0x02 PTT       on(1)                              refused while another phone holds the mic
//   0x03 POSITION  lat_e7(4) lon_e7(4) alt_m(2) acc_m(2) heading_cdeg(2)
//   0x04 SOS       on(1)                              this member's SOS
//   0x05 PING
//   0x06 SET_NAME  name(1..11, no terminator)         the NODE's name
//   0x07 TEXT      msg_id(4) text(1..160 bytes UTF-8)   msg_id: any number new for each message
// Events:
//   0x81 STATE     version(1) self_id(4) channel(1) flags(1) voltage_mv(2) sos_peer(4) name(12)
//   0x82 PEER      id(4) flags(1) rssi(1) hops(1) age_s(2) voltage_mv(2) name(12) relay(4)   a node
//                  relay: the node this one is heard through, 0 = heard directly
//   0x83 PEER_GONE id(4)
//   0x84 PONG      id(4) rtt_ms(2) rssi(1) hops(1)
//   0x85 TEXT      node(4) member(4) msg_id(4) age_s(2) text(1..160)   age: held by the node
//   0x86 MEMBER    node(4) member(4) flags(1) age_s(2) name(12)                          a person
//                  [lat_e7(4) lon_e7(4) alt_m(2) acc_m(2) heading_cdeg(2) pos_age_s(2)]
//   0x87 MEMBER_GONE member(4)
// A TEXT whose text is exactly 5 bytes starting with 0x01 or 0x02 is a ping, not words:
//   0x01 target_member(4)   "are you there?" to one person
//   0x02 target_member(4)   that person's phone answering by itself
// It travels like any text (so old nodes relay it), goes on air twice instead of three times,
// and is handed only to the phone of the member it names.
//
// Keeping the air free for voice. Everything here is small next to voice (one member
// announcement is ~5 ms on air; one talker uses ~240 ms of every second), but each packet a
// node sends is a moment it cannot hear, so the node:
//   - sends announcements, texts and pings at the lowest radio priority (after all voice);
//   - holds them back while voice is on the channel (up to 20 s; never during an SOS);
//   - announces a member every 5 s only while they move, every 15 s when they stand still;
//   - sends one announcement when a member starts talking and none when they stop (the node's
//     own "stopped talking" packet already says so).
// Audio, both directions, one 40 ms frame of 8 kHz IMA-ADPCM per message:
//   seq(1) predictor(2) index(1) data(160)
// The codec state travels with every frame, so a dropped message costs 40 ms and nothing more.
// The node transcodes: phone ADPCM -> PCM -> Opus on air, and the mixed speaker output (all
// talkers, beeps, prompts, and the other phones on the same node) -> ADPCM to each phone.
// Needs an ATT MTU of at least 178 (the longest event; audio needs 167).
#include <cstddef>
#include <cstdint>

#include "adpcm.hpp"
#include "mesh.hpp"
#include "protocol.hpp"

namespace wt {
namespace phone {

constexpr uint8_t kVersion = 2;
constexpr int kMaxPhones = 3;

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
    EVT_MEMBER = 0x86,
    EVT_MEMBER_GONE = 0x87,
};

// STATE flags (each phone gets its own)
constexpr uint8_t kStateMicOpen = 0x01;    // the node wants mic audio from THIS phone
constexpr uint8_t kStateSos = 0x02;        // this member's SOS is on
constexpr uint8_t kStateSending = 0x04;    // voice is going out on air right now
constexpr uint8_t kStateReceiving = 0x08;  // somebody is being played
constexpr uint8_t kStateHeadset = 0x10;    // a USB headset has the audio; phone audio is unused
constexpr uint8_t kStateBusy = 0x20;       // another phone on this node holds the microphone
constexpr uint8_t kStateNodeSos = 0x40;    // the node's SOS is on (this member's or another's)
// PEER flags
constexpr uint8_t kPeerTalking = 0x01;
constexpr uint8_t kPeerSos = 0x02;         // the node's SOS alert is being received
constexpr uint8_t kPeerPaired = 0x08;
// MEMBER flags
constexpr uint8_t kMemberEvtTalking = 0x01;
constexpr uint8_t kMemberEvtSos = 0x02;
constexpr uint8_t kMemberEvtFix = 0x04;
constexpr uint8_t kMemberEvtLocal = 0x08;  // on the same node as the phone this is sent to

constexpr size_t kStateLen = 26;
constexpr size_t kPeerLen = 28;
constexpr size_t kMemberLen = 24;
constexpr size_t kMemberFixLen = kMemberLen + 16;
constexpr size_t kTextEvtHdr = 15;
constexpr size_t kMaxEventLen = kTextEvtHdr + kMaxTextBytes;  // 175: the longest event
constexpr size_t kAudioHdrLen = 4;
constexpr size_t kAudioMsgLen = kAudioHdrLen + kAdpcmBytes;  // 164
constexpr size_t kMinAttMtu = kMaxEventLen + 3;

struct Fix {
    int32_t  lat_e7 = 0;
    int32_t  lon_e7 = 0;
    int16_t  alt_m = 0;
    uint16_t acc_m = 0xFFFF;
    uint16_t heading_cdeg = kHeadingUnknown;
};

struct Command {
    uint8_t  type = 0;
    uint8_t  version = 0;   // HELLO
    uint32_t member = 0;    // HELLO
    bool     on = false;    // PTT, SOS
    Fix      fix;           // POSITION
    char     name[12] = {}; // HELLO (the member's), SET_NAME (the node's); always terminated
    uint32_t msg_id = 0;    // TEXT
    uint8_t  text_len = 0;
    uint8_t  text[kMaxTextBytes] = {};
};
// False for an unknown type, a wrong length, a position outside the globe, a member id of 0,
// or a name that is not 1..11 printable ASCII characters.
bool read_command(const uint8_t* in, size_t len, Command& c);

struct NodeState {
    uint32_t self_id = 0;
    uint8_t  channel = 0;
    uint8_t  flags = 0;
    uint16_t voltage_mv = 0;
    uint32_t sos_peer = 0;  // id of a node whose SOS alert is being received, 0 = none
    char     name[12] = {};
};
struct PeerInfo {
    uint32_t id = 0;
    uint8_t  flags = 0;
    int8_t   rssi = 0;
    uint8_t  hops = 0;
    uint16_t age_s = 0;       // since anything was heard from this node
    uint16_t voltage_mv = 0;
    char     name[12] = {};
    uint32_t relay = 0;       // id of the node it is heard through (hops > 0), 0 = directly
};
struct MemberInfo {
    uint32_t node = 0;
    uint32_t member = 0;
    uint8_t  flags = 0;       // kMemberEvt*
    uint16_t age_s = 0;       // since this member was last announced
    char     name[12] = {};
    Fix      fix;             // when kMemberEvtFix
    uint16_t pos_age_s = 0;
};
// Each returns the bytes written, 0 if `max` is too small.
size_t write_state(const NodeState& s, uint8_t* out, size_t max);
size_t write_peer(const PeerInfo& p, uint8_t* out, size_t max);
size_t write_peer_gone(uint32_t id, uint8_t* out, size_t max);
size_t write_pong(uint32_t id, uint16_t rtt_ms, int8_t rssi, uint8_t hops, uint8_t* out, size_t max);
size_t write_member(const MemberInfo& m, uint8_t* out, size_t max);
size_t write_member_gone(uint32_t member, uint8_t* out, size_t max);
size_t write_text(uint32_t node, uint32_t member, uint32_t msg_id, uint16_t age_s, const uint8_t* text,
                  size_t len, uint8_t* out, size_t max);
// On-air MSG_TEXT payload. Returns bytes written (0: empty, too long, or `max` too small).
size_t write_text_payload(uint32_t sender, uint32_t member, uint32_t msg_id, const uint8_t* text,
                          size_t len, uint8_t* out, size_t max);
// text points into `in`.
bool read_text_payload(const uint8_t* in, size_t len, uint32_t& sender, uint32_t& member,
                       uint32_t& msg_id, const uint8_t*& text, size_t& text_len);

// `state` is the codec state BEFORE the frame's first sample.
size_t write_audio(uint8_t seq, const AdpcmState& state, const uint8_t* data, uint8_t* out, size_t max);
// data points into `in`.
bool read_audio(const uint8_t* in, size_t len, uint8_t& seq, AdpcmState& state, const uint8_t*& data);

// On-air MSG_MEMBER payload. `fix` may be null (no GPS yet). `flags`: kMemberSos, kMemberTalking.
MemberPayload to_payload(uint32_t sender, uint32_t member, const char* name, const Fix* fix,
                         uint8_t flags, uint32_t fix_age_ms);

// Everyone announced by other nodes: who they are and where they were last.
class MemberTable {
public:
    static constexpr int kCap = 16;
    struct Entry {
        bool     used = false;
        MemberPayload m = {};
        uint32_t rx_ms = 0;
    };
    // Stores a valid announcement (replacing that member's older one, or the entry heard
    // longest ago when full). Invalid: member or sender 0, or a fix outside the globe.
    bool put(const MemberPayload& p, uint32_t now_ms);
    const Entry* find(uint32_t member) const;
    const Entry* begin() const { return e_; }
    const Entry* end() const { return e_ + kCap; }
    // Age of the GPS fix in seconds: age when sent plus time since it arrived (max 65535).
    static uint16_t fix_age_s(const Entry& e, uint32_t now_ms);
    // Drops members not announced for max_age_ms; their ids go to gone[0..n). Returns n.
    int prune(uint32_t now_ms, uint32_t max_age_ms, uint32_t* gone, int max);
    void forget(uint32_t member);

private:
    Entry e_[kCap];
};

constexpr uint8_t kPingAsk = 0x01;
constexpr uint8_t kPingAnswer = 0x02;
constexpr size_t  kPingLen = 5;
// True for a ping; `target` is the member it is for.
bool is_ping(const uint8_t* text, size_t len, uint32_t& target);

// When to announce a member on air: at once when `urgent` (started talking, SOS changed, just
// arrived); otherwise every fast_ms while they move and every slow_ms while they stand still;
// and not while voice is on the channel, unless the announcement is already hold_max_ms overdue
// or the member's SOS is on (then every sos_ms, voice or not).
struct BeaconPolicy {
    uint32_t fast_ms = 5000, slow_ms = 15000, sos_ms = 2000, hold_max_ms = 20000;
    int32_t  move_e7 = 900;  // ~10 m of latitude; used for both axes (coarser east-west, fine)
    bool due(uint32_t since_last_ms, bool urgent, bool sos, bool moved, bool voice_on_air) const;
    bool moved(const Fix& last_sent, const Fix& now, bool had_fix, bool has_fix) const;
};

// The newest text messages, from the air and from this node's own phones. Drops the repeats
// every sender transmits. Each phone keeps a cursor (the serial of the last message it got), so
// a phone that connects later still gets what it missed, and several phones each get every
// message once.
class TextLog {
public:
    static constexpr int kSeen = 16;
    static constexpr int kKeep = 8;
    struct Msg {
        uint32_t serial = 0;   // 1, 2, 3, ... in order of arrival; 0 = empty slot
        uint32_t sender = 0, member = 0, id = 0, rx_ms = 0;
        uint8_t  len = 0;
        uint8_t  text[kMaxTextBytes] = {};
    };
    // True if this message is new (then it is kept); false for a repeat or an invalid one.
    bool add(uint32_t sender, uint32_t member, uint32_t id, const uint8_t* text, size_t len, uint32_t now_ms);
    // Oldest kept message with a serial above `serial`, nullptr if none.
    const Msg* next_after(uint32_t serial) const;
    uint32_t newest() const { return next_ - 1; }

private:
    struct Seen { uint32_t member = 0, id = 0; bool used = false; };
    Seen seen_[kSeen];
    int  seen_next_ = 0;
    Msg  keep_[kKeep];
    uint32_t next_ = 1;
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
    static constexpr size_t kStartSamples = 960;   // 120 ms: Bluetooth delivers in bursts while the node itself is on air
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
