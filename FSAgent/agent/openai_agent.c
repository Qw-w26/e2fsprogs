#include "config.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <yaml.h>

#include "openai_agent.h"

void agent_config_free(struct agent_config *config)
{
	free(config->url);
	free(config->model);
	free(config->key);
	memset(config, 0, sizeof(*config));
}

static const char *yaml_field(yaml_document_t *doc, yaml_node_t *map,
			      const char *name)
{
	yaml_node_pair_t *pair;

	for (pair = map->data.mapping.pairs.start;
	     pair < map->data.mapping.pairs.top; pair++) {
		yaml_node_t *key = yaml_document_get_node(doc, pair->key);
		yaml_node_t *value = yaml_document_get_node(doc, pair->value);

		if (key->type == YAML_SCALAR_NODE &&
		    !strcmp((const char *)key->data.scalar.value, name))
			return value->type == YAML_SCALAR_NODE ?
				(const char *)value->data.scalar.value : NULL;
	}
	return NULL;
}

int agent_config_read(const char *path, struct agent_config *config)
{
	yaml_parser_t parser;
	yaml_document_t doc;
	yaml_node_t *root, *map;
	const char *enabled, *url, *model, *key, *policy;
	FILE *file;
	int result = -1;

	memset(config, 0, sizeof(*config));
	file = fopen(path, "rb");
	if (!file)
		return -1;
	if (!yaml_parser_initialize(&parser))
		goto close_file;
	yaml_parser_set_input_file(&parser, file);
	if (!yaml_parser_load(&parser, &doc))
		goto free_parser;
	root = yaml_document_get_root_node(&doc);
	if (!root || root->type != YAML_MAPPING_NODE ||
	    root->data.mapping.pairs.top - root->data.mapping.pairs.start != 1)
		goto free_doc;
	map = yaml_document_get_node(&doc, root->data.mapping.pairs.start->key);
	if (map->type != YAML_SCALAR_NODE ||
	    strcmp((const char *)map->data.scalar.value, "agent"))
		goto free_doc;
	map = yaml_document_get_node(&doc, root->data.mapping.pairs.start->value);
	if (map->type != YAML_MAPPING_NODE)
		goto free_doc;
	enabled = yaml_field(&doc, map, "enabled");
	if (!enabled || (strcmp(enabled, "true") && strcmp(enabled, "false")))
		goto free_doc;
	if (!strcmp(enabled, "false")) {
		result = 0;
		goto free_doc;
	}
	url = yaml_field(&doc, map, "url");
	model = yaml_field(&doc, map, "model");
	policy = yaml_field(&doc, map, "cache_policy");
	key = yaml_field(&doc, map, "api_key_env");
	if (policy && strcmp(policy, "default"))
		goto free_doc;
	if (!key || !strcmp(key, "null"))
		key = "E2FS_AGENT_API_KEY";
	if (strncmp(key, "sk-", 3))
		key = getenv(key);

	if (!url || strncmp(url, "https://", 8) || !url[8] ||
	    strpbrk(url, " \t\r\n?#") ||
	    !model || !*model || !strcmp(model, "null") ||
	    !key || !*key || strpbrk(key, " \t\r\n"))
		goto free_doc;
	config->url = strdup(url);
	config->model = strdup(model);
	config->key = strdup(key);
	if (!config->url || !config->model || !config->key) {
		agent_config_free(config);
		goto free_doc;
	}
	config->enabled = true;
	result = 0;

free_doc:
	yaml_document_delete(&doc);
free_parser:
	yaml_parser_delete(&parser);
close_file:
	fclose(file);
	return result;
}
