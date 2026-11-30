#include "holdem/game_runner.hpp"
#include "holdem/holdem_engine.hpp"
#include "holdem/phh_history.hpp"
#include "holdem/standard_evaluator.hpp"
#include "holdem/tournament.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <iostream>
#include <numeric>
#include <random>
#include <set>
#include <span>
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
        if (a.player != b.player || a.final_stack != b.final_stack || a.net_chips != b.net_chips)
            return false;
    }
    if (left->pots.size() != right->pots.size()) return false;
    for (std::size_t i = 0; i < left->pots.size(); ++i) {
        if (left->pots[i].amount != right->pots[i].amount ||
            left->pots[i].eligible != right->pots[i].eligible)
            return false;
    }
    return true;
}

bool same_record(const HandRecord& left, const HandRecord& right) {
    if (left.rules_version != right.rules_version) return false;
    if (left.setup.id != right.setup.id || left.setup.button != right.setup.button) return false;
    if (left.setup.stakes.small_blind != right.setup.stakes.small_blind ||
        left.setup.stakes.big_blind != right.setup.stakes.big_blind ||
        left.setup.stakes.ante != right.setup.stakes.ante ||
        left.setup.stakes.ante_kind != right.setup.stakes.ante_kind)
        return false;
    if (left.setup.players.size() != right.setup.players.size()) return false;
    for (std::size_t i = 0; i < left.setup.players.size(); ++i) {
        const auto& a = left.setup.players[i];
        const auto& b = right.setup.players[i];
        if (a.player != b.player || a.seat != b.seat || a.stack != b.stack) return false;
    }
    if (!same_blinds(left.setup.blinds, right.setup.blinds)) return false;
    if (left.setup.deck != right.setup.deck) return false;
    if (left.events != right.events) return false;
    return same_result(left.result, right.result);
}

bool same_played_hand(const PlayedHand& left, const PlayedHand& right) {
    if (!same_result(left.result, right.result)) return false;
    return same_record(left.record, right.record);
}

HandSetup three_handed_setup() {
    HandSetup setup;
    setup.id = 42;
    setup.stakes = {10, 20, 0, AnteKind::none};
    setup.button = 1;
    setup.players = {{100, 0, 500}, {101, 1, 500}, {102, 2, 500}};
    setup.blinds = BlindPositions{Seat{2}, Seat{0}};
    setup.deck = deck_with_prefix({"As", "Kd", "Qh", "Jc", "Ts", "9h",
                                   "2c", "3d", "4h", "5s", "6c"});
    return setup;
}

class CallOrCheckPolicy final : public Policy {
public:
    [[nodiscard]] std::vector<double> probabilities(
        const DecisionInput&, std::span<const Action> candidates) const override {
        std::size_t chosen = candidates.size();
        for (std::size_t i = 0; i < candidates.size(); ++i)
            if (candidates[i].kind == ActionKind::call) chosen = i;
        if (chosen == candidates.size())
            for (std::size_t i = 0; i < candidates.size(); ++i)
                if (candidates[i].kind == ActionKind::check) chosen = i;
        if (chosen == candidates.size())
            for (std::size_t i = 0; i < candidates.size(); ++i)
                if (candidates[i].kind == ActionKind::fold) chosen = i;
        if (chosen == candidates.size())
            throw std::runtime_error("call/check policy has no usable candidate");
        std::vector<double> probabilities(candidates.size(), 0.0);
        probabilities[chosen] = 1.0;
        return probabilities;
    }
};

class IllegalCandidateAbstraction final : public ActionAbstraction {
public:
    [[nodiscard]] std::vector<Action> candidates(const DecisionInput&) const override {
        return {Action{ActionKind::raise_to, 1}};
    }
};

class EmptyAbstraction final : public ActionAbstraction {
public:
    [[nodiscard]] std::vector<Action> candidates(const DecisionInput&) const override {
        return {};
    }
};

class DuplicateAbstraction final : public ActionAbstraction {
public:
    [[nodiscard]] std::vector<Action> candidates(const DecisionInput&) const override {
        return {Action{ActionKind::fold}, Action{ActionKind::fold}};
    }
};

