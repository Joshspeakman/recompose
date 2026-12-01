# The online server

A server every player's copy connects to, for System Link and online co-op, so nobody
opens a port on their router. One person runs it; everyone types its address and the
same session code in the launcher (Play Together > Connect: Through an online server).

- **System Link**: the server is the network switch a hosting copy otherwise is. Every
  copy joins it; the game decides who hosts the match. Up to 16 consoles a session.
- **Online co-op**: the server pairs the host and the joiner by their session code and
  passes their messages between them.

The session code names the session and keeps strangers out of it: at least four
characters, the same for everyone in the game. The server holds no accounts and keeps
nothing on disk; a session ends when its players leave or go quiet for 30 seconds. A
co-op place is free again at once when its copy says BYE or the host refuses it, and
after 5 seconds without a word (a copy registers again every 2 seconds), so a player
who quits, is refused or crashes can try again straight away.

## On Fly.io

Fly.io runs it on one small machine. At Fly's prices (fly.io/docs/about/pricing) that is
about $4.20 a month: a shared-cpu-1x machine with 256 MB, $2.19, and the dedicated IPv4
address UDP needs, $2. Fly's Free plan has no dedicated IPv4 addresses
(fly.io/docs/about/free-plan), so the account has to be on Pay As You Go, which bills
from the first cent.

The setup below has run against a local copy of the server, not yet against Fly itself.

1. Make an account at fly.io and add a card. On the dashboard, Billing, switch to
   Pay As You Go.
2. Install flyctl, Fly's command line (fly.io/docs/flyctl/install):

   | | |
   | --- | --- |
   | Windows | `powershell -Command "iwr https://fly.io/install.ps1 -useb \| iex"` |
   | macOS | `curl -L https://fly.io/install.sh \| sh`, or `brew install flyctl` |
   | Linux | `curl -L https://fly.io/install.sh \| sh` |

3. In this folder, run the setup:

   | | |
   | --- | --- |
   | Windows | `powershell -ExecutionPolicy Bypass -File deploy.ps1` |
   | macOS, Linux | `sh deploy.sh` |

   It signs in to Fly (a browser opens), asks a name for the server (it becomes
   `name.fly.dev`) and the region nearest the players, makes the app, gives it a
   dedicated IPv4 address, and deploys from a temporary folder (server.py, the
   Dockerfile and a `fly.toml` made from the template), so this folder is not written
   to. At the end it prints the address to type in the launcher. Run it again after
   an update; nothing is made twice.

4. In the launcher, everyone sets Connect to Through an online server, the Server address
   to `name.fly.dev`, and the same Session code.

To remove the server and its cost: `flyctl apps destroy <name>`.

### By hand

The setup runs these, with your name and region:

```
flyctl auth login
flyctl apps create --name <name> --org personal
(fly.toml from fly.toml.template, with the name and region in it)
flyctl ips allocate-v4 -a <name>
flyctl deploy -a <name> -c fly.toml --ha=false --remote-only
```

What Fly needs for UDP, which the template and `Dockerfile` already do: a dedicated IPv4
address (UDP does not reach the shared one), the server receiving on the address
`fly-global-services`, the same port outside and inside (27630), and one machine
(`--ha=false`): the sessions live in its memory.

## On Edgegap

Edgegap starts a copy of the server when one is wanted, in the location nearest the
players' public addresses, on a port of its own choosing (the address is always given
with it: `<id>.pr.edgegap.net:31504`). `edgegap.json` here is its app version: **UDP
27630** named `gameport`, 0.25 vCPU, 512 MB, restart policy *never*, at most 12 hours
(Edgegap's own limit is 24). A copy stops its own deployment once nothing has been
heard and no session is open for `EDGEGAP_IDLE_MINUTES` (10), and SIGTERM ends it with
exit status 0. On Fly.io the server binds `fly-global-services` by itself (Fly sets
`FLY_APP_NAME`); on Edgegap and anywhere else it receives on every address.

- **Register the version:** build this folder's `Dockerfile` for `linux/amd64`, push it to
  `registry.edgegap.com/<project>/recompose-online-server:<a new tag>`, then
  `python3 edgegap.py version --config edgegap.json --tag <that tag>` with
  `EDGEGAP_API_TOKEN`, `EDGEGAP_REGISTRY_PROJECT`, `EDGEGAP_REGISTRY_USERNAME` and
  `EDGEGAP_REGISTRY_TOKEN` set. (A game built on this toolkit may do it from CI: Timeslip's
  *Edgegap server* workflow, on `server-v*` tags.)
- **Start one:** `EDGEGAP_API_TOKEN=... python3 edgegap.py deploy --config edgegap.json
  [--ip <a player's public IP> ...]` waits until it is ready and prints its address and
  request id; `python3 edgegap.py stop <request id>` stops it.
- **From the launcher** (Through an online server, *Server from*): *Edgegap* takes a
  running server's address and port; *Edgegap Lobby* asks a lobby (edgegap-kit's) that
  holds one Edgegap account for a group; *Your Edgegap* starts a server on the player's
  own account when they host, and offers to stop it when the game ends.

## Anywhere else

Any machine your friends can reach on UDP port 27630 works, with Python 3:

```
python3 server.py [--port 27630] [--bind 0.0.0.0]
```

`--sim-delay-ms` and `--sim-loss` hold back and drop messages, to try a game at internet
distances on one PC. `--report-every` sets how often it logs its traffic (300 seconds).

## The messages

System Link uses the runtime's own session format (`src/kernel/xbox_net_udp.c`): the
server answers it as a hosting copy's switch does. Co-op registers first:

```
'X' 'R' 1 REGISTER   role (1 host, 2 join), nonce (8), code length, code
'X' 'R' 1 CHALLENGE  nonce (8): register again with it
'X' 'R' 1 OK         role, the other player there (1) or not (0)
'X' 'R' 1 ERROR      why, as text
```

then sends its own messages (`src/kernel/recomp_lockstep_net.c`) to the server, which
passes them to the other player. A registration only counts once its address has sent
back the number the server gave it, so a forged one cannot point the server's traffic at
someone else. The largest message a TimeSplitters 2 System Link match sent through it
was 310 bytes; co-op's are under 1.1 KB.
