# HoldemAI

C++20 foundations for a no-limit Texas Hold'em tournament engine and CFR research.
The first target is a single-table freezeout tournament. No external libraries are
required for the implemented modules.

## Implementation status

| Component | Status |
| --- | --- |
| `types` | Card notation/IDs, deck generation, duplicate detection, legal-action validation, checked chip arithmetic |
| `tournament` | Single-table manager, dead-button rotation, heads-up transitions, blind levels, eliminations, tied prizes, independent clones |
| `training` | Legal pot-size abstraction, uniform/learned policies, reproducible sampling, regret matching, full-tree tabular CFR, checkpoint save/load |
| `hand_engine` | Concrete `HoldemHandEngine`: deck validation, dealing and forced bets, legal actions, full-raise reopening, explicit board chance nodes, fold/all-in runouts, layered side pots, uncalled-bet refunds, ties, odd chips, idempotent settlement |
| `evaluator` | Concrete `StandardHandEvaluator` for every five-to-seven-card input, with a documented rank encoding and independent census/cross-check tests |
| `history` | Concrete `PhhHistoryCodec` for a strict no-limit Texas Hold'em (`NT`) PHH subset, including replay-preserving private fields and explicit rejection of unsupported input |
| `game_runner` | Deterministic seeded `play_hand` / `play_tournament_hand` adapter over the public engine, policy, and abstraction interfaces, plus a caller-RNG deck helper |

The trainer is a working **small-game correctness baseline**, not a neural trainer
or a full Hold'em solver. The test suite supplies an independent Kuhn poker game.
Seeded single-table self-play now runs end to end with the concrete engine,
evaluator, history codec, and runner. Scaling still requires sampled traversal and
neural/value approximation; those remain out of scope.

## Build and test

With CMake 3.20 or newer:

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
ctest --test-dir build --output-on-failure
./build/engine_outline
```

The four CTest executables are `engine_tests` (shared types, tournament, and
training), `hand_engine_tests`, `history_tests`, and `game_runner_tests`.

Without CMake, using a C++20 compiler:

```sh
mkdir -p build
c++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Iinclude \
    src/types.cpp src/tournament.cpp src/training.cpp \
    src/holdem_engine.cpp src/standard_evaluator.cpp \
    src/phh_history.cpp src/game_runner.cpp examples/engine_outline.cpp \
    -o build/engine_outline
c++ -std=c++20 -O2 -Wall -Wextra -Wpedantic -Iinclude \
    src/types.cpp src/tournament.cpp src/training.cpp \
    src/holdem_engine.cpp src/standard_evaluator.cpp \
    src/phh_history.cpp src/game_runner.cpp tests/engine_tests.cpp \
    -o build/engine_tests
./build/engine_tests
./build/engine_outline
```

The same source list with `tests/hand_engine_tests.cpp`,
`tests/history_tests.cpp`, or `tests/game_runner_tests.cpp` builds the other
suites.

For memory and undefined-behavior checks with GCC or Clang, compile the tests with
`-O1 -g -fsanitize=address,undefined -fno-omit-frame-pointer` in place of `-O2`.

## Shared types

- Chips and prizes use signed 64-bit integers; prizes are separate currency units.
  `checked_add` and `checked_subtract` reject overflow, including signed deltas.
- Cards use ranks 2 through ace and suits clubs/diamonds/hearts/spades. `parse_card`
  accepts exactly two characters, e.g. `As` or `Td`. Numeric IDs are rank-major
  from 0 through 51; `validate_cards` rejects invalid or duplicate cards.
- A raise amount is the total contribution on the current street. A bet into an
  unopened pot is also `raise_to`. Fold/check/call actions have amount zero.
- `LegalActions` describes full-raise bounds or a short all-in, never both. Calls
  use the actual payable amount, capped by the stack. The concrete hand engine
  derives these bounds and the betting-reopening rights.
- Simulator state and private history records must never be passed to policies.
  `PlayerObservation` contains only the viewer's cards and public information,
  including explicit dead-blind positions.

## Hand engine and evaluator

`HoldemHandEngine` implements the no-limit Hold'em rules inside one hand. It is
deterministic: `HandSetup::deck` must contain all 52 distinct cards in deal order,
and the engine has no hidden RNG. It validates the setup, deals two hole-card
rounds starting with the first live seat clockwise from the button (the
button/small blind is first heads-up), posts antes and blinds, and honors explicit
dead-button or dead-small-blind positions. Board cards are never selected
internally: the state exposes an explicit chance node over every unseen card and
`apply_chance` installs one card in flop/turn/river order without burns.

The engine offers exact integer legal actions, including check versus call, full
raise bounds, short all-ins, and reopening only after a full raise (cumulative
short all-ins that reach a full raise also reopen). Illegal actions, invalid
chance cards, and wrong-street operations are rejected before mutation, so a
rejected action leaves the state unchanged. Folding down to one live player settles
the pot immediately without dealing the remaining board; all-in runouts use the
same explicit chance nodes.
Settlement layers side pots by contribution, keeps folded chips as dead money
without making them eligible, refunds uncalled wagers, handles ties, and awards
odd chips clockwise from the first seat after the button. `result()` throws until
the hand is terminal and is read-only and idempotent afterwards. Observations
expose only the viewer's hole cards and public state.

`StandardHandEvaluator` covers every five-, six-, and seven-card input. Its rank
value is `category << 20 | rank1 << 16 | rank2 << 12 | rank3 << 8 | rank4 << 4 |
rank5`, with descending rank values and unused trailing slots zero. Tests enumerate
the complete five-card census, cross-check categories against an independent
reference, and verify the documented ordering. Showdown exposure and mucking are
not modeled; tournament accounting treats chips only.

## Tournament usage and rules

```cpp
#include "holdem/game_runner.hpp"
#include "holdem/holdem_engine.hpp"
#include "holdem/standard_evaluator.hpp"
#include "holdem/tournament.hpp"

