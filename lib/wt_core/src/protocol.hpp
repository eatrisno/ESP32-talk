#pragma once
// Over-the-air packet format. Every frame is authenticated with AES-128-CCM. The header
// (with ttl zeroed, so relays may decrement it) is the associated data, the nonce is
// sender|session|seq. session is a boot counter in NVS that starts at a random value
// after a flash erase, so a nonce is not reused (see next_session() in main.cpp).
//
//   off  size  field
//   0    1     magic 'W'
//   1    1     version (kProtoVersion)
//   2    1     type (MsgType)
//   3    1     ttl (hops left)
//   4    4     sender id (low 4 bytes of the sender MAC)
//   8    4     session (sender boot counter, random start)
//   12   4     seq (per session, strictly increasing)
//   16   n     ciphertext
//   16+n 4     CCM tag
//
// Voice payload, MSG_VOICE (plaintext):
//   voice_id(1) frame_no(2) info(1) frame(L) [copy 1 (L)] [copy 2 (L)]
//   info bits 0-2: codec (VoiceCodec); bits 3-4: n, number of copies (0..2); bits 5-7: D (1..7).
//   Copy i (1-based) is frame (frame_no - i*D) re-sent unchanged, so one packet per 40 ms frame
//   carries every frame three times, D and 2D frames apart. All frames have the same length L
//   (codecs are CBR).
//   Coded frame bytes: Opus: the Opus packet. ADPCM: pred(2, LE) index(1) samples(160).
// Legacy audio payload, MSG_AUDIO (local voicemail playback):
//   voice_id(1) frame_no(2) adpcm_pred(2) adpcm_index(1) data(N)
#include <cstddef>
#include <cstdint>

