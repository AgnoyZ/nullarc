/* Item 338 render fixture wrappers (Item 326 hand-authored VBO VS / constant PS). */
#include "item338_fixture.h"
#include "item326_air_fixture.h"

int item338_fixture_render_vbo_vs(item338_fixture_t *out)
{
    if (!out) return -1;
    spec_t s;
    fixture_t fx;
    memset(&s, 0, sizeof s);
    memset(&fx, 0, sizeof fx);
    make_item326_vs_vbo(&s, "item326_vs_vbo");
    build_fixture(&s, &fx);
    if (fx.size == 0u || fx.size > sizeof out->data) return -1;
    memcpy(out->data, fx.data, fx.size);
    out->size = fx.size;
    return 0;
}

int item338_fixture_render_ps_const(item338_fixture_t *out)
{
    if (!out) return -1;
    spec_t s;
    fixture_t fx;
    memset(&s, 0, sizeof s);
    memset(&fx, 0, sizeof fx);
    make_item326_ps_const(&s, "item326_ps_const");
    build_fixture(&s, &fx);
    if (fx.size == 0u || fx.size > sizeof out->data) return -1;
    memcpy(out->data, fx.data, fx.size);
    out->size = fx.size;
    return 0;
}