holdem::TournamentConfig config;
config.levels = {
    {{50, 100, 0, holdem::AnteKind::none}, 10},
    {{100, 200, 200, holdem::AnteKind::big_blind}, 10}
};
config.prizes = {3000, 1800, 1200}; // e.g. cents
holdem::SingleTableTournament tournament(config, {10, 20, 30, 40, 50, 60});

holdem::StandardHandEvaluator evaluator;
holdem::HoldemHandEngine engine(evaluator);
holdem::PotBetAbstraction abstraction;
holdem::UniformPolicy policy;
std::mt19937_64 rng(12345);
while (!tournament.is_finished()) {
    auto played = holdem::play_tournament_hand(engine, policy, abstraction,
                                               tournament, rng);
    // played.record is a complete, replayable HandRecord.
}
```

The player vector assigns stable seats 0..N-1. Supported fields have 2..10
players with equal positive starting stacks; IDs must be unique. The caller can
shuffle seating and choose `initial_button`. Blind schedules must be nonempty,
have positive hand durations and nondecreasing blinds. Prize schedules must be
nonempty, nonnegative, nonincreasing, and fit the field size.

Implemented rules and explicit simulation choices:

- **Freezeout:** no rebuys, late registration, multi-table balancing, satellite
  early termination, or clock-based level changes. Play continues to one winner.
- **Blinds:** advance between hands after the specified number of completed
  hands. The final level remains indefinitely; its observation countdown is zero.
  Levels use zero-based indexes, finishing places use one-based indexes.
- **Dead button:** advance the big blind to the next surviving seat. The previous
  big-blind position becomes the small-blind position, possibly dead; the previous
  small-blind position becomes the button, possibly dead. `HandSetup::blinds`
  explicitly identifies live blinds. The hand engine must honor this override.
- **Heads-up:** advance the big blind to the next survivor; the other player gets
  the button and small blind. This prevents consecutive big blinds on transition.
- **Elimination:** zero final stack eliminates a player. Among players eliminated
  in the same hand, larger starting stacks finish higher. Equal starting stacks
  share the best occupied rank and split the combined prizes for the occupied
  ranks. Any indivisible currency remainder goes to lower original seat IDs.
- **Results:** require exactly one result per participating player, matching hand
  ID, nonnegative stacks, correct net deltas, and conserved chips. Pot audit data,
  when present, is validated for positive amounts and distinct participating
  eligible seats; this manager does not verify poker hand strength or adjudicate
  pots. Invalid results leave the tournament unchanged; duplicate consumption is
  rejected. `next_hand()` can be read repeatedly without advancing anything.
- **Prizes:** only `awards()` after completion returns final awards, including
  zeros. `clone()` branches the manager independently.

These choices are documented simulation rules, not a claim of implementing every
[TDA procedure](https://www.pokertda.com/view-poker-tda-rules/). Inside a hand,
antes are dead money, forced blinds are capped by the remaining stack and posted
small blind then big blind, and odd chips are awarded clockwise from the first seat
after the button. Showdown exposure/mucking and multi-table operation are not
modeled. Prize splitting here concerns currency, not poker chips.

## End-to-end self-play

`include/holdem/game_runner.hpp` provides the concrete adapter:

```cpp
holdem::PlayedHand play_hand(const holdem::HandEngine& engine,
                             const holdem::Policy& policy,
                             const holdem::ActionAbstraction& abstraction,
                             const holdem::HandSetup& setup,
                             std::mt19937_64& rng);