class MisalignedPolicy final : public Policy {
public:
    [[nodiscard]] std::vector<double> probabilities(
        const DecisionInput&, std::span<const Action>) const override {
        return {1.0};
    }
};

std::string quoted(const std::string& line) {
    return "\"" + line + "\",";
}

void require_in_order(const std::string& text, const std::vector<std::string>& lines,
                      const char* message) {
    std::size_t previous = 0;
    for (const auto& line : lines) {
        const auto position = text.find(quoted(line), previous);
        require(position != std::string::npos, message);
        previous = position + 1;
    }
}

void test_shuffled_deck() {
    std::mt19937_64 first(1234);
    std::mt19937_64 second(1234);
    const auto left = shuffled_deck(first);
    const auto right = shuffled_deck(second);
    require(left == right, "shuffled_deck is not deterministic for one seed");
    validate_cards(std::span<const Card>(left));

    std::set<std::uint8_t> ids;
    for (const auto card : left) require(ids.insert(card_id(card)).second, "shuffled deck repeats a card");
    require(ids.size() == 52, "shuffled deck is incomplete");

    std::mt19937_64 different(1235);
    const auto other = shuffled_deck(different);
    require(left != other, "different seeds produced the same deck");
}

void test_deterministic_play() {
    const HandSetup setup = three_handed_setup();
    const StandardHandEvaluator evaluator;
    const HoldemHandEngine engine(evaluator);
    const PotBetAbstraction abstraction;
    const UniformPolicy policy;

    std::mt19937_64 first(777);
    const PlayedHand left = play_hand(engine, policy, abstraction, setup, first);
    std::mt19937_64 second(777);
    const PlayedHand right = play_hand(engine, policy, abstraction, setup, second);
    require(same_played_hand(left, right), "same-seed play is not deterministic");
    require(left.record.rules_version == kGameRunRulesVersion, "runner rules version missing");
    require(left.record.result.has_value(), "played hand has no terminal result");
    require(!left.record.events.empty(), "played hand recorded no events");

    std::mt19937_64 different(778);
    const PlayedHand other = play_hand(engine, policy, abstraction, setup, different);
    require(!same_record(left.record, other.record), "different seeds produced identical play");
}

void test_invalid_deck_and_candidates() {
    const StandardHandEvaluator evaluator;
    const HoldemHandEngine engine(evaluator);
    const PotBetAbstraction abstraction;
    const UniformPolicy policy;

    HandSetup missing = three_handed_setup();
    missing.deck.reset();
    std::mt19937_64 rng(9);
    rejects([&] { (void)play_hand(engine, policy, abstraction, missing, rng); });

    HandSetup duplicate = three_handed_setup();
    (*duplicate.deck)[1] = (*duplicate.deck)[0];
    rejects([&] { (void)play_hand(engine, policy, abstraction, duplicate, rng); });

    const HandSetup setup = three_handed_setup();
    const IllegalCandidateAbstraction illegal;
    rejects([&] { (void)play_hand(engine, policy, illegal, setup, rng); });

    const EmptyAbstraction empty;
    rejects([&] { (void)play_hand(engine, policy, empty, setup, rng); });

    const DuplicateAbstraction duplicate_candidates;
    rejects([&] { (void)play_hand(engine, policy, duplicate_candidates, setup, rng); });

    const MisalignedPolicy misaligned;
    rejects([&] { (void)play_hand(engine, misaligned, abstraction, setup, rng); });

    // A legal one-action abstraction still plays through the public interface.
    class FoldOnly final : public ActionAbstraction {
    public:
        [[nodiscard]] std::vector<Action> candidates(const DecisionInput&) const override {
            return {Action{ActionKind::fold}};
        }
    } fold_only;
    const PlayedHand folded = play_hand(engine, policy, fold_only, setup, rng);
    require(folded.record.result.has_value(), "fold-only play did not settle");
    require(folded.record.events.size() == 2, "fold-only three-handed play should record two folds");
    int folds = 0;
    for (const auto& event : folded.record.events)
        if (const auto* action = std::get_if<Action>(&event);
            action && action->kind == ActionKind::fold)
            ++folds;
    require(folds == 2, "fold-only play recorded the wrong actions");
}

