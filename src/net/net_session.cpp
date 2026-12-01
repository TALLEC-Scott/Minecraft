#include "net/net_session.h"

#include <algorithm>
#include <cstring>
#include <random>

#include "collision.h"
#include "item.h"
#include "net/net_protocol.h"
#include "player.h"
#include "voice_chat.h"
#include "world.h"

#ifdef __EMSCRIPTEN__
#include <emscripten.h>
#include <emscripten/html5.h>
#endif

namespace {

constexpr double BROADCAST_INTERVAL = 0.1; // 10 Hz
constexpr double REMOTE_TIMEOUT = 10.0;    // drop silent peers after 10s

#ifdef __EMSCRIPTEN__
uint32_t genPeerId() {
    static std::mt19937 rng(std::random_device{}());
    std::uniform_int_distribution<uint32_t> dist(1u, 0xFFFFFFFEu);
    return dist(rng);
}
#endif

} // namespace

#ifdef __EMSCRIPTEN__
// ---------------------------------------------------------------------------
// Emscripten/WebRTC glue. We keep an array of RTCPeerConnection objects in
// JS and reference them from C++ by integer handle. Inbound binary messages
// are pushed into a JS queue; poll() drains it.
// ---------------------------------------------------------------------------
// clang-format off
EM_JS(void, netjs_init_globals, (), {
    if (typeof Module !== "object") return;
    if (Module._netState) return;
    Module._netState = {peers : [], nextId : 0};
    Module._netInbox = [];
});

// Proximity voice (voice_chat.h). Every peer connection carries one audio
// transceiver set up before the offer / answer, so the microphone can be
// plugged in later with replaceTrack and no renegotiation. The peer's voice
// plays through a PannerNode (direction) and a GainNode (distance, set from
// C++ each frame); a muted <audio> element also holds the stream, which
// Chrome needs before Web Audio gets a remote WebRTC stream's samples.
EM_JS(void, netjs_voice_install, (), {
    if (Module._voice) return;
    var v = {ctx : null, mic : null, asking : false, blocked : false, transmit : false,
             src : null, panner : null, gain : null, analyser : null, el : null, buf : null};
    Module._voice = v;
    v.ensureCtx = function() {
        if (!v.ctx) {
            var AC = window.AudioContext || window.webkitAudioContext;
            if (!AC) return null;
            v.ctx = new AC();
        }
        if (v.ctx.state === "suspended") v.ctx.resume();
        return v.ctx;
    };
    /* Opus for voice: 64 kbps (browsers default to ~32), mono, in-band FEC
       for lost packets, no DTX (it clips the starts of words). Applied to
       our own offer / answer: it tells the other side how to send to us,
       and both sides do it. */
    v.tuneSdp = function(desc) {
        if (!desc || !desc.sdp) return desc;
        var m = desc.sdp.match(new RegExp("a=rtpmap:([0-9]+) opus/48000", "i")); /* no backslashes: EM_JS + minifier eat them */
        if (!m) return desc;
        var pt = m[1], want = {maxaveragebitrate : "64000", useinbandfec : "1", usedtx : "0", stereo : "0"};
        var re = new RegExp("a=fmtp:" + pt + " ([^\r\n]*)");
        var sdp = desc.sdp;
        if (re.test(sdp)) {
            sdp = sdp.replace(re, function(all, params) {
                var kv = {};
                params.split(";").forEach(function(p) { var i = p.indexOf("="); if (i > 0) kv[p.slice(0, i).trim()] = p.slice(i + 1).trim(); });
                for (var k in want) kv[k] = want[k];
                return "a=fmtp:" + pt + " " + Object.keys(kv).map(function(k) { return k + "=" + kv[k]; }).join(";");
            });
        } else {
            sdp = sdp.replace(m[0], m[0] + "\r\na=fmtp:" + pt + " " + Object.keys(want).map(function(k) { return k + "=" + want[k]; }).join(";"));
        }
        return {type : desc.type, sdp : sdp};
    };
    v.attachMic = function(rec) {
        if (!v.mic || !rec || !rec.voiceTx) return;
        try { rec.voiceTx.sender.replaceTrack(v.mic); } catch (e) { console.warn("voice: replaceTrack", e); }
    };
    v.onPeer = function(pc, rec, isHost) {
        rec.voiceTx = null;
        if (isHost) {
            try { rec.voiceTx = pc.addTransceiver("audio", {direction : "sendrecv"}); } catch (e) { console.warn("voice", e); }
            v.attachMic(rec);
        }
        pc.ontrack = function(ev) {
            if (!ev.track || ev.track.kind !== "audio") return;
            v.play(ev.streams && ev.streams[0] ? ev.streams[0] : new MediaStream([ev.track]));
        };
    };
    v.onAnswer = function(pc, rec) {
        pc.getTransceivers().forEach(function(t) {
            if (t.receiver && t.receiver.track && t.receiver.track.kind === "audio") {
                t.direction = "sendrecv";
                rec.voiceTx = t;
            }
        });
        v.attachMic(rec);
    };
    v.play = function(stream) {
        var ctx = v.ensureCtx();
        if (!ctx) return;
        if (!v.el) { v.el = new Audio(); v.el.muted = true; }
        v.el.srcObject = stream;
        v.el.play().catch(function() {});
        if (v.src) { try { v.src.disconnect(); } catch (e) {} }
        if (!v.panner) {
            v.panner = ctx.createPanner();
            v.panner.panningModel = "equalpower"; /* HRTF colours voices (muffled / hollow) */
            v.panner.distanceModel = "linear";
            v.panner.rolloffFactor = 0; /* distance fade is the gain node's */
            v.gain = ctx.createGain();
            v.gain.gain.value = 0;
            v.analyser = ctx.createAnalyser();
            v.analyser.fftSize = 512;
            v.buf = new Float32Array(v.analyser.fftSize);
            v.panner.connect(v.gain);
            v.gain.connect(ctx.destination);
        }
        v.src = ctx.createMediaStreamSource(stream);
        v.src.connect(v.analyser);
        v.src.connect(v.panner);
    };
    v.requestMic = function() {
        if (v.mic || v.asking || v.blocked) return;
        if (!navigator.mediaDevices || !navigator.mediaDevices.getUserMedia) { v.blocked = true; return; }
        v.asking = true;
        navigator.mediaDevices
            .getUserMedia({audio : {echoCancellation : true, noiseSuppression : true, autoGainControl : true}, video : false})
            .then(function(stream) {
                v.asking = false;
                v.mic = stream.getAudioTracks()[0];
                v.mic.enabled = v.transmit;
                var s = Module._netState;
                if (s) s.peers.forEach(function(rec) { if (rec) v.attachMic(rec); });
            })
            .catch(function(e) {
                v.asking = false;
                v.blocked = true;
                console.warn("voice: microphone unavailable", e);
            });
    };
});

