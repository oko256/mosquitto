/*
 * Validates payload against JSON schemas.
 *
 * Use in config with:
 *
 *   plugin /path/to/mosquitto_json_validation.so
 *
 * Note that this only works on Mosquitto 2.0 or later.
 */

#include <cstdio>
#include <cstring>
#include <unordered_map>

#include "mosquitto.h"
#include "mqtt_protocol.h"

#include <sourcemeta/blaze/evaluator.h>
#include <sourcemeta/blaze/compiler.h>
#include <sourcemeta/core/json.h>
#include <sourcemeta/core/jsonschema.h>

#define UNUSED(A) (void)(A)
#define JSON_VALIDATION_MAX_TOPIC_PREFIXES 16
#define JSON_VALIDATION_MAX_SCHEMA_PATHS 16

static mosquitto_plugin_id_t *mosq_pid = NULL;
static char *topic_prefixes[JSON_VALIDATION_MAX_TOPIC_PREFIXES] = {NULL};
static size_t num_topic_prefixes = 0;
static char *schema_paths[JSON_VALIDATION_MAX_SCHEMA_PATHS] = {NULL};
static size_t num_schema_paths = 0;
// Maps content-type value to compiled schema
static std::unordered_map<std::string, const sourcemeta::blaze::Template> compiled_schemas;
// Reusable evaluator
static sourcemeta::blaze::Evaluator evaluator;

static int callback_message(int event, void *event_data, void *userdata)
{
	struct mosquitto_evt_message *ed = (struct mosquitto_evt_message *)event_data;

	/* Do not validate reserved topics. */
	if(ed->topic[0] == '$'){
		return MOSQ_ERR_SUCCESS;
	}

	/* If even one topic prefix is set, then validation only happens on topics that match the prefixes.
	 * Otherwise all topics (except reserved ones) are validated. */
	bool do_validation = false;
	if(num_topic_prefixes == 0){
		do_validation = true;
	}
	for(size_t i=0; i<num_topic_prefixes; ++i){
		if(!topic_prefixes[i]){
			continue;
		}
		size_t prefix_len = strlen(topic_prefixes[i]);
		if(strncmp(ed->topic, topic_prefixes[i], prefix_len) == 0){
			do_validation = true;
			break;
		}
	}
	if(!do_validation){
		return MOSQ_ERR_SUCCESS;
	}

	char *content_type = NULL;
	const mosquitto_property *prop = mosquitto_property_read_string(ed->properties, MQTT_PROP_CONTENT_TYPE, &content_type, false);
	if(!prop){
		mosquitto_log_printf(MOSQ_LOG_NOTICE,
			"json-validation denied message: missing content-type (from %s, topic %s)",
			mosquitto_client_id(ed->client), ed->topic);
		return MOSQ_ERR_INVAL;
	}

	auto schema_it = compiled_schemas.find(content_type);
	if(schema_it == compiled_schemas.end()){
		mosquitto_log_printf(MOSQ_LOG_NOTICE,
			"json-validation denied message: no schema for content-type '%s' (from %s, topic %s)",
			content_type, mosquitto_client_id(ed->client), ed->topic);
		if(content_type){
			mosquitto_free(content_type);
			content_type = NULL;
		}
		return MOSQ_ERR_INVAL;
	}

	try {
		const std::string payload_str{
			reinterpret_cast<const char *>(ed->payload),
			static_cast<size_t>(ed->payloadlen)
		};
		const sourcemeta::core::JSON instance{sourcemeta::core::parse_json(payload_str)};

		const auto valid = evaluator.validate(schema_it->second, instance);

		if(!valid){
			mosquitto_log_printf(MOSQ_LOG_NOTICE,
				"json-validation denied message: payload does not conform to schema for content-type '%s' (from %s, topic %s)",
				content_type, mosquitto_client_id(ed->client), ed->topic);
			if(content_type){
				mosquitto_free(content_type);
				content_type = NULL;
			}
			return MOSQ_ERR_INVAL;
		}
	} catch (const std::exception &e) {
		mosquitto_log_printf(MOSQ_LOG_NOTICE,
			"json-validation denied message: exception during payload validation for content-type '%s': %s (from %s, topic %s)",
			content_type, e.what(), mosquitto_client_id(ed->client), ed->topic);
		if(content_type){
			mosquitto_free(content_type);
			content_type = NULL;
		}
		return MOSQ_ERR_INVAL;
	}

	if(content_type){
		mosquitto_free(content_type);
		content_type = NULL;
	}

	return MOSQ_ERR_SUCCESS;
}

