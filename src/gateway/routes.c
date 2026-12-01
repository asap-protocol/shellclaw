/**
 * @file routes.c
 * @brief REST route handlers and dispatch for the gateway HTTP API.
 */
#define _POSIX_C_SOURCE 200809L

#include "gateway/routes.h"
#include "gateway/routes_hardware.h"
#include "gateway/routes_webchat.h"
#include "gateway/http.h"
#include "gateway/auth.h"
#include "gateway/asap_http_body.h"
#include "gateway/rate_limit.h"
#include "channels/channel.h"
#include "asap/manifest.h"
#include "asap/manifest_keys.h"
#include "asap/envelope.h"
#include "asap/server.h"
#include "asap/log.h"
#include "core/agent.h"
#include "core/bootstrap.h"
#include "core/dispatch.h"
#include "core/config.h"
#include "core/config_patch.h"
#include "core/memory.h"
#include "core/reload.h"
#include "core/skill.h"
#include "providers/provider.h"
#include "tools/context.h"
#include "tools/cron.h"
#include "cJSON.h"
#include <libwebsockets.h>
#include <fcntl.h>
#include <libgen.h>
#include <limits.h>
#include <sys/stat.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

static void json_response(char *buf, size_t size, int *status, const char *json)
{
	if (!buf || size == 0 || !status) return;
	*status = 200;
	size_t len = strlen(json);
	if (len >= size) len = size - 1;
	memcpy(buf, json, len);
	buf[len] = '\0';
}

/** Print @p obj to @p buf via json_response; returns 0 on success, -1 on OOM/print failure. */
int json_print_to_buf(cJSON *obj, char *buf, size_t size, int *status)
{
	char *s;
	if (!obj) {
		json_error(buf, size, status, 500, "Internal error");
		return -1;
	}
	s = cJSON_PrintUnformatted(obj);
	if (!s) {
		json_error(buf, size, status, 500, "Internal error");
		return -1;
	}
	json_response(buf, size, status, s);
	free(s);
	return 0;
}

#define MEMORY_API_LIMIT_DEFAULT 20
#define MEMORY_API_LIMIT_MAX 100

static int parse_memory_limit_arg(const char *raw)
{
	char *end = NULL;
	long val;
	if (!raw || !raw[0]) return MEMORY_API_LIMIT_DEFAULT;
	val = strtol(raw, &end, 10);
	if (end == raw || (end && *end != '\0')) return MEMORY_API_LIMIT_DEFAULT;
	if (val < 1) return 1;
	if (val > MEMORY_API_LIMIT_MAX) return MEMORY_API_LIMIT_MAX;
	return (int)val;
}

void json_error(char *buf, size_t size, int *status, int code, const char *msg)
{
	if (!buf || size == 0 || !status) return;
	*status = code;
	cJSON *obj = cJSON_CreateObject();
	if (obj) {
		cJSON_AddItemToObject(obj, "error", cJSON_CreateString(msg));
		char *s = cJSON_PrintUnformatted(obj);
		cJSON_Delete(obj);
		if (s) {
			size_t len = strlen(s);
			if (len >= size) len = size - 1;
			memcpy(buf, s, len);
			buf[len] = '\0';
			free(s);
		}
	}
}

static double gateway_uptime_seconds(const http_server_ctx_t *ctx)
{
	struct timespec now;
	if (!ctx || clock_gettime(CLOCK_MONOTONIC, &now) != 0)
		return 0.0;
	return (double)(now.tv_sec - ctx->started_at.tv_sec) +
	       (double)(now.tv_nsec - ctx->started_at.tv_nsec) / 1e9;
}

static void handle_health(http_server_ctx_t *ctx, char *buf, size_t size, int *status)
{
	long uptime = (long)gateway_uptime_seconds(ctx);
	cJSON *obj = cJSON_CreateObject();
	if (!obj) { json_error(buf, size, status, 500, "Internal error"); return; }
	cJSON_AddItemToObject(obj, "status", cJSON_CreateString("ok"));
	cJSON_AddItemToObject(obj, "uptime", cJSON_CreateNumber((double)uptime));
	cJSON_AddItemToObject(obj, "version", cJSON_CreateString(GATEWAY_VERSION));
	char *s = cJSON_PrintUnformatted(obj);
	cJSON_Delete(obj);
	if (s) {
		json_response(buf, size, status, s);
		free(s);
	} else {
		json_error(buf, size, status, 500, "Internal error");
	}
}

static void handle_pair(http_server_ctx_t *ctx, struct lws *wsi, const char *body, size_t body_len,
                        char *buf, size_t size, int *status)
{
	char code[16] = {0};
	if (!ctx || !ctx->auth) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	if (body_len > 0 && body) {
		cJSON *root = cJSON_ParseWithLength(body, body_len);
		if (root) {
			cJSON *c = cJSON_GetObjectItem(root, "code");
			if (cJSON_IsString(c) && c->valuestring) {
				strncpy(code, c->valuestring, sizeof(code) - 1);
			}
			c = cJSON_GetObjectItem(root, "pairing_code");
			if (!code[0] && cJSON_IsString(c) && c->valuestring)
				strncpy(code, c->valuestring, sizeof(code) - 1);
			cJSON_Delete(root);
		}
	}
	if (!code[0]) {
		int n = lws_hdr_custom_copy(wsi, code, sizeof(code), "X-Pairing-Code", 14);
		(void)n;
	}
	if (!code[0] && getenv("SHELLCLAW_TEST_MODE")) {
		const char *home = getenv("HOME");
		if (home && home[0] != '\0') {
			char path[512];
			FILE *tf;
			snprintf(path, sizeof(path), "%s/.shellclaw/test_pairing_code", home);
			tf = fopen(path, "r");
			if (tf) {
				if (fscanf(tf, "%6[0-9]", code) != 1)
					code[0] = '\0';
				fclose(tf);
			}
		}
	}
	char token[64] = {0};
	if (auth_pair(ctx->auth, code, token, sizeof(token)) != 0) {
		json_error(buf, size, status, 400, "Invalid pairing code");
		return;
	}
	cJSON *obj = cJSON_CreateObject();
	if (!obj) { json_error(buf, size, status, 500, "Internal error"); return; }
	cJSON_AddItemToObject(obj, "token", cJSON_CreateString(token));
	char *s = cJSON_PrintUnformatted(obj);
	cJSON_Delete(obj);
	if (s) {
		*status = 200;
		json_response(buf, size, status, s);
		free(s);
	} else {
		json_error(buf, size, status, 500, "Internal error");
	}
}

