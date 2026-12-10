/* Decide, phase, and store tests. No MySQL. Stores stay under /tmp.
 * Leaf 6 is (2,1). Cold start puts every leaf on worker 0.
 * West of leaf 6 is leaf 5. An empty ENTER is admitted on leaf 0.
 * The nine-leaf walk places its body on leaf 6 with coordinates.
 * Entity route keeps the body on leaf 0 and reaches leaf 12 and leaf 15.
 */

#include "scaffold.h"
#include "world_step.h"

#include "sim_event.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define MS 1000000ull

static int g_fail;

static void fail(const char *msg)
{
	fprintf(stderr, "fail: %s\n", g_fail >= 0 ? msg : msg);
	g_fail++;
}

static void expect(int cond, const char *msg)
{
	if (!cond)
		fail(msg);
}

static void dump_moves(const char *name, const struct sim_decide_out *out)
{
	uint32_t i;

	fprintf(stderr, "  %s skipped=%d n=%u\n", name, out->skipped, out->n);
	for (i = 0; i < out->n; i++)
		fprintf(stderr, "  move leaf %u from %u to %u\n", out->move[i].leaf,
			out->move[i].from_owner, out->move[i].to_owner);
}

static void cold_in(struct sim_decide_in *in)
{
	uint32_t i;

	memset(in, 0, sizeof *in);
	for (i = 0; i < SIM_LEAVES; i++)
		in->leaf[i].owner = sim_cold_owner(i);
}

/* `leaves` is the expected set. Order does not matter. */
static int same_moves(const struct sim_decide_out *out, const uint32_t *leaves, uint32_t n,
		      uint32_t from, uint32_t to)
{
	uint8_t seen[SIM_LEAVES];
	uint32_t i;

	if (out->skipped || out->n != n)
		return 0;
	memset(seen, 0, sizeof seen);
	for (i = 0; i < n; i++) {
		if (leaves[i] >= SIM_LEAVES)
			return 0;
		seen[leaves[i]] = 1;
	}
	for (i = 0; i < out->n; i++) {
		uint32_t leaf = out->move[i].leaf;

		if (out->move[i].from_owner != from || out->move[i].to_owner != to)
			return 0;
		if (leaf >= SIM_LEAVES || !seen[leaf])
			return 0;
		seen[leaf] = 0;
	}
	for (i = 0; i < SIM_LEAVES; i++) {
		if (seen[i])
			return 0;
	}
	return 1;
}

static void test_geometry(void)
{
	uint32_t i;

	expect(sim_leaf_at(2, 1) == 6u, "leaf (2,1) is 6");
	expect(sim_leaf_at(3, 1) == 7u, "leaf (3,1) is 7");
	expect(sim_leaf_at(1, 1) == 5u, "leaf (1,1) is 5");
	expect(sim_leaf_at(2, 2) == 10u, "leaf (2,2) is 10");
	expect(sim_leaf_at(0, 1) == 4u, "leaf (0,1) is 4");
	expect(sim_cold_owner(5) == 0u, "leaf 5 cold owner is worker 0");
	expect(sim_cold_owner(6) == 0u, "leaf 6 cold owner is worker 0");
	expect(sim_cold_owner(7) == 0u, "leaf 7 cold owner is worker 0");
	expect(sim_cold_owner(10) == 0u, "leaf 10 cold owner is worker 0");
	for (i = 0; i < SIM_LEAVES; i++)
		expect(sim_cold_owner(i) == 0u, "every leaf starts on worker 0");
}

static void arm(struct sim_decide_in *in)
{
	cold_in(in);
	in->worker[0].local_ns = MS;
}

/* One actor is not a crowd. The server stays one region. */
static void test_one_actor(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;

	arm(&in);
	in.leaf[5].actors = 1;
	expect(sim_decide(&in, &out) == 0, "one actor decide");
	if (out.skipped || out.n != 0) {
		fail("one actor stays on worker 0");
		dump_moves("one-actor", &out);
	}
}

/* The crowd sits inside worker 0. Empty leaves on worker 1 walk
 * back one border leaf at a time. Leaf 0 is the lightest such piece.
 */
static void test_buried(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t i;
	uint32_t leaf0[1] = { 0u };
	uint32_t keep[5] = { 1u, 4u, 5u, 6u, 9u };

	arm(&in);
	for (i = 0; i < SIM_LEAVES; i++)
		in.leaf[i].owner = 1u;
	for (i = 0; i < 5u; i++)
		in.leaf[keep[i]].owner = 0u;
	in.leaf[5].actors = 2;
	expect(sim_decide(&in, &out) == 0, "buried decide");
	if (!same_moves(&out, leaf0, 1, 1, 0)) {
		fail("buried crowd pulls leaf 0 onto worker 0");
		dump_moves("buried", &out);
	}
}

/* Seeds 5 and 15. The seed inside the smaller basin stays put.
 * The gift is the border leaf with the lowest index.
 */
static void test_two_crowds(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t leaf3[1] = { 3u };

	arm(&in);
	in.leaf[5].actors = 2;
	in.leaf[15].actors = 2;
	expect(sim_decide(&in, &out) == 0, "two crowds decide");
	if (!same_moves(&out, leaf3, 1, 0, 1)) {
		fail("two crowds hand leaf 3 to worker 1");
		dump_moves("two-crowds", &out);
	}
}

/* Worker 1 already owns leaf 7, which touches branch 3. That whole
 * branch is the gift, including the interior seed.
 */
static void test_branch_touch(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t leaves[4] = { 10u, 11u, 14u, 15u };

	arm(&in);
	in.leaf[0].actors = 2;
	in.leaf[15].actors = 2;
	in.leaf[7].owner = 1u;
	expect(sim_decide(&in, &out) == 0, "branch touch decide");
	if (!same_moves(&out, leaves, 4, 0, 1)) {
		fail("branch 3 moves onto the worker that touches it");
		dump_moves("branch-touch", &out);
	}
}

/* A crossing of 2, or one actor on the shared rim, is one crowd. */
static void test_crowd_face(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;

	arm(&in);
	in.leaf[5].actors = 2;
	in.leaf[6].actors = 2;
	in.leaf[5].edge[1] = 2;
	expect(sim_decide(&in, &out) == 0, "price decide");
	if (out.skipped || out.n != 0) {
		fail("a price of 2 keeps the two heavy leaves together");
		dump_moves("price", &out);
	}
	arm(&in);
	in.leaf[5].actors = 2;
	in.leaf[6].actors = 2;
	in.leaf[5].face[1] = 1;
	expect(sim_decide(&in, &out) == 0, "rim decide");
	if (out.skipped || out.n != 0) {
		fail("an actor on the rim keeps the two heavy leaves together");
		dump_moves("rim", &out);
	}
}

static void price_one_edges(struct sim_decide_in *in)
{
	uint32_t i;

	for (i = 0; i < SIM_LEAVES; i++) {
		in->leaf[i].edge[0] = 1;
		in->leaf[i].edge[1] = 1;
	}
}

static void test_price_one(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;

	arm(&in);
	in.leaf[5].actors = 2;
	in.leaf[15].actors = 2;
	price_one_edges(&in);
	expect(sim_decide(&in, &out) == 0, "price one decide");
	if (out.skipped || out.n != 0) {
		fail("price 1 on one owner does not open a region");
		dump_moves("price-one", &out);
	}
}

static void test_price_one_split(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t basin15[6] = { 3u, 10u, 11u, 12u, 14u, 15u };
	uint32_t i;

	arm(&in);
	in.leaf[5].actors = 2;
	in.leaf[15].actors = 2;
	price_one_edges(&in);
	for (i = 0; i < 6u; i++)
		in.leaf[basin15[i]].owner = 1u;
	expect(sim_decide(&in, &out) == 0, "price one split decide");
	if (out.skipped || out.n != 0) {
		fail("price 1 does not heal a split and does not open another");
		dump_moves("price-one-split", &out);
	}
}

static void test_hold(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t held[5] = { 3u, 10u, 11u, 12u, 14u };
	uint32_t i;

	arm(&in);
	in.leaf[5].actors = 2;
	in.leaf[15].actors = 2;
	for (i = 0; i < 5u; i++)
		in.hold[held[i]] = 1;
	expect(sim_decide(&in, &out) == 0, "hold decide");
	if (out.skipped || out.n != 0) {
		fail("a held border posts nothing");
		dump_moves("hold", &out);
	}
}

static void test_pause(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;

	cold_in(&in);
	in.paused = 1;
	in.worker[0].local_ns = 50u * MS;
	in.worker[0].wait_ns = 80u * MS;
	in.leaf[0].actors = 4;
	expect(sim_decide(&in, &out) == 0, "pause decide");
	expect(out.skipped == 1 && out.n == 0, "pause posts nothing");
}

/* Leaf 3 is frozen. The next border piece is the component that
 * holds the lowest remaining leaf.
 */
static void test_released_border(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t leaves[3] = { 10u, 11u, 14u };

	arm(&in);
	in.leaf[5].actors = 2;
	in.leaf[15].actors = 2;
	in.released[3] = 1;
	expect(sim_decide(&in, &out) == 0, "released border decide");
	if (!same_moves(&out, leaves, 3, 0, 1)) {
		fail("a frozen leaf 3 leaves the next border piece");
		dump_moves("released-border", &out);
	}
}

static void test_adopt_full(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;

	arm(&in);
	in.leaf[5].actors = 2;
	in.leaf[15].actors = 2;
	in.adopt_full[1] = 1;
	expect(sim_decide(&in, &out) == 0, "adopt full decide");
	if (out.skipped || out.n != 0) {
		fail("a full inbox does not pick another worker");
		dump_moves("adopt-full", &out);
	}
}

static void test_two_receivers(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t leaves[3] = { 5u, 6u, 9u };

	arm(&in);
	in.leaf[0].actors = 2;
	in.leaf[5].actors = 2;
	in.leaf[15].actors = 2;
	expect(sim_decide(&in, &out) == 0, "two receivers decide");
	if (!same_moves(&out, leaves, 3, 0, 1)) {
		fail("equal gifts take the lower receiver");
		dump_moves("two-receivers", &out);
	}
}

/* Leaves 5 and 2 share a corner and no edge. */
static void test_corner(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t i;
	uint32_t to;

	arm(&in);
	in.leaf[5].actors = 2;
	in.leaf[2].actors = 2;
	expect(sim_decide(&in, &out) == 0, "corner decide");
	if (out.skipped || out.n == 0) {
		fail("a shared corner is two crowds");
		dump_moves("corner", &out);
		return;
	}
	to = out.move[0].to_owner;
	for (i = 0; i < out.n; i++) {
		if (out.move[i].from_owner != 0u || out.move[i].to_owner != to) {
			fail("corner moves stay on one receiver");
			dump_moves("corner", &out);
			return;
		}
	}
}

static void test_not_branch(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;
	uint32_t branch[4] = { 0u, 1u, 4u, 5u };
	uint32_t i;

	arm(&in);
	in.leaf[0].actors = 2;
	in.leaf[1].actors = 2;
	expect(sim_decide(&in, &out) == 0, "adjacent seeds decide");
	if (out.skipped || out.n == 0) {
		fail("two adjacent seeds open a region");
		dump_moves("adjacent", &out);
		return;
	}
	for (i = 0; i < out.n; i++) {
		if (out.move[i].from_owner != 0u || out.move[i].to_owner != 1u) {
			fail("adjacent seeds move from worker 0 to worker 1");
			dump_moves("adjacent", &out);
			return;
		}
	}
	if (same_moves(&out, branch, 4, 0, 1)) {
		fail("the gift is not branch 0");
		dump_moves("adjacent", &out);
	}
}

static void test_idle(void)
{
	struct sim_decide_in in;
	struct sim_decide_out out;

	cold_in(&in);
	in.leaf[5].actors = 2;
	in.leaf[15].actors = 2;
	expect(sim_decide(&in, &out) == 0, "idle decide");
	expect(out.skipped == 1 && out.n == 0, "under 1 ms posts nothing");
}


struct stub_body {
	int live;
	uint64_t actor;
	uint64_t object_id;
	int32_t x;
	int32_t y;
};

