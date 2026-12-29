#include "ui/net.h"

#include <curl/curl.h>
#include <inkview.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "core/abs_api.h"
#include "core/i18n.h"
#include "ui/log.h"

#define ABS_HTTP_TIMEOUT_S      30L
#define ABS_HTTP_CONNECT_TIME_S 15L
#define ABS_HTTP_FIRST_TRY_S    8L     /* to connect, when there is a second try */

typedef struct {
    abs_http_response *res;
    size_t max_bytes;
    int    overflowed;
} write_ctx;

static size_t write_cb(char *ptr, size_t size, size_t nmemb, void *userdata)
{
    write_ctx *ctx = (write_ctx *)userdata;
    size_t incoming = size * nmemb;

    if (ctx->res->len + incoming > ctx->max_bytes) {
        ctx->overflowed = 1;
        return 0;  /* aborts the transfer */
    }

    char *grown = realloc(ctx->res->data, ctx->res->len + incoming + 1);
    if (grown == NULL) return 0;

    memcpy(grown + ctx->res->len, ptr, incoming);
    ctx->res->data = grown;
    ctx->res->len += incoming;
    ctx->res->data[ctx->res->len] = '\0';

    return incoming;
}

int abs_net_connect(char *err, size_t err_size)
{
    if (QueryNetwork() & NET_CONNECTED) {
        abs_log("network already up");
        return 1;
    }

    abs_log("dialling network");
    int rc = NetConnect(NULL);
    if (rc != NET_OK) {
        const char *msg = NetError(rc);
        abs_log("NetConnect failed: %d (%s)", rc, msg ? msg : "?");
        if (err != NULL && err_size > 0) {
            snprintf(err, err_size, "%s", msg ? msg : tr("Could not connect to Wi-Fi."));
        }
        return 0;
    }

    abs_log("network up");
    return 1;
}

/* What went wrong, for the user; the log gets the words of curl. */
const char *abs_curl_message(CURLcode rc)
{
    switch (rc) {
    case CURLE_COULDNT_RESOLVE_HOST:
        return tr("The address of the server was not found.");
    case CURLE_COULDNT_CONNECT:
        return tr("The server cannot be reached.");
    case CURLE_OPERATION_TIMEDOUT:
        return tr("The server did not answer in time.");
#if CURLE_SSL_CACERT != CURLE_PEER_FAILED_VERIFICATION
    case CURLE_SSL_CACERT:
#endif
    case CURLE_PEER_FAILED_VERIFICATION:
        /* Overwhelmingly the self-hosted case: name the fix, not the errno. */
        return tr("Certificate not trusted. For a self-signed server, set "
                  "insecure=1 in abs_client.cfg.");
    default:
        return tr("The connection was interrupted.");
    }
}

/*
 * Was the server never reached? Then nothing was sent and any request, not only
 * a GET, can be sent again.
 */
static int never_connected(CURL *curl, CURLcode rc)
{
    double connected = 0;

    if (rc == CURLE_COULDNT_RESOLVE_HOST || rc == CURLE_COULDNT_CONNECT) return 1;
    if (rc != CURLE_OPERATION_TIMEDOUT) return 0;
    curl_easy_getinfo(curl, CURLINFO_PRETRANSFER_TIME, &connected);
    return connected <= 0;
}

/*
 * After sleep, or after another app had it, Wi-Fi can report itself connected
 * while nothing gets through yet. So the first failure gets a second try. Once
 * the server is known to be away there is just one, or every cover on a page
 * would wait twice.
 */
static CURLcode perform(CURL *curl)
{
    static int away;

    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT,
                     away ? ABS_HTTP_CONNECT_TIME_S : ABS_HTTP_FIRST_TRY_S);
    CURLcode rc = curl_easy_perform(curl);

    if (!away && never_connected(curl, rc)) {
        abs_log("no connection: %d (%s), trying again", rc, curl_easy_strerror(rc));
        int net = NetConnect(NULL);
        abs_log("NetConnect -> %d", net);
        curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, ABS_HTTP_CONNECT_TIME_S);
        rc = curl_easy_perform(curl);
    }

    away = never_connected(curl, rc);
    return rc == CURLE_OPERATION_TIMEDOUT && away ? CURLE_COULDNT_CONNECT : rc;
}

/*
 * One request path for every verb, so timeouts, TLS policy, redirect limits
 * and the response cap cannot drift apart between GET and POST.
 */
