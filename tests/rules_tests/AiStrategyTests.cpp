#include <doctest/doctest.h>

#include "TestHelpers.h"
#include "TestWeakAiStrategy.h"
#include "game/CppCompat.h"

#include <algorithm>
#include <random>
#include <vector>

using namespace pdk;
using tests::C;
using tests::CountRank;
using tests::FollowContext;
using tests::LeadContext;

TEST_CASE("ai triple with two keeps an existing pair as a pair") {
    game::BasicAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE),
        C(RANK_THREE, SUIT_HEARTS),
        C(RANK_THREE, SUIT_DIAMONDS),
        C(RANK_FOUR),
        C(RANK_FOUR, SUIT_HEARTS),
        C(RANK_FIVE),
        C(RANK_SIX)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_TRIPLE_WITH_PAIR);
    CHECK(CountRank(choice.cards, RANK_THREE) == 3);
    CHECK(CountRank(choice.cards, RANK_FOUR) == 0);
    CHECK(CountRank(choice.cards, RANK_FIVE) == 1);
    CHECK(CountRank(choice.cards, RANK_SIX) == 1);
}

TEST_CASE("ai lead prefers triple with two loose kickers over triple with one") {
    game::BasicAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_SIX),
        C(RANK_SIX, SUIT_HEARTS),
        C(RANK_SIX, SUIT_DIAMONDS),
        C(RANK_SEVEN),
        C(RANK_NINE),
        C(RANK_KING),
        C(RANK_ACE)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_TRIPLE_WITH_PAIR);
    CHECK(choice.cards.size() == 5);
    CHECK(CountRank(choice.cards, RANK_SIX) == 3);
    CHECK(CountRank(choice.cards, RANK_SEVEN) == 1);
    CHECK(CountRank(choice.cards, RANK_NINE) == 1);
    CHECK(CountRank(choice.cards, RANK_KING) == 0);
    CHECK(CountRank(choice.cards, RANK_ACE) == 0);
}

TEST_CASE("strong ai triple with two preserves high control kickers") {
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_SIX),
        C(RANK_SIX, SUIT_HEARTS),
        C(RANK_SIX, SUIT_DIAMONDS),
        C(RANK_SEVEN),
        C(RANK_NINE),
        C(RANK_KING),
        C(RANK_ACE),
        C(RANK_TWO)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_TRIPLE_WITH_PAIR);
    CHECK(CountRank(choice.cards, RANK_SIX) == 3);
    CHECK(CountRank(choice.cards, RANK_SEVEN) == 1);
    CHECK(CountRank(choice.cards, RANK_NINE) == 1);
    CHECK(CountRank(choice.cards, RANK_KING) == 0);
    CHECK(CountRank(choice.cards, RANK_ACE) == 0);
    CHECK(CountRank(choice.cards, RANK_TWO) == 0);
}

TEST_CASE("ai lead uses the full consecutive pairs run") {
    game::BasicAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE),
        C(RANK_THREE, SUIT_HEARTS),
        C(RANK_FOUR),
        C(RANK_FOUR, SUIT_HEARTS),
        C(RANK_FIVE),
        C(RANK_FIVE, SUIT_HEARTS)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_CONSECUTIVE_PAIRS);
    CHECK(choice.pattern.cardCount == 6);
    CHECK(choice.cards.size() == 6);
}

TEST_CASE("ai lead keeps extending consecutive pairs before leaving loose singles") {
    game::BasicAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE),
        C(RANK_THREE, SUIT_HEARTS),
        C(RANK_FOUR),
        C(RANK_FOUR, SUIT_HEARTS),
        C(RANK_FIVE),
        C(RANK_FIVE, SUIT_HEARTS),
        C(RANK_SEVEN),
        C(RANK_NINE)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_CONSECUTIVE_PAIRS);
    CHECK(choice.pattern.cardCount == 6);
    CHECK(choice.cards.size() == 6);
}

