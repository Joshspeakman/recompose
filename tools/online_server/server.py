"""The online server: one UDP port that players' copies connect to, so nobody has to open
a port on their own router. Run on Fly.io (see README.md here), or on any machine friends
can reach.

    python3 server.py [--port 27630] [--bind 0.0.0.0] [--sim-delay-ms 0] [--sim-jitter-ms 0] [--sim-loss 0]

It carries both of the runtime's ways to play together, told apart by their first bytes:

System Link ('X' 'L' 1 ...): the server is the network switch that a hosting copy is
    otherwise (src/kernel/xbox_net_udp.c, host mode), with the same messages, for any
    number of sessions at once, each named by its join code. Every copy joins it
    (syslink = join, or host: with online_server set both join); the game itself decides
    who hosts the match. Broadcasts go to everyone else in the session, a frame for one
    console to that console once the switch has seen where its Ethernet address is.

Online co-op ('X' 'R' ...  then 'X' 'L' 'S' ...): the server pairs a host and a joiner
    by their session code (src/kernel/recomp_lockstep_net.c, online_server set) and
    passes their own messages between them as they are. Each registers first, and is
    sent a number it must send back, so a forged registration cannot point the server's
    traffic at someone else's address.

    'X' 'R' 1 REGISTER  role (1 host, 2 join), nonce (8), code length, code
    'X' 'R' 1 CHALLENGE nonce (8)               register again with this nonce
    'X' 'R' 1 OK        role, the other player's there (1) or not (0)
    'X' 'R' 1 ERROR     why, as text

A session code is required in both (at least four characters): the server is open to
anyone who knows its address, and the code is what keeps strangers out of a session.

The session list ('X' 'P' 1 ...): a host's launcher may list its session (Play Together's
Listing: Public), with a name and a password; any launcher may ask for the list, and for a
listed session's code. The code stays the key: the list shows a number instead, and the code
is given out for a session with a password only to whoever sends the password's hash (16 hex
digits of SHA-256 of "room:" and the password: the server never sees the password). Each
request carries the number the server sent that address, as a registration does.

    'X' 'P' 1 ANNOUNCE  nonce (8), mode (1 System Link, 2 co-op), code length, code, name
                        length, name, password hash length (0 or 16), the hash
    'X' 'P' 1 LIST      nonce (8), mode (0 any)
    'X' 'P' 1 REVEAL    nonce (8), the listed number (6), password hash length, the hash
    'X' 'P' 1 CHALLENGE nonce (8)               ask again with this nonce
    'X' 'P' 1 ROOMS     a line a session: number, name, players, places, password (0/1), mode
    'X' 'P' 1 CODE      the session's code
    'X' 'P' 1 LISTED    the listed number (the answer to ANNOUNCE)
    'X' 'P' 1 ERROR     why, as text

A listed session stays listed while the session is on the server, and for three minutes after
the announcement before it is (the host's game starting).
Standard library only.

Where it receives: --bind (or BIND) when given; on Fly.io (FLY_APP_NAME set), the address
fly-global-services, as Fly's UDP routing needs; anywhere else, every address. On Edgegap
(ARBITRIUM_DELETE_URL set) it stops its own deployment after EDGEGAP_IDLE_MINUTES (10)
with no session and nothing received. SIGTERM (a stop, a deploy, Edgegap's time limit)
ends it at once, with exit status 0.
"""
import argparse
import heapq
import os
import select
import signal
import socket
import sys
import threading
import time
import urllib.request

DEFAULT_PORT = 27630

# System Link: xbox_net_udp.c's session format.
SL_VERSION = 1
SL_HELLO, SL_WELCOME, SL_REFUSE, SL_FRAME, SL_PING, SL_PONG, SL_BYE = range(1, 8)
REFUSE_CODE, REFUSE_FULL, REFUSE_VERSION, REFUSE_SAME_CONSOLE, REFUSE_NOT_JOINED = range(1, 6)
MAX_CONSOLES = 16                   # XBOX_NET_MAX_CONSOLES
FRAME_MIN, FRAME_MAX = 14, 1514     # an Ethernet frame without its checksum

# Co-op: the relay's own envelope.
R_VERSION = 1
R_REGISTER, R_CHALLENGE, R_OK, R_ERROR = range(1, 5)
ROLE_HOST, ROLE_JOIN = 1, 2

