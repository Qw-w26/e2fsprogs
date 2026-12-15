#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#if defined(__linux__) && defined(HAVE_SYS_XATTR_H)
#include <sys/xattr.h>
#endif
#include <time.h>
#include <unistd.h>

#define BLOCK_SIZE 4096U
#define BLOCKS 256U
#define BATCH_SIZE 16U
#define MAX_BATCHES 4096U


static int read_fallbacks(int mount_fd, unsigned long long *count)
{
#if defined(__linux__) && defined(HAVE_SYS_XATTR_H)
	char text[32], *end;
	ssize_t size;

	*count = 0;
	size = fgetxattr(mount_fd, "user.e2fs_agent.fallbacks", text,
			sizeof(text) - 1);
	if (size < 0)
		return errno == ENODATA || errno == ENOTSUP ? 0 : -1;
	text[size] = '\0';
	errno = 0;
	*count = strtoull(text, &end, 10);
	if (errno || end == text || *end) {
		errno = EIO;
		return -1;
	}
#else
	(void)mount_fd;
	*count = 0;
#endif
	return 0;
}

static uint64_t now_ns(void)
{
	struct timespec time;

	if (clock_gettime(CLOCK_MONOTONIC, &time)) {
		perror("clock_gettime");
		exit(1);
	}
	return time.tv_sec * UINT64_C(1000000000) + time.tv_nsec;
}

static int compare_ns(const void *left, const void *right)
{
	uint64_t a = *(const uint64_t *)left;
	uint64_t b = *(const uint64_t *)right;

	return (a > b) - (a < b);
}

static int block_io(int fd, unsigned int block, unsigned char *data,
		    int write_op)
{
	size_t done = 0;
	off_t offset = (off_t)block * BLOCK_SIZE;

	while (done < BLOCK_SIZE) {
		ssize_t result;

		if (write_op)
			result = pwrite(fd, data + done, BLOCK_SIZE - done,
					offset + done);
		else
			result = pread(fd, data + done, BLOCK_SIZE - done,
				       offset + done);
		if (result < 0 && errno == EINTR)
			continue;
		if (result <= 0) {
			if (!result)
				errno = EIO;
			return -1;
		}
		done += result;
	}
	return 0;
}

static int verify_block(int fd, unsigned int block, unsigned char value)
{
	unsigned char data[BLOCK_SIZE], expected[BLOCK_SIZE];

	memset(expected, value, sizeof(expected));
	if (block_io(fd, block, data, 0))
		return -1;
	if (memcmp(data, expected, sizeof(data))) {
		errno = EIO;
		return -1;
	}
	return 0;
}

static int workload(const char *directory, unsigned int mode,
		    unsigned int batches, const char *name)
{
	uint64_t samples[MAX_BATCHES], elapsed = 0;
	unsigned long long before, after;
	unsigned char expected[BLOCKS] = { 0 }, data[BLOCK_SIZE] = { 0 };
	unsigned int batch, i, block;
	int dir, fd = -1, result = -1;
	const char *file = "e2fsprogs-agent-bench";

	dir = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	if (dir < 0)
		return -1;
	if (read_fallbacks(dir, &before))
		goto close_dir;
	fd = openat(dir, file, O_CREAT | O_EXCL | O_RDWR | O_CLOEXEC, 0600);
	if (fd < 0)
		goto close_dir;

	/* Populate only the read set so the mixed writes exercise allocation. */
	if (mode == 2)
		for (block = 0; block < 16; block++)
			if (block_io(fd, block, data, 1))
				goto out;

	for (batch = 0; batch < batches; batch++) {
		uint64_t start = now_ns();

		for (i = 0; i < BATCH_SIZE; i++) {
			unsigned int index = batch * BATCH_SIZE + i;

			if (mode == 2 && i % 4 != 0) {
				block = (index * 13) % 16;
				if (verify_block(fd, block, expected[block]))
					goto out;
				continue;
			}
			if (mode == 0)
				block = index % BLOCKS;
			else if (mode == 1)
				block = (index * 109 + (index / BLOCKS) * 53) % BLOCKS;
			else
				block = 16 + (index * 109 + batch) % (BLOCKS - 16);
			expected[block] = index % 251 + 1;
			memset(data, expected[block], sizeof(data));
			if (block_io(fd, block, data, 1))
				goto out;
		}
		samples[batch] = now_ns() - start;
		elapsed += samples[batch];
	}

	/* Verify all touched blocks outside the timed section. */
	for (block = 0; block < BLOCKS; block++)
		if ((expected[block] || (mode == 2 && block < 16)) &&
		    verify_block(fd, block, expected[block]))
			goto out;

	if (close(fd)) {
		fd = -1;
		goto out;
	}
	fd = -1;
	if (read_fallbacks(dir, &after))
		goto out;
	qsort(samples, batches, sizeof(*samples), compare_ns);
	printf("%s,%u,%.3f,%.6f,%llu\n", name, batches,
	       batches * BATCH_SIZE * BLOCK_SIZE * 1000.0 / elapsed,
	       samples[(99 * batches + 99) / 100 - 1] / 1000000.0,
	       after - before);
	result = 0;
out:
	if (fd >= 0 && close(fd))
		result = -1;
	if (unlinkat(dir, file, 0))
		result = -1;
close_dir:
	close(dir);
	return result;
}

int main(int argc, char **argv)
{
	static const char *names[] = { "sequential", "random", "hot-mixed" };
	unsigned long batches;
	unsigned int mode;
	char *end;

	if (argc != 3) {
		fprintf(stderr, "Usage: %s DIRECTORY BATCHES\n", argv[0]);
		return 2;
	}
	batches = strtoul(argv[2], &end, 10);
	if (*end || !batches || batches > MAX_BATCHES) {
		fprintf(stderr, "Invalid batch count.\n");
		return 2;
	}
	for (mode = 0; mode < sizeof(names) / sizeof(names[0]); mode++) {
		if (workload(argv[1], mode, batches, names[mode])) {
			perror(names[mode]);
			return 1;
		}
	}
	return 0;
}
