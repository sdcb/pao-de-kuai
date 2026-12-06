#include <doctest/doctest.h>

#include "TestHelpers.h"
#include "game/CppCompat.h"
#include "game/GameState.h"
#include "game/LocalAiController.h"
#include <cJSON.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <memory>
#include <thread>
#include <atomic>
#include <exception>
#include <mutex>

using namespace pdk;
using tests::C;
using tests::CountRank;

namespace {

std::vector<std::string> TalkMessages(const game::GameState& state) {
    std::vector<std::string> messages;
    for (const game::GameEvent& event : state.Events()) {
        if (event.type == game::GameEventType::Talk && event.player != PLAYER_HUMAN) {
            messages.push_back(event.message);
        }
    }
    return messages;
}

bool HasTalkContaining(const game::GameState& state, const std::string& text) {
    for (const std::string& message : TalkMessages(state)) {
        if (message.find(text) != std::string::npos) {
            return true;
        }
    }
    return false;
}

bool HasCard(const rules::Cards& cards, rules::Card card) {
    return std::find_if(cards.begin(), cards.end(), [card](rules::Card owned) {
        return owned.rank == card.rank && owned.suit == card.suit;
    }) != cards.end();
}

unsigned SeedWhereFirstLeaderIsNot(rules::PlayerId player) {
    for (unsigned seed = 1; seed < 300; ++seed) {
        game::GameState state;
        state.StartNewRound("Tester", seed);
        if (state.CurrentPlayer() != player) {
            return seed;
        }
    }
    return 0;
}

bool RunAiFairnessTest() {
    const char* value = std::getenv("PDK_RUN_AI_FAIRNESS_TEST");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

int AiFairnessRoundCount() {
    const char* value = std::getenv("PDK_AI_FAIRNESS_ROUNDS");
    if (value == nullptr || value[0] == '\0') {
        return 1000;
    }
    const int parsed = std::atoi(value);
    return parsed > 0 ? parsed : 1000;
}

// Rounds are independent by default: every round starts from the spade-three holder,
// so a strong seat is not carried by the previous round's win, and the rounds can run in
// parallel.  PDK_AI_FAIRNESS_CONTINUOUS=1 restores the old serial mode where the winner
// leads the next round.
bool RunContinuousFairnessRounds() {
    const char* value = std::getenv("PDK_AI_FAIRNESS_CONTINUOUS");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

bool RunStrongFairnessStrategy() {
    const char* value = std::getenv("PDK_AI_FAIRNESS_STRATEGY");
    return value == nullptr || std::string(value) != "basic";
}

// PDK_AI_FAIRNESS_AI2=strong seats a second strong AI, which is the lineup a human
// actually meets in the app (two strong AIs against one player).
bool FairnessAi2IsStrong() {
    const char* value = std::getenv("PDK_AI_FAIRNESS_AI2");
    return value != nullptr && std::string(value) == "strong";
}

unsigned FairnessSeedBase() {
    const char* value = std::getenv("PDK_AI_FAIRNESS_SEED");
    if (value == nullptr || value[0] == '\0') {
        return 20260619u;
    }
    return static_cast<unsigned>(std::strtoul(value, nullptr, 10));
}

bool RunAiCompareDiagnostics() {
    const char* value = std::getenv("PDK_AI_COMPARE_BASIC");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

bool RunStrongBaselineDiagnostics() {
    const char* value = std::getenv("PDK_AI_STRONG_BASELINE_DIAGNOSTICS");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

int StrongTimingRoundCount() {
    const char* value = std::getenv("PDK_AI_STRONG_TIMING_ROUNDS");
    if (value == nullptr || value[0] == '\0') {
        return 30;
    }
    const int parsed = std::atoi(value);
    return parsed > 0 ? parsed : 30;
}

bool ListAi1LeaderLosses() {
    const char* value = std::getenv("PDK_AI_LIST_A1_LEADER_LOSSES");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

std::optional<rules::PlayerId> ListLeaderLossesFor() {
    const char* value = std::getenv("PDK_AI_LIST_LEADER_LOSSES");
    if (value == nullptr || value[0] == '\0') {
        return std::nullopt;
    }
    const std::string name(value);
    if (name == "P" || name == "Player") {
        return PLAYER_HUMAN;
    }
    if (name == "A1" || name == "Ai1") {
        return PLAYER_AI1;
    }
    if (name == "A2" || name == "Ai2") {
        return PLAYER_AI2;
    }
    return std::nullopt;
}

int ListAi1LeaderLossesFromRound() {
    const char* value = std::getenv("PDK_AI_LIST_A1_LEADER_LOSSES_FROM");
    if (value == nullptr || value[0] == '\0') {
        return 0;
    }
    const int parsed = std::atoi(value);
    return parsed > 0 ? parsed : 0;
}

unsigned AiCompareTraceSeed() {
    const char* value = std::getenv("PDK_AI_COMPARE_TRACE_SEED");
    if (value == nullptr || value[0] == '\0') {
        return 0;
    }
    const int parsed = std::atoi(value);
    return parsed > 0 ? static_cast<unsigned>(parsed) : 0u;
}

unsigned AiCompareSeedBase() {
    const char* value = std::getenv("PDK_AI_COMPARE_SEED_BASE");
    if (value == nullptr || value[0] == '\0') {
        return 20260619u;
    }
    const int parsed = std::atoi(value);
    return parsed > 0 ? static_cast<unsigned>(parsed) : 20260619u;
}

std::optional<rules::PlayerId> AiCompareForcedLeader() {
    const char* value = std::getenv("PDK_AI_COMPARE_FORCE_LEADER");
    if (value == nullptr || value[0] == '\0') {
        return std::nullopt;
    }
    const std::string name(value);
    if (name == "P" || name == "Player") {
        return PLAYER_HUMAN;
    }
    if (name == "A1" || name == "Ai1") {
        return PLAYER_AI1;
    }
    if (name == "A2" || name == "Ai2") {
        return PLAYER_AI2;
    }
    return std::nullopt;
}

int AiFairnessTraceRound() {
    const char* value = std::getenv("PDK_AI_FAIRNESS_TRACE_ROUND");
    if (value == nullptr || value[0] == '\0') {
        return -1;
    }
    const int parsed = std::atoi(value);
    return parsed >= 0 ? parsed : -1;
}

rules::PlayerId NextSimPlayer(rules::PlayerId player) {
    return rules::PlayerFromIndex((rules::PlayerIndex(player) + 2) % 3);
}

void RecordSimPassObservation(
    game::OptionalPassObservation* observations,
    game::PassHistory* history,
    rules::PlayerId player,
    const rules::HandPattern& pattern,
    int remainingCards) {
    game::OptionalPassObservation& existing = observations[rules::PlayerIndex(player)];
    game::PassObservation observation;
    observation.pattern = pattern;
    observation.remainingCards = remainingCards;
    game::PassHistory_Add(&history[rules::PlayerIndex(player)], &observation);

    if (existing.has && existing.value.pattern.type == PATTERN_SINGLE && pattern.type == PATTERN_SINGLE) {
        if (rules::RankValue(pattern.mainRank) < rules::RankValue(existing.value.pattern.mainRank)) {
            game::OptionalPassObservation_Set(&existing, &observation);
        }
        return;
    }
    if (existing.has && existing.value.pattern.type == PATTERN_SINGLE && pattern.type != PATTERN_SINGLE) {
        return;
    }
    game::OptionalPassObservation_Set(&existing, &observation);
}

void RemoveSimCards(rules::Cards& hand, const rules::Cards& cards) {
    for (rules::Card card : cards) {
        const auto it = std::find_if(hand.begin(), hand.end(), [card](rules::Card owned) {
            return owned.rank == card.rank && owned.suit == card.suit;
        });
        REQUIRE(it != hand.end());
        hand.erase(it);
    }
}

game::AiContext MakeSimContext(
    const std::array<rules::Cards, 3>& hands,
    rules::PlayerId current,
    const std::optional<rules::HandPattern>& lastPattern,
    rules::PlayerId lastMovePlayer,
    rules::PlayerId trickLeader,
    rules::PlayerId roundLeader,
    int passCount,
    const rules::Cards& playedCards,
    const game::OptionalPassObservation* observations,
    const game::PassHistory* history) {
    const int currentIndex = rules::PlayerIndex(current);
    game::AiContext context;
    context.leading = !lastPattern.has_value();
    if (lastPattern) {
        context.previous = *lastPattern;
    }
    context.ownRemainingCards = static_cast<int>(hands[static_cast<std::size_t>(currentIndex)].size());
    context.currentPlayerIndex = currentIndex;
    context.lastMovePlayerIndex = rules::PlayerIndex(lastMovePlayer);
    context.trickLeaderIndex = rules::PlayerIndex(lastPattern ? trickLeader : current);
    context.roundLeaderIndex = rules::PlayerIndex(roundLeader);
    context.currentTrickPassCount = passCount;
    for (int i = 0; i < 3; ++i) {
        context.remainingCards[static_cast<std::size_t>(i)] = static_cast<int>(hands[static_cast<std::size_t>(i)].size());
    }
    context.nextPlayerRemainingCards =
        static_cast<int>(hands[static_cast<std::size_t>(rules::PlayerIndex(NextSimPlayer(current)))].size());
    context.minOpponentRemainingCards = 100;
    for (int i = 0; i < 3; ++i) {
        if (i != currentIndex) {
            context.minOpponentRemainingCards = std::min(context.minOpponentRemainingCards, context.remainingCards[i]);
        }
    }
    context.playedCards = playedCards;
    game::PassObservations_Copy(context.passObservations, observations, game::PDK_AI_SEATS);
    game::PassHistories_Copy(context.passHistory, history, game::PDK_AI_SEATS);
    return context;
}

struct SimRoundResult {
    rules::PlayerId winner{PLAYER_HUMAN};
    rules::PlayerId leader{PLAYER_HUMAN};
    // Points as the real game scores them (remaining cards, 关 32, bombs).
    std::array<int, 3> scores{0, 0, 0};
};

std::string SimPlayerName(rules::PlayerId player) {
    switch (player) {
    case PLAYER_HUMAN: return "P";
    case PLAYER_AI1: return "A1";
    case PLAYER_AI2: return "A2";
    }
    return "?";
}

std::string SimMoveText(rules::PlayerId player, const game::AiMoveChoice& choice, int handSizeBefore) {
    std::string text = SimPlayerName(player);
    text += '[';
    text += std::to_string(handSizeBefore);
    text += "] ";
    if (choice.pass) {
        text += "pass";
        return text;
    }
    text += rules::PatternName(choice.pattern.type);
    text += ' ';
    text += rules::RankName(choice.pattern.mainRank);
    text += " cards=";
    text += std::to_string(choice.cards.size());
    text += " [";
    for (std::size_t i = 0; i < choice.cards.size(); ++i) {
        if (i != 0) {
            text += ' ';
        }
        text += rules::RankName(choice.cards[i].rank);
    }
    text += ']';
    return text;
}

std::string SimCardsText(const rules::Cards& cards) {
    std::string text;
    for (rules::Card card : cards) {
        if (!text.empty()) {
            text += ' ';
        }
        text += rules::RankName(card.rank);
    }
    return text;
}

SimRoundResult RunSimRound(
    const std::array<game::AiStrategyClass*, 3>& strategies,
    unsigned seed,
    std::optional<rules::PlayerId> requestedLeader,
    std::vector<std::string>* trace = nullptr,
    int rotation = 0) {
    rules::Cards deck = rules::CreatePaoDeKuaiDeck();
    rules::Shuffle(deck, seed);

    // `rotation` hands seat i the cards seat (i + rotation) % 3 would get, so playing a
    // deal in all three rotations gives every seat every hand (duplicate format).
    std::array<rules::Cards, 3> hands;
    for (std::size_t i = 0; i < deck.size(); ++i) {
        hands[(i % 3 + 3 - static_cast<std::size_t>(rotation % 3)) % 3].push_back(deck[i]);
    }

    std::vector<rules::Cards> leaderHands{hands[0], hands[1], hands[2]};
    rules::PlayerId current = requestedLeader.value_or(
        rules::PlayerFromIndex(rules::FindFirstPlayerBySpadeThree(leaderHands)));
    const rules::PlayerId leader = current;
    rules::PlayerId lastMovePlayer = current;
    rules::PlayerId trickLeader = current;
    std::optional<rules::HandPattern> lastPattern;
    rules::Cards playedCards;
    game::OptionalPassObservation observations[game::PDK_AI_SEATS];
    game::PassHistory passHistory[game::PDK_AI_SEATS];
    game::PassObservations_Clear(observations, game::PDK_AI_SEATS);
    for (int i = 0; i < game::PDK_AI_SEATS; ++i) {
        game::PassHistory_Clear(&passHistory[i]);
    }
    int passCount = 0;
    RoundScoreInput scoreInput{};
    int trickBombEvent = -1;

    if (trace != nullptr) {
        trace->push_back("initial P: " + SimCardsText(hands[0]));
        trace->push_back("initial A1: " + SimCardsText(hands[1]));
        trace->push_back("initial A2: " + SimCardsText(hands[2]));
    }

    for (int turn = 0; turn < 600; ++turn) {
        const int currentIndex = rules::PlayerIndex(current);
        game::AiMoveChoice choice = strategies[static_cast<std::size_t>(currentIndex)]->ChooseMove(
            hands[static_cast<std::size_t>(currentIndex)],
            MakeSimContext(hands, current, lastPattern, lastMovePlayer, trickLeader, leader, passCount, playedCards, observations, passHistory));
        if (trace != nullptr) {
            trace->push_back(SimMoveText(current, choice, static_cast<int>(hands[static_cast<std::size_t>(currentIndex)].size())));
        }

        if (choice.pass) {
            REQUIRE(lastPattern.has_value());
            CHECK_FALSE(rules::HasAnyFollowMove(
                hands[static_cast<std::size_t>(currentIndex)],
                *lastPattern,
                static_cast<int>(hands[static_cast<std::size_t>(currentIndex)].size())));
            passCount++;
            RecordSimPassObservation(
                observations,
                passHistory,
                current,
                *lastPattern,
                static_cast<int>(hands[static_cast<std::size_t>(currentIndex)].size()));
            if (passCount >= 2) {
                current = lastMovePlayer;
                lastPattern.reset();
                trickLeader = current;
                passCount = 0;
                trickBombEvent = -1;
            } else {
                current = NextSimPlayer(current);
            }
            continue;
        }

        const int handSizeBefore = static_cast<int>(hands[static_cast<std::size_t>(currentIndex)].size());
        const auto validation = lastPattern
            ? rules::ValidateFollow(choice.cards, *lastPattern, handSizeBefore)
            : rules::ValidateLead(choice.cards, handSizeBefore);
        REQUIRE(validation.ok);
        if (!lastPattern) {
            trickLeader = current;
        }
        if (validation.pattern.type == PATTERN_BOMB && scoreInput.bombCount < BOMB_EVENTS_MAX) {
            if (lastPattern && lastPattern->type == PATTERN_BOMB && trickBombEvent >= 0) {
                scoreInput.bombs[trickBombEvent].beaten = true;
            }
            trickBombEvent = scoreInput.bombCount;
            scoreInput.bombs[scoreInput.bombCount++] = BombScoreEvent{current, 20, false};
        }
        scoreInput.hasPlayedCards[currentIndex] = true;
        RemoveSimCards(hands[static_cast<std::size_t>(currentIndex)], choice.cards);
        playedCards.insert(playedCards.end(), choice.cards.begin(), choice.cards.end());
        lastPattern = validation.pattern;
        lastMovePlayer = current;
        passCount = 0;

        if (hands[static_cast<std::size_t>(currentIndex)].empty()) {
            scoreInput.winner = current;
            for (int i = 0; i < 3; ++i) {
                scoreInput.remainingCards[i] = static_cast<int>(hands[static_cast<std::size_t>(i)].size());
            }
            const RoundScoreResult score = CalculateRoundScore(&scoreInput);
            return SimRoundResult{current, leader, {score.scores[0], score.scores[1], score.scores[2]}};
        }
        current = NextSimPlayer(current);
    }

    FAIL("simulated round did not finish");
    return SimRoundResult{PLAYER_HUMAN, leader};
}

struct SimSummary {
    std::array<int, 3> wins{0, 0, 0};
    std::array<long long, 3> scores{0, 0, 0};
    std::array<int, 3> starts{0, 0, 0};
    std::array<std::array<int, 3>, 3> winsByLeader{};
    std::vector<std::array<int, 3>> bucketWins;
    std::vector<std::array<int, 3>> bucketStarts;
    std::vector<std::array<std::array<int, 3>, 3>> bucketWinsByLeader;
};

struct AiTimingStats {
    std::int64_t calls{0};
    std::int64_t totalMicros{0};
    std::int64_t maxMicros{0};
    std::vector<std::int64_t> samples;

    void Add(std::int64_t micros) {
        calls++;
        totalMicros += micros;
        maxMicros = std::max(maxMicros, micros);
        samples.push_back(micros);
    }

    double AverageMillis() const {
        return calls == 0 ? 0.0 : static_cast<double>(totalMicros) / static_cast<double>(calls) / 1000.0;
    }

    double MaxMillis() const {
        return static_cast<double>(maxMicros) / 1000.0;
    }

    double PercentileMillis(double percentile) {
        if (samples.empty()) {
            return 0.0;
        }
        std::sort(samples.begin(), samples.end());
        const double index = percentile * static_cast<double>(samples.size() - 1);
        return static_cast<double>(samples[static_cast<std::size_t>(index + 0.5)]) / 1000.0;
    }
};

class TimedAiStrategy final : public game::AiStrategyClass {
public:
    explicit TimedAiStrategy(std::unique_ptr<game::AiStrategyClass> inner) : inner_(std::move(inner)) {}

    game::AiMoveChoice ChooseMove(const rules::Cards& hand, const game::AiContext& context) override {
        const auto start = std::chrono::steady_clock::now();
        game::AiMoveChoice choice = inner_->ChooseMove(hand, context);
        const auto end = std::chrono::steady_clock::now();
        stats.Add(std::chrono::duration_cast<std::chrono::microseconds>(end - start).count());
        return choice;
    }

    AiTimingStats stats;

private:
    std::unique_ptr<game::AiStrategyClass> inner_;
};

// A strong AI with an explicit configuration, so a candidate and the frozen 2.2
// reference can sit at the same table.
class ConfiguredStrongAi final : public game::AiStrategyClass {
public:
    explicit ConfiguredStrongAi(const ::StrongAiConfig& config) : config_(config) {}

    game::AiMoveChoice ChooseMove(const rules::Cards& hand, const game::AiContext& context) override {
        return ::StrongAiStrategy_ChooseMoveWithConfig(&hand, &context, &config_);
    }

    game::StrategyMetadata Metadata() const override { return ::StrongStrategyMetadata(); }

private:
    ::StrongAiConfig config_;
};

// The production defaults with "key=value,key=value" overrides from PDK_AI_CANDIDATE,
// so a sweep can try settings without rebuilding.
::StrongAiConfig CandidateConfig() {
    ::StrongAiConfig config = ::StrongAiConfig_Default();
    const char* value = std::getenv("PDK_AI_CANDIDATE");
    if (value == nullptr) {
        return config;
    }
    const std::string text(value);
    std::size_t start = 0;
    while (start < text.size()) {
        std::size_t end = text.find(',', start);
        if (end == std::string::npos) {
            end = text.size();
        }
        const std::string item = text.substr(start, end - start);
        const std::size_t eq = item.find('=');
        if (eq != std::string::npos) {
            const std::string key = item.substr(0, eq);
            const int number = std::atoi(item.c_str() + eq + 1);
            if (key == "teamPlay") config.teamPlay = number != 0;
            else if (key == "teamWinScore") config.teamWinScore = number;
            else if (key == "pointWeight") config.pointWeight = number;
            else if (key == "endgameDefense") config.endgameDefense = number != 0;
            else if (key == "bombSplitPenalty") config.bombSplitPenalty = number != 0;
            else if (key == "leadSamples") config.leadSamples = number;
            else if (key == "otherSamples") config.otherSamples = number;
            else if (key == "leadRolloutLimit") config.leadRolloutLimit = number;
            else if (key == "followRolloutLimit") config.followRolloutLimit = number;
            else if (key == "leadRolloutRemainder") config.leadRolloutRemainder = number;
            else if (key == "leadRolloutOpponentCards") config.leadRolloutOpponentCards = number;
            else if (key == "followRolloutRemainder") config.followRolloutRemainder = number;
            else if (key == "rolloutPolicy") config.rolloutPolicy = number;
            else if (key == "endgameSolver") config.endgameSolver = number != 0;
            else if (key == "solverMode") config.solverMode = number;
            else if (key == "solverMaxCards") config.solverMaxCards = number;
            else if (key == "solverSamples") config.solverSamples = number;
            else if (key == "solverNodes") config.solverNodes = number;
            else if (key == "solverScale") config.solverScale = number;
            else if (key == "pairRunPenalty") config.pairRunPenalty = number;
            else if (key == "springRescueBonus") config.springRescueBonus = number;
            else if (key == "fullLeadPlan") config.fullLeadPlan = number != 0;
            else if (key == "softLeadPlanner") config.softLeadPlanner = number != 0;
            else if (key == "rolloutBombScore") config.rolloutBombScore = number != 0;
            else if (key == "constrainedSample") config.constrainedSample = number != 0;
            else if (key == "followAllRollout") config.followAllRollout = number != 0;
            else if (key == "earlyLeadRollout") config.earlyLeadRollout = number != 0;
            else if (key == "tacticalUpgrades") config.tacticalUpgrades = number != 0;
            else FAIL("unknown PDK_AI_CANDIDATE key " << key);
        }
        start = end + 1;
    }
    return config;
}

struct LineupResult {
    std::array<long long, 3> scores{0, 0, 0};
    std::array<int, 3> wins{0, 0, 0};
    int rounds{0};
};

// Plays `deals` independent deals, each in all three seat rotations, on all cores.
LineupResult RunLineup(const std::array<game::AiStrategyClass*, 3>& strategies, unsigned seedBase, int deals) {
    const int total = deals * 3;
    std::vector<SimRoundResult> results(static_cast<std::size_t>(total));
    std::atomic<int> next{0};
    std::mutex errorMutex;
    std::exception_ptr error;
    auto worker = [&]() {
        try {
            for (int i = next++; i < total; i = next++) {
                results[static_cast<std::size_t>(i)] = RunSimRound(
                    strategies, seedBase + static_cast<unsigned>(i / 3), std::nullopt, nullptr, i % 3);
            }
        } catch (...) {
            std::lock_guard<std::mutex> lock(errorMutex);
            if (!error) {
                error = std::current_exception();
            }
            next = total;
        }
    };
    std::vector<std::thread> threads;
    for (unsigned i = 0; i < std::max(1u, std::thread::hardware_concurrency()); ++i) {
        threads.emplace_back(worker);
    }
    for (std::thread& thread : threads) {
        thread.join();
    }
    if (error) {
        std::rethrow_exception(error);
    }
    LineupResult lineup;
    for (const SimRoundResult& result : results) {
        for (std::size_t i = 0; i < 3; ++i) {
            lineup.scores[i] += result.scores[i];
        }
        ++lineup.wins[static_cast<std::size_t>(rules::PlayerIndex(result.winner))];
    }
    lineup.rounds = total;
    return lineup;
}

void PrintLineup(const char* name, const LineupResult& lineup) {
    std::cout << "lineup " << name << " rounds=" << lineup.rounds
        << " scores P=" << lineup.scores[0] << " A1=" << lineup.scores[1] << " A2=" << lineup.scores[2]
        << " wins P=" << lineup.wins[0] << " A1=" << lineup.wins[1] << " A2=" << lineup.wins[2] << "\n";
}

void PrintTiming(const char* name, AiTimingStats& stats) {
    std::cout << name
        << " calls=" << stats.calls
        << " avg_ms=" << stats.AverageMillis()
        << " p95_ms=" << stats.PercentileMillis(0.95)
        << " p99_ms=" << stats.PercentileMillis(0.99)
        << " max_ms=" << stats.MaxMillis()
        << "\n";
}

void RunRotatedStrongTimingDiagnostic(const char* title) {
    const int roundCount = StrongTimingRoundCount();
    const int roundsPerRotation = std::max(1, roundCount / 3);
    const ::StrongAiConfig config = CandidateConfig();
    TimedAiStrategy timed0(std::make_unique<ConfiguredStrongAi>(config));
    TimedAiStrategy timed1(std::make_unique<ConfiguredStrongAi>(config));
    TimedAiStrategy timed2(std::make_unique<ConfiguredStrongAi>(config));
    std::array<TimedAiStrategy*, 3> timed{&timed0, &timed1, &timed2};
    SimSummary summary;
    std::array<int, 3> strategyWins{0, 0, 0};

    const auto start = std::chrono::steady_clock::now();
    for (int rotation = 0; rotation < 3; ++rotation) {
        for (int round = 0; round < roundsPerRotation; ++round) {
            std::array<TimedAiStrategy*, 3> seated{
                timed[static_cast<std::size_t>(rotation % 3)],
                timed[static_cast<std::size_t>((rotation + 1) % 3)],
                timed[static_cast<std::size_t>((rotation + 2) % 3)]
            };
            std::array<game::AiStrategyClass*, 3> strategies{seated[0], seated[1], seated[2]};
            const SimRoundResult result = RunSimRound(
                strategies,
                20260714u + static_cast<unsigned>(round),
                std::nullopt);
            const int winnerIndex = rules::PlayerIndex(result.winner);
            const int leaderIndex = rules::PlayerIndex(result.leader);
            ++summary.wins[static_cast<std::size_t>(winnerIndex)];
            ++summary.starts[static_cast<std::size_t>(leaderIndex)];
            ++summary.winsByLeader[static_cast<std::size_t>(leaderIndex)][static_cast<std::size_t>(winnerIndex)];
            TimedAiStrategy* winnerStrategy = seated[static_cast<std::size_t>(winnerIndex)];
            for (std::size_t i = 0; i < timed.size(); ++i) {
                if (timed[i] == winnerStrategy) {
                    ++strategyWins[i];
                    break;
                }
            }
        }
    }
    const auto end = std::chrono::steady_clock::now();
    const double elapsedSeconds =
        std::chrono::duration_cast<std::chrono::milliseconds>(end - start).count() / 1000.0;

    const std::array<int, 3>& wins = summary.wins;
    std::cout << title
        << " rotated_rounds=" << roundsPerRotation * 3
        << " rounds_per_rotation=" << roundsPerRotation
        << " elapsed_s=" << elapsedSeconds
        << " wins: Player=" << wins[0]
        << ", AI1=" << wins[1]
        << ", AI2=" << wins[2]
        << "; strategy_wins: Strong0=" << strategyWins[0]
        << ", Strong1=" << strategyWins[1]
        << ", StrongSlot2=" << strategyWins[2]
        << "; leaders: Player=" << summary.starts[0]
        << ", AI1=" << summary.starts[1]
        << ", AI2=" << summary.starts[2]
        << "\n";
    PrintTiming("Strong0", timed0.stats);
    PrintTiming("Strong1", timed1.stats);
    PrintTiming("StrongSlot2", timed2.stats);

    CHECK(wins[0] + wins[1] + wins[2] == roundsPerRotation * 3);
    CHECK(timed0.stats.calls > 0);
    CHECK(timed1.stats.calls > 0);
    CHECK(timed2.stats.calls > 0);
    CHECK(strategyWins[0] + strategyWins[1] + strategyWins[2] == roundsPerRotation * 3);
}

SimSummary RunAutoplayRounds(std::array<game::AiStrategyClass*, 3> strategies, unsigned seedBase, int roundCount) {
    SimSummary summary;
    std::optional<rules::PlayerId> nextLeader;
    const bool continuous = RunContinuousFairnessRounds();
    int listedAi1LeaderLosses = 0;
    int listedLeaderLosses = 0;
    const std::optional<rules::PlayerId> listedLeader = ListLeaderLossesFor();
    const int listLossesFrom = ListAi1LeaderLossesFromRound();
    const int traceRound = AiFairnessTraceRound();

    // Independent rounds do not depend on each other, so play them on all cores first;
    // the loop below then tallies them in round order exactly as the serial run did.
    std::vector<SimRoundResult> independent;
    if (!continuous) {
        independent.resize(static_cast<std::size_t>(roundCount), SimRoundResult{PLAYER_HUMAN, PLAYER_HUMAN});
        std::atomic<int> nextRound{0};
        std::mutex errorMutex;
        std::exception_ptr error;
        auto worker = [&]() {
            try {
                for (int round = nextRound++; round < roundCount; round = nextRound++) {
                    independent[static_cast<std::size_t>(round)] = RunSimRound(
                        strategies, seedBase + static_cast<unsigned>(round), std::nullopt);
                }
            } catch (...) {
                std::lock_guard<std::mutex> lock(errorMutex);
                if (!error) {
                    error = std::current_exception();
                }
                nextRound = roundCount;
            }
        };
        const unsigned threadCount = std::max(1u, std::thread::hardware_concurrency());
        std::vector<std::thread> threads;
        for (unsigned i = 0; i < threadCount; ++i) {
            threads.emplace_back(worker);
        }
        for (std::thread& thread : threads) {
            thread.join();
        }
        if (error) {
            std::rethrow_exception(error);
        }
    }

    for (int round = 0; round < roundCount; ++round) {
        std::vector<std::string> trace;
        std::vector<std::string>* tracePtr = round == traceRound ? &trace : nullptr;
        const SimRoundResult result = continuous || tracePtr != nullptr
            ? RunSimRound(
                strategies,
                seedBase + static_cast<unsigned>(round),
                continuous ? nextLeader : std::nullopt,
                tracePtr)
            : independent[static_cast<std::size_t>(round)];
        const int winnerIndex = rules::PlayerIndex(result.winner);
        const int leaderIndex = rules::PlayerIndex(result.leader);
        if (round == traceRound) {
            std::cout << "fairness trace round=" << round
                << " seed=" << seedBase + static_cast<unsigned>(round)
                << " leader=" << SimPlayerName(result.leader)
                << " winner=" << SimPlayerName(result.winner) << "\n";
            for (const std::string& line : trace) {
                std::cout << "  " << line << "\n";
            }
        }
        if (ListAi1LeaderLosses() &&
            round >= listLossesFrom &&
            result.leader == PLAYER_AI1 &&
            result.winner != PLAYER_AI1 &&
            listedAi1LeaderLosses < 24) {
            std::cout << "AI1 leader loss round=" << round
                << " seed=" << seedBase + static_cast<unsigned>(round)
                << " winner=" << SimPlayerName(result.winner) << "\n";
            listedAi1LeaderLosses++;
        }
        if (listedLeader &&
            round >= listLossesFrom &&
            result.leader == *listedLeader &&
            result.winner != PLAYER_AI1 &&
            listedLeaderLosses < 24) {
            std::cout << "AI1 loss leader=" << SimPlayerName(*listedLeader)
                << " round=" << round
                << " seed=" << seedBase + static_cast<unsigned>(round)
                << " winner=" << SimPlayerName(result.winner) << "\n";
            listedLeaderLosses++;
        }
        ++summary.wins[static_cast<std::size_t>(winnerIndex)];
        ++summary.starts[static_cast<std::size_t>(leaderIndex)];
        ++summary.winsByLeader[static_cast<std::size_t>(leaderIndex)][static_cast<std::size_t>(winnerIndex)];
        for (std::size_t i = 0; i < 3; ++i) {
            summary.scores[i] += result.scores[i];
        }
        if (roundCount >= 200) {
            const std::size_t bucket = static_cast<std::size_t>(round / 100);
            if (summary.bucketWins.size() <= bucket) {
                summary.bucketWins.resize(bucket + 1);
                summary.bucketStarts.resize(bucket + 1);
                summary.bucketWinsByLeader.resize(bucket + 1);
            }
            ++summary.bucketWins[bucket][static_cast<std::size_t>(winnerIndex)];
            ++summary.bucketStarts[bucket][static_cast<std::size_t>(leaderIndex)];
            ++summary.bucketWinsByLeader[bucket][static_cast<std::size_t>(leaderIndex)][static_cast<std::size_t>(winnerIndex)];
        }
        if (continuous) {
            nextLeader = result.winner;
        }
    }

    return summary;
}

class MockExternalAiController final : public game::ExternalAiControllerClass {
public:
    explicit MockExternalAiController(
        game::ExternalAiResult result,
        rules::PlayerId handledPlayer = PLAYER_AI1)
        : result_(result), handledPlayer_(handledPlayer) {}

    bool CanHandle(rules::PlayerId player) const override {
        return player == handledPlayer_;
    }

    bool HasPending() const override {
        return pending_;
    }

    void Start(const game::ExternalAiRequest& request) override {
        startCount++;
        lastRequest = request;
        pending_ = true;
    }

    bool TryGetResult(game::ExternalAiResult& out) override {
        if (!pending_) {
            return false;
        }
        pending_ = false;
        out = result_;
        return true;
    }

    void Cancel() override {
        pending_ = false;
    }

    int startCount{0};
    std::optional<game::ExternalAiRequest> lastRequest;

private:
    game::ExternalAiResult result_;
    rules::PlayerId handledPlayer_{PLAYER_AI1};
    bool pending_{false};
};

void WaitForAsyncAi(game::GameState& state) {
    for (int i = 0; i < 200 && state.ExternalAiPending(); ++i) {
        state.Update(0.05f);
        if (state.ExternalAiPending()) {
            std::this_thread::sleep_for(std::chrono::milliseconds(1));
        }
    }
}

} // namespace

TEST_CASE("game state can finish a full three player autoplay round") {
    game::GameState state;
    state.StartNewRound("Tester", 20260606u);
    state.ToggleAutoplay();

    for (int i = 0; i < 600 && !state.IsRoundOver(); ++i) {
        state.Update(0.5f);
        state.ClearEvents();
    }

    CHECK(state.IsRoundOver());
    const stats::RoundRecord& record = state.LastRoundRecord();
    CHECK((record.winner == PLAYER_HUMAN ||
           record.winner == PLAYER_AI1 ||
           record.winner == PLAYER_AI2));
    CHECK(record.remainingCards[rules::PlayerIndex(record.winner)] == 0);
    CHECK(record.scores[0] + record.scores[1] + record.scores[2] == 0);
}

TEST_CASE("round trace writes json with human move state when enabled") {
    const auto root = std::filesystem::temp_directory_path() / "pao_de_kuai_round_trace_tests";
    std::filesystem::remove_all(root);
    std::filesystem::create_directories(root);

    game::GameState state;
    state.SetRoundTraceEnabled(true);
    state.SetRoundTraceRoot(root.string());
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE, SUIT_SPADES)}),
            rules::MakeCards({C(RANK_FOUR, SUIT_SPADES)}),
            rules::MakeCards({C(RANK_FIVE, SUIT_SPADES)})
        },
        PLAYER_HUMAN,
        std::nullopt,
        PLAYER_HUMAN);

