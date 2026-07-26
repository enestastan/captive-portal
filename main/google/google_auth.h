#pragma once

#include "esp_err.h"

/* Google service-account authentication (JWT-bearer flow, RFC 7523).
 *
 * Signs a short-lived RS256 JWT with the embedded service-account private key
 * and exchanges it at the token endpoint for an OAuth 2.0 access token.  There
 * is no user consent step and nothing to refresh interactively — this is the
 * server-to-server equivalent of what Apps Script did implicitly.
 *
 * The private key lives in main/certs/google_sa_key.pem (gitignored, embedded
 * into the binary by main/CMakeLists.txt).
 */

/* Initialise PSA crypto.  Call once before any token request. */
esp_err_t google_auth_init (void);

/* Return a valid access token, minting a new one only when the cached token is
 * absent or within GOOGLE_AUTH_RENEW_MARGIN of expiry.
 *
 * On success |*out_token| points at module-owned storage — do not free it, and
 * do not hold it across calls.  Internally serialised by a mutex, but signing
 * needs a roomy stack (RSA-2048 + TLS): call only from a task with >=16 KB.
 * Requires the clock to be SNTP-synced, since the JWT carries iat/exp.
 */
esp_err_t google_auth_get_token (const char **out_token);

/* Drop the cached token so the next call re-authenticates.  Use after a 401. */
void google_auth_invalidate (void);
