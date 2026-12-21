#include "config.h"

#include <errno.h>
#include <fcntl.h>
#ifdef HAVE_INTTYPES_H
#include <inttypes.h>
#endif
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#ifdef HAVE_TIME_H
#include <time.h>
#endif
#include <unistd.h>

#define BLOCK_SIZE 4096
#define MAX_REQUEST_BLOCKS 1024

static uint64_t clock_ns(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now) < 0) {
		perror("clock_gettime");
		exit(1);
	}
	return now.tv_sec * UINT64_C(1000000000) + now.tv_nsec;
}

static unsigned char pattern(unsigned int id, uint64_t offset)
{
	return (offset * 137 + offset / BLOCK_SIZE * 31 + id * 59) & 255;
}

static int operation(int dir, char op, unsigned int id, uint64_t start,
		     unsigned int count, unsigned char *buffer, int timestamps)
{
	char name[32];
	uint64_t before, elapsed, offset = start * BLOCK_SIZE;
	size_t size = count * (size_t)BLOCK_SIZE, i;
	int fd = -1, flags = O_RDWR | O_NOFOLLOW;
	ssize_t result;
	int saved;

	snprintf(name, sizeof(name), "f%u", id);
	if (op == 'w')
		for (i = 0; i < size; i++)
			buffer[i] = pattern(id, offset + i);
	if (op == 'r' || op == 'w' || op == 's' || op == 'm') {
		fd = openat(dir, name, flags);
		if (fd < 0)
			return -1;
	}
	before = clock_ns();
	switch (op) {
	case 'c':
		fd = openat(dir, name, flags | O_CREAT | O_EXCL, 0600);
		result = fd;
		break;
	case 'd':
		result = unlinkat(dir, name, 0);
		break;
	case 'w':
		result = pwrite(fd, buffer, size, offset);
		break;
	case 'r':
		result = pread(fd, buffer, size, offset);
		break;
	default:
		result = fsync(fd);
		break;
	}
	elapsed = clock_ns() - before;
	saved = errno;
	if (fd >= 0 && close(fd) < 0 && result >= 0)
		return -1;
	if (result < 0) {
		errno = saved;
		return -1;
	}
	if ((op == 'r' || op == 'w') && (size_t)result != size) {
		errno = EIO;
		return -1;
	}
	if (op == 'r')
		for (i = 0; i < size; i++)
			if (buffer[i] != pattern(id, offset + i)) {
				errno = EILSEQ;
				return -1;
			}
	printf("%c,%u,%" PRIu64 ",%u,%zu,%" PRIu64,
	       op, id, start, count, size, elapsed);
	if (timestamps)
		printf(",%" PRIu64, before);
	putchar('\n');
	return fflush(stdout);
}

int main(int argc, char **argv)
{
	unsigned char *buffer;
	char *line = NULL, op, trailing;
	size_t capacity = 0;
	uint64_t start;
	unsigned int id, count;
	int dir, fields, status = 1;

	if (argc != 2 && (argc != 3 || strcmp(argv[2], "--timestamps"))) {
		fprintf(stderr, "Usage: %s DIRECTORY [--timestamps] < TRACE\n", argv[0]);
		return 1;
	}
	dir = open(argv[1], O_DIRECTORY | O_RDONLY);
	if (dir < 0) {
		perror(argv[1]);
		return 1;
	}
	buffer = malloc((size_t)BLOCK_SIZE * MAX_REQUEST_BLOCKS);
	if (!buffer) {
		perror("malloc");
		goto out;
	}
	while (getline(&line, &capacity, stdin) >= 0) {
		start = 0;
		count = 0;
		fields = sscanf(line, " %c %u %" SCNu64 " %u %c",
				&op, &id, &start, &count, &trailing);
		if (!((fields == 2 && strchr("cdsm", op)) ||
		      (fields == 4 && strchr("rw", op) && count &&
		       count <= MAX_REQUEST_BLOCKS &&
		       start <= (uint64_t)INT64_MAX / BLOCK_SIZE - count))) {
			fprintf(stderr, "Invalid trace operation: %s", line);
			goto out;
		}
		if (operation(dir, op, id, start, count, buffer, argc == 3) < 0) {
			fprintf(stderr, "Trace operation %s", line);
			perror("replay");
			goto out;
		}
	}
	status = ferror(stdin) != 0;
out:
	free(buffer);
	free(line);
	close(dir);
	return status;
}
