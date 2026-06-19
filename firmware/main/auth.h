/*
 * auth.h
 *
 * Optional session-cookie authentication for the device web dashboard.
 * Auth is "opt-in": it is enforced only once a dashboard password has been set.
 */

#ifndef MAIN_AUTH_H_
#define MAIN_AUTH_H_

#include <stdbool.h>
#include "esp_http_server.h"

#define AUTH_TOKEN_LEN    32        // 16 random bytes rendered as 32 hex chars
#define AUTH_COOKIE_NAME  "rs_session"

/** True if a dashboard password has been configured (auth is opt-in). */
bool auth_is_enabled(void);

/** Validate username/password against the stored dashboard credentials. */
bool auth_check_password(const char *user, const char *pass);

/** Create a new session; writes a NUL-terminated token to out_token (>= AUTH_TOKEN_LEN+1 bytes). */
void auth_create_session(char *out_token);

/** Invalidate the session identified by token (logout). Safe with an unknown token. */
void auth_invalidate_cookie(httpd_req_t *req);

/** True if the request carries a valid, unexpired session cookie. */
bool auth_validate_cookie(httpd_req_t *req);

/** Convenience: passes when auth is disabled OR the request is authenticated. */
bool dashboard_auth_ok(httpd_req_t *req);

#endif /* MAIN_AUTH_H_ */
