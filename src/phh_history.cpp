#include "holdem/phh_history.hpp"

#include "holdem/types.hpp"

#include <algorithm>
#include <array>
#include <charconv>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <limits>
#include <map>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace holdem {
namespace {

constexpr unsigned kSeatCount = 256;
constexpr std::size_t kMaxPlayers = 23; // 2 * N + 5 <= 52.
constexpr std::string_view kRanks = "23456789TJQKA";
constexpr std::string_view kSuits = "cdhs";

[[noreturn]] void fail(const std::string& message) {
    throw std::invalid_argument("PHH: " + message);
}

// ---------------------------------------------------------------------------
// Minimal strict TOML value model and parser.
// ---------------------------------------------------------------------------

struct Value {
    enum class Type { string, integer, floating, boolean, array, table, datetime };
    Type type = Type::string;
    std::string text;
    std::int64_t integer = 0;
    double floating = 0;
    bool boolean = false;
    std::vector<Value> array;
    std::map<std::string, Value> table;
};

bool is_digit(char c) { return c >= '0' && c <= '9'; }

bool is_integer_token(const std::string& token) {
    std::size_t i = 0;
    if (i < token.size() && (token[i] == '+' || token[i] == '-')) ++i;
    if (i == token.size()) return false;
    bool any = false;
    bool previous_digit = false;
    for (; i < token.size(); ++i) {
        const char c = token[i];
        if (is_digit(c)) {
            any = true;
            previous_digit = true;
        } else if (c == '_') {
            if (!previous_digit) return false;
            previous_digit = false;
        } else {
            return false;
        }
    }
    if (!any || !previous_digit) return false;
    // TOML forbids leading zeroes in decimal integers.
    std::size_t first = (token[0] == '+' || token[0] == '-') ? 1 : 0;
    if (first < token.size() && token[first] == '0' && token.size() - first > 1) return false;
    return true;
}

bool is_float_token(const std::string& token) {
    std::size_t i = 0;
    if (i < token.size() && (token[i] == '+' || token[i] == '-')) ++i;
    const auto rest = std::string_view(token).substr(i);
    if (rest == "inf" || rest == "nan") return true;
    bool before_dot = false;
    bool after_dot = false;
    bool exponent_digits = false;
    bool has_dot = false;
    bool has_exponent = false;
    bool previous_digit = false;
    for (; i < token.size(); ++i) {
        const char c = token[i];
        if (is_digit(c)) {
            if (has_exponent) exponent_digits = true;
            else if (has_dot) after_dot = true;
            else before_dot = true;
            previous_digit = true;
        } else if (c == '_') {
            if (!previous_digit) return false;
            previous_digit = false;
        } else if (c == '.') {
            if (has_dot || has_exponent || !before_dot) return false;
            has_dot = true;
            previous_digit = false;
        } else if (c == 'e' || c == 'E') {
            if (has_exponent || !before_dot) return false;
            has_exponent = true;
            if (i + 1 < token.size() && (token[i + 1] == '+' || token[i + 1] == '-')) ++i;
            previous_digit = false;
        } else {
            return false;
        }
    }
    if (!previous_digit) return false;
    if (has_exponent) return exponent_digits;
    if (has_dot) return after_dot;
    return false;
}

bool is_date_part(std::string_view text) {
    if (text.size() != 10) return false;
    for (std::size_t i = 0; i < text.size(); ++i) {
        if (i == 4 || i == 7) {
            if (text[i] != '-') return false;
        } else if (!is_digit(text[i])) {
            return false;
        }
    }
    return true;
}

bool is_time_part(std::string_view text) {
    if (text.size() < 8) return false;
    for (std::size_t i = 0; i < 8; ++i) {
        if (i == 2 || i == 5) {
            if (text[i] != ':') return false;
        } else if (!is_digit(text[i])) {
            return false;
        }
    }
    std::size_t i = 8;
    if (i < text.size() && text[i] == '.') {
        ++i;
        const std::size_t start = i;
        while (i < text.size() && is_digit(text[i])) ++i;
        if (i == start) return false;
    }
    if (i == text.size()) return true;
    if (text[i] == 'Z' || text[i] == 'z') return i + 1 == text.size();
    if (text[i] == '+' || text[i] == '-') {
        if (text.size() - i != 6) return false;
        return is_digit(text[i + 1]) && is_digit(text[i + 2]) && text[i + 3] == ':' &&
               is_digit(text[i + 4]) && is_digit(text[i + 5]);
    }
    return false;
}

bool is_datetime_token(const std::string& token) {
    if (is_date_part(token) || is_time_part(token)) return true;
    if (token.size() > 11 && (token[10] == 'T' || token[10] == 't'))
        return is_date_part(std::string_view(token).substr(0, 10)) &&
               is_time_part(std::string_view(token).substr(11));
    return false;
}

std::int64_t parse_integer_token(const std::string& token) {
    std::string cleaned;
    cleaned.reserve(token.size());
    for (const char c : token)
        if (c != '_') cleaned.push_back(c);
    if (!cleaned.empty() && cleaned.front() == '+') cleaned.erase(cleaned.begin());
    std::int64_t value = 0;
    const auto* begin = cleaned.data();
    const auto* end = cleaned.data() + cleaned.size();
    const auto result = std::from_chars(begin, end, value);
    if (result.ec == std::errc::result_out_of_range)
        throw std::overflow_error("PHH: integer literal out of signed 64-bit range");
    if (result.ec != std::errc() || result.ptr != end) fail("malformed integer");
    return value;
}

class TomlParser {
public:
    explicit TomlParser(std::string_view text) : text_(text) {}

    std::map<std::string, Value> parse() {
        std::map<std::string, Value> root;
        for (;;) {
            skip_ws_comments();
            if (at_end()) break;
            if (peek() == '[') fail("table headers are not supported");
            auto key = parse_key();
            skip_inline_ws();
            expect('=');
            skip_inline_ws();
            auto value = parse_value();
            skip_inline_ws();
            if (!at_end() && peek() != '#' && peek() != '\n' && peek() != '\r')
                fail("trailing data after value");
            if (!root.emplace(std::move(key), std::move(value)).second)
                fail("duplicate field");
        }
        return root;
    }

private:
    std::string_view text_;
    std::size_t pos_ = 0;

    bool at_end() const { return pos_ >= text_.size(); }
    char peek() const { return text_[pos_]; }
    char get() { return text_[pos_++]; }

    void expect(char c) {
        if (at_end() || peek() != c) fail(std::string("expected '") + c + "'");
        ++pos_;
    }

    void skip_inline_ws() {
        while (!at_end() && (peek() == ' ' || peek() == '\t')) ++pos_;
    }

    void skip_comment() {
        while (!at_end() && peek() != '\n' && peek() != '\r') ++pos_;
    }

    void skip_ws_comments() {
        for (;;) {
            while (!at_end() && (peek() == ' ' || peek() == '\t' || peek() == '\n' || peek() == '\r'))
                ++pos_;
            if (!at_end() && peek() == '#') {
                skip_comment();
                continue;
            }
            break;
        }
    }

