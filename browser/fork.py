#!/usr/bin/env python3
"""Turn a clean Pale Moon source tree into Hi Browser.

    git clone --depth 1 --branch 35.1.0_Release --recurse-submodules \
        --shallow-submodules https://repo.palemoon.org/MoonchildProductions/Pale-Moon src
    python3 fork.py src

Pale Moon's name and artwork are trademarks that modified builds may not use,
so this adds separate branding. It can be run again after editing hi-protocol/.
Needs Pillow for the icons.
"""
import base64
import io
import os
import re
import shutil
import sys

from PIL import Image, ImageDraw

HERE = os.path.dirname(os.path.abspath(__file__))
SRC = os.path.abspath(sys.argv[1] if len(sys.argv) > 1 else os.path.join(HERE, "src"))
PM = os.path.join(SRC, "palemoon")
BRAND = os.path.join(PM, "branding", "hi")
NAME = "Hi Browser"
EXE = "hi-browser"
with open(os.path.join(HERE, "..", "VERSION")) as _f:
    VERSION = _f.read().strip()
TEAL, CREAM = (23, 59, 69), (244, 242, 236)


def edit(path, *subs):
    """Apply regex replacements; each must match or already be applied."""
    with open(path, encoding="utf-8") as f:
        old = text = f.read()
    for pat, new in subs:
        text, n = re.subn(pat, lambda m: new, text, flags=re.M)
        if not n and new.strip() not in text:
            sys.exit("%s: pattern not found: %s" % (path, pat))
    if text != old:
        with open(path, "w", encoding="utf-8", newline="\n") as f:
            f.write(text)


def icon(size):
    """A speech bubble saying "hi", drawn large and scaled down."""
    s = 1024
    im = Image.new("RGBA", (s, s), (0, 0, 0, 0))
    d = ImageDraw.Draw(im)
    d.rounded_rectangle((40, 90, 984, 800), 190, fill=TEAL)
    d.polygon([(250, 760), (250, 980), (500, 780)], fill=TEAL)
    d.rectangle((270, 210, 370, 680), fill=CREAM)          # h
    d.rounded_rectangle((270, 370, 600, 900), 150, fill=CREAM)
    d.rounded_rectangle((370, 460, 500, 900), 65, fill=TEAL)
    d.rectangle((260, 680, 610, 800), fill=TEAL)
    d.rectangle((690, 370, 790, 680), fill=CREAM)          # i
    d.ellipse((680, 210, 800, 330), fill=CREAM)
    return im.resize((size, size), Image.LANCZOS)


