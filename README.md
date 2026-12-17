# hi network

Websites on `.hi`, `.wd`, `.qqq` and other domains, opened with `hi://` addresses
and served from ports on people's own computers.

| Part | Where | What it does |
| --- | --- | --- |
| Central server | `hi/cmd/hi-server` | Routes every domain; hosts `search.hi`, `whois.hi`, `forum.hi` and `accounts.hi` (port 8477) |
| Proxy app | `hi/cmd/hi-proxy` | Links to an account, claims domains, forwards each to a local port |
| Static host | `hi/cmd/hi-host` | A window that serves folders as websites, each on its own port, with `.htaccess` and server-side JavaScript pages (GTK 4 on Linux, Win32 on Windows) |
| Browser | `browser/` | Hi Browser, a rebranded Pale Moon fork that understands `hi://` |
| Phone browsers | `mobile/` | Hi Browser for Android 7+ (WebView) and iOS 17+ (WKWebView) |

## How it works

hi is HTTP/1.1 over TLS to one central server. The browser sends requests for hi
domains to the server; the server passes each through the owner's proxy app,
which holds an outgoing connection, so no router setup is needed. Details are in
`hi/internal/proto/proto.go`.

The central server can read all traffic, like any web host: it is not end-to-end
encrypted.

### Domain endings

The central server holds the list of endings; the administrator edits it at
`hi://accounts.hi/admin`. Proxy apps and browsers fetch it from `/_hi/tlds` and
remember it, so a new ending needs no new build. Endings of the public internet
(`hi/internal/proto/iana-tlds.txt`) are refused by the server and by every browser.

### Logging in to other sites

Any site on the network can let people log in with their hi account. There is nothing
to register: a site is known by its domain, and the central server only sends the
answer to that domain. JavaScript pages of hi-host just call `hi.login()`; `packaging/demo`
shows it. Other programs follow the three steps in `hi/internal/server/signin.go`, a
small part of OAuth 2 with PKCE. They must trust `hi/internal/proto/ca.pem` for the
last one, `POST https://SERVER:8477/_hi/signin`.

### Search

The crawler visits sites that are online: up to 50 pages each, about every 6
hours. It obeys `robots.txt` as `hi-search`. The index is `data/search.db`, at most
about 50 MB (`-max-index`); it can be deleted and fills itself again.

## Keys

`hi-keygen` writes private keys to `secrets/`, which git ignores. Only the public
certificate, `hi/internal/proto/ca.pem`, is in the repository, and apps and
browsers trust it alone. It is restricted to the central server's address. Back
up `secrets/`: a new authority means rebuilding every app and browser. To move to
another IP address, delete `secrets/`, run `hi-keygen -ip`, change the address in
`proto.go`, `browser/hi-protocol/hiProtocol.js`, `Hi.java` and `Hi.swift`, and rebuild.

## Central server

    tar xzf hi-server-*-PRIVATE.tar.gz && cd hi-server && ./start.sh

It is portable and needs no root: the program, key, SQLite database (`data/hi.db`)
and log all stay in that folder. See `packaging/hi-server.txt` for updating,
backups, starting at boot and disk limits.

Open TCP port 8477 in the server's and the hosting provider's firewall. **Register
at `hi://accounts.hi/register` straight away: the first account is the
administrator.** Users, moderators and domains are managed at
`hi://accounts.hi/admin`, announcements and boards at `hi://forum.hi/admin`.

Every domain can have a one-page homepage, written in Markdown at `hi://accounts.hi/`
and served by the central server whenever no proxy app is serving the domain.

`img.hi` hosts pictures (each made smaller than 1 MB) and `hosehbo.hi`, called Ho Seh Bo,
hosts videos (each below 8 MB, up to 30 minutes, as MP4 and WebM). Their links show up as
pictures and players on the forum, in private messages and on homepages. Videos need
`ffmpeg` and `ffprobe` on the server, installed or placed next to `hi-server`. Total disk
use is limited by `-max-images` (2000 MB) and `-max-videos` (4000 MB).

## Building

The version number of everything is in the file `VERSION`.

    (cd hi && go run ./cmd/hi-keygen)   # once
    packaging/build.sh                  # server, proxy app, static host, add-on -> dist/

`build.sh` needs gcc and `libgtk-4-dev` for the Linux static host.

The browser is built by the workflows in the Actions tab, or locally with
`browser/build-linux.sh` and `browser/build-windows.sh`; see the top of
`browser/fork.py` for getting the source.
`packaging/browser-deb.sh` turns a finished Linux build into a `.deb`.

`hi-protocol-*.xpi` adds `hi://` to an unmodified Pale Moon. The one difference
from Hi Browser is that page scripts there cannot use `document.cookie`.

The phone browsers are built by the Android and iOS workflows, which also open the
live sites in an emulator and a simulator. The APK is signed with the build
machine's test key, so uninstall the old copy before installing a newer build. The
`.ipa` is unsigned: sign it with an Apple account (for example with Sideloadly or
AltStore) to install it.
