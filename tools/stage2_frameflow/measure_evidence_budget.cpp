//
// measure_evidence_budget.cpp — offline measurement of the REAL plugin publish-evidence channel under the REAL
// A2/B/HOME timing shape at a sustained 30 fps.
//
// It answers the question a synthetic log cannot: with the production 32-line per-(surface,connection,epoch)
// budget, does a continuously animating workload leave a complete ARM/READY/COMPOSITE chain inside each measured
// window?  It then measures the opt-in time-sampled mode (one complete generation per interval, bounded total,
// default off) on the same 30 fps workload.
//
// This is CPU/offline only. It drives the actual nvmtl publishing entry with the fake selector-23 service; it
// opens no gate, touches no WindowServer, takes no screenshot and sleeps only between its own publishes (stage
// timings are modelled with usleep, not the real runbook's system waits).
//
#include "../../tests/fake_surf_share.h"
#include "../../src/nmplugin/nvmtl_surf_share.h"
#include "../../src/uapi/phx_surf_share_c.h"
#include "../../src/uapi/phx_surf_share_client.h"

#include <ctime>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <string>
#include <vector>

extern phx::share::Transport *(*gPhxSsTransportFactory)();
extern "C" void *nvmtl_ss_provider_adopt_client_for_test(phx_ss_client *, uint64_t, uint64_t, int *);