TEST_CASE("ai plane uses singleton kickers before breaking pairs or triples") {
    game::BasicAiStrategy ai;
    const auto previous = rules::IdentifyPattern(MakeCards({
        C(RANK_THREE),
        C(RANK_THREE, SUIT_HEARTS),
        C(RANK_THREE, SUIT_DIAMONDS),
        C(RANK_FOUR),
        C(RANK_FOUR, SUIT_HEARTS),
        C(RANK_FOUR, SUIT_DIAMONDS),
        C(RANK_SIX),
        C(RANK_SEVEN)
    })).pattern;
    const rules::Cards hand = MakeCards({
        C(RANK_FOUR),
        C(RANK_FOUR, SUIT_HEARTS),
        C(RANK_FOUR, SUIT_DIAMONDS),
        C(RANK_FIVE),
        C(RANK_FIVE, SUIT_HEARTS),
        C(RANK_FIVE, SUIT_DIAMONDS),
        C(RANK_SIX),
        C(RANK_SIX, SUIT_HEARTS),
        C(RANK_SEVEN),
        C(RANK_EIGHT),
        C(RANK_NINE),
        C(RANK_NINE, SUIT_HEARTS),
        C(RANK_NINE, SUIT_DIAMONDS)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, FollowContext(previous, static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_PLANE);
    CHECK(CountRank(choice.cards, RANK_FOUR) == 3);
    CHECK(CountRank(choice.cards, RANK_FIVE) == 3);
    CHECK(CountRank(choice.cards, RANK_SIX) == 0);
    CHECK(CountRank(choice.cards, RANK_SEVEN) == 1);
    CHECK(CountRank(choice.cards, RANK_EIGHT) == 1);
    CHECK(CountRank(choice.cards, RANK_NINE) == 0);
}

TEST_CASE("ai follow chooses a higher singleton when it preserves a pair") {
    game::BasicAiStrategy ai;
    const auto previous = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    const rules::Cards hand = MakeCards({
        C(RANK_FIVE),
        C(RANK_FIVE, SUIT_HEARTS),
        C(RANK_SIX)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, FollowContext(previous, static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_SIX);
    CHECK(CountRank(choice.cards, RANK_FIVE) == 0);
    CHECK(CountRank(choice.cards, RANK_SIX) == 1);
}

TEST_CASE("ai lead avoids a small singleton when next player has one card") {
    game::BasicAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE),
        C(RANK_EIGHT),
        C(RANK_ACE)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size()), 1, 1));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_ACE);
    CHECK(CountRank(choice.cards, RANK_THREE) == 0);
    CHECK(CountRank(choice.cards, RANK_ACE) == 1);
}

TEST_CASE("ai lead uses king instead of eight when next player has one card") {
    game::BasicAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_EIGHT),
        C(RANK_KING)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size()), 1, 1));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_KING);
}

TEST_CASE("ai follow uses high singleton when next player has one card") {
    game::BasicAiStrategy ai;
    const auto previous = rules::IdentifyPattern(MakeCards({C(RANK_SEVEN)})).pattern;
    rules::Cards hand = MakeCards({
        C(RANK_EIGHT),
        C(RANK_KING)
    });
    game::AiContext context = FollowContext(previous, static_cast<int>(hand.size()));
    context.nextPlayerRemainingCards = 1;
    context.minOpponentRemainingCards = 1;

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_KING);
}

TEST_CASE("ai normal lead does not throw high control singleton first") {
    game::BasicAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE),
        C(RANK_THREE, SUIT_HEARTS),
        C(RANK_SIX),
        C(RANK_SEVEN),
        C(RANK_SEVEN, SUIT_HEARTS),
        C(RANK_SEVEN, SUIT_DIAMONDS),
        C(RANK_EIGHT),
        C(RANK_NINE),
        C(RANK_TEN),
        C(RANK_ACE)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size()), 10, 10));

    CHECK_FALSE(choice.pass);
    const bool throwsAceSingleton = choice.pattern.type == PATTERN_SINGLE && choice.pattern.mainRank == RANK_ACE;
    CHECK_FALSE(throwsAceSingleton);
    CHECK(CountRank(choice.cards, RANK_ACE) == 0);
    CHECK(choice.pattern.mainRank < RANK_ACE);
}

TEST_CASE("ai lead uses proven safe singleton and keeps higher control cards") {
    game::BasicAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_QUEEN),
        C(RANK_KING),
        C(RANK_ACE),
        C(RANK_TWO)
    });
    game::AiContext context = LeadContext(static_cast<int>(hand.size()), 10, 10);
    context.currentPlayerIndex = 1;
    game::SetRemainingCards(context, 10, static_cast<int>(hand.size()), 10);
    game::SetPassObservation(context.passObservations[0], game::PassObservation{rules::HandPattern{PATTERN_SINGLE, RANK_QUEEN, 1}, 10});

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_QUEEN);
    CHECK(CountRank(choice.cards, RANK_ACE) == 0);
    CHECK(CountRank(choice.cards, RANK_TWO) == 0);
}