    state.TogglePlayerCard(0);
    REQUIRE(state.PlaySelected());
    REQUIRE(state.IsRoundOver());
    REQUIRE_FALSE(state.LastRoundTracePath().empty());

    std::ifstream file(state.LastRoundTracePath(), std::ios::binary);
    REQUIRE(file.good());
    const std::string json((std::istreambuf_iterator<char>(file)), std::istreambuf_iterator<char>());
    CHECK(json.find("pdk_round_trace") != std::string::npos);
    CHECK(json.find("\"schemaVersion\":\t2") != std::string::npos);
    CHECK(json.find("\"appVersion\"") != std::string::npos);
    CHECK(json.find("\"buildRevision\"") != std::string::npos);
    CHECK(json.find("\"rulesVersion\":\t\"pdk48-v1\"") != std::string::npos);
    CHECK(json.find("\"turnOrder\":\t\"counterclockwise\"") != std::string::npos);
    CHECK(json.find("\"strategy\":\t\"human\"") != std::string::npos);
    CHECK(json.find("\"strategy\":\t\"basic\"") != std::string::npos);
    CHECK(json.find("\"strategyVersion\":\t\"1\"") != std::string::npos);
    CHECK(json.find("\"initialHands\"") != std::string::npos);
    CHECK(json.find("\"turns\"") != std::string::npos);
    CHECK(json.find("\"source\":\t\"human\"") != std::string::npos);
    CHECK(json.find("\"finalCards\"") != std::string::npos);
    CHECK(json.find("\"3S\"") != std::string::npos);
    CHECK(json.find("\"winner\":\t\"player\"") != std::string::npos);

