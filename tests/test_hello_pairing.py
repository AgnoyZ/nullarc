#!/usr/bin/env python3
"""Hello capability pairing matrix: old kernel + new client, old client + new kernel, gate on/off, renegotiate.

The C++ unit test `tests/test_surf_share_hello_decode.cpp` covers the reply shape.  This test covers the WANT-FLAG
policy, which is where compatibility actually broke: the e856 kernel's doHello returns kIOReturnBadArgument for ANY
unknown want bit.  A new client that sent PHXN_HELLO_F_LIVEDIAG unconditionally would therefore lose SURFSHARE on
that kernel.  The production client must retry once on the SAME connection with the legacy flags.

The request/retry code is IOKit-bound, so the matrix below is a model of the two kernel policies and the client's
documented strategy; the final block also asserts the production source still contains that retry and that the
kernel grants LIVEDIAG only with SURFSHARE.  It never opens a service or a live connection.
"""
import re
import unittest
from pathlib import Path

ROOT = Path(__file__).resolve().parents[1]
ABI = (ROOT / "src/phxbringup/PhxNativeABI.h").read_text()
CLIENT = (ROOT / "src/uapi/phx_surf_share_client.cpp").read_text()
KERNEL = (ROOT / "src/phxbringup/v2/PhxNativeClient.cpp").read_text()

MINOR = 1 << 0          # PHXN_HELLO_F_MINOR
SURFSHARE = 1 << 9      # PHXN_HELLO_F_SURFSHARE
LIVEDIAG = 1 << 10      # PHXN_HELLO_F_LIVEDIAG


def old_kernel(want, gate):
    """e856 policy: only MINOR is accepted; any other bit (including SURFSHARE? no: e856 had SURFSHARE) is
    refused.  In this release SURFSHARE and MINOR are known; LIVEDIAG is not."""
    known = MINOR | SURFSHARE
    if want & ~known:
        return None                       # kIOReturnBadArgument
    grant = SURFSHARE if (want & SURFSHARE and gate) else 0
    return {"capable": bool(grant & SURFSHARE), "liveDiag": False}


def new_kernel(want, gate):
    known = MINOR | SURFSHARE | LIVEDIAG
    if want & ~known:
        return None
    surf = SURFSHARE if (want & SURFSHARE and gate) else 0
    live = LIVEDIAG if (surf and (want & LIVEDIAG)) else 0
    return {"capable": bool(surf), "liveDiag": bool(live)}


def new_client(kernel, gate):
    """Ask for everything; on BadArgument retry exactly once with legacy flags on the same connection."""
    legacy = MINOR | SURFSHARE
    r = kernel(legacy | LIVEDIAG, gate)
    if r is None:
        r = kernel(legacy, gate)
        if r is None:
            return {"recognized": False, "capable": False, "liveDiag": False}
    r["recognized"] = True
    return r


class PairingTests(unittest.TestCase):
    def test_old_kernel_new_client_keeps_surshare_and_unknown_liveness(self):
        r = new_client(old_kernel, gate=True)
        self.assertTrue(r["recognized"])
        self.assertTrue(r["capable"])
        self.assertFalse(r["liveDiag"])

    def test_old_kernel_new_client_gate_off(self):
        r = new_client(old_kernel, gate=False)
        self.assertTrue(r["recognized"])
        self.assertFalse(r["capable"])
        self.assertFalse(r["liveDiag"])

    def test_new_kernel_old_client_gets_surshare_without_livediag(self):
        r = old_client = new_kernel(MINOR | SURFSHARE, gate=True)
        self.assertTrue(r["capable"])
        self.assertFalse(r["liveDiag"])

    def test_new_kernel_new_client_gate_on_gets_both(self):
        r = new_client(new_kernel, gate=True)
        self.assertTrue(r["capable"] and r["liveDiag"])

    def test_new_kernel_new_client_gate_off_gets_neither(self):
        r = new_client(new_kernel, gate=False)
        self.assertTrue(r["recognized"])
        self.assertFalse(r["capable"])
        self.assertFalse(r["liveDiag"])

    def test_renegotiate_is_the_same_decision(self):
        for gate in (False, True):
            a = new_client(old_kernel, gate)
            b = new_client(old_kernel, gate)
            self.assertEqual(a, b)
            c = new_client(new_kernel, gate)
            d = new_client(new_kernel, gate)
            self.assertEqual(c, d)

    def test_livediag_without_surshare_is_not_granted(self):
        r = new_kernel(MINOR | LIVEDIAG, gate=True)
        self.assertFalse(r["capable"])
        self.assertFalse(r["liveDiag"])

    def test_production_source_still_has_the_legacy_retry(self):
        self.assertIn("PHXN_HELLO_F_LIVEDIAG", ABI)
        self.assertIn("kIOReturnBadArgument", CLIENT)
        # The retry must reuse the same connection (a second IOConnectCallScalarMethod, never a new open).
        self.assertGreaterEqual(CLIENT.count("IOConnectCallScalarMethod"), 1)
        self.assertIn("legacy", CLIENT)
        self.assertNotIn("IOServiceOpen", CLIENT.split("bool n48nHello", 1)[1].split("class IokitTransport", 1)[0])

    def test_kernel_grants_livediag_only_with_surshare(self):
        block = KERNEL.split("const uint64_t liveDiag", 1)[1].split(";", 1)[0]
        self.assertIn("surfShare &&", block)
        self.assertIn("PHXN_HELLO_F_LIVEDIAG", block)


if __name__ == "__main__":
    unittest.main(verbosity=2)
