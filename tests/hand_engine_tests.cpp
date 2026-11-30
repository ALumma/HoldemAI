#include "holdem/evaluator.hpp"
#include "holdem/holdem_engine.hpp"
#include "holdem/standard_evaluator.hpp"
#include "holdem/types.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <initializer_list>
#include <iostream>
#include <limits>
#include <numeric>
#include <random>
#include <set>
#include <span>
#include <stdexcept>
#include <string_view>
#include <vector>

using namespace holdem;

namespace {

void require(bool condition, const char* message) {
    if (!condition) throw std::runtime_error(message);
}

template <class Exception = std::invalid_argument, class F>
void rejects(F&& action) {
    try {
        action();
    } catch (const Exception&) {
        return;
    }
    throw std::runtime_error("expected exception was not thrown");
}

std::array<Card, 52> deck_with(std::initializer_list<std::string_view> front) {
    auto deck = standard_deck();
    std::array<bool, 52> used{};
    for (const auto text : front) {
        const auto card = parse_card(text);
        const auto id = card_id(card);
        if (used[id]) throw std::runtime_error("test deck repeats a card");
        used[id] = true;
    }
    std::size_t position = 0;
    for (const auto text : front) deck[position++] = parse_card(text);
    for (std::uint8_t id = 0; id < 52; ++id)
        if (!used[id]) deck[position++] = card_from_id(id);
    return deck;
}

std::vector<Card> cards(std::initializer_list<std::string_view> names) {
    std::vector<Card> result;
    for (const auto name : names) result.push_back(parse_card(name));
    return result;
}

unsigned category(std::uint32_t value) { return value >> 20; }

// Independent, deliberately simple five-card evaluator used as a reference.
std::uint32_t naive_encode(unsigned category_value, std::array<unsigned, 5> ranks) {
    std::uint32_t value = category_value << 20;
    for (std::size_t i = 0; i < ranks.size(); ++i)
        value |= ranks[i] << (16 - static_cast<int>(i) * 4);
    return value;
}

unsigned naive_straight_high(const std::array<int, 15>& count) {
    for (int high = 14; high >= 5; --high) {
        bool found = true;
        for (int offset = 0; offset < 5; ++offset)
            if (count[high - offset] == 0) found = false;
        if (found) return static_cast<unsigned>(high);
    }
    if (count[14] && count[5] && count[4] && count[3] && count[2]) return 5;
    return 0;
}

std::uint32_t naive_five(std::span<const Card> cards) {
    std::array<int, 15> count{};
    std::array<int, 4> suits{};
    for (const auto card : cards) {
        ++count[static_cast<unsigned>(card.rank)];
        ++suits[static_cast<unsigned>(card.suit)];
    }
    const bool flush = suits[0] == 5 || suits[1] == 5 || suits[2] == 5 || suits[3] == 5;
    const auto straight = naive_straight_high(count);

    std::vector<int> quads, trips, pairs, singles;
    for (int rank = 14; rank >= 2; --rank) {
        if (count[rank] == 4) quads.push_back(rank);
        else if (count[rank] == 3) trips.push_back(rank);
        else if (count[rank] == 2) pairs.push_back(rank);
        else if (count[rank] == 1) singles.push_back(rank);
    }

    if (flush && straight != 0) return naive_encode(8, {straight, 0, 0, 0, 0});
    if (!quads.empty()) return naive_encode(7, {static_cast<unsigned>(quads[0]),
                                                static_cast<unsigned>(singles.empty() ? 0 : singles[0]), 0, 0, 0});
    if (!trips.empty() && !pairs.empty())
        return naive_encode(6, {static_cast<unsigned>(trips[0]), static_cast<unsigned>(pairs[0]), 0, 0, 0});
    if (flush) {
        std::array<unsigned, 5> ranks{};
        for (std::size_t i = 0; i < ranks.size(); ++i) ranks[i] = static_cast<unsigned>(singles[i]);
        return naive_encode(5, ranks);
    }
    if (straight != 0) return naive_encode(4, {straight, 0, 0, 0, 0});
    if (!trips.empty()) {
        return naive_encode(3, {static_cast<unsigned>(trips[0]), static_cast<unsigned>(singles[0]),
                                static_cast<unsigned>(singles[1]), 0, 0});
    }
    if (pairs.size() >= 2) {
        return naive_encode(2, {static_cast<unsigned>(pairs[0]), static_cast<unsigned>(pairs[1]),
                                static_cast<unsigned>(singles[0]), 0, 0});
    }
    if (!pairs.empty()) {
        return naive_encode(1, {static_cast<unsigned>(pairs[0]), static_cast<unsigned>(singles[0]),
                                static_cast<unsigned>(singles[1]), static_cast<unsigned>(singles[2]), 0});
    }
    std::array<unsigned, 5> ranks{};
    for (std::size_t i = 0; i < ranks.size(); ++i) ranks[i] = static_cast<unsigned>(singles[i]);
    return naive_encode(0, ranks);
}

std::uint32_t naive_best(std::span<const Card> cards) {
    std::uint32_t best = 0;
    std::array<Card, 5> chosen{};
    for (std::size_t a = 0; a + 5 <= cards.size(); ++a)
        for (std::size_t b = a + 1; b + 3 <= cards.size(); ++b)
            for (std::size_t c = b + 1; c + 2 <= cards.size(); ++c)
                for (std::size_t d = c + 1; d + 1 <= cards.size(); ++d)
                    for (std::size_t e = d + 1; e < cards.size(); ++e) {
                        chosen = {cards[a], cards[b], cards[c], cards[d], cards[e]};
                        best = std::max(best, naive_five(chosen));
                    }
    return best;
}

HandSetup make_setup(std::vector<SeatAssignment> players, Seat button,
                     Stakes stakes = {50, 100, 0, AnteKind::none},
                     std::optional<std::array<Card, 52>> deck = std::nullopt) {
    HandSetup setup;
    setup.id = 7;
    setup.stakes = stakes;
    setup.button = button;
    setup.players = std::move(players);
    setup.deck = deck;
    return setup;
}

Seat acting(const HandState& state) {
    if (!state.acting_seat()) throw std::runtime_error("expected an acting seat");
    return *state.acting_seat();
}

void check_or_call(const HoldemHandEngine& engine, HandState& state) {
    const auto seat = acting(state);
    const auto observation = engine.observe(state, seat);
    if (observation.legal.can_check) {
        engine.apply_action(state, {ActionKind::check, 0});
    } else if (observation.legal.call_cost) {
        engine.apply_action(state, {ActionKind::call, 0});
    } else {
        throw std::runtime_error("no passive action available");
    }
}

void run_passive_to_terminal(const HoldemHandEngine& engine, HandState& state) {
    std::size_t guard = 0;
    while (state.node_kind() != NodeKind::terminal) {
        if (++guard > 500) throw std::runtime_error("hand did not terminate");
        if (state.node_kind() == NodeKind::chance) {
            const auto outcomes = engine.chance_outcomes(state);
            require(!outcomes.empty(), "chance node has no outcomes");
            engine.apply_chance(state, outcomes.front().card);
        } else {
            check_or_call(engine, state);
        }
    }
}

void advance_to_chance(const HoldemHandEngine& engine, HandState& state) {
    std::size_t guard = 0;
    while (state.node_kind() != NodeKind::chance) {
        if (++guard > 100) throw std::runtime_error("never reached a chance node");
        check_or_call(engine, state);
    }
}

bool same_optional_hole(const std::optional<HoleCards>& left, const std::optional<HoleCards>& right) {
    return left == right;
}

bool same_legal(const LegalActions& left, const LegalActions& right) {
    return left.can_fold == right.can_fold && left.can_check == right.can_check &&
           left.call_cost == right.call_cost &&
           left.full_raise.has_value() == right.full_raise.has_value() &&
           (!left.full_raise || (left.full_raise->minimum_to == right.full_raise->minimum_to &&
                                 left.full_raise->maximum_to == right.full_raise->maximum_to)) &&
           left.short_all_in_to == right.short_all_in_to;
}

bool same_players(const std::vector<PublicPlayerState>& left, const std::vector<PublicPlayerState>& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i) {
        if (left[i].player != right[i].player || left[i].seat != right[i].seat ||
            left[i].stack != right[i].stack ||
            left[i].committed_this_street != right[i].committed_this_street ||
            left[i].committed_this_hand != right[i].committed_this_hand ||
            left[i].status != right[i].status ||
            left[i].revealed_cards != right[i].revealed_cards)
            return false;
    }
    return true;
}

