#ifndef E2_AGENT_OPENAI_H
#define E2_AGENT_OPENAI_H

#include <stdbool.h>
#include <json-c/json.h>

struct agent_config {
	bool enabled;
	char *url;
	char *model;
	char *key;
};

int agent_config_read(const char *path, struct agent_config *config);
void agent_config_free(struct agent_config *config);
struct json_object *agent_request(const struct agent_config *config,
				  const char *prompt_path,
				  struct json_object *input);
struct json_object *agent_parse_json(const char *text);

#endif
