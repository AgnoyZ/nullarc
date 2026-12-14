/* SPDX-License-Identifier: PolyForm-Noncommercial-1.0.0 */
/*
 * CPU-only regression for nvmtl_capability_contract.h.
 *
 * The fixture file holds synthetic RADV query results and the answers the
 * Metal device selectors must give. Nothing here creates a Vulkan instance,
 * loads the plugin, or touches the GPU.
 */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "nvmtl_capability_contract.h"

#define FIELDS 16

static int parse_u32(const char *s, uint32_t *out)
{
    char *end = NULL;
    if (!s || !s[0]) return 0;
    unsigned long v = strtoul(s, &end, 0);
    if (!end || *end || v > 0xfffffffful) return 0;
    *out = (uint32_t)v;
    return 1;
}

static int run_case(char **f)
{
    nvmtl_capability_snapshot s;
    memset(&s, 0, sizeof s);
    uint32_t in[8], want[7];
    for (int i = 0; i < 8; i++) {
        if (!parse_u32(f[1 + i], &in[i])) { fprintf(stderr, "  bad input field %d\n", i); return 0; }
    }
    for (int i = 0; i < 7; i++) {
        if (!parse_u32(f[9 + i], &want[i])) { fprintf(stderr, "  bad expected field %d\n", i); return 0; }
    }
    s.framebuffer_color_samples = in[0];
    s.framebuffer_depth_samples = in[1];
    s.float32_linear_filter_formats = in[2];
    s.msaa32_formats = in[3];
    s.bc_texture_compression = in[4];
    s.multiview = in[5];
    s.vertex_amplification_carried = in[6];
    const uint32_t sample_query = in[7];
    const uint32_t va_query = want[0];

    const uint32_t got_sample_mask = nvmtl_cap_texture_sample_counts(&s);
    const uint32_t got_f32 = (uint32_t)nvmtl_cap_supports_32bit_float_filtering(&s);
    const uint32_t got_msaa32 = (uint32_t)nvmtl_cap_supports_32bit_msaa(&s);
    const uint32_t got_va = (uint32_t)nvmtl_cap_supports_vertex_amplification_count(&s, va_query);
    const uint32_t got_bc = (uint32_t)nvmtl_cap_supports_bc_texture_compression(&s);
    const uint32_t got_sample = (uint32_t)nvmtl_cap_supports_texture_sample_count(&s, sample_query);

    const int ok = got_sample_mask == want[1] && got_sample == want[2] && got_f32 == want[3] &&
                   got_msaa32 == want[4] && got_va == want[5] && got_bc == want[6];
    if (!ok) {
        fprintf(stderr,
                "FAIL %s:\n"
                "  sample mask got %u want %u; supports(%u) got %u want %u\n"
                "  f32 got %u want %u; msaa32 got %u want %u; va(%u) got %u want %u; bc got %u want %u\n",
                f[0], got_sample_mask, want[1], sample_query, got_sample, want[2],
                got_f32, want[3], got_msaa32, want[4], va_query, got_va, want[5], got_bc, want[6]);
        return 0;
    }
    printf("ok   %s\n", f[0]);
    return 1;
}

int main(int argc, char **argv)
{
    if (argc != 2) { fprintf(stderr, "usage: %s <metal_capability_api_cases.tsv>\n", argv[0]); return 2; }

    /* A missing snapshot must never invent a capability. Count 1 of vertex
       amplification is the identity path and stays available. */
    if (nvmtl_cap_texture_sample_counts(NULL) != 0) { fprintf(stderr, "NULL snapshot produced sample counts\n"); return 1; }
    if (nvmtl_cap_supports_texture_sample_count(NULL, 1)) { fprintf(stderr, "NULL snapshot claimed 1x\n"); return 1; }
    if (nvmtl_cap_supports_32bit_float_filtering(NULL)) { fprintf(stderr, "NULL snapshot claimed 32-bit float filtering\n"); return 1; }
    if (nvmtl_cap_supports_32bit_msaa(NULL)) { fprintf(stderr, "NULL snapshot claimed 32-bit MSAA\n"); return 1; }
    if (nvmtl_cap_supports_bc_texture_compression(NULL)) { fprintf(stderr, "NULL snapshot claimed BC\n"); return 1; }
    if (!nvmtl_cap_supports_vertex_amplification_count(NULL, 1)) { fprintf(stderr, "NULL snapshot refused VA count 1\n"); return 1; }
    if (nvmtl_cap_supports_vertex_amplification_count(NULL, 2)) { fprintf(stderr, "NULL snapshot claimed VA count 2\n"); return 1; }

    FILE *f = fopen(argv[1], "r");
    if (!f) { perror(argv[1]); return 1; }
    char *line = NULL;
    size_t cap = 0;
    unsigned cases = 0, failed = 0;
    while (getline(&line, &cap, f) >= 0) {
        if (line[0] == '#' || line[0] == '\n' || line[0] == '\r' || line[0] == '\0') continue;
        char *fields[FIELDS];
        int n = 0;
        char *save = NULL;
        for (char *p = strtok_r(line, "\t\r\n", &save); p && n < FIELDS; p = strtok_r(NULL, "\t\r\n", &save))
            fields[n++] = p;
        if (n != FIELDS) { fprintf(stderr, "FAIL malformed fixture line (%d fields)\n", n); failed++; continue; }
        cases++;
        if (!run_case(fields)) failed++;
    }
    free(line);
    fclose(f);
    printf("capability contract: %u fixture case(s), %u failed\n", cases, failed);
    return (cases && !failed) ? 0 : 1;
}