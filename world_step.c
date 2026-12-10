/* Shortest cardinal on the torus. Distances grow backward from the
 * Chebyshev ring around the goal, and the search stops at the body.
 * The kept step matches cap_toward: smaller cross-track, then smaller
 * span, then the right-hand side of the goal heading, then the left,
 * then north, west, south, east.
 */
#include "world_step.h"

#include "queue/queue.h"

#include <stdlib.h>
#include <string.h>

enum { LEAF_NONE = 0, LEAF_PRESENT = 1, LEAF_ABSENT = 2 };

static const int step_dx[4] = {0, -1, 0, 1};
static const int step_dy[4] = {1, 0, -1, 0};
static const uint16_t step_act[4] = {
	(uint16_t)PROTO_ACTION_W, (uint16_t)PROTO_ACTION_A, (uint16_t)PROTO_ACTION_S,
	(uint16_t)PROTO_ACTION_D
};

struct heap_item {
	int32_t dist;
	uint32_t leaf;
	int32_t index;
};

struct leaf_mem {
	int kind;
	int32_t n;
	int32_t *dist;
	uint8_t *done;
};

struct search {
	const struct world_step_query *q;
	int32_t side;
	int32_t wide;
	int32_t world;
	int32_t body_x;
	int32_t body_y;
	uint32_t nleaves;
	struct leaf_mem *leaf;
	struct heap_item *heap;
	uint32_t hn;
	uint32_t hcap;
	uint32_t pushes;
	uint32_t push_cap;
	int failed;
};

static int32_t wrap_coord(int32_t v, int32_t world)
{
	if (world <= 0)
		return v;
	v %= world;
	if (v < 0)
		v += world;
	return v;
}

/* Fold into (-world/2, world/2]. A delta of +world/2 stays positive. */
static int32_t wrap_delta(int32_t delta, int32_t world)
{
	if (world <= 0)
		return delta;
	delta %= world;
	if (delta < 0)
		delta += world;
	if (delta > world / 2)
		delta -= world;
	return delta;
}

static int32_t axis_span(int32_t a, int32_t b, int32_t world)
{
	int32_t d = a - b;

	if (d < 0)
		d = -d;
	if (world > 0 && world - d < d)
		d = world - d;
	return d;
}

static int32_t chebyshev(int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t world)
{
	int32_t dx = axis_span(ax, bx, world);
	int32_t dy = axis_span(ay, by, world);

	return dx > dy ? dx : dy;
}

static int perim_count(int32_t side)
{
	return (int)(4 * (side - 1));
}

/* South, east, north, west. Each corner has one index. */
static int perim_index(int32_t side, int32_t x, int32_t y, int *out)
{
	int32_t n = side - 1;

	if (y == 0 && x >= 0 && x < n) {
		*out = (int)x;
		return 0;
	}
	if (x == n && y >= 0 && y < n) {
		*out = (int)n + (int)y;
		return 0;
	}
	if (y == n && x >= 1 && x <= n) {
		*out = (int)(2 * n) + (int)(n - x);
		return 0;
	}
	if (x == 0 && y >= 1 && y <= n) {
		*out = (int)(3 * n) + (int)(n - y);
		return 0;
	}
	return -1;
}

static void perim_xy(int32_t side, int index, int32_t *x, int32_t *y)
{
	int32_t n = side - 1;

	if (index < n) {
		*x = index;
		*y = 0;
		return;
	}
	index -= (int)n;
	if (index < n) {
		*x = n;
		*y = index;
		return;
	}
	index -= (int)n;
	if (index < n) {
		*x = n - index;
		*y = n;
		return;
	}
	index -= (int)n;
	*x = 0;
	*y = n - index;
}

static int outward_dir(int32_t side, int32_t x, int32_t y, int dir)
{
	if (dir == 0 && y == side - 1)
		return 1;
	if (dir == 1 && x == 0)
		return 1;
	if (dir == 2 && y == 0)
		return 1;
	if (dir == 3 && x == side - 1)
		return 1;
	return 0;
}

