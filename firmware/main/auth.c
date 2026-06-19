/*
 * auth.c
 *
 * Session-cookie authentication for the web dashboard. Sessions are kept in
 * RAM (cleared on reboot). Auth is enforced only when a dashboard password is
 * set; see auth_is_enabled().
 */

#include "auth.h"
#include <string.h>
#include <stdio.h>
#include <stdint.h>
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_log.h"
#include "tasks_common.h"

#define AUTH_MAX_SESSIONS         4
#define AUTH_SESSION_LIFETIME_US  (24LL * 60 * 60 * 1000000) // 24 hours

typedef struct {
	char    token[AUTH_TOKEN_LEN + 1];
	int64_t created_us;
	bool    valid;
} auth_session_t;

static auth_session_t s_sessions[AUTH_MAX_SESSIONS];

bool auth_is_enabled(void)
{
	return roomsense_iq_shared.dashboard_pass[0] != '\0';
}

/** Length-aware constant-time string compare. */
static bool ct_streq(const char *a, const char *b)
{
	size_t la = strlen(a), lb = strlen(b);
	size_t n = la > lb ? la : lb;
	unsigned char diff = (unsigned char)(la ^ lb);
	for (size_t i = 0; i < n; i++)
	{
		unsigned char ca = i < la ? (unsigned char)a[i] : 0;
		unsigned char cb = i < lb ? (unsigned char)b[i] : 0;
		diff |= (unsigned char)(ca ^ cb);
	}
	return diff == 0;
}

bool auth_check_password(const char *user, const char *pass)
{
	if (!auth_is_enabled())
		return false;

	// Username is not secret; if none is configured, accept any username.
	bool user_ok = (roomsense_iq_shared.dashboard_user[0] == '\0') ||
	               (strcmp(user ? user : "", roomsense_iq_shared.dashboard_user) == 0);
	bool pass_ok = ct_streq(pass ? pass : "", roomsense_iq_shared.dashboard_pass);
	return user_ok && pass_ok;
}

static void to_hex(const uint8_t *in, size_t n, char *out)
{
	static const char hex[] = "0123456789abcdef";
	for (size_t i = 0; i < n; i++)
	{
		out[i * 2]     = hex[(in[i] >> 4) & 0xF];
		out[i * 2 + 1] = hex[in[i] & 0xF];
	}
	out[n * 2] = '\0';
}

void auth_create_session(char *out_token)
{
	uint8_t raw[AUTH_TOKEN_LEN / 2];
	esp_fill_random(raw, sizeof(raw));
	to_hex(raw, sizeof(raw), out_token);

	int64_t now = esp_timer_get_time();

	// Use a free slot, otherwise evict the oldest session.
	int idx = 0;
	int64_t oldest = now + 1;
	for (int i = 0; i < AUTH_MAX_SESSIONS; i++)
	{
		if (!s_sessions[i].valid) { idx = i; break; }
		if (s_sessions[i].created_us < oldest) { oldest = s_sessions[i].created_us; idx = i; }
	}

	strncpy(s_sessions[idx].token, out_token, AUTH_TOKEN_LEN);
	s_sessions[idx].token[AUTH_TOKEN_LEN] = '\0';
	s_sessions[idx].created_us = now;
	s_sessions[idx].valid = true;
}

/** Extract the rs_session token from the Cookie header. Returns true on a full-length token. */
static bool get_cookie_token(httpd_req_t *req, char *out)
{
	size_t len = httpd_req_get_hdr_value_len(req, "Cookie");
	if (len == 0)
		return false;

	char *cookie = malloc(len + 1);
	if (!cookie)
		return false;

	if (httpd_req_get_hdr_value_str(req, "Cookie", cookie, len + 1) != ESP_OK)
	{
		free(cookie);
		return false;
	}

	bool found = false;
	const char *p = strstr(cookie, AUTH_COOKIE_NAME "=");
	if (p)
	{
		p += strlen(AUTH_COOKIE_NAME "=");
		size_t i = 0;
		while (p[i] && p[i] != ';' && p[i] != ' ' && i < AUTH_TOKEN_LEN)
		{
			out[i] = p[i];
			i++;
		}
		out[i] = '\0';
		found = (i == AUTH_TOKEN_LEN);
	}

	free(cookie);
	return found;
}

static bool token_is_valid(const char *token)
{
	int64_t now = esp_timer_get_time();
	for (int i = 0; i < AUTH_MAX_SESSIONS; i++)
	{
		if (s_sessions[i].valid && strncmp(s_sessions[i].token, token, AUTH_TOKEN_LEN) == 0)
		{
			if (now - s_sessions[i].created_us > AUTH_SESSION_LIFETIME_US)
			{
				s_sessions[i].valid = false;
				return false;
			}
			return true;
		}
	}
	return false;
}

bool auth_validate_cookie(httpd_req_t *req)
{
	char token[AUTH_TOKEN_LEN + 1];
	if (!get_cookie_token(req, token))
		return false;
	return token_is_valid(token);
}

void auth_invalidate_cookie(httpd_req_t *req)
{
	char token[AUTH_TOKEN_LEN + 1];
	if (!get_cookie_token(req, token))
		return;
	for (int i = 0; i < AUTH_MAX_SESSIONS; i++)
	{
		if (s_sessions[i].valid && strncmp(s_sessions[i].token, token, AUTH_TOKEN_LEN) == 0)
			s_sessions[i].valid = false;
	}
}

bool dashboard_auth_ok(httpd_req_t *req)
{
	if (!auth_is_enabled())
		return true;
	return auth_validate_cookie(req);
}
