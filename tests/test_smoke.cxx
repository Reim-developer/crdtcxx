#include "crdtcxx/crdtcxx.hxx"

#include <gtest/gtest.h>

TEST(Smoke, Version) {
    EXPECT_STREQ(crdt::version_string(), "0.15.0");
    EXPECT_EQ(CRDTCXX_VERSION_MAJOR, 0);
    EXPECT_EQ(CRDTCXX_VERSION_MINOR, 15);
    EXPECT_EQ(CRDTCXX_VERSION_PATCH, 0);
}

TEST(Smoke, Construct) {
    crdt::doc d;
    EXPECT_NE(d.actor_id(), 0u);
    EXPECT_EQ(d.clock(), 0u);
    EXPECT_EQ(d.op_count(), 0u);
    EXPECT_EQ(d.pending_count(), 0u);
    crdt::doc e(42);
    EXPECT_EQ(e.actor_id(), 42u);
    crdt::doc f(0);  // 0 is reserved; the constructor maps it to 1.
    EXPECT_EQ(f.actor_id(), 1u);
}