EM_JS(void, netjs_voice_set_transmit, (int on), {
    var v = Module._voice;
    if (!v) return;
    v.transmit = !!on;
    if (on) {
        v.ensureCtx(); /* inside the key press's user activation */
        v.requestMic();
    }
    if (v.mic) v.mic.enabled = v.transmit;
});

EM_JS(void, netjs_voice_update, (float lx, float ly, float lz, float fx, float fy, float fz, float ux, float uy,
                                 float uz, float rx, float ry, float rz, float gain), {
    var v = Module._voice;
    if (!v || !v.ctx || !v.panner) return;
    if (v.ctx.state === "suspended") v.ctx.resume(); /* succeeds after any key press / click */
    var L = v.ctx.listener, t = v.ctx.currentTime, P = v.panner;
    if (L.positionX) {
        L.positionX.setValueAtTime(lx, t); L.positionY.setValueAtTime(ly, t); L.positionZ.setValueAtTime(lz, t);
        L.forwardX.setValueAtTime(fx, t); L.forwardY.setValueAtTime(fy, t); L.forwardZ.setValueAtTime(fz, t);
        L.upX.setValueAtTime(ux, t); L.upY.setValueAtTime(uy, t); L.upZ.setValueAtTime(uz, t);
    } else {
        L.setPosition(lx, ly, lz);
        L.setOrientation(fx, fy, fz, ux, uy, uz);
    }
    if (P.positionX) {
        P.positionX.setValueAtTime(rx, t); P.positionY.setValueAtTime(ry, t); P.positionZ.setValueAtTime(rz, t);
    } else {
        P.setPosition(rx, ry, rz);
    }
    v.gain.gain.setTargetAtTime(gain, t, 0.05);
});

EM_JS(double, netjs_voice_level, (), {
    var v = Module._voice;
    if (!v || !v.analyser) return 0;
    v.analyser.getFloatTimeDomainData(v.buf);
    var sum = 0;
    for (var i = 0; i < v.buf.length; i++) sum += v.buf[i] * v.buf[i];
    return Math.sqrt(sum / v.buf.length);
});

/* 0 no microphone yet, 1 asking for it, 2 live, 3 blocked / unavailable */
EM_JS(int, netjs_voice_mic_state, (), {
    var v = Module._voice;
    if (!v) return 0;
    return v.mic ? 2 : v.asking ? 1 : v.blocked ? 3 : 0;
});

/* Releases the microphone (the browser's recording indicator goes off). */
EM_JS(void, netjs_voice_stop, (), {
    var v = Module._voice;
    if (!v) return;
    if (v.mic) { try { v.mic.stop(); } catch (e) {} }
    v.mic = null;
    v.transmit = false;
    if (v.gain) v.gain.gain.value = 0;
});

