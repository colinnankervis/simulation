/* Workers over the scaffold memfd and the queue slab.
 * generate returns a buffer. Only the flush thread writes a leaf file.
 * decide is pure. Cold start is not a decide() call.
 */

#include "scaffold.h"
#include "world_step.h"

#include "view/view.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

enum { DIR_N = 0, DIR_E = 1, DIR_S = 2, DIR_W = 3 };
enum { GEN_IDLE = 0, GEN_QUEUED = 1, GEN_BUSY = 2, GEN_READY = 3 };
enum { CROSS_EMPTY = 0, CROSS_HELD = 1, CROSS_READY = 2 };
enum { CROSS_BODY = 0, CROSS_CELL = 1, CROSS_RESTORE = 2, CROSS_ENTITY = 3 };
enum { ENT_APPLY = 1, ENT_FINISH = 2, ENT_UNDO = 3, ENT_FAIL = 4, ENT_REAP = 5 };

#define SIM_CROSS_CAP 64
#define SIM_ATTACH_CAP 32
#define SIM_CELL_CAP 32
#define SIM_MS 1000000ull

struct leaf_rt {
	void *world;
	uint64_t image_bytes;
	int present;
	int on_disk;
	uint32_t tick_commands;
	uint32_t tick_arrivals;
	uint32_t tick_edge[4];
};

struct cross_slot {
	int state;
	int kind;
	int session;
	int deny;
	uint32_t src;
	uint32_t dst;
	int32_t x;
	int32_t y;
	int32_t back_x;
	int32_t back_y;
	uint32_t src_owner;
	struct ruleset6_body body;
	struct proto_action action;
	struct ruleset6_body item;
	int ent_step;
	uint16_t result_code;
	int32_t undo_qty;
	uint64_t holder;
};

#define SIM_LEAF_ENTITIES 1024u

struct sim_entity_row {
	uint64_t id;
	uint32_t leaf;
};

struct sim_runtime {
	struct sim_fns fns;
	void (*admin)(const char *region, uint32_t current, uint32_t max_occ, void *ud);
	void *admin_ud;
	void (*note)(const char *line);
	struct proto_control_region *region;
	int flush_on;
	int stub;
	int scaffold_fd;
	int queue_fd;
	void *base;
	size_t base_bytes;
	struct proto_queue_slab *slab;
	size_t slab_bytes;
	struct proto_scaffold_leaf *dir;
	uint32_t stride;
	uint64_t seed;
	char store[PATH_MAX];
	struct leaf_rt leaf[SIM_LEAVES];
	int stop;
	int full;
	uint32_t owner_at_local[SIM_LEAVES];
	pthread_t worker[SIM_WORKERS];
	pthread_t generate_thr;
	pthread_t balancer_thr;
	pthread_t flush_thr;
	int workers_on;
	int generate_on;
	int balancer_on;
	int flush_started;
	int flush_exited;
	pthread_mutex_t mu;
	pthread_cond_t gen_cv;
	pthread_cond_t cross_cv;
	pthread_mutex_t flush_mu;
	pthread_cond_t flush_cv;
	pthread_mutex_t bal_mu;
	pthread_cond_t bal_cv;
	int gen_state[SIM_LEAVES];
	unsigned char *gen_buf[SIM_LEAVES];
	size_t gen_n[SIM_LEAVES];
	uint32_t gen_calls;
	struct cross_slot cross[SIM_CROSS_CAP];
	int release_on[SIM_LEAVES];
	uint32_t release_to[SIM_LEAVES];
	uint32_t incoming[SIM_WORKERS];
	uint8_t released_window[SIM_LEAVES];
	uint64_t sum_local[SIM_WORKERS];
	uint64_t sum_wait[SIM_WORKERS];
	uint32_t sum_commands[SIM_LEAVES];
	uint32_t sum_actors[SIM_LEAVES];
	uint32_t sum_arrivals[SIM_LEAVES];
	uint32_t sum_edge[SIM_LEAVES][4];
	uint32_t sum_face[SIM_LEAVES][4];
	uint8_t hold[SIM_LEAVES];
	unsigned char *flush_buf[SIM_LEAVES];
	size_t flush_n[SIM_LEAVES];
	int flush_pending[SIM_LEAVES];
	struct sim_attach_trace attach_log[SIM_ATTACH_CAP];
	uint32_t attach_n;
	struct sim_cell_trace cell_log[SIM_CELL_CAP];
	uint32_t cell_n;
	uint64_t pause_epoch;
	uint64_t pause_seen[SIM_WORKERS];
	uint32_t cursor[SIM_WORKERS];
	struct sim_entity_row entity[SIM_LEAVES * SIM_LEAF_ENTITIES];
	pthread_mutex_t entity_mu;
};

static __thread uint32_t tls_worker = 0xffffffffu;

static void say(struct sim_runtime *rt, const char *line)
{
	if (rt != NULL && rt->note != NULL)
		rt->note(line);
	else
		fprintf(stderr, "simulation: %s\n", line);
}

static uint64_t mono_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

static uint32_t step_leaf(uint32_t leaf, int dir)
{
	uint32_t lx = sim_leaf_lx(leaf);
	uint32_t ly = sim_leaf_ly(leaf);

	if (dir == DIR_N)
		ly = (ly + 1u) % SIM_WIDE;
	else if (dir == DIR_E)
		lx = (lx + 1u) % SIM_WIDE;
	else if (dir == DIR_S)
		ly = (ly + 3u) % SIM_WIDE;
	else
		lx = (lx + 3u) % SIM_WIDE;
	return sim_leaf_at(lx, ly);
}

static uint32_t leaf_weight(const struct sim_leaf_sample *s)
{
	return s->commands + s->actors + s->arrivals;
}

static uint64_t worker_busy(const struct sim_worker_sample *w)
{
	return w->local_ns + w->wait_ns;
}

static int set_connected(const uint8_t *in_set)
{
	uint8_t seen[SIM_LEAVES];
	uint32_t q[SIM_LEAVES];
	uint32_t qh = 0;
	uint32_t qt = 0;
	uint32_t start = SIM_LEAVES;
	uint32_t n = 0;
	uint32_t got = 0;
	uint32_t i;

	memset(seen, 0, sizeof seen);
	for (i = 0; i < SIM_LEAVES; i++) {
		if (!in_set[i])
			continue;
		n++;
		if (start == SIM_LEAVES)
			start = i;
	}
	if (n == 0)
		return 1;
	q[qt++] = start;
	seen[start] = 1;
	got = 1;
	while (qh < qt) {
		uint32_t u = q[qh++];
		int d;

		for (d = 0; d < 4; d++) {
			uint32_t v = step_leaf(u, d);

			if (!in_set[v] || seen[v])
				continue;
			seen[v] = 1;
			got++;
			q[qt++] = v;
		}
	}
	return got == n;
}

/* Each original component of the donor stays connected after the move.
 * An empty remainder is allowed only when the caller says so.
 */
static int remainder_ok(const uint32_t *owner, uint32_t donor, const uint8_t *moving,
			int allow_empty)
{
	uint8_t orig[SIM_LEAVES];
	uint8_t vis[SIM_LEAVES];
	uint32_t i;
	int any = 0;

	memset(orig, 0, sizeof orig);
	memset(vis, 0, sizeof vis);
	for (i = 0; i < SIM_LEAVES; i++) {
		if (owner[i] != donor)
			continue;
		orig[i] = 1;
		if (!moving[i])
			any = 1;
	}
	if (!any)
		return allow_empty;
	for (i = 0; i < SIM_LEAVES; i++) {
		uint8_t comp[SIM_LEAVES];
		uint8_t rest[SIM_LEAVES];
		uint32_t q[SIM_LEAVES];
		uint32_t qh = 0;
		uint32_t qt = 0;
		uint32_t j;
		int rest_n = 0;

		if (!orig[i] || vis[i])
			continue;
		memset(comp, 0, sizeof comp);
		q[qt++] = i;
		vis[i] = 1;
		comp[i] = 1;
		while (qh < qt) {
			uint32_t u = q[qh++];
			int d;

			for (d = 0; d < 4; d++) {
				uint32_t v = step_leaf(u, d);

				if (!orig[v] || vis[v])
					continue;
				vis[v] = 1;
				comp[v] = 1;
				q[qt++] = v;
			}
		}
		memset(rest, 0, sizeof rest);
		for (j = 0; j < SIM_LEAVES; j++) {
			if (comp[j] && !moving[j]) {
				rest[j] = 1;
				rest_n++;
			}
		}
		if (rest_n == 0)
			continue;
		if (!set_connected(rest))
			return 0;
	}
	return 1;
}

static int touches(const uint32_t *owner, uint32_t leaf, uint32_t recv)
{
	int d;

	for (d = 0; d < 4; d++) {
		if (owner[step_leaf(leaf, d)] == recv)
			return 1;
	}
	return 0;
}

static void branch_members(uint32_t branch, uint32_t out[4])
{
	uint32_t bx = branch % 2u;
	uint32_t by = branch / 2u;
	uint32_t ly;
	uint32_t lx;
	uint32_t n = 0;

	for (ly = by * 2u; ly < by * 2u + 2u; ly++) {
		for (lx = bx * 2u; lx < bx * 2u + 2u; lx++)
			out[n++] = ly * SIM_WIDE + lx;
	}
}

static uint32_t mask_weight(const struct sim_decide_in *in, const uint8_t *mask)
{
	uint32_t i;
	uint32_t w = 0;

	for (i = 0; i < SIM_LEAVES; i++) {
		if (mask[i])
			w += leaf_weight(&in->leaf[i]);
	}
	return w;
}

static uint32_t uf_find(uint32_t *parent, uint32_t x)
{
	while (parent[x] != x) {
		parent[x] = parent[parent[x]];
		x = parent[x];
	}
	return x;
}

static void uf_unite(uint32_t *parent, uint32_t a, uint32_t b)
{
	a = uf_find(parent, a);
	b = uf_find(parent, b);
	if (a == b)
		return;
	if (a < b)
		parent[b] = a;
	else
		parent[a] = b;
}

static uint32_t sat_add(uint32_t a, uint32_t b)
{
	if (a > UINT32_MAX - b)
		return UINT32_MAX;
	return a + b;
}

static uint32_t face_price(const struct sim_decide_in *in, uint32_t leaf, int dir)
{
	uint32_t nb = step_leaf(leaf, dir);
	int opp = (dir + 2) & 3;
	uint32_t cross;
	uint32_t rims;

	cross = sat_add(in->leaf[leaf].edge[dir], in->leaf[nb].edge[opp]);
	rims = sat_add(in->leaf[leaf].face[dir], in->leaf[nb].face[opp]);
	return sat_add(cross, rims);
}

static uint32_t face_rims(const struct sim_decide_in *in, uint32_t leaf, int dir)
{
	uint32_t nb = step_leaf(leaf, dir);
	int opp = (dir + 2) & 3;

	return sat_add(in->leaf[leaf].face[dir], in->leaf[nb].face[opp]);
}

/* An expensive face, or anyone standing on it, keeps the two leaves together. */
static int face_joins(const struct sim_decide_in *in, uint32_t leaf, int dir)
{
	return face_price(in, leaf, dir) >= 2u || face_rims(in, leaf, dir) > 0u;
}

static int frozen_leaf(const struct sim_decide_in *in, const uint8_t *moved, uint32_t leaf)
{
	return in->released[leaf] || in->release_waiting[leaf] || in->hold[leaf] > 0 || moved[leaf];
}

static int owns_worker(const uint32_t *owner, uint32_t worker)
{
	uint32_t i;

	for (i = 0; i < SIM_LEAVES; i++) {
		if (owner[i] == worker)
			return 1;
	}
	return 0;
}

static int branch_count(const uint8_t *done, const uint32_t *lab, uint32_t leaf, uint32_t seed)
{
	uint32_t members[4];
	uint32_t i;
	int n = 0;

	branch_members(sim_branch_of(leaf), members);
	for (i = 0; i < 4u; i++) {
		uint32_t m = members[i];

		if (done[m] && lab[m] == seed)
			n++;
	}
	return n;
}

static void color_targets(const struct sim_decide_in *in, const uint32_t *owner, uint32_t *target)
{
	uint32_t weight[SIM_LEAVES];
	uint8_t heavy[SIM_LEAVES];
	uint32_t crowd[SIM_LEAVES];
	uint32_t seed_at[SIM_LEAVES];
	uint32_t seed_w[SIM_LEAVES];
	uint32_t dist[SIM_LEAVES];
	uint32_t lab[SIM_LEAVES];
	uint8_t done[SIM_LEAVES];
	uint32_t comp[SIM_LEAVES];
	uint32_t i;
	int any_seed = 0;
	int busy = 0;
	uint32_t ncomp;

	for (i = 0; i < SIM_LEAVES; i++) {
		weight[i] = leaf_weight(&in->leaf[i]);
		heavy[i] = weight[i] >= 2u;
		crowd[i] = i;
		target[i] = 0;
	}
	for (i = 0; i < SIM_LEAVES; i++) {
		int d;

		if (!heavy[i])
			continue;
		for (d = DIR_N; d <= DIR_E; d++) {
			uint32_t nb = step_leaf(i, d);

			if (heavy[nb] && face_joins(in, i, d))
				uf_unite(crowd, i, nb);
		}
	}
	for (i = 0; i < SIM_LEAVES; i++) {
		seed_at[i] = SIM_LEAVES;
		seed_w[i] = 0;
	}
	for (i = 0; i < SIM_LEAVES; i++) {
		uint32_t root;

		if (!heavy[i])
			continue;
		root = uf_find(crowd, i);
		if (seed_at[root] == SIM_LEAVES || weight[i] > seed_w[root] ||
		    (weight[i] == seed_w[root] && i < seed_at[root])) {
			seed_at[root] = i;
			seed_w[root] = weight[i];
		}
	}
	for (i = 0; i < SIM_LEAVES; i++) {
		dist[i] = UINT32_MAX;
		lab[i] = SIM_LEAVES;
		done[i] = 0;
		if (heavy[i] && seed_at[uf_find(crowd, i)] == i) {
			dist[i] = 0;
			lab[i] = i;
			any_seed = 1;
		}
	}
	if (any_seed) {
		for (;;) {
			uint32_t u = SIM_LEAVES;
			int d;

			for (i = 0; i < SIM_LEAVES; i++) {
				if (done[i] || dist[i] == UINT32_MAX)
					continue;
				if (u == SIM_LEAVES || dist[i] < dist[u] || (dist[i] == dist[u] && i < u))
					u = i;
			}
			if (u == SIM_LEAVES)
				break;
			done[u] = 1;
			for (d = 0; d < 4; d++) {
				uint32_t v = step_leaf(u, d);
				uint32_t step;
				uint32_t nd;
				uint32_t ns;
				uint32_t os;

				if (done[v])
					continue;
				step = sat_add(face_price(in, u, d), 1u);
				if (dist[u] > UINT32_MAX - step)
					nd = UINT32_MAX;
				else
					nd = dist[u] + step;
				if (nd > dist[v])
					continue;
				ns = lab[u];
				os = lab[v];
				if (nd < dist[v] || os == SIM_LEAVES) {
					dist[v] = nd;
					lab[v] = ns;
					continue;
				}
				if (ns == os)
					continue;
				{
					int cn = branch_count(done, lab, v, ns);
					int co = branch_count(done, lab, v, os);

					if (cn > co || (cn == co && ns < os)) {
						dist[v] = nd;
						lab[v] = ns;
					}
				}
			}
		}
	}
	for (i = 0; i < SIM_LEAVES; i++)
		comp[i] = i;
	if (any_seed) {
		for (i = 0; i < SIM_LEAVES; i++) {
			int d;

			if (lab[i] != SIM_LEAVES)
				uf_unite(comp, i, lab[i]);
			for (d = DIR_N; d <= DIR_E; d++) {
				uint32_t nb = step_leaf(i, d);
				uint32_t price = face_price(in, i, d);

				if (face_joins(in, i, d))
					uf_unite(comp, i, nb);
				else if (price == 1u && face_rims(in, i, d) == 0u && owner[i] == owner[nb])
					uf_unite(comp, i, nb);
			}
		}
	}
	if (any_seed) {
		int guard;

		for (guard = 0; guard < (int)SIM_LEAVES; guard++) {
			uint32_t empty_root = SIM_LEAVES;
			uint32_t best_p = UINT32_MAX;
			uint32_t best_nb = SIM_LEAVES;
			uint32_t best_j = SIM_LEAVES;
			uint32_t j;

			for (i = 0; i < SIM_LEAVES; i++) {
				uint32_t root = uf_find(comp, i);
				uint32_t k;
				int has = 0;

				for (k = 0; k < SIM_LEAVES; k++) {
					if (uf_find(comp, k) == root && heavy[k])
						has = 1;
				}
				if (!has) {
					empty_root = root;
					break;
				}
			}
			if (empty_root == SIM_LEAVES)
				break;
			for (j = 0; j < SIM_LEAVES; j++) {
				int d;

				if (uf_find(comp, j) != empty_root)
					continue;
				for (d = 0; d < 4; d++) {
					uint32_t nb = step_leaf(j, d);
					uint32_t price;

					if (uf_find(comp, nb) == empty_root)
						continue;
					price = face_price(in, j, d);
					if (price < best_p || (price == best_p && nb < best_nb) ||
					    (price == best_p && nb == best_nb && j < best_j)) {
						best_p = price;
						best_nb = nb;
						best_j = j;
					}
				}
			}
			if (best_nb == SIM_LEAVES)
				break;
			uf_unite(comp, best_j, best_nb);
		}
	}
	ncomp = 0;
	{
		uint8_t seen[SIM_LEAVES];

		memset(seen, 0, sizeof seen);
		for (i = 0; i < SIM_LEAVES; i++) {
			uint32_t root = uf_find(comp, i);

			if (!seen[root]) {
				seen[root] = 1;
				ncomp++;
			}
			if (owner[i] < SIM_WORKERS && worker_busy(&in->worker[owner[i]]) >= SIM_MS)
				busy = 1;
		}
	}
	if (!any_seed || ncomp <= 1u || !busy) {
		for (i = 0; i < SIM_LEAVES; i++)
			target[i] = 0;
		return;
	}
	{
		uint8_t root_used[SIM_LEAVES];
		uint8_t worker_used[SIM_WORKERS];
		uint32_t root_worker[SIM_LEAVES];
		uint32_t free_w = 0;

		memset(root_used, 0, sizeof root_used);
		memset(worker_used, 0, sizeof worker_used);
		for (i = 0; i < SIM_LEAVES; i++)
			root_worker[i] = SIM_WORKERS;
		for (;;) {
			uint32_t best_r = SIM_LEAVES;
			uint32_t best_w = SIM_WORKERS;
			uint32_t best_ov = 0;
			int found = 0;
			uint32_t r;
			uint32_t w;

			for (r = 0; r < SIM_LEAVES; r++) {
				if (root_used[r])
					continue;
				if (uf_find(comp, r) != r)
					continue;
				for (w = 0; w < SIM_WORKERS; w++) {
					uint32_t ov = 0;

					if (worker_used[w])
						continue;
					for (i = 0; i < SIM_LEAVES; i++) {
						if (uf_find(comp, i) == r && owner[i] == w)
							ov++;
					}
					if (ov == 0)
						continue;
					if (!found || ov > best_ov || (ov == best_ov && w < best_w) ||
					    (ov == best_ov && w == best_w && r < best_r)) {
						found = 1;
						best_ov = ov;
						best_w = w;
						best_r = r;
					}
				}
			}
			if (!found)
				break;
			root_worker[best_r] = best_w;
			root_used[best_r] = 1;
			worker_used[best_w] = 1;
		}
		for (i = 0; i < SIM_LEAVES; i++) {
			if (uf_find(comp, i) != i)
				continue;
			if (root_used[i])
				continue;
			while (free_w < SIM_WORKERS && worker_used[free_w])
				free_w++;
			if (free_w >= SIM_WORKERS)
				break;
			root_worker[i] = free_w;
			root_used[i] = 1;
			worker_used[free_w] = 1;
		}
		for (i = 0; i < SIM_LEAVES; i++) {
			uint32_t root = uf_find(comp, i);
			uint32_t w = root_worker[root];

			target[i] = w < SIM_WORKERS ? w : 0u;
		}
	}
}