void test_cross_module_phh_round_trip() {
    const HandSetup setup = three_handed_setup();
    const StandardHandEvaluator evaluator;
    const HoldemHandEngine engine(evaluator);
    const PotBetAbstraction abstraction;
    const CallOrCheckPolicy policy;
    std::mt19937_64 rng(2026);
    const PlayedHand played = play_hand(engine, policy, abstraction, setup, rng);

    const auto& record = played.record;
    require(record.events.size() == 17, "call/check fixture recorded the wrong event count");
    std::vector<Card> board;
    for (const auto& event : record.events)
        if (const auto* card = std::get_if<Card>(&event)) board.push_back(*card);
    require(board.size() == 5, "call/check fixture did not reach a five-card board");
    require(record.result.has_value(), "call/check fixture has no result");

    const PhhHistoryCodec codec;
    const std::string text = codec.encode(record);

    // PHH order for button 1 is seats [2, 0, 1]. The engine deals two rounds
    // starting with seat 2, so the hole lines must be in that exact order before
    // any player action.
    const std::vector<std::string> hole_lines = {
        "d dh p1 AsJc",
        "d dh p2 KdTs",
        "d dh p3 Qh9h",
    };
    require_in_order(text, hole_lines, "PHH hole dealing order is wrong");
    const auto first_action = text.find(quoted("p3 cc"));
    require(first_action != std::string::npos, "first preflop action missing");
    for (const auto& line : hole_lines)
        require(text.find(quoted(line)) < first_action, "hole dealing must precede player actions");

    // Grouped flop and one-card turn/river lines, matching record order.
    const std::string flop = "d db " + to_string(board[0]) + to_string(board[1]) + to_string(board[2]);
    const std::string turn = "d db " + to_string(board[3]);
    const std::string river = "d db " + to_string(board[4]);
    require_in_order(text, {flop, turn, river}, "PHH board groups are missing or out of order");

    const std::vector<std::string> action_lines = {
        "p3 cc", "p1 cc", "p2 cc",
        "p1 cc", "p2 cc", "p3 cc",
        "p1 cc", "p2 cc", "p3 cc",
        "p1 cc", "p2 cc", "p3 cc",
    };
    require_in_order(text, action_lines, "PHH action order is wrong");

    const std::vector<Seat> order = {Seat{2}, Seat{0}, Seat{1}};
    std::string result_line = "_holdemai_result = { players = [";
    for (std::size_t i = 0; i < order.size(); ++i) {
        const auto setup_player = std::find_if(setup.players.begin(), setup.players.end(),
                                                [&](const SeatAssignment& seat) {
                                                    return seat.seat == order[i];
                                                });
        require(setup_player != setup.players.end(), "PHH order references a missing setup player");
        const auto player = std::find_if(record.result->players.begin(), record.result->players.end(),
                                         [&](const PlayerResult& entry) {
                                             return entry.player == setup_player->player;
                                         });
        require(player != record.result->players.end(), "result is missing a PHH player");
        if (i != 0) result_line += ", ";
        result_line += "[" + std::to_string(player->final_stack) + ", " +
                       std::to_string(player->net_chips) + "]";
    }
    result_line += "], pots = [";
    for (std::size_t i = 0; i < record.result->pots.size(); ++i) {
        const auto& pot = record.result->pots[i];
        if (i != 0) result_line += ", ";
        result_line += "{ amount = " + std::to_string(pot.amount) + ", eligible = [";
        for (std::size_t j = 0; j < pot.eligible.size(); ++j) {
            if (j != 0) result_line += ", ";
            result_line += std::to_string(static_cast<unsigned>(pot.eligible[j]));
        }
        result_line += "] }";
    }
    result_line += "] }";
    require(text.find(result_line) != std::string::npos, "PHH result or pots are wrong");

    const HandRecord decoded = codec.decode(text);
    require(same_record(record, decoded), "cross-module PHH round trip is not exact");
    require(codec.encode(decoded) == text, "cross-module PHH re-encode is not deterministic");
}