static void handle_config_get(const config_t *cfg, char *buf, size_t size, int *status)
{
	cJSON *obj = cJSON_CreateObject();
	if (!obj) { json_error(buf, size, status, 500, "Internal error"); return; }
	cJSON_AddItemToObject(obj, "model", cJSON_CreateString(config_agent_model(cfg) ?: ""));
	cJSON_AddItemToObject(obj, "max_tokens", cJSON_CreateNumber(config_agent_max_tokens(cfg)));
	cJSON_AddItemToObject(obj, "temperature", cJSON_CreateNumber(config_agent_temperature(cfg)));
	cJSON_AddItemToObject(obj, "gateway_host", cJSON_CreateString(config_gateway_host(cfg) ?: ""));
	cJSON_AddItemToObject(obj, "gateway_port", cJSON_CreateNumber(config_gateway_port(cfg)));
	char *s = cJSON_PrintUnformatted(obj);
	cJSON_Delete(obj);
	if (s) {
		json_response(buf, size, status, s);
		free(s);
	} else {
		json_error(buf, size, status, 500, "Internal error");
	}
}

static int body_is_json_object(const char *body, size_t body_len)
{
	size_t i;
	for (i = 0; i < body_len; i++) {
		unsigned char c = (unsigned char)body[i];
		if (c == ' ' || c == '\t' || c == '\r' || c == '\n')
			continue;
		return c == '{';
	}
	return 0;
}

static int config_put_patch_json(http_server_ctx_t *ctx, const char *body, size_t body_len,
                                 char **out_toml, size_t *out_len, char *buf, size_t size,
                                 int *status)
{
	char *json_nul;
	char errbuf[256] = {0};
	json_nul = malloc(body_len + 1);
	if (!json_nul) {
		json_error(buf, size, status, 500, "Out of memory");
		return -1;
	}
	memcpy(json_nul, body, body_len);
	json_nul[body_len] = '\0';
	if (config_patch_dashboard_json(ctx->config_path, json_nul, out_toml, out_len, errbuf,
	                                sizeof(errbuf)) != 0) {
		free(json_nul);
		json_error(buf, size, status, 400, errbuf[0] ? errbuf : "Invalid config patch");
		return -1;
	}
	free(json_nul);
	return 0;
}

static int write_all_fd(int fd, const char *buf, size_t len)
{
	size_t off = 0;
	while (off < len) {
		ssize_t n = write(fd, buf + off, len - off);
		if (n <= 0)
			return -1;
		off += (size_t)n;
	}
	return 0;
}

static void discard_cfg_tmp(int fd, const char *path)
{
	if (fd >= 0)
		close(fd);
	if (path)
		unlink(path);
}

/* Unique temp so a planted config.toml.tmp symlink is not the sidecar. Caller renames. */
static int write_config_temp(const char *path, const char *content, size_t len,
                             char *tmp_out, size_t tmp_cap)
{
	char path_copy[PATH_MAX];
	char *dir;
	int fd;
	int n;

	if (!path || !content || !tmp_out || tmp_cap == 0)
		return -1;
	if (snprintf(path_copy, sizeof(path_copy), "%s", path) >= (int)sizeof(path_copy))
		return -1;
	dir = dirname(path_copy);
	if (!dir || dir[0] == '\0')
		return -1;
	n = snprintf(tmp_out, tmp_cap, "%s/.sc-cfg-XXXXXX", dir);
	if (n < 0 || (size_t)n >= tmp_cap)
		return -1;
	fd = mkstemp(tmp_out);
	if (fd < 0)
		return -1;
	(void)fcntl(fd, F_SETFD, FD_CLOEXEC);
	if (fchmod(fd, 0600) != 0 || write_all_fd(fd, content, len) != 0 || fsync(fd) != 0) {
		discard_cfg_tmp(fd, tmp_out);
		return -1;
	}
	if (close(fd) != 0) {
		discard_cfg_tmp(-1, tmp_out);
		return -1;
	}
	return 0;
}

static void handle_config_put(http_server_ctx_t *ctx, const char *body, size_t body_len,
                              char *buf, size_t size, int *status)
{
	char *patched_body = NULL;
	size_t patched_len = 0;
	char errbuf[256] = {0};
	const char *write_body = body;
	size_t write_len = body_len;
	char tmp_path[PATH_MAX];
	config_t *cfg = NULL;
	if (!ctx->config_path || !body || body_len == 0) {
		json_error(buf, size, status, 400, "Bad request");
		return;
	}
	if (body_len > CONFIG_BODY_MAX) {
		json_error(buf, size, status, 400, "Config too large");
		return;
	}
	if (body_is_json_object(body, body_len)) {
		if (config_put_patch_json(ctx, body, body_len, &patched_body, &patched_len, buf, size,
		                          status) != 0)
			return;
		write_body = patched_body;
		write_len = patched_len;
	}
	if (write_config_temp(ctx->config_path, write_body, write_len, tmp_path, sizeof(tmp_path)) != 0) {
		free(patched_body);
		json_error(buf, size, status, 500, "Failed to write config");
		return;
	}
	if (config_load(tmp_path, &cfg, errbuf, sizeof(errbuf)) != 0) {
		unlink(tmp_path);
		free(patched_body);
		json_error(buf, size, status, 400, errbuf[0] ? errbuf : "Invalid TOML");
		return;
	}
	config_free(cfg);
	if (rename(tmp_path, ctx->config_path) != 0) {
		unlink(tmp_path);
		free(patched_body);
		json_error(buf, size, status, 500, "Failed to save config");
		return;
	}
	free(patched_body);
	/* Dashboard/TOML save: swap live cfg now instead of waiting for SIGHUP.
	 * agent_lock matches the SIGHUP path in main_loop so the two threads cannot
	 * enqueue the same pointer. The gateway pointer is published before unlock. */
	{
		config_t *live_cfg = bootstrap_get_cfg();
		int reload_rc;
		if (!live_cfg) {
			json_error(buf, size, status, 500, "Config saved but live reload failed");
			return;
		}
		agent_lock();
		reload_rc = try_config_reload(&live_cfg);
		/* test_reload rebuilds reload.o without SHELLCLAW_GATEWAY, so the
		 * publish inside try_config_reload may be compiled out of this binary. */
		if (reload_rc == 0)
			http_set_live_config(bootstrap_get_cfg());
		agent_unlock();
		if (reload_rc != 0) {
			json_error(buf, size, status, 500, "Config saved but live reload failed");
			return;
		}
	}
	*status = 200;
	json_response(buf, size, status, "{\"ok\":true}");
}