static int leaf_eligible(const uint32_t *owner, const uint32_t *target, uint32_t leaf, uint32_t donor,
			 uint32_t recv, int recv_owns)
{
	int d;
	uint32_t n_target = 0;
	uint32_t i;

	if (owner[leaf] != donor || target[leaf] != recv)
		return 0;
	if (recv_owns)
		return touches(owner, leaf, recv);
	for (i = 0; i < SIM_LEAVES; i++) {
		if (target[i] == recv)
			n_target++;
	}
	for (d = 0; d < 4; d++) {
		if (target[step_leaf(leaf, d)] != recv)
			return 1;
	}
	return n_target == 1u;
}

static int piece_for(const struct sim_decide_in *in, const uint32_t *owner, const uint32_t *target,
		     const uint8_t *moved, uint32_t donor, uint32_t recv, uint8_t *mask)
{
	uint8_t wanted[SIM_LEAVES];
	uint32_t i;
	int recv_owns;
	int have = 0;
	uint32_t best_w = 0;
	uint32_t best_leaf = SIM_LEAVES;

	memset(mask, 0, SIM_LEAVES);
	memset(wanted, 0, sizeof wanted);
	if (donor >= SIM_WORKERS || recv >= SIM_WORKERS || donor == recv || in->adopt_full[recv])
		return 0;
	recv_owns = owns_worker(owner, recv);
	for (i = 0; i < SIM_LEAVES; i++) {
		if (owner[i] == donor && target[i] == recv && !frozen_leaf(in, moved, i))
			wanted[i] = 1;
	}
	for (i = 0; i < 4u; i++) {
		uint32_t members[4];
		uint8_t branch[SIM_LEAVES];
		uint32_t k;
		uint32_t w;
		int ok = 1;
		int touch = 0;
		int frontier = 1;

		branch_members(i, members);
		memset(branch, 0, sizeof branch);
		for (k = 0; k < 4u; k++) {
			uint32_t leaf = members[k];

			if (!wanted[leaf])
				ok = 0;
			branch[leaf] = 1;
			if (recv_owns && touches(owner, leaf, recv))
				touch = 1;
			if (!leaf_eligible(owner, target, leaf, donor, recv, recv_owns))
				frontier = 0;
		}
		if (!ok)
			continue;
		if (recv_owns) {
			if (!touch)
				continue;
		} else if (!frontier) {
			continue;
		}
		if (!remainder_ok(owner, donor, branch, 1))
			continue;
		w = mask_weight(in, branch);
		if (!have || w > best_w || (w == best_w && members[0] < best_leaf)) {
			have = 1;
			best_w = w;
			best_leaf = members[0];
			memcpy(mask, branch, SIM_LEAVES);
		}
	}
	{
		uint8_t eligible[SIM_LEAVES];
		uint8_t seen[SIM_LEAVES];

		memset(eligible, 0, sizeof eligible);
		memset(seen, 0, sizeof seen);
		for (i = 0; i < SIM_LEAVES; i++) {
			if (wanted[i] && leaf_eligible(owner, target, i, donor, recv, recv_owns))
				eligible[i] = 1;
		}
		for (i = 0; i < SIM_LEAVES; i++) {
			uint8_t comp[SIM_LEAVES];
			uint32_t q[SIM_LEAVES];
			uint32_t qh = 0;
			uint32_t qt = 0;
			uint32_t w;
			uint32_t low;

			if (!eligible[i] || seen[i])
				continue;
			memset(comp, 0, sizeof comp);
			q[qt++] = i;
			seen[i] = 1;
			comp[i] = 1;
			low = i;
			while (qh < qt) {
				uint32_t u = q[qh++];
				int d;

				for (d = 0; d < 4; d++) {
					uint32_t v = step_leaf(u, d);

					if (!eligible[v] || seen[v])
						continue;
					seen[v] = 1;
					comp[v] = 1;
					if (v < low)
						low = v;
					q[qt++] = v;
				}
			}
			if (!remainder_ok(owner, donor, comp, 1))
				continue;
			w = mask_weight(in, comp);
			if (!have || w > best_w || (w == best_w && low < best_leaf)) {
				have = 1;
				best_w = w;
				best_leaf = low;
				memcpy(mask, comp, SIM_LEAVES);
			}
		}
	}
	return have;
}

static int push_moves(struct sim_decide_out *out, const uint8_t *mask, uint32_t from, uint32_t to)
{
	uint32_t i;

	for (i = 0; i < SIM_LEAVES; i++) {
		if (!mask[i])
			continue;
		if (out->n >= SIM_LEAVES)
			return -1;
		out->move[out->n].leaf = i;
		out->move[out->n].from_owner = from;
		out->move[out->n].to_owner = to;
		out->n++;
	}
	return 0;
}

int sim_decide(const struct sim_decide_in *in, struct sim_decide_out *out)
{
	uint32_t owner[SIM_LEAVES];
	uint32_t target[SIM_LEAVES];
	uint8_t moved[SIM_LEAVES];
	uint8_t best[SIM_LEAVES];
	uint32_t i;
	uint32_t donor;
	uint32_t recv;
	uint32_t best_w = 0;
	uint32_t best_from = SIM_WORKERS;
	uint32_t best_to = SIM_WORKERS;
	int have = 0;
	int any_local = 0;

	if (in == NULL || out == NULL)
		return -1;
	memset(out, 0, sizeof *out);
	if (in->paused) {
		out->skipped = 1;
		return 0;
	}
	for (i = 0; i < SIM_WORKERS; i++) {
		if (in->worker[i].local_ns >= SIM_MS)
			any_local = 1;
	}
	if (!any_local) {
		out->skipped = 1;
		return 0;
	}
	for (i = 0; i < SIM_LEAVES; i++)
		owner[i] = in->leaf[i].owner;
	color_targets(in, owner, target);
	memset(moved, 0, sizeof moved);
	memset(best, 0, sizeof best);
	for (donor = 0; donor < SIM_WORKERS; donor++) {
		for (recv = 0; recv < SIM_WORKERS; recv++) {
			uint8_t mask[SIM_LEAVES];
			uint32_t w;

			if (!piece_for(in, owner, target, moved, donor, recv, mask))
				continue;
			w = mask_weight(in, mask);
			if (!have || w > best_w || (w == best_w && recv < best_to) ||
			    (w == best_w && recv == best_to && donor < best_from)) {
				have = 1;
				best_w = w;
				best_from = donor;
				best_to = recv;
				memcpy(best, mask, SIM_LEAVES);
			}
		}
	}
	if (!have)
		return 0;
	if (push_moves(out, best, best_from, best_to) != 0)
		return -1;
	return 0;
}

static int map6_locate(void *state, uint64_t actor, int32_t *x, int32_t *y, uint64_t *object_id)
{
	struct proto_map6_chunk *chunk = state;
	struct proto_map_object *objs;
	uint32_t n;
	uint32_t i;

	if (chunk == NULL || chunk->magic != PROTO_MAP6_MAGIC || actor == 0)
		return -1;
	if (chunk->cell_count == 0 || chunk->cell_count > PROTO_MAP6_CELL_CAP)
		return -1;
	n = chunk->object_count;
	if (n > PROTO_MAP6_OBJECT_CAP)
		return -1;
	objs = (struct proto_map_object *)((unsigned char *)chunk + sizeof *chunk +
					   (size_t)chunk->cell_count * sizeof(struct proto_map6_cell));
	for (i = 0; i < n; i++) {
		if (objs[i].actor_id != actor)
			continue;
		if ((objs[i].flags & PROTO_OBJECT_CARRIED) != 0)
			continue;
		*x = objs[i].x;
		*y = objs[i].y;
		*object_id = objs[i].object_id;
		return 0;
	}
	return -1;
}

static uint32_t map6_actors(void *state)
{
	struct proto_map6_chunk *chunk = state;
	struct proto_map_object *objs;
	uint32_t n;
	uint32_t i;
	uint32_t count = 0;

	if (chunk == NULL || chunk->magic != PROTO_MAP6_MAGIC)
		return 0;
	if (chunk->cell_count == 0 || chunk->cell_count > PROTO_MAP6_CELL_CAP)
		return 0;
	n = chunk->object_count;
	if (n > PROTO_MAP6_OBJECT_CAP)
		n = PROTO_MAP6_OBJECT_CAP;
	objs = (struct proto_map_object *)((unsigned char *)chunk + sizeof *chunk +
					   (size_t)chunk->cell_count * sizeof(struct proto_map6_cell));
	for (i = 0; i < n; i++) {
		if (objs[i].actor_id == 0)
			continue;
		if ((objs[i].flags & PROTO_OBJECT_CARRIED) != 0)
			continue;
		count++;
	}
	return count;
}

static int locate_actor(struct sim_runtime *rt, void *world, uint64_t actor, int32_t *x, int32_t *y,
			uint64_t *object_id)
{
	if (actor == 0 || world == NULL)
		return -1;
	if (rt->fns.locate != NULL)
		return rt->fns.locate(world, actor, x, y, object_id);
	return map6_locate(world, actor, x, y, object_id);
}

static uint32_t count_actors(struct sim_runtime *rt, void *world)
{
	if (world == NULL)
		return 0;
	if (rt->fns.actors != NULL)
		return rt->fns.actors(world);
	if (rt->fns.locate != NULL)
		return 0;
	return map6_actors(world);
}

static int write_full(int fd, const void *buf, size_t n)
{
	const unsigned char *p = buf;

	while (n > 0) {
		ssize_t wrote = write(fd, p, n);

		if (wrote < 0) {
			if (errno == EINTR)
				continue;
			return -1;
		}
		if (wrote == 0) {
			errno = EIO;
			return -1;
		}
		p += (size_t)wrote;
		n -= (size_t)wrote;
	}
	return 0;
}

static int fsync_parent(const char *path)
{
	char dir[PATH_MAX];
	const char *slash;
	int fd;

	slash = strrchr(path, '/');
	if (slash == NULL)
		fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	else if (slash == path)
		fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	else {
		size_t n = (size_t)(slash - path);

		if (n >= sizeof dir)
			return -1;
		memcpy(dir, path, n);
		dir[n] = '\0';
		fd = open(dir, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	}
	if (fd < 0)
		return -1;
	if (fsync(fd) != 0) {
		close(fd);
		return -1;
	}
	close(fd);
	return 0;
}

static int ensure_leaf_dir(const char *store)
{
	char path[PATH_MAX];
	int n;

	n = snprintf(path, sizeof path, "%s/leaf", store);
	if (n < 0 || (size_t)n >= sizeof path)
		return -1;
	if (mkdir(path, 0755) != 0 && errno != EEXIST)
		return -1;
	return 0;
}

static int write_store(const char *path, const unsigned char *bytes, size_t n)
{
	char tmp[PATH_MAX];
	int fd;
	int nw;

	nw = snprintf(tmp, sizeof tmp, "%s.tmp", path);
	if (nw < 0 || (size_t)nw >= sizeof tmp)
		return -1;
	fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	if (write_full(fd, bytes, n) != 0 || fsync(fd) != 0) {
		close(fd);
		unlink(tmp);
		return -1;
	}
	if (close(fd) != 0) {
		unlink(tmp);
		return -1;
	}
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		return -1;
	}
	if (fsync_parent(path) != 0)
		return -1;
	return 0;
}

static void queue_flush(struct sim_runtime *rt, uint32_t index, unsigned char *bytes, size_t n)
{
	if (bytes == NULL)
		return;
	if (!rt->flush_on) {
		free(bytes);
		return;
	}
	pthread_mutex_lock(&rt->flush_mu);
	if (rt->stop) {
		pthread_mutex_unlock(&rt->flush_mu);
		free(bytes);
		if (rt->fns.save_result != NULL)
			rt->fns.save_result(0);
		return;
	}
	free(rt->flush_buf[index]);
	rt->flush_buf[index] = bytes;
	rt->flush_n[index] = n;
	rt->flush_pending[index] = 1;
	pthread_cond_signal(&rt->flush_cv);
	pthread_mutex_unlock(&rt->flush_mu);
}

static void wake_worker(struct sim_runtime *rt, uint32_t worker);

static void note_pause(struct sim_runtime *rt, void *world)
{
	struct proto_map6_chunk *chunk = world;
	uint32_t bit = 0;

	if (rt->region == NULL || chunk == NULL || chunk->magic != PROTO_MAP6_MAGIC)
		return;
	if ((chunk->flags & PROTO_MAP_PAUSED) != 0)
		bit = 1u;
	if (__atomic_load_n(&rt->region->paused, __ATOMIC_RELAXED) == bit) {
		__atomic_store_n(&rt->region->paused, bit, __ATOMIC_RELEASE);
		return;
	}
	__atomic_store_n(&rt->region->paused, bit, __ATOMIC_RELEASE);
	__atomic_fetch_add(&rt->pause_epoch, 1u, __ATOMIC_RELEASE);
	{
		uint32_t worker;

		for (worker = 0; worker < SIM_WORKERS; worker++)
			wake_worker(rt, worker);
	}
}

static void publish_world(struct sim_runtime *rt, uint32_t index)
{
	struct leaf_rt *leaf = &rt->leaf[index];
	struct proto_scaffold_leaf *dir = &rt->dir[index];
	uint32_t seq;
	uint32_t slot;
	void *dst;

	if (rt->stub || leaf->world == NULL || leaf->image_bytes == 0)
		return;
	if (leaf->image_bytes > rt->stride)
		return;
	seq = __atomic_load_n(&dir->sequence, __ATOMIC_RELAXED);
	slot = (dir->front + 1u) % PROTO_SCAFFOLD_COPIES;
	__atomic_store_n(&dir->sequence, seq + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	dst = proto_scaffold_image(rt->base, index, slot);
	memcpy(dst, leaf->world, (size_t)leaf->image_bytes);
	dir->front = slot;
	dir->present = 1;
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&dir->sequence, seq + 2u, __ATOMIC_RELEASE);
}

static void maybe_flush(struct sim_runtime *rt, uint32_t index)
{
	unsigned char *bytes = NULL;
	size_t n = 0;
	void *world = rt->leaf[index].world;

	if (!rt->flush_on || world == NULL || rt->fns.save == NULL)
		return;
	if (rt->fns.save(world, &bytes, &n) != 0) {
		say(rt, "store copy failed");
		if (rt->fns.save_result != NULL)
			rt->fns.save_result(0);
		return;
	}
	if (bytes == NULL)
		return;
	queue_flush(rt, index, bytes, n);
}

static void close_leaf(struct sim_runtime *rt, uint32_t index)
{
	struct proto_action end;
	void *world = rt->leaf[index].world;

	if (world == NULL || rt->fns.apply == NULL)
		return;
	if (rt->full && rt->fns.use != NULL && rt->fns.request_full != NULL) {
		rt->fns.use(world);
		rt->fns.request_full();
	}
	memset(&end, 0, sizeof end);
	rt->fns.apply(world, &end);
	note_pause(rt, world);
	publish_world(rt, index);
	maybe_flush(rt, index);
}

static void admin_leaf(struct sim_runtime *rt, uint32_t index, uint32_t current, uint32_t max_occ)
{
	char region[32];

	if (rt->admin == NULL)
		return;
	snprintf(region, sizeof region, "leaf-%u", index);
	rt->admin(region, current, max_occ, rt->admin_ud);
}

static void copy_border(const struct sim_runtime *rt, uint32_t leaf, int which, uint8_t *out)
{
	uint32_t lx = sim_leaf_lx(leaf);
	uint32_t ly = sim_leaf_ly(leaf);
	uint32_t nb;
	const uint8_t *p;
	uint32_t i;

	if (which == DIR_N)
		nb = sim_leaf_at(lx, (ly + 1u) % SIM_WIDE);
	else if (which == DIR_S)
		nb = sim_leaf_at(lx, (ly + 3u) % SIM_WIDE);
	else if (which == DIR_E)
		nb = sim_leaf_at((lx + 1u) % SIM_WIDE, ly);
	else
		nb = sim_leaf_at((lx + 3u) % SIM_WIDE, ly);
	p = rt->dir[nb].preview;
	if (which == DIR_N)
		memcpy(out, p + 0, 10);
	else if (which == DIR_S)
		memcpy(out, p + 90, 10);
	else if (which == DIR_E) {
		for (i = 0; i < 10u; i++)
			out[i] = p[i * 10u];
	} else {
		for (i = 0; i < 10u; i++)
			out[i] = p[i * 10u + 9u];
	}
}

static uint32_t leaf_owner(const struct sim_runtime *rt, uint32_t index)
{
	return __atomic_load_n(&rt->dir[index].owner, __ATOMIC_ACQUIRE);
}

static void wake_worker(struct sim_runtime *rt, uint32_t worker)
{
	if (worker >= SIM_WORKERS || rt->slab == NULL)
		return;
	pthread_mutex_lock(&rt->slab->wake[worker].mu);
	pthread_cond_signal(&rt->slab->wake[worker].cv);
	pthread_mutex_unlock(&rt->slab->wake[worker].mu);
}

static void post_generate(struct sim_runtime *rt, uint32_t index)
{
	if (rt->stub || rt->fns.generate == NULL || index >= SIM_LEAVES)
		return;
	if (rt->leaf[index].present || rt->leaf[index].on_disk)
		return;
	pthread_mutex_lock(&rt->mu);
	if (rt->leaf[index].present || rt->leaf[index].on_disk || rt->gen_state[index] != GEN_IDLE) {
		pthread_mutex_unlock(&rt->mu);
		return;
	}
	rt->gen_state[index] = GEN_QUEUED;
	pthread_cond_signal(&rt->gen_cv);
	pthread_mutex_unlock(&rt->mu);
	wake_worker(rt, leaf_owner(rt, index));
}

/* Leaves the 9×9 can sample from local (x, y). A corner posts the
 * diagonal with the two edges. The interior posts nothing.
 */
static void post_reach(struct sim_runtime *rt, uint32_t leaf, int32_t x, int32_t y)
{
	uint32_t lx;
	uint32_t ly;
	uint32_t west_lx;
	uint32_t east_lx;
	uint32_t south_ly;
	uint32_t north_ly;
	int west;
	int east;
	int south;
	int north;

	if (leaf >= SIM_LEAVES)
		return;
	lx = sim_leaf_lx(leaf);
	ly = sim_leaf_ly(leaf);
	west = x < (int32_t)PROTO_VIEW6_CENTER;
	east = x + (int32_t)PROTO_VIEW6_CENTER >= SIM_SIDE;
	south = y < (int32_t)PROTO_VIEW6_CENTER;
	north = y + (int32_t)PROTO_VIEW6_CENTER >= SIM_SIDE;
	west_lx = (lx + SIM_WIDE - 1u) % SIM_WIDE;
	east_lx = (lx + 1u) % SIM_WIDE;
	south_ly = (ly + SIM_WIDE - 1u) % SIM_WIDE;
	north_ly = (ly + 1u) % SIM_WIDE;
	if (west)
		post_generate(rt, sim_leaf_at(west_lx, ly));
	if (east)
		post_generate(rt, sim_leaf_at(east_lx, ly));
	if (south)
		post_generate(rt, sim_leaf_at(lx, south_ly));
	if (north)
		post_generate(rt, sim_leaf_at(lx, north_ly));
	if (west && south)
		post_generate(rt, sim_leaf_at(west_lx, south_ly));
	if (west && north)
		post_generate(rt, sim_leaf_at(west_lx, north_ly));
	if (east && south)
		post_generate(rt, sim_leaf_at(east_lx, south_ly));
	if (east && north)
		post_generate(rt, sim_leaf_at(east_lx, north_ly));
}

static int entity_has(const uint64_t *ids, uint32_t n, uint64_t id)
{
	uint32_t i;

	for (i = 0; i < n; i++) {
		if (ids[i] == id)
			return 1;
	}
	return 0;
}

/* Replace this leaf's rows with the ids on its world. An id already
 * recorded on another leaf moves here.
 */
