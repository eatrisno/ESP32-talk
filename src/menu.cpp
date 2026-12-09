#include "menu.hpp"

#include <cstdio>

#include "audio.hpp"
#include "board_io.hpp"
#include "net_ctrl.hpp"
#include "pairing.hpp"
#include "range_walk.hpp"
#include "voicemail.hpp"

namespace menu {
namespace {

enum MenuItem : uint8_t {
    MENU_VOICE_NOTE = 0,
    MENU_WALK,
    MENU_PAIR,
    MENU_CONFIG,
    MENU_COUNT
};

enum MenuLevel : uint8_t {
    MENU_LEVEL_MAIN = 0,
    MENU_LEVEL_VOICEMAIL,
    MENU_LEVEL_INBOX,
    MENU_LEVEL_INBOX_ACTION,
    MENU_LEVEL_PAIR,
    MENU_LEVEL_CONFIG,
    MENU_LEVEL_CONFIG_AUDIO
};

enum CfgMenuItem : uint8_t { CFG_AUDIO = 0, CFG_COUNT };
enum AudioModeItem : uint8_t { AUDIO_MODE_1 = 0, AUDIO_MODE_COUNT };
enum PairMenuItem : uint8_t { PAIR_MENU_JOIN = 0, PAIR_MENU_CLEAR, PAIR_MENU_COUNT };
enum VmMenuItem : uint8_t { VM_MENU_RECORD = 0, VM_MENU_INBOX, VM_MENU_DELETE_ALL, VM_MENU_COUNT };
enum InboxActionItem : uint8_t { INBOX_ACT_DELETE = 0, INBOX_ACT_CANCEL, INBOX_ACT_COUNT };

bool s_active = false;
MenuLevel s_level = MENU_LEVEL_MAIN;
MenuItem s_item = MENU_VOICE_NOTE;
VmMenuItem s_vm_item = VM_MENU_RECORD;
InboxActionItem s_inbox_act = INBOX_ACT_DELETE;
PairMenuItem s_pair_item = PAIR_MENU_JOIN;
CfgMenuItem s_cfg_item = CFG_AUDIO;
AudioModeItem s_audio_mode = AUDIO_MODE_1;
uint32_t s_last_activity_ms = 0;

template <typename EnumT>
EnumT wrap_step(EnumT val, int count, int delta) {
    int n = (static_cast<int>(val) + delta + count) % count;
    return static_cast<EnumT>(n);
}

void announce_current_item() {
    audio::prompt_clear();
    switch (s_level) {
        case MENU_LEVEL_MAIN:
            switch (s_item) {
                case MENU_VOICE_NOTE: audio::prompt(wt::PROMPT_MENU_VOICE_NOTE); break;
                case MENU_WALK:       audio::prompt(range_walk::walk_mode() ? wt::PROMPT_WALK_ON : wt::PROMPT_WALK_OFF); break;
                case MENU_PAIR:       audio::prompt(wt::PROMPT_MENU_PAIR); break;
                case MENU_CONFIG:     audio::prompt(wt::PROMPT_MENU_CONFIG); break;
                default: break;
            }
            break;
        case MENU_LEVEL_VOICEMAIL:
            switch (s_vm_item) {
                case VM_MENU_RECORD:     audio::prompt(wt::PROMPT_VM_RECORD); break;
                case VM_MENU_INBOX:      audio::prompt(wt::PROMPT_VM_INBOX); break;
                case VM_MENU_DELETE_ALL: audio::prompt(wt::PROMPT_VM_DELETE_ALL); break;
                default: break;
            }
            break;
        case MENU_LEVEL_INBOX_ACTION:
            audio::prompt(s_inbox_act == INBOX_ACT_DELETE ? wt::PROMPT_VM_DELETE : wt::PROMPT_VM_CANCEL);
            break;
        case MENU_LEVEL_PAIR:
            audio::prompt(s_pair_item == PAIR_MENU_JOIN ? wt::PROMPT_MENU_PAIR : wt::PROMPT_VM_DELETE_ALL);
            break;
        case MENU_LEVEL_CONFIG:
            if (s_cfg_item == CFG_AUDIO) audio::prompt(wt::PROMPT_CFG_AUDIO);
            break;
        case MENU_LEVEL_CONFIG_AUDIO:
            audio::prompt(wt::PROMPT_AUDIO_MODE1);
            break;
        default:
            break;
    }
}

void step(int delta) {
    s_last_activity_ms = board_io::now_ms();
    switch (s_level) {
        case MENU_LEVEL_MAIN:
            s_item = wrap_step(s_item, MENU_COUNT, delta);
            printf("[Menu] Main item: %u\n", s_item);
            announce_current_item();
            break;
        case MENU_LEVEL_VOICEMAIL:
            s_vm_item = wrap_step(s_vm_item, VM_MENU_COUNT, delta);
            printf("[Menu -> Voicemail] Item: %u\n", s_vm_item);
            announce_current_item();
            break;
        case MENU_LEVEL_INBOX: {
            uint8_t cnt = voicemail::inbox_count();
            if (cnt > 0) {
                uint8_t idx = static_cast<uint8_t>((voicemail::inbox_idx() + delta + cnt) % cnt);
                voicemail::set_inbox_idx(idx);
                printf("[Menu -> Inbox] Message %u/%u (auto-play)\n", idx + 1, cnt);
                voicemail::play_inbox(idx);
            }
            break;
        }
        case MENU_LEVEL_INBOX_ACTION:
            s_inbox_act = wrap_step(s_inbox_act, INBOX_ACT_COUNT, delta);
            printf("[Menu -> Inbox Action] Item: %s\n", s_inbox_act == INBOX_ACT_DELETE ? "Delete" : "Cancel");
            announce_current_item();
            break;
        case MENU_LEVEL_PAIR:
            s_pair_item = wrap_step(s_pair_item, PAIR_MENU_COUNT, delta);
            printf("[Menu -> Pair] Item: %s\n", s_pair_item == PAIR_MENU_JOIN ? "Pair / Add Node" : "Clear Pair (Open Mesh)");
            announce_current_item();
            break;
        case MENU_LEVEL_CONFIG:
            s_cfg_item = wrap_step(s_cfg_item, CFG_COUNT, delta);
            printf("[Menu -> Config] Item: Audio\n");
            announce_current_item();
            break;
        case MENU_LEVEL_CONFIG_AUDIO:
            s_audio_mode = wrap_step(s_audio_mode, AUDIO_MODE_COUNT, delta);
            printf("[Menu -> Config -> Audio] Mode %u\n", s_audio_mode + 1);
            announce_current_item();
            break;
    }
}

}  // namespace

bool active() { return s_active; }

void enter() {
    s_active = true;
    s_level = MENU_LEVEL_MAIN;
    s_item = MENU_VOICE_NOTE;
    s_last_activity_ms = board_io::now_ms();
    audio::prompt_clear();
    audio::prompt(wt::PROMPT_MENU);
    audio::prompt(wt::PROMPT_MENU_VOICE_NOTE);
    printf("[Menu] Entered Audio Menu. Click: next, Long: select, Hold 2.5s: exit.\n");
}

void exit(bool play_tone) {
    if (!s_active) return;
    voicemail::stop_playback();
    s_active = false;
    s_level = MENU_LEVEL_MAIN;
    if (play_tone) {
        audio::prompt_clear();
        audio::tone(600, 25, 300);
        audio::tone(0, 15);
        audio::tone(450, 35, 300);
    }
    printf("[Menu] Exited.\n");
}

void next() { step(+1); }
void prev() { step(-1); }

void action() {
    s_last_activity_ms = board_io::now_ms();
    switch (s_level) {
        case MENU_LEVEL_MAIN:
            switch (s_item) {
                case MENU_VOICE_NOTE:
                    s_level = MENU_LEVEL_VOICEMAIL;
                    s_vm_item = VM_MENU_RECORD;
                    printf("[Menu -> Voicemail] 1: Record, 2: Inbox (%u), 3: Delete all\n",
                           voicemail::inbox_count());
                    announce_current_item();
                    break;
                case MENU_WALK:
                    range_walk::toggle_walk_mode();
                    audio::prompt_clear();
                    audio::prompt(range_walk::walk_mode() ? wt::PROMPT_WALK_ON : wt::PROMPT_WALK_OFF);
                    printf("[Menu] Walk mode toggled: %s\n", range_walk::walk_mode() ? "ON" : "OFF");
                    break;
                case MENU_PAIR:
                    s_level = MENU_LEVEL_PAIR;
                    s_pair_item = PAIR_MENU_JOIN;
                    printf("[Menu -> Pair] 1: Pair / Add node, 2: Clear pair (Open Mesh)\n");
                    announce_current_item();
                    break;
                case MENU_CONFIG:
                    s_level = MENU_LEVEL_CONFIG;
                    s_cfg_item = CFG_AUDIO;
                    printf("[Menu -> Config] 1: Audio\n");
                    announce_current_item();
                    break;
                default:
                    exit(true);
                    break;
            }
            break;

        case MENU_LEVEL_VOICEMAIL:
            switch (s_vm_item) {
                case VM_MENU_RECORD:
                    exit(false);
                    voicemail::start_recording();
                    break;
                case VM_MENU_INBOX:
                    if (voicemail::inbox_count() == 0) {
                        audio::prompt_clear();
                        audio::prompt(wt::PROMPT_VM_INBOX_EMPTY);
                        printf("[Menu -> Inbox] Inbox is empty.\n");
                    } else {
                        s_level = MENU_LEVEL_INBOX;
                        voicemail::set_inbox_idx(0);
                        printf("[Menu -> Inbox] %u message(s). Auto-playing 1/%u. Click: next, Long: action.\n",
                               voicemail::inbox_count(), voicemail::inbox_count());
                        voicemail::play_inbox(0);
                    }
                    break;
                case VM_MENU_DELETE_ALL:
                    voicemail::clear_all_inbox();
                    audio::prompt_clear();
                    audio::prompt(wt::PROMPT_VM_DELETED);
                    break;
                default:
                    break;
            }
            break;

        case MENU_LEVEL_INBOX:
            voicemail::stop_playback();
            s_level = MENU_LEVEL_INBOX_ACTION;
            s_inbox_act = INBOX_ACT_DELETE;
            printf("[Menu -> Inbox Action] Message %u/%u: 1: Delete, 2: Cancel\n",
                   voicemail::inbox_idx() + 1, voicemail::inbox_count());
            announce_current_item();
            break;

        case MENU_LEVEL_INBOX_ACTION:
            if (s_inbox_act == INBOX_ACT_DELETE) {
                voicemail::delete_inbox(voicemail::inbox_idx());
                audio::prompt_clear();
                audio::prompt(wt::PROMPT_VM_DELETED);
                if (voicemail::inbox_count() > 0) {
                    s_level = MENU_LEVEL_INBOX;
                    voicemail::play_inbox(voicemail::inbox_idx(), false);
                } else {
                    audio::prompt(wt::PROMPT_VM_INBOX_EMPTY);
                    s_level = MENU_LEVEL_VOICEMAIL;
                    s_vm_item = VM_MENU_RECORD;
                }
            } else {
                audio::prompt_clear();
                audio::prompt(wt::PROMPT_VM_CANCEL);
                s_level = MENU_LEVEL_INBOX;
                printf("[Menu -> Inbox] Action canceled. Resuming message %u/%u.\n",
                       voicemail::inbox_idx() + 1, voicemail::inbox_count());
                if (voicemail::inbox_count() > 0) {
                    voicemail::play_inbox(voicemail::inbox_idx(), false);
                }
            }
            break;

        case MENU_LEVEL_PAIR:
            exit(false);
            if (s_pair_item == PAIR_MENU_JOIN) {
                pairing::start(0, false);
            } else {
                pairing::clear();
                audio::prompt_clear();
                audio::prompt(wt::PROMPT_VM_DELETED);
            }
            break;

        case MENU_LEVEL_CONFIG:
            if (s_cfg_item == CFG_AUDIO) {
                s_level = MENU_LEVEL_CONFIG_AUDIO;
                s_audio_mode = AUDIO_MODE_1;
                printf("[Menu -> Config -> Audio] Mode 1 (Opus 12 kbps, ADPCM fallback)\n");
                announce_current_item();
            }
            break;

        case MENU_LEVEL_CONFIG_AUDIO: {
            printf("[Config -> Audio] Opus 12 kbps active (ADPCM fallback)\n");
            audio::prompt_clear();
            audio::prompt(wt::PROMPT_AUDIO_MODE1);
            s_active = false;
            s_level = MENU_LEVEL_MAIN;
            break;
        }
    }
}

void tick(uint32_t now) {
    if (!s_active) return;
    if (audio::prompt_busy() || voicemail::playback_active()) {
        s_last_activity_ms = now;
    } else if (now - s_last_activity_ms >= 60000) {
        exit(true);
    }
}

}  // namespace menu
