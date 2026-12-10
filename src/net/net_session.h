/**
 * net_session.h -- the online server's session list, as a launcher asks it.
 *
 * Through an online server (tools/online_server), a host's launcher may list
 * its session (Play Together's Listing: Public) with a name and a password,
 * and any launcher may ask for the public sessions and, for one of them, its
 * session code. The code stays the key: the list shows a number instead, and
 * a session with a password gives its code only for the password's hash.
 * The protocol is server.py's 'X' 'P' 1 messages; the Mac launcher speaks the
 * same (timeslip mac/ts2_launcher.m, ts_list_ask).
 *
 * Every call blocks for up to about six seconds: call them off the UI thread.
 */
#ifndef XBOXRECOMP_NET_SESSION_H
#define XBOXRECOMP_NET_SESSION_H

#include <stddef.h>

#ifdef __cplusplus
extern "C" {
#endif

enum { NET_SESSION_SYSLINK = 1, NET_SESSION_COOP = 2 };

#define NET_SESSION_HASH_LEN 16          /* hex digits */
#define NET_SESSION_NAME_MAX 32          /* letters the server keeps of a name */

typedef struct NetSessionRoom {
    char id[8];                          /* the listed number, six letters */
    char name[136];
    int  players, places;
    int  locked;                         /* it has a password */
    int  mode;                           /* NET_SESSION_SYSLINK or NET_SESSION_COOP */
} NetSessionRoom;

/* The first 16 hex digits of SHA-256("room:" + password), lower case, as the
 * server compares it; out holds 17 bytes. */
void net_session_hash(const char *password, char out[NET_SESSION_HASH_LEN + 1]);

/* List a session: mode, its code (lower-cased, at most 63), the name shown
 * (empty: "Timeslip game"), and the password's hash or "" for none. 1 when
 * listed; else 0 and a sentence in err. */
int net_session_announce(const char *server, int mode, const char *code, const char *name,
                         const char *hash, char *err, size_t errn);

/* The public sessions of one mode (0: every mode): up to max of them in
 * rooms, how many in *count. 1 when the server answered (count may be 0);
 * else 0 and a sentence in err. */
int net_session_list(const char *server, int mode, NetSessionRoom *rooms, int max, int *count,
                     char *err, size_t errn);

/* A listed session's code, for its number and the password's hash ("" for
 * none). 1 and the code in code; else 0 and a sentence in err -- the server's
 * own, like "The server says: wrong password.". */
int net_session_reveal(const char *server, const char *id, const char *hash, char *code, size_t coden,
                       char *err, size_t errn);

#ifdef __cplusplus
}
#endif

#endif