TEST_CASE("ai urgent lead can still use high singleton despite safe singleton observation") {
    game::BasicAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_QUEEN),
        C(RANK_KING),
        C(RANK_ACE)
    });
    game::AiContext context = LeadContext(static_cast<int>(hand.size()), 1, 1);
    context.currentPlayerIndex = 1;
    game::SetRemainingCards(context, 1, static_cast<int>(hand.size()), 8);
    game::SetPassObservation(context.passObservations[2], game::PassObservation{rules::HandPattern{PATTERN_SINGLE, RANK_QUEEN, 1}, 8});

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_ACE);
}

TEST_CASE("test weak ai lead ignores one-card defense and plays the lowest singleton") {
    tests::TestWeakAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE),
        C(RANK_EIGHT),
        C(RANK_ACE)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size()), 1, 1));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_THREE);
}

TEST_CASE("test weak ai follow breaks a pair to use the lowest beating singleton") {
    tests::TestWeakAiStrategy ai;
    const auto previous = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    const rules::Cards hand = MakeCards({
        C(RANK_FIVE),
        C(RANK_FIVE, SUIT_HEARTS),
        C(RANK_SIX)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, FollowContext(previous, static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_FIVE);
    CHECK(CountRank(choice.cards, RANK_FIVE) == 1);
    CHECK(CountRank(choice.cards, RANK_SIX) == 0);
}

TEST_CASE("strong ai uses proven pass information for a safe singleton lead") {
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_QUEEN),
        C(RANK_KING),
        C(RANK_ACE),
        C(RANK_TWO)
    });
    game::AiContext context = LeadContext(static_cast<int>(hand.size()), 8, 8);
    context.currentPlayerIndex = 1;
    game::SetRemainingCards(context, 8, static_cast<int>(hand.size()), 8);
    game::SetPassObservation(context.passObservations[0], game::PassObservation{rules::HandPattern{PATTERN_SINGLE, RANK_QUEEN, 1}, 8});
    game::SetPassObservation(context.passObservations[2], game::PassObservation{rules::HandPattern{PATTERN_SINGLE, RANK_QUEEN, 1}, 8});

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_QUEEN);
}

TEST_CASE("strong ai urgent follow uses a high singleton blocker") {
    game::StrongAiStrategy ai;
    const auto previous = rules::IdentifyPattern(MakeCards({C(RANK_SEVEN)})).pattern;
    rules::Cards hand = MakeCards({
        C(RANK_EIGHT),
        C(RANK_KING)
    });
    game::AiContext context = FollowContext(previous, static_cast<int>(hand.size()));
    context.nextPlayerRemainingCards = 1;
    context.minOpponentRemainingCards = 1;

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_KING);
}

TEST_CASE("strong ai lead blocks a one-card opponent even when not next player") {
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE),
        C(RANK_EIGHT),
        C(RANK_ACE)
    });
    game::AiContext context = LeadContext(static_cast<int>(hand.size()), 6, 1);
    game::SetRemainingCards(context, static_cast<int>(hand.size()), 6, 1);

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_ACE);
}

TEST_CASE("strong ai follow blocks a one-card opponent even when not next player") {
    game::StrongAiStrategy ai;
    const auto previous = rules::IdentifyPattern(MakeCards({C(RANK_SEVEN)})).pattern;
    rules::Cards hand = MakeCards({
        C(RANK_EIGHT),
        C(RANK_KING)
    });
    game::AiContext context = FollowContext(previous, static_cast<int>(hand.size()));
    context.nextPlayerRemainingCards = 6;
    context.minOpponentRemainingCards = 1;
    game::SetRemainingCards(context, static_cast<int>(hand.size()), 6, 1);

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_KING);
}

