/* Interface for HTTP functions
 *
 * Copyright (C) 2003-2004  Narcis Ilisei <inarcis2002@hotpop.com>
 * Copyright (C) 2010-2021  Joachim Wiberg <troglobit@gmail.com>
 *
 * This program is free software; you can redistribute it and/or
 * modify it under the terms of the GNU General Public License
 * as published by the Free Software Foundation; either version 2
 * of the License, or (at your option) any later version.
 *
 * This program is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the
 * GNU General Public License for more details.
 *
 * You should have received a copy of the GNU General Public License
 * along with this program; if not, visit the Free Software Foundation
 * website at http://www.gnu.org/licenses/gpl-2.0.html or write to the
 * Free Software Foundation, Inc., 51 Franklin Street, Fifth Floor,
 * Boston, MA 02110-1301, USA.
 */

#include <string.h>
#include <strings.h>
#include <stdio.h>

#include "ssl.h"
#include "http.h"
#include "error.h"
#include "log.h"

int http_construct(http_t *client)
{
	ASSERT(client);

	DO(tcp_construct(&client->tcp));

	memset((char *)client + sizeof(client->tcp), 0, sizeof(*client) - sizeof(client->tcp));
	client->initialized = 0;

	return 0;
}

int http_destruct(http_t *client, int num)
{
	int i = 0, rv = 0;

	while (i < num)
		rv = tcp_destruct(&client[i++].tcp);

	return rv;
}

static int local_set_params(http_t *client)
{
	int timeout = 0;
	int port = 0;

	http_get_remote_timeout(client, &timeout);
	if (timeout == 0)
		http_set_remote_timeout(client, HTTP_DEFAULT_TIMEOUT);

	http_get_port(client, &port);
	if (port == 0)
		http_set_port(client, HTTP_DEFAULT_PORT);

	return 0;
}

int http_init(http_t *client, char *msg)
{
	int rc = 0;

	do {
		TRY(local_set_params(client));
		TRY(ssl_open(client, msg));
	}
	while (0);

	if (rc) {
		http_exit(client);
		return rc;
	}

	client->initialized = 1;

	return 0;
}

int http_exit(http_t *client)
{
	ASSERT(client);

	if (!client->initialized)
		return 0;

	client->initialized = 0;
	return ssl_close(client);
}

static void http_response_parse(http_trans_t *trans)
{
	char *body;
	char *rsp = trans->rsp_body = trans->rsp;
	int status = trans->status = 0;
	const char sep[] = "\r\n\r\n";

	memset(trans->status_desc, 0, sizeof(trans->status_desc));

	if (rsp != NULL && (body = strstr(rsp, sep)) != NULL) {
		body += strlen(sep);
		trans->rsp_body = body;
	}

	/*
	 * %*c         : HTTP/1.0, 1.1 etc, discard read value
	 * %4d         : HTTP status code, e.g. 200
	 * %255[^\r\n] : HTTP status text, e.g. OK -- Reads max 255 bytes, including \0, not \r or \n
	 */
	if (sscanf(trans->rsp, "HTTP/1.%*c %4d %255[^\r\n]", &status, trans->status_desc) == 2)
		trans->status = status;
}

/*
 * 在响应头里找指定字段，返回值的起始位置（尚未去掉行尾）。
 * 只看头部，避免把 body 里的同名内容误认为响应头。
 */
static const char *http_get_header(const char *rsp, const char *name)
{
	const char *line = rsp;
	size_t nlen = strlen(name);

	line = strchr(line, '\n');
	while (line) {
		const char *end;
		const char *colon;

		line++;
		if (*line == '\r' || *line == '\n')
			break;	/* 头部结束 */

		end = strchr(line, '\n');
		if (!end)
			end = line + strlen(line);

		colon = memchr(line, ':', end - line);
		if (colon && (size_t)(colon - line) == nlen &&
		    !strncasecmp(line, name, nlen)) {
			const char *val = colon + 1;

			while (val < end && (*val == ' ' || *val == '\t'))
				val++;
			return val;
		}

		line = end;
	}

	return NULL;
}

/*
 * 解析 Location。支持绝对 http(s):// 和以 / 开头的相对路径。
 * 返回 0 成功，-1 表示这种情况不跟随。
 */
static int http_parse_location(const char *loc, char *path, size_t pathlen,
			       char *host, size_t hostlen, int *ssl)
{
	const char *p = loc;
	const char *slash;
	size_t hlen;
	char *colonp;

	*ssl = -1;
	host[0] = '\0';

	if (!strncasecmp(p, "https://", 8)) {
		*ssl = 1;
		p += 8;
	} else if (!strncasecmp(p, "http://", 7)) {
		*ssl = 0;
		p += 7;
	} else if (*p == '/') {
		if (strlen(p) >= pathlen)
			return -1;
		strlcpy(path, p, pathlen);
		return 0;
	} else {
		return -1;
	}

	slash = strchr(p, '/');
	if (!slash) {
		if (strlen(p) >= hostlen)
			return -1;
		strlcpy(host, p, hostlen);
		strlcpy(path, "/", pathlen);
	} else {
		hlen = slash - p;
		if (hlen >= hostlen)
			return -1;
		memcpy(host, p, hlen);
		host[hlen] = 0;
		if (strlen(slash) >= pathlen)
			return -1;
		strlcpy(path, slash, pathlen);
	}

	/* 去掉 host 里的显式端口。端口沿用 80/443，inadyn 的 ssl_open()
	 * 本来也会把 HTTPS 端口固定成 443。 */
	if (host[0] == '[') {
		colonp = strchr(host, ']');
		if (colonp && colonp[1] == ':')
			colonp[1] = 0;
	} else {
		colonp = strchr(host, ':');
		if (colonp)
			*colonp = 0;
	}

	return host[0] ? 0 : -1;
}

