/* Scaffold runtime. Workers, generate, flush, and the balancer.
 * The daemon in simulation.c drives this. Tests call decide and
 * the runtime without MySQL. docs/architecture/simulation-daemon.md.
 */

#ifndef SIMULATION_SCAFFOLD_H
#define SIMULATION_SCAFFOLD_H

#include "map/map.h"
#include "queue/queue.h"
#include "region/region.h"
#include "rulesets/ruleset6.h"

#include <stddef.h>
#include <stdint.h>

#define SIM_SIDE 200
#define SIM_WIDE 4
#define SIM_LEAVES 16
#define SIM_WORKERS PROTO_SCAFFOLD_WORKERS
_Static_assert(SIM_WORKERS == PROTO_SCAFFOLD_WORKERS, "worker cap");
/* Empty ENTER. Local (0, 0) of this leaf is world (0, 0). */
#define SIM_SPAWN_LEAF 0

struct sim_runtime;

struct sim_fns {
	int (*load)(const char *path, void **state, uint64_t *nbytes);
	int (*load_mem)(const unsigned char *bytes, size_t nbytes, void **state,
			uint64_t *image_bytes);
	void (*apply)(void *state, const struct proto_action *slot);
	int (*save)(void *state, unsigned char **bytes, size_t *nbytes);
	void (*save_result)(int ok);
	int (*generate)(uint64_t seed, uint32_t leaf_index, const uint8_t *paint,
			const uint8_t *north, const uint8_t *east, const uint8_t *south,
			const uint8_t *west, unsigned char **bytes, size_t *nbytes);
	void (*use)(void *state);
	void (*note_enter)(const struct proto_enter *enter);
	void (*apply_capability)(void *state, const struct proto_action *slot,
				 const uint8_t *bytes, uint32_t nbytes);
	/* NULL keeps every capability on the actor leaf. 0 fills a
	 * harvest or deposit action and records nothing. 1 leaves
	 * the packet for apply_capability.
	 */
	int (*capability_verb)(void *state, const struct proto_action *slot,
			       const uint8_t *bytes, uint32_t nbytes,
			       struct proto_action *out);
	void (*drop_duplicate)(void *state, const struct proto_action *slot);
	void (*take_scan)(struct proto_scan_text *out);
	void (*request_full)(void);
	void (*set_persist)(int mode);
	int (*detach)(void *state, uint64_t object_id, struct ruleset6_body *out);
	int (*attach)(void *state, const struct ruleset6_body *in, int32_t x, int32_t y);
	void (*clock)(uint64_t *tick, uint64_t *gen, uint64_t *world);
	/* NULL on a phase-machine stub. A completed crossing records OK. */
	void (*note_crossed)(void *state, const struct proto_action *slot);
	/* NULL reads a MAP6 image. A phase-machine stub supplies both. */
	int (*locate)(void *state, uint64_t actor, int32_t *x, int32_t *y,
		      uint64_t *object_id);
	uint32_t (*actors)(void *state);
	/* NULL on a phase-machine stub. A cross-leaf cell command is
	 * consumed and not parked. cell_auth finishes a refusal on the
	 * source. A drop that passes is removed and not finished.
	 * cell_apply returns -1 only when that drop was not placed.
	 */
	int (*cell_auth)(void *state, const struct proto_action *slot, int in_range,
			 struct ruleset6_body *item);
	int (*cell_apply)(void *state, const struct proto_action *slot,
			  const struct ruleset6_body *item);
	int (*cell_restore)(void *state, uint64_t actor_id, const struct ruleset6_body *item);
	void (*cell_deny)(void *state, const struct proto_action *slot);
	/* NULL on a phase-machine stub. Harvest, deposit, withdraw,
	 * and pickup. entity_at reads a positioned cell, or the
	 * holder's cell. entity_auth finishes a refusal. Deposit
	 * auth removes the item and does not finish. entity_apply
	 * does not finish. entity_finish records OK on the actor
	 * leaf. entity_restore returns 1 when a deposit item was
	 * removed and the actor is elsewhere. entity_reap destroys
	 * a harvested corpse at quantity 0.
	 */
	int (*entity_at)(void *state, uint64_t object_id, int32_t *x, int32_t *y,
			 uint32_t *kind, uint64_t *holder);
	int (*entity_auth)(void *state, const struct proto_action *slot, int in_range,
			   struct ruleset6_body *item);
	int (*entity_apply)(void *state, const struct proto_action *slot,
			    struct ruleset6_body *item, int32_t *cell_x, int32_t *cell_y,
			    int32_t *undo_qty, uint64_t *holder, uint16_t *code);
	int (*entity_finish)(void *state, const struct proto_action *slot,
			     const struct ruleset6_body *item);
	int (*entity_restore)(void *state, const struct proto_action *slot,
			      const struct ruleset6_body *item, int32_t cell_x, int32_t cell_y,
			      int32_t undo_qty, uint64_t holder);
	void (*entity_deny)(void *state, const struct proto_action *slot, uint16_t code);
	void (*entity_reap)(void *state, const struct proto_action *slot);
	/* NULL on a phase-machine stub. Copies every live object id.
	 * A short cap returns -1.
	 */
	int (*entity_ids)(void *state, uint64_t *ids, uint32_t cap, uint32_t *n);
	/* NULL leaves the rims at 0. count[0] north, [1] east,
	 * [2] south, [3] west. A corner actor counts twice.
	 */
	void (*face_actors)(void *state, uint32_t count[4]);
};

