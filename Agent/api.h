#ifndef E2_USER_AGENT_H
#define E2_USER_AGENT_H

struct json_object;
int e2_agent_apply(const char *mountpoint, struct json_object *plan);
int e2_user_agent(const char *config_path, const char *prompt_path,
		  const char *mountpoint, const char *intent);

#endif
