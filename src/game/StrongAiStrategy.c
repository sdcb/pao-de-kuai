#include "game/AiStrategy.h"
#include "game/AiStrategyInternal.h"
#include "game/EndgameSolver.h"

#include "core/Str.h"
#include "rules/Deck.h"
#include "rules/Scoring.h"

#include <windows.h>

#include <stdint.h>
#include <stdlib.h>
#include <string.h>

/*
 * The strong strategy: the basic evaluator plus pass-history inference, lead planning
 * and a parallel rollout search.
 *
 * Pure C (plan.md S8).  What replaced what:
 *
 *   - the two `static std::mutex` around the memo tables became SRWLOCK with
 *     SRWLOCK_INIT (lookups take it shared, inserts exclusive).  This is where losing RAII actually bites, so the rule followed
 *     here is that no function ever holds the lock across a possible exit: every
 *     AcquireSRWLockExclusive sits in a tiny helper whose only way out is the matching
 *     ReleaseSRWLockExclusive (FollowCache_Lookup/_Store, LeadCountCache_Lookup/_Store),
 *     and the callers' early returns all happen after the helper returned, i.e. after
 *     the release.  There is no path that can return between Acquire and Release.
 *   - the four `std::atomic<int>` work counters became `volatile LONG` driven by
 *     InterlockedIncrement / InterlockedExchangeAdd.  InterlockedIncrement returns the
 *     *new* value, so an `x.fetch_add(1)` is written `(int)InterlockedIncrement(&x) - 1`.
 *   - the two `std::array<std::thread, 8>` pools became 8 submissions of one system
 *     thread-pool work item (RunWorkers), with the calling thread running the same work
 *     loop it ran before (`worker();`) and then waiting for the callbacks.
 *   - `std::vector<Candidate>` -> the growable AiCandidateList, `std::map<Rank,int>` ->
 *     AiRankCounts, `std::optional` -> value + bool, `std::sort` -> a stable insertion
 *     sort (std::sort is unstable and the two toolchains order equal elements
 *     differently), `std::min`/`std::max` -> ternaries, `std::move` -> copy,
 *     `std::string` -> Str.
 *
 * Four helpers of the C++ file have no call site in either version: ProvenControlBonus,
 * FinishPlanBonus, LooseSingleCount and EstimatedControlCount (grep each name in
 * StrongAiStrategy.cpp -- one occurrence, the definition).  They are translated verbatim
 * and keep the external linkage they had at namespace scope: a file-local translation
 * would turn them into unused `static` functions, which is a -Wunused-function warning on
 * the -Wall -Wextra build.  Their own helpers stay `static`, because being reachable from
 * these four is enough to keep the compiler quiet.  They are kept rather than deleted so
 * that this file stays a 1:1 port; the strategy simply does not call them today.
 */

enum { PDK_STRONG_WORKERS = 8 };
/* The parallel sample pool is entered with config->leadSamples or ->otherSamples; the cap
 * keeps a mistuned configuration from overrunning the fixed buffers. */
enum { PDK_STRONG_SAMPLE_CAP = 64 };

/* ---- configuration ----------------------------------------------------- */

StrongAiConfig StrongAiConfig_V22(void)
{
    StrongAiConfig config;

    memset(&config, 0, sizeof(config));
    config.teamPlay = true;
    config.teamWinScore = 600;
    config.pointWeight = 150;
    config.endgameDefense = true;
    config.bombSplitPenalty = true;
    config.leadSamples = 9;
    config.otherSamples = 5;
    config.leadRolloutLimit = 8;
    config.followRolloutLimit = 4;
    config.leadRolloutRemainder = 10;
    config.leadRolloutOpponentCards = 8;
    config.followRolloutRemainder = 8;
    config.rolloutPolicy = 0;
    config.endgameSolver = false;
    config.solverMode = 0;
    config.solverMaxCards = 18;
    config.solverSamples = 12;
    config.solverNodes = 20000;
    config.solverScale = 300;
    config.pairRunPenalty = 0;
    config.springRescueBonus = 0;
    return config;
}

/*
 * StrongAI 2.4 (in progress): fair, strictly seat-symmetric strong play without 2v1 AI
 * collusion.  Uses the fair 3-player endgame solver and structural fixes guided by
 * real-player round traces.
 */
StrongAiConfig StrongAiConfig_Default(void)
{
    StrongAiConfig config = StrongAiConfig_V22();

    config.teamPlay = false;
    config.teamWinScore = -2300;
    config.leadSamples = 27;
    config.otherSamples = 15;
    config.endgameSolver = true;
    config.solverMode = 1;
    config.solverMaxCards = 22;
    config.solverScale = 600;
    config.fullLeadPlan = true;
    config.softLeadPlanner = true;
    config.rolloutBombScore = true;
    config.constrainedSample = true;
    config.followAllRollout = true;
    config.earlyLeadRollout = true;
    config.tacticalUpgrades = true;
    return config;
}

static const StrongAiConfig *Cfg(const AiContext *context)
{
    static StrongAiConfig defaults;
    static volatile LONG ready = 0;

    if (context->strongConfig != NULL) {
        return context->strongConfig;
    }
    /* Every thread computes the same value, so a racing first call is harmless; the
     * flag only saves recomputing it. */
    if (ready == 0) {
        defaults = StrongAiConfig_Default();
        InterlockedExchange(&ready, 1);
    }
    return &defaults;
}

/* ---- the two memo tables ---------------------------------------------- */

/*
 * `CachedHasAnyFollowMove` and `MinimumLeadCount` used `std::map` plus `std::mutex`.
 * Both memoise a pure function of their key, so the shape of the table is unobservable:
 * a miss recomputes exactly the same answer.  They are open addressed with linear
 * probing, grow by doubling on insert and never remove anything.
 */

typedef struct FollowKey {
    uint64_t handMask;
    uint64_t pattern;
    int handSize;
} FollowKey;

typedef struct FollowEntry {
    FollowKey key;
    bool value;
    bool used;
} FollowEntry;

typedef struct FollowCache {
    FollowEntry *items;
    int capacity; /* power of two; 0 until the first insert */
    int count;
} FollowCache;

static FollowCache g_followCache = { NULL, 0, 0 };
static SRWLOCK g_followCacheLock = SRWLOCK_INIT;

static unsigned FollowKey_Hash(const FollowKey *key)
{
    uint64_t mixed = key->handMask;

    mixed ^= key->pattern + 0x9e3779b97f4a7c15ull + (mixed << 6) + (mixed >> 2);
    mixed ^= (uint64_t)(unsigned)key->handSize + 0x9e3779b97f4a7c15ull +
             (mixed << 6) + (mixed >> 2);
    return (unsigned)(mixed ^ (mixed >> 32));
}

static bool FollowKey_Equal(const FollowKey *lhs, const FollowKey *rhs)
{
    return lhs->handMask == rhs->handMask && lhs->pattern == rhs->pattern &&
           lhs->handSize == rhs->handSize;
}

static bool FollowCache_Find(const FollowCache *cache, const FollowKey *key, bool *value)
{
    int index;
    const int mask = cache->capacity - 1;

    if (cache->capacity == 0) {
        return false;
    }
    index = (int)(FollowKey_Hash(key) & (unsigned)mask);
    for (int probe = 0; probe < cache->capacity; ++probe) {
        const FollowEntry *entry = &cache->items[index];

        /* Nothing is ever removed, so an unused slot ends the probe run. */
        if (!entry->used) {
            return false;
        }
        if (FollowKey_Equal(&entry->key, key)) {
            *value = entry->value;
            return true;
        }
        index = (index + 1) & mask;
    }
    return false;
}

/* Rehashes into a table twice the size.  False on allocation failure, in which case the
 * old table is left untouched. */
static bool FollowCache_Grow(FollowCache *cache)
{
    const int oldCapacity = cache->capacity;
    FollowEntry *oldItems = cache->items;
    const int next = oldCapacity > 0 ? oldCapacity * 2 : 256;
    const int mask = next - 1;
    FollowEntry *items = (FollowEntry *)calloc((size_t)next, sizeof(FollowEntry));

    if (items == NULL) {
        return false;
    }
    for (int i = 0; i < oldCapacity; ++i) {
        if (oldItems[i].used) {
            int index = (int)(FollowKey_Hash(&oldItems[i].key) & (unsigned)mask);

            while (items[index].used) {
                index = (index + 1) & mask;
            }
            items[index] = oldItems[i];
        }
    }
    free(oldItems);
    cache->items = items;
    cache->capacity = next;
    return true;
}

static void FollowCache_Insert(FollowCache *cache, const FollowKey *key, bool value)
{
    int index;

    if (cache->capacity == 0 || cache->count * 4 >= cache->capacity * 3) {
        if (!FollowCache_Grow(cache)) {
            return; /* out of memory: the entry is simply not cached */
        }
    }
    index = (int)(FollowKey_Hash(key) & (unsigned)(cache->capacity - 1));
    for (int probe = 0; probe < cache->capacity; ++probe) {
        FollowEntry *entry = &cache->items[index];

        if (!entry->used) {
            entry->key = *key;
            entry->value = value;
            entry->used = true;
            cache->count++;
            return;
        }
        if (FollowKey_Equal(&entry->key, key)) {
            /* Two workers can miss on the same key at once; the function is pure, so
             * the value they computed is the same. */
            entry->value = value;
            return;
        }
        index = (index + 1) & (cache->capacity - 1);
    }
}

/* The only two entry points, so the lock cannot be leaked by a caller's early return.
 * Lookups only read the table, so they take the lock shared: the rollout workers hit
 * these tables constantly and almost always find the key, and an exclusive lookup made
 * all of them queue behind each other.  Inserts (which may rehash) stay exclusive. */
static bool FollowCache_Lookup(const FollowKey *key, bool *value)
{
    bool found;

    AcquireSRWLockShared(&g_followCacheLock);
    found = FollowCache_Find(&g_followCache, key, value);
    ReleaseSRWLockShared(&g_followCacheLock);
    return found;
}

static void FollowCache_Store(const FollowKey *key, bool value)
{
    AcquireSRWLockExclusive(&g_followCacheLock);
    FollowCache_Insert(&g_followCache, key, value);
    ReleaseSRWLockExclusive(&g_followCacheLock);
}

typedef struct LeadCountEntry {
    uint64_t key;
    int value;
    bool used;
} LeadCountEntry;

typedef struct LeadCountCache {
    LeadCountEntry *items;
    int capacity;
    int count;
} LeadCountCache;

static LeadCountCache g_leadCountCache = { NULL, 0, 0 };
static SRWLOCK g_leadCountCacheLock = SRWLOCK_INIT;

static unsigned LeadCountKey_Hash(uint64_t key)
{
    const uint64_t mixed = key * 0x9e3779b97f4a7c15ull;

    return (unsigned)(mixed ^ (mixed >> 32));
}

static bool LeadCountCache_Find(const LeadCountCache *cache, uint64_t key, int *value)
{
    int index;
    const int mask = cache->capacity - 1;

    if (cache->capacity == 0) {
        return false;
    }
    index = (int)(LeadCountKey_Hash(key) & (unsigned)mask);
    for (int probe = 0; probe < cache->capacity; ++probe) {
        const LeadCountEntry *entry = &cache->items[index];

        if (!entry->used) {
            return false;
        }
        if (entry->key == key) {
            *value = entry->value;
            return true;
        }
        index = (index + 1) & mask;
    }
    return false;
}

static bool LeadCountCache_Grow(LeadCountCache *cache)
{
    const int oldCapacity = cache->capacity;
    LeadCountEntry *oldItems = cache->items;
    const int next = oldCapacity > 0 ? oldCapacity * 2 : 256;
    const int mask = next - 1;
    LeadCountEntry *items = (LeadCountEntry *)calloc((size_t)next, sizeof(LeadCountEntry));

    if (items == NULL) {
        return false;
    }
    for (int i = 0; i < oldCapacity; ++i) {
        if (oldItems[i].used) {
            int index = (int)(LeadCountKey_Hash(oldItems[i].key) & (unsigned)mask);

            while (items[index].used) {
                index = (index + 1) & mask;
            }
            items[index] = oldItems[i];
        }
    }
    free(oldItems);
    cache->items = items;
    cache->capacity = next;
    return true;
}

static void LeadCountCache_Insert(LeadCountCache *cache, uint64_t key, int value)
{
    int index;

    if (cache->capacity == 0 || cache->count * 4 >= cache->capacity * 3) {
        if (!LeadCountCache_Grow(cache)) {
            return;
        }
    }
    index = (int)(LeadCountKey_Hash(key) & (unsigned)(cache->capacity - 1));
    for (int probe = 0; probe < cache->capacity; ++probe) {
        LeadCountEntry *entry = &cache->items[index];

        if (!entry->used) {
            entry->key = key;
            entry->value = value;
            entry->used = true;
            cache->count++;
            return;
        }
        if (entry->key == key) {
            entry->value = value;
            return;
        }
        index = (index + 1) & (cache->capacity - 1);
    }
}