static int compile_json_schemas()
{
	for(size_t i=0; i<num_schema_paths; ++i){
		if(schema_paths[i]){
			const std::filesystem::path schema_path(schema_paths[i]);
			for(const auto &entry : std::filesystem::directory_iterator(schema_path)){
				if(entry.is_regular_file()){
					try {
						const auto content_type = entry.path().stem().string();
						mosquitto_log_printf(MOSQ_LOG_INFO, "json-validation compiling schema: '%s' from %s", content_type.c_str(), entry.path().c_str());
						const auto schema{sourcemeta::core::read_json(entry.path())};
						compiled_schemas.emplace(content_type, sourcemeta::blaze::compile(
								schema,
								sourcemeta::core::schema_walker,
								sourcemeta::core::schema_resolver,
								sourcemeta::blaze::default_schema_compiler,
								sourcemeta::blaze::Mode::FastValidation));
					} catch (const std::exception &e) {
						mosquitto_log_printf(MOSQ_LOG_ERR, "Error: json-validation compilation failed: %s", entry.path().c_str());
						return EXIT_FAILURE;
					}
				}
			}
		}
	}
	if(compiled_schemas.empty()){
		mosquitto_log_printf(MOSQ_LOG_ERR, "Error: json-validation found no schemas.");
		return EXIT_FAILURE;
	}
	return EXIT_SUCCESS;
}

extern "C" int mosquitto_plugin_version(int supported_version_count, const int *supported_versions)
{
	int i;

	for(i=0; i<supported_version_count; i++){
		if(supported_versions[i] == 5){
			return 5;
		}
	}
	return -1;
}

extern "C" int mosquitto_plugin_init(mosquitto_plugin_id_t *identifier, void **user_data, struct mosquitto_opt *opts, int opt_count)
{
	UNUSED(user_data);

	mosq_pid = identifier;
	int rc = MOSQ_ERR_UNKNOWN;

	for(int i=0; i<opt_count; ++i){
		if(strcasecmp(opts[i].key, "topic_prefix") == 0){
			if(num_topic_prefixes >= JSON_VALIDATION_MAX_TOPIC_PREFIXES){
				mosquitto_log_printf(MOSQ_LOG_ERR, "Error: Too many json-validation topic prefixes.");
				rc = MOSQ_ERR_NOMEM;
				goto error;
			}
			topic_prefixes[num_topic_prefixes] = mosquitto_strdup(opts[i].value);
			if(!topic_prefixes[num_topic_prefixes]){
				mosquitto_log_printf(MOSQ_LOG_ERR, "Error: Out of memory.");
				rc = MOSQ_ERR_NOMEM;
				goto error;
			}
			mosquitto_log_printf(MOSQ_LOG_INFO, "json-validation enabled for topic prefix: %s",
				topic_prefixes[num_topic_prefixes]);
			num_topic_prefixes++;
		} else if(strcasecmp(opts[i].key, "schema_path") == 0){
			if(num_schema_paths >= JSON_VALIDATION_MAX_SCHEMA_PATHS){
				mosquitto_log_printf(MOSQ_LOG_ERR, "Error: Too many json-validation schema paths.");
				rc = MOSQ_ERR_NOMEM;
				goto error;
			}
			schema_paths[num_schema_paths] = mosquitto_strdup(opts[i].value);
			if(!schema_paths[num_schema_paths]){
				mosquitto_log_printf(MOSQ_LOG_ERR, "Error: Out of memory.");
				rc = MOSQ_ERR_NOMEM;
				goto error;
			}
			mosquitto_log_printf(MOSQ_LOG_INFO, "json-validation enabled for schema path: %s",
				schema_paths[num_schema_paths]);
			num_schema_paths++;
		}
	}

	if(num_topic_prefixes == 0){
		mosquitto_log_printf(MOSQ_LOG_INFO, "json-validation enabled for all topics.");
	}
	if(num_schema_paths == 0){
		mosquitto_log_printf(MOSQ_LOG_ERR, "Error: json-validation has no schema paths configured.");
		rc = MOSQ_ERR_NOMEM;
		goto error;
	}

	if (compile_json_schemas() != EXIT_SUCCESS){
		mosquitto_log_printf(MOSQ_LOG_ERR, "Error: json-validation failed to compile schemas.");
		rc = MOSQ_ERR_NOMEM;
		goto error;
	}

	return mosquitto_callback_register(mosq_pid, MOSQ_EVT_MESSAGE, callback_message, NULL, NULL);
error:
	for(size_t i=0; i<num_topic_prefixes; ++i){
		if(topic_prefixes[i]){
			mosquitto_free(topic_prefixes[i]);
			topic_prefixes[i] = NULL;
		}
	}
	for(size_t i=0; i<num_schema_paths; ++i){
		if(schema_paths[i]){
			mosquitto_free(schema_paths[i]);
			schema_paths[i] = NULL;
		}
	}
	return rc;
}

extern "C" int mosquitto_plugin_cleanup(void *user_data, struct mosquitto_opt *opts, int opt_count)
{
	UNUSED(user_data);
	UNUSED(opts);
	UNUSED(opt_count);

	for(size_t i=0; i<num_topic_prefixes; ++i){
		if(topic_prefixes[i]){
			mosquitto_free(topic_prefixes[i]);
			topic_prefixes[i] = NULL;
		}
	}
	for(size_t i=0; i<num_schema_paths; ++i){
		if(schema_paths[i]){
			mosquitto_free(schema_paths[i]);
			schema_paths[i] = NULL;
		}
	}

	return mosquitto_callback_unregister(mosq_pid, MOSQ_EVT_MESSAGE, callback_message, NULL);
}