static void handle_skills_list(const config_t *cfg, char *buf, size_t size, int *status)
{
	char *names[64];
	int n = skill_list_names(cfg, names, 64);
	cJSON *arr = cJSON_CreateArray();
	if (!arr) { json_error(buf, size, status, 500, "Internal error"); return; }
	for (int i = 0; i < n; i++) {
		cJSON_AddItemToArray(arr, cJSON_CreateString(names[i]));
		free(names[i]);
	}
	char *s = cJSON_PrintUnformatted(arr);
	cJSON_Delete(arr);
	if (s) {
		json_response(buf, size, status, s);
		free(s);
	} else {
		json_error(buf, size, status, 500, "Internal error");
	}
}

#define SKILL_CONTENT_MAX 32768
#define MEMORY_RESULTS_MAX 16384

static void skill_too_large(char *buf, size_t size, int *status, const char *name,
                           const char *limit_desc)
{
	char msg[256];
	int n;

	n = snprintf(msg, sizeof(msg), "skill \"%s\" exceeds %s",
	             name ? name : "", limit_desc ? limit_desc : "edit buffer");
	if (n < 0 || (size_t)n >= sizeof(msg))
		json_error(buf, size, status, 413, "skill exceeds edit buffer");
	else
		json_error(buf, size, status, 413, msg);
}

static void skill_get_send(const char *name, const char *content, char *buf, size_t size,
                          int *status)
{
	cJSON *obj;
	char *printed;
	obj = cJSON_CreateObject();
	if (!obj) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	cJSON_AddItemToObject(obj, "name", cJSON_CreateString(name));
	cJSON_AddItemToObject(obj, "content", cJSON_CreateString(content));
	printed = cJSON_PrintUnformatted(obj);
	cJSON_Delete(obj);
	if (!printed) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	/* A cut-off 200 body parses as empty in the dashboard and Save wipes the file. */
	if (strlen(printed) >= size) {
		char limit_desc[64];
		free(printed);
		snprintf(limit_desc, sizeof(limit_desc), "%zu byte response buffer", size);
		skill_too_large(buf, size, status, name, limit_desc);
		return;
	}
	json_response(buf, size, status, printed);
	free(printed);
}

static void handle_skill_get(const config_t *cfg, const char *name, char *buf, size_t size, int *status)
{
	char *content;
	int rc;

	content = malloc(SKILL_CONTENT_MAX);
	if (!content) {
		json_error(buf, size, status, 500, "Out of memory");
		return;
	}
	rc = skill_get_content(cfg, name, content, SKILL_CONTENT_MAX);
	if (rc != 0) {
		free(content);
		if (rc == -2) {
			char limit_desc[64];
			snprintf(limit_desc, sizeof(limit_desc), "%d byte edit buffer",
			         SKILL_CONTENT_MAX - 1);
			skill_too_large(buf, size, status, name, limit_desc);
		} else {
			json_error(buf, size, status, 404, "Skill not found");
		}
		return;
	}
	skill_get_send(name, content, buf, size, status);
	free(content);
}

static void handle_skill_create(const config_t *cfg, const char *body, size_t body_len,
                               char *buf, size_t size, int *status)
{
	cJSON *root = body ? cJSON_ParseWithLength(body, body_len) : NULL;
	if (!root) { json_error(buf, size, status, 400, "Invalid JSON"); return; }
	cJSON *name = cJSON_GetObjectItem(root, "name");
	cJSON *content = cJSON_GetObjectItem(root, "content");
	if (!cJSON_IsString(name) || !cJSON_IsString(content)) {
		cJSON_Delete(root);
		json_error(buf, size, status, 400, "name and content required");
		return;
	}
	int ret = skill_create(cfg, name->valuestring, content->valuestring);
	cJSON_Delete(root);
	if (ret != 0) {
		json_error(buf, size, status, 500, "Failed to create skill");
		return;
	}
	json_response(buf, size, status, "{\"ok\":true}");
	*status = 201;
}

static void handle_skill_update(const config_t *cfg, const char *name, const char *body, size_t body_len,
                                char *buf, size_t size, int *status)
{
	cJSON *root = body ? cJSON_ParseWithLength(body, body_len) : NULL;
	if (!root) { json_error(buf, size, status, 400, "Invalid JSON"); return; }
	cJSON *content = cJSON_GetObjectItem(root, "content");
	if (!cJSON_IsString(content)) {
		cJSON_Delete(root);
		json_error(buf, size, status, 400, "content required");
		return;
	}
	int ret = skill_update(cfg, name, content->valuestring);
	cJSON_Delete(root);
	if (ret != 0) {
		json_error(buf, size, status, 500, "Failed to update skill");
		return;
	}
	*status = 200;
	json_response(buf, size, status, "{\"ok\":true}");
}

static void handle_skill_delete(const config_t *cfg, const char *name,
                                char *buf, size_t size, int *status)
{
	if (skill_delete(cfg, name) != 0) {
		json_error(buf, size, status, 404, "Skill not found");
		return;
	}
	*status = 200;
	json_response(buf, size, status, "{\"ok\":true}");
}

static void handle_memory_get(const char *query, int limit, char *buf, size_t size, int *status)
{
	char *results = malloc(MEMORY_RESULTS_MAX);
	int recall_rc;
	if (!results) { json_error(buf, size, status, 500, "Out of memory"); return; }
	agent_lock();
	recall_rc = memory_recall(query ? query : "", results, MEMORY_RESULTS_MAX,
				   limit > 0 ? limit : 20);
	agent_unlock();
	if (recall_rc != 0) {
		free(results);
		json_error(buf, size, status, 500, "Memory recall failed");
		return;
	}
	cJSON *obj = cJSON_CreateObject();
	if (!obj) { free(results); json_error(buf, size, status, 500, "Internal error"); return; }
	cJSON_AddItemToObject(obj, "results", cJSON_CreateString(results));
	free(results);
	char *s = cJSON_PrintUnformatted(obj);
	cJSON_Delete(obj);
	if (s) {
		json_response(buf, size, status, s);
		free(s);
	} else {
		json_error(buf, size, status, 500, "Internal error");
	}
}