static void refresh_entities(struct sim_runtime *rt, uint32_t leaf)
{
	uint64_t ids[SIM_LEAF_ENTITIES];
	uint32_t n = 0;
	uint32_t i;
	uint32_t rows;
	void *world;

	if (rt == NULL || leaf >= SIM_LEAVES || rt->fns.entity_ids == NULL)
		return;
	world = rt->leaf[leaf].world;
	if (world == NULL)
		return;
	if (rt->fns.entity_ids(world, ids, SIM_LEAF_ENTITIES, &n) != 0)
		return;
	rows = SIM_LEAVES * SIM_LEAF_ENTITIES;
	pthread_mutex_lock(&rt->entity_mu);
	for (i = 0; i < rows; i++) {
		if (rt->entity[i].id == 0 || rt->entity[i].leaf != leaf)
			continue;
		if (!entity_has(ids, n, rt->entity[i].id))
			rt->entity[i].id = 0;
	}
	for (i = 0; i < n; i++) {
		uint32_t k;
		uint32_t free_at = rows;
		int found = 0;

		if (ids[i] == 0)
			continue;
		for (k = 0; k < rows; k++) {
			if (rt->entity[k].id == ids[i]) {
				rt->entity[k].leaf = leaf;
				found = 1;
				break;
			}
			if (free_at == rows && rt->entity[k].id == 0)
				free_at = k;
		}
		if (!found && free_at < rows) {
			rt->entity[free_at].id = ids[i];
			rt->entity[free_at].leaf = leaf;
		}
	}
	pthread_mutex_unlock(&rt->entity_mu);
}

static int install_ready(struct sim_runtime *rt, uint32_t index)
{
	unsigned char *buf = NULL;
	size_t n = 0;
	void *state = NULL;
	uint64_t nbytes = 0;
	int ready = 0;

	pthread_mutex_lock(&rt->mu);
	if (rt->gen_state[index] == GEN_READY) {
		buf = rt->gen_buf[index];
		n = rt->gen_n[index];
		rt->gen_buf[index] = NULL;
		rt->gen_n[index] = 0;
		rt->gen_state[index] = GEN_IDLE;
		ready = 1;
	}
	pthread_mutex_unlock(&rt->mu);
	if (!ready)
		return 0;
	if (buf == NULL || rt->fns.load_mem == NULL ||
	    rt->fns.load_mem(buf, n, &state, &nbytes) != 0) {
		free(buf);
		say(rt, "generate install failed");
		return -1;
	}
	rt->leaf[index].world = state;
	rt->leaf[index].image_bytes = nbytes;
	rt->leaf[index].present = 1;
	refresh_entities(rt, index);
	publish_world(rt, index);
	__atomic_store_n(&rt->dir[index].present, 1u, __ATOMIC_RELEASE);
	if (rt->flush_on)
		queue_flush(rt, index, buf, n);
	else
		free(buf);
	admin_leaf(rt, index, 0, 1);
	return 1;
}

static int wait_present(struct sim_runtime *rt, uint32_t index, uint64_t *waited)
{
	uint64_t t0 = mono_ns();
	int spins = 0;

	for (;;) {
		if (__atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE))
			return -1;
		if (rt->leaf[index].present || __atomic_load_n(&rt->dir[index].present, __ATOMIC_ACQUIRE))
			break;
		if (install_ready(rt, index) > 0)
			break;
		pthread_mutex_lock(&rt->mu);
		if (!rt->leaf[index].present && rt->gen_state[index] == GEN_IDLE && spins < 3) {
			rt->gen_state[index] = GEN_QUEUED;
			pthread_cond_signal(&rt->gen_cv);
			spins++;
		}
		if (!rt->leaf[index].present && rt->gen_state[index] != GEN_READY &&
		    !__atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE)) {
			struct timespec ts;

			clock_gettime(CLOCK_REALTIME, &ts);
			ts.tv_nsec += 200000000L;
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			pthread_cond_timedwait(&rt->gen_cv, &rt->mu, &ts);
		}
		pthread_mutex_unlock(&rt->mu);
		if (spins >= 3 && !rt->leaf[index].present && rt->gen_state[index] == GEN_IDLE)
			return -1;
	}
	if (waited != NULL)
		*waited += mono_ns() - t0;
	return rt->leaf[index].present ? 0 : -1;
}

static int push_slot(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *slot)
{
	struct proto_leaf_queue *lq;
	struct proto_action_queue *q;
	uint32_t used;

	if (rt->slab == NULL || leaf >= SIM_LEAVES || slot == NULL)
		return -1;
	lq = &rt->slab->leaf[leaf];
	q = &lq->queue;
	if (pthread_mutex_lock(&lq->mu) != 0)
		return -1;
	used = q->write_index - q->read_index;
	if (used >= PROTO_QUEUE_CAP) {
		pthread_mutex_unlock(&lq->mu);
		return -1;
	}
	q->slot[q->write_index % PROTO_QUEUE_CAP] = *slot;
	q->write_index++;
	if (used + 1u > q->max_occupancy)
		q->max_occupancy = used + 1u;
	pthread_mutex_unlock(&lq->mu);
	wake_worker(rt, leaf_owner(rt, leaf));
	return 0;
}

/* A player matches enter.actor_id. A unit matches an actor id
 * communication recorded on this session. session_id is the latest
 * unit mind. slot[0..PROTO_ACTOR_CAP) holds each living unit mind.
 * Those slots are not commands, and write_index stays 0.
 */
static int find_session(struct sim_runtime *rt, uint64_t actor)
{
	uint32_t i;

	if (rt->region == NULL || actor == 0)
		return -1;
	for (i = 0; i < PROTO_CONTROL_REGION_SESSION_CAP; i++) {
		struct proto_control_session *session = &rt->region->session[i];
		int match = 0;
		uint32_t k;

		if (pthread_mutex_lock(&session->mu) != 0)
			continue;
		if (session->enter.actor_id != 0 && session->enter.actor_id == actor)
			match = 1;
		if (session->queue.session_id != 0 && session->queue.session_id == actor)
			match = 1;
		for (k = 0; !match && k < PROTO_ACTOR_CAP; k++) {
			if (session->queue.slot[k].actor_id == actor)
				match = 1;
		}
		pthread_mutex_unlock(&session->mu);
		if (match)
			return (int)i;
	}
	return -1;
}

static int needs_body(uint16_t action)
{
	if (action == (uint16_t)PROTO_ACTION_ENTER || action == (uint16_t)PROTO_ACTION_CLAIM ||
	    action == (uint16_t)PROTO_ACTION_TRACE_MODE ||
	    action == (uint16_t)PROTO_ACTION_TRACE_TARGET)
		return 0;
	return 1;
}

static int step_out(uint16_t action, int32_t x, int32_t y, uint32_t leaf, int32_t *nx, int32_t *ny,
		    uint32_t *dst)
{
	uint32_t lx = sim_leaf_lx(leaf);
	uint32_t ly = sim_leaf_ly(leaf);

	*nx = x;
	*ny = y;
	*dst = leaf;
	if (action == (uint16_t)PROTO_ACTION_A && x == 0) {
		*nx = SIM_SIDE - 1;
		*dst = sim_leaf_at((lx + SIM_WIDE - 1u) % SIM_WIDE, ly);
		return 1;
	}
	if (action == (uint16_t)PROTO_ACTION_D && x == SIM_SIDE - 1) {
		*nx = 0;
		*dst = sim_leaf_at((lx + 1u) % SIM_WIDE, ly);
		return 1;
	}
	if (action == (uint16_t)PROTO_ACTION_S && y == 0) {
		*ny = SIM_SIDE - 1;
		*dst = sim_leaf_at(lx, (ly + SIM_WIDE - 1u) % SIM_WIDE);
		return 1;
	}
	if (action == (uint16_t)PROTO_ACTION_W && y == SIM_SIDE - 1) {
		*ny = 0;
		*dst = sim_leaf_at(lx, (ly + 1u) % SIM_WIDE);
		return 1;
	}
	if (action == (uint16_t)PROTO_ACTION_W)
		*ny = y + 1;
	else if (action == (uint16_t)PROTO_ACTION_S)
		*ny = y - 1;
	else if (action == (uint16_t)PROTO_ACTION_A)
		*nx = x - 1;
	else if (action == (uint16_t)PROTO_ACTION_D)
		*nx = x + 1;
	else
		return 0;
	return 0;
}

static int is_step(uint16_t action)
{
	return action == (uint16_t)PROTO_ACTION_W || action == (uint16_t)PROTO_ACTION_A ||
	       action == (uint16_t)PROTO_ACTION_S || action == (uint16_t)PROTO_ACTION_D;
}

static void log_attach(struct sim_runtime *rt, uint32_t src, uint32_t dst, int during_local,
		       uint32_t src_phase)
{
	struct sim_attach_trace *row;

	pthread_mutex_lock(&rt->mu);
	if (rt->attach_n < SIM_ATTACH_CAP) {
		row = &rt->attach_log[rt->attach_n++];
		row->src = src;
		row->dst = dst;
		row->src_phase = src_phase;
		row->during_local = during_local ? 1u : 0u;
		row->worker = tls_worker;
	}
	pthread_mutex_unlock(&rt->mu);
}

static int arrival_dir(uint32_t src, uint32_t dst)
{
	int dx = (int)sim_leaf_lx(dst) - (int)sim_leaf_lx(src);
	int dy = (int)sim_leaf_ly(dst) - (int)sim_leaf_ly(src);

	if (dx == 3)
		dx = -1;
	if (dx == -3)
		dx = 1;
	if (dy == 3)
		dy = -1;
	if (dy == -3)
		dy = 1;
	if (dx == 1)
		return DIR_W;
	if (dx == -1)
		return DIR_E;
	if (dy == 1)
		return DIR_S;
	if (dy == -1)
		return DIR_N;
	return -1;
}

/* The table owns the pool after a successful copy. The caller must
 * not release it. A failed hold leaves the pool with the caller.
 */
static void disown_body(struct ruleset6_body *body)
{
	if (body == NULL)
		return;
	body->node = NULL;
	body->node_n = 0;
}

static int hold_cross(struct sim_runtime *rt, uint32_t src, uint32_t dst, int32_t x, int32_t y,
		      int32_t back_x, int32_t back_y, uint32_t src_owner, struct ruleset6_body *body)
{
	uint32_t i;

	pthread_mutex_lock(&rt->mu);
	for (i = 0; i < SIM_CROSS_CAP; i++) {
		if (rt->cross[i].state != CROSS_EMPTY)
			continue;
		memset(&rt->cross[i], 0, sizeof rt->cross[i]);
		rt->cross[i].state = CROSS_HELD;
		rt->cross[i].src = src;
		rt->cross[i].dst = dst;
		rt->cross[i].x = x;
		rt->cross[i].y = y;
		rt->cross[i].back_x = back_x;
		rt->cross[i].back_y = back_y;
		rt->cross[i].src_owner = src_owner;
		rt->cross[i].body = *body;
		disown_body(body);
		pthread_mutex_unlock(&rt->mu);
		return 0;
	}
	pthread_mutex_unlock(&rt->mu);
	say(rt, "crossing table full");
	return -1;
}

static void mark_crosses_ready(struct sim_runtime *rt, const uint32_t *snap, uint32_t nsnap)
{
	uint32_t i;
	uint32_t c;

	pthread_mutex_lock(&rt->mu);
	for (i = 0; i < nsnap; i++)
		__atomic_store_n(&rt->dir[snap[i]].phase, 1u, __ATOMIC_RELEASE);
	for (c = 0; c < SIM_CROSS_CAP; c++) {
		int mine = 0;

		if (rt->cross[c].state != CROSS_HELD)
			continue;
		for (i = 0; i < nsnap; i++) {
			if (snap[i] == rt->cross[c].src)
				mine = 1;
		}
		if (!mine)
			continue;
		rt->cross[c].state = CROSS_READY;
		wake_worker(rt, leaf_owner(rt, rt->cross[c].dst));
	}
	pthread_cond_broadcast(&rt->cross_cv);
	pthread_mutex_unlock(&rt->mu);
}

static int do_attach(struct sim_runtime *rt, uint32_t src, uint32_t dst, int32_t x, int32_t y,
		     int32_t back_x, int32_t back_y, struct ruleset6_body *body, int during_local,
		     uint32_t src_owner, uint32_t src_phase)
{
	struct ruleset6_body land;
	int dir;
	int ok;

	if (body == NULL)
		return -1;
	if (!rt->leaf[dst].present) {
		post_generate(rt, dst);
		if (wait_present(rt, dst, NULL) != 0) {
			ruleset6_cross_clear(rt->leaf[src].world);
			ruleset6_body_release(body);
			return -1;
		}
	}
	log_attach(rt, src, dst, during_local, src_phase);
	land = *body;
	land.agent_version = ruleset6_cross_post(body);
	if (rt->fns.use != NULL)
		rt->fns.use(rt->leaf[dst].world);
	ok = rt->fns.attach(rt->leaf[dst].world, &land, x, y);
	if (ok != 0) {
		say(rt, "attach failed");
		if (rt->leaf[src].world != NULL && rt->fns.attach != NULL) {
			if (rt->fns.use != NULL)
				rt->fns.use(rt->leaf[src].world);
			if (rt->fns.attach(rt->leaf[src].world, body, back_x, back_y) == 0) {
				refresh_entities(rt, src);
				close_leaf(rt, src);
			}
		}
		ruleset6_cross_clear(rt->leaf[src].world);
		ruleset6_body_release(body);
		return -1;
	}
	dir = arrival_dir(src, dst);
	if (src_owner != leaf_owner(rt, dst)) {
		rt->leaf[dst].tick_arrivals++;
		if (dir >= 0)
			rt->leaf[dst].tick_edge[dir]++;
	}
	post_reach(rt, dst, x, y);
	close_leaf(rt, dst);
	refresh_entities(rt, dst);
	ruleset6_body_release(body);
	return 0;
}

static int names_cell(uint16_t action)
{
	return action == (uint16_t)PROTO_ACTION_KICK || action == (uint16_t)PROTO_ACTION_DESTROY ||
	       action == (uint16_t)PROTO_ACTION_CREATE ||
	       action == (uint16_t)PROTO_ACTION_MODIFY_TERRAIN ||
	       action == (uint16_t)PROTO_ACTION_DROP || action == (uint16_t)PROTO_ACTION_SPAWNUNIT ||
	       action == (uint16_t)PROTO_ACTION_SCAN || action == (uint16_t)PROTO_ACTION_DEATH;
}

static int32_t wrap_axis(int32_t v, int32_t world)
{
	if (world <= 0)
		return v;
	v %= world;
	if (v < 0)
		v += world;
	return v;
}

static int32_t torus_span(int32_t a, int32_t b, int32_t world)
{
	int32_t d = a - b;

	if (d < 0)
		d = -d;
	if (world > 0 && world - d < d)
		d = world - d;
	return d;
}

static int split_world(const struct sim_runtime *rt, int32_t x, int32_t y, uint32_t *leaf,
		       int32_t *local_x, int32_t *local_y, int32_t *world_out)
{
	const struct proto_scaffold_mem_hdr *hdr = rt->base;
	int32_t side;
	int32_t wide;
	int32_t world;
	int32_t wx;
	int32_t wy;
	int32_t ix;
	int32_t iy;

	if (hdr == NULL || hdr->side == 0 || hdr->leaves_wide == 0)
		return -1;
	side = (int32_t)hdr->side;
	wide = (int32_t)hdr->leaves_wide;
	world = side * wide;
	if (world <= 0)
		return -1;
	wx = wrap_axis(x, world);
	wy = wrap_axis(y, world);
	ix = wx / side;
	iy = wy / side;
	if (ix < 0 || iy < 0 || ix >= wide || iy >= wide)
		return -1;
	*leaf = (uint32_t)iy * (uint32_t)wide + (uint32_t)ix;
	if (*leaf >= SIM_LEAVES)
		return -1;
	*local_x = wx - ix * side;
	*local_y = wy - iy * side;
	if (world_out != NULL)
		*world_out = world;
	return 0;
}

static void log_cell(struct sim_runtime *rt, uint32_t src, uint32_t dst, int during_local)
{
	struct sim_cell_trace *row;

	pthread_mutex_lock(&rt->mu);
	if (rt->cell_n < SIM_CELL_CAP) {
		row = &rt->cell_log[rt->cell_n++];
		row->src = src;
		row->dst = dst;
		row->during_local = during_local ? 1u : 0u;
		row->worker = tls_worker;
	}
	pthread_mutex_unlock(&rt->mu);
}

static void copy_scan(struct sim_runtime *rt, int session)
{
	struct proto_scan_text scan;
	struct proto_control_session *s;

	if (session < 0 || rt->fns.take_scan == NULL || rt->region == NULL)
		return;
	if ((uint32_t)session >= PROTO_CONTROL_REGION_SESSION_CAP)
		return;
	memset(&scan, 0, sizeof scan);
	rt->fns.take_scan(&scan);
	s = &rt->region->session[session];
	if (pthread_mutex_lock(&s->mu) == 0) {
		s->scan = scan;
		pthread_mutex_unlock(&s->mu);
	}
}

static int hold_cell(struct sim_runtime *rt, uint32_t src, uint32_t dst, int session,
		     const struct proto_action *action, struct ruleset6_body *item)
{
	uint32_t i;

	pthread_mutex_lock(&rt->mu);
	for (i = 0; i < SIM_CROSS_CAP; i++) {
		if (rt->cross[i].state != CROSS_EMPTY)
			continue;
		memset(&rt->cross[i], 0, sizeof rt->cross[i]);
		rt->cross[i].state = CROSS_HELD;
		rt->cross[i].kind = CROSS_CELL;
		rt->cross[i].session = session;
		rt->cross[i].src = src;
		rt->cross[i].dst = dst;
		rt->cross[i].src_owner = leaf_owner(rt, src);
		rt->cross[i].action = *action;
		if (item != NULL) {
			rt->cross[i].item = *item;
			disown_body(item);
		}
		pthread_mutex_unlock(&rt->mu);
		return 0;
	}
	pthread_mutex_unlock(&rt->mu);
	say(rt, "crossing table full");
	return -1;
}

static int hold_restore(struct sim_runtime *rt, uint32_t src, const struct proto_action *action,
			struct ruleset6_body *item, int deny)
{
	uint32_t i;
	uint32_t owner;

	owner = leaf_owner(rt, src);
	pthread_mutex_lock(&rt->mu);
	for (i = 0; i < SIM_CROSS_CAP; i++) {
		if (rt->cross[i].state != CROSS_EMPTY)
			continue;
		memset(&rt->cross[i], 0, sizeof rt->cross[i]);
		rt->cross[i].state = CROSS_READY;
		rt->cross[i].kind = CROSS_RESTORE;
		rt->cross[i].session = -1;
		rt->cross[i].deny = deny ? 1 : 0;
		rt->cross[i].src = src;
		rt->cross[i].dst = src;
		rt->cross[i].src_owner = owner;
		if (action != NULL)
			rt->cross[i].action = *action;
		if (item != NULL) {
			rt->cross[i].item = *item;
			disown_body(item);
		}
		pthread_mutex_unlock(&rt->mu);
		wake_worker(rt, owner);
		return 0;
	}
	pthread_mutex_unlock(&rt->mu);
	say(rt, "crossing table full");
	return -1;
}

static void restore_source(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *slot,
			   const struct ruleset6_body *item, int deny)
{
	void *world = rt->leaf[leaf].world;

	if (world == NULL)
		return;
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	if (item != NULL && item->object_id != 0 && rt->fns.cell_restore != NULL)
		rt->fns.cell_restore(world, slot->actor_id, item);
	if (deny && rt->fns.cell_deny != NULL)
		rt->fns.cell_deny(world, slot);
}

static void do_restore(struct sim_runtime *rt, struct cross_slot *slot)
{
	restore_source(rt, slot->dst, &slot->action, &slot->item, slot->deny);
	ruleset6_body_release(&slot->item);
	refresh_entities(rt, slot->dst);
	if (rt->leaf[slot->dst].world != NULL)
		close_leaf(rt, slot->dst);
}