    file.close();
    std::filesystem::remove_all(root);
}

TEST_CASE("disabled strong ai beats basic over 1000 autoplay rounds" * doctest::skip(!RunAiFairnessTest())) {
    const int roundCount = AiFairnessRoundCount();
    // On the default seed StrongAI 2.2 won 48.2% continuous (the winner keeps leading,
    // which inflates the strong seat) and 44.8% independent.  StrongAI 2.3 wins 43.2% and
    // 43.0%: its endgame search only minimises the human seat's points, so it feeds the
    // basic AI2 as a teammate.  The game itself always seats two strong AIs, and there
    // 2.3 takes clearly more points from the human seat (see the duel test).
    const int minStrongPercent = 42;
    const int minStrongWins = (roundCount * minStrongPercent + 99) / 100;

    game::BasicAiStrategy playerAi;
    game::BasicAiStrategy ai1Basic;
    game::StrongAiStrategy strongAi;
    game::BasicAiStrategy ai2Basic;
    game::StrongAiStrategy ai2Strong;
    const bool ai2IsStrong = FairnessAi2IsStrong();
    game::AiStrategyClass* ai1 = RunStrongFairnessStrategy() ? static_cast<game::AiStrategyClass*>(&strongAi) : &ai1Basic;
    game::AiStrategyClass* ai2 = ai2IsStrong ? static_cast<game::AiStrategyClass*>(&ai2Strong) : &ai2Basic;
    const SimSummary summary = RunAutoplayRounds(
        std::array<game::AiStrategyClass*, 3>{&playerAi, ai1, ai2},
        FairnessSeedBase(),
        roundCount);
    const std::array<int, 3>& wins = summary.wins;

    std::cout << "AI1 vs Basic scores: Player=" << summary.scores[0] << ", AI1=" << summary.scores[1]
        << ", AI2=" << summary.scores[2] << "\n";
    std::cout << "AI1 vs Basic wins: Player=" << wins[0] << ", AI1=" << wins[1] << ", AI2=" << wins[2]
        << "; leaders: Player=" << summary.starts[0] << ", AI1=" << summary.starts[1] << ", AI2=" << summary.starts[2]
        << "; by leader P=(" << summary.winsByLeader[0][0] << ", " << summary.winsByLeader[0][1] << ", " << summary.winsByLeader[0][2]
        << ") A1=(" << summary.winsByLeader[1][0] << ", " << summary.winsByLeader[1][1] << ", " << summary.winsByLeader[1][2]
        << ") A2=(" << summary.winsByLeader[2][0] << ", " << summary.winsByLeader[2][1] << ", " << summary.winsByLeader[2][2] << ")\n";
    for (std::size_t i = 0; i < summary.bucketWins.size(); ++i) {
        const auto& bucket = summary.bucketWins[i];
        const auto& starts = summary.bucketStarts[i];
        const auto& byLeader = summary.bucketWinsByLeader[i];
        std::cout << "  bucket " << (i * 100) << '-' << (i * 100 + 99)
            << ": Player=" << bucket[0] << ", AI1=" << bucket[1] << ", AI2=" << bucket[2]
            << "; leaders P=" << starts[0] << ", A1=" << starts[1] << ", A2=" << starts[2]
            << "; rows P=(" << byLeader[0][0] << ", " << byLeader[0][1] << ", " << byLeader[0][2]
            << ") A1=(" << byLeader[1][0] << ", " << byLeader[1][1] << ", " << byLeader[1][2]
            << ") A2=(" << byLeader[2][0] << ", " << byLeader[2][1] << ", " << byLeader[2][2] << ")\n";
    }

    INFO("AI1 vs Basic wins: Player=" << wins[0] << ", AI1=" << wins[1] << ", AI2=" << wins[2]
        << "; leaders: Player=" << summary.starts[0] << ", AI1=" << summary.starts[1] << ", AI2=" << summary.starts[2]
        << "; by leader P=(" << summary.winsByLeader[0][0] << ", " << summary.winsByLeader[0][1] << ", " << summary.winsByLeader[0][2]
        << ") A1=(" << summary.winsByLeader[1][0] << ", " << summary.winsByLeader[1][1] << ", " << summary.winsByLeader[1][2]
        << ") A2=(" << summary.winsByLeader[2][0] << ", " << summary.winsByLeader[2][1] << ", " << summary.winsByLeader[2][2] << ")");
    CHECK(wins[0] + wins[1] + wins[2] == roundCount);
    if (!ai2IsStrong) {
        CHECK(wins[rules::PlayerIndex(PLAYER_AI1)] >= minStrongWins);
        CHECK(summary.scores[static_cast<std::size_t>(rules::PlayerIndex(PLAYER_AI1))] > 0);
    }
}

