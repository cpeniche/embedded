/*
 * Web front end for the reflow controller (HTTP, port 80).
 *
 *   GET  /              the page (web/index.html, gzipped into the firmware)
 *   GET  /api/status    {"mode", "profile", "elapsed_s", "length_s", "temp_valid",
 *                        "temp_c", "target_c", "duty", "fault"}
 *   GET  /api/profiles  [{"name", "desc", "length_s", "peak_c"}, ...]
 *   POST /api/start     body: profile name, e.g. "sac305"
 *   POST /api/stop
 *
 * Like the shell, this only calls reflow.h: every rule and safety check stays in reflow.c.
 * Manual duty and PID tuning stay shell-only.
 */

#include <errno.h>
#include <string.h>

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/net/http/server.h>
#include <zephyr/net/http/service.h>

#include "reflow.h"
#include "web.h"

LOG_MODULE_REGISTER(web, LOG_LEVEL_INF);

#define HTTP_PORT 80

/* The HTTP server runs all handlers in its one thread, so static buffers are safe. */
static char json_buf[768];

static const uint8_t index_html_gz[] = {
#include "index.html.gz.inc"
};

/* "123.45" or "-1.20"; returns buf. */
static const char *fmt2(char *buf, size_t len, float v)
{
	int32_t c = (int32_t)(v * 100.0f + (v >= 0.0f ? 0.5f : -0.5f));
	int32_t a = c < 0 ? -c : c;

	snprintk(buf, len, "%s%d.%02d", c < 0 ? "-" : "", a / 100, a % 100);
	return buf;
}

/* Reply with a JSON body from json_buf. */
static void reply(struct http_response_ctx *rsp, enum http_status status, int len)
{
	rsp->status = status;
	rsp->body = (const uint8_t *)json_buf;
	rsp->body_len = (len < 0) ? 0 : MIN((size_t)len, sizeof(json_buf) - 1);
	rsp->final_chunk = true;
}

static void reply_error(struct http_response_ctx *rsp, enum http_status status, const char *msg)
{
	reply(rsp, status, snprintk(json_buf, sizeof(json_buf), "{\"error\":\"%s\"}", msg));
}

/* ---- GET /api/status ---- */

static int status_handler(struct http_client_ctx *client, enum http_transaction_status status,
			  const struct http_request_ctx *req, struct http_response_ctx *rsp,
			  void *user_data)
{
	struct reflow_status s;
	char temp[16], target[16], duty[16];
	int len;

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	reflow_get_status(&s);

	len = snprintk(json_buf, sizeof(json_buf),
		       "{\"mode\":\"%s\",\"profile\":%s%s%s,\"elapsed_s\":%u,\"length_s\":%u,"
		       "\"temp_valid\":%s,\"temp_c\":%s,\"target_c\":%s,\"duty\":%s,"
		       "\"fault\":\"%s\"}",
		       reflow_mode_name(s.mode),
		       s.profile ? "\"" : "", s.profile ? s.profile : "null", s.profile ? "\"" : "",
		       s.elapsed_s, s.length_s, s.temp_valid ? "true" : "false",
		       fmt2(temp, sizeof(temp), s.temp_c), fmt2(target, sizeof(target), s.target_c),
		       fmt2(duty, sizeof(duty), s.duty), s.fault);
	reply(rsp, HTTP_200_OK, len);
	return 0;
}

/* ---- GET /api/profiles ---- */

static int profiles_handler(struct http_client_ctx *client, enum http_transaction_status status,
			    const struct http_request_ctx *req, struct http_response_ctx *rsp,
			    void *user_data)
{
	struct reflow_profile_info info;
	char peak[16];
	int len = 0;

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	len += snprintk(json_buf + len, sizeof(json_buf) - len, "[");
	for (size_t i = 0; i < reflow_profile_count() && len < sizeof(json_buf); i++) {
		reflow_profile_get(i, &info);
		len += snprintk(json_buf + len, sizeof(json_buf) - len,
				"%s{\"name\":\"%s\",\"desc\":\"%s\",\"length_s\":%u,\"peak_c\":%s}",
				i ? "," : "", info.name, info.desc, info.length_s,
				fmt2(peak, sizeof(peak), info.peak_c));
	}
	if (len < sizeof(json_buf)) {
		len += snprintk(json_buf + len, sizeof(json_buf) - len, "]");
	}
	reply(rsp, HTTP_200_OK, len);
	return 0;
}

/* ---- POST /api/start ---- */