```

`play_hand` requires `setup.deck` and starts the hand through `HandEngine`. At
each decision node it observes the acting player, asks the abstraction for
candidates, validates that every candidate is legal and unique, validates policy
probabilities against that candidate list, and samples with the caller-owned RNG.
At each chance node it samples the engine's explicit outcomes; it never draws
hidden cards itself. The returned `PlayedHand` contains the terminal `HandResult`
and a complete `HandRecord` whose events are board `Card`s and `Action`s in
application order. Hole cards are represented by `setup.deck`. The adapter only
reads engine results and never mutates a tournament.

`shuffled_deck(rng)` is an explicit Fisher-Yates shuffle of `standard_deck()` with
rejection sampling, so repeated runs with the same seed reproduce the same deck
across standard libraries. `play_tournament_hand(engine, policy, abstraction,
tournament, rng)` populates `next_hand().deck`, plays it, and commits the result
through `Tournament::finish_hand`. Because `play_hand` has no tournament
parameter, policies receive an empty `TournamentObservation`; callers needing
tournament-dependent policies must wrap them with that context. A fixed event
bound converts a non-terminating policy into an exception rather than a loop.

## PHH history subset

`PhhHistoryCodec` (in `include/holdem/phh_history.hpp`) implements a strict
PHH-compatible no-limit Texas Hold'em subset. It emits the standard required
fields `variant = "NT"`, `antes`, `blinds_or_straddles`, `min_bet`,
`starting_stacks`, and `actions`, and accepts the documented optional PHH metadata
fields without interpreting them. Hole cards are emitted in PHH player order from
the engine's deal order, board cards are grouped as one three-card flop followed by
one-card turn and river lines, and player actions use `f`, `cc`, and `cbr`. A
complete 52-card `setup.deck` is mandatory for encoding.

Replay-preserving extensions are stored in private `_holdemai_*` fields:
`rules_version`, hand ID, button, player IDs, engine seats, original setup and
result player order, stakes and ante kind, explicit blind positions, the full deck,
event kinds (to distinguish check from call), and optional result/pots. Decoding
restores exact `HandRecord` equality and is deterministic on re-encode. PHH's
positional arrays are the primary format; the `_holdemai_player_order` and
`_holdemai_result_order` extensions preserve the engine's original player order,
falling back to ascending engine seat when absent.

PHH has no standard representation for a dead button or dead small blind.
`blinds_or_straddles` therefore carries the standard positional amounts as a
best-effort PHH view, while `_holdemai_blinds` and `_holdemai_blinds_present`
preserve the exact dead-blind positions used for replay. Other variants,
multi-board hands, TOML null values, unknown fields, floating-point required
amounts, missing or duplicate hole/board dealing, and trailing data are rejected
before any partial record is returned. Heads-up antes and blinds use PHH's
documented reversal of array index zero.

## Training usage and contracts

`PotBetAbstraction` includes legal folds/checks/calls, the minimum full raise,
configured pot fractions (default half-pot and pot), and optionally the all-in.
Duplicate raises are removed. Facing a bet, a fraction `f` means:

```text
raise_to = current_street_contribution + call_cost
           + floor(f * (pot_including_current_bets + call_cost))