TEST_CASE("strong ai early lead prefers a multi-card plan") {
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE), C(RANK_THREE, SUIT_HEARTS),
        C(RANK_FOUR), C(RANK_FOUR, SUIT_HEARTS),
        C(RANK_SEVEN), C(RANK_SEVEN, SUIT_HEARTS),
        C(RANK_FIVE), C(RANK_NINE), C(RANK_JACK),
        C(RANK_QUEEN), C(RANK_KING), C(RANK_ACE), C(RANK_TWO)
    });
    game::AiContext context = LeadContext(static_cast<int>(hand.size()), 13, 13);
    context.currentPlayerIndex = 1;
    context.roundLeaderIndex = 1;
    game::SetRemainingCards(context, 13, static_cast<int>(hand.size()), 13);

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.cards.size() >= 4);
    CHECK(choice.pattern.type != PATTERN_SINGLE);
}

TEST_CASE("strong ai does not use three cards from a bomb as a triple") {
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_SEVEN), C(RANK_SEVEN, SUIT_HEARTS),
        C(RANK_SEVEN, SUIT_DIAMONDS), C(RANK_SEVEN, SUIT_CLUBS),
        C(RANK_THREE), C(RANK_FOUR), C(RANK_ACE)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    const int bombRankUsed = CountRank(choice.cards, RANK_SEVEN);
    CHECK((bombRankUsed == 0 || bombRankUsed == 4));
}

TEST_CASE("strong ai ordinary singleton follow uses the lower beater") {
    game::StrongAiStrategy ai;
    const auto previous = rules::IdentifyPattern(MakeCards({C(RANK_FOUR)})).pattern;
    const rules::Cards hand = MakeCards({
        C(RANK_FIVE), C(RANK_SIX), C(RANK_KING), C(RANK_ACE)
    });
    game::AiContext context = FollowContext(previous, static_cast<int>(hand.size()));
    context.minOpponentRemainingCards = 6;
    context.nextPlayerRemainingCards = 6;

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_FIVE);
}

TEST_CASE("strong ai urgent singleton follow keeps the high blocker") {
    game::StrongAiStrategy ai;
    const auto previous = rules::IdentifyPattern(MakeCards({C(RANK_SEVEN)})).pattern;
    const rules::Cards hand = MakeCards({C(RANK_EIGHT), C(RANK_KING)});
    game::AiContext context = FollowContext(previous, static_cast<int>(hand.size()));
    context.minOpponentRemainingCards = 1;
    context.nextPlayerRemainingCards = 1;

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.mainRank == RANK_KING);
}

TEST_CASE("strong ai midgame lead does not split a pair when a singleton is available") {
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_FOUR), C(RANK_FOUR, SUIT_HEARTS),
        C(RANK_EIGHT), C(RANK_NINE),
        C(RANK_KING), C(RANK_ACE)
    });

    const game::AiMoveChoice choice = ai.ChooseMove(hand, LeadContext(static_cast<int>(hand.size())));

    CHECK_FALSE(choice.pass);
    if (choice.pattern.type == PATTERN_SINGLE) {
        CHECK(choice.pattern.mainRank != RANK_FOUR);
    }
}

TEST_CASE("strong ai blocks the other ai instead of feeding it when next with one card left") {
    // Fair 3-player rule: AI2 must treat a one-card AI1 as an opponent and block with a
    // high single rather than feeding it the lowest single.
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE),
        C(RANK_SEVEN),
        C(RANK_NINE),
        C(RANK_QUEEN),
        C(RANK_KING),
        C(RANK_ACE)
    });
    game::AiContext context = LeadContext(static_cast<int>(hand.size()), 1, 1);
    context.currentPlayerIndex = rules::PlayerIndex(PLAYER_AI2);
    context.roundLeaderIndex = rules::PlayerIndex(PLAYER_AI2);
    game::SetRemainingCards(context, 8, 1, static_cast<int>(hand.size()));

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_SINGLE);
    CHECK(choice.pattern.mainRank == RANK_ACE);
}

TEST_CASE("strong ai leads a pattern a two-card human cannot follow") {
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE),
        C(RANK_FOUR),
        C(RANK_FIVE),
        C(RANK_SIX),
        C(RANK_SEVEN),
        C(RANK_EIGHT, SUIT_HEARTS)
    });
    game::AiContext context = LeadContext(static_cast<int>(hand.size()), 2, 2);
    context.currentPlayerIndex = rules::PlayerIndex(PLAYER_AI1);
    context.roundLeaderIndex = rules::PlayerIndex(PLAYER_AI1);
    game::SetRemainingCards(context, 2, static_cast<int>(hand.size()), 9);

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type == PATTERN_STRAIGHT);
}

