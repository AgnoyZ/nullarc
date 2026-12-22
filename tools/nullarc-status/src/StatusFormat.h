/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 yzddmr6 and contributors.
 * Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP): per-core CPU load, SMT folding, GPU VRAM totals and
 * PhxFBBacklightDiag parsing (Copyright (c) 2026 NullArc Contributors, BSD-2-Clause-Patent). */
/* Every number the menu bar and the panel show is formatted here: the C11 part (rates, routing message iteration,
 * interface filtering, sparklines) is tested on any host, the Objective-C part builds the localized strings. */
#ifndef ERHAI_MENUBAR_STATUS_FORMAT_H
#define ERHAI_MENUBAR_STATUS_FORMAT_H

#include <math.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

enum { kErhaiSparklineCap = 28 };

typedef struct {
    double width;
    double scale;
    bool committed;
} ErhaiBarLayerState;

/* Returns true when a menu bar refresh must re-rasterize the offscreen CGImage
 * (initial commit, metric/appearance change, or backing scale change). */
static inline bool erhai_bar_should_render(const ErhaiBarLayerState *state,
                                           bool sig_equal,
                                           bool appearance_equal,
                                           double scale) {
    if (!state || !isfinite(scale) || scale < 1.0) return false;
    return !state->committed || !sig_equal || !appearance_equal || scale != state->scale;
}

/* Commits the rendered width and scale into *state and reports whether
 * statusItem.length must change. Steady-state same-width ticks return false so
 * callers only swap CALayer.contents without triggering an AppKit redraw. */
static inline bool erhai_bar_commit_needs_resize(ErhaiBarLayerState *state,
                                                 double new_width_pt,
                                                 double scale) {
    if (!state || !isfinite(new_width_pt) || new_width_pt <= 0.0 ||
        !isfinite(scale) || scale < 1.0) {
        return false;
    }
    bool resize = !state->committed || new_width_pt != state->width;
    state->width = new_width_pt;
    state->scale = scale;
    state->committed = true;
    return resize;
}

typedef struct {
    uint16_t msglen;
    uint8_t version;
    uint8_t type;
    const uint8_t *payload;
} ErhaiRtMsgView;

/* Steps across heterogeneous NET_RT_IFLIST2 records using only the 4-byte
 * { msglen, version, type } header common to RTM_IFINFO2, RTM_NEWADDR, and
 * RTM_NEWMADDR2, so short address records (< sizeof(struct if_msghdr)) never
 * abort iteration before reaching physical en* interfaces. */
static inline bool erhai_rtmsg_next(const uint8_t *buf, size_t len, size_t *offset, ErhaiRtMsgView *out) {
    if (!buf || !offset || !out || *offset + 4u > len) {
        return false;
    }
    uint16_t msglen = 0;
    memcpy(&msglen, buf + *offset, sizeof(msglen));
    if (msglen < 4u || *offset + (size_t)msglen > len) {
        return false;
    }
    out->msglen = msglen;
    out->version = buf[*offset + 2u];
    out->type = buf[*offset + 3u];
    out->payload = buf + *offset;
    *offset += (size_t)msglen;
    return true;
}

static inline bool erhai_extract_rt_ifname(const uint8_t *msg, size_t msglen,
                                           size_t hdr_size, size_t sdl_family_off,
                                           size_t sdl_nlen_off, size_t sdl_data_off,
                                           uint8_t af_link_val,
                                           char *out_name, size_t out_cap) {
    if (!msg || !out_name || out_cap < 2u) {
        return false;
    }
    if (sdl_family_off >= sdl_data_off || sdl_nlen_off >= sdl_data_off) {
        return false;
    }
    size_t min_dl_off = hdr_size + sdl_data_off;
    if (msglen < min_dl_off) {
        return false;
    }
    uint8_t family = msg[hdr_size + sdl_family_off];
    uint8_t nlen = msg[hdr_size + sdl_nlen_off];
    if (family != af_link_val || nlen == 0u || min_dl_off + (size_t)nlen > msglen) {
        return false;
    }
    size_t copy_len = (size_t)nlen < (out_cap - 1u) ? (size_t)nlen : (out_cap - 1u);
    memcpy(out_name, msg + min_dl_off, copy_len);
    out_name[copy_len] = '\0';
    return true;
}

