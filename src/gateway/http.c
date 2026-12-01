/**
 * @file http.c
 * @brief HTTP server lifecycle (libwebsockets). Routes and callbacks live in routes.c / http_lws.c.
 */
#define _POSIX_C_SOURCE 200809L

#include "gateway/http.h"
#include "gateway/http_lws.h"
#include "core/memory.h"
#include "gateway/ws.h"
#include "gateway/ws_rx.h"
#include "providers/provider.h"
#include "gateway/auth.h"
#include "cJSON.h"
#include <libwebsockets.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

static http_server_ctx_t *g_ctx;
static atomic_int g_pair_requested;

http_server_ctx_t *http_ctx_get(void)
{
	return g_ctx;
}

void http_ctx_set(http_server_ctx_t *ctx)
{
	g_ctx = ctx;
}

static const struct lws_protocols protocols[] = {
	{
		.name = "http",
		.callback = http_callback,
		.rx_buffer_size = RESP_BUF_SIZE,
	},
	{
		.name = "ws",
		.callback = ws_callback,
		.per_session_data_size = sizeof(ws_session_t),
		.rx_buffer_size = WS_RX_BUFFER_SIZE,
	},
	{ .name = NULL },
};

static const struct lws_http_mount mount_http = {
	.mountpoint = "/",
	.origin = "http",
	.def = "http",
	.protocol = "http",
	.origin_protocol = LWSMPRO_CALLBACK,
	.mountpoint_len = 1,
	.mount_next = NULL,
};

static const struct lws_http_mount mount_ws = {
	.mountpoint = "/ws",
	.origin = "ws",
	.def = "ws",
	.protocol = "ws",
	.origin_protocol = LWSMPRO_CALLBACK,
	.mountpoint_len = 3,
	.mount_next = &mount_http,
};

void http_emit_ws_provider_status(void)
{
	char *status_json;
	cJSON *root;
	cJSON *type_item;
	char *frame;
	if (!g_ctx) return;
	status_json = provider_router_api_status_json();
	if (!status_json) return;
	root = cJSON_Parse(status_json);
	free(status_json);
	if (!root) return;
	type_item = cJSON_CreateString("provider_status");
	if (!type_item) {
		cJSON_Delete(root);
		return;
	}
	cJSON_AddItemToObject(root, "type", type_item);
	frame = cJSON_PrintUnformatted(root);
	cJSON_Delete(root);
	if (!frame) return;
	ws_broadcast_text(frame);
	free(frame);
}

void http_set_live_config(const config_t *cfg)
{
	if (!cfg)
		return;
	if (!g_ctx)
		return;
	g_ctx->cfg = cfg;
}

void http_request_pairing_code(void)
{
	if (!g_ctx) {
		fprintf(stderr, "Start the gateway before you authorize device pairing.\n");
		return;
	}
	atomic_store(&g_pair_requested, 1);
	lws_cancel_service(g_ctx->lws_ctx);
}

static void issue_device_code(auth_ctx_t *auth)
{
	char code[PAIR_CODE_SIZE];
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0 ||
	    auth_issue_device_code(auth, now.tv_sec, code) != 0) {
		fprintf(stderr, "Cannot issue a pairing code. Check the token store and device limit.\n");
		return;
	}
	printf("ShellClaw pairing code: %s\n", code);
	fflush(stdout);
}

static void service_gateway(http_server_ctx_t *ctx)
{
	if (atomic_exchange(&g_pair_requested, 0))
		issue_device_code(ctx->auth);
	lws_service(ctx->lws_ctx, 50);
}

static void *http_thread_fn(void *arg)
{
	http_server_ctx_t *ctx = arg;
	while (ctx->running && ctx->lws_ctx)
		service_gateway(ctx);
	return NULL;
}

int http_start(const config_t *cfg, struct auth_ctx *auth_ctx, const char *config_path)
{
	const char *host;
	const char *iface;
	http_server_ctx_t *ctx;
	struct lws_context_creation_info info;

	if (!cfg || !auth_ctx || g_ctx) return -1;
	host = config_gateway_host(cfg);
	if (http_listen_iface(host, config_gateway_allow_bind_all(cfg), &iface) != 0)
		return -1;
	ctx = calloc(1, sizeof(*ctx));
	if (!ctx) return -1;
	atomic_init(&ctx->running, 0);
	ctx->cfg = cfg;
	ctx->auth = auth_ctx;
	ctx->config_path = config_path ? strdup(config_path) : NULL;
	(void)clock_gettime(CLOCK_MONOTONIC, &ctx->started_at);
	ctx->running = 1;
	memset(&info, 0, sizeof(info));
	info.port = config_gateway_port(cfg);
	/* LWS iface NULL = INADDR_ANY. Pass host so 127.0.0.1 is not all-NICs. */
	info.iface = iface;
	info.protocols = protocols;
#if defined(LWS_SERVER_OPTION_HTTP_HEADERS_SECURITY_BEST_PRACTICES_ENFORCE)
	info.options = LWS_SERVER_OPTION_HTTP_HEADERS_SECURITY_BEST_PRACTICES_ENFORCE;
#endif
	info.mounts = &mount_ws;
	ctx->lws_ctx = lws_create_context(&info);
	if (!ctx->lws_ctx || webchat_store_recover() != 0) {
		if (ctx->lws_ctx) lws_context_destroy(ctx->lws_ctx);
		free(ctx->config_path);
		free(ctx);
		return -1;
	}
	g_ctx = ctx;
	if (pthread_create(&ctx->thread, NULL, http_thread_fn, ctx) != 0) {
		lws_context_destroy(ctx->lws_ctx);
		free(ctx->config_path);
		free(ctx);
		g_ctx = NULL;
		return -1;
	}
	/* Publish only after the thread is running: the failure path above
	 * destroys the context, so publishing first would leave g_lws_ctx
	 * pointing at freed memory. */
	ws_set_context(ctx->lws_ctx);
	return 0;
}

void http_stop(void)
{
	provider_router_set_status_changed_callback(NULL);
	if (!g_ctx) return;
	atomic_store(&g_ctx->running, 0);
	ws_shutdown_signal();
	/* Wake lws_service when the gateway has no network activity. */
	lws_cancel_service(g_ctx->lws_ctx);
	if (g_ctx->thread) {
		pthread_join(g_ctx->thread, NULL);
		g_ctx->thread = 0;
	}
	if (g_ctx->lws_ctx) {
		/* Drop the pointer before destroy so a late send cannot
		 * lws_cancel_service a freed context. */
		ws_set_context(NULL);
		lws_context_destroy(g_ctx->lws_ctx);
		g_ctx->lws_ctx = NULL;
	}
	ws_cleanup();
	free(g_ctx->config_path);
	free(g_ctx);
	g_ctx = NULL;
}
