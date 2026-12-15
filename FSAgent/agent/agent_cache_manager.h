#ifndef E2_AGENT_CACHE_MANAGER_H
#define E2_AGENT_CACHE_MANAGER_H

#include <stdbool.h>
#include "ext2fs/ext2fs.h"

struct e2fs_agent_policy {
	unsigned int reuse_window;
	bool prefer_sequential;
};

int e2fs_agent_load(ext2_filsys fs, const char *config_path,
		    const char *prompt_path, struct e2fs_agent_policy *policy);
errcode_t e2fs_agent_allocate(ext2_filsys fs, blk64_t goal, blk64_t *block,
			      struct blk_alloc_ctx *ctx,
			      const struct e2fs_agent_policy *policy);

#endif