bool RunAiDuel() {
    const char* value = std::getenv("PDK_RUN_AI_DUEL");
    return value != nullptr && value[0] != '\0' && value[0] != '0';
}

// Tuning yardstick.  "expert": the human seat is played by the frozen StrongAI 2.2 (a
// strong player who treats both AIs as opponents) against two candidate AIs; the
// candidate is better the lower the expert's points.  "basic": a basic player against
// two candidates, as a regression guard.  PDK_AI_DUEL_DEALS deals (default 1000), each
// in three seat rotations, from PDK_AI_FAIRNESS_SEED.
TEST_CASE("disabled strong ai duel against a frozen 2.2 expert" * doctest::skip(!RunAiDuel())) {
    const char* dealsText = std::getenv("PDK_AI_DUEL_DEALS");
    const int deals = dealsText != nullptr && std::atoi(dealsText) > 0 ? std::atoi(dealsText) : 1000;
    const unsigned seed = FairnessSeedBase();
    const char* lineupText = std::getenv("PDK_AI_DUEL_LINEUP");
    const std::string lineup = lineupText != nullptr ? lineupText : "expert,basic";

    ConfiguredStrongAi expert(::StrongAiConfig_V22());
    ConfiguredStrongAi candidate1(CandidateConfig());
    ConfiguredStrongAi candidate2(CandidateConfig());
    game::BasicAiStrategy basic;

    if (lineup.find("expert") != std::string::npos) {
        const LineupResult result = RunLineup({&expert, &candidate1, &candidate2}, seed, deals);
        PrintLineup("expert", result);
        CHECK(result.scores[0] + result.scores[1] + result.scores[2] == 0);
    }
    if (lineup.find("basic") != std::string::npos) {
        const LineupResult result = RunLineup({&basic, &candidate1, &candidate2}, seed, deals);
        PrintLineup("basic", result);
        CHECK(result.scores[0] + result.scores[1] + result.scores[2] == 0);
    }
    if (lineup.find("solo") != std::string::npos) {
        ConfiguredStrongAi expert1(::StrongAiConfig_V22());
        ConfiguredStrongAi expert2(::StrongAiConfig_V22());
        const LineupResult result = RunLineup({&candidate1, &expert1, &expert2}, seed, deals);
        PrintLineup("solo_vs_2xV22", result);
        CHECK(result.scores[0] + result.scores[1] + result.scores[2] == 0);
    }
    if (lineup.find("mirror") != std::string::npos) {
        ConfiguredStrongAi candidate3(CandidateConfig());
        const LineupResult result = RunLineup({&candidate1, &candidate2, &candidate3}, seed, deals);
        PrintLineup("mirror", result);
        CHECK(result.scores[0] + result.scores[1] + result.scores[2] == 0);
    }
}