static bool LeadCountCache_Lookup(uint64_t key, int *value)
{
    bool found;

    AcquireSRWLockShared(&g_leadCountCacheLock);
    found = LeadCountCache_Find(&g_leadCountCache, key, value);
    ReleaseSRWLockShared(&g_leadCountCacheLock);
    return found;
}

static void LeadCountCache_Store(uint64_t key, int value)
{
    AcquireSRWLockExclusive(&g_leadCountCacheLock);
    LeadCountCache_Insert(&g_leadCountCache, key, value);
    ReleaseSRWLockExclusive(&g_leadCountCacheLock);
}

/* ---- worker pools ------------------------------------------------------ */

/*
 * Both pools are "N helpers plus the calling thread", pull work from a shared counter
 * and are joined before returning.  The helpers come from the process-wide system thread
 * pool: this runs once per candidate, and creating and joining 8 fresh threads every time
 * cost about as much as the rollouts themselves.  The pool is safe for concurrent
 * submitters, and because the calling thread always works too, nested or concurrent
 * callers cannot deadlock waiting for a free pool thread.
 *
 * A helper that only starts after the calling thread has drained the counter finds no
 * work and returns; WaitForThreadpoolWorkCallbacks still waits for it, so the task on
 * the caller's stack outlives every callback.  If the work object cannot be created the
 * calling thread simply does all the work, as it did when _beginthreadex failed.
 */
typedef void (*WorkerFn)(void *parameter);

typedef struct PoolJob {
    WorkerFn run;
    void *parameter;
} PoolJob;

static VOID CALLBACK PoolJobCallback(PTP_CALLBACK_INSTANCE instance, PVOID context,
                                     PTP_WORK work)
{
    const PoolJob *job = (const PoolJob *)context;

    (void)instance;
    (void)work;
    job->run(job->parameter);
}

static void RunWorkers(int helpers, WorkerFn run, void *parameter)
{
    PoolJob job;
    PTP_WORK work;

    job.run = run;
    job.parameter = parameter;
    work = CreateThreadpoolWork(PoolJobCallback, &job, NULL);
    if (work != NULL) {
        for (int i = 0; i < helpers; ++i) {
            SubmitThreadpoolWork(work);
        }
    }
    run(parameter); /* the calling thread works too, like worker() did */
    if (work != NULL) {
        WaitForThreadpoolWorkCallbacks(work, FALSE);
        CloseThreadpoolWork(work);
    }
}

/* ---- deterministic pseudo random sampling ------------------------------ */

static uint32_t MixSeed(uint32_t seed, uint32_t value)
{
    seed ^= value + 0x9e3779b9u + (seed << 6) + (seed >> 2);
    return seed;
}

static uint32_t CandidateSeed(const AiCandidate *candidate, const AiContext *context)
{
    uint32_t seed = 2166136261u;

    seed = MixSeed(seed, (uint32_t)context->currentPlayerIndex);
    seed = MixSeed(seed, (uint32_t)context->lastMovePlayerIndex);
    seed = MixSeed(seed, (uint32_t)candidate->pattern.cardCount);
    seed = MixSeed(seed, (uint32_t)candidate->pattern.groupCount);
    seed = MixSeed(seed, (uint32_t)RankValue(candidate->pattern.mainRank));
    for (int i = 0; i < candidate->cards.count; ++i) {
        const Card card = candidate->cards.items[i];

        seed = MixSeed(seed, (uint32_t)(RankValue(card.rank) * 5 + (int)card.suit));
    }
    for (int i = 0; i < context->playedCards.count; ++i) {
        const Card card = context->playedCards.items[i];

        seed = MixSeed(seed, (uint32_t)(RankValue(card.rank) * 5 + (int)card.suit));
    }
    return seed;
}

static uint32_t NextRandom(uint32_t *state)
{
    *state = *state * 1664525u + 1013904223u;
    return *state;
}

static void ShuffleSample(Cards *cards, uint32_t seed)
{
    if (cards->count <= 1) {
        return;
    }
    /* The C++ version walked std::size_t indices; every count here is at most 48, so an
     * int loop with the same 32 bit modulo produces the identical permutation. */
    for (int i = cards->count; i > 1; --i) {
        const int j = (int)(NextRandom(&seed) % (uint32_t)i);
        const Card held = cards->items[i - 1];

        cards->items[i - 1] = cards->items[j];
        cards->items[j] = held;
    }
}

/* ---- pass observation inference --------------------------------------- */

static bool SameObservationClass(const HandPattern *lhs, const HandPattern *rhs)
{
    if (lhs->type != rhs->type) {
        return false;
    }
    switch (lhs->type) {
    case PATTERN_STRAIGHT:
    case PATTERN_CONSECUTIVE_PAIRS:
    case PATTERN_PLANE:
        return lhs->cardCount == rhs->cardCount && lhs->groupCount == rhs->groupCount;
    case PATTERN_SINGLE:
    case PATTERN_PAIR:
    case PATTERN_TRIPLE_WITH_ONE:
    case PATTERN_TRIPLE_WITH_PAIR:
    case PATTERN_BOMB:
        return lhs->cardCount == rhs->cardCount;
    case PATTERN_INVALID:
    default:
        return false;
    }
}

static bool ObservationProvesCannotBeat(const AiCandidate *candidate,
                                        const PassObservation *observation)
{
    if (observation->remainingCards <= 0) {
        return false;
    }
    if (candidate->pattern.type == PATTERN_BOMB &&
        observation->pattern.type != PATTERN_BOMB) {
        /* Passing on any non-bomb follow proves the player had no bomb then. */
        return true;
    }
    if (!SameObservationClass(&candidate->pattern, &observation->pattern)) {
        return false;
    }
    return RankValue(candidate->pattern.mainRank) >=
           RankValue(observation->pattern.mainRank);
}

int ProvenControlBonus(const AiCandidate *candidate, const AiContext *context)
{
    int provenOpponents = 0;

    if (!context->leading) {
        return 0;
    }

    for (int i = 0; i < PDK_AI_SEATS; ++i) {
        const PassHistory *history;
        const OptionalPassObservation *observation;
        bool proven = false;

        if (i == context->currentPlayerIndex || context->remainingCards[i] <= 0) {
            continue;
        }
        history = &context->passHistory[i];
        for (int h = 0; h < history->count; ++h) {
            if (ObservationProvesCannotBeat(candidate, &history->items[h])) {
                proven = true;
                break;
            }
        }
        observation = &context->passObservations[i];
        if (!proven && observation->has &&
            ObservationProvesCannotBeat(candidate, &observation->value)) {
            proven = true;
        }
        if (proven) {
            provenOpponents++;
        }
    }

    if (provenOpponents == 0) {
        return 0;
    }
    return provenOpponents == 1 ? 520 + candidate->pattern.cardCount * 35
                                : 1450 + candidate->pattern.cardCount * 70;
}

/* ---- finish planning --------------------------------------------------- */

static bool IsWholeHandLead(const Cards *cards)
{
    return cards->count > 0 && ValidateLead(cards, cards->count).ok;
}

static bool CanFinishWithinTwoLeads(const Cards *cards)
{
    const int n = cards->count;

    if (n <= 0) {
        return true;
    }
    if (IsWholeHandLead(cards)) {
        return true;
    }
    if (n > 16) {
        return false;
    }

    {
        const uint64_t limit = 1ull << n;

        for (uint64_t mask = 1; mask < limit - 1; ++mask) {
            Cards first;
            Cards second;

            Cards_Clear(&first);
            Cards_Clear(&second);
            for (int i = 0; i < n; ++i) {
                if ((mask & (1ull << i)) != 0) {
                    Cards_Push(&first, cards->items[i]);
                } else {
                    Cards_Push(&second, cards->items[i]);
                }
            }
            if (ValidateLead(&first, n).ok && ValidateLead(&second, second.count).ok) {
                return true;
            }
        }
    }
    return false;
}

int FinishPlanBonus(const Cards *remainder)
{
    if (remainder->count == 0) {
        return 0;
    }
    if (IsWholeHandLead(remainder)) {
        return 3600 + remainder->count * 80;
    }
    if (CanFinishWithinTwoLeads(remainder)) {
        return 1700 + remainder->count * 35;
    }
    return 0;
}

/* ---- cache keys -------------------------------------------------------- */

static uint64_t CardSetMask(const Cards *cards)
{
    uint64_t mask = 0;

    for (int i = 0; i < cards->count; ++i) {
        const Card card = cards->items[i];
        const int rankOffset = RankValue(card.rank) - RankValue(RANK_THREE);
        const int bit = rankOffset * 4 + (int)card.suit;

        mask |= 1ull << bit;
    }
    return mask;
}

static uint64_t PatternKey(const HandPattern *pattern)
{
    uint64_t key = (uint64_t)pattern->type;

    key = (key << 8) | (uint64_t)RankValue(pattern->mainRank);
    key = (key << 8) | (uint64_t)pattern->cardCount;
    key = (key << 8) | (uint64_t)pattern->groupCount;
    return key;
}

static bool CachedHasAnyFollowMove(const Cards *hand, const HandPattern *previous,
                                   int handSizeBeforePlay)
{
    FollowKey key;
    bool value = false;

    /* Away from planes HasAnyFollowMove reads the rank counts and is cheaper than a
     * locked table lookup; only the plane case still walks subsets and is worth
     * remembering. */
    if (previous->type != PATTERN_PLANE) {
        return HasAnyFollowMove(hand, previous, handSizeBeforePlay);
    }

    key.handMask = CardSetMask(hand);
    key.pattern = PatternKey(previous);
    key.handSize = handSizeBeforePlay;

    /* The early "already cached" return sits *after* the lookup, which has already
     * released the lock -- the std::lock_guard used to do that on this path. */
    if (FollowCache_Lookup(&key, &value)) {
        return value;
    }

    value = HasAnyFollowMove(hand, previous, handSizeBeforePlay);

    FollowCache_Store(&key, value);
    return value;
}

/* ---- lead planning ----------------------------------------------------- */

/* Base-5 packing of rank counts 3..2 (5^13 < 2^31): suits never affect lead count. */
static uint64_t PackRankCountsKey(const uint8_t counts[RANK_TWO + 1])
{
    uint64_t key = 0;

    for (int rank = RANK_THREE; rank <= RANK_TWO; ++rank) {
        key = key * 5ull + (uint64_t)counts[rank];
    }
    return key;
}

typedef struct LeadPlanSearch {
    int singleTripleCount;
    int planeKickerCap;
    uint16_t forbidMask;       /* ranks where a single triple left a 4th card behind */
    uint16_t normalSingleMask; /* subset of forbidMask that are non-short single triples */
    int minK;
    int maxK;
    int best;
} LeadPlanSearch;

static bool KickersValidForLeadPlan(const LeadPlanSearch *ctx, int usedK,
                                    uint16_t usedForbidMask)
{
    if (usedForbidMask == 0) {
        return true;
    }
    if (ctx->singleTripleCount == 1 && ctx->planeKickerCap == 0) {
        return false;
    }
    if ((ctx->normalSingleMask & usedForbidMask) != 0 && usedK < 3) {
        return false;
    }
    return true;
}