static void search_free(struct search *s)
{
	uint32_t i;

	if (s->leaf != NULL) {
		for (i = 0; i < s->nleaves; i++) {
			free(s->leaf[i].dist);
			free(s->leaf[i].done);
		}
	}
	free(s->leaf);
	free(s->heap);
	s->leaf = NULL;
	s->heap = NULL;
}

static int split_cell(const struct search *s, int32_t wx, int32_t wy, uint32_t *leaf, int32_t *lx,
		      int32_t *ly)
{
	int32_t ix;
	int32_t iy;

	wx = wrap_coord(wx, s->world);
	wy = wrap_coord(wy, s->world);
	ix = wx / s->side;
	iy = wy / s->side;
	if (ix < 0 || iy < 0 || ix >= s->wide || iy >= s->wide)
		return -1;
	*leaf = (uint32_t)iy * (uint32_t)s->wide + (uint32_t)ix;
	if (*leaf >= s->nleaves)
		return -1;
	*lx = wx - ix * s->side;
	*ly = wy - iy * s->side;
	return 0;
}

static void node_world(const struct search *s, uint32_t leaf, int index, int32_t *wx, int32_t *wy)
{
	int32_t lx;
	int32_t ly;
	int32_t ox = (int32_t)(leaf % (uint32_t)s->wide);
	int32_t oy = (int32_t)(leaf / (uint32_t)s->wide);

	if (s->leaf[leaf].kind == LEAF_PRESENT) {
		lx = index % s->side;
		ly = index / s->side;
	} else {
		perim_xy(s->side, index, &lx, &ly);
	}
	*wx = ox * s->side + lx;
	*wy = oy * s->side + ly;
}

static int local_index(const struct search *s, uint32_t leaf, int32_t lx, int32_t ly, int *index)
{
	const struct leaf_mem *m = &s->leaf[leaf];

	if (m->kind == LEAF_PRESENT) {
		*index = (int)ly * (int)s->side + (int)lx;
		return 0;
	}
	if (m->kind == LEAF_ABSENT)
		return perim_index(s->side, lx, ly, index);
	return -1;
}

static int heap_push(struct search *s, int32_t dist, uint32_t leaf, int32_t index)
{
	uint32_t i;

	if (s->failed)
		return -1;
	if (s->pushes >= s->push_cap) {
		s->failed = 1;
		return -1;
	}
	s->pushes++;
	if (s->hn + 1u > s->hcap) {
		uint32_t ncap = s->hcap == 0u ? 64u : s->hcap * 2u;
		struct heap_item *next;

		if (ncap < s->hn + 1u) {
			s->failed = 1;
			return -1;
		}
		next = realloc(s->heap, (size_t)ncap * sizeof *next);
		if (next == NULL) {
			s->failed = 1;
			return -1;
		}
		s->heap = next;
		s->hcap = ncap;
	}
	i = s->hn++;
	while (i > 0u) {
		uint32_t parent = (i - 1u) / 2u;

		if (s->heap[parent].dist <= dist)
			break;
		s->heap[i] = s->heap[parent];
		i = parent;
	}
	s->heap[i].dist = dist;
	s->heap[i].leaf = leaf;
	s->heap[i].index = index;
	return 0;
}

static int heap_pop(struct search *s, struct heap_item *out)
{
	struct heap_item last;
	uint32_t i;

	if (s->hn == 0u)
		return 0;
	*out = s->heap[0];
	last = s->heap[--s->hn];
	if (s->hn == 0u)
		return 1;
	i = 0;
	for (;;) {
		uint32_t child = i * 2u + 1u;

		if (child >= s->hn)
			break;
		if (child + 1u < s->hn && s->heap[child + 1u].dist < s->heap[child].dist)
			child++;
		if (last.dist <= s->heap[child].dist)
			break;
		s->heap[i] = s->heap[child];
		i = child;
	}
	s->heap[i] = last;
	return 1;
}

