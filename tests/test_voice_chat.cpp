// Proximity voice rules (voice_chat.h): the distance fade and when the
// microphone is sent.

#include <gtest/gtest.h>

#include <string>

#include "voice_chat.h"

TEST(VoiceChat, FullVolumeUpCloseSilentOutOfRange) {
    EXPECT_FLOAT_EQ(voice::proximityGain(0.0f), 1.0f);
    EXPECT_FLOAT_EQ(voice::proximityGain(voice::FULL_VOLUME_DISTANCE), 1.0f);
    EXPECT_FLOAT_EQ(voice::proximityGain(voice::RANGE), 0.0f);
    EXPECT_FLOAT_EQ(voice::proximityGain(1000.0f), 0.0f);
    // Squared: halfway through the fade is a quarter of the amplitude (-12 dB).
    EXPECT_NEAR(voice::proximityGain((voice::FULL_VOLUME_DISTANCE + voice::RANGE) / 2.0f), 0.25f, 1e-5f);
}

TEST(VoiceChat, FadeIsAudibleAtShortRange) {
    EXPECT_LT(voice::proximityGain(8.0f), 0.7f) << "clearly quieter 8 blocks away (< -3 dB)";
    EXPECT_LT(voice::proximityGain(16.0f), 0.3f) << "about a quarter at 16 (< -10 dB)";
    EXPECT_GT(voice::proximityGain(24.0f), 0.0f) << "still faintly there at 24";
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

TEST(VoiceChat, PushToTalkKeepsTheEndOfTheLastWord) {
    EXPECT_TRUE(voice::pushToTalkHeld(true, 10.0, 10.0));
    EXPECT_TRUE(voice::pushToTalkHeld(false, 10.1, 10.0)) << "just let go: still open";
    EXPECT_FALSE(voice::pushToTalkHeld(false, 10.0 + voice::PTT_RELEASE_SECONDS + 0.01, 10.0));
    EXPECT_FALSE(voice::pushToTalkHeld(false, 5.0, -1.0e9)) << "never pressed";
}

TEST(VoiceChat, TellsThePlayerHowToTalk) {
    EXPECT_STREQ(voice::idleHint(voice::Mode::PushToTalk), "Hold V to talk");
    EXPECT_STREQ(voice::idleHint(voice::Mode::OpenMic), "Mic on");
    EXPECT_STREQ(voice::idleHint(voice::Mode::Off), "Voice off");
    EXPECT_NE(std::string(voice::CONNECTED_TIP).find("hold V"), std::string::npos);
}