static void do_cell(struct sim_runtime *rt, struct cross_slot *slot, uint64_t *waited)
{
	void *world;
	int rc;

	if (rt->fns.cell_apply == NULL) {
		ruleset6_body_release(&slot->item);
		return;
	}
	if (!rt->leaf[slot->dst].present) {
		post_generate(rt, slot->dst);
		if (wait_present(rt, slot->dst, waited) != 0) {
			if (hold_restore(rt, slot->src, &slot->action, &slot->item, 1) != 0)
				ruleset6_body_release(&slot->item);
			return;
		}
	}
	world = rt->leaf[slot->dst].world;
	if (world == NULL) {
		if (hold_restore(rt, slot->src, &slot->action, &slot->item, 1) != 0)
			ruleset6_body_release(&slot->item);
		return;
	}
	log_cell(rt, slot->src, slot->dst, 0);
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	rc = rt->fns.cell_apply(world, &slot->action, &slot->item);
	if (slot->action.action_id == (uint16_t)PROTO_ACTION_SCAN)
		copy_scan(rt, slot->session);
	close_leaf(rt, slot->dst);
	refresh_entities(rt, slot->dst);
	if (rc != 0) {
		if (hold_restore(rt, slot->src, &slot->action, &slot->item, 0) != 0)
			ruleset6_body_release(&slot->item);
		return;
	}
	ruleset6_body_release(&slot->item);
}

/* 1 when the command was consumed here. 0 leaves *cmd for apply.
 * Same-leaf cell commands keep the existing apply, with local x, y.
 */
static int route_cell(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *slot,
		      int session, int32_t body_x, int32_t body_y, struct proto_action *acted,
		      const struct proto_action **cmd)
{
	uint32_t dst;
	int32_t lx;
	int32_t ly;
	int32_t world;
	int32_t side;
	int32_t dist;
	int in_range;
	struct ruleset6_body item;
	uint32_t mine;
	int rc;
	void *source;

	*cmd = slot;
	if (!names_cell(slot->action_id))
		return 0;
	if (split_world(rt, slot->x, slot->y, &dst, &lx, &ly, &world) != 0)
		return 0;
	*acted = *slot;
	acted->x = lx;
	acted->y = ly;
	if (dst == leaf) {
		*cmd = acted;
		return 0;
	}
	if (rt->fns.cell_auth == NULL || rt->fns.cell_apply == NULL) {
		rt->leaf[leaf].tick_commands++;
		refresh_entities(rt, leaf);
		return 1;
	}
	side = (int32_t)((const struct proto_scaffold_mem_hdr *)rt->base)->side;
	dist = torus_span((int32_t)sim_leaf_lx(leaf) * side + body_x, wrap_axis(slot->x, world),
			  world);
	{
		int32_t dy = torus_span((int32_t)sim_leaf_ly(leaf) * side + body_y,
					wrap_axis(slot->y, world), world);

		if (dy > dist)
			dist = dy;
	}
	in_range = dist <= (slot->action_id == (uint16_t)PROTO_ACTION_DROP ? 1 : 4);
	memset(&item, 0, sizeof item);
	source = rt->leaf[leaf].world;
	if (rt->fns.use != NULL)
		rt->fns.use(source);
	if (rt->fns.cell_auth(source, slot, in_range, &item) != 0) {
		ruleset6_body_release(&item);
		rt->leaf[leaf].tick_commands++;
		refresh_entities(rt, leaf);
		return 1;
	}
	mine = leaf_owner(rt, leaf);
	if (leaf_owner(rt, dst) == mine) {
		if (!rt->leaf[dst].present) {
			post_generate(rt, dst);
			if (wait_present(rt, dst, NULL) != 0) {
				restore_source(rt, leaf, slot, &item, 1);
				ruleset6_body_release(&item);
				rt->leaf[leaf].tick_commands++;
				refresh_entities(rt, leaf);
				return 1;
			}
		}
		if (rt->leaf[dst].world == NULL) {
			restore_source(rt, leaf, slot, &item, 1);
			ruleset6_body_release(&item);
			rt->leaf[leaf].tick_commands++;
			refresh_entities(rt, leaf);
			return 1;
		}
		log_cell(rt, leaf, dst, 1);
		if (rt->fns.use != NULL)
			rt->fns.use(rt->leaf[dst].world);
		rc = rt->fns.cell_apply(rt->leaf[dst].world, acted, &item);
		if (acted->action_id == (uint16_t)PROTO_ACTION_SCAN)
			copy_scan(rt, session);
		close_leaf(rt, dst);
		refresh_entities(rt, dst);
		if (rc != 0)
			restore_source(rt, leaf, slot, &item, 0);
		ruleset6_body_release(&item);
		rt->leaf[leaf].tick_commands++;
		refresh_entities(rt, leaf);
		return 1;
	}
	if (hold_cell(rt, leaf, dst, session, acted, &item) != 0) {
		restore_source(rt, leaf, slot, &item, 1);
		ruleset6_body_release(&item);
		rt->leaf[leaf].tick_commands++;
		refresh_entities(rt, leaf);
		return 1;
	}
	rt->leaf[leaf].tick_commands++;
	refresh_entities(rt, leaf);
	return 1;
}

static int entity_command(uint16_t action)
{
	return action == (uint16_t)PROTO_ACTION_HARVEST ||
	       action == (uint16_t)PROTO_ACTION_DEPOSIT ||
	       action == (uint16_t)PROTO_ACTION_WITHDRAW ||
	       action == (uint16_t)PROTO_ACTION_PICKUP;
}

static int map_span(const struct sim_runtime *rt, int32_t *side, int32_t *world)
{
	const struct proto_scaffold_mem_hdr *hdr = rt->base;

	if (hdr == NULL || hdr->side == 0 || hdr->leaves_wide == 0)
		return -1;
	*side = (int32_t)hdr->side;
	*world = (int32_t)hdr->side * (int32_t)hdr->leaves_wide;
	if (*world <= 0)
		return -1;
	return 0;
}

static int32_t chebyshev_world(int32_t ax, int32_t ay, int32_t bx, int32_t by, int32_t world)
{
	int32_t dx = torus_span(ax, bx, world);
	int32_t dy = torus_span(ay, by, world);

	return dx > dy ? dx : dy;
}

static int neighborhood(const struct sim_runtime *rt, int32_t ax, int32_t ay, uint32_t *out,
			int cap)
{
	int n = 0;
	int dx;
	int dy;

	for (dy = -1; dy <= 1; dy++) {
		for (dx = -1; dx <= 1; dx++) {
			uint32_t leaf;
			int32_t lx;
			int32_t ly;
			int i;

			if (split_world(rt, ax + dx, ay + dy, &leaf, &lx, &ly, NULL) != 0)
				continue;
			for (i = 0; i < n; i++) {
				if (out[i] == leaf)
					break;
			}
			if (i < n || n >= cap)
				continue;
			out[n++] = leaf;
		}
	}
	return n;
}

static int copy_objects(struct sim_runtime *rt, uint32_t leaf, struct proto_map_object *objs,
			uint32_t *nobj)
{
	uint32_t attempt;

	if (rt->base == NULL || rt->dir == NULL || leaf >= SIM_LEAVES)
		return -1;
	for (attempt = 0; attempt < 8u; attempt++) {
		struct proto_scaffold_leaf *dir = &rt->dir[leaf];
		uint32_t seq = __atomic_load_n(&dir->sequence, __ATOMIC_ACQUIRE);
		uint32_t front;
		const struct proto_map6_chunk *chunk;
		const struct proto_map_object *src;
		uint32_t n;
		size_t off;

		if ((seq & 1u) != 0)
			continue;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&dir->present, __ATOMIC_ACQUIRE) != 1u)
			return -1;
		front = dir->front;
		if (front >= PROTO_SCAFFOLD_COPIES)
			continue;
		chunk = proto_scaffold_image(rt->base, leaf, front);
		if (chunk->magic != PROTO_MAP6_MAGIC || chunk->cell_count > PROTO_MAP6_CELL_CAP)
			return -1;
		n = chunk->object_count;
		if (n > PROTO_MAP6_OBJECT_CAP)
			n = PROTO_MAP6_OBJECT_CAP;
		off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell);
		if (off + (size_t)PROTO_MAP6_OBJECT_CAP * sizeof *objs > rt->stride)
			return -1;
		src = (const struct proto_map_object *)((const unsigned char *)chunk + off);
		if (n != 0)
			memcpy(objs, src, (size_t)n * sizeof *objs);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&dir->sequence, __ATOMIC_ACQUIRE) == seq) {
			*nobj = n;
			return 0;
		}
	}
	return -1;
}

static uint64_t pack_body(uint64_t account_id)
{
	if ((account_id & (uint64_t)PROTO_CARGO_CONTAINER_BIT) != 0)
		return account_id & ~(uint64_t)PROTO_CARGO_CONTAINER_BIT;
	if (account_id >= PROTO_UNIT_ACTOR_BASE)
		return account_id - PROTO_UNIT_ACTOR_BASE;
	if (account_id == 0)
		return 0;
	return PROTO_PLAYER_OBJECT_BASE + account_id;
}

/* Local cell of a positioned id, or of the container that holds it.
 * A foreign leaf is read from the published image.
 */
static int pin_id(struct sim_runtime *rt, uint32_t leaf, uint64_t object_id, int32_t *x,
		  int32_t *y)
{
	struct proto_map_object objs[PROTO_MAP6_OBJECT_CAP];
	struct proto_map6_cargos *cargos = NULL;
	uint32_t nobj = 0;
	uint32_t i;
	uint32_t attempt;
	int found = 0;

	if (leaf_owner(rt, leaf) == tls_worker && rt->leaf[leaf].world != NULL &&
	    rt->fns.entity_at != NULL) {
		uint32_t kind = 0;
		uint64_t holder = 0;

		if (rt->fns.use != NULL)
			rt->fns.use(rt->leaf[leaf].world);
		if (rt->fns.entity_at(rt->leaf[leaf].world, object_id, x, y, &kind, &holder) != 0)
			return -1;
		return 0;
	}
	if (copy_objects(rt, leaf, objs, &nobj) != 0)
		return -1;
	for (i = 0; i < nobj; i++) {
		if (objs[i].object_id != object_id)
			continue;
		*x = objs[i].x;
		*y = objs[i].y;
		return 0;
	}
	cargos = malloc(sizeof *cargos);
	if (cargos == NULL)
		return -1;
	for (attempt = 0; attempt < 8u && !found; attempt++) {
		struct proto_scaffold_leaf *dir = &rt->dir[leaf];
		uint32_t seq = __atomic_load_n(&dir->sequence, __ATOMIC_ACQUIRE);
		uint32_t front;
		const struct proto_map6_chunk *chunk;
		const unsigned char *image;
		size_t off;

		if ((seq & 1u) != 0 || rt->base == NULL)
			continue;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		front = dir->front;
		if (front >= PROTO_SCAFFOLD_COPIES)
			continue;
		chunk = proto_scaffold_image(rt->base, leaf, front);
		if (chunk->magic != PROTO_MAP6_MAGIC || chunk->cell_count > PROTO_MAP6_CELL_CAP)
			break;
		off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
		      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object) +
		      sizeof(struct proto_map6_tail) +
		      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map6_pub) +
		      (size_t)PROTO_MAP6_RESULT_CAP * sizeof(struct proto_map6_result);
		if (off + sizeof *cargos > rt->stride)
			break;
		image = (const unsigned char *)chunk;
		memcpy(cargos, image + off, sizeof *cargos);
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&dir->sequence, __ATOMIC_ACQUIRE) != seq)
			continue;
		found = 1;
	}
	if (!found || cargos->pack_count > PROTO_MAP6_CARGO_PACKS) {
		free(cargos);
		return -1;
	}
	for (i = 0; i < cargos->pack_count; i++) {
		uint32_t k;
		uint32_t b;
		uint32_t count = cargos->packs[i].count;
		uint64_t body;

		if (count > PROTO_MAP6_CARGO_CAP)
			count = PROTO_MAP6_CARGO_CAP;
		for (k = 0; k < count; k++) {
			if (cargos->packs[i].items[k].object_id != object_id)
				continue;
			body = pack_body(cargos->packs[i].account_id);
			for (b = 0; b < nobj; b++) {
				if (objs[b].object_id != body)
					continue;
				*x = objs[b].x;
				*y = objs[b].y;
				free(cargos);
				return 0;
			}
			free(cargos);
			return -1;
		}
	}
	free(cargos);
	return -1;
}

struct one_box {
	uint64_t id;
	uint32_t leaf;
};

static void keep_box(struct one_box *box, int *n, uint64_t id, uint32_t leaf)
{
	if (*n == 0) {
		box->id = id;
		box->leaf = leaf;
	}
	if (*n < 2)
		(*n)++;
}

static void scan_live_containers(struct sim_runtime *rt, uint32_t leaf, int32_t side, int32_t world,
				 int32_t ax, int32_t ay, struct one_box *box, int *n)
{
	uint64_t ids[SIM_LEAF_ENTITIES];
	uint32_t count = 0;
	uint32_t i;

	if (rt->fns.entity_ids == NULL || rt->fns.entity_at == NULL || rt->leaf[leaf].world == NULL)
		return;
	if (rt->fns.entity_ids(rt->leaf[leaf].world, ids, SIM_LEAF_ENTITIES, &count) != 0)
		return;
	for (i = 0; i < count && *n < 2; i++) {
		int32_t x = 0;
		int32_t y = 0;
		uint32_t kind = 0;
		uint64_t holder = 0;
		int32_t tx;
		int32_t ty;

		if (rt->fns.entity_at(rt->leaf[leaf].world, ids[i], &x, &y, &kind, &holder) != 0)
			continue;
		if (holder != 0)
			continue;
		if (kind != RULESET6_KIND_HALL && kind != RULESET6_KIND_BAG)
			continue;
		tx = (int32_t)sim_leaf_lx(leaf) * side + x;
		ty = (int32_t)sim_leaf_ly(leaf) * side + y;
		if (chebyshev_world(ax, ay, tx, ty, world) > 1)
			continue;
		keep_box(box, n, ids[i], leaf);
	}
}

static void scan_published_containers(struct sim_runtime *rt, uint32_t leaf, int32_t side,
				      int32_t world, int32_t ax, int32_t ay, struct one_box *box,
				      int *n)
{
	struct proto_map_object objs[PROTO_MAP6_OBJECT_CAP];
	uint32_t nobj = 0;
	uint32_t i;

	if (copy_objects(rt, leaf, objs, &nobj) != 0)
		return;
	for (i = 0; i < nobj && *n < 2; i++) {
		int32_t tx;
		int32_t ty;

		if ((objs[i].flags & (uint32_t)PROTO_OBJECT_CARRIED) != 0)
			continue;
		if (objs[i].designation_id != RULESET6_KIND_HALL &&
		    objs[i].designation_id != RULESET6_KIND_BAG)
			continue;
		tx = (int32_t)sim_leaf_lx(leaf) * side + objs[i].x;
		ty = (int32_t)sim_leaf_ly(leaf) * side + objs[i].y;
		if (chebyshev_world(ax, ay, tx, ty, world) > 1)
			continue;
		keep_box(box, n, objs[i].object_id, leaf);
	}
}

static int entity_home(struct sim_runtime *rt, uint64_t object_id, uint32_t *leaf)
{
	uint32_t rows;
	uint32_t i;
	uint32_t found = SIM_LEAVES;

	if (object_id == 0 || leaf == NULL)
		return -1;
	rows = SIM_LEAVES * SIM_LEAF_ENTITIES;
	pthread_mutex_lock(&rt->entity_mu);
	for (i = 0; i < rows; i++) {
		if (rt->entity[i].id != object_id)
			continue;
		found = rt->entity[i].leaf;
		break;
	}
	pthread_mutex_unlock(&rt->entity_mu);
	if (found >= SIM_LEAVES)
		return -1;
	*leaf = found;
	return 0;
}

static int consumed(struct sim_runtime *rt, uint32_t leaf)
{
	rt->leaf[leaf].tick_commands++;
	refresh_entities(rt, leaf);
	return 1;
}

static void deny_on(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *action,
		    uint16_t code, int close_now)
{
	void *world = rt->leaf[leaf].world;

	if (world == NULL || action == NULL || rt->fns.entity_deny == NULL)
		return;
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	rt->fns.entity_deny(world, action, code);
	if (close_now)
		close_leaf(rt, leaf);
	refresh_entities(rt, leaf);
}

static void restore_deposit(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *action,
			    const struct ruleset6_body *item)
{
	void *world;

	if (action == NULL || action->action_id != (uint16_t)PROTO_ACTION_DEPOSIT)
		return;
	if (item == NULL || item->object_id == 0 || rt->fns.entity_restore == NULL)
		return;
	world = rt->leaf[leaf].world;
	if (world == NULL)
		return;
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	rt->fns.entity_restore(world, action, item, 0, 0, -1, 0);
}

static int post_entity(struct sim_runtime *rt, int step, uint32_t src, uint32_t dst,
		       const struct proto_action *action, struct ruleset6_body *item,
		       int32_t cell_x, int32_t cell_y, int32_t undo_qty, uint64_t holder,
		       uint16_t code)
{
	uint32_t i;

	pthread_mutex_lock(&rt->mu);
	for (i = 0; i < SIM_CROSS_CAP; i++) {
		if (rt->cross[i].state != CROSS_EMPTY)
			continue;
		memset(&rt->cross[i], 0, sizeof rt->cross[i]);
		rt->cross[i].state = step == ENT_APPLY ? CROSS_HELD : CROSS_READY;
		rt->cross[i].kind = CROSS_ENTITY;
		rt->cross[i].ent_step = step;
		rt->cross[i].session = -1;
		rt->cross[i].src = src;
		rt->cross[i].dst = dst;
		rt->cross[i].x = cell_x;
		rt->cross[i].y = cell_y;
		rt->cross[i].undo_qty = undo_qty;
		rt->cross[i].holder = holder;
		rt->cross[i].result_code = code;
		rt->cross[i].src_owner = leaf_owner(rt, src);
		if (action != NULL)
			rt->cross[i].action = *action;
		if (item != NULL) {
			rt->cross[i].item = *item;
			disown_body(item);
		}
		pthread_mutex_unlock(&rt->mu);
		if (step != ENT_APPLY) {
			uint32_t exec = (step == ENT_FINISH || step == ENT_FAIL) ? src : dst;

			wake_worker(rt, leaf_owner(rt, exec));
		}
		return 0;
	}
	pthread_mutex_unlock(&rt->mu);
	say(rt, "crossing table full");
	return -1;
}

static int apply_on_dest(struct sim_runtime *rt, uint32_t dst, const struct proto_action *action,
			 struct ruleset6_body *item, int32_t *cell_x, int32_t *cell_y,
			 int32_t *undo_qty, uint64_t *holder, uint16_t *code)
{
	void *world;
	int rc;

	if (rt->fns.entity_apply == NULL)
		return -1;
	if (!rt->leaf[dst].present) {
		post_generate(rt, dst);
		if (wait_present(rt, dst, NULL) != 0)
			return -1;
	}
	world = rt->leaf[dst].world;
	if (world == NULL)
		return -1;
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	rc = rt->fns.entity_apply(world, action, item, cell_x, cell_y, undo_qty, holder, code);
	refresh_entities(rt, dst);
	return rc;
}

static void reap_dest(struct sim_runtime *rt, uint32_t dst, const struct proto_action *action)
{
	void *world = rt->leaf[dst].world;

	if (world == NULL || rt->fns.entity_reap == NULL)
		return;
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	rt->fns.entity_reap(world, action);
	close_leaf(rt, dst);
	refresh_entities(rt, dst);
}

static void undo_dest(struct sim_runtime *rt, uint32_t dst, const struct proto_action *action,
		      const struct ruleset6_body *item, int32_t cell_x, int32_t cell_y,
		      int32_t undo_qty, uint64_t holder)
{
	void *world = rt->leaf[dst].world;

	if (world == NULL || rt->fns.entity_restore == NULL)
		return;
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	rt->fns.entity_restore(world, action, item, cell_x, cell_y, undo_qty, holder);
	close_leaf(rt, dst);
	refresh_entities(rt, dst);
}

/* 0 transfers the pool into the crossing table. -1 leaves it here. */
static int post_kept(struct sim_runtime *rt, int step, struct cross_slot *slot, int32_t cell_x,
		     int32_t cell_y, int32_t undo_qty, uint64_t holder, uint16_t code)
{
	return post_entity(rt, step, slot->src, slot->dst, &slot->action, &slot->item, cell_x,
			   cell_y, undo_qty, holder, code);
}

