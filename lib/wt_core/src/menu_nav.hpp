#pragma once
// Voice menu navigation, without I/O: which level and item the user is on, and what a button
// event asks for. src/menu.cpp speaks the prompts and carries out the actions.
//
// Menu button: click = next item, hold 0.8 s = select (at once). Back (up one level, closes
// the menu at the top) is its own button: the talk button. Headset volume up/down =
// previous/next item.
//
//   Main: Replay | Voice note | Radar | Walk mode | Pair | Config | Lock | Exit
//     Replay: plays the last 30 s that were received again (closes the menu)
//     Voice note: Record | Inbox | Delete all (-> confirm) | Back
//       Inbox: messages (click = next) -> select = Delete | Back (leaves the inbox, message kept)
//     Radar: says how many nodes are around and how near (stays in the menu)
//     Pair: Pair / add node | Delete all pairings (-> confirm) | Back
//     Config: Audio (prompt volume: click = louder, wraps to quietest; select = save)
//             | Repeater (select = on/off, saved) | Back
//     Lock: closes the menu and locks the buttons
//   Confirm: Cancel (default) | Delete. Anything but selecting Delete cancels.
// Every level ends in a spoken Back (Exit at the top), so the menu button alone gets out.
#include <cstdint>

namespace wt {

class MenuNav {
public:
    enum class Level : uint8_t { Closed, Main, Voicemail, Inbox, InboxAction, Pair, Config, PromptVolume, Confirm };
    enum Main : uint8_t { M_REPLAY, M_VOICE_NOTE, M_RADAR, M_WALK, M_PAIR, M_CONFIG, M_LOCK, M_EXIT, M_COUNT };
    enum Vm : uint8_t { VM_RECORD, VM_INBOX, VM_DELETE_ALL, VM_BACK, VM_COUNT };
    enum InboxAct : uint8_t { IA_DELETE, IA_BACK, IA_COUNT };
    enum Pair : uint8_t { P_JOIN, P_CLEAR, P_BACK, P_COUNT };
    enum Cfg : uint8_t { C_AUDIO, C_REPEATER, C_BACK, C_COUNT };
    enum ConfirmItem : uint8_t { CF_CANCEL, CF_DELETE, CF_COUNT };
    enum class Confirming : uint8_t { None, VoiceNotes, Pairings };

    enum class Action : uint8_t {
        None,
        Announce,        // speak the current item
        Exit,            // menu closed
        Replay,          // menu closes, the last received voice plays again
        Lock,            // menu closes, the buttons are locked (talk and SOS still work)
        Radar,           // speak nodes around
        ToggleWalk,
        ToggleRepeater,  // Config > Repeater: stays on the item, caller announces the new state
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
    enum class Event : uint8_t { Next, Prev, Select, Back };

    Action open();          // always on Replay: two presses repeat what was just missed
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
    uint8_t main_ = M_REPLAY, vm_ = VM_RECORD, ia_ = IA_DELETE, pair_ = P_JOIN, cfg_ = C_AUDIO,
            confirm_ = CF_CANCEL;
    Confirming confirming_ = Confirming::None;
};

}  // namespace wt
