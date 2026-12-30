// edp0_120hz.c — DCN 3.1.4 (Radeon 780M / Phoenix) native 3072x1920 @ 120 Hz eDP0 bringup utility.
//
// Upgrades panels that UEFI GOP leaves at 3072x1920 @ 60 Hz (eDP 1.4 ILR 4.32 Gbps) to their
// DisplayID 2.0 native 3072x1920 @ 120.00 Hz mode (4 lanes x HBR3 8.10 Gbps, 10 bpc, single pipe)
// with Linux DML 3.1.4 GPUVM watermarks/DET/TTU programming and symmetric 60 Hz rollback.
//
// Subcommands:
//   edp0-120hz boot      Unattended early-boot switch (run while debug.phxfb_hold=1, followed by
//                        sysctl -w debug.phxfb_reprobe=1 before WindowServer opens Head 0).
//                        Fail-closed on panel geometry, DPCD 4xHBR3+TPS3, and EDID/DisplayID 2.0;
//                        idempotent if already locked at 120 Hz; automatically rolls back to 60 Hz
//                        on any underflow or link anomaly.
//   edp0-120hz status    Read-only health probe (OTG0/OTG1 Hz, HUBP/OPTC underflows, DPCD, CRB/WM).
//   edp0-120hz restore   Roll back eDP0 to the saved 60 Hz UEFI GOP snapshot.
//   edp0-120hz switch [--allow-single] [--keep]
//                        Interactive switch with 15-second confirmation / auto-rollback.
//
// Build:
//   clang -std=c11 -O2 -Wall -Wextra -Werror -o edp0-120hz tools/display/edp0_120hz.c \
//         -framework IOKit -framework CoreFoundation

#include <IOKit/IOKitLib.h>
#include <errno.h>
#include <fcntl.h>
#include <signal.h>
#include <stdarg.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/select.h>
#include <sys/stat.h>
#include <sys/sysctl.h>
#include <time.h>
#include <unistd.h>

#include "edp120_dml_regs.h"

#define UC_TYPE            0x4E34384Eu
#define SEL_HELLO          0
#define SEL_READREGS       2
#define SEL_DBG_VRAM_READ  102
#define SEL_DBG_WRITE_REG  108
#define SEL_DBG_VRAM_WRITE 109

#define SNAPSHOT_PATH      "/var/db/edp0-60hz-snapshot.txt"
#define LOG_PATH           "/var/log/edp0-120hz.log"
#define LOG_MAX_BYTES      (512u * 1024u)

// SMU VBIOSSMC mailbox (DCN 3.1.4)
enum {
    REG_SMU_MSG  = 0x16283,
    REG_SMU_ARG  = 0x16293,
    REG_SMU_RESP = 0x1629b,
    SMU_BUSY     = 0x0,
    SMU_OK       = 0x1,
    SMU_FAILED   = 0xFF,

    SMU_MSG_GET_VERSION         = 0x02,
    SMU_MSG_SET_DISPCLK         = 0x04,
    SMU_MSG_SET_DPPCLK          = 0x06,
    SMU_MSG_SET_HARD_MIN_DCFCLK = 0x07,
    SMU_MSG_SET_MIN_DS_DCFCLK   = 0x08,
    SMU_MSG_GET_FCLK            = 0x0A,
    SMU_MSG_GET_DPREFCLK        = 0x13,
    SMU_MSG_GET_DTBCLK          = 0x14,
    SMU_MSG_ALLOW_ZSTATES       = 0x15,
};

// DMCUB registers
enum {
    REG_DMCUB_CW4_BASE    = 0x03669,
    REG_DMCUB_CW4_OFF     = 0x0367d,
    REG_DMCUB_CW4_OFF_HI  = 0x0367e,
    REG_DMCUB_INBOX1_BASE = 0x03694,
    REG_DMCUB_INBOX1_SIZE = 0x03695,
    REG_DMCUB_INBOX1_WPTR = 0x03696,
    REG_DMCUB_INBOX1_RPTR = 0x03697,
    REG_DMCUB_SCRATCH0    = 0x036a3,
    REG_DMCUB_SCRATCH1    = 0x036a4,
    REG_DMCUB_CNTL        = 0x036b6,
};

// DCCG / Pipe0 / Pipe1 / DIG0 / DP0 / AUX0 / Backlight registers (DCN 3.1.4)
enum {
    REG_DENTIST_DISPCLK_CNTL    = 0x00124,
    REG_OTG_PIXEL_RATE_DIV      = 0x0012f,
    REG_OTG0_PIXEL_RATE_CNTL    = 0x00140,
    REG_DP_DTO0_PHASE           = 0x00141,
    REG_DP_DTO0_MODULO          = 0x00142,
    REG_DPPCLK0_DTO_PARAM       = 0x00159,
    REG_DPPCLK1_DTO_PARAM       = 0x0015a,
    REG_DPPCLK_DTO_CTRL         = 0x00176,

    REG_COMPBUF_CTRL            = 0x0397a,
    REG_DET0_CTRL               = 0x0397b,
    REG_DET1_CTRL               = 0x0397c,
    REG_DET2_CTRL               = 0x0397d,
    REG_DET3_CTRL               = 0x0397e,
    REG_COMPBUF_RESV_SPACE      = 0x03984,
    REG_DCHUBBUB_DBG_CTL0       = 0x03985,
    REG_WM_A_BASE               = 0x039bd,
    REG_WM_CHANGE_CNTL          = 0x039e2,

    REG_VTG0_CONTROL            = 0x039ed,
    REG_HUBP0_DCHUBP_CNTL       = 0x03ab3,
    REG_HUBP1_DCHUBP_CNTL       = 0x03b8f,

    REG_FMT0_LEFT_EDGE          = 0x04d09,
    REG_DPG0_CONTROL            = 0x04d14,
    REG_DPG0_RAMP0              = 0x04d15,
    REG_DPG0_DIMENSIONS         = 0x04d16,
    REG_DPG0_COL_R              = 0x04d17,
    REG_DPG0_COL_G              = 0x04d18,
    REG_DPG0_COL_B              = 0x04d19,
    REG_DPG0_OFFSET_SEG         = 0x04d1a,
    REG_OPP_PIPE0_CONTROL       = 0x04d4c,
    REG_MPC_OUT0_MUX            = 0x09580,

    REG_ODM0_GLOBAL_CTRL        = 0x04f8a,
    REG_ODM0_DATA_SRC_SEL       = 0x04f8b,
    REG_ODM0_DATA_FMT_CTRL      = 0x04f8c,
    REG_ODM0_INPUT_CLK_CTRL     = 0x04f8f,
    REG_ODM0_MEM_CFG            = 0x04f90,

    REG_OTG0_H_TOTAL            = 0x04fea,
    REG_OTG0_H_BLANK_START_END  = 0x04feb,
    REG_OTG0_H_SYNC_A           = 0x04fec,
    REG_OTG0_H_SYNC_A_CNTL      = 0x04fed,
    REG_OTG0_H_TIMING_CNTL      = 0x04fee,
    REG_OTG0_V_TOTAL            = 0x04fef,
    REG_OTG0_V_TOTAL_MIN        = 0x04ff0,
    REG_OTG0_V_TOTAL_MAX        = 0x04ff1,
    REG_OTG0_V_TOTAL_CTRL       = 0x04ff3,
    REG_OTG0_V_BLANK_START_END  = 0x04ff6,
    REG_OTG0_V_SYNC_A           = 0x04ff7,
    REG_OTG0_V_SYNC_A_CNTL      = 0x04ff8,
    REG_OTG0_CONTROL            = 0x05001,
    REG_OTG0_INTERLACE          = 0x05004,
    REG_OTG0_STATUS             = 0x05009,
    REG_OTG0_FRAME_COUNT        = 0x0500c,
    REG_OTG0_STATIC_SCREEN      = 0x05041,
    REG_OTG0_CLOCK_CONTROL      = 0x05045,
    REG_OTG0_VSTARTUP_PARAM     = 0x05046,
    REG_OTG0_VUPDATE_PARAM      = 0x05047,
    REG_OTG0_VREADY_PARAM       = 0x05048,
    REG_OTG0_MASTER_UPDATE_LOCK = 0x0504a,
    REG_OTG0_GLOBAL_CONTROL2    = 0x05051,

    REG_OTG1_CONTROL            = 0x05081,
    REG_OTG1_FRAME_COUNT        = 0x0508c,

    REG_AUX0_BASE               = 0x05410,
    AUX_CONTROL_OFF             = 0,
    AUX_SW_CONTROL_OFF          = 1,
    AUX_ARB_CONTROL_OFF         = 2,
    AUX_INT_CONTROL_OFF         = 3,
    AUX_SW_STATUS_OFF           = 4,
    AUX_SW_DATA_OFF             = 6,

    REG_DIG0_FE_CNTL            = 0x0554b,
    REG_DIG0_FIFO_CTRL0         = 0x05551,
    REG_DIG0_BE_CNTL            = 0x05571,
    REG_DIG0_BE_EN_CNTL         = 0x05572,

    REG_DP0_LINK_CNTL           = 0x055c8,
    REG_DP0_PIXEL_FORMAT        = 0x055c9,
    REG_DP0_MSA_COLORIMETRY     = 0x055ca,
    REG_DP0_CONFIG              = 0x055cb,
    REG_DP0_VID_STREAM_CNTL     = 0x055cc,
    REG_DP0_STEER_FIFO          = 0x055cd,
    REG_DP0_MSA_MISC            = 0x055ce,
    REG_DP0_DPHY_INTERNAL_CTRL  = 0x055cf,
    REG_DP0_VID_TIMING          = 0x055d0,
    REG_DP0_VID_N               = 0x055d1,
    REG_DP0_VID_M               = 0x055d2,
    REG_DP0_LINK_FRAMING_CNTL   = 0x055d3,
    REG_DP0_DPHY_CNTL           = 0x055d7,
    REG_DP0_TRAIN_PAT_SEL       = 0x055d8,
    REG_DP0_DPHY_PRBS_CNTL      = 0x055dd,
    REG_DP0_DPHY_SCRAM_CNTL     = 0x055de,
    REG_DP0_MSA_TIMING1         = 0x0560c,
    REG_DP0_MSA_TIMING2         = 0x0560d,
    REG_DP0_MSA_TIMING3         = 0x0560e,
    REG_DP0_MSA_TIMING4         = 0x0560f,

    REG_BL_PWM_CNTL             = 0x063d9,
    REG_BL_PWM_PERIOD_CNTL      = 0x063db,
    REG_BL_PWM_LOCK             = 0x063dc,
};

