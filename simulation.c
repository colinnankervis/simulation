/* Simulation half of the pair. The master posix_spawns this program.
 * It maps the control memfd. When --map-fd is present the ruleset
 * named in the config loads the map file from --map. This process
 * copies that image into the memfd, leaves the published size, and
 * store-releases ready. It keeps that mapping. One world thread
 * drains every session queue and calls the ruleset's apply. It is
 * the only writer of the map cache. The map memfd holds three
 * copies. ruleset5 increases generation once when the tick
 * closes. flush=on copies the cells and the entities on this
 * thread, and a flush thread writes that one STR5 file: temp,
 * fsync, rename over the map path. flush=off does not start that
 * thread and does not write a file. A missing flush key is off.
 * The value objects is not accepted. pause=off and a missing pause
 * key leave the tick running. pause=on lets any player pause.
 * pause=gm requires the game-master bit. The world thread stores
 * the pause bit in the control region's paused word after publish and
 * waits on the existing work_cv when the queue is empty. A logging
 * thread writes simulation_log for every rank at or under the
 * history cutoff (5). simulation_trace is written only when that
 * config key is on and the record passes the trace filter. Both
 * tables take the same row. The high-level log has no off switch.
 * simulation_trace is read once at startup and defaults to off.
 * It exits on SIGTERM.
 * The ruleset contract is docs/architecture/ruleset.md in the
 * protocol repository.
 */

#include "map/map.h"
#include "region/region.h"
#include "rulesets/ruleset5.h"
#include "rulesets/ruleset6.h"
#include "view/view.h"

#include "sim_event.h"

#include <errno.h>
#include <fcntl.h>
#include <mysql.h>
#include <pthread.h>
#include <limits.h>
#include <signal.h>
#include <stdint.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

#define SIM_CNF "/etc/gamed/simulation.cnf"

static const char *game_database;
static struct proto_control_region *control_region;
static const struct sim_ruleset *active_ruleset;
static void *ruleset_state;

/* Three images in one memfd. The world thread copies Front onto
 * Back, applies there, then rotates under the seqlock. The
 * critical section stores front_offset only. flush_mode 0 writes
 * nothing. 1 writes one STR5 file of cells and entities. MySQL
 * stays on the logging thread.
 */
enum {
	FLUSH_OFF = 0,
	FLUSH_ON = 1,
	PAUSE_OFF = 0,
	PAUSE_ON = 1,
	PAUSE_GM = 2
};

static int flush_mode;
static int pause_mode;
static int trace_config;
static int flush_started;
static int flush_stop;
static struct proto_map_chunk *map_slot[3];
static unsigned map_front;
static unsigned map_back;
static unsigned map_hold;
static uint64_t map_stride;
static char map_file[PATH_MAX];
static unsigned char *flush_blob;
static size_t flush_blob_n;
static pthread_mutex_t flush_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t flush_cv = PTHREAD_COND_INITIALIZER;
static pthread_mutex_t publish_mu = PTHREAD_MUTEX_INITIALIZER;
static int flush_pending = -1;
static int flush_busy;
static int flush_exited;
#define SIM_LOG_CAP 256u
/* Ranks 1 through 5 stay on simulation_log. Above that is trace. */
#define SIM_LOG_CUTOFF 5

static int history_keeps(int rank)
{
	return rank > 0 && rank <= SIM_LOG_CUTOFF;
}

static pthread_mutex_t log_mu = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t log_cv = PTHREAD_COND_INITIALIZER;
static pthread_cond_t log_idle_cv = PTHREAD_COND_INITIALIZER;
static struct sim_event log_q[SIM_LOG_CAP];
static uint32_t log_head;
static uint32_t log_count;
static uint64_t drop_count;
static uint64_t drops_reported;
static uint64_t last_tick;
static uint64_t last_gen;
static uint64_t last_world;
static int log_closing;
static int job_active;
static int filter_mode = SIM_TRACE_OFF;
static uint64_t filter_entity;

static void note(const char *fmt, ...);

/* The world thread does not wait on the database. A full queue
 * drops the record and counts it. After shutdown begins, later
 * records are dropped the same way so world_stop stays last.
 */
static void enqueue_event(const struct sim_event *ev)
{
	struct sim_event row;
	int rank;

	if (ev == NULL)
		return;
	rank = sim_event_rank(ev);
	if (rank <= 0)
		return;
	/* Above the cutoff, only a live trace wants the row. Queueing
	 * every step would drop the rows the history log keeps.
	 */
	if (!history_keeps(rank) && !trace_config)
		return;
	row = *ev;
	row.rank = (uint8_t)rank;
	if (pthread_mutex_lock(&log_mu) != 0)
		return;
	if (log_closing || log_count >= SIM_LOG_CAP) {
		drop_count++;
		note("log queue dropped a record\n");
		pthread_cond_signal(&log_cv);
		pthread_mutex_unlock(&log_mu);
		return;
	}
	log_q[(log_head + log_count) % SIM_LOG_CAP] = row;
	log_count++;
	last_tick = row.sim_tick;
	last_gen = row.generation;
	last_world = row.world_version;
	pthread_cond_signal(&log_cv);
	pthread_mutex_unlock(&log_mu);
}

/* Queues world_stop and refuses later records. The caller waits
 * until the logging thread has finished what is already queued.
 */
static void enqueue_stop(void)
{
	struct sim_event ev;

	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_WORLD_STOP;
	if (pthread_mutex_lock(&log_mu) != 0)
		return;
	log_closing = 1;
	ev.sim_tick = last_tick;
	ev.generation = last_gen;
	ev.world_version = last_world;
	ev.rank = (uint8_t)sim_event_rank(&ev);
	if (log_count >= SIM_LOG_CAP)
		drop_count++;
	else {
		log_q[(log_head + log_count) % SIM_LOG_CAP] = ev;
		log_count++;
		last_tick = ev.sim_tick;
		last_gen = ev.generation;
		last_world = ev.world_version;
	}
	pthread_cond_signal(&log_cv);
	pthread_mutex_unlock(&log_mu);
}

/* Stamped from the loaded image. The logging thread is already
 * running. Rank 1, so the row is kept on the high-level log.
 */
static void enqueue_world_start(void)
{
	struct sim_event ev;
	uint64_t tick = 0;
	uint64_t gen = 0;
	uint64_t world = 0;
	const char *detail;

	if (active_ruleset != NULL && active_ruleset->name != NULL &&
	    strcmp(active_ruleset->name, "ruleset6") == 0)
		ruleset6_clock(&tick, &gen, &world);
	else
		ruleset5_clock(&tick, &gen, &world);
	memset(&ev, 0, sizeof ev);
	ev.kind = (uint16_t)SIM_EVENT_WORLD_START;
	ev.sim_tick = tick;
	ev.generation = gen;
	ev.world_version = world;
	detail = trace_config ? "trace_on" : "trace_off";
	if (snprintf(ev.detail, sizeof ev.detail, "%s", detail) > 0)
		ev.have_detail = 1;
	enqueue_event(&ev);
}

static int read_game_config(const char *path);

/* Catalog config_name, taken from the --config file stem. Empty
 * until that path is accepted. */
static char log_game[64];

static void set_log_game(const char *path)
{
	const char *base;
	const char *dot;
	size_t n;

	base = strrchr(path, '/');
	base = base ? base + 1 : path;
	dot = strrchr(base, '.');
	if (dot != NULL && strcmp(dot, ".conf") == 0)
		n = (size_t)(dot - base);
	else
		n = strlen(base);
	if (n == 0 || n >= sizeof log_game)
		return;
	memcpy(log_game, base, n);
	log_game[n] = '\0';
}

/* Local time, the program name, then the message. flockfile keeps
 * one line whole when several threads write.
 */
static void emit_line(FILE *fp, const char *fmt, va_list ap)
{
	char stamp[32];
	time_t now;
	struct tm tm;

	now = time(NULL);
	if (localtime_r(&now, &tm) == NULL ||
	    strftime(stamp, sizeof stamp, "%Y-%m-%d %H:%M:%S", &tm) == 0)
		snprintf(stamp, sizeof stamp, "0000-00-00 00:00:00");
	flockfile(fp);
	fprintf(fp, "%s simulation", stamp);
	if (log_game[0] != '\0')
		fprintf(fp, " %s", log_game);
	fprintf(fp, ": ");
	vfprintf(fp, fmt, ap);
	funlockfile(fp);
}