EM_JS(int, netjs_create_host, (), {
    if (!Module._netState) Module._netState = {peers : [], nextId : 0};
    var s = Module._netState;
    var id = s.nextId++;
    var pc = new RTCPeerConnection({iceServers : [ {urls : "stun:stun.l.google.com:19302"} ]});
    var ch = pc.createDataChannel("game", {ordered : true});
    var rec = {pc : pc, ch : ch, role : "host", offerSdp : "", answerSdp : "", ready : false};
    if (Module._voice) Module._voice.onPeer(pc, rec, true);
    ch.binaryType = "arraybuffer";
    ch.onopen = function() {
        rec.ready = true;
    };
    ch.onclose = function() {
        rec.ready = false;
    };
    ch.onmessage = function(ev) {
        if (!Module._netInbox) Module._netInbox = [];
        var data = ev.data;
        if (data instanceof ArrayBuffer) {
            Module._netInbox.push(new Uint8Array(data));
        } else if (ArrayBuffer.isView(data)) {
            Module._netInbox.push(new Uint8Array(data.buffer.slice(0)));
        }
    };
    pc.onicegatheringstatechange = function() {
        if (pc.iceGatheringState === "complete" && pc.localDescription) {
            rec.offerSdp = JSON.stringify(pc.localDescription);
        }
    };
    pc.createOffer().then(function(offer) { return pc.setLocalDescription(Module._voice ? Module._voice.tuneSdp(offer) : offer); });
    s.peers[id] = rec;
    return id;
});

EM_JS(int, netjs_create_client, (const char* offerJson), {
    if (!Module._netState) Module._netState = {peers : [], nextId : 0};
    var s = Module._netState;
    var id = s.nextId++;
    var pc = new RTCPeerConnection({iceServers : [ {urls : "stun:stun.l.google.com:19302"} ]});
    var rec = {pc : pc, ch : null, role : "client", offerSdp : "", answerSdp : "", ready : false};
    if (Module._voice) Module._voice.onPeer(pc, rec, false);
    pc.ondatachannel = function(ev) {
        var ch = ev.channel;
        ch.binaryType = "arraybuffer";
        rec.ch = ch;
        ch.onopen = function() {
            rec.ready = true;
        };
        ch.onclose = function() {
            rec.ready = false;
        };
        ch.onmessage = function(mev) {
            if (!Module._netInbox) Module._netInbox = [];
            var data = mev.data;
            if (data instanceof ArrayBuffer) {
                Module._netInbox.push(new Uint8Array(data));
            } else if (ArrayBuffer.isView(data)) {
                Module._netInbox.push(new Uint8Array(data.buffer.slice(0)));
            }
        };
    };
    pc.onicegatheringstatechange = function() {
        if (pc.iceGatheringState === "complete" && pc.localDescription) {
            rec.answerSdp = JSON.stringify(pc.localDescription);
        }
    };
    var offerStr = UTF8ToString(offerJson);
    var offer;
    try {
        offer = JSON.parse(offerStr);
    } catch (e) {
        console.error("offer parse", e);
        return id;
    }
    pc.setRemoteDescription(offer).then(function() {
        if (Module._voice) Module._voice.onAnswer(pc, rec);
        return pc.createAnswer();
    }).then(function(answer) {
        return pc.setLocalDescription(Module._voice ? Module._voice.tuneSdp(answer) : answer);
    });
    s.peers[id] = rec;
    return id;
});

EM_JS(const char*, netjs_get_local_sdp, (int handle), {
    var s = Module._netState;
    if (!s) return 0;
    var rec = s.peers[handle];
    if (!rec) return 0;
    var str = (rec.role === "host") ? rec.offerSdp : rec.answerSdp;
    if (!str) return 0;
    var lengthBytes = lengthBytesUTF8(str) + 1;
    var ptr = _malloc(lengthBytes);
    stringToUTF8(str, ptr, lengthBytes);
    return ptr;
});

EM_JS(void, netjs_accept_answer, (int handle, const char* answerJson), {
    var s = Module._netState;
    if (!s) return;
    var rec = s.peers[handle];
    if (!rec) return;
    var str = UTF8ToString(answerJson);
    var ans;
    try {
        ans = JSON.parse(str);
    } catch (e) {
        console.error("answer parse", e);
        return;
    }
    rec.pc.setRemoteDescription(ans);
});

EM_JS(int, netjs_is_ready, (int handle), {
    var s = Module._netState;
    if (!s) return 0;
    var rec = s.peers[handle];
    if (!rec) return 0;
    return rec.ready ? 1 : 0;
});

EM_JS(void, netjs_send, (int handle, const void* ptr, int len), {
    var s = Module._netState;
    if (!s) return;
    var rec = s.peers[handle];
    if (!rec || !rec.ch || !rec.ready) return;
    var view = HEAPU8.subarray(ptr, ptr + len);
    // Copy into a detached buffer — the WASM heap may move out from under
    // the datachannel send if memory growth resizes HEAPU8 mid-call.
    var copy = new Uint8Array(len);
    copy.set(view);
    try {
        rec.ch.send(copy.buffer);
    } catch (e) { /* channel closed */
    }
});

EM_JS(void, netjs_close, (int handle), {
    var s = Module._netState;
    if (!s) return;
    var rec = s.peers[handle];
    if (!rec) return;
    try {
        if (rec.ch) rec.ch.close();
    } catch (e) {
    }
    try {
        rec.pc.close();
    } catch (e) {
    }
    s.peers[handle] = null;
});

EM_JS(int, netjs_inbox_size, (), { return (Module._netInbox ? Module._netInbox.length : 0); });