namespace {

bool ParseCardCode(const char* text, ::Card* out) {
    if (text == nullptr || text[0] == '\0') {
        return false;
    }
    const std::string s(text);
    if (s.size() < 2) {
        return false;
    }
    const char suitChar = s.back();
    const std::string rankPart = s.substr(0, s.size() - 1);
    Rank rank = RANK_THREE;
    if (rankPart == "3") rank = RANK_THREE;
    else if (rankPart == "4") rank = RANK_FOUR;
    else if (rankPart == "5") rank = RANK_FIVE;
    else if (rankPart == "6") rank = RANK_SIX;
    else if (rankPart == "7") rank = RANK_SEVEN;
    else if (rankPart == "8") rank = RANK_EIGHT;
    else if (rankPart == "9") rank = RANK_NINE;
    else if (rankPart == "10") rank = RANK_TEN;
    else if (rankPart == "J") rank = RANK_JACK;
    else if (rankPart == "Q") rank = RANK_QUEEN;
    else if (rankPart == "K") rank = RANK_KING;
    else if (rankPart == "A") rank = RANK_ACE;
    else if (rankPart == "2") rank = RANK_TWO;
    else return false;

    Suit suit = SUIT_SPADES;
    if (suitChar == 'S') suit = SUIT_SPADES;
    else if (suitChar == 'H') suit = SUIT_HEARTS;
    else if (suitChar == 'C') suit = SUIT_CLUBS;
    else if (suitChar == 'D') suit = SUIT_DIAMONDS;
    else return false;

    out->rank = rank;
    out->suit = suit;
    return true;
}

int ParseSeatName(const char* name) {
    if (name == nullptr) return -1;
    if (std::strcmp(name, "player") == 0) return 0;
    if (std::strcmp(name, "ai1") == 0) return 1;
    if (std::strcmp(name, "ai2") == 0) return 2;
    return -1;
}

bool ParseCardsArray(const cJSON* arr, ::Cards* out) {
    Cards_Clear(out);
    if (!cJSON_IsArray(arr)) return false;
    const int n = cJSON_GetArraySize(arr);
    for (int i = 0; i < n; ++i) {
        const cJSON* item = cJSON_GetArrayItem(arr, i);
        ::Card card{};
        if (!cJSON_IsString(item) || !ParseCardCode(item->valuestring, &card)) {
            return false;
        }
        Cards_Push(out, card);
    }
    return true;
}

bool HasFourOfAKind(const ::Cards* hand) {
    int counts[16] = {};
    for (int i = 0; i < hand->count; ++i) {
        counts[hand->items[i].rank]++;
    }
    for (int r = RANK_THREE; r <= RANK_KING; ++r) {
        if (counts[r] == 4) return true;
    }
    return false;
}

bool MoveSplitsBomb(const ::Cards* hand, const ::Cards* played) {
    if (played->count == 0 || played->count == hand->count) return false;
    int handCounts[16] = {};
    int playCounts[16] = {};
    for (int i = 0; i < hand->count; ++i) handCounts[hand->items[i].rank]++;
    for (int i = 0; i < played->count; ++i) playCounts[played->items[i].rank]++;
    for (int r = RANK_THREE; r <= RANK_KING; ++r) {
        if (handCounts[r] == 4 && playCounts[r] > 0 && playCounts[r] < 4) {
            return true;
        }
    }
    return false;
}

bool RunTraceAudit() {
    const char* value = std::getenv("PDK_RUN_TRACE_AUDIT");
    return value != nullptr && value[0] != '\0';
}

} // namespace

TEST_CASE("disabled audit strong ai on real round-traces" * doctest::skip(!RunTraceAudit())) {
    const char* dirEnv = std::getenv("PDK_RUN_TRACE_AUDIT");
    const std::filesystem::path root(dirEnv);
    const char* limitEnv = std::getenv("PDK_TRACE_AUDIT_MAX_FILES");
    const int maxFiles = limitEnv != nullptr && std::atoi(limitEnv) > 0 ? std::atoi(limitEnv) : 800;

    int filesScanned = 0;
    int t1Total = 0, t1V23Pair = 0, t1V24Pair = 0, t1V23Consec = 0, t1V24Consec = 0, t1V23Straight = 0, t1V24Straight = 0;
    int feedTotal = 0, feedV23Small = 0, feedV24Small = 0;
    int bombTotal = 0, bombV23Split = 0, bombV24Split = 0;

    std::vector<std::filesystem::path> files;
    for (const auto& entry : std::filesystem::recursive_directory_iterator(root)) {
        if (entry.is_regular_file() && entry.path().extension() == ".json") {
            files.push_back(entry.path());
        }
    }
    std::sort(files.begin(), files.end(), std::greater<std::filesystem::path>());

    for (const auto& path : files) {
        if (filesScanned >= maxFiles) break;
        std::ifstream in(path, std::ios::binary);
        if (!in) continue;
        const std::string content((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
        cJSON* doc = cJSON_Parse(content.c_str());
        if (doc == nullptr) continue;

        const cJSON* players = cJSON_GetObjectItemCaseSensitive(doc, "players");
        bool isV23 = false;
        if (cJSON_IsArray(players)) {
            const int pn = cJSON_GetArraySize(players);
            for (int i = 0; i < pn; ++i) {
                const cJSON* p = cJSON_GetArrayItem(players, i);
                const cJSON* ver = cJSON_GetObjectItemCaseSensitive(p, "strategyVersion");
                if (cJSON_IsString(ver) && std::strcmp(ver->valuestring, "2.3") == 0) {
                    isV23 = true;
                    break;
                }
            }
        }
        if (!isV23) {
            cJSON_Delete(doc);
            continue;
        }
        filesScanned++;

        const int roundLeader = ParseSeatName(
            cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(doc, "roundLeader")));
        const cJSON* turns = cJSON_GetObjectItemCaseSensitive(doc, "turns");
        if (!cJSON_IsArray(turns)) {
            cJSON_Delete(doc);
            continue;
        }

        ::Cards playedSoFar;
        Cards_Clear(&playedSoFar);
        ::OptionalPassObservation passObs[PDK_AI_SEATS];
        ::PassHistory passHist[PDK_AI_SEATS];
        std::memset(passObs, 0, sizeof(passObs));
        std::memset(passHist, 0, sizeof(passHist));
        ::HandPattern lastPat{};
        bool hasLastPat = false;

        const int tn = cJSON_GetArraySize(turns);
        for (int ti = 0; ti < tn; ++ti) {
            const cJSON* turn = cJSON_GetArrayItem(turns, ti);
            const int actor = ParseSeatName(
                cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(turn, "actor")));
            const cJSON* before = cJSON_GetObjectItemCaseSensitive(turn, "before");
            const cJSON* hands = cJSON_GetObjectItemCaseSensitive(before, "hands");
            const cJSON* finalAction = cJSON_GetObjectItemCaseSensitive(turn, "finalAction");
            const char* actionStr = cJSON_GetStringValue(
                cJSON_GetObjectItemCaseSensitive(finalAction, "action"));
            const cJSON* finalCardsJson = cJSON_GetObjectItemCaseSensitive(turn, "finalCards");
            ::Cards finalCards;
            Cards_Clear(&finalCards);
            if (actionStr != nullptr && std::strcmp(actionStr, "play") == 0) {
                ParseCardsArray(finalCardsJson, &finalCards);
            }

            const int passCount = cJSON_GetObjectItemCaseSensitive(before, "passCount")->valueint;
            const cJSON* lastCardsJson = cJSON_GetObjectItemCaseSensitive(before, "lastCards");
            const bool leading = !cJSON_IsArray(lastCardsJson) || cJSON_GetArraySize(lastCardsJson) == 0;
            const int lastMover = ParseSeatName(
                cJSON_GetStringValue(cJSON_GetObjectItemCaseSensitive(before, "lastMovePlayer")));

            if (actor >= 1 && actor <= 2 && hands != nullptr) {
                ::Cards seatHands[3];
                const char* seatNames[3] = {"player", "ai1", "ai2"};
                bool ok = true;
                for (int s = 0; s < 3; ++s) {
                    if (!ParseCardsArray(cJSON_GetObjectItemCaseSensitive(hands, seatNames[s]), &seatHands[s])) {
                        ok = false;
                        break;
                    }
                }
                if (ok) {
                    const bool checkT1 = (ti == 0 && leading && seatHands[actor].count == 16);
                    const bool checkFeed = (actor == 2 && leading && seatHands[1].count == 1 && seatHands[2].count > 1);
                    const bool checkBomb = HasFourOfAKind(&seatHands[actor]) && seatHands[actor].count > 4;

                    if (checkT1 || checkFeed || checkBomb) {
                        ::AiContext ctx;
                        std::memset(&ctx, 0, sizeof(ctx));
                        ctx.leading = leading;
                        if (!leading && hasLastPat) ctx.previous = lastPat;
                        ctx.currentPlayerIndex = actor;
                        ctx.lastMovePlayerIndex = lastMover >= 0 ? lastMover : actor;
                        ctx.trickLeaderIndex = leading ? actor : ctx.lastMovePlayerIndex;
                        ctx.roundLeaderIndex = roundLeader >= 0 ? roundLeader : 0;
                        ctx.currentTrickPassCount = passCount;
                        ctx.ownRemainingCards = seatHands[actor].count;
                        ctx.minOpponentRemainingCards = 99;
                        for (int s = 0; s < 3; ++s) {
                            ctx.remainingCards[s] = seatHands[s].count;
                            if (s != actor && seatHands[s].count < ctx.minOpponentRemainingCards) {
                                ctx.minOpponentRemainingCards = seatHands[s].count;
                            }
                        }
                        ctx.nextPlayerRemainingCards = seatHands[(actor + 2) % 3].count;
                        ctx.playedCards = playedSoFar;
                        std::memcpy(ctx.passObservations, passObs, sizeof(passObs));
                        std::memcpy(ctx.passHistory, passHist, sizeof(passHist));
                        ctx.strongConfig = nullptr;

                        const ::AiMoveChoice v24 = StrongAiStrategy_ChooseMove(&seatHands[actor], &ctx);

                        if (checkT1 && finalCards.count > 0) {
                            ::MoveValidation v23Val = ValidateLead(&finalCards, 16);
                            if (v23Val.ok) {
                                t1Total++;
                                if (v23Val.pattern.type == PATTERN_PAIR) t1V23Pair++;
                                if (v23Val.pattern.type == PATTERN_CONSECUTIVE_PAIRS) t1V23Consec++;
                                if (v23Val.pattern.type == PATTERN_STRAIGHT) t1V23Straight++;
                                if (!v24.pass) {
                                    if (v24.pattern.type == PATTERN_PAIR) t1V24Pair++;
                                    if (v24.pattern.type == PATTERN_CONSECUTIVE_PAIRS) t1V24Consec++;
                                    if (v24.pattern.type == PATTERN_STRAIGHT) t1V24Straight++;
                                }
                            }
                        }
                        if (checkFeed && finalCards.count > 0) {
                            ::MoveValidation v23Val = ValidateLead(&finalCards, seatHands[actor].count);
                            if (v23Val.ok) {
                                feedTotal++;
                                if (v23Val.pattern.type == PATTERN_SINGLE &&
                                    RankValue(v23Val.pattern.mainRank) <= RankValue(RANK_TEN)) {
                                    feedV23Small++;
                                }
                                if (!v24.pass && v24.pattern.type == PATTERN_SINGLE &&
                                    RankValue(v24.pattern.mainRank) <= RankValue(RANK_TEN)) {
                                    feedV24Small++;
                                }
                            }
                        }
                        if (checkBomb && !v24.pass && finalCards.count > 0) {
                            bombTotal++;
                            if (MoveSplitsBomb(&seatHands[actor], &finalCards)) bombV23Split++;
                            if (MoveSplitsBomb(&seatHands[actor], &v24.cards)) bombV24Split++;
                        }
                    }
                }
            }

            if (actionStr != nullptr && std::strcmp(actionStr, "play") == 0 && finalCards.count > 0) {
                ::MoveValidation val = leading
                    ? ValidateLead(&finalCards, 16)
                    : ValidateFollow(&finalCards, &lastPat, 16);
                if (!val.ok) {
                    val = ValidateLead(&finalCards, finalCards.count);
                }
                if (val.ok) {
                    lastPat = val.pattern;
                    hasLastPat = true;
                }
                Cards_Append(&playedSoFar, &finalCards);
            } else if (actor >= 0 && actor < 3 && hasLastPat) {
                passObs[actor].has = true;
                passObs[actor].value.pattern = lastPat;
                const int histCap = static_cast<int>(sizeof(passHist[actor].items) / sizeof(passHist[actor].items[0]));
                if (passHist[actor].count < histCap) {
                    passHist[actor].items[passHist[actor].count++].pattern = lastPat;
                }
            }
        }
        cJSON_Delete(doc);
    }

    auto pct = [](int num, int den) -> double {
        return den > 0 ? (100.0 * static_cast<double>(num) / static_cast<double>(den)) : 0.0;
    };
    std::cout << "TRACE AUDIT (v2.3 files=" << filesScanned << ")\n"
              << "  Turn-1 leads (n=" << t1Total << "):\n"
              << "    pair:       v2.3=" << t1V23Pair << " (" << pct(t1V23Pair, t1Total) << "%)"
              << " -> v2.4=" << t1V24Pair << " (" << pct(t1V24Pair, t1Total) << "%)\n"
              << "    consecPair: v2.3=" << t1V23Consec << " (" << pct(t1V23Consec, t1Total) << "%)"
              << " -> v2.4=" << t1V24Consec << " (" << pct(t1V24Consec, t1Total) << "%)\n"
              << "    straight:   v2.3=" << t1V23Straight << " (" << pct(t1V23Straight, t1Total) << "%)"
              << " -> v2.4=" << t1V24Straight << " (" << pct(t1V24Straight, t1Total) << "%)\n"
              << "  AI2 lead vs 1-card AI1 (n=" << feedTotal << "):\n"
              << "    <=10 single feed: v2.3=" << feedV23Small << " (" << pct(feedV23Small, feedTotal) << "%)"
              << " -> v2.4=" << feedV24Small << " (" << pct(feedV24Small, feedTotal) << "%)\n"
              << "  Bomb-holding turns (n=" << bombTotal << "):\n"
              << "    bomb split: v2.3=" << bombV23Split << " (" << pct(bombV23Split, bombTotal) << "%)"
              << " -> v2.4=" << bombV24Split << " (" << pct(bombV24Split, bombTotal) << "%)\n";
    CHECK(filesScanned > 0);
}