SILENT_S = 30.0                     # no word for this long: gone
MAX_SESSIONS = 512
MAX_ENDPOINTS = 2048
MIN_CODE = 4
REPLACE_S = 5                       # a place quiet this long goes to whoever registers for it:
                                    # a live copy is heard at least every 2 s (it registers again)
LS_REFUSE, LS_BYE = 3, 5            # co-op's own messages ('X' 'L' 'S' version type) the server notes

# The session list: its own envelope.
P_VERSION = 1
P_ANNOUNCE, P_LIST, P_REVEAL, P_CHALLENGE, P_ROOMS, P_CODE, P_LISTED, P_ERROR = range(1, 9)
LIST_PENDING_S = 180                # listed before its session is on the server, at most
LIST_BYTES = 1100                   # a list fits one datagram anywhere
LIST_ALPHABET = 'BCDFGHJKMPQRTVWXY2346789'
BAD_REVEALS_PER_MIN = 20


def log(msg):
    print(time.strftime('%Y-%m-%d %H:%M:%S'), msg, flush=True)


def addr_text(a):
    return '%s:%d' % a


class Server:
    def __init__(self, sock, sim_delay_ms=0, sim_loss=0, sim_jitter_ms=0):
        self.sock = sock
        self.sim_delay = sim_delay_ms / 1000.0
        self.sim_jitter = sim_jitter_ms / 1000.0
        self.sim_loss = sim_loss
        self.last_due = {}                    # addr -> the latest due time: jitter keeps each copy's order
        self.queue = []                       # (due, seq, data, addr): the simulated internet
        self.seq = 0
        # System Link: code -> {addr: {'mac': bytes|None, 'seen': t}}; addr -> code
        self.links = {}
        self.link_of = {}
        # Co-op: code -> {'host': addr|None, 'join': addr|None}; addr -> (code, role, seen)
        self.pairs = {}
        self.pair_of = {}
        self.nonces = {}                      # addr -> nonce sent it
        # the session list: code -> {'id', 'name', 'pw', 'mode', 't'}; id -> code; addr -> [times of wrong passwords]
        self.listings = {}
        self.listing_of = {}
        self.bad = {}
        self.stats = {'in': 0, 'out': 0, 'biggest': 0, 'over1200': 0, 'since': time.time()}
        self.report_every = 300

    # ---- sending, through the simulation when there is one
    def send(self, data, addr):
        self.stats['out'] += 1
        if self.sim_loss and int.from_bytes(os.urandom(2), 'little') % 100 < self.sim_loss:
            return
        if self.sim_delay or self.sim_jitter:
            due = time.monotonic() + self.sim_delay
            if self.sim_jitter:
                due += self.sim_jitter * int.from_bytes(os.urandom(2), 'little') / 65535.0
                due = max(due, self.last_due.get(addr, 0.0))   # late, not out of order
                self.last_due[addr] = due
            self.seq += 1
            heapq.heappush(self.queue, (due, self.seq, data, addr))
            return
        try:
            self.sock.sendto(data, addr)
        except OSError:
            pass

    def flush(self):
        now = time.monotonic()
        while self.queue and self.queue[0][0] <= now:
            _, _, data, addr = heapq.heappop(self.queue)
            try:
                self.sock.sendto(data, addr)
            except OSError:
                pass

    # ---- System Link
    def sl_send(self, addr, kind, body=b''):
        self.send(bytes((0x58, 0x4C, SL_VERSION, kind)) + body, addr)

    def sl_receive(self, b, addr, now):
        kind = b[3]
        session = self.link_of.get(addr)
        if kind == SL_HELLO:
            if b[2] != SL_VERSION:
                self.sl_send(addr, SL_REFUSE, bytes((REFUSE_VERSION,)))
                return
            if len(b) < 5:
                return
            cl = b[4]
            if cl > 63 or len(b) < 5 + cl + 6:
                return
            code = b[5:5 + cl].decode('utf-8', 'replace').lower()
            mac = bytes(b[5 + cl:5 + cl + 6])
            if len(code) < MIN_CODE:
                self.sl_send(addr, SL_REFUSE, bytes((REFUSE_CODE,)))
                return
            if session is not None and session != code:
                self.sl_leave(addr, session)
            members = self.links.get(code)
            if members is None:
                if len(self.links) + len(self.pairs) >= MAX_SESSIONS:
                    self.sl_send(addr, SL_REFUSE, bytes((REFUSE_FULL,)))
                    return
                members = self.links[code] = {}
            if addr not in members:
                # The same console back from a new address (its copy restarted) takes its
                # old place, as the hosting copy's switch does.
                for other, m in list(members.items()):
                    if m['mac'] == mac:
                        del members[other]
                        self.link_of.pop(other, None)
                if len(members) >= MAX_CONSOLES:
                    self.sl_send(addr, SL_REFUSE, bytes((REFUSE_FULL,)))
                    return
                members[addr] = {'mac': mac, 'seen': now}
                self.link_of[addr] = code
                log('System Link %s: a console joined from %s, %d in' %
                    (self.code_text(code), addr_text(addr), len(members)))
            members[addr]['seen'] = now
            self.sl_send(addr, SL_WELCOME, bytes((len(members),)))
            return
        if session is None:
            if kind in (SL_FRAME, SL_PING):
                self.sl_send(addr, SL_REFUSE, bytes((REFUSE_NOT_JOINED,)))
            return
        members = self.links[session]
        me = members[addr]
        me['seen'] = now
        if kind == SL_FRAME:
            frame = b[4:]
            if not FRAME_MIN <= len(frame) <= FRAME_MAX:
                return
            me['mac'] = bytes(frame[6:12])          # the switch learns where an address is
            dest = frame[0:6]
            others = [a for a in members if a != addr]
            if not dest[0] & 1:
                known = [a for a in others if members[a]['mac'] == bytes(dest)]
                if known:
                    others = known[:1]
            for a in others:
                self.send(b, a)                     # the same message: header and frame
        elif kind == SL_PING:
            self.sl_send(addr, SL_PONG, bytes(b[4:]))
        elif kind == SL_BYE:
            self.sl_leave(addr, session)

    def sl_leave(self, addr, code):
        members = self.links.get(code)
        if members and addr in members:
            del members[addr]
            self.link_of.pop(addr, None)
            log('System Link %s: the console at %s left, %d in' %
                (self.code_text(code), addr_text(addr), len(members)))
            if not members:
                del self.links[code]

    # ---- co-op
    def r_send(self, addr, kind, body=b''):
        self.send(bytes((0x58, 0x52, R_VERSION, kind)) + body, addr)

    def r_receive(self, b, addr, now):
        if b[2] != R_VERSION:
            self.r_send(addr, R_ERROR, b'the server speaks another version: update the '
                                       b'server or the game')
            return
        if b[3] != R_REGISTER or len(b) < 4 + 1 + 8 + 1:
            return
        role, nonce, cl = b[4], bytes(b[5:13]), b[13]
        if role not in (ROLE_HOST, ROLE_JOIN) or len(b) < 14 + cl or cl > 63:
            return
        code = b[14:14 + cl].decode('utf-8', 'replace').lower()
        if len(code) < MIN_CODE:
            self.r_send(addr, R_ERROR, b'a session code of at least four characters is needed')
            return
        # The address has to answer first: it is sent a number, and only a registration
        # that carries it back counts.
        if self.nonces.get(addr) != nonce:
            if addr not in self.nonces and len(self.nonces) >= MAX_ENDPOINTS:
                return
            self.nonces[addr] = os.urandom(8)
            self.r_send(addr, R_CHALLENGE, self.nonces[addr])
            return
        key = 'host' if role == ROLE_HOST else 'join'
        other = 'join' if role == ROLE_HOST else 'host'
        old = self.pair_of.get(addr)
        if old and (old[0] != code or old[1] != key):
            self.pair_leave(addr)
        pair = self.pairs.get(code)
        if pair is None:
            if role == ROLE_JOIN:
                self.r_send(addr, R_ERROR, b'no host is waiting with that session code on '
                                           b'this server yet')
                return
            if len(self.links) + len(self.pairs) >= MAX_SESSIONS:
                self.r_send(addr, R_ERROR, b'the server is full')
                return
            pair = self.pairs[code] = {'host': None, 'join': None}
        if pair[key] is not None and pair[key] != addr:
            seen = self.pair_of.get(pair[key], (None, None, 0))[2]
            if now - seen < REPLACE_S:
                self.r_send(addr, R_ERROR, b'a host is already waiting with that session code'
                            if role == ROLE_HOST else b'the session already has two players')
                return
            self.pair_of.pop(pair[key], None)
        if pair[key] != addr:
            log('co-op %s: the %s registered from %s' % (self.code_text(code), key, addr_text(addr)))
        pair[key] = addr
        self.pair_of[addr] = (code, key, now)
        self.r_send(addr, R_OK, bytes((role, 1 if pair[other] else 0)))

    def coop_forward(self, b, addr, now):
        mine = self.pair_of.get(addr)
        if not mine:
            return
        code, key, seen = mine
        if now - seen < SILENT_S:
            self.pair_of[addr] = (code, key, now)
        pair = self.pairs.get(code)
        to = pair and pair['join' if key == 'host' else 'host']
        if to:
            self.send(b, to)
        # A copy saying BYE is going; a joiner the host refused is going: their place is
        # free at once, for whoever registers next. The registration stays until the next
        # housekeeping (within a second), so the BYE a copy sends twice still reaches the
        # other side.
        if len(b) >= 5 and b[4] == LS_BYE:
            self.pair_stale(addr)
        elif len(b) >= 5 and b[4] == LS_REFUSE and key == 'host' and to:
            self.pair_stale(to)

    def pair_stale(self, addr):
        mine = self.pair_of.get(addr)
        if mine:
            self.pair_of[addr] = (mine[0], mine[1], time.monotonic() - SILENT_S - 1.0)

    def pair_leave(self, addr):
        mine = self.pair_of.pop(addr, None)
        if not mine:
            return
        code, key, _ = mine
        pair = self.pairs.get(code)
        if pair and pair[key] == addr:
            pair[key] = None
            log('co-op %s: the %s at %s left' % (self.code_text(code), key, addr_text(addr)))
            if not pair['host'] and not pair['join']:
                del self.pairs[code]

    # ---- the session list
    def p_send(self, addr, kind, body=b''):
        self.send(bytes((0x58, 0x50, P_VERSION, kind)) + body, addr)

    def proved(self, addr, nonce):
        """The address sent back the number it was sent (else it is sent one, and False)."""
        if self.nonces.get(addr) == nonce:
            return True
        if addr not in self.nonces and len(self.nonces) >= MAX_ENDPOINTS:
            return False
        self.nonces[addr] = os.urandom(8)
        self.p_send(addr, P_CHALLENGE, self.nonces[addr])
        return False

    def players(self, code, mode):
        if mode == 1:
            return len(self.links.get(code, {})), MAX_CONSOLES
        pair = self.pairs.get(code) or {}
        return sum(1 for k in ('host', 'join') if pair.get(k)), 2

    def on_server(self, code):
        return bool(self.links.get(code)) or bool((self.pairs.get(code) or {}).get('host'))

    def p_receive(self, b, addr, now):
        if b[2] != P_VERSION:
            self.p_send(addr, P_ERROR, b'the server speaks another version of the session list')
            return
        kind, body = b[3], bytes(b[4:])
        if len(body) < 8 or kind not in (P_ANNOUNCE, P_LIST, P_REVEAL):
            return
        if not self.proved(addr, body[:8]):
            return
        body = body[8:]
        try:
            if kind == P_ANNOUNCE:
                mode, cl = body[0], body[1]
                code = body[2:2 + cl].decode('utf-8').lower(); i = 2 + cl
                nl = body[i]; name = body[i + 1:i + 1 + nl].decode('utf-8', 'replace'); i += 1 + nl
                pl = body[i]; pw = body[i + 1:i + 1 + pl].decode('ascii') if pl == 16 else ''
                if mode not in (1, 2) or len(code) < MIN_CODE or cl > 63:
                    self.p_send(addr, P_ERROR, b'a session code of at least four characters is needed'); return
                if pw and any(c not in '0123456789abcdef' for c in pw):
                    pw = ''
                old = self.listings.get(code)
                if old is None and len(self.listings) >= MAX_SESSIONS:
                    self.p_send(addr, P_ERROR, b'the server is full'); return
                lid = old['id'] if old else None
                while lid is None or (lid in self.listing_of and self.listing_of[lid] != code):
                    lid = ''.join(LIST_ALPHABET[x % len(LIST_ALPHABET)] for x in os.urandom(6))
                name = ''.join(c for c in name if c.isprintable() and c != '\t')[:32].strip() or 'Timeslip game'
                self.listings[code] = {'id': lid, 'name': name, 'pw': pw, 'mode': mode, 't': now}
                self.listing_of[lid] = code
                log('listed %s as %s%s' % (self.code_text(code), lid, ', with a password' if pw else ''))
                self.p_send(addr, P_LISTED, lid.encode())
            elif kind == P_LIST:
                want = body[0] if body else 0
                out = b''
                for code, l in sorted(self.listings.items(), key=lambda kv: kv[1]['name']):
                    if want and l['mode'] != want:
                        continue
                    if not self.on_server(code) and now - l['t'] > LIST_PENDING_S:
                        continue
                    n, places = self.players(code, l['mode'])
                    if n >= places:
                        continue
                    line = ('%s\t%s\t%d\t%d\t%d\t%d\n' % (l['id'], l['name'], n, places, 1 if l['pw'] else 0, l['mode'])).encode()
                    if len(out) + len(line) > LIST_BYTES:
                        break
                    out += line
                self.p_send(addr, P_ROOMS, out)
            elif kind == P_REVEAL:
                lid = body[:6].decode('ascii', 'replace').upper(); pl = body[6] if len(body) > 6 else 0
                pw = body[7:7 + pl].decode('ascii', 'replace') if pl == 16 else ''
                times = [t for t in self.bad.get(addr[0], []) if now - t < 60]
                self.bad[addr[0]] = times
                if len(times) >= BAD_REVEALS_PER_MIN:
                    self.p_send(addr, P_ERROR, b'too many wrong passwords, wait a minute'); return
                code = self.listing_of.get(lid)
                l = self.listings.get(code) if code else None
                if l is None:
                    self.p_send(addr, P_ERROR, b'that session is no longer listed'); return
                if l['pw'] and pw != l['pw']:
                    times.append(now)
                    self.p_send(addr, P_ERROR, b'wrong password'); return
                self.p_send(addr, P_CODE, code.encode())
        except (IndexError, UnicodeDecodeError):
            return

    # ---- the rest
    @staticmethod
    def code_text(code):
        return '"%s..."' % code[:2]          # never the whole code in a log

    def receive(self, b, addr):
        now = time.monotonic()
        self.stats['in'] += 1
        if len(b) > self.stats['biggest']:
            self.stats['biggest'] = len(b)
        if len(b) > 1200:
            self.stats['over1200'] += 1
        if len(b) < 4 or b[0] != 0x58:
            return
        if b[1] == 0x4C and b[2] == 0x53:        # 'X' 'L' 'S': co-op's own messages
            self.coop_forward(b, addr, now)
        elif b[1] == 0x4C:                       # 'X' 'L': System Link
            self.sl_receive(b, addr, now)
        elif b[1] == 0x52:                       # 'X' 'R': co-op's registration
            self.r_receive(b, addr, now)
        elif b[1] == 0x50:                       # 'X' 'P': the session list
            self.p_receive(b, addr, now)

    def housekeeping(self):
        now = time.monotonic()
        for code in list(self.links):
            for addr, m in list(self.links[code].items()):
                if now - m['seen'] > SILENT_S:
                    self.sl_leave(addr, code)
        for addr, (code, key, seen) in list(self.pair_of.items()):
            if now - seen > SILENT_S:
                self.pair_leave(addr)
        for code, l in list(self.listings.items()):   # a listed session gone from the server: unlisted
            if not self.on_server(code) and now - l['t'] > LIST_PENDING_S:
                del self.listings[code]
                self.listing_of.pop(l['id'], None)
        live = set(self.pair_of)
        for addr in list(self.nonces):
            if addr not in live and len(self.nonces) > MAX_ENDPOINTS // 2:
                del self.nonces[addr]
        if time.time() - self.stats['since'] >= self.report_every:
            log('%d sessions; %d messages in, %d out; the largest %d bytes, %d over 1200' %
                (len(self.links) + len(self.pairs), self.stats['in'], self.stats['out'],
                 self.stats['biggest'], self.stats['over1200']))
            self.stats.update({'in': 0, 'out': 0, 'since': time.time()})


