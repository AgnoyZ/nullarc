#!/usr/bin/env python3
"""Check the WindowServer's mapped GPU images against the files being staged.

The old runbook grepped a path substring and then grepped the inode anywhere in the whole lsof output,
which accepts a shader-cache entry, the accompanying libnvmtl_translate.dylib, or a mapping from another
process.  This tool reads the lsof table entry by entry instead:

  * only `txt REG` entries for the selected WindowServer PID are mappings of an executable/library;
  * a role is matched only by an EXACT path from its target set (never by basename or substring);
  * the mapped DEVICE and NODE must equal the staging file's device (major,minor) and inode, and its
    SIZE/OFF must equal the file size;
  * multiple target paths of one role must be hard links (same device+inode), so the two System/Library
    names of the same image are both accepted while two different files never are;
  * the image's SHA-256 and Mach-O UUID must equal the sealed candidate pins.

`--identity-source map` reads the historical `--- on-disk identities ---` / `--- UUIDs ---` sections that
the e754 capture carries (the live files have since been replaced); the default is the filesystem.

Exit 0 with WS_MAP_OK, 4 with WS_MAP_REFUSED reason=..., 2 on usage.
"""
import argparse
import hashlib
import os
import re
import subprocess
import sys

LSOF = re.compile(r"^(\S+)\s+(\d+)\s+(\S+)\s+(\S+)\s+(REG|CHR)\s+(\S+)\s+(\S+)\s+(\d+)\s+(.+?)\s*$")
IDENT = re.compile(r"^(/.+?)\s+inode=(\d+)\s+size=(\d+)\s+mode=(\S+)\s+dev=(\d+)\s*$")
SHA = re.compile(r"^([0-9a-fA-F]{64})\s+(/.+?)\s*$")
UUID = re.compile(r"^UUID:\s+([0-9A-Fa-f-]+)\s+\(([^)]*)\)\s+(/.+?)\s*$")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def major_minor(dev):
    return "%d,%d" % (os.major(dev), os.minor(dev))


def dwarfdump_uuid(path):
    try:
        p = subprocess.run(["dwarfdump", "--uuid", path], stdout=subprocess.PIPE,
                           stderr=subprocess.STDOUT, text=True, timeout=60)
    except (OSError, subprocess.TimeoutExpired) as exc:
        return "", "dwarfdump: %s" % exc
    m = re.search(r"^UUID:\s+([0-9A-Fa-f-]+)", p.stdout, re.M)
    return (m.group(1) if m else ""), ("" if m else p.stdout.strip()[:200])


def parse_map(path):
    """Return (entries, identity) where entries are txt/REG mappings and identity is the optional
    historical on-disk section keyed by path."""
    entries, identity = [], {}
    mode = "lsof"
    with open(path, "r", errors="replace") as f:
        for line in f:
            s = line.rstrip("\n")
            if s.startswith("--- on-disk identities ---"):
                mode = "ident"; continue
            if s.startswith("--- UUIDs ---"):
                mode = "uuid"; continue
            if s.startswith("--- ") or s.startswith("["):
                mode = "lsof"; continue
            if mode == "lsof":
                m = LSOF.match(s)
                if not m:
                    continue
                if m.group(4).lower() != "txt" or m.group(5) != "REG":
                    continue
                entries.append({"comm": m.group(1), "pid": int(m.group(2)), "fd": m.group(4),
                                "dev": m.group(6), "size": m.group(7), "inode": int(m.group(8)),
                                "name": m.group(9)})
            elif mode == "ident":
                m = IDENT.match(s)
                if m:
                    rec = identity.setdefault(m.group(1), {})
                    rec["inode"] = int(m.group(2))
                    rec["size"] = int(m.group(3))
                    raw = m.group(5)
                    rec["dev"] = major_minor(int(raw)) if raw.isdigit() else raw
                else:
                    m = SHA.match(s)
                    if m:
                        identity.setdefault(m.group(2), {})["sha256"] = m.group(1).lower()
            elif mode == "uuid":
                m = UUID.match(s)
                if m:
                    identity.setdefault(m.group(3), {})["uuid"] = m.group(1).upper()
    return entries, identity


def split_role(spec):
    if "=" not in spec:
        raise ValueError("want ROLE=PATH[,PATH...]")
    role, paths = spec.split("=", 1)
    return role, [p for p in paths.split(",") if p]


