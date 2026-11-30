#include "holdem/phh_history.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <limits>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace holdem;

namespace {

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template<class Exception = std::invalid_argument, class F>
void rejects(F&& action) {
    try {
        action();
    } catch (const Exception&) {
        return;
    }
    throw std::runtime_error("expected exception was not thrown");
}

std::array<Card, 52> deck_with_prefix(const std::vector<std::string>& prefix) {
    const auto base = standard_deck();
    std::array<Card, 52> deck{};
    std::set<std::uint8_t> used;
    std::size_t position = 0;
    for (const auto& text : prefix) {
        const Card card = parse_card(text);
        if (!used.insert(card_id(card)).second)
            throw std::runtime_error("test deck prefix has a duplicate");
        if (position >= deck.size()) throw std::runtime_error("test deck prefix is too long");
        deck[position++] = card;
    }
    for (const auto card : base) {
        if (used.insert(card_id(card)).second) {
            if (position >= deck.size()) throw std::runtime_error("test deck overflow");
            deck[position++] = card;
        }
    }
    if (position != deck.size()) throw std::runtime_error("test deck is incomplete");
    return deck;
}

bool same_blinds(const std::optional<BlindPositions>& left, const std::optional<BlindPositions>& right) {
    if (left.has_value() != right.has_value()) return false;
    if (!left) return true;
    return left->small_blind == right->small_blind && left->big_blind == right->big_blind;
}

bool same_result(const std::optional<HandResult>& left, const std::optional<HandResult>& right) {
    if (left.has_value() != right.has_value()) return false;
    if (!left) return true;
    if (left->players.size() != right->players.size()) return false;
    for (std::size_t i = 0; i < left->players.size(); ++i) {
        const auto& a = left->players[i];
        const auto& b = right->players[i];
        if (a.player != b.player || a.final_stack != b.final_stack || a.net_chips != b.net_chips) return false;
    }
    if (left->pots.size() != right->pots.size()) return false;
    for (std::size_t i = 0; i < left->pots.size(); ++i)
        if (left->pots[i].amount != right->pots[i].amount ||
            left->pots[i].eligible != right->pots[i].eligible)
            return false;
    return true;
}

bool same_player(const SeatAssignment& left, const SeatAssignment& right) {
    return left.player == right.player && left.seat == right.seat && left.stack == right.stack;
}

bool same_record(const HandRecord& left, const HandRecord& right) {
    if (left.rules_version != right.rules_version) return false;
    if (left.setup.id != right.setup.id) return false;
    if (left.setup.stakes.small_blind != right.setup.stakes.small_blind ||
        left.setup.stakes.big_blind != right.setup.stakes.big_blind ||
        left.setup.stakes.ante != right.setup.stakes.ante ||
        left.setup.stakes.ante_kind != right.setup.stakes.ante_kind)
        return false;
    if (left.setup.button != right.setup.button) return false;
    if (left.setup.players.size() != right.setup.players.size()) return false;
    for (std::size_t i = 0; i < left.setup.players.size(); ++i)
        if (!same_player(left.setup.players[i], right.setup.players[i])) return false;
    if (!same_blinds(left.setup.blinds, right.setup.blinds)) return false;
    if (left.setup.deck != right.setup.deck) return false;
    if (left.events != right.events) return false;
    return same_result(left.result, right.result);
}

std::string replace_line(const std::string& text, const std::string& prefix, const std::string& replacement) {
    std::size_t start = 0;
    while (start <= text.size()) {
        std::size_t end = text.find('\n', start);
        if (end == std::string::npos) end = text.size();
        const bool at_start = text.compare(start, prefix.size(), prefix) == 0;
        const auto inside = text.find(prefix, start);
        if (at_start || (inside != std::string::npos && inside < end)) {
            std::string result = text.substr(0, start) + replacement;
            if (end < text.size()) result += "\n" + text.substr(end + 1);
            return result;
        }
        if (end == text.size()) break;
        start = end + 1;
    }
    throw std::runtime_error("test line not found: " + prefix);
}

std::string remove_line(const std::string& text, const std::string& prefix) {
    return replace_line(text, prefix, "");
}

std::string deck_line(const std::array<Card, 52>& deck) {
    std::string line = "_holdemai_deck = [";
    for (std::size_t i = 0; i < deck.size(); ++i) {
        if (i != 0) line += ", ";
        line += "\"" + to_string(deck[i]) + "\"";
    }
    line += "]";
    return line;
}

std::string event_kinds_line(const std::vector<std::string>& kinds) {
    std::string line = "_holdemai_event_kinds = [";
    for (std::size_t i = 0; i < kinds.size(); ++i) {
        if (i != 0) line += ", ";
        line += "\"" + kinds[i] + "\"";
    }
    line += "]";
    return line;
}

std::string result_line(const std::string& body) {
    return "_holdemai_result = " + body;
}

std::string action(const std::string& text) {
    return "\"" + text + "\",";
}

const std::vector<std::string> kThreeHandedActions = {
    "d dh p1 AsKd",
    "d dh p2 QhJc",
    "d dh p3 Ts9h",
    "p3 cbr 60",
    "p1 cc",
    "p2 cc",
    "d db 2c3d4h",
    "p1 cc",
    "p2 cc",
    "p3 cc",
    "d db 5s",
    "p1 cc",
    "p2 cc",
    "p3 cc",
    "d db 6c",
    "p1 cc",
    "p2 cc",
    "p3 cc",
};

HandRecord three_handed() {
    HandRecord record;
    record.rules_version = "holdem-test-v1";
    record.setup.id = 42;
    record.setup.stakes = {10, 20, 0, AnteKind::none};
    record.setup.button = 1;
    record.setup.players = {{100, 0, 1000}, {101, 1, 1200}, {102, 2, 900}};
    record.setup.blinds = BlindPositions{Seat{2}, Seat{0}};
    record.setup.deck = deck_with_prefix({"As", "Qh", "Ts", "Kd", "Jc", "9h",
                                          "2c", "3d", "4h", "5s", "6c"});
    record.events = {
        Action{ActionKind::raise_to, 60},
        Action{ActionKind::call},
        Action{ActionKind::call},
        parse_card("2c"), parse_card("3d"), parse_card("4h"),
        Action{ActionKind::check}, Action{ActionKind::check}, Action{ActionKind::check},
        parse_card("5s"),
        Action{ActionKind::check}, Action{ActionKind::check}, Action{ActionKind::check},
        parse_card("6c"),
        Action{ActionKind::check}, Action{ActionKind::check}, Action{ActionKind::check},
    };
    HandResult result;
    result.players = {{100, 940, -60}, {101, 1140, -60}, {102, 1020, 120}};
    result.pots = {{180, {0, 1, 2}}};
    record.result = result;
    return record;
}

std::vector<std::string> three_handed_kinds() {
    return {"raise_to", "call", "call", "card", "card", "card",
            "check", "check", "check", "card", "check", "check", "check",
            "card", "check", "check", "check"};
}

HandRecord heads_up() {
    HandRecord record;
    record.rules_version = "holdem-hu-v1";
    record.setup.id = 7;
    record.setup.stakes = {5, 10, 0, AnteKind::none};
    record.setup.button = 1;
    record.setup.players = {{200, 0, 500}, {201, 1, 800}};
    record.setup.blinds = BlindPositions{Seat{1}, Seat{0}};
    record.setup.deck = deck_with_prefix({"Ah", "Ks", "Ad", "Kc",
                                          "2c", "3d", "4h", "5s", "6c"});
    record.events = {
        Action{ActionKind::raise_to, 30},
        Action{ActionKind::call},
        parse_card("2c"), parse_card("3d"), parse_card("4h"),
        Action{ActionKind::check}, Action{ActionKind::check},
        parse_card("5s"),
        Action{ActionKind::check}, Action{ActionKind::check},
        parse_card("6c"),
        Action{ActionKind::check}, Action{ActionKind::check},
    };
    HandResult result;
    result.players = {{200, 470, -30}, {201, 830, 30}};
    result.pots = {{60, {0, 1}}};
    record.result = result;
    return record;
}

void test_three_handed_fixture() {
    const HandRecord original = three_handed();
    const PhhHistoryCodec codec;
    const std::string text = codec.encode(original);

    require(text.find("variant = \"NT\"\n") != std::string::npos, "variant line missing");
    require(text.find("antes = [0, 0, 0]\n") != std::string::npos, "3-handed antes wrong");
    require(text.find("blinds_or_straddles = [10, 20, 0]\n") != std::string::npos,
            "3-handed blinds wrong");
    require(text.find("min_bet = 20\n") != std::string::npos, "min_bet wrong");
    require(text.find("starting_stacks = [900, 1000, 1200]\n") != std::string::npos,
            "3-handed stacks wrong");
    require(text.find("_holdemai_button = 1\n") != std::string::npos, "button wrong");
    require(text.find("_holdemai_player_ids = [102, 100, 101]\n") != std::string::npos,
            "player IDs not in PHH order");
    require(text.find("_holdemai_seats = [2, 0, 1]\n") != std::string::npos,
            "seats not in PHH order");
    require(text.find("_holdemai_blinds_present = true\n") != std::string::npos, "blinds flag wrong");
    require(text.find("_holdemai_blinds = [2, 0]\n") != std::string::npos, "blind seats wrong");
    require(text.find(result_line("{ players = [[1020, 120], [940, -60], [1140, -60]], "
                                  "pots = [{ amount = 180, eligible = [0, 1, 2] }] }")) != std::string::npos,
            "result line wrong");

    std::size_t previous = 0;
    for (const auto& line : kThreeHandedActions) {
        const auto position = text.find(action(line), previous);
        require(position != std::string::npos, "missing encoded action");
        previous = position + 1;
    }
    require(text.find(event_kinds_line(three_handed_kinds())) != std::string::npos,
            "event kinds line wrong");

    const HandRecord decoded = codec.decode(text);
    require(same_record(original, decoded), "3-handed round trip mismatch");
    require(codec.encode(decoded) == text, "3-handed re-encode is not deterministic");
}

void test_heads_up_fixture() {
    const HandRecord original = heads_up();
    const PhhHistoryCodec codec;
    const std::string text = codec.encode(original);

    require(text.find("blinds_or_straddles = [5, 10]\n") != std::string::npos,
            "heads-up PHH blind reversal failed");
    require(text.find("starting_stacks = [500, 800]\n") != std::string::npos,
            "heads-up stacks not in PHH order");
    require(text.find("_holdemai_seats = [0, 1]\n") != std::string::npos, "heads-up seats wrong");
    require(text.find("_holdemai_blinds = [1, 0]\n") != std::string::npos, "heads-up blind seats wrong");
    require(text.find(action("d dh p1 KsKc")) != std::string::npos, "heads-up BB hole order wrong");
    require(text.find(action("d dh p2 AhAd")) != std::string::npos, "heads-up button hole order wrong");
    require(text.find(action("p2 cbr 30")) < text.find(action("p1 cc")), "heads-up preflop order wrong");

    const HandRecord decoded = codec.decode(text);
    require(same_record(original, decoded), "heads-up round trip mismatch");
}

void test_dead_small_blind() {
    HandRecord record;
    record.rules_version = "dead-sb";
    record.setup.id = 9;
    record.setup.stakes = {10, 20, 0, AnteKind::none};
    record.setup.button = 2;
    record.setup.players = {{300, 0, 1000}, {301, 1, 1000}, {302, 2, 1000}};
    record.setup.blinds = BlindPositions{std::nullopt, Seat{0}};
    record.setup.deck = deck_with_prefix({"As", "Kd", "Qh", "Jc", "Ts", "9h"});
    record.events = {Action{ActionKind::fold}, Action{ActionKind::fold}};

    const PhhHistoryCodec codec;
    const std::string text = codec.encode(record);
    require(text.find("blinds_or_straddles = [20, 0, 0]\n") != std::string::npos,
            "dead small blind standard amount wrong");
    require(text.find("_holdemai_seats = [0, 1, 2]\n") != std::string::npos,
            "dead small blind order wrong");
    require(text.find("_holdemai_blinds_present = true\n") != std::string::npos,
            "dead small blind flag wrong");
    require(text.find("_holdemai_blinds = [-1, 0]\n") != std::string::npos,
            "dead small blind position not preserved");
    require(text.find(action("p2 f")) != std::string::npos, "dead small blind first actor wrong");
    require(text.find(action("p3 f")) != std::string::npos, "dead small blind second actor wrong");

    const HandRecord decoded = codec.decode(text);
    require(same_record(record, decoded), "dead small blind round trip mismatch");
    require(decoded.setup.blinds.has_value() && !decoded.setup.blinds->small_blind &&
                decoded.setup.blinds->big_blind == 0,
            "dead small blind decode lost position");
}

void test_dead_button() {
    HandRecord record;
    record.rules_version = "dead-button";
    record.setup.id = 10;
    record.setup.stakes = {10, 20, 0, AnteKind::none};
    record.setup.button = 2; // Dead seat.
    record.setup.players = {{400, 0, 1000}, {401, 1, 1000}, {402, 3, 1000}};
    record.setup.deck = deck_with_prefix({"As", "Kd", "Qh", "Jc", "Ts", "9h"});

    const PhhHistoryCodec codec;
    const std::string text = codec.encode(record);
    require(text.find("blinds_or_straddles = [10, 20, 0]\n") != std::string::npos,
            "dead button derived blinds wrong");
    require(text.find("_holdemai_button = 2\n") != std::string::npos, "dead button seat not preserved");
    require(text.find("_holdemai_seats = [3, 0, 1]\n") != std::string::npos,
            "dead button order must end before the dead button");
    require(text.find("_holdemai_blinds_present = false\n") != std::string::npos,
            "derived blinds must be marked absent");

    const HandRecord decoded = codec.decode(text);
    require(same_record(record, decoded), "dead button round trip mismatch");
    require(!decoded.setup.blinds.has_value(), "dead button decode invented blinds");
}

void test_ante_arrays() {
    const PhhHistoryCodec codec;

    HandRecord three;
    three.rules_version = "ante-three";
    three.setup.id = 11;
    three.setup.stakes = {10, 20, 5, AnteKind::per_player};
    three.setup.button = 0;
    three.setup.players = {{500, 0, 1000}, {501, 1, 1000}, {502, 2, 1000}};
    three.setup.blinds = BlindPositions{Seat{1}, Seat{2}};
    three.setup.deck = deck_with_prefix({"As", "Kd", "Qh", "Jc", "Ts", "9h"});
    const std::string three_text = codec.encode(three);
    require(three_text.find("antes = [5, 5, 5]\n") != std::string::npos,
            "per-player antes are not aligned to PHH order");
    require(three_text.find("blinds_or_straddles = [10, 20, 0]\n") != std::string::npos,
            "3-handed blind amounts are not aligned to PHH order");
    require(same_record(three, codec.decode(three_text)), "per-player ante round trip mismatch");

    HandRecord heads_up;
    heads_up.rules_version = "ante-heads-up";
    heads_up.setup.id = 12;
    heads_up.setup.stakes = {5, 10, 10, AnteKind::big_blind};
    heads_up.setup.button = 1;
    heads_up.setup.players = {{600, 0, 1000}, {601, 1, 1000}};
    heads_up.setup.blinds = BlindPositions{Seat{1}, Seat{0}};
    heads_up.setup.deck = deck_with_prefix({"Ah", "Ks", "Ad", "Kc"});
    const std::string heads_up_text = codec.encode(heads_up);
    require(heads_up_text.find("antes = [0, 10]\n") != std::string::npos,
            "heads-up big-blind ante was not reversed");
    require(heads_up_text.find("blinds_or_straddles = [5, 10]\n") != std::string::npos,
            "heads-up blind reversal regressed");
    require(same_record(heads_up, codec.decode(heads_up_text)), "heads-up ante round trip mismatch");
}

void test_no_result_round_trip() {
    HandRecord record = three_handed();
    record.result.reset();
    const PhhHistoryCodec codec;
    const std::string text = codec.encode(record);
    require(text.find("_holdemai_result") == std::string::npos, "null result was emitted");
    const HandRecord decoded = codec.decode(text);
    require(!decoded.result.has_value(), "absent result decoded as present");
    require(same_record(record, decoded), "no-result round trip mismatch");
}

void test_id_boundaries() {
    const PhhHistoryCodec codec;
    HandRecord record = three_handed();
    record.result.reset();

    record.setup.id = 0;
    require(codec.decode(codec.encode(record)).setup.id == 0, "hand ID zero failed");
    record.setup.id = static_cast<HandId>(std::numeric_limits<std::int64_t>::max());
    require(codec.decode(codec.encode(record)).setup.id == record.setup.id, "max hand ID failed");
    record.setup.id = static_cast<HandId>(std::numeric_limits<std::int64_t>::max()) + 1;
    rejects<std::overflow_error>([&] { (void)codec.encode(record); });

    record = three_handed();
    record.result.reset();
    record.setup.players[0].player = static_cast<PlayerId>(std::numeric_limits<std::int64_t>::max());
    require(codec.decode(codec.encode(record)).setup.players[0].player ==
                static_cast<PlayerId>(std::numeric_limits<std::int64_t>::max()),
            "max player ID failed");
    record.setup.players[0].player =
        static_cast<PlayerId>(std::numeric_limits<std::int64_t>::max()) + 1;
    rejects<std::overflow_error>([&] { (void)codec.encode(record); });

    const std::string valid = codec.encode(three_handed());
    const std::string too_large = replace_line(
        valid, "_holdemai_hand_id =", "_holdemai_hand_id = 9223372036854775808");
    rejects<std::overflow_error>([&] { (void)codec.decode(too_large); });
    rejects([&] {
        (void)codec.decode(replace_line(valid, "_holdemai_hand_id =", "_holdemai_hand_id = -1"));
    });
}

void test_rejections() {
    const PhhHistoryCodec codec;
    const HandRecord original = three_handed();
    const std::string valid = codec.encode(original);

    HandRecord no_deck = original;
    no_deck.setup.deck.reset();
    rejects([&] { (void)codec.encode(no_deck); });
    rejects([&] { (void)codec.decode(remove_line(valid, "_holdemai_deck =")); });

    rejects([&] { (void)codec.decode(remove_line(valid, "min_bet =")); });
    rejects([&] { (void)codec.decode(remove_line(valid, "actions =")); });
    rejects([&] { (void)codec.decode(valid + "variant = \"NT\"\n"); });
    rejects([&] { (void)codec.decode(valid + "bogus = 1\n"); });
    rejects([&] { (void)codec.decode(valid + "author = null\n"); });
    rejects([&] { (void)codec.decode(valid + "garbage\n"); });
    rejects([&] { (void)codec.decode(replace_line(valid, "variant =", "variant = \"FT\"")); });
    rejects([&] {
        (void)codec.decode(replace_line(valid, "min_bet =", "min_bet = 20.5"));
    });
    rejects([&] { (void)codec.decode(replace_line(valid, "min_bet = 20", "min_bet = 0")); });
    rejects([&] { (void)codec.decode(valid + "starting_board_count = 2\n"); });
    rejects([&] { (void)codec.decode(valid + "bring_in = 5\n"); });

    rejects([&] {
        (void)codec.decode(replace_line(valid, "_holdemai_blinds_present = true",
                                        "_holdemai_blinds_present = false"));
    });

    auto duplicate_deck = original.setup.deck.value();
    duplicate_deck[1] = duplicate_deck[0];
    rejects([&] { (void)codec.decode(replace_line(valid, "_holdemai_deck =",
                                                  deck_line(duplicate_deck))); });
    rejects([&] {
        auto short_deck = original.setup.deck.value();
        std::string line = deck_line(short_deck);
        const auto last = line.rfind(", \"");
        if (last == std::string::npos) throw std::runtime_error("test deck line malformed");
        line.erase(last);
        line += "]";
        (void)codec.decode(replace_line(valid, "_holdemai_deck =", line));
    });

    rejects([&] {
        (void)codec.decode(replace_line(valid, action("d dh p1 AsKd"),
                                        action("d dh p1 AsQh")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(valid, action("d dh p2 QhJc"),
                                        action("d dh p2 ????")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(valid, action("p2 cc"), action("p2 sm AsKd")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(valid, action("d db 2c3d4h"),
                                        action("d db 2c3d")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(valid, action("d db 5s"),
                                        action("d db 7s8s9s")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(valid, action("p3 cbr 60"),
                                        action("p1 cbr 60")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(valid, "_holdemai_event_kinds =",
                                        event_kinds_line({"raise_to"})));
    });
    auto wrong_kinds = three_handed_kinds();
    wrong_kinds[1] = "fold";
    rejects([&] {
        (void)codec.decode(replace_line(valid, "_holdemai_event_kinds =",
                                        event_kinds_line(wrong_kinds)));
    });
    auto check_instead_of_call = three_handed_kinds();
    check_instead_of_call[1] = "check";
    rejects([&] {
        (void)codec.decode(replace_line(valid, "_holdemai_event_kinds =",
                                        event_kinds_line(check_instead_of_call)));
    });
    rejects([&] {
        (void)codec.decode(replace_line(valid, "_holdemai_seats =",
                                        "_holdemai_seats = [0, 2, 1]"));
    });

    rejects([&] {
        (void)codec.decode(replace_line(valid, "_holdemai_result =",
                                        result_line("{ players = [[1020, 120], [940, -60]], pots = [] }")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(
            valid, "_holdemai_result =",
            result_line("{ players = [[1020, 120], [940, -60], [1140, -60]], "
                        "pots = [{ amount = 180, eligible = [9] }] }")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(
            valid, "_holdemai_result =",
            result_line("{ players = [[1020, 120], [940, -60], [1140, -60]], "
                        "pots = [{ amount = 180, eligible = [0, 0, 1] }] }")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(
            valid, "_holdemai_result =",
            result_line("{ players = [[1020, 120], [940, -60], [1140, -60]], "
                        "pots = [{ amount = 0, eligible = [0] }] }")));
    });
    rejects([&] {
        (void)codec.decode(replace_line(valid, "_holdemai_result =",
                                        result_line("{ players = 5, pots = [] }")));
    });

    // Interleaved flop cards cannot be encoded.
    HandRecord interleaved = original;
    interleaved.result.reset();
    interleaved.events = {
        parse_card("2c"),
        Action{ActionKind::check},
        parse_card("3d"),
        parse_card("4h"),
    };
    rejects([&] { (void)codec.encode(interleaved); });

    // PHH null is never emitted, including for a null result.
    require(valid.find("null") == std::string::npos, "encoded text contains null");
}

void test_optional_fields() {
    const PhhHistoryCodec codec;
    const std::string valid = codec.encode(three_handed());
    const std::string optional =
        "author = \"A\"\n"
        "event = \"E\"\n"
        "url = \"https://example.invalid\"\n"
        "venue = \"V\"\n"
        "address = \"1 Main\"\n"
        "city = \"C\"\n"
        "region = \"R\"\n"
        "postal_code = \"00000\"\n"
        "country = \"XX\"\n"
        "time = \"2026-11-30T10:00:00\"\n"
        "time_zone = \"UTC\"\n"
        "time_zone_abbreviation = \"UTC\"\n"
        "day = 30\n"
        "month = 11\n"
        "year = 2026\n"
        "hand = \"1\"\n"
        "level = 2\n"
        "seats = [2, 0, 1]\n"
        "seat_count = 3\n"
        "table = 1\n"
        "players = [\"a\", \"b\", \"c\"]\n"
        "finishing_stacks = [1020, 940, 1140]\n"
        "winnings = [180, 0, 0]\n"
        "currency = \"USD\"\n"
        "currency_symbol = \"$\"\n"
        "ante_trimming_status = true\n"
        "starting_board_count = 1\n"
        "max_completion_betting_or_raising_count = 4\n"
        "open_pair_big_betting_status = false\n"
        "full_blind_or_straddle_status = false\n"
        "pot_limit_overbetting_status = false\n"
        "time_limit = 30\n"
        "time_banks = [0, 0, 0]\n";
    const HandRecord decoded = codec.decode(valid + optional);
    require(same_record(three_handed(), decoded), "optional fields changed the record");

    const std::string optional_t = replace_line(
        valid + optional, "time =", "time = 2026-11-30T10:00:00");
    require(same_record(three_handed(), codec.decode(optional_t)), "TOML datetime was rejected");
    const std::string optional_space = replace_line(
        valid + optional, "time =", "time = 2026-11-30 10:00:00");
    require(same_record(three_handed(), codec.decode(optional_space)),
            "space-separated TOML datetime was rejected");

    rejects([&] {
        (void)codec.decode(replace_line(valid + optional, "finishing_stacks =",
                                        "finishing_stacks = [1020, 940, 1141]"));
    });
    rejects([&] {
        (void)codec.decode(replace_line(valid + optional, "winnings =",
                                        "winnings = [180, 0, -1]"));
    });
    rejects([&] { (void)codec.decode(valid + "starting_board_count = 1.5\n"); });

    const std::string optional_floats = replace_line(
        replace_line(valid + optional, "finishing_stacks =",
                     "finishing_stacks = [1020.0, 940.0, 1140.0]"),
        "winnings =", "winnings = [180.0, 0.0, 0.0]");
    require(same_record(three_handed(), codec.decode(optional_floats)),
            "numeric optional fields were not compared numerically");
}

void test_permuted_player_order() {
    HandRecord record = three_handed();
    // Deliberately not seat-sorted, and result order differs from setup order:
    // both permutations must survive independently.
    record.setup.players = {{101, 1, 1200}, {102, 2, 900}, {100, 0, 1000}};
    record.result->players = {{102, 1020, 120}, {100, 940, -60}, {101, 1140, -60}};

    const PhhHistoryCodec codec;
    const std::string text = codec.encode(record);
    require(text.find("_holdemai_player_order = [2, 0, 1]\n") != std::string::npos,
            "setup order permutation not emitted");
    require(text.find("_holdemai_result_order = [0, 1, 2]\n") != std::string::npos,
            "result order permutation not emitted");

    const HandRecord decoded = codec.decode(text);
    require(same_record(record, decoded), "permuted player order round trip mismatch");
    require(decoded.setup.players.size() == 3 &&
                decoded.setup.players[0].seat == 1 &&
                decoded.setup.players[1].seat == 2 &&
                decoded.setup.players[2].seat == 0,
            "setup.players order was not preserved");
    require(decoded.result && decoded.result->players.size() == 3 &&
                decoded.result->players[0].player == 102 &&
                decoded.result->players[1].player == 100 &&
                decoded.result->players[2].player == 101,
            "result.players order was not preserved independently");
    require(codec.encode(decoded) == text, "permuted re-encode is not deterministic");
}

void test_blind_all_in_chance_node() {
    // Mirrors the record produced by HoldemHandEngine when the small blind is
    // all-in from the blind and only the big blind remains active but owes
    // nothing: the engine advances straight to a board chance node with no
    // preflop Action events.
    HandRecord record;
    record.rules_version = "blind-all-in";
    record.setup.id = 13;
    record.setup.stakes = {5, 10, 0, AnteKind::none};
    record.setup.button = 1;
    record.setup.players = {{700, 0, 1000}, {701, 1, 5}};
    record.setup.blinds = BlindPositions{Seat{1}, Seat{0}};
    record.setup.deck = deck_with_prefix({"Ah", "Ks", "Ad", "Kc",
                                          "2c", "3d", "4h", "5s", "6c"});
    record.events = {parse_card("2c"), parse_card("3d"), parse_card("4h"),
                     parse_card("5s"), parse_card("6c")};

    const PhhHistoryCodec codec;
    const std::string text = codec.encode(record);
    require(text.find("blinds_or_straddles = [5, 10]\n") != std::string::npos,
            "blind all-in heads-up reversal wrong");
    require(text.find("starting_stacks = [1000, 5]\n") != std::string::npos,
            "blind all-in stacks not in PHH order");
    require(text.find(action("d dh p1 KsKc")) != std::string::npos, "blind all-in BB hole wrong");
    require(text.find(action("d dh p2 AhAd")) != std::string::npos, "blind all-in SB hole wrong");
    require(text.find("_holdemai_event_kinds = [\"card\", \"card\", \"card\", \"card\", \"card\"]\n") !=
                std::string::npos,
            "blind all-in emitted unexpected action events");
    require(text.find("\"p1 cc\"") == std::string::npos &&
                text.find("\"p2 cc\"") == std::string::npos,
            "blind all-in emitted a preflop action");

    const HandRecord decoded = codec.decode(text);
    require(same_record(record, decoded), "blind all-in round trip mismatch");
}

// Published PokerKit fixture (uoftcprg/phh-dataset, dwan-ivey-2009.phh).
// Only the supported positional order, standard arrays, and board grouping are
// checked here. Unknown hole cards (`????`) and show/muck lines are excluded,
// and no claim is made about exact action equality with the published history.
const char* const kPublishedDwanIvey = R"PHH(variant = "NT"
ante_trimming_status = true
antes = [500, 500, 500]
blinds_or_straddles = [1000, 2000, 0]
min_bet = 2000
starting_stacks = [1125600, 2000000, 553500]
actions = [
  "d dh p1 Ac2d",
  "d dh p2 ????",
  "d dh p3 7h6h",
  "p3 cbr 7000",
  "p1 cbr 23000",
  "p2 f",
  "p3 cc",
  "d db Jc3d5c",
  "p1 cbr 35000",
  "p3 cc",
  "d db 4h",
  "p1 cbr 90000",
  "p3 cbr 232600",
  "p1 cbr 1067100",
  "p3 cc",
  "p1 sm Ac2d",
  "p3 sm 7h6h",
  "d db Jh",
]
author = "Juho Kim"
event = "Full Tilt Million Dollar Cash Game S4E12"
year = 2009
players = ["Phil Ivey", "Patrik Antonius", "Tom Dwan"]
currency = "USD"
)PHH";

void test_published_dwan_ivey_fixture() {
    HandRecord record;
    record.rules_version = "dwan-ivey";
    record.setup.id = 1;
    record.setup.stakes = {1000, 2000, 500, AnteKind::per_player};
    record.setup.button = 2;
    record.setup.players = {{1, 0, 1125600}, {2, 1, 2000000}, {3, 2, 553500}};
    record.setup.blinds = BlindPositions{Seat{0}, Seat{1}};
    // Deal order is p1, p2, p3. Known Dwan/Ivey cards are kept; Antonius's
    // unknown `????` hole cards are replaced by QcQd.
    record.setup.deck = deck_with_prefix({"Ac", "Qc", "7h", "2d", "Qd", "6h",
                                          "Jc", "3d", "5c", "4h", "Jh"});
    // Legal filler betting keeps the record internally consistent. The fixture
    // test intentionally does not compare these actions to the published ones.
    record.events = {
        Action{ActionKind::raise_to, 4000},
        Action{ActionKind::call},
        Action{ActionKind::call},
        parse_card("Jc"), parse_card("3d"), parse_card("5c"),
        Action{ActionKind::check}, Action{ActionKind::check}, Action{ActionKind::check},
        parse_card("4h"),
        Action{ActionKind::check}, Action{ActionKind::check}, Action{ActionKind::check},
        parse_card("Jh"),
        Action{ActionKind::check}, Action{ActionKind::check}, Action{ActionKind::check},
    };

    const PhhHistoryCodec codec;
    const std::string text = codec.encode(record);
    require(text.find("variant = \"NT\"\n") != std::string::npos, "fixture variant wrong");
    require(text.find("antes = [500, 500, 500]\n") != std::string::npos, "fixture antes wrong");
    require(text.find("blinds_or_straddles = [1000, 2000, 0]\n") != std::string::npos,
            "fixture standard blind order wrong");
    require(text.find("min_bet = 2000\n") != std::string::npos, "fixture min_bet wrong");
    require(text.find("starting_stacks = [1125600, 2000000, 553500]\n") != std::string::npos,
            "fixture starting stacks wrong");
    require(text.find("_holdemai_seats = [0, 1, 2]\n") != std::string::npos,
            "fixture positional order wrong");
    require(text.find(action("d dh p1 Ac2d")) != std::string::npos, "fixture Ivey hole cards wrong");
    require(text.find(action("d dh p3 7h6h")) != std::string::npos, "fixture Dwan hole cards wrong");
    require(text.find(action("d db Jc3d5c")) != std::string::npos, "fixture flop group wrong");
    require(text.find(action("d db 4h")) != std::string::npos, "fixture turn group wrong");
    require(text.find(action("d db Jh")) != std::string::npos, "fixture river group wrong");
    require(text.find(action("d db Jc3d5c")) < text.find(action("d db 4h")), "fixture turn before flop");
    require(text.find(action("d db 4h")) < text.find(action("d db Jh")), "fixture river before turn");

    const std::string published(kPublishedDwanIvey);
    for (const auto* line : {"variant = \"NT\"", "antes = [500, 500, 500]",
                             "blinds_or_straddles = [1000, 2000, 0]", "min_bet = 2000",
                             "starting_stacks = [1125600, 2000000, 553500]"}) {
        require(published.find(line) != std::string::npos, "published fixture lost a standard field");
        require(text.find(line) != std::string::npos, "encoded fixture lost a standard field");
    }
    for (const auto* group : {"\"d db Jc3d5c\"", "\"d db 4h\"", "\"d db Jh\"",
                              "\"d dh p1 Ac2d\"", "\"d dh p3 7h6h\""}) {
        require(published.find(group) != std::string::npos, "published fixture lost a supported line");
        require(text.find(group) != std::string::npos, "encoded fixture lost a supported line");
    }
    require(published.find("????") != std::string::npos, "fixture source no longer contains unknown holes");
    require(text.find("????") == std::string::npos, "unknown hole cards were emitted");
    require(text.find(" sm ") == std::string::npos, "show/muck lines were emitted");

    // Normalize a local copy of the published fixture and actually decode it.
    // Excluded lines are exactly: `d dh p2 ????` is replaced with `d dh p2 QcQd`,
    // and the `p1 sm Ac2d` / `p3 sm 7h6h` show lines are removed. All other
    // published standard fields, hole cards, actions, and board groups are kept;
    // private `_holdemai_*` fields supply the deck and internal mapping.
    std::string normalized(kPublishedDwanIvey);
    normalized = replace_line(normalized, "\"d dh p2 ????\"", "  \"d dh p2 QcQd\",");
    normalized = remove_line(normalized, "\"p1 sm Ac2d\"");
    normalized = remove_line(normalized, "\"p3 sm 7h6h\"");
    const auto fixture_deck = deck_with_prefix({"Ac", "Qc", "7h", "2d", "Qd", "6h",
                                                "Jc", "3d", "5c", "4h", "Jh"});
    const std::vector<std::string> fixture_kinds = {
        "raise_to", "raise_to", "fold", "call",
        "card", "card", "card", "raise_to", "call",
        "card", "raise_to", "raise_to", "raise_to", "call",
        "card"};
    normalized += "_holdemai_rules_version = \"dwan-ivey\"\n";
    normalized += "_holdemai_hand_id = 1\n";
    normalized += "_holdemai_button = 2\n";
    normalized += "_holdemai_player_ids = [1, 2, 3]\n";
    normalized += "_holdemai_seats = [0, 1, 2]\n";
    normalized += "_holdemai_player_order = [0, 1, 2]\n";
    normalized += "_holdemai_stakes = [1000, 2000, 500]\n";
    normalized += "_holdemai_ante_kind = 1\n";
    normalized += "_holdemai_blinds_present = true\n";
    normalized += "_holdemai_blinds = [0, 1]\n";
    normalized += deck_line(fixture_deck) + "\n";
    normalized += event_kinds_line(fixture_kinds) + "\n";

    const HandRecord fixture = codec.decode(normalized);
    require(fixture.setup.players.size() == 3, "published fixture player count wrong");
    require(fixture.setup.players[0].player == 1 && fixture.setup.players[0].seat == 0 &&
                fixture.setup.players[0].stack == 1125600 &&
                fixture.setup.players[1].player == 2 && fixture.setup.players[1].seat == 1 &&
                fixture.setup.players[1].stack == 2000000 &&
                fixture.setup.players[2].player == 3 && fixture.setup.players[2].seat == 2 &&
                fixture.setup.players[2].stack == 553500,
            "published fixture setup players wrong");
    require(fixture.setup.stakes.small_blind == 1000 && fixture.setup.stakes.big_blind == 2000 &&
                fixture.setup.stakes.ante == 500 && fixture.setup.stakes.ante_kind == AnteKind::per_player,
            "published fixture stakes wrong");
    require(fixture.setup.button == 2, "published fixture button wrong");
    require(fixture.setup.blinds && fixture.setup.blinds->small_blind == 0 &&
                fixture.setup.blinds->big_blind == 1,
            "published fixture blinds wrong");
    require(!fixture.result.has_value(), "published fixture unexpectedly has a result");

    std::vector<std::pair<std::size_t, Card>> board_positions;
    for (std::size_t i = 0; i < fixture.events.size(); ++i)
        if (const auto* card = std::get_if<Card>(&fixture.events[i]))
            board_positions.push_back({i, *card});
    require(board_positions.size() == 5, "published fixture board count wrong");
    const std::vector<std::size_t> expected_positions{4, 5, 6, 9, 14};
    const std::vector<Card> expected_board{parse_card("Jc"), parse_card("3d"), parse_card("5c"),
                                           parse_card("4h"), parse_card("Jh")};
    for (std::size_t i = 0; i < board_positions.size(); ++i) {
        require(board_positions[i].first == expected_positions[i] &&
                    board_positions[i].second == expected_board[i],
                "published fixture board grouping wrong");
    }

    const std::string reencoded = codec.encode(fixture);
    for (const auto* line : {"variant = \"NT\"", "antes = [500, 500, 500]",
                             "blinds_or_straddles = [1000, 2000, 0]", "min_bet = 2000",
                             "starting_stacks = [1125600, 2000000, 553500]"}) {
        require(reencoded.find(line) != std::string::npos,
                "re-encoded published fixture lost a standard field");
    }
    for (const auto* group : {"\"d db Jc3d5c\"", "\"d db 4h\"", "\"d db Jh\"",
                              "\"d dh p1 Ac2d\"", "\"d dh p3 7h6h\""}) {
        require(reencoded.find(group) != std::string::npos,
                "re-encoded published fixture lost a supported line");
    }
    require(reencoded.find("????") == std::string::npos, "normalized fixture still emitted unknown holes");
    require(reencoded.find(" sm ") == std::string::npos, "normalized fixture emitted show/muck lines");
}

} // namespace

int main() {
    try {
        test_three_handed_fixture();
        test_heads_up_fixture();
        test_dead_small_blind();
        test_dead_button();
        test_ante_arrays();
        test_no_result_round_trip();
        test_id_boundaries();
        test_rejections();
        test_optional_fields();
        test_permuted_player_order();
        test_blind_all_in_chance_node();
        test_published_dwan_ivey_fixture();
        std::cout << "All PHH history tests passed.\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
