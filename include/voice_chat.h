#pragma once

// Proximity voice chat (multiplayer, web builds): the microphone goes out
// as an audio track on the peer connection (NetSession), and the other
// player's voice plays panned toward where their player stands and fading
// with distance, like Minecraft's Simple Voice Chat mod. Pure rules here,
// so they are unit-tested; the WebRTC / Web Audio side is in
// net_session.cpp.

namespace voice {

// Full volume up to FULL_VOLUME_DISTANCE blocks, then a linear fade to
// silence at RANGE blocks.
inline constexpr float FULL_VOLUME_DISTANCE = 4.0f;
inline constexpr float RANGE = 32.0f;

inline float proximityGain(float distance) {
    if (distance <= FULL_VOLUME_DISTANCE) return 1.0f;
    if (distance >= RANGE) return 0.0f;
    return 1.0f - (distance - FULL_VOLUME_DISTANCE) / (RANGE - FULL_VOLUME_DISTANCE);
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

// Peer voice loudness (RMS, 0..1) above which they count as speaking (the
// HUD shows it).
inline constexpr float SPEAKING_LEVEL = 0.02f;

} // namespace voice