static inline uint64_t erhai_compute_net_rate(uint64_t prev_bytes, uint64_t cur_bytes, double dt_sec) {
    if (!isfinite(dt_sec) || dt_sec <= 0.05 || cur_bytes <= prev_bytes) {
        return 0;
    }
    uint64_t delta = cur_bytes - prev_bytes;
    double rate = (double)delta / dt_sec;
    if (!isfinite(rate) || rate <= 0.0) {
        return 0;
    }
    /* Stay strictly below 2^64 in binary64 so double-to-uint64 conversion cannot overflow. */
    const double max_safe = (double)(UINT64_MAX >> 11) * 2048.0;
    if (rate >= max_safe) {
        return UINT64_MAX;
    }
    return (uint64_t)(rate + 0.5);
}

static inline const char *erhai_format_net_rate(uint64_t bytes_per_sec, char *buf, size_t cap) {
    if (!buf || cap == 0) {
        return "";
    }
    if (bytes_per_sec < 512ULL) {
        snprintf(buf, cap, "0 KB/s");
        return buf;
    }
    const uint64_t one_kib = 1024ULL;
    const uint64_t one_mib = 1024ULL * 1024ULL;
    const uint64_t one_gib = 1024ULL * 1024ULL * 1024ULL;

    if (bytes_per_sec < 1000ULL * one_kib) {
        uint64_t kb = (bytes_per_sec + 512ULL) / one_kib;
        if (kb < 1ULL) {
            kb = 1ULL;
        }
        if (kb < 1000ULL) {
            snprintf(buf, cap, "%u KB/s", (unsigned)kb);
            return buf;
        }
    }

    if (bytes_per_sec < 100ULL * one_mib) {
        double mib = (double)bytes_per_sec / (double)one_mib;
        unsigned tenths = (unsigned)(mib * 10.0 + 0.5);
        if (tenths < 10u) {
            tenths = 10u;
        }
        if (tenths < 1000u) {
            snprintf(buf, cap, "%u.%u MB/s", tenths / 10u, tenths % 10u);
            return buf;
        }
    }

    if (bytes_per_sec < one_gib) {
        unsigned mb = (unsigned)(((double)bytes_per_sec / (double)one_mib) + 0.5);
        if (mb < 100u) {
            mb = 100u;
        }
        if (mb < 1024u) {
            snprintf(buf, cap, "%u MB/s", mb);
            return buf;
        }
    }

    double gib = (double)bytes_per_sec / (double)one_gib;
    uint64_t hundredths = (uint64_t)(gib * 100.0 + 0.5);
    if (hundredths < 100ULL) {
        hundredths = 100ULL;
    }
    snprintf(buf, cap, "%llu.%02llu GB/s",
             (unsigned long long)(hundredths / 100ULL),
             (unsigned long long)(hundredths % 100ULL));
    return buf;
}

static inline double erhai_clamp_percent(double pct) {
    if (isnan(pct) || pct <= 0.0) {
        return 0.0;
    }
    if (pct >= 100.0) {
        return 100.0;
    }
    return pct;
}

/* NullArcStatus: per-core CPU load from two consecutive 32-bit Mach tick counters.
 * Counters are modular 32-bit values; returns -1.0 when no ticks elapsed. */
static inline double erhai_cpu_core_percent(uint32_t prev_user, uint32_t prev_nice,
                                            uint32_t prev_sys, uint32_t prev_idle,
                                            uint32_t cur_user, uint32_t cur_nice,
                                            uint32_t cur_sys, uint32_t cur_idle) {
    uint32_t du = cur_user - prev_user;
    uint32_t dn = cur_nice - prev_nice;
    uint32_t ds = cur_sys - prev_sys;
    uint32_t di = cur_idle - prev_idle;
    uint64_t busy = (uint64_t)du + (uint64_t)dn + (uint64_t)ds;
    uint64_t total = busy + (uint64_t)di;
    if (total == 0) {
        return -1.0;
    }
    return erhai_clamp_percent(100.0 * (double)busy / (double)total);
}