static int is_device_session(const char *id)
{
	return strncmp(id, WEBCHAT_DEVICE_PREFIX, sizeof(WEBCHAT_DEVICE_PREFIX) - 1) == 0;
}

static int can_access_session(const char *id, const char *device_session)
{
	return !is_device_session(id) || strcmp(id, device_session) == 0;
}

static void handle_sessions_list(const char *device_session, char *buf, size_t size, int *status)
{
	char *ids[64];
	int n;
	agent_lock();
	n = session_list(ids, 64);
	agent_unlock();
	cJSON *arr = cJSON_CreateArray();
	if (!arr) { json_error(buf, size, status, 500, "Internal error"); return; }
	int listed_device = 0;
	for (int i = 0; i < n; i++) {
		if (can_access_session(ids[i], device_session))
			cJSON_AddItemToArray(arr, cJSON_CreateString(ids[i]));
		if (strcmp(ids[i], device_session) == 0)
			listed_device = 1;
		free(ids[i]);
	}
	if (!listed_device && device_session[0] && webchat_store_has_history(device_session) == 1)
		cJSON_AddItemToArray(arr, cJSON_CreateString(device_session));
	char *s = cJSON_PrintUnformatted(arr);
	cJSON_Delete(arr);
	if (s) {
		json_response(buf, size, status, s);
		free(s);
	} else {
		json_error(buf, size, status, 500, "Internal error");
	}
}

static void handle_session_delete(const char *id, char *buf, size_t size, int *status)
{
	if (is_device_session(id)) {
		agent_lock();
		int rc = webchat_store_delete(id);
		agent_unlock();
		if (rc == WEBCHAT_DELETE_BUSY) {
			json_error(buf, size, status, 409, "Wait for the current message before you delete this conversation");
			return;
		}
		if (rc != 0) {
			int code = rc == WEBCHAT_DELETE_NOT_FOUND ? 404 : 500;
			json_error(buf, size, status, code, code == 404 ? "Session not found" : "Cannot delete the conversation");
			return;
		}
	} else if (dispatch_delete_session(id) != 0) {
		json_error(buf, size, status, 404, "Session not found");
		return;
	}
	*status = 200;
	json_response(buf, size, status, "{\"ok\":true}");
}

enum { CRON_LEGACY_LIMIT = 64, CRON_PAGE_SIZE = 16 };

/* The opaque key also identifies jobs that older gateways stored with an incomplete UTF-8 ID. */
static void cron_encode_key(const char *id, char out[256])
{
	static const char hex[] = "0123456789abcdef";
	*out++ = '~';
	for (const unsigned char *p = (const unsigned char *)id; *p; p++) {
		*out++ = hex[*p >> 4];
		*out++ = hex[*p & 15];
	}
	*out = 0;
}

static int cron_decode_key(const char *key, char id[128])
{
	static const char hex[] = "0123456789abcdef";
	size_t n = strlen(key);
	if (key[0] != '~' || n < 3 || n > 255 || n % 2 == 0) return -1;
	for (size_t i = 1; i < n; i += 2) {
		const char *hi = strchr(hex, key[i]), *lo = strchr(hex, key[i + 1]);
		if (!hi || !lo) return -1;
		*id = (char)((hi - hex) * 16 + (lo - hex));
		if (!*id++) return -1;
	}
	*id = 0;
	return 0;
}

static int cron_id_is_utf8(const char *id)
{
	const unsigned char *p = (const unsigned char *)id;
	while (*p) {
		unsigned char lead = *p++;
		if (lead < 0x80) continue;
		if (lead < 0xc2 || lead > 0xf4) return 0;
		unsigned count = lead < 0xe0 ? 1 : (lead < 0xf0 ? 2 : 3);
		if ((lead == 0xe0 && *p < 0xa0) || (lead == 0xed && *p >= 0xa0) ||
		    (lead == 0xf0 && *p < 0x90) || (lead == 0xf4 && *p >= 0x90)) return 0;
		while (count--) {
			if ((*p & 0xc0) != 0x80) return 0;
			p++;
		}
	}
	return 1;
}

static cJSON *cron_list_item(const cron_job_row_t *row, const char *delivery_state)
{
	cJSON *obj = cJSON_CreateObject();
	char key[256];
	cron_encode_key(row->id, key);
	if (obj && cJSON_AddStringToObject(obj, "id", cron_id_is_utf8(row->id) ? row->id : key) &&
	    (!delivery_state || cJSON_AddStringToObject(obj, "key", key)) &&
	    cJSON_AddStringToObject(obj, delivery_state ? "schedule_preview" : "schedule", row->schedule) &&
	    cJSON_AddStringToObject(obj, delivery_state ? "message_preview" : "message", row->message) &&
	    cJSON_AddStringToObject(obj, "channel", row->channel) &&
	    cJSON_AddStringToObject(obj, "recipient", row->recipient) &&
	    cJSON_AddNumberToObject(obj, "next_run", (double)row->next_run) &&
	    cJSON_AddBoolToObject(obj, "enabled", row->enabled) &&
	    (!delivery_state || cJSON_AddStringToObject(obj, "delivery_status", delivery_state)))
		return obj;
	cJSON_Delete(obj);
	return NULL;
}

