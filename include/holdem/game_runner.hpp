#pragma once

#include "holdem/hand_engine.hpp"
#include "holdem/history.hpp"
#include "holdem/training.hpp"

#include <array>
#include <random>
#include <string_view>

namespace holdem {

// Version tag stored in every HandRecord produced by this adapter.
inline constexpr std::string_view kGameRunRulesVersion = "holdemai-game-runner-v1";

// A complete deterministic self-play hand: the reproducible record and the
// terminal settlement returned by the engine. The record owns the same result.
struct PlayedHand {
    HandRecord record;
    HandResult result;
};

// Deterministic Fisher-Yates shuffle of standard_deck() driven only by the
// caller-owned RNG. Rejection sampling avoids modulo bias, and the algorithm is
// explicit rather than using a standard-library distribution whose output can
// vary between implementations. The same seed therefore reproduces the deck.
[[nodiscard]] std::array<Card, 52> shuffled_deck(std::mt19937_64& rng);

// Play one hand to terminal using only public engine, policy, and abstraction
// interfaces.
//
// Requirements and guarantees:
//  - setup.deck must contain all 52 cards; a missing deck is rejected before a
//    state is created.
//  - At decision nodes the acting player is observed, the abstraction supplies
//    the candidates, the policy supplies aligned finite probabilities, and one
//    candidate is sampled with the caller-owned RNG. Illegal, duplicate, or
//    misaligned candidates and probabilities are rejected before the engine
//    state changes.
//  - At chance nodes the engine's explicit outcomes are sampled with the same
//    RNG; hidden deck cards are never drawn by this adapter.
//  - record.events contains each applied board Card and Action in application
//    order. Hole cards are represented by record.setup.deck, matching
//    PhhHistoryCodec's reproduction rules.
//  - The policy receives an empty TournamentObservation. This is a hand-level
//    adapter; policies requiring tournament context must be wrapped by callers
//    that own that context. The adapter never mutates a tournament, and it only
//    reads the engine's terminal result.
//  - A generous event bound converts a non-terminating policy or engine bug
//    into an exception instead of an infinite loop.
[[nodiscard]] PlayedHand play_hand(const HandEngine& engine, const Policy& policy,
                                   const ActionAbstraction& abstraction,
                                   const HandSetup& setup, std::mt19937_64& rng);

// Play one tournament hand: take tournament.next_hand(), install a seeded
// shuffled deck, play it with play_hand(), then commit the terminal result with
// tournament.finish_hand(). The caller owns the RNG and explicitly requests
// tournament mutation with this helper. Returned record and result are the same
// objects produced before settlement was committed.
[[nodiscard]] PlayedHand play_tournament_hand(const HandEngine& engine, const Policy& policy,
                                              const ActionAbstraction& abstraction,
                                              Tournament& tournament, std::mt19937_64& rng);

} // namespace holdem