struct apply_rec {
	uint32_t worker;
	uint16_t action;
};

static struct apply_rec apply_recs[8];
static uint32_t apply_n;

static int stub_locate(void *state, uint64_t actor, int32_t *x, int32_t *y, uint64_t *object_id)
{
	struct stub_body *body = state;

	if (body == NULL || !body->live || body->actor != actor)
		return -1;
	*x = body->x;
	*y = body->y;
	*object_id = body->object_id;
	return 0;
}

static uint32_t stub_actors(void *state)
{
	struct stub_body *body = state;

	return body != NULL && body->live ? 1u : 0u;
}

static int stub_detach(void *state, uint64_t object_id, struct ruleset6_body *out)
{
	struct stub_body *body = state;

	if (body == NULL || !body->live || body->object_id != object_id || out == NULL)
		return -1;
	memset(out, 0, sizeof *out);
	out->object_id = body->object_id;
	out->actor_id = body->actor;
	body->live = 0;
	return 0;
}

static int stub_attach(void *state, const struct ruleset6_body *in, int32_t x, int32_t y)
{
	struct stub_body *body = state;

	if (body == NULL || in == NULL || body->live)
		return -1;
	body->live = 1;
	body->object_id = in->object_id;
	body->actor = in->actor_id;
	body->x = x;
	body->y = y;
	return 0;
}

static void stub_apply(void *state, const struct proto_action *slot)
{
	uint32_t n;

	(void)state;
	n = __atomic_fetch_add(&apply_n, 1u, __ATOMIC_RELAXED);
	if (slot == NULL || n >= 8u)
		return;
	apply_recs[n].worker = sim_test_worker();
	apply_recs[n].action = slot->action_id;
}

static void note_line(const char *line)
{
	fprintf(stderr, "sim: %s\n", line);
}

static int64_t now_ms(void)
{
	struct timespec ts;

	clock_gettime(CLOCK_MONOTONIC, &ts);
	return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000L;
}

static int make_store(char *dir, size_t cap, const char *prefix)
{
	char tmpl[64];
	char leaf[PATH_MAX];
	int n;

	n = snprintf(tmpl, sizeof tmpl, "/tmp/%s-XXXXXX", prefix);
	if (n < 0 || (size_t)n >= sizeof tmpl || mkdtemp(tmpl) == NULL)
		return -1;
	n = snprintf(dir, cap, "%s", tmpl);
	if (n < 0 || (size_t)n >= cap)
		return -1;
	n = snprintf(leaf, sizeof leaf, "%s/leaf", dir);
	if (n < 0 || (size_t)n >= sizeof leaf || mkdir(leaf, 0755) != 0)
		return -1;
	return 0;
}

static int write_all(const char *path, const void *buf, size_t n)
{
	const unsigned char *p = buf;
	int fd;
	size_t off = 0;

	fd = open(path, O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0644);
	if (fd < 0)
		return -1;
	while (off < n) {
		ssize_t wrote = write(fd, p + off, n - off);

		if (wrote < 0) {
			if (errno == EINTR)
				continue;
			close(fd);
			return -1;
		}
		off += (size_t)wrote;
	}
	if (close(fd) != 0)
		return -1;
	return 0;
}

static int write_scaffold(const char *dir)
{
	unsigned char file[1624];
	struct proto_scaffold6_hdr hdr;
	char path[PATH_MAX];
	int n;

	memset(file, PROTO_TERRAIN_PLAINS, sizeof file);
	memset(&hdr, 0, sizeof hdr);
	hdr.magic = PROTO_SCAFFOLD6_MAGIC;
	hdr.version = (uint16_t)PROTO_SCAFFOLD6_VERSION;
	hdr.side = (uint16_t)SIM_SIDE;
	hdr.seed = 1;
	hdr.leaves_wide = (uint16_t)SIM_WIDE;
	hdr.branch_tile = 2;
	memcpy(file, &hdr, sizeof hdr);
	n = snprintf(path, sizeof path, "%s/scaffold", dir);
	if (n < 0 || (size_t)n >= sizeof path)
		return -1;
	return write_all(path, file, sizeof file);
}

static int open_pair(int *queue_fd, int *scaffold_fd)
{
	*queue_fd = memfd_create("sim-test-queue", MFD_CLOEXEC);
	*scaffold_fd = memfd_create("sim-test-scaffold", MFD_CLOEXEC);
	if (*queue_fd < 0 || *scaffold_fd < 0)
		return -1;
	return 0;
}

static int find_attach(struct sim_runtime *rt, uint32_t src, uint32_t dst,
		       struct sim_attach_trace *out)
{
	uint32_t n = sim_test_attach_count(rt);
	uint32_t i;

	for (i = 0; i < n; i++) {
		struct sim_attach_trace row;

		if (sim_test_attach_at(rt, i, &row) != 0)
			continue;
		if (row.src == src && row.dst == dst) {
			*out = row;
			return 0;
		}
	}
	return -1;
}

static void place(struct stub_body *body, uint64_t actor, int32_t x, int32_t y)
{
	body->live = 1;
	body->actor = actor;
	body->object_id = actor;
	body->x = x;
	body->y = y;
}

static void test_phase(void)
{
	struct sim_runtime_cfg cfg;
	struct sim_runtime *rt;
	struct stub_body bodies[SIM_LEAVES];
	struct proto_action slot;
	struct sim_attach_trace row;
	char dir[PATH_MAX];
	int queue_fd = -1;
	int scaffold_fd = -1;
	int64_t deadline;
	uint32_t leaf = 0;
	int32_t x = 0;
	int32_t y = 0;
	int saw = 0;
	uint32_t i;

	fprintf(stderr, "phase\n");
	memset(bodies, 0, sizeof bodies);
	memset(&cfg, 0, sizeof cfg);
	apply_n = 0;
	if (make_store(dir, sizeof dir, "sim-phase") != 0 || write_scaffold(dir) != 0 ||
	    open_pair(&queue_fd, &scaffold_fd) != 0) {
		fail("phase store");
		return;
	}
	cfg.store_dir = dir;
	cfg.scaffold_fd = scaffold_fd;
	cfg.queue_fd = queue_fd;
	cfg.stub = 1;
	cfg.note = note_line;
	cfg.fns.locate = stub_locate;
	cfg.fns.actors = stub_actors;
	cfg.fns.detach = stub_detach;
	cfg.fns.attach = stub_attach;
	cfg.fns.apply = stub_apply;
	rt = sim_runtime_open(&cfg);
	if (rt == NULL) {
		fail("phase open");
		return;
	}
	for (i = 0; i < SIM_LEAVES; i++)
		sim_test_set_world(rt, i, &bodies[i]);
	place(&bodies[6], 9, 199, 0);
	if (sim_runtime_start(rt) != 0) {
		fail("phase start");
		sim_runtime_shutdown(rt);
		return;
	}
	memset(&slot, 0, sizeof slot);
	slot.actor_id = 9;
	slot.action_id = (uint16_t)PROTO_ACTION_D;
	slot.seq = 1;
	expect(sim_test_push(rt, 6, &slot) == 0, "push same-owner step");
	deadline = now_ms() + 3000;
	while (now_ms() < deadline && find_attach(rt, 6, 7, &row) != 0)
		usleep(20000);
	if (find_attach(rt, 6, 7, &row) != 0) {
		fail("same-owner step did not attach");
	} else {
		expect(row.during_local == 1u, "same-owner step finishes in local");
		expect(row.src_phase == 0u, "same-owner attach is before local-complete");
	}
	deadline = now_ms() + 3000;
	while (now_ms() < deadline &&
	       (sim_runtime_find_actor(rt, 9, &leaf, &x, &y) != 0 || leaf != 7u))
		usleep(20000);
	expect(sim_runtime_find_actor(rt, 9, &leaf, &x, &y) == 0 && leaf == 7u && x == 0 && y == 0,
	       "same-owner step lands on leaf 7 local (0,0)");

	expect(sim_test_request_release(rt, 10, 1) == 0, "request release of leaf 10");
	deadline = now_ms() + 3000;
	while (now_ms() < deadline && sim_runtime_owner(rt, 10) != 1u)
		usleep(20000);
	expect(sim_runtime_owner(rt, 10) == 1u, "leaf 10 is worker 1 before the foreign step");

	place(&bodies[6], 11, 0, 199);
	memset(&slot, 0, sizeof slot);
	slot.actor_id = 11;
	slot.action_id = (uint16_t)PROTO_ACTION_W;
	slot.seq = 2;
	expect(sim_test_push(rt, 6, &slot) == 0, "push foreign step");
	deadline = now_ms() + 3000;
	while (now_ms() < deadline && find_attach(rt, 6, 10, &row) != 0)
		usleep(20000);
	if (find_attach(rt, 6, 10, &row) != 0) {
		fail("foreign step did not attach");
	} else {
		expect(row.during_local == 0u, "foreign step arrives after local");
		expect(row.src_phase == 1u, "foreign step waits for local-complete");
		expect(row.worker == 1u, "foreign step arrives on worker 1");
	}
	deadline = now_ms() + 3000;
	while (now_ms() < deadline &&
	       (sim_runtime_find_actor(rt, 11, &leaf, &x, &y) != 0 || leaf != 10u))
		usleep(20000);
	expect(sim_runtime_find_actor(rt, 11, &leaf, &x, &y) == 0 && leaf == 10u && x == 0 &&
		       y == 0,
	       "foreign step lands on leaf 10 local (0,0)");

	expect(sim_test_request_release(rt, 6, 2) == 0, "request release of leaf 6");
	deadline = now_ms() + 3000;
	while (now_ms() < deadline && sim_runtime_owner(rt, 6) != 2u)
		usleep(20000);
	expect(sim_runtime_owner(rt, 6) == 2u, "release changes the owner after arrival");
	memset(&slot, 0, sizeof slot);
	slot.actor_id = 11;
	slot.action_id = (uint16_t)PROTO_ACTION_TRACE_MODE;
	slot.seq = 3;
	expect(sim_test_push(rt, 6, &slot) == 0, "push command for the new owner");
	deadline = now_ms() + 3000;
	while (now_ms() < deadline) {
		uint32_t n = __atomic_load_n(&apply_n, __ATOMIC_RELAXED);

		saw = 0;
		for (i = 0; i < n && i < 8u; i++) {
			if (apply_recs[i].action == (uint16_t)PROTO_ACTION_TRACE_MODE &&
			    apply_recs[i].worker == 2u)
				saw = 1;
		}
		if (saw && sim_test_queue_depth(rt, 6) == 0u)
			break;
		usleep(20000);
	}
	expect(saw, "the new owner drains the same queue");
	sim_runtime_shutdown(rt);
	close(queue_fd);
	close(scaffold_fd);
}

static void ruleset_fns(struct sim_fns *fns)
{
	const struct sim_ruleset *rs = sim_ruleset6_export();

	memset(fns, 0, sizeof *fns);
	fns->load = rs->load;
	fns->load_mem = ruleset6_load_mem;
	fns->apply = rs->apply;
	fns->save = rs->save;
	fns->save_result = rs->save_result;
	fns->generate = rs->generate;
	fns->use = ruleset6_use;
	fns->note_enter = ruleset6_note_enter;
	fns->apply_capability = ruleset6_apply_capability;
	fns->capability_verb = ruleset6_capability_verb;
	fns->detach = ruleset6_detach;
	fns->attach = ruleset6_attach;
	fns->set_persist = rs->set_persist;
	fns->clock = ruleset6_clock;
	fns->note_crossed = ruleset6_note_crossed;
	fns->cell_auth = ruleset6_cell_auth;
	fns->cell_apply = ruleset6_cell_apply;
	fns->cell_restore = ruleset6_cell_restore;
	fns->cell_deny = ruleset6_cell_deny;
	fns->entity_at = ruleset6_entity_at;
	fns->entity_auth = ruleset6_entity_auth;
	fns->entity_apply = ruleset6_entity_apply;
	fns->entity_finish = ruleset6_entity_finish;
	fns->entity_restore = ruleset6_entity_restore;
	fns->entity_deny = ruleset6_entity_deny;
	fns->entity_reap = ruleset6_entity_reap;
	fns->entity_ids = ruleset6_entity_ids;
	fns->face_actors = ruleset6_face_actors;
}