TEST_CASE("disabled strong baseline timing diagnostics over rotated 30 rounds" * doctest::skip(!RunStrongBaselineDiagnostics())) {
    RunRotatedStrongTimingDiagnostic("Strong timing diagnostics");
}

TEST_CASE("disabled compare strong ai decisions against basic seeds" * doctest::skip(!RunAiCompareDiagnostics())) {
    const int roundCount = AiFairnessRoundCount();
    const unsigned seedBase = AiCompareSeedBase();
    const unsigned traceSeed = AiCompareTraceSeed();
    const std::optional<rules::PlayerId> forcedLeader = AiCompareForcedLeader();

    game::BasicAiStrategy basicPlayer;
    game::BasicAiStrategy basicAi1;
    game::BasicAiStrategy basicAi2;
    game::StrongAiStrategy strongAi;

    int strongGains = 0;
    int strongRegressions = 0;
    int sameWins = 0;
    for (int round = 0; round < roundCount; ++round) {
        const unsigned seed = seedBase + static_cast<unsigned>(round);
        std::vector<std::string> basicTrace;
        std::vector<std::string> strongTrace;
        std::vector<std::string>* basicTracePtr = traceSeed == seed ? &basicTrace : nullptr;
        std::vector<std::string>* strongTracePtr = traceSeed == seed ? &strongTrace : nullptr;

        const SimRoundResult basic = RunSimRound(
            std::array<game::AiStrategyClass*, 3>{&basicPlayer, &basicAi1, &basicAi2},
            seed,
            forcedLeader,
            basicTracePtr);
        const SimRoundResult strong = RunSimRound(
            std::array<game::AiStrategyClass*, 3>{&basicPlayer, &strongAi, &basicAi2},
            seed,
            forcedLeader,
            strongTracePtr);

        const bool basicAi1Win = basic.winner == PLAYER_AI1;
        const bool strongAi1Win = strong.winner == PLAYER_AI1;
        if (basicAi1Win && !strongAi1Win) {
            strongRegressions++;
            if (strongRegressions <= 12) {
                std::cout << "regression seed=" << seed
                    << " basicWinner=" << SimPlayerName(basic.winner)
                    << " strongWinner=" << SimPlayerName(strong.winner)
                    << " leader=" << SimPlayerName(strong.leader) << "\n";
            }
        } else if (!basicAi1Win && strongAi1Win) {
            strongGains++;
            if (strongGains <= 12) {
                std::cout << "gain seed=" << seed
                    << " basicWinner=" << SimPlayerName(basic.winner)
                    << " strongWinner=" << SimPlayerName(strong.winner)
                    << " leader=" << SimPlayerName(strong.leader) << "\n";
            }
        } else if (basicAi1Win && strongAi1Win) {
            sameWins++;
        }

        if (traceSeed == seed) {
            std::cout << "basic trace seed=" << seed << " winner=" << SimPlayerName(basic.winner) << "\n";
            for (const std::string& line : basicTrace) {
                std::cout << "  " << line << "\n";
            }
            std::cout << "strong trace seed=" << seed << " winner=" << SimPlayerName(strong.winner) << "\n";
            for (const std::string& line : strongTrace) {
                std::cout << "  " << line << "\n";
            }
        }
    }

    std::cout << "compare strong-vs-basic independent seeds: gains=" << strongGains
        << ", regressions=" << strongRegressions
        << ", sameAi1Wins=" << sameWins << "\n";
}

TEST_CASE("first round starts from the spade three holder") {
    game::GameState state;
    state.StartNewRound("Tester", 20260606u);

    const rules::PlayerId starter = state.CurrentPlayer();
    CHECK(HasCard(state.Players()[rules::PlayerIndex(starter)].hand, C(RANK_THREE, SUIT_SPADES)));
    REQUIRE_FALSE(state.Events().empty());
    CHECK(state.Events().front().type == game::GameEventType::RoundStarted);
    CHECK(state.Events().front().player == starter);
    CHECK(state.Events().front().message == "黑桃 3 玩家先出");
}

TEST_CASE("next round starts from previous winner and later winner overrides it") {
    const unsigned nonPlayerSeed = SeedWhereFirstLeaderIsNot(PLAYER_HUMAN);
    const unsigned nonAi1Seed = SeedWhereFirstLeaderIsNot(PLAYER_AI1);
    REQUIRE(nonPlayerSeed != 0);
    REQUIRE(nonAi1Seed != 0);

    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_FOUR)}),
            rules::MakeCards({C(RANK_FIVE)})
        },
        PLAYER_HUMAN,
        std::nullopt,
        PLAYER_HUMAN);

    state.TogglePlayerCard(0);
    REQUIRE(state.PlaySelected());
    REQUIRE(state.IsRoundOver());
    CHECK(state.LastRoundRecord().winner == PLAYER_HUMAN);

    state.StartNewRound("Tester", nonPlayerSeed);
    CHECK(state.CurrentPlayer() == PLAYER_HUMAN);
    REQUIRE_FALSE(state.Events().empty());
    CHECK(state.Events().back().type == game::GameEventType::RoundStarted);
    CHECK(state.Events().back().message == "上局赢家先出");

    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_FOUR)}),
            rules::MakeCards({C(RANK_FIVE)})
        },
        PLAYER_AI1,
        std::nullopt,
        PLAYER_AI1);

    state.Update(1.0f);
    REQUIRE(state.IsRoundOver());
    CHECK(state.LastRoundRecord().winner == PLAYER_AI1);

    state.StartNewRound("Tester", nonAi1Seed);
    CHECK(state.CurrentPlayer() == PLAYER_AI1);
    REQUIRE_FALSE(state.Events().empty());
    CHECK(state.Events().back().type == game::GameEventType::RoundStarted);
    CHECK(state.Events().back().message == "上局赢家先出");
}

TEST_CASE("starting a new round cancels autoplay") {
    game::GameState state;
    state.StartNewRound("Tester", 20260606u);
    state.ToggleAutoplay();
    REQUIRE(state.Autoplay());

    state.StartNewRound("Tester", 20260607u);
    CHECK_FALSE(state.Autoplay());
}

TEST_CASE("turn order is counterclockwise so the left-hand player is upstream") {
    game::GameState state;
    bool foundAi2Start = false;
    for (unsigned seed = 1; seed < 300 && !foundAi2Start; ++seed) {
        state.StartNewRound("Tester", seed);
        if (state.CurrentPlayer() == PLAYER_AI2) {
            foundAi2Start = true;
        }
    }
    REQUIRE(foundAi2Start);

    state.Update(0.2f);
    CHECK(state.CurrentPlayer() == PLAYER_AI2);
    state.Update(1.0f);
    CHECK(state.CurrentPlayer() == PLAYER_AI1);
}