/* NullArcStatus: fold adjacent SMT threads (2i, 2i+1) into physical cores by averaging their load. */
static inline unsigned erhai_cpu_fold_smt(const double *logical, unsigned count,
                                          double *out, unsigned out_cap) {
    if (!logical || !out || out_cap == 0) {
        return 0;
    }
    unsigned n = 0;
    for (unsigned i = 0; i < count && n < out_cap; i += 2) {
        double a = logical[i];
        if (!isfinite(a) || a < 0.0) a = 0.0;
        if (a > 100.0) a = 100.0;
        if (i + 1 < count) {
            double b = logical[i + 1];
            if (!isfinite(b) || b < 0.0) b = 0.0;
            if (b > 100.0) b = 100.0;
            out[n++] = (a + b) * 0.5;
        } else {
            out[n++] = a;
        }
    }
    return n;
}

/* NullArcStatus: total GPU VRAM from used + free, else the PCI VRAM,totalMB fallback. */
static inline uint64_t erhai_gpu_vram_total(uint64_t used_bytes, uint64_t free_bytes,
                                            uint64_t vram_total_mb) {
    if (used_bytes > 0 && free_bytes > 0) {
        return used_bytes + free_bytes;
    }
    if (vram_total_mb > 0) {
        return vram_total_mb * 1048576ULL;
    }
    return used_bytes + free_bytes;
}

/* NullArcStatus: parse PhxFBBacklightDiag ("user=1024 active=1024 ... range=1-1024 ...") to a percentage. */
static inline bool erhai_parse_backlight_diag(const char *diag, double *out_pct) {
    if (!diag || !out_pct) {
        return false;
    }
    const char *u = strstr(diag, "user=");
    const char *r = strstr(diag, "range=");
    if (!u || !r) {
        return false;
    }
    char *end = NULL;
    long user = strtol(u + 5, &end, 10);
    if (end == u + 5) {
        return false;
    }
    long lo = strtol(r + 6, &end, 10);
    if (end == r + 6 || *end != '-') {
        return false;
    }
    long hi = strtol(end + 1, NULL, 10);
    if (hi <= lo) {
        return false;
    }
    double pct = 100.0 * (double)(user - lo) / (double)(hi - lo);
    *out_pct = erhai_clamp_percent(pct);
    return true;
}

static inline void erhai_sparkline_push(double *buf, unsigned cap, unsigned *count, double value) {
    if (!buf || cap == 0u || !count) {
        return;
    }
    if (!isfinite(value) || value < 0.0) {
        value = 0.0;
    }
    if (*count < cap) {
        buf[*count] = value;
        *count += 1u;
    } else {
        if (cap > 1u) {
            memmove(buf, buf + 1, (size_t)(cap - 1u) * sizeof(double));
        }
        buf[cap - 1u] = value;
        *count = cap;
    }
}

static inline double erhai_sparkline_peak(const double *buf, unsigned count, double floor_val) {
    double peak = (isfinite(floor_val) && floor_val > 0.0) ? floor_val : 1.0;
    if (!buf) {
        return peak;
    }
    for (unsigned i = 0; i < count; ++i) {
        if (isfinite(buf[i]) && buf[i] > peak) {
            peak = buf[i];
        }
    }
    return peak;
}

static inline bool erhai_is_counted_net_interface(const char *name) {
    if (!name || name[0] == '\0') {
        return false;
    }
    static const char *const excluded[] = {
        "lo", "bridge", "utun", "awdl", "llw", "gif",
        "stf", "ap", "anpi", "pktap", "ipsec", "XHC",
    };
    for (size_t i = 0; i < sizeof(excluded) / sizeof(excluded[0]); ++i) {
        size_t pfx_len = strlen(excluded[i]);
        if (strncmp(name, excluded[i], pfx_len) == 0) {
            return false;
        }
    }
    return true;
}

