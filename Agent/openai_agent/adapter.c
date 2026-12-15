#include "config.h"

#include <errno.h>
#include <fcntl.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../../FSAgent/agent/openai_agent.h"

#include "../api.h"

static const char *string_field(struct json_object *plan, const char *name,
				size_t *length)
{
	struct json_object *value;
	const char *text;

	if (!json_object_object_get_ex(plan, name, &value) ||
	    !json_object_is_type(value, json_type_string))
		return NULL;
	text = json_object_get_string(value);
	*length = json_object_get_string_len(value);
	return text;
}

static int file_parent(const char *mountpoint, char *path, char **leaf)
{
	int dir = open(mountpoint, O_RDONLY | O_DIRECTORY | O_CLOEXEC);
	char *part = path;

	while (dir >= 0) {
		char *slash = strchr(part, '/');
		int next;

		if (slash)
			*slash = '\0';
		if (!*part || !strcmp(part, ".") || !strcmp(part, "..")) {
			close(dir);
			return -1;
		}
		if (!slash) {
			*leaf = part;
			return dir;
		}
		next = openat(dir, part, O_RDONLY | O_DIRECTORY | O_NOFOLLOW |
			      O_CLOEXEC);
		close(dir);
		dir = next;
		part = slash + 1;
	}
	return -1;
}

static int write_content(int dir, const char *leaf, bool replace,
			 off_t offset, const char *content, size_t length)
{
	int flags = O_WRONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC;
	struct stat st;
	int status = -1, fd;

	if (replace)
		flags |= O_CREAT;
	fd = openat(dir, leaf, flags, 0666);
	if (fd < 0)
		return -1;
	if (fstat(fd, &st) || !S_ISREG(st.st_mode) || st.st_nlink != 1)
		goto out;
	while (length) {
		ssize_t written = pwrite(fd, content, length, offset);

		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			goto out;
		content += written;
		length -= written;
		offset += written;
	}
	if (!replace || !ftruncate(fd, offset))
		status = 0;
out:
	if (close(fd))
		status = -1;
	return status;
}

int e2_agent_apply(const char *mountpoint, struct json_object *plan)
{
	const char *operation, *path, *content = NULL;
	size_t length, content_length = 0;
	struct json_object *field;
	char *copy, *leaf;
	int64_t offset = 0;
	int status = -1, dir;
	bool mkdir_op, replace;

	operation = string_field(plan, "operation", &length);
	if (!operation || strlen(operation) != length)
		return -1;
	mkdir_op = !strcmp(operation, "mkdir");
	replace = !strcmp(operation, "replace");
	path = string_field(plan, "path", &length);
	if (!path || strlen(path) != length)
		return -1;
	if (!mkdir_op) {
		if (!replace && strcmp(operation, "write"))
			return -1;
		content = string_field(plan, "content", &content_length);
		if (!content)
			return -1;
		if (!replace) {
			if (!json_object_object_get_ex(plan, "offset", &field) ||
			    !json_object_is_type(field, json_type_int))
				return -1;
			offset = json_object_get_int64(field);
			if (offset < 0 || offset > INT64_MAX - (int64_t)content_length)
				return -1;
		}
	}
	if (json_object_object_length(plan) != (mkdir_op ? 2 : replace ? 3 : 4))
		return -1;

	copy = strdup(path + (path[0] == '/'));
	if (!copy)
		return -1;
	dir = file_parent(mountpoint, copy, &leaf);
	if (dir >= 0) {
		if (mkdir_op)
			status = mkdirat(dir, leaf, 0777);
		else
			status = write_content(dir, leaf, replace, offset,
					       content, content_length);
		close(dir);
	}
	free(copy);
	return status;
}