def main(argv):
    ap = argparse.ArgumentParser(add_help=True)
    ap.add_argument("--map", required=True)
    ap.add_argument("--ws-pid", type=int, required=True)
    ap.add_argument("--target", action="append", default=[], help="ROLE=PATH[,PATH...] (exact paths)")
    ap.add_argument("--expect", action="append", default=[], help="ROLE=SHA256[:UUID]")
    ap.add_argument("--identity-source", choices=["fs", "map"], default="fs")
    a = ap.parse_args(argv)

    targets, expects = {}, {}
    try:
        for spec in a.target:
            role, paths = split_role(spec)
            targets[role] = paths
        for spec in a.expect:
            role, val = spec.split("=", 1)
            sha, _, uuid = val.partition(":")
            expects[role] = (sha.lower(), uuid.upper())
    except ValueError as exc:
        print("WS_MAP_REFUSED reason=%s" % exc)
        return 2
    if not targets or not expects:
        print("WS_MAP_REFUSED reason=no targets/expectations")
        return 2
    if set(targets) != set(expects):
        print("WS_MAP_REFUSED reason=target/expect role mismatch (%s vs %s)"
              % (",".join(sorted(targets)), ",".join(sorted(expects))))
        return 4

    entries, identity = parse_map(a.map)
    if not entries:
        print("WS_MAP_REFUSED reason=no-txt-REG-mappings")
        return 4

    ignored = 0
    for role in sorted(targets):
        paths = targets[role]
        want_sha, want_uuid = expects[role]
        stats = []
        if a.identity_source == "map":
            # Historical replay: the capture's own on-disk identity section is the staging identity.  The
            # live files have been replaced since, so the filesystem is deliberately not consulted.
            recs = []
            for p in paths:
                rec = identity.get(p)
                if not rec or "sha256" not in rec or "inode" not in rec or "size" not in rec:
                    print("WS_MAP_REFUSED role=%s reason=no-on-disk-identity-in-map path=%s" % (role, p))
                    return 4
                recs.append(rec)
            dev, ino, size = recs[0]["dev"], recs[0]["inode"], recs[0]["size"]
            for p, rec in zip(paths[1:], recs[1:]):
                if rec["dev"] != dev or rec["inode"] != ino:
                    print("WS_MAP_REFUSED role=%s reason=target-hardlink-split path=%s (%s/%s != %s/%s)"
                          % (role, p, rec["dev"], rec["inode"], dev, ino))
                    return 4
        else:
            # A role's own hard-link group: every target path must exist and share one device+inode.
            for p in paths:
                try:
                    st = os.stat(p)
                except OSError as exc:
                    print("WS_MAP_REFUSED role=%s reason=target-missing path=%s (%s)" % (role, p, exc.strerror))
                    return 4
                stats.append((p, st))
            dev = major_minor(stats[0][1].st_dev)
            ino = stats[0][1].st_ino
            size = stats[0][1].st_size
            for p, st in stats[1:]:
                if major_minor(st.st_dev) != dev or st.st_ino != ino:
                    print("WS_MAP_REFUSED role=%s reason=target-hardlink-split path=%s (%s/%s != %s/%s)"
                          % (role, p, major_minor(st.st_dev), st.st_ino, dev, ino))
                    return 4

        # Exact-path mapping for this WindowServer PID, in the lsof table, one entry at a time.
        hits = [e for e in entries if e["pid"] == a.ws_pid and e["name"] in paths]
        if not hits:
            others = [e for e in entries if e["pid"] == a.ws_pid and
                      (os.path.basename(e["name"]) in {os.path.basename(p) for p in paths} or
                       "nvmtl" in e["name"].lower())]
            why = "no exact txt/REG mapping for pid %d" % a.ws_pid
            if others:
                why += "; same-basename/accompanying entries are not the target: " + \
                       ",".join(e["name"] for e in others[:4])
            print("WS_MAP_REFUSED role=%s reason=%s" % (role, why))
            return 4
        # The mapping the runtime actually has is the one whose inode must match the staging file.
        hit = next((e for e in hits if e["inode"] == ino and e["dev"] == dev), None)
        if hit is None:
            e = hits[0]
            print("WS_MAP_REFUSED role=%s reason=inode/device-mismatch mapped=%s/%d staging=%s/%d path=%s"
                  % (role, e["dev"], e["inode"], dev, ino, e["name"]))
            return 4
        if hit["size"].isdigit() and int(hit["size"]) != size:
            print("WS_MAP_REFUSED role=%s reason=size-mismatch mapped=%s staging=%d path=%s"
                  % (role, hit["size"], size, hit["name"]))
            return 4

        if a.identity_source == "map":
            rec = identity[hit["name"]]
            if rec["inode"] != hit["inode"] or rec["dev"] != hit["dev"] or rec["size"] != int(hit["size"]):
                print("WS_MAP_REFUSED role=%s reason=map-table-disagrees-with-identity-section path=%s"
                      % (role, hit["name"]))
                return 4
            got_sha = rec["sha256"]
            got_uuid = rec.get("uuid", "")
        else:
            got_sha = sha256(stats[0][0])
            got_uuid = ""
            if want_uuid:
                got_uuid, err = dwarfdump_uuid(stats[0][0])
                if not got_uuid:
                    print("WS_MAP_REFUSED role=%s reason=uuid-unreadable path=%s (%s)"
                          % (role, stats[0][0], err))
                    return 4

        if got_sha != want_sha:
            print("WS_MAP_REFUSED role=%s reason=candidate-sha-mismatch path=%s got=%s want=%s"
                  % (role, hit["name"], got_sha, want_sha))
            return 4
        if want_uuid and got_uuid.upper() != want_uuid:
            print("WS_MAP_REFUSED role=%s reason=candidate-uuid-mismatch path=%s got=%s want=%s"
                  % (role, hit["name"], got_uuid, want_uuid))
            return 4
        print("WS_MAP role=%s path=%s dev=%s inode=%d size=%s sha256=%s uuid=%s"
              % (role, hit["name"], hit["dev"], hit["inode"], hit["size"], got_sha, got_uuid or "-"))

    for e in entries:
        if e["pid"] == a.ws_pid and not any(e["name"] in ps for ps in targets.values()):
            ignored += 1
    print("WS_MAP_OK roles=%d entries=%d ignored_txt_entries=%d ws_pid=%d"
          % (len(targets), len(entries), ignored, a.ws_pid))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
