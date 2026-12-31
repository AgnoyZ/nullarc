/* SPDX-License-Identifier: MIT
 * Track D reachability smoke fixture using the independent Item 447 AIR
 * bitcode writer and gateway assertions. */
#define main item447_gateway_metadata_type_main
#include "test_item447_gateway_metadata_type.c"
#undef main

int main(void)
{
    const int rc = item447_gateway_metadata_type_main();
    if (rc == 0) puts("test_p4_2_gateway_dead_type_reachability: positive dead metadata closure and malformed edges passed");
    return rc;
}
