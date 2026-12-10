#!/usr/bin/env python3
"""
Convert WAV files from assets/audio into C++ voice prompt data.
Usage: python3 scripts/generate_prompts.py
"""

import wave
import os
import sys
import numpy as np
import scipy.signal as signal

PROMPT_MAP = [
    # System & Boot
    ('PROMPT_READY',                 'ready.wav'),
    ('PROMPT_CHANGED_TO_CHANNEL',    'changed to channel.wav'),
    ('PROMPT_CONNECTED',             'connected.wav'),
    ('PROMPT_DISCONNECTED',          'disconnected.wav'),

    # Microphone
    ('PROMPT_MIC_ON',                'microphone enabled.wav'),
    ('PROMPT_MIC_OFF',               'microphone disabled.wav'),

    # Menu items (Audio Voice Menu)
    ('PROMPT_MENU',                  'menu.wav'),
    ('PROMPT_MENU_VOICE_NOTE',       'voice note.wav'),
    ('PROMPT_MENU_PAIR',             'pair.wav'),
    ('PROMPT_MENU_CONFIG',           'config.wav'),
    ('PROMPT_CFG_AUDIO',             'audio.wav'),
    ('PROMPT_AUDIO_MODE1',           'mode 1.wav'),
    ('PROMPT_AUDIO_MODE2',           'mode 2.wav'),

    # Feature Toggles
    ('PROMPT_WALK_ON',               'walk mode enabled.wav'),
    ('PROMPT_WALK_OFF',              'walk mode disabled.wav'),
    ('PROMPT_PTT_ON',                'ptt enabled.wav'),

    # Voicemail / Voice note
    ('PROMPT_VM_RECORDING',          'voice note recording.wav'),
    ('PROMPT_VM_SENT',               'message sent.wav'),
    ('PROMPT_VM_OUTBOX',             'saved to outbox.wav'),
    ('PROMPT_VM_INCOMING',           'incoming voice note.wav'),
    ('PROMPT_VM_RECORD',             'record.wav'),
    ('PROMPT_VM_INBOX',              'inbox.wav'),
    ('PROMPT_VM_DELETE_ALL',         'delete all.wav'),
    ('PROMPT_VM_DELETE',             'delete.wav'),
    ('PROMPT_VM_CANCEL',             'cancel.wav'),
    ('PROMPT_VM_INBOX_EMPTY',        'inbox empty.wav'),
    ('PROMPT_VM_DELETED',            'deleted.wav'),

    # Emergency SOS
    ('PROMPT_EMERGENCY_ON',          'emergency activated.wav'),
    ('PROMPT_EMERGENCY_OFF',         'emergency canceled.wav'),
    ('PROMPT_EMERGENCY_RX',          'emergency alert.wav'),

    # Unified Radar Phrases (No disjointed stitching)
    ('PROMPT_RADAR_NONE',            'no devices found.wav'),
    ('PROMPT_RADAR_1_NEAR',          'one device nearby.wav'),
    ('PROMPT_RADAR_1_MID',           'one device in range.wav'),
    ('PROMPT_RADAR_1_FAR',           'one device far.wav'),
    ('PROMPT_RADAR_2_NEAR',          'two devices nearby.wav'),
    ('PROMPT_RADAR_2_MID',           'two devices in range.wav'),
    ('PROMPT_RADAR_2_FAR',           'two devices far.wav'),
    ('PROMPT_RADAR_MANY_NEAR',       'multiple devices nearby.wav'),
    ('PROMPT_RADAR_MANY_MID',        'multiple devices in range.wav'),
    ('PROMPT_RADAR_MANY_FAR',        'multiple devices far.wav'),

    # Numbers 1..13 (for channel selection & numeric feedback)
    ('PROMPT_NUM_1',                 'one.wav'),
    ('PROMPT_NUM_2',                 'two.wav'),
    ('PROMPT_NUM_3',                 'three.wav'),
    ('PROMPT_NUM_4',                 'four.wav'),
    ('PROMPT_NUM_5',                 'five.wav'),
    ('PROMPT_NUM_6',                 'six.wav'),
    ('PROMPT_NUM_7',                 'seven.wav'),
    ('PROMPT_NUM_8',                 'eight.wav'),
    ('PROMPT_NUM_9',                 'nine.wav'),
    ('PROMPT_NUM_10',                'ten.wav'),
    ('PROMPT_NUM_11',                'eleven.wav'),
    ('PROMPT_NUM_12',                'twelve.wav'),
    ('PROMPT_NUM_13',                'thirteen.wav'),

    # Menu (appended: keeps earlier ids stable)
    ('PROMPT_RADAR',                 'radar.wav'),
    ('PROMPT_EXIT',                  'exit.wav'),
    ('PROMPT_REPLAY',                'replay.wav'),
    ('PROMPT_LOCK',                  'lock.wav'),
    ('PROMPT_LOCKED',                'locked.wav'),
    ('PROMPT_UNLOCKED',              'unlocked.wav'),
    ('PROMPT_REPEATER_ON',           'repeater on.wav'),
    ('PROMPT_REPEATER_OFF',          'repeater off.wav'),
    ('PROMPT_BACK',                  'back.wav'),
]