bool same_history(const std::vector<BettingEvent>& left, const std::vector<BettingEvent>& right) {
    if (left.size() != right.size()) return false;
    for (std::size_t i = 0; i < left.size(); ++i)
        if (left[i].street != right[i].street || left[i].actor != right[i].actor ||
            !(left[i].action == right[i].action) || left[i].chips_paid != right[i].chips_paid)
            return false;
    return true;
}

bool same_observation(const PlayerObservation& left, const PlayerObservation& right) {
    return left.hand == right.hand && left.viewer == right.viewer && left.button == right.button &&
           left.actor == right.actor && left.street == right.street &&
           left.stakes.small_blind == right.stakes.small_blind &&
           left.stakes.big_blind == right.stakes.big_blind &&
           left.stakes.ante == right.stakes.ante &&
           left.stakes.ante_kind == right.stakes.ante_kind &&
           same_optional_hole(left.hole_cards, right.hole_cards) && left.board == right.board &&
           same_players(left.players, right.players) && same_history(left.betting_history, right.betting_history) &&
           left.pot == right.pot && same_legal(left.legal, right.legal) &&
           left.blinds.has_value() == right.blinds.has_value() &&
           (!left.blinds || (left.blinds->small_blind == right.blinds->small_blind &&
                             left.blinds->big_blind == right.blinds->big_blind));
}

