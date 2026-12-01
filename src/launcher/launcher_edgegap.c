/* launcher_edgegap.c: an online server from Edgegap or a lobby (launcher_edgegap.h).
 *
 * The same calls as edgegap-kit's edgegap.py and edgegap_client.m: a deployment placed by the player's
 * public address (POST /v2/deployments), followed (GET /v1/status/<id>) until it is ready, its address
 * (the fqdn and the external port Edgegap picked), stopped (DELETE /v1/stop/<id>); and a lobby's sessions
 * (POST/GET /v1/sessions/<game>, the passphrase as a Bearer). EDGEGAP_API_URL names another API base and
 * EDGEGAP_PUBLIC_IP this computer's address (tests).
 *
 * Requests go through the system's curl, as the launcher's artwork does (curl.exe on Windows 10 and
 * later). Everything a request says, the Authorization header included, is written to curl's standard
 * input as its configuration (--config -), so no token or passphrase is ever on a command line. */
#include "launcher_edgegap.h"
#include "launcher.h"

#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#ifdef _WIN32
#include <windows.h>
#else
#include <fcntl.h>
#include <signal.h>
#include <spawn.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <time.h>
#include <unistd.h>
extern char **environ;
#endif

#ifndef LAUNCHER_BRAND
#define LAUNCHER_BRAND "recompose"
#endif

EgJob eg_job;

/* ------------------------------------------------------------------ small things */

static void eg_sleep_ms(int ms)
{
#ifdef _WIN32
    Sleep((DWORD)ms);
#else
    struct timespec t = { ms / 1000, (long)(ms % 1000) * 1000000L };
    nanosleep(&t, NULL);
#endif
}

static void copy_str(char *out, size_t n, const char *s)
{
    if (n)
        snprintf(out, n, "%s", s ? s : "");
}

static void trim(char *s)
{
    size_t n = strlen(s), i = 0;
    while (n && isspace((unsigned char)s[n - 1])) s[--n] = '\0';
    while (s[i] && isspace((unsigned char)s[i])) i++;
    if (i) memmove(s, s + i, n - i + 1);
}

/* `s` inside a curl configuration's double quotes, or JSON's: \ and " escaped, controls dropped. */
static void quoted(char *out, size_t n, const char *s)
{
    size_t k = 0;
    for (; s && *s && k + 3 < n; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '\\' || c == '"') { out[k++] = '\\'; out[k++] = (char)c; }
        else if (c >= 32) out[k++] = (char)c;
    }
    out[k] = '\0';
}

/* ------------------------------------------------------------------ JSON, just enough to read answers */

static const char *ws(const char *p) { while (p && isspace((unsigned char)*p)) p++; return p; }

static const char *skip_string(const char *p)          /* at the opening quote; after the closing one */
{
    for (p++; *p && *p != '"'; p++)
        if (*p == '\\' && p[1]) p++;
    return *p ? p + 1 : p;
}

static const char *skip_value(const char *p)
{
    int depth = 0;
    p = ws(p);
    if (*p == '"') return skip_string(p);
    if (*p != '{' && *p != '[') {
        while (*p && *p != ',' && *p != '}' && *p != ']' && !isspace((unsigned char)*p)) p++;
        return p;
    }
    for (; *p; p++) {
        if (*p == '"') { p = skip_string(p) - 1; continue; }
        if (*p == '{' || *p == '[') depth++;
        else if ((*p == '}' || *p == ']') && --depth == 0) return p + 1;
    }
    return p;
}

static void string_value(const char *p, char *out, size_t n)   /* p at the opening quote */
{
    size_t k = 0;
    for (p++; *p && *p != '"' && k + 1 < n; p++) {
        if (*p == '\\' && p[1]) {
            p++;
            out[k++] = *p == 'n' ? '\n' : *p == 't' ? '\t' : *p == 'u' ? '?' : *p;
            if (*p == 'u') { int i; for (i = 0; i < 4 && p[1]; i++) p++; }
        } else out[k++] = *p;
    }
    out[k] = '\0';
}