static int plains_store(unsigned char **bytes, size_t *nbytes)
{
	const struct sim_ruleset *rs = sim_ruleset6_export();
	uint8_t paint[PROTO_SCAFFOLD6_PREVIEW];

	memset(paint, PROTO_TERRAIN_PLAINS, sizeof paint);
	return rs->generate(1, 6, paint, NULL, NULL, NULL, NULL, bytes, nbytes);
}

static struct proto_control_region *new_region(void)
{
	struct proto_control_region *region;

	region = calloc(1, sizeof *region);
	if (region == NULL || proto_control_region_init(region, 1) != 0)
		return NULL;
	region->session[0].enter.actor_id = 42;
	region->session[0].enter.spawn_len = 0;
	region->session[0].queue.session_id = 42;
	return region;
}

static void push_enter(struct sim_runtime *rt, uint32_t leaf)
{
	struct proto_action slot;

	memset(&slot, 0, sizeof slot);
	slot.actor_id = 42;
	slot.action_id = (uint16_t)PROTO_ACTION_ENTER;
	slot.seq = 1;
	expect(sim_test_push(rt, leaf, &slot) == 0, "push ENTER");
}

static int actor_at(struct sim_runtime *rt, uint32_t want, int32_t wx, int32_t wy)
{
	uint32_t leaf = 0;
	int32_t x = 0;
	int32_t y = 0;

	if (sim_runtime_find_actor(rt, 42, &leaf, &x, &y) != 0)
		return 0;
	return leaf == want && x == wx && y == wy;
}

static int leaf_names_empty(const char *dir)
{
	char path[PATH_MAX];
	DIR *d;
	struct dirent *de;
	int n;

	n = snprintf(path, sizeof path, "%s/leaf", dir);
	if (n < 0 || (size_t)n >= sizeof path)
		return 0;
	d = opendir(path);
	if (d == NULL)
		return errno == ENOENT;
	while ((de = readdir(d)) != NULL) {
		if (strcmp(de->d_name, ".") == 0 || strcmp(de->d_name, "..") == 0)
			continue;
		fprintf(stderr, "  leaf file %s\n", de->d_name);
		closedir(d);
		return 0;
	}
	closedir(d);
	return 1;
}

static int access_leaf(const char *dir, uint32_t index)
{
	char path[PATH_MAX];
	int n;

	n = snprintf(path, sizeof path, "%s/leaf/%u.str", dir, index);
	if (n < 0 || (size_t)n >= sizeof path)
		return -1;
	return access(path, R_OK);
}

static int stable_tick(struct sim_runtime *rt, uint32_t leaf, uint64_t *out)
{
	int64_t deadline = now_ms() + 2000;
	uint64_t a = 0;
	uint64_t b = 0;

	while (now_ms() < deadline) {
		if (sim_test_leaf_clock(rt, leaf, &a) != 0)
			return -1;
		usleep(20000);
		if (sim_test_leaf_clock(rt, leaf, &b) != 0)
			return -1;
		if (a == b) {
			*out = b;
			return 0;
		}
	}
	return -1;
}

static void test_nine(void)
{
	struct sim_runtime_cfg cfg;
	struct sim_runtime *rt;
	struct proto_control_region *region;
	struct proto_action slot;
	unsigned char *bytes = NULL;
	size_t nbytes = 0;
	char dir[PATH_MAX];
	char path[PATH_MAX];
	int queue_fd = -1;
	int scaffold_fd = -1;
	int64_t deadline;
	uint32_t baked[9] = { 1u, 2u, 3u, 5u, 6u, 7u, 9u, 10u, 11u };
	uint32_t withheld[7] = { 0u, 4u, 8u, 12u, 13u, 14u, 15u };
	uint64_t idle_tick = 0;
	uint64_t tick_after = 0;
	uint32_t i;
	int idle_ok = 0;
	int n;

	fprintf(stderr, "nine\n");
	memset(&cfg, 0, sizeof cfg);
	if (make_store(dir, sizeof dir, "sim-nine") != 0 || write_scaffold(dir) != 0 ||
	    plains_store(&bytes, &nbytes) != 0 || open_pair(&queue_fd, &scaffold_fd) != 0) {
		fail("nine store");
		free(bytes);
		return;
	}
	for (i = 0; i < 9u; i++) {
		n = snprintf(path, sizeof path, "%s/leaf/%u.str", dir, baked[i]);
		if (n < 0 || (size_t)n >= sizeof path || write_all(path, bytes, nbytes) != 0) {
			fail("nine leaf file");
			free(bytes);
			return;
		}
	}
	free(bytes);
	region = new_region();
	if (region == NULL) {
		fail("nine region");
		return;
	}
	cfg.store_dir = dir;
	cfg.scaffold_fd = scaffold_fd;
	cfg.queue_fd = queue_fd;
	cfg.region = region;
	cfg.flush_on = 1;
	cfg.note = note_line;
	ruleset_fns(&cfg.fns);
	rt = sim_runtime_open(&cfg);
	if (rt == NULL) {
		fail("nine open");
		return;
	}
	{
		char placed[16];
		int pn;

		pn = snprintf(placed, sizeof placed, "x:0 y:0");
		if (pn < 0 || (size_t)pn >= sizeof placed) {
			fail("nine spawn text");
			sim_runtime_shutdown(rt);
			return;
		}
		region->session[0].enter.spawn_len = (uint16_t)pn;
		memcpy(region->session[0].enter.spawn, placed, (size_t)pn);
	}
	expect(sim_runtime_gen_calls(rt) == 0u, "nine startup does not generate");
	for (i = 0; i < 9u; i++)
		expect(sim_runtime_present(rt, baked[i]) == 1u, "baked leaf is present");
	for (i = 0; i < 7u; i++)
		expect(sim_runtime_present(rt, withheld[i]) == 0u, "withheld leaf is absent");
	if (sim_runtime_start(rt) != 0) {
		fail("nine start");
		sim_runtime_shutdown(rt);
		return;
	}
	expect(sim_runtime_gen_calls(rt) == 0u, "nine start still has no generate");
	push_enter(rt, 6);
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !actor_at(rt, 6, 0, 0))
		usleep(20000);
	if (!actor_at(rt, 6, 0, 0)) {
		fail("placed ENTER lands at leaf 6 local (0,0)");
		fprintf(stderr, "  gen_calls=%u\n", sim_runtime_gen_calls(rt));
	}
	expect(sim_runtime_gen_calls(rt) == 0u, "login on baked leaves does not generate");
	memset(&slot, 0, sizeof slot);
	slot.actor_id = 42;
	slot.action_id = (uint16_t)PROTO_ACTION_A;
	slot.seq = 2;
	expect(sim_test_push(rt, 6, &slot) == 0, "push west step");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !actor_at(rt, 5, SIM_SIDE - 1, 0))
		usleep(20000);
	expect(actor_at(rt, 5, SIM_SIDE - 1, 0), "west step arrives on leaf 5");
	/* The body is on leaf 5 before leaf 6's close projects the OK. */
	deadline = now_ms() + 2000;
	while (now_ms() < deadline && !sim_test_result_ok(rt, 6, 2, 42))
		usleep(20000);
	expect(sim_test_result_ok(rt, 6, 2, 42), "west crossing records OK on leaf 6");
	{
		uint64_t stamped = 0;
		uint64_t published = 0;

		expect(sim_test_result_agent(rt, 6, 2, 42, &stamped) == 1 && stamped != 0,
		       "west crossing stamps a post-step agent version");
		expect(sim_test_pub_agent(rt, 5, 42, &published) == 1 && published == stamped,
		       "destination publishes that agent version");
	}
	expect(sim_runtime_gen_calls(rt) == 0u, "east-edge window stays on baked leaves");
	memset(&slot, 0, sizeof slot);
	slot.actor_id = 42;
	slot.action_id = (uint16_t)PROTO_ACTION_S;
	slot.seq = 3;
	expect(sim_test_push(rt, 5, &slot) == 0, "push south step");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !actor_at(rt, 1, SIM_SIDE - 1, SIM_SIDE - 1))
		usleep(20000);
	expect(actor_at(rt, 1, SIM_SIDE - 1, SIM_SIDE - 1), "south step arrives on leaf 1");
	/* Leaf 5 shares this worker and is now idle. One wave applies
	 * one command per actor, so each step waits out the last.
	 */
	if (stable_tick(rt, 5, &idle_tick) != 0)
		fail("leaf 5 clock settles after the crossing");
	else
		idle_ok = 1;
	for (i = 0; i < 196u; i++) {
		int32_t want_x = (int32_t)SIM_SIDE - 1 - (int32_t)i - 1;

		memset(&slot, 0, sizeof slot);
		slot.actor_id = 42;
		slot.action_id = (uint16_t)PROTO_ACTION_A;
		slot.seq = 4u + i;
		if (sim_test_push(rt, 1, &slot) != 0) {
			fail("push west along the north edge");
			break;
		}
		deadline = now_ms() + 2000;
		while (now_ms() < deadline && !actor_at(rt, 1, want_x, (int32_t)SIM_SIDE - 1))
			usleep(1000);
		if (!actor_at(rt, 1, want_x, (int32_t)SIM_SIDE - 1)) {
			fail("west step along the north edge");
			break;
		}
	}
	deadline = now_ms() + 30000;
	while (now_ms() < deadline &&
	       (sim_runtime_present(rt, 0) == 0u || sim_runtime_present(rt, 4) == 0u ||
		access_leaf(dir, 0) != 0 || access_leaf(dir, 4) != 0))
		usleep(20000);
	expect(actor_at(rt, 1, 3, SIM_SIDE - 1), "window reaches the west edge");
	expect(sim_runtime_present(rt, 0) == 1u, "west edge installs leaf 0");
	expect(sim_runtime_present(rt, 4) == 1u, "corner installs leaf 4");
	expect(access_leaf(dir, 0) == 0 && access_leaf(dir, 4) == 0, "flush writes the new leaves");
	expect(sim_runtime_gen_calls(rt) == 2u, "only the two covered leaves are generated");
	if (idle_ok) {
		if (sim_test_leaf_clock(rt, 5, &tick_after) != 0)
			fail("leaf 5 clock");
		else
			expect(tick_after == idle_tick, "idle leaf 5 is not closed by the walk");
	}
	for (i = 0; i < 7u; i++) {
		if (withheld[i] == 0u || withheld[i] == 4u)
			continue;
		expect(sim_runtime_present(rt, withheld[i]) == 0u, "other withheld leaves stay absent");
	}
	sim_runtime_shutdown(rt);
	close(queue_fd);
	close(scaffold_fd);
}

static int window_present(struct sim_runtime *rt)
{
	return sim_runtime_present(rt, 0) && sim_runtime_present(rt, 3) &&
	       sim_runtime_present(rt, 12) && sim_runtime_present(rt, 15);
}