static void do_entity(struct sim_runtime *rt, struct cross_slot *slot)
{
	uint64_t holder;
	int32_t cell_x;
	int32_t cell_y;
	int32_t undo_qty;
	uint16_t code;
	void *world;
	int rc;

	holder = slot->holder;
	cell_x = slot->x;
	cell_y = slot->y;
	undo_qty = slot->undo_qty;
	code = slot->result_code;
	if (slot->ent_step == ENT_APPLY) {
		code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
		rc = apply_on_dest(rt, slot->dst, &slot->action, &slot->item, &cell_x, &cell_y,
				   &undo_qty, &holder, &code);
		if (rc != 0) {
			if (code == (uint16_t)PROTO_RESULT_OK)
				code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
			if (post_kept(rt, ENT_FAIL, slot, cell_x, cell_y, undo_qty, holder, code) !=
			    0) {
				say(rt, "entity refusal dropped");
				ruleset6_body_release(&slot->item);
			}
			return;
		}
		if (post_kept(rt, ENT_FINISH, slot, cell_x, cell_y, undo_qty, holder,
			      (uint16_t)PROTO_RESULT_OK) != 0) {
			undo_dest(rt, slot->dst, &slot->action, &slot->item, cell_x, cell_y,
				  undo_qty, holder);
			if (post_kept(rt, ENT_FAIL, slot, cell_x, cell_y, undo_qty, holder,
				      (uint16_t)PROTO_RESULT_FULL) != 0)
				ruleset6_body_release(&slot->item);
		}
		return;
	}
	if (slot->ent_step == ENT_FINISH) {
		world = rt->leaf[slot->src].world;
		if (world == NULL || rt->fns.entity_finish == NULL) {
			if (post_kept(rt, ENT_UNDO, slot, cell_x, cell_y, undo_qty, holder,
				      (uint16_t)PROTO_RESULT_FULL) != 0)
				ruleset6_body_release(&slot->item);
			return;
		}
		if (rt->fns.use != NULL)
			rt->fns.use(world);
		if (rt->fns.entity_finish(world, &slot->action, &slot->item) != 0) {
			if (post_kept(rt, ENT_UNDO, slot, cell_x, cell_y, undo_qty, holder,
				      (uint16_t)PROTO_RESULT_FULL) != 0)
				ruleset6_body_release(&slot->item);
			return;
		}
		refresh_entities(rt, slot->src);
		close_leaf(rt, slot->src);
		if (post_kept(rt, ENT_REAP, slot, cell_x, cell_y, undo_qty, holder,
			      (uint16_t)PROTO_RESULT_OK) != 0)
			ruleset6_body_release(&slot->item);
		return;
	}
	if (slot->ent_step == ENT_UNDO) {
		undo_dest(rt, slot->dst, &slot->action, &slot->item, cell_x, cell_y, undo_qty,
			  holder);
		if (post_kept(rt, ENT_FAIL, slot, cell_x, cell_y, undo_qty, holder,
			      (uint16_t)PROTO_RESULT_FULL) != 0)
			ruleset6_body_release(&slot->item);
		return;
	}
	if (slot->ent_step == ENT_FAIL) {
		restore_deposit(rt, slot->src, &slot->action, &slot->item);
		deny_on(rt, slot->src, &slot->action,
			code != 0 ? code : (uint16_t)PROTO_RESULT_NOT_AFFORDED, 1);
		ruleset6_body_release(&slot->item);
		return;
	}
	if (slot->ent_step == ENT_REAP)
		reap_dest(rt, slot->dst, &slot->action);
	ruleset6_body_release(&slot->item);
}

/* 1 when this command was consumed. Same-leaf harvest, withdraw,
 * pickup, and a single same-leaf container fall through to apply.
 * Deposit counts positioned halls and bags on the torus neighborhood.
 * Two containers, including one on each leaf, are not afforded.
 */
