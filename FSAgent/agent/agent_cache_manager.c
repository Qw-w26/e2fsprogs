#include "config.h"

#include <errno.h>
#include <fcntl.h>
#ifdef HAVE_INTTYPES_H
#include <inttypes.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#ifdef HAVE_TIME_H
#include <time.h>
#endif
#include <unistd.h>

#include "agent_cache_manager.h"
#include "cache_manager_monitor.h"
#include "openai_agent.h"

#define POLICY_FILE "policy.c"
#define MAX_WORKSPACE_EDITS 32

/* Bootstrap with a bounded best-fit planner before any workload is observed. */
static const char initial_policy[] =
	"int plan_block(unsigned long long start, unsigned long long goal, "
	"unsigned long long mask, unsigned long long adjacent, "
	"unsigned long long remaining, unsigned long long recent) {\n"
	"    unsigned int best = 0, i;\n"
	"    int best_score = -1;\n"
	"    for (i = 0; i < 64; i++) {\n"
	"        unsigned long long bits = mask >> i;\n"
	"        unsigned int run = 0, dist;\n"
	"        int score;\n"
	"        if (!(bits & 1)) continue;\n"
	"        if (i && ((mask >> (i - 1)) & 1) &&\n"
	"            !((adjacent >> i) & 1)) continue;\n"
	"        while (bits & 1) { run++; bits >>= 1; }\n"
	"        dist = start + i > goal ? start + i - goal : goal - start - i;\n"
	"        score = run >= remaining ? 10000 - 100 * run : 100 * run;\n"
	"        if (run >= remaining && ((adjacent >> i) & 1)) score += 10000;\n"
	"        score -= dist;\n"
	"        if (score > best_score) { best = i; best_score = score; }\n"
	"    }\n"
	"    return 64 * remaining + best;\n"
	"}\n";

/* Walk relative directory components without following workspace symlinks. */
static int open_parent(int workspace, char *path, char **name)
{
	char *segment = path, *slash;
	int parent = dup(workspace), child;

	if (parent < 0)
		return -1;
	while ((slash = strchr(segment, '/'))) {
		*slash = '\0';
		child = openat(parent, segment, O_RDONLY | O_DIRECTORY |
			       O_NOFOLLOW | O_CLOEXEC);
		close(parent);
		if (child < 0)
			return -1;
		parent = child;
		segment = slash + 1;
	}
	*name = segment;
	return parent;
}

static bool valid_path(const char *path)
{
	const char *end;
	size_t length;

	if (strlen(path) > 1024)
		return false;
	for (;;) {
		end = strchr(path, '/');
		length = end ? (size_t)(end - path) : strlen(path);
		if (!length || length > 255 ||
		    (length == 1 && path[0] == '.') ||
		    (length == 2 && !strncmp(path, "..", 2)) ||
		    !strncmp(path, ".agent-", 7))
			return false;
		if (!end)
			return true;
		path = end + 1;
	}
}

static int write_source(int parent, const char *name, const char *data,
			size_t length)
{
	char path[80];
	const char *temp;
	ssize_t count;
	int fd, status = -1;

	snprintf(path, sizeof(path), "/proc/self/fd/%d/.agent-edit.XXXXXX",
		 parent);
	fd = mkstemp(path);
	if (fd < 0)
		return -1;
	temp = strrchr(path, '/') + 1;
	do {
		count = write(fd, data, length);
	} while (count < 0 && errno == EINTR);
	if (!close(fd) && count == (ssize_t)length)
		status = renameat(parent, temp, parent, name);
	if (status)
		unlinkat(parent, temp, 0);
	return status;
}

static int edit_file(int workspace, const char *path, struct json_object *file)
{
	char *copy = strdup(path), *name;
	int parent, status;

	if (!copy)
		return -1;
	parent = open_parent(workspace, copy, &name);
	if (parent < 0) {
		free(copy);
		return -1;
	}
	if (file)
		status = write_source(parent, name, json_object_get_string(file),
				      json_object_get_string_len(file));
	else
		status = unlinkat(parent, name, 0) && errno != ENOENT;
	close(parent);
	free(copy);
	return status;
}