static io_connect_t g_conn = IO_OBJECT_NULL;
static FILE *g_log = NULL;
static volatile sig_atomic_t g_got_sig = 0;

static void on_signal(int sig) { g_got_sig = sig; }

static FILE *open_safe_file(const char *path, int flags, mode_t mode, const char *fmode) {
    int fd = open(path, flags | O_NOFOLLOW, mode);
    if (fd < 0) return NULL;
    struct stat st;
    if (fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
        close(fd);
        return NULL;
    }
    FILE *fp = fdopen(fd, fmode);
    if (!fp) close(fd);
    return fp;
}

static void open_log(void) {
    struct stat st;
    if (lstat(LOG_PATH, &st) == 0 && S_ISREG(st.st_mode) && (uint64_t)st.st_size > LOG_MAX_BYTES) {
        (void)rename(LOG_PATH, LOG_PATH ".old");
    }
    g_log = open_safe_file(LOG_PATH, O_WRONLY | O_CREAT | O_APPEND, 0600, "a");
    if (g_log) {
        time_t now = time(NULL);
        struct tm tm_now;
        char tbuf[32] = {0};
        localtime_r(&now, &tm_now);
        strftime(tbuf, sizeof(tbuf), "%F %T", &tm_now);
        fprintf(g_log, "== %s edp0-120hz ==\n", tbuf);
        fflush(g_log);
    }
}

static void say(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
static void say(const char *fmt, ...) {
    char buf[1024];
    va_list ap;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof(buf), fmt, ap);
    va_end(ap);
    printf("%s\n", buf);
    fflush(stdout);
    if (g_log) {
        fprintf(g_log, "%s\n", buf);
        fflush(g_log);
    }
}

static int open_phx(void) {
    io_service_t svc = IOServiceGetMatchingService(kIOMainPortDefault, IOServiceMatching("PhxBringup"));
    if (!svc) { say("edp0-120hz: PhxBringup service not found"); return -1; }
    kern_return_t kr = IOServiceOpen(svc, mach_task_self(), UC_TYPE, &g_conn);
    IOObjectRelease(svc);
    if (kr != KERN_SUCCESS) { say("edp0-120hz: IOServiceOpen failed: 0x%x", kr); return -1; }
    uint64_t hin[2] = {1, 1u << 8}, hout[4] = {0};
    uint32_t hn = 4;
    kr = IOConnectCallMethod(g_conn, SEL_HELLO, hin, 2, NULL, 0, hout, &hn, NULL, NULL);
    if (kr != KERN_SUCCESS) { say("edp0-120hz: SEL_HELLO failed: 0x%x", kr); return -1; }
    return 0;
}

static uint32_t rd(uint32_t reg) {
    uint64_t in[3] = {reg, 1, 0xFFFFFFFFull};
    uint32_t v = 0;
    size_t sz = 4;
    kern_return_t kr = IOConnectCallMethod(g_conn, SEL_READREGS, in, 3, NULL, 0, NULL, NULL, &v, &sz);
    if (kr != KERN_SUCCESS) {
        say("edp0-120hz: fatal read reg 0x%05x failed (kr=0x%x, requires root)", reg, kr);
        exit(1);
    }
    return v;
}

static void wr(uint32_t reg, uint32_t val) {
    uint64_t in[3] = {reg, val, 1}, out[1] = {0};
    uint32_t n = 1;
    kern_return_t kr = IOConnectCallScalarMethod(g_conn, SEL_DBG_WRITE_REG, in, 3, out, &n);
    if (kr != KERN_SUCCESS) {
        n = 1;
        kr = IOConnectCallScalarMethod(g_conn, SEL_DBG_WRITE_REG, in, 2, out, &n);
    }
    if (kr != KERN_SUCCESS) {
        say("edp0-120hz: fatal write reg 0x%05x=0x%08x failed (kr=0x%x, requires phxdebug=1 + root)", reg, val, kr);
        exit(1);
    }
}

static void upd(uint32_t reg, uint32_t mask, uint32_t val_shifted) {
    uint32_t cur = rd(reg);
    wr(reg, (cur & ~mask) | (val_shifted & mask));
}

static bool wait_mask(uint32_t reg, uint32_t mask, uint32_t want, unsigned delay_us, unsigned tries) {
    for (unsigned i = 0; i < tries; i++) {
        if ((rd(reg) & mask) == want) return true;
        usleep(delay_us);
    }
    return false;
}

static uint32_t vr(uint64_t off) {
    uint64_t in[2] = {off, 4};
    uint32_t buf[4] = {0};
    size_t sz = sizeof(buf);
    kern_return_t kr = IOConnectCallMethod(g_conn, SEL_DBG_VRAM_READ, in, 2, NULL, 0, NULL, NULL, buf, &sz);
    if (kr != KERN_SUCCESS) { say("edp0-120hz: fatal VRAM read 0x%llx failed 0x%x", (unsigned long long)off, kr); exit(1); }
    return buf[0];
}

static void vw(uint64_t off, uint32_t val) {
    uint64_t in[2] = {off, val};
    kern_return_t kr = IOConnectCallScalarMethod(g_conn, SEL_DBG_VRAM_WRITE, in, 2, NULL, NULL);
    if (kr != KERN_SUCCESS) { say("edp0-120hz: fatal VRAM write 0x%llx failed 0x%x", (unsigned long long)off, kr); exit(1); }
}

static int get_sysctl_int(const char *name, int *out) {
    size_t sz = sizeof(*out);
    return sysctlbyname(name, out, &sz, NULL, 0);
}
static int set_sysctl_int(const char *name, int val) {
    return sysctlbyname(name, NULL, NULL, &val, sizeof(val));
}

// ---- SMU VBIOSSMC mailbox ----
static uint32_t smu_wait(void) {
    uint32_t r = SMU_BUSY;
    for (unsigned i = 0; i <= 200000; i++) {
        r = rd(REG_SMU_RESP);
        if (r != SMU_BUSY) break;
        usleep(10);
    }
    return r;
}

static uint32_t smu_send(uint32_t msg, uint32_t param, uint32_t *arg_out) {
    uint32_t r = smu_wait();
    if (r == SMU_BUSY) return r;
    wr(REG_SMU_RESP, SMU_BUSY);
    wr(REG_SMU_ARG, param);
    wr(REG_SMU_MSG, msg);
    r = smu_wait();
    if (r == SMU_FAILED) wr(REG_SMU_RESP, SMU_OK);
    if (arg_out) *arg_out = rd(REG_SMU_ARG);
    return r;
}

// ---- DMCUB Inbox 1 dynamic locator & sender ----
typedef struct {
    uint64_t vram_off;
    uint32_t base, size, cw4_base;
    uint64_t cw4_mc;
} dmub_inbox_t;

static int dmub_locate(dmub_inbox_t *ib) {
    uint32_t cntl = rd(REG_DMCUB_CNTL);
    uint32_t s0   = rd(REG_DMCUB_SCRATCH0);
    if (!(cntl & 0x10000u) || (s0 & 3u) != 3u) {
        say("edp0-120hz: DMCUB not ready (CNTL=0x%08x SCRATCH0=0x%08x)", cntl, s0);
        return -1;
    }
    ib->base     = rd(REG_DMCUB_INBOX1_BASE);
    ib->size     = rd(REG_DMCUB_INBOX1_SIZE);
    ib->cw4_base = rd(REG_DMCUB_CW4_BASE);
    uint32_t cw4_lo = rd(REG_DMCUB_CW4_OFF) & 0xffffff00u;
    uint32_t cw4_hi = rd(REG_DMCUB_CW4_OFF_HI) & 0xffffu;
    ib->cw4_mc = ((uint64_t)cw4_hi << 32) | cw4_lo;
    uint32_t in_win = ib->base & 0x1fffffffu;
    uint32_t win_base = ib->cw4_base & 0x1fffffffu;
    if (!ib->size || (ib->size % 64) != 0 || in_win < win_base) {
        say("edp0-120hz: DMCUB inbox1 invalid (base=0x%08x size=0x%x cw4=0x%08x)", ib->base, ib->size, ib->cw4_base);
        return -1;
    }
    ib->vram_off = (uint64_t)cw4_lo + (uint64_t)(in_win - win_base);
    return 0;
}

static int dmub_send_cmd(const dmub_inbox_t *ib, const uint8_t cmd[64]) {
    uint32_t wp = rd(REG_DMCUB_INBOX1_WPTR);
    uint32_t rp = rd(REG_DMCUB_INBOX1_RPTR);
    if (wp >= ib->size || rp >= ib->size) {
        say("edp0-120hz: DMCUB inbox1 pointer out of range (wp=0x%x rp=0x%x sz=0x%x)", wp, rp, ib->size);
        return -1;
    }
    for (int i = 0; i < 200 && wp != rp; i++) { usleep(500); rp = rd(REG_DMCUB_INBOX1_RPTR); }
    if (wp != rp) { say("edp0-120hz: DMCUB inbox1 busy (wp=0x%x rp=0x%x)", wp, rp); return -1; }

    for (uint32_t i = 0; i < 64; i += 4) {
        uint32_t w;
        memcpy(&w, cmd + i, 4);
        vw(ib->vram_off + wp + i, w);
    }
    for (uint32_t i = 0; i < 64; i += 4) {
        uint32_t want;
        memcpy(&want, cmd + i, 4);
        uint32_t got = vr(ib->vram_off + wp + i);
        if (got != want) {
            say("edp0-120hz: DMCUB inbox1 VRAM verify mismatch @+0x%x (want 0x%08x got 0x%08x)", i, want, got);
            return -1;
        }
    }
    uint32_t nw = (wp + 64u) % ib->size;
    wr(REG_DMCUB_INBOX1_WPTR, nw);
    for (int i = 0; i < 2000; i++) {
        if (rd(REG_DMCUB_INBOX1_RPTR) == nw) return 0;
        usleep(500);
    }
    say("edp0-120hz: DMCUB inbox1 timeout (wp=0x%x rp=0x%x)", nw, rd(REG_DMCUB_INBOX1_RPTR));
    return -2;
}

// DMUB CLK_MGR_NOTIFY_CLOCKS (type=73, sub_type=0, payload=28 bytes)
static int dmub_notify_clocks(const dmub_inbox_t *ib, uint32_t disp_khz, uint32_t dpp_khz,
                              uint32_t dcf_khz, uint32_t dcf_ds_khz) {
    uint8_t cmd[64];
    memset(cmd, 0, sizeof(cmd));
    cmd[0] = 73; // DMUB_CMD__CLK_MGR
    cmd[1] = 0;  // DMUB_CMD__CLK_MGR_NOTIFY_CLOCKS
    cmd[3] = 28; // sizeof(struct dmub_clocks)
    memcpy(cmd + 4,  &disp_khz,   4);
    memcpy(cmd + 8,  &dpp_khz,    4);
    memcpy(cmd + 12, &dcf_khz,    4);
    memcpy(cmd + 16, &dcf_ds_khz, 4);
    return dmub_send_cmd(ib, cmd);
}

