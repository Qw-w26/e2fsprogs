#include "config.h"

#include <inttypes.h>
#include <stdio.h>
#include <string.h>

#include "ext2fs/ext2fs.h"

static errcode_t dump_free(ext2_filsys fs)
{
	blk64_t block;
	errcode_t err = ext2fs_read_block_bitmap(fs);

	if (err)
		return err;
	for (block = fs->super->s_first_data_block;
	     block < ext2fs_blocks_count(fs->super); block++)
		if (!ext2fs_test_block_bitmap2(fs->block_map, block))
			printf("%" PRIu64 "\n", (uint64_t)block);
	return 0;
}

static errcode_t dump_file(ext2_filsys fs, const char *name)
{
	struct ext2_inode inode;
	ext2_extent_handle_t handle;
	struct ext2fs_extent extent;
	ext2_ino_t ino;
	blk64_t logical, physical, blocks, leaves = 0;
	errcode_t err;

	err = ext2fs_namei(fs, EXT2_ROOT_INO, EXT2_ROOT_INO, name, &ino);
	if (err)
		return err;
	err = ext2fs_read_inode(fs, ino, &inode);
	if (err)
		return err;
	if (!LINUX_S_ISREG(inode.i_mode))
		return EXT2_ET_INVALID_ARGUMENT;
	if (inode.i_flags & EXT4_EXTENTS_FL) {
		err = ext2fs_extent_open2(fs, ino, &inode, &handle);
		if (err)
			return err;
		err = ext2fs_extent_get(handle, EXT2_EXTENT_ROOT, &extent);
		while (!err) {
			if (extent.e_flags & EXT2_EXTENT_FLAGS_LEAF)
				leaves++;
			err = ext2fs_extent_get(handle, EXT2_EXTENT_NEXT_LEAF,
						&extent);
		}
		ext2fs_extent_free(handle);
		if (err != EXT2_ET_EXTENT_NO_NEXT &&
		    err != EXT2_ET_NO_CURRENT_NODE)
			return err;
	}
	printf("%u %" PRIu64 " %" PRIu64 "\n", fs->blocksize,
	       (uint64_t)EXT2_I_SIZE(&inode), (uint64_t)leaves);
	blocks = ext2fs_div64_ceil(EXT2_I_SIZE(&inode), fs->blocksize);
	for (logical = 0; logical < blocks; logical++) {
		err = ext2fs_bmap2(fs, ino, &inode, NULL, 0, logical,
				  NULL, &physical);
		if (err)
			return err;
		printf("%" PRIu64 "\n", (uint64_t)physical);
	}
	return 0;
}

static int measure(void)
{
	uint64_t block, low = UINT64_MAX, high = 0, previous = 0;
	uint64_t blocks = 0, mapped = 0, adjacent = 0, runs = 0, span;
	int status;

	while ((status = scanf("%" SCNu64, &block)) == 1) {
		blocks++;
		if (block) {
			mapped++;
			if (previous && block - 1 == previous)
				adjacent++;
			else
				runs++;
			if (block < low)
				low = block;
			if (block > high)
				high = block;
		}
		previous = block;
	}
	if (status != EOF || ferror(stdin))
		return 1;
	span = mapped ? high - low + 1 : 0;
	printf("%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%" PRIu64 ",%.9f,"
	       "%" PRIu64 ",%.9f,%" PRIu64 ",%" PRIu64 "\n",
	       blocks, mapped, span, mapped, mapped ? (double)span / mapped : 0,
	       runs, mapped > 1 ? (double)adjacent / (mapped - 1) : !!mapped,
	       blocks - mapped, span - mapped);
	return 0;
}

int main(int argc, char **argv)
{
	ext2_filsys fs;
	errcode_t err;

	if (argc == 2 && strcmp(argv[1], "measure") == 0)
		return measure();
	if (!((argc == 3 && strcmp(argv[1], "free") == 0) ||
	      (argc == 4 && strcmp(argv[1], "map") == 0))) {
		fprintf(stderr, "Usage: %s free IMAGE | map IMAGE PATH | "
			"measure < BLOCKS\n", argv[0]);
		return 1;
	}
	initialize_ext2_error_table();
	err = ext2fs_open(argv[2], EXT2_FLAG_64BITS, 0, 0, unix_io_manager,
			  &fs);
	if (!err) {
		err = argc == 3 ? dump_free(fs) : dump_file(fs, argv[3]);
		ext2fs_close_free(&fs);
	}
	if (err)
		com_err(argv[0], err, "%s", argv[2]);
	return err != 0 || ferror(stdout);
}
