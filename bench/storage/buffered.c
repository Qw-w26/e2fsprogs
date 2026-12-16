#include "config.h"

#ifdef HAVE_ERRNO_H
#include <errno.h>
#endif
#include <fcntl.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif

#include "../bench.h"

int bench_transfer(int fd, off_t offset, void *buffer, size_t size,
		   bool write_op)
{
	unsigned char *data = buffer;

	while (size) {
		ssize_t count;

		if (write_op)
			count = pwrite(fd, data, size, offset);
		else
			count = pread(fd, data, size, offset);
		if (count < 0 && errno == EINTR)
			continue;
		if (count <= 0) {
			if (!count)
				errno = EIO;
			return -1;
		}
		data += count;
		offset += count;
		size -= count;
	}
	return 0;
}

int bench_layout(int dir, unsigned int blocks, bool sparse)
{
	unsigned char data[BENCH_BLOCK_SIZE], expected[BENCH_BLOCK_SIZE];
	unsigned int stride = sparse ? 2 : 1;
	unsigned int i;
	off_t offset;
	int fd, status = -1;

	fd = openat(dir, "layout", O_CREAT | O_EXCL | O_RDWR, 0600);
	if (fd < 0)
		return -1;
	for (i = 0; i < blocks; i++) {
		memset(data, i % 251 + 1, sizeof(data));
		offset = (off_t)i * stride * BENCH_BLOCK_SIZE;
		if (bench_transfer(fd, offset, data, sizeof(data), true))
			goto out;
	}
	for (i = 0; i < (blocks - 1) * stride + 1; i++) {
		memset(expected, i % stride ? 0 : i / stride % 251 + 1,
		       sizeof(expected));
		offset = (off_t)i * BENCH_BLOCK_SIZE;
		if (bench_transfer(fd, offset, data, sizeof(data), false))
			goto out;
		if (memcmp(data, expected, sizeof(data))) {
			errno = EIO;
			goto out;
		}
	}
	status = 0;
out:
	if (close(fd))
		status = -1;
	if (unlinkat(dir, "layout", 0))
		status = -1;
	return status;
}
