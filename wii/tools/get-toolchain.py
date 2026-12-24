#!/usr/bin/env python3
"""Unpacks the Wii compiler from devkitPro's official container image.

    tools/get-toolchain.py FOLDER

No docker and no root are needed. Only opt/devkitpro is kept. Each layer is
checked against its SHA-256 while it is read."""
import hashlib, json, os, sys, tarfile, urllib.request

REPO = "devkitpro/devkitppc"
INDEX = "20261102"
dest = os.path.abspath(sys.argv[1])

def get(url, **h):
    return urllib.request.urlopen(urllib.request.Request(url, headers=h), timeout=60)

token = json.load(get(f"https://auth.docker.io/token?service=registry.docker.io&scope=repository:{REPO}:pull"))["token"]
auth = {"Authorization": "Bearer " + token}
accept = ", ".join("application/vnd." + t for t in (
    "oci.image.index.v1+json", "docker.distribution.manifest.list.v2+json",
    "docker.distribution.manifest.v2+json", "oci.image.manifest.v1+json"))

def manifest(ref):
    return json.load(get(f"https://registry-1.docker.io/v2/{REPO}/manifests/{ref}", Accept=accept, **auth))

m = manifest(INDEX)
if "manifests" in m:
    m = manifest(next(x["digest"] for x in m["manifests"] if x["platform"]["architecture"] == "amd64"))

class Hashed:
    def __init__(self, f): self.f, self.h, self.n = f, hashlib.sha256(), 0
    def read(self, n=-1):
        b = self.f.read(n); self.h.update(b); self.n += len(b); return b

for l in m["layers"]:
    print(f"layer {l['digest'][7:19]} {l['size'] / 2**20:.0f} MB", flush=True)
    src = Hashed(get(f"https://registry-1.docker.io/v2/{REPO}/blobs/{l['digest']}", **auth))
    kept = 0
    with tarfile.open(fileobj=src, mode="r|*") as t:
        for e in t:
            if e.name.lstrip("./").startswith("opt/devkitpro") and "/.wh." not in e.name:
                t.extract(e, dest, filter="tar"); kept += 1
    while src.read(1 << 20): pass
    if "sha256:" + src.h.hexdigest() != l["digest"]:
        sys.exit("the download is damaged: " + l["digest"])
    print(f"  ok, {kept} files kept", flush=True)
print("DEVKITPRO=" + os.path.join(dest, "opt/devkitpro"))
