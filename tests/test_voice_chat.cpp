// Proximity voice rules (voice_chat.h): the distance fade and when the
// microphone is sent.

#include <gtest/gtest.h>

#include "voice_chat.h"

TEST(VoiceChat, FullVolumeUpCloseSilentOutOfRange) {
    EXPECT_FLOAT_EQ(voice::proximityGain(0.0f), 1.0f);
    EXPECT_FLOAT_EQ(voice::proximityGain(voice::FULL_VOLUME_DISTANCE), 1.0f);
    EXPECT_FLOAT_EQ(voice::proximityGain(voice::RANGE), 0.0f);
    EXPECT_FLOAT_EQ(voice::proximityGain(1000.0f), 0.0f);
    EXPECT_NEAR(voice::proximityGain((voice::FULL_VOLUME_DISTANCE + voice::RANGE) / 2.0f), 0.5f, 1e-5f);
}

TEST(VoiceChat, FadesSteadilyWithDistance) {
    float prev = 2.0f;
    for (float d = 0.0f; d <= voice::RANGE + 4.0f; d += 0.5f) {
        const float g = voice::proximityGain(d);
        EXPECT_LE(g, prev) << "never louder farther away (" << d << ")";
        EXPECT_GE(g, 0.0f);
        prev = g;
    }
}

TEST(VoiceChat, PushToTalkSendsOnlyWhileHeld) {
    using voice::Mode;
    EXPECT_TRUE(voice::transmitting(Mode::PushToTalk, true, false, true));
    EXPECT_FALSE(voice::transmitting(Mode::PushToTalk, false, false, true));
    EXPECT_FALSE(voice::transmitting(Mode::PushToTalk, true, true, true)) << "typing a V in chat";
    EXPECT_FALSE(voice::transmitting(Mode::PushToTalk, true, false, false)) << "paused / in a menu";
}

TEST(VoiceChat, OpenMicAndOff) {
    using voice::Mode;
    EXPECT_TRUE(voice::transmitting(Mode::OpenMic, false, false, true));
    EXPECT_TRUE(voice::transmitting(Mode::OpenMic, false, true, true)) << "open mic stays on while typing";
    EXPECT_FALSE(voice::transmitting(Mode::OpenMic, false, false, false)) << "but not while paused";
    EXPECT_FALSE(voice::transmitting(Mode::Off, true, false, true));
}
