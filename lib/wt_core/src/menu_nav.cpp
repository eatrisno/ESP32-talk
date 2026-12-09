#include "menu_nav.hpp"

namespace wt {
namespace {
uint8_t wrap(uint8_t v, int count, int delta) {
    return static_cast<uint8_t>((v + delta + count) % count);
}
}  // namespace

MenuNav::Action MenuNav::open() {
    level_ = Level::Main;
    confirming_ = Confirming::None;
    return Action::Announce;
}

uint8_t MenuNav::item() const {
    switch (level_) {
        case Level::Main: return main_;
        case Level::Voicemail: return vm_;
        case Level::InboxAction: return ia_;
        case Level::Pair: return pair_;
        case Level::Config: return cfg_;
        case Level::Confirm: return confirm_;
        default: return 0;
    }
}

MenuNav::Level MenuNav::parent(Level l) const {
    switch (l) {
        case Level::Voicemail: case Level::Pair: case Level::Config: return Level::Main;
        case Level::Inbox: return Level::Voicemail;
        case Level::InboxAction: return Level::Inbox;
        case Level::PromptVolume: return Level::Config;
        case Level::Confirm: return confirming_ == Confirming::Pairings ? Level::Pair : Level::Voicemail;
        default: return Level::Closed;
    }
}

void MenuNav::step(int d) {
    switch (level_) {
        case Level::Main: main_ = wrap(main_, M_COUNT, d); break;
        case Level::Voicemail: vm_ = wrap(vm_, VM_COUNT, d); break;
        case Level::InboxAction: ia_ = wrap(ia_, IA_COUNT, d); break;
        case Level::Pair: pair_ = wrap(pair_, P_COUNT, d); break;
        case Level::Config: cfg_ = wrap(cfg_, C_COUNT, d); break;
        case Level::Confirm: confirm_ = wrap(confirm_, CF_COUNT, d); break;
        default: break;
    }
}

MenuNav::Action MenuNav::on(Event e) {
    if (level_ == Level::Closed) return Action::None;

    if (e == Event::Back) {
        Level from = level_;
        level_ = parent(level_);
        if (level_ == Level::Closed) return Action::Exit;
        if (from == Level::PromptVolume) return Action::VolumeSave;
        if (from == Level::Confirm) { confirming_ = Confirming::None; return Action::Cancelled; }
        if (from == Level::InboxAction) { level_ = Level::Voicemail; return Action::InboxClosed; }
        if (from == Level::Inbox) return Action::InboxClosed;
        return Action::Announce;  // the item we came from is still selected at the parent
    }

    if (e == Event::Next || e == Event::Prev) {
        int d = e == Event::Next ? 1 : -1;
        if (level_ == Level::Inbox) return d > 0 ? Action::InboxNext : Action::InboxPrev;
        if (level_ == Level::PromptVolume) return d > 0 ? Action::VolumeUp : Action::VolumeDown;
        step(d);
        return Action::Announce;
    }

    // Select. The last item of each list is "Exit": same as Back.
    if ((level_ == Level::Main && main_ == M_EXIT) || (level_ == Level::Voicemail && vm_ == VM_EXIT) ||
        (level_ == Level::Pair && pair_ == P_EXIT) || (level_ == Level::Config && cfg_ == C_EXIT) ||
        (level_ == Level::InboxAction && ia_ == IA_EXIT))
        return on(Event::Back);
    switch (level_) {
        case Level::Main:
            switch (main_) {
                case M_VOICE_NOTE: level_ = Level::Voicemail; vm_ = VM_RECORD; return Action::Announce;
                case M_RADAR: return Action::Radar;
                case M_WALK: return Action::ToggleWalk;
                case M_PAIR: level_ = Level::Pair; pair_ = P_JOIN; return Action::Announce;
                case M_CONFIG: level_ = Level::Config; cfg_ = C_AUDIO; return Action::Announce;
                default: break;
            }
            break;
        case Level::Voicemail:
            switch (vm_) {
                case VM_RECORD: level_ = Level::Closed; return Action::Record;
                case VM_INBOX: return Action::OpenInbox;
                case VM_DELETE_ALL:
                    level_ = Level::Confirm; confirming_ = Confirming::VoiceNotes; confirm_ = CF_CANCEL;
                    return Action::Announce;
                default: break;
            }
            break;
        case Level::Inbox: level_ = Level::InboxAction; ia_ = IA_DELETE; return Action::Announce;
        case Level::InboxAction: return Action::InboxDelete;
        case Level::Pair:
            if (pair_ == P_JOIN) { level_ = Level::Closed; return Action::PairJoin; }
            level_ = Level::Confirm; confirming_ = Confirming::Pairings; confirm_ = CF_CANCEL;
            return Action::Announce;
        case Level::Config: level_ = Level::PromptVolume; return Action::Announce;
        case Level::PromptVolume: level_ = Level::Config; return Action::VolumeSave;
        case Level::Confirm: {
            Confirming what = confirming_;
            level_ = parent(level_);
            confirming_ = Confirming::None;
            if (confirm_ != CF_DELETE) return Action::Cancelled;
            return what == Confirming::Pairings ? Action::DeleteAllPairs : Action::DeleteAllNotes;
        }
        default: break;
    }
    return Action::None;
}

MenuNav::Action MenuNav::inbox_opened(int count) {
    if (level_ != Level::Voicemail) return Action::None;
    if (count <= 0) return Action::None;
    level_ = Level::Inbox;
    return Action::InboxResume;
}

MenuNav::Action MenuNav::inbox_deleted(int remaining) {
    if (remaining > 0) { level_ = Level::Inbox; return Action::InboxResume; }
    level_ = Level::Voicemail;
    vm_ = VM_RECORD;
    return Action::Announce;
}

}  // namespace wt
