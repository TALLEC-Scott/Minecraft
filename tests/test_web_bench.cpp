#include <gtest/gtest.h>

#include "web_bench.h"

using webbench::Options;
using webbench::parseQuery;

TEST(WebBenchTest, EmptyQueryLeavesHarnessOff) {
    Options o;
    std::string err;
    EXPECT_TRUE(parseQuery("", o, err));
    EXPECT_FALSE(o.enabled);
    EXPECT_TRUE(parseQuery("?", o, err));
    EXPECT_FALSE(o.enabled);
    // Unrelated parameters don't switch it on.
    EXPECT_TRUE(parseQuery("?foo=bar&seed=7", o, err));
    EXPECT_FALSE(o.enabled);
    EXPECT_EQ(o.seed, 7u);
}

TEST(WebBenchTest, ParsesFullQuery) {
    Options o;
    std::string err;
    ASSERT_TRUE(parseQuery("?seed=42&at=-2936,100.5,-248&yaw=45&pitch=-20&bench=15&label=deep%20jungle&rd=12"
                           "&fancy=0&greedy=1&cave=off&fly=8&uncapped=1&glcount=0&mute&settle=30",
                           o, err))
        << err;
    EXPECT_TRUE(o.enabled);
    EXPECT_EQ(o.seed, 42u);
    EXPECT_TRUE(o.hasPose);
    EXPECT_FLOAT_EQ(o.eye.x, -2936.0f);
    EXPECT_FLOAT_EQ(o.eye.y, 100.5f);
    EXPECT_FLOAT_EQ(o.eye.z, -248.0f);
    EXPECT_FLOAT_EQ(o.yaw, 45.0f);
    EXPECT_FLOAT_EQ(o.pitch, -20.0f);
    EXPECT_DOUBLE_EQ(o.benchSeconds, 15.0);
    EXPECT_EQ(o.label, "deep_jungle"); // spaces would split the result line
    EXPECT_EQ(o.renderDistance, 12);
    EXPECT_EQ(o.fancyLeaves, 0);
    EXPECT_EQ(o.greedy, 1);
    EXPECT_EQ(o.caveCulling, 0);
    EXPECT_FLOAT_EQ(o.fly, 8.0f);
    EXPECT_TRUE(o.uncapped);
    EXPECT_FALSE(o.glCount);
    EXPECT_TRUE(o.mute); // bare key = on
    EXPECT_DOUBLE_EQ(o.settleTimeout, 30.0);
}

TEST(WebBenchTest, AtAloneStagesWithoutMeasuring) {
    Options o;
    std::string err;
    ASSERT_TRUE(parseQuery("at=0,90,0", o, err));
    EXPECT_TRUE(o.enabled);
    EXPECT_DOUBLE_EQ(o.benchSeconds, 0.0);
}

TEST(WebBenchTest, RejectsMalformedValues) {
    for (const char* q : {"at=1,2", "at=1,2,3,4", "seed=-1", "seed=abc", "pitch=95", "bench=-3", "rd=1",
                          "fancy=maybe", "yaw=", "label="}) {
        Options o;
        std::string err;
        EXPECT_FALSE(parseQuery(q, o, err)) << q;
        EXPECT_FALSE(err.empty()) << q;
    }
}

TEST(WebBenchTest, PercentileNearestRank) {
    std::vector<double> v{5, 1, 4, 2, 3};
    EXPECT_DOUBLE_EQ(webbench::percentile(v, 50), 3);
    EXPECT_DOUBLE_EQ(webbench::percentile(v, 100), 5);
    EXPECT_DOUBLE_EQ(webbench::percentile(v, 0), 1);
    EXPECT_DOUBLE_EQ(webbench::percentile({}, 50), 0);
    std::vector<double> h(100);
    for (int i = 0; i < 100; ++i) h[i] = i + 1;
    EXPECT_DOUBLE_EQ(webbench::percentile(h, 95), 95);
    EXPECT_DOUBLE_EQ(webbench::percentile(h, 99), 99);
}

TEST(WebBenchTest, SummaryIsOneLineWithTheKeyFields) {
    webbench::Recorder r;
    for (int i = 0; i < 10; ++i) {
        webbench::Frame f;
        f.busyMs = 4.0 + i;
        f.sec[static_cast<size_t>(webbench::Section::Terrain)] = 2.0;
        f.sec[static_cast<size_t>(webbench::Section::World)] = 1.0;
        f.meshUploads = i % 2;
        f.uploadBytes = 1000;
        f.chunkDrawCalls = 300;
        f.glDraws = 320;
        f.glCalls = 2000;
        f.glUniforms = 50;
        f.glState = 900;
        f.glBufferBytes = 1000;
        f.glTexUploads = 0;
        r.addFrame(f);
        r.addInterval(16.0 + (i == 9 ? 20.0 : 0.0));
    }
    std::string s = r.summary("plains", 1.0, 1089, "seed=42");
    EXPECT_EQ(s.find('\n'), std::string::npos);
    EXPECT_EQ(s.rfind("[webbench] label=plains frames=10 ", 0), 0u) << s;
    for (const char* key : {" avgMs=18.00", " p50=16.00", " p99=36.00", " busy=8.50", " update=1.00", " render=2.00",
                            " upload=", " drawCalls=300.00", " glDraws=320.00", " chunksRendered=", " chunksLoaded=1089",
                            " meshUploadsPerFrame=0.50", " uploadBytesPerFrame=1000", " s.terrain=2.00", " gpu=n/a",
                            " worst.busy=13.00", " seed=42"})
        EXPECT_NE(s.find(key), std::string::npos) << key << " in " << s;
}