/* Tenths of a watt below 10 W, whole watts from there, so the width stays the same. */
static inline const char *erhai_format_watts(double watts, char *buf, size_t cap) {
    if (!buf || cap == 0) return "";
    long long tenths = isfinite(watts) && watts > 0.0 ? llround(watts * 10.0) : 0;
    if (tenths < 100) {
        snprintf(buf, cap, "%lld.%lld W", tenths / 10, tenths % 10);
    } else {
        snprintf(buf, cap, "%lld W", (tenths + 5) / 10);
    }
    return buf;
}

#ifdef __OBJC__
#import <Foundation/Foundation.h>

static inline NSString *L(NSString *key) {
    return NSLocalizedString(key, nil);
}

/* The one separator between the values of a row. */
static inline NSString *ErhaiJoin(NSArray<NSString *> *parts) {
    return [parts componentsJoinedByString:@" · "];
}

/* A reading over its limit or total, in one unit. */
static inline NSString *ErhaiRatio(NSString *value, NSString *limit, NSString *unit) {
    return [NSString stringWithFormat:@"%@ / %@ %@", value, limit, unit];
}

static inline NSString *ErhaiPercent(double pct) {
    return [NSString stringWithFormat:@"%lld%%", llround(erhai_clamp_percent(pct))];
}

static inline NSString *ErhaiWatts(double watts) {
    char buf[24];
    return @(erhai_format_watts(watts, buf, sizeof(buf)));
}

/* A detail row's power, to a tenth; signed for power into (+) or out of (-) the battery. */
static inline NSString *ErhaiWattsPrecise(double watts, BOOL sign) {
    return [NSString stringWithFormat:sign ? @"%+.1f W" : @"%.1f W", fabs(watts) < 0.05 ? 0.0 : watts];
}

static inline NSString *ErhaiTemp(double celsius) {
    return [NSString stringWithFormat:@"%.0f°C", celsius];
}

/* NullArcStatus: one-decimal temperature for GPU/CPU telemetry ("36.6°C"). */
static inline NSString *ErhaiTempPrecise(double celsius) {
    return [NSString stringWithFormat:@"%.1f°C", celsius];
}

static inline NSString *ErhaiGHz(double mhz) {
    return [NSString stringWithFormat:@"%.2f", mhz / 1000.0];
}

static inline NSString *ErhaiMHz(double mhz) {
    return [NSString stringWithFormat:@"%.0f", mhz];
}

/* GiB without a unit: whole numbers and values from 100 up without a decimal, so 127.9 of 128 reads "128 / 128". */
static inline NSString *ErhaiGiB(uint64_t bytes) {
    double gb = (double)bytes / (1024.0 * 1024.0 * 1024.0);
    BOOL whole = gb >= 99.95 || fabs(gb - round(gb)) < 0.05;
    return [NSString stringWithFormat:whole ? @"%.0f" : @"%.1f", gb];
}

static inline NSString *ErhaiBytes(uint64_t bytes) {
    const double kib = 1024.0, mib = kib * 1024.0, gib = mib * 1024.0;
    double b = (double)bytes;
    if (b >= gib) return [NSString stringWithFormat:b >= 100.0 * gib ? @"%.0f GB" : @"%.1f GB", b / gib];
    if (b >= mib) return [NSString stringWithFormat:b >= 10.0 * mib ? @"%.0f MB" : @"%.1f MB", b / mib];
    if (b >= kib) return [NSString stringWithFormat:@"%.0f KB", b / kib];
    return bytes ? [NSString stringWithFormat:@"%llu B", (unsigned long long)bytes] : @"0 MB";
}

static inline NSString *ErhaiRate(uint64_t bytesPerSec) {
    char buf[24];
    return @(erhai_format_net_rate(bytesPerSec, buf, sizeof(buf)));
}

static inline NSString *ErhaiCount(uint64_t n) {
    return [NSNumberFormatter localizedStringFromNumber:@(n) numberStyle:NSNumberFormatterDecimalStyle];
}