/* The object member named `key` (len), its value's start; NULL when there is none. */
static const char *member(const char *obj, const char *key, size_t len)
{
    const char *p = ws(obj);
    char name[96];
    if (*p != '{') return NULL;
    p = ws(p + 1);
    while (*p == '"') {
        string_value(p, name, sizeof name);
        p = ws(skip_string(p));
        if (*p != ':') return NULL;
        p = ws(p + 1);
        if (strlen(name) == len && !strncmp(name, key, len)) return p;
        p = ws(skip_value(p));
        if (*p == ',') p = ws(p + 1);
    }
    return NULL;
}

int eg_json_get(const char *json, const char *path, char *out, size_t n)
{
    const char *p = json, *seg = path;
    if (!json || !path) return 0;
    for (;;) {
        const char *dot = strchr(seg, '.');
        size_t len = dot ? (size_t)(dot - seg) : strlen(seg);
        if (!(p = member(p, seg, len))) return 0;
        if (!dot) break;
        seg = dot + 1;
    }
    p = ws(p);
    if (*p == '"') string_value(p, out, n);
    else {
        const char *e = skip_value(p);
        size_t k = (size_t)(e - p) < n ? (size_t)(e - p) : n - 1;
        memcpy(out, p, k); out[k] = '\0';
    }
    return 1;
}

/* The first member's name of the object at `path`. */
static int first_key(const char *json, const char *path, char *out, size_t n)
{
    const char *p = json, *seg = path;
    for (;;) {
        const char *dot = strchr(seg, '.');
        size_t len = dot ? (size_t)(dot - seg) : strlen(seg);
        if (!(p = member(p, seg, len))) return 0;
        if (!dot) break;
        seg = dot + 1;
    }
    p = ws(p);
    if (*p != '{') return 0;
    p = ws(p + 1);
    if (*p != '"') return 0;
    string_value(p, out, n);
    return 1;
}

/* ------------------------------------------------------------------ one request, through curl */

/* method, url, an Authorization header (or NULL), a JSON body (or NULL). The answer's body in `body` and
 * its HTTP status returned; 0 when nothing answered (`body` then says why). */