static void SearchKickerFreeLeads(LeadPlanSearch *ctx, uint8_t rem[RANK_TWO + 1],
                                  int remTotal, int startRank, int minAction,
                                  int leads, int usedK, uint16_t usedForbidMask)
{
    int r = startRank;
    int freeCap;

    if (leads >= ctx->best) {
        return;
    }
    if (usedK + remTotal < ctx->minK) {
        return;
    }
    freeCap = ctx->maxK - usedK;
    if (remTotal > freeCap && leads + 1 >= ctx->best) {
        return;
    }

    while (r <= RANK_TWO && rem[r] == 0) {
        ++r;
        minAction = 0;
    }
    if (r > RANK_TWO) {
        if (usedK >= ctx->minK && KickersValidForLeadPlan(ctx, usedK, usedForbidMask)) {
            ctx->best = leads;
        }
        return;
    }

    /* Fast path: absorb all remaining cards as kickers (0 extra leads). */
    if (remTotal <= freeCap && usedK + remTotal >= ctx->minK) {
        uint16_t allForbid = usedForbidMask;

        for (int rr = r; rr <= RANK_TWO; ++rr) {
            if (rem[rr] > 0 && (ctx->forbidMask & (uint16_t)(1u << rr)) != 0) {
                allForbid |= (uint16_t)(1u << rr);
            }
        }
        if (KickersValidForLeadPlan(ctx, usedK + remTotal, allForbid)) {
            ctx->best = leads;
            return;
        }
    }

    /* Action 0: Straight starting at r (longest first). */
    if (minAction <= 0 && r <= RANK_ACE - 4) {
        int maxEnd = r;

        while (maxEnd + 1 <= RANK_ACE && rem[maxEnd + 1] >= 1) {
            ++maxEnd;
        }
        for (int end = maxEnd; end >= r + 4; --end) {
            const int len = end - r + 1;

            for (int k = r; k <= end; ++k) {
                rem[k]--;
            }
            SearchKickerFreeLeads(ctx, rem, remTotal - len, r, 0, leads + 1, usedK,
                                  usedForbidMask);
            for (int k = r; k <= end; ++k) {
                rem[k]++;
            }
            if (leads + 1 >= ctx->best) {
                break;
            }
        }
    }

    /* Action 1: Consecutive pairs starting at r (longest first). */
    if (minAction <= 1 && r <= RANK_ACE - 1 && rem[r] >= 2 && rem[r + 1] >= 2) {
        int maxEnd = r + 1;

        while (maxEnd + 1 <= RANK_ACE && rem[maxEnd + 1] >= 2) {
            ++maxEnd;
        }
        for (int end = maxEnd; end >= r + 1; --end) {
            const int len = (end - r + 1) * 2;

            for (int k = r; k <= end; ++k) {
                rem[k] = (uint8_t)(rem[k] - 2);
            }
            SearchKickerFreeLeads(ctx, rem, remTotal - len, r, 1, leads + 1, usedK,
                                  usedForbidMask);
            for (int k = r; k <= end; ++k) {
                rem[k] = (uint8_t)(rem[k] + 2);
            }
            if (leads + 1 >= ctx->best) {
                break;
            }
        }
    }

    /* Action 2: Pair at r. */
    if (minAction <= 2 && rem[r] >= 2 && leads + 1 < ctx->best) {
        rem[r] = (uint8_t)(rem[r] - 2);
        SearchKickerFreeLeads(ctx, rem, remTotal - 2, r, 2, leads + 1, usedK,
                              usedForbidMask);
        rem[r] = (uint8_t)(rem[r] + 2);
    }

    /* Action 3: Single at r. */
    if (minAction <= 3 && leads + 1 < ctx->best) {
        rem[r]--;
        SearchKickerFreeLeads(ctx, rem, remTotal - 1, r, 3, leads + 1, usedK,
                              usedForbidMask);
        rem[r]++;
    }

    /* Action 4: Absorb all remaining cards of rank r as kickers and advance past r. */
    if (rem[r] <= freeCap) {
        const uint8_t count = rem[r];
        const bool isForbidden = (ctx->forbidMask & (uint16_t)(1u << r)) != 0;

        if (!isForbidden || !(ctx->singleTripleCount == 1 && ctx->planeKickerCap == 0)) {
            const uint16_t nextForbid = isForbidden
                ? (uint16_t)(usedForbidMask | (uint16_t)(1u << r))
                : usedForbidMask;

            rem[r] = 0;
            SearchKickerFreeLeads(ctx, rem, remTotal - count, r + 1, 0, leads,
                                  usedK + count, nextForbid);
            rem[r] = count;
        }
    }
}

static void SearchTripleStructures(LeadPlanSearch *ctx, uint8_t counts[RANK_TWO + 1],
                                   int remTotal, int startRank, int leads,
                                   bool usedShortFinal)
{
    int r = startRank;

    if (leads >= ctx->best) {
        return;
    }
    while (r <= RANK_ACE && counts[r] < 3) {
        ++r;
    }
    if (r > RANK_ACE) {
        SearchKickerFreeLeads(ctx, counts, remTotal, RANK_THREE, 0, leads, 0, 0);
        return;
    }

    /* Option 1: Bomb at r (if 4 cards and r <= K). */
    if (counts[r] == 4 && r <= RANK_KING) {
        counts[r] = 0;
        SearchTripleStructures(ctx, counts, remTotal - 4, r + 1, leads + 1, usedShortFinal);
        counts[r] = 4;
    }

    /* Option 2: Plane starting at r (g >= 2 consecutive triples, longest first). */
    if (r + 1 <= RANK_ACE && counts[r + 1] >= 3) {
        int maxEnd = r + 1;

        while (maxEnd + 1 <= RANK_ACE && counts[maxEnd + 1] >= 3) {
            ++maxEnd;
        }
        for (int end = maxEnd; end >= r + 1; --end) {
            const int g = end - r + 1;

            for (int k = r; k <= end; ++k) {
                counts[k] = (uint8_t)(counts[k] - 3);
            }
            ctx->planeKickerCap += g * 2;
            ctx->maxK += g * 2;

            /* Normal plane: g..2g kickers. */
            ctx->minK += g;
            SearchTripleStructures(ctx, counts, remTotal - g * 3, end + 1, leads + 1,
                                   usedShortFinal);
            ctx->minK -= g;

            /* Short-final plane (at most one per partition): 0..2g kickers. */
            if (!usedShortFinal) {
                SearchTripleStructures(ctx, counts, remTotal - g * 3, end + 1, leads + 1,
                                       true);
            }

            ctx->maxK -= g * 2;
            ctx->planeKickerCap -= g * 2;
            for (int k = r; k <= end; ++k) {
                counts[k] = (uint8_t)(counts[k] + 3);
            }
        }
    }

    /* Option 3: Single triple at r. */
    {
        const bool hadFour = counts[r] == 4;
        const uint16_t prevForbid = ctx->forbidMask;
        const uint16_t prevNormal = ctx->normalSingleMask;

        counts[r] = (uint8_t)(counts[r] - 3);
        ctx->singleTripleCount++;
        ctx->maxK += 2;
        if (hadFour) {
            ctx->forbidMask |= (uint16_t)(1u << r);
        }

        /* Normal triple with two kickers. */
        ctx->minK += 2;
        if (hadFour) {
            ctx->normalSingleMask |= (uint16_t)(1u << r);
        }
        SearchTripleStructures(ctx, counts, remTotal - 3, r + 1, leads + 1, usedShortFinal);
        ctx->normalSingleMask = prevNormal;
        ctx->minK -= 2;

        /* Short-final triple (0..2 kickers, at most one per partition). */
        if (!usedShortFinal) {
            SearchTripleStructures(ctx, counts, remTotal - 3, r + 1, leads + 1, true);
        }

        ctx->forbidMask = prevForbid;
        ctx->maxK -= 2;
        ctx->singleTripleCount--;
        counts[r] = (uint8_t)(counts[r] + 3);
    }

    /* Option 4: Do not use r as a bomb/triple/plane body. */
    SearchTripleStructures(ctx, counts, remTotal, r + 1, leads, usedShortFinal);
}

/*
 * Exact minimum number of leads that empty `cards`, by rank-count branch-and-bound.
 * Fast enough to cover full 16-card hands in microseconds with zero heap allocation.
 */
static bool ComputeMinimumLeadCount(const Cards *cards, int *out)
{
    uint8_t counts[RANK_TWO + 1];
    HandPattern whole;
    LeadPlanSearch ctx;
    int upperBound = 0;

    memset(counts, 0, sizeof(counts));
    for (int i = 0; i < cards->count; ++i) {
        counts[cards->items[i].rank]++;
    }
    if (cards->count == 0) {
        *out = 0;
        return true;
    }
    if (IdentifyPatternCounts(counts, cards->count, true, &whole)) {
        *out = 1;
        return true;
    }

    for (int rank = RANK_THREE; rank <= RANK_TWO; ++rank) {
        if (counts[rank] > 0) {
            upperBound += (counts[rank] == 3) ? 2 : 1;
        }
    }

    memset(&ctx, 0, sizeof(ctx));
    ctx.best = upperBound;
    SearchTripleStructures(&ctx, counts, cards->count, RANK_THREE, 0, false);
    *out = ctx.best;
    return true;
}

static int MinimumLeadCount(const Cards *cards)
{
    const int n = cards->count;
    uint8_t counts[RANK_TWO + 1];
    uint64_t cacheKey;
    int result;

    if (n == 0) {
        return 0;
    }
    if (n > 16) {
        return 8;
    }

    memset(counts, 0, sizeof(counts));
    for (int i = 0; i < n; ++i) {
        counts[cards->items[i].rank]++;
    }
    cacheKey = PackRankCountsKey(counts);
    if (LeadCountCache_Lookup(cacheKey, &result)) {
        return result;
    }

    if (!ComputeMinimumLeadCount(cards, &result)) {
        return 8;
    }
    LeadCountCache_Store(cacheKey, result);
    return result;
}

int StrongAi_MinimumLeadCount(const Cards *cards)
{
    return MinimumLeadCount(cards);
}

static int LeadCountPlanBonus(const Cards *remainder)
{
    const int count = MinimumLeadCount(remainder);
    int score;

    if (count == 0) {
        return 0;
    }
    score = -count * 650;
    if (count == 1) {
        score += 4000;
    } else if (count == 2) {
        score += 2200;
    } else if (count == 3) {
        score += 600;
    }
    return score;
}

/* ---- unknown card pressure -------------------------------------------- */

static int UnknownPatternBeaterPressureForPattern(const AiCandidate *candidate,
                                                  const HandPattern *pattern,
                                                  const AiContext *context);

static int RemainderFinishSafetyBonus(const AiCandidate *candidate, const AiContext *context)
{
    MoveValidation result;
    int pressure;

    if (candidate->remainder.count == 0) {
        return 0;
    }
    result = ValidateLead(&candidate->remainder, candidate->remainder.count);
    if (!result.ok) {
        return 0;
    }
    pressure = UnknownPatternBeaterPressureForPattern(candidate, &result.pattern, context);
    if (pressure == 0) {
        return 2600 + result.pattern.cardCount * 110;
    }
    if (pressure <= 2) {
        return 900 + result.pattern.cardCount * 60;
    }
    return 0;
}

int LooseSingleCount(const Cards *cards)
{
    AiRankCounts counts;
    int singles = 0;

    AiRankCounts_Build(cards, &counts);
    for (Rank rank = RANK_THREE; rank <= RANK_TWO; ++rank) {
        if (counts.count[rank] == 1) {
            singles++;
        }
    }
    return singles;
}

int EstimatedControlCount(const Cards *cards)
{
    AiRankCounts counts;
    int controls = 0;

    AiRankCounts_Build(cards, &counts);
    for (Rank rank = RANK_THREE; rank <= RANK_TWO; ++rank) {
        const int count = counts.count[rank];

        if (count == 0) {
            continue;
        }
        if (rank == RANK_TWO || rank == RANK_ACE) {
            controls += count;
        } else if (rank == RANK_KING) {
            controls += 1;
        }
        if (count >= 4 && rank >= RANK_THREE && rank <= RANK_KING) {
            controls += 2;
        }
    }
    return controls;
}

static int UnknownBombRankCount(const AiCandidate *candidate, const AiContext *context)
{
    int bombs = 0;

    for (int value = RankValue(RANK_THREE); value <= RankValue(RANK_KING); ++value) {
        if (Ai_UnknownRankCount(candidate, context, (Rank)value) >= 4) {
            bombs++;
        }
    }
    return bombs;
}

static int UnknownPatternBeaterPressureForPattern(const AiCandidate *candidate,
                                                  const HandPattern *pattern,
                                                  const AiContext *context)
{
    int pressure = 0;

    switch (pattern->type) {
    case PATTERN_SINGLE:
        for (int value = RankValue(pattern->mainRank) + 1; value <= RankValue(RANK_TWO); ++value) {
            pressure += Ai_UnknownRankCount(candidate, context, (Rank)value);
        }
        break;
    case PATTERN_PAIR:
        for (int value = RankValue(pattern->mainRank) + 1; value <= RankValue(RANK_ACE); ++value) {
            if (Ai_UnknownRankCount(candidate, context, (Rank)value) >= 2) {
                pressure += 2;
            }
        }
        break;
    case PATTERN_STRAIGHT:
    case PATTERN_CONSECUTIVE_PAIRS:
    case PATTERN_PLANE:
    case PATTERN_TRIPLE_WITH_ONE:
    case PATTERN_TRIPLE_WITH_PAIR:
        for (int value = RankValue(pattern->mainRank) + 1; value <= RankValue(RANK_ACE); ++value) {
            if (Ai_UnknownRankCount(candidate, context, (Rank)value) >= 3) {
                pressure += 1;
            }
        }
        break;
    case PATTERN_BOMB:
        for (int value = RankValue(pattern->mainRank) + 1; value <= RankValue(RANK_KING); ++value) {
            if (Ai_UnknownRankCount(candidate, context, (Rank)value) >= 4) {
                pressure += 4;
            }
        }
        break;
    case PATTERN_INVALID:
    default:
        break;
    }
    if (pattern->type != PATTERN_BOMB) {
        pressure += UnknownBombRankCount(candidate, context) * 3;
    }
    return pressure;
}

static int UnknownPatternBeaterPressure(const AiCandidate *candidate, const AiContext *context)
{
    return UnknownPatternBeaterPressureForPattern(candidate, &candidate->pattern, context);
}

/* ---- unknown hand sampling -------------------------------------------- */

static bool ContainsExactCard(const Cards *cards, Card target)
{
    for (int i = 0; i < cards->count; ++i) {
        if (cards->items[i].rank == target.rank && cards->items[i].suit == target.suit) {
            return true;
        }
    }
    return false;
}

static Cards UnknownOpponentCards(const Cards *hand, const AiContext *context)
{
    Cards unknown;
    const Cards deck = CreatePaoDeKuaiDeck();

    Cards_Clear(&unknown);
    for (int i = 0; i < deck.count; ++i) {
        if (!ContainsExactCard(hand, deck.items[i]) &&
            !ContainsExactCard(&context->playedCards, deck.items[i])) {
            Cards_Push(&unknown, deck.items[i]);
        }
    }
    return unknown;
}