static int touch(struct search *s, uint32_t leaf)
{
	struct leaf_mem *m;
	int present;
	size_t n;

	if (s->failed)
		return -1;
	if (leaf >= s->nleaves)
		return -1;
	m = &s->leaf[leaf];
	if (m->kind != LEAF_NONE)
		return 0;
	present = s->q->leaf_present != NULL && s->q->leaf_present(s->q->ud, leaf);
	if (present)
		n = (size_t)s->side * (size_t)s->side;
	else
		n = (size_t)perim_count(s->side);
	if (n == 0 || n > 400000000u) {
		s->failed = 1;
		return -1;
	}
	m->dist = malloc(n * sizeof *m->dist);
	m->done = malloc(n * sizeof *m->done);
	if (m->dist == NULL || m->done == NULL) {
		free(m->dist);
		free(m->done);
		m->dist = NULL;
		m->done = NULL;
		s->failed = 1;
		return -1;
	}
	memset(m->dist, 0xff, n * sizeof *m->dist);
	memset(m->done, 0, n * sizeof *m->done);
	m->n = (int32_t)n;
	m->kind = present ? LEAF_PRESENT : LEAF_ABSENT;
	return 0;
}

static int relax(struct search *s, uint32_t leaf, int index, int32_t dist)
{
	struct leaf_mem *m;

	if (s->failed)
		return -1;
	if (leaf >= s->nleaves)
		return -1;
	m = &s->leaf[leaf];
	if (index < 0 || index >= m->n)
		return -1;
	if (m->dist[index] >= 0 && m->dist[index] <= dist)
		return 0;
	m->dist[index] = dist;
	return heap_push(s, dist, leaf, index);
}

static int cell_open(const struct search *s, uint32_t leaf, int32_t lx, int32_t ly, int32_t wx,
		     int32_t wy)
{
	if (wx == s->body_x && wy == s->body_y)
		return 1;
	if (s->leaf[leaf].kind != LEAF_PRESENT)
		return 1;
	if (s->q->enterable == NULL)
		return 0;
	return s->q->enterable(s->q->ud, leaf, lx, ly) != 0;
}

static int spread_from(struct search *s, int32_t wx, int32_t wy, int32_t dist)
{
	int dir;

	for (dir = 0; dir < 4; dir++) {
		int32_t nx = wrap_coord(wx + step_dx[dir], s->world);
		int32_t ny = wrap_coord(wy + step_dy[dir], s->world);
		uint32_t leaf = 0;
		int32_t lx = 0;
		int32_t ly = 0;
		int index = 0;

		if (split_cell(s, nx, ny, &leaf, &lx, &ly) != 0)
			return -1;
		if (touch(s, leaf) != 0)
			return -1;
		if (s->leaf[leaf].kind == LEAF_PRESENT) {
			if (!cell_open(s, leaf, lx, ly, nx, ny))
				continue;
			index = (int)ly * (int)s->side + (int)lx;
		} else if (perim_index(s->side, lx, ly, &index) != 0) {
			continue;
		}
		if (relax(s, leaf, index, dist + 1) != 0)
			return -1;
	}
	return 0;
}

static int spread_absent(struct search *s, uint32_t leaf, int index, int32_t dist)
{
	int32_t lx;
	int32_t ly;
	int32_t wx;
	int32_t wy;
	int i;
	int n;
	int dir;

	perim_xy(s->side, index, &lx, &ly);
	node_world(s, leaf, index, &wx, &wy);
	n = s->leaf[leaf].n;
	for (i = 0; i < n; i++) {
		int32_t ox;
		int32_t oy;
		int32_t md;

		if (i == index)
			continue;
		perim_xy(s->side, i, &ox, &oy);
		md = ox > lx ? ox - lx : lx - ox;
		md += oy > ly ? oy - ly : ly - oy;
		if (relax(s, leaf, i, dist + md) != 0)
			return -1;
	}
	for (dir = 0; dir < 4; dir++) {
		int32_t nx;
		int32_t ny;
		uint32_t next = 0;
		int32_t nlx = 0;
		int32_t nly = 0;
		int ni = 0;

		if (!outward_dir(s->side, lx, ly, dir))
			continue;
		nx = wrap_coord(wx + step_dx[dir], s->world);
		ny = wrap_coord(wy + step_dy[dir], s->world);
		if (split_cell(s, nx, ny, &next, &nlx, &nly) != 0)
			return -1;
		if (touch(s, next) != 0)
			return -1;
		if (s->leaf[next].kind == LEAF_PRESENT) {
			if (!cell_open(s, next, nlx, nly, nx, ny))
				continue;
			ni = (int)nly * (int)s->side + (int)nlx;
		} else if (perim_index(s->side, nlx, nly, &ni) != 0) {
			continue;
		}
		if (relax(s, next, ni, dist + 1) != 0)
			return -1;
	}
	return 0;
}