static int http(const char *method, const char *url, const char *auth, const char *json, char *body, size_t n)
{
    char cfg[8192], q[4096];
    size_t len;
    int k, status = 0;

    quoted(q, sizeof q, url);
    k = snprintf(cfg, sizeof cfg, "url = \"%s\"\nrequest = \"%s\"\nsilent\nmax-time = 25\nconnect-timeout = 10\n"
                 "header = \"Accept: application/json\"\nheader = \"User-Agent: edgegap-kit/1\"\n"
                 "write-out = \"\\n%%{http_code}\"\n", q, method);
    if (auth && *auth && k > 0 && (size_t)k < sizeof cfg) {
        quoted(q, sizeof q, auth);
        k += snprintf(cfg + k, sizeof cfg - (size_t)k, "header = \"Authorization: %s\"\n", q);
    }
    if (json && k > 0 && (size_t)k < sizeof cfg) {
        quoted(q, sizeof q, json);
        k += snprintf(cfg + k, sizeof cfg - (size_t)k, "header = \"Content-Type: application/json\"\ndata = \"%s\"\n", q);
    }
    if (k <= 0 || (size_t)k >= sizeof cfg) { copy_str(body, n, "The request was too long."); return 0; }
    body[0] = '\0';
    len = 0;
#ifdef _WIN32
    {
        SECURITY_ATTRIBUTES sa = { sizeof sa, NULL, TRUE };
        HANDLE in_r = NULL, in_w = NULL, out_r = NULL, out_w = NULL;
        STARTUPINFOA si; PROCESS_INFORMATION pi; DWORD got, put;
        char cmd[] = "curl.exe --config -";
        if (!CreatePipe(&in_r, &in_w, &sa, 0) || !CreatePipe(&out_r, &out_w, &sa, 0)) {
            copy_str(body, n, "Couldn't start curl."); return 0;
        }
        SetHandleInformation(in_w, HANDLE_FLAG_INHERIT, 0);
        SetHandleInformation(out_r, HANDLE_FLAG_INHERIT, 0);
        memset(&si, 0, sizeof si); si.cb = sizeof si; si.dwFlags = STARTF_USESTDHANDLES;
        si.hStdInput = in_r; si.hStdOutput = out_w; si.hStdError = GetStdHandle(STD_ERROR_HANDLE);
        if (!CreateProcessA(NULL, cmd, NULL, NULL, TRUE, CREATE_NO_WINDOW, NULL, NULL, &si, &pi)) {
            CloseHandle(in_r); CloseHandle(in_w); CloseHandle(out_r); CloseHandle(out_w);
            copy_str(body, n, "Couldn't start curl (Windows 10 and later have it)."); return 0;
        }
        CloseHandle(in_r); CloseHandle(out_w);
        WriteFile(in_w, cfg, (DWORD)strlen(cfg), &put, NULL);
        CloseHandle(in_w);
        while (len + 1 < n && ReadFile(out_r, body + len, (DWORD)(n - 1 - len), &got, NULL) && got) len += got;
        CloseHandle(out_r);
        WaitForSingleObject(pi.hProcess, 30000);
        CloseHandle(pi.hProcess); CloseHandle(pi.hThread);
    }
#else
    {
        int in[2], out[2];
        pid_t pid;
        ssize_t got;
        posix_spawn_file_actions_t fa;
        char *argv[] = { "curl", "--config", "-", NULL };
        if (pipe(in) || pipe(out)) { copy_str(body, n, "Couldn't start curl."); return 0; }
        posix_spawn_file_actions_init(&fa);
        posix_spawn_file_actions_adddup2(&fa, in[0], 0);
        posix_spawn_file_actions_adddup2(&fa, out[1], 1);
        posix_spawn_file_actions_addclose(&fa, in[1]);
        posix_spawn_file_actions_addclose(&fa, out[0]);
        if (posix_spawnp(&pid, "curl", &fa, NULL, argv, environ) != 0) {
            posix_spawn_file_actions_destroy(&fa);
            close(in[0]); close(in[1]); close(out[0]); close(out[1]);
            copy_str(body, n, "Couldn't start curl: install it to reach an online server's host."); return 0;
        }
        posix_spawn_file_actions_destroy(&fa);
        close(in[0]); close(out[1]);
        {   /* (a curl that quits early must not take the launcher with it) */
            void (*old)(int) = signal(SIGPIPE, SIG_IGN);
            (void)!write(in[1], cfg, strlen(cfg));
            signal(SIGPIPE, old);
        }
        close(in[1]);
        while (len + 1 < n && (got = read(out[0], body + len, n - 1 - len)) > 0) len += (size_t)got;
        close(out[0]);
        waitpid(pid, NULL, 0);
    }
#endif
    body[len] = '\0';
    {   /* the last line is the status curl wrote out */
        char *nl = strrchr(body, '\n');
        if (!nl) { copy_str(body, n, "No answer."); return 0; }
        status = atoi(nl + 1);
        *nl = '\0';
    }
    if (!status) {
        char host[160]; const char *h = strstr(url, "://"); size_t i = 0;
        for (h = h ? h + 3 : url; *h && *h != '/' && i + 1 < sizeof host; h++) host[i++] = *h;
        host[i] = '\0';
        snprintf(body, n, "Couldn't reach %s.", host);
    }
    return status;
}

static void message_of(const char *body, const char *fallback, char *out, size_t n)
{
    static const char *const keys[] = { "message", "error", "detail", "error_detail" };
    size_t i;
    for (i = 0; i < sizeof keys / sizeof *keys; i++)
        if (eg_json_get(body, keys[i], out, n) && out[0] && out[0] != '{' && strcmp(out, "null")) return;
    copy_str(out, n, fallback);
}

/* ------------------------------------------------------------------ Edgegap */

static void api_url(char *out, size_t n, const char *path)
{
    const char *b = getenv("EDGEGAP_API_URL");
    char base[256];
    copy_str(base, sizeof base, b && *b ? b : "https://api.edgegap.com");
    while (*base && base[strlen(base) - 1] == '/') base[strlen(base) - 1] = '\0';
    snprintf(out, n, "%s%s", base, path);
}

static void auth_of(const char *token, char *out, size_t n)   /* "token <it>" */
{
    char t[256];
    copy_str(t, sizeof t, token); trim(t);
    if (!strncmp(t, "token ", 6) || !strncmp(t, "Token ", 6)) copy_str(out, n, t);
    else snprintf(out, n, "token %s", t);
}