/* Days and hours, or hours and minutes, in the app's language. */
static inline NSString *ErhaiDuration(uint64_t seconds) {
    static NSDateComponentsFormatter *formatter;
    static dispatch_once_t once;
    dispatch_once(&once, ^{
        formatter = [[NSDateComponentsFormatter alloc] init];
        formatter.unitsStyle = NSDateComponentsFormatterUnitsStyleAbbreviated;
        formatter.allowedUnits = NSCalendarUnitDay | NSCalendarUnitHour | NSCalendarUnitMinute;
        formatter.maximumUnitCount = 2;
        NSCalendar *calendar = [NSCalendar autoupdatingCurrentCalendar].copy;
        calendar.locale = [NSLocale localeWithLocaleIdentifier:NSBundle.mainBundle.preferredLocalizations.firstObject ?: @"en"];
        formatter.calendar = calendar;
    });
    return [formatter stringFromTimeInterval:(NSTimeInterval)(seconds < 60 ? 60 : seconds)];
}

static inline NSString *ErhaiVolts(uint32_t millivolts) {
    return [NSString stringWithFormat:@"%.2f V", millivolts / 1000.0];
}

static inline NSString *ErhaiAmps(int milliamps) {
    return [NSString stringWithFormat:@"%.2f A", fabs(milliamps / 1000.0)];
}

static inline NSString *ErhaiHz(double hz) {
    return [NSString stringWithFormat:@"%.0f Hz", hz];
}

static inline NSString *ErhaiResolution(uint32_t width, uint32_t height) {
    return [NSString stringWithFormat:@"%u×%u", width, height];
}

/* NullArcStatus: VRAM used / total in GiB with two decimals ("0.84 / 4.00 GB"). */
static inline NSString *ErhaiVramRatio(uint64_t usedBytes, uint64_t totalBytes) {
    return [NSString stringWithFormat:@"%.2f / %.2f GB",
            (double)usedBytes / (1024.0 * 1024.0 * 1024.0),
            (double)totalBytes / (1024.0 * 1024.0 * 1024.0)];
}

/* NullArcStatus: compact VRAM used for the menu bar ("0.6G"). */
static inline NSString *ErhaiVramShort(uint64_t usedBytes) {
    return [NSString stringWithFormat:@"%.1fG", (double)usedBytes / (1024.0 * 1024.0 * 1024.0)];
}

static inline NSString *ErhaiLoad(const double load[3]) {
    BOOL high = load[0] >= 10.0 || load[1] >= 10.0 || load[2] >= 10.0;
    return [NSString stringWithFormat:high ? @"%.1f / %.1f / %.1f" : @"%.2f / %.2f / %.2f", load[0], load[1], load[2]];
}

/* Minutes until the battery is full or empty; nil when not known. */
static inline NSString *ErhaiTimeLeft(unsigned minutes, BOOL toFull) {
    if (minutes == 0) return nil;
    unsigned h = minutes / 60, m = minutes % 60;
    if (h == 0) return [NSString stringWithFormat:L(toFull ? @"power.timeToFullMin" : @"power.timeToEmptyMin"), m];
    if (m == 0) return [NSString stringWithFormat:L(toFull ? @"power.timeToFullHrExact" : @"power.timeToEmptyHrExact"), h];
    return [NSString stringWithFormat:L(toFull ? @"power.timeToFullHr" : @"power.timeToEmptyHr"), h, m];
}

/* A release's version, with its commit when known; a build without a version is a development build. */
static inline NSString *ErhaiVersionLabel(NSString *version, NSString *commit) {
    NSString *shortCommit = commit.length > 7 ? [commit substringToIndex:7] : commit;
    if (version) {
        NSString *v = [@"v" stringByAppendingString:version];
        return shortCommit.length ? ErhaiJoin(@[v, shortCommit]) : v;
    }
    return shortCommit.length ? [NSString stringWithFormat:L(@"version.devCommit"), shortCommit] : L(@"version.dev");
}
#endif

#endif /* ERHAI_MENUBAR_STATUS_FORMAT_H */