static void program_dchubbub_watermarks(const uint32_t wm_vals[9]) {
    for (uint32_t set = 0; set < 4; set++) {
        uint32_t base = REG_WM_A_BASE + set * 9u;
        for (uint32_t i = 0; i < 9; i++) wr(base + i, wm_vals[i]);
    }
    uint32_t wmc = (rd(REG_WM_CHANGE_CNTL) & ~0x00000103u);
    wr(REG_WM_CHANGE_CNTL, wmc);
    wr(REG_WM_CHANGE_CNTL, wmc | 0x00000100u);
    usleep(100);
    wr(REG_WM_CHANGE_CNTL, wmc);
}

// DMUB DIG1_TRANSMITTER_CONTROL v1.7 for eDP0 (UNIPHY_A, phyid=0, HPD1, connobj_id=0x14)
static int edp0_tx_cmd(const dmub_inbox_t *ib, uint8_t action, uint8_t laneset, uint8_t lanes, uint32_t symclk_10khz) {
    uint8_t cmd[64];
    memset(cmd, 0, sizeof(cmd));
    cmd[0] = 128;
    cmd[1] = 1;
    cmd[3] = 60;
    uint8_t *d = cmd + 4;
    d[0] = 0;
    d[1] = action;
    d[2] = (action == 11) ? laneset : 0;
    d[3] = (action == 0) ? 0 : lanes;
    memcpy(d + 4, &symclk_10khz, 4);
    d[8] = 1;
    d[9] = 0;
    d[10] = (action == 1) ? 0x00 : 0x14;
    d[11] = (action == 11) ? (uint8_t)0xf6 : (uint8_t)0xf4;
    return dmub_send_cmd(ib, cmd);
}

// ---- DP_AUX0 (0x05410) Native DPCD & E-DDC I2C-over-AUX ----
static int aux0_xfer(unsigned cmd4, uint32_t addr, const uint8_t *w, int wlen, int rlen, uint8_t *r, int *got) {
    int rc = -1;
    if (got) *got = 0;
    wr(REG_AUX0_BASE + AUX_ARB_CONTROL_OFF, 0x10000u);
    int i;
    for (i = 0; i < 200 && (rd(REG_AUX0_BASE + AUX_ARB_CONTROL_OFF) & 0xcu) != 0x4u; i++) usleep(50);
    if (i == 200) return -2;

    wr(REG_AUX0_BASE + AUX_INT_CONTROL_OFF, 0x42u);
    for (i = 0; i < 200 && (rd(REG_AUX0_BASE + AUX_SW_STATUS_OFF) & 1u); i++) usleep(50);

    bool is_i2c_zero = (wlen == 0 && rlen == 0);
    int n = is_i2c_zero ? 3 : (4 + wlen);
    wr(REG_AUX0_BASE + AUX_SW_CONTROL_OFF, (uint32_t)n << 16);
    wr(REG_AUX0_BASE + AUX_SW_DATA_OFF, 0x80000000u | (((cmd4 << 4) | ((addr >> 16) & 0xfu)) << 8));
    wr(REG_AUX0_BASE + AUX_SW_DATA_OFF, ((addr >> 8) & 0xffu) << 8);
    wr(REG_AUX0_BASE + AUX_SW_DATA_OFF, (addr & 0xffu) << 8);
    if (!is_i2c_zero) {
        wr(REG_AUX0_BASE + AUX_SW_DATA_OFF, (uint32_t)((wlen ? wlen : rlen) - 1) << 8);
        for (i = 0; i < wlen; i++) wr(REG_AUX0_BASE + AUX_SW_DATA_OFF, (uint32_t)w[i] << 8);
    }
    wr(REG_AUX0_BASE + AUX_SW_CONTROL_OFF, ((uint32_t)n << 16) | 1u);

    uint32_t st = 0;
    for (i = 0; i < 2000; i++) {
        st = rd(REG_AUX0_BASE + AUX_SW_STATUS_OFF);
        if (st & 1u) break;
        usleep(10);
    }
    if (!(st & 1u)) rc = -3;
    else if (st & 0x200u) rc = -4;
    else {
        int cnt = (int)((st >> 24) & 0x1fu);
        if (cnt == 0) rc = -5;
        else {
            wr(REG_AUX0_BASE + AUX_SW_DATA_OFF, 0x80000001u);
            rc = (int)((rd(REG_AUX0_BASE + AUX_SW_DATA_OFF) >> 8) & 0xffu);
            for (i = 0; i + 1 < cnt && i < 16; i++) {
                uint8_t b = (uint8_t)((rd(REG_AUX0_BASE + AUX_SW_DATA_OFF) >> 8) & 0xffu);
                if (r && i < rlen) r[i] = b;
            }
            if (got) *got = i;
        }
    }
    wr(REG_AUX0_BASE + AUX_ARB_CONTROL_OFF, 0x20004u);
    return rc;
}

static int dpcd_rd(uint32_t addr, uint8_t *buf, int len) {
    for (int done = 0; done < len; ) {
        int chunk = (len - done > 16) ? 16 : (len - done);
        int got = 0, rep = -1;
        for (int t = 0; t < 10; t++) {
            rep = aux0_xfer(9, addr + (uint32_t)done, NULL, 0, chunk, buf + done, &got);
            if (rep >= 0 && (rep >> 4) == 0 && got > 0) break;
            if (rep < 0 || (rep >> 4) != 2) break;
            usleep(1000);
        }
        if (rep < 0 || (rep >> 4) != 0 || got <= 0) return -1;
        done += got;
    }
    return 0;
}

static int dpcd_wr(uint32_t addr, const uint8_t *buf, int len) {
    int rep = -1;
    for (int t = 0; t < 10; t++) {
        rep = aux0_xfer(8, addr, buf, len, 0, NULL, NULL);
        if (rep >= 0 && (rep >> 4) == 0) return 0;
        if (rep < 0 || (rep >> 4) != 2) break;
        usleep(1000);
    }
    return -1;
}

static int dpcd_wr1(uint32_t addr, uint8_t v) { return dpcd_wr(addr, &v, 1); }

static int edid_read_block(unsigned block_idx, uint8_t out[128]) {
    uint8_t seg = (uint8_t)(block_idx / 2u);
    uint8_t off = (uint8_t)((block_idx % 2u) * 128u);
    int rep = -1;
    if (seg > 0) {
        for (int t = 0; t < 6; t++) {
            rep = aux0_xfer(0x4, 0x30, &seg, 1, 0, NULL, NULL); // E-DDC segment pointer MOT=1
            if (rep >= 0 && ((rep >> 4) & 3) == 0) break;
            usleep(1000);
        }
    }
    for (int t = 0; t < 8; t++) {
        rep = aux0_xfer(0x4, 0x50, &off, 1, 0, NULL, NULL); // I2C_WRITE MOT=1
        if (rep >= 0 && ((rep >> 4) & 3) == 0) break;
        usleep(1000);
    }
    if (rep < 0 || ((rep >> 4) & 3) != 0) {
        aux0_xfer(0x0, 0x50, NULL, 0, 0, NULL, NULL);
        return -1;
    }

    int done = 0;
    while (done < 128) {
        int chunk = (128 - done > 16) ? 16 : (128 - done);
        int got = 0;
        rep = -1;
        for (int t = 0; t < 10; t++) {
            rep = aux0_xfer(0x5, 0x50, NULL, 0, chunk, out + done, &got); // I2C_READ MOT=1
            if (rep >= 0 && ((rep >> 4) & 3) == 0 && got > 0) break;
            if (rep < 0 || ((rep >> 4) & 3) != 2) break;
            usleep(1000);
        }
        if (rep < 0 || ((rep >> 4) & 3) != 0 || got <= 0) {
            aux0_xfer(0x0, 0x50, NULL, 0, 0, NULL, NULL);
            return -1;
        }
        done += got;
    }
    aux0_xfer(0x0, 0x50, NULL, 0, 0, NULL, NULL); // STOP
    uint8_t sum = 0;
    for (int i = 0; i < 128; i++) sum = (uint8_t)(sum + out[i]);
    return (sum == 0) ? 0 : -1;
}

// Fail-closed panel eligibility check: protects panels whose timing or link capabilities differ.
static int verify_panel_eligible(uint8_t *ilr_idx_out, uint32_t *pclk_120_hz_out) {
    *ilr_idx_out = 0xff;
    *pclk_120_hz_out = EDP120_PCLK_120_HZ;

    uint32_t otg_ctl = rd(REG_OTG0_CONTROL);
    if (!(otg_ctl & 1u)) {
        say("edp0-120hz: skip — OTG0 not active (0x%08x)", otg_ctl);
        return -1;
    }
    uint32_t ht = (rd(REG_OTG0_H_TOTAL) & 0x7fffu) + 1u;
    uint32_t vt = (rd(REG_OTG0_V_TOTAL) & 0x7fffu) + 1u;
    uint32_t hb = rd(REG_OTG0_H_BLANK_START_END);
    uint32_t vb = rd(REG_OTG0_V_BLANK_START_END);
    uint32_t ha = (hb & 0x7fffu) - ((hb >> 16) & 0x7fffu);
    uint32_t va = (vb & 0x7fffu) - ((vb >> 16) & 0x7fffu);
    if (ha != EDP120_PANEL_HA || va != EDP120_PANEL_VA ||
        ht != EDP120_PANEL_HT || vt != EDP120_PANEL_VT) {
        say("edp0-120hz: skip — panel geometry %ux%u (HT=%u VT=%u) != %ux%u (HT=%u VT=%u)",
            ha, va, ht, vt, EDP120_PANEL_HA, EDP120_PANEL_VA, EDP120_PANEL_HT, EDP120_PANEL_VT);
        return -1;
    }

    uint8_t cap[16] = {0};
    if (dpcd_rd(0x2200, cap, 16) != 0 && dpcd_rd(0x0000, cap, 16) != 0) {
        say("edp0-120hz: skip — unable to read eDP0 DPCD capabilities");
        return -1;
    }
    uint8_t max_rate = cap[1];
    uint8_t max_lanes = cap[2] & 0x1fu;
    bool tps3 = ((cap[2] >> 6) & 1u) != 0;
    if (max_rate < 0x1e || max_lanes < 4 || !tps3) {
        say("edp0-120hz: skip — panel DPCD lacks 4xHBR3+TPS3 (rate=0x%02x lanes=%u tps3=%d)",
            max_rate, max_lanes, tps3 ? 1 : 0);
        return -1;
    }

    uint8_t ilr[16] = {0};
    if (dpcd_rd(0x0010, ilr, 16) == 0) {
        *ilr_idx_out = edp120_find_ilr_index(ilr, EDP120_ILR_HBR3_200KHZ);
    }

    uint8_t edid0[128];
    if (edid_read_block(0, edid0) == 0) {
        int allow = edp120_edid_base_allows_120hz(edid0);
        if (allow == 0) {
            say("edp0-120hz: skip — EDID Range Limits MaxV < 120 Hz");
            return -1;
        }
        unsigned ext_cnt = edid0[126];
        if (ext_cnt > 4u) ext_cnt = 4u;
        for (unsigned b = 1u; b <= ext_cnt; b++) {
            uint8_t ext[128];
            edp120_timing_t did_t;
            if (edid_read_block(b, ext) == 0 &&
                edp120_parse_displayid2_type7_120hz(ext, EDP120_PANEL_HA, EDP120_PANEL_VA, &did_t)) {
                if ((uint32_t)(did_t.h_active + did_t.h_blank) == EDP120_PANEL_HT &&
                    (uint32_t)(did_t.v_active + did_t.v_blank) == EDP120_PANEL_VT) {
                    *pclk_120_hz_out = did_t.pixel_clock_khz * 1000u;
                }
                break;
            }
        }
    }
    return 0;
}