namespace {

// Brute-force 2^n set-cover reference for MinimumLeadCount (true Pao De Kuai rules:
// at most one lead in the partition — the final lead — may be a short final triple/plane).
int ReferenceMinimumLeadCount(const rules::Cards& cards) {
    const int n = static_cast<int>(cards.size());
    if (n == 0) {
        return 0;
    }
    const int fullMask = (1 << n) - 1;
    std::vector<int> normalLegal;
    std::vector<int> shortLegal;
    for (int mask = 1; mask <= fullMask; ++mask) {
        ::Cards play;
        Cards_Clear(&play);
        for (int i = 0; i < n; ++i) {
            if ((mask & (1 << i)) != 0) {
                Cards_Push(&play, cards[static_cast<std::size_t>(i)]);
            }
        }
        HandPattern pat{};
        const bool isNormal = IdentifyPatternOnly(&play, play.count + 1, true, &pat, nullptr);
        if (isNormal) {
            normalLegal.push_back(mask);
        } else if (IdentifyPatternOnly(&play, play.count, true, &pat, nullptr)) {
            shortLegal.push_back(mask);
        }
    }
    std::vector<int> dp(static_cast<std::size_t>(fullMask + 1), 99);
    dp[0] = 0;
    for (int rem = 1; rem <= fullMask; ++rem) {
        int first = 0;
        while ((rem & (1 << first)) == 0) {
            ++first;
        }
        int best = 99;
        for (int m : normalLegal) {
            if ((m & (1 << first)) != 0 && (m & rem) == m) {
                const int cand = 1 + dp[static_cast<std::size_t>(rem ^ m)];
                if (cand < best) {
                    best = cand;
                }
            }
        }
        dp[static_cast<std::size_t>(rem)] = best;
    }
    int bestTotal = dp[static_cast<std::size_t>(fullMask)];
    for (int s : shortLegal) {
        const int cand = 1 + dp[static_cast<std::size_t>(fullMask ^ s)];
        if (cand < bestTotal) {
            bestTotal = cand;
        }
    }
    return bestTotal;
}

} // namespace

TEST_CASE("fast MinimumLeadCount matches brute-force 2^n subset DP on random hands") {
    ::Cards sortedDeck = rules::CreatePaoDeKuaiDeck();
    std::sort(sortedDeck.items, sortedDeck.items + sortedDeck.count,
        [](Card lhs, Card rhs) { return lhs.rank < rhs.rank; });
    std::mt19937 rng(20261126u);

    for (int trial = 0; trial < 400; ++trial) {
        ::Cards source = sortedDeck;
        const int window = (trial % 2 == 0) ? 20 : source.count;
        const int offset = (window < source.count)
            ? std::uniform_int_distribution<int>(0, source.count - window)(rng)
            : 0;
        std::shuffle(source.items + offset, source.items + offset + window, rng);
        const int size = std::uniform_int_distribution<int>(1, 11)(rng);
        rules::Cards hand;
        ::Cards cHand;
        Cards_Clear(&cHand);
        for (int i = 0; i < size; ++i) {
            hand.push_back(source.items[offset + i]);
            Cards_Push(&cHand, source.items[offset + i]);
        }
        const int expected = ReferenceMinimumLeadCount(hand);
        const int actual = StrongAi_MinimumLeadCount(&cHand);
        INFO("trial=" << trial << " size=" << size);
        CHECK(actual == expected);
    }

    // Also test explicit 4-of-a-kind + triple / plane edge cases.
    const std::vector<rules::Cards> edgeCases = {
        MakeCards({C(RANK_THREE), C(RANK_THREE, SUIT_HEARTS), C(RANK_THREE, SUIT_DIAMONDS), C(RANK_THREE, SUIT_CLUBS), C(RANK_FOUR)}),
        MakeCards({C(RANK_THREE), C(RANK_THREE, SUIT_HEARTS), C(RANK_THREE, SUIT_DIAMONDS), C(RANK_THREE, SUIT_CLUBS), C(RANK_FOUR), C(RANK_FIVE)}),
        MakeCards({C(RANK_THREE), C(RANK_THREE, SUIT_HEARTS), C(RANK_THREE, SUIT_DIAMONDS), C(RANK_THREE, SUIT_CLUBS),
                   C(RANK_FOUR), C(RANK_FOUR, SUIT_HEARTS), C(RANK_FOUR, SUIT_DIAMONDS), C(RANK_FIVE)}),
        MakeCards({C(RANK_THREE), C(RANK_THREE, SUIT_HEARTS), C(RANK_THREE, SUIT_DIAMONDS), C(RANK_THREE, SUIT_CLUBS),
                   C(RANK_FOUR), C(RANK_FOUR, SUIT_HEARTS), C(RANK_FOUR, SUIT_DIAMONDS), C(RANK_FOUR, SUIT_CLUBS), C(RANK_FIVE)}),
        MakeCards({C(RANK_FIVE), C(RANK_FIVE, SUIT_HEARTS), C(RANK_FIVE, SUIT_DIAMONDS), C(RANK_FIVE, SUIT_CLUBS),
                   C(RANK_SEVEN), C(RANK_EIGHT), C(RANK_EIGHT, SUIT_HEARTS), C(RANK_EIGHT, SUIT_DIAMONDS), C(RANK_NINE), C(RANK_KING)}),
    };
    for (std::size_t idx = 0; idx < edgeCases.size(); ++idx) {
        ::Cards cHand;
        Cards_Clear(&cHand);
        for (const Card& c : edgeCases[idx]) {
            Cards_Push(&cHand, c);
        }
        INFO("edgeCase=" << idx);
        CHECK(StrongAi_MinimumLeadCount(&cHand) == ReferenceMinimumLeadCount(edgeCases[idx]));
    }
}