__attribute__((format(printf, 1, 2)))
static void note(const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	emit_line(stderr, fmt, ap);
	va_end(ap);
}

static void usage(void)
{
	note(
		"usage: simulation --supervisor-fd 3 --control-fd 4 "
		"[--map-fd 5 --map PATH] --database NAME --config PATH\n");
}

/* Four characters of a PROTO_FOURCC, in wire order. */
static void note_magic(const char *name, uint32_t magic)
{
	char text[5];

	text[0] = (char)(magic & 0xffu);
	text[1] = (char)((magic >> 8) & 0xffu);
	text[2] = (char)((magic >> 16) & 0xffu);
	text[3] = (char)((magic >> 24) & 0xffu);
	text[4] = '\0';
	note("%s %s\n", name, text);
}

/* Exports this binary links, then the layout magics and versions
 * those headers were compiled with. */
static void note_build(void)
{
	const struct sim_ruleset *linked[] = {
		sim_ruleset5_export(),
		sim_ruleset6_export(),
	};
	size_t i;

	for (i = 0; i < sizeof linked / sizeof linked[0]; i++) {
		const struct sim_ruleset *rs = linked[i];

		if (rs == NULL || rs->name == NULL)
			note("ruleset: missing\n");
		else
			note("ruleset: %s abi %u\n", rs->name, rs->version);
	}
	note("PROTO_LAYOUT_VERSION %u\n", PROTO_LAYOUT_VERSION);
	note_magic("PROTO_STORE5_MAGIC", PROTO_STORE5_MAGIC);
	note("PROTO_STORE5_VERSION %u\n", PROTO_STORE5_VERSION);
	note_magic("PROTO_MAP5_MAGIC", PROTO_MAP5_MAGIC);
	note("PROTO_MAP5_VERSION %u\n", PROTO_MAP5_VERSION);
	note_magic("PROTO_OBJ5_MAGIC", PROTO_OBJ5_MAGIC);
	note("PROTO_OBJ5_VERSION %u\n", PROTO_OBJ5_VERSION);
	note_magic("PROTO_STORE6_MAGIC", PROTO_STORE6_MAGIC);
	note("PROTO_STORE6_VERSION %u\n", PROTO_STORE6_VERSION);
	note_magic("PROTO_MAP6_MAGIC", PROTO_MAP6_MAGIC);
	note("PROTO_MAP6_VERSION %u\n", PROTO_MAP6_VERSION);
	note_magic("PROTO_OBJ6_MAGIC", PROTO_OBJ6_MAGIC);
	note("PROTO_OBJ6_VERSION %u\n", PROTO_OBJ6_VERSION);
	note("PROTO_MAP_VERSION %u\n", PROTO_MAP_VERSION);
	note_magic("PROTO_VIEW_MAGIC", PROTO_VIEW_MAGIC);
	note_magic("PROTO_QUEUE_MAGIC", PROTO_QUEUE_MAGIC);
	note_magic("PROTO_CONTROL_REGION_MAGIC", PROTO_CONTROL_REGION_MAGIC);
}

static int ruleset_ok(const struct sim_ruleset *ruleset, const char *name)
{
	if (ruleset == NULL || ruleset->name == NULL || name == NULL)
		return 0;
	if (ruleset->version != SIM_RULESET_VERSION)
		return 0;
	if (strcmp(ruleset->name, name) != 0)
		return 0;
	if (ruleset->load == NULL || ruleset->apply == NULL ||
	    ruleset->legal_actions == NULL)
		return 0;
	return 1;
}

static const struct sim_ruleset *match_ruleset(const char *name)
{
	const struct sim_ruleset *ruleset6 = sim_ruleset6_export();
	const struct sim_ruleset *ruleset5 = sim_ruleset5_export();

	if (ruleset_ok(ruleset6, name))
		return ruleset6;
	if (ruleset_ok(ruleset5, name))
		return ruleset5;
	return NULL;
}

