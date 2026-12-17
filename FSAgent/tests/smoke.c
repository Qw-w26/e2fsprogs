#include "config.h"

#include "../agent/agent_cache_manager.h"

#define SMOKE_GOAL 42

static errcode_t allocate(ext2_filsys fs, blk64_t goal, blk64_t *block,
			  struct blk_alloc_ctx *ctx)
{
	return e2fs_agent_allocate(fs, goal, block, ctx, fs->priv_data);
}

int e2fs_agent_smoke(struct e2fs_agent_policy *policy, int expect_fallback)
{
	struct ext2_super_block super = { 0 };
	struct ext2_inode inode = {
		.i_mode = LINUX_S_IFREG,
		.i_flags = EXT4_EXTENTS_FL,
	};
	struct blk_alloc_ctx ctx = {
		.inode = &inode,
		.flags = BLOCK_ALLOC_DATA,
	};
	unsigned char buffer[1024];
	ext2_filsys fs;
	blk64_t block, free_blocks;
	int result = -1;
	struct e2fs_agent_policy trial = *policy;

	super.s_blocks_count = 256;
	super.s_first_data_block = 1;
	if (ext2fs_initialize("agent smoke", EXT2_FLAG_64BITS, &super,
			      test_io_manager, &fs))
		return -1;

	fs->priv_data = &trial;
	fs->get_alloc_block2 = allocate;
	/* Exercise the bitmap with an occupied goal and fragmented free space. */
	ext2fs_block_alloc_stats2(fs, SMOKE_GOAL, 1);
	ext2fs_block_alloc_stats2(fs, SMOKE_GOAL + 1, 1);
	ext2fs_block_alloc_stats2(fs, SMOKE_GOAL + 3, 1);
	free_blocks = ext2fs_free_blocks_count(fs->super);
	if (ext2fs_alloc_block3(fs, SMOKE_GOAL, (char *)buffer, &block, &ctx))
		goto out;
	if (trial.fallbacks != policy->fallbacks + expect_fallback ||
	    ((!trial.runtime || !e2fs_agent_plans(trial.runtime)) &&
	     (block < SMOKE_GOAL || block >= SMOKE_GOAL + E2FS_AGENT_WINDOW)) ||
	    block == SMOKE_GOAL || block == SMOKE_GOAL + 1 ||
	    block == SMOKE_GOAL + 3 ||
	    !ext2fs_test_block_bitmap2(fs->block_map, block) ||
	    ext2fs_free_blocks_count(fs->super) != free_blocks - 1)
		goto out;
	if (expect_fallback && block != SMOKE_GOAL + 2)
		goto out;
	ext2fs_block_alloc_stats2(fs, block, -1);
	if (ext2fs_test_block_bitmap2(fs->block_map, block) ||
	    !ext2fs_test_block_bitmap2(fs->block_map, SMOKE_GOAL) ||
	    !ext2fs_test_block_bitmap2(fs->block_map, SMOKE_GOAL + 1) ||
	    !ext2fs_test_block_bitmap2(fs->block_map, SMOKE_GOAL + 3) ||
	    ext2fs_free_blocks_count(fs->super) != free_blocks)
		goto out;
	result = 0;
out:
	ext2fs_free(fs);
	return result;
}
