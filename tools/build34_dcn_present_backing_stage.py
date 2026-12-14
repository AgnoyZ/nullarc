"""Observe the descriptor used by the existing build34 copy, without changing present."""

import hashlib


ACCEL = "src/phxaccel/accel/nvrm-accel.cpp"
# The accelerator grew the selector-23 resolve/present handoff and, later, the
# head-0 completed-copy counters after this observation was pinned; the anchors
# this stage rewrites are unchanged, so the staged copy still observes the same
# build34 descriptor.
# Item #47 introduced phx::fb10::CopyMode in the same performTransaction body; the copy/flip
# anchors this stage observes are unchanged.
ACCEL_SHA256 = "264d59a190b6776342c9f0ee77faf7b070d7e06715c166554b1139d84c07b026"


def stage(accelerator):
    if hashlib.sha256(accelerator).hexdigest() != ACCEL_SHA256:
        raise ValueError("Build34 DCN present backing source drift")
    source = accelerator.decode()

    def replace(old, new):
        nonlocal source
        if source.count(old) != 1:
            raise ValueError("Build34 DCN present backing anchor drift: " + old[:90])
        source = source.replace(old, new)

    replace("class IOSurface {\n", '#include "build34_dcn_present_backing.h"\n\nclass IOSurface {\n')
    anchor = "IOReturn NVDisplayPipe::performTransaction(IOAccelDisplayPipeTransaction2 *txn)\n"
    replace(anchor, """static void (*nvAccelObserveDcnCopyBacking)(const build34::dcn::PresentCopyBacking &){nullptr};
""" + anchor)
    replace("    const volatile unsigned int *src = nullptr; unsigned w = 0, h = 0, pitch = 0; bool fromRes = false, l10r = false;\n",
            "    const volatile unsigned int *src = nullptr; unsigned w = 0, h = 0, pitch = 0; bool fromRes = false, l10r = false;\n"
            "    IOMemoryDescriptor *copyDescriptor = nullptr;\n")
    replace("        w = (unsigned)W; h = (unsigned)H; pitch = (unsigned)P;\n",
            "        w = (unsigned)W; h = (unsigned)H; pitch = (unsigned)P;\n"
            "        copyDescriptor = md;\n")
    replace("    if (!nvAccelIopHome(fb, head)) return kIOReturnSuccess;\n    const unsigned words =",
            """    if (nvAccelObserveDcnCopyBacking && copyDescriptor && !fromRes && !l10r &&
        txn->getPlaneIOSurface(0, 0) == s && s->getMemoryDescriptor() == copyDescriptor &&
        s->getWidth() == w && s->getHeight() == h && s->getBytesPerRow() == pitch) {
        const auto observed = build34::dcn::observePreparedCopyBacking(txn, s, copyDescriptor,
            s->getPixelFormat(), w, h, pitch, q.width, q.height);
        if (observed.preparation)
            nvAccelObserveDcnCopyBacking(observed);
    }
    if (!nvAccelIopHome(fb, head)) return kIOReturnSuccess;
    const unsigned words =""")
    return source
