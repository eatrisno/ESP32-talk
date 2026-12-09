#pragma once
// Voice menu navigation, without I/O: which level and item the user is on, and what a button
// event asks for. src/menu.cpp speaks the prompts and carries out the actions.
//
// One button, two gestures: click = next item, hold (0.8 s) = select. Every list ends with
// "Exit", which goes up one level (closes the menu at the top). Headset volume up/down =
// previous/next item.
//
//   Main: Voice note | Radar | Walk mode | Pair | Config | Exit
//     Voice note: Record | Inbox | Delete all (-> confirm) | Exit
//       Inbox: messages (click = next) -> hold = Delete / Exit
//     Radar: says how many nodes are around and how near (stays in the menu)
//     Pair: Pair / add node | Delete all pairings (-> confirm) | Exit
//     Config: Audio (prompt volume: click = louder, wraps to quietest; hold = save) | Exit
//   Confirm: Cancel (default) | Delete. Anything but selecting Delete cancels.
#include <cstdint>

namespace wt {

class MenuNav {
public:
    enum class Level : uint8_t { Closed, Main, Voicemail, Inbox, InboxAction, Pair, Config, PromptVolume, Confirm };
    enum Main : uint8_t { M_VOICE_NOTE, M_RADAR, M_WALK, M_PAIR, M_CONFIG, M_EXIT, M_COUNT };
    enum Vm : uint8_t { VM_RECORD, VM_INBOX, VM_DELETE_ALL, VM_EXIT, VM_COUNT };
    enum InboxAct : uint8_t { IA_DELETE, IA_EXIT, IA_COUNT };
    enum Pair : uint8_t { P_JOIN, P_CLEAR, P_EXIT, P_COUNT };
    enum Cfg : uint8_t { C_AUDIO, C_EXIT, C_COUNT };
    enum ConfirmItem : uint8_t { CF_CANCEL, CF_DELETE, CF_COUNT };
    enum class Confirming : uint8_t { None, VoiceNotes, Pairings };

    enum class Action : uint8_t {
        None,
        Announce,        // speak the current item
        Exit,            // menu closed
        Radar,           // speak nodes around
        ToggleWalk,
        Record,          // menu closes, recording starts
        OpenInbox,       // caller: inbox_opened(count)
        InboxNext,
        InboxPrev,
        InboxDelete,     // caller: deletes, then inbox_deleted(remaining)
        InboxResume,     // (re)play the current message
        InboxClosed,     // left the inbox: stop playback, announce
        DeleteAllNotes,
        PairJoin,        // menu closes, pairing starts
        DeleteAllPairs,
        Cancelled,       // confirm left without deleting
        VolumeUp,
        VolumeDown,
        VolumeSave,      // leave the volume level (select or back): save it
    };
    enum class Event : uint8_t { Next, Prev, Select, Back };  // Back: the "Exit" item (or console)

    Action open();          // keeps the last main item
    void close() { level_ = Level::Closed; }
    Action on(Event e);
    // Results the caller feeds back.
    Action inbox_opened(int count);     // after OpenInbox: 0 -> stay on "Inbox" (caller says empty)
    Action inbox_deleted(int remaining);

    bool active() const { return level_ != Level::Closed; }
    Level level() const { return level_; }
    uint8_t item() const;                // current item at this level
    Confirming confirming() const { return confirming_; }

private:
    Level parent(Level l) const;
    void step(int delta);

    Level level_ = Level::Closed;
    uint8_t main_ = M_VOICE_NOTE, vm_ = VM_RECORD, ia_ = IA_DELETE, pair_ = P_JOIN, cfg_ = C_AUDIO,
            confirm_ = CF_CANCEL;
    Confirming confirming_ = Confirming::None;
};

}  // namespace wt
