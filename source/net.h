#pragma once
#include <stdbool.h>
#include <stddef.h>

typedef struct {
    char *data;  // NUL-terminated
    size_t len;
    long status;  // HTTP status, 0 if the request never got an answer
    char etag[128];  // the ETag response header, "" if none
    char error[256];
} NetResponse;

void netInit(void);
void netExit(void);

// method: "GET", "POST" or another verb such as "DELETE". form: an x-www-form-urlencoded body for POST, or NULL.
// bearer: an access token for the Authorization header, or NULL.
bool netRequest(const char *method, const char *url, const char *form, const char *bearer, NetResponse *out);
// Same, with HTTP basic auth ("id:secret") instead of a bearer token.
// Same as netRequest with one extra "Name: value" header.
bool netRequestHeader(const char *method, const char *url, const char *form, const char *bearer, const char *header,
                      NetResponse *out);
bool netRequestBasic(const char *method, const char *url, const char *form, const char *userpwd, NetResponse *out);
void netResponseFree(NetResponse *r);

// Appends s to out, %-encoded for a URL query.
void netUrlEncode(char *out, size_t size, const char *s);

// A kept-open connection for many GETs from one thread (keep-alive, TLS reuse).
typedef struct NetConn NetConn;
NetConn *netConnNew(void);
bool netConnGet(NetConn *conn, const char *url, NetResponse *out);
void netConnFree(NetConn *conn);