static double measure_otg_hz(uint32_t fc_reg, unsigned ms) {
    // Synchronize both start and end timestamps to exact OTG_FRAME_COUNT edges to eliminate
    // +/-1 frame quantization error (~0.05 Hz precision instead of ~3.3 Hz over 300 ms).
    uint32_t f0 = rd(fc_reg) & 0x00ffffffu;
    for (int i = 0; i < 600; i++) {
        uint32_t fn = rd(fc_reg) & 0x00ffffffu;
        if (fn != f0) { f0 = fn; break; }
        usleep(50);
    }
    uint64_t t0 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    usleep(ms * 1000u);
    uint32_t f1 = rd(fc_reg) & 0x00ffffffu;
    for (int i = 0; i < 600; i++) {
        uint32_t fn = rd(fc_reg) & 0x00ffffffu;
        if (fn != f1) { f1 = fn; break; }
        usleep(50);
    }
    uint64_t t1 = clock_gettime_nsec_np(CLOCK_UPTIME_RAW);
    uint32_t df = (f1 - f0) & 0x00ffffffu;
    double dt_sec = (t1 > t0) ? ((double)(t1 - t0) / 1e9) : ((double)ms / 1000.0);
    return (dt_sec > 0.0) ? ((double)df / dt_sec) : 0.0;
}

static void clear_pipe0_sticky_underflow(void) {
    uint32_t h = rd(REG_HUBP0_DCHUBP_CNTL);
    if ((h & 0x70000000u) != 0u) {
        uint32_t base = h & 0x0fffffffu;
        wr(REG_HUBP0_DCHUBP_CNTL, base | 0x80000000u);
        usleep(200);
        wr(REG_HUBP0_DCHUBP_CNTL, base);
    }
    uint32_t o = rd(REG_ODM0_GLOBAL_CTRL);
    if ((o & 0x400u) != 0u) {
        upd(REG_ODM0_GLOBAL_CTRL, 0x1000u, 0x1000u);
        usleep(200);
        upd(REG_ODM0_GLOBAL_CTRL, 0x1000u, 0u);
    }
}

static void dpg0_blank(unsigned w, unsigned h) {
    uint32_t dims = ((w & 0x3fffu) << 16) | (h & 0x3fffu);
    wr(REG_DPG0_DIMENSIONS, dims);
    wr(REG_DPG0_OFFSET_SEG, 0);
    wr(REG_DPG0_COL_B, 0);
    wr(REG_DPG0_COL_G, 0);
    wr(REG_DPG0_COL_R, 0);
    upd(REG_DPG0_CONTROL, 0x71u, (4u << 4) | 1u);
    wr(REG_DPG0_DIMENSIONS, dims);
}

static void dpg0_unblank(unsigned w, unsigned h) {
    uint32_t dims = ((w & 0x3fffu) << 16) | (h & 0x3fffu);
    wr(REG_DPG0_DIMENSIONS, dims);
    wr(REG_DPG0_OFFSET_SEG, 0);
    wr(REG_DPG0_CONTROL, 0);
    wr(REG_DPG0_COL_R, 0);
    wr(REG_DPG0_COL_G, 0);
    wr(REG_DPG0_COL_B, 0);
    wr(REG_DPG0_RAMP0, 0);
}

static void dig0_reset_fifo(bool reset) {
    upd(REG_DIG0_FIFO_CTRL0, 0x2u, reset ? 0x2u : 0x0u);
    if (rd(REG_DIG0_FE_CNTL) & 0x01000000u) {
        wait_mask(REG_DIG0_FIFO_CTRL0, 0x00100000u, reset ? 0x00100000u : 0u, 10, 5000);
    } else {
        usleep(10);
    }
}

static void dig0_enable_fifo(bool two_pix_per_cycle) {
    upd(REG_DIG0_FIFO_CTRL0, 0x100u, two_pix_per_cycle ? 0x100u : 0u);
    upd(REG_DIG0_FIFO_CTRL0, 0x7cu, 7u << 2);
    dig0_reset_fifo(true);
    dig0_reset_fifo(false);
    upd(REG_DIG0_FIFO_CTRL0, 0x1u, 1u);
}

static void dio_fifo_resync(void) {
    uint32_t rdiv = (rd(REG_DENTIST_DISPCLK_CNTL) >> 8) & 0x7fu;
    upd(REG_DENTIST_DISPCLK_CNTL, 0x7fu, rdiv);
}

static void otg0_down(void) {
    upd(REG_OTG0_CONTROL, 0x1u, 0u);
    upd(REG_VTG0_CONTROL, 0x80000000u, 0u);
    wait_mask(REG_OTG0_CLOCK_CONTROL, 0x00010000u, 0u, 10, 10000);
    if (rd(REG_ODM0_GLOBAL_CTRL) & 0x400u) upd(REG_ODM0_GLOBAL_CTRL, 0x1000u, 0x1000u);
    upd(REG_OTG0_CLOCK_CONTROL, 0x3u, 0u);
    upd(REG_ODM0_INPUT_CLK_CTRL, 0x3u, 0u);
    wr(REG_ODM0_DATA_SRC_SEL, 0xfff00000u);
    upd(REG_OTG0_H_TIMING_CNTL, 0x3u, 0u);
    wr(REG_ODM0_MEM_CFG, 0u);
    wr(REG_OTG0_V_TOTAL_CTRL, 0u);
    wr(REG_OTG0_V_TOTAL_MAX, 0u);
    wr(REG_OTG0_V_TOTAL_MIN, 0u);
}

static void dp0_blank_and_disable_tx(const dmub_inbox_t *ib) {
    dpg0_blank(EDP120_PANEL_HA, EDP120_PANEL_VA);
    if (rd(REG_DP0_VID_STREAM_CNTL) & 1u) {
        upd(REG_DP0_VID_STREAM_CNTL, 0x300u, 2u << 8);
        upd(REG_DP0_VID_STREAM_CNTL, 0x1u, 0u);
        wait_mask(REG_DP0_VID_STREAM_CNTL, 0x10000u, 0u, 100, 1200);
    }
    upd(REG_DIG0_FIFO_CTRL0, 0x1u, 0u);
    upd(REG_DIG0_FIFO_CTRL0, 0x100u, 0u);
    upd(REG_DIG0_BE_CNTL, 0x100u, 0u);
    if (rd(REG_DIG0_BE_EN_CNTL) & 1u) {
        edp0_tx_cmd(ib, 0, 0, 0, 0);
        usleep(10000);
    }
}

static int otg0_up(uint32_t pclk_hz, uint32_t modulo_hz, bool two_pix,
                   uint32_t vstartup, uint32_t vupd_off, uint32_t vupd_w, uint32_t vready) {
    upd(REG_OTG_PIXEL_RATE_DIV, 0x7u, two_pix ? (1u << 1) : (3u << 1));
    upd(REG_ODM0_INPUT_CLK_CTRL, 0x3u, 0x3u);
    wait_mask(REG_ODM0_INPUT_CLK_CTRL, 0x4u, 0x4u, 10, 200);
    upd(REG_OTG0_CLOCK_CONTROL, 0x3u, 0x3u);
    wait_mask(REG_OTG0_CLOCK_CONTROL, 0x100u, 0x100u, 10, 200);

    uint32_t phase_hz = two_pix ? (pclk_hz / 2u) : pclk_hz;
    wr(REG_DP_DTO0_PHASE, phase_hz);
    wr(REG_DP_DTO0_MODULO, modulo_hz);
    upd(REG_OTG0_PIXEL_RATE_CNTL, 0x3010u, (1u << 12) | (1u << 4));
    wait_mask(REG_OTG0_PIXEL_RATE_CNTL, 0x80u, 0x80u, 10, 200);

    wr(REG_OTG0_H_TOTAL, EDP120_PANEL_HT - 1u);
    upd(REG_OTG0_H_SYNC_A, 0x7fff7fffu, ((uint32_t)EDP120_PANEL_HSW << 16));
    upd(REG_OTG0_H_BLANK_START_END, 0x7fff7fffu, ((uint32_t)EDP120_PANEL_HBE << 16) | (uint32_t)(EDP120_PANEL_HBE + EDP120_PANEL_HA));
    upd(REG_OTG0_H_SYNC_A_CNTL, 0x1u, 1u);
    wr(REG_OTG0_V_TOTAL, EDP120_PANEL_VT - 1u);
    wr(REG_OTG0_V_TOTAL_MAX, EDP120_PANEL_VT - 1u);
    wr(REG_OTG0_V_TOTAL_MIN, EDP120_PANEL_VT - 1u);
    upd(REG_OTG0_V_SYNC_A, 0x7fff7fffu, ((uint32_t)EDP120_PANEL_VSW << 16));
    upd(REG_OTG0_V_BLANK_START_END, 0x7fff7fffu, ((uint32_t)EDP120_PANEL_VBE << 16) | (uint32_t)(EDP120_PANEL_VBE + EDP120_PANEL_VA));
    upd(REG_OTG0_V_SYNC_A_CNTL, 0x1u, 1u);
    upd(REG_OTG0_INTERLACE, 0x1u, 0u);
    upd(REG_VTG0_CONTROL, 0x80000000u, 0u);
    upd(REG_OTG0_CONTROL, 0x3000u, 0u);

    wr(REG_OTG0_VSTARTUP_PARAM, vstartup & 0x3ffu);
    wr(REG_OTG0_VUPDATE_PARAM, ((vupd_w & 0x3ffu) << 16) | (vupd_off & 0xffffu));
    wr(REG_OTG0_VREADY_PARAM, vready & 0xffffu);

    int line_start = (int)EDP120_PANEL_VBE - (int)vstartup + 1;
    uint32_t fp2 = (line_start < 0) ? (uint32_t)(-line_start) : 0u;
    uint32_t vinit = EDP120_PANEL_VT - EDP120_PANEL_VFP;
    upd(REG_VTG0_CONTROL, 0x7fff7fffu, (vinit << 16) | (fp2 & 0x7fffu));
    upd(REG_ODM0_DATA_FMT_CTRL, 0x3u, 0u);
    upd(REG_OTG0_H_TIMING_CNTL, 0x3u, 0u);

    upd(REG_MPC_OUT0_MUX, 0x300u, 0x100u);
    upd(REG_OPP_PIPE0_CONTROL, 0x1u, 1u);
    upd(REG_FMT0_LEFT_EDGE, 0x1u, 0u);
    dpg0_blank(EDP120_PANEL_HA, EDP120_PANEL_VA);
    upd(REG_ODM0_DATA_SRC_SEL, 0x000f0000u, 0u);
    upd(REG_VTG0_CONTROL, 0x80000000u, 0x80000000u);
    upd(REG_OTG0_CONTROL, 0x301u, (2u << 8) | 1u);
    usleep(20000);
    wr(REG_OTG0_V_TOTAL_CTRL, 0u);
    wr(REG_OTG0_V_TOTAL_MAX, 0u);
    wr(REG_OTG0_V_TOTAL_MIN, 0u);
    wr(REG_OTG0_STATIC_SCREEN, 0x00020000u);
    return 0;
}

