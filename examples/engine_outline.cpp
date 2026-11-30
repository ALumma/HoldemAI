#include "holdem/game_runner.hpp"
#include "holdem/holdem_engine.hpp"
#include "holdem/phh_history.hpp"
#include "holdem/standard_evaluator.hpp"
#include "holdem/tournament.hpp"

#include <cstddef>
#include <iostream>
#include <random>
#include <string>

int main() {
    holdem::TournamentConfig config;
    config.seats = 3;
    config.starting_stack = 300;
    config.levels = {
        {{10, 20, 0, holdem::AnteKind::none}, 4},
        {{25, 50, 0, holdem::AnteKind::none}, 4},
        {{50, 100, 0, holdem::AnteKind::none}, 4},
    };
    config.prizes = {500, 250}; // Example prizes in cents.

    holdem::SingleTableTournament tournament(config, {10, 20, 30});
    const holdem::StandardHandEvaluator evaluator;
    const holdem::HoldemHandEngine engine(evaluator);
    const holdem::PotBetAbstraction abstraction;
    const holdem::UniformPolicy policy;
    const holdem::PhhHistoryCodec codec;
    std::mt19937_64 rng(20261130);

    std::size_t hands = 0;
    std::string last_history;
    while (!tournament.is_finished()) {
        const holdem::PlayedHand played =
            holdem::play_tournament_hand(engine, policy, abstraction, tournament, rng);
        last_history = codec.encode(played.record);
        ++hands;
        if (hands > 10'000) {
            std::cerr << "Tournament did not finish within the example bound.\n";
            return 1;
        }
    }

    const auto observation = tournament.observe();
    std::cout << "HoldemAI seeded single-table tournament\n"
              << "Players: " << static_cast<unsigned>(config.seats)
              << ", starting stack: " << config.starting_stack
              << ", blind levels: " << config.levels.size() << '\n'
              << "Hands played: " << hands << '\n'
              << "Final standings:\n";
    for (const auto& standing : observation.standings) {
        std::cout << "  player " << standing.player << ": " << standing.stack << " chips";
        if (standing.finishing_place) std::cout << ", place " << *standing.finishing_place;
        std::cout << '\n';
    }
    std::cout << "Prizes:\n";
    for (const auto& award : tournament.awards())
        std::cout << "  player " << award.player << ": " << award.amount << '\n';
    std::cout << "Last hand PHH bytes: " << last_history.size() << '\n'
              << "Concrete hand engine, evaluator, PHH NT history, and self-play runner are implemented.\n";
    return 0;
}
