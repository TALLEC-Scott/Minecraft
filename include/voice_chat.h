#pragma once

// Proximity voice chat (multiplayer, web builds): the microphone goes out
// as an audio track on the peer connection (NetSession), and the other
// player's voice plays panned toward where their player stands and fading
// with distance, like Minecraft's Simple Voice Chat mod. Pure rules here,
// so they are unit-tested; the WebRTC / Web Audio side is in
// net_session.cpp.

namespace voice {

// Full volume up to FULL_VOLUME_DISTANCE blocks, then fading to silence at
// RANGE blocks. The fade is squared: hearing is logarithmic, so a linear
// fade in amplitude sounds almost unchanged until the very end, while this
// one sounds clearly quieter at 8 blocks and like a quarter at 16.
inline constexpr float FULL_VOLUME_DISTANCE = 2.0f;
inline constexpr float RANGE = 32.0f;

inline float proximityGain(float distance) {
    if (distance <= FULL_VOLUME_DISTANCE) return 1.0f;
    if (distance >= RANGE) return 0.0f;
    const float left = (RANGE - distance) / (RANGE - FULL_VOLUME_DISTANCE);
    return left * left;
}

// Push to talk (hold the voice key), always on, or no microphone at all.
enum class Mode { PushToTalk, OpenMic, Off };

// Is the microphone sent this frame? Never while typing in chat (the voice
// key is a letter) or while the game isn't being played (menus, pause).
inline bool transmitting(Mode mode, bool keyHeld, bool typing, bool playing) {
    if (!playing || mode == Mode::Off) return false;
    if (mode == Mode::OpenMic) return true;
    return keyHeld && !typing;
}

// Push to talk stays open this long after the key is let go, so the end
// of the last word isn't cut off.
inline constexpr double PTT_RELEASE_SECONDS = 0.25;
inline bool pushToTalkHeld(bool keyDown, double now, double lastKeyDown) {
    return keyDown || now - lastKeyDown < PTT_RELEASE_SECONDS;
}

// Peer voice loudness (RMS, 0..1) above which they count as speaking (the
// HUD shows it).
inline constexpr float SPEAKING_LEVEL = 0.02f;

// Telling the player voice chat exists: a chat line when the other player
// connects, and a quiet HUD hint while connected and nobody is talking.
inline constexpr const char* CONNECTED_TIP = "Voice chat is on: hold V to talk. Change it in Settings or with /voice.";
inline const char* idleHint(Mode mode) {
    switch (mode) {
    case Mode::PushToTalk:
        return "Hold V to talk";
    case Mode::OpenMic:
        return "Mic on";
    default:
        return "Voice off";
    }
}

} // namespace voice