static int route_entity(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *slot,
			int32_t body_x, int32_t body_y)
{
	int32_t side = 0;
	int32_t world = 0;
	int32_t ax;
	int32_t ay;
	uint32_t dst = leaf;
	uint64_t holder = 0;
	struct ruleset6_body item;
	struct one_box box;
	int boxes = 0;
	int32_t cell_x = 0;
	int32_t cell_y = 0;
	int32_t undo_qty = -1;
	uint16_t code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
	void *source;
	int rc;

	if (!entity_command(slot->action_id))
		return 0;
	if (rt->fns.entity_at == NULL || rt->fns.entity_auth == NULL ||
	    rt->fns.entity_apply == NULL || rt->fns.entity_finish == NULL ||
	    rt->fns.entity_restore == NULL || rt->fns.entity_deny == NULL)
		return 0;
	if (map_span(rt, &side, &world) != 0)
		return 0;
	ax = (int32_t)sim_leaf_lx(leaf) * side + body_x;
	ay = (int32_t)sim_leaf_ly(leaf) * side + body_y;
	if (slot->action_id == (uint16_t)PROTO_ACTION_DEPOSIT) {
		uint32_t near[4];
		int nnear;
		int i;

		nnear = neighborhood(rt, ax, ay, near, 4);
		for (i = 0; i < nnear && boxes < 2; i++) {
			if (!rt->leaf[near[i]].present || rt->leaf[near[i]].world == NULL)
				continue;
			if (leaf_owner(rt, near[i]) == leaf_owner(rt, leaf))
				scan_live_containers(rt, near[i], side, world, ax, ay, &box,
						     &boxes);
			else
				scan_published_containers(rt, near[i], side, world, ax, ay, &box,
							  &boxes);
		}
		if (boxes == 0)
			return 0;
		if (boxes != 1) {
			deny_on(rt, leaf, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
			return consumed(rt, leaf);
		}
		if (box.leaf == leaf)
			return 0;
		dst = box.leaf;
		holder = box.id;
	} else {
		int32_t lx = 0;
		int32_t ly = 0;
		int32_t tx;
		int32_t ty;

		if (entity_home(rt, slot->target_id, &dst) != 0 || dst == leaf)
			return 0;
		if (pin_id(rt, dst, slot->target_id, &lx, &ly) != 0) {
			deny_on(rt, leaf, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
			return consumed(rt, leaf);
		}
		tx = (int32_t)sim_leaf_lx(dst) * side + lx;
		ty = (int32_t)sim_leaf_ly(dst) * side + ly;
		if (chebyshev_world(ax, ay, tx, ty, world) > 1) {
			deny_on(rt, leaf, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
			return consumed(rt, leaf);
		}
	}
	memset(&item, 0, sizeof item);
	source = rt->leaf[leaf].world;
	if (source == NULL) {
		ruleset6_body_release(&item);
		return 0;
	}
	if (rt->fns.use != NULL)
		rt->fns.use(source);
	if (rt->fns.entity_auth(source, slot, 1, &item) != 0) {
		ruleset6_body_release(&item);
		return consumed(rt, leaf);
	}
	if (leaf_owner(rt, dst) != leaf_owner(rt, leaf)) {
		if (post_entity(rt, ENT_APPLY, leaf, dst, slot, &item, 0, 0, -1, holder, 0) != 0) {
			restore_deposit(rt, leaf, slot, &item);
			deny_on(rt, leaf, slot, (uint16_t)PROTO_RESULT_NOT_AFFORDED, 0);
			ruleset6_body_release(&item);
		}
		return consumed(rt, leaf);
	}
	rc = apply_on_dest(rt, dst, slot, &item, &cell_x, &cell_y, &undo_qty, &holder, &code);
	if (rc != 0) {
		if (code == (uint16_t)PROTO_RESULT_OK)
			code = (uint16_t)PROTO_RESULT_NOT_AFFORDED;
		restore_deposit(rt, leaf, slot, &item);
		deny_on(rt, leaf, slot, code, 0);
		ruleset6_body_release(&item);
		return consumed(rt, leaf);
	}
	if (rt->fns.use != NULL)
		rt->fns.use(source);
	if (rt->fns.entity_finish(source, slot, &item) != 0) {
		undo_dest(rt, dst, slot, &item, cell_x, cell_y, undo_qty, holder);
		restore_deposit(rt, leaf, slot, &item);
		deny_on(rt, leaf, slot, (uint16_t)PROTO_RESULT_FULL, 0);
		ruleset6_body_release(&item);
		return consumed(rt, leaf);
	}
	reap_dest(rt, dst, slot);
	ruleset6_body_release(&item);
	return consumed(rt, leaf);
}

/* The player object id is recorded when the body is planted and
 * moved when that body changes leaves. A missing row means this
 * account has no body. A leaf that is not installed is ignored.
 */
static int player_object_leaf(struct sim_runtime *rt, uint64_t actor, uint32_t *leaf)
{
	uint64_t id;
	uint32_t rows;
	uint32_t i;
	uint32_t found;

	if (actor == 0 || actor >= PROTO_PLAYER_OBJECT_BASE || leaf == NULL)
		return -1;
	id = PROTO_PLAYER_OBJECT_BASE + actor;
	rows = SIM_LEAVES * SIM_LEAF_ENTITIES;
	found = SIM_LEAVES;
	pthread_mutex_lock(&rt->entity_mu);
	for (i = 0; i < rows; i++) {
		if (rt->entity[i].id == id) {
			found = rt->entity[i].leaf;
			break;
		}
	}
	pthread_mutex_unlock(&rt->entity_mu);
	if (found >= SIM_LEAVES || !rt->leaf[found].present || rt->leaf[found].world == NULL)
		return -1;
	*leaf = found;
	return 0;
}

/* A stable foreign image. Water, mountain, a missing cell, a failed
 * seqlock, or another positioned body closes the cell.
 */
static int published_enterable(struct sim_runtime *rt, uint32_t leaf, int32_t x, int32_t y)
{
	const struct proto_scaffold_mem_hdr *hdr;
	int32_t side;
	uint32_t attempt;

	if (rt->base == NULL || rt->dir == NULL || leaf >= SIM_LEAVES)
		return 0;
	hdr = rt->base;
	if (hdr->side == 0 || hdr->side > 32767u)
		return 0;
	side = (int32_t)hdr->side;
	if (x < 0 || y < 0 || x >= side || y >= side)
		return 0;
	for (attempt = 0; attempt < 8u; attempt++) {
		struct proto_scaffold_leaf *dir = &rt->dir[leaf];
		uint32_t seq = __atomic_load_n(&dir->sequence, __ATOMIC_ACQUIRE);
		uint32_t front;
		const struct proto_map6_chunk *chunk;
		const struct proto_map6_cell *cells;
		const struct proto_map_object *objs;
		struct proto_map6_cell cell;
		uint32_t nobj;
		uint32_t i;
		size_t off;
		int blocked = 0;
		int closed = 0;

		if ((seq & 1u) != 0)
			continue;
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&dir->present, __ATOMIC_ACQUIRE) != 1u)
			return 0;
		front = dir->front;
		if (front >= PROTO_SCAFFOLD_COPIES)
			continue;
		chunk = proto_scaffold_image(rt->base, leaf, front);
		if (chunk->magic != PROTO_MAP6_MAGIC ||
		    chunk->cell_count != (uint32_t)side * (uint32_t)side)
			return 0;
		off = sizeof *chunk;
		if (off + (size_t)chunk->cell_count * sizeof *cells > rt->stride)
			return 0;
		cells = (const struct proto_map6_cell *)((const unsigned char *)chunk + off);
		cell = cells[(uint32_t)y * (uint32_t)side + (uint32_t)x];
		if (cell.x != x || cell.y != y)
			continue;
		if (cell.terrain_id == 0 || cell.terrain_id == PROTO_TERRAIN_WATER ||
		    cell.terrain_id == PROTO_TERRAIN_MOUNTAIN)
			closed = 1;
		nobj = chunk->object_count;
		if (nobj > PROTO_MAP6_OBJECT_CAP)
			nobj = PROTO_MAP6_OBJECT_CAP;
		off = sizeof *chunk + (size_t)chunk->cell_count * sizeof *cells;
		if (off + (size_t)PROTO_MAP6_OBJECT_CAP * sizeof *objs > rt->stride)
			return 0;
		objs = (const struct proto_map_object *)((const unsigned char *)chunk + off);
		for (i = 0; i < nobj; i++) {
			if ((objs[i].flags & (uint32_t)PROTO_OBJECT_CARRIED) != 0)
				continue;
			if (objs[i].x == x && objs[i].y == y)
				blocked = 1;
		}
		__atomic_thread_fence(__ATOMIC_ACQUIRE);
		if (__atomic_load_n(&dir->sequence, __ATOMIC_ACQUIRE) != seq)
			continue;
		if (closed || blocked)
			return 0;
		return 1;
	}
	return 0;
}

struct move_walk {
	struct sim_runtime *rt;
	uint32_t body_leaf;
	uint64_t mover;
	void *body_world;
};

static int move_leaf_present(void *ud, uint32_t leaf)
{
	struct move_walk *walk = ud;

	if (walk == NULL || walk->rt == NULL || leaf >= SIM_LEAVES)
		return 0;
	return walk->rt->leaf[leaf].present && walk->rt->leaf[leaf].world != NULL;
}

static int move_enterable(void *ud, uint32_t leaf, int32_t x, int32_t y)
{
	struct move_walk *walk = ud;
	int ok;

	if (walk == NULL || walk->rt == NULL || leaf >= SIM_LEAVES)
		return 0;
	if (leaf_owner(walk->rt, leaf) == tls_worker && walk->rt->leaf[leaf].world != NULL) {
		uint64_t mover = leaf == walk->body_leaf ? walk->mover : 0;

		ok = ruleset6_enterable(walk->rt->leaf[leaf].world, mover, x, y);
		if (walk->rt->fns.use != NULL && walk->body_world != NULL)
			walk->rt->fns.use(walk->body_world);
		return ok;
	}
	return published_enterable(walk->rt, leaf, x, y);
}

/* 0 stays on this leaf. 1 the outgoing step was handled. -1 the
 * detach, attach, or hold failed and nothing was recorded.
 * hold_close 0 keeps the raw cardinal's silent failure. hold_close 1
 * leaves the publishing close to the caller.
 */
static int apply_outgoing(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *slot,
			  int32_t x, int32_t y, uint64_t object_id, int hold_close)
{
	int32_t nx;
	int32_t ny;
	uint32_t dst = leaf;
	struct ruleset6_body body;
	void *world = rt->leaf[leaf].world;
	uint32_t mine;

	if (!step_out(slot->action_id, x, y, leaf, &nx, &ny, &dst))
		return 0;
	mine = leaf_owner(rt, leaf);
	if (rt->fns.detach == NULL || rt->fns.attach == NULL)
		return hold_close ? -1 : 1;
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	memset(&body, 0, sizeof body);
	if (rt->fns.detach(world, object_id, &body) != 0)
		return hold_close ? -1 : 1;
	rt->leaf[leaf].tick_commands++;
	refresh_entities(rt, leaf);
	if (leaf_owner(rt, dst) == mine) {
		if (do_attach(rt, leaf, dst, nx, ny, x, y, &body, 1, mine,
			      __atomic_load_n(&rt->dir[leaf].phase, __ATOMIC_ACQUIRE)) != 0) {
			if (!hold_close)
				close_leaf(rt, leaf);
			return hold_close ? -1 : 1;
		}
		if (rt->fns.note_crossed != NULL)
			rt->fns.note_crossed(world, slot);
		return 1;
	}
	if (hold_cross(rt, leaf, dst, nx, ny, x, y, mine, &body) != 0) {
		if (rt->fns.use != NULL)
			rt->fns.use(world);
		rt->fns.attach(world, &body, x, y);
		refresh_entities(rt, leaf);
		if (!hold_close)
			close_leaf(rt, leaf);
		ruleset6_cross_clear(world);
		ruleset6_body_release(&body);
		return hold_close ? -1 : 1;
	}
	if (rt->fns.note_crossed != NULL)
		rt->fns.note_crossed(world, slot);
	return 1;
}

static void finish_move(struct sim_runtime *rt, uint32_t leaf, void *world,
			const struct proto_action *slot, const uint8_t *bytes, uint32_t nbytes,
			uint16_t code)
{
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	ruleset6_capability_finish(world, slot, bytes, nbytes, code);
	rt->leaf[leaf].tick_commands++;
	refresh_entities(rt, leaf);
}

static void apply_move_to(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *slot,
			  const uint8_t *bytes, uint32_t nbytes, int32_t x, int32_t y,
			  uint64_t object_id, uint64_t target)
{
	const struct proto_scaffold_mem_hdr *hdr = rt->base;
	struct world_step_query query;
	struct move_walk walk;
	struct proto_action walked;
	void *world = rt->leaf[leaf].world;
	uint32_t goal_leaf = 0;
	int32_t gx = 0;
	int32_t gy = 0;
	int32_t side;
	int32_t wide;
	int32_t body_wx;
	int32_t body_wy;
	int32_t goal_wx;
	int32_t goal_wy;
	uint16_t cardinal = 0;
	int step;
	int out;

	if (entity_home(rt, target, &goal_leaf) != 0 || goal_leaf >= SIM_LEAVES ||
	    !rt->leaf[goal_leaf].present || rt->leaf[goal_leaf].world == NULL ||
	    pin_id(rt, goal_leaf, target, &gx, &gy) != 0 || hdr == NULL || hdr->side == 0 ||
	    hdr->leaves_wide == 0) {
		finish_move(rt, leaf, world, slot, bytes, nbytes, (uint16_t)PROTO_RESULT_NO_TARGET);
		return;
	}
	side = (int32_t)hdr->side;
	wide = (int32_t)hdr->leaves_wide;
	body_wx = (int32_t)(leaf % (uint32_t)wide) * side + x;
	body_wy = (int32_t)(leaf / (uint32_t)wide) * side + y;
	goal_wx = (int32_t)(goal_leaf % (uint32_t)wide) * side + gx;
	goal_wy = (int32_t)(goal_leaf / (uint32_t)wide) * side + gy;
	memset(&walk, 0, sizeof walk);
	walk.rt = rt;
	walk.body_leaf = leaf;
	walk.mover = object_id;
	walk.body_world = world;
	memset(&query, 0, sizeof query);
	query.leaf_present = move_leaf_present;
	query.enterable = move_enterable;
	query.ud = &walk;
	query.side = side;
	query.wide = wide;
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	step = world_step(&query, body_wx, body_wy, goal_wx, goal_wy, &cardinal);
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	if (step == 1) {
		finish_move(rt, leaf, world, slot, bytes, nbytes, (uint16_t)PROTO_RESULT_OK);
		return;
	}
	if (step != 0) {
		finish_move(rt, leaf, world, slot, bytes, nbytes,
			    (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		return;
	}
	if (ruleset6_capability_cardinal(slot, bytes, nbytes, cardinal, &walked) != 0) {
		finish_move(rt, leaf, world, slot, bytes, nbytes,
			    (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		return;
	}
	out = apply_outgoing(rt, leaf, &walked, x, y, object_id, 1);
	if (out < 0) {
		ruleset6_capability_finish(world, slot, bytes, nbytes,
					   (uint16_t)PROTO_RESULT_NOT_AFFORDED);
		close_leaf(rt, leaf);
		return;
	}
	if (out > 0)
		return;
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	rt->fns.apply(world, &walked);
	rt->leaf[leaf].tick_commands++;
	{
		int32_t nx = 0;
		int32_t ny = 0;
		uint64_t id = 0;

		if (locate_actor(rt, world, slot->actor_id, &nx, &ny, &id) == 0)
			post_reach(rt, leaf, nx, ny);
	}
	refresh_entities(rt, leaf);
}

static void apply_one(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *slot,
		      int session, uint64_t *waited)
{
	struct proto_enter entered;
	struct proto_capability cap;
	struct proto_action acted;
	int have_enter = 0;
	int have_cap = 0;
	int spawn_kept = 0;
	void *world;
	int32_t x = 0;
	int32_t y = 0;
	uint64_t object_id = 0;

	world = rt->leaf[leaf].world;
	if (slot->action_id == (uint16_t)PROTO_ACTION_ENTER && session >= 0) {
		struct proto_control_session *s = &rt->region->session[session];

		if (pthread_mutex_lock(&s->mu) == 0) {
			entered = s->enter;
			have_enter = 1;
			pthread_mutex_unlock(&s->mu);
		}
	}
	/* The directory names the leaf that holds this account.
	 * A row is a join: the command is applied there, and a
	 * suggestion does not move the body. The session annex
	 * stays as communication wrote it. entered is the copy
	 * the ruleset sees. A suggestion plants only when the
	 * directory has no row.
	 */
	if (slot->action_id == (uint16_t)PROTO_ACTION_ENTER && have_enter) {
		uint32_t home = 0;

		if (player_object_leaf(rt, slot->actor_id, &home) == 0) {
			if (home != leaf) {
				push_slot(rt, home, slot);
				return;
			}
			entered.have_spawn = 0;
			spawn_kept = 1;
		} else if (entered.have_spawn != 0) {
			uint32_t dest = 0;
			int32_t lx = 0;
			int32_t ly = 0;

			if (split_world(rt, entered.world_x, entered.world_y, &dest, &lx, &ly,
					NULL) == 0) {
				int n;

				if (dest != leaf) {
					push_slot(rt, dest, slot);
					return;
				}
				n = snprintf(entered.spawn, sizeof entered.spawn, "x:%d y:%d", lx,
					     ly);
				if (n > 0 && (size_t)n < sizeof entered.spawn)
					entered.spawn_len = (uint16_t)n;
				else
					entered.spawn_len = 0;
				entered.have_spawn = 0;
				spawn_kept = 1;
			}
		}
	}
	if (slot->action_id == (uint16_t)PROTO_ACTION_ENTER && !spawn_kept &&
	    (!have_enter || entered.spawn_len == 0) && leaf != SIM_SPAWN_LEAF) {
		push_slot(rt, SIM_SPAWN_LEAF, slot);
		return;
	}
	if (slot->action_id == (uint16_t)PROTO_ACTION_ENTER && !rt->leaf[leaf].present) {
		post_generate(rt, leaf);
		if (wait_present(rt, leaf, waited) != 0)
			return;
		world = rt->leaf[leaf].world;
	}
	if (world == NULL || rt->fns.apply == NULL)
		return;
	if (needs_body(slot->action_id)) {
		if (locate_actor(rt, world, slot->actor_id, &x, &y, &object_id) != 0)
			return;
	}
	if (is_step(slot->action_id) &&
	    apply_outgoing(rt, leaf, slot, x, y, object_id, 0) != 0)
		return;
	if (route_cell(rt, leaf, slot, session, x, y, &acted, &slot))
		return;
	if (route_entity(rt, leaf, slot, x, y))
		return;
	if (slot->action_id == (uint16_t)PROTO_ACTION_CAPABILITY && session >= 0 &&
	    slot->reserved1 < PROTO_ACTOR_CAP) {
		struct proto_control_session *s = &rt->region->session[session];

		if (pthread_mutex_lock(&s->mu) == 0) {
			cap = s->capability[slot->reserved1];
			have_cap = cap.nbytes > 0;
			pthread_mutex_unlock(&s->mu);
		}
	}
	/* A move-to is one cardinal chosen on the torus. Harvest and
	 * deposit still use the raw verb route.
	 */
	if (have_cap) {
		uint64_t target = 0;
		int mv = ruleset6_capability_move(world, slot, cap.bytes, cap.nbytes, &target);

		if (mv == 2) {
			rt->leaf[leaf].tick_commands++;
			refresh_entities(rt, leaf);
			return;
		}
		if (mv == 0) {
			apply_move_to(rt, leaf, slot, cap.bytes, cap.nbytes, x, y, object_id,
				      target);
			return;
		}
	}
	if (have_cap && rt->fns.capability_verb != NULL) {
		struct proto_action verb;

		if (rt->fns.capability_verb(world, slot, cap.bytes, cap.nbytes, &verb) == 0 &&
		    route_entity(rt, leaf, &verb, x, y))
			return;
	}
	if (rt->fns.use != NULL)
		rt->fns.use(world);
	if (have_enter && rt->fns.note_enter != NULL)
		rt->fns.note_enter(&entered);
	else if (rt->fns.note_enter != NULL)
		rt->fns.note_enter(NULL);
	if (slot->action_id == (uint16_t)PROTO_ACTION_CAPABILITY && !have_cap) {
		if (rt->fns.drop_duplicate != NULL)
			rt->fns.drop_duplicate(world, slot);
	} else if (have_cap && rt->fns.apply_capability != NULL) {
		rt->fns.apply_capability(world, slot, cap.bytes, cap.nbytes);
		if (rt->fns.note_enter != NULL)
			rt->fns.note_enter(NULL);
	} else {
		rt->fns.apply(world, slot);
		if (rt->fns.note_enter != NULL)
			rt->fns.note_enter(NULL);
		if (slot->action_id == (uint16_t)PROTO_ACTION_SCAN && rt->fns.take_scan != NULL &&
		    session >= 0) {
			struct proto_scan_text scan;
			struct proto_control_session *s = &rt->region->session[session];

			rt->fns.take_scan(&scan);
			if (pthread_mutex_lock(&s->mu) == 0) {
				s->scan = scan;
				pthread_mutex_unlock(&s->mu);
			}
		}
	}
	rt->leaf[leaf].tick_commands++;
	if (slot->action_id == (uint16_t)PROTO_ACTION_ENTER) {
		int32_t px;
		int32_t py;
		uint64_t id = 0;

		if (locate_actor(rt, world, slot->actor_id, &px, &py, &id) == 0)
			post_reach(rt, leaf, px, py);
	} else if (is_step(slot->action_id)) {
		int32_t nx = 0;
		int32_t ny = 0;
		uint64_t id = 0;

		if (locate_actor(rt, world, slot->actor_id, &nx, &ny, &id) == 0)
			post_reach(rt, leaf, nx, ny);
	}
	refresh_entities(rt, leaf);
}

struct qlim {
	uint32_t base;
	uint32_t local;
	uint32_t limit;
};

static void drain_local(struct sim_runtime *rt, const uint32_t *snap, uint32_t nsnap, uint64_t *waited)
{
	struct qlim lim[SIM_LEAVES];
	uint64_t seen[SIM_LEAVES * 64];
	uint32_t seen_n = 0;
	uint32_t i;
	uint32_t rr;

	memset(lim, 0, sizeof lim);
	for (i = 0; i < nsnap; i++) {
		struct proto_leaf_queue *lq = &rt->slab->leaf[snap[i]];

		if (pthread_mutex_lock(&lq->mu) != 0)
			continue;
		lim[snap[i]].base = lq->queue.read_index;
		lim[snap[i]].local = lq->queue.read_index;
		lim[snap[i]].limit = lq->queue.write_index;
		pthread_mutex_unlock(&lq->mu);
	}
	rr = rt->cursor[tls_worker < SIM_WORKERS ? tls_worker : 0];
	for (;;) {
		int found = 0;
		uint32_t n;

		for (n = 0; n < nsnap; n++) {
			uint32_t s = snap[(rr + n) % nsnap];
			struct proto_action slot;
			int session;
			int again = 0;
			int tracked;
			uint32_t k;

			if (lim[s].local == lim[s].limit)
				continue;
			slot = rt->slab->leaf[s].queue.slot[lim[s].local % PROTO_QUEUE_CAP];
			tracked = slot.action_id != (uint16_t)PROTO_ACTION_ENTER &&
				  slot.action_id != (uint16_t)PROTO_ACTION_LEAVE;
			for (k = 0; k < seen_n; k++) {
				if (seen[k] == slot.actor_id) {
					again = 1;
					break;
				}
			}
			session = find_session(rt, slot.actor_id);
			lim[s].local++;
			if (tracked && again && slot.actor_id != 0) {
				if (rt->fns.drop_duplicate != NULL && rt->leaf[s].world != NULL)
					rt->fns.drop_duplicate(rt->leaf[s].world, &slot);
			} else {
				if (tracked && slot.actor_id != 0 &&
				    seen_n < (uint32_t)(sizeof seen / sizeof seen[0]))
					seen[seen_n++] = slot.actor_id;
				apply_one(rt, s, &slot, session, waited);
			}
			found = 1;
			rr = (n + 1u) % nsnap;
			break;
		}
		if (!found)
			break;
	}
	if (tls_worker < SIM_WORKERS)
		rt->cursor[tls_worker] = rr;
	for (i = 0; i < nsnap; i++) {
		struct proto_leaf_queue *lq;
		uint32_t index = snap[i];

		if (lim[index].local == lim[index].base)
			continue;
		lq = &rt->slab->leaf[index];
		while (pthread_mutex_lock(&lq->mu) != 0)
			continue;
		lq->queue.read_index = lim[index].local;
		pthread_mutex_unlock(&lq->mu);
	}
}

static void run_arrival(struct sim_runtime *rt, const uint32_t *snap, uint32_t nsnap, uint64_t *waited)
{
	uint32_t guard = 0;

	while (guard++ < SIM_CROSS_CAP) {
		uint32_t c;
		int found = 0;
		struct cross_slot slot;
		int mine = 0;
		uint32_t i;
		uint32_t phase = 0;
		uint64_t t0;

		pthread_mutex_lock(&rt->mu);
		for (c = 0; c < SIM_CROSS_CAP; c++) {
			uint32_t want;

			mine = 0;
			if (rt->cross[c].state != CROSS_READY)
				continue;
			want = rt->cross[c].dst;
			if (rt->cross[c].kind == CROSS_ENTITY &&
			    (rt->cross[c].ent_step == ENT_FINISH ||
			     rt->cross[c].ent_step == ENT_FAIL))
				want = rt->cross[c].src;
			for (i = 0; i < nsnap; i++) {
				if (snap[i] == want)
					mine = 1;
			}
			if (!mine)
				continue;
			if (rt->cross[c].kind == CROSS_RESTORE ||
			    (rt->cross[c].kind == CROSS_ENTITY &&
			     rt->cross[c].ent_step != ENT_APPLY)) {
				slot = rt->cross[c];
				disown_body(&rt->cross[c].body);
				disown_body(&rt->cross[c].item);
				rt->cross[c].state = CROSS_EMPTY;
				found = 1;
				break;
			}
			t0 = mono_ns();
			while (rt->cross[c].state == CROSS_READY &&
			       __atomic_load_n(&rt->dir[rt->cross[c].src].phase, __ATOMIC_ACQUIRE) !=
				       1u &&
			       !__atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE)) {
				struct timespec ts;

				clock_gettime(CLOCK_REALTIME, &ts);
				ts.tv_nsec += 20000000L;
				if (ts.tv_nsec >= 1000000000L) {
					ts.tv_sec++;
					ts.tv_nsec -= 1000000000L;
				}
				pthread_cond_timedwait(&rt->cross_cv, &rt->mu, &ts);
			}
			if (waited != NULL)
				*waited += mono_ns() - t0;
			if (rt->cross[c].state != CROSS_READY)
				continue;
			/* The source can enter its next local phase before
			 * attach runs. Keep the phase that released this wait.
			 */
			phase = __atomic_load_n(&rt->dir[rt->cross[c].src].phase, __ATOMIC_ACQUIRE);
			if (phase != 1u)
				continue;
			slot = rt->cross[c];
			disown_body(&rt->cross[c].body);
			disown_body(&rt->cross[c].item);
			rt->cross[c].state = CROSS_EMPTY;
			found = 1;
			break;
		}
		pthread_mutex_unlock(&rt->mu);
		if (!found)
			break;
		if (__atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE)) {
			ruleset6_body_release(&slot.body);
			ruleset6_body_release(&slot.item);
			break;
		}
		if (slot.kind == CROSS_RESTORE)
			do_restore(rt, &slot);
		else if (slot.kind == CROSS_CELL)
			do_cell(rt, &slot, waited);
		else if (slot.kind == CROSS_ENTITY)
			do_entity(rt, &slot);
		else if (do_attach(rt, slot.src, slot.dst, slot.x, slot.y, slot.back_x, slot.back_y,
				   &slot.body, 0, slot.src_owner, phase) != 0) {
			ruleset6_body_release(&slot.body);
			ruleset6_body_release(&slot.item);
			continue;
		}
		ruleset6_body_release(&slot.body);
		ruleset6_body_release(&slot.item);
	}
}

static void apply_releases(struct sim_runtime *rt, const uint32_t *snap, uint32_t nsnap)
{
	uint32_t i;

	for (i = 0; i < nsnap; i++) {
		uint32_t index = snap[i];
		uint32_t to;
		uint32_t from;
		uint32_t actors;
		uint32_t current;
		int on = 0;
		int d;

		pthread_mutex_lock(&rt->mu);
		if (rt->release_on[index] && leaf_owner(rt, index) == tls_worker) {
			to = rt->release_to[index];
			from = tls_worker;
			rt->release_on[index] = 0;
			if (rt->incoming[to] > 0)
				rt->incoming[to]--;
			on = 1;
		}
		pthread_mutex_unlock(&rt->mu);
		if (!on)
			continue;
		__atomic_store_n(&rt->dir[index].owner, to, __ATOMIC_RELEASE);
		pthread_mutex_lock(&rt->mu);
		rt->hold[index] = 2;
		for (d = 0; d < 4; d++)
			rt->hold[step_leaf(index, d)] = 2;
		pthread_mutex_unlock(&rt->mu);
		actors = count_actors(rt, rt->leaf[index].world);
		current = rt->sum_commands[index] + rt->sum_actors[index] + rt->sum_arrivals[index];
		if (current == 0)
			current = actors;
		admin_leaf(rt, index, current, actors);
		(void)from;
		if (rt->slab != NULL) {
			struct proto_action_queue *q = &rt->slab->leaf[index].queue;

			if (q->write_index != q->read_index)
				wake_worker(rt, to);
		}
		wake_worker(rt, to);
	}
}

static int worker_has_work(struct sim_runtime *rt, uint32_t worker, int *commands, int *arrivals,
			   int *gen, int *rels)
{
	uint32_t i;

	*commands = 0;
	*arrivals = 0;
	*gen = 0;
	*rels = 0;
	for (i = 0; i < SIM_LEAVES; i++) {
		if (leaf_owner(rt, i) != worker)
			continue;
		if (rt->slab != NULL &&
		    rt->slab->leaf[i].queue.write_index != rt->slab->leaf[i].queue.read_index)
			*commands = 1;
		if (rt->gen_state[i] == GEN_READY)
			*gen = 1;
		if (rt->release_on[i])
			*rels = 1;
	}
	for (i = 0; i < SIM_CROSS_CAP; i++) {
		if (rt->cross[i].state == CROSS_EMPTY)
			continue;
		if (leaf_owner(rt, rt->cross[i].dst) == worker ||
		    leaf_owner(rt, rt->cross[i].src) == worker)
			*arrivals = 1;
	}
	return *commands || *arrivals || *gen || *rels;
}

static void publish_stats(struct sim_runtime *rt, uint32_t worker, const uint32_t *snap, uint32_t nsnap,
			  uint64_t local_ns, uint64_t wait_ns)
{
	uint32_t i;

	pthread_mutex_lock(&rt->mu);
	rt->sum_local[worker] += local_ns;
	rt->sum_wait[worker] += wait_ns;
	for (i = 0; i < nsnap; i++) {
		uint32_t index = snap[i];
		int d;

		rt->sum_commands[index] += rt->leaf[index].tick_commands;
		rt->sum_arrivals[index] += rt->leaf[index].tick_arrivals;
		rt->sum_actors[index] = count_actors(rt, rt->leaf[index].world);
		{
			uint32_t face[4];

			memset(face, 0, sizeof face);
			if (rt->fns.face_actors != NULL && rt->leaf[index].world != NULL)
				rt->fns.face_actors(rt->leaf[index].world, face);
			for (d = 0; d < 4; d++)
				rt->sum_face[index][d] = face[d];
		}
		for (d = 0; d < 4; d++) {
			rt->sum_edge[index][d] += rt->leaf[index].tick_edge[d];
			rt->leaf[index].tick_edge[d] = 0;
		}
		rt->leaf[index].tick_commands = 0;
		rt->leaf[index].tick_arrivals = 0;
	}
	pthread_mutex_unlock(&rt->mu);
}

static int pause_behind(const struct sim_runtime *rt, uint32_t worker)
{
	uint64_t epoch;

	if (rt->stub || worker >= SIM_WORKERS)
		return 0;
	epoch = __atomic_load_n(&rt->pause_epoch, __ATOMIC_ACQUIRE);
	return epoch != rt->pause_seen[worker];
}

/* Close every present leaf once when the pause bit changes. The
 * stored epoch is the value observed before those closes, so a bump
 * during the loop is caught on the next tick. A phase stub does
 * not close: that would record a zeroed apply.
 */
static void catch_pause(struct sim_runtime *rt, uint32_t worker)
{
	uint64_t epoch;
	uint32_t i;

	if (rt->stub || worker >= SIM_WORKERS)
		return;
	epoch = __atomic_load_n(&rt->pause_epoch, __ATOMIC_ACQUIRE);
	if (epoch == rt->pause_seen[worker])
		return;
	for (i = 0; i < SIM_LEAVES; i++) {
		if (leaf_owner(rt, i) != worker)
			continue;
		if (!rt->leaf[i].present || rt->leaf[i].world == NULL)
			continue;
		close_leaf(rt, i);
	}
	rt->pause_seen[worker] = epoch;
}

static void worker_tick(struct sim_runtime *rt, uint32_t worker)
{
	uint32_t snap[SIM_LEAVES];
	uint32_t nsnap = 0;
	uint32_t i;
	uint8_t dirty[SIM_LEAVES];
	int commands = 0;
	int arrivals = 0;
	int gen = 0;
	int rels = 0;
	int paused = 0;
	uint64_t t0;
	uint64_t waited = 0;
	uint64_t local_ns;

	catch_pause(rt, worker);
	pthread_mutex_lock(&rt->mu);
	worker_has_work(rt, worker, &commands, &arrivals, &gen, &rels);
	pthread_mutex_unlock(&rt->mu);
	if (rt->region != NULL)
		paused = __atomic_load_n(&rt->region->paused, __ATOMIC_ACQUIRE) != 0;
	if (!commands && !arrivals && !gen) {
		if (rels) {
			for (i = 0; i < SIM_LEAVES; i++) {
				if (leaf_owner(rt, i) == worker)
					snap[nsnap++] = i;
			}
			apply_releases(rt, snap, nsnap);
		}
		return;
	}
	if (paused && !commands && !gen) {
		for (i = 0; i < SIM_LEAVES; i++) {
			if (leaf_owner(rt, i) == worker) {
				snap[nsnap++] = i;
				rt->owner_at_local[i] = worker;
			}
		}
		run_arrival(rt, snap, nsnap, &waited);
		for (i = 0; i < nsnap; i++)
			__atomic_store_n(&rt->dir[snap[i]].phase, 1u, __ATOMIC_RELEASE);
		apply_releases(rt, snap, nsnap);
		return;
	}
	for (i = 0; i < SIM_LEAVES; i++) {
		if (leaf_owner(rt, i) != worker)
			continue;
		snap[nsnap++] = i;
		rt->owner_at_local[i] = worker;
		__atomic_store_n(&rt->dir[i].phase, 0u, __ATOMIC_RELEASE);
		if (rt->gen_state[i] == GEN_READY)
			install_ready(rt, i);
	}
	if (nsnap == 0)
		return;
	if (rt->region != NULL &&
	    __atomic_exchange_n(&rt->region->reserved1, 0u, __ATOMIC_ACQ_REL) != 0)
		rt->full = 1;
	t0 = mono_ns();
	drain_local(rt, snap, nsnap, &waited);
	memset(dirty, 0, sizeof dirty);
	/* A command closes the leaf that ran it. Idle leaves stay
	 * published. A full request still closes every present leaf.
	 */
	for (i = 0; i < nsnap; i++) {
		if (rt->leaf[snap[i]].tick_commands > 0 ||
		    (rt->full && rt->leaf[snap[i]].world != NULL))
			dirty[snap[i]] = 1;
	}
	for (i = 0; i < nsnap; i++) {
		if (!dirty[snap[i]] || rt->leaf[snap[i]].world == NULL)
			continue;
		if (rt->stub)
			continue;
		close_leaf(rt, snap[i]);
	}
	mark_crosses_ready(rt, snap, nsnap);
	local_ns = mono_ns() - t0;
	if (local_ns > waited)
		local_ns -= waited;
	else
		local_ns = 0;
	{
		uint64_t arrive_wait = 0;

		run_arrival(rt, snap, nsnap, &arrive_wait);
		waited += arrive_wait;
	}
	publish_stats(rt, worker, snap, nsnap, local_ns, waited);
	rt->full = 0;
	apply_releases(rt, snap, nsnap);
}

struct worker_arg {
	struct sim_runtime *rt;
	uint32_t worker;
};

static void *worker_entry(void *arg)
{
	struct worker_arg pack = *(struct worker_arg *)arg;

	free(arg);
	tls_worker = pack.worker;
	for (;;) {
		if (__atomic_load_n(&pack.rt->stop, __ATOMIC_ACQUIRE))
			break;
		worker_tick(pack.rt, pack.worker);
		if (__atomic_load_n(&pack.rt->stop, __ATOMIC_ACQUIRE))
			break;
		if (pack.rt->slab == NULL)
			break;
		pthread_mutex_lock(&pack.rt->slab->wake[pack.worker].mu);
		if (!__atomic_load_n(&pack.rt->stop, __ATOMIC_ACQUIRE)) {
			struct timespec ts;
			int commands = 0;
			int arrivals = 0;
			int gen = 0;
			int rels = 0;

			pthread_mutex_lock(&pack.rt->mu);
			worker_has_work(pack.rt, pack.worker, &commands, &arrivals, &gen, &rels);
			pthread_mutex_unlock(&pack.rt->mu);
			if (!commands && !arrivals && !gen && !rels &&
			    !pause_behind(pack.rt, pack.worker)) {
				clock_gettime(CLOCK_REALTIME, &ts);
				ts.tv_nsec += 200000000L;
				if (ts.tv_nsec >= 1000000000L) {
					ts.tv_sec++;
					ts.tv_nsec -= 1000000000L;
				}
				pthread_cond_timedwait(&pack.rt->slab->wake[pack.worker].cv,
						       &pack.rt->slab->wake[pack.worker].mu, &ts);
			}
		}
		pthread_mutex_unlock(&pack.rt->slab->wake[pack.worker].mu);
	}
	return NULL;
}

static void *generate_main(void *arg)
{
	struct sim_runtime *rt = arg;

	for (;;) {
		uint32_t index = SIM_LEAVES;
		uint8_t paint[PROTO_SCAFFOLD6_PREVIEW];
		uint8_t north[10];
		uint8_t east[10];
		uint8_t south[10];
		uint8_t west[10];
		unsigned char *buf = NULL;
		size_t n = 0;
		uint32_t owner;
		int rc;

		pthread_mutex_lock(&rt->mu);
		while (!__atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE)) {
			uint32_t i;

			index = SIM_LEAVES;
			for (i = 0; i < SIM_LEAVES; i++) {
				if (rt->gen_state[i] == GEN_QUEUED) {
					index = i;
					rt->gen_state[i] = GEN_BUSY;
					break;
				}
			}
			if (index < SIM_LEAVES)
				break;
			pthread_cond_wait(&rt->gen_cv, &rt->mu);
		}
		pthread_mutex_unlock(&rt->mu);
		if (index >= SIM_LEAVES || __atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE))
			break;
		memcpy(paint, rt->dir[index].preview, sizeof paint);
		copy_border(rt, index, DIR_N, north);
		copy_border(rt, index, DIR_E, east);
		copy_border(rt, index, DIR_S, south);
		copy_border(rt, index, DIR_W, west);
		rc = -1;
		if (rt->fns.generate != NULL)
			rc = rt->fns.generate(rt->seed, index, paint, north, east, south, west, &buf, &n);
		pthread_mutex_lock(&rt->mu);
		if (rc == 0 && buf != NULL) {
			rt->gen_buf[index] = buf;
			rt->gen_n[index] = n;
			rt->gen_state[index] = GEN_READY;
			rt->gen_calls++;
		} else {
			free(buf);
			rt->gen_state[index] = GEN_IDLE;
		}
		owner = leaf_owner(rt, index);
		pthread_cond_broadcast(&rt->gen_cv);
		pthread_mutex_unlock(&rt->mu);
		wake_worker(rt, owner);
	}
	return NULL;
}

static void post_decide(struct sim_runtime *rt, const struct sim_decide_out *out)
{
	uint32_t i = 0;

	while (i < out->n) {
		uint32_t from = out->move[i].from_owner;
		uint32_t to = out->move[i].to_owner;
		uint32_t j = i;
		int posted = 0;

		while (j < out->n && out->move[j].from_owner == from && out->move[j].to_owner == to)
			j++;
		pthread_mutex_lock(&rt->mu);
		if (rt->incoming[to] >= 1u) {
			pthread_mutex_unlock(&rt->mu);
			i = j;
			continue;
		}
		rt->incoming[to]++;
		for (; i < j; i++) {
			uint32_t leaf = out->move[i].leaf;

			if (rt->release_on[leaf])
				continue;
			rt->release_on[leaf] = 1;
			rt->release_to[leaf] = to;
			rt->released_window[leaf] = 1;
			posted = 1;
		}
		pthread_mutex_unlock(&rt->mu);
		if (posted)
			wake_worker(rt, from);
	}
}

static void balancer_once(struct sim_runtime *rt)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t i;
	int d;
	int paused = 0;

	if (rt->region != NULL)
		paused = __atomic_load_n(&rt->region->paused, __ATOMIC_ACQUIRE) != 0;
	memset(&in, 0, sizeof in);
	in.paused = paused;
	pthread_mutex_lock(&rt->mu);
	for (i = 0; i < SIM_WORKERS; i++) {
		in.worker[i].local_ns = rt->sum_local[i];
		in.worker[i].wait_ns = rt->sum_wait[i];
		in.adopt_full[i] = rt->incoming[i] >= 1u;
	}
	for (i = 0; i < SIM_LEAVES; i++) {
		in.leaf[i].commands = rt->sum_commands[i];
		in.leaf[i].actors = rt->sum_actors[i];
		in.leaf[i].arrivals = rt->sum_arrivals[i];
		in.leaf[i].owner = leaf_owner(rt, i);
		for (d = 0; d < 4; d++) {
			in.leaf[i].edge[d] = rt->sum_edge[i][d];
			in.leaf[i].face[d] = rt->sum_face[i][d];
		}
		in.released[i] = rt->released_window[i];
		in.release_waiting[i] = rt->release_on[i] ? 1u : 0u;
		in.hold[i] = rt->hold[i];
	}
	pthread_mutex_unlock(&rt->mu);
	if (sim_decide(&in, &out) != 0)
		return;
	if (out.skipped)
		return;
	pthread_mutex_lock(&rt->mu);
	for (i = 0; i < SIM_WORKERS; i++) {
		rt->sum_local[i] = 0;
		rt->sum_wait[i] = 0;
	}
	for (i = 0; i < SIM_LEAVES; i++) {
		rt->sum_commands[i] = 0;
		rt->sum_actors[i] = 0;
		rt->sum_arrivals[i] = 0;
		for (d = 0; d < 4; d++) {
			rt->sum_edge[i][d] = 0;
			rt->sum_face[i][d] = 0;
		}
		rt->released_window[i] = 0;
		if (rt->hold[i] > 0)
			rt->hold[i]--;
	}
	pthread_mutex_unlock(&rt->mu);
	post_decide(rt, &out);
}