void test_evaluator_census() {
    StandardHandEvaluator evaluator;
    const std::array<std::uint64_t, 9> expected{
        1'302'540, 1'098'240, 123'552, 54'912, 10'200, 5'108, 3'744, 624, 40};
    const std::array<const char*, 9> names{
        "high_card", "pair", "two_pair", "trips", "straight", "flush", "full_house", "quads", "straight_flush"};
    std::array<std::uint64_t, 9> counts{};
    const auto deck = standard_deck();
    std::uint64_t total = 0;
    const auto started = std::chrono::steady_clock::now();
    for (int a = 0; a < 48; ++a)
        for (int b = a + 1; b < 49; ++b)
            for (int c = b + 1; c < 50; ++c)
                for (int d = c + 1; d < 51; ++d)
                    for (int e = d + 1; e < 52; ++e) {
                        const std::array<Card, 5> hand{deck[a], deck[b], deck[c], deck[d], deck[e]};
                        ++counts[category(evaluator.evaluate(hand).value)];
                        ++total;
                    }
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    require(total == 2'598'960, "five-card census size is wrong");
    for (std::size_t i = 0; i < counts.size(); ++i) require(counts[i] == expected[i], "census count mismatch");

    std::filesystem::create_directories("build");
    std::ofstream artifact("build/evaluator_census.txt");
    require(artifact.good(), "could not create census artifact");
    for (std::size_t i = 0; i < counts.size(); ++i)
        artifact << names[i] << ' ' << counts[i] << " expected " << expected[i] << '\n';
    artifact << "total " << total << " expected 2598960\n";
    artifact << "elapsed_ms " << elapsed << '\n';
    std::cout << "Evaluator census: " << total << " hands in " << elapsed << " ms\n";
}

void test_evaluator_cross_checks() {
    StandardHandEvaluator evaluator;
    std::mt19937_64 random(0x5EEDC0DEULL);

    for (int run = 0; run < 200'000; ++run) {
        auto deck = standard_deck();
        std::shuffle(deck.begin(), deck.end(), random);
        const std::array<Card, 5> hand{deck[0], deck[1], deck[2], deck[3], deck[4]};
        require(evaluator.evaluate(hand).value == naive_five(hand), "five-card reference mismatch");
    }

    for (int run = 0; run < 20'000; ++run) {
        auto deck = standard_deck();
        std::shuffle(deck.begin(), deck.end(), random);
        const std::array<Card, 7> hand{deck[0], deck[1], deck[2], deck[3], deck[4], deck[5], deck[6]};
        require(evaluator.evaluate(hand).value == naive_best(hand), "seven-card reference mismatch");
    }

    auto six = standard_deck();
    for (int run = 0; run < 2'000; ++run) {
        std::shuffle(six.begin(), six.end(), random);
        const std::array<Card, 6> hand{six[0], six[1], six[2], six[3], six[4], six[5]};
        require(evaluator.evaluate(hand).value == naive_best(hand), "six-card reference mismatch");
    }
}

void test_evaluator_ordering_and_validation() {
    StandardHandEvaluator evaluator;
    const auto value = [&](std::initializer_list<std::string_view> names) {
        return evaluator.evaluate(cards(names)).value;
    };

    const auto wheel = value({"As", "2d", "3c", "4h", "5s"});
    require(wheel == ((4u << 20) | (5u << 16)), "wheel encoding is wrong");
    require(value({"2s", "3d", "4c", "5h", "6s"}) > wheel, "six-high straight did not beat the wheel");
    require(category(value({"As", "2d", "3c", "4h", "5s"})) == 4, "wheel is not a straight");
    require(category(value({"Ts", "Jd", "Qc", "Kh", "As"})) == 4, "broadway is not a straight");
    require(category(value({"2s", "3s", "4s", "5s", "6s"})) == 8, "straight flush category is wrong");
    require(category(value({"As", "Ad", "Kc", "Kd", "2s"})) == 2, "two pair category is wrong");
    require(category(value({"3s", "3d", "3c", "4h", "5s"})) == 3, "trips category is wrong");
    require(value({"3s", "3d", "3c", "4h", "5s"}) > value({"As", "Ad", "Kc", "Kd", "2s"}),
            "trips did not beat two pair");
    require(value({"As", "Kd", "Qc", "Jh", "9s"}) > value({"Ah", "Ks", "Qd", "Jc", "8s"}),
            "high-card kicker did not break the tie");
    require(value({"As", "Kd", "Qc", "Jh", "9s"}) == value({"Ah", "Ks", "Qd", "Jc", "9d"}),
            "identical high-card hands did not tie");
    require(value({"As", "Ad", "Kc", "Kd", "Qs"}) > value({"As", "Ad", "Kc", "Qd", "Js"}),
            "second pair did not break the tie");
    require(category(value({"As", "Kd", "Qc", "Jh", "9s"})) == 0, "high-card category is wrong");
    require(category(value({"As", "Kd", "Qc", "Jh", "Ts"})) == 4, "broadway straight category is wrong");
    require(category(value({"As", "Ks", "Qs", "Js", "9s"})) == 5, "flush category is wrong");

    const std::array<Card, 4> four{standard_deck()[0], standard_deck()[1], standard_deck()[2], standard_deck()[3]};
    rejects([&] { (void)evaluator.evaluate(four); });
    std::array<Card, 8> eight{};
    for (std::size_t i = 0; i < eight.size(); ++i) eight[i] = standard_deck()[i];
    rejects([&] { (void)evaluator.evaluate(eight); });
    const std::array<Card, 5> duplicate{standard_deck()[0], standard_deck()[0], standard_deck()[1],
                                        standard_deck()[2], standard_deck()[3]};
    rejects([&] { (void)evaluator.evaluate(duplicate); });
    std::array<Card, 5> invalid{standard_deck()[0], standard_deck()[1], standard_deck()[2],
                                standard_deck()[3], standard_deck()[4]};
    invalid[2].rank = static_cast<Rank>(1);
    rejects([&] { (void)evaluator.evaluate(invalid); });
    invalid[2] = standard_deck()[5];
    invalid[2].suit = static_cast<Suit>(4);
    rejects([&] { (void)evaluator.evaluate(invalid); });
}

void test_dealing_and_observation() {
    StandardHandEvaluator evaluator;
    HoldemHandEngine engine(evaluator);

    const auto heads_up_deck = deck_with({"As", "Kd", "Ah", "Kc", "2c", "7d", "9h", "Jc", "3s"});
    auto heads_up = make_setup({{10, 0, 1000}, {20, 1, 1000}}, 0, {50, 100, 0, AnteKind::none}, heads_up_deck);
    auto state = engine.start(heads_up);
    require(acting(*state) == 0, "heads-up small blind did not act first preflop");
    const auto seat0 = engine.observe(*state, 0);
    const auto seat1 = engine.observe(*state, 1);
    require(seat0.hole_cards == HoleCards{parse_card("As"), parse_card("Ah")}, "heads-up button hole cards are wrong");
    require(seat1.hole_cards == HoleCards{parse_card("Kd"), parse_card("Kc")}, "heads-up big blind hole cards are wrong");
    require(seat0.pot == 150 && seat1.pot == 150, "preflop pot is wrong");
    require(seat0.legal.call_cost && *seat0.legal.call_cost == 50, "small-blind call cost is wrong");
    require(seat0.legal.full_raise && seat0.legal.full_raise->minimum_to == 200, "preflop minimum raise is wrong");
    require(!seat0.blinds.has_value(), "derived blinds should not be reported as supplied");
    for (const auto& player : seat0.players) {
        require(!player.revealed_cards.has_value(), "opponent hole cards leaked through revealed_cards");
    }
    require(seat0.players[1].player == 20 && seat0.players[1].seat == 1,
            "public player identity is wrong");

    auto repeat = engine.start(heads_up);
    require(engine.observe(*repeat, 0).hole_cards == seat0.hole_cards, "dealing is not deterministic");
    require(engine.observe(*repeat, 1).hole_cards == seat1.hole_cards, "dealing is not deterministic");

    engine.apply_action(*state, {ActionKind::call, 0});
    engine.apply_action(*state, {ActionKind::check, 0});
    advance_to_chance(engine, *state);
    std::vector<Card> expected_board;
    for (std::size_t i = 0; i < 5; ++i) {
        require(state->node_kind() == NodeKind::chance, "board dealing stopped at a decision node");
        const auto outcomes = engine.chance_outcomes(*state);
        require(!outcomes.empty(), "chance node has no outcomes");
        require(outcomes.front().card == heads_up_deck[4 + i], "board did not follow the remaining deck without a burn");
        require(outcomes.size() == 48 - i, "chance outcome count is wrong");
        engine.apply_chance(*state, outcomes.front().card);
        expected_board.push_back(heads_up_deck[4 + i]);
        while (state->node_kind() == NodeKind::decision) check_or_call(engine, *state);
    }
    const auto final = engine.observe(*state, 0);
    require(final.board == expected_board, "flop/turn/river order is wrong");
    require(state->node_kind() == NodeKind::terminal, "hand did not reach showdown");
    for (const auto card : final.board) {
        require(!(card == seat0.hole_cards->at(0) || card == seat0.hole_cards->at(1) ||
                  card == seat1.hole_cards->at(0) || card == seat1.hole_cards->at(1)),
                "board overlaps a hole card");
    }

    const auto multi_deck = deck_with({"2c", "3c", "4c", "5c", "6c", "7c"});
    auto multi = make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 1000}}, 0,
                            {50, 100, 0, AnteKind::none}, multi_deck);
    auto multi_state = engine.start(multi);
    require(engine.observe(*multi_state, 1).hole_cards == HoleCards{parse_card("2c"), parse_card("5c")},
            "multiway small blind was not dealt first");
    require(engine.observe(*multi_state, 2).hole_cards == HoleCards{parse_card("3c"), parse_card("6c")},
            "multiway big blind hole cards are wrong");
    require(engine.observe(*multi_state, 0).hole_cards == HoleCards{parse_card("4c"), parse_card("7c")},
            "multiway button hole cards are wrong");
    require(acting(*multi_state) == 0, "preflop action did not start left of the big blind");
}

