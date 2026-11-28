#include <gtest/gtest.h>

#include <algorithm>

#include "upload_budget.h"

namespace {
constexpr long long KB = 1024;
} // namespace

TEST(MeshUploadBudgetTest, BaseBudgetWithoutBacklog) {
    MeshUploadBudget b(256 * KB);
    b.refill();
    EXPECT_TRUE(b.allows());
    b.spend(200 * KB);
    EXPECT_TRUE(b.allows());
    b.spend(100 * KB); // the upload that crosses the line still went through
    EXPECT_FALSE(b.allows());
    b.refill();
    EXPECT_EQ(b.bytes, 256 * KB);
}

TEST(MeshUploadBudgetTest, FlushSpendingComesOutOfTheNextFrame) {
    MeshUploadBudget b(256 * KB);
    b.refill();
    b.spend(56 * KB);       // render left 200 KB
    b.spendFlush(150 * KB); // next frame's out-of-view flush uses part of it
    EXPECT_TRUE(b.allows());
    b.refill();
    EXPECT_EQ(b.bytes, 106 * KB); // the whole frame stays at the base
    b.refill();
    EXPECT_EQ(b.bytes, 256 * KB);
}

TEST(MeshUploadBudgetTest, OversizedFlushRecoversNextFrame) {
    MeshUploadBudget b(256 * KB);
    b.refill();
    b.spendFlush(700 * KB);
    b.refill();
    EXPECT_FALSE(b.allows()); // this frame is already paid for
    b.refill();
    EXPECT_TRUE(b.allows());
}

TEST(MeshUploadBudgetTest, GrowsWithTheBacklog) {
    MeshUploadBudget b(256 * KB);
    b.backlog = 20 * 1024 * KB; // 20 MB waiting (initial load)
    b.refill();
    EXPECT_EQ(b.bytes, 20 * 1024 * KB / MeshUploadBudget::DRAIN_FRAMES);
    b.backlog = 1024 * KB; // a few chunks: the base wins
    b.refill();
    EXPECT_EQ(b.bytes, 256 * KB);
}

TEST(MeshUploadBudgetTest, BacklogSettlesWhenMeshesArriveFasterThanTheBase) {
    // Workers deliver 2 MB of meshes per frame, far above the 256 KB base.
    // With a fixed budget the backlog (CPU copies of whole meshes) grew
    // until wasm memory ran out; it must level off instead.
    MeshUploadBudget b(256 * KB);
    long long backlog = 0;
    for (int frame = 0; frame < 2000; ++frame) {
        backlog += 2048 * KB;
        b.backlog = backlog;
        b.refill();
        while (b.allows() && backlog > 0) {
            long long up = std::min(backlog, 250 * KB);
            b.spend(up);
            backlog -= up;
        }
    }
    EXPECT_LT(backlog, 2048 * KB * (MeshUploadBudget::DRAIN_FRAMES + 2));
}

TEST(MeshUploadBudgetTest, HugeBacklogLiftsTheLimit) {
    MeshUploadBudget b(256 * KB);
    b.backlog = MeshUploadBudget::HARD_BACKLOG_BYTES + 1;
    b.refill();
    EXPECT_GE(b.bytes, MeshUploadBudget::UNLIMITED);
}