static int edp0_train_link(const dmub_inbox_t *ib, uint8_t ilr_idx, uint8_t bw_code_fallback,
                           uint32_t symclk_10khz, bool two_pix) {
    upd(REG_DIG0_FE_CNTL, 0x7u, 0u);
    upd(REG_DIG0_BE_CNTL, 0x70000u, 0u);
    upd(REG_OTG0_CONTROL, 0x00300000u, 0u);
    wr(REG_DP0_PIXEL_FORMAT, 0x02000000u | (two_pix ? 0x40000000u : 0u));
    wr(REG_DP0_MSA_COLORIMETRY, 0x40000000u);
    wr(REG_DP0_MSA_MISC, 0x00000000u);
    wr(REG_DP0_MSA_TIMING1, ((uint32_t)EDP120_PANEL_HT << 16) | EDP120_PANEL_VT);
    wr(REG_DP0_MSA_TIMING2, ((uint32_t)EDP120_PANEL_HBE << 16) | EDP120_PANEL_VBE);
    wr(REG_DP0_MSA_TIMING3, 0x80008000u | ((uint32_t)EDP120_PANEL_HSW << 16) | EDP120_PANEL_VSW);
    wr(REG_DP0_MSA_TIMING4, ((uint32_t)EDP120_PANEL_HA << 16) | EDP120_PANEL_VA);

    upd(REG_DIG0_BE_CNTL, 0x100u, 0x100u);
    dig0_enable_fifo(two_pix);
    wr(REG_DP0_CONFIG, 3u);
    wr(REG_DP0_DPHY_SCRAM_CNTL, 0x0101ff10u);

    int start_try = (ilr_idx <= 7) ? 0 : 1;
    for (int mode_try = start_try; mode_try < 2; mode_try++) {
        bool use_ilr = (mode_try == 0);
        if (!use_ilr && bw_code_fallback == 0) break;

        if (mode_try > start_try) {
            edp0_tx_cmd(ib, 0, 0, 0, 0);
            usleep(15000);
        }
        if (edp0_tx_cmd(ib, 1, 0, 4, symclk_10khz) != 0) return -1;
        usleep(5000);

        int d0_ok = -1;
        for (int t = 0; t < 10; t++) {
            if (dpcd_wr1(0x0600, 0x01) == 0) { d0_ok = 0; break; }
            usleep(1000);
        }
        if (d0_ok != 0) return -1;

        dpcd_wr1(0x0102, 0x00);
        dpcd_wr1(0x010a, 0x01); // eDP ASSR
        dpcd_wr1(0x0108, 0x01); // 8b/10b
        dpcd_wr1(0x0107, 0x10); // 0.5% SSC downspread
        dpcd_wr1(0x0101, 0x84); // 4 lanes + enhanced framing
        if (use_ilr) {
            uint8_t ilr_tbl[16];
            dpcd_rd(0x0010, ilr_tbl, 16);
            dpcd_wr1(0x0100, 0x00);
            dpcd_wr1(0x0115, ilr_idx);
        } else {
            dpcd_wr1(0x0100, bw_code_fallback);
        }

        uint8_t vs = 0, pe = 0;
        wr(REG_DP0_TRAIN_PAT_SEL, 0u);
        wr(REG_DP0_LINK_CNTL, 0u);
        wr(REG_DP0_DPHY_CNTL, 0u);
        wr(REG_DP0_DPHY_PRBS_CNTL, 0x7fffff00u);

        bool cr_pass = false;
        uint8_t st[6] = {0};
        int same_cnt = 0;
        for (int it = 0; it < 10; it++) {
            uint8_t ls = (uint8_t)(vs | (vs == 3 ? 4 : 0) | (pe << 3) | (pe == 3 ? 0x20 : 0));
            for (int l = 0; l < 4; l++) edp0_tx_cmd(ib, 11, (uint8_t)(vs | (pe << 3)), 4, symclk_10khz);
            uint8_t t[5] = { 0x21, ls, ls, ls, ls };
            if (dpcd_wr(0x0102, t, 5) != 0) return -1;
            usleep(1000);
            if (dpcd_rd(0x0202, st, 6) != 0) return -1;
            if ((st[0] & 0x11) == 0x11 && (st[1] & 0x11) == 0x11) { cr_pass = true; break; }
            uint8_t nvs = 0, npe = 0;
            for (int l = 0; l < 4; l++) {
                uint8_t adj = (st[4 + l / 2] >> ((l % 2) * 4)) & 0xfu;
                if ((adj & 3u) > nvs) nvs = adj & 3u;
                if (((adj >> 2) & 3u) > npe) npe = (adj >> 2) & 3u;
            }
            if (nvs + npe > 3) npe = (uint8_t)(3 - nvs);
            same_cnt = (nvs == vs && npe == pe) ? (same_cnt + 1) : 0;
            if (same_cnt >= 5 || (vs == 3 && nvs == 3)) break;
            vs = nvs; pe = npe;
        }

        bool eq_pass = false;
        if (cr_pass) {
            wr(REG_DP0_TRAIN_PAT_SEL, 2u); // TPS3
            wr(REG_DP0_LINK_CNTL, 0u);
            wr(REG_DP0_DPHY_CNTL, 0u);
            wr(REG_DP0_DPHY_PRBS_CNTL, 0x7fffff00u);
            for (int it = 0; it < 6; it++) {
                uint8_t ls = (uint8_t)(vs | (vs == 3 ? 4 : 0) | (pe << 3) | (pe == 3 ? 0x20 : 0));
                for (int l = 0; l < 4; l++) edp0_tx_cmd(ib, 11, (uint8_t)(vs | (pe << 3)), 4, symclk_10khz);
                uint8_t t[5] = { 0x23, ls, ls, ls, ls };
                if (dpcd_wr(0x0102, t, 5) != 0) return -1;
                usleep(1000);
                if (dpcd_rd(0x0202, st, 6) != 0) return -1;
                if ((st[0] & 0x11) != 0x11 || (st[1] & 0x11) != 0x11) break;
                if (st[0] == 0x77 && st[1] == 0x77 && (st[2] & 1u)) { eq_pass = true; break; }
                uint8_t nvs = 0, npe = 0;
                for (int l = 0; l < 4; l++) {
                    uint8_t adj = (st[4 + l / 2] >> ((l % 2) * 4)) & 0xfu;
                    if ((adj & 3u) > nvs) nvs = adj & 3u;
                    if (((adj >> 2) & 3u) > npe) npe = (adj >> 2) & 3u;
                }
                if (nvs + npe > 3) npe = (uint8_t)(3 - nvs);
                vs = nvs; pe = npe;
            }
        }

        dpcd_wr1(0x0102, 0x00);
        if (eq_pass) {
            wr(REG_DP0_DPHY_INTERNAL_CTRL, 0x00000001u); // eDP ASSR scrambler seed
            wr(REG_DP0_LINK_FRAMING_CNTL,  0x10102000u);
            wr(REG_DP0_DPHY_SCRAM_CNTL,    0x0101ff10u);
            wr(REG_DP0_LINK_CNTL,          0x00000010u);
            wr(REG_DP0_DPHY_CNTL,          0x00000000u);
            wr(REG_DP0_DPHY_PRBS_CNTL,     0x7fffff00u);
            usleep(1000);
            uint8_t chk[6] = {0};
            dpcd_rd(0x0202, chk, 6);
            say("edp0-120hz: link trained (%s, VS=%u PE=%u, DPCD=%02x %02x %02x)",
                use_ilr ? "eDP-ILR" : "DP-BW", vs, pe, chk[0], chk[1], chk[2]);
            return 0;
        }
    }
    return -1;
}

static void dp0_unblank_video(uint32_t pclk_hz, uint32_t ls_clk_khz, bool two_pix) {
    upd(REG_DIG0_BE_CNTL, 0x70000u, 0u);
    upd(REG_DIG0_BE_CNTL, 0x100u, 0x100u);
    uint32_t n_vid = 0x8000u;
    uint64_t eff_pclk_khz = two_pix ? (pclk_hz / 2000u) : (pclk_hz / 1000u);
    uint32_t m_vid = (uint32_t)((n_vid * eff_pclk_khz) / ls_clk_khz);

    wr(REG_DP0_PIXEL_FORMAT, 0x02000000u | (two_pix ? 0x40000000u : 0u));
    wr(REG_DP0_VID_TIMING, 0x00000000u);
    wr(REG_DP0_VID_N, n_vid);
    wr(REG_DP0_VID_M, m_vid);
    wr(REG_DP0_VID_TIMING, 0x00000100u | (two_pix ? (1u << 10) : 0u));

    upd(REG_DP0_VID_STREAM_CNTL, 0x1u, 0u);
    wait_mask(REG_DP0_VID_STREAM_CNTL, 0x10000u, 0u, 10, 5000);
    wr(REG_DP0_STEER_FIFO, 0x3f000001u);
    usleep(10);
    wr(REG_DP0_STEER_FIFO, 0x3f000000u);
    usleep(100);
    upd(REG_DP0_VID_STREAM_CNTL, 0x1u, 1u);
    wait_mask(REG_DP0_VID_STREAM_CNTL, 0x10000u, 0x10000u, 100, 500);
    dig0_enable_fifo(two_pix);
    dio_fifo_resync();
}