static bool IsConsistentWithPassHistory(const Cards *hand, int playerIndex,
                                        const AiContext *context)
{
    const PassHistory *history;
    const OptionalPassObservation *latest;

    if (playerIndex < 0 || playerIndex >= PDK_AI_SEATS) {
        return true;
    }
    history = &context->passHistory[playerIndex];
    for (int h = 0; h < history->count; ++h) {
        if (CachedHasAnyFollowMove(hand, &history->items[h].pattern,
                                   history->items[h].remainingCards)) {
            return false;
        }
    }
    latest = &context->passObservations[playerIndex];
    if (latest->has &&
        CachedHasAnyFollowMove(hand, &latest->value.pattern, latest->value.remainingCards)) {
        return false;
    }
    return true;
}

static int LowestSinglePassRank(int playerIndex, const AiContext *context)
{
    int lowest = 99;
    const PassHistory *history;
    const OptionalPassObservation *latest;

    if (playerIndex < 0 || playerIndex >= PDK_AI_SEATS) {
        return lowest;
    }
    history = &context->passHistory[playerIndex];
    for (int h = 0; h < history->count; ++h) {
        if (history->items[h].pattern.type == PATTERN_SINGLE) {
            const int rv = RankValue(history->items[h].pattern.mainRank);

            if (rv < lowest) {
                lowest = rv;
            }
        }
    }
    latest = &context->passObservations[playerIndex];
    if (latest->has && latest->value.pattern.type == PATTERN_SINGLE) {
        const int rv = RankValue(latest->value.pattern.mainRank);

        if (rv < lowest) {
            lowest = rv;
        }
    }
    return lowest;
}

typedef struct ConstrainedUnknownSplit {
    Cards forcedNext;
    Cards forcedOther;
    Cards freeCards;
    int needNext;
    int needOther;
    bool valid;
} ConstrainedUnknownSplit;

/*
 * Pre-assigns unknown cards whose owner is forced by single-pass history (a seat that
 * passed on a single R cannot hold any card > R, so those cards must belong to the other
 * opponent).  Preserves uniform conditional sampling over valid deals without rejection
 * collapse.
 */
static void BuildConstrainedSplit(const Cards *unknown, int nextIndex, int otherIndex,
                                  int nextCards, int otherCards,
                                  const AiContext *context,
                                  ConstrainedUnknownSplit *split)
{
    const int passNext = LowestSinglePassRank(nextIndex, context);
    const int passOther = LowestSinglePassRank(otherIndex, context);

    Cards_Clear(&split->forcedNext);
    Cards_Clear(&split->forcedOther);
    Cards_Clear(&split->freeCards);
    split->valid = false;

    for (int i = 0; i < unknown->count; ++i) {
        const Card card = unknown->items[i];
        const int rv = RankValue(card.rank);
        const bool banNext = rv > passNext;
        const bool banOther = rv > passOther;

        if (banNext && banOther) {
            return;
        }
        if (banNext) {
            Cards_Push(&split->forcedOther, card);
        } else if (banOther) {
            Cards_Push(&split->forcedNext, card);
        } else {
            Cards_Push(&split->freeCards, card);
        }
    }

    if (split->forcedNext.count > nextCards || split->forcedOther.count > otherCards) {
        return;
    }
    split->needNext = nextCards - split->forcedNext.count;
    split->needOther = otherCards - split->forcedOther.count;
    if (split->needNext + split->needOther != split->freeCards.count) {
        return;
    }
    split->valid = true;
}

static void DealFromSplit(const ConstrainedUnknownSplit *split, uint32_t seed,
                          Cards *nextHand, Cards *otherHand)
{
    Cards shuffled = split->freeCards;

    ShuffleSample(&shuffled, seed);
    *nextHand = split->forcedNext;
    *otherHand = split->forcedOther;
    for (int i = 0; i < split->needNext; ++i) {
        Cards_Push(nextHand, shuffled.items[i]);
    }
    for (int i = 0; i < split->needOther; ++i) {
        Cards_Push(otherHand, shuffled.items[split->needNext + i]);
    }
}

/*
 * The body shared by SampledControlBonus and CachedUnknownSampledControlBonus.  The C++
 * file kept two copies that differed only in where `unknown` came from; the caller now
 * supplies it.
 */
static int SampleControlBonus(const AiCandidate *candidate, const AiContext *context,
                              const Cards *unknown, int nextIndex, int otherIndex)
{
    const int sampleCount = context->currentPlayerIndex == context->roundLeaderIndex ? 7 : 5;
    const int nextCards = context->remainingCards[nextIndex];
    const int otherCards = context->remainingCards[otherIndex];
    const bool useConstrained = Cfg(context)->constrainedSample;
    ConstrainedUnknownSplit split;
    int score = 0;
    int validCount = 0;
    uint32_t seed;

    if (unknown->count != nextCards + otherCards) {
        return 0;
    }
    if (useConstrained) {
        BuildConstrainedSplit(unknown, nextIndex, otherIndex, nextCards, otherCards,
                              context, &split);
    } else {
        split.valid = false;
    }

    seed = CandidateSeed(candidate, context);
    for (int sample = 0; sample < sampleCount; ++sample) {
        Cards nextHand;
        Cards otherHand;
        bool nextCanBeat;
        bool otherCanBeat;

        if (split.valid) {
            DealFromSplit(&split, MixSeed(seed, (uint32_t)(sample + 1)), &nextHand, &otherHand);
        } else {
            Cards shuffled = *unknown;

            ShuffleSample(&shuffled, MixSeed(seed, (uint32_t)(sample + 1)));
            Cards_Clear(&nextHand);
            Cards_Clear(&otherHand);
            for (int i = 0; i < nextCards; ++i) {
                Cards_Push(&nextHand, shuffled.items[i]);
            }
            for (int i = 0; i < otherCards; ++i) {
                Cards_Push(&otherHand, shuffled.items[nextCards + i]);
            }
        }

        if (!IsConsistentWithPassHistory(&nextHand, nextIndex, context) ||
            !IsConsistentWithPassHistory(&otherHand, otherIndex, context)) {
            continue;
        }
        validCount++;

        nextCanBeat = CachedHasAnyFollowMove(&nextHand, &candidate->pattern, nextCards);
        otherCanBeat = CachedHasAnyFollowMove(&otherHand, &candidate->pattern, otherCards);
        if (!nextCanBeat && !otherCanBeat) {
            score += context->leading ? 620 : 520;
        } else {
            if (nextCanBeat) {
                score -= context->nextPlayerRemainingCards <= 3 ? 520 : 170;
                if (ValidateFollow(&nextHand, &candidate->pattern, nextCards).ok) {
                    score -= 900;
                }
            }
            if (otherCanBeat) {
                score -= otherCards <= 3 ? 460 : 130;
                if (ValidateFollow(&otherHand, &candidate->pattern, otherCards).ok) {
                    score -= 760;
                }
            }
        }
    }
    if (useConstrained) {
        return validCount > 0 ? score / validCount : 0;
    }
    return score / sampleCount;
}

static int SampledControlBonus(const AiCandidate *candidate, const AiContext *context,
                               const Cards *hand)
{
    const int nextIndex = (context->currentPlayerIndex + 2) % 3;
    const int otherIndex = (context->currentPlayerIndex + 1) % 3;
    Cards unknown = UnknownOpponentCards(hand, context);

    return SampleControlBonus(candidate, context, &unknown, nextIndex, otherIndex);
}

static int CachedUnknownSampledControlBonus(const AiCandidate *candidate,
                                            const AiContext *context,
                                            const Cards *unknown)
{
    const int nextIndex = (context->currentPlayerIndex + 2) % 3;
    const int otherIndex = (context->currentPlayerIndex + 1) % 3;

    return SampleControlBonus(candidate, context, unknown, nextIndex, otherIndex);
}

/* ---- candidate ordering ------------------------------------------------ */

typedef bool (*CandidateLessFn)(const AiCandidate *lhs, const AiCandidate *rhs);

/*
 * Both comparators are the C++ lambdas verbatim.  They are applied as a stable insertion
 * sort: std::sort is not stable, and MSVC's and libstdc++'s implementations order equal
 * candidates differently, so a stable sort is the only portable way to keep one
 * deterministic answer (BasicAiStrategy.c makes the same choice).
 */
static bool RolloutCandidateLess(const AiCandidate *lhs, const AiCandidate *rhs)
{
    if (lhs->score != rhs->score) {
        return lhs->score > rhs->score;
    }
    if (lhs->cards.count != rhs->cards.count) {
        return lhs->cards.count > rhs->cards.count;
    }
    return RankValue(lhs->pattern.mainRank) < RankValue(rhs->pattern.mainRank);
}

static bool StrongCandidateLess(const AiCandidate *lhs, const AiCandidate *rhs)
{
    if (lhs->score != rhs->score) {
        return lhs->score > rhs->score;
    }
    if (lhs->cards.count != rhs->cards.count) {
        return lhs->cards.count > rhs->cards.count;
    }
    if (lhs->pattern.type != rhs->pattern.type) {
        return Ai_PatternBaseScore(lhs->pattern.type) > Ai_PatternBaseScore(rhs->pattern.type);
    }
    return RankValue(lhs->pattern.mainRank) < RankValue(rhs->pattern.mainRank);
}

static void SortCandidates(AiCandidate *items, int count, CandidateLessFn less)
{
    for (int i = 1; i < count; ++i) {
        const AiCandidate held = items[i];
        int j = i - 1;

        while (j >= 0 && less(&held, &items[j])) {
            items[j + 1] = items[j];
            --j;
        }
        items[j + 1] = held;
    }
}

/* ---- rollout ----------------------------------------------------------- */

static int NextIndex(int index)
{
    return (index + 2) % 3;
}

typedef struct RolloutState {
    Cards hands[3];
    int currentIndex;
    int lastMoveIndex;
    int trickLeaderIndex;
    int roundLeaderIndex;
    HandPattern lastPattern;
    bool hasLastPattern;
    Cards playedCards;
    OptionalPassObservation passObservations[PDK_AI_SEATS];
    PassHistory passHistory[PDK_AI_SEATS];
    int passCount;
    int bombPoints[3];
    bool played[3];
    const StrongAiConfig *config;
} RolloutState;

static void RemoveRolloutCards(Cards *hand, const Cards *cards)
{
    for (int c = 0; c < cards->count; ++c) {
        for (int i = 0; i < hand->count; ++i) {
            if (hand->items[i].rank == cards->items[c].rank &&
                hand->items[i].suit == cards->items[c].suit) {
                Cards_RemoveAt(hand, i);
                break;
            }
        }
    }
}

static void RecordRolloutPass(RolloutState *state, int playerIndex,
                              const HandPattern *pattern)
{
    PassObservation observation;

    observation.pattern = *pattern;
    observation.remainingCards = state->hands[playerIndex].count;
    PassHistory_Add(&state->passHistory[playerIndex], &observation);
    OptionalPassObservation_Set(&state->passObservations[playerIndex], &observation);
}

/*
 * Fills `context` instead of returning it by value.  The memset is the C++ AiContext
 * default constructor (which zeroed the struct and set `leading`), and every field the
 * constructor's callers relied on is written below.
 */
static void RolloutContext(const RolloutState *state, AiContext *context)
{
    memset(context, 0, sizeof(*context));
    context->leading = !state->hasLastPattern;
    if (state->hasLastPattern) {
        context->previous = state->lastPattern;
    }
    context->currentPlayerIndex = state->currentIndex;
    context->lastMovePlayerIndex = state->lastMoveIndex;
    context->trickLeaderIndex =
        state->hasLastPattern ? state->trickLeaderIndex : state->currentIndex;
    context->roundLeaderIndex = state->roundLeaderIndex;
    context->currentTrickPassCount = state->passCount;
    context->ownRemainingCards = state->hands[state->currentIndex].count;
    for (int i = 0; i < 3; ++i) {
        context->remainingCards[i] = state->hands[i].count;
    }
    context->nextPlayerRemainingCards =
        state->hands[NextIndex(state->currentIndex)].count;
    context->minOpponentRemainingCards = 100;
    for (int i = 0; i < 3; ++i) {
        if (i != state->currentIndex &&
            context->remainingCards[i] < context->minOpponentRemainingCards) {
            context->minOpponentRemainingCards = context->remainingCards[i];
        }
    }
    context->playedCards = state->playedCards;
    PassObservations_Copy(context->passObservations, state->passObservations, PDK_AI_SEATS);
    PassHistories_Copy(context->passHistory, state->passHistory, PDK_AI_SEATS);
    context->strongConfig = state->config;
}

static int StrongAdjustment(const AiCandidate *candidate, const AiContext *context);