static void test_empty(void)
{
	struct sim_runtime_cfg cfg;
	struct sim_runtime *rt;
	struct proto_control_region *region;
	char dir[PATH_MAX];
	int queue_fd = -1;
	int scaffold_fd = -1;
	int64_t deadline;
	uint32_t i;
	uint32_t keep[4] = { 0u, 3u, 12u, 15u };
	int keep_leaf;

	fprintf(stderr, "empty\n");
	memset(&cfg, 0, sizeof cfg);
	if (make_store(dir, sizeof dir, "sim-empty") != 0 || write_scaffold(dir) != 0 ||
	    open_pair(&queue_fd, &scaffold_fd) != 0) {
		fail("empty store");
		return;
	}
	region = new_region();
	if (region == NULL) {
		fail("empty region");
		return;
	}
	cfg.store_dir = dir;
	cfg.scaffold_fd = scaffold_fd;
	cfg.queue_fd = queue_fd;
	cfg.region = region;
	cfg.flush_on = 0;
	cfg.note = note_line;
	ruleset_fns(&cfg.fns);
	rt = sim_runtime_open(&cfg);
	if (rt == NULL) {
		fail("empty open");
		return;
	}
	expect(sim_runtime_gen_calls(rt) == 0u, "empty startup does not generate");
	for (i = 0; i < SIM_LEAVES; i++)
		expect(sim_runtime_present(rt, i) == 0u, "empty startup leaves every leaf absent");
	if (sim_runtime_start(rt) != 0) {
		fail("empty start");
		sim_runtime_shutdown(rt);
		return;
	}
	expect(sim_runtime_gen_calls(rt) == 0u, "empty start still has no generate");
	push_enter(rt, 0);
	deadline = now_ms() + 60000;
	while (now_ms() < deadline && (!actor_at(rt, 0, 0, 0) || !window_present(rt)))
		usleep(20000);
	if (!actor_at(rt, 0, 0, 0))
		fail("empty ENTER generates leaf 0 at local (0,0), world (0,0)");
	expect(window_present(rt), "ENTER posts the spawn window, including the diagonal");
	expect(sim_runtime_gen_calls(rt) >= 4u, "generate ran for the spawn leaf and its window");
	for (i = 0; i < SIM_LEAVES; i++) {
		uint32_t k;

		keep_leaf = 0;
		for (k = 0; k < 4u; k++) {
			if (keep[k] == i)
				keep_leaf = 1;
		}
		if (!keep_leaf)
			expect(sim_runtime_present(rt, i) == 0u, "unposted leaves stay absent");
	}
	sim_runtime_shutdown(rt);
	expect(leaf_names_empty(dir), "flush=off leaves the leaf directory empty");
	close(queue_fd);
	close(scaffold_fd);
}

static void push_capability(struct sim_runtime *rt, struct proto_control_region *region,
			    uint32_t leaf, uint64_t seq, const char *afford, uint64_t target,
			    const char *what)
{
	struct proto_action slot;
	struct proto_control_session *s;
	char text[512];
	uint64_t tick = 0;
	int n;

	if (sim_test_leaf_clock(rt, leaf, &tick) != 0)
		tick = 0;
	n = snprintf(text, sizeof text,
		     "(:capability-request :schema-version 1 :sim-tick %llu :seq 1 "
		     ":agent-id 42 :world-version 1000000000 :agent-version 1000000000 "
		     ":expiry %llu :affordance-id %s :arguments (:target %llu) "
		     ":preconditions () :constraints () :resume-token \"border\" "
		     ":sketch-id \"sketch\" :cursor \"cursor\")",
		     (unsigned long long)tick, (unsigned long long)(tick + 64u), afford,
		     (unsigned long long)target);
	expect(n > 0 && (size_t)n < sizeof text, what);
	s = &region->session[0];
	if (n > 0 && (size_t)n < sizeof text && pthread_mutex_lock(&s->mu) == 0) {
		memset(&s->capability[0], 0, sizeof s->capability[0]);
		memcpy(s->capability[0].bytes, text, (size_t)n);
		s->capability[0].nbytes = (uint32_t)n;
		pthread_mutex_unlock(&s->mu);
	}
	memset(&slot, 0, sizeof slot);
	slot.actor_id = 42;
	slot.seq = seq;
	slot.action_id = (uint16_t)PROTO_ACTION_CAPABILITY;
	slot.reserved1 = 0;
	expect(sim_test_push(rt, leaf, &slot) == 0, what);
}

static void push_cmd(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint16_t action,
		     int32_t x, int32_t y, uint64_t target, const char *what)
{
	struct proto_action slot;

	memset(&slot, 0, sizeof slot);
	slot.actor_id = 42;
	slot.seq = seq;
	slot.action_id = action;
	slot.x = x;
	slot.y = y;
	slot.target_id = target;
	expect(sim_test_push(rt, leaf, &slot) == 0, what);
}

static int cell_is(const struct sim_runtime *rt, uint32_t index, uint32_t src, uint32_t dst,
		   uint32_t during, uint32_t worker)
{
	struct sim_cell_trace row;

	if (sim_test_cell_at(rt, index, &row) != 0)
		return 0;
	return row.src == src && row.dst == dst && row.during_local == during && row.worker == worker;
}

static void set_suggestion(struct proto_control_region *region, int32_t x, int32_t y)
{
	region->session[0].enter.have_spawn = 1;
	region->session[0].enter.world_x = x;
	region->session[0].enter.world_y = y;
	region->session[0].enter.spawn_len = 0;
	memset(region->session[0].enter.spawn, 0, sizeof region->session[0].enter.spawn);
}

static int suggestion_window(struct sim_runtime *rt)
{
	return sim_runtime_present(rt, 6) && sim_runtime_present(rt, 5) &&
	       sim_runtime_present(rt, 2) && sim_runtime_present(rt, 1);
}

/* World (400, 200) is leaf 6 local (0, 0). The suggestion plants
 * there. A later login, including after LEAVE, stays on that cell.
 */
static void test_spawn_suggestion(void)
{
	struct sim_runtime_cfg cfg;
	struct sim_runtime *rt = NULL;
	struct proto_control_region *region;
	const struct sim_ruleset *rs = sim_ruleset6_export();
	char dir[PATH_MAX];
	int queue_fd = -1;
	int scaffold_fd = -1;
	int64_t deadline;
	uint32_t gen = 0;
	uint32_t i;
	uint32_t keep[4] = { 1u, 2u, 5u, 6u };

	fprintf(stderr, "spawn\n");
	memset(&cfg, 0, sizeof cfg);
	if (rs == NULL || rs->set_persist == NULL) {
		fail("spawn export");
		return;
	}
	if (make_store(dir, sizeof dir, "sim-spawn") != 0 || write_scaffold(dir) != 0 ||
	    open_pair(&queue_fd, &scaffold_fd) != 0) {
		fail("spawn store");
		if (queue_fd >= 0)
			close(queue_fd);
		if (scaffold_fd >= 0)
			close(scaffold_fd);
		return;
	}
	region = new_region();
	if (region == NULL) {
		fail("spawn region");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	cfg.store_dir = dir;
	cfg.scaffold_fd = scaffold_fd;
	cfg.queue_fd = queue_fd;
	cfg.region = region;
	cfg.flush_on = 0;
	cfg.note = note_line;
	ruleset_fns(&cfg.fns);
	rt = sim_runtime_open(&cfg);
	if (rt == NULL) {
		fail("spawn open");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	if (sim_runtime_start(rt) != 0) {
		fail("spawn start");
		goto out;
	}
	set_suggestion(region, 400, 200);
	push_cmd(rt, 0, 1, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0, "push suggested ENTER");
	deadline = now_ms() + 60000;
	while (now_ms() < deadline && (!actor_at(rt, 6, 0, 0) || !suggestion_window(rt)))
		usleep(20000);
	if (!actor_at(rt, 6, 0, 0)) {
		fail("suggestion plants leaf 6 local (0,0)");
		goto out;
	}
	expect(suggestion_window(rt), "suggestion window is leaves 6, 5, 2, and 1");
	for (i = 0; i < SIM_LEAVES; i++) {
		uint32_t k;
		int keep_leaf = 0;

		for (k = 0; k < 4u; k++) {
			if (keep[k] == i)
				keep_leaf = 1;
		}
		if (!keep_leaf)
			expect(sim_runtime_present(rt, i) == 0u, "suggestion leaves the other leaves absent");
	}
	gen = sim_runtime_gen_calls(rt);
	expect(gen >= 4u, "suggestion generates the four window leaves");
	set_suggestion(region, 0, 0);
	push_cmd(rt, 0, 2, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0, "push second ENTER");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !sim_test_result_ok(rt, 6, 2, 42))
		usleep(20000);
	expect(sim_test_result_ok(rt, 6, 2, 42), "second ENTER stays on leaf 6");
	expect(actor_at(rt, 6, 0, 0), "second suggestion does not move the body");
	expect(sim_runtime_present(rt, 0) == 0u, "second suggestion does not install leaf 0");
	expect(sim_runtime_gen_calls(rt) == gen, "second ENTER does not generate");
	rs->set_persist(0);
	push_cmd(rt, 6, 3, (uint16_t)PROTO_ACTION_LEAVE, 0, 0, 0, "push LEAVE with flush off");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !sim_test_result_ok(rt, 6, 3, 42))
		usleep(20000);
	expect(sim_test_result_ok(rt, 6, 3, 42), "LEAVE with flush off records OK");
	expect(actor_at(rt, 6, 0, 0), "LEAVE with flush off keeps the body");
	set_suggestion(region, 100, 100);
	push_cmd(rt, 0, 4, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0, "push ENTER after flush-off LEAVE");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !sim_test_result_ok(rt, 6, 4, 42))
		usleep(20000);
	expect(sim_test_result_ok(rt, 6, 4, 42), "ENTER after flush-off LEAVE stays on leaf 6");
	expect(actor_at(rt, 6, 0, 0), "flush-off LEAVE does not plant again");
	rs->set_persist(1);
	push_cmd(rt, 6, 5, (uint16_t)PROTO_ACTION_LEAVE, 0, 0, 0, "push LEAVE with flush on");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !sim_test_result_ok(rt, 6, 5, 42))
		usleep(20000);
	expect(sim_test_result_ok(rt, 6, 5, 42), "LEAVE with flush on records OK");
	expect(actor_at(rt, 6, 0, 0), "LEAVE with flush on keeps the body");
	set_suggestion(region, 0, 0);
	push_cmd(rt, 0, 6, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0, "push ENTER after flush-on LEAVE");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !sim_test_result_ok(rt, 6, 6, 42))
		usleep(20000);
	expect(sim_test_result_ok(rt, 6, 6, 42), "ENTER after flush-on LEAVE stays on leaf 6");
	expect(actor_at(rt, 6, 0, 0), "flush-on LEAVE does not plant again");
	expect(sim_runtime_gen_calls(rt) == gen, "later logins do not generate");
	expect(sim_runtime_present(rt, 0) == 0u, "leaf 0 stays absent");
out:
	if (rt != NULL)
		sim_runtime_shutdown(rt);
	expect(leaf_names_empty(dir), "flush=off leaves the spawn directory empty");
	if (queue_fd >= 0)
		close(queue_fd);
	if (scaffold_fd >= 0)
		close(scaffold_fd);
	rs->set_persist(0);
}

/* Pause republishes every present leaf once. A later scan on the
 * game master's leaf does not publish the idle neighbor again.
 * Create, and a drop onto an occupied foreign cell, use world
 * coordinates. Leaf 6 local (199,199) is world (599,399).
 */
