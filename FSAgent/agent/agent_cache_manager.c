#include "config.h"

#include "agent_cache_manager.h"
#include "openai_agent.h"

int e2fs_agent_load(ext2_filsys fs, const char *config_path,
		    const char *prompt_path, struct e2fs_agent_policy *policy)
{
	struct agent_config config;
	struct json_object *input, *answer, *window, *sequential;
	int64_t value;
	int status = -1;

	if (agent_config_read(config_path, &config))
		return -1;
	if (!config.enabled) {
		agent_config_free(&config);
		return 0;
	}
	input = json_object_new_object();
	if (!input) {
		agent_config_free(&config);
		return -1;
	}
	json_object_object_add(input, "block_size",
			       json_object_new_int(fs->blocksize));
	json_object_object_add(input, "total_blocks",
			       json_object_new_uint64(ext2fs_blocks_count(fs->super)));
	json_object_object_add(input, "free_blocks",
			       json_object_new_uint64(ext2fs_free_blocks_count(fs->super)));
	answer = agent_request(&config, prompt_path, input);
	if (json_object_is_type(answer, json_type_object) &&
	    json_object_object_length(answer) == 2 &&
	    json_object_object_get_ex(answer, "reuse_window", &window) &&
	    json_object_is_type(window, json_type_int) &&
	    json_object_object_get_ex(answer, "prefer_sequential", &sequential) &&
	    json_object_is_type(sequential, json_type_boolean)) {
		value = json_object_get_int64(window);
		if (value >= 1 && value <= 4096) {
			policy->reuse_window = value;
			policy->prefer_sequential = json_object_get_boolean(sequential);
			status = 1;
		}
	}
	json_object_put(answer);
	json_object_put(input);
	agent_config_free(&config);
	return status;
}

errcode_t e2fs_agent_allocate(ext2_filsys fs, blk64_t goal, blk64_t *block,
			      struct blk_alloc_ctx *ctx,
			      const struct e2fs_agent_policy *policy)
{
	blk64_t start, end, free_block;
	blk64_t total = ext2fs_blocks_count(fs->super);
	errcode_t err;

	if (!fs->block_map) {
		err = ext2fs_read_block_bitmap(fs);
		if (err)
			return err;
	}
	if (!policy->prefer_sequential || !ctx ||
	    ctx->flags != BLOCK_ALLOC_DATA || !ctx->inode ||
	    !LINUX_S_ISREG(ctx->inode->i_mode) ||
	    !(ctx->inode->i_flags & EXT4_EXTENTS_FL) ||
	    EXT2FS_CLUSTER_RATIO(fs) != 1 ||
	    goal < fs->super->s_first_data_block || goal >= total - 1)
		goto allocate;

	/* Keep the next allocation close when it can extend a physical run. */
	start = goal + 1;
	end = start + policy->reuse_window - 1;
	if (end >= total)
		end = total - 1;
	if (!ext2fs_test_block_bitmap2(fs->block_map, start)) {
		if (ext2fs_test_block_bitmap2(fs->block_map, goal))
			goal = start;
		goto allocate;
	}

	/* Search locally for space for this block and at least one more. */
	while (start < end &&
	       !ext2fs_find_first_zero_block_bitmap2(fs->block_map, start, end,
						    &free_block) &&
	       free_block < end) {
		if (!ext2fs_test_block_bitmap2(fs->block_map, free_block + 1)) {
			goal = free_block;
			break;
		}
		start = free_block + 2;
	}

allocate:
	return ext2fs_new_block2(fs, goal, fs->block_map, block);
}