static AiMoveChoice ChooseRolloutMove(const Cards *hand, const AiContext *context,
                                      bool strongSelf)
{
    AiCandidateList candidates;
    AiMoveChoice choice;
    int planLimit;

    if (!strongSelf) {
        return BasicAiStrategy_ChooseMove(hand, context);
    }

    AiCandidateList_Init(&candidates);
    Ai_GenerateCandidates(hand, context, &candidates);
    if (candidates.count == 0) {
        AiCandidateList_Free(&candidates);
        return AiMoveChoice_MakePass(context->leading ? "rollout strong no lead"
                                                      : "rollout strong pass");
    }
    for (int i = 0; i < candidates.count; ++i) {
        candidates.items[i].score += StrongAdjustment(&candidates.items[i], context);
    }
    SortCandidates(candidates.items, candidates.count, RolloutCandidateLess);
    if (context->leading && context->currentPlayerIndex == context->roundLeaderIndex) {
        Ai_DeduplicateCandidates(&candidates);
    }
    planLimit = context->leading ? 10 : 8;
    if (planLimit > candidates.count) {
        planLimit = candidates.count;
    }
    for (int i = 0; i < planLimit; ++i) {
        AiCandidate *candidate = &candidates.items[i];

        if (!context->leading || Cfg(context)->fullLeadPlan ||
            candidate->remainder.count <= 12) {
            const int planBonus = LeadCountPlanBonus(&candidate->remainder);
            const int leadPlanWeight =
                context->currentPlayerIndex == context->roundLeaderIndex ? 3 : 5;

            candidate->score += context->leading ? planBonus * leadPlanWeight : planBonus;
        }
        if (!context->leading && context->currentTrickPassCount > 0) {
            candidate->score += SampledControlBonus(candidate, context, hand);
        }
    }
    SortCandidates(candidates.items, planLimit, RolloutCandidateLess);

    choice = AiMoveChoice_MakePlay(&candidates.items[0].cards, &candidates.items[0].pattern,
                                   "rollout strong",
                                   candidates.items[0].disruptionPenalty);
    AiCandidateList_Free(&candidates);
    return choice;
}

/* Which seats play the strong rollout policy (StrongAiConfig.rolloutPolicy). */
static bool RolloutSeatIsStrong(const RolloutState *state, int strongIndex, int seat)
{
    const int human = PlayerIndex(PLAYER_HUMAN);

    if (seat == strongIndex) {
        return true;
    }
    switch (state->config != NULL ? state->config->rolloutPolicy : 0) {
    case 1:
        return state->config->teamPlay && strongIndex != human && seat != human;
    case 2:
        return true;
    default:
        return false;
    }
}

/*
 * `state` used to be taken by value and std::moved in; every caller discards its own copy
 * right afterwards, so mutating it in place is the same run of the rollout.
 */
static int RolloutWinner(RolloutState *state, int strongIndex)
{
    for (int turn = 0; turn < 240; ++turn) {
        Cards *hand = &state->hands[state->currentIndex];
        AiMoveChoice choice;
        AiContext rolloutContext;
        MoveValidation validation;
        int handSizeBefore;

        memset(&choice, 0, sizeof(choice));
        if (RolloutSeatIsStrong(state, strongIndex, state->currentIndex)) {
            RolloutContext(state, &rolloutContext);
            choice = ChooseRolloutMove(hand, &rolloutContext, true);
        } else {
            RolloutContext(state, &rolloutContext);
            choice = BasicAiStrategy_ChooseMove(hand, &rolloutContext);
        }
        if (choice.pass) {
            if (!state->hasLastPattern) {
                return -1;
            }
            RecordRolloutPass(state, state->currentIndex, &state->lastPattern);
            state->passCount++;
            if (state->passCount >= 2) {
                if (state->config->rolloutBombScore &&
                    state->lastPattern.type == PATTERN_BOMB) {
                    for (int s = 0; s < 3; ++s) {
                        state->bombPoints[s] += (s == state->lastMoveIndex) ? 20 : -10;
                    }
                }
                state->currentIndex = state->lastMoveIndex;
                state->hasLastPattern = false;
                state->trickLeaderIndex = state->currentIndex;
                state->passCount = 0;
            } else {
                state->currentIndex = NextIndex(state->currentIndex);
            }
            continue;
        }

        handSizeBefore = hand->count;
        validation = state->hasLastPattern
            ? ValidateFollow(&choice.cards, &state->lastPattern, handSizeBefore)
            : ValidateLead(&choice.cards, handSizeBefore);
        if (!validation.ok) {
            return -1;
        }
        if (!state->hasLastPattern) {
            state->trickLeaderIndex = state->currentIndex;
        }
        RemoveRolloutCards(hand, &choice.cards);
        state->played[state->currentIndex] = true;
        Cards_Append(&state->playedCards, &choice.cards);
        state->lastPattern = validation.pattern;
        state->hasLastPattern = true;
        state->lastMoveIndex = state->currentIndex;
        state->passCount = 0;
        if (hand->count == 0) {
            if (state->config->rolloutBombScore &&
                validation.pattern.type == PATTERN_BOMB) {
                for (int s = 0; s < 3; ++s) {
                    state->bombPoints[s] += (s == state->currentIndex) ? 20 : -10;
                }
            }
            return state->currentIndex;
        }
        state->currentIndex = NextIndex(state->currentIndex);
    }
    return -1;
}

/* ---- rollout enumeration ----------------------------------------------- */

static int CountMaskBits(int mask)
{
    int count = 0;

    while (mask != 0) {
        count += mask & 1;
        mask >>= 1;
    }
    return count;
}

typedef struct RolloutScoreContext {
    const AiCandidate *candidate;
    const AiContext *context;
    const Cards *unknown;
    int self;
    int next;
    int other;
    int nextCards;
    int n;
} RolloutScoreContext;

/*
 * How a finished rollout is scored (StrongAI 2.2).  Tuned on two strong AIs against a
 * basic player over 4000 independent rounds per setting, then confirmed on 4000 rounds
 * from unseen seeds, where the player's total went from -6124 to -10020.
 *
 *   - Outcome: the old table scored `next` winning at -2300 but `other` at -700.  For
 *     AI2 `next` is AI1, so AI2 preferred the human going out to its fellow AI -- the
 *     single biggest leak in the recorded games (it would not feed a one-card AI1).
 *     The two AIs now play as a team against the human: the teammate going out is a
 *     mild plus, the human going out is the full loss.  A human seat (autoplay) treats
 *     both AIs as opponents.
 *   - Points: winning with the opponents on 12 cards and losing on 1 card used to score
 *     the same.  Each outcome now also carries the round points `self` makes, weighted
 *     so a few cards matter but never outweigh the win/loss itself.
 */
/* The points `seat` collects when the rollout ends with `winner` out, scored like the
 * real round: the winner takes every loser's remaining cards, a single last card is free,
 * and a loser who never played (still 16 cards) pays 32. */
static int SeatPoints(const RolloutState *state, int seat, int winner)
{
    int points = state->config->rolloutBombScore ? state->bombPoints[seat] : 0;

    if (winner < 0) {
        return points;
    }
    if (winner == seat) {
        for (int i = 0; i < PDK_AI_SEATS; ++i) {
            const int left = state->hands[i].count;
            const bool isSpring = state->config->rolloutBombScore
                ? !state->played[i]
                : (left >= 16);

            if (i != seat) {
                points += isSpring ? 32 : (left == 1 ? 0 : left);
            }
        }
        return points;
    }
    {
        const int left = state->hands[seat].count;
        const bool isSpring = state->config->rolloutBombScore
            ? !state->played[seat]
            : (left >= 16);

        return points + (isSpring ? -32 : (left == 1 ? 0 : -left));
    }
}

/* The score of one finished rollout from `self`'s point of view. */
static int RolloutOutcomeScore(const RolloutState *state, const AiContext *context,
                               int self, int winner)
{
    const int human = PlayerIndex(PLAYER_HUMAN);
    int score = 0;

    if (winner == self) {
        score = self == context->roundLeaderIndex ? 3800 : 2600;
    } else if (winner >= 0) {
        score = state->config->teamPlay && self != human && winner != human
            ? state->config->teamWinScore
            : -2300;
    }
    return score + state->config->pointWeight * SeatPoints(state, self, winner);
}

/* Whether the exact endgame search replaces the rollout for this candidate. */
static bool SolverEligible(const StrongAiConfig *config, const AiCandidate *candidate,
                           int unknownCount)
{
    return config->endgameSolver &&
           candidate->remainder.count > 0 &&
           candidate->remainder.count + unknownCount <= config->solverMaxCards;
}

/*
 * Scores a dealt rollout start by solving it exactly instead of playing it out.
 * In fair modes (solverMode 1/2/3), no seat identity is used: every seat maximises its
 * own round points (either via 3-player Max^n or conservative Paranoid search), and the
 * score uses the same unit scale as RolloutOutcomeScore when Max^n returns a winner,
 * or point-weighted scale for Paranoid.
 * Returns false when the deal exceeds nodeBudget so the caller falls back to a rollout.
 */
static bool SolverOutcomeScore(const RolloutState *state, const AiContext *context,
                               int self, int *score)
{
    const StrongAiConfig *config = state->config;
    EndgamePosition position;

    memset(&position, 0, sizeof(position));
    for (int seat = 0; seat < 3; ++seat) {
        for (int i = 0; i < state->hands[seat].count; ++i) {
            position.counts[seat][state->hands[seat].items[i].rank]++;
        }
        /* Everybody starts with 16 cards, so a full hand has never played. */
        position.played[seat] = seat == self || state->hands[seat].count < 16;
    }
    position.current = state->currentIndex;
    position.lastMover = state->lastMoveIndex;
    position.hasLast = state->hasLastPattern;
    position.last = state->lastPattern;
    position.passCount = state->passCount;

    if (config->solverMode == 2 || config->solverMode == 3) {
        int totalCards = 0;

        for (int seat = 0; seat < 3; ++seat) {
            totalCards += state->hands[seat].count;
        }
        if (config->solverMode == 2 || totalCards <= 15) {
            EndgameFairResult fair;
            const int budget = config->solverMode == 3
                ? (config->solverNodes / 2)
                : config->solverNodes;

            if (Endgame_SolveFair(&position, budget, &fair)) {
                const int winBonus = fair.winner == self
                    ? (self == context->roundLeaderIndex ? 3800 : 2600)
                    : -2300;
                *score = winBonus + fair.scores[self] * config->solverScale;
                return true;
            }
            if (config->solverMode == 2) {
                return false;
            }
        }
        /* solverMode == 3 falls back to faster alpha-beta Paranoid search. */
    }

    if (config->solverMode == 1 || config->solverMode == 3 || !config->teamPlay) {
        int value = 0;

        if (!Endgame_Solve(&position, self, config->solverNodes, &value)) {
            return false;
        }
        *score = value * config->solverScale;
        return true;
    }

    /* Legacy 2v1 mode (only when teamPlay is explicitly enabled). */
    {
        const int human = PlayerIndex(PLAYER_HUMAN);
        int value = 0;

        if (!Endgame_Solve(&position, human, config->solverNodes, &value)) {
            return false;
        }
        *score = (self == human ? value : -value) * config->solverScale;
        return true;
    }
}

static int ScoreRolloutDistribution(const AiCandidate *candidate,
                                    const AiContext *context,
                                    int self, int next, int other,
                                    const Cards *nextHand, const Cards *otherHand)
{
    RolloutState state;
    int winner;

    memset(&state, 0, sizeof(state));
    state.hands[self] = candidate->remainder;
    state.hands[next] = *nextHand;
    state.hands[other] = *otherHand;
    state.played[self] = true;
    state.played[next] = nextHand->count < 16;
    state.played[other] = otherHand->count < 16;
    state.currentIndex = next;
    state.lastMoveIndex = self;
    state.trickLeaderIndex = self;
    state.roundLeaderIndex = context->roundLeaderIndex;
    state.lastPattern = candidate->pattern;
    state.hasLastPattern = true;
    state.playedCards = context->playedCards;
    Cards_Append(&state.playedCards, &candidate->cards);
    PassObservations_Copy(state.passObservations, context->passObservations, PDK_AI_SEATS);
    PassHistories_Copy(state.passHistory, context->passHistory, PDK_AI_SEATS);
    state.config = Cfg(context);

    winner = RolloutWinner(&state, self);
    return RolloutOutcomeScore(&state, context, self, winner);
}

/* The C++ `scoreMask` lambda; it only ever writes through its two out parameters. */
static void ScoreRolloutMask(const RolloutScoreContext *scoreContext, int mask,
                             int *total, int *count)
{
    Cards nextHand;
    Cards otherHand;

    if (CountMaskBits(mask) != scoreContext->nextCards) {
        return;
    }

    Cards_Clear(&nextHand);
    Cards_Clear(&otherHand);
    for (int i = 0; i < scoreContext->n; ++i) {
        if ((mask & (1 << i)) != 0) {
            Cards_Push(&nextHand, scoreContext->unknown->items[i]);
        } else {
            Cards_Push(&otherHand, scoreContext->unknown->items[i]);
        }
    }

    if (!IsConsistentWithPassHistory(&nextHand, scoreContext->next, scoreContext->context) ||
        !IsConsistentWithPassHistory(&otherHand, scoreContext->other, scoreContext->context)) {
        return;
    }

    *total += ScoreRolloutDistribution(scoreContext->candidate, scoreContext->context,
                                       scoreContext->self, scoreContext->next,
                                       scoreContext->other, &nextHand, &otherHand);
    (*count)++;
}