void test_validation_and_rollback() {
    StandardHandEvaluator evaluator;
    HoldemHandEngine engine(evaluator);
    const auto deck = deck_with({});
    auto base = make_setup({{10, 0, 1000}, {20, 1, 1000}}, 0, {50, 100, 0, AnteKind::none}, deck);
    require(engine.start(base) != nullptr, "valid setup was rejected");

    auto missing = base;
    missing.deck.reset();
    rejects([&] { (void)engine.start(missing); });

    auto duplicate = base;
    (*duplicate.deck)[1] = (*duplicate.deck)[0];
    rejects([&] { (void)engine.start(duplicate); });

    auto invalid = base;
    (*invalid.deck)[0].rank = static_cast<Rank>(1);
    rejects([&] { (void)engine.start(invalid); });

    auto zero_stack = base;
    zero_stack.players[0].stack = 0;
    rejects([&] { (void)engine.start(zero_stack); });

    auto duplicate_seat = base;
    duplicate_seat.players[1].seat = duplicate_seat.players[0].seat;
    rejects([&] { (void)engine.start(duplicate_seat); });

    auto duplicate_player = base;
    duplicate_player.players[1].player = duplicate_player.players[0].player;
    rejects([&] { (void)engine.start(duplicate_player); });

    auto negative_stack = base;
    negative_stack.players[1].stack = -1;
    rejects([&] { (void)engine.start(negative_stack); });

    auto one_player = base;
    one_player.players.resize(1);
    rejects([&] { (void)engine.start(one_player); });

    auto no_small_blind = base;
    no_small_blind.stakes.small_blind = 0;
    rejects([&] { (void)engine.start(no_small_blind); });

    auto reversed_blinds = base;
    reversed_blinds.stakes.small_blind = 200;
    rejects([&] { (void)engine.start(reversed_blinds); });

    auto unmarked_ante = base;
    unmarked_ante.stakes.ante = 10;
    rejects([&] { (void)engine.start(unmarked_ante); });

    auto bad_blinds = base;
    bad_blinds.blinds = BlindPositions{std::nullopt, 9};
    rejects([&] { (void)engine.start(bad_blinds); });
    auto matching_blinds = base;
    matching_blinds.blinds = BlindPositions{1, 1};
    rejects([&] { (void)engine.start(matching_blinds); });

    std::vector<SeatAssignment> too_many;
    for (unsigned seat = 0; seat < 24; ++seat) too_many.push_back({100 + seat, static_cast<Seat>(seat), 100});
    rejects([&] { (void)engine.start(make_setup(too_many, 0, {50, 100, 0, AnteKind::none}, deck)); });

    auto state = engine.start(base);
    std::array<PlayerObservation, 2> before{engine.observe(*state, 0), engine.observe(*state, 1)};
    rejects([&] { engine.apply_action(*state, {ActionKind::raise_to, 1}); });
    rejects([&] { engine.apply_action(*state, {ActionKind::check, 0}); });
    rejects([&] { engine.apply_action(*state, {ActionKind::fold, 5}); });
    for (Seat seat = 0; seat < 2; ++seat) {
        require(same_observation(before[seat], engine.observe(*state, seat)),
                "invalid action mutated the hand state");
    }
    rejects<std::logic_error>([&] { (void)engine.result(*state); });

    auto chance_state = engine.start(base);
    engine.apply_action(*chance_state, {ActionKind::call, 0});
    engine.apply_action(*chance_state, {ActionKind::check, 0});
    advance_to_chance(engine, *chance_state);
    const auto hole = *engine.observe(*chance_state, 0).hole_cards;
    const auto before_board = engine.observe(*chance_state, 0).board;
    const auto before_outcomes = engine.chance_outcomes(*chance_state);
    rejects([&] { engine.apply_chance(*chance_state, hole[0]); });
    require(engine.observe(*chance_state, 0).board == before_board, "invalid chance mutated the board");
    require(engine.chance_outcomes(*chance_state).size() == before_outcomes.size(),
            "invalid chance changed available cards");
    rejects([&] { engine.apply_action(*chance_state, {ActionKind::check, 0}); });

    auto parent = engine.start(base);
    auto branch = parent->clone();
    engine.apply_action(*branch, {ActionKind::raise_to, 300});
    require(engine.observe(*parent, 0).pot == 150, "clone mutation changed the parent hand");
    require(engine.observe(*branch, 0).pot == 400, "clone did not accept an independent action");
}

