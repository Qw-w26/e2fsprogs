#ifndef E2FS_BENCH_H
#define E2FS_BENCH_H

#include <stdbool.h>
#include <stddef.h>
#include <sys/types.h>

#define BENCH_BLOCK_SIZE 4096

int bench_transfer(int fd, off_t offset, void *buffer, size_t size,
		   bool write_op);
int bench_layout(int dir, unsigned int blocks, bool sparse);
int bench_replace(const char *directory, unsigned int worker,
		  unsigned int revisions);

#endif
