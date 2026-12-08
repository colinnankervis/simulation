/* One cardinal of a shortest walk on the torus.
 * Present leaves are searched cell by cell. An absent leaf is an
 * open square: only its perimeter is stored, and the interior is
 * crossed by Manhattan distance. Nothing here generates a leaf.
 */
#ifndef SIM_WORLD_STEP_H
#define SIM_WORLD_STEP_H

#include <stdint.h>

struct world_step_query {
	int (*leaf_present)(void *ud, uint32_t leaf);
	int (*enterable)(void *ud, uint32_t leaf, int32_t local_x, int32_t local_y);
	void *ud;
	int32_t side;
	int32_t wide;
};

/* 1 when the goal is already within torus Chebyshev 1, including the
 * goal cell. 0 writes one cardinal into *action. 2 when no step exists
 * or the query cannot be searched.
 */
int world_step(const struct world_step_query *q, int32_t body_x, int32_t body_y, int32_t goal_x,
	       int32_t goal_y, uint16_t *action);

#endif