void test_preflop_and_reopening_rules() {
    StandardHandEvaluator evaluator;
    HoldemHandEngine engine(evaluator);
    const auto deck = deck_with({});

    {
        auto state = engine.start(make_setup({{10, 0, 150}, {20, 1, 1000}, {30, 2, 1000}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        require(acting(*state) == 0, "wrong preflop actor");
        auto legal = engine.observe(*state, 0).legal;
        require(!legal.full_raise.has_value() && legal.short_all_in_to == 150,
                "short all-in opening raise is not available");
        engine.apply_action(*state, {ActionKind::raise_to, 150});
        legal = engine.observe(*state, 1).legal;
        require(legal.full_raise && legal.full_raise->minimum_to == 250,
                "minimum raise after a short all-in is wrong");
        engine.apply_action(*state, {ActionKind::raise_to, 250});
        require(engine.observe(*state, 2).legal.call_cost ==
                    std::optional<Chips>(150),
                "call amount after the full raise is wrong");
    }

    {
        auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 250}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*state, {ActionKind::raise_to, 200});
        engine.apply_action(*state, {ActionKind::call, 0});
        engine.apply_action(*state, {ActionKind::raise_to, 250});
        require(acting(*state) == 0, "short all-in did not return action to the raiser");
        const auto legal = engine.observe(*state, 0).legal;
        require(legal.call_cost == std::optional<Chips>(50), "call after short all-in is wrong");
        require(!legal.full_raise.has_value() && !legal.short_all_in_to.has_value(),
                "a single short all-in incorrectly reopened betting");
    }

    {
        // Two short all-ins that total less than a full raise do not reopen
        // betting for players who have already acted since the last full raise.
        auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 250}, {30, 2, 280}, {40, 3, 1000}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*state, {ActionKind::raise_to, 200}); // seat 3 full raise
        engine.apply_action(*state, {ActionKind::call, 0});       // seat 0 calls the raise
        engine.apply_action(*state, {ActionKind::raise_to, 250}); // seat 1 short all-in
        engine.apply_action(*state, {ActionKind::raise_to, 280}); // seat 2 short all-in (cumulative 80)
        require(acting(*state) == 3, "short all-ins returned action to the wrong seat");
        auto legal = engine.observe(*state, 3).legal;
        require(legal.call_cost == std::optional<Chips>(80), "cumulative short call amount is wrong");
        require(!legal.full_raise.has_value() && !legal.short_all_in_to.has_value(),
                "cumulative short all-ins below a full raise reopened betting");
        engine.apply_action(*state, {ActionKind::call, 0});
        require(acting(*state) == 0, "short all-ins did not reach the previous caller");
        legal = engine.observe(*state, 0).legal;
        require(!legal.full_raise.has_value() && !legal.short_all_in_to.has_value(),
                "cumulative short all-ins reopened betting for a previous caller");
    }

    {
        auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 250}, {30, 2, 300}, {40, 3, 1000}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*state, {ActionKind::call, 0});       // seat 3
        engine.apply_action(*state, {ActionKind::raise_to, 200}); // seat 0
        engine.apply_action(*state, {ActionKind::raise_to, 250}); // seat 1 short all-in
        engine.apply_action(*state, {ActionKind::raise_to, 300}); // seat 2 cumulative short all-in
        require(acting(*state) == 3, "cumulative short all-ins did not reach the right actor");
        const auto legal = engine.observe(*state, 3).legal;
        require(legal.full_raise && legal.full_raise->minimum_to == 400,
                "cumulative short all-ins did not reopen betting");
        require(legal.call_cost == std::optional<Chips>(200), "cumulative reopen call cost is wrong");
    }

    {
        auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 1000}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*state, {ActionKind::raise_to, 200});
        engine.apply_action(*state, {ActionKind::raise_to, 300});
        engine.apply_action(*state, {ActionKind::call, 0});
        require(acting(*state) == 0, "full raise did not reopen the original raiser");
        const auto legal = engine.observe(*state, 0).legal;
        require(legal.full_raise && legal.full_raise->minimum_to == 400,
                "full raise did not reopen betting rights");
    }
}

