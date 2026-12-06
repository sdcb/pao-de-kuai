#pragma once

/*
 * Exact endgame search for the strong strategy.
 *
 * Given every hand (perfect information -- the strategy calls this once per sampled
 * deal of the unknown cards), it plays the rest of the round out exactly.
 *
 * Points are scored exactly like the round: the winner takes every loser's remaining
 * cards, a loser's single last card is free, a loser who never played pays 32, and a
 * bomb that is not beaten within its trick gives +20 to its owner and -10 to each other
 * seat.  Hands are rank counts because suits never affect a pattern.
 */

#include "rules/HandPattern.h"

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct EndgamePosition {
    uint8_t counts[3][RANK_TWO + 1]; /* counts[seat][rank], rank 3..15 */
    bool played[3];                  /* the seat has played a card this round */
    int current;                     /* seat to move */
    int lastMover;                   /* owner of `last`; leads when both others pass */
    bool hasLast;
    HandPattern last;
    int passCount;                   /* passes since `last` */
} EndgamePosition;

typedef struct EndgameFairResult {
    int scores[3]; /* exact zero-sum round points for seats 0, 1, 2 */
    int winner;    /* winning seat (0, 1, or 2) */
} EndgameFairResult;

/* The seat after `seat` in turn order (counterclockwise, as in the game). */
int Endgame_NextSeat(int seat);

/*
 * Paranoid / minimax value of the points `maxSeat` collects from this position on
 * (`maxSeat` maximises its own points, both other seats minimise them; bombs already
 * scored are not included).  Returns false, leaving *out untouched, when the search
 * needs more than `nodeBudget` nodes.
 */
bool Endgame_Solve(const EndgamePosition *position, int maxSeat, int nodeBudget, int *out);

/*
 * Fair 3-player Max^n exact search: every seat independently maximises its own round
 * points (tie-broken by winning over a 0-point loss, then by balanced opponent scores).
 * Strictly seat-symmetric with no collusion.  Returns false, leaving *out untouched,
 * when the search needs more than `nodeBudget` nodes.
 */
bool Endgame_SolveFair(const EndgamePosition *position, int nodeBudget,
                       EndgameFairResult *out);

/*
 * Every distinct legal play for the seat to move, as rank-count selections; exposed for
 * the tests, which compare it with the subset search through the real validator.
 * Returns the count written (at most `cap`).
 */
int Endgame_LegalPlays(const EndgamePosition *position, uint8_t (*plays)[RANK_TWO + 1],
                       HandPattern *patterns, int cap);

#ifdef __cplusplus
}
#endif