```

Amounts are clamped to legal full-raise bounds using overflow-safe integer
arithmetic. A short all-in remains available even if optional full-size all-ins
are disabled. The engine supports all legal integer amounts; this abstraction
only restricts which actions a training experiment considers.

`UniformPolicy` is a baseline. `regret_matching` normalizes positive regrets,
falling back to uniform if none are positive. `sample_action` accepts a caller-owned
`std::mt19937_64`; its conversion to a draw is explicitly defined for repeatability.
Invalid distributions, duplicate candidates, and illegal candidate actions fail.

Implement `CfrState` for a finite perfect-recall game, then:

```cpp
holdem::TabularCfr trainer(2);
trainer.train(root, 5000); // root is a concrete CfrState
// player_index and information_key are supplied by the game's encoder.
auto probabilities = trainer.average_strategy({player_index, information_key});
trainer.save(output_stream);
// Later, same player count and same game/action encoding:
holdem::TabularCfr resumed(2);
resumed.load(input_stream);
resumed.train(root, 1000);
```

- Decision nodes supply a player index, an information-set key, ordered candidate
  actions, and child states. A key must reflect the acting player's information
  and memory only. Distinct histories in the same information set must agree on
  their actions and the player's own reach probability. Keys are namespaced by
  player index. General perfect recall remains the adapter's responsibility.
- Chance nodes supply a normalized distribution and child states. Terminal nodes
  supply one finite utility per player. A tournament adapter should supply prize
  utility, not just a hand's chip profit. No future-prize estimator is included.
- Each iteration traverses the full tree with a frozen strategy profile, sums
  regrets weighted by chance and opponent reach, and accumulates the average
  strategy once per information set using the player's own reach. All players
  update simultaneously. Failed iterations leave the preceding checkpoint intact.
- The averaged strategy is the inference output. `AverageStrategyPolicy` connects
  it to `Policy` using a caller-supplied encoder of public decision inputs. Unknown
  keys and mismatched action order fail explicitly. Give it a copied trainer for
  a frozen evaluation opponent; the trainer itself is not thread-safe.
- Versioned text checkpoints retain full floating-point precision and validate
  entries before replacement. The caller must keep game rules and key semantics
  consistent: the checkpoint has no automatic game fingerprint. Loads reject a
  different player count, malformed actions, negative strategy sums, duplicate
  entries, and trailing data. Checkpoints are intended for trusted local use.
- The usual equilibrium guarantee is for two-player zero-sum games. Supporting
  multiplayer utility vectors does not give multiplayer tournaments that guarantee.

The implementation follows the tabular method in
[Regret Minimization in Games with Incomplete Information](https://proceedings.neurips.cc/paper/2007/file/08d98638c6fcd194a4b1e6992063e944-Paper.pdf).

## Verification

`engine_tests` covers card encoding and invalid inputs, arithmetic boundaries,
tournament result validation and rollback, dead blinds, every three-to-two-player
elimination position, level progression, prize ties, independent clones, and 100
seeded synthetic tournaments checking chip/prize conservation. Its training checks
cover pot-sized raises, short all-ins, deduplication, regret normalization,
reproducible sampling, learned-policy alignment, and exact checkpoint
continuation. The independent Kuhn fixture checks the learned game value against
-1/18 and enumerates all 64 deterministic strategies for each player to measure
best-response exploitability after 5,000 iterations.

`hand_engine_tests` covers evaluator census and independent cross-checks, dealing
and observation privacy, rollback on illegal actions, preflop/postflop reopening,
side pots and uncalled-bet refunds, antes/blinds, odd chips, all-in runouts, clone
independence, and 2,000 seeded conservation hands.

`history_tests` covers three-handed, heads-up, dead-small-blind, dead-button, and
ante fixtures; exact encode/decode round trips; player-order extensions; the
blind-all-in chance case; a published PHH fixture; and malformed, missing,
duplicate, unsupported, and trailing-data rejection.

`game_runner_tests` covers deterministic deck shuffling, same-seed replay,
different-seed divergence, missing-deck and illegal/misaligned candidate rejection,
legal candidate enforcement, a complete `play_hand` record round-tripped through
`PhhHistoryCodec` with PHH hole-deal order, grouped board events, action order, and
result/pots assertions, and seeded tournament self-play for two, three, and four
players across multiple seeds while checking chip and prize conservation and
same-seed tournament replay.

These are correctness and determinism checks, not evidence of Hold'em playing
strength.

## Next implementation steps

1. Sampled CFR traversal, batched inference, and scalable action abstractions for
   full Hold'em. These are explicitly out of scope for the current tabular
   baseline.
2. Neural policy/value models and independent evaluation opponents; no neural
   trainer is included or claimed.
3. Multi-table balancing, clock-based levels, and richer tournament structures.
4. Optional PHH fields for exposure/mucking and broader variant coverage beyond
   the documented `NT` subset.

Potential reference projects: [OpenSpiel](https://github.com/google-deepmind/open_spiel),
[PokerKit](https://github.com/uoftcprg/pokerkit),
[PokerHandEvaluator](https://github.com/HenryRLee/PokerHandEvaluator), and
the [PHH specification](https://phh.readthedocs.io/).
