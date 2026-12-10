/**
 * net_session.c -- the online server's session list, as a launcher asks it
 * (net_session.h; tools/online_server/server.py's 'X' 'P' 1 messages).
 *
 * A request is 'X' 'P' 1, its kind, the number the server sent this address
 * (zeros the first time), and its body. A server that has not sent this
 * address a number yet answers CHALLENGE with one, and the request goes again
 * with it. Answers: 'X' 'P' 1, their kind, their body.
 */
#include "net_session.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#include <windows.h>
typedef SOCKET sock_t;
#define SOCK_BAD INVALID_SOCKET
#define sock_close closesocket
#else
#include <sys/socket.h>
#include <netinet/in.h>
#include <arpa/inet.h>
#include <netdb.h>
#include <poll.h>
#include <unistd.h>
typedef int sock_t;
#define SOCK_BAD (-1)
#define sock_close close
#endif

enum { P_ANNOUNCE = 1, P_LIST, P_REVEAL, P_CHALLENGE, P_ROOMS, P_CODE, P_LISTED, P_ERROR };

#define DEFAULT_PORT "27630"
#define TRIES        6              /* a CHALLENGE costs one */
#define WAIT_MS      1000

/* ---- SHA-256 (FIPS 180-4), only for the password's hash ---- */

typedef struct { uint32_t h[8]; uint64_t len; uint8_t buf[64]; size_t used; } Sha256;