def canvas(w, h, size, bg=CREAM, mode="RGB", at=None):
    im = Image.new(mode, (w, h), bg)
    ic = icon(size)
    im.paste(ic, at or ((w - size) // 2, (h - size) // 2), ic)
    return im


def branding():
    shutil.rmtree(BRAND, ignore_errors=True)
    shutil.copytree(os.path.join(PM, "branding", "unofficial"), BRAND)
    p = lambda *a: os.path.join(BRAND, *a)
    for n in (16, 32, 48):
        icon(n).save(p("default%d.png" % n))
    icon(128).save(p("mozicon128.png"))
    for n in (48, 64):
        icon(n).save(p("content", "icon%d.png" % n))
    icon(192).save(p("content", "about-logo.png"))
    icon(384).save(p("content", "about-logo@2x.png"))
    canvas(300, 236, 200, (0, 0, 0, 0), "RGBA").save(p("content", "about.png"))
    canvas(700, 410, 230, at=(40, 80)).save(p("content", "about-background.png"))
    canvas(512, 320, 160).save(p("background.png"))
    for n, size in ((150, 270), (70, 126)):
        canvas(size, size, size * 2 // 3, (0, 0, 0, 0), "RGBA").save(p("VisualElements_%d.png" % n))
    sizes = [(n, n) for n in (16, 24, 32, 48, 64, 256)]
    for n in ("firefox.ico", "document.ico"):
        icon(256).save(p(n), sizes=sizes)
    for n in ("newtab.ico", "newwindow.ico", "pbmode.ico"):
        icon(16).save(p(n), sizes=[(16, 16)])
    canvas(239, 42, 38, at=(2, 2)).convert("P").save(p("appname.bmp"))
    for n in ("wizHeader.bmp", "wizHeaderRTL.bmp"):
        canvas(150, 57, 48).save(p(n))
    canvas(164, 314, 130).save(p("wizWatermark.bmp"))
    for n in ("disk.icns", "document.icns", "firefox.icns", "newmoon.desktop"):
        os.remove(p(n))  # macOS art and an unused launcher

    os.rename(p("palemoon.VisualElementsManifest.xml"), p(EXE + ".VisualElementsManifest.xml"))
    edit(p("moz.build"), (r"palemoon\.VisualElementsManifest", EXE + ".VisualElementsManifest"))
    edit(p("configure.sh"), (r'"New Moon"', '"%s"' % NAME))
    edit(p("locales", "en-US", "brand.dtd"), ("New Moon", NAME), ("a community developer", "the hi network"))
    edit(p("locales", "en-US", "brand.properties"), ("New Moon", NAME), ("=Moonchild$", "=the hi network"))
    edit(p("locales", "en-US", "browserconfig.properties"),
         (r"startup\.homepage=.*", "startup.homepage=hi://forum.hi/"),
         (r"homepage_reset=.*", "homepage_reset=hi://forum.hi/"))
    edit(p("content", "aboutDialog.css"), (r"background-color: #000", "background-color: #f4f2ec"),
         (r"  color: #fff", "  color: #23211c"))
    edit(p("branding.nsi"), ("New Moon", NAME), ("Moonchild Productions", "hi network"),
         (r"https?://www\.palemoon\.org[^\"]*", "hi://forum.hi/"))
    # A fork should not lean on Pale Moon's sync servers or first-run pages.
    edit(p("pref", "palemoon-branding.js"),
         (r'^pref\("services\.sync\..*URL".*\n', ""),
         (r'(?<="app\.vendorURL", ")[^"]*', "hi://forum.hi/"),
         (r'(?<="startup\.homepage_welcome_url",")[^"]*', "hi://accounts.hi/register"),
         (r'(?<="startup\.homepage_override_url",")[^"]*', ""),
         (r'(?<="app\.releaseNotesURL", ")[^"]*', "hi://forum.hi/"))
    # Ordinary websites expect a Firefox-like user agent, as Pale Moon sends.
    with open(p("pref", "palemoon-branding.js"), "a") as f:
        f.write('\npref("general.useragent.compatMode", 2);\n'
                'pref("general.useragent.compatMode.gecko", true);\n'
                'pref("general.useragent.compatMode.firefox", true);\n'
                'pref("general.useragent.compatMode.version", "140.0");\n')
    path = os.path.join(PM, "locales", "generic", "profile", "bookmarks.html.in")
    links = ("Search", "search"), ("Forum", "forum"), ("Whois", "whois"), ("My Account", "accounts")
    text = open(path, encoding="utf-8").read()
    text = re.sub(r"(    <DL><p>\n)(?: +<DT><A HREF=.*\n)+", lambda m: m.group(1) + "".join(
        '        <DT><A HREF="hi://%s.hi/">%s</A>\n' % (host, name) for name, host in links), text)
    with open(path, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    with open(p("license.txt"), "w") as f:
        f.write("%s is a modified version of the Pale Moon web browser.\n"
                "It is not made or endorsed by Moonchild Productions.\n\n"
                "Source code is available under the Mozilla Public License 2.0:\n"
                "https://www.mozilla.org/MPL/2.0/\n"
                "Original source: https://repo.palemoon.org/MoonchildProductions/Pale-Moon\n" % NAME)


def identity():
    edit(os.path.join(PM, "confvars.sh"),
         (r"^MOZ_APP_BASENAME=.*", "MOZ_APP_BASENAME=HiBrowser\nMOZ_APP_NAME=" + EXE)
         if EXE not in open(os.path.join(PM, "confvars.sh")).read() else (r"^MOZ_APP_BASENAME=.*", "MOZ_APP_BASENAME=HiBrowser"),
         (r"^MOZ_APP_VENDOR=.*", "MOZ_APP_VENDOR=HiNetwork"),
         (r"^MOZ_BRANDING_DIRECTORY=.*", "MOZ_BRANDING_DIRECTORY=palemoon/branding/hi"),
         (r"^MOZ_SERVICES_SYNC=1", "MOZ_SERVICES_SYNC="))
    # Vendor and Name decide the profile folder, which must not be Pale Moon's.
    edit(os.path.join(PM, "app", "application.ini"),
         (r"^Vendor=.*", "Vendor=Hi Network"), (r"^Name=.*", "Name=" + NAME))


def protocol():
    dst = os.path.join(PM, "components", "hi")
    os.makedirs(dst, exist_ok=True)
    ca = open(os.path.join(HERE, "..", "hi", "internal", "proto", "ca.pem")).read()
    ca = "".join(l for l in ca.splitlines() if "-----" not in l)
    with open(os.path.join(HERE, "..", "hi", "internal", "proto", "iana-tlds.txt")) as f:
        real = [l.strip() for l in f if not l.startswith("#")]
    js = open(os.path.join(HERE, "hi-protocol", "hiProtocol.js")).read()
    with open(os.path.join(dst, "hiProtocol.js"), "w", newline="\n") as f:
        f.write(js.replace("@CA_BASE64@", ca).replace("@REAL_TLDS@", " ".join(real)))
    shutil.copy(os.path.join(HERE, "hi-protocol", "hiProtocol.manifest"), dst)
    with open(os.path.join(dst, "moz.build"), "w", newline="\n") as f:
        f.write("EXTRA_COMPONENTS += [\n    'hiProtocol.js',\n    'hiProtocol.manifest',\n]\n")
    path = os.path.join(PM, "components", "moz.build")
    if "'hi'," not in open(path).read():
        edit(path, (r"^    'fuel',", "    'fuel',\n    'hi',"))


def platform():
    # Pages may only use document.cookie on schemes the platform lists.
    edit(os.path.join(SRC, "platform", "dom", "base", "nsIDocument.h"),
         (r'^    return !scheme\.EqualsLiteral\("http"\) &&\n(           !scheme\.EqualsLiteral\("hi"\) &&\n)?',
          '    return !scheme.EqualsLiteral("http") &&\n           !scheme.EqualsLiteral("hi") &&\n'))


def addressbar():
    """Open hi names typed without a scheme as hi://, not http://."""
    path = os.path.join(PM, "base", "content", "urlbarBindings.xml")
    line = '            url = Services.io.getProtocolHandler("hi").wrappedJSObject.typed(url);\n'
    with open(path, encoding="utf-8", newline="") as f:
        s = f.read()
    if line not in s:
        s, n = re.subn(r"(          function continueOperation\(\)\n          \{\n)", lambda m: m.group(1) + line, s)
        if n != 1:
            sys.exit("urlbarBindings.xml: continueOperation not found")
        with open(path, "w", encoding="utf-8", newline="") as f:
            f.write(s)


def version():
    """Name packages and the About box after our own version. The internal version
    stays Pale Moon's, because add-ons and the update check depend on it."""
    edit(os.path.join(SRC, "platform", "toolkit", "mozapps", "installer", "package-name.mk"),
         (r"^MOZ_PKG_VERSION = (?!\$\(BUILDID\)).*", "MOZ_PKG_VERSION = " + VERSION))
    path = os.path.join(PM, "base", "content", "aboutDialog.xul")
    with open(path, newline="") as f:
        s = f.read()
    s, n = re.subn(r">Version: .*?[( ](32|64)-bit\)<",
                   r">Version: %s (based on Pale Moon __MOZ_APP_VERSION__, \1-bit)<" % VERSION, s)
    if n != 2:
        sys.exit("aboutDialog.xul: version labels not found")
    with open(path, "w", newline="") as f:
        f.write(s)


def search():
    """Make search.hi the default engine of the search box and the address bar."""
    region = os.path.join(PM, "locales", "en-US", "chrome", "browser-region", "region.properties")
    edit(region, (r"^browser\.search\.defaultenginename=.*", "browser.search.defaultenginename=search.hi"),
         *[(r"^browser\.search\.order\.%d=.*" % i, "browser.search.order.%d=%s" % (i, n)) for i, n in
           enumerate(("search.hi", "DuckDuckGo", "Mojeek", "Yahoo", "Bing"), 1)])
    plugins = os.path.join(PM, "locales", "en-US", "searchplugins")
    buf = io.BytesIO()
    icon(16).save(buf, "PNG")
    # The search service only takes http addresses; hi hosts open as hi:// anyway.
    with open(os.path.join(plugins, "search-hi.xml"), "w", newline="\n") as f:
        f.write('<?xml version="1.0" encoding="UTF-8"?>\n'
                '<OpenSearchDescription xmlns="http://a9.com/-/spec/opensearch/1.1/">\n'
                '  <ShortName>search.hi</ShortName>\n  <Description>Search the hi network</Description>\n'
                '  <InputEncoding>UTF-8</InputEncoding>\n'
                '  <Image width="16" height="16">data:image/png;base64,%s</Image>\n'
                '  <Url type="text/html" method="get" template="http://search.hi/search">\n'
                '    <Param name="q" value="{searchTerms}"/>\n  </Url>\n'
                '</OpenSearchDescription>\n' % base64.b64encode(buf.getvalue()).decode())
    path = os.path.join(plugins, "list.txt")
    names = open(path).read().split()
    if "search-hi" not in names:
        with open(path, "w", newline="\n") as f:
            f.write("\n".join(["search-hi"] + names) + "\n")


def windows():
    """Rename the Windows program, installer and registry entries, so that it
    can be installed next to Pale Moon without touching its settings."""
    app = os.path.join(PM, "app")
    old, new = os.path.join(app, "palemoon.exe.manifest"), os.path.join(app, EXE + ".exe.manifest")
    if os.path.exists(old):
        os.replace(old, new)
    nsis = os.path.join(PM, "installer", "windows", "nsis")
    files = [os.path.join(nsis, f) for f in os.listdir(nsis)]
    files += [os.path.join(PM, "installer", "windows", "app.tag"), new, os.path.join(app, "splash.rc"),
              os.path.join(PM, "components", "shell", "nsWindowsShellService.cpp")]
    for path in files:
        with open(path, "rb") as f:  # some are not UTF-8
            before = f.read()
        text = before
        for a, b in ((b"palemoon.exe", EXE.encode() + b".exe"), (b"PaleMoon", b"HiBrowser"),
                     (b"Pale Moon", NAME.encode()), (b"Moonchild Productions", b"hi network")):
            text = text.replace(a, b)
        if text != before:
            with open(path, "wb") as f:
                f.write(text)
    # Keep the copyright line, which credits the original authors.
    path = os.path.join(app, "module.ver")
    with open(path, "rb") as f:
        text = f.read()
    for key, value in (("COMPANYNAME", "hi network"), ("TRADEMARKS", ""), ("DESCRIPTION", NAME),
                       ("PRODUCTNAME", NAME), ("NAME", NAME)):
        text = re.sub(rb"(?m)^(WIN32_MODULE_" + key.encode() + rb"=)[^\r\n]*", lambda m: m.group(1) + value.encode(), text)
    with open(path, "wb") as f:
        f.write(text)


branding()
identity()
version()
search()
windows()
platform()
addressbar()
protocol()
print("%s is now %s" % (SRC, NAME))
