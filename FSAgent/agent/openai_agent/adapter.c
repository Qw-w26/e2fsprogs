#include "config.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "../openai_agent.h"

#define RESPONSE_LIMIT (1024 * 1024)
#define PROMPT_LIMIT (64 * 1024)

struct agent_response {
	char *data;
	size_t length;
};

static size_t collect_response(char *data, size_t size, size_t count,
			       void *opaque)
{
	struct agent_response *response = opaque;
	size_t length;
	char *next;

	if (size && count > (RESPONSE_LIMIT - response->length) / size)
		return 0;
	length = size * count;
	next = realloc(response->data, response->length + length + 1);
	if (!next)
		return 0;
	response->data = next;
	memcpy(next + response->length, data, length);
	response->length += length;
	next[response->length] = '\0';
	return length;
}

struct json_object *agent_parse_json(const char *text)
{
	struct json_tokener *tokener = json_tokener_new();
	struct json_object *object;

	if (!tokener)
		return NULL;
	json_tokener_set_flags(tokener, JSON_TOKENER_STRICT);
	object = json_tokener_parse_ex(tokener, text, strlen(text) + 1);
	if (json_tokener_get_error(tokener) != json_tokener_success) {
		json_object_put(object);
		object = NULL;
	}
	json_tokener_free(tokener);
	return object;
}

static char *read_prompt(const char *path)
{
	FILE *file = fopen(path, "rb");
	char *prompt;
	size_t length;

	if (!file)
		return NULL;
	prompt = malloc(PROMPT_LIMIT + 1);
	if (prompt) {
		length = fread(prompt, 1, PROMPT_LIMIT, file);
		if (ferror(file) || !feof(file) || !length ||
		    memchr(prompt, '\0', length)) {
			free(prompt);
			prompt = NULL;
		} else {
			prompt[length] = '\0';
		}
	}
	fclose(file);
	return prompt;
}

static struct json_object *response_content(const char *data)
{
	struct json_object *root = agent_parse_json(data);
	struct json_object *choices, *choice, *message, *content;
	struct json_object *result = NULL;

	if (json_object_object_get_ex(root, "choices", &choices) &&
	    json_object_is_type(choices, json_type_array)) {
		choice = json_object_array_get_idx(choices, 0);
		if (json_object_object_get_ex(choice, "message", &message) &&
		    json_object_object_get_ex(message, "content", &content) &&
		    json_object_is_type(content, json_type_string))
			result = agent_parse_json(json_object_get_string(content));
	}
	json_object_put(root);
	return result;
}

struct json_object *agent_request(const struct agent_config *config,
				  const char *prompt_path,
				  struct json_object *input)
{
	struct curl_slist *headers = NULL, *next;
	struct agent_response response = { 0 };
	struct json_object *body = NULL, *result = NULL;
	char *prompt = NULL, *url = NULL;
	const char *suffix = "/chat/completions";
	size_t length;
	CURL *curl;

	if (!config->enabled || curl_global_init(CURL_GLOBAL_DEFAULT))
		return NULL;
	curl = curl_easy_init();
	if (!curl)
		goto out_global;
	prompt = read_prompt(prompt_path);
	length = strlen(config->url);
	while (length && config->url[length - 1] == '/')
		length--;
	if (length >= strlen(suffix) &&
	    !memcmp(config->url + length - strlen(suffix), suffix, strlen(suffix)))
		suffix = "";
	url = malloc(length + strlen(suffix) + 1);
	if (!prompt || !url)
		goto out;
	memcpy(url, config->url, length);
	strcpy(url + length, suffix);

	body = json_object_new_object();
	if (!body)
		goto out;
	json_object_object_add(body, "model", json_object_new_string(config->model));
	json_object_object_add(body, "messages", json_object_new_array());
	json_object_object_add(body, "response_format",
			       agent_parse_json("{\"type\":\"json_object\"}"));
	{
		struct json_object *messages, *system, *user;

		json_object_object_get_ex(body, "messages", &messages);
		system = agent_parse_json("{\"role\":\"system\"}");
		user = agent_parse_json("{\"role\":\"user\"}");
		if (!messages || !system || !user) {
			json_object_put(system);
			json_object_put(user);
			goto out;
		}
		json_object_object_add(system, "content", json_object_new_string(prompt));
		json_object_object_add(user, "content", json_object_new_string(
			json_object_to_json_string_ext(input, JSON_C_TO_STRING_PLAIN)));
		json_object_array_add(messages, system);
		json_object_array_add(messages, user);
	}

	next = curl_slist_append(headers, "Content-Type: application/json");
	if (!next)
		goto out;
	headers = next;
	curl_easy_setopt(curl, CURLOPT_URL, url);
	curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
	curl_easy_setopt(curl, CURLOPT_HTTPAUTH, CURLAUTH_BEARER);
	curl_easy_setopt(curl, CURLOPT_XOAUTH2_BEARER, config->key);
	curl_easy_setopt(curl, CURLOPT_POSTFIELDS, json_object_to_json_string(body));
	curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, collect_response);
	curl_easy_setopt(curl, CURLOPT_WRITEDATA, &response);
	curl_easy_setopt(curl, CURLOPT_TIMEOUT, 60L);
	curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 10L);
	curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
	curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
	{
		CURLcode status = curl_easy_perform(curl);

		if (!status && response.data)
			result = response_content(response.data);
		else if (status)
			fprintf(stderr, "allocation_agent_request_failed: %s\n",
				curl_easy_strerror(status));
	}
out:
	curl_easy_cleanup(curl);
	curl_slist_free_all(headers);
	json_object_put(body);
	free(prompt);
	free(url);
	free(response.data);
out_global:
	curl_global_cleanup();
	return result;
}
