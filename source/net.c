#include "net.h"

#include <curl/curl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "harness.h"

#define USER_AGENT "SW2Tide/0.1 (Switch 2 homebrew)"

void netInit(void) { curl_global_init(CURL_GLOBAL_DEFAULT); }
void netExit(void) { curl_global_cleanup(); }

static size_t onData(char *p, size_t size, size_t n, void *user)
{
    NetResponse *r = user;
    size_t add = size * n;
    char *d = realloc(r->data, r->len + add + 1);
    if (!d) return 0;
    memcpy(d + r->len, p, add);
    r->data = d;
    r->len += add;
    d[r->len] = 0;
    return add;
}

static size_t onHeader(char *p, size_t size, size_t n, void *user)
{
    NetResponse *r = user;
    size_t len = size * n;
    if (len > 5 && strncasecmp(p, "etag:", 5) == 0) {
        size_t i = 5;
        while (i < len && p[i] == ' ') i++;
        size_t e = len;
        while (e > i && (p[e - 1] == '\r' || p[e - 1] == '\n' || p[e - 1] == ' ')) e--;
        snprintf(r->etag, sizeof r->etag, "%.*s", (int)(e - i), p + i);
    }
    return len;
}

static bool request(const char *method, const char *url, const char *form, const char *bearer, const char *userpwd,
                    const char *extra_header, NetResponse *out)
{
    memset(out, 0, sizeof *out);
    CURL *c = curl_easy_init();
    if (!c) {
        snprintf(out->error, sizeof out->error, "curl_easy_init failed");
        return false;
    }
    struct curl_slist *h = NULL;
    char auth[2200];
    if (bearer && *bearer) {
        snprintf(auth, sizeof auth, "Authorization: Bearer %s", bearer);
        h = curl_slist_append(h, auth);
    }
    if (extra_header && *extra_header) h = curl_slist_append(h, extra_header);
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 30L);
    curl_easy_setopt(c, CURLOPT_ACCEPT_ENCODING, "");
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, out->error);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onData);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    curl_easy_setopt(c, CURLOPT_HEADERFUNCTION, onHeader);
    curl_easy_setopt(c, CURLOPT_HEADERDATA, out);
    if (h) curl_easy_setopt(c, CURLOPT_HTTPHEADER, h);
    if (userpwd) curl_easy_setopt(c, CURLOPT_USERPWD, userpwd);
    if (strcmp(method, "POST") == 0) {
        curl_easy_setopt(c, CURLOPT_POST, 1L);
        curl_easy_setopt(c, CURLOPT_POSTFIELDS, form ? form : "");
    } else if (strcmp(method, "GET") != 0) {
        curl_easy_setopt(c, CURLOPT_CUSTOMREQUEST, method);
        if (form) curl_easy_setopt(c, CURLOPT_POSTFIELDS, form);
    }
    CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out->status);
    curl_easy_cleanup(c);
    curl_slist_free_all(h);
    if (!out->data) out->data = calloc(1, 1);
    if (rc != CURLE_OK) {
        if (!out->error[0]) snprintf(out->error, sizeof out->error, "%s", curl_easy_strerror(rc));
        LOG("net: %s %s -> curl error %d: %s", method, url, rc, out->error);
        return false;
    }
    return true;
}

bool netRequest(const char *method, const char *url, const char *form, const char *bearer, NetResponse *out)
{
    return request(method, url, form, bearer, NULL, NULL, out);
}

bool netRequestBasic(const char *method, const char *url, const char *form, const char *userpwd, NetResponse *out)
{
    return request(method, url, form, NULL, userpwd, NULL, out);
}

void netResponseFree(NetResponse *r)
{
    free(r->data);
    r->data = NULL;
    r->len = 0;
}

void netUrlEncode(char *out, size_t size, const char *s)
{
    static const char hex[] = "0123456789ABCDEF";
    size_t o = strlen(out);
    for (; *s && o + 4 < size; s++) {
        unsigned char c = (unsigned char)*s;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '-' ||
            c == '_' || c == '.' || c == '~') {
            out[o++] = (char)c;
        } else {
            out[o++] = '%';
            out[o++] = hex[c >> 4];
            out[o++] = hex[c & 15];
        }
    }
    out[o] = 0;
}

bool netRequestHeader(const char *method, const char *url, const char *form, const char *bearer, const char *header,
                      NetResponse *out)
{
    return request(method, url, form, bearer, NULL, header, out);
}

// ---------------------------------------------------------------- kept-open connections

struct NetConn {
    CURL *c;
};

NetConn *netConnNew(void)
{
    NetConn *n = calloc(1, sizeof *n);
    if (n) n->c = curl_easy_init();
    return n;
}

bool netConnGet(NetConn *conn, const char *url, NetResponse *out)
{
    if (!conn || !conn->c) return netRequest("GET", url, NULL, NULL, out);
    memset(out, 0, sizeof *out);
    CURL *c = conn->c;
    curl_easy_reset(c);  // keeps the open connection and TLS session
    curl_easy_setopt(c, CURLOPT_URL, url);
    curl_easy_setopt(c, CURLOPT_USERAGENT, USER_AGENT);
    curl_easy_setopt(c, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(c, CURLOPT_CONNECTTIMEOUT, 10L);
    curl_easy_setopt(c, CURLOPT_TIMEOUT, 20L);
    curl_easy_setopt(c, CURLOPT_TCP_KEEPALIVE, 1L);
    curl_easy_setopt(c, CURLOPT_ERRORBUFFER, out->error);
    curl_easy_setopt(c, CURLOPT_WRITEFUNCTION, onData);
    curl_easy_setopt(c, CURLOPT_WRITEDATA, out);
    CURLcode rc = curl_easy_perform(c);
    curl_easy_getinfo(c, CURLINFO_RESPONSE_CODE, &out->status);
    if (!out->data) out->data = calloc(1, 1);
    if (rc != CURLE_OK) {
        if (!out->error[0]) snprintf(out->error, sizeof out->error, "%s", curl_easy_strerror(rc));
        LOG("net: GET %s -> curl error %d: %s", url, rc, out->error);
        return false;
    }
    return true;
}

void netConnFree(NetConn *conn)
{
    if (!conn) return;
    if (conn->c) curl_easy_cleanup(conn->c);
    free(conn);
}
