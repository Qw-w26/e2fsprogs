#include "config.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ext2fs/ext2fs.h"

struct placement {
	unsigned int file;
	uint64_t logical;
	blk64_t physical;
};

static struct placement *plan;
static size_t plan_count;

errcode_t __real_ext2fs_alloc_block3(ext2_filsys fs, blk64_t goal,
				    char *buf, blk64_t *ret,
				    struct blk_alloc_ctx *ctx);
errcode_t __wrap_ext2fs_alloc_block3(ext2_filsys fs, blk64_t goal,
				    char *buf, blk64_t *ret,
				    struct blk_alloc_ctx *ctx);

static int compare_placement(const void *a, const void *b)
{
	const struct placement *left = a, *right = b;

	if (left->file != right->file)
		return left->file < right->file ? -1 : 1;
	return (left->logical > right->logical) -
	       (left->logical < right->logical);
}

static int load_plan(void)
{
	const char *path = getenv("E2FS_ORACLE_PLACEMENT");
	struct placement *rows = NULL, *grown, row;
	uint64_t physical;
	size_t count = 0, capacity = 0, i;
	int fields;
	FILE *in;

	if (!path || !(in = fopen(path, "r")))
		return -1;
	while ((fields = fscanf(in, "%u%" SCNu64 "%" SCNu64,
				&row.file, &row.logical, &physical)) == 3) {
		if (!physical)
			break;
		if (count == capacity) {
			if (capacity > SIZE_MAX / sizeof(*rows) / 2)
				break;
			capacity = capacity ? capacity * 2 : 256;
			grown = realloc(rows, capacity * sizeof(*rows));
			if (!grown)
				break;
			rows = grown;
		}
		row.physical = physical;
		rows[count++] = row;
	}
	if (ferror(in))
		fields = 0;
	fclose(in);
	if (fields != EOF || !count)
		goto error;
	qsort(rows, count, sizeof(*rows), compare_placement);
	for (i = 1; i < count; i++)
		if (!compare_placement(&rows[i - 1], &rows[i]))
			goto error;
	plan = rows;
	plan_count = count;
	return 0;
error:
	free(rows);
	return -1;
}

errcode_t __wrap_ext2fs_alloc_block3(ext2_filsys fs, blk64_t goal,
				    char *buf, blk64_t *ret,
				    struct blk_alloc_ctx *ctx)
{
	static int loaded;
	struct placement key;
	const struct placement *entry;
	char *name, *base, trailing;
	blk64_t block;
	errcode_t err, parsed;

	if (!ctx || ctx->flags != BLOCK_ALLOC_DATA || !ctx->inode ||
	    !LINUX_S_ISREG(ctx->inode->i_mode))
		return __real_ext2fs_alloc_block3(fs, goal, buf, ret, ctx);
	if (!loaded) {
		if (load_plan())
			return EXT2_ET_INVALID_ARGUMENT;
		loaded = 1;
	}
	err = ext2fs_get_pathname(fs, EXT2_ROOT_INO, ctx->ino, &name);
	if (err)
		return err;
	base = strrchr(name, '/');
	base = base ? base + 1 : name;
	parsed = sscanf(base, "f%u%c", &key.file, &trailing);
	ext2fs_free_mem(&name);
	if (parsed != 1)
		return EXT2_ET_INVALID_ARGUMENT;
	key.logical = ctx->lblk;
	entry = bsearch(&key, plan, plan_count, sizeof(*plan), compare_placement);
	if (!entry)
		return EXT2_ET_INVALID_ARGUMENT;
	block = entry->physical;
	if (!block || block >= ext2fs_blocks_count(fs->super) ||
	    block < fs->super->s_first_data_block ||
	    ext2fs_test_block_bitmap2(fs->block_map, block)) {
		fprintf(stderr, "oracle_plan_unavailable f%u %" PRIu64 " %" PRIu64
			"\n", key.file, key.logical, (uint64_t)block);
		return EXT2_ET_BLOCK_ALLOC_FAIL;
	}
	return __real_ext2fs_alloc_block3(fs, block, buf, ret, ctx);
}
