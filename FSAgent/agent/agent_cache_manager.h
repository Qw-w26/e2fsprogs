#ifndef E2_AGENT_CACHE_MANAGER_H
#define E2_AGENT_CACHE_MANAGER_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "ext2fs/ext2fs.h"

#define E2FS_AGENT_WINDOW 64
#define E2FS_AGENT_SOURCE_LIMIT (64 * 1024)
#define E2FS_AGENT_FALLBACK_XATTR "user.e2fs_agent.fallbacks"

struct e2fs_agent_runtime;
struct e2fs_agent_monitor;
struct json_object;

struct e2fs_agent_observation {
	blk64_t start;
	blk64_t goal;
	uint64_t free_mask;
	uint64_t adjacent;
	unsigned int remaining;
	unsigned int recent;
	uint64_t file_blocks;
	unsigned int file_sequential, file_average;
	unsigned int small, large, sequential, interleaved, change;
};

struct e2fs_agent_policy {
	struct e2fs_agent_runtime *runtime;
	struct e2fs_agent_monitor *monitor;
	char *source;
	uint64_t invocations, detections, switches;
	uint64_t fallbacks;
	uint64_t decisions;
	uint64_t changed;
	uint64_t elapsed_ns;
	blk64_t write_end;
	ext2_ino_t write_ino;
	unsigned int write_allocations;
	unsigned int recent_alloc_avg_x8;
	bool debug;
	bool enabled;
	bool active;
};

int e2fs_agent_load(ext2_filsys fs, const char *config_path,
		    const char *prompt_path, const char *workspace,
		    struct e2fs_agent_policy *policy);
struct json_object *e2fs_agent_input(ext2_filsys fs);
const char *e2fs_agent_policy_source(struct json_object *answer);
int e2fs_agent_generate(struct json_object *input, const char *config_path,
			const char *prompt_path, const char *workspace,
			struct e2fs_agent_policy *policy);
int e2fs_agent_publish(const char *workspace, const char *source);
int e2fs_agent_validate(const char *workspace, const char *source, size_t length,
			struct e2fs_agent_policy *policy);
int e2fs_agent_smoke(struct e2fs_agent_policy *policy, int expect_fallback);
bool e2fs_agent_plans(struct e2fs_agent_runtime *runtime);
int e2fs_agent_choose(struct e2fs_agent_runtime *runtime,
		      const struct e2fs_agent_observation *observation,
		      unsigned int *prediction);
void e2fs_agent_finish_write(struct e2fs_agent_policy *policy);
void e2fs_agent_close(struct e2fs_agent_policy *policy);
errcode_t e2fs_agent_allocate(ext2_filsys fs, blk64_t goal, blk64_t *block,
			      struct blk_alloc_ctx *ctx,
			      struct e2fs_agent_policy *policy);

#endif
