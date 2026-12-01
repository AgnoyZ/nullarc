#!/bin/bash
# After a system wake: if the GPU is in its power-on state (GRBM_STATUS reads 0 after a hibernation), bring it up
# again, then let WindowServer back in. Called by phxwaked (LaunchDaemon local.phxwake); log /var/log/phxwake.log.
#   kext side: PhxBringup holds submissions from the sleep until the queues are adopted again and drops stale VMID
#   bindings (staged with --with-s4-sleep it also carries the high-UMA pool's contents across the power-off);
#   PhxAMDFB debug.phxfb_wake=1 opens IOFramebuffer's paging gate; debug.nvaccelfb=9 closes the display machine's
#   pending mode change and enables the accelerator.
#
# Zero-copy scanout (debug.phxfb_zerocopy=1, which phxboot.sh turns on) is torn down at the sleep and re-armed by the
# first flip after the wake, lazily; nothing here arms it or writes a display register. This script only watches, for
# 60 s at most: if the DCN took a VM fault across the wake, it takes the flag away, as phxboot.sh does at boot, so
# the panel is copied instead. The kext drops the flag itself when a flip sees the fault; this is the backstop for a
# fault the flips do not report. It never sets the flag.
export HOME=/Users/Shared; G=/Users/Shared/gpu; P=$G/phxctl/phxctl
exec >>/var/log/phxwake.log 2>&1
echo "== $(date '+%F %T') wake"
[ -e $G/phxboot-off ] && { echo "GPU off (kill switch): nothing to do"; exit 0; }
ioreg -rc NMXAccel -d0 | grep -q NMXAccel || { echo "no accelerator: nothing to do"; exit 0; }
v=$($P regs 0x2004 | awk '{print $2}')
if [ "$v" != "0x00000000" ]; then
    echo "GPU still up (GRBM_STATUS $v): nothing to do"
    # No power was lost, so the bring-up will not run and the queues will not be adopted again. PhxBringup staged
    # with --with-s4-sleep is holding every submission until they are: tell it the sleep was called off. It releases
    # its high-UMA copies and lets the submissions go without touching the hardware. Without the flag there is no
    # such sysctl and the write fails quietly, which is right: nothing is held.
    sysctl -w debug.phx_s4_abort=1 >/dev/null 2>&1
    exit 0
fi
# The zero-copy guard. It reads four counters and can take the zero-copy flag away; it writes no display register and
# never sets the flag. zc_read answers n/a for a sysctl that is not there (an accelerator without them).
zc_read() { sysctl -n "debug.$1" 2>/dev/null || echo n/a; }
zc_log() { echo "zero-copy $1: faults $(zc_read phxfb_zc_faults), state $(zc_read phxfb_zc_state), flips $(zc_read phxfb_zc_flips), fallbacks $(zc_read phxfb_zc_fallbacks)"; }
zc_drop() {   # $1 = where, $2 = faults before, $3 = faults now: takes the flag away if they grew. Only two plain
    # non-negative numbers are compared; anything else (n/a) is not known, and nothing is done. A count that was
    # already there before the wake and did not grow is not this wake's: phxboot.sh's own watcher deals with it.
    [[ "$2" =~ ^[0-9]+$ && "$3" =~ ^[0-9]+$ ]] && [ "$3" -gt "$2" ] || return 1
    if sysctl -w debug.phxfb_zerocopy=0 debug.nvaccel_iop_flip=0 >/dev/null 2>&1; then
        echo "zero-copy $1: DCN faults went $2 -> $3, debug.phxfb_zerocopy=0 (the panel is copied from here)"
    else
        echo "zero-copy $1: DCN faults went $2 -> $3, and the flag could not be dropped"
    fi
    return 0
}
# The counters before anything of this wake's touches the framebuffer.
zc_faults0=$(zc_read phxfb_zc_faults)
zc_log before
t0=$(date +%s)
MC=1 CS=1 ADOPT=1 GFX=1 AG=1 bash $G/full.sh kiqsched | grep -E "^compute:|^gfx:|adopt"
killall shutdown 2>/dev/null          # full.sh arms a reboot in case the bring-up hangs the bus
sysctl -w debug.phxbos_flush=0 >/dev/null 2>&1
sysctl -w debug.phxfb_wake=1 >/dev/null
sysctl -w debug.nvaccelfb=9 >/dev/null
# what the boot does after the bring-up (gpuclk.sh): clock cap and clock gating
$P smu 0x1b 800 | tail -1
if [ -x /usr/local/libexec/gpucg.sh ] && [ ! -e $G/gpucg-off ]; then /usr/local/libexec/gpucg.sh all; fi
# ...and after it, once: a DCN VM fault latched by the bring-up is seen here. Bounded, no wait.
zc_log after
zc_drop "at wake" "$zc_faults0" "$(zc_read phxfb_zc_faults)"
# The lazy re-arm happens on the first flip after the gate opens, which is after this script returns: a fault of
# that re-arm cannot be in the reading above. So the watch goes on in the background, as phxboot.sh's boot watch
# does (a read every few seconds), but detached and bounded: this script returns at once, so the daemon is free for
# the next sleep or wake. It ends at the bound, or earlier once it has flipped and then gone still with no fault.
# Its output goes to the wake log, as the rest of this script's does (the exec above is inherited). With zero-copy
# off there is nothing to watch, and it says so: the flag went at the wake, was never on, or its sysctl is not there.
(
    if [ "$(zc_read phxfb_zerocopy)" != 1 ]; then
        echo "zero-copy watch: not started (debug.phxfb_zerocopy is $(zc_read phxfb_zerocopy))"
        exit 0
    fi
    flips0=$(zc_read phxfb_zc_flips); flips=$flips0; quiet=0
    for ((t = 0; t < 60; t += 3)); do
        sleep 3
        zc_drop "watch" "$zc_faults0" "$(zc_read phxfb_zc_faults)" && exit 0
        # Two looks in a row with no new flip and no fault, once at least one flip has gone by since the wake: the
        # re-arm was that flip's, it took, and the panel is still. Before the first flip there is nothing to settle.
        now=$(zc_read phxfb_zc_flips)
        if [ "$now" = "$flips" ] && [ "$now" != "$flips0" ]; then quiet=$((quiet + 1)); else quiet=0; fi
        [ $quiet -ge 2 ] && { zc_log "watch: flipped and then still, no fault"; exit 0; }
        flips=$now
    done
    zc_log "watch: 60 s are up"
) &
echo "done in $(( $(date +%s) - t0 )) s: GRBM_STATUS $($P regs 0x2004 | awk '{print $2}'), frames $(sysctl -n debug.nvaccel_iop_ok)"