static int seed_ring(struct search *s, int32_t goal_x, int32_t goal_y)
{
	int32_t dy;
	int32_t dx;

	for (dy = -1; dy <= 1; dy++) {
		for (dx = -1; dx <= 1; dx++) {
			int32_t wx;
			int32_t wy;
			uint32_t leaf = 0;
			int32_t lx = 0;
			int32_t ly = 0;
			int index = 0;

			if (dx == 0 && dy == 0)
				continue;
			wx = wrap_coord(goal_x + dx, s->world);
			wy = wrap_coord(goal_y + dy, s->world);
			if (split_cell(s, wx, wy, &leaf, &lx, &ly) != 0)
				return -1;
			if (touch(s, leaf) != 0)
				return -1;
			if (s->leaf[leaf].kind == LEAF_PRESENT) {
				if (!cell_open(s, leaf, lx, ly, wx, wy))
					continue;
				index = (int)ly * (int)s->side + (int)lx;
			} else if (perim_index(s->side, lx, ly, &index) != 0) {
				continue;
			}
			if (relax(s, leaf, index, 0) != 0)
				return -1;
		}
	}
	return s->failed ? -1 : 0;
}

static int stored_dist(const struct search *s, uint32_t leaf, int32_t lx, int32_t ly, int32_t *out)
{
	int index = 0;

	if (leaf >= s->nleaves || s->leaf[leaf].kind == LEAF_NONE)
		return -1;
	if (local_index(s, leaf, lx, ly, &index) != 0)
		return -1;
	if (index < 0 || index >= s->leaf[leaf].n || s->leaf[leaf].dist[index] < 0)
		return -1;
	*out = s->leaf[leaf].dist[index];
	return 0;
}

/* Indices match north, west, south, east. Heading is the longer axis.
 * |line_x| >= |line_y| is east or west. Right of east is south, of west
 * is north, of north is east, of south is west. A tied candidate yields
 * to the right-hand cardinal, then the left, then the earlier scan.
 */
static int keep_right_replaces(int cand, int best, int32_t line_x, int32_t line_y)
{
	int32_t ax = line_x < 0 ? -line_x : line_x;
	int32_t ay = line_y < 0 ? -line_y : line_y;
	int right;
	int left;

	if (best < 0)
		return 1;
	if (ax == 0 && ay == 0)
		return 0;
	if (ax >= ay) {
		if (line_x >= 0) {
			right = 2;
			left = 0;
		} else {
			right = 0;
			left = 2;
		}
	} else if (line_y >= 0) {
		right = 3;
		left = 1;
	} else {
		right = 1;
		left = 3;
	}
	if (cand == right)
		return 1;
	if (best == right)
		return 0;
	if (cand == left)
		return 1;
	return 0;
}