static int start_handler(struct http_client_ctx *client, enum http_transaction_status status,
			 const struct http_request_ctx *req, struct http_response_ctx *rsp,
			 void *user_data)
{
	static char body[24];
	static size_t cursor;
	int ret;

	if (status == HTTP_SERVER_TRANSACTION_ABORTED ||
	    status == HTTP_SERVER_TRANSACTION_COMPLETE) {
		cursor = 0;
		return 0;
	}

	if (cursor + req->data_len >= sizeof(body)) {
		cursor = 0;
		return -ENOMEM; /* the server drops the request */
	}
	memcpy(body + cursor, req->data, req->data_len);
	cursor += req->data_len;

	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	/* Profile name, surrounding whitespace ignored. */
	while (cursor > 0 && (body[cursor - 1] == '\n' || body[cursor - 1] == '\r' ||
			      body[cursor - 1] == ' ')) {
		cursor--;
	}
	body[cursor] = '\0';
	cursor = 0;

	ret = reflow_start(body);
	switch (ret) {
	case 0:
		LOG_INF("Web: started %s", body);
		reply(rsp, HTTP_200_OK, snprintk(json_buf, sizeof(json_buf), "{\"ok\":true}"));
		break;
	case -EINVAL:
		reply_error(rsp, HTTP_400_BAD_REQUEST, "unknown profile");
		break;
	case -EBUSY:
		reply_error(rsp, HTTP_409_CONFLICT, "already running: stop first");
		break;
	case -EIO:
		reply_error(rsp, HTTP_409_CONFLICT, "no valid temperature reading: check the RTD");
		break;
	case -EAGAIN:
		reply_error(rsp, HTTP_409_CONFLICT, "plate too hot to start: let it cool below 60 C");
		break;
	default:
		reply_error(rsp, HTTP_500_INTERNAL_SERVER_ERROR, "start failed");
		break;
	}
	return 0;
}

/* ---- POST /api/stop ---- */

static int stop_handler(struct http_client_ctx *client, enum http_transaction_status status,
			const struct http_request_ctx *req, struct http_response_ctx *rsp,
			void *user_data)
{
	if (status != HTTP_SERVER_REQUEST_DATA_FINAL) {
		return 0;
	}

	reflow_stop();
	LOG_INF("Web: stopped");
	reply(rsp, HTTP_200_OK, snprintk(json_buf, sizeof(json_buf), "{\"ok\":true}"));
	return 0;
}

/* ---- Resources ---- */

static struct http_resource_detail_static index_detail = {
	.common = {
		.type = HTTP_RESOURCE_TYPE_STATIC,
		.bitmask_of_supported_http_methods = BIT(HTTP_GET),
		.content_encoding = "gzip",
		.content_type = "text/html; charset=utf-8",
	},
	.static_data = index_html_gz,
	.static_data_len = sizeof(index_html_gz),
};

#define API_DETAIL(_name, _method, _cb)                                                    \
	static struct http_resource_detail_dynamic _name = {                               \
		.common = {                                                                \
			.type = HTTP_RESOURCE_TYPE_DYNAMIC,                                \
			.bitmask_of_supported_http_methods = BIT(_method),                 \
			.content_type = "application/json",                               \
		},                                                                         \
		.cb = _cb,                                                                 \
	}

API_DETAIL(status_detail, HTTP_GET, status_handler);
API_DETAIL(profiles_detail, HTTP_GET, profiles_handler);
API_DETAIL(start_detail, HTTP_POST, start_handler);
API_DETAIL(stop_detail, HTTP_POST, stop_handler);

static uint16_t http_port = HTTP_PORT;

HTTP_SERVICE_DEFINE(reflow_http, NULL, &http_port, CONFIG_HTTP_SERVER_MAX_CLIENTS, 4, NULL, NULL,
		    NULL);

HTTP_RESOURCE_DEFINE(index_res, reflow_http, "/", &index_detail);
HTTP_RESOURCE_DEFINE(status_res, reflow_http, "/api/status", &status_detail);
HTTP_RESOURCE_DEFINE(profiles_res, reflow_http, "/api/profiles", &profiles_detail);
HTTP_RESOURCE_DEFINE(start_res, reflow_http, "/api/start", &start_detail);
HTTP_RESOURCE_DEFINE(stop_res, reflow_http, "/api/stop", &stop_detail);

int web_init(void)
{
	int ret = http_server_start();

	if (ret < 0) {
		LOG_ERR("HTTP server start failed: %d", ret);
	}
	return ret;
}