void test_postflop_rules() {
    StandardHandEvaluator evaluator;
    HoldemHandEngine engine(evaluator);
    const auto deck = deck_with({});
    auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 1000}}, 0,
                                         {50, 100, 0, AnteKind::none}, deck));
    engine.apply_action(*state, {ActionKind::call, 0});
    engine.apply_action(*state, {ActionKind::check, 0});
    advance_to_chance(engine, *state);
    for (int card = 0; card < 3; ++card) {
        const auto outcomes = engine.chance_outcomes(*state);
        engine.apply_chance(*state, outcomes.front().card);
    }
    require(state->node_kind() == NodeKind::decision, "flop betting did not start");
    require(acting(*state) == 1, "big blind did not act first on the flop");
    auto legal = engine.observe(*state, 1).legal;
    require(legal.full_raise && legal.full_raise->minimum_to == 100,
            "minimum flop bet is wrong");
    engine.apply_action(*state, {ActionKind::check, 0});
    require(acting(*state) == 0, "check did not pass action to the button");
    engine.apply_action(*state, {ActionKind::raise_to, 100});
    require(acting(*state) == 1, "checker did not have to act again after a bet");
    legal = engine.observe(*state, 1).legal;
    require(legal.call_cost == std::optional<Chips>(100), "flop call amount is wrong");
    require(legal.full_raise && legal.full_raise->minimum_to == 200,
            "flop check-raise minimum is wrong");
    engine.apply_action(*state, {ActionKind::raise_to, 200});
    require(acting(*state) == 0, "check-raise did not return action to the bettor");
    legal = engine.observe(*state, 0).legal;
    require(legal.call_cost == std::optional<Chips>(100), "call after check-raise is wrong");
    require(legal.full_raise && legal.full_raise->minimum_to == 300,
            "minimum re-raise after check-raise is wrong");

    {
        auto short_state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 120}, {30, 2, 1000}}, 0,
                                                   {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*short_state, {ActionKind::call, 0});
        engine.apply_action(*short_state, {ActionKind::call, 0});
        engine.apply_action(*short_state, {ActionKind::check, 0});
        advance_to_chance(engine, *short_state);
        for (int card = 0; card < 3; ++card) {
            const auto outcomes = engine.chance_outcomes(*short_state);
            engine.apply_chance(*short_state, outcomes.front().card);
        }
        require(acting(*short_state) == 1, "short stack did not act first on the flop");
        const auto short_legal = engine.observe(*short_state, 1).legal;
        require(short_legal.short_all_in_to == std::optional<Chips>(20),
                "incomplete opening wager is not available");
        engine.apply_action(*short_state, {ActionKind::raise_to, 20});
        require(acting(*short_state) == 2, "incomplete opening wager did not pass action");
        const auto completion = engine.observe(*short_state, 2).legal;
        require(completion.call_cost == std::optional<Chips>(20),
                "incomplete opening wager call is wrong");
        require(completion.full_raise && completion.full_raise->minimum_to == 100,
                "completion to the big blind is not the minimum full bet");
    }
}

void test_side_pots_and_refunds() {
    StandardHandEvaluator evaluator;
    HoldemHandEngine engine(evaluator);

    {
        const auto deck = deck_with({"Ks", "Qs", "As", "Kd", "Qd", "Ad", "2c", "3h", "7s", "9c", "Jd"});
        auto state = engine.start(make_setup({{10, 0, 100}, {20, 1, 300}, {30, 2, 600}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*state, {ActionKind::call, 0});
        engine.apply_action(*state, {ActionKind::raise_to, 300});
        engine.apply_action(*state, {ActionKind::call, 0});
        run_passive_to_terminal(engine, *state);
        const auto result = engine.result(*state);
        require(result.players.size() == 3, "side-pot result field size is wrong");
        require(result.players[0].final_stack == 300 && result.players[1].final_stack == 400 &&
                    result.players[2].final_stack == 300,
                "unequal-stack side pots settled incorrectly");
        require(result.pots.size() == 2, "side pots were not separated");
        require(result.pots[0].amount == 300 && result.pots[0].eligible.size() == 3,
                "main pot is wrong");
        require(result.pots[1].amount == 400 && result.pots[1].eligible.size() == 2,
                "side pot is wrong");
    }

    {
        // The small blind folds after posting; those chips are dead money spread
        // across the main and side pots but the folded seat is never eligible.
        const auto deck = deck_with({"2c", "Ks", "As", "3d", "Kd", "Ad", "2h", "4c", "6d", "8s", "Jc"});
        auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 1000}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*state, {ActionKind::raise_to, 300}); // button
        engine.apply_action(*state, {ActionKind::fold, 0});       // small blind
        engine.apply_action(*state, {ActionKind::call, 0});       // big blind
        run_passive_to_terminal(engine, *state);
        const auto result = engine.result(*state);
        require(result.players[0].final_stack == 1350 && result.players[1].final_stack == 950 &&
                    result.players[2].final_stack == 700,
                "folded dead money was not awarded correctly");
        require(result.pots.size() == 2, "folded dead money changed the side-pot layering");
        require(result.pots[0].amount == 150 &&
                    result.pots[0].eligible == std::vector<Seat>{0, 2},
                "folded dead money main pot is wrong");
        require(result.pots[1].amount == 500 &&
                    result.pots[1].eligible == std::vector<Seat>{0, 2},
                "folded dead money side pot is wrong");
    }

    {
        const auto deck = deck_with({});
        auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 1000}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*state, {ActionKind::raise_to, 300});
        engine.apply_action(*state, {ActionKind::fold, 0});
        const auto result = engine.result(*state);
        require(result.players[0].final_stack == 1100 && result.players[1].final_stack == 900,
                "fold-win refund/settlement is wrong");
        require(result.pots.size() == 1 && result.pots[0].amount == 200 &&
                    result.pots[0].eligible == std::vector<Seat>{0},
                "folded chips or uncalled excess were mishandled");
    }

    {
        const auto deck = deck_with({});
        auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 1000}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*state, {ActionKind::raise_to, 300});
        engine.apply_action(*state, {ActionKind::fold, 0});
        engine.apply_action(*state, {ActionKind::fold, 0});
        const auto result = engine.result(*state);
        require(result.players[0].final_stack == 1150 && result.players[1].final_stack == 950 &&
                    result.players[2].final_stack == 900,
                "three-way fold settlement is wrong");
        Chips folded_pot = 0;
        for (const auto& pot : result.pots) {
            folded_pot += pot.amount;
            require(pot.eligible == std::vector<Seat>{0}, "folded chips became eligible");
        }
        require(folded_pot == 250, "folded chips did not stay in the pot");
    }

    {
        const auto deck = deck_with({"2c", "As", "3d", "Ad", "Kh", "Qh", "Jh", "9h", "7s"});
        auto state = engine.start(make_setup({{10, 0, 600}, {20, 1, 300}}, 0,
                                             {50, 100, 0, AnteKind::none}, deck));
        engine.apply_action(*state, {ActionKind::raise_to, 600});
        engine.apply_action(*state, {ActionKind::call, 0});
        run_passive_to_terminal(engine, *state);
        const auto result = engine.result(*state);
        require(result.players[0].final_stack == 300 && result.players[1].final_stack == 600,
                "showdown uncalled refund is wrong");
        require(result.pots.size() == 1 && result.pots[0].amount == 600,
                "showdown uncalled amount stayed in the pot");
    }
}