static bool otg0_lock(void) {
    upd(REG_OTG0_GLOBAL_CONTROL2, 0x0e000000u, 0u);
    wr(REG_OTG0_MASTER_UPDATE_LOCK, 1u);
    if (wait_mask(REG_OTG0_MASTER_UPDATE_LOCK, 0x100u, 0x100u, 1, 50)) return true;
    wr(REG_OTG0_MASTER_UPDATE_LOCK, 0u);
    return false;
}
static void otg0_unlock(void) { wr(REG_OTG0_MASTER_UPDATE_LOCK, 0u); }

static void apply_hubp0_regs_locked(const dml_reg_w_t *regs, size_t n, uint32_t hubp_cntl_val,
                                    uint32_t det0_segs) {
    wait_mask(REG_OTG0_STATUS, 0x2u, 0x2u, 10, 3000);
    bool locked = otg0_lock();
    if (det0_segs > 0u) upd(REG_DET0_CTRL, 0x7u, det0_segs & 0x7u);
    upd(REG_HUBP0_DCHUBP_CNTL, 0x000015f0u, hubp_cntl_val & 0x000015f0u);
    for (size_t i = 0; i < n; i++) wr(regs[i].reg, regs[i].val);
    if (locked) otg0_unlock();
}

// ---- Snapshot Save & Restore (Exact 60Hz Rollback) ----
static const uint32_t kSnapRegs[] = {
    REG_DENTIST_DISPCLK_CNTL, REG_OTG_PIXEL_RATE_DIV, REG_OTG0_PIXEL_RATE_CNTL,
    REG_DP_DTO0_PHASE, REG_DP_DTO0_MODULO, REG_DPPCLK0_DTO_PARAM, REG_DPPCLK_DTO_CTRL,
    REG_COMPBUF_CTRL, REG_DET0_CTRL, REG_COMPBUF_RESV_SPACE, REG_DCHUBBUB_DBG_CTL0,
    REG_WM_A_BASE + 0, REG_WM_A_BASE + 1, REG_WM_A_BASE + 2, REG_WM_A_BASE + 3,
    REG_WM_A_BASE + 4, REG_WM_A_BASE + 5, REG_WM_A_BASE + 6, REG_WM_A_BASE + 7,
    REG_WM_A_BASE + 8, REG_WM_CHANGE_CNTL,
    REG_VTG0_CONTROL, REG_HUBP0_DCHUBP_CNTL,
    0x03ab6, 0x03ae9, 0x03ab1, 0x03ab2, 0x03b04, 0x03b05, 0x03b06, 0x03b07, 0x03b1d,
    0x03b0b, 0x03b12, 0x03b13, 0x03b16, 0x03b17, 0x03b1b, 0x03b0c, 0x03b14, 0x03b15,
    0x03b18, 0x03b19, 0x03aea, 0x03aec, 0x03aee, 0x03af0, 0x03b10, 0x03b08, 0x03b09,
    0x03b0a, 0x03b0f, 0x03b0d, 0x03b0e, 0x03b11, 0x03b1a, 0x03aed, 0x03aef, 0x03af1,
    0x03af3, 0x03aeb,
    REG_OTG0_VSTARTUP_PARAM, REG_OTG0_VUPDATE_PARAM, REG_OTG0_VREADY_PARAM,
    REG_DP0_PIXEL_FORMAT, REG_DP0_MSA_COLORIMETRY, REG_DP0_VID_TIMING,
    REG_BL_PWM_CNTL, REG_BL_PWM_PERIOD_CNTL, REG_BL_PWM_LOCK,
};
#define NUM_SNAP_REGS (sizeof(kSnapRegs) / sizeof(kSnapRegs[0]))

typedef struct {
    uint32_t val[NUM_SNAP_REGS];
    int zc_was;
} snap_t;

static uint32_t snap_get(const snap_t *s, uint32_t reg) {
    for (size_t i = 0; i < NUM_SNAP_REGS; i++) if (kSnapRegs[i] == reg) return s->val[i];
    return 0;
}

static void snap_set(snap_t *s, uint32_t reg, uint32_t val) {
    for (size_t i = 0; i < NUM_SNAP_REGS; i++) if (kSnapRegs[i] == reg) { s->val[i] = val; return; }
}

static void snap_fill_gop_defaults(snap_t *s) {
    memset(s, 0, sizeof(*s));
    s->zc_was = 0;
    snap_set(s, REG_DP_DTO0_MODULO, 600000000u);
    snap_set(s, REG_COMPBUF_CTRL,   0x00040202u);
    snap_set(s, REG_DET0_CTRL,      0x00000303u);
    snap_set(s, REG_COMPBUF_RESV_SPACE, 0x00000000u);
    snap_set(s, REG_DCHUBBUB_DBG_CTL0,  0x117faa1fu);
    snap_set(s, REG_WM_A_BASE + 0,  0x0000009cu);
    snap_set(s, REG_WM_A_BASE + 2,  0x0000019bu);
    snap_set(s, REG_WM_A_BASE + 4,  0x00000153u);
    snap_set(s, REG_WM_A_BASE + 6,  0x0000069cu);
    snap_set(s, REG_WM_CHANGE_CNTL, 0x00000010u);
    snap_set(s, REG_OTG0_VSTARTUP_PARAM, 0x0000000du);
    snap_set(s, REG_OTG0_VUPDATE_PARAM,  0x01400328u);
    snap_set(s, REG_OTG0_VREADY_PARAM,   0x0000012cu);
    snap_set(s, REG_HUBP0_DCHUBP_CNTL,   0x000f0002u);
    snap_set(s, 0x03ab6, 0x00000100u);
    snap_set(s, 0x03ae9, 0x00000055u);
    snap_set(s, 0x03ab1, 0x00000300u);
    snap_set(s, 0x03b04, 0x005f000eu);
    snap_set(s, 0x03b08, 0x28080000u);
    snap_set(s, 0x03b09, 0x00080000u);
    snap_set(s, 0x03b0a, 0x00000301u);
    snap_set(s, 0x03aea, 0x03170000u);
    snap_set(s, 0x03aeb, 0xe3000a64u);
    snap_set(s, 0x03aec, 0x08000fadu);
    snap_set(s, 0x03aed, 0x00000fadu);
    snap_set(s, 0x03af0, 0x08000fadu);
    snap_set(s, 0x03af1, 0x00000fadu);
}

static void snap_capture(snap_t *s) {
    for (size_t i = 0; i < NUM_SNAP_REGS; i++) s->val[i] = rd(kSnapRegs[i]);
    s->zc_was = 0;
    get_sysctl_int("debug.phxfb_zerocopy", &s->zc_was);
    FILE *fp = open_safe_file(SNAPSHOT_PATH, O_WRONLY | O_CREAT | O_TRUNC, 0600, "w");
    if (fp) {
        (void)fchmod(fileno(fp), 0600);
        fprintf(fp, "zc %d\n", s->zc_was);
        for (size_t i = 0; i < NUM_SNAP_REGS; i++) fprintf(fp, "0x%05x 0x%08x\n", kSnapRegs[i], s->val[i]);
        fflush(fp);
        fsync(fileno(fp));
        fclose(fp);
    }
}

static int snap_load(snap_t *s) {
    FILE *fp = open_safe_file(SNAPSHOT_PATH, O_RDONLY, 0600, "r");
    if (!fp) return -1;
    snap_fill_gop_defaults(s);
    char line[128];
    while (fgets(line, sizeof(line), fp)) {
        if (strncmp(line, "zc ", 3) == 0) { s->zc_was = atoi(line + 3); continue; }
        unsigned r = 0, v = 0;
        if (sscanf(line, "%x %x", &r, &v) == 2) snap_set(s, r, v);
    }
    fclose(fp);
    return 0;
}

static void restore_backlight(const snap_t *s) {
    uint32_t bl_cntl = snap_get(s, REG_BL_PWM_CNTL);
    uint32_t bl_per  = snap_get(s, REG_BL_PWM_PERIOD_CNTL);
    if (bl_cntl && (rd(REG_BL_PWM_CNTL) != bl_cntl || rd(REG_BL_PWM_PERIOD_CNTL) != bl_per)) {
        wr(REG_BL_PWM_LOCK, 0x80000001u);
        wr(REG_BL_PWM_PERIOD_CNTL, bl_per);
        wr(REG_BL_PWM_CNTL, bl_cntl);
        wr(REG_BL_PWM_LOCK, 0x80000000u);
    }
}

