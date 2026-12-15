#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "api.h"
#include "../FSAgent/agent/openai_agent.h"


int e2_user_agent(const char *config_path, const char *prompt_path,
		  const char *mountpoint, const char *intent)
{
	struct agent_config config;
	struct json_object *input, *plan;
	int status = -1;

	if (agent_config_read(config_path, &config))
		return -1;
	if (!config.enabled)
		goto free_config;
	input = json_object_new_object();
	if (!input)
		goto free_config;
	json_object_object_add(input, "intent", json_object_new_string(intent));
	plan = agent_request(&config, prompt_path, input);
	if (plan)
		status = e2_agent_apply(mountpoint, plan);
	json_object_put(plan);
	json_object_put(input);
free_config:
	agent_config_free(&config);
	return status;
}