void test_antes_and_blinds() {
    StandardHandEvaluator evaluator;
    HoldemHandEngine engine(evaluator);
    const auto deck = deck_with({});

    {
        auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 1000}}, 0,
                                             {50, 100, 10, AnteKind::per_player}, deck));
        const auto seat0 = engine.observe(*state, 0);
        const auto seat1 = engine.observe(*state, 1);
        const auto seat2 = engine.observe(*state, 2);
        require(seat0.pot == 180, "per-player ante pot is wrong");
        require(seat0.players[0].committed_this_hand == 10 && seat0.players[0].committed_this_street == 0,
                "button ante accounting is wrong");
        require(seat1.players[1].committed_this_hand == 60 && seat1.players[1].committed_this_street == 50,
                "small-blind ante accounting is wrong");
        require(seat2.players[2].committed_this_hand == 110 && seat2.players[2].committed_this_street == 100,
                "big-blind ante accounting is wrong");
        require(seat0.legal.call_cost == std::optional<Chips>(100),
                "antes reduced the amount to call");
    }

    {
        auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 1000}}, 0,
                                             {50, 100, 10, AnteKind::big_blind}, deck));
        const auto seat0 = engine.observe(*state, 0);
        const auto seat2 = engine.observe(*state, 2);
        require(seat0.pot == 160, "big-blind ante pot is wrong");
        require(seat2.players[2].committed_this_hand == 110 && seat2.players[2].committed_this_street == 100,
                "big-blind ante accounting is wrong");
        require(seat0.legal.call_cost == std::optional<Chips>(100),
                "big-blind ante reduced the amount to call");
    }

    {
        auto setup = make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 1000}}, 0,
                                {50, 100, 0, AnteKind::none}, deck);
        setup.blinds = BlindPositions{std::nullopt, 2};
        auto state = engine.start(setup);
        const auto observation = engine.observe(*state, 0);
        require(observation.blinds.has_value() && !observation.blinds->small_blind &&
                    observation.blinds->big_blind == 2,
                "dead small blind was not preserved in observation");
        require(observation.pot == 100, "dead small blind posted chips");
        require(observation.players[1].committed_this_hand == 0, "dead blind seat contributed chips");
        require(observation.legal.call_cost == std::optional<Chips>(100),
                "dead small blind changed the amount to call");
        require(acting(*state) == 0, "dead small blind changed the first actor");
    }

    {
        auto setup = make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 1000}}, 7,
                                {50, 100, 0, AnteKind::none}, deck);
        auto state = engine.start(setup);
        require(engine.observe(*state, 0).button == 7, "dead button was not preserved");
        require(acting(*state) == 2, "dead button derived the wrong first actor");
        require(engine.observe(*state, 0).hole_cards == HoleCards{deck[0], deck[3]},
                "dead button derived the wrong dealing order");
    }
}

void test_odd_chip() {
    StandardHandEvaluator evaluator;
    HoldemHandEngine engine(evaluator);
    const auto deck = deck_with({"2c", "4c", "6c", "3d", "5d", "7d",
                                 "As", "Ks", "Qs", "Js", "Ts"});
    auto state = engine.start(make_setup({{10, 0, 1000}, {20, 1, 1000}, {30, 2, 1000}}, 2,
                                         {50, 100, 1, AnteKind::per_player}, deck));
    require(acting(*state) == 2, "odd-chip hand started with the wrong actor");
    engine.apply_action(*state, {ActionKind::fold, 0});
    engine.apply_action(*state, {ActionKind::call, 0});
    engine.apply_action(*state, {ActionKind::check, 0});
    run_passive_to_terminal(engine, *state);
    const auto result = engine.result(*state);
    require(result.players[0].final_stack == 1001 && result.players[1].final_stack == 1000 &&
                result.players[2].final_stack == 999,
            "odd chip was not awarded clockwise from the button");
    Chips awarded = 0;
    for (const auto& pot : result.pots) awarded += pot.amount;
    require(awarded == 203, "odd-chip pot amount is wrong");
}

void test_all_in_runout() {
    StandardHandEvaluator evaluator;
    HoldemHandEngine engine(evaluator);
    const auto deck = deck_with({"As", "Kd", "Ah", "Kc", "2c", "7d", "9h", "Jc", "3s"});
    auto state = engine.start(make_setup({{10, 0, 100}, {20, 1, 100}}, 0,
                                         {50, 100, 0, AnteKind::none}, deck));
    engine.apply_action(*state, {ActionKind::call, 0});
    require(state->node_kind() == NodeKind::chance, "all-in preflop did not reach a chance node");
    require(!state->acting_seat().has_value(), "all-in runout has an actor");
    require(engine.observe(*state, 0).players[0].status == PlayerStatus::all_in &&
                engine.observe(*state, 0).players[1].status == PlayerStatus::all_in,
            "all-in status is wrong");
    std::size_t cards_dealt = 0;
    while (state->node_kind() == NodeKind::chance) {
        const auto outcomes = engine.chance_outcomes(*state);
        require(!outcomes.empty(), "all-in runout chance node is empty");
        engine.apply_chance(*state, outcomes.front().card);
        ++cards_dealt;
        require(cards_dealt <= 5, "all-in runout dealt too many cards");
        if (cards_dealt < 5) require(state->node_kind() == NodeKind::chance, "runout stopped for betting");
    }
    require(cards_dealt == 5, "all-in runout did not deal a full board");
    require(state->node_kind() == NodeKind::terminal, "all-in runout did not reach showdown");
    const auto result = engine.result(*state);
    require(result.players[0].final_stack + result.players[1].final_stack == 200,
            "all-in runout did not conserve chips");
}

