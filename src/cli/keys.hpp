#pragma once

// Turns the bytes a POSIX terminal sends for keys into player events. OS-free,
// so tests can feed it bytes without a TTY.

#include "platform.hpp"

namespace vglyph::cli {

// Special keys (arrows, F keys, Home, ...) arrive as escape sequences that
// start with the same byte as the Esc key: "ESC [ ... <final>" (CSI) or
// "ESC O <x>" (SS3). The decoder swallows them, so only a real Esc quits.
// Feed it one byte at a time. After a byte that leaves it inside a sequence
// (in_sequence()), the caller waits a short time for the next byte and calls
// timeout() when none comes: a lone Esc is a Quit.
class KeyDecoder {
public:
    // Returns the event this byte completes, or None.
    [[nodiscard]] TerminalEvent feed(char c) noexcept {
        switch (state_) {
            case State::Escape:
                if (c == '[') {
                    state_ = State::Csi;
                    return TerminalEvent::None;
                }
                if (c == 'O') {
                    state_ = State::Ss3;
                    return TerminalEvent::None;
                }
                // Esc followed by another key (Alt+key sends that): the Esc wins.
                state_ = State::Ground;
                return TerminalEvent::Quit;
            case State::Csi:
                // Parameters and intermediates are 0x20..0x3F; the final byte is 0x40..0x7E.
                if (c >= 0x40 && c <= 0x7E) {
                    state_ = State::Ground;
                }
                return TerminalEvent::None;
            case State::Ss3:
                state_ = State::Ground;
                return TerminalEvent::None;
            case State::Ground:
                break;
        }
        switch (c) {
            case '\x1b':
                state_ = State::Escape;
                return TerminalEvent::None;
            case 'q':
            case 'Q':
                return TerminalEvent::Quit;
            case ' ':
                return TerminalEvent::TogglePause;
            case 'l':
            case 'L':
                return TerminalEvent::ToggleLoop;
            default:
                return TerminalEvent::None;
        }
    }

    // True between the first byte of an escape sequence and its last.
    [[nodiscard]] bool in_sequence() const noexcept { return state_ != State::Ground; }

    // No byte followed in time. A lone Esc is a Quit; a sequence that never
    // finished is dropped so that it cannot swallow the next key.
    [[nodiscard]] TerminalEvent timeout() noexcept {
        const bool lone_esc = state_ == State::Escape;
        state_ = State::Ground;
        return lone_esc ? TerminalEvent::Quit : TerminalEvent::None;
    }

private:
    enum class State { Ground, Escape, Csi, Ss3 };
    State state_ = State::Ground;
};

}  // namespace vglyph::cli
