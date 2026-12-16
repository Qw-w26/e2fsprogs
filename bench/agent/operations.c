#include "config.h"

#include <fcntl.h>
#include <json-c/json.h>
#include <stdio.h>
#include <string.h>
#ifdef HAVE_UNISTD_H
#include <unistd.h>
#endif

#include "../../Agent/api.h"
#include "../bench.h"

int bench_replace(const char *directory, unsigned int worker,
		  unsigned int revisions)
{
	char leaf[32], path[sizeof(leaf) + 1], content[64], actual[sizeof(content)];
	struct json_object *plan;
	const char *prefix;
	unsigned int i;
	int dir, fd, status = -1;
	ssize_t size;

	snprintf(leaf, sizeof(leaf), "worker-%u", worker);
	snprintf(path, sizeof(path), "/%s", leaf);
	dir = open(directory, O_RDONLY | O_DIRECTORY);
	if (dir < 0)
		return -1;
	plan = json_object_new_object();
	if (!plan)
		goto close_dir;
	if (json_object_object_add(plan, "operation",
				   json_object_new_string("replace")) ||
	    json_object_object_add(plan, "path", json_object_new_string(path)))
		goto free_plan;
	for (i = 0; i < revisions; i++) {
		prefix = i + 1 == revisions ? "" : "pending ";
		snprintf(content, sizeof(content), "%sworker %u revision %u",
			 prefix, worker, i);
		if (json_object_object_add(plan, "content",
					   json_object_new_string(content)) ||
		    e2_agent_apply(directory, plan))
			goto free_plan;
	}
	fd = openat(dir, leaf, O_RDONLY);
	if (fd < 0)
		goto free_plan;
	size = read(fd, actual, sizeof(actual));
	if (size == (ssize_t)strlen(content) &&
	    !memcmp(actual, content, size))
		status = 0;
	if (close(fd))
		status = -1;
free_plan:
	json_object_put(plan);
	if (unlinkat(dir, leaf, 0))
		status = -1;
close_dir:
	close(dir);
	return status;
}
