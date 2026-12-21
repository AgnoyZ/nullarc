#ifndef NVMTL_LOG_FAILURE_H
#define NVMTL_LOG_FAILURE_H
#include <string.h>
#include <ctype.h>

#ifdef __cplusplus
extern "C" {
#endif

static inline int nvmtl_log_fault_word(const char *text, const char *word)
{
    if (!text || !word) return 0;
    const size_t wlen = strlen(word);
    if (wlen == 0) return 0;
    const char *p = text;
    while ((p = strstr(p, word))) {
        if ((p == text || !isalnum((unsigned char)p[-1])) &&
            !isalnum((unsigned char)p[wlen])) return 1;
        p += wlen;
    }
    return 0;
}

/* Keep device/feature failures in release syslog. In particular, Vulkan errors
 * such as "vkCreateDevice -> -8" do not contain the word FAIL. */
static inline int nvmtl_log_failure(const char *text)
{
    return text && (strstr(text, "FAIL") || strstr(text, "REFUS") ||
                    nvmtl_log_fault_word(text, "fault") ||
                    nvmtl_log_fault_word(text, "FAULT") || strstr(text, "-> -") ||
                    strstr(text, "missing") || strstr(text, "cannot") ||
                    strstr(text, "unsupported") || strstr(text, "refused") ||
                    /* Structured GPU hang diagnostics & backend latch-down lines must never be dropped in release syslog. */
                    strstr(text, "hang_diag:") || strstr(text, "disabling backend") ||
                    /* A PR28 timeout leaves publication unconfirmed, but its message has no generic error keyword. */
                    strstr(text, "surface commit wait: deadline expired") ||
                    /* Structured shadow-diff telemetry (NVMTL_RENDER_SHADOW_DIFF=1) must never be dropped from
                     * release syslog just because a passing scene has no "FAIL"/"unsupported" keyword. */
                    strstr(text, "shadow-diff[") ||
                    /* a draw the plugin dropped leaves the window blank or garbled with nothing else in the log
                     * (GTX 16 Terminal text on 2.2.0 was framebuffer fetch draws dropped this way) */
                    strstr(text, "draw is skipped") || strstr(text, "draw skipped") ||
                    strstr(text, "draws are being skipped") ||
                    /* a process denied a device: for WindowServer that is the "Failed to create MetalDevice" abort,
                     * and /tmp/nvmtl.log is gone after the reboot that rescues the machine */
                    strstr(text, "no device"));
}

#ifdef __cplusplus
}
#endif
#endif