typedef struct RolloutMaskTask {
    const RolloutScoreContext *scoreContext;
    volatile LONG *nextMask;
    volatile LONG *total;
    volatile LONG *count;
    int limit;
} RolloutMaskTask;

static void RolloutMaskWorker(void *parameter)
{
    RolloutMaskTask *task = (RolloutMaskTask *)parameter;
    int localTotal = 0;
    int localCount = 0;

    for (;;) {
        /* InterlockedIncrement returns the new value, so the old one is `- 1`; that is
         * exactly the old fetch_add(1). */
        const int mask = (int)InterlockedIncrement(task->nextMask) - 1;

        if (mask >= task->limit) {
            break;
        }
        ScoreRolloutMask(task->scoreContext, mask, &localTotal, &localCount);
    }
    InterlockedExchangeAdd(task->total, (LONG)localTotal);
    InterlockedExchangeAdd(task->count, (LONG)localCount);
}

/* False stands for the old std::nullopt. */
static bool EnumeratedRolloutBonus(const AiCandidate *candidate, const AiContext *context,
                                   const Cards *unknown, int self, int next, int other,
                                   int nextCards, int *outScore)
{
    const int n = unknown->count;
    RolloutScoreContext scoreContext;
    int possible = 0;
    int limit;
    int total = 0;
    int count = 0;

    if (n > 14 || nextCards < 0 || nextCards > n) {
        return false;
    }

    limit = 1 << n;
    for (int mask = 0; mask < limit; ++mask) {
        if (CountMaskBits(mask) == nextCards) {
            possible++;
            if (possible > 4000) {
                return false;
            }
        }
    }

    scoreContext.candidate = candidate;
    scoreContext.context = context;
    scoreContext.unknown = unknown;
    scoreContext.self = self;
    scoreContext.next = next;
    scoreContext.other = other;
    scoreContext.nextCards = nextCards;
    scoreContext.n = n;

    /* Always parallel: the old serial branch (taken for the 5-sample searches) only
     * existed because spawning threads cost more than it saved.  The sums are integer
     * and order independent, so the score is the one the serial loop produced. */
    {
        volatile LONG nextMask = 0;
        volatile LONG parallelTotal = 0;
        volatile LONG parallelCount = 0;
        RolloutMaskTask task;

        task.scoreContext = &scoreContext;
        task.nextMask = &nextMask;
        task.total = &parallelTotal;
        task.count = &parallelCount;
        task.limit = limit;

        RunWorkers(PDK_STRONG_WORKERS, RolloutMaskWorker, &task);
        total = (int)parallelTotal;
        count = (int)parallelCount;
    }

    if (count == 0) {
        return false;
    }
    *outScore = total / count;
    return true;
}

static bool ShouldUseExactRolloutEnumeration(int unknownCount, int nextCards)
{
    int combinations = 0;
    int limit;

    if (unknownCount > 12 || nextCards < 0 || nextCards > unknownCount) {
        return false;
    }

    limit = 1 << unknownCount;
    for (int mask = 0; mask < limit; ++mask) {
        if (CountMaskBits(mask) == nextCards) {
            combinations++;
            if (combinations > 1200) {
                return false;
            }
        }
    }
    return true;
}

typedef struct FastSampleContext {
    const AiCandidate *candidate;
    const AiContext *context;
    const Cards *unknown;
    ConstrainedUnknownSplit split;
    const int *validAttemptIndices;
    int validCount;
    int nextCards;
    int otherCards;
    uint32_t seed;
    int self;
    int next;
    int other;
    int *sampleScores;
    bool solve; /* score each deal with the exact endgame search */
} FastSampleContext;

static void DealFastSampleHands(const FastSampleContext *sampleContext, int attempt,
                                Cards *nextHand, Cards *otherHand)
{
    const uint32_t dealSeed = MixSeed(sampleContext->seed, (uint32_t)(attempt + 17));

    if (sampleContext->split.valid) {
        DealFromSplit(&sampleContext->split, dealSeed, nextHand, otherHand);
        return;
    }
    {
        Cards shuffled = *sampleContext->unknown;

        ShuffleSample(&shuffled, dealSeed);
        Cards_Clear(nextHand);
        Cards_Clear(otherHand);
        for (int i = 0; i < sampleContext->nextCards; ++i) {
            Cards_Push(nextHand, shuffled.items[i]);
        }
        for (int i = 0; i < sampleContext->otherCards; ++i) {
            Cards_Push(otherHand, shuffled.items[sampleContext->nextCards + i]);
        }
    }
}

/* The C++ `runSample` lambda.  Each slot index is unique, so sampleScores[slot] never
 * races with another worker. */
static void RunFastSample(const FastSampleContext *sampleContext, int slot)
{
    const int attempt = sampleContext->validAttemptIndices[slot];
    Cards nextHand;
    Cards otherHand;
    RolloutState state;
    int winner;

    DealFastSampleHands(sampleContext, attempt, &nextHand, &otherHand);

    memset(&state, 0, sizeof(state));
    state.hands[sampleContext->self] = sampleContext->candidate->remainder;
    state.hands[sampleContext->next] = nextHand;
    state.hands[sampleContext->other] = otherHand;
    state.played[sampleContext->self] = true;
    state.played[sampleContext->next] = nextHand.count < 16;
    state.played[sampleContext->other] = otherHand.count < 16;
    state.currentIndex = sampleContext->next;
    state.lastMoveIndex = sampleContext->self;
    state.trickLeaderIndex = sampleContext->self;
    state.roundLeaderIndex = sampleContext->context->roundLeaderIndex;
    state.lastPattern = sampleContext->candidate->pattern;
    state.hasLastPattern = true;
    state.playedCards = sampleContext->context->playedCards;
    Cards_Append(&state.playedCards, &sampleContext->candidate->cards);
    PassObservations_Copy(state.passObservations, sampleContext->context->passObservations,
                          PDK_AI_SEATS);
    PassHistories_Copy(state.passHistory, sampleContext->context->passHistory, PDK_AI_SEATS);
    state.config = Cfg(sampleContext->context);

    if (sampleContext->solve &&
        SolverOutcomeScore(&state, sampleContext->context, sampleContext->self,
                           &sampleContext->sampleScores[slot])) {
        return;
    }
    winner = RolloutWinner(&state, sampleContext->self);
    sampleContext->sampleScores[slot] = RolloutOutcomeScore(
        &state, sampleContext->context, sampleContext->self, winner);
}

typedef struct FastSampleTask {
    const FastSampleContext *sampleContext;
    volatile LONG *nextTask;
} FastSampleTask;

static void FastSampleWorker(void *parameter)
{
    FastSampleTask *task = (FastSampleTask *)parameter;

    for (;;) {
        const int index = (int)InterlockedIncrement(task->nextTask) - 1;

        if (index >= task->sampleContext->validCount) {
            return;
        }
        RunFastSample(task->sampleContext, index);
    }
}

static int FastRolloutBonus(const AiCandidate *candidate, const AiContext *context,
                            const Cards *unknown, int sampleCount)
{
    const StrongAiConfig *config = Cfg(context);
    FastSampleContext sampleContext;
    int validAttemptIndices[PDK_STRONG_SAMPLE_CAP];
    int sampleScores[PDK_STRONG_SAMPLE_CAP];
    int attemptCount;
    int nextCards;
    int otherCards;
    int score = 0;

    if (!config->fullLeadPlan &&
        candidate->remainder.count > 10 && context->minOpponentRemainingCards > 8) {
        return 0;
    }
    /* Clamping keeps the fixed buffers safe regardless of sampleCount setting. */
    if (sampleCount < 0) {
        sampleCount = 0;
    }
    if (sampleCount > PDK_STRONG_SAMPLE_CAP) {
        sampleCount = PDK_STRONG_SAMPLE_CAP;
    }

    memset(&sampleContext, 0, sizeof(sampleContext));
    sampleContext.self = context->currentPlayerIndex;
    sampleContext.next = NextIndex(sampleContext.self);
    sampleContext.other = NextIndex(sampleContext.next);
    nextCards = context->remainingCards[sampleContext.next];
    otherCards = context->remainingCards[sampleContext.other];
    if (unknown->count != nextCards + otherCards) {
        return 0;
    }

    sampleContext.solve = SolverEligible(config, candidate, unknown->count);
    if (sampleContext.solve) {
        /* Exact search per deal: a fixed number of sampled deals, never the full
         * enumeration, keeps the cost bounded. */
        sampleCount = config->solverSamples;
        if (sampleCount > PDK_STRONG_SAMPLE_CAP) {
            sampleCount = PDK_STRONG_SAMPLE_CAP;
        }
    } else if (ShouldUseExactRolloutEnumeration(unknown->count, nextCards)) {
        int enumerated = 0;

        if (EnumeratedRolloutBonus(candidate, context, unknown, sampleContext.self,
                                   sampleContext.next, sampleContext.other, nextCards,
                                   &enumerated)) {
            return enumerated;
        }
    }

    attemptCount = sampleCount * (config->constrainedSample ? 12 : 4);
    memset(sampleScores, 0, sizeof(sampleScores));

    sampleContext.candidate = candidate;
    sampleContext.context = context;
    sampleContext.unknown = unknown;
    sampleContext.validAttemptIndices = validAttemptIndices;
    sampleContext.validCount = 0;
    sampleContext.nextCards = nextCards;
    sampleContext.otherCards = otherCards;
    sampleContext.seed = CandidateSeed(candidate, context);
    sampleContext.sampleScores = sampleScores;

    if (config->constrainedSample) {
        BuildConstrainedSplit(unknown, sampleContext.next, sampleContext.other,
                              nextCards, otherCards, context, &sampleContext.split);
    }

    for (int sample = 0;
         sample < attemptCount && sampleContext.validCount < sampleCount;
         ++sample) {
        Cards nextHand;
        Cards otherHand;

        DealFastSampleHands(&sampleContext, sample, &nextHand, &otherHand);
        if (IsConsistentWithPassHistory(&nextHand, sampleContext.next, context) &&
            IsConsistentWithPassHistory(&otherHand, sampleContext.other, context)) {
            validAttemptIndices[sampleContext.validCount++] = sample;
        }
    }

    /* Every sample writes only its own slot, so running them on the pool gives the same
     * scores as the serial loop; it used to be reserved for the 9-sample searches. */
    if (sampleContext.validCount > 1) {
        volatile LONG nextTask = 0;
        FastSampleTask task;

        task.sampleContext = &sampleContext;
        task.nextTask = &nextTask;

        RunWorkers(PDK_STRONG_WORKERS, FastSampleWorker, &task);
    } else if (sampleContext.validCount == 1) {
        RunFastSample(&sampleContext, 0);
    }

    for (int i = 0; i < sampleContext.validCount; ++i) {
        score += sampleScores[i];
    }
    return sampleContext.validCount > 0 ? score / sampleContext.validCount : 0;
}

/* ---- strong adjustments ------------------------------------------------ */

/* The two AI seats play together against the human (see RolloutOutcomeScore). */
static bool TeamMode(const AiContext *context)
{
    return Cfg(context)->teamPlay && context->currentPlayerIndex != PlayerIndex(PLAYER_HUMAN);
}

/* The other AI seat, or -1 when this seat is the human's (autoplay). */
static int TeammateIndex(const AiContext *context)
{
    if (!TeamMode(context)) {
        return -1;
    }
    return 3 - context->currentPlayerIndex - PlayerIndex(PLAYER_HUMAN);
}

/* Cards left in the hand that threatens to go out: the human's when the two AIs play as
 * a team, otherwise the smallest opponent hand. */
static int ThreatCards(const AiContext *context)
{
    if (TeamMode(context)) {
        return context->remainingCards[PlayerIndex(PLAYER_HUMAN)];
    }
    return context->minOpponentRemainingCards;
}

static bool ShouldUseRollout(const AiCandidate *candidate, const AiContext *context)
{
    const StrongAiConfig *config = Cfg(context);

    return candidate->remainder.count <= config->leadRolloutRemainder ||
           context->minOpponentRemainingCards <= config->leadRolloutOpponentCards;
}

static int MaxStraightLen(const AiRankCounts *rc)
{
    int best = 0;
    int run = 0;

    for (Rank r = RANK_THREE; r <= RANK_ACE; ++r) {
        if (rc->count[r] >= 1) {
            run++;
            if (run > best) {
                best = run;
            }
        } else {
            run = 0;
        }
    }
    return best;
}

static int MaxPairRunLen(const AiRankCounts *rc)
{
    int best = 0;
    int run = 0;

    for (Rank r = RANK_THREE; r <= RANK_ACE; ++r) {
        if (rc->count[r] >= 2) {
            run++;
            if (run > best) {
                best = run;
            }
        } else {
            run = 0;
        }
    }
    return best;
}