namespace {

constexpr uint32_t kSurfaces[3] = {0x2001, 0x2002, 0x2003};
phxtest::FakeSurfShareTransport *gNext = nullptr;

struct Rec {
    uint64_t t;
    std::string line;
};
std::vector<Rec> g_log;

void sink(const char *line) {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    g_log.push_back({(uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec, line ? line : ""});
}

uint64_t mono() {
    struct timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return (uint64_t)ts.tv_sec * 1000000000ull + (uint64_t)ts.tv_nsec;
}

phx::share::Transport *fakeFactory() {
    phx::share::Transport *t = gNext;
    gNext = nullptr;
    return t;
}

struct Win {
    const char *name;
    uint64_t begin, end;
};

struct Counts {
    unsigned lines = 0, groups = 0, partial = 0, markers = 0;
};

uint64_t field(const std::string &line, const char *key) {
    const std::string k = key;
    size_t p = line.find(k);
    return p == std::string::npos ? 0 : std::strtoull(line.c_str() + p + k.size(), nullptr, 10);
}

Counts count_window(const Win &w) {
    Counts c;
    struct G {
        unsigned mask = 0;
        unsigned lines = 0;
        uint64_t first = 0, last = 0;
    };
    std::map<uint64_t, G> groups;
    for (const Rec &r : g_log) {
        if (r.t < w.begin || r.t > w.end) continue;
        if (r.line.find(" op=evidence-budget state=exhausted ") != std::string::npos) {
            c.markers++;
            continue;
        }
        unsigned bit = 0;
        if (r.line.find(" op=arm ") != std::string::npos) bit = 1;
        else if (r.line.find(" op=ready ") != std::string::npos) bit = 2;
        else if (r.line.find(" op=composite ") != std::string::npos) bit = 4;
        else continue;
        const uint64_t seq = field(r.line, " seq=");
        if (!seq) continue;
        c.lines++;
        G &g = groups[seq];
        g.mask |= bit;
        g.lines++;
        if (!g.first) g.first = r.t;
        g.last = r.t;
    }
    for (const auto &kv : groups) {
        if (kv.second.mask == 7 && kv.second.lines == 3) c.groups++;
        else c.partial++;
    }
    return c;
}

void run(uint64_t *buf, size_t stride, int sample_ms, unsigned n_surfaces, const char *tag) {
    setenv("NVMTL_PHX_SURFSHARE", "1", 1);
    setenv("NVMTL_PHX_SS_SAMPLE_MS", std::to_string(sample_ms).c_str(), 1);
    phxtest::FakeSurfShareWorld world;
    phxtest::FakeSurfShareTransport *pt = world.connect(true);
    gNext = pt;
    gPhxSsTransportFactory = &fakeFactory;
    int capable = 0;
    phx_ss_client *c = phx_ss_open(&capable);
    if (!c || !capable) { std::fprintf(stderr, "no capability\n"); std::exit(1); }
    phx_ss_adopt_process_client(c);
    if (!nvmtl_ss_provider_adopt_client_for_test(c, 0x91, 7, &capable) || !capable) {
        std::fprintf(stderr, "no adopt\n");
        std::exit(1);
    }
    const uint32_t w = 2560, h = 1600, pitch = w * 4;
    const uint64_t length = (uint64_t)pitch * h;
    for (unsigned i = 0; i < n_surfaces; i++)
        if (nvmtl_surf_share_bind(kSurfaces[i], 0, 1, w, h, pitch, length) != 0) {
            std::fprintf(stderr, "bind failed\n");
            std::exit(1);
        }

    nvmtl_ss_test_set_unified_sink(&sink);
    nvmtl_ss_test_set_unified(1);
    nvmtl_ss_test_reset_unified();
    nvmtl_ss_test_set_unified(1);
    nvmtl_ss_test_set_sample_ms(sample_ms);
    g_log.clear();

    const uint64_t frame_ns = 1000000000ull / 30ull;  // sustained 30 fps, measured wall time
    uint64_t next = mono();
    unsigned frame = 0;
    uint64_t out = 0;
    auto pump_for = [&](uint64_t ns) {
        const uint64_t until = mono() + ns;
        while (mono() < until) {
            const uint32_t surface = kSurfaces[frame % n_surfaces];
            const uint64_t seq = pt->submit(surface, 0, true);
            phx_ss_note_submit_for_surface(seq, surface, 0, 1 + (frame % 100));
            if (nvmtl_surf_share_publish(surface, &out) != 0 || out != seq) {
                std::fprintf(stderr, "publish failed\n");
                std::exit(1);
            }
            frame++;
            next += frame_ns;
            const uint64_t now = mono();
            if (next > now) {
                struct timespec ts = {(time_t)((next - now) / 1000000000ull),
                                      (long)((next - now) % 1000000000ull)};
                nanosleep(&ts, nullptr);
            } else {
                next = now;
            }
        }
    };

    uint64_t t = mono();
    pump_for(13ull * 1000000000ull);                 // stage A warm-up: nap 8 + nap 5
    buf[0 * stride + 0] = mono();
    pump_for(4ull * 1000000000ull);                  // A2 measured window
    buf[0 * stride + 1] = mono();
    uint64_t settle0 = mono();
    pump_for(2ull * 1000000000ull);                  // stage B settle
    buf[1 * stride + 0] = mono();
    pump_for(4ull * 1000000000ull);                  // B stable window
    buf[1 * stride + 1] = mono();
    pump_for(1ull * 1000000000ull);                  // transition/HOME request
    buf[2 * stride + 0] = mono();
    pump_for(4ull * 1000000000ull);                  // HOME copy window (+ post nap)
    buf[2 * stride + 1] = mono();
    (void)settle0;
    (void)t;

    std::printf("RUN tag=%s sample_ms=%d surfaces=%u frames=%u publishes=%u\n", tag, sample_ms, n_surfaces,
                frame, frame);
    const char *names[3] = {"a2", "b-stable", "home"};
    for (int i = 0; i < 3; i++) {
        Win win{names[i], buf[i * stride + 0], buf[i * stride + 1]};
        Counts k = count_window(win);
        std::printf("WINDOW %-8s seconds=%.1f lines=%u complete_groups=%u partial_groups=%u markers=%u\n",
                    win.name, (win.end - win.begin) / 1e9, k.lines, k.groups, k.partial, k.markers);
    }
    std::printf("TOTAL unified_lines=%u sample_lines=%u sample_markers=%u legacy_markers=%u\n",
                nvmtl_ss_test_unified_lines(), nvmtl_ss_test_sample_lines(), nvmtl_ss_test_sample_markers(),
                nvmtl_ss_test_unified_exhausted());
    std::printf("RESULT tag=%s windows_with_complete_group=%u\n", tag,
                (count_window({names[0], buf[0], buf[1]}).groups ? 1u : 0u) +
                    (count_window({names[1], buf[stride], buf[stride + 1]}).groups ? 1u : 0u) +
                    (count_window({names[2], buf[2 * stride], buf[2 * stride + 1]}).groups ? 1u : 0u));

    nvmtl_ss_test_set_unified(0);
    nvmtl_ss_test_set_unified_sink(nullptr);
    nvmtl_ss_test_reset_unified();
    nvmtl_surf_share_close();
    phx_ss_adopt_process_client(nullptr);
    phx_ss_close(c);
    gPhxSsTransportFactory = nullptr;
    gNext = nullptr;
}

} // namespace

int main(int argc, char **argv) {
    const bool quick = argc > 1 && std::strcmp(argv[1], "--quick") == 0;
    uint64_t buf[3 * 2] = {0};
    if (!quick) {
        run(buf, 2, 0, 1, "legacy-1surface");
        run(buf, 2, 1000, 1, "sampled-1surface");
        run(buf, 2, 0, 3, "legacy-3surface");
        run(buf, 2, 1000, 3, "sampled-3surface");
    } else {
        run(buf, 2, 1000, 3, "sampled-3surface-quick");
    }
    return 0;
}