/*
 * 处理 301/302/303/307/308。返回 1 表示已按新地址重连、调用方需要重发，
 * 返回 0 表示不跟随，返回 -1 表示重连失败（*err 里是错误码）。
 */
static int http_redirect(http_t *client, http_trans_t *trans,
			 const char *req, char *newreq, size_t newreq_len,
			 int *err)
{
	const char *loc;
	const char *cur = NULL;
	const char *sp1, *sp2;
	char locbuf[512];
	char path[512];
	char host[128];
	size_t len;
	int ssl = -1;
	int rc;
	int old_ssl = client->ssl_enabled;

	*err = 0;

	switch (trans->status) {
	case 301:
	case 302:
	case 303:
	case 307:
	case 308:
		break;
	default:
		return 0;
	}

	loc = http_get_header(trans->rsp, "Location");
	if (!loc)
		return 0;

	len = strcspn(loc, "\r\n");
	if (len == 0 || len >= sizeof(locbuf))
		return 0;
	memcpy(locbuf, loc, len);
	locbuf[len] = 0;

	if (http_parse_location(locbuf, path, sizeof(path), host, sizeof(host), &ssl))
		return 0;

	/* 只跟随同主机重定向：换主机还要改 Host 头，DDNS 场景用不到。 */
	if (host[0]) {
		http_get_remote_name(client, &cur);
		if (!cur || strcasecmp(host, cur))
			return 0;
	}

	sp1 = strchr(req, ' ');
	sp2 = sp1 ? strchr(sp1 + 1, ' ') : NULL;
	if (!sp2)
		return 0;

	/* 保留原请求方法和 body，只替换请求行里的路径。301/302 对 PUT/POST
	 * 理论上可以改 GET，但 DDNS 更新改 GET 就丢掉 body 了，所以统一重发。 */
	len = snprintf(newreq, newreq_len, "%.*s %s %s",
		       (int)(sp1 - req), req, path, sp2 + 1);
	if (len == 0 || len >= newreq_len)
		return 0;

	logit(LOG_INFO, "Following redirect (%d) to %s", trans->status, locbuf);

	http_exit(client);
	/* 只有 Location 明确改变了 scheme 才切换端口。相对路径重定向要
	 * 保留原端口，否则自定义 DDNS 的 8080 之类端口会被改成 80。 */
	if (ssl >= 0 && ssl != old_ssl) {
		client->ssl_enabled = ssl;
		if (!ssl)
			http_set_port(client, HTTP_DEFAULT_PORT);
	}

	rc = http_init(client, "Redirect");
	if (rc) {
		*err = rc;
		return -1;
	}

	return 1;
}

int http_transaction(http_t *client, http_trans_t *trans)
{
	char redirect_req[2][2048];
	const char *req;
	int req_len;
	int rc = 0;
	int redirects;
	int err;
	int buf = 0;

	ASSERT(client);
	ASSERT(trans);

	if (!client->initialized)
		return RC_HTTP_OBJECT_NOT_INITIALIZED;

	req = trans->req;
	req_len = trans->req_len;

	for (redirects = 0; ; redirects++) {
		trans->rsp_len = 0;
		rc = 0;
		do {
			TRY(ssl_send(client, req, req_len));
			TRY(ssl_recv(client, trans->rsp, trans->max_rsp_len, &trans->rsp_len));
		}
		while (0);

		trans->rsp[trans->rsp_len] = 0;
		http_response_parse(trans);

		if (rc || redirects >= 5)
			break;

		/* 连续重定向时输入/输出必须用不同缓冲区，否则 snprintf 的
		 * 源和目标是同一块内存，第二次跳转会破坏请求行。 */
		rc = http_redirect(client, trans, req, redirect_req[buf ^ 1],
				   sizeof(redirect_req[0]), &err);
		if (rc < 0)
			return err;
		if (rc == 0)
			break;

		rc = 0;
		buf ^= 1;
		req = redirect_req[buf];
		req_len = strlen(req);
	}

	return rc;
}

int http_status_valid(int status)
{
	if (status == 200)
		return 0;

	if (status == 401 || status == 403)
		return RC_DDNS_RSP_AUTH_FAIL;

	if (status >= 500 && status < 600)
		return RC_DDNS_RSP_RETRY_LATER;

	return RC_DDNS_RSP_NOTOK;
}

int http_set_port(http_t *client, int port)
{
	ASSERT(client);
	return tcp_set_port(&client->tcp, port);
}

int http_get_port(http_t *client, int *port)
{
	ASSERT(client);
	return tcp_get_port(&client->tcp, port);
}


int http_set_remote_name(http_t *client, const char *name)
{
	ASSERT(client);
	return tcp_set_remote_name(&client->tcp, name);
}

int http_get_remote_name(http_t *client, const char **name)
{
	ASSERT(client);
	return tcp_get_remote_name(&client->tcp, name);
}

int http_set_remote_timeout(http_t *client, int timeout)
{
	ASSERT(client);
	return tcp_set_remote_timeout(&client->tcp, timeout);
}

int http_get_remote_timeout(http_t *client, int *timeout)
{
	ASSERT(client);
	return tcp_get_remote_timeout(&client->tcp, timeout);
}

/**
 * Local Variables:
 *  indent-tabs-mode: t
 *  c-file-style: "linux"
 * End:
 */