static void test_pause_route(void)
{
	struct sim_runtime_cfg cfg;
	struct sim_runtime *rt = NULL;
	struct proto_control_region *region;
	const struct sim_ruleset *rs = sim_ruleset6_export();
	unsigned char *bytes = NULL;
	size_t nbytes = 0;
	char dir[PATH_MAX];
	char path[PATH_MAX];
	char spawn[64];
	int queue_fd = -1;
	int scaffold_fd = -1;
	int armed = 0;
	int64_t deadline;
	uint32_t baked[4] = { 6u, 7u, 10u, 11u };
	uint32_t paused_seq = 0;
	uint32_t later_seq = 0;
	uint32_t traced = 0;
	uint64_t meat = 0;
	uint64_t east_id = 0;
	uint64_t north_id = 0;
	uint32_t found = 0;
	uint32_t i;
	int n;
	const int32_t local_x = (int32_t)SIM_SIDE - 1;
	const int32_t local_y = (int32_t)SIM_SIDE - 1;
	const int32_t world_x = 2 * (int32_t)SIM_SIDE + local_x;
	const int32_t world_y = (int32_t)SIM_SIDE + local_y;

	fprintf(stderr, "pause route\n");
	memset(&cfg, 0, sizeof cfg);
	if (rs == NULL || rs->set_persist == NULL) {
		fail("pause route export");
		return;
	}
	if (make_store(dir, sizeof dir, "sim-pause-route") != 0 || write_scaffold(dir) != 0 ||
	    plains_store(&bytes, &nbytes) != 0 || open_pair(&queue_fd, &scaffold_fd) != 0) {
		fail("pause route store");
		free(bytes);
		if (queue_fd >= 0)
			close(queue_fd);
		if (scaffold_fd >= 0)
			close(scaffold_fd);
		return;
	}
	for (i = 0; i < 4u; i++) {
		n = snprintf(path, sizeof path, "%s/leaf/%u.str", dir, baked[i]);
		if (n < 0 || (size_t)n >= sizeof path || write_all(path, bytes, nbytes) != 0) {
			fail("pause route leaf file");
			free(bytes);
			close(queue_fd);
			close(scaffold_fd);
			return;
		}
	}
	free(bytes);
	bytes = NULL;
	region = new_region();
	if (region == NULL) {
		fail("pause route region");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	n = snprintf(spawn, sizeof spawn, "x:%d y:%d", local_x, local_y);
	if (n < 0 || (size_t)n >= sizeof spawn) {
		fail("pause route spawn");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	region->session[0].enter.reserved0 = (uint16_t)PROTO_ACCOUNT_GAME_MASTER;
	region->session[0].enter.spawn_len = (uint16_t)n;
	memcpy(region->session[0].enter.spawn, spawn, (size_t)n);
	cfg.store_dir = dir;
	cfg.scaffold_fd = scaffold_fd;
	cfg.queue_fd = queue_fd;
	cfg.region = region;
	cfg.flush_on = 0;
	cfg.note = note_line;
	ruleset_fns(&cfg.fns);
	rt = sim_runtime_open(&cfg);
	if (rt == NULL) {
		fail("pause route open");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	rs->set_persist(4);
	armed = 1;
	if (sim_runtime_start(rt) != 0) {
		fail("pause route start");
		goto out;
	}
	push_cmd(rt, 6, 1, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0, "push corner ENTER");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !actor_at(rt, 6, local_x, local_y))
		usleep(20000);
	if (!actor_at(rt, 6, local_x, local_y)) {
		fail("ENTER lands at leaf 6 local (199,199)");
		goto out;
	}
	push_cmd(rt, 6, 2, (uint16_t)PROTO_ACTION_PAUSE, 0, 0, 0, "push pause");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline &&
	       (sim_test_flags(rt, 10, &paused_seq) != 0 ||
		(paused_seq & (uint32_t)PROTO_MAP_PAUSED) == 0))
		usleep(20000);
	if (sim_test_flags(rt, 10, &paused_seq) != 0 ||
	    (paused_seq & (uint32_t)PROTO_MAP_PAUSED) == 0) {
		fail("pause closes leaf 10");
		goto out;
	}
	if (sim_test_sequence(rt, 10, &paused_seq) != 0) {
		fail("leaf 10 sequence");
		goto out;
	}
	push_cmd(rt, 6, 3, (uint16_t)PROTO_ACTION_SCAN, world_x, world_y, 0, "push scan");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !sim_test_result_is(rt, 6, 3, 42, (uint16_t)PROTO_RESULT_OK))
		usleep(20000);
	expect(sim_test_result_is(rt, 6, 3, 42, (uint16_t)PROTO_RESULT_OK),
	       "scan of the body cell records OK");
	expect(sim_test_sequence(rt, 10, &later_seq) == 0 && later_seq == paused_seq,
	       "scan does not publish leaf 10 again");
	push_cmd(rt, 6, 4, (uint16_t)PROTO_ACTION_UNPAUSE, 0, 0, 0, "push unpause");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline) {
		uint32_t flags = 0;

		if (sim_test_flags(rt, 10, &flags) == 0 &&
		    (flags & (uint32_t)PROTO_MAP_PAUSED) == 0)
			break;
		usleep(20000);
	}
	{
		uint32_t flags = 0;

		if (sim_test_flags(rt, 10, &flags) != 0 ||
		    (flags & (uint32_t)PROTO_MAP_PAUSED) != 0) {
			fail("unpause clears leaf 10");
			goto out;
		}
	}
	push_cmd(rt, 6, 5, (uint16_t)PROTO_ACTION_CREATE, world_x + 1, world_y, RULESET6_KIND_HALL,
		 "push east hall");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline &&
	       !sim_test_kind_at(rt, 7, RULESET6_KIND_HALL, 0, local_y, NULL))
		usleep(20000);
	expect(sim_test_kind_at(rt, 7, RULESET6_KIND_HALL, 0, local_y, NULL),
	       "east hall is leaf 7 local (0,199)");
	expect(cell_is(rt, 0, 6, 7, 1, 0), "east create runs on the owner");
	expect(sim_test_request_release(rt, 10, 1) == 0, "release leaf 10 onto worker 1");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && sim_runtime_owner(rt, 10) != 1u)
		usleep(20000);
	if (sim_runtime_owner(rt, 10) != 1u) {
		fail("leaf 10 is worker 1 before the north create");
		goto out;
	}
	push_cmd(rt, 6, 6, (uint16_t)PROTO_ACTION_CREATE, world_x, world_y + 1, RULESET6_KIND_HALL,
		 "push north hall");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline &&
	       !sim_test_kind_at(rt, 10, RULESET6_KIND_HALL, local_x, 0, NULL))
		usleep(20000);
	expect(sim_test_kind_at(rt, 10, RULESET6_KIND_HALL, local_x, 0, NULL),
	       "north hall is leaf 10 local (199,0)");
	expect(cell_is(rt, 1, 6, 10, 0, 1), "north create runs on the other owner");
	expect(sim_test_cell_count(rt) == 2u, "two cell applies");
	traced = sim_test_cell_count(rt);
	push_cmd(rt, 6, 7, (uint16_t)PROTO_ACTION_CREATE, world_x, world_y + 11, RULESET6_KIND_HALL,
		 "push far hall");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline &&
	       !sim_test_result_is(rt, 6, 7, 42, (uint16_t)PROTO_RESULT_NOT_AFFORDED))
		usleep(20000);
	expect(sim_test_result_is(rt, 6, 7, 42, (uint16_t)PROTO_RESULT_NOT_AFFORDED),
	       "far create is not afforded");
	expect(sim_test_cell_count(rt) == traced, "far create does not cross");
	push_cmd(rt, 6, 8, (uint16_t)PROTO_ACTION_CREATE, world_x - 1, world_y, RULESET6_KIND_MEAT,
		 "push neighbor meat");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline &&
	       !sim_test_kind_at(rt, 6, RULESET6_KIND_MEAT, local_x - 1, local_y, &meat))
		usleep(20000);
	if (!sim_test_kind_at(rt, 6, RULESET6_KIND_MEAT, local_x - 1, local_y, &meat) || meat == 0) {
		fail("meat is on the neighbor cell");
		goto out;
	}
	expect(sim_test_cell_count(rt) == traced, "same-leaf create does not cross");
	expect(sim_test_kind_at(rt, 7, RULESET6_KIND_HALL, 0, local_y, &east_id) && east_id != 0,
	       "east hall id");
	expect(sim_test_kind_at(rt, 10, RULESET6_KIND_HALL, local_x, 0, &north_id) && north_id != 0,
	       "north hall id");
	expect(east_id != north_id && east_id != meat && north_id != meat,
	       "the three bodies have different ids");
	expect(sim_test_entity_leaf(rt, east_id, &found) == 0 && found == 7u,
	       "east hall is on leaf 7");
	expect(sim_test_entity_leaf(rt, north_id, &found) == 0 && found == 10u,
	       "north hall is on leaf 10");
	expect(sim_test_entity_leaf(rt, meat, &found) == 0 && found == 6u, "meat is on leaf 6");
	push_cmd(rt, 6, 9, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, meat, "push pickup");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !sim_test_carried(rt, 6, RULESET6_KIND_MEAT))
		usleep(20000);
	if (!sim_test_carried(rt, 6, RULESET6_KIND_MEAT)) {
		if (sim_test_result_is(rt, 6, 9, 42, (uint16_t)PROTO_RESULT_NOT_AFFORDED))
			fail("pickup not afforded");
		else if (sim_test_result_is(rt, 6, 9, 42, (uint16_t)PROTO_RESULT_OK))
			fail("pickup ok but the meat is not in the pack");
		else
			fail("pickup carries the meat");
		goto out;
	}
	push_cmd(rt, 6, 10, (uint16_t)PROTO_ACTION_DROP, world_x, world_y + 1, meat,
		 "push drop on the hall");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline &&
	       !sim_test_result_is(rt, 10, 10, 42, (uint16_t)PROTO_RESULT_NOT_AFFORDED))
		usleep(20000);
	if (!sim_test_result_is(rt, 10, 10, 42, (uint16_t)PROTO_RESULT_NOT_AFFORDED)) {
		fail("occupied drop is not afforded on leaf 10");
		goto out;
	}
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !sim_test_carried(rt, 6, RULESET6_KIND_MEAT))
		usleep(20000);
	expect(sim_test_carried(rt, 6, RULESET6_KIND_MEAT), "the meat returns to the pack");
	expect(sim_test_entity_leaf(rt, meat, &found) == 0 && found == 6u,
	       "restored meat stays on leaf 6");
	expect(sim_test_cell_count(rt) == 3u, "the drop is the third cell apply");
	expect(cell_is(rt, 2, 6, 10, 0, 1), "the drop runs on the other owner");
out:
	if (rt != NULL)
		sim_runtime_shutdown(rt);
	if (queue_fd >= 0)
		close(queue_fd);
	if (scaffold_fd >= 0)
		close(scaffold_fd);
	if (armed)
		rs->set_persist(0);
}

static int wait_code(struct sim_runtime *rt, uint32_t leaf, uint64_t seq, uint16_t code)
{
	int64_t deadline = now_ms() + 10000;

	while (now_ms() < deadline && !sim_test_result_is(rt, leaf, seq, 42, code))
		usleep(20000);
	return sim_test_result_is(rt, leaf, seq, 42, code);
}

static int result_present(struct sim_runtime *rt, uint32_t leaf, uint64_t seq)
{
	uint16_t code;

	for (code = 0; code <= (uint16_t)PROTO_RESULT_RELEASED; code++) {
		if (sim_test_result_is(rt, leaf, seq, 42, code))
			return 1;
	}
	return 0;
}

static void show_result(struct sim_runtime *rt, uint32_t leaf, uint64_t seq)
{
	uint16_t code;

	for (code = 0; code <= (uint16_t)PROTO_RESULT_RELEASED; code++) {
		if (sim_test_result_is(rt, leaf, seq, 42, code))
			fprintf(stderr, "  result leaf %u seq %llu code %u\n", leaf,
				(unsigned long long)seq, code);
	}
}

static int wait_kind(struct sim_runtime *rt, uint32_t leaf, uint32_t kind, int32_t x, int32_t y,
		     uint64_t *object_id)
{
	int64_t deadline = now_ms() + 10000;

	while (now_ms() < deadline && !sim_test_kind_at(rt, leaf, kind, x, y, object_id))
		usleep(20000);
	return sim_test_kind_at(rt, leaf, kind, x, y, object_id);
}

static int pack_ids(struct sim_runtime *rt, uint32_t leaf, uint64_t key, uint64_t *ids, int cap)
{
	int n = 0;

	while (n < cap && sim_test_pack_at(rt, leaf, key, (uint32_t)n, &ids[n], NULL))
		n++;
	return n;
}

static int id_in(const uint64_t *ids, int n, uint64_t id)
{
	int i;

	for (i = 0; i < n; i++) {
		if (ids[i] == id)
			return 1;
	}
	return 0;
}

static int pack_holds(struct sim_runtime *rt, uint32_t leaf, uint64_t key, uint64_t id)
{
	uint64_t ids[8];
	int n = pack_ids(rt, leaf, key, ids, 8);

	return id_in(ids, n, id);
}

/* World (0,0) is leaf 0 local (0,0). South across the torus is leaf 12.
 * Southwest is leaf 15. The body stays on leaf 0.
 */
