// SPDX-License-Identifier: GPL-2.0-only
#include "http.h"

#include <errno.h>
#include <netdb.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>
#ifdef __SWITCH__
#include <switch.h>
#endif

#define MAX_URL 4096
#define MAX_REDIRECTS 5
#define TIMEOUT_SECONDS 20

typedef struct {
    int socket;
    bool tls;
#ifdef __SWITCH__
    SslContext context;
    SslConnection connection;
    bool ssl_open, context_open, connection_open;
#endif
    char buffer[0x8000];
    size_t used, size;
} Connection;

typedef struct {
    bool tls;
    char host[256], port[8];
    const char* path;
} Url;

static bool parseUrl(const char* text, Url* url) {
    url->tls = !strncmp(text, "https://", 8);
    if (!url->tls && strncmp(text, "http://", 7)) return false;
    text += url->tls ? 8 : 7;
    const size_t authority = strcspn(text, "/?#");
    const char* colon = memchr(text, ':', authority);
    const size_t host = colon ? (size_t)(colon - text) : authority;
    const size_t port = colon ? authority - host - 1 : 0;
    if (!host || host >= sizeof(url->host) || port >= sizeof(url->port)) return false;
    memcpy(url->host, text, host);
    url->host[host] = '\0';
    strcpy(url->port, url->tls ? "443" : "80");
    if (port) {
        memcpy(url->port, colon + 1, port);
        url->port[port] = '\0';
    }
    url->path = text[authority] == '/' ? text + authority : "/";
    return !strpbrk(url->path, " \r\n");
}

//-----------------------------------------------------------------------------
// The connection
//-----------------------------------------------------------------------------

/// TLS comes from the system's ssl service, which checks the certificate
/// against its own list of authorities and the host name.
/// *code says why it failed.
static bool startTls(Connection* c, const char* host, unsigned* code) {
#ifdef __SWITCH__
    Result rc = sslInitialize(1);
    c->ssl_open = R_SUCCEEDED(rc);
    if (c->ssl_open) rc = sslCreateContext(&c->context, SslVersion_Auto);
    c->context_open = R_SUCCEEDED(rc);
    if (c->context_open) rc = sslContextCreateConnection(&c->context, &c->connection);
    c->connection_open = R_SUCCEEDED(rc);
    *code = rc;
    if (!c->connection_open) return false;
    // The service works on a copy of the socket and may return ours.
    const int returned = socketSslConnectionSetSocketDescriptor(&c->connection, c->socket);
    if (returned < 0 && errno != ENOENT) return false;
    c->socket = returned;
    rc = sslConnectionSetHostName(&c->connection, host, (u32)strlen(host));
    if (R_SUCCEEDED(rc)) rc = sslConnectionDoHandshake(&c->connection, NULL, NULL, NULL, 0);
    if (R_FAILED(rc)) {
        // Names the problem when it is the certificate.
        const Result verify = sslConnectionGetVerifyCertError(&c->connection);
        if (R_FAILED(verify)) rc = verify;
    }
    *code = rc;
    return R_SUCCEEDED(rc);
#else
    (void)c;
    (void)host;
    *code = 0;
    return false;
#endif
}

static void disconnect(Connection* c) {
#ifdef __SWITCH__
    if (c->connection_open) sslConnectionClose(&c->connection);
    if (c->context_open) sslContextClose(&c->context);
    if (c->ssl_open) sslExit();
#endif
    if (c->socket >= 0) close(c->socket);
    free(c);
}

static Connection* connectTo(const Url* url, char* error, size_t error_size) {
    Connection* c = calloc(1, sizeof(*c));
    if (!c) {
        snprintf(error, error_size, "Out of memory.");
        return NULL;
    }
    c->socket = -1;
    c->tls = url->tls;
    struct addrinfo hints = {0}, *addresses = NULL;
    hints.ai_family = AF_INET;
    hints.ai_socktype = SOCK_STREAM;
    if (getaddrinfo(url->host, url->port, &hints, &addresses)) {
        snprintf(error, error_size, "%s was not found. Is the console online?", url->host);
        disconnect(c);
        return NULL;
    }
    const struct timeval timeout = {TIMEOUT_SECONDS, 0};
    for (const struct addrinfo* a = addresses; a && c->socket < 0; a = a->ai_next) {
        c->socket = socket(a->ai_family, a->ai_socktype, a->ai_protocol);
        if (c->socket < 0) continue;
        setsockopt(c->socket, SOL_SOCKET, SO_RCVTIMEO, &timeout, sizeof(timeout));
        setsockopt(c->socket, SOL_SOCKET, SO_SNDTIMEO, &timeout, sizeof(timeout));
        if (connect(c->socket, a->ai_addr, a->ai_addrlen)) {
            close(c->socket);
            c->socket = -1;
        }
    }
    freeaddrinfo(addresses);
    if (c->socket < 0) {
        snprintf(error, error_size, "Could not connect to %s:%s.", url->host, url->port);
        disconnect(c);
        return NULL;
    }
    unsigned code = 0;
    if (c->tls && !startTls(c, url->host, &code)) {
        snprintf(error, error_size, "No secure connection to %s (0x%x). Is the console's clock "
                 "right?", url->host, code);
        disconnect(c);
        return NULL;
    }
    return c;
}

static bool sendAll(Connection* c, const char* bytes, size_t size) {
    while (size) {
        size_t sent = 0;
#ifdef __SWITCH__
        u32 written = 0;
        if (c->tls) {
            if (R_FAILED(sslConnectionWrite(&c->connection, bytes, (u32)size, &written))) return false;
            sent = written;
        } else
#endif
        {
            const ssize_t rc = send(c->socket, bytes, size, 0);
            if (rc > 0) sent = (size_t)rc;
        }
        if (!sent) return false;
        bytes += sent;
        size -= sent;
    }
    return true;
}