struct sim_runtime_cfg {
	const char *store_dir;
	int scaffold_fd;
	int queue_fd;
	struct proto_control_region *region;
	int flush_on;
	int stub;
	struct sim_fns fns;
	void (*admin)(const char *region, uint32_t current, uint32_t max_occ, void *ud);
	void *admin_ud;
	void (*note)(const char *line);
};

struct sim_worker_sample {
	uint64_t local_ns;
	uint64_t wait_ns;
};

struct sim_leaf_sample {
	uint32_t commands;
	uint32_t actors;
	uint32_t arrivals;
	uint32_t owner;
	/* Arrivals onto this leaf from N, E, S, W. */
	uint32_t edge[4];
	/* Actors standing on those rims. */
	uint32_t face[4];
};

struct sim_decide_in {
	int paused;
	struct sim_worker_sample worker[SIM_WORKERS];
	struct sim_leaf_sample leaf[SIM_LEAVES];
	uint8_t released[SIM_LEAVES];
	uint8_t release_waiting[SIM_LEAVES];
	uint8_t adopt_full[SIM_WORKERS];
	/* Decisions left before this leaf may move again. */
	uint8_t hold[SIM_LEAVES];
};

struct sim_move {
	uint32_t leaf;
	uint32_t from_owner;
	uint32_t to_owner;
};

struct sim_decide_out {
	struct sim_move move[SIM_LEAVES];
	uint32_t n;
	/* Pause, or every local-phase time under 1 ms. Counters stay. */
	int skipped;
};

struct sim_attach_trace {
	uint32_t src;
	uint32_t dst;
	uint32_t src_phase;
	uint32_t during_local;
	uint32_t worker;
};

struct sim_cell_trace {
	uint32_t src;
	uint32_t dst;
	uint32_t during_local;
	uint32_t worker;
};

static inline uint32_t sim_leaf_lx(uint32_t index)
{
	return index % SIM_WIDE;
}

static inline uint32_t sim_leaf_ly(uint32_t index)
{
	return index / SIM_WIDE;
}

static inline uint32_t sim_leaf_at(uint32_t lx, uint32_t ly)
{
	return (ly % SIM_WIDE) * SIM_WIDE + (lx % SIM_WIDE);
}

