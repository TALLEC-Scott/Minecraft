#include <gtest/gtest.h>

#include "mesh_types.h"

namespace {

MeshData meshWith(size_t opaqueVerts, size_t waterVerts) {
    MeshData m;
    m.verts.resize(opaqueVerts * sizeof(PackedVertex));
    m.waterVerts.resize(waterVerts * sizeof(WaterVertex));
    m.ready = true;
    return m;
}

} // namespace

TEST(MeshUploadTest, PacksSmallMeshesTo16BitIndices) {
    MeshData m = meshWith(4000, 8);
    m.opaqueIdx = {0, 1, 2, 2, 3, 0};
    m.crossIdx = {3999, 3998, 3997};
    m.waterIdx = {7, 6, 5};
    size_t before = m.uploadBytes();
    packIndices16(m);
    EXPECT_TRUE(m.packed);
    EXPECT_TRUE(m.solid16);
    EXPECT_TRUE(m.water16);
    EXPECT_EQ(m.opaqueCount, 6u);
    EXPECT_EQ(m.crossCount, 3u);
    EXPECT_EQ(m.waterCount, 3u);
    // Opaque then cross, back to back, same values.
    EXPECT_EQ(m.solidIdx16, (std::vector<uint16_t>{0, 1, 2, 2, 3, 0, 3999, 3998, 3997}));
    EXPECT_EQ(m.waterIdx16, (std::vector<uint16_t>{7, 6, 5}));
    EXPECT_TRUE(m.opaqueIdx.empty());
    EXPECT_TRUE(m.crossIdx.empty());
    EXPECT_TRUE(m.waterIdx.empty());
    EXPECT_EQ(before - m.uploadBytes(), 12u * 2); // 12 indices, 2 bytes saved each
}

TEST(MeshUploadTest, KeepsLargeMeshesOn32BitIndices) {
    MeshData m = meshWith(MAX_VERTS_16BIT_INDEX + 1, 4);
    m.opaqueIdx = {0, 65536, 1};
    m.waterIdx = {0, 1, 2};
    packIndices16(m);
    EXPECT_FALSE(m.solid16);
    EXPECT_TRUE(m.water16); // decided per buffer
    EXPECT_EQ(m.opaqueIdx, (std::vector<unsigned int>{0, 65536, 1}));
    EXPECT_EQ(m.opaqueCount, 3u);
    EXPECT_TRUE(m.solidIdx16.empty());
}

TEST(MeshUploadTest, ExactlyMaxVerticesStill16Bit) {
    MeshData m = meshWith(MAX_VERTS_16BIT_INDEX, 0);
    m.opaqueIdx = {65535, 0, 1};
    packIndices16(m);
    EXPECT_TRUE(m.solid16);
    EXPECT_EQ(m.solidIdx16[0], 65535);
}

TEST(MeshUploadTest, PackingTwiceIsANoOp) {
    MeshData m = meshWith(10, 0);
    m.opaqueIdx = {1, 2, 3};
    packIndices16(m);
    packIndices16(m);
    EXPECT_EQ(m.opaqueCount, 3u);
    EXPECT_EQ(m.solidIdx16.size(), 3u);
}