// Pops the next inbox message into HEAPU8 at `ptr`. Returns the number of
// bytes written, 0 if empty, or -1 if the message doesn't fit in `cap`.
EM_JS(int, netjs_inbox_pop, (void* ptr, int cap), {
    if (!Module._netInbox || Module._netInbox.length === 0) return 0;
    var msg = Module._netInbox[0];
    if (msg.length > cap) return -1;
    HEAPU8.set(msg, ptr);
    Module._netInbox.shift();
    return msg.length;
});

// Signaling-server orchestration. Opens a WebSocket, pairs with a peer by
// room code, and drives the SDP exchange automatically so the user doesn't
// have to copy-paste anything. Produces a handle into the existing peer
// array, so netjs_is_ready / netjs_send / netjs_inbox_pop keep working
// unchanged once the data channel is up.
EM_JS(int, netjs_signaling_host, (const char* urlPtr), {
    var url = UTF8ToString(urlPtr);
    if (!Module._netState) Module._netState = {peers : [], nextId : 0};
    var s = Module._netState;
    var id = s.nextId++;
    var pc = new RTCPeerConnection({iceServers : [ {urls : "stun:stun.l.google.com:19302"} ]});
    var ch = pc.createDataChannel("game", {ordered : true});
    ch.binaryType = "arraybuffer";
    var rec = {pc : pc, ch : ch, role : "host", offerSdp : "", answerSdp : "", ready : false,
               sigCode : "", sigStatus : "connecting"};
    if (Module._voice) Module._voice.onPeer(pc, rec, true);
    ch.onopen = function() { rec.ready = true; rec.sigStatus = "connected"; };
    ch.onclose = function() { rec.ready = false; };
    ch.onmessage = function(ev) {
        if (!Module._netInbox) Module._netInbox = [];
        var data = ev.data;
        if (data instanceof ArrayBuffer) Module._netInbox.push(new Uint8Array(data));
        else if (ArrayBuffer.isView(data)) Module._netInbox.push(new Uint8Array(data.buffer.slice(0)));
    };
    var ws = new WebSocket(url);
    rec.ws = ws;
    ws.onopen = function() {
        rec.sigStatus = "requesting room";
        ws.send(JSON.stringify({type : "host"}));
    };
    ws.onerror = function() { rec.sigStatus = "signaling error"; };
    ws.onclose = function() {
        // Only surface this as an error if the data channel never opened —
        // otherwise it's the normal teardown after pairing succeeded.
        if (!rec.ready && rec.sigStatus !== "connected") rec.sigStatus = "signaling closed";
    };
    ws.onmessage = function(ev) {
        var msg; try { msg = JSON.parse(ev.data); } catch (e) { return; }
        if (msg.type === "code") {
            rec.sigCode = msg.code;
            rec.sigStatus = "waiting for peer (code " + msg.code + ")";
        } else if (msg.type === "peer-joined") {
            rec.sigStatus = "negotiating";
            pc.createOffer().then(function(offer) { return pc.setLocalDescription(Module._voice ? Module._voice.tuneSdp(offer) : offer); });
        } else if (msg.type === "answer") {
            try { pc.setRemoteDescription(msg.sdp); } catch (e) { console.warn("setRemote", e); }
        } else if (msg.type === "error") {
            rec.sigStatus = "error: " + (msg.error || "unknown");
        }
    };
    pc.onicegatheringstatechange = function() {
        if (pc.iceGatheringState === "complete" && pc.localDescription && ws.readyState === 1) {
            ws.send(JSON.stringify({type : "offer", sdp : pc.localDescription}));
        }
    };
    s.peers[id] = rec;
    return id;
});

EM_JS(int, netjs_signaling_join, (const char* urlPtr, const char* codePtr), {
    var url = UTF8ToString(urlPtr);
    var code = UTF8ToString(codePtr);
    if (!Module._netState) Module._netState = {peers : [], nextId : 0};
    var s = Module._netState;
    var id = s.nextId++;
    var pc = new RTCPeerConnection({iceServers : [ {urls : "stun:stun.l.google.com:19302"} ]});
    var rec = {pc : pc, ch : null, role : "client", offerSdp : "", answerSdp : "", ready : false,
               sigCode : code, sigStatus : "connecting"};
    if (Module._voice) Module._voice.onPeer(pc, rec, false);
    pc.ondatachannel = function(ev) {
        var ch = ev.channel;
        ch.binaryType = "arraybuffer";
        rec.ch = ch;
        ch.onopen = function() { rec.ready = true; rec.sigStatus = "connected"; };
        ch.onclose = function() { rec.ready = false; };
        ch.onmessage = function(mev) {
            if (!Module._netInbox) Module._netInbox = [];
            var data = mev.data;
            if (data instanceof ArrayBuffer) Module._netInbox.push(new Uint8Array(data));
            else if (ArrayBuffer.isView(data)) Module._netInbox.push(new Uint8Array(data.buffer.slice(0)));
        };
    };
    var ws = new WebSocket(url);
    rec.ws = ws;
    ws.onopen = function() {
        rec.sigStatus = "joining room " + code;
        ws.send(JSON.stringify({type : "join", code : code}));
    };
    ws.onerror = function() { rec.sigStatus = "signaling error"; };
    ws.onclose = function() {
        if (!rec.ready && rec.sigStatus !== "connected") rec.sigStatus = "signaling closed";
    };
    ws.onmessage = function(ev) {
        var msg; try { msg = JSON.parse(ev.data); } catch (e) { return; }
        if (msg.type === "joined") {
            rec.sigStatus = "waiting for host offer";
        } else if (msg.type === "offer") {
            rec.sigStatus = "negotiating";
            pc.setRemoteDescription(msg.sdp)
              .then(function() {
                  if (Module._voice) Module._voice.onAnswer(pc, rec);
                  return pc.createAnswer();
              })
              .then(function(answer) { return pc.setLocalDescription(Module._voice ? Module._voice.tuneSdp(answer) : answer); });
        } else if (msg.type === "error") {
            rec.sigStatus = "error: " + (msg.error || "unknown");
        }
    };
    pc.onicegatheringstatechange = function() {
        if (pc.iceGatheringState === "complete" && pc.localDescription && ws.readyState === 1) {
            ws.send(JSON.stringify({type : "answer", sdp : pc.localDescription}));
        }
    };
    s.peers[id] = rec;
    return id;
});