    std::string parse_key() {
        std::string key;
        while (!at_end()) {
            const char c = peek();
            if ((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || is_digit(c) || c == '_' || c == '-') {
                key.push_back(c);
                ++pos_;
            } else {
                break;
            }
        }
        if (key.empty()) fail("invalid or quoted key");
        return key;
    }

    void append_utf8(std::string& out, std::uint32_t code) {
        if (code > 0x10FFFF || (code >= 0xD800 && code <= 0xDFFF)) fail("invalid unicode escape");
        if (code < 0x80) {
            out.push_back(static_cast<char>(code));
        } else if (code < 0x800) {
            out.push_back(static_cast<char>(0xC0 | (code >> 6)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else if (code < 0x10000) {
            out.push_back(static_cast<char>(0xE0 | (code >> 12)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        } else {
            out.push_back(static_cast<char>(0xF0 | (code >> 18)));
            out.push_back(static_cast<char>(0x80 | ((code >> 12) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(static_cast<char>(0x80 | (code & 0x3F)));
        }
    }

    std::string parse_basic_string() {
        expect('"');
        std::string out;
        while (!at_end()) {
            const char c = get();
            if (c == '"') return out;
            if (c == '\\') {
                if (at_end()) fail("unterminated escape");
                const char escape = get();
                switch (escape) {
                case 'b': out.push_back('\b'); break;
                case 't': out.push_back('\t'); break;
                case 'n': out.push_back('\n'); break;
                case 'f': out.push_back('\f'); break;
                case 'r': out.push_back('\r'); break;
                case '"': out.push_back('"'); break;
                case '\\': out.push_back('\\'); break;
                case 'u': {
                    std::uint32_t code = 0;
                    for (int i = 0; i < 4; ++i) {
                        if (at_end()) fail("truncated unicode escape");
                        const char h = get();
                        code <<= 4;
                        if (h >= '0' && h <= '9') code |= static_cast<std::uint32_t>(h - '0');
                        else if (h >= 'a' && h <= 'f') code |= static_cast<std::uint32_t>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') code |= static_cast<std::uint32_t>(h - 'A' + 10);
                        else fail("invalid unicode escape");
                    }
                    append_utf8(out, code);
                    break;
                }
                case 'U': {
                    std::uint32_t code = 0;
                    for (int i = 0; i < 8; ++i) {
                        if (at_end()) fail("truncated unicode escape");
                        const char h = get();
                        code <<= 4;
                        if (h >= '0' && h <= '9') code |= static_cast<std::uint32_t>(h - '0');
                        else if (h >= 'a' && h <= 'f') code |= static_cast<std::uint32_t>(h - 'a' + 10);
                        else if (h >= 'A' && h <= 'F') code |= static_cast<std::uint32_t>(h - 'A' + 10);
                        else fail("invalid unicode escape");
                    }
                    append_utf8(out, code);
                    break;
                }
                default: fail("unsupported escape sequence");
                }
                continue;
            }
            const unsigned char byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte == 0x7F) fail("control character in string");
            out.push_back(c);
        }
        fail("unterminated string");
    }

    std::string parse_literal_string() {
        expect('\'');
        std::string out;
        while (!at_end()) {
            const char c = get();
            if (c == '\'') return out;
            const unsigned char byte = static_cast<unsigned char>(c);
            if (byte < 0x20 && byte != '\t') fail("control character in literal string");
            out.push_back(c);
        }
        fail("unterminated literal string");
    }

    Value parse_array() {
        expect('[');
        Value value;
        value.type = Value::Type::array;
        for (;;) {
            skip_ws_comments();
            if (at_end()) fail("unterminated array");
            if (peek() == ']') {
                get();
                return value;
            }
            value.array.push_back(parse_value());
            skip_ws_comments();
            if (at_end()) fail("unterminated array");
            if (peek() == ',') {
                ++pos_;
                continue;
            }
            if (peek() == ']') {
                get();
                return value;
            }
            fail("expected ',' or ']' in array");
        }
    }

    Value parse_inline_table() {
        expect('{');
        Value value;
        value.type = Value::Type::table;
        skip_inline_ws();
        if (!at_end() && peek() == '}') {
            get();
            return value;
        }
        for (;;) {
            skip_inline_ws();
            if (at_end() || peek() == '\n' || peek() == '\r') fail("newline in inline table");
            auto key = parse_key();
            skip_inline_ws();
            expect('=');
            skip_inline_ws();
            auto item = parse_value();
            if (!value.table.emplace(std::move(key), std::move(item)).second)
                fail("duplicate inline-table field");
            skip_inline_ws();
            if (at_end()) fail("unterminated inline table");
            if (peek() == ',') {
                ++pos_;
                skip_inline_ws();
                if (!at_end() && peek() == '}') {
                    get();
                    return value;
                }
                continue;
            }
            if (peek() == '}') {
                get();
                return value;
            }
            fail("expected ',' or '}' in inline table");
        }
    }

    Value parse_bare() {
        const std::size_t start = pos_;
        while (!at_end()) {
            const char c = peek();
            if (c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == ',' || c == ']' || c == '}' ||
                c == '#')
                break;
            ++pos_;
        }
        if (pos_ == start) fail("expected value");
        const std::string token(text_.substr(start, pos_ - start));
        if (token == "true" || token == "false") {
            Value value;
            value.type = Value::Type::boolean;
            value.boolean = token == "true";
            return value;
        }
        if (is_integer_token(token)) {
            Value value;
            value.type = Value::Type::integer;
            value.integer = parse_integer_token(token);
            return value;
        }
        if (is_float_token(token)) {
            std::string cleaned;
            for (const char c : token)
                if (c != '_') cleaned.push_back(c);
            Value value;
            value.type = Value::Type::floating;
            value.floating = std::strtod(cleaned.c_str(), nullptr);
            return value;
        }
        if (is_datetime_token(token)) {
            // TOML also permits a space between a local date and a local time.
            if (is_date_part(token)) {
                std::size_t probe = pos_;
                while (probe < text_.size() && (text_[probe] == ' ' || text_[probe] == '\t')) ++probe;
                if (probe > pos_) {
                    std::size_t end = probe;
                    while (end < text_.size()) {
                        const char next = text_[end];
                        if (next == ' ' || next == '\t' || next == '\n' || next == '\r' ||
                            next == ',' || next == ']' || next == '}' || next == '#')
                            break;
                        ++end;
                    }
                    if (end > probe && is_time_part(text_.substr(probe, end - probe))) {
                        Value value;
                        value.type = Value::Type::datetime;
                        value.text = token + "T" + std::string(text_.substr(probe, end - probe));
                        pos_ = end;
                        return value;
                    }
                }
            }
            Value value;
            value.type = Value::Type::datetime;
            value.text = token;
            return value;
        }
        if (token == "null") fail("TOML null is not supported");
        fail("invalid TOML value '" + token + "'");
    }

    Value parse_value() {
        skip_inline_ws();
        if (at_end()) fail("expected value");
        const char c = peek();
        if (c == '"') {
            Value value;
            value.type = Value::Type::string;
            value.text = parse_basic_string();
            return value;
        }
        if (c == '\'') {
            Value value;
            value.type = Value::Type::string;
            value.text = parse_literal_string();
            return value;
        }
        if (c == '[') return parse_array();
        if (c == '{') return parse_inline_table();
        return parse_bare();
    }
};

const Value& require_field(const std::map<std::string, Value>& table, std::string_view name) {
    const auto it = table.find(std::string(name));
    if (it == table.end()) fail("missing field " + std::string(name));
    return it->second;
}

bool has_field(const std::map<std::string, Value>& table, std::string_view name) {
    return table.find(std::string(name)) != table.end();
}

const std::string& require_string(const Value& value, std::string_view name) {
    if (value.type != Value::Type::string) fail("field " + std::string(name) + " must be a string");
    return value.text;
}

std::int64_t require_integer(const Value& value, std::string_view name) {
    if (value.type != Value::Type::integer)
        fail("field " + std::string(name) + " must be a signed 64-bit integer");
    return value.integer;
}

bool require_boolean(const Value& value, std::string_view name) {
    if (value.type != Value::Type::boolean)
        fail("field " + std::string(name) + " must be a boolean");
    return value.boolean;
}

const std::vector<Value>& require_array(const Value& value, std::string_view name) {
    if (value.type != Value::Type::array)
        fail("field " + std::string(name) + " must be an array");
    return value.array;
}

const std::map<std::string, Value>& require_table(const Value& value, std::string_view name) {
    if (value.type != Value::Type::table)
        fail("field " + std::string(name) + " must be an inline table");
    return value.table;
}

std::int64_t require_nonnegative(const Value& value, std::string_view name) {
    const auto number = require_integer(value, name);
    if (number < 0) fail("field " + std::string(name) + " must be nonnegative");
    return number;
}

// Optional numeric fields may be integer or float per PHH.
bool is_numeric(const Value& value) {
    return value.type == Value::Type::integer || value.type == Value::Type::floating;
}

bool numeric_is_nonnegative(const Value& value) {
    if (value.type == Value::Type::integer) return value.integer >= 0;
    if (value.type == Value::Type::floating)
        return std::isfinite(value.floating) && value.floating >= 0;
    return false;
}

bool numeric_equals_integer(const Value& value, std::int64_t expected) {
    if (value.type == Value::Type::integer) return value.integer == expected;
    if (value.type == Value::Type::floating)
        return std::isfinite(value.floating) &&
               static_cast<long double>(value.floating) == static_cast<long double>(expected);
    return false;
}

// ---------------------------------------------------------------------------
// Card and player-position helpers.
// ---------------------------------------------------------------------------

Card parse_known_card(std::string_view text) {
    if (text.size() != 2) fail("card must have exactly two characters");
    if (text[0] == '?' || text[1] == '?') fail("unknown cards are not supported");
    try {
        return parse_card(text);
    } catch (const std::invalid_argument&) {
        fail("invalid card notation '" + std::string(text) + "'");
    }
}

std::vector<Seat> sorted_seats(const HandSetup& setup) {
    std::vector<Seat> seats;
    seats.reserve(setup.players.size());
    std::set<Seat> seen;
    for (const auto& player : setup.players) {
        if (!seen.insert(player.seat).second) fail("duplicate player seat");
        seats.push_back(player.seat);
    }
    std::sort(seats.begin(), seats.end());
    return seats;
}

bool contains_seat(const std::vector<Seat>& seats, Seat seat) {
    return std::find(seats.begin(), seats.end(), seat) != seats.end();
}

std::optional<Seat> next_seat_after(const std::vector<Seat>& seats, Seat from) {
    std::optional<Seat> best;
    unsigned best_distance = kSeatCount + 1;
    for (const auto seat : seats) {
        unsigned distance = (static_cast<unsigned>(seat) + kSeatCount - from) % kSeatCount;
        if (distance == 0) distance = kSeatCount;
        if (distance < best_distance) {
            best_distance = distance;
            best = seat;
        }
    }
    return best;
}

std::vector<Seat> rotate_from(const std::vector<Seat>& sorted, Seat first) {
    const auto it = std::find(sorted.begin(), sorted.end(), first);
    if (it == sorted.end()) fail("first seat is not live");
    const std::size_t start = static_cast<std::size_t>(it - sorted.begin());
    std::vector<Seat> order;
    order.reserve(sorted.size());
    for (std::size_t i = 0; i < sorted.size(); ++i)
        order.push_back(sorted[(start + i) % sorted.size()]);
    return order;
}

// PHH positional order: start at the first live seat clockwise from the button,
// wrap clockwise, and end at the last live seat before the button (the button
// itself when it is live).
std::vector<Seat> phh_order(const std::vector<Seat>& sorted, Seat button) {
    const auto it = std::upper_bound(sorted.begin(), sorted.end(), button);
    std::size_t start = static_cast<std::size_t>(it - sorted.begin());
    if (start == sorted.size()) start = 0;
    std::vector<Seat> order;
    order.reserve(sorted.size());
    for (std::size_t i = 0; i < sorted.size(); ++i)
        order.push_back(sorted[(start + i) % sorted.size()]);
    return order;
}

BlindPositions resolve_blinds(const HandSetup& setup, const std::vector<Seat>& live) {
    if (setup.blinds) {
        const auto& blinds = *setup.blinds;
        if (!contains_seat(live, blinds.big_blind)) fail("big blind is not a live player");
        if (blinds.small_blind &&
            (!contains_seat(live, *blinds.small_blind) || *blinds.small_blind == blinds.big_blind))
            fail("invalid small blind");
        return blinds;
    }
    BlindPositions blinds{};
    if (live.size() == 2 && contains_seat(live, setup.button)) {
        blinds.small_blind = setup.button;
        const auto big = next_seat_after(live, setup.button);
        if (!big) fail("cannot derive heads-up blinds");
        blinds.big_blind = *big;
        return blinds;
    }
    const auto small = next_seat_after(live, setup.button);
    if (!small) fail("cannot derive small blind");
    const auto big = next_seat_after(live, *small);
    if (!big || *big == *small) fail("cannot derive big blind");
    blinds.small_blind = *small;
    blinds.big_blind = *big;
    return blinds;
}

std::vector<Seat> dealing_order(const HandSetup& setup, const std::vector<Seat>& sorted, const std::vector<Seat>& live) {
    std::optional<Seat> first;
    if (live.size() == 2 && contains_seat(live, setup.button))
        first = setup.button;
    else
        first = next_seat_after(live, setup.button);
    if (!first) fail("cannot determine the first seat to deal");
    return rotate_from(sorted, *first);
}

std::size_t index_in_order(const std::vector<Seat>& order, Seat seat) {
    const auto it = std::find(order.begin(), order.end(), seat);
    if (it == order.end()) fail("seat is not in the PHH player order");
    return static_cast<std::size_t>(it - order.begin());
}

std::array<Card, 2> derived_hole_cards(const std::vector<Seat>& deal_order, const std::array<Card, 52>& deck, Seat seat) {
    const auto it = std::find(deal_order.begin(), deal_order.end(), seat);
    if (it == deal_order.end()) fail("seat is not in the dealing order");
    const std::size_t index = static_cast<std::size_t>(it - deal_order.begin());
    return {deck[index], deck[deal_order.size() + index]};
}

std::vector<Chips> standard_antes(const HandSetup& setup, const BlindPositions& blinds,
                                  const std::vector<Seat>& order) {
    std::vector<Chips> antes(order.size(), 0);
    switch (setup.stakes.ante_kind) {
    case AnteKind::none:
        break;
    case AnteKind::per_player:
        std::fill(antes.begin(), antes.end(), setup.stakes.ante);
        break;
    case AnteKind::big_blind:
        antes[index_in_order(order, blinds.big_blind)] = setup.stakes.ante;
        break;
    }
    if (order.size() == 2) std::reverse(antes.begin(), antes.end());
    return antes;
}

std::vector<Chips> standard_blinds(const HandSetup& setup, const BlindPositions& blinds,
                                   const std::vector<Seat>& order) {
    std::vector<Chips> values(order.size(), 0);
    if (blinds.small_blind) values[index_in_order(order, *blinds.small_blind)] = setup.stakes.small_blind;
    values[index_in_order(order, blinds.big_blind)] = setup.stakes.big_blind;
    if (order.size() == 2) std::reverse(values.begin(), values.end());
    return values;
}

// ---------------------------------------------------------------------------
// Betting replay: derives the actor of each Action exactly as the documented
// engine rules do, without depending on the concrete engine implementation.
// ---------------------------------------------------------------------------

struct TrackedPlayer {
    PlayerId player = 0;
    Seat seat = 0;
    Chips stack = 0;
    Chips street = 0;
    Chips wagered = 0;
    Chips ante = 0;
    bool folded = false;
    std::uint64_t last_action_seq = 0;
};

class BettingTracker {
public:
    BettingTracker(const HandSetup& setup, const BlindPositions& blinds)
        : stakes_(setup.stakes), button_(setup.button), blinds_(blinds) {
        players_.reserve(setup.players.size());
        for (const auto& player : setup.players)
            players_.push_back({player.player, player.seat, player.stack, 0, 0, 0, false, 0});

        switch (stakes_.ante_kind) {
        case AnteKind::none:
            break;
        case AnteKind::per_player:
            for (auto& player : players_) post(player, stakes_.ante, false);
            break;
        case AnteKind::big_blind:
            post(players_[index_of_seat(blinds_.big_blind)], stakes_.ante, false);
            break;
        }

        if (blinds_.small_blind) post(players_[index_of_seat(*blinds_.small_blind)], stakes_.small_blind, true);
        post(players_[index_of_seat(blinds_.big_blind)], stakes_.big_blind, true);

        Chips highest_street = 0;
        for (auto& player : players_) {
            player.last_action_seq = 0;
            highest_street = std::max(highest_street, player.street);
        }
        current_bet_ = std::max(highest_street, stakes_.big_blind);
        last_full_bet_ = stakes_.big_blind;
        raise_increment_ = stakes_.big_blind;
        last_full_raise_seq_ = 0;
        action_seq_ = 0;
        pending_.assign(players_.size(), false);
        for (std::size_t i = 0; i < players_.size(); ++i) pending_[i] = is_active(players_[i]);
        actor_ = next_pending_after(blinds_.big_blind);
        // Mirror HoldemHandEngine::start(): with at most one active player and
        // nothing owed, there is no betting decision; deal straight to a chance
        // node (for example a blind all-in with one opponent left to call).
        if (actor_ && active_count() <= 1) {
            const auto index = index_of_seat(*actor_);
            const Chips owed = current_bet_ > players_[index].street
                                   ? current_bet_ - players_[index].street
                                   : 0;
            if (owed == 0) {
                std::fill(pending_.begin(), pending_.end(), false);
                actor_.reset();
            }
        }
    }

    std::optional<Seat> actor() const { return actor_; }

    void on_action(const Action& action) {
        if (terminal_ || !actor_) fail("action when no player is acting");
        const std::size_t index = index_of_seat(*actor_);
        auto& player = players_[index];
        const Chips owed = current_bet_ > player.street ? current_bet_ - player.street : 0;

        Chips paid = 0;
        switch (action.kind) {
        case ActionKind::fold:
            if (action.raise_to != 0) fail("fold must not carry an amount");
            break;
        case ActionKind::check:
            if (action.raise_to != 0 || owed != 0) fail("illegal check");
            break;
        case ActionKind::call:
            if (action.raise_to != 0 || owed <= 0) fail("illegal call");
            paid = std::min(owed, player.stack);
            break;
        case ActionKind::raise_to:
            paid = validate_raise(index, player, action.raise_to);
            break;
        }

        if (action.kind == ActionKind::fold) player.folded = true;
        if (paid > 0) {
            player.stack = checked_subtract(player.stack, paid);
            player.street = checked_add(player.street, paid);
            player.wagered = checked_add(player.wagered, paid);
        }
        ++action_seq_;
        player.last_action_seq = action_seq_;
        pending_[index] = false;

        if (action.kind == ActionKind::fold) {
            if (live_count() == 1) {
                terminal_ = true;
                actor_.reset();
                return;
            }
        } else if (action.kind == ActionKind::raise_to) {
            const Chips previous_bet = current_bet_;
            const Chips raise_size = action.raise_to - previous_bet;
            if (raise_size >= raise_increment_) {
                raise_increment_ = raise_size;
                last_full_bet_ = action.raise_to;
                last_full_raise_seq_ = action_seq_;
            } else if (action.raise_to - last_full_bet_ >= raise_increment_) {
                last_full_bet_ = action.raise_to;
                last_full_raise_seq_ = action_seq_;
            }
            current_bet_ = action.raise_to;
            for (std::size_t other = 0; other < players_.size(); ++other)
                if (other != index && is_active(players_[other])) pending_[other] = true;
        }

        const auto next = next_pending_after(player.seat);
        if (!next) {
            actor_.reset();
            if (board_size_ == 5) terminal_ = true;
            return;
        }
        actor_ = next;
    }

    void on_card(Card) {
        if (terminal_) fail("card after the hand ended");
        if (actor_) fail("board card while a player must act");
        if (live_count() <= 1) fail("board card with fewer than two live players");
        if (board_size_ >= 5) fail("more than five board cards");
        ++board_size_;
        if (board_size_ == 3 || board_size_ == 4 || board_size_ == 5) {
            for (auto& player : players_) {
                player.street = 0;
                player.last_action_seq = 0;
            }
            pending_.assign(players_.size(), false);
            current_bet_ = 0;
            last_full_bet_ = 0;
            raise_increment_ = stakes_.big_blind;
            last_full_raise_seq_ = 0;
            action_seq_ = 0;
            actor_.reset();
            if (active_count() >= 2) {
                for (std::size_t i = 0; i < players_.size(); ++i) pending_[i] = is_active(players_[i]);
                actor_ = next_pending_after(button_);
            }
            if (board_size_ == 5 && !actor_) terminal_ = true;
        }
    }

private:
    Stakes stakes_;
    Seat button_;
    BlindPositions blinds_;
    std::vector<TrackedPlayer> players_;
    Chips current_bet_ = 0;
    Chips last_full_bet_ = 0;
    Chips raise_increment_ = 0;
    std::uint64_t last_full_raise_seq_ = 0;
    std::uint64_t action_seq_ = 0;
    std::vector<bool> pending_;
    std::optional<Seat> actor_;
    std::size_t board_size_ = 0;
    bool terminal_ = false;

    static bool is_active(const TrackedPlayer& player) { return !player.folded && player.stack > 0; }

    std::size_t live_count() const {
        std::size_t count = 0;
        for (const auto& player : players_)
            if (!player.folded) ++count;
        return count;
    }

    std::size_t active_count() const {
        std::size_t count = 0;
        for (const auto& player : players_)
            if (is_active(player)) ++count;
        return count;
    }

    std::size_t index_of_seat(Seat seat) const {
        for (std::size_t i = 0; i < players_.size(); ++i)
            if (players_[i].seat == seat) return i;
        fail("unknown seat in betting replay");
    }

    std::optional<Seat> next_pending_after(Seat from) const {
        std::optional<Seat> best;
        unsigned best_distance = kSeatCount + 1;
        for (std::size_t i = 0; i < players_.size(); ++i) {
            if (!pending_[i]) continue;
            unsigned distance = (static_cast<unsigned>(players_[i].seat) + kSeatCount - from) % kSeatCount;
            if (distance == 0) distance = kSeatCount;
            if (distance < best_distance) {
                best_distance = distance;
                best = players_[i].seat;
            }
        }
        return best;
    }

    bool can_raise_for(std::size_t index) const {
        const auto& player = players_[index];
        if (player.folded || player.stack == 0) return false;
        if (player.last_action_seq != 0 && last_full_raise_seq_ <= player.last_action_seq) return false;
        for (std::size_t other = 0; other < players_.size(); ++other)
            if (other != index && is_active(players_[other])) return true;
        return false;
    }

    Chips validate_raise(std::size_t index, const TrackedPlayer& player, Chips raise_to) const {
        if (!can_raise_for(index)) fail("player may not raise");
        const Chips maximum_to = checked_add(player.street, player.stack);
        if (maximum_to <= current_bet_) fail("raise exceeds the remaining stack");
        const Chips minimum_to = current_bet_ < stakes_.big_blind
                                     ? stakes_.big_blind
                                     : checked_add(current_bet_, raise_increment_);
        const bool full_raise = raise_to >= minimum_to && raise_to <= maximum_to;
        const bool short_all_in = raise_to == maximum_to && maximum_to < minimum_to;
        if (raise_to <= current_bet_ || (!full_raise && !short_all_in)) fail("illegal raise amount");
        return raise_to - player.street;
    }

    void post(TrackedPlayer& player, Chips amount, bool street_wager) {
        amount = std::min(amount, player.stack);
        if (amount <= 0) return;
        player.stack = checked_subtract(player.stack, amount);
        if (street_wager) {
            player.street = checked_add(player.street, amount);
            player.wagered = checked_add(player.wagered, amount);
        } else {
            player.ante = checked_add(player.ante, amount);
        }
    }
};

// ---------------------------------------------------------------------------
// Text emission helpers.
// ---------------------------------------------------------------------------

std::string toml_string(std::string_view text) {
    std::string out = "\"";
    for (const char c : text) {
        switch (c) {
        case '"': out += "\\\""; break;
        case '\\': out += "\\\\"; break;
        case '\b': out += "\\b"; break;
        case '\t': out += "\\t"; break;
        case '\n': out += "\\n"; break;
        case '\f': out += "\\f"; break;
        case '\r': out += "\\r"; break;
        default: {
            const unsigned char byte = static_cast<unsigned char>(c);
            if (byte < 0x20 || byte == 0x7F) {
                constexpr char hex[] = "0123456789ABCDEF";
                out += "\\u00";
                out.push_back(hex[byte >> 4]);
                out.push_back(hex[byte & 0x0F]);
            } else {
                out.push_back(c);
            }
        }
        }
    }
    out.push_back('"');
    return out;
}

std::string array_of_ints(const std::vector<Chips>& values) {
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) out += ", ";
        out += std::to_string(values[i]);
    }
    out += "]";
    return out;
}

std::string array_of_strings(const std::vector<std::string>& values) {
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) out += ", ";
        out += toml_string(values[i]);
    }
    out += "]";
    return out;
}

std::string array_of_seats(const std::vector<Seat>& values) {
    std::string out = "[";
    for (std::size_t i = 0; i < values.size(); ++i) {
        if (i != 0) out += ", ";
        out += std::to_string(static_cast<unsigned>(values[i]));
    }
    out += "]";
    return out;
}

std::string action_kind_name(ActionKind kind) {
    switch (kind) {
    case ActionKind::fold: return "fold";
    case ActionKind::check: return "check";
    case ActionKind::call: return "call";
    case ActionKind::raise_to: return "raise_to";
    }
    fail("invalid action kind");
}

// ---------------------------------------------------------------------------
// Encoded-event planning.
// ---------------------------------------------------------------------------

struct PlannedEvent {
    bool is_card = false;
    Card card{};
    Action action{};
    std::size_t phh_index = 0;
};

std::vector<std::size_t> card_event_positions(const HandRecord& record) {
    std::vector<std::size_t> positions;
    for (std::size_t i = 0; i < record.events.size(); ++i)
        if (std::holds_alternative<Card>(record.events[i])) positions.push_back(i);
    return positions;
}

std::vector<PlannedEvent> plan_events(const HandRecord& record, const HandSetup& setup,
                                      const BlindPositions& blinds, const std::vector<Seat>& order,
                                      const std::array<Card, 52>& deck, const std::vector<Seat>& deal_order) {
    const auto positions = card_event_positions(record);
    if (positions.size() != 0 && positions.size() != 3 && positions.size() != 4 && positions.size() != 5)
        fail("board must contain zero, three, four, or five cards");
    if (positions.size() >= 3) {
        if (positions[1] != positions[0] + 1 || positions[2] != positions[1] + 1)
            fail("the flop cards must be dealt consecutively");
    }

    std::set<std::uint8_t> hole_ids;
    for (std::size_t i = 0; i < 2 * deal_order.size(); ++i) hole_ids.insert(card_id(deck[i]));
    std::set<std::uint8_t> board_ids;

    BettingTracker tracker(setup, blinds);
    std::vector<PlannedEvent> planned;
    planned.reserve(record.events.size());
    for (const auto& event : record.events) {
        if (const auto* card = std::get_if<Card>(&event)) {
            if (!board_ids.insert(card_id(*card)).second) fail("duplicate board card");
            if (hole_ids.count(card_id(*card)) != 0) fail("board card duplicates a hole card");
            tracker.on_card(*card);
            PlannedEvent item;
            item.is_card = true;
            item.card = *card;
            planned.push_back(item);
        } else {
            const auto& action = std::get<Action>(event);
            if (!tracker.actor()) fail("action with no acting player");
            const std::size_t phh_index = index_in_order(order, *tracker.actor());
            tracker.on_action(action);
            PlannedEvent item;
            item.is_card = false;
            item.action = action;
            item.phh_index = phh_index;
            planned.push_back(item);
        }
    }
    return planned;
}

std::string action_line(const PlannedEvent& event) {
    const std::string player = "p" + std::to_string(event.phh_index + 1);
    switch (event.action.kind) {
    case ActionKind::fold: return player + " f";
    case ActionKind::check:
    case ActionKind::call: return player + " cc";
    case ActionKind::raise_to: return player + " cbr " + std::to_string(event.action.raise_to);
    }
    fail("invalid action kind");
}

// ---------------------------------------------------------------------------
// Decode-side raw action parsing.
// ---------------------------------------------------------------------------

struct RawAction {
    enum class Kind { fold, check_call, raise_to } kind = Kind::fold;
    std::size_t phh_index = 0;
    Chips amount = 0;
};

struct RawEvent {
    bool is_card = false;
    Card card{};
    RawAction action{};
};

std::string trim(std::string_view text) {
    std::size_t begin = 0;
    std::size_t end = text.size();
    while (begin < end && std::isspace(static_cast<unsigned char>(text[begin]))) ++begin;
    while (end > begin && std::isspace(static_cast<unsigned char>(text[end - 1]))) --end;
    return std::string(text.substr(begin, end - begin));
}

std::vector<std::string> split_ws(std::string_view text) {
    std::vector<std::string> tokens;
    std::size_t i = 0;
    while (i < text.size()) {
        while (i < text.size() && std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        if (i == text.size()) break;
        const std::size_t start = i;
        while (i < text.size() && !std::isspace(static_cast<unsigned char>(text[i]))) ++i;
        tokens.emplace_back(text.substr(start, i - start));
    }
    return tokens;
}

std::size_t parse_player_token(const std::string& token) {
    if (token.size() < 2 || token[0] != 'p') fail("invalid player token '" + token + "'");
    std::size_t index = 0;
    const auto result = std::from_chars(token.data() + 1, token.data() + token.size(), index);
    if (result.ec != std::errc() || result.ptr != token.data() + token.size() || index == 0)
        fail("invalid player token '" + token + "'");
    return index - 1;
}

Chips parse_amount(const std::string& token) {
    if (token.empty()) fail("missing amount");
    for (const char c : token)
        if (!is_digit(c)) fail("invalid amount '" + token + "'");
    Chips value = 0;
    const auto result = std::from_chars(token.data(), token.data() + token.size(), value);
    if (result.ec == std::errc::result_out_of_range)
        throw std::overflow_error("PHH: action amount out of signed 64-bit range");
    if (result.ec != std::errc() || result.ptr != token.data() + token.size()) fail("invalid amount");
    if (value <= 0) fail("raise amount must be positive");
    return value;
}

std::vector<Card> parse_card_group(std::string_view text) {
    if (text.size() % 2 != 0) fail("card group has an odd length");
    std::vector<Card> cards;
    cards.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) cards.push_back(parse_known_card(text.substr(i, 2)));
    return cards;
}

struct ParsedActions {
    std::vector<std::array<Card, 2>> holes;
    std::vector<bool> hole_present;
    std::vector<RawEvent> events;
};

ParsedActions parse_actions(const std::vector<std::string>& actions, std::size_t player_count) {
    ParsedActions parsed;
    parsed.holes.resize(player_count);
    parsed.hole_present.assign(player_count, false);
    bool dealing_finished = false;
    std::size_t board_count = 0;

    for (const auto& raw : actions) {
        const std::string text = trim(raw);
        if (text.empty()) fail("empty PHH action is not supported");
        const auto tokens = split_ws(text);
        if (tokens.empty()) fail("empty PHH action is not supported");

        if (tokens[0] == "d") {
            if (tokens.size() < 3) fail("malformed dealer action");
            if (tokens[1] == "dh") {
                if (dealing_finished) fail("hole dealing must precede all other actions");
                if (tokens.size() != 4) fail("malformed hole dealing action");
                const std::size_t index = parse_player_token(tokens[2]);
                if (index >= player_count) fail("hole dealing refers to an unknown player");
                if (parsed.hole_present[index]) fail("duplicate hole dealing for a player");
                const auto cards = parse_card_group(tokens[3]);
                if (cards.size() != 2) fail("hole dealing must contain exactly two cards");
                parsed.holes[index] = {cards[0], cards[1]};
                parsed.hole_present[index] = true;
            } else if (tokens[1] == "db") {
                if (tokens.size() != 3) fail("malformed board dealing action");
                dealing_finished = true;
                const auto cards = parse_card_group(tokens[2]);
                if (cards.size() == 3) {
                    if (board_count != 0) fail("the flop must be the first board group");
                    board_count = 3;
                } else if (cards.size() == 1) {
                    if (board_count != 3 && board_count != 4) fail("turn or river dealt out of order");
                    ++board_count;
                } else {
                    fail("board group must contain one or three cards");
                }
                for (const auto card : cards) {
                    RawEvent event;
                    event.is_card = true;
                    event.card = card;
                    parsed.events.push_back(event);
                }
            } else {
                fail("unsupported dealer action '" + tokens[1] + "'");
            }
            continue;
        }

        dealing_finished = true;
        const std::size_t index = parse_player_token(tokens[0]);
        if (index >= player_count) fail("action refers to an unknown player");
        if (tokens.size() < 2) fail("missing player action");
        RawAction action;
        action.phh_index = index;
        if (tokens[1] == "f") {
            if (tokens.size() != 2) fail("malformed fold action");
            action.kind = RawAction::Kind::fold;
        } else if (tokens[1] == "cc") {
            if (tokens.size() != 2) fail("malformed check/call action");
            action.kind = RawAction::Kind::check_call;
        } else if (tokens[1] == "cbr") {
            if (tokens.size() != 3) fail("malformed raise action");
            action.kind = RawAction::Kind::raise_to;
            action.amount = parse_amount(tokens[2]);
        } else {
            fail("unsupported player action '" + tokens[1] + "'");
        }
        RawEvent event;
        event.is_card = false;
        event.action = action;
        parsed.events.push_back(event);
    }

    for (std::size_t i = 0; i < player_count; ++i)
        if (!parsed.hole_present[i]) fail("missing hole dealing for a player");
    return parsed;
}

} // namespace

// ---------------------------------------------------------------------------
// Public codec.
// ---------------------------------------------------------------------------

std::string PhhHistoryCodec::encode(const HandRecord& record) const {
    const HandSetup& setup = record.setup;
    if (!setup.deck) fail("a complete setup.deck is required for PHH encoding");
    validate(setup.stakes);
    if (setup.players.size() < 2 || setup.players.size() > kMaxPlayers)
        fail("a hand requires between two and twenty-three players");
    if (setup.players.size() * 2 + 5 > 52) fail("deck cannot supply hole cards and a board");
    validate_cards(std::span<const Card>(*setup.deck));

    const auto sorted = sorted_seats(setup);
    if (sorted.size() != setup.players.size()) fail("invalid player seats");
    std::set<PlayerId> player_ids;
    for (const auto& player : setup.players) {
        if (player.stack <= 0) fail("players require a positive stack");
        if (!player_ids.insert(player.player).second) fail("duplicate player ID");
    }
    if (setup.id > static_cast<HandId>(std::numeric_limits<std::int64_t>::max()))
        throw std::overflow_error("PHH: hand ID exceeds signed 64-bit range");
    for (const auto player : player_ids)
        if (player > static_cast<PlayerId>(std::numeric_limits<std::int64_t>::max()))
            throw std::overflow_error("PHH: player ID exceeds signed 64-bit range");

    const auto order = phh_order(sorted, setup.button);
    const auto blinds = resolve_blinds(setup, sorted);
    const auto deal_order = dealing_order(setup, sorted, sorted);

    std::vector<Chips> stacks;
    std::vector<PlayerId> ids;
    std::vector<Seat> seats = order;
    stacks.reserve(order.size());
    ids.reserve(order.size());
    for (const auto seat : order) {
        const auto it = std::find_if(setup.players.begin(), setup.players.end(),
                                     [&](const auto& player) { return player.seat == seat; });
        if (it == setup.players.end()) fail("player order contains an unknown seat");
        stacks.push_back(it->stack);
        ids.push_back(it->player);
    }

    std::map<Seat, std::size_t> phh_index_by_seat;
    for (std::size_t i = 0; i < order.size(); ++i) phh_index_by_seat.emplace(order[i], i);
    std::map<PlayerId, std::size_t> phh_index_by_player;
    for (std::size_t i = 0; i < ids.size(); ++i) phh_index_by_player.emplace(ids[i], i);

    std::vector<Chips> player_order_text;
    player_order_text.reserve(setup.players.size());
    for (const auto& player : setup.players)
        player_order_text.push_back(static_cast<Chips>(phh_index_by_seat.at(player.seat)));

    const auto anticipants = standard_antes(setup, blinds, order);
    const auto blind_amounts = standard_blinds(setup, blinds, order);
    const auto planned = plan_events(record, setup, blinds, order, *setup.deck, deal_order);

    std::vector<std::string> action_lines;
    std::vector<std::string> event_kinds;
    for (std::size_t i = 0; i < planned.size();) {
        const auto& item = planned[i];
        if (!item.is_card) {
            action_lines.push_back(action_line(item));
            event_kinds.push_back(action_kind_name(item.action.kind));
            ++i;
            continue;
        }
        const std::size_t cards_before = static_cast<std::size_t>(
            std::count_if(planned.begin(), planned.begin() + static_cast<std::ptrdiff_t>(i),
                          [](const PlannedEvent& event) { return event.is_card; }));
        if (cards_before == 0) {
            if (i + 2 >= planned.size() || !planned[i + 1].is_card || !planned[i + 2].is_card)
                fail("flop cards must be consecutive");
            const auto group = to_string(planned[i].card) + to_string(planned[i + 1].card) +
                               to_string(planned[i + 2].card);
            action_lines.push_back("d db " + group);
            event_kinds.insert(event_kinds.end(), 3, "card");
            i += 3;
        } else {
            action_lines.push_back("d db " + to_string(item.card));
            event_kinds.push_back("card");
            ++i;
        }
    }

    // Hole dealing lines are derived from the deck and are not part of events.
    std::vector<std::string> deal_lines;
    for (std::size_t i = 0; i < order.size(); ++i) {
        const auto hole = derived_hole_cards(deal_order, *setup.deck, order[i]);
        deal_lines.push_back("d dh p" + std::to_string(i + 1) + " " + to_string(hole[0]) + to_string(hole[1]));
    }

    std::vector<std::string> all_actions;
    all_actions.reserve(deal_lines.size() + action_lines.size());
    all_actions.insert(all_actions.end(), deal_lines.begin(), deal_lines.end());
    all_actions.insert(all_actions.end(), action_lines.begin(), action_lines.end());

    std::vector<std::string> deck_text;
    deck_text.reserve(52);
    for (const auto card : *setup.deck) deck_text.push_back(to_string(card));

    std::vector<Chips> blind_text = blind_amounts;
    std::string text;
    text += "variant = \"NT\"\n";
    text += "antes = " + array_of_ints(anticipants) + "\n";
    text += "blinds_or_straddles = " + array_of_ints(blind_text) + "\n";
    text += "min_bet = " + std::to_string(setup.stakes.big_blind) + "\n";
    text += "starting_stacks = " + array_of_ints(stacks) + "\n";
    text += "actions = [\n";
    for (const auto& line : all_actions) text += "  " + toml_string(line) + ",\n";
    text += "]\n";
    text += "_holdemai_rules_version = " + toml_string(record.rules_version) + "\n";
    text += "_holdemai_hand_id = " + std::to_string(setup.id) + "\n";
    text += "_holdemai_button = " + std::to_string(static_cast<unsigned>(setup.button)) + "\n";
    std::vector<Chips> id_text;
    id_text.reserve(ids.size());
    for (const auto id : ids) id_text.push_back(static_cast<Chips>(id));
    text += "_holdemai_player_ids = " + array_of_ints(id_text) + "\n";
    text += "_holdemai_seats = " + array_of_seats(seats) + "\n";
    text += "_holdemai_player_order = " + array_of_ints(player_order_text) + "\n";
    text += "_holdemai_stakes = " + array_of_ints({setup.stakes.small_blind, setup.stakes.big_blind,
                                                   setup.stakes.ante}) + "\n";
    text += "_holdemai_ante_kind = " + std::to_string(static_cast<int>(setup.stakes.ante_kind)) + "\n";
    text += "_holdemai_blinds_present = ";
    text += setup.blinds ? "true\n" : "false\n";
    if (setup.blinds) {
        const auto small = setup.blinds->small_blind
                               ? static_cast<Chips>(*setup.blinds->small_blind)
                               : static_cast<Chips>(-1);
        text += "_holdemai_blinds = " + array_of_ints({small, static_cast<Chips>(setup.blinds->big_blind)}) + "\n";
    }
    text += "_holdemai_deck = " + array_of_strings(deck_text) + "\n";
    text += "_holdemai_event_kinds = " + array_of_strings(event_kinds) + "\n";

    if (record.result) {
        std::map<PlayerId, const PlayerResult*> results;
        for (const auto& entry : record.result->players) {
            if (!player_ids.count(entry.player)) fail("result contains an unknown player");
            if (!results.emplace(entry.player, &entry).second) fail("duplicate player result");
        }
        if (results.size() != ids.size()) fail("result must contain every player exactly once");
        std::vector<Chips> result_order_text;
        result_order_text.reserve(record.result->players.size());
        for (const auto& entry : record.result->players) {
            const auto it = phh_index_by_player.find(entry.player);
            if (it == phh_index_by_player.end()) fail("result contains an unknown player");
            result_order_text.push_back(static_cast<Chips>(it->second));
        }
        text += "_holdemai_result_order = " + array_of_ints(result_order_text) + "\n";
        std::string result_text = "_holdemai_result = { players = [";
        for (std::size_t i = 0; i < ids.size(); ++i) {
            const auto it = results.find(ids[i]);
            if (it == results.end()) fail("result is missing a player");
            if (i != 0) result_text += ", ";
            result_text += "[" + std::to_string(it->second->final_stack) + ", " +
                           std::to_string(it->second->net_chips) + "]";
        }
        result_text += "], pots = [";
        for (std::size_t i = 0; i < record.result->pots.size(); ++i) {
            const auto& pot = record.result->pots[i];
            if (pot.amount <= 0) fail("pot amount must be positive");
            if (pot.eligible.empty()) fail("pot must have at least one eligible seat");
            std::set<Seat> eligible;
            for (const auto seat : pot.eligible) {
                if (!contains_seat(seats, seat)) fail("pot eligibility references an unknown seat");
                if (!eligible.insert(seat).second) fail("duplicate pot eligibility");
            }
            if (i != 0) result_text += ", ";
            result_text += "{ amount = " + std::to_string(pot.amount) + ", eligible = " +
                           array_of_seats(pot.eligible) + " }";
        }
        result_text += "] }\n";
        text += result_text;
    }
    return text;
}

HandRecord PhhHistoryCodec::decode(std::string_view input) const {
    const auto root = TomlParser(input).parse();

    static const std::set<std::string> known_fields = {
        "variant", "antes", "blinds_or_straddles", "min_bet", "starting_stacks", "actions",
        "author", "event", "url", "venue", "address", "city", "region", "postal_code", "country",
        "time", "time_zone", "time_zone_abbreviation", "day", "month", "year", "hand", "level",
        "seats", "seat_count", "table", "players", "finishing_stacks", "winnings", "currency",
        "currency_symbol", "ante_trimming_status", "starting_board_count",
        "max_completion_betting_or_raising_count", "open_pair_big_betting_status",
        "full_blind_or_straddle_status", "pot_limit_overbetting_status", "time_limit", "time_banks",
        "_holdemai_rules_version", "_holdemai_hand_id", "_holdemai_button", "_holdemai_player_ids",
        "_holdemai_seats", "_holdemai_player_order", "_holdemai_stakes", "_holdemai_ante_kind",
        "_holdemai_blinds_present", "_holdemai_blinds", "_holdemai_deck", "_holdemai_event_kinds",
        "_holdemai_result", "_holdemai_result_order"};
    for (const auto& [key, value] : root) {
        (void)value;
        if (known_fields.count(key) == 0) fail("unknown field '" + key + "'");
    }

    if (require_string(require_field(root, "variant"), "variant") != "NT")
        fail("only the NT (no-limit Texas hold'em) variant is supported");
    const std::int64_t min_bet = require_integer(require_field(root, "min_bet"), "min_bet");
    if (min_bet <= 0) fail("min_bet must be positive");

    const auto& stakes_values = require_array(require_field(root, "_holdemai_stakes"), "_holdemai_stakes");
    if (stakes_values.size() != 3) fail("_holdemai_stakes must have three entries");
    Stakes stakes;
    stakes.small_blind = require_integer(stakes_values[0], "_holdemai_stakes[0]");
    stakes.big_blind = require_integer(stakes_values[1], "_holdemai_stakes[1]");
    stakes.ante = require_integer(stakes_values[2], "_holdemai_stakes[2]");
    const std::int64_t ante_kind = require_integer(require_field(root, "_holdemai_ante_kind"), "_holdemai_ante_kind");
    if (ante_kind < 0 || ante_kind > 2) fail("_holdemai_ante_kind must be 0, 1, or 2");
    stakes.ante_kind = static_cast<AnteKind>(ante_kind);
    validate(stakes);
    if (min_bet != stakes.big_blind) fail("min_bet must equal the big blind");

    const auto& seats_values = require_array(require_field(root, "_holdemai_seats"), "_holdemai_seats");
    const auto& ids_values = require_array(require_field(root, "_holdemai_player_ids"), "_holdemai_player_ids");
    const auto& stacks_values = require_array(require_field(root, "starting_stacks"), "starting_stacks");
    const std::size_t players_count = seats_values.size();
    if (players_count < 2 || players_count > kMaxPlayers)
        fail("a hand requires between two and twenty-three players");
    if (players_count * 2 + 5 > 52) fail("deck cannot supply hole cards and a board");
    if (ids_values.size() != players_count) fail("_holdemai_player_ids has the wrong length");
    if (stacks_values.size() != players_count) fail("starting_stacks has the wrong length");

    std::vector<Seat> seats;
    std::set<Seat> seat_set;
    std::vector<PlayerId> ids;
    std::set<PlayerId> id_set;
    std::vector<Chips> stacks;
    for (std::size_t i = 0; i < players_count; ++i) {
        const auto seat = require_integer(seats_values[i], "_holdemai_seats[]");
        if (seat < 0 || seat > 255) fail("seat is outside 0..255");
        if (!seat_set.insert(static_cast<Seat>(seat)).second) fail("duplicate seat");
        seats.push_back(static_cast<Seat>(seat));
        const auto id = require_integer(ids_values[i], "_holdemai_player_ids[]");
        if (id < 0) fail("player ID is negative");
        if (!id_set.insert(static_cast<PlayerId>(id)).second) fail("duplicate player ID");
        ids.push_back(static_cast<PlayerId>(id));
        const auto stack = require_integer(stacks_values[i], "starting_stacks[]");
        if (stack <= 0) fail("starting stack must be positive");
        stacks.push_back(stack);
    }

    const auto parse_permutation = [&](std::string_view name)
        -> std::optional<std::vector<std::size_t>> {
        if (!has_field(root, name)) return std::nullopt;
        const auto& values = require_array(require_field(root, name), name);
        if (values.size() != players_count) fail(std::string(name) + " has the wrong length");
        std::vector<std::size_t> order;
        order.reserve(players_count);
        std::vector<bool> seen(players_count, false);
        for (const auto& value : values) {
            const auto index = require_integer(value, name);
            if (index < 0 || static_cast<std::uint64_t>(index) >= players_count)
                fail(std::string(name) + " contains an out-of-range PHH index");
            const auto slot = static_cast<std::size_t>(index);
            if (seen[slot]) fail(std::string(name) + " contains a duplicate PHH index");
            seen[slot] = true;
            order.push_back(slot);
        }
        return order;
    };
    const auto player_order = parse_permutation("_holdemai_player_order");
    const auto result_order = parse_permutation("_holdemai_result_order");
    if (result_order && !has_field(root, "_holdemai_result"))
        fail("_holdemai_result_order is present without _holdemai_result");

    const auto button = require_integer(require_field(root, "_holdemai_button"), "_holdemai_button");
    if (button < 0 || button > 255) fail("button is outside 0..255");

    std::vector<Seat> sorted = seats;
    std::sort(sorted.begin(), sorted.end());
    if (phh_order(sorted, static_cast<Seat>(button)) != seats)
        fail("_holdemai_seats is not in PHH positional order");

    const auto& antes_values = require_array(require_field(root, "antes"), "antes");
    const auto& blind_values = require_array(require_field(root, "blinds_or_straddles"), "blinds_or_straddles");
    if (antes_values.size() != players_count) fail("antes has the wrong length");
    if (blind_values.size() != players_count) fail("blinds_or_straddles has the wrong length");
    for (const auto& entry : antes_values)
        if (require_nonnegative(entry, "antes[]") < 0) fail("negative ante");
    for (const auto& entry : blind_values)
        if (require_nonnegative(entry, "blinds_or_straddles[]") < 0) fail("negative blind");

    std::optional<BlindPositions> declared_blinds;
    const bool blinds_present = require_boolean(require_field(root, "_holdemai_blinds_present"),
                                                "_holdemai_blinds_present");
    if (blinds_present) {
        const auto& blinds_values = require_array(require_field(root, "_holdemai_blinds"), "_holdemai_blinds");
        if (blinds_values.size() != 2) fail("_holdemai_blinds must have two entries");
        const auto small = require_integer(blinds_values[0], "_holdemai_blinds[0]");
        const auto big = require_integer(blinds_values[1], "_holdemai_blinds[1]");
        if (small < -1 || small > 255) fail("small-blind seat is outside -1..255");
        if (big < 0 || big > 255) fail("big-blind seat is outside 0..255");
        if (!seat_set.count(static_cast<Seat>(big))) fail("big blind is not a player");
        BlindPositions blinds{};
        blinds.big_blind = static_cast<Seat>(big);
        if (small >= 0) {
            if (!seat_set.count(static_cast<Seat>(small))) fail("small blind is not a player");
            if (static_cast<Seat>(small) == blinds.big_blind) fail("small blind equals the big blind");
            blinds.small_blind = static_cast<Seat>(small);
        }
        declared_blinds = blinds;
    } else if (has_field(root, "_holdemai_blinds")) {
        fail("_holdemai_blinds present while _holdemai_blinds_present is false");
    }

    HandSetup setup;
    const auto hand_id = require_integer(require_field(root, "_holdemai_hand_id"), "_holdemai_hand_id");
    if (hand_id < 0) fail("hand ID is negative");
    setup.id = static_cast<HandId>(hand_id);
    setup.stakes = stakes;
    setup.button = static_cast<Seat>(button);
    setup.blinds = declared_blinds;
    for (const auto seat : sorted) {
        const auto index = static_cast<std::size_t>(std::find(seats.begin(), seats.end(), seat) - seats.begin());
        setup.players.push_back({ids[index], seat, stacks[index]});
    }

    // Resolve positional blinds for the replay and hole-deal order.
    const auto live = sorted;
    const auto resolved_blinds = resolve_blinds(setup, live);

    std::vector<Seat> deal_order = dealing_order(setup, live, live);

    const auto& deck_values = require_array(require_field(root, "_holdemai_deck"), "_holdemai_deck");
    if (deck_values.size() != 52) fail("_holdemai_deck must have 52 cards");
    std::array<Card, 52> deck{};
    std::set<std::uint8_t> deck_ids;
    for (std::size_t i = 0; i < deck_values.size(); ++i) {
        const auto& text = require_string(deck_values[i], "_holdemai_deck[]");
        deck[i] = parse_known_card(text);
        if (!deck_ids.insert(card_id(deck[i])).second) fail("duplicate card in deck");
    }

    const auto& action_values = require_array(require_field(root, "actions"), "actions");
    std::vector<std::string> action_texts;
    action_texts.reserve(action_values.size());
    for (const auto& value : action_values)
        action_texts.push_back(require_string(value, "actions[]"));

    const auto parsed = parse_actions(action_texts, players_count);

    // Verify hole deals against the deck and documented deal order.
    for (std::size_t i = 0; i < players_count; ++i) {
        const auto hole = derived_hole_cards(deal_order, deck, seats[i]);
        if (parsed.holes[i] != hole) fail("hole cards do not match the deck and dealing order");
    }

    const auto& kind_values = require_array(require_field(root, "_holdemai_event_kinds"), "_holdemai_event_kinds");
    if (kind_values.size() != parsed.events.size())
        fail("_holdemai_event_kinds does not match the reconstructed events");

    std::vector<std::variant<Card, Action>> events;
    std::vector<std::optional<std::size_t>> expected_actors;
    events.reserve(parsed.events.size());
    expected_actors.reserve(parsed.events.size());
    for (std::size_t i = 0; i < parsed.events.size(); ++i) {
        const auto& raw = parsed.events[i];
        const auto& kind = require_string(kind_values[i], "_holdemai_event_kinds[]");
        if (raw.is_card) {
            if (kind != "card") fail("event kind does not match a board card");
            events.emplace_back(raw.card);
            expected_actors.push_back(std::nullopt);
            continue;
        }
        const auto& action = raw.action;
        Action value;
        if (action.kind == RawAction::Kind::fold) {
            if (kind != "fold") fail("event kind does not match a fold");
            value.kind = ActionKind::fold;
        } else if (action.kind == RawAction::Kind::check_call) {
            if (kind == "check") value.kind = ActionKind::check;
            else if (kind == "call") value.kind = ActionKind::call;
            else fail("event kind does not match a check or call");
        } else {
            if (kind != "raise_to") fail("event kind does not match a raise");
            value.kind = ActionKind::raise_to;
            value.raise_to = action.amount;
        }
        events.emplace_back(value);
        expected_actors.push_back(action.phh_index);
    }

    // Validate actor order and board progression by replaying the documented
    // betting rules. This also resolves check versus call semantics.
    std::set<std::uint8_t> hole_ids;
    for (std::size_t i = 0; i < 2 * deal_order.size(); ++i) hole_ids.insert(card_id(deck[i]));
    std::set<std::uint8_t> board_ids;
    BettingTracker tracker(setup, resolved_blinds);
    for (std::size_t i = 0; i < events.size(); ++i) {
        if (const auto* card = std::get_if<Card>(&events[i])) {
            if (!board_ids.insert(card_id(*card)).second) fail("duplicate board card");
            if (hole_ids.count(card_id(*card)) != 0) fail("board card duplicates a hole card");
            tracker.on_card(*card);
        } else {
            const auto& action = std::get<Action>(events[i]);
            const auto actor = tracker.actor();
            if (!actor) fail("action with no acting player");
            const std::size_t expected = *expected_actors[i];
            if (expected >= players_count || seats[expected] != *actor)
                fail("player action does not match the acting seat");
            tracker.on_action(action);
        }
    }

    std::vector<PlayerResult> result_players;
    std::vector<Pot> result_pots;
    const bool have_result = has_field(root, "_holdemai_result");
    if (have_result) {
        const auto& result_table = require_table(require_field(root, "_holdemai_result"), "_holdemai_result");
        for (const auto& [key, value] : result_table) {
            (void)value;
            if (key != "players" && key != "pots") fail("unknown _holdemai_result field '" + key + "'");
        }
        const auto& result_player_values =
            require_array(require_field(result_table, "players"), "_holdemai_result.players");
        if (result_player_values.size() != players_count)
            fail("_holdemai_result.players has the wrong length");
        result_players.reserve(players_count);
        for (std::size_t i = 0; i < players_count; ++i) {
            const auto& pair = require_array(result_player_values[i], "_holdemai_result.players[]");
            if (pair.size() != 2) fail("each result player must be [final_stack, net_chips]");
            PlayerResult entry;
            entry.player = ids[i];
            entry.final_stack = require_integer(pair[0], "final_stack");
            entry.net_chips = require_integer(pair[1], "net_chips");
            if (entry.final_stack < 0) fail("final stack is negative");
            result_players.push_back(entry);
        }
        const auto& pot_values = require_array(require_field(result_table, "pots"), "_holdemai_result.pots");
        result_pots.reserve(pot_values.size());
        for (const auto& pot_value : pot_values) {
            const auto& pot_table = require_table(pot_value, "_holdemai_result.pots[]");
            for (const auto& [key, value] : pot_table) {
                (void)value;
                if (key != "amount" && key != "eligible") fail("unknown pot field '" + key + "'");
            }
            Pot pot;
            pot.amount = require_integer(require_field(pot_table, "amount"), "pot.amount");
            if (pot.amount <= 0) fail("pot amount must be positive");
            const auto& eligible = require_array(require_field(pot_table, "eligible"), "pot.eligible");
            if (eligible.empty()) fail("pot must have at least one eligible seat");
            std::set<Seat> seen;
            for (const auto& entry : eligible) {
                const auto seat = require_integer(entry, "pot.eligible[]");
                if (seat < 0 || seat > 255) fail("pot eligible seat is outside 0..255");
                if (!seat_set.count(static_cast<Seat>(seat))) fail("pot eligibility references an unknown seat");
                if (!seen.insert(static_cast<Seat>(seat)).second) fail("duplicate pot eligibility");
                pot.eligible.push_back(static_cast<Seat>(seat));
            }
            result_pots.push_back(std::move(pot));
        }
    }

    // Validate the supported optional PHH fields even though they are ignored.
    for (const auto* name : {"author", "event", "url", "venue", "address", "city", "region",
                             "postal_code", "country", "time_zone", "time_zone_abbreviation",
                             "currency", "currency_symbol"}) {
        if (has_field(root, name)) (void)require_string(require_field(root, name), name);
    }
    if (has_field(root, "time")) {
        const auto& value = require_field(root, "time");
        if (value.type != Value::Type::string && value.type != Value::Type::datetime)
            fail("field time must be a string or a TOML datetime");
    }
    for (const auto* name : {"day", "month", "year", "level", "seat_count"}) {
        if (has_field(root, name)) (void)require_integer(require_field(root, name), name);
    }
    for (const auto* name : {"hand", "table"}) {
        if (has_field(root, name)) {
            const auto& value = require_field(root, name);
            if (value.type != Value::Type::string && value.type != Value::Type::integer)
                fail("field " + std::string(name) + " must be a string or integer");
        }
    }
    if (has_field(root, "seats")) {
        for (const auto& value : require_array(require_field(root, "seats"), "seats"))
            (void)require_integer(value, "seats[]");
    }
    if (has_field(root, "players")) {
        for (const auto& value : require_array(require_field(root, "players"), "players"))
            (void)require_string(value, "players[]");
    }
    for (const auto* name : {"finishing_stacks", "winnings"}) {
        if (has_field(root, name)) {
            const auto& values = require_array(require_field(root, name), name);
            if (values.size() != players_count) fail(std::string(name) + " has the wrong length");
            for (const auto& value : values) {
                if (!is_numeric(value)) fail("field " + std::string(name) + " must contain numbers");
                if (!numeric_is_nonnegative(value))
                    fail("field " + std::string(name) + " must contain nonnegative values");
            }
        }
    }
    if (has_field(root, "time_banks")) {
        for (const auto& value : require_array(require_field(root, "time_banks"), "time_banks"))
            if (!is_numeric(value)) fail("field time_banks must contain numbers");
    }
    for (const auto* name : {"ante_trimming_status", "open_pair_big_betting_status",
                             "full_blind_or_straddle_status", "pot_limit_overbetting_status"}) {
        if (has_field(root, name)) (void)require_boolean(require_field(root, name), name);
    }
    for (const auto* name : {"max_completion_betting_or_raising_count", "time_limit"}) {
        if (has_field(root, name) && !is_numeric(require_field(root, name)))
            fail("field " + std::string(name) + " must be numeric");
    }
    if (has_field(root, "starting_board_count") &&
        require_integer(require_field(root, "starting_board_count"), "starting_board_count") != 1)
        fail("only one starting board is supported");

    if (have_result && has_field(root, "finishing_stacks")) {
        const auto& values = require_array(require_field(root, "finishing_stacks"), "finishing_stacks");
        for (std::size_t i = 0; i < players_count; ++i)
            if (!numeric_equals_integer(values[i], result_players[i].final_stack))
                fail("finishing_stacks conflicts with _holdemai_result");
    }
    // `winnings` is gross collected pot money in PHH; HandResult does not record
    // pot winners, so it cannot be cross-checked against net_chips. It is
    // validated as a nonnegative numeric array above and otherwise ignored.

    HandRecord record;
    record.rules_version =
        require_string(require_field(root, "_holdemai_rules_version"), "_holdemai_rules_version");

    std::vector<SeatAssignment> phh_players;
    phh_players.reserve(players_count);
    for (std::size_t i = 0; i < players_count; ++i)
        phh_players.push_back({ids[i], seats[i], stacks[i]});

    std::vector<std::size_t> ascending(players_count);
    for (std::size_t i = 0; i < players_count; ++i) ascending[i] = i;
    std::sort(ascending.begin(), ascending.end(), [&](std::size_t left, std::size_t right) {
        return seats[left] < seats[right];
    });

    const auto& setup_order = player_order ? *player_order : ascending;
    record.setup = setup;
    record.setup.players.clear();
    for (const auto index : setup_order) record.setup.players.push_back(phh_players[index]);
    record.setup.deck = deck;
    record.events = std::move(events);
    if (have_result) {
        const auto& chosen_result_order = result_order ? *result_order : setup_order;
        HandResult result;
        result.players.reserve(players_count);
        for (const auto index : chosen_result_order) result.players.push_back(result_players[index]);
        result.pots = std::move(result_pots);
        record.result = std::move(result);
    }

    return record;
}

} // namespace holdem
