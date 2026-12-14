// Link-time interposers for the concurrent real-provider-adopt regression. Split from the main test so that the
// production C shim can be linked as a real object with `_real` aliases and the test can deliberately replace only
// the IOKit factory and submit-recorded observer, exactly as the coordinator's dual-thread fixture does.
#include "../src/uapi/phx_surf_share_c.h"

#include <atomic>
#include <cassert>
#include <thread>

extern "C" phx_ss_client *phx_ss_adopt_n48n_connection_real(uint64_t, int *capableOut);
extern "C" int phx_ss_submit_recorded_real(uint64_t, uint32_t, uint32_t, uint32_t);

namespace {
std::atomic<bool> adopted{false};
void (*afterRecorded)(uint64_t) = nullptr;
phx_ss_client *replacementClient = nullptr;
std::thread registration;
uint64_t replacementConnection = 0;
void *(*providerAdopt)(uint64_t, uint64_t, int *) = nullptr;
}

extern "C" phx_ss_client *phx_ss_adopt_n48n_connection(uint64_t, int *capable) {
    // Mirror production: publish the C ABI process client before returning to the real provider adopt callback.
    phx_ss_adopt_n48n_connection_real(0, capable);
    phx_ss_adopt_process_client(replacementClient);
    if (capable) *capable = 1;
    adopted.store(true, std::memory_order_release);
    return replacementClient;
}

extern "C" int phx_ss_submit_recorded(uint64_t seq, uint32_t surfaceID, uint32_t plane, uint32_t generation) {
    const int recorded = phx_ss_submit_recorded_real(seq, surfaceID, plane, generation);
    if (afterRecorded) afterRecorded(seq);
    return recorded;
}

namespace phx_test_interpose {
void prepare(phx_ss_client *client, uint64_t connection, void (*hook)(uint64_t)) {
    replacementClient = client;
    replacementConnection = connection;
    adopted.store(false, std::memory_order_release);
    afterRecorded = hook;
}
void *run_adopt_thread() {
    afterRecorded = nullptr;
    registration = std::thread([] {
        int capable = 0;
        void *result = providerAdopt(replacementConnection, 0, &capable);
        assert(result == replacementClient && capable);
    });
    while (!adopted.load(std::memory_order_acquire)) std::this_thread::yield();
    return nullptr;
}
void join() { registration.join(); }
bool was_adopted() { return adopted.load(std::memory_order_acquire); }
void reset() { afterRecorded = nullptr; replacementClient = nullptr; replacementConnection = 0; adopted.store(false); }

void set_provider_adopt(void *(*fn)(uint64_t, uint64_t, int *)) { providerAdopt = fn; }
}