EM_JS(const char*, netjs_signaling_code, (int handle), {
    var s = Module._netState; if (!s) return 0;
    var rec = s.peers[handle]; if (!rec || !rec.sigCode) return 0;
    var bytes = lengthBytesUTF8(rec.sigCode) + 1;
    var ptr = _malloc(bytes);
    stringToUTF8(rec.sigCode, ptr, bytes);
    return ptr;
});

EM_JS(const char*, netjs_signaling_status, (int handle), {
    var s = Module._netState; if (!s) return 0;
    var rec = s.peers[handle]; if (!rec || !rec.sigStatus) return 0;
    var bytes = lengthBytesUTF8(rec.sigStatus) + 1;
    var ptr = _malloc(bytes);
    stringToUTF8(rec.sigStatus, ptr, bytes);
    return ptr;
});
// clang-format on
#endif // __EMSCRIPTEN__

namespace {

// Shortest-angle lerp. Yaw wraps at 360° so a naive a+(b-a)*t would
// spin the long way around when the peer crosses the seam.
float lerpAngleDeg(float a, float b, float t) {
    float d = std::fmod(b - a, 360.0f);
    if (d > 180.0f) d -= 360.0f;
    if (d < -180.0f) d += 360.0f;
    return a + d * t;
}

} // namespace

void RemotePlayer::pushSample(glm::vec3 pos, float yaw, float pitch, double now) {
    // Shift curr → prev. On the very first sample we have no history;
    // seed prev to the same values so the first interpolated frame is
    // the newcomer's exact pose rather than the zero origin.
    if (currTime == 0.0) {
        prevPos = pos;
        prevYaw = yaw;
        prevPitch = pitch;
        prevTime = now;
    } else {
        prevPos = currPos;
        prevYaw = currYaw;
        prevPitch = currPitch;
        prevTime = currTime;
    }
    currPos = pos;
    currYaw = yaw;
    currPitch = pitch;
    currTime = now;
    lastSeen = now;
}

glm::vec3 RemotePlayer::feetAt(double renderTime) const {
    return sample(renderTime).pos - glm::vec3(0.0f, PLAYER_HEIGHT, 0.0f);
}

RemotePlayer::Pose RemotePlayer::sample(double renderTime) const {
    Pose p;
    if (currTime <= prevTime) {
        // Only one distinct sample so far — return it as-is.
        p.pos = currPos;
        p.yaw = currYaw;
        p.pitch = currPitch;
        return p;
    }
    double span = currTime - prevTime;
    double t = (renderTime - prevTime) / span;
    if (t < 0.0) t = 0.0;
    if (t > 1.0) t = 1.0; // clamp; no extrapolation past curr
    float tf = static_cast<float>(t);
    p.pos = glm::mix(prevPos, currPos, tf);
    p.yaw = lerpAngleDeg(prevYaw, currYaw, tf);
    p.pitch = lerpAngleDeg(prevPitch, currPitch, tf);
    return p;
}

NetSession::NetSession() {
#ifdef __EMSCRIPTEN__
    netjs_init_globals();
    netjs_voice_install();
#endif
}

NetSession::~NetSession() {
    disconnect();
}

bool NetSession::available() const {
#ifdef __EMSCRIPTEN__
    return true;
#else
    return false;
#endif
}

bool NetSession::connected() const {
#ifdef __EMSCRIPTEN__
    if (jsHandle_ < 0) return false;
    return netjs_is_ready(jsHandle_) != 0;
#else
    return false;
#endif
}

std::string NetSession::createOffer() {
#ifdef __EMSCRIPTEN__
    // Idempotent: if we're already hosting, just return whatever the JS
    // side has gathered so far. Tearing down + recreating each frame
    // would restart ICE gathering and never settle.
    if (role_ != NetRole::Host || jsHandle_ < 0) {
        disconnect();
        role_ = NetRole::Host;
        selfPeerId_ = genPeerId();
        jsHandle_ = netjs_create_host();
    }
    return readLocalSdp();
#else
    return "WebRTC unavailable in desktop build";
#endif
}