namespace wt {

constexpr uint8_t kMagic = 'W';
constexpr uint8_t kProtoVersion = 3;  // MSG_VOICE is a new type: older nodes ignore it, no bump
constexpr size_t  kHeaderLen = 16;
constexpr size_t  kTagLen = 4;      // 2^32 forgery resistance adequate for real-time voice
constexpr size_t  kNonceLen = 12;
constexpr size_t  kMaxFrameV1 = 250;   // ESP-NOW v1.0 payload limit (all live voice, control & relays)
constexpr size_t  kMaxFrameV2 = 1470;  // ESP-NOW v2.0 payload limit (ESP_NOW_MAX_DATA_LEN_V2, bulk voicemail)
constexpr size_t  kMaxFrame   = kMaxFrameV2;
constexpr size_t  kMaxPlainV1 = kMaxFrameV1 - kHeaderLen - kTagLen;  // 230
constexpr size_t  kMaxPlainV2 = kMaxFrameV2 - kHeaderLen - kTagLen;  // 1450
constexpr size_t  kMaxPlain   = kMaxPlainV2;

constexpr uint32_t kFrameMs = 40;                              // voice frame length
constexpr size_t   kFrameSamples = 8000 * kFrameMs / 1000;     // 320 @ 8 kHz
constexpr size_t   kAdpcmBytes = kFrameSamples / 2;            // 160
constexpr size_t   kAudioHdr = 6;
// Voice redundancy: every frame rides again inside the packets kCopyDelayFrames and
// 2 x kCopyDelayFrames later (80 and 160 ms). test/test_quality: at the edge ~4% of frames are
// never recovered, vs ~8% with one copy at 120 ms and ~17% with XOR parity.
constexpr int      kCopyDelayFrames = 2;
constexpr int      kCopies = 2;
constexpr int      kMaxCopyAge = kCopyDelayFrames * kCopies;  // 4 frames = 160 ms
static_assert(kAudioHdr + kAdpcmBytes <= kMaxPlainV1, "real-time audio frame must fit in v1 frame");

enum VoiceCodec : uint8_t {
    CODEC_ADPCM = 0,  // IMA ADPCM 32 kbit/s: fallback if Opus cannot start, and voicemail
    CODEC_OPUS  = 1,  // Opus narrowband, CBR, 40 ms
};
constexpr int    kOpusBitrate = 12000;                      // bit/s, CBR
constexpr size_t kOpusBytes = kOpusBitrate / 8 * kFrameMs / 1000;  // 60 B per 40 ms frame
constexpr size_t kAdpcmCodedBytes = 3 + kAdpcmBytes;        // state + samples
constexpr size_t kMaxCodedBytes = kAdpcmCodedBytes;
constexpr size_t kVoiceHdr = 4;
static_assert(kVoiceHdr + (1 + kCopies) * kOpusBytes <= kMaxPlainV1, "Opus frame + copies fit one v1 packet");
static_assert(kVoiceHdr + kMaxCodedBytes <= kMaxPlainV1, "any single coded frame fits one v1 packet");

enum MsgType : uint8_t {
    MSG_BEACON = 1,   // presence + name, every few seconds
    MSG_JOIN   = 2,   // started talking
    MSG_LEAVE  = 3,   // stopped talking
    MSG_AUDIO      = 4,
    MSG_PING       = 5,
    MSG_PONG       = 6,
    MSG_RANGE_REQ  = 7,
    MSG_RANGE_RESP = 8,
    MSG_DISTRESS   = 9,
    MSG_VOICEMAIL  = 10,
    MSG_CHANNEL_SWITCH = 11,
    MSG_PAIR_BEACON    = 14,
    MSG_PAIR_ACK       = 15,
    // 16 was MSG_AUDIO_FEC (XOR parity, protocol v3); retired.
    MSG_CONFIG     = 18,  // group-wide PHY rate settings set from any node
    MSG_PAIR_SYNC  = 19,  // authenticated group-roster sync from an already-paired teammate
    MSG_VOICE      = 20,  // live voice: one coded frame + copy of an earlier one (see top)
    MSG_MEMBER     = 21,  // a person (phone) on a node: name, GPS fix, SOS, talking (MemberPayload)
    MSG_TEXT       = 22,  // text typed on a phone: sender(4) member(4) msg_id(4) text(1..160, UTF-8)
};

#pragma pack(push, 1)
// Shared group settings. `stamp` is a version counter: highest stamp wins across the group.
struct ConfigPayload {
    uint32_t sender;
    uint32_t stamp;
    uint8_t  rate;       // radio::RateMode value
    uint8_t  adaptive;   // 1 = adaptive PHY rate
};

struct PairRosterEntry {
    uint32_t id;
    uint8_t  mac[6];
    char     name[12];
};

constexpr size_t kLegacyPairPayloadLen = 4 + 6 + 16 + 1;  // 27 B (v1 PairPayload without roster)
struct PairPayload {
    uint32_t sender;
    uint8_t  mac[6];
    char     name[16];
    uint8_t  expected_group;
    uint8_t  roster_count;       // 0..4 peers already known/staged by sender
    PairRosterEntry roster[4];   // gossiped so multi-node & additive pairing always converge
};

struct PairSyncPayload {
    uint32_t sender;             // must already be in receiver's paired group
    uint32_t stamp;              // monotonic roster revision
    uint8_t  member_count;       // 2..5 total group members (sender + all paired peers)
    PairRosterEntry members[5];
};

struct ChannelSwitchPayload {
    uint32_t sender;
    uint8_t  target_channel;
    uint8_t  backup_channel; // 0 if none, or 1..13
    uint32_t seq;
};

struct DistressPayload {
    uint32_t sender;
    uint8_t  active; // 1 = SOS active, 0 = all-clear / cancelled
    char     name[12];
};

// Text messages are broadcast without ACK, so the sender repeats each one (same msg_id) and
// receivers drop the repeats (phone::TextLog).
constexpr size_t kMaxTextBytes = 160;
constexpr size_t kTextHdr = 12;  // sender(4) member(4) msg_id(4)
static_assert(kTextHdr + kMaxTextBytes <= kMaxPlainV1, "a text message fits one v1 packet");

// A member is one person: a phone linked to a node. Several phones can share a node, so the
// person is named by `member` (a number the phone picked once), not by the node. The node
// broadcasts this for each of its members every few seconds (2 s during that member's SOS),
// and at once when the member starts or stops talking. Nodes on older firmware ignore the type.
constexpr uint16_t kHeadingUnknown = 0xFFFF;
constexpr uint8_t  kMemberSos = 0x01;       // this member's SOS is on
constexpr uint8_t  kMemberFix = 0x02;       // lat/lon/alt/acc/heading/age_s hold a GPS fix
constexpr uint8_t  kMemberTalking = 0x04;   // this member holds the node's microphone
struct MemberPayload {
    uint32_t sender;        // the node
    uint32_t member;
    int32_t  lat_e7;        // degrees * 1e7, WGS84
    int32_t  lon_e7;
    int16_t  alt_m;         // metres above sea level
    uint16_t acc_m;         // horizontal accuracy (radius), metres; 0xFFFF = unknown
    uint16_t heading_cdeg;  // direction the phone points, 0.01 deg from true north; kHeadingUnknown
    uint8_t  flags;         // kMember*
    uint8_t  age_s;         // age of the fix when sent (255 = that or older)
    char     name[12];
};
inline bool position_valid(int32_t lat_e7, int32_t lon_e7) {
    return lat_e7 >= -900000000 && lat_e7 <= 900000000 &&
           lon_e7 >= -1800000000 && lon_e7 <= 1800000000 &&
           !(lat_e7 == 0 && lon_e7 == 0);
}

struct VoicemailPayload {
    uint32_t vm_id;        // unique token for this voice message
    uint16_t frame_index;  // 0 .. total_frames - 1
    uint16_t total_frames; // total count of frames in this message
    char     name[12];     // sender node name
    int16_t  adpcm_pred;   // IMA ADPCM state
    int8_t   adpcm_index;
    uint8_t  data_len;     // bytes of ADPCM data (usually 160)
    uint8_t  data[kAdpcmBytes]; // 160 bytes
};

// Lightweight continuation for voicemail frames 1+ (omits name to save 12 bytes per frame)
struct VoicemailContPayload {
    uint32_t vm_id;
    uint16_t frame_index;
    uint16_t total_frames;
    int16_t  adpcm_pred;
    int8_t   adpcm_index;
    uint8_t  data_len;
    uint8_t  data[kAdpcmBytes];
};

// Multi-frame ESP-NOW v2.0 voicemail batch (up to 8 x 40ms ADPCM frames in one <=1,470 B packet).
constexpr uint8_t kVmBatchMagic = 0xB2;
constexpr size_t  kMaxVmBatchFrames = 8;
struct VoicemailBatchItem {
    int16_t adpcm_pred;
    int8_t  adpcm_index;
    uint8_t data_len;
    uint8_t data[kAdpcmBytes];
};
struct VoicemailBatchHeader {
    uint8_t  magic;        // kVmBatchMagic (distinguishes v2 batch from legacy 184 B VoicemailPayload)
    uint8_t  batch_count;  // 1 .. kMaxVmBatchFrames
    uint32_t vm_id;
    uint16_t start_frame;
    uint16_t total_frames;
    char     name[12];
};

struct PiggybackBeacon {
    uint8_t  flags;          // Bit 0: talking/PTT, Bit 1: SOS, Bit 2: Voicemail inbox
    uint8_t  primary_ch;     // Consensus primary channel
    uint8_t  backup_ch;      // Consensus backup channel
    uint16_t ack_seq;        // Application ACK: sequence number of last frame from peer
    int8_t   uplink_rssi;    // Piggybacked Uplink RSSI of peer
    uint32_t relay_id;       // Piggybacked Relay ID (0 if direct, or ID of relay hop)
    char     name[12];       // Node name
    uint16_t voltage_mv;     // Supply/battery voltage in mV (0 = not wired / N/A)
};
#pragma pack(pop)

// Single-frame payloads must always fit within ESP-NOW v1.0 (kMaxPlainV1 = 230 B).
static_assert(sizeof(VoicemailPayload) + 10 <= kMaxPlainV1, "VoicemailPayload within 10 B of v1 frame limit");
static_assert(sizeof(VoicemailContPayload) + 10 <= kMaxPlainV1, "VoicemailContPayload within 10 B of v1 frame limit");
static_assert(sizeof(PiggybackBeacon) <= kMaxPlainV1, "PiggybackBeacon exceeds v1 plain size");
static_assert(sizeof(MemberPayload) == 36, "MemberPayload is 36 bytes on the wire");
static_assert(sizeof(PairPayload) <= kMaxPlainV1, "PairPayload exceeds v1 plain size");
static_assert(sizeof(PairSyncPayload) <= kMaxPlainV1, "PairSyncPayload exceeds v1 plain size");
static_assert(sizeof(VoicemailBatchHeader) != sizeof(VoicemailPayload), "batch header size distinct");
static_assert(sizeof(VoicemailBatchHeader) + kMaxVmBatchFrames * sizeof(VoicemailBatchItem) <= kMaxPlainV2,
              "Voicemail v2 batch must fit in ESP-NOW v2.0 plaintext");

struct Header {
    uint8_t  type = 0;
    uint8_t  ttl = 0;
    uint32_t sender = 0;
    uint32_t session = 0;
    uint32_t seq = 0;
};

void   write_header(const Header& h, uint8_t* out);
// Returns false on bad magic/version/length (bounded by max_frame, default kMaxFrameV2).
bool   read_header(const uint8_t* in, size_t len, Header& h, size_t max_frame = kMaxFrameV2);
// CCM nonce and associated data for a header.
void   make_nonce(const Header& h, uint8_t nonce[kNonceLen]);
void   make_aad(const uint8_t* header, uint8_t aad[kHeaderLen]);

size_t write_voicemail_batch(const VoicemailBatchHeader& hdr, const VoicemailBatchItem* items,
                             uint8_t count, uint8_t* out, size_t max);
bool   read_voicemail_batch(const uint8_t* in, size_t len, VoicemailBatchHeader& hdr,
                            const VoicemailBatchItem*& items);

struct AudioPayload {
    uint8_t  voice_id = 0;
    uint16_t frame_no = 0;
    int16_t  adpcm_pred = 0;
    uint8_t  adpcm_index = 0;
    const uint8_t* data = nullptr;
    size_t   data_len = 0;
};

size_t write_audio(const AudioPayload& a, uint8_t* out, size_t max);
bool   read_audio(const uint8_t* in, size_t len, AudioPayload& a);

// One coded voice frame (bytes not owned).
struct VoiceFrame {
    uint8_t  voice_id = 0;
    uint16_t frame_no = 0;
    uint8_t  codec = CODEC_OPUS;
    uint8_t  len = 0;
    const uint8_t* data = nullptr;
};
struct VoicePacket {
    VoiceFrame frame;
    int        copies = 0;
    VoiceFrame copy[2];  // copy[i].frame_no = frame.frame_no - (i + 1) * D, same voice_id/codec/len
};
// copy[0..n) are the frames D and 2D older (n = 0..2). Returns bytes written, 0 if it does not fit
// or a copy does not match (same voice_id, codec and length; ages D and 2D with D in 1..7).
size_t write_voice(const VoiceFrame& f, const VoiceFrame* copy, int n, uint8_t* out, size_t max);
// Validates codec, lengths and (for ADPCM) the step index.
bool   read_voice(const uint8_t* in, size_t len, VoicePacket& p);
// A legacy MSG_AUDIO ADPCM payload as a coded frame (writes kAdpcmCodedBytes to out).
VoiceFrame adpcm_frame(const AudioPayload& a, uint8_t out[kAdpcmCodedBytes]);

// Replay filter per sender: rejects older sessions and seq numbers already seen in the
// last 64 of the current session. Frames older than the first one heard of a session are
// rejected too (they cannot be told from a replay). Call only after the packet authenticated.
class ReplayWindow {
public:
    bool accept(uint32_t session, uint32_t seq);
    // Same test without recording (to decide whether a packet is worth decrypting).
    bool fresh(uint32_t session, uint32_t seq) const;
    void reset() { session_ = 0; top_ = 0; bits_ = 0; init_ = false; }
    // Sessions below `session` are never accepted again (the highest session a paired peer was
    // heard on, restored from NVS at boot: a recording from before a reboot stays rejected).
    void set_floor(uint32_t session) { floor_ = session; }
    uint32_t floor() const { return floor_; }
    // Session of the newest accepted frame, 0 before the first one.
    uint32_t session() const { return init_ ? session_ : 0; }

private:
    uint32_t floor_ = 0;
    uint32_t session_ = 0;
    uint32_t top_ = 0;
    uint64_t bits_ = 0;
    bool init_ = false;
};

}  // namespace wt