static int api(const char *method, const char *path, const char *token, const char *json, char *body, size_t n, char *err, size_t en)
{
    char url[512], auth[300];
    int st;
    api_url(url, sizeof url, path);
    auth_of(token, auth, sizeof auth);
    st = http(method, url, auth, json, body, n);
    if (!st) copy_str(err, en, body);
    else if (st == 401) copy_str(err, en, "Edgegap refused the API token (401). Check it in User Settings, Tokens.");
    else if (st == 403) copy_str(err, en, "Edgegap says that token may not do this (403).");
    else if (st == 429) copy_str(err, en, "Edgegap asks to slow down (429). Try again in a moment.");
    return st;
}

static int public_ip(char *out, size_t n, char *err, size_t en)
{
    static const char *const sources[] = { "https://checkip.amazonaws.com/", "https://api.ipify.org/" };
    char body[256];
    size_t i;
    const char *fixed = getenv("EDGEGAP_PUBLIC_IP");
    if (fixed && *fixed) { copy_str(out, n, fixed); return 1; }
    for (i = 0; i < sizeof sources / sizeof *sources; i++) {
        if (http("GET", sources[i], NULL, NULL, body, sizeof body) == 200) {
            trim(body);
            if (strlen(body) >= 7 && strlen(body) <= 45 && strspn(body, "0123456789abcdefABCDEF.:") == strlen(body)) {
                copy_str(out, n, body); return 1;
            }
        }
    }
    copy_str(err, en, "Couldn't find this computer's public address.");
    return 0;
}

/* ready, deploying, error or gone */
static const char *state_of(int status, const char *body)
{
    char cur[64] = "", v[16];
    size_t i;
    if (status == 404 || status == 410) return "gone";
    eg_json_get(body, "current_status", cur, sizeof cur);
    for (i = 0; cur[i]; i++) cur[i] = (char)toupper((unsigned char)cur[i]);
    if ((eg_json_get(body, "error", v, sizeof v) && !strcmp(v, "true")) || strstr(cur, "ERROR")) return "error";
    if (strstr(cur, "TERMINAT") || strstr(cur, "STOPP") || strstr(cur, "DELETED")) return "gone";
    if ((eg_json_get(body, "running", v, sizeof v) && !strcmp(v, "true")) ||
        (strlen(cur) >= 5 && !strcmp(cur + strlen(cur) - 5, "READY"))) return "ready";
    return "deploying";
}

static void say(const char *s) { copy_str(eg_job.progress, sizeof eg_job.progress, s); }

static void fail(const char *s)
{
    copy_str(eg_job.error, sizeof eg_job.error, s);
    lhost_publish(&eg_job.state, EG_FAILED);
}

static int waited(int ms)                     /* sleeps; 0 when cancelled meanwhile */
{
    int t;
    for (t = 0; t < ms; t += 100) {
        if (lhost_read(&eg_job.cancel)) return 0;
        eg_sleep_ms(100);
    }
    return !lhost_read(&eg_job.cancel);
}

static char a_token[256], a_app[96], a_version[48];