static const uint32_t k_sha[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5,
    0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
    0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85,
    0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3,
    0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2,
};

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(Sha256 *s, const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h, t1, t2;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = (uint32_t)p[i * 4] << 24 | (uint32_t)p[i * 4 + 1] << 16 | (uint32_t)p[i * 4 + 2] << 8 | p[i * 4 + 3];
    for (; i < 64; i++)
        w[i] = (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10)) + w[i - 7] +
               (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 16];
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3];
    e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (i = 0; i < 64; i++) {
        t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + k_sha[i] + w[i];
        t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d;
    s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

static void sha_init(Sha256 *s)
{
    static const uint32_t h0[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a,
                                    0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };
    memcpy(s->h, h0, sizeof h0);
    s->len = 0;
    s->used = 0;
}

static void sha_add(Sha256 *s, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;

    s->len += n;
    while (n--) {
        s->buf[s->used++] = *p++;
        if (s->used == 64) {
            sha_block(s, s->buf);
            s->used = 0;
        }
    }
}

static void sha_end(Sha256 *s, uint8_t out[32])
{
    uint64_t bits = s->len * 8;
    uint8_t one = 0x80, zero = 0, lenb[8];
    int i;

    sha_add(s, &one, 1);
    while (s->used != 56)
        sha_add(s, &zero, 1);
    for (i = 0; i < 8; i++)
        lenb[i] = (uint8_t)(bits >> (56 - 8 * i));
    sha_add(s, lenb, 8);
    for (i = 0; i < 8; i++) {
        out[i * 4] = (uint8_t)(s->h[i] >> 24); out[i * 4 + 1] = (uint8_t)(s->h[i] >> 16);
        out[i * 4 + 2] = (uint8_t)(s->h[i] >> 8); out[i * 4 + 3] = (uint8_t)s->h[i];
    }
}

void net_session_hash(const char *password, char out[NET_SESSION_HASH_LEN + 1])
{
    static const char hex[] = "0123456789abcdef";
    Sha256 s;
    uint8_t d[32];
    int i;

    sha_init(&s);
    sha_add(&s, "room:", 5);
    sha_add(&s, password ? password : "", password ? strlen(password) : 0);
    sha_end(&s, d);
    for (i = 0; i < NET_SESSION_HASH_LEN / 2; i++) {
        out[i * 2] = hex[d[i] >> 4];
        out[i * 2 + 1] = hex[d[i] & 15];
    }
    out[NET_SESSION_HASH_LEN] = 0;
}

/* ---- one request ---- */

static int sockets_up(void)
{
#ifdef _WIN32
    WSADATA wsa;
    return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
    return 1;
#endif
}

static void sockets_down(void)
{
#ifdef _WIN32
    WSACleanup();
#endif
}

static int wait_readable(sock_t s, int ms)
{
#ifdef _WIN32
    fd_set r;
    struct timeval tv;

    FD_ZERO(&r);
    FD_SET(s, &r);
    tv.tv_sec = ms / 1000;
    tv.tv_usec = (ms % 1000) * 1000;
    return select(0, &r, NULL, NULL, &tv) == 1;
#else
    struct pollfd q;

    q.fd = s; q.events = POLLIN; q.revents = 0;
    return poll(&q, 1, ms) == 1;
#endif
}

/* A sentence from the server's ERROR text, as the Mac launcher words it. */
static void server_says(const uint8_t *text, size_t n, char *err, size_t errn)
{
    char t[300];

    if (n >= sizeof t)
        n = sizeof t - 1;
    memcpy(t, text, n);
    t[n] = 0;
    if (n && t[n - 1] == '.')
        snprintf(err, errn, "%s", t);
    else
        snprintf(err, errn, "The server says: %s.", t);
}

/* Send one request and take its answer's body (ROOMS, CODE or LISTED) into
 * out; its length, or -1 and a sentence in err. */
static int ask(const char *server, int kind, const uint8_t *body, size_t bl, uint8_t *out, size_t outn,
               char *err, size_t errn)
{
    char host[160], port[16];
    const char *colon;
    struct addrinfo hint, *res = NULL;
    uint8_t req[1400], ans[2048];
    sock_t s;
    int tries, got = -1;

    err[0] = 0;
    snprintf(host, sizeof host, "%s", server ? server : "");
    snprintf(port, sizeof port, "%s", DEFAULT_PORT);
    colon = strrchr(host, ':');
    if (colon) {
        snprintf(port, sizeof port, "%s", colon + 1);
        host[colon - host] = 0;
    }
    if (!sockets_up()) {
        snprintf(err, errn, "Can't reach the server.");
        return -1;
    }
    memset(&hint, 0, sizeof hint);
    hint.ai_family = AF_UNSPEC;
    hint.ai_socktype = SOCK_DGRAM;
    if (!host[0] || getaddrinfo(host, port, &hint, &res) != 0 || !res) {
        snprintf(err, errn, "Can't find the server %s.", host);
        sockets_down();
        return -1;
    }
    s = socket(res->ai_family, SOCK_DGRAM, 0);
    if (s == SOCK_BAD || connect(s, res->ai_addr, (int)res->ai_addrlen) != 0) {
        freeaddrinfo(res);
        if (s != SOCK_BAD)
            sock_close(s);
        snprintf(err, errn, "Can't reach the server.");
        sockets_down();
        return -1;
    }
    freeaddrinfo(res);

    if (bl > sizeof req - 12)
        bl = sizeof req - 12;
    memset(req, 0, 12);
    req[0] = 'X'; req[1] = 'P'; req[2] = 1; req[3] = (uint8_t)kind;
    memcpy(req + 12, body, bl);
    for (tries = 0; tries < TRIES && got < 0 && !err[0]; tries++) {
        int n;

        if (send(s, (const char *)req, (int)(12 + bl), 0) < 0 || !wait_readable(s, WAIT_MS))
            continue;
        n = (int)recv(s, (char *)ans, (int)sizeof ans, 0);
        if (n < 4 || ans[0] != 'X' || ans[1] != 'P')
            continue;
        if (ans[3] == P_CHALLENGE && n >= 12) {
            memcpy(req + 4, ans + 4, 8);
            continue;
        }
        if (ans[3] == P_ERROR) {
            server_says(ans + 4, (size_t)(n - 4), err, errn);
            break;
        }
        got = n - 4 < (int)outn ? n - 4 : (int)outn;
        memcpy(out, ans + 4, (size_t)got);
    }
    sock_close(s);
    sockets_down();
    if (got < 0 && !err[0])
        snprintf(err, errn, "The server %s didn't answer (or is an older one without a session list).", server);
    return got;
}

/* ---- the three requests ---- */

int net_session_announce(const char *server, int mode, const char *code, const char *name,
                         const char *hash, char *err, size_t errn)
{
    uint8_t body[1 + 1 + 63 + 1 + NET_SESSION_NAME_MAX * 4 + 1 + NET_SESSION_HASH_LEN], ans[64];
    size_t cl = code ? strlen(code) : 0, nl, hl = hash ? strlen(hash) : 0, i = 0, k;

    if (!name || !*name)
        name = "Timeslip game";
    nl = strlen(name);
    if (cl > 63) cl = 63;
    if (nl > NET_SESSION_NAME_MAX * 4) nl = NET_SESSION_NAME_MAX * 4;
    if (hl != NET_SESSION_HASH_LEN) hl = 0;
    body[i++] = (uint8_t)mode;
    body[i++] = (uint8_t)cl;
    for (k = 0; k < cl; k++)
        body[i++] = (uint8_t)((code[k] >= 'A' && code[k] <= 'Z') ? code[k] - 'A' + 'a' : code[k]);
    body[i++] = (uint8_t)nl;
    memcpy(body + i, name, nl); i += nl;
    body[i++] = (uint8_t)hl;
    memcpy(body + i, hash ? hash : "", hl); i += hl;
    return ask(server, P_ANNOUNCE, body, i, ans, sizeof ans, err, errn) >= 0;
}

int net_session_list(const char *server, int mode, NetSessionRoom *rooms, int max, int *count,
                     char *err, size_t errn)
{
    uint8_t m = (uint8_t)mode, ans[2048];
    char text[2049], *line, *next;
    int n = ask(server, P_LIST, &m, 1, ans, sizeof ans, err, errn);

    *count = 0;
    if (n < 0)
        return 0;
    memcpy(text, ans, (size_t)n);
    text[n] = 0;
    for (line = text; line && *line && *count < max; line = next) {
        char *f[6];
        int k = 0;
        NetSessionRoom *r = &rooms[*count];

        next = strchr(line, '\n');
        if (next)
            *next++ = 0;
        f[k++] = line;
        while (k < 6 && (f[k] = strchr(f[k - 1], '\t')) != NULL)
            *f[k]++ = 0, k++;
        if (k < 6)
            continue;
        memset(r, 0, sizeof *r);
        snprintf(r->id, sizeof r->id, "%s", f[0]);
        snprintf(r->name, sizeof r->name, "%s", f[1]);
        r->players = atoi(f[2]);
        r->places = atoi(f[3]);
        r->locked = atoi(f[4]) != 0;
        r->mode = atoi(f[5]);
        (*count)++;
    }
    return 1;
}

int net_session_reveal(const char *server, const char *id, const char *hash, char *code, size_t coden,
                       char *err, size_t errn)
{
    uint8_t body[6 + 1 + NET_SESSION_HASH_LEN], ans[128];
    size_t il = id ? strlen(id) : 0, hl = hash ? strlen(hash) : 0, i = 0;
    int n;

    if (il > 6) il = 6;
    if (hl != NET_SESSION_HASH_LEN) hl = 0;
    memset(body, 0, sizeof body);
    memcpy(body, id ? id : "", il);
    i = 6;
    body[i++] = (uint8_t)hl;
    memcpy(body + i, hash ? hash : "", hl); i += hl;
    n = ask(server, P_REVEAL, body, i, ans, sizeof ans, err, errn);
    if (n < 0)
        return 0;
    if ((size_t)n >= coden)
        n = (int)coden - 1;
    memcpy(code, ans, (size_t)n);
    code[n] = 0;
    return 1;
}