static int pick_step(const struct search *s, int32_t goal_x, int32_t goal_y, int32_t body_dist,
		     uint16_t *action)
{
	int32_t line_x = wrap_delta(goal_x - s->body_x, s->world);
	int32_t line_y = wrap_delta(goal_y - s->body_y, s->world);
	int best = -1;
	int64_t best_cross = 0;
	int64_t best_span = 0;
	int dir;

	if (body_dist == 0)
		return 1;
	for (dir = 0; dir < 4; dir++) {
		int32_t nx = wrap_coord(s->body_x + step_dx[dir], s->world);
		int32_t ny = wrap_coord(s->body_y + step_dy[dir], s->world);
		uint32_t leaf = 0;
		int32_t lx = 0;
		int32_t ly = 0;
		int32_t dist = 0;
		int64_t cross;
		int64_t span;

		if (split_cell(s, nx, ny, &leaf, &lx, &ly) != 0)
			continue;
		if (stored_dist(s, leaf, lx, ly, &dist) != 0 || dist != body_dist - 1)
			continue;
		cross = (int64_t)line_x * step_dy[dir] - (int64_t)line_y * step_dx[dir];
		if (cross < 0)
			cross = -cross;
		span = step_dx[dir] != 0 ? (line_x < 0 ? -(int64_t)line_x : (int64_t)line_x)
					 : (line_y < 0 ? -(int64_t)line_y : (int64_t)line_y);
		if (best < 0 || cross < best_cross || (cross == best_cross && span < best_span) ||
		    (cross == best_cross && span == best_span &&
		     keep_right_replaces(dir, best, line_x, line_y))) {
			best = dir;
			best_cross = cross;
			best_span = span;
		}
	}
	if (best < 0)
		return 2;
	*action = step_act[best];
	return 0;
}

int world_step(const struct world_step_query *q, int32_t body_x, int32_t body_y, int32_t goal_x,
	       int32_t goal_y, uint16_t *action)
{
	struct search s;
	struct heap_item item;
	int32_t body_dist = 0;
	int found = 0;
	int rc = 2;
	uint64_t cells;

	if (q == NULL || action == NULL || q->leaf_present == NULL)
		return 2;
	if (q->side < 2 || q->wide <= 0 || q->wide > 64)
		return 2;
	if (q->side > 100000 / q->wide)
		return 2;
	if ((uint64_t)q->side * (uint64_t)q->side > 400000000ull)
		return 2;
	memset(&s, 0, sizeof s);
	s.q = q;
	s.side = q->side;
	s.wide = q->wide;
	s.world = q->side * q->wide;
	if (s.world <= 0)
		return 2;
	s.nleaves = (uint32_t)q->wide * (uint32_t)q->wide;
	cells = (uint64_t)s.nleaves * (uint64_t)q->side * (uint64_t)q->side;
	if (cells == 0 || cells > 4000000ull)
		return 2;
	s.push_cap = (uint32_t)(cells * 2u);
	body_x = wrap_coord(body_x, s.world);
	body_y = wrap_coord(body_y, s.world);
	goal_x = wrap_coord(goal_x, s.world);
	goal_y = wrap_coord(goal_y, s.world);
	if (chebyshev(body_x, body_y, goal_x, goal_y, s.world) <= 1)
		return 1;
	s.body_x = body_x;
	s.body_y = body_y;
	s.leaf = calloc(s.nleaves, sizeof *s.leaf);
	if (s.leaf == NULL)
		return 2;
	if (seed_ring(&s, goal_x, goal_y) != 0)
		goto out;
	while (heap_pop(&s, &item)) {
		struct leaf_mem *m;
		int32_t wx;
		int32_t wy;

		if (s.failed)
			break;
		if (item.leaf >= s.nleaves)
			continue;
		m = &s.leaf[item.leaf];
		if (item.index < 0 || item.index >= m->n)
			continue;
		if (m->done[item.index])
			continue;
		if (m->dist[item.index] != item.dist)
			continue;
		m->done[item.index] = 1;
		node_world(&s, item.leaf, item.index, &wx, &wy);
		if (wx == body_x && wy == body_y) {
			found = 1;
			body_dist = item.dist;
			break;
		}
		if (m->kind == LEAF_PRESENT) {
			if (spread_from(&s, wx, wy, item.dist) != 0)
				break;
		} else if (spread_absent(&s, item.leaf, item.index, item.dist) != 0) {
			break;
		}
	}
	if (!s.failed && found)
		rc = pick_step(&s, goal_x, goal_y, body_dist, action);
out:
	search_free(&s);
	return rc;
}
