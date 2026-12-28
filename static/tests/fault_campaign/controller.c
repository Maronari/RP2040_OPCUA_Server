#include "fault.h"

int main(void)
{
    t6_plan_t plan = {0};
    T6_REQUIRE(!t6_fault_hit(&plan, T6_LINK));
    T6_REQUIRE(!t6_fault_arm(NULL, T6_ALLOC, 0, 1));
    T6_REQUIRE(!t6_fault_arm(&plan, (t6_point_t)0, 0, 1));
    T6_REQUIRE(!t6_fault_arm(&plan, (t6_point_t)99, 0, 1));
    T6_REQUIRE(!t6_fault_arm(&plan, T6_LINK, 65536, 1));
    T6_REQUIRE(!t6_fault_arm(&plan, T6_LINK, 0, 0));
    T6_REQUIRE(!t6_fault_arm(&plan, T6_LINK, 0, 257));
    T6_REQUIRE(t6_fault_arm(&plan, T6_LINK, 65535, 256));
    T6_REQUIRE(!t6_fault_arm(&plan, T6_FLASH, 0, 1));
    T6_REQUIRE(!t6_fault_hit(&plan, T6_FLASH));
    for (unsigned i = 0; i < 65535; ++i)
        T6_REQUIRE(!t6_fault_hit(&plan, T6_LINK));
    for (unsigned i = 0; i < 256; ++i)
        T6_REQUIRE(t6_fault_hit(&plan, T6_LINK));
    T6_REQUIRE(!t6_fault_hit(&plan, T6_LINK) && plan.fired == 256);
    T6_REQUIRE(t6_fault_arm(&plan, T6_ALLOC, 0, 1));
    T6_REQUIRE(!plan.fired && t6_fault_hit(&plan, T6_ALLOC));
    t6_evidence("controller", 1, sizeof(plan));
    return 0;
}