static int rollback_to_60hz(const dmub_inbox_t *ib, const snap_t *s, bool manage_zc) {
    say("edp0-120hz: rolling back eDP0 to 60 Hz (ILR[5] 4.32 Gbps)...");
    if (manage_zc) {
        set_sysctl_int("debug.phxfb_zerocopy", 0);
        usleep(50000);
    }

    dp0_blank_and_disable_tx(ib);
    otg0_down();

    uint32_t mod60  = snap_get(s, REG_DP_DTO0_MODULO);
    if (!mod60) mod60 = 600000000u;
    uint32_t vstart = snap_get(s, REG_OTG0_VSTARTUP_PARAM) & 0x3ffu;
    uint32_t vupd   = snap_get(s, REG_OTG0_VUPDATE_PARAM);
    uint32_t vready = snap_get(s, REG_OTG0_VREADY_PARAM) & 0xffffu;
    if (!vstart) vstart = 13u;

    otg0_up(EDP120_PCLK_60_HZ, mod60, false, vstart, vupd & 0xffffu, (vupd >> 16) & 0x3ffu, vready);
    uint32_t ls_khz = 432000;
    if (edp0_train_link(ib, 5, 0x14, 43200, false) != 0) {
        ls_khz = 540000;
        edp0_train_link(ib, 6, 0x14, 54000, false);
    }
    dp0_unblank_video(EDP120_PCLK_60_HZ, ls_khz, false);

    // Shrink COMPBUF first before restoring DET0 so total CRB segments never exceed 28
    wr(REG_COMPBUF_RESV_SPACE, snap_get(s, REG_COMPBUF_RESV_SPACE));
    upd(REG_DCHUBBUB_DBG_CTL0, 0x01ff0000u, snap_get(s, REG_DCHUBBUB_DBG_CTL0) & 0x01ff0000u);
    uint32_t comp_old = snap_get(s, REG_COMPBUF_CTRL) & 0x1fu;
    if (comp_old == 0 || comp_old > EDP120_CRB_TOTAL_SEGS) comp_old = 2u;
    upd(REG_COMPBUF_CTRL, 0x1fu, comp_old);
    wait_mask(REG_COMPBUF_CTRL, 0x1f00u, comp_old << 8, 1000, 40);

    uint32_t det0_old = snap_get(s, REG_DET0_CTRL) & 0x7u;
    if (det0_old == 0 || det0_old > 7) det0_old = 3u;
    wait_mask(REG_OTG0_STATUS, 0x2u, 0x2u, 10, 3000);
    bool locked = otg0_lock();
    upd(REG_DET0_CTRL, 0x7u, det0_old);
    upd(REG_HUBP0_DCHUBP_CNTL, 0x000015f0u, snap_get(s, REG_HUBP0_DCHUBP_CNTL) & 0x000015f0u);
    for (size_t i = 0; i < sizeof(kEdp120HubpRegs) / sizeof(kEdp120HubpRegs[0]); i++) {
        wr(kEdp120HubpRegs[i].reg, snap_get(s, kEdp120HubpRegs[i].reg));
    }
    if (locked) otg0_unlock();
    wait_mask(REG_DET0_CTRL, 0x700u, det0_old << 8, 1000, 40);
    dpg0_unblank(EDP120_PANEL_HA, EDP120_PANEL_VA);

    uint32_t wm_old[9];
    for (uint32_t i = 0; i < 9; i++) wm_old[i] = snap_get(s, REG_WM_A_BASE + i);
    if (wm_old[0] == 0) wm_old[0] = 0x9cu;
    program_dchubbub_watermarks(wm_old);

    wr(REG_DPPCLK0_DTO_PARAM, snap_get(s, REG_DPPCLK0_DTO_PARAM));
    upd(REG_DPPCLK_DTO_CTRL, 0x1u, snap_get(s, REG_DPPCLK_DTO_CTRL) & 0x1u);
    uint32_t out_mhz = 0;
    smu_send(SMU_MSG_SET_HARD_MIN_DCFCLK, 200, &out_mhz);
    smu_send(SMU_MSG_SET_MIN_DS_DCFCLK,   100, &out_mhz);
    smu_send(SMU_MSG_SET_DISPCLK, 437, &out_mhz);
    smu_send(SMU_MSG_SET_DPPCLK,  437, &out_mhz);
    smu_send(SMU_MSG_ALLOW_ZSTATES, 1, &out_mhz);
    dmub_notify_clocks(ib, 437000u, 437000u, 200000u, 100000u);
    dio_fifo_resync();
    restore_backlight(s);
    clear_pipe0_sticky_underflow();

    usleep(100000);
    if (manage_zc && s->zc_was) set_sysctl_int("debug.phxfb_zerocopy", 1);
    double hz0 = measure_otg_hz(REG_OTG0_FRAME_COUNT, 200);
    uint32_t ufl0 = (rd(REG_HUBP0_DCHUBP_CNTL) >> 28) & 7u;
    say("edp0-120hz: rollback complete: OTG0=%.2f Hz HUBP0_UFL=%u", hz0, ufl0);
    return 0;
}

static int perform_switch_to_120hz(const dmub_inbox_t *ib, snap_t *snap, uint8_t ilr_idx,
                                   uint32_t pclk_120_hz, bool manage_zc,
                                   bool *two_pix_out, double *live_hz_out) {
    *two_pix_out = false;
    *live_hz_out = 0.0;

    snap_capture(snap);
    uint32_t mod_hz = snap_get(snap, REG_DP_DTO0_MODULO);
    if (!mod_hz) mod_hz = 600000000u;

    if (manage_zc && snap->zc_was) {
        set_sysctl_int("debug.phxfb_zerocopy", 0);
        usleep(60000);
    }

    uint32_t disp_mhz = 0, dpp_mhz = 0, dcf_mhz = 0, ds_mhz = 0, z_out = 0;
    uint32_t r_disp = smu_send(SMU_MSG_SET_DISPCLK, 800, &disp_mhz);
    uint32_t r_dpp  = smu_send(SMU_MSG_SET_DPPCLK,  800, &dpp_mhz);
    if (r_disp != SMU_OK || r_dpp != SMU_OK || disp_mhz < 796 || dpp_mhz < 788) {
        say("edp0-120hz: SMU rejected 800 MHz (DISPCLK=%u r=%u, DPPCLK=%u r=%u); aborting cleanly",
            disp_mhz, r_disp, dpp_mhz, r_dpp);
        if (manage_zc && snap->zc_was) set_sysctl_int("debug.phxfb_zerocopy", 1);
        return -3;
    }
    // Disallow Z-states (Z8 exit latency is 390-601 us) & raise DCFCLK floor before 120 Hz scanout.
    smu_send(SMU_MSG_ALLOW_ZSTATES, 0, &z_out);
    uint32_t r_dcf = smu_send(SMU_MSG_SET_HARD_MIN_DCFCLK, 400, &dcf_mhz);
    uint32_t r_ds  = smu_send(SMU_MSG_SET_MIN_DS_DCFCLK,   200, &ds_mhz);
    uint32_t dcf_khz = (r_dcf == SMU_OK && dcf_mhz >= 200) ? (dcf_mhz * 1000u) : 400000u;
    uint32_t ds_khz  = (r_ds  == SMU_OK && ds_mhz  >= 100) ? (ds_mhz  * 1000u) : 200000u;
    dmub_notify_clocks(ib, disp_mhz * 1000u, dpp_mhz * 1000u, dcf_khz, ds_khz);
    upd(REG_DPPCLK_DTO_CTRL, 0x1u, 0u); // Pipe 0 runs at full 800 MHz DPPCLK

    uint32_t dram_wm = snap_get(snap, REG_WM_A_BASE + 6);
    if (dram_wm < EDP120_WM_DRAM_CHG_MIN || dram_wm > 0xffffu) dram_wm = EDP120_WM_DRAM_CHG_MIN;
    const uint32_t wm_120[9] = {
        EDP120_WM_URG, EDP120_WM_TRIP, EDP120_WM_SR_ENT, EDP120_WM_SR_ENT_Z8,
        EDP120_WM_SR_EXT, EDP120_WM_SR_EXT_Z8, dram_wm, EDP120_WM_FRAC_NOM, EDP120_WM_FRAC_FLIP,
    };
    program_dchubbub_watermarks(wm_120);

    dp0_blank_and_disable_tx(ib);
    otg0_down();

    bool two_pix = false;
    double measured_hz = 0.0;
    for (int attempt = 0; attempt < 2; attempt++) {
        if (attempt == 1) {
            otg0_down();
            two_pix = true;
        }
        otg0_up(pclk_120_hz, mod_hz, two_pix,
                EDP120_VSTARTUP, EDP120_VUPDATE_OFFSET, EDP120_VUPDATE_WIDTH, EDP120_VREADY_OFFSET);
        measured_hz = measure_otg_hz(REG_OTG0_FRAME_COUNT, 150);
        if (measured_hz >= 115.0 && measured_hz <= 125.0) break;
    }
    if (measured_hz < 115.0 || measured_hz > 125.0) {
        say("edp0-120hz: OTG0 failed to lock 120 Hz (measured %.2f Hz); rolling back", measured_hz);
        rollback_to_60hz(ib, snap, manage_zc);
        return -4;
    }

    if (edp0_train_link(ib, ilr_idx, 0x1e, 81000, two_pix) != 0) {
        say("edp0-120hz: eDP0 HBR3 link training failed; rolling back");
        rollback_to_60hz(ib, snap, manage_zc);
        return -5;
    }

    dp0_unblank_video(pclk_120_hz, 810000, two_pix);

    // Initialize DCN 3.1.4 CRB limits (dcn31_init_crb) & safely allocate DET0=384KB + COMPBUF=1024KB
    wr(REG_COMPBUF_RESV_SPACE, (64u << 16) | 256u);
    upd(REG_DCHUBBUB_DBG_CTL0, 0x01ff0000u, 0x17fu << 16);
    uint32_t det1_s = (rd(REG_DET1_CTRL) >> 8) & 7u;
    uint32_t det2_s = (rd(REG_DET2_CTRL) >> 8) & 7u;
    uint32_t det3_s = (rd(REG_DET3_CTRL) >> 8) & 7u;
    uint32_t comp_cur = (rd(REG_COMPBUF_CTRL) >> 8) & 0x1fu;
    uint32_t pre_comp = 0, det0_tgt = 0, post_comp = 0;
    edp120_plan_crb_segments(det1_s, det2_s, det3_s, comp_cur, &pre_comp, &det0_tgt, &post_comp);
    if (pre_comp != comp_cur) {
        upd(REG_COMPBUF_CTRL, 0x1fu, pre_comp);
        wait_mask(REG_COMPBUF_CTRL, 0x1f00u, pre_comp << 8, 1000, 40);
    }

    uint32_t hubp_cntl = snap_get(snap, REG_HUBP0_DCHUBP_CNTL);
    hubp_cntl &= ~0x000015f0u;
    hubp_cntl |= ((EDP120_VREADY_AFTER_VS & 1u) << 8) | ((EDP120_UNBOUNDED_REQ & 1u) << 10);
    apply_hubp0_regs_locked(kEdp120HubpRegs, sizeof(kEdp120HubpRegs) / sizeof(kEdp120HubpRegs[0]),
                            hubp_cntl, det0_tgt);
    bool det_ok = wait_mask(REG_DET0_CTRL, 0x700u, det0_tgt << 8, 1000, 40);
    if (det_ok && !((rd(REG_HUBP0_DCHUBP_CNTL) >> 11) & 1u) && !((rd(REG_COMPBUF_CTRL) >> 31) & 1u)) {
        if (post_comp > ((rd(REG_COMPBUF_CTRL) >> 8) & 0x1fu)) {
            upd(REG_COMPBUF_CTRL, 0x1fu, post_comp);
            wait_mask(REG_COMPBUF_CTRL, 0x1f00u, post_comp << 8, 1000, 40);
        }
    }
    usleep(12000);
    dpg0_unblank(EDP120_PANEL_HA, EDP120_PANEL_VA);
    restore_backlight(snap);

    clear_pipe0_sticky_underflow();
    usleep(250000);

    double live_hz0 = measure_otg_hz(REG_OTG0_FRAME_COUNT, 300);
    uint32_t h0_cntl   = rd(REG_HUBP0_DCHUBP_CNTL);
    uint32_t ufl0      = (h0_cntl >> 28) & 7u;
    uint32_t seg_err0  = (h0_cntl >> 11) & 1u;
    uint32_t cfg_err   = (rd(REG_COMPBUF_CTRL) >> 31) & 1u;
    uint32_t optc_ufl0 = (rd(REG_ODM0_GLOBAL_CTRL) >> 10) & 1u;
    uint32_t vid_ctl   = rd(REG_DP0_VID_STREAM_CNTL);
    uint8_t dp_st[6] = {0};
    bool dp_ok = (dpcd_rd(0x0202, dp_st, 6) == 0 && dp_st[0] == 0x77 && dp_st[1] == 0x77 && (dp_st[2] & 1u));

    if (live_hz0 < 115.0 || live_hz0 > 125.0 || ufl0 != 0 || optc_ufl0 != 0 ||
        seg_err0 != 0 || cfg_err != 0 || (vid_ctl & 0x10001u) != 0x10001u || !dp_ok) {
        say("edp0-120hz: post-switch health check FAILED (hz=%.2f ufl=%u optc_ufl=%u seg_err=%u cfg_err=%u vid=0x%08x dpcd=%02x %02x %02x); rolling back",
            live_hz0, ufl0, optc_ufl0, seg_err0, cfg_err, vid_ctl, dp_st[0], dp_st[1], dp_st[2]);
        rollback_to_60hz(ib, snap, manage_zc);
        return -6;
    }

    *two_pix_out = two_pix;
    *live_hz_out = live_hz0;
    say("edp0-120hz: OK %ux%u @ %.2f Hz (DISP=%u DPP=%u DCF=%u MHz, DET0=%uKB COMPBUF=%uKB, HBR3 ILR[%u], UFL0=0, OPTC0=0, DPCD=%02x %02x %02x)",
        EDP120_PANEL_HA, EDP120_PANEL_VA, live_hz0, disp_mhz, dpp_mhz, dcf_khz / 1000u,
        ((rd(REG_DET0_CTRL) >> 8) & 7u) * 64u, ((rd(REG_COMPBUF_CTRL) >> 8) & 0x1fu) * 64u,
        ilr_idx, dp_st[0], dp_st[1], dp_st[2]);
    return 0;
}

