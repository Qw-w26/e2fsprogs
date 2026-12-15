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

struct e2fs_agent_policy {
	struct e2fs_agent_runtime *runtime;
	uint64_t fallbacks;
	bool enabled;
	bool active;
};

int e2fs_agent_load(ext2_filsys fs, const char *config_path,
		    const char *prompt_path, const char *workspace,
		    struct e2fs_agent_policy *policy);
int e2fs_agent_compile(const char *workspace, const char *source, size_t length,
		       struct e2fs_agent_policy *policy);
int e2fs_agent_smoke(struct e2fs_agent_policy *policy, int expect_fallback);
int e2fs_agent_choose(struct e2fs_agent_runtime *runtime, blk64_t start,
		      blk64_t goal, uint64_t free_mask);
void e2fs_agent_close(struct e2fs_agent_policy *policy);
errcode_t e2fs_agent_allocate(ext2_filsys fs, blk64_t goal, blk64_t *block,
			      struct blk_alloc_ctx *ctx,
			      struct e2fs_agent_policy *policy);

#endif