static void *balancer_main(void *arg)
{
	struct sim_runtime *rt = arg;

	while (!__atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE)) {
		struct timespec ts;

		pthread_mutex_lock(&rt->bal_mu);
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 1;
		if (!__atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE))
			pthread_cond_timedwait(&rt->bal_cv, &rt->bal_mu, &ts);
		pthread_mutex_unlock(&rt->bal_mu);
		if (__atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE))
			break;
		balancer_once(rt);
	}
	return NULL;
}

static void *flush_main(void *arg)
{
	struct sim_runtime *rt = arg;

	for (;;) {
		unsigned char *bytes = NULL;
		size_t n = 0;
		uint32_t index = SIM_LEAVES;
		char path[PATH_MAX];
		int nw;
		int ok = 1;

		pthread_mutex_lock(&rt->flush_mu);
		for (;;) {
			uint32_t i;

			if (__atomic_load_n(&rt->stop, __ATOMIC_ACQUIRE)) {
				for (i = 0; i < SIM_LEAVES; i++) {
					if (!rt->flush_pending[i])
						continue;
					bytes = rt->flush_buf[i];
					n = rt->flush_n[i];
					rt->flush_buf[i] = NULL;
					rt->flush_n[i] = 0;
					rt->flush_pending[i] = 0;
					index = i;
					break;
				}
				if (index >= SIM_LEAVES) {
					rt->flush_exited = 1;
					pthread_cond_broadcast(&rt->flush_cv);
					pthread_mutex_unlock(&rt->flush_mu);
					return NULL;
				}
				break;
			}
			for (i = 0; i < SIM_LEAVES; i++) {
				if (!rt->flush_pending[i])
					continue;
				bytes = rt->flush_buf[i];
				n = rt->flush_n[i];
				rt->flush_buf[i] = NULL;
				rt->flush_n[i] = 0;
				rt->flush_pending[i] = 0;
				index = i;
				break;
			}
			if (index < SIM_LEAVES)
				break;
			pthread_cond_wait(&rt->flush_cv, &rt->flush_mu);
		}
		pthread_mutex_unlock(&rt->flush_mu);
		if (bytes == NULL)
			continue;
		nw = snprintf(path, sizeof path, "%s/leaf/%u.str", rt->store, index);
		if (nw < 0 || (size_t)nw >= sizeof path || ensure_leaf_dir(rt->store) != 0 ||
		    write_store(path, bytes, n) != 0)
			ok = 0;
		free(bytes);
		if (!ok && rt->fns.save_result != NULL)
			rt->fns.save_result(0);
	}
}

static int read_scaffold_file(const char *path, unsigned char **out, size_t *n_out)
{
	int fd;
	struct stat st;
	unsigned char *buf;
	size_t got = 0;

	fd = open(path, O_RDONLY | O_CLOEXEC);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) != 0 || st.st_size < 0) {
		close(fd);
		return -1;
	}
	buf = malloc((size_t)st.st_size);
	if (buf == NULL) {
		close(fd);
		return -1;
	}
	while (got < (size_t)st.st_size) {
		ssize_t n = read(fd, buf + got, (size_t)st.st_size - got);

		if (n < 0) {
			if (errno == EINTR)
				continue;
			free(buf);
			close(fd);
			return -1;
		}
		if (n == 0)
			break;
		got += (size_t)n;
	}
	close(fd);
	if (got != (size_t)st.st_size) {
		free(buf);
		return -1;
	}
	*out = buf;
	*n_out = got;
	return 0;
}

struct sim_runtime *sim_runtime_open(const struct sim_runtime_cfg *cfg)
{
	struct sim_runtime *rt;
	unsigned char *file = NULL;
	size_t file_n = 0;
	struct proto_scaffold6_hdr hdr;
	char path[PATH_MAX];
	uint32_t stride;
	size_t bytes;
	uint32_t i;
	int n;

	if (cfg == NULL || cfg->store_dir == NULL || cfg->store_dir[0] == '\0')
		return NULL;
	rt = calloc(1, sizeof *rt);
	if (rt == NULL)
		return NULL;
	rt->fns = cfg->fns;
	rt->admin = cfg->admin;
	rt->admin_ud = cfg->admin_ud;
	rt->note = cfg->note;
	rt->region = cfg->region;
	rt->flush_on = cfg->flush_on;
	rt->stub = cfg->stub;
	rt->scaffold_fd = cfg->scaffold_fd;
	rt->queue_fd = cfg->queue_fd;
	for (i = 0; i < SIM_LEAVES; i++)
		rt->owner_at_local[i] = 0xffffffffu;
	n = snprintf(rt->store, sizeof rt->store, "%s", cfg->store_dir);
	if (n < 0 || (size_t)n >= sizeof rt->store) {
		free(rt);
		return NULL;
	}
	n = snprintf(path, sizeof path, "%s/scaffold", cfg->store_dir);
	if (n < 0 || (size_t)n >= sizeof path || read_scaffold_file(path, &file, &file_n) != 0) {
		say(rt, "scaffold file missing");
		free(rt);
		return NULL;
	}
	if (file_n != 1624u || file_n < sizeof hdr) {
		say(rt, "scaffold file length");
		free(file);
		free(rt);
		return NULL;
	}
	memcpy(&hdr, file, sizeof hdr);
	if (hdr.magic != PROTO_SCAFFOLD6_MAGIC || hdr.version != PROTO_SCAFFOLD6_VERSION ||
	    hdr.side != SIM_SIDE || hdr.leaves_wide != SIM_WIDE || hdr.branch_tile != 2u ||
	    hdr.reserved != 0) {
		say(rt, "scaffold file rejected");
		free(file);
		free(rt);
		return NULL;
	}
	rt->seed = hdr.seed;
	stride = proto_scaffold_stride(proto_map6_image_bytes(SIM_SIDE * SIM_SIDE));
	bytes = proto_scaffold_mem_bytes(stride);
	rt->stride = stride;
	if (ftruncate(cfg->scaffold_fd, (off_t)bytes) != 0 ||
	    ftruncate(cfg->queue_fd, (off_t)sizeof(struct proto_queue_slab)) != 0) {
		say(rt, "memfd truncate failed");
		free(file);
		free(rt);
		return NULL;
	}
	rt->base = mmap(NULL, bytes, PROT_READ | PROT_WRITE, MAP_SHARED, cfg->scaffold_fd, 0);
	rt->base_bytes = bytes;
	rt->slab_bytes = sizeof(struct proto_queue_slab);
	rt->slab = mmap(NULL, rt->slab_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, cfg->queue_fd, 0);
	if (rt->base == MAP_FAILED || rt->slab == MAP_FAILED) {
		say(rt, "memfd map failed");
		free(file);
		free(rt);
		return NULL;
	}
	memset(rt->base, 0, sizeof(struct proto_scaffold_mem_hdr) +
				    (size_t)SIM_LEAVES * sizeof(struct proto_scaffold_leaf));
	{
		struct proto_scaffold_mem_hdr *mem = rt->base;

		mem->magic = PROTO_SCAFFOLD_MEM_MAGIC;
		mem->version = (uint16_t)PROTO_SCAFFOLD_MEM_VERSION;
		mem->side = SIM_SIDE;
		mem->leaves_wide = SIM_WIDE;
		mem->branch_tile = 2;
		mem->worker_count = SIM_WORKERS;
		mem->seed = hdr.seed;
		mem->leaf_count = SIM_LEAVES;
		mem->stride = stride;
		mem->images_off = proto_scaffold_images_off();
	}
	rt->dir = (struct proto_scaffold_leaf *)((unsigned char *)rt->base +
						 sizeof(struct proto_scaffold_mem_hdr));
	for (i = 0; i < SIM_LEAVES; i++) {
		memset(&rt->dir[i], 0, sizeof rt->dir[i]);
		memcpy(rt->dir[i].preview, file + sizeof hdr + (size_t)i * PROTO_SCAFFOLD6_PREVIEW,
		       PROTO_SCAFFOLD6_PREVIEW);
		rt->dir[i].owner = sim_cold_owner(i);
		rt->dir[i].phase = 0;
		rt->dir[i].present = 0;
		rt->dir[i].front = 0;
		rt->dir[i].sequence = 0;
	}
	free(file);
	if (proto_queue_slab_init(rt->slab) != 0) {
		say(rt, "queue slab init failed");
		free(rt);
		return NULL;
	}
	pthread_mutex_init(&rt->mu, NULL);
	pthread_cond_init(&rt->gen_cv, NULL);
	pthread_cond_init(&rt->cross_cv, NULL);
	pthread_mutex_init(&rt->flush_mu, NULL);
	pthread_cond_init(&rt->flush_cv, NULL);
	pthread_mutex_init(&rt->bal_mu, NULL);
	pthread_cond_init(&rt->bal_cv, NULL);
	pthread_mutex_init(&rt->entity_mu, NULL);
	if (!rt->stub) {
		for (i = 0; i < SIM_LEAVES; i++) {
			void *state = NULL;
			uint64_t nbytes = 0;
			int nw;

			nw = snprintf(path, sizeof path, "%s/leaf/%u.str", cfg->store_dir, i);
			if (nw < 0 || (size_t)nw >= sizeof path)
				continue;
			if (access(path, R_OK) != 0)
				continue;
			rt->leaf[i].on_disk = 1;
			if (rt->fns.load == NULL || rt->fns.load(path, &state, &nbytes) != 0) {
				say(rt, "leaf load failed");
				free(rt);
				return NULL;
			}
			rt->leaf[i].world = state;
			rt->leaf[i].image_bytes = nbytes;
			rt->leaf[i].present = 1;
			refresh_entities(rt, i);
			if (nbytes > 0 && nbytes <= stride) {
				void *dst = proto_scaffold_image(rt->base, i, 0);

				memcpy(dst, state, (size_t)nbytes);
			}
			__atomic_store_n(&rt->dir[i].present, 1u, __ATOMIC_RELEASE);
		}
	}
	if (rt->region != NULL) {
		rt->region->map[0].nbytes = bytes;
		rt->region->map[0].front_offset = 0;
	}
	return rt;
}

int sim_runtime_start(struct sim_runtime *rt)
{
	uint32_t i;

	if (rt == NULL)
		return -1;
	if (rt->flush_on) {
		if (pthread_create(&rt->flush_thr, NULL, flush_main, rt) != 0)
			return -1;
		rt->flush_started = 1;
	}
	for (i = 0; i < SIM_WORKERS; i++) {
		struct worker_arg *pack = malloc(sizeof *pack);

		if (pack == NULL)
			return -1;
		pack->rt = rt;
		pack->worker = i;
		if (pthread_create(&rt->worker[i], NULL, worker_entry, pack) != 0) {
			free(pack);
			return -1;
		}
		rt->workers_on++;
	}
	if (!rt->stub && rt->fns.generate != NULL) {
		if (pthread_create(&rt->generate_thr, NULL, generate_main, rt) != 0)
			return -1;
		rt->generate_on = 1;
	}
	if (pthread_create(&rt->balancer_thr, NULL, balancer_main, rt) != 0)
		return -1;
	rt->balancer_on = 1;
	return 0;
}

void sim_runtime_shutdown(struct sim_runtime *rt)
{
	uint32_t i;

	if (rt == NULL)
		return;
	__atomic_store_n(&rt->stop, 1, __ATOMIC_RELEASE);
	pthread_mutex_lock(&rt->mu);
	pthread_cond_broadcast(&rt->gen_cv);
	pthread_cond_broadcast(&rt->cross_cv);
	pthread_mutex_unlock(&rt->mu);
	pthread_mutex_lock(&rt->bal_mu);
	pthread_cond_broadcast(&rt->bal_cv);
	pthread_mutex_unlock(&rt->bal_mu);
	if (rt->slab != NULL) {
		for (i = 0; i < SIM_WORKERS; i++) {
			pthread_mutex_lock(&rt->slab->wake[i].mu);
			pthread_cond_broadcast(&rt->slab->wake[i].cv);
			pthread_mutex_unlock(&rt->slab->wake[i].mu);
		}
	}
	for (i = 0; i < (uint32_t)rt->workers_on; i++)
		pthread_join(rt->worker[i], NULL);
	rt->workers_on = 0;
	for (i = 0; i < SIM_CROSS_CAP; i++) {
		ruleset6_body_release(&rt->cross[i].body);
		ruleset6_body_release(&rt->cross[i].item);
	}
	if (rt->generate_on) {
		pthread_join(rt->generate_thr, NULL);
		rt->generate_on = 0;
	}
	if (rt->balancer_on) {
		pthread_join(rt->balancer_thr, NULL);
		rt->balancer_on = 0;
	}
	if (rt->flush_started) {
		struct timespec ts;

		pthread_mutex_lock(&rt->flush_mu);
		pthread_cond_broadcast(&rt->flush_cv);
		clock_gettime(CLOCK_REALTIME, &ts);
		ts.tv_sec += 5;
		while (!rt->flush_exited) {
			if (pthread_cond_timedwait(&rt->flush_cv, &rt->flush_mu, &ts) == ETIMEDOUT)
				break;
		}
		pthread_mutex_unlock(&rt->flush_mu);
		pthread_join(rt->flush_thr, NULL);
		rt->flush_started = 0;
	}
}

