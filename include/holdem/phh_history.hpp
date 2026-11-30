#pragma once

#include "holdem/history.hpp"

#include <string>
#include <string_view>

namespace holdem {

// Strict PHH-compatible codec for no-limit Texas hold'em ("NT") hand records.
//
// The encoded file contains the PHH required fields (variant, antes,
// blinds_or_straddles, min_bet, starting_stacks, actions) plus private
// `_holdemai_*` fields needed to reproduce the internal engine record. The
// supported optional PHH fields are accepted and ignored on decode. Unknown
// fields, TOML null values, other variants, multi-board hands, floating-point
// required amounts, and trailing data are rejected.
//
// Player arrays use the PHH positional order: begin at the first live seat
// clockwise from the button and end at the last live seat before the button
// (the button itself when live). That is SB, BB, ..., button for three or more
// players and [big blind, button/small blind] heads-up. Heads-up antes and
// blinds use the documented PHH reversal: array index zero carries the
// button/small-blind amount and index one carries the big-blind amount.
// `_holdemai_seats` records the engine seat for each PHH player and
// `_holdemai_button`/`_holdemai_blinds` preserve dead-button and dead-blind
// positions.
//
// A complete 52-card `HandSetup::deck` is mandatory. Hole cards are derived
// from the documented engine deal order; events contain only board `Card`
// entries and player `Action` entries. `_holdemai_event_kinds` is parallel to
// `HandRecord::events` and disambiguates check from call. Board cards are
// grouped as one three-card flop, then one turn, then one river. Decode returns
// `setup.players` and `result.players` sorted by ascending engine seat.
class PhhHistoryCodec final : public HistoryCodec {
public:
    [[nodiscard]] std::string encode(const HandRecord&) const override;
    [[nodiscard]] HandRecord decode(std::string_view) const override;
};

} // namespace holdem