static void test_entity_route(void)
{
	struct sim_runtime_cfg cfg;
	struct sim_runtime *rt = NULL;
	struct proto_control_region *region;
	const struct sim_ruleset *rs = sim_ruleset6_export();
	unsigned char *bytes = NULL;
	size_t nbytes = 0;
	char dir[PATH_MAX];
	char path[PATH_MAX];
	int queue_fd = -1;
	int scaffold_fd = -1;
	int64_t deadline;
	uint32_t baked[4] = { 0u, 3u, 12u, 15u };
	uint64_t seq = 1;
	uint64_t hall = 0;
	uint64_t meat = 0;
	uint64_t south = 0;
	uint64_t deer = 0;
	uint64_t gained = 0;
	uint64_t ninth = 0;
	uint64_t loose = 0;
	uint64_t far = 0;
	uint64_t before[8];
	uint64_t after[8];
	uint64_t hall_key;
	int before_n;
	int after_n;
	int fill;
	int n;
	uint32_t i;
	const int32_t edge = (int32_t)SIM_SIDE - 1;

	fprintf(stderr, "entity route\n");
	memset(&cfg, 0, sizeof cfg);
	if (rs == NULL || rs->set_persist == NULL) {
		fail("entity route export");
		return;
	}
	rs->set_persist(0);
	if (make_store(dir, sizeof dir, "sim-entity-route") != 0 || write_scaffold(dir) != 0 ||
	    plains_store(&bytes, &nbytes) != 0 || open_pair(&queue_fd, &scaffold_fd) != 0) {
		fail("entity route store");
		free(bytes);
		if (queue_fd >= 0)
			close(queue_fd);
		if (scaffold_fd >= 0)
			close(scaffold_fd);
		return;
	}
	for (i = 0; i < 4u; i++) {
		n = snprintf(path, sizeof path, "%s/leaf/%u.str", dir, baked[i]);
		if (n < 0 || (size_t)n >= sizeof path || write_all(path, bytes, nbytes) != 0) {
			fail("entity route leaf file");
			free(bytes);
			close(queue_fd);
			close(scaffold_fd);
			return;
		}
	}
	free(bytes);
	bytes = NULL;
	region = new_region();
	if (region == NULL) {
		fail("entity route region");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	region->session[0].enter.reserved0 = (uint16_t)PROTO_ACCOUNT_GAME_MASTER;
	cfg.store_dir = dir;
	cfg.scaffold_fd = scaffold_fd;
	cfg.queue_fd = queue_fd;
	cfg.region = region;
	cfg.flush_on = 0;
	cfg.note = note_line;
	ruleset_fns(&cfg.fns);
	rt = sim_runtime_open(&cfg);
	if (rt == NULL) {
		fail("entity route open");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	if (sim_runtime_start(rt) != 0) {
		fail("entity route start");
		goto out;
	}
	expect(sim_runtime_present(rt, 0) && sim_runtime_present(rt, 12) &&
		       sim_runtime_present(rt, 15),
	       "baked leaves 0, 12, and 15 are present");
	push_enter(rt, 0);
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !actor_at(rt, 0, 0, 0))
		usleep(20000);
	if (!actor_at(rt, 0, 0, 0)) {
		fail("ENTER lands at leaf 0 local (0,0)");
		goto out;
	}

	seq = 2;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 1, 0, RULESET6_KIND_HALL,
		 "push same-leaf hall");
	if (!wait_kind(rt, 0, RULESET6_KIND_HALL, 1, 0, &hall) || hall == 0) {
		fail("same-leaf hall is leaf 0 local (1,0)");
		goto out;
	}
	seq = 3;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 0, 1, RULESET6_KIND_MEAT,
		 "push same-leaf meat");
	if (!wait_kind(rt, 0, RULESET6_KIND_MEAT, 0, 1, &meat) || meat == 0) {
		fail("same-leaf meat is leaf 0 local (0,1)");
		goto out;
	}
	seq = 4;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, meat, "push same-leaf pickup");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("same-leaf pickup records OK");
		goto out;
	}
	expect(pack_holds(rt, 0, 42, meat), "same-leaf pickup puts the meat in the player pack");
	expect(!sim_test_kind_at(rt, 0, RULESET6_KIND_MEAT, 0, 1, NULL),
	       "same-leaf pickup clears the ground");
	seq = 5;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, meat, "push same-leaf deposit");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("same-leaf deposit records OK");
		goto out;
	}
	hall_key = proto_cargo_container_key(hall);
	expect(!pack_holds(rt, 0, 42, meat), "same-leaf deposit takes the meat from the player");
	expect(pack_holds(rt, 0, hall_key, meat), "same-leaf deposit puts the meat in the hall");
	seq = 6;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_WITHDRAW, 0, 0, meat, "push same-leaf withdraw");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("same-leaf withdraw records OK");
		goto out;
	}
	expect(pack_holds(rt, 0, 42, meat), "same-leaf withdraw returns the meat");
	expect(!pack_holds(rt, 0, hall_key, meat), "same-leaf withdraw empties the hall");
	seq = 7;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DESTROY, 1, 0, 0, "push destroy local hall");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("destroy local hall records OK");
		goto out;
	}
	expect(!sim_test_kind_at(rt, 0, RULESET6_KIND_HALL, 1, 0, NULL), "local hall is gone");
	expect(pack_holds(rt, 0, 42, meat), "destroy leaves the carried meat");

	seq = 8;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 0, -1, RULESET6_KIND_HALL,
		 "push south hall");
	if (!wait_kind(rt, 12, RULESET6_KIND_HALL, 0, edge, &south) || south == 0) {
		fail("south hall is leaf 12 local (0,199)");
		goto out;
	}
	expect(sim_test_result_is(rt, 12, seq, 42, (uint16_t)PROTO_RESULT_OK),
	       "south hall create records on leaf 12");
	expect(!result_present(rt, 0, seq), "south hall create does not record on leaf 0");
	seq = 9;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 1, -1, RULESET6_KIND_DEER,
		 "push south deer");
	if (!wait_kind(rt, 12, RULESET6_KIND_DEER, 1, edge, &deer) || deer == 0) {
		fail("deer is leaf 12 local (1,199)");
		goto out;
	}
	seq = 10;
	before_n = pack_ids(rt, 0, 42, before, 8);
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_HARVEST, 0, 0, deer, "push harvest");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("harvest records OK on leaf 0");
		goto out;
	}
	expect(!result_present(rt, 12, seq), "harvest does not record on leaf 12");
	expect(sim_test_kind_at(rt, 12, RULESET6_KIND_DEER, 1, edge, NULL),
	       "harvest leaves the deer");
	after_n = pack_ids(rt, 0, 42, after, 8);
	gained = 0;
	for (n = 0; n < after_n; n++) {
		if (!id_in(before, before_n, after[n]))
			gained = after[n];
	}
	if (gained == 0 || !pack_holds(rt, 0, 42, meat)) {
		fail("harvest adds a meat beside the carried one");
		goto out;
	}
	seq = 11;
	hall_key = proto_cargo_container_key(south);
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, gained, "push south deposit");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("south deposit records OK on leaf 0");
		goto out;
	}
	expect(!result_present(rt, 12, seq), "south deposit does not record on leaf 12");
	expect(!pack_holds(rt, 0, 42, gained), "south deposit takes the meat from the player");
	expect(pack_holds(rt, 12, hall_key, gained), "south deposit puts the meat in the hall");
	expect(pack_holds(rt, 0, 42, meat), "south deposit leaves the other meat");
	expect(actor_at(rt, 0, 0, 0), "south deposit leaves the body on leaf 0");
	seq = 12;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_WITHDRAW, 0, 0, gained, "push south withdraw");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("south withdraw records OK on leaf 0");
		goto out;
	}
	expect(!result_present(rt, 12, seq), "south withdraw does not record on leaf 12");
	expect(pack_holds(rt, 0, 42, gained), "south withdraw returns the meat");
	expect(!pack_holds(rt, 12, hall_key, gained), "south withdraw empties the hall");

	seq = 13;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, meat, "push deposit carried meat");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("deposit of the first meat records OK");
		goto out;
	}
	seq = 14;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, gained,
		 "push deposit harvested meat");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("deposit of the harvested meat records OK");
		goto out;
	}
	expect(pack_holds(rt, 12, hall_key, meat) && pack_holds(rt, 12, hall_key, gained),
	       "the hall holds both meats");
	expect(!pack_holds(rt, 0, 42, meat) && !pack_holds(rt, 0, 42, gained),
	       "the player pack is empty");
	for (fill = 0; fill < 6; fill++) {
		uint64_t id = 0;

		seq++;
		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 0, 1, RULESET6_KIND_MEAT,
			 "push fill meat");
		if (!wait_kind(rt, 0, RULESET6_KIND_MEAT, 0, 1, &id) || id == 0) {
			fail("fill meat is created");
			goto out;
		}
		seq++;
		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, id, "push fill pickup");
		if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK) ||
		    !pack_holds(rt, 0, 42, id)) {
			show_result(rt, 0, seq);
			fail("fill pickup puts the meat in the player pack");
			goto out;
		}
		seq++;
		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, id, "push fill deposit");
		if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK) ||
		    pack_holds(rt, 0, 42, id) || !pack_holds(rt, 12, hall_key, id)) {
			show_result(rt, 0, seq);
			fail("fill deposit puts the meat in the south hall");
			goto out;
		}
	}
	expect(pack_ids(rt, 12, hall_key, after, 8) == 8, "the south hall holds eight meats");
	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 0, 1, RULESET6_KIND_MEAT,
		 "push ninth meat");
	if (!wait_kind(rt, 0, RULESET6_KIND_MEAT, 0, 1, &ninth) || ninth == 0) {
		fail("ninth meat is created");
		goto out;
	}
	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, ninth, "push ninth pickup");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK) || !pack_holds(rt, 0, 42, ninth)) {
		show_result(rt, 0, seq);
		fail("ninth pickup puts the meat in the player pack");
		goto out;
	}
	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, ninth, "push ninth deposit");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_FULL)) {
		show_result(rt, 0, seq);
		fail("ninth deposit records FULL on leaf 0");
		goto out;
	}
	expect(!result_present(rt, 12, seq), "full deposit does not record on leaf 12");
	expect(pack_holds(rt, 0, 42, ninth), "full deposit restores the meat to the player");
	expect(!pack_holds(rt, 12, hall_key, ninth), "full deposit leaves the hall at eight");
	expect(pack_ids(rt, 12, hall_key, after, 8) == 8, "the south hall still holds eight");

	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, -1, -1, RULESET6_KIND_MEAT,
		 "push corner meat");
	if (!wait_kind(rt, 15, RULESET6_KIND_MEAT, edge, edge, &loose) || loose == 0) {
		fail("corner meat is leaf 15 local (199,199)");
		goto out;
	}
	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, loose, "push corner pickup");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("corner pickup records OK on leaf 0");
		goto out;
	}
	expect(!result_present(rt, 15, seq), "corner pickup does not record on leaf 15");
	expect(pack_holds(rt, 0, 42, loose), "corner pickup puts the meat in the player pack");
	expect(!sim_test_kind_at(rt, 15, RULESET6_KIND_MEAT, edge, edge, NULL),
	       "corner pickup clears leaf 15");
	expect(actor_at(rt, 0, 0, 0), "corner pickup leaves the body on leaf 0");

	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 0, -2, RULESET6_KIND_DEER,
		 "push far deer");
	if (!wait_kind(rt, 12, RULESET6_KIND_DEER, 0, edge - 1, &far) || far == 0) {
		fail("far deer is leaf 12 local (0,198)");
		goto out;
	}
	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_HARVEST, 0, 0, far, "push far harvest");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_NOT_AFFORDED)) {
		show_result(rt, 0, seq);
		fail("far harvest is not afforded");
		goto out;
	}
	expect(!result_present(rt, 12, seq), "far harvest does not record on leaf 12");
	expect(sim_test_kind_at(rt, 12, RULESET6_KIND_DEER, 0, edge - 1, NULL),
	       "far harvest leaves the deer");
	expect(pack_holds(rt, 0, 42, ninth) && pack_holds(rt, 0, 42, loose),
	       "far harvest leaves the player pack");

	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 1, 0, RULESET6_KIND_HALL,
		 "push second local hall");
	if (!wait_kind(rt, 0, RULESET6_KIND_HALL, 1, 0, &hall) || hall == 0) {
		fail("second local hall is leaf 0 local (1,0)");
		goto out;
	}
	seq++;
	before_n = pack_ids(rt, 0, 42, before, 8);
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, ninth, "push two-hall deposit");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_NOT_AFFORDED)) {
		show_result(rt, 0, seq);
		fail("two halls make deposit not afforded");
		goto out;
	}
	expect(!result_present(rt, 12, seq), "two-hall deposit does not record on leaf 12");
	after_n = pack_ids(rt, 0, 42, after, 8);
	expect(after_n == before_n && id_in(after, after_n, ninth) && id_in(after, after_n, loose),
	       "two-hall deposit leaves the player pack");
	expect(!pack_holds(rt, 12, hall_key, ninth), "two-hall deposit does not fill the south hall");

	expect(sim_test_request_release(rt, 12, 1) == 0, "release leaf 12 onto worker 1");
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && sim_runtime_owner(rt, 12) != 1u)
		usleep(20000);
	if (sim_runtime_owner(rt, 12) != 1u) {
		fail("leaf 12 is worker 1 before the foreign harvest");
		goto out;
	}
	seq++;
	before_n = pack_ids(rt, 0, 42, before, 8);
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_HARVEST, 0, 0, deer, "push foreign harvest");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("foreign harvest records OK on leaf 0");
		goto out;
	}
	expect(!result_present(rt, 12, seq), "foreign harvest does not record on leaf 12");
	expect(sim_test_kind_at(rt, 12, RULESET6_KIND_DEER, 1, edge, NULL),
	       "foreign harvest leaves the deer");
	after_n = pack_ids(rt, 0, 42, after, 8);
	gained = 0;
	for (n = 0; n < after_n; n++) {
		if (!id_in(before, before_n, after[n]))
			gained = after[n];
	}
	if (gained == 0) {
		fail("foreign harvest adds a meat");
		goto out;
	}
	expect(actor_at(rt, 0, 0, 0), "foreign harvest leaves the body on leaf 0");

	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DESTROY, 1, 0, 0,
		 "push destroy second local hall");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("destroy second local hall records OK");
		goto out;
	}
	seq++;
	before_n = pack_ids(rt, 0, 42, before, 8);
	push_capability(rt, region, 0, seq, "deposit", gained, "push capability deposit");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_FULL)) {
		show_result(rt, 0, seq);
		fail("capability deposit of a full hall records FULL");
		goto out;
	}
	expect(!sim_test_result_is(rt, 0, seq, 42, (uint16_t)PROTO_RESULT_NOT_AFFORDED),
	       "capability deposit is not also refused");
	expect(!result_present(rt, 12, seq), "capability deposit does not record on leaf 12");
	after_n = pack_ids(rt, 0, 42, after, 8);
	expect(after_n == before_n && id_in(after, after_n, gained),
	       "full capability deposit restores the meat");
	expect(!pack_holds(rt, 12, hall_key, gained),
	       "full capability deposit leaves the south hall");

	seq++;
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 0, 1, RULESET6_KIND_DEER,
		 "push local deer");
	if (!wait_kind(rt, 0, RULESET6_KIND_DEER, 0, 1, &hall) || hall == 0) {
		fail("local deer is leaf 0 local (0,1)");
		goto out;
	}
	seq++;
	before_n = pack_ids(rt, 0, 42, before, 8);
	push_capability(rt, region, 0, seq, "harvest", hall, "push same-leaf capability harvest");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("same-leaf capability harvest records OK");
		goto out;
	}
	expect(!sim_test_result_is(rt, 0, seq, 42, (uint16_t)PROTO_RESULT_NO_TARGET),
	       "same-leaf capability harvest is not no_target");
	expect(sim_test_kind_at(rt, 0, RULESET6_KIND_DEER, 0, 1, NULL),
	       "same-leaf capability harvest leaves the deer");
	after_n = pack_ids(rt, 0, 42, after, 8);
	gained = 0;
	for (n = 0; n < after_n; n++) {
		if (!id_in(before, before_n, after[n]))
			gained = after[n];
	}
	if (gained == 0 || after_n != before_n + 1) {
		fail("same-leaf capability harvest adds one meat");
		goto out;
	}

	seq++;
	before_n = pack_ids(rt, 0, 42, before, 8);
	push_capability(rt, region, 0, seq, "harvest", deer, "push capability harvest");
	if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
		show_result(rt, 0, seq);
		fail("capability harvest records OK on leaf 0");
		goto out;
	}
	expect(!sim_test_result_is(rt, 0, seq, 42, (uint16_t)PROTO_RESULT_NO_TARGET),
	       "capability harvest is not no_target");
	expect(!result_present(rt, 12, seq), "capability harvest does not record on leaf 12");
	expect(sim_test_kind_at(rt, 12, RULESET6_KIND_DEER, 1, edge, NULL),
	       "capability harvest leaves the deer");
	after_n = pack_ids(rt, 0, 42, after, 8);
	gained = 0;
	for (n = 0; n < after_n; n++) {
		if (!id_in(before, before_n, after[n]))
			gained = after[n];
	}
	if (gained == 0 || after_n != before_n + 1) {
		fail("capability harvest adds one meat");
		goto out;
	}
	expect(actor_at(rt, 0, 0, 0), "capability harvest leaves the body on leaf 0");