static inline uint32_t sim_branch_of(uint32_t leaf)
{
	return (sim_leaf_ly(leaf) / 2u) * 2u + (sim_leaf_lx(leaf) / 2u);
}

/* Cold start. Not a decide() result. Every leaf is worker 0. */
static inline uint32_t sim_cold_owner(uint32_t leaf)
{
	(void)leaf;
	return 0u;
}

int sim_decide(const struct sim_decide_in *in, struct sim_decide_out *out);

struct sim_runtime *sim_runtime_open(const struct sim_runtime_cfg *cfg);
int sim_runtime_start(struct sim_runtime *rt);
void sim_runtime_shutdown(struct sim_runtime *rt);
struct proto_queue_slab *sim_runtime_slab(struct sim_runtime *rt);
uint32_t sim_runtime_present(const struct sim_runtime *rt, uint32_t leaf);
uint32_t sim_runtime_owner(const struct sim_runtime *rt, uint32_t leaf);
uint32_t sim_runtime_phase(const struct sim_runtime *rt, uint32_t leaf);
uint32_t sim_runtime_gen_calls(const struct sim_runtime *rt);
int sim_runtime_clock(struct sim_runtime *rt, uint64_t *tick, uint64_t *gen, uint64_t *world);
int sim_test_leaf_clock(struct sim_runtime *rt, uint32_t leaf, uint64_t *tick);
/* 1 when the live leaf image has PROTO_RESULT_OK for seq and actor. */
int sim_test_result_ok(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint64_t actor);
/* 1 when that ok is present. Writes its agent_version. */
int sim_test_result_agent(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint64_t actor,
			  uint64_t *agent);
/* 1 when a published body has this account. Writes its agent_version. */
int sim_test_pub_agent(struct sim_runtime *rt, uint32_t leaf, uint64_t account, uint64_t *agent);
int sim_runtime_find_actor(struct sim_runtime *rt, uint64_t actor, uint32_t *leaf, int32_t *x,
			   int32_t *y);

int sim_test_push(struct sim_runtime *rt, uint32_t leaf, const struct proto_action *slot);
int sim_test_request_release(struct sim_runtime *rt, uint32_t leaf, uint32_t to_owner);
void sim_test_set_world(struct sim_runtime *rt, uint32_t leaf, void *world);
uint32_t sim_test_owner_at_local(const struct sim_runtime *rt, uint32_t leaf);
uint32_t sim_test_attach_count(const struct sim_runtime *rt);
int sim_test_attach_at(const struct sim_runtime *rt, uint32_t index, struct sim_attach_trace *out);
uint32_t sim_test_cell_count(const struct sim_runtime *rt);
int sim_test_cell_at(const struct sim_runtime *rt, uint32_t index, struct sim_cell_trace *out);
int sim_test_flags(struct sim_runtime *rt, uint32_t leaf, uint32_t *flags);
int sim_test_sequence(struct sim_runtime *rt, uint32_t leaf, uint32_t *sequence);
int sim_test_result_is(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint64_t actor,
		       uint16_t code);
/* 1 when that seq and actor have an OK row. Copies its resume token. */
int sim_test_result_token(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint64_t actor,
			  char *token, size_t cap);
int sim_test_kind_at(struct sim_runtime *rt, uint32_t leaf, uint32_t designation, int32_t x,
		     int32_t y, uint64_t *object_id);
int sim_test_carried(struct sim_runtime *rt, uint32_t leaf, uint32_t designation);
/* 1 when pack_key's item index exists. kind may be NULL. */
int sim_test_pack_at(struct sim_runtime *rt, uint32_t leaf, uint64_t pack_key, uint32_t index,
		     uint64_t *object_id, uint32_t *kind);
int sim_test_entity_leaf(struct sim_runtime *rt, uint64_t object_id, uint32_t *leaf);
uint32_t sim_test_worker(void);
uint32_t sim_test_queue_depth(struct sim_runtime *rt, uint32_t leaf);

#endif