static void account_thread(void)
{
    char ip[64], json[512], body[8192], err[256], path[128], v[192], key[64], city[64], country[64];
    int st, t;
    say("Finding your public address");
    if (!public_ip(ip, sizeof ip, err, sizeof err)) { fail(err); return; }
    say("Asking Edgegap for a server near you");
    snprintf(json, sizeof json, "{\"application\": \"%s\", \"version\": \"%s\", \"users\": [{\"user_type\": \"ip_address\", "
             "\"user_data\": {\"ip_address\": \"%s\"}}], \"tags\": [\"launcher\"]}", a_app, a_version, ip);
    st = api("POST", "/v2/deployments", a_token, json, body, sizeof body, err, sizeof err);
    if (st == 401 || st == 403 || st == 429 || !st) { fail(err); return; }
    if (st < 200 || st > 202 || !eg_json_get(body, "request_id", eg_job.request_id, sizeof eg_job.request_id) || !eg_job.request_id[0]) {
        char m[200];
        message_of(body, "no reason given", m, sizeof m);
        snprintf(err, sizeof err, st == 422 ? "Edgegap had no server free near you right now (422). Try again in a minute."
                                            : "Edgegap didn't start the server: %s.", m);
        fail(err); return;
    }
    say("Edgegap is starting your server");
    snprintf(path, sizeof path, "/v1/status/%s", eg_job.request_id);
    for (t = 0; t < 600; t += 3) {
        const char *s;
        if (!waited(t ? 3000 : 1000)) return;                  /* cancelled: the launcher stops it */
        st = api("GET", path, a_token, NULL, body, sizeof body, err, sizeof err);
        if (!st) continue;                                     /* a moment without an answer: ask again */
        if (st == 401 || st == 403) { fail(err); return; }
        s = state_of(st, body);
        if (!strcmp(s, "error")) {
            char d[160] = "";
            eg_json_get(body, "error_detail", d, sizeof d);
            snprintf(err, sizeof err, "The server failed to start: %s.", d[0] ? d : "no reason given");
            fail(err); return;
        }
        if (!strcmp(s, "gone")) { fail("The server stopped before it was ready."); return; }
        if (!strcmp(s, "ready")) {
            char host[128] = "";
            if (!eg_json_get(body, "fqdn", host, sizeof host) || !host[0] || !strcmp(host, "null"))
                eg_json_get(body, "public_ip", host, sizeof host);
            snprintf(v, sizeof v, "ports.gameport.external");
            if (!eg_json_get(body, v, key, sizeof key) && first_key(body, "ports", key, sizeof key)) {
                char p2[96]; snprintf(p2, sizeof p2, "ports.%s.external", key);
                if (!eg_json_get(body, p2, key, sizeof key)) key[0] = '\0';
            }
            if (!host[0] || atoi(key) <= 0) { fail("The server is ready but Edgegap gives no address for it."); return; }
            snprintf(eg_job.address, sizeof eg_job.address, "%s:%d", host, atoi(key));
            city[0] = country[0] = '\0';
            eg_json_get(body, "location.city", city, sizeof city);
            eg_json_get(body, "location.country", country, sizeof country);
            snprintf(eg_job.location, sizeof eg_job.location, "%s%s%s", city, city[0] && country[0] ? ", " : "", country);
            lhost_publish(&eg_job.state, EG_READY);
            return;
        }
    }
    snprintf(err, sizeof err, "The server wasn't ready after ten minutes (request %s).", eg_job.request_id);
    fail(err);
}

int eg_job_account(const char *token, const char *app, const char *version)
{
    if (lhost_read(&eg_job.state) == EG_WORKING) return 0;
    memset(&eg_job, 0, sizeof eg_job);
    copy_str(a_token, sizeof a_token, token); copy_str(a_app, sizeof a_app, app); copy_str(a_version, sizeof a_version, version);
    trim(a_token); trim(a_app); trim(a_version);
    if (!a_token[0]) { copy_str(eg_job.error, sizeof eg_job.error, "Paste your Edgegap API token first."); eg_job.state = EG_FAILED; return 1; }
    eg_job.state = EG_WORKING;
    if (!lhost_thread(account_thread)) { copy_str(eg_job.error, sizeof eg_job.error, "Couldn't start."); eg_job.state = EG_FAILED; }
    return 1;
}

/* ------------------------------------------------------------------ the lobby */

static char l_url[256], l_pass[160], l_game[64], l_code[64];
static int l_host;

static int lobby(const char *method, const char *tail, const char *json, char *body, size_t n, char *err, size_t en)
{
    char url[512], auth[200], base[256];
    int st;
    copy_str(base, sizeof base, l_url);
    while (*base && base[strlen(base) - 1] == '/') base[strlen(base) - 1] = '\0';
    snprintf(url, sizeof url, "%s%s/v1/sessions/%s%s", strstr(base, "://") ? "" : "https://", base, l_game, tail);
    snprintf(auth, sizeof auth, "Bearer %s", l_pass);
    st = http(method, url, auth, json, body, n);
    if (!st) copy_str(err, en, body);
    else if (st == 401) copy_str(err, en, "The lobby didn't accept that passphrase.");
    else if (st == 429) copy_str(err, en, "The lobby says wait a minute: too many wrong passphrases from here.");
    return st;
}

