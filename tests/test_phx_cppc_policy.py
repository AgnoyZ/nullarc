#!/usr/bin/env python3
import subprocess
import tempfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]

SOURCE = r'''
#include "phx_cppc_policy.h"
#include <cassert>
using namespace phx;
int main() {
  auto d = RescueOptions::parse("-phxdytc=dupf");
  assert(d.dytc == DytcMode::Dupf && d.dytcRequested);
  assert(RescueOptions::parse("-phxdytc=invalid").dytc == DytcMode::Keep);
  assert(!RescueOptions::parse("-phxdytc=invalid").dytcRequested);
  assert(dytcReassertCode(DytcMode::Keep) == 0);
  assert(dytcReassertCode(DytcMode::Duap) == 1);
  assert(dytcReassertCode(DytcMode::Dupf) == 2);
  assert(dytcReassertCode(DytcMode::Dubt) == 3);
  Policy p({}, {}, true);
  auto boot = p.boot(0);
  assert(boot.applyCppc && boot.applyBoost && boot.epp == 128 && boot.maxPerformance == 160);
  assert(boot.applyDytc && boot.dytc == DytcMode::Dupf);
  assert(!p.boot(1).applyCppc);
  assert(p.boot(2).dytc == DytcMode::Keep);
  assert(!p.update(0, PowerSource::AC).powerTransition);
  assert(p.update(500, PowerSource::AC).powerTransition);
  assert(!p.update(600, PowerSource::Battery).powerTransition);
  assert(p.update(1100, PowerSource::Battery).powerTransition);
  p.sleep(700);
  assert(!p.update(2000, PowerSource::AC).powerTransition);
  p.wake(2100);
  Policy off(RescueOptions::parse("-phxoff"), {}, true);
  assert(!off.boot(0).applyCppc);
  Policy pmf(RescueOptions::parse("-phxpmf_off"), {}, true);
  assert(pmf.boot(0).applyCppc);
  assert(pmf.boot(1).dytc == DytcMode::Keep);
  Policy pmfDupf(RescueOptions::parse("-phxpmf_off -phxdytc=dupf"), {}, true);
  assert(pmfDupf.boot(0).applyCppc && pmfDupf.boot(1).dytc == DytcMode::Keep);
  const DytcMode modes[] = {DytcMode::Duap, DytcMode::Dupf, DytcMode::Dubt};
  const char *names[] = {"duap", "dupf", "dubt"};
  for (int i = 0; i < 3; ++i) {
    const char *arg = names[i];
    std::string cmd = std::string("-phxdytc=") + arg;
    auto explicitPolicy = Policy(RescueOptions::parse(cmd), {}, false);
    auto explicitBoot = explicitPolicy.boot(0);
    assert(explicitBoot.applyCppc && explicitBoot.applyDytc && explicitBoot.dytc == modes[i]);
  }
  Policy keep(RescueOptions::parse("-phxdytc=keep"), {}, false);
  assert(keep.boot(0).applyCppc && !keep.boot(1).applyDytc);
  Policy pm(RescueOptions::parse("-phxpm_off"), {}, true);
  assert(!pm.boot(0).applyCppc);
  Policy self(RescueOptions::parse("-phxselfstart_off"), {}, true);
  assert(!self.boot(0).applyCppc);
  Policy offDupf(RescueOptions::parse("-phxoff -phxdytc=dupf"), {}, false);
  auto offAction = offDupf.boot(0);
  assert(!offAction.applyCppc && !offAction.applyBoost && offAction.dytc == DytcMode::Keep);
  assert(boot.epp != 64);
}
'''

with tempfile.TemporaryDirectory() as td:
    src = Path(td) / 'policy_test.cpp'
    binary = Path(td) / 'policy_test'
    src.write_text(SOURCE)
    subprocess.run(['clang++', '-std=c++17', '-Wall', '-Wextra', '-Werror', '-I', str(ROOT / 'src/phxcppc'),
                    str(src), str(ROOT / 'src/phxcppc/phx_cppc_policy.cpp'), '-o', str(binary)], check=True)
    subprocess.run([str(binary)], check=True)
print('phx_cppc_policy: OK')