out:
	if (rt != NULL)
		sim_runtime_shutdown(rt);
	if (queue_fd >= 0)
		close(queue_fd);
	if (scaffold_fd >= 0)
		close(scaffold_fd);
	rs->set_persist(0);
}

struct step_paint {
	int present[SIM_LEAVES];
	struct {
		uint32_t leaf;
		int32_t x;
		int32_t y;
	} block[256];
	int nblock;
	int generated;
	int saw_leaf3;
};

static int paint_present(void *ud, uint32_t leaf)
{
	struct step_paint *paint = ud;

	if (leaf == 3u)
		paint->saw_leaf3++;
	if (leaf >= SIM_LEAVES)
		return 0;
	return paint->present[leaf];
}

static int paint_enterable(void *ud, uint32_t leaf, int32_t x, int32_t y)
{
	struct step_paint *paint = ud;
	int i;

	if (leaf >= SIM_LEAVES || !paint->present[leaf])
		return 0;
	for (i = 0; i < paint->nblock; i++) {
		if (paint->block[i].leaf == leaf && paint->block[i].x == x && paint->block[i].y == y)
			return 0;
	}
	return 1;
}

static void block_cell(struct step_paint *paint, uint32_t leaf, int32_t x, int32_t y)
{
	if (paint->nblock >= (int)(sizeof paint->block / sizeof paint->block[0])) {
		fail("block list full");
		return;
	}
	paint->block[paint->nblock].leaf = leaf;
	paint->block[paint->nblock].x = x;
	paint->block[paint->nblock].y = y;
	paint->nblock++;
}

static void expect_step(const struct world_step_query *query, int32_t bx, int32_t by, int32_t gx,
			int32_t gy, int want_rc, uint16_t want_act, const char *msg)
{
	uint16_t act = 0;
	int rc = world_step(query, bx, by, gx, gy, &act);

	if (rc != want_rc || (want_rc == 0 && act != want_act)) {
		fprintf(stderr, "  rc %d act %u\n", rc, (unsigned)act);
		fail(msg);
	}
}

static void test_world_step_pure(void)
{
	struct step_paint paint;
	struct world_step_query query;
	int32_t y;

	fprintf(stderr, "world step\n");
	memset(&paint, 0, sizeof paint);
	memset(&query, 0, sizeof query);
	query.leaf_present = paint_present;
	query.enterable = paint_enterable;
	query.ud = &paint;
	query.side = (int32_t)SIM_SIDE;
	query.wide = (int32_t)SIM_WIDE;
	paint.present[0] = 1;
	expect_step(&query, 10, 10, 14, 10, 0, (uint16_t)PROTO_ACTION_D, "open walk steps east");
	expect_step(&query, 10, 10, 11, 10, 1, 0, "one cell east is already adjacent");
	expect_step(&query, 0, 0, 799, 799, 1, 0, "torus corner is already adjacent");
	expect_step(&query, 10, 10, 12, 12, 0, (uint16_t)PROTO_ACTION_W,
		    "equal cross-track keeps north");
	block_cell(&paint, 0, 11, 10);
	expect_step(&query, 10, 10, 14, 10, 0, (uint16_t)PROTO_ACTION_S,
		    "blocked east keeps right");
	paint.nblock = 0;
	expect_step(&query, 10, 10, 14, 12, 0, (uint16_t)PROTO_ACTION_D,
		    "smaller cross-track keeps east");

	/* The column immediately east of the body is water except one
	 * cell north. East is not a shortest step, so the first step is north.
	 */
	for (y = 0; y < (int32_t)SIM_SIDE; y++) {
		if (y == 11)
			continue;
		block_cell(&paint, 0, 11, y);
	}
	expect_step(&query, 10, 10, 14, 10, 0, (uint16_t)PROTO_ACTION_W,
		    "gap one cell north steps north");

	/* A wall on x=2 would leave (1,199) on a shortest path, and the
	 * smaller cross-track would stay on the leaf. The wall is the
	 * adjacent column, so the first step leaves onto leaf 4.
	 */
	memset(&paint, 0, sizeof paint);
	paint.present[0] = 1;
	paint.present[4] = 1;
	for (y = 0; y < (int32_t)SIM_SIDE; y++)
		block_cell(&paint, 0, 1, y);
	expect_step(&query, 0, (int32_t)SIM_SIDE - 1, 4, (int32_t)SIM_SIDE - 1, 0,
		    (uint16_t)PROTO_ACTION_W, "sealed column steps north off the leaf");

	/* Leaf 3, west of leaf 0, is absent. The goal sits on leaf 2.
	 * leaf_present is not generate.
	 */
	memset(&paint, 0, sizeof paint);
	paint.present[0] = 1;
	paint.present[2] = 1;
	expect_step(&query, 10, 10, 599, 10, 0, (uint16_t)PROTO_ACTION_A,
		    "absent corridor steps west");
	expect(paint.generated == 0, "absent corridor does not generate");
	expect(paint.saw_leaf3 > 0, "absent corridor asks whether leaf 3 is present");

	memset(&paint, 0, sizeof paint);
	paint.present[0] = 1;
	for (y = 9; y <= 11; y++) {
		int32_t x;

		for (x = 13; x <= 15; x++) {
			if (x == 14 && y == 10)
				continue;
			block_cell(&paint, 0, x, y);
		}
	}
	expect_step(&query, 10, 10, 14, 10, 2, 0, "a water ring has no step");
}

/* World (798,10) is leaf x 3, not leaf 15. Leaf 15 is origin (600,600).
 * One west step from (0,10) lands on leaf 3 local (199,10).
 */