std::string NetSession::acceptOffer(const std::string& offer) {
#ifdef __EMSCRIPTEN__
    // Idempotent: only create a new peer the first time. Later calls
    // (the menu polling while ICE gathers) just re-read the SDP.
    if (role_ != NetRole::Client || jsHandle_ < 0) {
        disconnect();
        role_ = NetRole::Client;
        selfPeerId_ = genPeerId();
        jsHandle_ = netjs_create_client(offer.c_str());
    }
    return readLocalSdp();
#else
    (void)offer;
    return "WebRTC unavailable in desktop build";
#endif
}

std::string NetSession::readLocalSdp() const {
#ifdef __EMSCRIPTEN__
    if (jsHandle_ < 0) return "";
    const char* sdp = netjs_get_local_sdp(jsHandle_);
    if (!sdp) return "";
    std::string out(sdp);
    std::free((void*)sdp);
    return out;
#else
    return "";
#endif
}

void NetSession::acceptAnswer(const std::string& answer) {
#ifdef __EMSCRIPTEN__
    if (jsHandle_ < 0 || role_ != NetRole::Host) return;
    netjs_accept_answer(jsHandle_, answer.c_str());
#else
    (void)answer;
#endif
}

void NetSession::startHostSignaling(const std::string& signalingUrl) {
#ifdef __EMSCRIPTEN__
    if (role_ == NetRole::Host && jsHandle_ >= 0) return; // idempotent
    disconnect();
    role_ = NetRole::Host;
    selfPeerId_ = genPeerId();
    jsHandle_ = netjs_signaling_host(signalingUrl.c_str());
#else
    (void)signalingUrl;
#endif
}

void NetSession::startJoinSignaling(const std::string& signalingUrl, const std::string& code) {
#ifdef __EMSCRIPTEN__
    if (role_ == NetRole::Client && jsHandle_ >= 0) return;
    disconnect();
    role_ = NetRole::Client;
    selfPeerId_ = genPeerId();
    jsHandle_ = netjs_signaling_join(signalingUrl.c_str(), code.c_str());
#else
    (void)signalingUrl;
    (void)code;
#endif
}

std::string NetSession::signalingCode() const {
#ifdef __EMSCRIPTEN__
    if (jsHandle_ < 0) return "";
    const char* p = netjs_signaling_code(jsHandle_);
    if (!p) return "";
    std::string out(p);
    std::free((void*)p);
    return out;
#else
    return "";
#endif
}

std::string NetSession::signalingStatus() const {
#ifdef __EMSCRIPTEN__
    if (jsHandle_ < 0) return "";
    const char* p = netjs_signaling_status(jsHandle_);
    if (!p) return "";
    std::string out(p);
    std::free((void*)p);
    return out;
#else
    return "";
#endif
}

void NetSession::disconnect() {
#ifdef __EMSCRIPTEN__
    if (jsHandle_ >= 0) {
        // Best-effort graceful close.
        netp::ByeMsg bye{selfPeerId_};
        std::vector<uint8_t> buf;
        netp::encodeBye(buf, bye);
        if (connected()) netjs_send(jsHandle_, buf.data(), (int)buf.size());
        netjs_close(jsHandle_);
    }
#endif
    role_ = NetRole::Off;
    jsHandle_ = -1;
    selfPeerId_ = 0;
    remotes_.clear();
#ifdef __EMSCRIPTEN__
    netjs_voice_stop();
#endif
    voiceTransmit_ = false;
    voiceGain_ = 0.0f;
}

void NetSession::voiceSetTransmit(bool on) {
    if (on == voiceTransmit_) return;
    voiceTransmit_ = on;
#ifdef __EMSCRIPTEN__
    netjs_voice_set_transmit(on ? 1 : 0);
#endif
}

void NetSession::voiceUpdate(glm::vec3 listener, glm::vec3 front, glm::vec3 up, double now) {
    if (!connected() || remotes_.empty()) {
        voiceGain_ = 0.0f;
        return;
    }
    // Their voice comes from their head, where we draw them.
    const glm::vec3 mouth = remotes_.front().sample(now - RENDER_DELAY).pos;
    voiceGain_ = voice::proximityGain(glm::distance(listener, mouth));
#ifdef __EMSCRIPTEN__
    netjs_voice_update(listener.x, listener.y, listener.z, front.x, front.y, front.z, up.x, up.y, up.z, mouth.x, mouth.y,
                       mouth.z, voiceGain_);
#else
    (void)front;
    (void)up;
#endif
}

bool NetSession::voiceRemoteSpeaking() const {
#ifdef __EMSCRIPTEN__
    return voiceGain_ > 0.0f && netjs_voice_level() > voice::SPEAKING_LEVEL;
#else
    return false;
#endif
}

NetSession::MicState NetSession::micState() const {
#ifdef __EMSCRIPTEN__
    switch (netjs_voice_mic_state()) {
    case 1:
        return MicState::Asking;
    case 2:
        return MicState::Live;
    case 3:
        return MicState::Blocked;
    default:
        return MicState::None;
    }
#else
    return MicState::None;
#endif
}

void NetSession::sendRaw(const std::vector<uint8_t>& buf) {
#ifdef __EMSCRIPTEN__
    if (jsHandle_ < 0 || !connected()) return;
    netjs_send(jsHandle_, buf.data(), (int)buf.size());
#else
    (void)buf;
#endif
}

