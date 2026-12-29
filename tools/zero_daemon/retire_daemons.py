#!/usr/bin/env python3
# SPDX-License-Identifier: MIT
"""Offline journaled retirement and verified rollback for NullArc daemons."""
import argparse, hashlib, json, os, shutil, stat, uuid
from pathlib import Path
FOUR=("local.nullarc.phx-m2-rearm.plist","local.nullarc.phx-zerocopy.plist","local.nullarc.phx-vcn.plist","local.nullarc.phx-power-tune.plist")
FIVE=("local.phxv2startup.plist",)+FOUR
SCRIPTS=("phx-m2-rearm.sh","phx-zerocopy.sh","phx-vcn.sh","phx-power-tune.sh")
KEXTS=("PhxBringup.kext","PhxAccel.kext","PhxCPPC.kext","NMTrustList.kext")
def sha(p):
 h=hashlib.sha256()
 if p.is_symlink(): return hashlib.sha256(os.readlink(p).encode()).hexdigest()
 if p.is_file():
  with p.open("rb") as f:
   for b in iter(lambda:f.read(1048576),b""): h.update(b)
 elif p.is_dir():
  for c in sorted(p.rglob("*")): h.update(str(c.relative_to(p)).encode()+bytes([0])+sha(c).encode())
 return h.hexdigest()
def journal_write(tx,j):
 tx.mkdir(parents=True,exist_ok=True); t=tx/"journal.json.tmp"
 with t.open("w") as f: json.dump(j,f,indent=2,sort_keys=True); f.write(chr(10)); f.flush(); os.fsync(f.fileno())
 os.replace(t,tx/"journal.json"); fd=os.open(tx,os.O_RDONLY); os.fsync(fd); os.close(fd)
def pathset(root,scope,private):
 names=FOUR if scope=="four-kernel-owned" else FIVE
 out=[root/"Library/LaunchDaemons"/n for n in names]+[root/"Library/Application Support/NullArc"/n for n in SCRIPTS]+[root/"Library/Extensions"/n for n in KEXTS]
 if scope=="all-five": out.append(root/"Users/Shared/phx-v2")
 if private: out.append(root/private.lstrip("/"))
 return out
def inventory(root,paths):
 out=[]
 for p in paths:
  if not p.exists() and not p.is_symlink(): continue
  s=p.lstat(); typ="symlink" if stat.S_ISLNK(s.st_mode) else "directory" if stat.S_ISDIR(s.st_mode) else "file"
  out.append({"path":str(p.relative_to(root)),"type":typ,"mode":stat.S_IMODE(s.st_mode),"sha256":sha(p)})
 return out
def remove(p):
 if p.is_symlink() or p.is_file(): p.unlink(missing_ok=True)
 elif p.is_dir(): shutil.rmtree(p)
def copy(src,dst):
 dst.parent.mkdir(parents=True,exist_ok=True)
 if src.is_symlink(): dst.symlink_to(os.readlink(src))
 elif src.is_dir(): shutil.copytree(src,dst,symlinks=True)
 else: shutil.copy2(src,dst)
def main():
 ap=argparse.ArgumentParser(); sp=ap.add_subparsers(dest="cmd",required=True)
 for name in ("preflight","retire","rollback"):
  q=sp.add_parser(name); q.add_argument("--root",required=True); q.add_argument("--tx-dir",required=True); q.add_argument("--scope",choices=("four-kernel-owned","all-five"),default="four-kernel-owned"); q.add_argument("--private-dir")
  if name in ("retire","rollback"): q.add_argument("--apply",action="store_true"); q.add_argument("--dry-run",action="store_true")
  if name=="retire": q.add_argument("--confirm-live-root",action="store_true")
 q=sp.add_parser("verify"); q.add_argument("--tx-dir",required=True); a=ap.parse_args(); tx=Path(a.tx_dir)
 if a.cmd=="verify":
  j=json.loads((tx/"journal.json").read_text())
  for e in j["entries"]:
   b=tx/"backup"/e["path"]; assert b.exists() and sha(b)==e["sha256"],e["path"]
  print("verified"); return 0
 root=Path(a.root)
 if a.cmd=="retire" and root.resolve()==Path("/") and a.apply and not a.confirm_live_root: raise SystemExit("refusing root without --confirm-live-root")
 rows=inventory(root,pathset(root,a.scope,a.private_dir))
 if a.cmd=="preflight": print(json.dumps(rows,indent=2)); return 0
 if a.cmd=="retire":
  tx.mkdir(parents=True,exist_ok=True)
  existing=tx/"journal.json"
  if existing.exists():
   j=json.loads(existing.read_text())
   if j.get("scope")!=a.scope: raise SystemExit("transaction scope mismatch")
  else: j={"transaction_id":uuid.uuid4().hex,"scope":a.scope,"state":"preflight","entries":rows}
  if not a.apply or a.dry_run: print(json.dumps(j,indent=2)); return 0
  if j["state"] in ("preflight",): journal_write(tx,j)
  for e in rows:
   src=root/e["path"]; dst=tx/"backup"/e["path"]
   if not dst.exists() and not dst.is_symlink(): copy(src,dst)
   if sha(dst)!=e["sha256"]: raise SystemExit("backup verification failed, sources preserved")
  if j["state"]=="preflight": j["state"]="backed_up"; journal_write(tx,j)
  if j["state"]=="backed_up": j["state"]="disabled"; journal_write(tx,j)
  for e in rows: remove(root/e["path"])
  j["state"]="removed"; journal_write(tx,j); j["state"]="committed"; journal_write(tx,j); return 0
 if not a.apply or a.dry_run: print("rollback dry-run"); return 0
 j=json.loads((tx/"journal.json").read_text())
 for e in j["entries"]:
  src=tx/"backup"/e["path"]; dst=root/e["path"]; remove(dst); copy(src,dst)
  if sha(dst)!=e["sha256"]: raise SystemExit("restore verification failed")
 j["state"]="rolled_back"; journal_write(tx,j); return 0
if __name__=="__main__": raise SystemExit(main())