TEST_CASE("AI1 can use local async strong controller and records a local decision") {
    const auto fourLead = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    game::LocalAiController* local = game::LocalAiController_Create();
    game::LocalAiController_SetStrategy(local, PLAYER_AI1, game::LOCAL_AI_STRONG);
    const game::ExternalAiController localIface = game::LocalAiController_Interface(local);
    const game::StrategyMetadata metadata =
        game::ExternalAiController_MetadataFor(&localIface, PLAYER_AI1);
    CHECK(std::string(metadata.strategy) == "strong");
    CHECK(std::string(metadata.strategyVersion) == "2.4");

    game::GameState state;
    state.SetExternalAiController(localIface);
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_FIVE), C(RANK_SIX)}),
            rules::MakeCards({C(RANK_SEVEN)})
        },
        PLAYER_AI1,
        fourLead,
        PLAYER_HUMAN);

    state.Update(1.0f);
    CHECK(state.ExternalAiPending());
    WaitForAsyncAi(state);

    CHECK_FALSE(state.ExternalAiPending());
    REQUIRE(state.TurnRecords().size() == 1);
    const game::TurnRecord& record = state.TurnRecords().back();
    CHECK(record.actor == PLAYER_AI1);
    CHECK(record.source == game::TURN_SOURCE_LOCAL_AI);
    CHECK(std::string(record.strategy.strategy) == "strong");
    CHECK(std::string(record.strategy.strategyVersion) == "2.4");
    CHECK(record.accepted);
    CHECK(std::string(record.finalAction.action) == "play");
    REQUIRE_FALSE(state.LastCards().empty());
    CHECK(rules::RankValue(state.LastCards().front().rank) > rules::RankValue(RANK_FOUR));
}

TEST_CASE("AI1 only legal move is recorded without calling the async controller") {
    const auto fourLead = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    auto* controller = new MockExternalAiController(game::ExternalAiResult{});

    game::GameState state;
    state.SetExternalAiController(game::Transfer(controller));
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_FIVE)}),
            rules::MakeCards({C(RANK_SEVEN)})
        },
        PLAYER_AI1,
        fourLead,
        PLAYER_HUMAN);

    state.Update(1.0f);
    CHECK(controller->startCount == 0);
    REQUIRE(state.TurnRecords().size() == 1);
    CHECK(state.TurnRecords().back().source == game::TURN_SOURCE_LOCAL_AI);
    CHECK(state.TurnRecords().back().reason == game::TURN_REASON_ONLY_LEGAL_MOVE);
}

TEST_CASE("local AI2 actions are recorded but not external controlled") {
    const auto fourLead = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    auto* controller = new MockExternalAiController(game::ExternalAiResult{});

    game::GameState state;
    state.SetExternalAiController(game::Transfer(controller));
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_SIX)}),
            rules::MakeCards({C(RANK_FIVE)})
        },
        PLAYER_AI2,
        fourLead,
        PLAYER_HUMAN);

    state.Update(1.0f);
    CHECK(controller->startCount == 0);
    REQUIRE(state.TurnRecords().size() == 1);
    CHECK(state.TurnRecords().back().actor == PLAYER_AI2);
    CHECK(state.TurnRecords().back().source == game::TURN_SOURCE_LOCAL_AI);
}

TEST_CASE("AI2 forced move is recorded when AI2 is external controlled") {
    const auto fourLead = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    auto* controller = new MockExternalAiController(
        game::ExternalAiResult{},
        PLAYER_AI2);

    game::GameState state;
    state.SetExternalAiController(game::Transfer(controller));
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_SIX)}),
            rules::MakeCards({C(RANK_FIVE)})
        },
        PLAYER_AI2,
        fourLead,
        PLAYER_HUMAN);

    state.Update(1.0f);
    CHECK(controller->startCount == 0);
    REQUIRE(state.TurnRecords().size() == 1);
    const game::TurnRecord& record = state.TurnRecords().back();
    CHECK(record.actor == PLAYER_AI2);
    CHECK(record.reason == game::TURN_REASON_ONLY_LEGAL_MOVE);
    CHECK_FALSE(record.trace.reasoningContent[0] == '\0');
}

TEST_CASE("AI2 can use local async basic controller through multi controller routing") {
    const auto fourLead = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    auto* otherController = new MockExternalAiController(
        game::ExternalAiResult{},
        PLAYER_AI1);
    game::LocalAiController* local = game::LocalAiController_Create();
    game::LocalAiController_SetStrategy(local, PLAYER_AI2, game::LOCAL_AI_BASIC);

    game::GameState state;
    const game::ExternalAiController controllers[2] = {
        game::Transfer(otherController),
        game::LocalAiController_Interface(local)
    };
    state.SetExternalAiControllers(controllers, 2);
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_SEVEN)}),
            rules::MakeCards({C(RANK_FIVE), C(RANK_SIX)})
        },
        PLAYER_AI2,
        fourLead,
        PLAYER_HUMAN);

    state.Update(1.0f);
    CHECK(state.ExternalAiPending());
    CHECK(otherController->startCount == 0);
    WaitForAsyncAi(state);

    CHECK_FALSE(state.ExternalAiPending());
    REQUIRE(state.TurnRecords().size() == 1);
    const game::TurnRecord& record = state.TurnRecords().back();
    CHECK(record.actor == PLAYER_AI2);
    CHECK(record.source == game::TURN_SOURCE_LOCAL_AI);
    CHECK(record.accepted);
    REQUIRE_FALSE(state.LastCards().empty());
    CHECK(rules::RankValue(state.LastCards().front().rank) > rules::RankValue(RANK_FOUR));
}

TEST_CASE("failed async AI result falls back to the built-in local strategy") {
    const auto fourLead = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    auto* controller = new MockExternalAiController(game::ExternalAiResult{});

    game::GameState state;
    state.SetExternalAiController(game::Transfer(controller));
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_FIVE), C(RANK_SIX)}),
            rules::MakeCards({C(RANK_SEVEN)})
        },
        PLAYER_AI1,
        fourLead,
        PLAYER_HUMAN);

    state.Update(1.0f);
    CHECK(controller->startCount == 1);
    state.Update(0.1f);
    REQUIRE(state.TurnRecords().size() == 1);
    const game::TurnRecord& record = state.TurnRecords().back();
    CHECK(record.source == game::TURN_SOURCE_LOCAL_AI);
    CHECK(record.accepted);
    CHECK(std::string(record.finalAction.action) == "play");
    CHECK_FALSE(state.LastCards().empty());
}

TEST_CASE("hint passes directly when player cannot beat and pass is blocked when player can beat") {
    const auto aceLead = rules::IdentifyPattern(MakeCards({C(RANK_ACE)})).pattern;
    game::GameState cannotBeat;
    cannotBeat.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_KING)}),
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_FOUR)})
        },
        PLAYER_HUMAN,
        aceLead,
        PLAYER_AI1);

    CHECK(cannotBeat.CanCurrentPlayerPass());
    CHECK(cannotBeat.ApplyHint());
    REQUIRE_FALSE(cannotBeat.Events().empty());
    CHECK(cannotBeat.Events().back().type == game::GameEventType::Passed);
    CHECK(cannotBeat.CurrentPlayer() == PLAYER_AI2);

    const auto fourLead = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    game::GameState canBeat;
    canBeat.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_FIVE)}),
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_SIX)})
        },
        PLAYER_HUMAN,
        fourLead,
        PLAYER_AI1);

    CHECK_FALSE(canBeat.CanCurrentPlayerPass());
    CHECK_FALSE(canBeat.PassHuman());
    REQUIRE_FALSE(canBeat.Events().empty());
    CHECK(canBeat.Events().back().type == game::GameEventType::InvalidMove);
}

TEST_CASE("hint switches to recommendation or toggles it off when already selected") {
    const auto fourLead = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE), C(RANK_FIVE)}),
            rules::MakeCards({C(RANK_SIX)}),
            rules::MakeCards({C(RANK_SEVEN)})
        },
        PLAYER_HUMAN,
        fourLead,
        PLAYER_AI1);

    state.TogglePlayerCard(0);
    REQUIRE(state.SelectedIndices().contains(0));

    REQUIRE(state.ApplyHint());
    CHECK_FALSE(state.SelectedIndices().contains(0));
    CHECK(state.SelectedIndices().contains(1));
    CHECK(state.HintIndices().size() == 1);
    CHECK(state.HintIndices()[0] == 1);

    REQUIRE(state.ApplyHint());
    CHECK(state.SelectedIndices().empty());
    CHECK(state.HintIndices().empty());
}

TEST_CASE("hint follows triple with two using five cards") {
    const auto previous = rules::IdentifyPattern(MakeCards({
        C(RANK_THREE),
        C(RANK_THREE, SUIT_HEARTS),
        C(RANK_THREE, SUIT_DIAMONDS),
        C(RANK_SEVEN),
        C(RANK_EIGHT)
    })).pattern;
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({
                C(RANK_FOUR),
                C(RANK_FOUR, SUIT_HEARTS),
                C(RANK_FOUR, SUIT_DIAMONDS),
                C(RANK_FIVE),
                C(RANK_SIX)
            }),
            rules::MakeCards({C(RANK_EIGHT)}),
            rules::MakeCards({C(RANK_NINE)})
        },
        PLAYER_HUMAN,
        previous,
        PLAYER_AI1);

    REQUIRE(state.ApplyHint());
    CHECK(state.SelectedIndices().size() == 5);
    REQUIRE_FALSE(state.Events().empty());
    const game::GameEvent& event = state.Events().back();
    CHECK(event.type == game::GameEventType::Hint);
    CHECK(event.cards.size() == 5);
    CHECK(CountRank(event.cards, RANK_FOUR) == 3);
}

TEST_CASE("upstream AI follows with high singleton when player has reported single") {
    const auto previous = rules::IdentifyPattern(MakeCards({C(RANK_SEVEN)})).pattern;
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_EIGHT), C(RANK_KING)}),
            rules::MakeCards({C(RANK_FOUR)})
        },
        PLAYER_AI1,
        previous,
        PLAYER_AI2);

    state.Update(1.0f);

    REQUIRE(state.LastCards().size() == 1);
    CHECK(state.LastCards().front().rank == RANK_KING);
    CHECK(state.CurrentPlayer() == PLAYER_HUMAN);
}

TEST_CASE("game state tracks played cards and clears observations for a fresh test round") {
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE), C(RANK_FOUR)}),
            rules::MakeCards({C(RANK_ACE)}),
            rules::MakeCards({C(RANK_KING)})
        },
        PLAYER_HUMAN,
        std::nullopt,
        PLAYER_HUMAN);

    state.TogglePlayerCard(0);
    REQUIRE(state.PlaySelected());
    REQUIRE(state.PlayedCards().size() == 1);
    CHECK(state.PlayedCards().front().rank == RANK_THREE);

    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_ACE)}),
            rules::MakeCards({C(RANK_KING)})
        },
        PLAYER_HUMAN,
        std::nullopt,
        PLAYER_HUMAN);

    CHECK(state.PlayedCards().empty());
    for (int i = 0; i < game::PDK_AI_SEATS; ++i) {
        CHECK_FALSE(state.PassObservations()[i].has);
    }
}

