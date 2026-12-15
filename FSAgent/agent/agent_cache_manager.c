#include "config.h"

#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "agent_cache_manager.h"
#include "openai_agent.h"

#define POLICY_FILE "policy.c"
#define MAX_WORKSPACE_EDITS 32
#define DEFAULT_REUSE_WINDOW 256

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

static struct json_object *list_files(int workspace)
{
	struct json_object *files = json_object_new_array();
	struct dirent *entry;
	int fd = dup(workspace);
	DIR *dir;

	if (fd < 0)
		return files;
	dir = fdopendir(fd);
	if (!dir) {
		close(fd);
		return files;
	}
	while (files && json_object_array_length(files) < MAX_WORKSPACE_EDITS &&
	       (entry = readdir(dir))) {
		if (valid_path(entry->d_name))
			json_object_array_add(files,
					      json_object_new_string(entry->d_name));
	}
	closedir(dir);
	return files;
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

int e2fs_agent_load(ext2_filsys fs, const char *config_path,
		    const char *prompt_path, const char *workspace,
		    struct e2fs_agent_policy *policy)
{
	struct agent_config config;
	struct json_object *input = NULL, *answer = NULL, *files, *source;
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

	input = json_object_new_object();
	if (!input)
		goto out;
	json_object_object_add(input, "block_size",
			       json_object_new_int(fs->blocksize));
	json_object_object_add(input, "total_blocks",
			       json_object_new_uint64(ext2fs_blocks_count(fs->super)));
	json_object_object_add(input, "free_blocks",
			       json_object_new_uint64(ext2fs_free_blocks_count(fs->super)));
	json_object_object_add(input, "workspace_entries", list_files(dir));
	answer = agent_request(&config, prompt_path, input);
	if (!json_object_is_type(answer, json_type_object) ||
	    json_object_object_length(answer) != 1 ||
	    !json_object_object_get_ex(answer, "files", &files) ||
	    !json_object_is_type(files, json_type_object) ||
	    json_object_object_length(files) > MAX_WORKSPACE_EDITS ||
	    apply_edits(dir, files) ||
	    !json_object_object_get_ex(files, POLICY_FILE, &source) ||
	    edit_file(dir, POLICY_FILE, source) || !source)
		goto out;

	if (e2fs_agent_compile(workspace, json_object_get_string(source),
			       json_object_get_string_len(source), policy) ||
	    e2fs_agent_smoke(policy, 0)) {
		policy->active = false;
		goto out;
	}
	status = 1;

out:
	if (dir >= 0)
		close(dir);
	json_object_put(answer);
	json_object_put(input);
	agent_config_free(&config);
	return status;
}

static errcode_t default_allocate(ext2_filsys fs, blk64_t goal, blk64_t *block)
{
	blk64_t start, end, free_block;
	blk64_t total = ext2fs_blocks_count(fs->super);

	if (goal < fs->super->s_first_data_block || goal >= total - 1)
		goto allocate;

	/* Keep the next allocation close when it can extend a physical run. */
	start = goal + 1;
	end = start + DEFAULT_REUSE_WINDOW - 1;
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

errcode_t e2fs_agent_allocate(ext2_filsys fs, blk64_t goal, blk64_t *block,
			      struct blk_alloc_ctx *ctx,
			      struct e2fs_agent_policy *policy)
{
	blk64_t start, first_free, first = fs->super->s_first_data_block;
	blk64_t total = ext2fs_blocks_count(fs->super);
	uint64_t free_mask = 0;
	unsigned int i, count;
	int offset;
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

	if (policy->active) {
		start = goal >= first && goal < total ? goal : first;
		err = ext2fs_find_first_zero_block_bitmap2(fs->block_map, start,
							 total - 1, &first_free);
		if (err == ENOENT && start > first)
			err = ext2fs_find_first_zero_block_bitmap2(fs->block_map,
							 first, start - 1,
							 &first_free);
		if (err)
			goto fallback;
		if (first_free < start || first_free - start >= E2FS_AGENT_WINDOW)
			start = first_free;
		count = total - start < E2FS_AGENT_WINDOW ?
			total - start : E2FS_AGENT_WINDOW;
		for (i = first_free - start; i < count; i++) {
			if (!ext2fs_test_block_bitmap2(fs->block_map, start + i))
				free_mask |= UINT64_C(1) << i;
		}
		offset = e2fs_agent_choose(policy->runtime, start, goal, free_mask);
		if (offset >= 0 && offset < E2FS_AGENT_WINDOW &&
		    (free_mask & (UINT64_C(1) << offset)))
			return ext2fs_new_block2(fs, start + offset, fs->block_map,
						 block);

		/* Stop invoking a policy that has trapped or misallocated. */
		policy->active = false;
	}
fallback:
	policy->fallbacks++;
	return default_allocate(fs, goal, block);
}