static void lobby_thread(void)
{
    char body[4096], err[256], json[128], q[80], status[24];
    int st, t;
    if (l_host) {
        say("Asking the lobby for a server");
        quoted(q, sizeof q, l_code);
        snprintf(json, sizeof json, "{\"code\": \"%s\"}", q);
        st = lobby("POST", "", json, body, sizeof body, err, sizeof err);
        if (st != 200 && st != 202) {
            if (st && st != 401 && st != 429) message_of(body, "The lobby couldn't start a server.", err, sizeof err);
            fail(err); return;
        }
    } else say("Asking the lobby where the server is");
    for (t = 0; t < 600; t += 2) {
        st = lobby("GET", "", NULL, body, sizeof body, err, sizeof err);
        if (st == 404 && eg_json_get(body, "error", q, sizeof q) && !strcmp(q, "no session")) {
            fail(l_host ? "The lobby's server for this game stopped." : "No server is running at the lobby yet. The host plays first.");
            return;
        }
        if (st == 401 || st == 429) { fail(err); return; }
        if (st == 200) {
            status[0] = '\0';
            eg_json_get(body, "status", status, sizeof status);
            if (!strcmp(status, "ready") && eg_json_get(body, "address", eg_job.address, sizeof eg_job.address) && eg_job.address[0]) {
                eg_json_get(body, "code", eg_job.code, sizeof eg_job.code);
                if (!strcmp(eg_job.code, "null")) eg_job.code[0] = '\0';
                eg_json_get(body, "location", eg_job.location, sizeof eg_job.location);
                if (!strcmp(eg_job.location, "null")) eg_job.location[0] = '\0';
                lhost_publish(&eg_job.state, EG_READY);
                return;
            }
            if (!strcmp(status, "error")) { message_of(body, "The server failed to start.", err, sizeof err); fail(err); return; }
            say(l_host ? "The lobby is starting a server near you" : "The host's server is still starting");
        } else if (st) {
            message_of(body, "The lobby didn't answer.", err, sizeof err);
            fail(err); return;
        }
        if (!waited(2000)) return;
    }
    fail("The lobby's server wasn't ready after ten minutes.");
}

int eg_job_lobby(const char *url, const char *passphrase, const char *game, int host, const char *code)
{
    if (lhost_read(&eg_job.state) == EG_WORKING) return 0;
    memset(&eg_job, 0, sizeof eg_job);
    copy_str(l_url, sizeof l_url, url); copy_str(l_pass, sizeof l_pass, passphrase);
    copy_str(l_game, sizeof l_game, game); copy_str(l_code, sizeof l_code, code);
    trim(l_url); trim(l_pass); trim(l_code);
    l_host = host;
    if (!l_url[0] || !l_pass[0]) {
        copy_str(eg_job.error, sizeof eg_job.error, "Type your lobby's address and passphrase first.");
        eg_job.state = EG_FAILED; return 1;
    }
    eg_job.state = EG_WORKING;
    if (!lhost_thread(lobby_thread)) { copy_str(eg_job.error, sizeof eg_job.error, "Couldn't start."); eg_job.state = EG_FAILED; }
    return 1;
}

/* ------------------------------------------------------------------ stopping, and asking */

static char s_token[256], s_rid[40];
static volatile long *s_done;

static void stop_thread(void)
{
    char body[2048], err[256], path[96];
    int st;
    snprintf(path, sizeof path, "/v1/stop/%s", s_rid);
    st = api("DELETE", path, s_token, NULL, body, sizeof body, err, sizeof err);
    lhost_publish(s_done, (st == 200 || st == 202 || st == 404 || st == 410) ? 1 : 2);
}

int eg_stop_async(const char *token, const char *request_id, volatile long *done)
{
    copy_str(s_token, sizeof s_token, token); copy_str(s_rid, sizeof s_rid, request_id);
    s_done = done;
    lhost_publish(done, 0);
    return lhost_thread(stop_thread);
}

int eg_gone(const char *token, const char *request_id)
{
    char body[4096], err[256], path[96];
    int st;
    snprintf(path, sizeof path, "/v1/status/%s", request_id);
    st = api("GET", path, token, NULL, body, sizeof body, err, sizeof err);
    if (!st || st == 401 || st == 403 || st == 429) return -1;
    return !strcmp(state_of(st, body), "gone");
}

/* ------------------------------------------------------------------ the files */

static int config_dir(char *out, size_t n)
{
    const char *e;
#ifdef _WIN32
    if ((e = getenv("APPDATA")) && *e) { snprintf(out, n, "%s\\%s", e, LAUNCHER_BRAND); CreateDirectoryA(out, NULL); return 1; }
    return 0;
#else
    char base[512];
    if ((e = getenv("RECOMP_EDGEGAP_DIR")) && *e) { copy_str(out, n, e); mkdir(out, 0700); return 1; }   /* tests */
#ifdef __APPLE__
    if (!(e = getenv("HOME")) || !*e) return 0;
    snprintf(base, sizeof base, "%s/Library/Application Support", e);
#else
    if ((e = getenv("XDG_CONFIG_HOME")) && *e) copy_str(base, sizeof base, e);
    else if ((e = getenv("HOME")) && *e) { snprintf(base, sizeof base, "%s/.config", e); mkdir(base, 0700); }
    else return 0;
#endif
    snprintf(out, n, "%s/%s", base, LAUNCHER_BRAND);
    mkdir(out, 0700);
    return 1;
#endif
}