static int StrongPostRolloutAdjustment(const AiCandidate *candidate,
                                      const AiContext *context)
{
    int score = -Ai_KickerControlPenalty(candidate) * 10;
    const StrongAiConfig *config = Cfg(context);
    const int threat = ThreatCards(context);
    const bool anyOpponentSingle = threat == 1;
    const bool singleBlocker = candidate->pattern.type == PATTERN_SINGLE &&
        (context->leading ||
         (!context->leading && context->previous.type == PATTERN_SINGLE));
    const int teammate = TeammateIndex(context);

    if (anyOpponentSingle && singleBlocker && candidate->remainder.count > 0) {
        const bool nextIsSingle = context->nextPlayerRemainingCards == 1;
        const int num = (config->tacticalUpgrades && !nextIsSingle) ? 3 : 5;
        const int den = 5;
        int blockScore = RankValue(candidate->pattern.mainRank) * 180;

        if (candidate->pattern.mainRank >= RANK_KING) {
            blockScore += 1100;
        } else if (candidate->pattern.mainRank <= RANK_TEN) {
            blockScore -= 900;
        }
        score += (blockScore * num) / den;
    }
    if (Cfg(context)->endgameDefense && candidate->remainder.count > 0) {
        /* A hand of one or two cards can only follow a single or a pair (no bomb fits),
         * so a lead with more cards than the threat holds is one it can never answer. */
        if (context->leading && threat <= 2 && candidate->pattern.cardCount > threat) {
            score += 900;
        }
        if (context->leading && threat == 2 && candidate->pattern.type == PATTERN_SINGLE) {
            score += RankValue(candidate->pattern.mainRank) * 120;
            if (candidate->pattern.mainRank <= RANK_TEN) {
                score -= 600;
            }
        }
        if (context->leading && threat == 2 && candidate->pattern.type == PATTERN_PAIR) {
            score += RankValue(candidate->pattern.mainRank) * 60 - 500;
        }
        /* Feed a teammate who is next and down to one card: our lowest single is the
         * lead it is most likely to beat. */
        if (teammate >= 0 && candidate->pattern.type == PATTERN_SINGLE &&
            NextIndex(context->currentPlayerIndex) == teammate &&
            context->remainingCards[teammate] == 1) {
            if (context->leading) {
                score += 1500 + (RankValue(RANK_TWO) - RankValue(candidate->pattern.mainRank)) * 150;
            } else {
                score -= RankValue(candidate->pattern.mainRank) * 150;
            }
        }
    }
    return score;
}

static bool IsPreferredEarlyLead(PatternType type)
{
    return type == PATTERN_STRAIGHT ||
           type == PATTERN_CONSECUTIVE_PAIRS ||
           type == PATTERN_TRIPLE_WITH_PAIR ||
           type == PATTERN_PLANE;
}

static int StrongAdjustment(const AiCandidate *candidate, const AiContext *context)
{
    int score = 0;

    if (Cfg(context)->endgameDefense && context->leading && candidate->remainder.count > 0) {
        const int threat = ThreatCards(context);
        const int teammate = TeammateIndex(context);

        /* Keep the leads the threat cannot answer, and the feeding single, inside the
         * handful of candidates that reach the rollout. */
        if (threat <= 2 && candidate->pattern.cardCount > threat) {
            score += 1500;
        }
        if (teammate >= 0 && candidate->pattern.type == PATTERN_SINGLE &&
            NextIndex(context->currentPlayerIndex) == teammate &&
            context->remainingCards[teammate] == 1) {
            score += 2500 + (RankValue(RANK_TWO) - RankValue(candidate->pattern.mainRank)) * 100;
        }
    }

    if (Cfg(context)->pairRunPenalty > 0 && context->leading &&
        candidate->pattern.type == PATTERN_PAIR && candidate->remainder.count > 0 &&
        candidate->pattern.mainRank < RANK_ACE) {
        AiRankCounts kept;
        const Rank rank = candidate->pattern.mainRank;

        /* A pair next to another pair could have gone out as a run of pairs. */
        AiRankCounts_Build(&candidate->remainder, &kept);
        if ((rank > RANK_THREE && kept.count[rank - 1] >= 2) ||
            (rank + 1 < RANK_TWO && kept.count[rank + 1] >= 2)) {
            score -= Cfg(context)->pairRunPenalty;
        }
    }

    if (Cfg(context)->springRescueBonus > 0 && context->leading &&
        candidate->pattern.type == PATTERN_SINGLE && candidate->remainder.count > 0) {
        const int teammate = TeammateIndex(context);

        if (teammate >= 0 && NextIndex(context->currentPlayerIndex) == teammate &&
            context->remainingCards[teammate] >= 16) {
            score += Cfg(context)->springRescueBonus -
                (RankValue(candidate->pattern.mainRank) - RankValue(RANK_THREE)) * 80;
        }
    }

    /* Splitting a bomb throws away a sure +20/-10/-10 and the control it gives. */
    if (Cfg(context)->bombSplitPenalty && candidate->remainder.count > 0 &&
        candidate->pattern.type != PATTERN_BOMB) {
        AiRankCounts played;
        AiRankCounts kept;

        AiRankCounts_Build(&candidate->cards, &played);
        AiRankCounts_Build(&candidate->remainder, &kept);
        for (Rank rank = RANK_THREE; rank <= RANK_KING; ++rank) {
            if (played.count[rank] > 0 && played.count[rank] + kept.count[rank] == 4) {
                score -= Cfg(context)->tacticalUpgrades ? 3600 : 2200;
                break;
            }
        }
    }

    if (Cfg(context)->tacticalUpgrades && candidate->remainder.count > 0) {
        AiRankCounts playedCounts;
        AiRankCounts keptCounts;
        AiRankCounts beforeCounts;
        int beforeStraight;
        int afterStraight;
        int beforePairRun;
        int afterPairRun;

        AiRankCounts_Build(&candidate->cards, &playedCounts);
        AiRankCounts_Build(&candidate->remainder, &keptCounts);
        memset(&beforeCounts, 0, sizeof(beforeCounts));
        for (Rank r = RANK_THREE; r <= RANK_TWO; ++r) {
            beforeCounts.count[r] = playedCounts.count[r] + keptCounts.count[r];
        }

        beforeStraight = MaxStraightLen(&beforeCounts);
        afterStraight = MaxStraightLen(&keptCounts);
        beforePairRun = MaxPairRunLen(&beforeCounts);
        afterPairRun = MaxPairRunLen(&keptCounts);

        /* Protect intact 5+ straights from being needlessly broken by kickers or non-urgent plays. */
        if (beforeStraight >= 5 && afterStraight < 5 &&
            candidate->pattern.type != PATTERN_STRAIGHT &&
            candidate->pattern.type != PATTERN_PLANE &&
            candidate->pattern.type != PATTERN_BOMB &&
            context->minOpponentRemainingCards > 2) {
            if (candidate->pattern.type == PATTERN_TRIPLE_WITH_PAIR) {
                score -= 450;
            } else if (candidate->pattern.type == PATTERN_SINGLE ||
                       candidate->pattern.type == PATTERN_PAIR) {
                score -= 350;
            }
        }

        /* Protect consecutive pairs from being broken by singles/pairs/triple kickers. */
        if (beforePairRun >= 2 && afterPairRun < beforePairRun &&
            candidate->pattern.type != PATTERN_CONSECUTIVE_PAIRS &&
            candidate->pattern.type != PATTERN_BOMB &&
            context->minOpponentRemainingCards > 2) {
            score -= 350;
        }

        /* Refund BasicAi's pair-disruption penalty when a triple+2 cleanly absorbs an
         * entire small pair (33..88) without breaking a consecutive pair or a triple/bomb. */
        if (candidate->pattern.type == PATTERN_TRIPLE_WITH_PAIR &&
            beforePairRun == afterPairRun) {
            for (Rank rank = RANK_THREE; rank <= RANK_EIGHT; ++rank) {
                if (rank != candidate->pattern.mainRank &&
                    playedCounts.count[rank] == 2 &&
                    keptCounts.count[rank] == 0) {
                    score += 320;
                    break;
                }
            }
        }
    }

    if (context->leading && candidate->pattern.type == PATTERN_BOMB &&
        candidate->remainder.count > 0 && candidate->remainder.count <= 8) {
        score += 1600 + LeadCountPlanBonus(&candidate->remainder);
    }

    if (context->leading &&
        context->currentPlayerIndex == context->roundLeaderIndex &&
        context->ownRemainingCards >= 13 &&
        candidate->pattern.cardCount >= 4 &&
        IsPreferredEarlyLead(candidate->pattern.type) &&
        candidate->remainder.count <= 11) {
        score += 950 + candidate->pattern.cardCount * 85;
    }

    if (!context->leading &&
        context->currentTrickPassCount > 0 &&
        candidate->remainder.count > 0) {
        const int pressure = UnknownPatternBeaterPressure(candidate, context);

        if (pressure == 0) {
            score += 950 + candidate->pattern.cardCount * 70;
        } else if (pressure <= 2 && candidate->remainder.count <= 8) {
            score += 280 + candidate->pattern.cardCount * 35;
        }
    }

    /* Spring-escape urgency: when still at 16 cards (never played) and an opponent is
     * getting low, relax conservative follow penalties so we can seize a trick and avoid -32. */
    {
        const bool springUrgent = Cfg(context)->tacticalUpgrades &&
            !context->leading &&
            context->ownRemainingCards == 16 &&
            context->minOpponentRemainingCards <= 7;

        if (springUrgent) {
            score += 250 + RankValue(candidate->pattern.mainRank) * 40;
        }

        if (!springUrgent &&
            !context->leading &&
            context->previous.type == PATTERN_SINGLE &&
            candidate->pattern.type == PATTERN_SINGLE &&
            context->ownRemainingCards > 10 &&
            context->minOpponentRemainingCards > 5 &&
            RankValue(context->previous.mainRank) <= RankValue(RANK_SEVEN) &&
            candidate->pattern.mainRank >= RANK_KING) {
            const int previousRank = RankValue(context->previous.mainRank);
            const int candidateRank = RankValue(candidate->pattern.mainRank);
            bool lowerBeaterExists = false;

            for (int i = 0; i < candidate->remainder.count; ++i) {
                const int rankValue = RankValue(candidate->remainder.items[i].rank);

                if (rankValue > previousRank && rankValue < candidateRank) {
                    lowerBeaterExists = true;
                    break;
                }
            }
            if (lowerBeaterExists) {
                score -= candidate->pattern.mainRank == RANK_TWO ? 1900 : 1150;
            }
        }

        if (!springUrgent &&
            !context->leading && candidate->remainder.count > 0 &&
            context->minOpponentRemainingCards > 2 &&
            (candidate->pattern.type == PATTERN_SINGLE ||
             candidate->pattern.type == PATTERN_PAIR)) {
            AiRankCounts playedCounts;
            AiRankCounts beforeCounts;
            Cards before;

            AiRankCounts_Build(&candidate->cards, &playedCounts);
            before = candidate->remainder;
            Cards_Append(&before, &candidate->cards);
            AiRankCounts_Build(&before, &beforeCounts);
            /* Ascending rank order over the ranks actually played, exactly like the old
             * std::map iteration. */
            for (Rank rank = RANK_THREE; rank <= RANK_TWO; ++rank) {
                const int playedCount = playedCounts.count[rank];
                int beforeCount;

                if (playedCount == 0) {
                    continue;
                }
                beforeCount = beforeCounts.count[rank];
                if (beforeCount >= 4 && playedCount < 4) {
                    score -= 1700 + RankValue(rank) * 24;
                } else if (beforeCount == 3 && playedCount < 3) {
                    score -= 1180 + RankValue(rank) * 24;
                } else if (beforeCount == 2 && playedCount == 1) {
                    score -= 420 + RankValue(rank) * 12;
                }
            }
        }
    }

    return score;
}

/* ---- candidate filtering ---------------------------------------------- */

static int PartialBombCardsUsed(const AiCandidate *candidate, const Cards *hand)
{
    AiRankCounts handCounts;
    AiRankCounts playedCounts;
    int used = 0;

    AiRankCounts_Build(hand, &handCounts);
    AiRankCounts_Build(&candidate->cards, &playedCounts);
    for (Rank rank = RANK_THREE; rank <= RANK_TWO; ++rank) {
        const int played = playedCounts.count[rank];

        if (handCounts.count[rank] != 4 || played <= 0 || played >= 4) {
            continue;
        }
        if (played > used) {
            used = played;
        }
    }
    return used;
}

static void FilterStrongBombSplits(AiCandidateList *candidates, const Cards *hand,
                                   const AiContext *context)
{
    AiRankCounts handCounts;
    bool hasBomb = false;
    int write = 0;

    if (!context->leading || hand->count > 7) {
        return;
    }
    AiRankCounts_Build(hand, &handCounts);
    for (Rank rank = RANK_THREE; rank <= RANK_TWO; ++rank) {
        if (handCounts.count[rank] == 4) {
            hasBomb = true;
            break;
        }
    }
    if (!hasBomb) {
        return;
    }

    /* std::remove_if + erase, written as a compaction pass. */
    for (int i = 0; i < candidates->count; ++i) {
        const int used = PartialBombCardsUsed(&candidates->items[i], hand);
        bool remove = false;

        if (used != 0 && candidates->items[i].remainder.count > 0) {
            remove = used >= 3;
        }
        if (!remove) {
            candidates->items[write++] = candidates->items[i];
        }
    }
    candidates->count = write;
}

