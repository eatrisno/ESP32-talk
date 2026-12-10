#include "menu.hpp"

#include <cstdio>

#include "audio.hpp"
#include "board_io.hpp"
#include "flight_rec.hpp"
#include "input.hpp"
#include "menu_nav.hpp"
#include "mesh.hpp"
#include "net_ctrl.hpp"
#include "pairing.hpp"
#include "range_walk.hpp"
#include "voicemail.hpp"

namespace menu {
namespace {

using Nav = wt::MenuNav;
using Level = Nav::Level;
using Action = Nav::Action;

Nav s_nav;
uint32_t s_last_activity_ms = 0;
constexpr uint32_t kIdleExitMs = 60000;
constexpr int kVolStep = 10;

const wt::PromptId kNumbers[] = {wt::PROMPT_NUM_1, wt::PROMPT_NUM_2, wt::PROMPT_NUM_3, wt::PROMPT_NUM_4,
                                 wt::PROMPT_NUM_5, wt::PROMPT_NUM_6, wt::PROMPT_NUM_7, wt::PROMPT_NUM_8,
                                 wt::PROMPT_NUM_9, wt::PROMPT_NUM_10};

const char* level_name(Level l) {
    switch (l) {
        case Level::Main: return "Menu";
        case Level::Voicemail: return "Menu > Voice note";
        case Level::Inbox: return "Menu > Voice note > Inbox";
        case Level::InboxAction: return "Menu > Voice note > Inbox > Message";
        case Level::Pair: return "Menu > Pair";
        case Level::Config: return "Menu > Config";
        case Level::PromptVolume: return "Menu > Config > Prompt volume";
        case Level::Confirm: return "Confirm";
        default: return "";
    }
}

// Prompt volume 10..100 % in steps of 10, spoken as "one".."ten".
void say_volume() {
    int v = audio::prompt_volume() / kVolStep;
    v = v < 1 ? 1 : (v > 10 ? 10 : v);
    audio::prompt(kNumbers[v - 1]);
    printf("[%s] %u%%\n", level_name(Level::PromptVolume), audio::prompt_volume());
}

void announce(bool clear = true, bool opening = false) {
    if (clear) audio::prompt_clear();
    const char* label = "";
    switch (s_nav.level()) {
        case Level::Main:
            switch (s_nav.item()) {
                case Nav::M_REPLAY:
                    audio::prompt(wt::PROMPT_REPLAY);  // queued after "Menu" on opening
                    label = "Replay (the last 30 s received)";
                    break;
                case Nav::M_VOICE_NOTE: audio::prompt(wt::PROMPT_MENU_VOICE_NOTE); label = "Voice note"; break;
                case Nav::M_RADAR: audio::prompt(wt::PROMPT_RADAR); label = "Radar (who is around)"; break;
                case Nav::M_WALK:
                    audio::prompt(range_walk::walk_mode() ? wt::PROMPT_WALK_ON : wt::PROMPT_WALK_OFF);
                    label = range_walk::walk_mode() ? "Walk mode (on)" : "Walk mode (off)";
                    break;
                case Nav::M_PAIR: audio::prompt(wt::PROMPT_MENU_PAIR); label = "Pair"; break;
                case Nav::M_CONFIG: audio::prompt(wt::PROMPT_MENU_CONFIG); label = "Config"; break;
                case Nav::M_LOCK: audio::prompt(wt::PROMPT_LOCK); label = "Lock buttons"; break;
                case Nav::M_EXIT: audio::prompt(wt::PROMPT_EXIT); label = "Exit"; break;
            }
            break;
        case Level::Voicemail:
            switch (s_nav.item()) {
                case Nav::VM_RECORD: audio::prompt(wt::PROMPT_VM_RECORD); label = "Record"; break;
                case Nav::VM_INBOX: audio::prompt(wt::PROMPT_VM_INBOX); label = "Inbox"; break;
                case Nav::VM_DELETE_ALL: audio::prompt(wt::PROMPT_VM_DELETE_ALL); label = "Delete all voice notes"; break;
                case Nav::VM_BACK: audio::prompt(wt::PROMPT_BACK); label = "Back"; break;
            }
            break;
        case Level::InboxAction:
            if (s_nav.item() == Nav::IA_BACK) { audio::prompt(wt::PROMPT_BACK); label = "Back (keep the message)"; }
            else { audio::prompt(wt::PROMPT_VM_DELETE); label = "Delete this message"; }
            break;
        case Level::Pair:
            if (s_nav.item() == Nav::P_JOIN) { audio::prompt(wt::PROMPT_MENU_PAIR); label = "Pair / add node"; }
            else if (s_nav.item() == Nav::P_BACK) { audio::prompt(wt::PROMPT_BACK); label = "Back"; }
            else { audio::prompt(wt::PROMPT_VM_DELETE_ALL); label = "Delete all pairings (open mesh)"; }
            break;
        case Level::Config:
            if (s_nav.item() == Nav::C_BACK) {
                audio::prompt(wt::PROMPT_BACK);
                label = "Back";
            } else if (s_nav.item() == Nav::C_REPEATER) {
                audio::prompt(net_ctrl::repeater_mode() ? wt::PROMPT_REPEATER_ON : wt::PROMPT_REPEATER_OFF);
                label = net_ctrl::repeater_mode() ? "Repeater (on)" : "Repeater (off)";
            } else {
                audio::prompt(wt::PROMPT_CFG_AUDIO);
                label = "Audio: prompt volume";
            }
            break;
        case Level::PromptVolume: say_volume(); return;
        case Level::Confirm:
            audio::prompt(s_nav.item() == Nav::CF_DELETE ? wt::PROMPT_VM_DELETE : wt::PROMPT_VM_CANCEL);
            label = s_nav.item() == Nav::CF_DELETE
                        ? (s_nav.confirming() == Nav::Confirming::Pairings ? "Delete all pairings: YES" : "Delete all voice notes: YES")
                        : "Cancel (keep)";
            break;
        default: return;
    }
    printf("[%s] %s\n", level_name(s_nav.level()), label);
}

void exit_tone() {
    audio::prompt_clear();
    audio::prompt(wt::PROMPT_EXIT);
}

// One button: louder on each click, wrapping from the loudest to the quietest.
void set_volume_step(int d) {
    int v = audio::prompt_volume() + d;
    if (v > 100) v = kVolStep;
    if (v < kVolStep) v = 100;
    audio::set_prompt_volume(static_cast<uint8_t>(v));
    audio::prompt_clear();
    say_volume();  // spoken at the new volume
}

void run(Action a) {
    s_last_activity_ms = board_io::now_ms();
    switch (a) {
        case Action::None: break;
        case Action::Announce:
            if (s_nav.level() == Level::InboxAction) voicemail::stop_playback();
            announce();
            break;
        case Action::Exit:
            voicemail::stop_playback();
            exit_tone();
            printf("[Menu] Exited.\n");
            break;
        case Action::Replay:
            audio::prompt_clear();
            if (audio::replay_last()) {
                flight_rec::event(wt::FEV_REPLAY);
                printf("[Menu] Replaying the last received voice.\n");
            } else {  // nothing received yet: two low notes
                audio::tone(330, 60, 300);
                audio::tone(0, 40);
                audio::tone(262, 90, 300);
                printf("[Menu] Nothing to replay yet.\n");
            }
            break;
        case Action::Radar:
            audio::prompt_clear();
            voicemail::radar_check();
            break;
        case Action::ToggleWalk:
            range_walk::toggle_walk_mode();
            announce();
            break;
        case Action::Lock:
            printf("[Menu] Exited.\n");
            audio::prompt_clear();
            input::set_locked(true);
            break;
        case Action::ToggleRepeater:
            net_ctrl::set_repeater_mode(!net_ctrl::repeater_mode());
            flight_rec::event(wt::FEV_REPEATER, net_ctrl::repeater_mode() ? 1 : 0, 0);
            announce();
            break;
        case Action::Record:
            voicemail::start_recording();
            break;
        case Action::OpenInbox: {
            int n = voicemail::inbox_count();
            if (n == 0) {
                audio::prompt_clear();
                audio::prompt(wt::PROMPT_VM_INBOX_EMPTY);
                printf("[%s] Inbox is empty.\n", level_name(s_nav.level()));
                break;
            }
            s_nav.inbox_opened(n);
            voicemail::set_inbox_idx(0);
            printf("[%s] %d message(s). Click: next, select: delete, back: leave.\n",
                   level_name(Level::Inbox), n);
            voicemail::play_inbox(0);
            break;
        }
        case Action::InboxNext:
        case Action::InboxPrev: {
            int n = voicemail::inbox_count();
            if (n == 0) break;
            int d = a == Action::InboxNext ? 1 : -1;
            uint8_t idx = static_cast<uint8_t>((voicemail::inbox_idx() + d + n) % n);
            voicemail::set_inbox_idx(idx);
            printf("[%s] Message %u/%d\n", level_name(Level::Inbox), idx + 1, n);
            voicemail::play_inbox(idx);
            break;
        }
        case Action::InboxResume:
            if (voicemail::inbox_count() > 0) voicemail::play_inbox(voicemail::inbox_idx(), true);
            break;
        case Action::InboxClosed:
            voicemail::stop_playback();
            announce();
            break;
        case Action::InboxDelete: {
            voicemail::delete_inbox(voicemail::inbox_idx());
            audio::prompt_clear();
            audio::prompt(wt::PROMPT_VM_DELETED);
            int left = voicemail::inbox_count();
            if (s_nav.inbox_deleted(left) == Action::InboxResume) {
                voicemail::play_inbox(voicemail::inbox_idx(), false);
            } else {
                audio::prompt(wt::PROMPT_VM_INBOX_EMPTY);
            }
            break;
        }
        case Action::DeleteAllNotes:
            voicemail::clear_all_inbox();
            audio::prompt_clear();
            audio::prompt(wt::PROMPT_VM_DELETED);
            printf("[Menu] All voice notes deleted.\n");
            break;
        case Action::PairJoin:
            pairing::start(0, false);
            break;
        case Action::DeleteAllPairs:
            pairing::clear();
            audio::prompt_clear();
            audio::prompt(wt::PROMPT_VM_DELETED);
            printf("[Menu] All pairings deleted (open mesh).\n");
            break;
        case Action::Cancelled:
            audio::prompt_clear();
            audio::prompt(wt::PROMPT_VM_CANCEL);
            printf("[Menu] Cancelled, nothing deleted.\n");
            break;
        case Action::VolumeUp: set_volume_step(+kVolStep); break;
        case Action::VolumeDown: set_volume_step(-kVolStep); break;
        case Action::VolumeSave:
            board_io::nvs_put_u8("pvol", audio::prompt_volume());
            printf("[Menu] Prompt volume %u%% saved.\n", audio::prompt_volume());
            if (s_nav.active()) announce();
            break;
    }
}

}  // namespace

bool active() { return s_nav.active(); }

void enter() {
    s_nav.open();  // always on Replay
    s_last_activity_ms = board_io::now_ms();
    audio::replay_stop();
    audio::prompt_clear();
    audio::prompt(wt::PROMPT_MENU);
    printf("[Menu] Opened. Click: next, hold 0.8 s: select, talk button: back.\n");
    announce(false, true);
}

void exit(bool play_tone) {
    if (!s_nav.active()) return;
    voicemail::stop_playback();
    s_nav.close();
    if (play_tone) exit_tone();
    printf("[Menu] Exited.\n");
}

void next() { if (s_nav.active()) run(s_nav.on(Nav::Event::Next)); }
void prev() { if (s_nav.active()) run(s_nav.on(Nav::Event::Prev)); }
void select() { if (s_nav.active()) run(s_nav.on(Nav::Event::Select)); }
void back() { if (s_nav.active()) run(s_nav.on(Nav::Event::Back)); }

void tick(uint32_t now) {
    if (!s_nav.active()) return;
    if (audio::prompt_busy() || voicemail::playback_active()) {
        s_last_activity_ms = now;
    } else if (wt::age_ms(now, s_last_activity_ms) >= kIdleExitMs) {  // stamped by button handlers
        exit(true);
    }
}

}  // namespace menu
