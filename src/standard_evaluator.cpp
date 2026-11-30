#include "holdem/standard_evaluator.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <span>
#include <stdexcept>
#include <vector>

namespace holdem {
namespace {

constexpr std::uint32_t category_shift = 20;
constexpr std::uint32_t rank_shift = 4;

[[nodiscard]] std::uint32_t encode(std::uint32_t category, std::array<unsigned, 5> ranks) {
    std::uint32_t value = category << category_shift;
    for (std::size_t i = 0; i < ranks.size(); ++i)
        value |= static_cast<std::uint32_t>(ranks[i]) << (16 - static_cast<int>(i) * rank_shift);
    return value;
}

// Highest rank of any five-card straight in the rank mask. The wheel is
// reported as five-high. Returns zero when no straight is present.
[[nodiscard]] unsigned straight_high(std::uint16_t mask) {
    for (unsigned high = 14; high >= 5; --high) {
        bool found = true;
        for (unsigned offset = 0; offset < 5; ++offset) {
            if ((mask & (std::uint16_t{1} << (high - offset))) == 0) {
                found = false;
                break;
            }
        }
        if (found) return high;
    }
    constexpr std::uint16_t wheel = (std::uint16_t{1} << 14) | (std::uint16_t{1} << 5) |
                                    (std::uint16_t{1} << 4) | (std::uint16_t{1} << 3) |
                                    (std::uint16_t{1} << 2);
    if ((mask & wheel) == wheel) return 5;
    return 0;
}

[[nodiscard]] std::uint32_t evaluate_five(std::span<const Card> cards) {
    std::array<unsigned, 15> counts{};
    std::array<unsigned, 4> suits{};
    std::uint16_t mask = 0;
    for (const auto card : cards) {
        const auto rank = static_cast<unsigned>(card.rank);
        const auto suit = static_cast<unsigned>(card.suit);
        ++counts[rank];
        ++suits[suit];
        mask |= std::uint16_t{1} << rank;
    }
    const bool flush = suits[0] == 5 || suits[1] == 5 || suits[2] == 5 || suits[3] == 5;
    const auto straight = straight_high(mask);

    if (flush && straight != 0) return encode(8, {straight, 0, 0, 0, 0});

    for (unsigned rank = 14; rank >= 2; --rank) {
        if (counts[rank] == 4) {
            for (unsigned kicker = 14; kicker >= 2; --kicker)
                if (kicker != rank && counts[kicker] != 0)
                    return encode(7, {rank, kicker, 0, 0, 0});
        }
    }

    unsigned trips = 0;
    unsigned pair = 0;
    for (unsigned rank = 14; rank >= 2; --rank) {
        if (counts[rank] == 3) {
            trips = rank;
            break;
        }
    }
    if (trips != 0) {
        for (unsigned rank = 14; rank >= 2; --rank) {
            if (rank != trips && counts[rank] >= 2) {
                pair = rank;
                break;
            }
        }
        if (pair != 0) return encode(6, {trips, pair, 0, 0, 0});
    }

    if (flush) {
        std::array<unsigned, 5> ranks{};
        std::size_t slot = 0;
        for (unsigned rank = 14; rank >= 2 && slot < ranks.size(); --rank)
            if (counts[rank] != 0) ranks[slot++] = rank;
        return encode(5, ranks);
    }

    if (straight != 0) return encode(4, {straight, 0, 0, 0, 0});

    if (trips != 0) {
        std::array<unsigned, 2> kickers{};
        std::size_t slot = 0;
        for (unsigned rank = 14; rank >= 2 && slot < kickers.size(); --rank)
            if (rank != trips && counts[rank] != 0) kickers[slot++] = rank;
        return encode(3, {trips, kickers[0], kickers[1], 0, 0});
    }

    std::array<unsigned, 2> pairs{};
    std::size_t pair_count = 0;
    for (unsigned rank = 14; rank >= 2 && pair_count < pairs.size(); --rank)
        if (counts[rank] == 2) pairs[pair_count++] = rank;
    if (pair_count == 2) {
        for (unsigned rank = 14; rank >= 2; --rank) {
            if (rank != pairs[0] && rank != pairs[1] && counts[rank] != 0)
                return encode(2, {pairs[0], pairs[1], rank, 0, 0});
        }
    }

    if (pair_count == 1) {
        std::array<unsigned, 3> kickers{};
        std::size_t slot = 0;
        for (unsigned rank = 14; rank >= 2 && slot < kickers.size(); --rank)
            if (rank != pairs[0] && counts[rank] != 0) kickers[slot++] = rank;
        return encode(1, {pairs[0], kickers[0], kickers[1], kickers[2], 0});
    }

    std::array<unsigned, 5> ranks{};
    std::size_t slot = 0;
    for (unsigned rank = 14; rank >= 2 && slot < ranks.size(); --rank)
        if (counts[rank] != 0) ranks[slot++] = rank;
    return encode(0, ranks);
}

} // namespace

HandRank StandardHandEvaluator::evaluate(std::span<const Card> cards) const {
    if (cards.size() < 5 || cards.size() > 7)
        throw std::invalid_argument("evaluator requires five to seven cards");
    validate_cards(cards);

    if (cards.size() == 5) return {evaluate_five(cards)};

    std::uint32_t best = 0;
    std::array<Card, 5> chosen{};
    for (std::size_t a = 0; a + 5 <= cards.size(); ++a) {
        for (std::size_t b = a + 1; b + 3 <= cards.size(); ++b) {
            for (std::size_t c = b + 1; c + 2 <= cards.size(); ++c) {
                for (std::size_t d = c + 1; d + 1 <= cards.size(); ++d) {
                    for (std::size_t e = d + 1; e < cards.size(); ++e) {
                        chosen = {cards[a], cards[b], cards[c], cards[d], cards[e]};
                        best = std::max(best, evaluate_five(chosen));
                    }
                }
            }
        }
    }
    return {best};
}

} // namespace holdem
