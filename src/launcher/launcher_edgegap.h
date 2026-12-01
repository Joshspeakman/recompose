/* launcher_edgegap.h: an online server from Edgegap or a lobby, for the launcher (launcher_edgegap.c).
 *
 * Through an online server, where it comes from (online_from in the settings file): "fly" (an address
 * typed: on Fly.io, or anywhere), "edgegap" (a running Edgegap server's address and port), "lobby" (a
 * group's lobby, edgegap-kit's, starts or finds it: its address and the group's passphrase), "account"
 * (hosting starts one on the player's own Edgegap account). The passphrase and the API token are kept in
 * the player's own config folder (edgegap.json, readable by them alone), never in the settings file, a
 * log, a command line or the game's environment. */
#ifndef LAUNCHER_EDGEGAP_H
#define LAUNCHER_EDGEGAP_H

#include <stddef.h>

/* What a start (eg_job_lobby / eg_job_account) is doing; the launcher reads it each frame. */
typedef struct EgJob {
    volatile long state;        /* EG_IDLE, EG_WORKING, EG_READY, EG_FAILED */
    volatile long cancel;       /* set to stop waiting */
    char progress[128];         /* what it is doing, for the screen */
    char error[256];            /* EG_FAILED: a sentence for the player */
    char address[192];          /* EG_READY: host:port */
    char code[64];              /* EG_READY, from a lobby: the host's session code (may be empty) */
    char location[96];          /* "City, Country" when known */
    char request_id[40];        /* a deployment started on the player's account */
} EgJob;

enum { EG_IDLE = 0, EG_WORKING = 1, EG_READY = 2, EG_FAILED = 3 };

extern EgJob eg_job;

/* Starts the job on a thread of its own (lhost_thread); 0 when one is already running. host: ask the
 * lobby to start (or hand back) a server near this player, with `code` as the session's; else find it. */
int eg_job_lobby(const char *url, const char *passphrase, const char *game, int host, const char *code);
/* Starts a server of app/version on the player's own account, placed by this computer's public address. */
int eg_job_account(const char *token, const char *app, const char *version);
/* Stops a deployment on the player's account, on a thread; *done becomes 1 (stopped) or 2 (not). */
int eg_stop_async(const char *token, const char *request_id, volatile long *done);
/* 1 when Edgegap says the deployment has stopped, 0 when it runs, -1 when it could not be asked. Blocks. */
int eg_gone(const char *token, const char *request_id);

/* The passphrase and token (edgegap.json in the config folder); the server this launcher started on the
 * player's account (edgegap-running.json: request id, address, location). */
void eg_secrets_load(char *pass, size_t pass_n, char *token, size_t token_n);
int  eg_secrets_save(const char *pass, const char *token);
int  eg_running_load(char *rid, size_t rid_n, char *addr, size_t addr_n, char *where, size_t where_n);
void eg_running_save(const char *rid, const char *addr, const char *where);   /* rid NULL or "": forgotten */

/* How a secret shows: a dot for each character (up to 12), and a long token's last four. */
void eg_masked(const char *secret, char *out, size_t n);

/* The JSON reader the module uses, for tests: the value at a dotted path ("ports.gameport.external"),
 * a string unquoted; 1 when found. */
int eg_json_get(const char *json, const char *path, char *out, size_t n);

#endif
