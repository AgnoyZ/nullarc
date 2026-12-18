# SPDX-License-Identifier: MIT
"""NullArc unified operations CLI (`nullarc-ctl`).

Stdlib-only toolkit for read-only live diagnostics, privacy-scrubbed bug-report
bundles, macOS OTA readiness/unpatch/repatch workflows, sealed startup-config
resealing, NMTrustList CDHash synchronization with AuxKC 5-kext guard, atomic
`renamex_np(RENAME_SWAP)` driver swaps + rollback, verified release tarball
installation, and 4-LaunchDaemon consolidation.

All mutating subcommands default to ``--dry-run`` (zero mutation) and require
explicit ``--apply`` to write to disk.
"""

__version__ = "1.0.0"
