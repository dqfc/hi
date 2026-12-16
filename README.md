# hi network

Websites on `.hi`, `.wd` and `.qqq` domains, opened with `hi://` addresses and
served from ports on people's own computers.

| Part | Where | What it does |
| --- | --- | --- |
| Central server | `hi/cmd/hi-server` | Routes every domain; hosts `whois.hi`, `forum.hi` and `accounts.hi` (port 8477) |
| Proxy app | `hi/cmd/hi-proxy` | Links to an account, claims domains, forwards each to a local port |
| Browser | `browser/` | Hi Browser, a rebranded Pale Moon fork that understands `hi://` |

## How it works

hi is HTTP/1.1 over TLS to one central server. The browser sends requests for hi
domains to the server; the server passes each through the owner's proxy app,
which holds an outgoing connection, so no router setup is needed. Details are in
`hi/internal/proto/proto.go`.

The central server can read all traffic, like any web host: it is not end-to-end
encrypted.

## Keys

`hi-keygen` writes private keys to `secrets/`, which git ignores. Only the public
certificate, `hi/internal/proto/ca.pem`, is in the repository, and apps and
browsers trust it alone. It is restricted to the central server's address. Back
up `secrets/`: a new authority means rebuilding every app and browser. To move to
another IP address, delete `secrets/`, run `hi-keygen -ip`, change the address in
`proto.go` and `browser/hi-protocol/hiProtocol.js`, and rebuild.

## Central server

    tar xzf hi-server-*-PRIVATE.tar.gz && cd hi-server && ./start.sh

It is portable and needs no root: the program, key, SQLite database (`data/hi.db`)
and log all stay in that folder. See `packaging/hi-server.txt` for updating,
backups, starting at boot and disk limits.

Open TCP port 8477 in the server's and the hosting provider's firewall. **Register
at `hi://accounts.hi/register` straight away: the first account is the
administrator.** Users, moderators and domains are managed at
`hi://accounts.hi/admin`, announcements and boards at `hi://forum.hi/admin`.

## Building

    (cd hi && go run ./cmd/hi-keygen)   # once
    packaging/build.sh                  # server, proxy app, add-on -> dist/

The browser is built by the workflows in the Actions tab, or locally with
`browser/build-linux.sh` and `browser/build-windows.sh`; see the top of
`browser/fork.py` for getting the source.

`hi-protocol-*.xpi` adds `hi://` to an unmodified Pale Moon. The one difference
from Hi Browser is that page scripts there cannot use `document.cookie`.
