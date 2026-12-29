// transfer_sizes_test.cpp - tests for src/transfer_sizes.h.
#include "transfer_sizes.h"
#include "test.h"

TEST(transfer_range_only_inside_the_buffer) {
    transfer::Sizes sizes;
    int a = 0, b = 0;
    sizes.created(&a, 4096);
    CHECK(sizes.holds(&a, 0, 4096) && sizes.holds(&a, 96, 192));
    CHECK(!sizes.holds(&a, 0, 4097) && !sizes.holds(&a, 4096, 4097));
    CHECK(!sizes.holds(&a, 10, 10) && !sizes.holds(&a, 0xffffffffu, 0));  // nothing remembered yet
    CHECK(!sizes.holds(&b, 0, 1));                                        // not known: not read
    CHECK(!sizes.holds(&a, 0xffffff00u, 0x100000100ull));                 // past 4 GB: no wrap-around
}

// The crash of v1.1.7: a range remembered for a big buffer, read from a small one made later at the same address.
TEST(transfer_address_used_again) {
    transfer::Sizes sizes;
    int address = 0;
    sizes.created(&address, 1u << 20);
    CHECK(sizes.holds(&address, 0, 900000));
    sizes.released(&address);
    CHECK(!sizes.holds(&address, 0, 96) && sizes.count() == 0);
    sizes.created(&address, 4096);
    CHECK(!sizes.holds(&address, 0, 900000) && sizes.holds(&address, 0, 4096));
    sizes.created(nullptr, 5);
    CHECK(sizes.count() == 1);
}
