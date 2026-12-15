#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#if defined(__linux__) && defined(HAVE_SYS_XATTR_H)
#include <sys/xattr.h>
#endif
#include <time.h>
#include <unistd.h>

#define BLOCK_SIZE 4096
#define FILE_BLOCKS 256
#define MAX_THREADS 64

enum operation {
	CREATE, METADATA, SEQUENTIAL_READ, RANDOM_READ, SEQUENTIAL_WRITE,
	RANDOM_WRITE, RENAME, REMOVE, CACHE_READ, CACHE_WRITE
};

struct worker {
	int dir;
	unsigned int id;
	unsigned int operations;
	enum operation op;
	int status;
};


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

static double seconds(void)
{
	struct timespec now;

	if (clock_gettime(CLOCK_MONOTONIC, &now))
		exit(1);
	return now.tv_sec + now.tv_nsec / 1e9;
}

static int file_operation(const struct worker *worker, unsigned int index)
{
	char path[48], new_path[48];
	struct stat st;
	int fd;

	snprintf(path, sizeof(path), "%u-%u", worker->id, index % FILE_BLOCKS);
	snprintf(new_path, sizeof(new_path), "%u-%u-renamed", worker->id,
		 index % FILE_BLOCKS);
	switch (worker->op) {
	case CREATE:
		fd = openat(worker->dir, path, O_WRONLY | O_CREAT | O_EXCL, 0600);
		if (fd < 0)
			return -1;
		return close(fd);
	case METADATA:
		return fstatat(worker->dir, path, &st, 0);
	case RENAME:
		return renameat(worker->dir, path, worker->dir, new_path);
	case REMOVE:
		return unlinkat(worker->dir, path, 0);
	default:
		return -1;
	}
}

static void *run(void *data)
{
	struct worker *worker = data;
	unsigned char block[BLOCK_SIZE];
	bool write_op = worker->op == SEQUENTIAL_WRITE ||
			worker->op == RANDOM_WRITE || worker->op == CACHE_WRITE;
	bool random = worker->op == RANDOM_READ || worker->op == RANDOM_WRITE;
	unsigned int i, block_nr;
	ssize_t count;
	off_t offset;
	int fd;

	if (worker->op == CREATE || worker->op == METADATA ||
	    worker->op == RENAME || worker->op == REMOVE) {
		for (i = 0; i < worker->operations; i++)
			if (file_operation(worker, i))
				worker->status = 1;
		return NULL;
	}

	/* Use a shared file with nonoverlapping offsets for concurrent I/O. */
	fd = openat(worker->dir, "data", write_op ? O_WRONLY : O_RDONLY);
	if (fd < 0) {
		worker->status = 1;
		return NULL;
	}
	memset(block, worker->id + 1, sizeof(block));
	for (i = 0; i < worker->operations; i++) {
		block_nr = (random ? i * 109U : i) % FILE_BLOCKS;
		offset = (off_t)(worker->id * FILE_BLOCKS + block_nr) * BLOCK_SIZE;
		do {
			if (write_op)
				count = pwrite(fd, block, sizeof(block), offset);
			else
				count = pread(fd, block, sizeof(block), offset);
		} while (count < 0 && errno == EINTR);
		if (count != (ssize_t)sizeof(block) ||
		    (!write_op && block[0] != worker->id + 1)) {
			worker->status = 1;
			break;
		}
	}
	if (close(fd))
		worker->status = 1;
	return NULL;
}

static int measure(int mount_fd, int dir, enum operation op, const char *name,
		   unsigned int threads, unsigned int operations, bool report)
{
	pthread_t ids[MAX_THREADS];
	struct worker workers[MAX_THREADS];
	unsigned int started = 0, i;
	unsigned long long before, after;
	double start;
	double elapsed;
	int status = 0;

	if (read_fallbacks(mount_fd, &before))
		return 1;
	start = seconds();
	for (i = 0; i < threads; i++) {
		workers[i] = (struct worker){ dir, i, operations, op, 0 };
		if (pthread_create(&ids[i], NULL, run, &workers[i])) {
			status = 1;
			break;
		}
		started++;
	}
	for (i = 0; i < started; i++) {
		if (pthread_join(ids[i], NULL) || workers[i].status)
			status = 1;
	}
	elapsed = seconds() - start;
	if (!status && report) {
		if (read_fallbacks(mount_fd, &after))
			return 1;
		printf("%s,%u,%.0f,%llu\n", name, threads,
		       threads * operations / elapsed, after - before);
	}
	return status;
}

int main(int argc, char **argv)
{
	static const unsigned int concurrency[] = { 1, 8, 64 };
	char *path, path_name[64];
	unsigned int i;
	int mount_fd, dir, fd, result = 1;
	size_t length;

	if (argc != 2) {
		fprintf(stderr, "Usage: %s DIRECTORY\n", argv[0]);
		return 2;
	}
	length = strlen(argv[1]) + sizeof("/e2fs-workloads.XXXXXX");
	path = malloc(length);
	if (!path)
		return 1;
	snprintf(path, length, "%s/e2fs-workloads.XXXXXX", argv[1]);
	mount_fd = open(argv[1], O_RDONLY | O_DIRECTORY);
	if (mount_fd < 0)
		goto free_path;
	if (!mkdtemp(path))
		goto close_mount;
	dir = open(path, O_RDONLY | O_DIRECTORY);
	if (dir < 0)
		goto remove_dir;
	fd = openat(dir, "data", O_WRONLY | O_CREAT | O_EXCL, 0600);
	if (fd < 0)
		goto cleanup;
	if (close(fd))
		goto cleanup;

	puts("workload,threads,iops,fallbacks");
	if (measure(mount_fd, dir, CREATE, "create", 1, FILE_BLOCKS, true) ||
	    measure(mount_fd, dir, METADATA, "metadata", 1, FILE_BLOCKS, true) ||
	    measure(mount_fd, dir, SEQUENTIAL_WRITE, "sequential-write", 1, FILE_BLOCKS, true) ||
	    measure(mount_fd, dir, RANDOM_WRITE, "random-write", 1, 4096, true) ||
	    measure(mount_fd, dir, SEQUENTIAL_READ, "sequential-read", 1, 4096, true) ||
	    measure(mount_fd, dir, RANDOM_READ, "random-read", 1, 4096, true) ||
	    measure(mount_fd, dir, RENAME, "rename", 1, FILE_BLOCKS, true) ||
	    measure(mount_fd, dir, CREATE, "prepare-remove", 1, FILE_BLOCKS, false) ||
	    measure(mount_fd, dir, REMOVE, "remove", 1, FILE_BLOCKS, true))
		goto cleanup;

	for (i = 0; i < sizeof(concurrency) / sizeof(concurrency[0]); i++) {
		if (measure(mount_fd, dir, CACHE_WRITE, "cache-write", concurrency[i], 4096, true) ||
		    measure(mount_fd, dir, CACHE_READ, "cache-read", concurrency[i], 4096, true))
			goto cleanup;
	}
	result = 0;
cleanup:
	unlinkat(dir, "data", 0);
	for (i = 0; i < FILE_BLOCKS; i++) {
		snprintf(path_name, sizeof(path_name), "0-%u", i);
		unlinkat(dir, path_name, 0);
		snprintf(path_name, sizeof(path_name), "0-%u-renamed", i);
		unlinkat(dir, path_name, 0);
	}
	close(dir);
remove_dir:
	if (rmdir(path))
		result = 1;
close_mount:
	close(mount_fd);
free_path:
	free(path);
	return result;
}