static void FilterStrongMidgameSingleSplits(AiCandidateList *candidates, const Cards *hand,
                                            const AiContext *context)
{
    AiRankCounts handCounts;
    bool hasSingleton = false;
    int write = 0;

    if (!context->leading || hand->count < 5 || hand->count > 8) {
        return;
    }
    AiRankCounts_Build(hand, &handCounts);
    for (Rank rank = RANK_THREE; rank <= RANK_TWO; ++rank) {
        if (handCounts.count[rank] == 1) {
            hasSingleton = true;
            break;
        }
    }
    if (!hasSingleton) {
        return;
    }

    for (int i = 0; i < candidates->count; ++i) {
        const AiCandidate *candidate = &candidates->items[i];
        bool remove = false;

        if (candidate->pattern.type == PATTERN_SINGLE && candidate->cards.count > 0) {
            remove = handCounts.count[candidate->cards.items[0].rank] >= 2;
        }
        if (!remove) {
            candidates->items[write++] = candidates->items[i];
        }
    }
    candidates->count = write;
}

static void PromotePreferredLeadTypes(AiCandidateList *candidates, int limit)
{
    static const PatternType kPreferred[4] = {
        PATTERN_STRAIGHT,
        PATTERN_CONSECUTIVE_PAIRS,
        PATTERN_TRIPLE_WITH_PAIR,
        PATTERN_PLANE
    };
    int replace;

    if (limit <= 0 || candidates->count <= limit) {
        return;
    }
    replace = limit - 1;
    for (int p = 0; p < 4; ++p) {
        const PatternType type = kPreferred[p];
        int found = -1;
        bool alreadyPresent = false;

        for (int i = 0; i < limit; ++i) {
            if (candidates->items[i].pattern.type == type) {
                alreadyPresent = true;
                break;
            }
        }
        if (alreadyPresent) {
            continue;
        }
        for (int i = limit; i < candidates->count; ++i) {
            if (candidates->items[i].pattern.type == type) {
                found = i;
                break;
            }
        }
        if (found >= 0 && replace >= 0) {
            const AiCandidate held = candidates->items[replace];

            candidates->items[replace] = candidates->items[found];
            candidates->items[found] = held;
            --replace;
        }
    }
}

/* ---- the strategy ------------------------------------------------------ */

typedef struct UnknownCache {
    Cards cards;
    bool has;
} UnknownCache;

static const Cards *UnknownCache_Get(UnknownCache *cache, const Cards *hand,
                                     const AiContext *context)
{
    if (!cache->has) {
        cache->cards = UnknownOpponentCards(hand, context);
        cache->has = true;
    }
    return &cache->cards;
}

static AiMoveChoice ChooseStrongMove(const Cards *hand, const AiContext *context)
{
    const StrongAiConfig *config = Cfg(context);
    AiCandidateList candidates;
    AiMoveChoice choice;
    UnknownCache unknown;
    const AiCandidate *best;
    int planLimit;
    int rolloutLimit;
    int strongPlannerBestPlan;
    bool useStrongLeadPlanner;
    bool gaveUp = false;

    memset(&choice, 0, sizeof(choice));
    memset(&unknown, 0, sizeof(unknown));
    AiCandidateList_Init(&candidates);

    Ai_GenerateCandidates(hand, context, &candidates);
    if (candidates.count == 0) {
        gaveUp = true;
        goto cleanup;
    }

    for (int i = 0; i < candidates.count; ++i) {
        candidates.items[i].score += StrongAdjustment(&candidates.items[i], context);
    }

    SortCandidates(candidates.items, candidates.count, StrongCandidateLess);
    if (context->leading && context->currentPlayerIndex == context->roundLeaderIndex) {
        Ai_DeduplicateCandidates(&candidates);
    }
    FilterStrongBombSplits(&candidates, hand, context);
    FilterStrongMidgameSingleSplits(&candidates, hand, context);
    if (candidates.count == 0) {
        gaveUp = true;
        goto cleanup;
    }

    planLimit = context->leading ? 24 : 18;
    if (planLimit > candidates.count) {
        planLimit = candidates.count;
    }
    if (context->leading && context->ownRemainingCards >= 13) {
        PromotePreferredLeadTypes(&candidates, planLimit);
    }
    for (int i = 0; i < planLimit; ++i) {
        AiCandidate *candidate = &candidates.items[i];

        if (!context->leading || config->fullLeadPlan ||
            candidate->remainder.count <= 12) {
            const int planBonus = LeadCountPlanBonus(&candidate->remainder);
            const bool strongEarlyLead =
                context->currentPlayerIndex == context->roundLeaderIndex &&
                context->ownRemainingCards >= 13;
            const int leadPlanWeight = strongEarlyLead
                ? 5
                : (context->currentPlayerIndex == context->roundLeaderIndex ? 3 : 5);

            candidate->score += context->leading ? planBonus * leadPlanWeight : planBonus;
        }
        if (!context->leading &&
            (context->currentTrickPassCount > 0 ||
             (config->followAllRollout && candidates.count > 1)) &&
            candidate->remainder.count <= 10) {
            candidate->score += CachedUnknownSampledControlBonus(
                candidate, context, UnknownCache_Get(&unknown, hand, context));
        }
        if (!context->leading && candidate->remainder.count <= 8) {
            candidate->score += RemainderFinishSafetyBonus(candidate, context) / 2;
        }
    }
    SortCandidates(candidates.items, planLimit, StrongCandidateLess);

    useStrongLeadPlanner = context->leading && context->ownRemainingCards >= 9 &&
        (!config->endgameDefense || ThreatCards(context) > 2);
    rolloutLimit = context->leading ? config->leadRolloutLimit : config->followRolloutLimit;
    if (rolloutLimit > candidates.count) {
        rolloutLimit = candidates.count;
    }
    strongPlannerBestPlan = 99;
    if (useStrongLeadPlanner) {
        for (int i = 0; i < rolloutLimit; ++i) {
            const AiCandidate *candidate = &candidates.items[i];
            const int plan = (config->fullLeadPlan || candidate->remainder.count <= 12)
                ? MinimumLeadCount(&candidate->remainder)
                : 99;

            if (plan < strongPlannerBestPlan) {
                strongPlannerBestPlan = plan;
            }
        }
    }
    {
        const Cards *unknownCards = NULL;
        bool decisionUseLeadRollout = false;
        bool decisionUseFollowRollout = false;
        bool decisionEarlyLeadRollout = false;

        if (config->fullLeadPlan) {
            for (int i = 0; i < rolloutLimit; ++i) {
                const AiCandidate *c = &candidates.items[i];

                if (c->remainder.count == 0) {
                    continue;
                }
                if (context->leading) {
                    if (ShouldUseRollout(c, context)) {
                        decisionUseLeadRollout = true;
                        break;
                    }
                } else {
                    if (unknownCards == NULL) {
                        unknownCards = UnknownCache_Get(&unknown, hand, context);
                    }
                    if (((context->currentTrickPassCount > 0 ||
                          (config->followAllRollout && candidates.count > 1)) &&
                         (c->remainder.count <= config->followRolloutRemainder ||
                          (config->followAllRollout &&
                           context->minOpponentRemainingCards <= 8))) ||
                        SolverEligible(config, c, unknownCards->count)) {
                        decisionUseFollowRollout = true;
                        break;
                    }
                }
            }
            if (context->leading && !decisionUseLeadRollout &&
                config->earlyLeadRollout && candidates.count > 1) {
                decisionEarlyLeadRollout = true;
                decisionUseLeadRollout = true;
            }
        }

        for (int i = 0; i < rolloutLimit; ++i) {
            AiCandidate *candidate = &candidates.items[i];
            bool replacedByRollout = false;
            bool useFollowRollout;
            bool useLeadRollout;
            int plannerCandidatePlan;
            bool canWinStrongPlanner;

            if (candidate->remainder.count == 0) {
                continue;
            }
            if (config->fullLeadPlan) {
                useLeadRollout = decisionUseLeadRollout;
                useFollowRollout = decisionUseFollowRollout;
            } else {
                useLeadRollout = ShouldUseRollout(candidate, context);
                useFollowRollout = !context->leading &&
                    ((context->currentTrickPassCount > 0 &&
                      candidate->remainder.count <= config->followRolloutRemainder) ||
                     SolverEligible(config, candidate,
                                    UnknownCache_Get(&unknown, hand, context)->count));
            }
            plannerCandidatePlan = useStrongLeadPlanner &&
                (config->fullLeadPlan || candidate->remainder.count <= 12)
                ? MinimumLeadCount(&candidate->remainder)
                : 99;
            canWinStrongPlanner = !useStrongLeadPlanner ||
                config->softLeadPlanner ||
                plannerCandidatePlan == strongPlannerBestPlan;
            if (canWinStrongPlanner &&
                (context->leading ? useLeadRollout : useFollowRollout)) {
                const bool earlyLargeHandLead = context->leading &&
                    config->earlyLeadRollout &&
                    context->ownRemainingCards >= 13 &&
                    context->minOpponentRemainingCards > 8;
                const bool firstFollowerMidgame = !context->leading &&
                    config->followAllRollout &&
                    context->currentTrickPassCount == 0 &&
                    context->minOpponentRemainingCards > 6;
                int sampleCount = useStrongLeadPlanner
                    ? config->leadSamples
                    : config->otherSamples;

                if (earlyLargeHandLead) {
                    sampleCount = decisionEarlyLeadRollout ? 9 : 15;
                } else if (firstFollowerMidgame && sampleCount > 9) {
                    sampleCount = 9;
                }
                {
                    const int rolloutBonus = FastRolloutBonus(
                        candidate, context, UnknownCache_Get(&unknown, hand, context),
                        sampleCount);

                    candidate->score = rolloutBonus * 24 + candidate->score / 120;
                    replacedByRollout = true;
                }
            }
            candidate->score += StrongPostRolloutAdjustment(candidate, context);
            if (replacedByRollout &&
                (hand->count <= 7 || config->rolloutBombScore) &&
                PartialBombCardsUsed(candidate, hand) > 0) {
                candidate->score -= candidate->disruptionPenalty * 2;
            }
            if (replacedByRollout &&
                context->leading &&
                context->currentPlayerIndex == context->roundLeaderIndex &&
                context->ownRemainingCards >= 13) {
                candidate->score += LeadCountPlanBonus(&candidate->remainder) * 3;
            }
            if (!context->leading && candidate->remainder.count > 0 &&
                context->ownRemainingCards <= 4 &&
                context->minOpponentRemainingCards > 4 &&
                (candidate->pattern.type == PATTERN_SINGLE ||
                 candidate->pattern.type == PATTERN_PAIR)) {
                candidate->score -= RankValue(candidate->pattern.mainRank) * 30;
            }
        }
    }
    SortCandidates(candidates.items, rolloutLimit, StrongCandidateLess);

    best = &candidates.items[0];
    if (useStrongLeadPlanner && !config->softLeadPlanner) {
        const int plannerLimit = candidates.count < 8 ? candidates.count : 8;
        long long bestSelectionScore = -0x7fffffffffffffffLL;

        for (int i = 0; i < plannerLimit; ++i) {
            const AiCandidate *candidate = &candidates.items[i];
            const int candidatePlan = (config->fullLeadPlan || candidate->remainder.count <= 12)
                ? MinimumLeadCount(&candidate->remainder)
                : 99;
            long long selectionScore;

            if (candidatePlan != strongPlannerBestPlan) {
                continue;
            }
            selectionScore = (long long)candidate->score -
                (long long)candidatePlan * 20000LL +
                (long long)candidate->cards.count * 1000LL;
            if (selectionScore > bestSelectionScore) {
                best = candidate;
                bestSelectionScore = selectionScore;
            }
        }
    }

    {
        Str reason;

        Str_Init(&reason);
        Str_Append(&reason, "强 AI 推荐 ");
        Str_Append(&reason, PatternName(best->pattern.type));
        choice = AiMoveChoice_MakePlay(&best->cards, &best->pattern, Str_CStr(&reason),
                                       best->disruptionPenalty);
        Str_Free(&reason);
    }

cleanup:
    /* The single release point for the candidate list, on both the early exits and the
     * success path. */
    AiCandidateList_Free(&candidates);
    if (gaveUp) {
        return AiMoveChoice_MakePass(context->leading ? "强 AI 没有可出的牌型"
                                                      : "强 AI 压牌失败");
    }
    return choice;
}

AiMoveChoice StrongAiStrategy_ChooseMove(const Cards *hand, const AiContext *context)
{
    return ChooseStrongMove(hand, context);
}

AiMoveChoice StrongAiStrategy_ChooseMoveWithConfig(const Cards *hand, const AiContext *context,
                                                   const StrongAiConfig *config)
{
    AiContext configured = *context;

    configured.strongConfig = config;
    return ChooseStrongMove(hand, &configured);
}
