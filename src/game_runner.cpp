#include "holdem/game_runner.hpp"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

namespace holdem {
namespace {

// Every recorded event is either a board card (at most five) or a player action.
// A legal no-limit hand spends at least one chip per call or raise, so real hands
// stay far below this bound. It exists only to turn a non-terminating policy or
// engine defect into a deterministic exception.
constexpr std::size_t kMaximumRecordedEvents = 1'000'000;

// Rejection sampling over the full 64-bit RNG output. `0 - bound` is 2^64 mod
// bound in unsigned arithmetic; rejecting smaller values removes modulo bias.
[[nodiscard]] std::uint64_t bounded_draw(std::mt19937_64& rng, std::uint64_t bound) {
    if (bound == 0) throw std::invalid_argument("bounded draw requires a positive bound");
    const std::uint64_t threshold = (std::uint64_t{0} - bound) % bound;
    for (;;) {
        const std::uint64_t value = rng();
        if (value >= threshold) return value % bound;
    }
}

void validate_candidates(const LegalActions& legal, std::span<const Action> candidates) {
    if (candidates.empty()) throw std::invalid_argument("action abstraction returned no candidates");
    for (std::size_t i = 0; i < candidates.size(); ++i) {
        if (!is_legal(legal, candidates[i]))
            throw std::invalid_argument("action abstraction returned an illegal candidate");
        if (std::find(candidates.begin(), candidates.begin() + static_cast<std::ptrdiff_t>(i),
                      candidates[i]) != candidates.begin() + static_cast<std::ptrdiff_t>(i))
            throw std::invalid_argument("action abstraction returned duplicate candidates");
    }
}

} // namespace

std::array<Card, 52> shuffled_deck(std::mt19937_64& rng) {
    auto deck = standard_deck();
    for (std::size_t remaining = deck.size(); remaining > 1; --remaining) {
        const auto index = static_cast<std::size_t>(
            bounded_draw(rng, static_cast<std::uint64_t>(remaining)));
        std::swap(deck[remaining - 1], deck[index]);
    }
    return deck;
}

PlayedHand play_hand(const HandEngine& engine, const Policy& policy,
                     const ActionAbstraction& abstraction,
                     const HandSetup& setup, std::mt19937_64& rng) {
    // Validate the mandatory deck before creating any mutable state.
    if (!setup.deck) throw std::invalid_argument("play_hand requires an engaged setup.deck");

    HandRecord record;
    record.rules_version = std::string(kGameRunRulesVersion);
    record.setup = setup;
    record.events.reserve(64);

    auto state = engine.start(setup);
    if (!state) throw std::logic_error("engine.start returned a null hand state");

    while (state->node_kind() != NodeKind::terminal) {
        if (record.events.size() >= kMaximumRecordedEvents)
            throw std::runtime_error("hand did not terminate within the event bound");

        switch (state->node_kind()) {
        case NodeKind::decision: {
            const auto actor = state->acting_seat();
            if (!actor) throw std::logic_error("decision node has no acting seat");

            DecisionInput input;
            input.hand = engine.observe(*state, *actor);
            // Empty hand-level tournament snapshot; see game_runner.hpp.
            input.tournament = TournamentObservation{};

            const auto legal = engine.legal_actions(*state);
            const auto candidates = abstraction.candidates(input);
            validate_candidates(legal, candidates);

            const auto probabilities = policy.probabilities(input, candidates);
            if (probabilities.size() != candidates.size())
                throw std::invalid_argument("policy probabilities do not align with candidates");
            validate_probabilities(probabilities);

            const auto choice = sample_action(probabilities, rng);
            if (choice >= candidates.size())
                throw std::logic_error("sampled candidate index is out of range");

            const Action action = candidates[choice];
            engine.apply_action(*state, action);
            record.events.emplace_back(action);
            break;
        }
        case NodeKind::chance: {
            const auto outcomes = engine.chance_outcomes(*state);
            if (outcomes.empty()) throw std::logic_error("chance node has no outcomes");

            std::vector<double> probabilities;
            probabilities.reserve(outcomes.size());
            for (const auto& outcome : outcomes) probabilities.push_back(outcome.probability);
            validate_probabilities(probabilities);

            const auto choice = sample_action(probabilities, rng);
            if (choice >= outcomes.size())
                throw std::logic_error("sampled chance index is out of range");

            const Card card = outcomes[choice].card;
            engine.apply_chance(*state, card);
            record.events.emplace_back(card);
            break;
        }
        case NodeKind::terminal:
            break;
        default:
            throw std::logic_error("unknown hand node kind");
        }
    }

    HandResult result = engine.result(*state);
    record.result = result;
    return PlayedHand{std::move(record), std::move(result)};
}

PlayedHand play_tournament_hand(const HandEngine& engine, const Policy& policy,
                                const ActionAbstraction& abstraction,
                                Tournament& tournament, std::mt19937_64& rng) {
    HandSetup setup = tournament.next_hand();
    setup.deck = shuffled_deck(rng);
    PlayedHand played = play_hand(engine, policy, abstraction, setup, rng);
    tournament.finish_hand(setup.id, played.result);
    return played;
}

} // namespace holdem