/// Fills the empty buffer. 1: bytes arrived, 0: the server closed, -1: failure.
static int fill(Connection* c) {
    c->used = c->size = 0;
#ifdef __SWITCH__
    if (c->tls) {
        u32 received = 0;
        if (R_FAILED(sslConnectionRead(&c->connection, c->buffer, sizeof(c->buffer), &received)))
            return -1;
        c->size = received;
        return received != 0;
    }
#endif
    const ssize_t rc = recv(c->socket, c->buffer, sizeof(c->buffer), 0);
    if (rc > 0) c->size = (size_t)rc;
    return rc > 0 ? 1 : rc ? -1 : 0;
}

/// Reads a line without its end.
static bool readLine(Connection* c, char* line, size_t capacity) {
    size_t length = 0;
    for (;;) {
        if (c->used == c->size && fill(c) <= 0) return false;
        const char next = c->buffer[c->used++];
        if (next == '\n') break;
        if (length + 1 >= capacity) return false;
        line[length++] = next;
    }
    if (length && line[length - 1] == '\r') length--;
    line[length] = '\0';
    return true;
}

/// Passes size bytes on, or with UINT64_MAX all until the server closes.
static bool readBody(Connection* c, uint64_t size, HttpSink sink, void* context) {
    while (size) {
        if (c->used == c->size) {
            const int rc = fill(c);
            if (rc <= 0) return !rc && size == UINT64_MAX;
        }
        size_t part = c->size - c->used;
        if (part > size) part = (size_t)size;
        if (!sink(context, c->buffer + c->used, part)) return false;
        c->used += part;
        if (size != UINT64_MAX) size -= part;
    }
    return true;
}

static bool readChunks(Connection* c, HttpSink sink, void* context) {
    char line[256];
    for (;;) {
        if (!readLine(c, line, sizeof(line))) return false;
        char* end = line;
        errno = 0;
        const unsigned long long size = strtoull(line, &end, 16);
        if (end == line || errno || size > INT64_MAX) return false;
        // Whatever follows the last chunk is not needed.
        if (!size) return true;
        if (!readBody(c, size, sink, context) || !readLine(c, line, sizeof(line)) || line[0])
            return false;
    }
}

//-----------------------------------------------------------------------------
// Requests
//-----------------------------------------------------------------------------

/// Makes one request. A redirect's target replaces url, with *redirected.
static bool request(char* url, HttpSink sink, void* context, bool* redirected, char* error,
                    size_t error_size) {
    Url target;
    if (!parseUrl(url, &target)) {
        snprintf(error, error_size, "The update address is not valid.");
        return false;
    }
    Connection* c = connectTo(&target, error, error_size);
    if (!c) return false;

    static char line[MAX_URL + 512];
    const int length = snprintf(line, sizeof(line),
        "GET %s HTTP/1.1\r\nHost: %s%s%s\r\nUser-Agent: KaiHEN-Updater\r\nAccept: */*\r\n"
        "Connection: close\r\n\r\n", target.path, target.host,
        strcmp(target.port, target.tls ? "443" : "80") ? ":" : "",
        strcmp(target.port, target.tls ? "443" : "80") ? target.port : "");
    bool ok = length > 0 && (size_t)length < sizeof(line) && sendAll(c, line, (size_t)length) &&
        readLine(c, line, sizeof(line)) && !strncmp(line, "HTTP/1.", 7);
    const int status = ok && strlen(line) > 9 ? atoi(line + 9) : 0;

    uint64_t size = UINT64_MAX;
    bool chunked = false;
    char location[MAX_URL] = "";
    while (ok && (ok = readLine(c, line, sizeof(line))) && line[0]) {
        char* value = strchr(line, ':');
        if (!value) continue;
        *value++ = '\0';
        value += strspn(value, " \t");
        if (!strcasecmp(line, "Content-Length")) size = strtoull(value, NULL, 10);
        else if (!strcasecmp(line, "Transfer-Encoding")) chunked = !strcasecmp(value, "chunked");
        else if (!strcasecmp(line, "Location") && strlen(value) < sizeof(location))
            strcpy(location, value);
    }
    if (!ok) {
        snprintf(error, error_size, "%s did not answer.", target.host);
    } else if (status >= 301 && status <= 308 && location[0]) {
        // Never from a secure address to one that is not.
        ok = !target.tls || !strncmp(location, "https://", 8);
        if (!ok) snprintf(error, error_size, "%s sent an unsafe address.", target.host);
        *redirected = ok;
        if (ok) strcpy(url, location);
    } else if (status != 200) {
        ok = false;
        snprintf(error, error_size, "%s answered with error %d.", target.host, status);
    } else {
        ok = chunked ? readChunks(c, sink, context) : readBody(c, size, sink, context);
        if (!ok) snprintf(error, error_size, "The download from %s stopped early.", target.host);
    }
    disconnect(c);
    return ok;
}

bool httpGet(const char* address, HttpSink sink, void* context, char* error, size_t error_size) {
    static char url[MAX_URL];
    if (strlen(address) >= sizeof(url)) {
        snprintf(error, error_size, "The update address is too long.");
        return false;
    }
    strcpy(url, address);
    for (int i = 0; i <= MAX_REDIRECTS; i++) {
        bool redirected = false;
        if (!request(url, sink, context, &redirected, error, error_size)) return false;
        if (!redirected) return true;
    }
    snprintf(error, error_size, "The server redirects too often.");
    return false;
}