static int using_ruleset6(void)
{
	return active_ruleset != NULL && active_ruleset->name != NULL &&
	       strcmp(active_ruleset->name, "ruleset6") == 0;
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
	if (slash == NULL) {
		fd = open(".", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	} else if (slash == path) {
		fd = open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	} else {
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

static int path_suffix(const char *path, const char *suffix, char *out, size_t cap)
{
	size_t n;
	size_t s;

	if (path == NULL || suffix == NULL || out == NULL)
		return -1;
	n = strlen(path);
	s = strlen(suffix);
	if (n + s >= cap)
		return -1;
	memcpy(out, path, n);
	memcpy(out + n, suffix, s + 1);
	return 0;
}

/* Bytes go to path.tmp and that file is fsynced. The caller renames. */
static int write_temp(const char *path, const unsigned char *bytes, size_t n)
{
	char tmp[PATH_MAX];
	int fd;

	if (path == NULL || path[0] == '\0' || bytes == NULL || n == 0)
		return -1;
	if (path_suffix(path, ".tmp", tmp, sizeof tmp) != 0)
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
	return 0;
}

/* Bytes go to path.tmp, then fsync, then rename over path, then
 * an fsync of the parent directory. A failed rename leaves the
 * previous file in place.
 */
static int write_store(const char *path, const unsigned char *bytes, size_t n)
{
	char tmp[PATH_MAX];

	if (write_temp(path, bytes, n) != 0)
		goto fail;
	if (path_suffix(path, ".tmp", tmp, sizeof tmp) != 0)
		goto fail;
	if (rename(tmp, path) != 0) {
		unlink(tmp);
		goto fail;
	}
	if (fsync_parent(path) != 0)
		goto fail;
	return 0;
fail:
	note("map %s: %s\n", path, strerror(errno));
	return -1;
}

/* Three copies. The published size stays one image. front_offset
 * starts at 0, which region init already stored.
 */
static int publish_map_triple(int mapfd, void *image, uint64_t nbytes)
{
	size_t stride;
	size_t total;
	void *mapped;
	unsigned i;

	if (image == NULL || nbytes < sizeof(struct proto_map_chunk) ||
	    nbytes > (uint64_t)SIZE_MAX / 3u) {
		free(image);
		note("map memfd: invalid image\n");
		return -1;
	}
	stride = (size_t)nbytes;
	total = stride * 3u;
	if (ftruncate(mapfd, (off_t)total) != 0) {
		free(image);
		note("map memfd: %s\n", strerror(errno));
		return -1;
	}
	mapped = mmap(NULL, total, PROT_READ | PROT_WRITE, MAP_SHARED, mapfd, 0);
	if (mapped == MAP_FAILED) {
		free(image);
		note("map memfd: %s\n", strerror(errno));
		return -1;
	}
	for (i = 0; i < 3u; i++) {
		map_slot[i] = (struct proto_map_chunk *)((unsigned char *)mapped +
							 (size_t)i * stride);
		memcpy(map_slot[i], image, stride);
	}
	free(image);
	map_front = 0;
	map_back = 1;
	map_hold = 2;
	map_stride = nbytes;
	ruleset_state = map_slot[map_back];
	return 0;
}

static void sync_back(void)
{
	if (map_slot[map_front] == NULL || map_front == map_back)
		return;
	memcpy(map_slot[map_back], map_slot[map_front], (size_t)map_stride);
	ruleset_state = map_slot[map_back];
}

/* Queue one STR5 image. The caller owns the buffer until this
 * function returns. NULL means the file has nothing new. A queued
 * buffer belongs to the flush thread.
 */
static void queue_flush(unsigned char *bytes, size_t n)
{
	if (bytes == NULL)
		return;
	pthread_mutex_lock(&flush_mu);
	if (__atomic_load_n(&flush_stop, __ATOMIC_ACQUIRE) || !flush_started) {
		pthread_mutex_unlock(&flush_mu);
		free(bytes);
		if (active_ruleset != NULL && active_ruleset->save_result != NULL)
			active_ruleset->save_result(0);
		return;
	}
	free(flush_blob);
	flush_blob = bytes;
	flush_blob_n = n;
	flush_pending = 0;
	pthread_cond_signal(&flush_cv);
	pthread_mutex_unlock(&flush_mu);
}

/* Wait until the flush thread is idle, then rotate. The seqlock
 * covers the front_offset store and nothing else. Returns 1 only
 * after that store. A shutdown that has already begun returns 0
 * and leaves Back unpublished so a queued snapshot can still be
 * written. The file copy is taken on this thread after the rotate.
 */
static int publish_front(void)
{
	unsigned front;
	unsigned back;
	unsigned hold;
	unsigned new_front;
	unsigned new_back;
	unsigned new_hold;
	unsigned char *bytes = NULL;
	size_t nbytes = 0;
	void *published;
	uint32_t seq;

	pthread_mutex_lock(&flush_mu);
	while ((flush_busy || flush_pending >= 0) &&
	       !__atomic_load_n(&flush_stop, __ATOMIC_ACQUIRE))
		pthread_cond_wait(&flush_cv, &flush_mu);
	if (__atomic_load_n(&flush_stop, __ATOMIC_ACQUIRE)) {
		pthread_mutex_unlock(&flush_mu);
		return 0;
	}
	pthread_mutex_unlock(&flush_mu);

	pthread_mutex_lock(&publish_mu);
	if (__atomic_load_n(&flush_stop, __ATOMIC_ACQUIRE) || control_region == NULL) {
		pthread_mutex_unlock(&publish_mu);
		return 0;
	}
	front = map_front;
	back = map_back;
	hold = map_hold;
	new_front = back;
	new_hold = front;
	new_back = hold;
	seq = __atomic_load_n(&control_region->map[0].sequence, __ATOMIC_RELAXED);
	__atomic_store_n(&control_region->map[0].sequence, seq + 1u, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&control_region->map[0].front_offset,
			 (uint64_t)new_front * map_stride, __ATOMIC_RELAXED);
	__atomic_thread_fence(__ATOMIC_RELEASE);
	__atomic_store_n(&control_region->map[0].sequence, seq + 2u, __ATOMIC_RELAXED);
	map_front = new_front;
	map_hold = new_hold;
	map_back = new_back;
	ruleset_state = map_slot[new_back];
	/* save sees the image just published. The next back is the
	 * slot the following tick will overwrite.
	 */
	published = map_slot[new_front];
	pthread_mutex_unlock(&publish_mu);

	if (control_region != NULL && published != NULL) {
		uint32_t magic = 0;
		uint32_t flags = 0;
		uint32_t bit = 0;

		memcpy(&magic, published, sizeof magic);
		if (magic == PROTO_MAP6_MAGIC)
			flags = ((const struct proto_map6_chunk *)published)->flags;
		else
			flags = ((const struct proto_map_chunk *)published)->flags;
		if ((flags & PROTO_MAP_PAUSED) != 0)
			bit = 1u;
		__atomic_store_n(&control_region->paused, bit, __ATOMIC_RELEASE);
	}

	if (!flush_mode || active_ruleset == NULL || active_ruleset->save == NULL)
		return 1;
	if (active_ruleset->save(published, &bytes, &nbytes) != 0) {
		note("map %s: store copy failed\n", map_file);
		if (active_ruleset->save_result != NULL)
			active_ruleset->save_result(0);
		return 1;
	}
	queue_flush(bytes, nbytes);
	return 1;
}

static void *flush_thread(void *unused)
{
	(void)unused;
	for (;;) {
		unsigned char *bytes;
		size_t n;
		int ok;

		pthread_mutex_lock(&flush_mu);
		while (!__atomic_load_n(&flush_stop, __ATOMIC_ACQUIRE) && flush_pending < 0)
			pthread_cond_wait(&flush_cv, &flush_mu);
		if (__atomic_load_n(&flush_stop, __ATOMIC_ACQUIRE) && flush_pending < 0) {
			flush_exited = 1;
			pthread_cond_broadcast(&flush_cv);
			pthread_mutex_unlock(&flush_mu);
			return NULL;
		}
		bytes = flush_blob;
		n = flush_blob_n;
		flush_blob = NULL;
		flush_blob_n = 0;
		flush_pending = -1;
		flush_busy = 1;
		pthread_mutex_unlock(&flush_mu);
		ok = 1;
		if (bytes != NULL &&
		    (map_file[0] == '\0' || write_store(map_file, bytes, n) != 0))
			ok = 0;
		free(bytes);
		if (!ok && active_ruleset != NULL && active_ruleset->save_result != NULL)
			active_ruleset->save_result(0);
		pthread_mutex_lock(&flush_mu);
		flush_busy = 0;
		pthread_cond_broadcast(&flush_cv);
		pthread_mutex_unlock(&flush_mu);
	}
	return NULL;
}

static int ident_ok(const char *s)
{
	size_t i;
	size_t n;

	if (s == NULL)
		return 0;
	n = strlen(s);
	if (n < 1 || n > 32)
		return 0;
	if (!((s[0] >= 'A' && s[0] <= 'Z') || (s[0] >= 'a' && s[0] <= 'z')))
		return 0;
	for (i = 1; i < n; i++) {
		char c = s[i];

		if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
		      (c >= '0' && c <= '9') || c == '_'))
			return 0;
	}
	return 1;
}

static int need_fd(const char *arg)
{
	char *end = NULL;
	long n;

	errno = 0;
	n = strtol(arg, &end, 10);
	if (errno != 0 || end == arg || *end != '\0' || n < 0 || n > 1024)
		return -1;
	if (fcntl((int)n, F_GETFD) < 0)
		return -1;
	return (int)n;
}

static int log_idle_locked(void);

static void *signal_thread(void *unused)
{
	sigset_t set;
	int sig;

	(void)unused;
	sigemptyset(&set);
	sigaddset(&set, SIGHUP);
	sigaddset(&set, SIGTERM);
	sigaddset(&set, SIGINT);
	sigaddset(&set, SIGCHLD);
	for (;;) {
		if (sigwait(&set, &sig) != 0)
			continue;
		if (sig == SIGTERM || sig == SIGINT || sig == SIGHUP) {
			/* flush=off has nothing to write. The wait is
			 * bounded so a stuck fsync still ends.
			 */
			if (flush_mode &&
			    __atomic_load_n(&flush_started, __ATOMIC_ACQUIRE)) {
				struct timespec ts;

				__atomic_store_n(&flush_stop, 1, __ATOMIC_RELEASE);
				pthread_mutex_lock(&flush_mu);
				pthread_cond_broadcast(&flush_cv);
				clock_gettime(CLOCK_REALTIME, &ts);
				ts.tv_sec += 5;
				while (!flush_exited) {
					if (pthread_cond_timedwait(&flush_cv, &flush_mu,
								   &ts) == ETIMEDOUT)
						break;
				}
				pthread_mutex_unlock(&flush_mu);
			}
			enqueue_stop();
			if (pthread_mutex_lock(&log_mu) == 0) {
				struct timespec ts;

				clock_gettime(CLOCK_REALTIME, &ts);
				ts.tv_sec += 5;
				while (!log_idle_locked()) {
					if (pthread_cond_timedwait(&log_idle_cv, &log_mu, &ts) ==
					    ETIMEDOUT)
						break;
				}
				pthread_mutex_unlock(&log_mu);
			}
			_exit(0);
		}
	}
	return NULL;
}

static MYSQL *open_db(void)
{
	MYSQL *db;
	unsigned int timeout = 5;

	db = mysql_init(NULL);
	if (db == NULL)
		return NULL;
	mysql_options(db, MYSQL_READ_DEFAULT_FILE, SIM_CNF);
	mysql_options(db, MYSQL_READ_DEFAULT_GROUP, "client");
	mysql_options(db, MYSQL_OPT_CONNECT_TIMEOUT, &timeout);
	if (mysql_real_connect(db, NULL, NULL, NULL, game_database, 0, NULL, 0) == NULL) {
		note("database: %s\n", mysql_error(db));
		mysql_close(db);
		return NULL;
	}
	mysql_autocommit(db, 1);
	mysql_set_character_set(db, "utf8mb4");
	{
		my_socket sock = mysql_get_socket(db);

		if (sock != (my_socket)-1)
			fcntl((int)sock, F_SETFD, FD_CLOEXEC);
	}
	return db;
}

static MYSQL_STMT *log_stmt;
static MYSQL_STMT *trace_stmt;
static MYSQL_STMT *admin_stmt;

static void close_stmts(void)
{
	if (log_stmt != NULL) {
		mysql_stmt_close(log_stmt);
		log_stmt = NULL;
	}
	if (trace_stmt != NULL) {
		mysql_stmt_close(trace_stmt);
		trace_stmt = NULL;
	}
	if (admin_stmt != NULL) {
		mysql_stmt_close(admin_stmt);
		admin_stmt = NULL;
	}
}

static int db_live(MYSQL **db)
{
	if (*db != NULL && mysql_ping(*db) == 0)
		return 0;
	close_stmts();
	if (*db != NULL)
		mysql_close(*db);
	*db = open_db();
	return *db == NULL ? -1 : 0;
}

static struct sim_event job_ev;
static int job_need_log;
static int job_need_trace;
static int job_log_done;
static int job_trace_done;
static int job_from_queue;

static int log_idle_locked(void)
{
	return log_count == 0 && !job_active && drop_count == drops_reported;
}

static void arm_job(const struct sim_event *ev, int from_queue)
{
	int rank = sim_event_rank(ev);

	job_ev = *ev;
	job_ev.rank = (uint8_t)rank;
	job_need_log = history_keeps(rank);
	job_need_trace = 0;
	if (trace_config && rank > 0 && ev->kind != (uint16_t)SIM_EVENT_LOG_DROP) {
		if (sim_event_is_control(ev->kind) ||
		    sim_event_keep(ev, filter_mode, filter_entity))
			job_need_trace = 1;
	}
	job_log_done = job_need_log ? 0 : 1;
	job_trace_done = job_need_trace ? 0 : 1;
	job_from_queue = from_queue;
	job_active = 1;
}

/* Called with log_mu held. Queue rows come before a drop report
 * so a shutdown record is not stuck behind the counter.
 */
static int take_job(void)
{
	if (log_count > 0) {
		struct sim_event ev = log_q[log_head];

		last_tick = ev.sim_tick;
		last_gen = ev.generation;
		last_world = ev.world_version;
		arm_job(&ev, 1);
		return 1;
	}
	if (drop_count > drops_reported) {
		struct sim_event ev;
		int n;

		memset(&ev, 0, sizeof ev);
		ev.kind = (uint16_t)SIM_EVENT_LOG_DROP;
		ev.sim_tick = last_tick;
		ev.generation = last_gen;
		ev.world_version = last_world;
		n = snprintf(ev.detail, sizeof ev.detail, "%llu",
			     (unsigned long long)drop_count);
		if (n > 0 && (size_t)n < sizeof ev.detail)
			ev.have_detail = 1;
		drops_reported = drop_count;
		arm_job(&ev, 0);
		return 1;
	}
	return 0;
}

static void high_fields(const struct sim_event *ev, char *action, size_t action_n, char *target,
			size_t target_n, int *have_target, char *outcome, size_t outcome_n)
{
	*have_target = 0;
	target[0] = '\0';
	snprintf(action, action_n, "other");
	snprintf(outcome, outcome_n, "ok");
	switch (ev->kind) {
	case SIM_EVENT_WORLD_START:
		snprintf(action, action_n, "start");
		if (ev->have_detail)
			snprintf(outcome, outcome_n, "%s", ev->detail);
		break;
	case SIM_EVENT_WORLD_STOP:
		snprintf(action, action_n, "stop");
		break;
	case SIM_EVENT_ENTITY_CREATED:
	case SIM_EVENT_ENTITY_DESTROYED:
	case SIM_EVENT_ENTITY_RELEASED:
		if (ev->have_detail)
			snprintf(action, action_n, "%s", ev->detail);
		if (ev->have_entity) {
			snprintf(target, target_n, "%llu", (unsigned long long)ev->entity_id);
			*have_target = 1;
		}
		break;
	case SIM_EVENT_TRACE_MODE:
		snprintf(action, action_n, "trace_mode");
		if (ev->have_detail) {
			snprintf(target, target_n, "%s", ev->detail);
			*have_target = 1;
		}
		break;
	case SIM_EVENT_TRACE_TARGET:
		snprintf(action, action_n, "trace_target");
		if (ev->have_target) {
			snprintf(target, target_n, "%llu", (unsigned long long)ev->target_id);
			*have_target = 1;
		}
		break;
	case SIM_EVENT_LOG_DROP:
		snprintf(action, action_n, "drop");
		if (ev->have_detail)
			snprintf(outcome, outcome_n, "%s", ev->detail);
		break;
	case SIM_EVENT_INVENTORY_CHANGE:
		snprintf(action, action_n, "inventory");
		if (ev->have_detail)
			snprintf(action, action_n, "%s", ev->detail);
		if (ev->have_target) {
			snprintf(target, target_n, "%llu", (unsigned long long)ev->target_id);
			*have_target = 1;
		}
		break;
	case SIM_EVENT_VITALS_CHANGE:
		snprintf(action, action_n, "vitals");
		if (ev->have_entity) {
			snprintf(target, target_n, "%llu", (unsigned long long)ev->entity_id);
			*have_target = 1;
		}
		break;
	case SIM_EVENT_FIRST_CONTACT:
		snprintf(action, action_n, "contact");
		if (ev->have_entity) {
			snprintf(target, target_n, "%llu", (unsigned long long)ev->entity_id);
			*have_target = 1;
		}
		break;
	case SIM_EVENT_COMMAND_ACCEPTED:
		if (ev->have_detail && strcmp(ev->detail, "terrain") == 0)
			snprintf(action, action_n, "terrain");
		else
			snprintf(action, action_n, "accepted");
		if (ev->have_target) {
			snprintf(target, target_n, "%llu", (unsigned long long)ev->target_id);
			*have_target = 1;
		}
		break;
	case SIM_EVENT_COMMAND_REJECTED:
		snprintf(action, action_n, "rejected");
		if (ev->have_detail)
			snprintf(outcome, outcome_n, "%s", ev->detail);
		if (ev->have_target) {
			snprintf(target, target_n, "%llu", (unsigned long long)ev->target_id);
			*have_target = 1;
		}
		break;
	case SIM_EVENT_POSITION_SETTLED:
		snprintf(action, action_n, "move");
		if (ev->have_entity) {
			snprintf(target, target_n, "%llu", (unsigned long long)ev->entity_id);
			*have_target = 1;
		}
		break;
	case SIM_EVENT_AFFORDANCE_REBUILT:
		snprintf(action, action_n, "rebuild");
		break;
	case SIM_EVENT_BIRTH:
	case SIM_EVENT_DEATH:
		if (ev->have_detail)
			snprintf(action, action_n, "%s", ev->detail);
		if (ev->have_entity) {
			snprintf(target, target_n, "%llu", (unsigned long long)ev->entity_id);
			*have_target = 1;
		}
		break;
	default:
		break;
	}
}

static MYSQL_STMT *prepare_insert(MYSQL *db, MYSQL_STMT **slot, const char *sql_fmt)
{
	char sql[1024];
	MYSQL_STMT *st;
	int n;

	if (*slot != NULL)
		return *slot;
	if (game_database == NULL)
		return NULL;
	n = snprintf(sql, sizeof sql, sql_fmt, game_database);
	if (n < 0 || (size_t)n >= sizeof sql)
		return NULL;
	st = mysql_stmt_init(db);
	if (st == NULL)
		return NULL;
	if (mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0) {
		note("log: %s\n", mysql_stmt_error(st));
		mysql_stmt_close(st);
		return NULL;
	}
	*slot = st;
	return st;
}

static int bind_u64(MYSQL_BIND *b, uint64_t *value, char *is_null)
{
	memset(b, 0, sizeof *b);
	b->buffer_type = MYSQL_TYPE_LONGLONG;
	b->buffer = value;
	b->is_unsigned = 1;
	b->is_null = is_null;
	return 0;
}

static int bind_u32(MYSQL_BIND *b, uint32_t *value, char *is_null)
{
	memset(b, 0, sizeof *b);
	b->buffer_type = MYSQL_TYPE_LONG;
	b->buffer = value;
	b->is_unsigned = 1;
	b->is_null = is_null;
	return 0;
}

static int bind_i32(MYSQL_BIND *b, int32_t *value, char *is_null)
{
	memset(b, 0, sizeof *b);
	b->buffer_type = MYSQL_TYPE_LONG;
	b->buffer = value;
	b->is_unsigned = 0;
	b->is_null = is_null;
	return 0;
}

static int bind_str(MYSQL_BIND *b, const char *text, unsigned long *length, char *is_null)
{
	memset(b, 0, sizeof *b);
	*length = text == NULL ? 0 : (unsigned long)strlen(text);
	b->buffer_type = MYSQL_TYPE_STRING;
	b->buffer = (void *)(text == NULL ? "" : text);
	b->buffer_length = *length;
	b->length = length;
	b->is_null = is_null;
	return 0;
}

/* 0 inserted. -1 retries the same row.
 * Both tables take this row. A missing have_* flag stores NULL.
 */
static int insert_event(MYSQL *db, MYSQL_STMT **slot, const char *sql_fmt,
			 const struct sim_event *ev)
{
	MYSQL_STMT *st;
	MYSQL_BIND bind[23];
	char action[32];
	char target_text[64];
	char outcome[32];
	char source[8];
	const char *kind;
	unsigned long kind_len;
	unsigned long action_len;
	unsigned long target_len;
	unsigned long outcome_len;
	unsigned long old_len;
	unsigned long new_len;
	unsigned long detail_len;
	unsigned long source_len;
	char actor_null;
	char text_null;
	char id_null;
	char kind_null;
	char action_null;
	char entity_null;
	char old_null;
	char new_null;
	char detail_null;
	char caste_null;
	char target_actor_null;
	char entity_kind_null;
	char xy_null;
	char amount_null;
	char source_null;
	uint64_t tick;
	uint64_t generation;
	uint64_t world;
	uint64_t actor;
	uint64_t target_id;
	uint64_t entity;
	uint64_t caste;
	uint64_t target_actor;
	uint32_t target_kind;
	uint32_t entity_kind;
	int32_t x;
	int32_t y;
	int32_t amount;
	unsigned short action_id;
	unsigned char rank;
	int have_text;

	kind = sim_event_kind_name(ev->kind);
	rank = (unsigned char)sim_event_rank(ev);
	if (kind == NULL || rank == 0)
		return 0;
	st = prepare_insert(db, slot, sql_fmt);
	if (st == NULL)
		return -1;
	high_fields(ev, action, sizeof action, target_text, sizeof target_text, &have_text,
		    outcome, sizeof outcome);
	tick = ev->sim_tick;
	generation = ev->generation;
	world = ev->world_version;
	actor = ev->actor_id;
	target_id = ev->target_id;
	target_kind = ev->target_kind;
	entity = ev->entity_id;
	caste = ev->caste_id;
	target_actor = ev->target_actor_id;
	entity_kind = ev->entity_kind;
	x = ev->x;
	y = ev->y;
	amount = ev->amount;
	action_id = ev->action_id;
	source[0] = '\0';
	if (ev->have_source)
		snprintf(source, sizeof source, "%s", ev->source);
	actor_null = ev->have_actor ? 0 : 1;
	text_null = have_text ? 0 : 1;
	id_null = ev->have_target ? 0 : 1;
	kind_null = ev->have_target_kind ? 0 : 1;
	action_null = ev->have_action ? 0 : 1;
	entity_null = ev->have_entity ? 0 : 1;
	old_null = ev->have_old ? 0 : 1;
	new_null = ev->have_new ? 0 : 1;
	detail_null = ev->have_detail ? 0 : 1;
	caste_null = ev->have_caste ? 0 : 1;
	target_actor_null = ev->have_target_actor ? 0 : 1;
	entity_kind_null = ev->have_entity_kind ? 0 : 1;
	xy_null = ev->have_xy ? 0 : 1;
	amount_null = ev->have_amount ? 0 : 1;
	source_null = ev->have_source ? 0 : 1;
	memset(bind, 0, sizeof bind);
	bind_u64(&bind[0], &tick, NULL);
	bind_u64(&bind[1], &generation, NULL);
	bind_u64(&bind[2], &world, NULL);
	bind_str(&bind[3], kind, &kind_len, NULL);
	bind_u64(&bind[4], &actor, &actor_null);
	bind_u64(&bind[5], &caste, &caste_null);
	bind_str(&bind[6], action, &action_len, NULL);
	memset(&bind[7], 0, sizeof bind[7]);
	bind[7].buffer_type = MYSQL_TYPE_SHORT;
	bind[7].buffer = &action_id;
	bind[7].is_unsigned = 1;
	bind[7].is_null = &action_null;
	bind_str(&bind[8], target_text, &target_len, &text_null);
	bind_u64(&bind[9], &target_id, &id_null);
	bind_u32(&bind[10], &target_kind, &kind_null);
	bind_u64(&bind[11], &target_actor, &target_actor_null);
	bind_u64(&bind[12], &entity, &entity_null);
	bind_u32(&bind[13], &entity_kind, &entity_kind_null);
	bind_i32(&bind[14], &x, &xy_null);
	bind_i32(&bind[15], &y, &xy_null);
	bind_i32(&bind[16], &amount, &amount_null);
	bind_str(&bind[17], source, &source_len, &source_null);
	bind_str(&bind[18], ev->old_value, &old_len, &old_null);
	bind_str(&bind[19], ev->new_value, &new_len, &new_null);
	bind_str(&bind[20], ev->detail, &detail_len, &detail_null);
	bind_str(&bind[21], outcome, &outcome_len, NULL);
	memset(&bind[22], 0, sizeof bind[22]);
	bind[22].buffer_type = MYSQL_TYPE_TINY;
	bind[22].buffer = &rank;
	bind[22].is_unsigned = 1;
	if (mysql_stmt_bind_param(st, bind) != 0 || mysql_stmt_execute(st) != 0) {
		note("log: %s\n", mysql_stmt_error(st));
		return -1;
	}
	return 0;
}

static int insert_high(MYSQL *db, const struct sim_event *ev)
{
	static const char *sql_fmt =
		"INSERT INTO `%s`.simulation_log "
		"(sim_tick, generation, world_version, event_kind, actor_id, caste_id, action, "
		"action_id, target, target_id, target_kind, target_actor_id, entity_id, "
		"entity_kind, x, y, amount, source, old_value, new_value, detail, outcome, "
		"log_rank) "
		"VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";

	return insert_event(db, &log_stmt, sql_fmt, ev);
}

static int insert_trace(MYSQL *db, const struct sim_event *ev)
{
	static const char *sql_fmt =
		"INSERT INTO `%s`.simulation_trace "
		"(sim_tick, generation, world_version, event_kind, actor_id, caste_id, action, "
		"action_id, target, target_id, target_kind, target_actor_id, entity_id, "
		"entity_kind, x, y, amount, source, old_value, new_value, detail, outcome, "
		"log_rank) "
		"VALUES (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)";

	if (ev->kind == (uint16_t)SIM_EVENT_LOG_DROP)
		return 0;
	return insert_event(db, &trace_stmt, sql_fmt, ev);
}

static void apply_filter(const struct sim_event *ev)
{
	if (ev->kind == (uint16_t)SIM_EVENT_TRACE_MODE && ev->have_target) {
		if (ev->target_id == 0)
			filter_mode = SIM_TRACE_OFF;
		else if (ev->target_id == 1)
			filter_mode = SIM_TRACE_ALL;
		else if (ev->target_id == 2)
			filter_mode = SIM_TRACE_ENTITY;
	}
	if (ev->kind == (uint16_t)SIM_EVENT_TRACE_TARGET && ev->have_target)
		filter_entity = ev->target_id;
}

static void finish_job(void)
{
	if (job_from_queue && log_count > 0) {
		log_head = (log_head + 1u) % SIM_LOG_CAP;
		log_count--;
	}
	apply_filter(&job_ev);
	job_active = 0;
	if (log_idle_locked())
		pthread_cond_broadcast(&log_idle_cv);
}

static void log_pause(void)
{
	struct timespec pause;

	note("record was not logged\n");
	pause.tv_sec = 1;
	pause.tv_nsec = 0;
	nanosleep(&pause, NULL);
}

static uint32_t admin_threshold(uint32_t max_occ, uint32_t cap)
{
	uint32_t pct;

	if (cap == 0)
		return 0;
	pct = max_occ * 100u / cap;
	if (pct >= 100u)
		return 100u;
	if (pct >= 95u)
		return 95u;
	if (pct >= 90u)
		return 90u;
	if (pct >= 75u)
		return 75u;
	if (pct >= 50u)
		return 50u;
	if (pct >= 25u)
		return 25u;
	if (pct >= 10u)
		return 10u;
	if (pct >= 5u)
		return 5u;
	return 0;
}

static int admin_told;

static void admin_fail(void)
{
	if (!admin_told) {
		note("admin_log was not written\n");
		admin_told = 1;
	}
}

static int admin_insert(MYSQL *db, const char *region, uint32_t current, uint32_t max_occ,
			uint32_t thr)
{
	static const char *sql_fmt =
		"INSERT INTO `%s`.admin_log "
		"(process_name, region_name, current_occ, max_occ, threshold_pct) "
		"VALUES (?,?,?,?,?)";
	MYSQL_STMT *st;
	MYSQL_BIND b[5];
	unsigned long plen;
	unsigned long rlen;
	char process[] = "simulation";
	uint32_t cur;
	uint32_t mx;
	unsigned char pct;

	if (admin_stmt == NULL) {
		char sql[1024];
		int n;

		if (game_database == NULL)
			return -1;
		n = snprintf(sql, sizeof sql, sql_fmt, game_database);
		if (n < 0 || (size_t)n >= sizeof sql)
			return -1;
		st = mysql_stmt_init(db);
		if (st == NULL)
			return -1;
		if (mysql_stmt_prepare(st, sql, (unsigned long)strlen(sql)) != 0) {
			mysql_stmt_close(st);
			return -1;
		}
		admin_stmt = st;
	}
	st = admin_stmt;
	plen = (unsigned long)strlen(process);
	rlen = (unsigned long)strlen(region);
	cur = current;
	mx = max_occ;
	pct = (unsigned char)thr;
	memset(b, 0, sizeof b);
	b[0].buffer_type = MYSQL_TYPE_STRING;
	b[0].buffer = process;
	b[0].buffer_length = plen;
	b[0].length = &plen;
	b[1].buffer_type = MYSQL_TYPE_STRING;
	b[1].buffer = (void *)region;
	b[1].buffer_length = rlen;
	b[1].length = &rlen;
	b[2].buffer_type = MYSQL_TYPE_LONG;
	b[2].buffer = &cur;
	b[2].is_unsigned = 1;
	b[3].buffer_type = MYSQL_TYPE_LONG;
	b[3].buffer = &mx;
	b[3].is_unsigned = 1;
	b[4].buffer_type = MYSQL_TYPE_TINY;
	b[4].buffer = &pct;
	b[4].is_unsigned = 1;
	if (mysql_stmt_bind_param(st, b) != 0 || mysql_stmt_execute(st) != 0) {
		mysql_stmt_close(st);
		admin_stmt = NULL;
		return -1;
	}
	return 0;
}

static void admin_sample(MYSQL **db)
{
	uint32_t i;

	if (control_region == NULL)
		return;
	for (i = 0; i < PROTO_CONTROL_REGION_SESSION_CAP; i++) {
		struct proto_action_queue *q = &control_region->session[i].queue;
		uint32_t wr;
		uint32_t rd;
		uint32_t cap;
		uint32_t cur;
		uint32_t mx;
		uint32_t last;
		uint32_t thr;
		char region[16];

		wr = atomic_load_explicit((_Atomic uint32_t *)&q->write_index,
					  memory_order_acquire);
		rd = atomic_load_explicit((_Atomic uint32_t *)&q->read_index,
					  memory_order_acquire);
		mx = atomic_load_explicit((_Atomic uint32_t *)&q->max_occupancy,
					  memory_order_acquire);
		last = atomic_load_explicit((_Atomic uint32_t *)&q->last_threshold,
					    memory_order_acquire);
		cap = q->capacity != 0 ? q->capacity : PROTO_QUEUE_CAP;
		cur = wr - rd;
		if (cur > cap)
			cur = cap;
		thr = admin_threshold(mx, cap);
		if (thr == 0 || thr <= last)
			continue;
		if (db_live(db) != 0) {
			admin_fail();
			return;
		}
		snprintf(region, sizeof region, "session-%u", i);
		if (admin_insert(*db, region, cur, mx, thr) != 0) {
			admin_fail();
			return;
		}
		atomic_store_explicit((_Atomic uint32_t *)&q->last_threshold, thr,
				      memory_order_release);
	}
}

/* The head stays until every required insert succeeds.
 * The filter changes when the control row has been written,
 * so earlier rows still use the previous mode.
 */
static void *logging_thread(void *unused)
{
	MYSQL *db = NULL;

	(void)unused;
	mysql_thread_init();
	for (;;) {
		int timed_out = 0;

		if (pthread_mutex_lock(&log_mu) != 0)
			continue;
		while (!job_active && !take_job()) {
			struct timespec ts;
			int wr;

			if (clock_gettime(CLOCK_REALTIME, &ts) != 0) {
				if (pthread_cond_wait(&log_cv, &log_mu) != 0) {
					pthread_mutex_unlock(&log_mu);
					goto wait_failed;
				}
				continue;
			}
			ts.tv_nsec += 200000000L;
			if (ts.tv_nsec >= 1000000000L) {
				ts.tv_sec++;
				ts.tv_nsec -= 1000000000L;
			}
			wr = pthread_cond_timedwait(&log_cv, &log_mu, &ts);
			if (wr == ETIMEDOUT) {
				timed_out = 1;
				break;
			}
			if (wr != 0) {
				pthread_mutex_unlock(&log_mu);
				goto wait_failed;
			}
		}
		pthread_mutex_unlock(&log_mu);
		if (timed_out) {
			admin_sample(&db);
			continue;
		}
		if (!job_log_done) {
			if (db_live(&db) != 0 || insert_high(db, &job_ev) != 0) {
				log_pause();
				continue;
			}
			job_log_done = 1;
		}
		if (!job_trace_done) {
			if (db_live(&db) != 0 || insert_trace(db, &job_ev) != 0) {
				log_pause();
				continue;
			}
			job_trace_done = 1;
		}
		while (pthread_mutex_lock(&log_mu) != 0)
			continue;
		finish_job();
		pthread_mutex_unlock(&log_mu);
		admin_sample(&db);
		continue;
	wait_failed:
		;
	}
	mysql_close(db);
	mysql_thread_end();
	return NULL;
}

/* Drain the actions that are already queued, apply them, then
 * close the tick and publish once. read_index advances after
 * publish, and only when that publish stored front_offset, so a
 * waiter observes the new Front.
 */
static int ruleset5_tick(struct proto_control_region *region, uint32_t *cursor)
{
	uint32_t limit[PROTO_CONTROL_REGION_SESSION_CAP];
	uint32_t local[PROTO_CONTROL_REGION_SESSION_CAP];
	uint32_t base_read[PROTO_CONTROL_REGION_SESSION_CAP];
	uint32_t i;
	uint32_t applied_n = 0;
	uint32_t rr;
	uint32_t seen_n = 0;
	static uint64_t seen[PROTO_CONTROL_REGION_SESSION_CAP * PROTO_QUEUE_CAP];
	int any = 0;

	if (pthread_mutex_lock(&region->work_mu) != 0)
		return 0;
	while (region->work_pending == 0) {
		if (pthread_cond_wait(&region->work_cv, &region->work_mu) != 0) {
			pthread_mutex_unlock(&region->work_mu);
			return -1;
		}
	}
	pthread_mutex_unlock(&region->work_mu);

	for (i = 0; i < PROTO_CONTROL_REGION_SESSION_CAP; i++) {
		struct proto_control_session *session = &region->session[i];

		if (pthread_mutex_lock(&session->mu) != 0) {
			base_read[i] = 0;
			local[i] = 0;
			limit[i] = 0;
			continue;
		}
		base_read[i] = session->queue.read_index;
		local[i] = session->queue.read_index;
		limit[i] = session->queue.write_index;
		pthread_mutex_unlock(&session->mu);
	}

	sync_back();
	rr = *cursor;
	for (;;) {
		int found = 0;
		uint32_t n;

		for (n = 0; n < PROTO_CONTROL_REGION_SESSION_CAP; n++) {
			uint32_t s = (rr + n) % PROTO_CONTROL_REGION_SESSION_CAP;
			struct proto_control_session *session;
			struct proto_action slot;
			struct proto_enter entered;
			struct proto_capability cap_annex;
			struct proto_map_chunk *chunk;
			int have_enter = 0;
			int have_cap = 0;

			if (local[s] == limit[s])
				continue;
			session = &region->session[s];
			if (pthread_mutex_lock(&session->mu) != 0)
				continue;
			slot = session->queue.slot[local[s] % PROTO_QUEUE_CAP];
			if (slot.action_id == (uint16_t)PROTO_ACTION_ENTER) {
				entered = session->enter;
				have_enter = 1;
			}
			if (slot.action_id == (uint16_t)PROTO_ACTION_CAPABILITY &&
			    slot.reserved1 < PROTO_ACTOR_CAP) {
				cap_annex = session->capability[slot.reserved1];
				have_cap = 1;
			}
			pthread_mutex_unlock(&session->mu);
			{
				uint32_t k;
				int again = 0;
				int tracked = slot.action_id != (uint16_t)PROTO_ACTION_ENTER &&
					      slot.action_id != (uint16_t)PROTO_ACTION_LEAVE;

				for (k = 0; k < seen_n; k++) {
					if (seen[k] == slot.actor_id) {
						again = 1;
						break;
					}
				}
				/* ENTER and LEAVE are posted by communication.
				 * A leave still runs when this drain already
				 * applied that account's command.
				 */
				if (tracked && again && slot.actor_id != 0) {
					local[s]++;
					chunk = ruleset_state;
					if (chunk != NULL && map_stride > 0) {
						if (using_ruleset6())
							ruleset6_drop_duplicate(chunk, &slot);
						else
							ruleset5_drop_duplicate(chunk, &slot);
					}
					applied_n++;
					any = 1;
					found = 1;
					rr = (s + 1u) % PROTO_CONTROL_REGION_SESSION_CAP;
					break;
				}
				if (tracked && slot.actor_id != 0 &&
				    seen_n < (uint32_t)(sizeof seen / sizeof seen[0]))
					seen[seen_n++] = slot.actor_id;
			}
			if (using_ruleset6()) {
				if (have_enter)
					ruleset6_note_enter(&entered);
				else
					ruleset6_note_enter(NULL);
			} else if (have_enter)
				ruleset5_note_enter(&entered);
			else
				ruleset5_note_enter(NULL);
			local[s]++;
			chunk = ruleset_state;
			if (slot.action_id == (uint16_t)PROTO_ACTION_CAPABILITY && !have_cap) {
				if (chunk != NULL && map_stride > 0) {
					if (using_ruleset6())
						ruleset6_drop_duplicate(chunk, &slot);
					else
						ruleset5_drop_duplicate(chunk, &slot);
				}
			} else if (chunk != NULL && map_stride > 0 && have_cap) {
				if (using_ruleset6())
					ruleset6_apply_capability(chunk, &slot, cap_annex.bytes,
								  cap_annex.nbytes);
				else
					ruleset5_apply_capability(chunk, &slot, cap_annex.bytes,
								  cap_annex.nbytes);
				if (using_ruleset6())
					ruleset6_note_enter(NULL);
				else
					ruleset5_note_enter(NULL);
			} else if (chunk != NULL && map_stride > 0 && active_ruleset != NULL &&
				   active_ruleset->apply != NULL) {
				active_ruleset->apply(chunk, &slot);
				if (using_ruleset6())
					ruleset6_note_enter(NULL);
				else
					ruleset5_note_enter(NULL);
				if (slot.action_id == (uint16_t)PROTO_ACTION_SCAN) {
					struct proto_scan_text scan;

					if (using_ruleset6())
						ruleset6_take_scan(&scan);
					else
						ruleset5_take_scan(&scan);
					if (pthread_mutex_lock(&session->mu) == 0) {
						session->scan = scan;
						pthread_mutex_unlock(&session->mu);
					}
				}
			}
			applied_n++;
			any = 1;
			found = 1;
			rr = (s + 1u) % PROTO_CONTROL_REGION_SESSION_CAP;
			break;
		}
		if (!found)
			break;
	}
	*cursor = rr;
	if (!any) {
		struct timespec pause;

		pause.tv_sec = 0;
		pause.tv_nsec = 1000000L;
		nanosleep(&pause, NULL);
		return 0;
	}
	if (ruleset_state != NULL && active_ruleset != NULL && active_ruleset->apply != NULL) {
		struct proto_action end;

		if (region != NULL &&
		    __atomic_exchange_n(&region->reserved1, 0u, __ATOMIC_ACQ_REL) != 0) {
			if (using_ruleset6())
				ruleset6_request_full();
			else
				ruleset5_request_full();
		}
		memset(&end, 0, sizeof end);
		active_ruleset->apply(ruleset_state, &end);
	}
	if (!publish_front())
		return 0;
	for (i = 0; i < PROTO_CONTROL_REGION_SESSION_CAP; i++) {
		struct proto_control_session *session;

		if (local[i] == base_read[i])
			continue;
		session = &region->session[i];
		while (pthread_mutex_lock(&session->mu) != 0)
			continue;
		session->queue.read_index = local[i];
		pthread_cond_signal(&session->space);
		pthread_mutex_unlock(&session->mu);
	}
	while (pthread_mutex_lock(&region->work_mu) != 0)
		continue;
	if (region->work_pending >= applied_n)
		region->work_pending -= applied_n;
	else
		region->work_pending = 0;
	pthread_mutex_unlock(&region->work_mu);
	return 0;
}

/* One thread owns the map. Session queues stay independent, so
 * players do not share a mutex with each other or with this write.
 */
static void *world_thread(void *arg)
{
	struct proto_control_region *region = arg;
	uint32_t cursor = 0;

	for (;;) {
		if (ruleset5_tick(region, &cursor) != 0)
			break;
	}
	return NULL;
}

static struct proto_control_region *map_region(int fd)
{
	struct stat st;
	void *mem;

	if (fstat(fd, &st) != 0)
		return NULL;
	if (st.st_size < (off_t)sizeof(struct proto_control_region)) {
		errno = EINVAL;
		return NULL;
	}
	mem = mmap(NULL, sizeof(struct proto_control_region),
		   PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
	if (mem == MAP_FAILED)
		return NULL;
	return mem;
}

int main(int argc, char **argv)
{
	sigset_t block;
	pthread_t sig_thr;
	pthread_t log_thr;
	pthread_t world_thr;
	struct proto_control_region *region;
	uint64_t map_bytes = 0;
	int supervisor = -1;
	int control = -1;
	int mapfd = -1;
	const char *database = NULL;
	const char *config = NULL;
	const char *map_path = NULL;
	int i;

	setvbuf(stdout, NULL, _IOLBF, 0);
	setvbuf(stderr, NULL, _IOLBF, 0);
	sigemptyset(&block);
	sigaddset(&block, SIGHUP);
	sigaddset(&block, SIGTERM);
	sigaddset(&block, SIGINT);
	sigaddset(&block, SIGCHLD);
	if (pthread_sigmask(SIG_BLOCK, &block, NULL) != 0) {
		note("cannot block signals\n");
		return 1;
	}
	if (prctl(PR_SET_PDEATHSIG, SIGTERM) != 0) {
		note("PDEATHSIG: %s\n", strerror(errno));
		return 1;
	}
	if (getppid() == 1) {
		note("parent is gone\n");
		return 1;
	}
	signal(SIGPIPE, SIG_IGN);

	for (i = 1; i < argc; i++) {
		if (strcmp(argv[i], "--supervisor-fd") == 0 && i + 1 < argc) {
			supervisor = need_fd(argv[++i]);
		} else if (strcmp(argv[i], "--control-fd") == 0 && i + 1 < argc) {
			control = need_fd(argv[++i]);
		} else if (strcmp(argv[i], "--map-fd") == 0 && i + 1 < argc) {
			mapfd = need_fd(argv[++i]);
		} else if (strcmp(argv[i], "--map") == 0 && i + 1 < argc) {
			map_path = argv[++i];
		} else if (strcmp(argv[i], "--database") == 0 && i + 1 < argc) {
			database = argv[++i];
		} else if (strcmp(argv[i], "--config") == 0 && i + 1 < argc) {
			config = argv[++i];
		} else {
			usage();
			return 2;
		}
	}
	if (supervisor < 0 || control < 0 || database == NULL || !ident_ok(database) ||
	    config == NULL || config[0] == '\0' ||
	    (mapfd >= 0) != (map_path != NULL && map_path[0] != '\0')) {
		usage();
		return 2;
	}
	set_log_game(config);
	note_build();
	game_database = database;
	if (read_game_config(config) != 0)
		return 1;
	if (trace_config)
		filter_mode = SIM_TRACE_ALL;
	ruleset5_set_log(enqueue_event);
	ruleset6_set_log(enqueue_event);
	ruleset5_set_trace(trace_config);
	ruleset6_set_trace(trace_config);
	if (mysql_library_init(0, NULL, NULL) != 0) {
		note("mysql init failed\n");
		return 1;
	}

	if (pthread_create(&sig_thr, NULL, signal_thread, NULL) != 0) {
		note("signal thread failed\n");
		return 1;
	}
	if (flush_mode != FLUSH_OFF &&
	    (active_ruleset->save == NULL || active_ruleset->save_result == NULL)) {
		note("flush is set and this ruleset does not save\n");
		return 1;
	}
	if (active_ruleset->set_persist != NULL)
		active_ruleset->set_persist(flush_mode | (pause_mode << 1));
	if (mapfd >= 0) {
		void *image = NULL;
		pthread_t flush_thr;

		if (active_ruleset->load(map_path, &image, &map_bytes) != 0)
			return 1;
		if (publish_map_triple(mapfd, image, map_bytes) != 0)
			return 1;
		if (flush_mode) {
			if (strlen(map_path) >= sizeof map_file) {
				note("map memfd: invalid image\n");
				return 1;
			}
			memcpy(map_file, map_path, strlen(map_path) + 1);
			if (pthread_create(&flush_thr, NULL, flush_thread, NULL) != 0) {
				note("flush thread failed\n");
				return 1;
			}
			__atomic_store_n(&flush_started, 1, __ATOMIC_RELEASE);
		}
	}
	region = map_region(control);
	if (region == NULL) {
		note("control region: %s\n", strerror(errno));
		return 1;
	}
	control_region = region;
	if (proto_control_region_init(region, mapfd >= 0 ? 1u : 0u) != 0) {
		note("control region init failed\n");
		return 1;
	}
	if (mapfd >= 0)
		region->map[0].nbytes = map_bytes;
	proto_control_region_publish(region);
	if (pthread_create(&log_thr, NULL, logging_thread, NULL) != 0) {
		note("logging thread failed\n");
		return 1;
	}
	if (mapfd >= 0)
		enqueue_world_start();
	if (pthread_create(&world_thr, NULL, world_thread, region) != 0) {
		note("world thread failed\n");
		return 1;
	}
	for (;;)
		pause();
	return 0;
}

/* on enables the debug trace. off and a missing key leave it
 * clear. Any other value is refused.
 */
static int apply_simulation_trace(const char *value)
{
	if (strcmp(value, "off") == 0) {
		trace_config = 0;
		return 0;
	}
	if (strcmp(value, "on") == 0) {
		trace_config = 1;
		return 0;
	}
	return -1;
}

/* 0 when the file is configured. -1 when it cannot be read, when
 * simulation_trace is not on or off, when flush is not on or off,
 * when pause is not off, on, or gm, or when ruleset_name is missing
 * or not a known ruleset. A missing simulation_trace key is off.
 * A missing flush key is off. A missing pause key is off.
 * root_store_location is left for the master. The master refuses a
 * config that omits it. The parent sets this process's working
 * directory to the game sim directory.
 */
static int read_game_config(const char *path)
{
	FILE *fp;
	char line[1024];
	char chosen[64];
	int trace_found = 0;
	int name_found = 0;
	int flush_found = 0;
	int pause_found = 0;

	chosen[0] = '\0';
	fp = fopen(path, "r");
	if (fp == NULL) {
		if (errno == ENOENT)
			note("bad ruleset_name in %s\n", path);
		else
			note("cannot read %s: %s\n", path, strerror(errno));
		return -1;
	}
	{
		while (fgets(line, sizeof line, fp) != NULL) {
			char *p = line;
			char *eq;
			char *value;

			while (*p == ' ' || *p == '\t')
				p++;
			if (*p == '\0' || *p == '#' || *p == '\n')
				continue;
			eq = strchr(p, '=');
			if (eq == NULL)
				continue;
			*eq = '\0';
			if (strcmp(p, "ruleset_name") == 0) {
				size_t n;

				if (name_found) {
					note("bad ruleset_name in %s\n", path);
					fclose(fp);
					return -1;
				}
				value = eq + 1;
				value[strcspn(value, "\r\n")] = '\0';
				n = strlen(value);
				if (n == 0 || n >= sizeof chosen) {
					note("bad ruleset_name in %s\n", path);
					fclose(fp);
					return -1;
				}
				memcpy(chosen, value, n + 1);
				name_found = 1;
				continue;
			}
			if (strcmp(p, "flush") == 0) {
				if (flush_found) {
					note("bad flush in %s\n", path);
					fclose(fp);
					return -1;
				}
				value = eq + 1;
				value[strcspn(value, "\r\n")] = '\0';
				if (strcmp(value, "off") == 0)
					flush_mode = FLUSH_OFF;
				else if (strcmp(value, "on") == 0)
					flush_mode = FLUSH_ON;
				else {
					note("bad flush in %s\n", path);
					fclose(fp);
					return -1;
				}
				flush_found = 1;
				continue;
			}
			if (strcmp(p, "pause") == 0) {
				if (pause_found) {
					note("bad pause in %s\n", path);
					fclose(fp);
					return -1;
				}
				value = eq + 1;
				value[strcspn(value, "\r\n")] = '\0';
				if (strcmp(value, "off") == 0)
					pause_mode = PAUSE_OFF;
				else if (strcmp(value, "on") == 0)
					pause_mode = PAUSE_ON;
				else if (strcmp(value, "gm") == 0)
					pause_mode = PAUSE_GM;
				else {
					note("bad pause in %s\n", path);
					fclose(fp);
					return -1;
				}
				pause_found = 1;
				continue;
			}
			if (strcmp(p, "simulation_trace") != 0)
				continue;
			if (trace_found) {
				note("bad simulation_trace in %s\n", path);
				fclose(fp);
				return -1;
			}
			value = eq + 1;
			value[strcspn(value, "\r\n")] = '\0';
			if (apply_simulation_trace(value) != 0) {
				note("bad simulation_trace in %s\n", path);
				fclose(fp);
				return -1;
			}
			trace_found = 1;
		}
		if (ferror(fp)) {
			note("cannot read %s: %s\n", path, strerror(errno));
			fclose(fp);
			return -1;
		}
		fclose(fp);
	}
	if (!name_found) {
		note("bad ruleset_name in %s\n", path);
		return -1;
	}
	active_ruleset = match_ruleset(chosen);
	if (active_ruleset == NULL) {
		note("bad ruleset_name in %s\n", path);
		return -1;
	}
	return 0;
}