struct proto_queue_slab *sim_runtime_slab(struct sim_runtime *rt)
{
	return rt == NULL ? NULL : rt->slab;
}

uint32_t sim_runtime_present(const struct sim_runtime *rt, uint32_t leaf)
{
	if (rt == NULL || leaf >= SIM_LEAVES)
		return 0;
	return rt->leaf[leaf].present ? 1u : 0u;
}

uint32_t sim_runtime_owner(const struct sim_runtime *rt, uint32_t leaf)
{
	if (rt == NULL || leaf >= SIM_LEAVES)
		return 0;
	return leaf_owner(rt, leaf);
}

uint32_t sim_runtime_phase(const struct sim_runtime *rt, uint32_t leaf)
{
	if (rt == NULL || leaf >= SIM_LEAVES)
		return 0;
	return __atomic_load_n(&rt->dir[leaf].phase, __ATOMIC_ACQUIRE);
}

uint32_t sim_runtime_gen_calls(const struct sim_runtime *rt)
{
	if (rt == NULL)
		return 0;
	return __atomic_load_n(&rt->gen_calls, __ATOMIC_ACQUIRE);
}

int sim_test_result_ok(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint64_t actor)
{
	const unsigned char *image;
	const struct proto_map6_chunk *chunk;
	const struct proto_map6_tail *tail;
	const struct proto_map6_pub *pubs;
	const struct proto_map6_result *results;
	size_t off;
	size_t need;
	uint32_t i;

	if (rt == NULL || leaf >= SIM_LEAVES || rt->leaf[leaf].world == NULL)
		return 0;
	image = rt->leaf[leaf].world;
	chunk = (const struct proto_map6_chunk *)image;
	if (chunk->magic != PROTO_MAP6_MAGIC || chunk->cell_count > PROTO_MAP6_CELL_CAP)
		return 0;
	off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
	      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object);
	need = off + sizeof *tail + (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map6_pub) +
	       (size_t)PROTO_MAP6_RESULT_CAP * sizeof(struct proto_map6_result);
	if (rt->leaf[leaf].image_bytes != 0 && need > rt->leaf[leaf].image_bytes)
		return 0;
	tail = (const struct proto_map6_tail *)(image + off);
	if (tail->result_count > PROTO_MAP6_RESULT_CAP)
		return 0;
	pubs = (const struct proto_map6_pub *)(tail + 1);
	results = (const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	for (i = 0; i < tail->result_count; i++) {
		if (results[i].seq == seq && results[i].actor_id == actor &&
		    results[i].result_code == (uint16_t)PROTO_RESULT_OK)
			return 1;
	}
	return 0;
}

int sim_test_result_agent(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint64_t actor,
			  uint64_t *agent)
{
	const unsigned char *image;
	const struct proto_map6_chunk *chunk;
	const struct proto_map6_tail *tail;
	const struct proto_map6_pub *pubs;
	const struct proto_map6_result *results;
	size_t off;
	size_t need;
	uint32_t i;

	if (rt == NULL || agent == NULL || leaf >= SIM_LEAVES || rt->leaf[leaf].world == NULL)
		return 0;
	image = rt->leaf[leaf].world;
	chunk = (const struct proto_map6_chunk *)image;
	if (chunk->magic != PROTO_MAP6_MAGIC || chunk->cell_count > PROTO_MAP6_CELL_CAP)
		return 0;
	off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
	      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object);
	need = off + sizeof *tail + (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map6_pub) +
	       (size_t)PROTO_MAP6_RESULT_CAP * sizeof(struct proto_map6_result);
	if (rt->leaf[leaf].image_bytes != 0 && need > rt->leaf[leaf].image_bytes)
		return 0;
	tail = (const struct proto_map6_tail *)(image + off);
	if (tail->result_count > PROTO_MAP6_RESULT_CAP)
		return 0;
	pubs = (const struct proto_map6_pub *)(tail + 1);
	results = (const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	for (i = 0; i < tail->result_count; i++) {
		if (results[i].seq == seq && results[i].actor_id == actor &&
		    results[i].result_code == (uint16_t)PROTO_RESULT_OK) {
			*agent = results[i].agent_version;
			return 1;
		}
	}
	return 0;
}

int sim_test_pub_agent(struct sim_runtime *rt, uint32_t leaf, uint64_t account, uint64_t *agent)
{
	const unsigned char *image;
	const struct proto_map6_chunk *chunk;
	const struct proto_map6_tail *tail;
	const struct proto_map6_pub *pubs;
	size_t off;
	size_t need;
	uint32_t i;

	if (rt == NULL || agent == NULL || leaf >= SIM_LEAVES || rt->leaf[leaf].world == NULL)
		return 0;
	image = rt->leaf[leaf].world;
	chunk = (const struct proto_map6_chunk *)image;
	if (chunk->magic != PROTO_MAP6_MAGIC || chunk->cell_count > PROTO_MAP6_CELL_CAP)
		return 0;
	off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
	      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object);
	need = off + sizeof *tail + (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map6_pub);
	if (rt->leaf[leaf].image_bytes != 0 && need > rt->leaf[leaf].image_bytes)
		return 0;
	tail = (const struct proto_map6_tail *)(image + off);
	if (tail->pub_count > PROTO_MAP6_OBJECT_CAP)
		return 0;
	pubs = (const struct proto_map6_pub *)(tail + 1);
	for (i = 0; i < tail->pub_count; i++) {
		if (pubs[i].account_id != account)
			continue;
		*agent = pubs[i].agent_version;
		return 1;
	}
	return 0;
}

int sim_test_leaf_clock(struct sim_runtime *rt, uint32_t leaf, uint64_t *tick)
{
	uint64_t gen = 0;
	uint64_t world = 0;

	if (rt == NULL || leaf >= SIM_LEAVES || tick == NULL || rt->fns.clock == NULL)
		return -1;
	if (rt->leaf[leaf].world == NULL)
		return -1;
	if (rt->fns.use != NULL)
		rt->fns.use(rt->leaf[leaf].world);
	rt->fns.clock(tick, &gen, &world);
	return 0;
}

int sim_runtime_clock(struct sim_runtime *rt, uint64_t *tick, uint64_t *gen, uint64_t *world)
{
	uint32_t i;

	if (rt == NULL || tick == NULL || gen == NULL || world == NULL || rt->fns.clock == NULL)
		return -1;
	for (i = 0; i < SIM_LEAVES; i++) {
		if (rt->leaf[i].world == NULL)
			continue;
		if (rt->fns.use != NULL)
			rt->fns.use(rt->leaf[i].world);
		rt->fns.clock(tick, gen, world);
		return 0;
	}
	*tick = 0;
	*gen = 0;
	*world = 0;
	return 0;
}

int sim_runtime_find_actor(struct sim_runtime *rt, uint64_t actor, uint32_t *leaf, int32_t *x,
			   int32_t *y)
{
	uint32_t i;

	if (rt == NULL || leaf == NULL || x == NULL || y == NULL)
		return -1;
	for (i = 0; i < SIM_LEAVES; i++) {
		uint64_t object_id = 0;

		if (rt->leaf[i].world == NULL)
			continue;
		if (locate_actor(rt, rt->leaf[i].world, actor, x, y, &object_id) == 0) {
			*leaf = i;
			return 0;
		}
	}
	return -1;
}

int sim_test_push(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *slot)
{
	return push_slot(rt, leaf, slot);
}

int sim_test_request_release(struct sim_runtime *rt, uint32_t leaf, uint32_t to_owner)
{
	uint32_t from;

	if (rt == NULL || leaf >= SIM_LEAVES || to_owner >= SIM_WORKERS)
		return -1;
	from = leaf_owner(rt, leaf);
	pthread_mutex_lock(&rt->mu);
	if (rt->incoming[to_owner] >= 1u && !rt->release_on[leaf]) {
		pthread_mutex_unlock(&rt->mu);
		return -1;
	}
	if (!rt->release_on[leaf])
		rt->incoming[to_owner]++;
	rt->release_on[leaf] = 1;
	rt->release_to[leaf] = to_owner;
	pthread_mutex_unlock(&rt->mu);
	wake_worker(rt, from);
	return 0;
}

void sim_test_set_world(struct sim_runtime *rt, uint32_t leaf, void *world)
{
	if (rt == NULL || leaf >= SIM_LEAVES)
		return;
	rt->leaf[leaf].world = world;
	rt->leaf[leaf].present = world != NULL;
	__atomic_store_n(&rt->dir[leaf].present, world != NULL ? 1u : 0u, __ATOMIC_RELEASE);
}

uint32_t sim_test_owner_at_local(const struct sim_runtime *rt, uint32_t leaf)
{
	if (rt == NULL || leaf >= SIM_LEAVES)
		return 0xffffffffu;
	return rt->owner_at_local[leaf];
}

uint32_t sim_test_attach_count(const struct sim_runtime *rt)
{
	if (rt == NULL)
		return 0;
	return rt->attach_n;
}

int sim_test_attach_at(const struct sim_runtime *rt, uint32_t index, struct sim_attach_trace *out)
{
	if (rt == NULL || out == NULL || index >= rt->attach_n)
		return -1;
	*out = rt->attach_log[index];
	return 0;
}

uint32_t sim_test_cell_count(const struct sim_runtime *rt)
{
	if (rt == NULL)
		return 0;
	return rt->cell_n;
}

int sim_test_cell_at(const struct sim_runtime *rt, uint32_t index, struct sim_cell_trace *out)
{
	if (rt == NULL || out == NULL || index >= rt->cell_n)
		return -1;
	*out = rt->cell_log[index];
	return 0;
}

static const struct proto_map6_chunk *live_chunk(const struct sim_runtime *rt, uint32_t leaf)
{
	const struct proto_map6_chunk *chunk;

	if (rt == NULL || leaf >= SIM_LEAVES || rt->leaf[leaf].world == NULL)
		return NULL;
	chunk = rt->leaf[leaf].world;
	if (chunk->magic != PROTO_MAP6_MAGIC || chunk->cell_count > PROTO_MAP6_CELL_CAP)
		return NULL;
	return chunk;
}

static const struct proto_map_object *live_objects(const struct proto_map6_chunk *chunk, uint32_t *n)
{
	const unsigned char *image = (const unsigned char *)chunk;

	*n = chunk->object_count;
	if (*n > PROTO_MAP6_OBJECT_CAP)
		*n = 0;
	return (const struct proto_map_object *)(image + sizeof *chunk +
						 (size_t)chunk->cell_count *
							 sizeof(struct proto_map6_cell));
}

int sim_test_flags(struct sim_runtime *rt, uint32_t leaf, uint32_t *flags)
{
	const struct proto_map6_chunk *chunk = live_chunk(rt, leaf);

	if (chunk == NULL || flags == NULL)
		return -1;
	*flags = chunk->flags;
	return 0;
}

int sim_test_sequence(struct sim_runtime *rt, uint32_t leaf, uint32_t *sequence)
{
	if (rt == NULL || leaf >= SIM_LEAVES || sequence == NULL || rt->dir == NULL)
		return -1;
	*sequence = __atomic_load_n(&rt->dir[leaf].sequence, __ATOMIC_ACQUIRE);
	return 0;
}

int sim_test_result_is(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint64_t actor,
		       uint16_t code)
{
	const unsigned char *image;
	const struct proto_map6_chunk *chunk;
	const struct proto_map6_tail *tail;
	const struct proto_map6_pub *pubs;
	const struct proto_map6_result *results;
	size_t off;
	size_t need;
	uint32_t i;

	chunk = live_chunk(rt, leaf);
	if (chunk == NULL)
		return 0;
	image = (const unsigned char *)chunk;
	off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
	      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object);
	need = off + sizeof *tail + (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map6_pub) +
	       (size_t)PROTO_MAP6_RESULT_CAP * sizeof(struct proto_map6_result);
	if (rt->leaf[leaf].image_bytes != 0 && need > rt->leaf[leaf].image_bytes)
		return 0;
	tail = (const struct proto_map6_tail *)(image + off);
	if (tail->result_count > PROTO_MAP6_RESULT_CAP)
		return 0;
	pubs = (const struct proto_map6_pub *)(tail + 1);
	results = (const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	for (i = 0; i < tail->result_count; i++) {
		if (results[i].seq == seq && results[i].actor_id == actor &&
		    results[i].result_code == code)
			return 1;
	}
	return 0;
}

int sim_test_result_token(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint64_t actor,
			  char *token, size_t cap)
{
	const unsigned char *image;
	const struct proto_map6_chunk *chunk;
	const struct proto_map6_tail *tail;
	const struct proto_map6_pub *pubs;
	const struct proto_map6_result *results;
	size_t off;
	size_t need;
	uint32_t i;

	chunk = live_chunk(rt, leaf);
	if (chunk == NULL || token == NULL || cap < 2)
		return 0;
	image = (const unsigned char *)chunk;
	off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
	      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object);
	need = off + sizeof *tail + (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map6_pub) +
	       (size_t)PROTO_MAP6_RESULT_CAP * sizeof(struct proto_map6_result);
	if (rt->leaf[leaf].image_bytes != 0 && need > rt->leaf[leaf].image_bytes)
		return 0;
	tail = (const struct proto_map6_tail *)(image + off);
	if (tail->result_count > PROTO_MAP6_RESULT_CAP)
		return 0;
	pubs = (const struct proto_map6_pub *)(tail + 1);
	results = (const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	for (i = 0; i < tail->result_count; i++) {
		uint16_t n;

		if (results[i].seq != seq || results[i].actor_id != actor ||
		    results[i].result_code != (uint16_t)PROTO_RESULT_OK)
			continue;
		n = results[i].token_len;
		if (n > PROTO_RESUME_TOKEN_MAX)
			n = (uint16_t)PROTO_RESUME_TOKEN_MAX;
		if ((size_t)n + 1u > cap)
			return 0;
		if (n != 0)
			memcpy(token, results[i].resume_token, n);
		token[n] = '\0';
		return 1;
	}
	return 0;
}

int sim_test_kind_at(struct sim_runtime *rt, uint32_t leaf, uint32_t designation, int32_t x,
		     int32_t y, uint64_t *object_id)
{
	const struct proto_map6_chunk *chunk = live_chunk(rt, leaf);
	const struct proto_map_object *objs;
	uint32_t n = 0;
	uint32_t i;

	if (chunk == NULL)
		return 0;
	objs = live_objects(chunk, &n);
	for (i = 0; i < n; i++) {
		if (objs[i].designation_id != designation || objs[i].x != x || objs[i].y != y)
			continue;
		if ((objs[i].flags & (uint32_t)PROTO_OBJECT_CARRIED) != 0)
			continue;
		if (object_id != NULL)
			*object_id = objs[i].object_id;
		return 1;
	}
	return 0;
}

/* Meat stays out of the object list. A pack row is the carried record.
 * A body that publishes a view also sets PROTO_OBJECT_CARRIED.
 */
int sim_test_carried(struct sim_runtime *rt, uint32_t leaf, uint32_t designation)
{
	const struct proto_map6_chunk *chunk = live_chunk(rt, leaf);
	const struct proto_map_object *objs;
	const unsigned char *image;
	const struct proto_map6_tail *tail;
	const struct proto_map6_pub *pubs;
	const struct proto_map6_result *results;
	const struct proto_map6_cargos *cargos;
	size_t off;
	size_t need;
	uint32_t n = 0;
	uint32_t i;
	uint32_t packs;

	if (chunk == NULL)
		return 0;
	objs = live_objects(chunk, &n);
	for (i = 0; i < n; i++) {
		if (objs[i].designation_id != designation)
			continue;
		if ((objs[i].flags & (uint32_t)PROTO_OBJECT_CARRIED) != 0)
			return 1;
	}
	image = (const unsigned char *)chunk;
	off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
	      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object);
	need = off + sizeof *tail + (size_t)PROTO_MAP6_OBJECT_CAP * sizeof *pubs +
	       (size_t)PROTO_MAP6_RESULT_CAP * sizeof *results + sizeof *cargos;
	if (rt->leaf[leaf].image_bytes != 0 && need > rt->leaf[leaf].image_bytes)
		return 0;
	tail = (const struct proto_map6_tail *)(image + off);
	pubs = (const struct proto_map6_pub *)(tail + 1);
	results = (const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	cargos = (const struct proto_map6_cargos *)(results + PROTO_MAP6_RESULT_CAP);
	packs = cargos->pack_count;
	if (packs > PROTO_MAP6_CARGO_PACKS)
		return 0;
	for (i = 0; i < packs; i++) {
		uint32_t count = cargos->packs[i].count;
		uint32_t k;

		if (count > PROTO_MAP6_CARGO_CAP)
			count = PROTO_MAP6_CARGO_CAP;
		for (k = 0; k < count; k++) {
			if (cargos->packs[i].items[k].designation_id == designation)
				return 1;
		}
	}
	return 0;
}

int sim_test_pack_at(struct sim_runtime *rt, uint32_t leaf, uint64_t pack_key, uint32_t index,
		     uint64_t *object_id, uint32_t *kind)
{
	const struct proto_map6_chunk *chunk = live_chunk(rt, leaf);
	const unsigned char *image;
	const struct proto_map6_tail *tail;
	const struct proto_map6_pub *pubs;
	const struct proto_map6_result *results;
	const struct proto_map6_cargos *cargos;
	size_t off;
	size_t need;
	uint32_t i;

	if (chunk == NULL || object_id == NULL)
		return 0;
	image = (const unsigned char *)chunk;
	off = sizeof *chunk + (size_t)chunk->cell_count * sizeof(struct proto_map6_cell) +
	      (size_t)PROTO_MAP6_OBJECT_CAP * sizeof(struct proto_map_object);
	need = off + sizeof *tail + (size_t)PROTO_MAP6_OBJECT_CAP * sizeof *pubs +
	       (size_t)PROTO_MAP6_RESULT_CAP * sizeof *results + sizeof *cargos;
	if (rt->leaf[leaf].image_bytes != 0 && need > rt->leaf[leaf].image_bytes)
		return 0;
	tail = (const struct proto_map6_tail *)(image + off);
	pubs = (const struct proto_map6_pub *)(tail + 1);
	results = (const struct proto_map6_result *)(pubs + PROTO_MAP6_OBJECT_CAP);
	cargos = (const struct proto_map6_cargos *)(results + PROTO_MAP6_RESULT_CAP);
	if (cargos->pack_count > PROTO_MAP6_CARGO_PACKS)
		return 0;
	for (i = 0; i < cargos->pack_count; i++) {
		uint32_t count = cargos->packs[i].count;

		if (cargos->packs[i].account_id != pack_key)
			continue;
		if (count > PROTO_MAP6_CARGO_CAP)
			count = PROTO_MAP6_CARGO_CAP;
		if (index >= count)
			return 0;
		*object_id = cargos->packs[i].items[index].object_id;
		if (kind != NULL)
			*kind = cargos->packs[i].items[index].designation_id;
		return 1;
	}
	return 0;
}

int sim_test_entity_leaf(struct sim_runtime *rt, uint64_t object_id, uint32_t *leaf)
{
	uint32_t i;
	uint32_t rows;

	if (rt == NULL || leaf == NULL || object_id == 0)
		return -1;
	rows = SIM_LEAVES * SIM_LEAF_ENTITIES;
	pthread_mutex_lock(&rt->entity_mu);
	for (i = 0; i < rows; i++) {
		if (rt->entity[i].id != object_id)
			continue;
		*leaf = rt->entity[i].leaf;
		pthread_mutex_unlock(&rt->entity_mu);
		return 0;
	}
	pthread_mutex_unlock(&rt->entity_mu);
	return -1;
}

uint32_t sim_test_worker(void)
{
	return tls_worker;
}

uint32_t sim_test_queue_depth(struct sim_runtime *rt, uint32_t leaf)
{
	struct proto_action_queue *q;

	if (rt == NULL || rt->slab == NULL || leaf >= SIM_LEAVES)
		return 0;
	q = &rt->slab->leaf[leaf].queue;
	return q->write_index - q->read_index;
}
