/* SPDX-License-Identifier: BSD-2-Clause-Patent */
/* Copyright (c) 2026 yzddmr6 and contributors. Modified for NullArcStatus (NullArc / ThinkBook 16 G6+ AHP) by NullArc Contributors, 2026 (BSD-2-Clause-Patent). */
/* Host unit tests for src/ErhaiVersion.h. */
#include "ErhaiVersion.h"
#include <assert.h>
#include <stdio.h>

int main(void) {
    bool ok = false;
    assert(erhai_version_compare_strings("v0.6.0", "0.6.0", &ok) == 0 && ok);
    assert(erhai_version_compare_strings("v0.6.1", "0.6.0", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("0.6.0", "v0.6.1", &ok) < 0 && ok);
    assert(erhai_version_compare_strings("v0.10.0", "0.6.1", &ok) > 0 && ok);
    assert(erhai_version_compare_strings("1.0.0", "v0.9.9", &ok) > 0 && ok);

    const char *bad[] = { NULL, "", "v0.6", "0.6.0-rc.1", "0.6.0.1", " 0.6.0", "999999999999.0.0" };
    for (size_t i = 0; i < sizeof(bad) / sizeof(bad[0]); ++i) {
        assert(erhai_version_compare_strings(bad[i], "0.6.0", &ok) == 0 && !ok);
    }
    puts("version_test: passed");
    return 0;
}
