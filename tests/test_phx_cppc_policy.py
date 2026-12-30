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
  Policy p({}, {}, true);
  auto boot = p.boot(0);
  assert(boot.applyCppc && boot.applyBoost && boot.epp == 128 && boot.maxPerformance == 160);
  assert(boot.applyDytc && boot.dytc == DytcMode::Dupf);
  assert(!p.boot(1).applyCppc);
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
  Policy pm(RescueOptions::parse("-phxpm_off"), {}, true);
  assert(!pm.boot(0).applyCppc);
  Policy self(RescueOptions::parse("-phxselfstart_off"), {}, true);
  assert(!self.boot(0).applyCppc);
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