void test_conservation() {
    StandardHandEvaluator evaluator;
    HoldemHandEngine engine(evaluator);
    const auto started = std::chrono::steady_clock::now();

    for (std::uint64_t seed = 0; seed < 2'000; ++seed) {
        std::mt19937_64 random(seed * 0x9E3779B97F4A7C15ULL + 0xD1B54A32D192ED03ULL);
        const unsigned count = 2 + static_cast<unsigned>(random() % 5);
        std::vector<SeatAssignment> players;
        Chips total = 0;
        for (unsigned seat = 0; seat < count; ++seat) {
            // Stacks are deliberately allowed below the big blind so short
            // blinds and all-in forced bets are exercised.
            const Chips stack = 1 + static_cast<Chips>(random() % 1'000);
            total += stack;
            players.push_back({1'000 + seat, static_cast<Seat>(seat), stack});
        }
        Stakes stakes;
        stakes.small_blind = 1 + static_cast<Chips>(random() % 10);
        stakes.big_blind = stakes.small_blind + 1 + static_cast<Chips>(random() % 10);
        switch (random() % 3) {
        case 1:
            stakes.ante_kind = AnteKind::per_player;
            stakes.ante = 1 + static_cast<Chips>(random() % std::max<Chips>(1, stakes.small_blind));
            break;
        case 2:
            stakes.ante_kind = AnteKind::big_blind;
            stakes.ante = 1 + static_cast<Chips>(random() % std::max<Chips>(1, stakes.small_blind));
            break;
        default:
            break;
        }
        auto deck = standard_deck();
        std::shuffle(deck.begin(), deck.end(), random);
        // The button may be a dead seat; explicit blinds occasionally include a
        // dead small blind, matching tournament hands.
        auto setup = make_setup(players, static_cast<Seat>(random() % (count + 2)), stakes, deck);
        if (random() % 2 == 0) {
            const auto big = static_cast<Seat>(random() % count);
            std::optional<Seat> small;
            if (random() % 2 == 0) {
                const auto candidate = static_cast<Seat>(random() % count);
                if (candidate != big) small = candidate;
            }
            setup.blinds = BlindPositions{small, big};
        }
        auto state = engine.start(setup);

        std::size_t guard = 0;
        while (state->node_kind() != NodeKind::terminal) {
            if (++guard > 2'000) throw std::runtime_error("seeded hand did not terminate");
            if (state->node_kind() == NodeKind::chance) {
                const auto outcomes = engine.chance_outcomes(*state);
                require(!outcomes.empty(), "seeded chance node is empty");
                engine.apply_chance(*state, outcomes[random() % outcomes.size()].card);
                continue;
            }
            const auto seat = acting(*state);
            const auto observation = engine.observe(*state, seat);
            const auto& legal = observation.legal;
            const auto choice = random() % 10;
            if (legal.can_check && choice < 4) {
                engine.apply_action(*state, {ActionKind::check, 0});
            } else if (legal.call_cost && choice < 7) {
                engine.apply_action(*state, {ActionKind::call, 0});
            } else if (legal.full_raise && choice < 8) {
                const auto minimum = legal.full_raise->minimum_to;
                const auto maximum = legal.full_raise->maximum_to;
                const auto span = static_cast<std::uint64_t>(maximum - minimum);
                const auto amount = minimum + static_cast<Chips>(span == 0 ? 0 : random() % (span + 1));
                engine.apply_action(*state, {ActionKind::raise_to, amount});
            } else if (legal.short_all_in_to && choice < 9) {
                engine.apply_action(*state, {ActionKind::raise_to, *legal.short_all_in_to});
            } else if (legal.can_fold) {
                engine.apply_action(*state, {ActionKind::fold, 0});
            } else if (legal.can_check) {
                engine.apply_action(*state, {ActionKind::check, 0});
            } else if (legal.call_cost) {
                engine.apply_action(*state, {ActionKind::call, 0});
            } else {
                throw std::runtime_error("decision node has no legal action");
            }
        }

        const auto result = engine.result(*state);
        require(result.players.size() == count, "seeded result field size is wrong");
        Chips final_total = 0;
        for (const auto& player : result.players) {
            require(player.final_stack >= 0, "seeded result has a negative stack");
            final_total = checked_add(final_total, player.final_stack);
            const auto original = std::find_if(players.begin(), players.end(), [&](const auto& entry) {
                return entry.player == player.player;
            });
            require(original != players.end(), "seeded result has an unknown player");
            require(player.net_chips == player.final_stack - original->stack,
                    "seeded result net chips are wrong");
        }
        require(final_total == total, "seeded hand did not conserve chips");
        for (const auto& pot : result.pots) {
            require(pot.amount > 0 && !pot.eligible.empty(), "seeded pot is invalid");
            std::set<Seat> eligible(pot.eligible.begin(), pot.eligible.end());
            require(eligible.size() == pot.eligible.size(), "seeded pot has duplicate eligibility");
            for (const auto seat : pot.eligible) require(seat < count, "seeded pot has an unknown seat");
        }
        const auto again = engine.result(*state);
        require(again.players.size() == result.players.size(), "result is not idempotent");
        for (std::size_t i = 0; i < result.players.size(); ++i)
            require(again.players[i].final_stack == result.players[i].final_stack &&
                        again.players[i].net_chips == result.players[i].net_chips,
                    "result is not idempotent");
        require(again.pots.size() == result.pots.size(), "result pots are not idempotent");
        for (std::size_t i = 0; i < result.pots.size(); ++i)
            require(again.pots[i].amount == result.pots[i].amount &&
                        again.pots[i].eligible == result.pots[i].eligible,
                    "result pots are not idempotent");
    }

    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
                             std::chrono::steady_clock::now() - started)
                             .count();
    std::cout << "Conservation: 2000 seeded hands in " << elapsed << " ms\n";
}

} // namespace

int main() {
    try {
        test_evaluator_census();
        test_evaluator_cross_checks();
        test_evaluator_ordering_and_validation();
        test_dealing_and_observation();
        test_validation_and_rollback();
        test_preflop_and_reopening_rules();
        test_postflop_rules();
        test_side_pots_and_refunds();
        test_antes_and_blinds();
        test_odd_chip();
        test_all_in_runout();
        test_conservation();
        std::cout << "All hand-engine and evaluator tests passed.\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
