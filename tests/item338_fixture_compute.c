/* Item 338 compute fixture wrapper (Item 323 hand-authored BUFFER_OPS). */
#include "item338_fixture.h"
#include "item323_air_fixture.h"

int item338_fixture_compute_add_one(item338_fixture_t *out)
{
    if (!out) return -1;
    spec_t s;
    meta_handles_t h;
    fixture_t fx;
    memset(&s, 0, sizeof s);
    memset(&h, 0, sizeof h);
    memset(&fx, 0, sizeof fx);
    make_add_one(&s, &h);
    build_fixture(&s, &fx);
    if (fx.size == 0u || fx.size > sizeof out->data) return -1;
    memcpy(out->data, fx.data, fx.size);
    out->size = fx.size;
    return 0;
}