static int apply_edits(int workspace, struct json_object *files)
{
	json_object_object_foreach(files, path, file) {
		if (!valid_path(path) ||
		    (file && (!json_object_is_type(file, json_type_string) ||
		     json_object_get_string_len(file) > E2FS_AGENT_SOURCE_LIMIT ||
		     memchr(json_object_get_string(file), '\0',
			    json_object_get_string_len(file)))))
			return -1;
	}
	json_object_object_foreach(files, name, value) {
		if (strcmp(name, POLICY_FILE) && edit_file(workspace, name, value))
			return -1;
	}
	return 0;
}

struct json_object *e2fs_agent_input(ext2_filsys fs)
{
	struct json_object *input = json_object_new_object();

	if (!input)
		return NULL;
	json_object_object_add(input, "block_size", json_object_new_int(fs->blocksize));
	json_object_object_add(input, "total_blocks",
			       json_object_new_uint64(ext2fs_blocks_count(fs->super)));
	json_object_object_add(input, "free_blocks",
			       json_object_new_uint64(ext2fs_free_blocks_count(fs->super)));
	return input;
}

int e2fs_agent_publish(const char *workspace, const char *source)
{
	int dir = open(workspace, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	int status;

	if (dir < 0)
		return -1;
	status = write_source(dir, POLICY_FILE, source, strlen(source));
	close(dir);
	return status;
}

int e2fs_agent_load(ext2_filsys fs EXT2FS_ATTR((unused)), const char *config_path,
		    const char *prompt_path, const char *workspace,
		    struct e2fs_agent_policy *policy)
{
	struct agent_config config;
	int dir, status = -1;

	if (!config_path) {
		policy->enabled = false;
		return 0;
	}
	if (agent_config_read(config_path, &config))
		return -1;
	policy->enabled = config.enabled;
	agent_config_free(&config);
	if (!policy->enabled)
		return 0;
	if (mkdir(workspace, 0700) && errno != EEXIST)
		return -1;
	dir = open(workspace, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dir < 0)
		return -1;
	if (!e2fs_agent_validate(workspace, initial_policy,
				 sizeof(initial_policy) - 1, policy) &&
	    !write_source(dir, POLICY_FILE, initial_policy,
			  sizeof(initial_policy) - 1))
		status = 1;
	close(dir);
	if (e2fs_monitor_init(policy, config_path, prompt_path, workspace))
		status = -1;
	return status;
}

int e2fs_agent_generate(struct json_object *input, const char *config_path,
			const char *prompt_path, const char *workspace,
			struct e2fs_agent_policy *policy)
{
	struct agent_config config;
	struct json_object *answer = NULL, *files, *source;
	int dir = -1, status = -1;

	policy->enabled = true;
	if (agent_config_read(config_path, &config))
		return -1;
	policy->enabled = config.enabled;
	if (!config.enabled) {
		status = 0;
		goto out;
	}
	if (mkdir(workspace, 0700) && errno != EEXIST)
		goto out;
	dir = open(workspace, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
	if (dir < 0)
		goto out;

	if (policy->debug)
		fprintf(stderr, "allocation_agent_start input=%s\n",
			json_object_to_json_string_ext(input, JSON_C_TO_STRING_PLAIN));
	answer = agent_request(&config, prompt_path, input);
	if (!json_object_is_type(answer, json_type_object) ||
	    json_object_object_length(answer) != 1 ||
	    !json_object_object_get_ex(answer, "files", &files) ||
	    !json_object_is_type(files, json_type_object) ||
	    json_object_object_length(files) > MAX_WORKSPACE_EDITS ||
	    apply_edits(dir, files) ||
	    !json_object_object_get_ex(files, POLICY_FILE, &source) ||
	    !source)
		goto out;

	if (e2fs_agent_validate(workspace, json_object_get_string(source),
				json_object_get_string_len(source), policy))
		goto out;
	policy->source = strdup(json_object_get_string(source));
	if (!policy->source)
		goto out;
	if (policy->debug)
		fprintf(stderr, "allocation_agent_policy output=%s\n",
			json_object_to_json_string_ext(source, JSON_C_TO_STRING_PLAIN));
	status = 1;

out:
	if (dir >= 0)
		close(dir);
	json_object_put(answer);
	agent_config_free(&config);
	return status;
}

static errcode_t read_free_mask(ext2fs_block_bitmap map, blk64_t start,
				blk64_t end, uint64_t *free_mask)
{
	uint64_t occupied[2] = { 0 };
	unsigned int shift = (start - ext2fs_get_block_bitmap_start2(map)) & 7;
	unsigned int count = end - start < E2FS_AGENT_WINDOW ?
			     end - start : E2FS_AGENT_WINDOW;
	uint64_t bits;
	errcode_t err;

	/* The bitarray backend copies from the containing byte. */
	err = ext2fs_get_block_bitmap_range2(map, start - shift, count + shift,
					    occupied);
	if (err)
		return err;
	bits = ext2fs_le64_to_cpu(occupied[0]) >> shift;
	if (shift)
		bits |= ext2fs_le64_to_cpu(occupied[1]) << (64 - shift);
	*free_mask = ~bits & (UINT64_MAX >> (E2FS_AGENT_WINDOW - count));
	return 0;
}

static uint64_t monotonic_ns(void)
{
	struct timespec ts;

	if (clock_gettime(CLOCK_MONOTONIC, &ts))
		return 0;
	return (uint64_t)ts.tv_sec * 1000000000 + ts.tv_nsec;
}

void e2fs_agent_finish_write(struct e2fs_agent_policy *policy)
{
	unsigned int sample = policy->write_allocations;

	policy->write_ino = 0;
	policy->write_allocations = 0;
	if (!sample)
		return;
	if (sample > E2FS_AGENT_WINDOW)
		sample = E2FS_AGENT_WINDOW;
	policy->recent_alloc_avg_x8 = policy->recent_alloc_avg_x8 ?
		(3 * policy->recent_alloc_avg_x8 + 8 * sample + 2) / 4 :
		8 * sample;
}

static errcode_t observe(ext2_filsys fs, blk64_t goal, blk64_t baseline,
			 struct blk_alloc_ctx *ctx,
			 struct e2fs_agent_policy *policy,
			 struct e2fs_agent_observation *obs)
{
	blk64_t first = fs->super->s_first_data_block;
	blk64_t total = ext2fs_blocks_count(fs->super), right = 0, left = 0;
	blk64_t nblocks = ext2fs_div64_ceil(EXT2_I_SIZE(ctx->inode),
					   fs->blocksize);
	blk64_t remaining = 1;

	obs->start = baseline;
	obs->goal = goal;
	obs->remaining = 1;
	if (policy->active && !e2fs_agent_plans(policy->runtime)) {
		obs->start = goal >= first && goal < total ? goal : first;
		if (baseline < obs->start ||
		    baseline - obs->start >= E2FS_AGENT_WINDOW)
			obs->start = baseline;
		goto read_mask;
	}

	obs->goal = baseline;
	if (ctx->lblk && goal && goal < total - 1)
		left = goal + 1;
	if (ctx->lblk + 1 < nblocks &&
	    (!left || ext2fs_test_block_bitmap2(fs->block_map, left)) &&
	    !ext2fs_bmap2(fs, ctx->ino, ctx->inode, NULL, 0, ctx->lblk + 1,
			  NULL, &right) && right > first)
		right--;
	else
		right = 0;

	/* Search backwards too, while keeping the default inside the window. */
	if (right && right < baseline && baseline - right < E2FS_AGENT_WINDOW)
		obs->start = right;
	else if (baseline - first > 8)
		obs->start = baseline - 8;
	else
		obs->start = first;
	if (left && left >= obs->start && left - obs->start < E2FS_AGENT_WINDOW)
		obs->adjacent |= UINT64_C(1) << (left - obs->start);
	if (right && right >= obs->start && right - obs->start < E2FS_AGENT_WINDOW)
		obs->adjacent |= UINT64_C(1) << (right - obs->start);

	if (policy->write_ino == ctx->ino && policy->write_end > ctx->lblk)
		remaining = policy->write_end - ctx->lblk;
	obs->remaining = remaining > E2FS_AGENT_WINDOW ?
			 E2FS_AGENT_WINDOW : remaining;
	obs->recent = (policy->recent_alloc_avg_x8 + 4) / 8;
	obs->file_blocks = ext2fs_get_stat_i_blocks(fs, ctx->inode) /
			   (fs->blocksize / 512);
	e2fs_monitor_observe(policy, obs, ctx->ino);
read_mask:
	return read_free_mask(fs->block_map, obs->start, total, &obs->free_mask);
}

errcode_t e2fs_agent_allocate(ext2_filsys fs, blk64_t goal, blk64_t *block,
			      struct blk_alloc_ctx *ctx,
			      struct e2fs_agent_policy *policy)
{
	struct e2fs_agent_observation obs = { 0 };
	blk64_t baseline;
	unsigned int prediction = 0;
	uint64_t started;
	int offset = -1;
	errcode_t err;

	if (!fs->block_map) {
		err = ext2fs_read_block_bitmap(fs);
		if (err)
			return err;
	}
	if (!policy->enabled || !ctx || ctx->flags != BLOCK_ALLOC_DATA ||
	    !ctx->inode || !LINUX_S_ISREG(ctx->inode->i_mode) ||
	    !(ctx->inode->i_flags & EXT4_EXTENTS_FL) ||
	    EXT2FS_CLUSTER_RATIO(fs) != 1)
		return ext2fs_new_block2(fs, goal, fs->block_map, block);

	err = ext2fs_new_block2(fs, goal, fs->block_map, &baseline);
	if (err)
		return err;
	*block = baseline;
	if (policy->write_ino && policy->write_ino == ctx->ino)
		policy->write_allocations++;
	policy->decisions++;
	started = monotonic_ns();
	if ((policy->active || policy->monitor) &&
	    !observe(fs, goal, baseline, ctx, policy, &obs) && obs.free_mask) {
		if (!policy->active)
			goto fallback;
		offset = e2fs_agent_choose(policy->runtime, &obs, &prediction);
		if (offset >= 0 && offset < E2FS_AGENT_WINDOW &&
		    (obs.free_mask & (UINT64_C(1) << offset))) {
			if (obs.start + offset != baseline) {
				err = ext2fs_new_block2(fs, obs.start + offset,
							 fs->block_map, block);
				if (err)
					goto done;
			}
			e2fs_monitor_shadow(policy, &obs, offset);
			policy->changed += *block != baseline;
			goto done;
		}
		/* Stop invoking a policy that has trapped or misallocated. */
		policy->active = false;
	}
fallback:
	if (obs.free_mask)
		e2fs_monitor_shadow(policy, &obs, baseline - obs.start);
	policy->fallbacks++;
done:
	if (started)
		policy->elapsed_ns += monotonic_ns() - started;
	if (policy->debug)
		fprintf(stderr, "allocation_agent_decision ino=%u logical=%" PRIu64
			" start=%" PRIu64 " goal=%" PRIu64 " mask=%016" PRIx64
			" adjacent=%016" PRIx64 " remaining=%u recent=%u"
			" prediction=%u default=%" PRIu64 " selected=%" PRIu64
			" offset=%d error=%ld\n", ctx->ino, (uint64_t)ctx->lblk,
			(uint64_t)obs.start, (uint64_t)goal, obs.free_mask,
			obs.adjacent, obs.remaining, obs.recent, prediction,
			(uint64_t)baseline, (uint64_t)*block, offset, (long)err);
	return err;
}