TARGET_SR = 8000
TARGET_PEAK = 24000.0  # Safe headroom below 32767

ADPCM_INDEX_TABLE = (-1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8)
ADPCM_STEP_TABLE = (
    7, 8, 9, 10, 11, 12, 13, 14, 16, 17, 19, 21, 23,
    25, 28, 31, 34, 37, 41, 45, 50, 55, 60, 66, 73, 80,
    88, 97, 107, 118, 130, 143, 157, 173, 190, 209, 230, 253, 279,
    307, 337, 371, 408, 449, 494, 544, 598, 658, 724, 796, 876, 963,
    1060, 1166, 1282, 1411, 1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024, 3327,
    3660, 4026, 4428, 4871, 5358, 5894, 6484, 7132, 7845, 8630, 9493, 10442, 11487,
    12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767
)

def encode_adpcm(samples):
    # Ensure even sample count for byte-packed 4-bit ADPCM
    if len(samples) % 2 != 0:
        samples = np.append(samples, np.int16(0))
    pred = 0
    idx = 0
    out = bytearray(len(samples) // 2)
    for i in range(0, len(samples), 2):
        pair = 0
        for shift, x in ((0, int(samples[i])), (4, int(samples[i + 1]))):
            s = ADPCM_STEP_TABLE[idx]
            diff = x - pred
            code = 0
            if diff < 0:
                code = 8
                diff = -diff
            if diff >= s:
                code |= 4
                diff -= s
            s >>= 1
            if diff >= s:
                code |= 2
                diff -= s
            s >>= 1
            if diff >= s:
                code |= 1
            # Reconstruct exactly as wt::adpcm_decode does
            s = ADPCM_STEP_TABLE[idx]
            d = s >> 3
            if code & 4: d += s
            if code & 2: d += s >> 1
            if code & 1: d += s >> 2
            pred += -d if (code & 8) else d
            if pred > 32767: pred = 32767
            elif pred < -32768: pred = -32768
            idx += ADPCM_INDEX_TABLE[code]
            if idx < 0: idx = 0
            elif idx > 88: idx = 88
            pair |= (code << shift)
        out[i // 2] = pair
    return bytes(out), len(samples)

def process_single_file(path):
    with wave.open(path, 'rb') as w:
        sr_in = w.getframerate()
        ch = w.getnchannels()
        sw = w.getsampwidth()
        frames = w.readframes(w.getnframes())
        raw = np.frombuffer(frames, dtype=np.int16).copy().astype(np.float32)
        if ch > 1:
            raw = raw[::ch]  # take first channel if stereo

        # Remove any DC bias
        raw -= np.mean(raw)

        # Trim leading and trailing silence (tighter 12ms lead-in, 18ms lead-out)
        threshold = max(250.0, float(0.015 * np.max(np.abs(raw))))
        idx = np.where(np.abs(raw) > threshold)[0]
        if len(idx) > 0:
            start = max(0, idx[0] - int(0.012 * sr_in))
            end = min(len(raw), idx[-1] + int(0.018 * sr_in))
            raw = raw[start:end]

        # Resample to 8,000 Hz (matches wt::kVoiceRate)
        if sr_in != TARGET_SR:
            num_out = max(2, int(len(raw) * TARGET_SR / sr_in))
            resampled = signal.resample(raw, num_out)
        else:
            resampled = raw

        # Soft 5ms Hann fade in/out to prevent pops
        fade_len = min(40, len(resampled) // 4)
        if fade_len > 0:
            fade_in = (0.5 * (1 - np.cos(np.linspace(0, np.pi, fade_len)))).astype(np.float32)
            fade_out = (0.5 * (1 + np.cos(np.linspace(0, np.pi, fade_len)))).astype(np.float32)
            resampled[:fade_len] = resampled[:fade_len] * fade_in
            resampled[-fade_len:] = resampled[-fade_len:] * fade_out

        return np.clip(resampled, -32768, 32767).astype(np.int16)

def process_prompt(assets_dir, item):
    if isinstance(item, (list, tuple)):
        pieces = []
        label = " + ".join(item)
        gap = np.zeros(int(0.035 * TARGET_SR), dtype=np.int16)  # 35ms pause between words
        for idx, subfile in enumerate(item):
            fpath = os.path.join(assets_dir, subfile)
            if not os.path.exists(fpath):
                print(f"Warning: Missing {subfile}, skipping")
                return None, None
            samples = process_single_file(fpath)
            if idx > 0:
                pieces.append(gap)
            pieces.append(samples)
        combined = np.concatenate(pieces)
        peak = np.max(np.abs(combined))
        if peak > 0:
            combined = (combined * (TARGET_PEAK / peak)).astype(np.int16)
        return label, combined
    else:
        fpath = os.path.join(assets_dir, item)
        if not os.path.exists(fpath):
            print(f"Warning: Missing {item}, skipping")
            return None, None
        samples = process_single_file(fpath)
        peak = np.max(np.abs(samples))
        if peak > 0:
            samples = (samples * (TARGET_PEAK / peak)).astype(np.int16)
        return item, samples

def main():
    repo_root = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    assets_dir = os.path.join(repo_root, 'assets', 'audio')
    out_hpp = os.path.join(repo_root, 'src', 'voice_prompts.hpp')
    out_cpp = os.path.join(repo_root, 'src', 'voice_prompts.cpp')

    processed = {}
    total_bytes = 0

    print("Processing audio files from:", assets_dir)
    for p_enum, item in PROMPT_MAP:
        label, samples = process_prompt(assets_dir, item)
        if samples is None:
            continue
        adpcm_bytes, sample_count = encode_adpcm(samples)
        processed[p_enum] = (label, adpcm_bytes, sample_count)
        total_bytes += len(adpcm_bytes)
        print(f"  {p_enum:22s} ({label:35s}): {sample_count/TARGET_SR:.2f}s ({len(adpcm_bytes)/1024:.1f} KB ADPCM)")

    print(f"\nTotal Prompts Size (8 kHz ADPCM): {total_bytes / 1024:.1f} KB ({total_bytes} bytes)\n")

    # Generate voice_prompts.hpp
    with open(out_hpp, 'w') as f:
        f.write('#pragma once\n\n')
        f.write('#include <cstddef>\n#include <cstdint>\n#include "adpcm.hpp"\n\n')
        f.write('namespace wt {\n\n')
        f.write('enum PromptId : uint8_t {\n')
        f.write('    PROMPT_NONE = 0,\n')
        for p_enum, _ in PROMPT_MAP:
            f.write(f'    {p_enum},\n')
        f.write('    PROMPT_COUNT\n')
        f.write('};\n\n')
        f.write('struct PromptData {\n')
        f.write('    const uint8_t* adpcm;\n')
        f.write('    size_t sample_count;\n')
        f.write('};\n\n')
        f.write('const PromptData& get_prompt(PromptId id);\n\n')
        f.write('class PromptQueue {\n')
        f.write('public:\n')
        f.write('    PromptQueue() = default;\n')
        f.write('    void push(PromptId id);\n')
        f.write('    void clear();\n')
        f.write('    bool busy() const;\n')
        f.write('    bool render(int16_t* out, size_t n, float vol_scale = 1.0f);\n')
        f.write('private:\n')
        f.write('    static constexpr int kMaxQueue = 8;\n')
        f.write('    PromptId queue_[kMaxQueue] = {};\n')
        f.write('    int head_ = 0, tail_ = 0;\n')
        f.write('    size_t sample_pos_ = 0;\n')
        f.write('    AdpcmState adpcm_st_ = {};\n')
        f.write('    int16_t fade_last_ = 0;\n')
        f.write('    int fade_remain_ = 0;\n')
        f.write('};\n\n')
        f.write('}  // namespace wt\n')

    # Generate voice_prompts.cpp
    with open(out_cpp, 'w') as f:
        f.write('#include "voice_prompts.hpp"\n')
        f.write('#include "dsp.hpp"\n')
        f.write('#include <cstring>\n\n')
        f.write('namespace wt {\n\n')

        # Arrays
        for p_enum, (fname, adpcm_bytes, sample_count) in processed.items():
            f.write(f'// {p_enum}: {fname} ({sample_count} samples @ 8 kHz, {len(adpcm_bytes)} B ADPCM)\n')
            f.write(f'static const uint8_t s_{p_enum}[] = {{\n')
            for i in range(0, len(adpcm_bytes), 16):
                chunk = adpcm_bytes[i:i+16]
                line = ', '.join(f'0x{x:02x}' for x in chunk)
                f.write(f'    {line},\n')
            f.write('};\n\n')

        # Table lookup
        f.write('static const PromptData s_prompt_table[PROMPT_COUNT] = {\n')
        f.write('    { nullptr, 0 }, // PROMPT_NONE\n')
        for p_enum, _ in PROMPT_MAP:
            if p_enum in processed:
                _, _, sample_count = processed[p_enum]
                f.write(f'    {{ s_{p_enum}, {sample_count} }}, // {p_enum}\n')
            else:
                f.write('    { nullptr, 0 },\n')
        f.write('};\n\n')

        f.write('const PromptData& get_prompt(PromptId id) {\n')
        f.write('    if (id < PROMPT_COUNT) return s_prompt_table[id];\n')
        f.write('    return s_prompt_table[0];\n')
        f.write('}\n\n')

        # PromptQueue implementation
        f.write('''void PromptQueue::push(PromptId id) {
    if (id == PROMPT_NONE || id >= PROMPT_COUNT) return;
    int next = (tail_ + 1) % kMaxQueue;
    if (next != head_) {
        queue_[tail_] = id;
        tail_ = next;
    }
}

void PromptQueue::clear() {
    if (head_ != tail_ && sample_pos_ > 0) {
        fade_last_ = adpcm_st_.predictor;
        fade_remain_ = 24; // 3ms ramp to zero at 8 kHz prevents clicks
    }
    head_ = tail_ = 0;
    sample_pos_ = 0;
    adpcm_st_ = AdpcmState{};
}

bool PromptQueue::busy() const {
    return (head_ != tail_) || (fade_remain_ > 0);
}

bool PromptQueue::render(int16_t* out, size_t n, float vol_scale) {
    if (fade_remain_ > 0) {
        size_t m = (n < static_cast<size_t>(fade_remain_)) ? n : static_cast<size_t>(fade_remain_);
        for (size_t i = 0; i < m; i++) {
            float ramp = static_cast<float>(fade_remain_ - 1 - i) / 24.0f;
            int32_t val = out[i] + static_cast<int32_t>(fade_last_ * ramp * vol_scale);
            out[i] = clip16(val);
        }
        fade_remain_ -= m;
    }
    if (head_ == tail_) return fade_remain_ > 0;
    size_t out_idx = 0;
    int16_t pcm_buf[64];
    while (out_idx < n && head_ != tail_) {
        PromptId cur_id = queue_[head_];
        const PromptData& p = s_prompt_table[cur_id];
        if (!p.adpcm || sample_pos_ >= p.sample_count) {
            head_ = (head_ + 1) % kMaxQueue;
            sample_pos_ = 0;
            adpcm_st_ = AdpcmState{};
            continue;
        }
        size_t avail = p.sample_count - sample_pos_;
        size_t want = n - out_idx;
        size_t take = (want < avail) ? want : avail;
        if (take > 64) take = 64;
        take &= ~static_cast<size_t>(1);  // decode whole ADPCM bytes (2 samples each)
        if (take == 0) break;
        adpcm_decode(p.adpcm + sample_pos_ / 2, take / 2, pcm_buf, adpcm_st_);
        for (size_t i = 0; i < take; i++) {
            int32_t val = out[out_idx + i] + static_cast<int32_t>(pcm_buf[i] * vol_scale);
            out[out_idx + i] = clip16(val);
        }
        sample_pos_ += take;
        out_idx += take;
        if (sample_pos_ >= p.sample_count) {
            head_ = (head_ + 1) % kMaxQueue;
            sample_pos_ = 0;
            adpcm_st_ = AdpcmState{};
        }
    }
    return true;
}

}  // namespace wt
''')

    print("Generated src/voice_prompts.hpp and src/voice_prompts.cpp successfully!")

if __name__ == '__main__':
    main()
