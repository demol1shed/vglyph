#include <string_view>

#include "keys.hpp"
#include "test_framework.hpp"

using vglyph::cli::KeyDecoder;
using vglyph::cli::TerminalEvent;

namespace {

// Feeds every byte and returns the events that were not None, in order.
struct Run {
    TerminalEvent first = TerminalEvent::None;
    int count = 0;
};

Run feed_all(KeyDecoder& keys, std::string_view bytes) {
    Run run;
    for (const char c : bytes) {
        const TerminalEvent event = keys.feed(c);
        if (event != TerminalEvent::None) {
            if (run.count == 0) {
                run.first = event;
            }
            ++run.count;
        }
    }
    return run;
}

}  // namespace

VGLYPH_TEST(plain_keys_map_to_events) {
    KeyDecoder keys;
    VGLYPH_CHECK(keys.feed('q') == TerminalEvent::Quit);
    VGLYPH_CHECK(keys.feed('Q') == TerminalEvent::Quit);
    VGLYPH_CHECK(keys.feed(' ') == TerminalEvent::TogglePause);
    VGLYPH_CHECK(keys.feed('l') == TerminalEvent::ToggleLoop);
    VGLYPH_CHECK(keys.feed('L') == TerminalEvent::ToggleLoop);
    VGLYPH_CHECK(keys.feed('x') == TerminalEvent::None);
    VGLYPH_CHECK(!keys.in_sequence());
}

VGLYPH_TEST(arrow_keys_do_not_quit) {
    KeyDecoder keys;
    for (const std::string_view arrow : {"\x1b[A", "\x1b[B", "\x1b[C", "\x1b[D", "\x1bOA", "\x1bOD"}) {
        const Run run = feed_all(keys, arrow);
        VGLYPH_CHECK(run.count == 0);
        VGLYPH_CHECK(!keys.in_sequence());
    }
}

VGLYPH_TEST(long_csi_sequences_are_swallowed_whole) {
    KeyDecoder keys;
    // Ctrl+Right, Delete, F5 and a mouse-style report: none of their bytes may act as keys,
    // although 'l' and 'q' are legal final bytes of other CSI sequences.
    for (const std::string_view seq : {"\x1b[1;5C", "\x1b[3~", "\x1b[15~", "\x1b[?25l", "\x1b[<0;10;5q"}) {
        const Run run = feed_all(keys, seq);
        VGLYPH_CHECK(run.count == 0);
        VGLYPH_CHECK(!keys.in_sequence());
    }
}

VGLYPH_TEST(keys_after_a_sequence_still_work) {
    KeyDecoder keys;
    const Run run = feed_all(keys, "\x1b[Aq");
    VGLYPH_CHECK(run.count == 1);
    VGLYPH_CHECK(run.first == TerminalEvent::Quit);
    VGLYPH_CHECK(feed_all(keys, "\x1bOP ").first == TerminalEvent::TogglePause);  // F1, then Space
}

VGLYPH_TEST(a_lone_escape_quits_only_after_the_timeout) {
    KeyDecoder keys;
    VGLYPH_CHECK(keys.feed('\x1b') == TerminalEvent::None);
    VGLYPH_CHECK(keys.in_sequence());
    VGLYPH_CHECK(keys.timeout() == TerminalEvent::Quit);
    VGLYPH_CHECK(!keys.in_sequence());
    VGLYPH_CHECK(keys.timeout() == TerminalEvent::None);  // nothing pending any more
}

VGLYPH_TEST(escape_followed_by_another_key_quits) {
    KeyDecoder keys;
    const Run run = feed_all(keys, "\x1b\x1b");
    VGLYPH_CHECK(run.count == 1);
    VGLYPH_CHECK(run.first == TerminalEvent::Quit);
    VGLYPH_CHECK(!keys.in_sequence());
}

VGLYPH_TEST(an_unfinished_sequence_is_dropped_on_timeout) {
    KeyDecoder keys;
    VGLYPH_CHECK(feed_all(keys, "\x1b[1;5").count == 0);
    VGLYPH_CHECK(keys.in_sequence());
    VGLYPH_CHECK(keys.timeout() == TerminalEvent::None);  // not a lone Esc, so no Quit
    VGLYPH_CHECK(keys.feed('q') == TerminalEvent::Quit);   // q is not eaten as a final byte
}

VGLYPH_TEST_MAIN()
