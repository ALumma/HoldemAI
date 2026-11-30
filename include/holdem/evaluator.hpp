#pragma once

#include "holdem/types.hpp"

#include <span>

namespace holdem {

struct HandRank {
    // Adapter normalizes the chosen evaluator's ordering: larger is stronger.
    std::uint32_t value;
};

// Replaceable adapter around a validated five-to-seven-card evaluator.
class HandEvaluator {
public:
    virtual ~HandEvaluator() = default;
    [[nodiscard]] virtual HandRank evaluate(std::span<const Card> cards) const = 0;
};

// Standard high-hand evaluator. HandRank::value is
// category << 20 | rank1 << 16 | rank2 << 12 | rank3 << 8 | rank4 << 4 | rank5,
// with descending rank values (2..14) and unused trailing slots set to zero.
// Categories: 0 high card, 1 pair, 2 two pair, 3 trips, 4 straight, 5 flush,
// 6 full house, 7 four of a kind, 8 straight flush. An ace-low straight is
// five-high. Inputs must contain five to seven distinct valid cards.
class StandardHandEvaluator final : public HandEvaluator {
public:
    [[nodiscard]] HandRank evaluate(std::span<const Card> cards) const override;
};

} // namespace holdem
