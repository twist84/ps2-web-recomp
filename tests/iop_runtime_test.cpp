#include "iop/kernel.hpp"
#include <cstdio>

int main()
{
    const bool passed = ps2::iop::test_runtime_compatibility();
    if (passed) std::puts("IOP runtime compatibility PASS");
    return passed ? 0 : 1;
}