Chips total_chips(const Tournament& tournament) {
    Chips total = 0;
    for (const auto& standing : tournament.observe().standings) total += standing.stack;
    return total;
}

std::vector<std::int64_t> prize_schedule(std::uint8_t seats) {
    switch (seats) {
    case 2: return {300, 100};
    case 3: return {400, 200, 100};
    default: return {500, 300, 100};
    }
}

void test_tournament_self_play() {
    const StandardHandEvaluator evaluator;
    const HoldemHandEngine engine(evaluator);
    const PotBetAbstraction abstraction;
    const UniformPolicy policy;

    for (const std::uint8_t seats : {std::uint8_t{2}, std::uint8_t{3}, std::uint8_t{4}}) {
        for (const std::uint64_t seed : {std::uint64_t{1}, std::uint64_t{2}}) {
            TournamentConfig config;
            config.seats = seats;
            config.starting_stack = 200;
            config.levels = {
                {{10, 20, 0, AnteKind::none}, 3},
                {{25, 50, 0, AnteKind::none}, 3},
                {{50, 100, 0, AnteKind::none}, 3},
            };
            config.prizes = prize_schedule(seats);
            std::vector<PlayerId> players;
            for (std::uint8_t seat = 0; seat < seats; ++seat) players.push_back(1000 + seat);
            SingleTableTournament tournament(config, players);

            const Chips starting_total = static_cast<Chips>(seats) * config.starting_stack;
            std::mt19937_64 rng(seed * 100 + seats);
            std::size_t hands = 0;
            while (!tournament.is_finished()) {
                require(hands < 2000, "seeded tournament did not terminate");
                const PlayedHand played = play_tournament_hand(engine, policy, abstraction, tournament, rng);
                require(played.record.result.has_value(), "tournament hand lacks a result");
                ++hands;
                require(total_chips(tournament) == starting_total,
                        "tournament chips changed during a hand");
            }
            require(total_chips(tournament) == starting_total,
                    "finished tournament does not conserve chips");

            const auto awards = tournament.awards();
            require(awards.size() == seats, "awards cover the wrong number of seats");
            std::int64_t pool = std::accumulate(config.prizes.begin(), config.prizes.end(), std::int64_t{0});
            std::int64_t paid = 0;
            for (const auto& award : awards) {
                require(award.amount >= 0, "negative prize award");
                paid += award.amount;
            }
            require(paid == pool, "prize pool was not preserved");
        }
    }
}

void test_tournament_replay() {
    const StandardHandEvaluator evaluator;
    const HoldemHandEngine engine(evaluator);
    const PotBetAbstraction abstraction;
    const UniformPolicy policy;

    TournamentConfig config;
    config.seats = 3;
    config.starting_stack = 300;
    config.levels = {
        {{10, 20, 0, AnteKind::none}, 3},
        {{25, 50, 0, AnteKind::none}, 3},
        {{50, 100, 0, AnteKind::none}, 3},
    };
    config.prizes = {400, 200, 100};

    const auto run = [&](std::uint64_t seed) {
        SingleTableTournament tournament(config, {71, 72, 73});
        std::mt19937_64 rng(seed);
        std::vector<HandRecord> records;
        while (!tournament.is_finished())
            records.push_back(play_tournament_hand(engine, policy, abstraction, tournament, rng).record);
        return records;
    };

    const auto first = run(99);
    const auto second = run(99);
    require(first.size() == second.size(), "same-seed tournaments played different hand counts");
    for (std::size_t i = 0; i < first.size(); ++i)
        require(same_record(first[i], second[i]), "same-seed tournament replay diverged");
    const auto third = run(100);
    require(first.size() != third.size() || !same_record(first.front(), third.front()),
            "different tournament seeds produced identical play");
}

} // namespace

int main() {
    try {
        test_shuffled_deck();
        test_deterministic_play();
        test_invalid_deck_and_candidates();
        test_cross_module_phh_round_trip();
        test_tournament_self_play();
        test_tournament_replay();
        std::cout << "All game-runner tests passed.\n";
    } catch (const std::exception& error) {
        std::cerr << "FAILED: " << error.what() << '\n';
        return 1;
    }
}
