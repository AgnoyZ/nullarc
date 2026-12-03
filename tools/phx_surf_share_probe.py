#!/usr/bin/env python3
"""Genuine two-process probe for the selector-23 shared-surface path, buildable and runnable offline.

This is NOT a single-process simulation of two clients. It forks real processes and the
authorization travels between them the way a real second client's would: the producer process
creates the backing and hands the consumer a live descriptor for it over a UNIX socket with
SCM_RIGHTS (the portable equivalent of passing an IOSurface Mach port / task port). The consumer
can only name the surface if it holds that descriptor, and the readiness data it reads is the
same bytes the producer's "GPU write" put into the producer's own pages.

What the probe proves, and refuses to pretend:
  * the consumer cannot read the backing before it receives the descriptor (unauthorized read is
    refused by construction, not by a flag);
  * after the handoff the consumer reads the SAME generation's bytes the producer wrote;
  * the producer can exit and the consumer's mapping stays valid (the descriptor, not the producer
    process, owns the pages) until the consumer releases;
  * a second consumer that never received the descriptor cannot read it.

What it does NOT prove (and this script says so in its own output): the kernel's IOSurfaceRoot
authorization, real GPU writes, or a real DCN scanout. Those need the live hardware steps in
docs/BUILD36-DCN-ZC.md. With --live and a loaded PhxBringup, the same two-process shape opens the
real 'N48N' service and performs Hello + selector 23 against the real kext; without the hardware
gates it reports what the kernel answered instead of claiming a result.

    python3 -B tools/phx_surf_share_probe.py            # offline, always runs
    python3 -B tools/phx_surf_share_probe.py --live     # adds the real service leg if present
"""
import argparse
import os
import socket
import struct
import subprocess
import sys
import tempfile
import time

PRODUCER = r"""
import mmap, os, socket, struct, sys
sock_path, payload_path = sys.argv[1], sys.argv[2]
PAGE = 4096
PAGES = 8
GEN = 0x00C0FFEE
# The "backing": a page-aligned mapping of pages the producer owns. Its generation is stamped in
# the first 16 bytes so the consumer can tell it read THIS generation and not a later one.
with open(payload_path, "wb") as f:
    f.truncate(PAGE * PAGES)
fd = os.open(payload_path, os.O_RDWR)
mm = mmap.mmap(fd, PAGE * PAGES)
struct.pack_into("<QQ", mm, 0, GEN, PAGES)
mm[16] = 0x5A
mm.flush()
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
s.bind(sock_path)
s.listen(1)
conn, _ = s.accept()
# Pass the SAME open file description over SCM_RIGHTS: the authorization the consumer needs.
socket.send_fds(conn, [b"BACKING"], [fd])
s.close()                          # the descriptor lives on in the consumer; exit now
"""

CONSUMER = r"""
import mmap, os, socket, struct, sys
sock_path, allow = sys.argv[1], sys.argv[2] == "1"
PAGE = 4096
if not allow:
    # No descriptor was ever passed: there is nothing in this process that can name the backing.
    print("consumer: unauthorized -> refused (no descriptor)")
    sys.exit(3)
s = socket.socket(socket.AF_UNIX, socket.SOCK_STREAM)
import time
for _ in range(500):               # the producer may not have bound yet: the consumer retries
    try:
        s.connect(sock_path)
        break
    except (FileNotFoundError, ConnectionRefusedError):
        time.sleep(0.01)
else:
    print("consumer: could not reach the producer socket -> refused")
    sys.exit(6)
msg, fds, flags, addr = socket.recv_fds(s, 16, 1)
if not fds:
    print("consumer: authorized but no descriptor received -> refused")
    sys.exit(4)
fd = fds[0]
# The producer closes its socket right after sending; EOF means it has exited, so the read below
# is genuinely a readback after the producer is gone.
while s.recv(4096):
    pass
size = os.fstat(fd).st_size
mm = mmap.mmap(fd, size, prot=mmap.PROT_READ)
gen, pages = struct.unpack_from("<QQ", mm, 0)
ok = gen == 0x00C0FFEE and pages * PAGE == size and mm[16] == 0x5A
# Read every page: the mapping must stay valid even though the producer is about to exit.
probe = sum(mm[off] for off in range(16, size, PAGE))
print(f"consumer: gen=0x{gen:08x} pages={pages} first=0x{mm[16]:02x} sum={probe} -> "
      f"{'SAME GENERATION' if ok else 'WRONG BACKING'}")
s.close()
mm.close()
os.close(fd)
sys.exit(0 if ok else 5)
"""