static int http_request(const abs_config *cfg, const char *url, const char *body,
                        const char *bearer, abs_http_response *res,
                        size_t max_bytes, const char *method)
{
    memset(res, 0, sizeof *res);

    CURL *curl = curl_easy_init();
    if (curl == NULL) {
        snprintf(res->error, sizeof res->error, "%s", tr("Out of memory."));
        return 0;
    }

    char auth[ABS_MAX_TOKEN + 64];
    struct curl_slist *headers = NULL;
    struct curl_slist *appended = NULL;

    /* curl_slist_append returns NULL on failure and strands the existing list,
     * so keep the old head and bail rather than sending an unauthenticated
     * request. */
    if (bearer != NULL && bearer[0] != '\0' &&
        abs_auth_header_token(bearer, auth, sizeof auth) > 0) {
        appended = curl_slist_append(headers, auth);
        if (appended == NULL) goto header_failure;
        headers = appended;
    }

    appended = curl_slist_append(headers, "Accept: application/json");
    if (appended == NULL) goto header_failure;
    headers = appended;

    if (body != NULL) {
        appended = curl_slist_append(headers, "Content-Type: application/json");
        if (appended == NULL) goto header_failure;
        headers = appended;
    }

    write_ctx ctx = { res, max_bytes, 0 };

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_HTTPHEADER, headers);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, ABS_HTTP_TIMEOUT_S);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "AudioPocketShelf");

    if (body != NULL) {
        curl_easy_setopt(curl, CURLOPT_POST, 1L);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDS, body);
        curl_easy_setopt(curl, CURLOPT_POSTFIELDSIZE, (long)strlen(body));
        if (method != NULL) {
            curl_easy_setopt(curl, CURLOPT_CUSTOMREQUEST, method);
        }
    }

    if (cfg->insecure) {
        /* Opt-in, for a self-signed certificate on a server the user controls. */
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYPEER, 0L);
        curl_easy_setopt(curl, CURLOPT_SSL_VERIFYHOST, 0L);
    }

    abs_log("%s %s", method ? method : (body ? "POST" : "GET"),
            abs_log_redact_url(url));
    CURLcode rc = perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &res->status);

    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);

    if (rc != CURLE_OK) {
        if (ctx.overflowed) {
            snprintf(res->error, sizeof res->error, "%s", tr("The reply is too large."));
        } else {
            snprintf(res->error, sizeof res->error, "%s", abs_curl_message(rc));
        }
        abs_log("curl failed: %d (%s)", rc, curl_easy_strerror(rc));
        abs_http_free(res);
        return 0;
    }

    abs_log("HTTP %ld, %lu bytes", res->status, (unsigned long)res->len);
    return 1;

header_failure:
    curl_slist_free_all(headers);
    curl_easy_cleanup(curl);
    snprintf(res->error, sizeof res->error, "%s", tr("Out of memory."));
    return 0;
}

int abs_http_get(const abs_config *cfg, const char *url,
                 abs_http_response *res, size_t max_bytes)
{
    return http_request(cfg, url, NULL, cfg->token, res, max_bytes, NULL);
}

int abs_http_get_auth(const abs_config *cfg, const char *url, const char *bearer,
                      abs_http_response *res, size_t max_bytes)
{
    return http_request(cfg, url, NULL, bearer, res, max_bytes, NULL);
}

int abs_http_post_json(const abs_config *cfg, const char *url, const char *body,
                       const char *bearer, abs_http_response *res, size_t max_bytes)
{
    return http_request(cfg, url, body, bearer, res, max_bytes, NULL);
}

int abs_http_patch_json(const abs_config *cfg, const char *url, const char *body,
                        const char *bearer, abs_http_response *res, size_t max_bytes)
{
    return http_request(cfg, url, body, bearer, res, max_bytes, "PATCH");
}

void abs_http_free(abs_http_response *res)
{
    free(res->data);
    res->data = NULL;
    res->len = 0;
}

/*
 * A public file over HTTPS, for updates. Nothing of the user's goes along: not
 * the key, and not insecure=1 either. `ca` is a list of certificates.
 */
static int fetch_public(const char *url, const char *ca, FILE *file,
                        write_ctx *ctx, char *error, size_t error_size)
{
    long status = 0;
    CURL *curl = curl_easy_init();

    if (curl == NULL) {
        snprintf(error, error_size, "Could not initialise HTTP client.");
        return 0;
    }

    curl_easy_setopt(curl, CURLOPT_URL, url);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, "AudioPocketShelf");
    curl_easy_setopt(curl, CURLOPT_CAINFO, ca);
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 5L);
    curl_easy_setopt(curl, CURLOPT_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_REDIR_PROTOCOLS, (long)CURLPROTO_HTTPS);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, ABS_HTTP_CONNECT_TIME_S);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 120L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_FAILONERROR, 1L);
    if (file != NULL) {
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, file);
    } else {
        curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, write_cb);
        curl_easy_setopt(curl, CURLOPT_WRITEDATA, ctx);
    }

    CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &status);
    if (rc != CURLE_OK) {
        snprintf(error, error_size, "%s (%d, HTTP %ld)", curl_easy_strerror(rc),
                 (int)rc, status);
    }
    curl_easy_cleanup(curl);
    return rc == CURLE_OK;
}

char *abs_http_fetch_text(const char *url, const char *ca, char *error,
                          size_t error_size)
{
    abs_http_response res;
    memset(&res, 0, sizeof res);
    write_ctx ctx = { &res, 1024 * 1024, 0 };

    if (!fetch_public(url, ca, NULL, &ctx, error, error_size)) abs_http_free(&res);
    return res.data;
}

int abs_http_fetch_file(const char *url, const char *ca, const char *path,
                        char *error, size_t error_size)
{
    FILE *f = fopen(path, "wb");
    if (f == NULL) {
        snprintf(error, error_size, "cannot write %s", path);
        return 0;
    }

    int ok = fetch_public(url, ca, f, NULL, error, error_size);
    if (fclose(f) != 0 && ok) {
        snprintf(error, error_size, "cannot write %s", path);
        ok = 0;
    }
    if (!ok) remove(path);
    return ok;
}

const char *abs_http_status_message(long status)
{
    if (status == 401 || status == 403) {
        return tr("The server rejected the key of this reader.");
    }
    if (status == 404) {
        return tr("Not found. Check the server address.");
    }
    if (status >= 500) {
        return tr("The server reported an error.");
    }
    if (status >= 400) {
        return tr("The server refused the request.");
    }
    return NULL;
}
