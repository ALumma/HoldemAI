#pragma once

#include "holdem/evaluator.hpp"
#include "holdem/hand_engine.hpp"

namespace holdem {

// Deterministic no-limit Texas Hold'em hand engine.
//
// Dealing: HandSetup::deck must contain all 52 distinct cards in deal order.
// start() deals two hole-card rounds starting with the first live seat clockwise
// from the button (the button/small blind is first heads-up), then posting antes,
// blinds, and forced bets. Board cards are never selected internally: they are
// offered by chance_outcomes() as the unseen cards and installed one at a time by
// apply_chance() in flop/turn/river order without burns. Applying the remaining
// deck in order therefore reproduces the caller-supplied deal.
//
// Rules: antes are dead money; blinds and bets form the live wager. A short
// all-in does not reopen betting by itself, but cumulative short all-ins that
// reach a full raise do. Full raises reopen betting. A player who checked must
// act again after a bet, and may check-raise. Pots are layered by contribution,
// folded chips stay in the pots but are ineligible, uncalled wagers are refunded,
// and odd chips are awarded clockwise from the first seat after the button.
class HoldemHandEngine final : public HandEngine {
public:
    explicit HoldemHandEngine(const HandEvaluator& evaluator);

    [[nodiscard]] std::unique_ptr<HandState> start(const HandSetup& setup) const override;
    [[nodiscard]] LegalActions legal_actions(const HandState& state) const override;
    [[nodiscard]] PlayerObservation observe(const HandState& state, Seat viewer) const override;
    void apply_action(HandState& state, const Action& action) const override;
    [[nodiscard]] std::vector<ChanceOutcome> chance_outcomes(const HandState& state) const override;
    void apply_chance(HandState& state, Card card) const override;
    [[nodiscard]] HandResult result(const HandState& state) const override;

private:
    const HandEvaluator* evaluator_;
};

} // namespace holdem