static int cmd_boot(void) {
    dmub_inbox_t ib;
    if (dmub_locate(&ib) != 0) return 1;

    uint8_t ilr_idx = 0xff;
    uint32_t pclk_120_hz = EDP120_PCLK_120_HZ;
    if (verify_panel_eligible(&ilr_idx, &pclk_120_hz) != 0) return 10;

    double cur_hz = measure_otg_hz(REG_OTG0_FRAME_COUNT, 150);
    if (cur_hz >= 115.0 && cur_hz <= 125.0) {
        uint8_t st[6] = {0};
        if (dpcd_rd(0x0202, st, 6) == 0 && st[0] == 0x77 && st[1] == 0x77 && (st[2] & 1u) &&
            (rd(REG_DP0_VID_STREAM_CNTL) & 0x10001u) == 0x10001u) {
            say("edp0-120hz: already locked at %.2f Hz (DPCD=%02x %02x %02x)", cur_hz, st[0], st[1], st[2]);
            return 0;
        }
    }

    snap_t snap;
    bool two_pix = false;
    double live_hz = 0.0;
    int rc = perform_switch_to_120hz(&ib, &snap, ilr_idx, pclk_120_hz, false, &two_pix, &live_hz);
    return (rc == 0) ? 0 : 1;
}

static int cmd_status(void) {
    double hz0 = measure_otg_hz(REG_OTG0_FRAME_COUNT, 200);
    bool otg1_on = (rd(REG_OTG1_CONTROL) & 1u) != 0;
    double hz1 = otg1_on ? measure_otg_hz(REG_OTG1_FRAME_COUNT, 200) : 0.0;
    uint32_t ufl0 = (rd(REG_HUBP0_DCHUBP_CNTL) >> 28) & 7u;
    uint32_t optc_ufl0 = (rd(REG_ODM0_GLOBAL_CTRL) >> 10) & 1u;
    uint32_t ufl1 = (rd(REG_HUBP1_DCHUBP_CNTL) >> 28) & 7u;
    uint32_t dent = rd(REG_DENTIST_DISPCLK_CNTL);
    uint8_t st[6] = {0}, ilr = 0;
    dpcd_rd(0x0202, st, 6);
    dpcd_rd(0x0115, &ilr, 1);
    int fb_mhz = -1, drr = -1, zc = -1, zca = -1;
    get_sysctl_int("debug.phxfb_reprobe", &fb_mhz);
    get_sysctl_int("debug.phxfb_drr", &drr);
    get_sysctl_int("debug.phxfb_zerocopy", &zc);
    get_sysctl_int("debug.phxfb_zc_async", &zca);

    printf("OTG0: %.2f Hz (VT=%u, HUBP0_UFL=%u, OPTC0_UFL=%u, DP_VID=0x%08x, M/N=0x%x/0x%x)\n",
           hz0, (rd(REG_OTG0_V_TOTAL) & 0x7fffu) + 1u, ufl0, optc_ufl0,
           rd(REG_DP0_VID_STREAM_CNTL), rd(REG_DP0_VID_M), rd(REG_DP0_VID_N));
    printf("OTG1: %s %.2f Hz (HUBP1_UFL=%u)\n", otg1_on ? "ON" : "OFF", hz1, ufl1);
    printf("DPCD: 0x202..0x204=%02x %02x %02x | ILR(0x115)=0x%02x | DENTIST=0x%08x (rdiv=0x%02x)\n",
           st[0], st[1], st[2], ilr, dent, (dent >> 8) & 0x7fu);
    printf("CRB/WM: DET0=%uKB COMPBUF=%uKB WM_URG=0x%x WM_DRAM=0x%x PREF=0x%08x FLIP0=0x%08x SEG_ERR=%u\n",
           ((rd(REG_DET0_CTRL) >> 8) & 7u) * 64u, ((rd(REG_COMPBUF_CTRL) >> 8) & 0x1fu) * 64u,
           rd(REG_WM_A_BASE + 0), rd(REG_WM_A_BASE + 6), rd(0x03b08), rd(0x03b0f),
           (rd(REG_HUBP0_DCHUBP_CNTL) >> 11) & 1u);
    printf("KEXT: phxfb_reprobe=%d mHz | phxfb_drr=%d | phxfb_zerocopy=%d | phxfb_zc_async=%d\n",
           fb_mhz, drr, zc, zca);
    return 0;
}

static int cmd_switch(bool allow_single, bool keep_no_prompt) {
    signal(SIGINT, on_signal);
    signal(SIGTERM, on_signal);

    dmub_inbox_t ib;
    if (dmub_locate(&ib) != 0) return 1;

    uint8_t ilr_idx = 0xff;
    uint32_t pclk_120_hz = EDP120_PCLK_120_HZ;
    if (verify_panel_eligible(&ilr_idx, &pclk_120_hz) != 0) return 10;

    bool otg1_on = (rd(REG_OTG1_CONTROL) & 1u) != 0;
    if (!otg1_on && !allow_single) {
        say("edp0-120hz: external display OFF; pass --allow-single to switch interactively without fallback monitor");
        return 2;
    }

    snap_t snap;
    bool two_pix = false;
    double live_hz = 0.0;
    if (perform_switch_to_120hz(&ib, &snap, ilr_idx, pclk_120_hz, true, &two_pix, &live_hz) != 0) return 1;

    if (snap.zc_was) set_sysctl_int("debug.phxfb_zerocopy", 1);
    if (keep_no_prompt) return 0;

    printf("Confirm built-in display is clear at %.2f Hz [y/N, 15s auto-rollback]: ", live_hz);
    fflush(stdout);
    bool confirmed = false;
    for (int rem = 15; rem > 0 && !g_got_sig; rem--) {
        fd_set rfds;
        FD_ZERO(&rfds);
        FD_SET(STDIN_FILENO, &rfds);
        struct timeval tv = { .tv_sec = 1, .tv_usec = 0 };
        if (select(STDIN_FILENO + 1, &rfds, NULL, NULL, &tv) > 0 && FD_ISSET(STDIN_FILENO, &rfds)) {
            char ans[32] = {0};
            if (fgets(ans, sizeof(ans), stdin) && (ans[0] == 'y' || ans[0] == 'Y')) confirmed = true;
            break;
        }
    }
    if (!confirmed) {
        rollback_to_60hz(&ib, &snap, true);
        return 1;
    }
    return 0;
}

static int cmd_restore(void) {
    dmub_inbox_t ib;
    if (dmub_locate(&ib) != 0) return 1;
    snap_t snap;
    if (snap_load(&snap) != 0) {
        snap_fill_gop_defaults(&snap);
        get_sysctl_int("debug.phxfb_zerocopy", &snap.zc_was);
    }
    return rollback_to_60hz(&ib, &snap, true);
}

int main(int argc, char **argv) {
    if (argc < 2) {
        fprintf(stderr, "Usage: %s boot | status | restore | switch [--allow-single] [--keep]\n", argv[0]);
        return 2;
    }
    bool want_log = (strcmp(argv[1], "status") != 0);
    if (want_log) open_log();
    if (open_phx() != 0) { if (g_log) fclose(g_log); return 1; }

    int rc = 2;
    if (strcmp(argv[1], "boot") == 0) {
        rc = cmd_boot();
    } else if (strcmp(argv[1], "status") == 0) {
        rc = cmd_status();
    } else if (strcmp(argv[1], "restore") == 0) {
        rc = cmd_restore();
    } else if (strcmp(argv[1], "switch") == 0) {
        bool allow_single = false, keep = false;
        for (int i = 2; i < argc; i++) {
            if (strcmp(argv[i], "--allow-single") == 0) allow_single = true;
            else if (strcmp(argv[i], "--keep") == 0) keep = true;
        }
        rc = cmd_switch(allow_single, keep);
    } else {
        fprintf(stderr, "Unknown subcommand: %s\n", argv[1]);
    }
    if (g_log) fclose(g_log);
    if (g_conn != IO_OBJECT_NULL) IOServiceClose(g_conn);
    return rc;
}