RemotePlayer& NetSession::upsertRemote(uint32_t peerId, double now) {
    for (auto& r : remotes_) {
        if (r.peerId == peerId) {
            r.lastSeen = now;
            return r;
        }
    }
    RemotePlayer r;
    r.peerId = peerId;
    r.lastSeen = now;
    remotes_.push_back(r);
    return remotes_.back();
}

void NetSession::handleMessage(const uint8_t* data, std::size_t len, double now) {
    netp::Op op;
    if (!netp::decodeOp(data, len, op)) return;
    switch (op) {
    case netp::Op::Hello: {
        netp::HelloMsg m;
        if (!netp::decodeHello(data, len, m)) return;
        if (m.protocolVersion != netp::PROTOCOL_VERSION) {
            disconnect();
            return;
        }
        upsertRemote(m.peerId, now);
        // Reply with our own hello so the peer learns our id.
        netp::HelloMsg reply{netp::PROTOCOL_VERSION, selfPeerId_};
        std::vector<uint8_t> buf;
        netp::encodeHello(buf, reply);
        sendRaw(buf);
        // Host greets a new client with an immediate time sync so the
        // sun/clouds snap into place before the first scheduled pulse.
        if (role_ == NetRole::Host) {
            netp::TimeSyncMsg tm{syncedTime(now)};
            std::vector<uint8_t> tbuf;
            netp::encodeTimeSync(tbuf, tm);
            sendRaw(tbuf);
            lastTimeSync_ = now;
        }
        break;
    }
    case netp::Op::PlayerState: {
        netp::PlayerStateMsg m;
        if (!netp::decodePlayerState(data, len, m)) return;
        RemotePlayer& r = upsertRemote(m.peerId, now);
        r.pushSample(m.pos, m.yaw, m.pitch, now);
        r.heldItem = isValidItem(m.heldItem) ? m.heldItem : ITEM_EMPTY;
        r.dead = (m.flags & netp::PLAYER_FLAG_DEAD) != 0;
        break;
    }
    case netp::Op::PlaceIntent: {
        if (role_ != NetRole::Host || !world_) return;
        netp::PlaceIntentMsg m;
        if (!netp::decodePlaceIntent(data, len, m)) return;
        uint8_t placed = 0;
        if (world_->placeBlock(m.pos, static_cast<block_type>(m.blockType), m.state, &placed))
            notifyLocalPlace(m.pos, m.blockType, placed);
        else
            notifyLocalDestroy(m.pos); // rejected (e.g. a torch with nothing to hang on): undo the client's prediction
        break;
    }
    case netp::Op::DestroyIntent: {
        if (role_ != NetRole::Host || !world_) return;
        netp::DestroyIntentMsg m;
        if (!netp::decodeDestroyIntent(data, len, m)) return;
        world_->destroyBlock(glm::vec3(m.pos));
        notifyLocalDestroy(m.pos);
        break;
    }
    case netp::Op::PlaceApply: {
        if (role_ != NetRole::Client || !world_) return;
        netp::PlaceApplyMsg m;
        if (!netp::decodePlaceApply(data, len, m)) return;
        world_->placeBlock(m.pos, static_cast<block_type>(m.blockType), m.state);
        break;
    }
    case netp::Op::DestroyApply: {
        if (role_ != NetRole::Client || !world_) return;
        netp::DestroyApplyMsg m;
        if (!netp::decodeDestroyApply(data, len, m)) return;
        world_->destroyBlock(glm::vec3(m.pos));
        break;
    }
    case netp::Op::Bye: {
        netp::ByeMsg m;
        if (!netp::decodeBye(data, len, m)) return;
        remotes_.erase(std::remove_if(remotes_.begin(), remotes_.end(),
                                      [&](const RemotePlayer& r) { return r.peerId == m.peerId; }),
                       remotes_.end());
        break;
    }
    case netp::Op::TimeSync: {
        // Host is authoritative; ignore if we're hosting.
        if (role_ != NetRole::Client) return;
        netp::TimeSyncMsg m;
        if (!netp::decodeTimeSync(data, len, m)) return;
        // offset = hostClock - clientClock. No RTT compensation — a
        // 10-Hz sun doesn't care about sub-second skew.
        timeOffset_ = m.gameTime - now;
        break;
    }
    case netp::Op::Chat: {
        netp::ChatMsg m;
        if (!netp::decodeChat(data, len, m)) return;
        if (onChat_) onChat_(m.peerId, m.text);
        break;
    }
    case netp::Op::Hit: {
        netp::HitMsg m;
        if (!netp::decodeHit(data, len, m)) return;
        if (m.targetId == selfPeerId_ && onHit_) onHit_(m.attackerId, m.damage, m.fromPos);
        break;
    }
    }
}