TEST_CASE("strong ai does not split a bomb on 10-card lead just to force plan=1") {
    // Real round-trace regression: hand 5555 7 888 9 K.
    // Hard planner used to force 888+5+9 (splitting 5555!) because rem 555+7+K had plan=1,
    // throwing away 888+7+9 leaving 5555+K (bomb +20 and control).
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_FIVE), C(RANK_FIVE, SUIT_HEARTS), C(RANK_FIVE, SUIT_DIAMONDS), C(RANK_FIVE, SUIT_CLUBS),
        C(RANK_SEVEN),
        C(RANK_EIGHT), C(RANK_EIGHT, SUIT_HEARTS), C(RANK_EIGHT, SUIT_DIAMONDS),
        C(RANK_NINE), C(RANK_KING)
    });
    game::AiContext context = LeadContext(static_cast<int>(hand.size()), 10, 10);
    context.currentPlayerIndex = rules::PlayerIndex(PLAYER_AI1);
    context.roundLeaderIndex = rules::PlayerIndex(PLAYER_AI1);
    game::SetRemainingCards(context, 10, static_cast<int>(hand.size()), 10);

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    const int fivesUsed = CountRank(choice.cards, RANK_FIVE);
    CHECK((fivesUsed == 0 || fivesUsed == 4));
}

TEST_CASE("strong ai turn-1 lead does not split consecutive pairs for a single pair") {
    // Real round-trace regression: 16-card opening hand with 334455 consecutive pairs
    // used to skip consecutive pairs because rem=10 got LeadCountPlanBonus penalty while
    // a 2-card pair left rem=14 (>12) and got 0.
    game::StrongAiStrategy ai;
    const rules::Cards hand = MakeCards({
        C(RANK_THREE, SUIT_SPADES), C(RANK_THREE, SUIT_HEARTS),
        C(RANK_FOUR), C(RANK_FOUR, SUIT_HEARTS),
        C(RANK_FIVE), C(RANK_FIVE, SUIT_HEARTS),
        C(RANK_SEVEN), C(RANK_EIGHT), C(RANK_NINE),
        C(RANK_TEN), C(RANK_TEN, SUIT_HEARTS),
        C(RANK_JACK), C(RANK_QUEEN), C(RANK_KING),
        C(RANK_ACE), C(RANK_TWO)
    });
    game::AiContext context = LeadContext(16, 16, 16);
    context.currentPlayerIndex = rules::PlayerIndex(PLAYER_AI1);
    context.roundLeaderIndex = rules::PlayerIndex(PLAYER_AI1);
    game::SetRemainingCards(context, 16, 16, 16);

    const game::AiMoveChoice choice = ai.ChooseMove(hand, context);

    CHECK_FALSE(choice.pass);
    CHECK(choice.pattern.type != PATTERN_PAIR);
    CHECK(choice.cards.size() >= 4);
}