static int write_private(const char *name, const char *text)
{
    char dir[600], path[700], tmp[720];
    FILE *f;
    if (!config_dir(dir, sizeof dir)) return 0;
#ifdef _WIN32
    snprintf(path, sizeof path, "%s\\%s", dir, name);
    snprintf(tmp, sizeof tmp, "%s.tmp", path);
    if (!(f = fopen(tmp, "wb"))) return 0;
    fputs(text, f); fclose(f);
    return MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING) != 0;
#else
    {
        int fd;
        snprintf(path, sizeof path, "%s/%s", dir, name);
        snprintf(tmp, sizeof tmp, "%s.tmp", path);
        if ((fd = open(tmp, O_WRONLY | O_CREAT | O_TRUNC, 0600)) < 0) return 0;
        if (!(f = fdopen(fd, "wb"))) { close(fd); return 0; }
        fputs(text, f); fclose(f);
        if (rename(tmp, path)) return 0;
        chmod(path, 0600);
        return 1;
    }
#endif
}

static int read_file(const char *name, char *out, size_t n)
{
    char dir[600], path[700];
    FILE *f;
    size_t k;
    out[0] = '\0';
    if (!config_dir(dir, sizeof dir)) return 0;
#ifdef _WIN32
    snprintf(path, sizeof path, "%s\\%s", dir, name);
#else
    snprintf(path, sizeof path, "%s/%s", dir, name);
#endif
    if (!(f = fopen(path, "rb"))) return 0;
    k = fread(out, 1, n - 1, f); fclose(f);
    out[k] = '\0';
    return 1;
}

void eg_secrets_load(char *pass, size_t pass_n, char *token, size_t token_n)
{
    char json[1024];
    if (pass_n) pass[0] = '\0';
    if (token_n) token[0] = '\0';
    if (!read_file("edgegap.json", json, sizeof json)) return;
    eg_json_get(json, "passphrase", pass, pass_n);
    eg_json_get(json, "token", token, token_n);
}

int eg_secrets_save(const char *pass, const char *token)
{
    char a[200], b[300], text[600];
    quoted(a, sizeof a, pass); quoted(b, sizeof b, token);
    snprintf(text, sizeof text, "{\"passphrase\": \"%s\", \"token\": \"%s\"}\n", a, b);
    return write_private("edgegap.json", text);
}

int eg_running_load(char *rid, size_t rid_n, char *addr, size_t addr_n, char *where, size_t where_n)
{
    char json[1024];
    if (rid_n) rid[0] = '\0';
    if (!read_file("edgegap-running.json", json, sizeof json)) return 0;
    eg_json_get(json, "request_id", rid, rid_n);
    eg_json_get(json, "address", addr, addr_n);
    eg_json_get(json, "location", where, where_n);
    return rid[0] != '\0';
}

void eg_running_save(const char *rid, const char *addr, const char *where)
{
    char a[64], b[256], c[128], text[600];
    if (!rid || !*rid) { write_private("edgegap-running.json", "{}\n"); return; }
    quoted(a, sizeof a, rid); quoted(b, sizeof b, addr); quoted(c, sizeof c, where);
    snprintf(text, sizeof text, "{\"request_id\": \"%s\", \"address\": \"%s\", \"location\": \"%s\"}\n", a, b, c);
    write_private("edgegap-running.json", text);
}

void eg_masked(const char *secret, char *out, size_t n)
{
    size_t len = secret ? strlen(secret) : 0, i, k = 0;
    for (i = 0; i < len && i < 12 && k + 4 < n; i++) { memcpy(out + k, "\xe2\x80\xa2", 3); k += 3; }
    if (len >= 24 && k + 5 < n) { memcpy(out + k, secret + len - 4, 4); k += 4; }
    if (n) out[k < n ? k : n - 1] = '\0';
}