void NetSession::poll(double now) {
    if (role_ == NetRole::Off) return;
#ifdef __EMSCRIPTEN__
    if (jsHandle_ < 0) return;

    // First connect tick: once the channel opens, greet the peer.
    static int lastGreetedHandle = -1;
    static bool lastReady = false;
    bool ready = connected();
    if (ready && (!lastReady || lastGreetedHandle != jsHandle_)) {
        netp::HelloMsg hello{netp::PROTOCOL_VERSION, selfPeerId_};
        std::vector<uint8_t> buf;
        netp::encodeHello(buf, hello);
        sendRaw(buf);
        lastGreetedHandle = jsHandle_;
    }
    lastReady = ready;

    // Drain inbound queue. 4 KB per message is more than enough for our
    // opcodes (largest is PlayerState at 26 bytes).
    constexpr int CAP = 4096;
    static uint8_t scratch[CAP];
    while (netjs_inbox_size() > 0) {
        int n = netjs_inbox_pop(scratch, CAP);
        if (n <= 0) break;
        handleMessage(scratch, static_cast<std::size_t>(n), now);
    }
#endif
    // Time out silent remotes.
    remotes_.erase(std::remove_if(remotes_.begin(), remotes_.end(),
                                  [now](const RemotePlayer& r) { return (now - r.lastSeen) > REMOTE_TIMEOUT; }),
                   remotes_.end());
}

void NetSession::tickBroadcast(const Player& p, double now) {
    if (role_ == NetRole::Off || !connected()) return;
    if ((now - lastBroadcast_) < BROADCAST_INTERVAL) return;
    lastBroadcast_ = now;
    netp::PlayerStateMsg m{};
    m.peerId = selfPeerId_;
    m.pos = p.getPosition();
    m.yaw = p.getYaw();
    m.pitch = p.getPitch();
    m.heldItem = p.getSelectedItem();
    m.flags = p.isDead() ? netp::PLAYER_FLAG_DEAD : 0;
    std::vector<uint8_t> buf;
    netp::encodePlayerState(buf, m);
    sendRaw(buf);

    // Host emits a clock pulse at ~1 Hz so clients can align the day/night
    // cycle. Once per second is plenty — the sun barely moves in that window
    // and clients only snap offset on receipt, never drift between syncs.
    if (role_ == NetRole::Host && (now - lastTimeSync_) > 1.0) {
        lastTimeSync_ = now;
        netp::TimeSyncMsg tm{syncedTime(now)};
        std::vector<uint8_t> tbuf;
        netp::encodeTimeSync(tbuf, tm);
        sendRaw(tbuf);
    }
}

void NetSession::notifyLocalPlace(glm::ivec3 pos, uint8_t blockType, uint8_t state) {
    if (!connected()) return;
    std::vector<uint8_t> buf;
    if (role_ == NetRole::Host) {
        netp::PlaceApplyMsg m{pos, blockType, state};
        netp::encodePlaceApply(buf, m);
    } else {
        netp::PlaceIntentMsg m{pos, blockType, state};
        netp::encodePlaceIntent(buf, m);
    }
    sendRaw(buf);
}

const RemotePlayer* NetSession::raycastRemote(glm::vec3 origin, glm::vec3 dir, float maxDist, double now,
                                              float& outDist) const {
    const RemotePlayer* best = nullptr;
    const glm::vec3 half(PVP_HALF_WIDTH, 0.0f, PVP_HALF_WIDTH);
    for (const RemotePlayer& r : remotes_) {
        if (r.dead) continue;
        glm::vec3 feet = r.feetAt(now - RENDER_DELAY);
        float t = 0.0f;
        if (rayIntersectsAABB(origin, dir, feet - half, feet + half + glm::vec3(0.0f, PVP_HEIGHT, 0.0f), maxDist, t) &&
            (!best || t < outDist)) {
            best = &r;
            outDist = t;
        }
    }
    return best;
}

bool NetSession::sendHit(uint32_t targetPeerId, float damage, glm::vec3 fromPos, double now) {
    if (!connected()) return false;
    auto it =
        std::find_if(remotes_.begin(), remotes_.end(), [&](const RemotePlayer& r) { return r.peerId == targetPeerId; });
    if (it == remotes_.end() || !pvpHitWouldLand(*it, now)) return false;
    it->lastHitLanded = now;
    it->hurtFlashUntil = now + HIT_FLASH_SECONDS;
    netp::HitMsg m{selfPeerId_, targetPeerId, std::min(damage, netp::HIT_MAX_DAMAGE), fromPos};
    std::vector<uint8_t> buf;
    netp::encodeHit(buf, m);
    sendRaw(buf);
    return true;
}

void NetSession::sendChat(const std::string& text) {
    if (!connected() || text.empty()) return;
    netp::ChatMsg m{selfPeerId_, text};
    if (m.text.size() > netp::CHAT_MAX_TEXT_LEN) m.text.resize(netp::CHAT_MAX_TEXT_LEN);
    std::vector<uint8_t> buf;
    netp::encodeChat(buf, m);
    sendRaw(buf);
}

void NetSession::notifyLocalDestroy(glm::ivec3 pos) {
    if (!connected()) return;
    std::vector<uint8_t> buf;
    if (role_ == NetRole::Host) {
        netp::DestroyApplyMsg m{pos};
        netp::encodeDestroyApply(buf, m);
    } else {
        netp::DestroyIntentMsg m{pos};
        netp::encodeDestroyIntent(buf, m);
    }
    sendRaw(buf);
}