static void handle_cron_list(const char *after, char *buf, size_t size, int *status)
{
	int limit = after ? CRON_PAGE_SIZE : CRON_LEGACY_LIMIT;
	cron_job_row_t *rows = calloc((size_t)limit + 1, sizeof(*rows));
	cJSON *root = NULL, *jobs;
	char *serialized = NULL;
	int n = 0;
	const char *states[CRON_PAGE_SIZE];
	if (!rows) goto fail;
	agent_lock();
	n = after ? cron_job_list_previews(after, rows, limit + 1) : cron_job_list(rows, limit + 1);
	if (after)
		for (int i = 0; i < n && i < limit; i++)
			states[i] = cron_job_delivery_state(&rows[i]);
	agent_unlock();
	if (n < 0) goto fail;
	if (!after && n > limit) goto too_large;
	if (after) {
		char next[256];
		if (n > limit) cron_encode_key(rows[limit - 1].id, next);
		root = cJSON_CreateObject();
		jobs = root ? cJSON_AddArrayToObject(root, "jobs") : NULL;
		if (!jobs || !(n > limit ? cJSON_AddStringToObject(root, "next_after", next)
					 : cJSON_AddNullToObject(root, "next_after"))) goto fail;
	} else {
		root = jobs = cJSON_CreateArray();
		if (!jobs) goto fail;
	}
	for (int i = 0; i < n && i < limit; i++) {
		cJSON *item = cron_list_item(&rows[i], after ? states[i] : NULL);
		if (!item) goto fail;
		cJSON_AddItemToArray(jobs, item);
	}
	serialized = cJSON_PrintUnformatted(root);
	if (!serialized) goto fail;
	if (strlen(serialized) >= size) goto too_large;
	json_response(buf, size, status, serialized);
	goto done;
too_large:
	json_error(buf, size, status, 413, "Use /api/cron/page to read the jobs in pages.");
	goto done;
fail:
	json_error(buf, size, status, 500, "Cannot read the jobs.");
done:
	free(serialized);
	cJSON_Delete(root);
	for (int i = 0; i < n; i++) cron_job_row_free(&rows[i]);
	free(rows);
}

static void handle_cron_preview(const char *body, size_t body_len, char *buf, size_t size, int *status)
{
	cJSON *root = body ? cJSON_ParseWithLength(body, body_len) : NULL;
	const char *schedule = cJSON_GetStringValue(cJSON_GetObjectItem(root, "schedule"));
	long long next;
	if (!schedule || cron_parse_next_run(schedule, (long long)time(NULL), &next) != 0) {
		json_error(buf, size, status, 400, "Invalid schedule or no match in the search period.");
	} else {
		snprintf(buf, size, "{\"next_run\":%lld}", next);
		*status = 200;
	}
	cJSON_Delete(root);
}

static void handle_cron_create(const char *body, size_t body_len, char *buf, size_t size, int *status)
{
	cJSON *root = body ? cJSON_ParseWithLength(body, body_len) : NULL;
	if (!root) { json_error(buf, size, status, 400, "Invalid JSON"); return; }
	cJSON *schedule = cJSON_GetObjectItem(root, "schedule");
	cJSON *message = cJSON_GetObjectItem(root, "message");
	if (!cJSON_IsString(schedule) || !cJSON_IsString(message)) {
		cJSON_Delete(root);
		json_error(buf, size, status, 400, "schedule and message required");
		return;
	}
	cJSON *id_node = cJSON_GetObjectItem(root, "id");
	cJSON *channel = cJSON_GetObjectItem(root, "channel");
	cJSON *recipient = cJSON_GetObjectItem(root, "recipient");
	char id[128];
	if (cJSON_IsString(id_node) && id_node->valuestring[0]) {
		if (strlen(id_node->valuestring) >= sizeof(id) || !cron_id_is_utf8(id_node->valuestring)) {
			cJSON_Delete(root);
			json_error(buf, size, status, 400, "Job IDs must use UTF-8 and fit in 127 bytes.");
			return;
		}
		memcpy(id, id_node->valuestring, strlen(id_node->valuestring) + 1);
	} else
		id[0] = '\0';
	const char *ch = (channel && cJSON_IsString(channel)) ? channel->valuestring : NULL;
	const char *rec = (recipient && cJSON_IsString(recipient)) ? recipient->valuestring : NULL;
	int ret;
	agent_lock();
	ret = cron_create_job(schedule->valuestring, message->valuestring, ch, rec, id, sizeof(id));
	agent_unlock();
	cJSON_Delete(root);
	if (ret != 0) {
		json_error(buf, size, status, 400, ret == CRON_INVALID_DESTINATION
			   ? "Invalid cron destination." : "Failed to create job");
		return;
	}
	cJSON *resp_obj = cJSON_CreateObject();
	if (!resp_obj) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	cJSON_AddBoolToObject(resp_obj, "ok", 1);
	cJSON_AddStringToObject(resp_obj, "id", id);
	if (json_print_to_buf(resp_obj, buf, size, status) == 0)
		*status = 201;
	cJSON_Delete(resp_obj);
}

static void handle_cron_delete(const char *id, char *buf, size_t size, int *status)
{
	int rc;
	agent_lock();
	rc = cron_job_delete(id);
	agent_unlock();
	if (rc != 0) {
		json_error(buf, size, status, 404, "Job not found");
		return;
	}
	*status = 200;
	json_response(buf, size, status, "{\"ok\":true}");
}

static void handle_cron_toggle(const char *id, char *buf, size_t size, int *status)
{
	int rc;
	agent_lock();
	rc = cron_toggle_job(id);
	agent_unlock();
	if (rc == CRON_INVALID_DESTINATION) {
		json_error(buf, size, status, 409, "Cannot resume a job with an invalid destination");
		return;
	}
	if (rc != 0) {
		json_error(buf, size, status, 404, "Job not found");
		return;
	}
	*status = 200;
	json_response(buf, size, status, "{\"ok\":true}");
}

static void write_asap_error(char *buf, size_t size, int *status, int http_code,
	cJSON *error, const asap_request_wire_t *wire)
{
	char *json = asap_jsonrpc_print_response(error, wire);
	cJSON_Delete(error);
	*status = http_code;
	if (json && strlen(json) < size)
		memcpy(buf, json, strlen(json) + 1);
	else
		snprintf(buf, size, "{\"jsonrpc\":\"2.0\",\"error\":{\"code\":-32603,"
			"\"message\":\"Cannot serialize response\"},\"id\":null}");
	free(json);
}

static void jsonrpc_error(char *buf, size_t size, int *status,
	int http_code, int rpc_code, const char *msg, const asap_request_wire_t *wire)
{
	write_asap_error(buf, size, status, http_code, asap_jsonrpc_error(rpc_code, msg, NULL), wire);
}