static void test_world_move(int water)
{
	struct sim_runtime_cfg cfg;
	struct sim_runtime *rt = NULL;
	struct proto_control_region *region;
	unsigned char *bytes = NULL;
	size_t nbytes = 0;
	char dir[PATH_MAX];
	char path[PATH_MAX];
	char placed[16];
	char token[PROTO_RESUME_TOKEN_MAX + 1];
	int queue_fd = -1;
	int scaffold_fd = -1;
	int64_t deadline;
	uint32_t baked[2] = {0u, 3u};
	uint64_t seq = 2;
	uint64_t hall = 0;
	uint64_t bag = 0;
	uint64_t meat = 0;
	uint64_t passenger = PROTO_PLAYER_OBJECT_BASE + 43ull;
	uint32_t i;
	int n;
	int pn;

	fprintf(stderr, water ? "world water\n" : "world move\n");
	memset(&cfg, 0, sizeof cfg);
	if (make_store(dir, sizeof dir, water ? "sim-world-water" : "sim-world-move") != 0 ||
	    write_scaffold(dir) != 0 || plains_store(&bytes, &nbytes) != 0 ||
	    open_pair(&queue_fd, &scaffold_fd) != 0) {
		fail(water ? "world water store" : "world move store");
		free(bytes);
		if (queue_fd >= 0)
			close(queue_fd);
		if (scaffold_fd >= 0)
			close(scaffold_fd);
		return;
	}
	for (i = 0; i < 2u; i++) {
		n = snprintf(path, sizeof path, "%s/leaf/%u.str", dir, baked[i]);
		if (n < 0 || (size_t)n >= sizeof path || write_all(path, bytes, nbytes) != 0) {
			fail(water ? "world water leaf" : "world move leaf");
			free(bytes);
			close(queue_fd);
			close(scaffold_fd);
			return;
		}
	}
	free(bytes);
	region = new_region();
	if (region == NULL) {
		fail(water ? "world water region" : "world move region");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	region->session[0].enter.reserved0 = (uint16_t)PROTO_ACCOUNT_GAME_MASTER;
	pn = snprintf(placed, sizeof placed, "x:0 y:10");
	if (pn < 0 || (size_t)pn >= sizeof placed) {
		fail("spawn text");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	region->session[0].enter.spawn_len = (uint16_t)pn;
	memcpy(region->session[0].enter.spawn, placed, (size_t)pn);
	if (!water) {
		char born[16];
		int bn;

		bn = snprintf(born, sizeof born, "x:0 y:11");
		if (bn < 0 || (size_t)bn >= sizeof born) {
			fail("passenger spawn text");
			close(queue_fd);
			close(scaffold_fd);
			return;
		}
		region->session[1].enter.actor_id = 43;
		region->session[1].enter.reserved0 = 0;
		region->session[1].enter.spawn_len = (uint16_t)bn;
		memcpy(region->session[1].enter.spawn, born, (size_t)bn);
		region->session[1].queue.session_id = 43;
	}
	cfg.store_dir = dir;
	cfg.scaffold_fd = scaffold_fd;
	cfg.queue_fd = queue_fd;
	cfg.region = region;
	cfg.flush_on = 0;
	cfg.note = note_line;
	ruleset_fns(&cfg.fns);
	rt = sim_runtime_open(&cfg);
	if (rt == NULL) {
		fail(water ? "world water open" : "world move open");
		close(queue_fd);
		close(scaffold_fd);
		return;
	}
	if (sim_runtime_start(rt) != 0) {
		fail(water ? "world water start" : "world move start");
		goto out;
	}
	expect(sim_runtime_present(rt, 0) && sim_runtime_present(rt, 3),
	       "baked leaves 0 and 3 are present");
	push_enter(rt, 0);
	deadline = now_ms() + 10000;
	while (now_ms() < deadline && !actor_at(rt, 0, 0, 10))
		usleep(20000);
	if (!actor_at(rt, 0, 0, 10)) {
		fail("ENTER lands at leaf 0 local (0,10)");
		goto out;
	}
	if (water) {
		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_MODIFY_TERRAIN, 799, 10,
			 PROTO_TERRAIN_WATER, "paint the west landing water");
		if (!wait_code(rt, 3, seq, (uint16_t)PROTO_RESULT_OK)) {
			show_result(rt, 3, seq);
			show_result(rt, 0, seq);
			fail("water paint records OK on leaf 3");
			goto out;
		}
		seq++;
	}
	if (!water) {
		struct proto_action born;
		uint32_t leaf = 0;
		int32_t px = 0;
		int32_t py = 0;

		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 1, 10, RULESET6_KIND_BAG,
			 "create the bag");
		if (!wait_kind(rt, 0, RULESET6_KIND_BAG, 1, 10, &bag) || bag == 0) {
			fail("bag is leaf 0 local (1,10)");
			goto out;
		}
		seq++;
		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 1, 11, RULESET6_KIND_MEAT,
			 "create the meat");
		if (!wait_kind(rt, 0, RULESET6_KIND_MEAT, 1, 11, &meat) || meat == 0) {
			fail("meat is leaf 0 local (1,11)");
			goto out;
		}
		seq++;
		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, meat, "pick up the meat");
		if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK) ||
		    !pack_holds(rt, 0, 42, meat)) {
			show_result(rt, 0, seq);
			fail("meat is in the game-master pack");
			goto out;
		}
		seq++;
		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_DEPOSIT, 0, 0, meat,
			 "deposit the meat into the bag");
		if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK) ||
		    !pack_holds(rt, 0, proto_cargo_container_key(bag), meat)) {
			show_result(rt, 0, seq);
			fail("meat is in the bag");
			goto out;
		}
		seq++;
		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, bag, "pick up the bag");
		if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK) ||
		    !pack_holds(rt, 0, 42, bag)) {
			show_result(rt, 0, seq);
			fail("bag is in the game-master pack");
			goto out;
		}
		seq++;
		memset(&born, 0, sizeof born);
		born.actor_id = 43;
		born.action_id = (uint16_t)PROTO_ACTION_ENTER;
		born.seq = seq;
		expect(sim_test_push(rt, 0, &born) == 0, "push passenger ENTER");
		deadline = now_ms() + 10000;
		while (now_ms() < deadline &&
		       (sim_runtime_find_actor(rt, 43, &leaf, &px, &py) != 0 || leaf != 0u ||
			px != 0 || py != 11))
			usleep(20000);
		if (sim_runtime_find_actor(rt, 43, &leaf, &px, &py) != 0 || leaf != 0u || px != 0 ||
		    py != 11) {
			fail("passenger ENTER lands at leaf 0 local (0,11)");
			goto out;
		}
		seq++;
		push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_PICKUP, 0, 0, passenger,
			 "pick up the passenger");
		if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK) ||
		    !pack_holds(rt, 0, 42, passenger)) {
			show_result(rt, 0, seq);
			fail("passenger is in the game-master pack");
			goto out;
		}
		seq++;
	}
	push_cmd(rt, 0, seq, (uint16_t)PROTO_ACTION_CREATE, 798, 10, RULESET6_KIND_HALL,
		 "create the hall two cells west");
	if (!wait_kind(rt, 3, RULESET6_KIND_HALL, 198, 10, &hall) || hall == 0) {
		fail("hall is leaf 3 local (198,10)");
		goto out;
	}
	seq++;
	push_capability(rt, region, 0, seq, "move-to", hall, "push move-to");
	if (water) {
		deadline = now_ms() + 10000;
		while (now_ms() < deadline && !actor_at(rt, 0, 0, 11))
			usleep(20000);
		if (!actor_at(rt, 0, 0, 11)) {
			show_result(rt, 0, seq);
			fail("water keeps the body on leaf 0 at (0,11)");
			goto out;
		}
		expect(wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK),
		       "water step records OK on leaf 0");
	} else {
		deadline = now_ms() + 10000;
		while (now_ms() < deadline && !actor_at(rt, 3, (int32_t)SIM_SIDE - 1, 10))
			usleep(20000);
		if (!actor_at(rt, 3, (int32_t)SIM_SIDE - 1, 10)) {
			show_result(rt, 0, seq);
			fail("move-to lands on leaf 3 local (199,10)");
			goto out;
		}
		if (!wait_code(rt, 0, seq, (uint16_t)PROTO_RESULT_OK)) {
			show_result(rt, 0, seq);
			fail("crossing records OK on leaf 0");
			goto out;
		}
		memset(token, 0, sizeof token);
		expect(sim_test_result_token(rt, 0, seq, 42, token, sizeof token) == 1 &&
			       strcmp(token, "border") == 0,
		       "crossing token is border");
		{
			uint64_t stamped = 0;
			uint64_t published = 0;

			expect(sim_test_result_agent(rt, 0, seq, 42, &stamped) == 1 && stamped != 0,
			       "crossing stamps a post-step agent version");
			expect(sim_test_pub_agent(rt, 3, 42, &published) == 1 && published == stamped,
			       "destination publishes that agent version");
		}
		{
			uint64_t slot0 = 0;
			uint64_t held = 0;
			uint32_t found = SIM_LEAVES;
			uint32_t kind = 0;

			expect(sim_test_entity_leaf(rt, bag, &found) == 0 && found == 3u,
			       "the bag names leaf 3");
			found = SIM_LEAVES;
			expect(sim_test_entity_leaf(rt, meat, &found) == 0 && found == 3u,
			       "the meat names leaf 3");
			expect(sim_test_pack_at(rt, 3, 42, 0, &slot0, &kind) == 1 && slot0 == bag &&
				       kind == RULESET6_KIND_BAG,
			       "the walker's first pack entry is the bag");
			expect(pack_holds(rt, 3, 42, passenger),
			       "the walker still carries the passenger");
			expect(sim_test_pack_at(rt, 3, proto_cargo_container_key(bag), 0, &held,
						&kind) == 1 &&
				       held == meat && kind == RULESET6_KIND_MEAT,
			       "the bag still holds the meat");
			expect(sim_test_carried(rt, 3, RULESET6_KIND_PLAYER),
			       "the passenger is carried on leaf 3");
			found = SIM_LEAVES;
			expect(sim_test_entity_leaf(rt, passenger, &found) == 0 && found == 3u,
			       "the passenger names leaf 3");
		}
		{
			uint32_t found = SIM_LEAVES;
			uint64_t rejoin = seq + 1u;

			region->session[0].enter.have_spawn = 0;
			region->session[0].enter.spawn_len = 0;
			memset(region->session[0].enter.spawn, 0,
			       sizeof region->session[0].enter.spawn);
			push_cmd(rt, 0, rejoin, (uint16_t)PROTO_ACTION_ENTER, 0, 0, 0,
				 "push empty ENTER after the cross");
			expect(wait_code(rt, 3, rejoin, (uint16_t)PROTO_RESULT_OK),
			       "empty ENTER records OK on leaf 3");
			expect(actor_at(rt, 3, (int32_t)SIM_SIDE - 1, 10),
			       "empty ENTER keeps the body on leaf 3");
			expect(sim_test_entity_leaf(rt, PROTO_PLAYER_OBJECT_BASE + 42ull,
						    &found) == 0 &&
				       found == 3u,
			       "directory still names leaf 3");
		}
		{
			struct proto_action slot;
			uint64_t rejoin = seq + 2u;
			uint32_t found = SIM_LEAVES;
			uint32_t leaf = 0;
			int32_t px = 0;
			int32_t py = 0;

			region->session[1].enter.have_spawn = 0;
			region->session[1].enter.spawn_len = 0;
			memset(region->session[1].enter.spawn, 0,
			       sizeof region->session[1].enter.spawn);
			memset(&slot, 0, sizeof slot);
			slot.actor_id = 43;
			slot.action_id = (uint16_t)PROTO_ACTION_ENTER;
			slot.seq = rejoin;
			expect(sim_test_push(rt, 0, &slot) == 0,
			       "push empty ENTER for the passenger");
			deadline = now_ms() + 10000;
			while (now_ms() < deadline &&
			       !sim_test_result_is(rt, 3, rejoin, 43, (uint16_t)PROTO_RESULT_OK))
				usleep(20000);
			expect(sim_test_result_is(rt, 3, rejoin, 43, (uint16_t)PROTO_RESULT_OK),
			       "empty ENTER for the passenger records OK on leaf 3");
			expect(actor_at(rt, 3, (int32_t)SIM_SIDE - 1, 10),
			       "the walker stays on leaf 3");
			expect(sim_runtime_find_actor(rt, 43, &leaf, &px, &py) != 0,
			       "the passenger has no second standing body");
			expect(pack_holds(rt, 3, 42, passenger),
			       "the passenger stays in the pack");
			expect(sim_test_carried(rt, 3, RULESET6_KIND_PLAYER),
			       "the passenger stays carried");
			expect(sim_test_entity_leaf(rt, passenger, &found) == 0 && found == 3u,
			       "the passenger directory row stays on leaf 3");
		}
	}
out:
	if (rt != NULL)
		sim_runtime_shutdown(rt);
	if (queue_fd >= 0)
		close(queue_fd);
	if (scaffold_fd >= 0)
		close(scaffold_fd);
}

int main(void)
{
	test_geometry();
	test_one_actor();
	test_buried();
	test_two_crowds();
	test_branch_touch();
	test_crowd_face();
	test_price_one();
	test_price_one_split();
	test_hold();
	test_pause();
	test_released_border();
	test_adopt_full();
	test_two_receivers();
	test_corner();
	test_not_branch();
	test_idle();
	test_phase();
	test_nine();
	test_empty();
	test_spawn_suggestion();
	test_pause_route();
	test_entity_route();
	test_world_step_pure();
	test_world_move(0);
	test_world_move(1);
	if (g_fail != 0) {
		fprintf(stderr, "scaffold_test %d failed\n", g_fail);
		return 1;
	}
	printf("scaffold_test ok\n");
	return 0;
}