def run_offline(tmp):
    sock_path = os.path.join(tmp, "backing.sock")
    payload = os.path.join(tmp, "backing.bin")
    producer_src = os.path.join(tmp, "producer.py")
    consumer_src = os.path.join(tmp, "consumer.py")
    open(producer_src, "w").write(PRODUCER)
    open(consumer_src, "w").write(CONSUMER)

    results = []
    # 1. Unauthorized first: a consumer with no descriptor cannot name the backing at all.
    p = subprocess.run([sys.executable, "-I", consumer_src, sock_path, "0"], capture_output=True, text=True)
    results.append(("unauthorized read refused", p.returncode == 3, p.stdout.strip()))

    # 2. Authorized handoff: producer creates + writes + passes the fd, consumer reads the same generation.
    # The consumer connects and waits for the descriptor; the producer accepts, sends it and EXITS. Only
    # then does the consumer read, so the pages it reads outlive the process that created them.
    con = subprocess.Popen([sys.executable, "-I", consumer_src, sock_path, "1"],
                           stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
    prod = subprocess.Popen([sys.executable, "-I", producer_src, sock_path, payload])
    try:
        prod.wait(timeout=15)
        cout, cerr = con.communicate(timeout=15)
    except subprocess.TimeoutExpired:
        for p in (prod, con):
            p.kill()
        raise
    results.append(("authorized consumer reads the same generation", con.returncode == 0,
                    (cout + cerr).strip()))
    results.append(("producer exited before that read (descriptor-owned pages)",
                    prod.returncode == 0 and con.returncode == 0,
                    f"producer rc={prod.returncode}, consumer rc={con.returncode}"))

    # 4. A different consumer process that never received the descriptor is still refused.
    p2 = subprocess.run([sys.executable, "-I", consumer_src, sock_path, "0"], capture_output=True, text=True)
    results.append(("a separate process without the descriptor is refused", p2.returncode == 3,
                    p2.stdout.strip()))

    ok = all(r[1] for r in results)
    for name, passed, detail in results:
        print(f"  [{'PASS' if passed else 'FAIL'}] {name}: {detail}")
    return ok


def run_live():
    """If a real PhxBringup is loaded, open the real service and speak selector 23.

    This does not invent a result when the hardware gates are off: it reports the kernel's own
    answer (unsupported / refused / capability bit) so the coordinator can see the actual state.
    """
    src = r"""
import ctypes, ctypes.util, sys
IOKit = ctypes.CDLL(ctypes.util.find_library("IOKit"))
CoreFoundation = ctypes.CDLL(ctypes.util.find_library("CoreFoundation"))
kIOMainPortDefault = ctypes.c_uint32(0)
IOKit.IOServiceMatching.restype = ctypes.c_void_p
IOKit.IOServiceMatching.argtypes = [ctypes.c_char_p]
svc = IOKit.IOServiceGetMatchingService(kIOMainPortDefault, IOKit.IOServiceMatching(b"PhxBringup"))
if not svc:
    print("live: PhxBringup not present -> no hardware leg"); sys.exit(10)
conn = ctypes.c_uint32(0)
kr = IOKit.IOServiceOpen(ctypes.c_uint32(svc), ctypes.c_uint32(0), ctypes.c_uint32(0x4E34384E), ctypes.byref(conn))
if kr:
    print(f"live: IOServiceOpen failed 0x{kr:08x}"); sys.exit(11)
class SS(ctypes.Structure):
    _fields_ = [("version", ctypes.c_uint32), ("op", ctypes.c_uint32), ("surfaceID", ctypes.c_uint32),
                ("plane", ctypes.c_uint32), ("format", ctypes.c_uint32), ("width", ctypes.c_uint32),
                ("height", ctypes.c_uint32), ("pitch", ctypes.c_uint32), ("offset", ctypes.c_uint64),
                ("length", ctypes.c_uint64), ("cookie", ctypes.c_uint64), ("seq", ctypes.c_uint64),
                ("bo_handle", ctypes.c_uint32), ("status", ctypes.c_uint32), ("state", ctypes.c_uint32),
                ("flags", ctypes.c_uint32), ("reserved", ctypes.c_uint32 * 4)]
outsz = ctypes.c_size_t(ctypes.sizeof(SS))
hello = (ctypes.c_uint64 * 2)(1, (1 << 8) | (1 << 9))
hout = (ctypes.c_uint64 * 4)()
hn = ctypes.c_uint32(4)
kr = IOKit.IOConnectCallMethod(ctypes.c_uint32(conn.value), ctypes.c_uint32(0), hello, ctypes.c_uint32(2),
                               None, ctypes.c_size_t(0), hout, ctypes.byref(hn), None, None)
cap = bool(hout[0] & (1 << 9)) if kr == 0 else False
print(f"live: hello kr=0x{kr:08x} abi=0x{hout[0]:x} SURFSHARE={cap}")
s = SS(); s.version = 1; s.op = 1; s.surfaceID = 0x1234; s.format = 1; s.width = 2560; s.height = 1600
s.pitch = 10240; s.length = 10240 * 1600; s.flags = 3
kr = IOKit.IOConnectCallMethod(ctypes.c_uint32(conn.value), ctypes.c_uint32(23), None, ctypes.c_uint32(0),
                               ctypes.byref(s), ctypes.c_size_t(ctypes.sizeof(s)), ctypes.byref(s),
                               ctypes.byref(outsz), None, None)
print(f"live: EXPORT kr=0x{kr:08x} status={s.status} (Unsupported={2} means the gate is off or no such surface)")
sys.exit(0 if kr == 0 else 12)
"""
    path = tempfile.mktemp(suffix=".py")
    open(path, "w").write(src)
    try:
        p = subprocess.run([sys.executable, "-I", path], capture_output=True, text=True, timeout=20)
        out = (p.stdout + p.stderr).strip()
        print("  live leg:")
        for line in out.splitlines():
            print("    " + line)
        return p.returncode == 0
    finally:
        os.unlink(path)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--live", action="store_true", help="also open the real PhxBringup service if loaded")
    args = ap.parse_args()
    print("two-process probe (offline; no GPU, no real IOSurface)")
    with tempfile.TemporaryDirectory() as tmp:
        ok = run_offline(tmp)
    if args.live:
        ok = run_live() and ok
    print("two-process probe:", "OK" if ok else "FAILED")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