def edgegap_self_stop():
    """On Edgegap: a function that stops this deployment (its injected ARBITRIUM_DELETE_URL and
    ARBITRIUM_DELETE_TOKEN), else None."""
    url, token = os.environ.get('ARBITRIUM_DELETE_URL', ''), os.environ.get('ARBITRIUM_DELETE_TOKEN', '')
    if not url or not token:
        return None

    def stop():
        try:
            req = urllib.request.Request(url, method='DELETE', headers={'Authorization': token})
            with urllib.request.urlopen(req, timeout=15) as r:
                log('self-stop: Edgegap answered %d' % r.status)
        except Exception as e:                  # Edgegap's own time limit still ends it
            log('self-stop failed: %s' % e)
    return stop


def default_bind():
    if os.environ.get('BIND'):
        return os.environ['BIND']
    return 'fly-global-services' if os.environ.get('FLY_APP_NAME') else '0.0.0.0'


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument('--port', type=int, default=int(os.environ.get('PORT', DEFAULT_PORT)))
    ap.add_argument('--bind', default=default_bind(),
                    help='the address to receive on (on Fly.io, found by itself: fly-global-services)')
    ap.add_argument('--sim-delay-ms', type=int, default=0, help='testing: hold every message back')
    ap.add_argument('--sim-loss', type=int, default=0, help='testing: drop this percentage')
    ap.add_argument('--sim-jitter-ms', type=int, default=0,
                    help='testing: hold each message up to this much more, at random, in order')
    ap.add_argument('--report-every', type=int, default=300, help='seconds between traffic reports')
    a = ap.parse_args()
    sock = socket.socket(socket.AF_INET, socket.SOCK_DGRAM)
    if hasattr(socket, 'SIO_UDP_CONNRESET'):
        sock.ioctl(socket.SIO_UDP_CONNRESET, False)    # Windows: a closed port is not an error here
    sock.bind((a.bind, a.port))
    log('the online server, on UDP %s:%d%s' % (a.bind, a.port,
        ' (simulating %d ms, up to %d ms more at random, and %d%% loss)'
        % (a.sim_delay_ms, a.sim_jitter_ms, a.sim_loss)
        if a.sim_delay_ms or a.sim_loss or a.sim_jitter_ms else ''))
    s = Server(sock, a.sim_delay_ms, a.sim_loss, a.sim_jitter_ms)
    s.report_every = max(5, a.report_every)
    last_house = time.monotonic()
    stopping = []
    for sig in (signal.SIGTERM, signal.SIGINT):
        signal.signal(sig, lambda signum, _f: stopping.append(signum))
    self_stop = edgegap_self_stop()
    idle_s = float(os.environ.get('EDGEGAP_IDLE_MINUTES', '10') or 10) * 60
    last_heard = time.monotonic()
    if self_stop:
        log('on Edgegap: deployment %s; it stops itself after %g minutes with nobody here'
            % (os.environ.get('ARBITRIUM_REQUEST_ID', '?'), idle_s / 60))
    while not stopping:
        timeout = 1.0
        if s.queue:
            timeout = max(0.0, min(timeout, s.queue[0][0] - time.monotonic()))
        r, _, _ = select.select([sock], [], [], timeout)
        if r:
            for _ in range(256):                  # what has arrived, before looking up again
                try:
                    b, addr = sock.recvfrom(2048)
                except BlockingIOError:
                    break
                except OSError:
                    break
                s.receive(b, addr)
                last_heard = time.monotonic()
                sock.setblocking(False)
            sock.setblocking(True)
        s.flush()
        if time.monotonic() - last_house >= 1.0:
            s.housekeeping()
            last_house = time.monotonic()
            if s.links or s.pairs:
                last_heard = last_house
            elif self_stop and last_house - last_heard > idle_s:
                log('nobody here for %g minutes: stopping this deployment' % (idle_s / 60))
                threading.Thread(target=self_stop, daemon=True).start()
                self_stop = None                  # once; Edgegap's SIGTERM follows
    log('%s: closing' % signal.Signals(stopping[0]).name)
    sock.close()


if __name__ == '__main__':
    try:
        main()
    except KeyboardInterrupt:
        pass
    sys.exit(0)
