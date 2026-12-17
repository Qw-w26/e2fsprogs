#include "config.h"

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "ext2fs/ext2fs.h"

#define MAX_FILES 64
#define MAX_BLOCKS 4

static blk64_t placement[MAX_FILES][MAX_BLOCKS];

errcode_t __real_ext2fs_alloc_block3(ext2_filsys fs, blk64_t goal,
				    char *buf, blk64_t *ret,
				    struct blk_alloc_ctx *ctx);
errcode_t __wrap_ext2fs_alloc_block3(ext2_filsys fs, blk64_t goal,
				    char *buf, blk64_t *ret,
				    struct blk_alloc_ctx *ctx);

static int load_plan(void)
{
	const char *path = getenv("E2FS_ORACLE_PLACEMENT");
	uint64_t physical;
	unsigned int file, logical;
	int fields;
	FILE *in;

	if (!path || !(in = fopen(path, "r")))
		return -1;
	while ((fields = fscanf(in, "%u%u%" SCNu64, &file, &logical,
				&physical)) == 3) {
		if (file >= MAX_FILES || logical >= MAX_BLOCKS ||
		    !physical || placement[file][logical])
			break;
		placement[file][logical] = physical;
	}
	if (ferror(in))
		fields = 0;
	fclose(in);
	return fields == EOF ? 0 : -1;
}

errcode_t __wrap_ext2fs_alloc_block3(ext2_filsys fs, blk64_t goal,
				    char *buf, blk64_t *ret,
				    struct blk_alloc_ctx *ctx)
{
	static int loaded;
	unsigned int file;
	char *name, *base, trailing;
	blk64_t block;
	errcode_t err;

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
	if (sscanf(base, "f%u%c", &file, &trailing) != 1)
		file = MAX_FILES;
	ext2fs_free_mem(&name);
	if (file >= MAX_FILES || ctx->lblk >= MAX_BLOCKS)
		return EXT2_ET_INVALID_ARGUMENT;
	block = placement[file][ctx->lblk];
	if (!block || block >= ext2fs_blocks_count(fs->super) ||
	    block < fs->super->s_first_data_block ||
	    ext2fs_test_block_bitmap2(fs->block_map, block))
		return EXT2_ET_BLOCK_ALLOC_FAIL;
	return __real_ext2fs_alloc_block3(fs, block, buf, ret, ctx);
}
