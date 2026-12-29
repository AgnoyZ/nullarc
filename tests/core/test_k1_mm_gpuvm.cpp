#include "harness.h"
using namespace phx;
using namespace phx::test;
int main() {
    SimDev d;
    d.budget.setCapMb(8);
    d.budget.setCompositorReserveMb(3);
    CHECK(d.budget.charge(5ull << 20));
    CHECK(!d.budget.charge(1));
    d.budget.uncharge(5ull << 20);
    CHECK(d.budget.charge(8ull << 20, true));
    d.budget.uncharge(8ull << 20);
    CHECK_EQ(d.budget.compositorReserveMb(), 3);
    return 0;
}