static void handle_asap_log_get(char *buf, size_t size, int *status)
{
	asap_log_entry_t entries[ASAP_LOG_RING_SIZE];
	int n;
	int i;
	cJSON *root;
	cJSON *arr;
	char *s;
	struct tm tm;
	char tsbuf[40];
	if (!buf || size == 0 || !status) return;
	n = asap_log_get_snapshot(entries, ASAP_LOG_RING_SIZE);
	root = cJSON_CreateObject();
	if (!root) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	arr = cJSON_CreateArray();
	if (!arr) {
		cJSON_Delete(root);
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	cJSON_AddItemToObject(root, "entries", arr);
	for (i = 0; i < n; i++) {
		cJSON *e = cJSON_CreateObject();
		if (!e) continue;
		gmtime_r(&entries[i].ts, &tm);
		strftime(tsbuf, sizeof tsbuf, "%Y-%m-%dT%H:%M:%SZ", &tm);
		cJSON_AddStringToObject(e, "timestamp", tsbuf);
		cJSON_AddStringToObject(e, "direction",
			entries[i].direction == ASAP_LOG_DIR_IN ? "in" : "out");
		cJSON_AddStringToObject(e, "payload_type", entries[i].payload_type);
		cJSON_AddStringToObject(e, "id", entries[i].id);
		if (entries[i].json_snippet[0])
			cJSON_AddStringToObject(e, "snippet", entries[i].json_snippet);
		cJSON_AddItemToArray(arr, e);
	}
	s = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (!s) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	json_response(buf, size, status, s);
	free(s);
}

/**
 * Bind the running process into an inbound ASAP ctx. handle_asap used to
 * set only cfg, so task.request always failed with "server missing cfg or
 * provider" and mcp.tool_call saw an empty tool table (#53).
 */
static void asap_ctx_bind_bootstrap(asap_server_ctx_t *asap_ctx, const config_t *http_cfg,
	agent_tool_t *flat_tools, size_t tools_cap)
{
	memset(asap_ctx, 0, sizeof *asap_ctx);
	asap_ctx->cfg = http_cfg ? http_cfg : bootstrap_get_cfg();
	asap_ctx->provider = bootstrap_get_provider();
	asap_ctx->tool_count = bootstrap_fill_agent_tools(flat_tools, tools_cap);
	asap_ctx->tools = flat_tools;
}

/**
 * Copy serialized JSON-RPC into the gateway HTTP buffer. Truncation
 * produced invalid JSON for callers (#61); reject instead.
 * Takes ownership of @p resp_json.
 * @return 0 if copied, -1 if rejected as too large.
 */
static int write_asap_jsonrpc(char *buf, size_t size, int *status, char *resp_json,
	const asap_request_wire_t *wire)
{
	size_t rlen;
	rlen = strlen(resp_json);
	if (rlen >= size) {
		char too_big[96];
		snprintf(too_big, sizeof too_big,
			"ASAP response length %zu exceeds gateway buffer %zu",
			rlen, size);
		free(resp_json);
		jsonrpc_error(buf, size, status, wire->sdk_wire ? 200 : 500, -32603, too_big, wire);
		return -1;
	}
	*status = 200;
	memcpy(buf, resp_json, rlen);
	buf[rlen] = '\0';
	free(resp_json);
	return 0;
}

static void handle_asap(http_server_ctx_t *ctx, struct lws *wsi, const char *client_ip,
	const char *body, size_t body_len, char *buf, size_t size, int *status)
{
	asap_envelope_t in;
	asap_envelope_t out;
	asap_server_ctx_t asap_ctx;
	asap_request_wire_t wire;
	cJSON *parse_err = NULL;
	char err_msg[256];
	char *snippet;
	int rc;
	if (rate_limit_asap(client_ip, time(NULL))) {
		jsonrpc_error(buf, size, status, 429, -32000, "rate limit exceeded", NULL);
		return;
	}
	char *decoded = NULL;
	size_t decoded_len;
	int decode_status = asap_http_body_decode(wsi, body, body_len, &decoded, &decoded_len);
	if (decode_status != 0) {
		const char *message = "Cannot decode request body";
		if (decode_status == 413)
			message = "Decoded request body too large";
		else if (decode_status == 415)
			message = "Unsupported Content-Encoding";
		jsonrpc_error(buf, size, status, decode_status,
			decode_status == 500 ? -32603 : -32700, message, NULL);
		return;
	}
	body = decoded ? decoded : body;
	asap_envelope_init(&in);
	if (!body || memchr(body, '\0', decoded_len)) {
		jsonrpc_error(buf, size, status, 400, -32700, "Parse error", NULL);
		free(decoded);
		return;
	}
	rc = asap_envelope_parse_request(body, &in, &parse_err, &wire);
	if (rc != 0) {
		write_asap_error(buf, size, status, wire.sdk_wire ? 200 : 400, parse_err, &wire);
		asap_envelope_clear(&in);
		free(decoded);
		return;
	}
	snippet = in.payload ? cJSON_PrintUnformatted(in.payload) : NULL;
	asap_log_append_in(in.payload_type, in.id, snippet);
	free(snippet);
	{
		agent_tool_t flat_tools[SHELLCLAW_MAX_TOOLS];
		asap_ctx_bind_bootstrap(&asap_ctx, ctx ? ctx->cfg : NULL,
			flat_tools, SHELLCLAW_MAX_TOOLS);
		err_msg[0] = '\0';
		asap_envelope_init(&out);
		rc = asap_server_handle(&in, &out, &asap_ctx, err_msg, sizeof err_msg);
	}
	if (rc != 0) {
		int http_status = wire.sdk_wire && rc != ASAP_SERVER_RPC_SENDER_UNTRUSTED ? 200 : 400;
		jsonrpc_error(buf, size, status, http_status, rc,
			err_msg[0] ? err_msg : "Handler error", &wire);
	} else {
		cJSON *response = asap_envelope_to_jsonrpc(&out, NULL);
		char *resp_json = asap_jsonrpc_print_response(response, &wire);
		cJSON_Delete(response);
		if (!resp_json) {
			jsonrpc_error(buf, size, status, wire.sdk_wire ? 200 : 500, -32603,
				"Cannot serialize response", &wire);
		} else if (write_asap_jsonrpc(buf, size, status, resp_json, &wire) == 0) {
			snippet = cJSON_PrintUnformatted(out.payload);
			asap_log_append_out(out.payload_type, out.id, snippet);
			free(snippet);
		}
	}
	asap_envelope_clear(&in);
	asap_envelope_clear(&out);
	free(decoded);
}

static void handle_well_known(http_server_ctx_t *ctx, const char *uri, int uri_len,
                             char *buf, size_t size, int *status)
{
	if (uri_exact_eq(uri, uri_len, "/.well-known/asap/manifest.json")) {
		char keys_err[256] = {0};
		char *json;

		/* Keys are created at gateway bootstrap (init_subsystems), not here;
		 * this is a defensive re-check (idempotent + cheap when already
		 * loaded), kept so a gateway that skipped bootstrap keygen still
		 * fails closed rather than serving an unsigned manifest. The creation
		 * was moved off this unauthenticated path to prevent an attacker from
		 * forcing keypair creation + disk fsync by hitting a public route. */
		if (manifest_keys_ensure_loaded(keys_err, sizeof(keys_err)) != 0) {
			if (keys_err[0] != '\0')
				fprintf(stderr, "manifest keys: %s\n", keys_err);
			json_error(buf, size, status, 500, "Signing key unavailable");
			return;
		}
		json = manifest_build_signed_json(ctx ? ctx->cfg : NULL);
		if (!json) {
			json_error(buf, size, status, 500, "Internal error");
			return;
		}
		*status = 200;
		json_response(buf, size, status, json);
		free(json);
		return;
	}
	if (uri_exact_eq(uri, uri_len, "/.well-known/asap/health")) {
		char *json = manifest_health_json(ctx ? ctx->cfg : NULL, gateway_uptime_seconds(ctx));
		if (!json || strlen(json) >= size)
			json_error(buf, size, status, 500, "Internal error");
		else
			json_response(buf, size, status, json);
		free(json);
		return;
	}
	json_error(buf, size, status, 404, "Not found");
}

static int extract_path_param(const char *uri, int uri_len, const char *prefix, char *out, size_t out_size)
{
	size_t plen = strlen(prefix);
	if (uri_len <= (int)plen) return -1;
	const char *rest = uri + plen;
	int rest_len = uri_len - (int)plen;
	const char *slash = memchr(rest, '/', (size_t)rest_len);
	int seg_len = slash ? (int)(slash - rest) : rest_len;
	if (seg_len <= 0 || (size_t)seg_len >= out_size) return -1;
	memcpy(out, rest, (size_t)seg_len);
	out[seg_len] = '\0';
	return 0;
}

static void handle_api_status(const config_t *cfg, char *buf, size_t size, int *status)
{
	char *prov_json = provider_router_api_status_json();
	cJSON *root;
	cJSON *discord_obj;
	discord_status_snapshot_t ds;
	char *merged;
	if (!prov_json) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	root = cJSON_Parse(prov_json);
	free(prov_json);
	if (!root) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	discord_status_snapshot_fill(cfg, &ds);
	discord_obj = cJSON_CreateObject();
	if (!discord_obj) {
		cJSON_Delete(root);
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	cJSON_AddItemToObject(discord_obj, "lifecycle", cJSON_CreateString(discord_lifecycle_str(ds.lifecycle)));
	if (ds.reason[0])
		cJSON_AddItemToObject(discord_obj, "reason", cJSON_CreateString(ds.reason));
	cJSON_AddItemToObject(root, "discord", discord_obj);
	merged = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (!merged) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	json_response(buf, size, status, merged);
	free(merged);
}

static void handle_api_context_snapshot(char *buf, size_t size, int *status)
{
	char *snapshot;

	snapshot = tool_context_snapshot_json();
	if (!snapshot) {
		json_error(buf, size, status, 500, "Internal error");
		return;
	}
	json_response(buf, size, status, snapshot);
	free(snapshot);
}

int dispatch_route(http_server_ctx_t *ctx, struct lws *wsi, int method,
                          const char *uri, int uri_len, const char *body, size_t body_len,
                          char *buf, size_t size, int *status)
{
	if (uri_exact_eq(uri, uri_len, "/health")) {
		handle_health(ctx, buf, size, status);
		return 0;
	}
	if (uri_exact_eq(uri, uri_len, "/pair") && method == HTTP_POST) {
		char client_ip[64] = {0};
		lws_get_peer_simple(wsi, client_ip, sizeof client_ip);
		if (ctx && ctx->auth && auth_pair_check_lockout(ctx->auth, client_ip, time(NULL))) {
			json_error(buf, size, status, 429, "Too many failed attempts");
			return 0;
		}
		handle_pair(ctx, wsi, body, body_len, buf, size, status);
		if (ctx && ctx->auth) {
			if (*status == 200)
				auth_pair_clear_ip(ctx->auth, client_ip);
			else
				auth_pair_record_failure(ctx->auth, client_ip, time(NULL));
		}
		return 0;
	}
	if (uri_has_prefix(uri, uri_len, "/.well-known/")) {
		handle_well_known(ctx, uri, uri_len, buf, size, status);
		return 0;
	}
	if (uri_exact_eq(uri, uri_len, "/api/config")) {
		if (method == HTTP_GET) handle_config_get(ctx->cfg, buf, size, status);
		else if (method == HTTP_PUT) handle_config_put(ctx, body, body_len, buf, size, status);
		else json_error(buf, size, status, 405, "Method not allowed");
		return 0;
	}
	if (uri_exact_eq(uri, uri_len, "/api/status")) {
		if (method == HTTP_GET) handle_api_status(ctx->cfg, buf, size, status);
		else json_error(buf, size, status, 405, "Method not allowed");
		return 0;
	}
	if (uri_exact_eq(uri, uri_len, "/api/context/snapshot")) {
		if (method == HTTP_GET) handle_api_context_snapshot(buf, size, status);
		else json_error(buf, size, status, 405, "Method not allowed");
		return 0;
	}
	if (uri_exact_eq(uri, uri_len, "/api/skills")) {
		if (method == HTTP_GET) handle_skills_list(ctx->cfg, buf, size, status);
		else if (method == HTTP_POST) handle_skill_create(ctx->cfg, body, body_len, buf, size, status);
		else json_error(buf, size, status, 405, "Method not allowed");
		return 0;
	}
	if (uri_has_prefix(uri, uri_len, "/api/skills/")) {
		char name[128];
		if (extract_path_param(uri, uri_len, "/api/skills/", name, sizeof(name)) != 0) {
			json_error(buf, size, status, 404, "Not found");
			return 0;
		}
		if (method == HTTP_GET) handle_skill_get(ctx->cfg, name, buf, size, status);
		else if (method == HTTP_PUT) handle_skill_update(ctx->cfg, name, body, body_len, buf, size, status);
		else if (method == HTTP_DELETE) handle_skill_delete(ctx->cfg, name, buf, size, status);
		else json_error(buf, size, status, 405, "Method not allowed");
		return 0;
	}
	if (uri_has_prefix(uri, uri_len, "/api/memory")) {
		if (method != HTTP_GET) { json_error(buf, size, status, 405, "Method not allowed"); return 0; }
		char qbuf[256] = {0};
		char lbuf[32] = {0};
		if (wsi) {
			lws_get_urlarg_by_name_safe(wsi, "q", qbuf, sizeof(qbuf));
			lws_get_urlarg_by_name_safe(wsi, "limit", lbuf, sizeof(lbuf));
		}
		int limit = parse_memory_limit_arg(lbuf[0] ? lbuf : NULL);
		handle_memory_get(qbuf[0] ? qbuf : NULL, limit, buf, size, status);
		return 0;
	}
	if (uri_exact_eq(uri, uri_len, WEBCHAT_ROUTE)) {
		handle_webchat(wsi, method, body, body_len, buf, size, status);
		return 0;
	}
	if (uri_exact_eq(uri, uri_len, "/api/sessions")) {
		char session[WEBCHAT_SESSION_SIZE] = {0};
		webchat_request_session(wsi, session);
		if (method == HTTP_GET) handle_sessions_list(session, buf, size, status);
		else json_error(buf, size, status, 405, "Method not allowed");
		return 0;
	}
	if (uri_has_prefix(uri, uri_len, "/api/sessions/")) {
		if (method != HTTP_DELETE) { json_error(buf, size, status, 405, "Method not allowed"); return 0; }
		char id[128];
		if (extract_path_param(uri, uri_len, "/api/sessions/", id, sizeof(id)) != 0) {
			json_error(buf, size, status, 404, "Not found");
			return 0;
		}
		char session[WEBCHAT_SESSION_SIZE] = {0};
		webchat_request_session(wsi, session);
		if (can_access_session(id, session)) handle_session_delete(id, buf, size, status);
		else json_error(buf, size, status, 404, "Session not found");
		return 0;
	}
	if (uri_exact_eq(uri, uri_len, "/api/cron")) {
		if (method == HTTP_GET) handle_cron_list(NULL, buf, size, status);
		else if (method == HTTP_POST) handle_cron_create(body, body_len, buf, size, status);
		else json_error(buf, size, status, 405, "Method not allowed");
		return 0;
	}
	if (method == HTTP_POST && uri_exact_eq(uri, uri_len, "/api/cron/preview")) {
		handle_cron_preview(body, body_len, buf, size, status);
		return 0;
	}
	if (method == HTTP_GET && uri_exact_eq(uri, uri_len, "/api/cron/page")) {
		char after[512] = "";
		int n = -1;
		if (wsi && lws_hdr_total_length(wsi, WSI_TOKEN_HTTP_URI_ARGS) >= (int)sizeof(after) - 1) {
			json_error(buf, size, status, 400, "The page cursor is too long.");
			return 0;
		}
		if (wsi) n = lws_get_urlarg_by_name_safe(wsi, "after=", after, sizeof(after));
		char id[128];
		int encoded = n > 0 && after[0] == '~';
		if ((n >= 0 && strlen(after) != (size_t)n) || (encoded ? cron_decode_key(after, id) != 0 : n >= 128))
			json_error(buf, size, status, 400, "Invalid page cursor.");
		else
			handle_cron_list(n < 0 ? "" : (encoded ? id : after), buf, size, status);
		return 0;
	}
	if (uri_has_prefix(uri, uri_len, "/api/cron/job/~")) {
		char key[256], id[128];
		const char *prefix = "/api/cron/job/";
		if (extract_path_param(uri, uri_len, prefix, key, sizeof(key)) != 0 || cron_decode_key(key, id) != 0) {
			json_error(buf, size, status, 400, "Invalid job key.");
			return 0;
		}
		size_t end = strlen(prefix) + strlen(key);
		if (method == HTTP_DELETE && end == (size_t)uri_len)
			handle_cron_delete(id, buf, size, status);
		else if (method == HTTP_POST && (size_t)uri_len == end + 7 && memcmp(uri + end, "/toggle", 7) == 0)
			handle_cron_toggle(id, buf, size, status);
		else
			json_error(buf, size, status, 405, "Method not allowed");
		return 0;
	}
	if (uri_has_prefix(uri, uri_len, "/api/cron/")) {
		char id[128];
		if (extract_path_param(uri, uri_len, "/api/cron/", id, sizeof(id)) != 0) {
			json_error(buf, size, status, 404, "Not found");
			return 0;
		}
		size_t suffix = strlen("/api/cron/") + strlen(id);
		/* Exact length: /toggle is 7 chars. The prior >= suffix+8 guard made
		 * POST /toggle (uri_len == suffix+7) fall through to the DELETE branch
		 * and always return 405, so the toggle endpoint was completely broken.
		 * Exact match also rejects trailing garbage like /<id>/toggle/extra. */
		int is_toggle = (uri_len == (int)(suffix + 7) &&
		                 strncmp(uri + suffix, "/toggle", 7) == 0);
		if (is_toggle) {
			if (method == HTTP_POST) handle_cron_toggle(id, buf, size, status);
			else json_error(buf, size, status, 405, "Method not allowed");
		} else {
			if (method == HTTP_DELETE) handle_cron_delete(id, buf, size, status);
			else json_error(buf, size, status, 405, "Method not allowed");
		}
		return 0;
	}
	if (uri_exact_eq(uri, uri_len, "/api/asap/log")) {
		if (method == HTTP_GET) handle_asap_log_get(buf, size, status);
		else json_error(buf, size, status, 405, "Method not allowed");
		return 0;
	}
	if (routes_hardware_dispatch(ctx, wsi, method, uri, uri_len, buf, size, status))
		return 0;
	if (uri_exact_eq(uri, uri_len, "/asap") && method == HTTP_POST) {
		char client_ip[64] = {0};
		lws_get_peer_simple(wsi, client_ip, sizeof client_ip);
		handle_asap(ctx, wsi, client_ip, body, body_len, buf, size, status);
		return 0;
	}
	json_error(buf, size, status, 404, "Not found");
	return 0;
}
