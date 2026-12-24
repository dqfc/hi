# hi-wii

Runs hi-host and hi-proxy on a Wii, with an FTP server for the files and a dashboard
in the browser to control everything. The TV only shows the addresses and who visits.

Go does not run on the Wii, so this is a new program in C that behaves like the two
originals. It reads and writes the same `hi-host.json` and `hi-proxy.json`.

## Using it

You need a Wii with the Homebrew Channel, connected to your home network in the Wii's
own settings, and an SD card or USB drive formatted as FAT32.

1. Copy the folder `apps` to the card and start **hi-wii** in the Homebrew Channel.
2. The TV shows an address such as `http://192.168.1.20/` and a password. Open the
   address in any browser at home and log in. The password disappears from the TV then.
3. To appear on the hi network, press **A** on the Wii Remote or GameCube pad, or
   *Link to my hi account* on the dashboard. A code appears. Log in at
   `hi://accounts.hi/link` and enter it there.
4. From then on the dashboard is also at `hi://<8 random letters and digits>.hi`. The
   name stays the same; you can take a new one or turn this off under *Domains*.

The first site is the folder `/hi/www` of the card, at port 8080. Put files there over
FTP (any user name, the password of the dashboard) or under *Files* on the dashboard,
and give the site a domain under *Domains*.

| On the Wii | |
| --- | --- |
| A | show a code for linking |
| B | cancel linking |
| HOME, or START on a GameCube pad | leave to the Homebrew Channel |
| RESET | start the program again |
| POWER | turn off, after everything is written |

The picture turns off after 10 minutes to protect the TV. Any button brings it back.

**Forgot the password?** Take the card out, delete the line `"password"` from
`hi/private/wii.json`, and the TV shows a new one at the next start.

## Safety

* The dashboard on the hi network is protected only by its password. After ten wrong
  ones, visitors from there have to wait ten minutes; you at home do not.
* As with every hi site, the people who run the central server can read what passes
  through it, including that password when you log in at the `.hi` address.
* FTP and the dashboard at home are not encrypted. FTP is never offered on the hi network.
* `hi/private` holds the settings and saved data. Neither FTP, the file manager nor a
  site can reach it.
* By default FTP and the file manager may change the whole card. *Files* has a switch
  that limits both to the folder `/hi`.
* Only turn on scripts for `.jshtml` pages that you trust.

## Running for months

* All memory for visitors is limited, and JavaScript has 16 MB of its own that is
  thrown away after every page.
* If the program crashes, hangs or runs out of memory, it starts itself again without
  the Homebrew Channel, and writes the reason to `hi/private/events.log`. If that
  happens again and again, it waits longer each time, up to five minutes.
* If nothing was heard from the network for some minutes, it is started again, and
  after many vain tries the whole program.
* Files are written next to the old ones and then swapped, so a power cut costs at most
  the newest change. It may leave a file ending in `.upload` behind, which can be deleted.
* To update from afar, upload the new `boot.dol` to `/apps/hi-wii/` and choose
  *Restart the program*. A file that is not a complete program is ignored.

After a power cut somebody has to start it by hand, unless the Wii has Priiloader or
something similar that starts it by itself.

## Limits compared with the originals

* 6 answers are made at once, only one of them by JavaScript. Others wait up to
  10 seconds and then get "503".
* A `.jshtml` page may take 5 seconds, print 2 MB and get 1 MB from a form. Saved data
  is limited to 1 MB for each site.
* 16 sites, of which 8 can be seen at the Wii's own address. All can have domains.
* The Wii has 24 network connections in total, so about 14 visitors at home at a time;
  more wait. Visitors from the hi network share a single connection.
* File names follow the rules of FAT: upper and lower case are the same, and
  `\ / : * ? " < > |` cannot be used.

## Building

    python3 -I tools/get-toolchain.py ../../toolchain   # once: devkitPPC and libogc, 1.5 GB
    make                  # build/wii/apps/hi-wii

`make linux` builds the same program for a computer, which is how most of it is
tested: `build/linux/hi-wii FOLDER`. `make SAN=1 linux` adds checks of memory use.
The files in `third_party` are Mbed TLS 3.6.8 and QuickJS-ng 0.18.0, unchanged and
under their own licences.

| | |
| --- | --- |
| `server.c`, `http.c` | connections and HTTP, on one thread that never waits |
| `tunnel.c`, `tls.c` | hi-proxy: linking, domains, and the tunnel (yamux over TLS) |
| `host.c`, `site.c`, `script.c`, `prelude.js` | hi-host: sites, files, `.jshtml` pages |
| `htaccess.c`, `rewrite.c`, `access.c`, `regex.c` | `.htaccess` |
| `signin.c` | signing in with a hi account, and saved data |
| `dash.c`, `dash.html`, `ftp.c` | the dashboard and FTP |
| `app.c` | the clock, the health of the network, and the watchdog |
| `plat_wii.c`, `restart_wii.S`, `main_wii.c` | what only the Wii has |
| `plat_linux.c`, `main_linux.c` | the same for testing on Linux |
