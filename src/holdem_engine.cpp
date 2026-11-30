#include "holdem/holdem_engine.hpp"

#include <algorithm>
#include <array>
#include <cstdint>
#include <functional>
#include <memory>
#include <optional>
#include <set>
#include <span>
#include <stdexcept>
#include <utility>
#include <vector>

namespace holdem {
namespace {

constexpr unsigned kSeatCount = 256;
constexpr std::size_t kMaxPlayers = 23; // 2 * N + 5 <= 52

[[nodiscard]] bool is_live_player(const auto& player) { return !player.folded; }
[[nodiscard]] bool is_active_player(const auto& player) { return !player.folded && player.stack > 0; }

[[nodiscard]] std::optional<Seat> next_live_after(const std::vector<Seat>& seats, Seat from) {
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

[[nodiscard]] bool contains_seat(const std::vector<Seat>& seats, Seat seat) {
    return std::find(seats.begin(), seats.end(), seat) != seats.end();
}

struct EnginePlayer {
    PlayerId player = 0;
    Seat seat = 0;
    Chips starting_stack = 0;
    Chips stack = 0;
    Chips street = 0;
    Chips wagered = 0; // Live wagers across all streets, including blinds.
    Chips ante = 0;    // Dead antes, never refunded as an uncalled wager.
    HoleCards hole{};
    bool folded = false;
    std::uint64_t last_action_seq = 0;
};

class HandStateImpl final : public HandState {
public:
    const HandEvaluator* evaluator = nullptr;
    HandId hand = 0;
    Stakes stakes;
    Seat button = 0;
    std::optional<BlindPositions> declared_blinds;
    BlindPositions blind_positions{std::nullopt, 0};
    std::vector<EnginePlayer> players;
    std::vector<Card> board;
    Street street = Street::preflop;
    std::uint64_t seen = 0;
    std::array<Card, 52> deck{};
    std::size_t deck_cursor = 0;
    bool terminal = false;
    std::optional<HandResult> settled;
    std::vector<BettingEvent> betting_history;
    std::optional<Seat> actor;
    std::vector<bool> pending;
    Chips current_bet = 0;
    Chips last_full_bet = 0;
    Chips raise_increment = 0;
    std::uint64_t last_full_raise_seq = 0;
    std::uint64_t action_seq = 0;

    [[nodiscard]] std::unique_ptr<HandState> clone() const override {
        return std::make_unique<HandStateImpl>(*this);
    }

    [[nodiscard]] NodeKind node_kind() const override {
        if (terminal) return NodeKind::terminal;
        return actor ? NodeKind::decision : NodeKind::chance;
    }

    [[nodiscard]] std::optional<Seat> acting_seat() const override { return actor; }

    [[nodiscard]] std::optional<std::size_t> index_of_seat(Seat seat) const {
        for (std::size_t i = 0; i < players.size(); ++i)
            if (players[i].seat == seat) return i;
        return std::nullopt;
    }

    [[nodiscard]] std::size_t live_count() const {
        std::size_t count = 0;
        for (const auto& player : players)
            if (is_live_player(player)) ++count;
        return count;
    }

    [[nodiscard]] std::size_t active_count() const {
        std::size_t count = 0;
        for (const auto& player : players)
            if (is_active_player(player)) ++count;
        return count;
    }

    [[nodiscard]] Chips pot_total() const {
        Chips total = 0;
        for (const auto& player : players) {
            total = checked_add(total, player.ante);
            total = checked_add(total, player.wagered);
        }
        return total;
    }

    [[nodiscard]] Chips owed(const EnginePlayer& player) const {
        return current_bet > player.street ? current_bet - player.street : 0;
    }

    void advance_deck_cursor() {
        while (deck_cursor < deck.size() &&
               (seen & (std::uint64_t{1} << card_id(deck[deck_cursor]))) != 0)
            ++deck_cursor;
    }

    [[nodiscard]] std::optional<Card> next_deck_card() const {
        for (std::size_t i = deck_cursor; i < deck.size(); ++i)
            if ((seen & (std::uint64_t{1} << card_id(deck[i]))) == 0) return deck[i];
        return std::nullopt;
    }

    [[nodiscard]] std::optional<Seat> next_pending_after(Seat from) const {
        std::optional<Seat> best;
        unsigned best_distance = kSeatCount + 1;
        for (std::size_t i = 0; i < players.size(); ++i) {
            if (!pending[i]) continue;
            unsigned distance = (static_cast<unsigned>(players[i].seat) + kSeatCount - from) % kSeatCount;
            if (distance == 0) distance = kSeatCount;
            if (distance < best_distance) {
                best_distance = distance;
                best = players[i].seat;
            }
        }
        return best;
    }

    [[nodiscard]] bool can_raise_for(std::size_t index) const {
        const auto& player = players[index];
        if (player.folded || player.stack == 0) return false;
        if (player.last_action_seq != 0 && last_full_raise_seq <= player.last_action_seq) return false;
        for (std::size_t other = 0; other < players.size(); ++other)
            if (other != index && is_active_player(players[other])) return true;
        return false;
    }

    [[nodiscard]] LegalActions legal_for(std::size_t index) const {
        LegalActions legal;
        const auto& player = players[index];
        if (player.folded || player.stack == 0) return legal;

        legal.can_fold = true;
        const auto cost = owed(player);
        if (cost > 0) {
            legal.call_cost = std::min(cost, player.stack);
        } else {
            legal.can_check = true;
        }

        if (can_raise_for(index)) {
            const auto maximum_to = checked_add(player.street, player.stack);
            if (maximum_to > current_bet) {
                // When only an incomplete opening wager exists, completing to
                // the big blind is the minimum full bet. Otherwise a full raise
                // adds the last full raise increment to the current bet.
                const auto minimum_to = current_bet < stakes.big_blind
                                            ? stakes.big_blind
                                            : checked_add(current_bet, raise_increment);
                if (maximum_to >= minimum_to) {
                    legal.full_raise = RaiseRange{minimum_to, maximum_to};
                } else {
                    legal.short_all_in_to = maximum_to;
                }
            }
        }
        return legal;
    }

    void reset_street_betting(Street new_street) {
        street = new_street;
        for (auto& player : players) {
            player.street = 0;
            player.last_action_seq = 0;
        }
        pending.assign(players.size(), false);
        current_bet = 0;
        last_full_bet = 0;
        raise_increment = stakes.big_blind;
        last_full_raise_seq = 0;
        action_seq = 0;
        actor.reset();
    }

    [[nodiscard]] std::vector<std::size_t> live_players() const {
        std::vector<std::size_t> live;
        for (std::size_t i = 0; i < players.size(); ++i)
            if (is_live_player(players[i])) live.push_back(i);
        return live;
    }

    void post(EnginePlayer& player, Chips amount, bool street_wager) {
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

    void start_postflop_street(Street new_street) {
        if (live_count() == 1) {
            finish_fold_win();
            return;
        }
        reset_street_betting(new_street);
        if (active_count() < 2) {
            advance_after_betting();
            return;
        }
        for (std::size_t i = 0; i < players.size(); ++i)
            pending[i] = is_active_player(players[i]);
        actor = next_pending_after(button);
        if (!actor) advance_after_betting();
    }

    void advance_after_betting() {
        actor.reset();
        std::fill(pending.begin(), pending.end(), false);
        if (live_count() == 1) {
            finish_fold_win();
            return;
        }
        if (board.size() == 5) {
            finish_showdown();
            return;
        }
        // The state is now a chance node offering the unseen cards. Board slots
        // are filled in flop/turn/river order by apply_chance().
    }

    void apply_chance_card(Card card) {
        if (terminal || actor || board.size() >= 5)
            throw std::invalid_argument("not a board chance node");
        const auto bit = std::uint64_t{1} << card_id(card);
        if ((seen & bit) != 0) throw std::invalid_argument("card is not available");
        seen |= bit;
        board.push_back(card);
        advance_deck_cursor();
        switch (board.size()) {
        case 1:
        case 2:
            street = Street::flop;
            break;
        case 3:
            street = Street::flop;
            start_postflop_street(Street::flop);
            break;
        case 4:
            street = Street::turn;
            start_postflop_street(Street::turn);
            break;
        case 5:
            street = Street::river;
            start_postflop_street(Street::river);
            break;
        default:
            throw std::logic_error("invalid board size");
        }
    }

    void apply_action_impl(const Action& action) {
        if (terminal || !actor) throw std::invalid_argument("hand is not awaiting an action");
        const auto index = index_of_seat(*actor);
        if (!index) throw std::logic_error("acting seat is missing");
        const auto legal = legal_for(*index);
        if (!is_legal(legal, action)) throw std::invalid_argument("illegal action");

        auto& player = players[*index];
        Chips paid = 0;
        switch (action.kind) {
        case ActionKind::fold:
            player.folded = true;
            break;
        case ActionKind::check:
            break;
        case ActionKind::call:
            paid = *legal.call_cost;
            break;
        case ActionKind::raise_to:
            paid = action.raise_to - player.street;
            break;
        }

        if (paid > 0) {
            player.stack = checked_subtract(player.stack, paid);
            player.street = checked_add(player.street, paid);
            player.wagered = checked_add(player.wagered, paid);
        }

        betting_history.push_back({street, player.seat, action, paid});
        ++action_seq;
        player.last_action_seq = action_seq;
        pending[*index] = false;

        if (action.kind == ActionKind::fold) {
            if (live_count() == 1) {
                finish_fold_win();
                return;
            }
        } else if (action.kind == ActionKind::raise_to) {
            const auto previous_bet = current_bet;
            const auto raise_size = action.raise_to - previous_bet;
            if (raise_size >= raise_increment) {
                raise_increment = raise_size;
                last_full_bet = action.raise_to;
                last_full_raise_seq = action_seq;
            } else if (action.raise_to - last_full_bet >= raise_increment) {
                // Cumulative short all-ins have reached a full raise.
                last_full_bet = action.raise_to;
                last_full_raise_seq = action_seq;
            }
            current_bet = action.raise_to;
            for (std::size_t other = 0; other < players.size(); ++other)
                if (other != *index && is_active_player(players[other])) pending[other] = true;
        }

        if (live_count() == 1) {
            finish_fold_win();
            return;
        }
        const auto next = next_pending_after(player.seat);
        if (!next) {
            advance_after_betting();
            return;
        }
        actor = next;
    }

    void refund_uncalled_wagers() {
        std::vector<Chips> live_wagers;
        for (const auto& player : players)
            if (is_live_player(player)) live_wagers.push_back(player.wagered);
        if (live_wagers.empty()) throw std::logic_error("hand has no live player");
        const auto max_live = *std::max_element(live_wagers.begin(), live_wagers.end());

        for (auto& player : players) {
            if (player.wagered > max_live) {
                const auto refund = player.wagered - max_live;
                player.stack = checked_add(player.stack, refund);
                player.wagered = max_live;
            }
        }

        // A unique highest wager is uncalled. Repeat until the top is shared.
        for (;;) {
            std::vector<Chips> levels;
            levels.reserve(players.size());
            for (const auto& player : players) levels.push_back(player.wagered);
            std::sort(levels.begin(), levels.end(), std::greater<>());
            levels.erase(std::unique(levels.begin(), levels.end()), levels.end());
            const auto top = levels.front();
            const auto second = levels.size() > 1 ? levels[1] : 0;
            if (top == second) break;
            std::size_t holders = 0;
            std::size_t holder = 0;
            for (std::size_t i = 0; i < players.size(); ++i) {
                if (players[i].wagered == top) {
                    ++holders;
                    holder = i;
                }
            }
            if (holders != 1) break;
            const auto refund = top - second;
            players[holder].stack = checked_add(players[holder].stack, refund);
            players[holder].wagered = second;
        }
    }

    [[nodiscard]] std::vector<std::size_t> odd_chip_order(const std::vector<std::size_t>& winners) const {
        auto order = winners;
        std::sort(order.begin(), order.end(), [&](std::size_t left, std::size_t right) {
            const auto distance = [&](std::size_t index) {
                unsigned value = (static_cast<unsigned>(players[index].seat) + kSeatCount - button) % kSeatCount;
                return value == 0 ? kSeatCount : value;
            };
            const auto a = distance(left);
            const auto b = distance(right);
            if (a != b) return a < b;
            return players[left].seat < players[right].seat;
        });
        return order;
    }

    [[nodiscard]] std::uint32_t evaluate_hand(std::size_t index, const HandEvaluator& evaluator) const {
        const auto& player = players[index];
        if (board.size() != 5) throw std::logic_error("showdown requires a complete board");
        std::array<Card, 7> cards{player.hole[0], player.hole[1], board[0], board[1], board[2], board[3], board[4]};
        return evaluator.evaluate(std::span<const Card>(cards)).value;
    }

    void settle(const std::vector<std::size_t>& live, bool showdown) {
        if (!evaluator) throw std::logic_error("hand state has no evaluator");
        refund_uncalled_wagers();

        std::vector<Chips> contributions(players.size(), 0);
        for (std::size_t i = 0; i < players.size(); ++i)
            contributions[i] = checked_add(players[i].ante, players[i].wagered);

        std::vector<Chips> levels;
        levels.reserve(players.size());
        for (const auto contribution : contributions)
            if (contribution > 0) levels.push_back(contribution);
        std::sort(levels.begin(), levels.end());
        levels.erase(std::unique(levels.begin(), levels.end()), levels.end());

        struct BuiltPot {
            Chips amount = 0;
            std::vector<std::size_t> eligible;
        };
        std::vector<BuiltPot> pots;
        Chips previous = 0;
        for (const auto level : levels) {
            Chips amount = 0;
            for (const auto contribution : contributions) {
                const auto slice = std::min(contribution, level) - std::min(contribution, previous);
                if (slice > 0) amount = checked_add(amount, slice);
            }
            std::vector<std::size_t> eligible;
            for (const auto index : live)
                if (contributions[index] >= level) eligible.push_back(index);
            std::sort(eligible.begin(), eligible.end(), [&](std::size_t left, std::size_t right) {
                return players[left].seat < players[right].seat;
            });
            if (amount > 0) {
                if (eligible.empty()) {
                    // Folded dead money above every live contribution belongs to
                    // the main pot because no live player matched that layer.
                    if (pots.empty()) throw std::logic_error("pot has no eligible player");
                    pots.front().amount = checked_add(pots.front().amount, amount);
                } else {
                    pots.push_back({amount, std::move(eligible)});
                }
            }
            previous = level;
        }

        std::vector<Chips> awards(players.size(), 0);
        for (const auto& pot : pots) {
            std::vector<std::size_t> winners;
            if (showdown) {
                std::uint32_t best = 0;
                for (const auto index : pot.eligible) {
                    const auto value = evaluate_hand(index, *evaluator);
                    if (winners.empty() || value > best) {
                        best = value;
                        winners.assign(1, index);
                    } else if (value == best) {
                        winners.push_back(index);
                    }
                }
            } else {
                winners = pot.eligible;
            }
            if (winners.empty()) throw std::logic_error("pot has no winner");
            const auto ordered = odd_chip_order(winners);
            const auto base = pot.amount / static_cast<Chips>(ordered.size());
            const auto remainder = pot.amount % static_cast<Chips>(ordered.size());
            for (std::size_t i = 0; i < ordered.size(); ++i) {
                const auto extra = static_cast<Chips>(i) < remainder ? 1 : 0;
                awards[ordered[i]] = checked_add(awards[ordered[i]], base + extra);
            }
        }

        HandResult result;
        result.players.reserve(players.size());
        for (std::size_t i = 0; i < players.size(); ++i) {
            players[i].stack = checked_add(players[i].stack, awards[i]);
            result.players.push_back({players[i].player, players[i].stack,
                                      checked_subtract(players[i].stack, players[i].starting_stack)});
        }
        result.pots.reserve(pots.size());
        for (const auto& pot : pots) {
            Pot audit;
            audit.amount = pot.amount;
            for (const auto index : pot.eligible) audit.eligible.push_back(players[index].seat);
            result.pots.push_back(std::move(audit));
        }

        settled = std::move(result);
        terminal = true;
        actor.reset();
        std::fill(pending.begin(), pending.end(), false);
    }

    void finish_fold_win() {
        const auto live = live_players();
        if (live.size() != 1) throw std::logic_error("fold win requires exactly one live player");
        settle(live, false);
    }

    void finish_showdown() {
        const auto live = live_players();
        if (live.size() < 2) {
            finish_fold_win();
            return;
        }
        settle(live, true);
    }
};

} // namespace

HoldemHandEngine::HoldemHandEngine(const HandEvaluator& evaluator) : evaluator_(&evaluator) {}

std::unique_ptr<HandState> HoldemHandEngine::start(const HandSetup& setup) const {
    if (!setup.deck) throw std::invalid_argument("a complete deck is required");
    validate(setup.stakes);
    if (setup.players.size() < 2 || setup.players.size() > kMaxPlayers)
        throw std::invalid_argument("a hand requires between two and twenty-three players");
    if (setup.players.size() * 2 + 5 > 52)
        throw std::invalid_argument("deck cannot supply hole cards and a board");
    validate_cards(std::span<const Card>(*setup.deck));

    std::array<bool, kSeatCount> occupied{};
    std::set<PlayerId> player_ids;
    std::vector<Seat> live_seats;
    live_seats.reserve(setup.players.size());
    for (const auto& player : setup.players) {
        if (player.stack <= 0) throw std::invalid_argument("players require a positive stack");
        if (occupied[player.seat]) throw std::invalid_argument("duplicate seat");
        occupied[player.seat] = true;
        if (!player_ids.insert(player.player).second) throw std::invalid_argument("duplicate player ID");
        live_seats.push_back(player.seat);
    }

    BlindPositions blinds;
    if (setup.blinds) {
        blinds = *setup.blinds;
        if (!contains_seat(live_seats, blinds.big_blind))
            throw std::invalid_argument("big blind is not a player");
        if (blinds.small_blind &&
            (!contains_seat(live_seats, *blinds.small_blind) || *blinds.small_blind == blinds.big_blind))
            throw std::invalid_argument("invalid small blind");
    } else if (live_seats.size() == 2 && contains_seat(live_seats, setup.button)) {
        blinds.small_blind = setup.button;
        blinds.big_blind = *next_live_after(live_seats, setup.button);
    } else {
        const auto small = next_live_after(live_seats, setup.button);
        if (!small) throw std::invalid_argument("cannot derive blinds");
        blinds.small_blind = *small;
        const auto big = next_live_after(live_seats, *small);
        if (!big || *big == *small) throw std::invalid_argument("cannot derive blinds");
        blinds.big_blind = *big;
    }

    auto state = std::make_unique<HandStateImpl>();
    state->evaluator = evaluator_;
    state->hand = setup.id;
    state->stakes = setup.stakes;
    state->button = setup.button;
    state->declared_blinds = setup.blinds;
    state->blind_positions = blinds;
    state->deck = *setup.deck;
    state->players.reserve(setup.players.size());
    for (const auto& player : setup.players)
        state->players.push_back({player.player, player.seat, player.stack, player.stack});

    // Deal two rounds clockwise. Heads-up starts with the button/small blind;
    // otherwise the first live seat clockwise from the button starts.
    std::vector<Seat> deal_order;
    deal_order.reserve(live_seats.size());
    const auto first = live_seats.size() == 2 && contains_seat(live_seats, setup.button)
                           ? std::optional<Seat>(setup.button)
                           : next_live_after(live_seats, setup.button);
    if (!first) throw std::logic_error("cannot determine first seat to deal");
    deal_order.push_back(*first);
    while (deal_order.size() < live_seats.size()) {
        const auto next = next_live_after(live_seats, deal_order.back());
        if (!next || contains_seat(deal_order, *next))
            throw std::logic_error("cannot build a complete dealing order");
        deal_order.push_back(*next);
    }
    for (std::size_t round = 0; round < 2; ++round) {
        for (std::size_t i = 0; i < deal_order.size(); ++i) {
            const auto index = state->index_of_seat(deal_order[i]);
            if (!index) throw std::logic_error("dealing order seat is missing");
            const auto card = state->deck[round * deal_order.size() + i];
            state->players[*index].hole[round] = card;
            state->seen |= std::uint64_t{1} << card_id(card);
        }
    }
    state->deck_cursor = 2 * deal_order.size();

    switch (state->stakes.ante_kind) {
    case AnteKind::none:
        break;
    case AnteKind::per_player:
        for (auto& player : state->players) state->post(player, state->stakes.ante, false);
        break;
    case AnteKind::big_blind: {
        const auto index = state->index_of_seat(blinds.big_blind);
        if (!index) throw std::logic_error("big blind seat is missing");
        state->post(state->players[*index], state->stakes.ante, false);
        break;
    }
    }

    if (blinds.small_blind) {
        const auto index = state->index_of_seat(*blinds.small_blind);
        if (!index) throw std::logic_error("small blind seat is missing");
        state->post(state->players[*index], state->stakes.small_blind, true);
    }
    {
        const auto index = state->index_of_seat(blinds.big_blind);
        if (!index) throw std::logic_error("big blind seat is missing");
        state->post(state->players[*index], state->stakes.big_blind, true);
    }

    state->street = Street::preflop;
    state->pending.assign(state->players.size(), false);
    Chips highest_street = 0;
    for (auto& player : state->players) {
        player.last_action_seq = 0;
        highest_street = std::max(highest_street, player.street);
    }
    state->current_bet = std::max(highest_street, state->stakes.big_blind);
    state->last_full_bet = state->stakes.big_blind;
    state->raise_increment = state->stakes.big_blind;
    state->last_full_raise_seq = 0;
    state->action_seq = 0;
    for (std::size_t i = 0; i < state->players.size(); ++i)
        state->pending[i] = is_active_player(state->players[i]);
    state->actor = state->next_pending_after(blinds.big_blind);
    if (!state->actor) {
        state->advance_after_betting();
    } else {
        const auto index = state->index_of_seat(*state->actor);
        if (!index) throw std::logic_error("acting seat is missing");
        if (state->active_count() <= 1 && state->owed(state->players[*index]) == 0) {
            std::fill(state->pending.begin(), state->pending.end(), false);
            state->actor.reset();
            state->advance_after_betting();
        }
    }
    return state;
}

LegalActions HoldemHandEngine::legal_actions(const HandState& state) const {
    const auto* impl = dynamic_cast<const HandStateImpl*>(&state);
    if (!impl) throw std::invalid_argument("state does not belong to this engine");
    if (impl->terminal || !impl->actor) return {};
    const auto index = impl->index_of_seat(*impl->actor);
    if (!index) throw std::logic_error("acting seat is missing");
    return impl->legal_for(*index);
}

PlayerObservation HoldemHandEngine::observe(const HandState& state, Seat viewer) const {
    const auto* impl = dynamic_cast<const HandStateImpl*>(&state);
    if (!impl) throw std::invalid_argument("state does not belong to this engine");
    const auto viewer_index = impl->index_of_seat(viewer);
    if (!viewer_index) throw std::invalid_argument("viewer is not in the hand");

    PlayerObservation observation;
    observation.hand = impl->hand;
    observation.viewer = viewer;
    observation.button = impl->button;
    observation.actor = impl->actor;
    observation.street = impl->street;
    observation.stakes = impl->stakes;
    observation.hole_cards = impl->players[*viewer_index].hole;
    observation.board = impl->board;
    observation.betting_history = impl->betting_history;
    observation.pot = impl->pot_total();
    observation.blinds = impl->declared_blinds;
    observation.players.reserve(impl->players.size());
    for (const auto& player : impl->players) {
        PublicPlayerState public_player;
        public_player.player = player.player;
        public_player.seat = player.seat;
        public_player.stack = player.stack;
        public_player.committed_this_street = player.street;
        public_player.committed_this_hand = checked_add(player.ante, player.wagered);
        public_player.status = player.folded
                                   ? PlayerStatus::folded
                                   : (player.stack == 0 ? PlayerStatus::all_in : PlayerStatus::active);
        public_player.revealed_cards = std::nullopt;
        observation.players.push_back(public_player);
    }
    if (impl->actor && *impl->actor == viewer)
        observation.legal = impl->legal_for(*viewer_index);
    return observation;
}

void HoldemHandEngine::apply_action(HandState& state, const Action& action) const {
    auto* impl = dynamic_cast<HandStateImpl*>(&state);
    if (!impl) throw std::invalid_argument("state does not belong to this engine");
    HandStateImpl next = *impl;
    next.apply_action_impl(action);
    *impl = std::move(next);
}

std::vector<ChanceOutcome> HoldemHandEngine::chance_outcomes(const HandState& state) const {
    const auto* impl = dynamic_cast<const HandStateImpl*>(&state);
    if (!impl) throw std::invalid_argument("state does not belong to this engine");
    if (impl->terminal || impl->actor || impl->board.size() >= 5) return {};

    std::vector<Card> cards;
    std::uint64_t listed = 0;
    if (const auto next = impl->next_deck_card()) {
        cards.push_back(*next);
        listed |= std::uint64_t{1} << card_id(*next);
    }
    for (std::uint8_t id = 0; id < 52; ++id) {
        const auto card = card_from_id(id);
        const auto bit = std::uint64_t{1} << id;
        if ((impl->seen & bit) || (listed & bit)) continue;
        cards.push_back(card);
        listed |= bit;
    }
    if (cards.empty()) return {};
    const auto probability = 1.0 / static_cast<double>(cards.size());
    std::vector<ChanceOutcome> outcomes;
    outcomes.reserve(cards.size());
    for (const auto card : cards) outcomes.push_back({card, probability});
    return outcomes;
}

void HoldemHandEngine::apply_chance(HandState& state, Card card) const {
    auto* impl = dynamic_cast<HandStateImpl*>(&state);
    if (!impl) throw std::invalid_argument("state does not belong to this engine");
    HandStateImpl next = *impl;
    next.apply_chance_card(card);
    *impl = std::move(next);
}

HandResult HoldemHandEngine::result(const HandState& state) const {
    const auto* impl = dynamic_cast<const HandStateImpl*>(&state);
    if (!impl) throw std::invalid_argument("state does not belong to this engine");
    if (!impl->terminal || !impl->settled) throw std::logic_error("hand is not terminal");
    return *impl->settled;
}

} // namespace holdem
