import hashlib, json, os, subprocess, sys, tempfile, unittest
from pathlib import Path
TOOL=Path(__file__).parents[1]/"tools/zero_daemon/retire_daemons.py"
def run(*args,ok=True):
 r=subprocess.run([sys.executable,str(TOOL),*map(str,args)],capture_output=True,text=True)
 if ok and r.returncode: raise AssertionError(r.stderr+r.stdout)
 if not ok and r.returncode==0: raise AssertionError("command unexpectedly succeeded")
 return r
class Retirement(unittest.TestCase):
 def setUp(self):
  self.tmp=tempfile.TemporaryDirectory(); self.base=Path(self.tmp.name); self.root=self.base/"root"; self.tx=self.base/"tx"; self.daemons=self.root/"Library/LaunchDaemons"; self.daemons.mkdir(parents=True)
  for name in ("local.phxv2startup.plist","local.nullarc.phx-m2-rearm.plist","local.nullarc.phx-zerocopy.plist","local.nullarc.phx-vcn.plist","local.nullarc.phx-power-tune.plist"):
   p=self.daemons/name; p.write_text(name); p.chmod(0o640)
 def tearDown(self): self.tmp.cleanup()
 def test_four_flow_and_permissions(self):
  original={p.name:(p.read_bytes(),p.stat().st_mode&0o777) for p in self.daemons.iterdir()}
  run("preflight","--root",self.root,"--tx-dir",self.tx)
  before={p.name:p.read_bytes() for p in self.daemons.iterdir()}
  run("retire","--root",self.root,"--tx-dir",self.tx,"--dry-run")
  self.assertEqual(before,{p.name:p.read_bytes() for p in self.daemons.iterdir()})
  run("retire","--root",self.root,"--tx-dir",self.tx,"--apply")
  self.assertEqual([p.name for p in self.daemons.iterdir()],["local.phxv2startup.plist"])
  run("verify","--tx-dir",self.tx)
  run("rollback","--root",self.root,"--tx-dir",self.tx,"--apply")
  self.assertEqual({p.name:(p.read_bytes(),p.stat().st_mode&0o777) for p in self.daemons.iterdir()},original)
 def test_all_five(self):
  shared=self.root/"Users/Shared/phx-v2/startup"; shared.mkdir(parents=True); (shared/"state").write_text("x")
  run("retire","--root",self.root,"--tx-dir",self.tx,"--scope","all-five","--apply")
  self.assertFalse((self.root/"Users/Shared/phx-v2").exists())
  run("rollback","--root",self.root,"--tx-dir",self.tx,"--scope","all-five","--apply")
  self.assertTrue((self.root/"Users/Shared/phx-v2/startup/state").exists())
 def test_hash_failure_and_live_root(self):
  run("retire","--root",self.root,"--tx-dir",self.tx,"--apply")
  j=json.loads((self.tx/"journal.json").read_text()); backup=self.tx/"backup"/j["entries"][0]["path"]; backup.write_text("bad")
  run("verify","--tx-dir",self.tx,ok=False)
  run("retire","--root","/","--tx-dir",self.base/"live","--apply",ok=False)
 def test_missing_optional(self): run("preflight","--root",self.base/"empty","--tx-dir",self.tx)
if __name__=="__main__": unittest.main()
