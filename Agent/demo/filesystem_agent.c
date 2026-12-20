#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../api.h"
#include "../../FSAgent/agent/openai_agent.h"

#define MCP_PROTOCOL "2025-06-18"
#define MCP_TOOL "apply_file_operation"

static const char tool_list[] =
	"{\"tools\":[{\"name\":\"" MCP_TOOL "\","
	"\"description\":\"Create a directory, replace a file, or write at a byte "
	"offset inside the configured filesystem.\","
	"\"inputSchema\":{\"type\":\"object\",\"additionalProperties\":false,"
	"\"properties\":{\"operation\":{\"enum\":[\"mkdir\",\"replace\",\"write\"]},"
	"\"path\":{\"type\":\"string\"},\"content\":{\"type\":\"string\"},"
	"\"offset\":{\"type\":\"integer\",\"minimum\":0}},"
	"\"required\":[\"operation\",\"path\"],\"oneOf\":["
	"{\"properties\":{\"operation\":{\"const\":\"mkdir\"},"
	"\"content\":false,\"offset\":false}},"
	"{\"properties\":{\"operation\":{\"const\":\"replace\"}},"
	"\"required\":[\"content\"],\"not\":{\"required\":[\"offset\"]}},"
	"{\"properties\":{\"operation\":{\"const\":\"write\"}},"
	"\"required\":[\"content\",\"offset\"]}]}}]}";

static struct json_object *mcp_call(const char *mountpoint,
				    struct json_object *params, int *error)
{
	struct json_object *name, *arguments;

	if (!json_object_object_get_ex(params, "name", &name) ||
	    !json_object_is_type(name, json_type_string) ||
	    json_object_get_string_len(name) != sizeof(MCP_TOOL) - 1 ||
	    strcmp(json_object_get_string(name), MCP_TOOL) ||
	    !json_object_object_get_ex(params, "arguments", &arguments) ||
	    !json_object_is_type(arguments, json_type_object)) {
		*error = -32602;
		return NULL;
	}
	if (e2_agent_apply(mountpoint, arguments))
		return agent_parse_json("{\"isError\":true,\"content\":["
					"{\"type\":\"text\",\"text\":\"File operation failed\"}]}");
	return agent_parse_json("{\"content\":[{\"type\":\"text\","
				"\"text\":\"File operation completed\"}]}");
}

static void mcp_message(const char *mountpoint, const char *line,
			int *initialized)
{
	struct json_object *request = agent_parse_json(line);
	struct json_object *response, *result = NULL, *id = NULL;
	struct json_object *version, *method, *params = NULL, *protocol;
	const char *operation, *message;
	int error = 0;

	if (!request) {
		error = -32700;
		goto respond;
	}
	if (!json_object_is_type(request, json_type_object) ||
	    !json_object_object_get_ex(request, "jsonrpc", &version) ||
	    !json_object_is_type(version, json_type_string) ||
	    json_object_get_string_len(version) != 3 ||
	    strcmp(json_object_get_string(version), "2.0") ||
	    !json_object_object_get_ex(request, "method", &method) ||
	    !json_object_is_type(method, json_type_string)) {
		error = -32600;
		goto respond;
	}
	if (!json_object_object_get_ex(request, "id", &id)) {
		operation = json_object_get_string(method);
		if (json_object_get_string_len(method) ==
		    sizeof("notifications/initialized") - 1 &&
		    !strcmp(operation, "notifications/initialized") &&
		    *initialized == 1)
			*initialized = 2;
		goto out;
	}
	if (!json_object_is_type(id, json_type_int) &&
	    !json_object_is_type(id, json_type_string)) {
		id = NULL;
		error = -32600;
		goto respond;
	}
	operation = json_object_get_string(method);
	if (strlen(operation) != (size_t)json_object_get_string_len(method)) {
		error = -32600;
		goto respond;
	}
	json_object_object_get_ex(request, "params", &params);
	if (!strcmp(operation, "initialize") && !*initialized) {
		if (!json_object_object_get_ex(params, "protocolVersion", &protocol) ||
		    !json_object_is_type(protocol, json_type_string)) {
			error = -32602;
			goto respond;
		}
		result = agent_parse_json("{\"protocolVersion\":\"" MCP_PROTOCOL "\","
					  "\"capabilities\":{\"tools\":{}},"
					  "\"serverInfo\":{\"name\":\"e2fs-file-agent\","
					  "\"version\":\"1.0.0\"}}");
		*initialized = 1;
	} else if (!strcmp(operation, "ping")) {
		result = json_object_new_object();
	} else if (*initialized != 2) {
		error = -32002;
	} else if (!strcmp(operation, "tools/list")) {
		result = agent_parse_json(tool_list);
	} else if (!strcmp(operation, "tools/call")) {
		result = mcp_call(mountpoint, params, &error);
	} else {
		error = -32601;
	}

respond:
	response = json_object_new_object();
	json_object_object_add(response, "jsonrpc", json_object_new_string("2.0"));
	json_object_object_add(response, "id", json_object_get(id));
	if (!error && !result)
		error = -32603;
	if (error) {
		struct json_object *detail = json_object_new_object();

		switch (error) {
		case -32700: message = "Parse error"; break;
		case -32600: message = "Invalid request"; break;
		case -32601: message = "Method not found"; break;
		case -32602: message = "Invalid parameters"; break;
		case -32002: message = "Server is not initialized"; break;
		default: message = "Internal error"; break;
		}
		json_object_object_add(detail, "code", json_object_new_int(error));
		json_object_object_add(detail, "message",
				       json_object_new_string(message));
		json_object_object_add(response, "error", detail);
	} else {
		json_object_object_add(response, "result", result);
	}
	puts(json_object_to_json_string_ext(response, JSON_C_TO_STRING_PLAIN));
	fflush(stdout);
	json_object_put(response);
out:
	json_object_put(request);
}

static int mcp_serve(const char *directory)
{
	char *mountpoint = realpath(directory, NULL);
	char *line = NULL;
	size_t capacity = 0;
	int initialized = 0, status;

	if (!mountpoint)
		return 1;
	while (getline(&line, &capacity, stdin) >= 0 && !ferror(stdout))
		mcp_message(mountpoint, line, &initialized);
	status = ferror(stdin) || ferror(stdout);
	free(line);
	free(mountpoint);
	return status;
}

int main(int argc, char **argv)
{
	if (argc == 3 && !strcmp(argv[1], "--mcp"))
		return mcp_serve(argv[2]);
	if (argc != 4) {
		fprintf(stderr, "Usage: %s CONFIG PROMPT MOUNTPOINT\n"
			"       %s --mcp MOUNTPOINT\n", argv[0], argv[0]);
		return 2;
	}

	return e2_user_agent(argv[1], argv[2], argv[3],
			     "Create /hello.txt with the exact content hello.") != 0;
}