TEST_CASE("game state records pass observations from mandatory-play rule") {
    const auto queenLead = rules::IdentifyPattern(MakeCards({C(RANK_QUEEN)})).pattern;
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_JACK)}),
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_FOUR)})
        },
        PLAYER_HUMAN,
        queenLead,
        PLAYER_AI1);

    REQUIRE(state.PassHuman());
    const auto& observation = state.PassObservations()[rules::PlayerIndex(PLAYER_HUMAN)];
    REQUIRE(observation.has);
    CHECK(observation.value.pattern.type == PATTERN_SINGLE);
    CHECK(observation.value.pattern.mainRank == RANK_QUEEN);
    CHECK(observation.value.remainingCards == 1);
}

TEST_CASE("ai pass observations survive the relaunch lead") {
    const auto queenLead = rules::IdentifyPattern(MakeCards({C(RANK_QUEEN)})).pattern;
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_ACE)}),
            rules::MakeCards({C(RANK_JACK)}),
            rules::MakeCards({C(RANK_TEN)})
        },
        PLAYER_AI2,
        queenLead,
        PLAYER_HUMAN);

    state.Update(1.0f);
    state.Update(1.0f);

    CHECK(state.CurrentPlayer() == PLAYER_HUMAN);
    CHECK_FALSE(state.LastPattern().has_value());
    const auto& ai1Observation = state.PassObservations()[rules::PlayerIndex(PLAYER_AI1)];
    const auto& ai2Observation = state.PassObservations()[rules::PlayerIndex(PLAYER_AI2)];
    REQUIRE(ai1Observation.has);
    REQUIRE(ai2Observation.has);
    CHECK(ai1Observation.value.pattern.mainRank == RANK_QUEEN);
    CHECK(ai2Observation.value.pattern.mainRank == RANK_QUEEN);
}

TEST_CASE("ai bomb talk ignores existing normal talk cooldown") {
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_THREE), C(RANK_FOUR), C(RANK_FIVE), C(RANK_SEVEN), C(RANK_NINE)}),
            rules::MakeCards({C(RANK_KING)})
        },
        PLAYER_AI1,
        std::nullopt,
        PLAYER_AI1);
    state.Update(1.0f);
    REQUIRE_FALSE(TalkMessages(state).empty());

    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_ACE)}),
            rules::MakeCards({
                C(RANK_THREE),
                C(RANK_THREE, SUIT_HEARTS),
                C(RANK_THREE, SUIT_DIAMONDS),
                C(RANK_THREE, SUIT_CLUBS)
            }),
            rules::MakeCards({C(RANK_KING)})
        },
        PLAYER_AI1,
        std::nullopt,
        PLAYER_AI1);
    state.Update(1.0f);

    CHECK(HasTalkContaining(state, "炸"));
}

TEST_CASE("ai talks when forced to break a good group") {
    const auto previous = rules::IdentifyPattern(MakeCards({C(RANK_ACE)})).pattern;
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_TWO), C(RANK_TWO, SUIT_HEARTS)}),
            rules::MakeCards({C(RANK_KING)})
        },
        PLAYER_AI1,
        previous,
        PLAYER_HUMAN);

    state.Update(1.0f);

    CHECK((HasTalkContaining(state, "拆") || HasTalkContaining(state, "心疼") || HasTalkContaining(state, "好牌")));
}

TEST_CASE("ai reacts when it cannot beat a seven card move") {
    const auto previous = rules::IdentifyPattern(MakeCards({
        C(RANK_THREE), C(RANK_FOUR), C(RANK_FIVE), C(RANK_SIX),
        C(RANK_SEVEN), C(RANK_EIGHT), C(RANK_NINE)
    })).pattern;
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({C(RANK_KING)}),
            rules::MakeCards({C(RANK_ACE)})
        },
        PLAYER_AI1,
        previous,
        PLAYER_HUMAN);

    state.Update(1.0f);

    CHECK((HasTalkContaining(state, "一串") || HasTalkContaining(state, "顶") || HasTalkContaining(state, "接不住")));
}

TEST_CASE("ai taunts when it plays seven or more cards") {
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_TWO)}),
            rules::MakeCards({
                C(RANK_THREE), C(RANK_FOUR), C(RANK_FIVE), C(RANK_SIX),
                C(RANK_SEVEN), C(RANK_EIGHT), C(RANK_NINE)
            }),
            rules::MakeCards({C(RANK_ACE)})
        },
        PLAYER_AI1,
        std::nullopt,
        PLAYER_AI1);

    state.Update(1.0f);

    CHECK((HasTalkContaining(state, "一大把") || HasTalkContaining(state, "帅") || HasTalkContaining(state, "清爽")));
}

TEST_CASE("ai comments on human good moves and avoids immediate repeated wording") {
    game::GameState state;
    auto dealHumanStraight = [&]() {
        state.TestSetRound(
            std::array<rules::Cards, 3>{
                rules::MakeCards({
                    C(RANK_THREE), C(RANK_FOUR), C(RANK_FIVE), C(RANK_SIX),
                    C(RANK_SEVEN), C(RANK_EIGHT), C(RANK_NINE)
                }),
                rules::MakeCards({C(RANK_ACE)}),
                rules::MakeCards({C(RANK_KING)})
            },
            PLAYER_HUMAN,
            std::nullopt,
            PLAYER_HUMAN);
        for (int i = 0; i < 7; ++i) {
            state.TogglePlayerCard(i);
        }
        REQUIRE(state.PlaySelected());
        const auto messages = TalkMessages(state);
        REQUIRE_FALSE(messages.empty());
        return messages.front();
    };

    const std::string first = dealHumanStraight();
    const std::string second = dealHumanStraight();

    CHECK((first.find("顺子") != std::string::npos || first.find("一串") != std::string::npos));
    CHECK((second.find("顺子") != std::string::npos || second.find("一串") != std::string::npos));
    CHECK(first != second);
}

TEST_CASE("round end talk prefers leftover plane") {
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({C(RANK_THREE)}),
            rules::MakeCards({
                C(RANK_FOUR), C(RANK_FOUR, SUIT_HEARTS), C(RANK_FOUR, SUIT_DIAMONDS),
                C(RANK_FIVE), C(RANK_FIVE, SUIT_HEARTS), C(RANK_FIVE, SUIT_DIAMONDS)
            }),
            rules::MakeCards({C(RANK_KING)})
        },
        PLAYER_HUMAN,
        std::nullopt,
        PLAYER_HUMAN);
    state.TogglePlayerCard(0);
    REQUIRE(state.PlaySelected());

    CHECK(HasTalkContaining(state, "飞机"));
}

TEST_CASE("a bomb beaten by a bigger bomb scores nothing in game state") {
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({
                C(RANK_THREE), C(RANK_THREE, SUIT_HEARTS),
                C(RANK_THREE, SUIT_DIAMONDS), C(RANK_THREE, SUIT_CLUBS),
                C(RANK_FOUR)
            }),
            rules::MakeCards({C(RANK_SEVEN), C(RANK_EIGHT)}),
            rules::MakeCards({
                C(RANK_FOUR, SUIT_HEARTS), C(RANK_FOUR, SUIT_DIAMONDS),
                C(RANK_FOUR, SUIT_CLUBS), C(RANK_FOUR, SUIT_SPADES),
                C(RANK_FIVE), C(RANK_SIX)
            })
        },
        PLAYER_HUMAN,
        std::nullopt,
        PLAYER_HUMAN);

    for (int i = 0; i < 4; ++i) {
        state.TogglePlayerCard(i);
    }
    REQUIRE(state.PlaySelected());
    REQUIRE(state.CurrentPlayer() == PLAYER_AI2);

    // AI2 must beat the bomb with its bigger bomb, which suppresses the first one.
    state.Update(1.0f);
    REQUIRE(state.BombEvents().size() == 2);
    CHECK(state.BombEvents()[0].by == PLAYER_HUMAN);
    CHECK(state.BombEvents()[0].beaten);
    CHECK(state.BombEvents()[1].by == PLAYER_AI2);
    CHECK_FALSE(state.BombEvents()[1].beaten);

    for (int i = 0; i < 40 && !state.IsRoundOver(); ++i) {
        if (state.IsHumanTurn()) {
            state.PassHuman();
        }
        state.Update(1.0f);
    }
    REQUIRE(state.IsRoundOver());

    const stats::RoundRecord& record = state.LastRoundRecord();
    CHECK(record.winner == PLAYER_AI1);
    CHECK(record.bombs.size() == 2);
    CHECK(record.bombs[0].beaten);
    CHECK_FALSE(record.bombs[1].beaten);
    // Only AI2's bomb scored: the beaten bomb gives its owner nothing.
    CHECK(record.scores == std::array<int, 3>{-10, -10, 20});
}

TEST_CASE("a bomb led in a separate trick still scores after another bomb was beaten") {
    game::GameState state;
    state.TestSetRound(
        std::array<rules::Cards, 3>{
            rules::MakeCards({
                C(RANK_THREE), C(RANK_THREE, SUIT_HEARTS),
                C(RANK_THREE, SUIT_DIAMONDS), C(RANK_THREE, SUIT_CLUBS),
                C(RANK_FIVE), C(RANK_FIVE, SUIT_HEARTS),
                C(RANK_FIVE, SUIT_DIAMONDS), C(RANK_FIVE, SUIT_CLUBS)
            }),
            rules::MakeCards({C(RANK_EIGHT), C(RANK_NINE)}),
            rules::MakeCards({C(RANK_SIX), C(RANK_SEVEN)})
        },
        PLAYER_HUMAN,
        std::nullopt,
        PLAYER_HUMAN);

    for (int i = 0; i < 4; ++i) {
        state.TogglePlayerCard(i);
    }
    REQUIRE(state.PlaySelected());

    state.Update(1.0f);
    state.Update(1.0f);
    REQUIRE(state.CurrentPlayer() == PLAYER_HUMAN);

    // Second bomb is led in a fresh trick, so the first trick ending must not mark it beaten.
    for (int i = 0; i < 4; ++i) {
        state.TogglePlayerCard(i);
    }
    REQUIRE(state.PlaySelected());
    REQUIRE(state.IsRoundOver());

    const stats::RoundRecord& record = state.LastRoundRecord();
    CHECK(record.winner == PLAYER_HUMAN);
    REQUIRE(record.bombs.size() == 2);
    CHECK_FALSE(record.bombs[0].beaten);
    CHECK_FALSE(record.bombs[1].beaten);
    CHECK(record.scores == std::array<int, 3>{44, -22, -22});
    CHECK(record.scores[0] + record.scores[1] + record.scores[2] == 0);
}
