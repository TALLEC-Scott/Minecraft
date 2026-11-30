#include "web_bench.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <numeric>
#include <sstream>

namespace webbench {

namespace {

std::string urlDecode(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        char c = s[i];
        if (c == '+') {
            out += ' ';
        } else if (c == '%' && i + 2 < s.size() && std::isxdigit(static_cast<unsigned char>(s[i + 1])) &&
                   std::isxdigit(static_cast<unsigned char>(s[i + 2]))) {
            out += static_cast<char>(std::strtol(s.substr(i + 1, 2).c_str(), nullptr, 16));
            i += 2;
        } else {
            out += c;
        }
    }
    return out;
}

bool toDouble(const std::string& s, double& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    out = std::strtod(s.c_str(), &end);
    return end == s.c_str() + s.size() && std::isfinite(out);
}

bool toLong(const std::string& s, long long& out) {
    if (s.empty()) return false;
    char* end = nullptr;
    out = std::strtoll(s.c_str(), &end, 10);
    return end == s.c_str() + s.size();
}

bool toFlag(const std::string& s, int& out) {
    if (s == "0" || s == "false" || s == "off") out = 0;
    else if (s.empty() || s == "1" || s == "true" || s == "on") out = 1;
    else return false;
    return true;
}

double mean(const std::vector<double>& v) {
    return v.empty() ? 0.0 : std::accumulate(v.begin(), v.end(), 0.0) / static_cast<double>(v.size());
}

} // namespace

bool parseQuery(const std::string& query, Options& out, std::string& error) {
    std::string q = query;
    if (!q.empty() && q[0] == '?') q.erase(0, 1);
    size_t pos = 0;
    while (pos <= q.size()) {
        size_t amp = q.find('&', pos);
        if (amp == std::string::npos) amp = q.size();
        std::string pair = q.substr(pos, amp - pos);
        pos = amp + 1;
        if (pair.empty()) continue;
        size_t eq = pair.find('=');
        std::string key = urlDecode(pair.substr(0, eq));
        std::string val = eq == std::string::npos ? "" : urlDecode(pair.substr(eq + 1));
        auto bad = [&] {
            error = "bad value for '" + key + "': '" + val + "'";
            return false;
        };
        double d = 0;
        long long n = 0;
        int flag = 0;
        if (key == "seed") {
            if (!toLong(val, n) || n < 0 || n > 0xFFFFFFFFLL) return bad();
            out.seed = static_cast<unsigned int>(n);
        } else if (key == "at") {
            float x = 0, y = 0, z = 0;
            char tail = 0;
            if (std::sscanf(val.c_str(), "%f,%f,%f%c", &x, &y, &z, &tail) != 3) return bad();
            out.eye = {x, y, z};
            out.hasPose = true;
            out.enabled = true;
        } else if (key == "yaw") {
            if (!toDouble(val, d)) return bad();
            out.yaw = static_cast<float>(d);
        } else if (key == "pitch") {
            if (!toDouble(val, d) || d < -90 || d > 90) return bad();
            out.pitch = static_cast<float>(d);
        } else if (key == "bench") {
            if (!toDouble(val, d) || d < 0 || d > 3600) return bad();
            out.benchSeconds = d;
            out.enabled = true;
        } else if (key == "label") {
            if (val.empty()) return bad();
            // Keep the result line one whitespace-free token per field.
            for (char& c : val)
                if (c == ' ' || c == '\t') c = '_';
            out.label = val;
        } else if (key == "rd") {
            if (!toLong(val, n) || n < 2 || n > 64) return bad();
            out.renderDistance = static_cast<int>(n);
        } else if (key == "fancy") {
            if (!toFlag(val, flag)) return bad();
            out.fancyLeaves = flag;
        } else if (key == "greedy") {
            if (!toFlag(val, flag)) return bad();
            out.greedy = flag;
        } else if (key == "cave") {
            if (!toFlag(val, flag)) return bad();
            out.caveCulling = flag;
        } else if (key == "fly") {
            if (!toDouble(val, d) || d < 0 || d > 1000) return bad();
            out.fly = static_cast<float>(d);
        } else if (key == "uncapped") {
            if (!toFlag(val, flag)) return bad();
            out.uncapped = flag != 0;
        } else if (key == "glcount") {
            if (!toFlag(val, flag)) return bad();
            out.glCount = flag != 0;
        } else if (key == "mute") {
            if (!toFlag(val, flag)) return bad();
            out.mute = flag != 0;
        } else if (key == "uploads") {
            if (val != "legacy" && val != "smooth") return bad();
            out.legacyUploads = val == "legacy" ? 1 : 0;
        } else if (key == "settle") {
            if (!toDouble(val, d) || d < 0 || d > 3600) return bad();
            out.settleTimeout = d;
        }
    }
    return true;
}

const char* sectionName(Section s) {
    switch (s) {
    case Section::Pre: return "pre";
    case Section::Player: return "player";
    case Section::World: return "world";
    case Section::Sky: return "sky";
    case Section::Terrain: return "terrain";
    case Section::Entities: return "entities";
    case Section::Clouds: return "clouds";
    case Section::Effects: return "effects";
    case Section::Hand: return "hand";
    case Section::Ui: return "ui";
    case Section::Swap: return "swap";
    case Section::Count: break;
    }
    return "?";
}

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    double rank = std::ceil(p / 100.0 * static_cast<double>(v.size()));
    size_t i = rank < 1 ? 0 : static_cast<size_t>(rank) - 1;
    return v[std::min(i, v.size() - 1)];
}

std::string Recorder::summary(const std::string& label, double seconds, int chunksLoaded,
                              const std::string& extra) const {
    auto col = [&](auto get) {
        std::vector<double> v;
        v.reserve(frames.size());
        for (const Frame& f : frames) v.push_back(static_cast<double>(get(f)));
        return v;
    };
    std::ostringstream o;
    o.setf(std::ios::fixed);
    o.precision(2);
    auto avg = [&](auto get) { return mean(col(get)); };

    std::vector<double> busy = col([](const Frame& f) { return f.busyMs; });
    double avgInterval = mean(intervals);
    o << "[webbench] label=" << label << " frames=" << frames.size() << " seconds=" << seconds
      << " fps=" << (avgInterval > 0 ? 1000.0 / avgInterval : 0.0);
    o << " avgMs=" << avgInterval << " p50=" << percentile(intervals, 50) << " p95=" << percentile(intervals, 95)
      << " p99=" << percentile(intervals, 99) << " maxMs=" << percentile(intervals, 100);
    o << " busy=" << mean(busy) << " busyP50=" << percentile(busy, 50) << " busyP95=" << percentile(busy, 95)
      << " busyP99=" << percentile(busy, 99) << " busyMax=" << percentile(busy, 100);
    auto secAvg = [&](Section s) { return avg([s](const Frame& f) { return f.sec[static_cast<size_t>(s)]; }); };
    double render = secAvg(Section::Sky) + secAvg(Section::Terrain) + secAvg(Section::Entities) +
                    secAvg(Section::Clouds) + secAvg(Section::Effects) + secAvg(Section::Hand) + secAvg(Section::Ui);
    o << " update=" << secAvg(Section::World) << " render=" << render
      << " upload=" << avg([](const Frame& f) { return f.uploadMs; })
      << " syncMesh=" << avg([](const Frame& f) { return f.syncMeshMs; });
    if (gpuMs.empty())
        o << " gpu=n/a";
    else
        o << " gpu=" << mean(gpuMs) << " gpuP95=" << percentile(gpuMs, 95);
    o << " drawCalls=" << avg([](const Frame& f) { return f.chunkDrawCalls; });
    bool counted = !frames.empty() && frames.front().glCalls >= 0;
    if (counted) {
        o << " glDraws=" << avg([](const Frame& f) { return f.glDraws; })
          << " glCalls=" << avg([](const Frame& f) { return f.glCalls; })
          << " glUniforms=" << avg([](const Frame& f) { return f.glUniforms; })
          << " glState=" << avg([](const Frame& f) { return f.glState; });
    }
    o.precision(0);
    o << " tris=" << avg([](const Frame& f) { return f.tris; })
      << " chunksRendered=" << avg([](const Frame& f) { return f.chunksRendered; })
      << " chunksLoaded=" << chunksLoaded;
    o.precision(2);
    o << " meshUploadsPerFrame=" << avg([](const Frame& f) { return f.meshUploads; });
    o.precision(0);
    o << " uploadBytesPerFrame=" << avg([](const Frame& f) { return f.uploadBytes; });
    if (counted) o << " glBufferBytesPerFrame=" << avg([](const Frame& f) { return f.glBufferBytes; });
    o.precision(2);
    if (counted) o << " glTexUploadsPerFrame=" << avg([](const Frame& f) { return f.glTexUploads; });
    o << " syncMeshPerFrame=" << avg([](const Frame& f) { return f.syncMeshBuilds; })
      << " integratedPerFrame=" << avg([](const Frame& f) { return f.chunksIntegrated; })
      << " meshQueuedPerFrame=" << avg([](const Frame& f) { return f.meshQueued; })
      << " deferredPerFrame=" << avg([](const Frame& f) { return f.uploadsDeferred; });
    o.precision(0);
    o << " maxUploadBytes=" << percentile(col([](const Frame& f) { return f.uploadBytes; }), 100)
      << " backlogBytes=" << avg([](const Frame& f) { return f.backlogBytes; })
      << " maxBacklogBytes=" << percentile(col([](const Frame& f) { return f.backlogBytes; }), 100)
      << " budgetBytes=" << avg([](const Frame& f) { return f.budgetBytes; });
    o.precision(2);
    // Main-thread ms per frame by section (they add up to `busy`), then the
    // nested zones inside them.
    for (int i = 0; i < SECTION_COUNT; ++i) o << " s." << sectionName(static_cast<Section>(i)) << "=" << secAvg(static_cast<Section>(i));
    o << " z.chunkUpdate=" << avg([](const Frame& f) { return f.chunkUpdateMs; })
      << " z.drain=" << avg([](const Frame& f) { return f.drainMs; })
      << " z.cull=" << avg([](const Frame& f) { return f.cullMs; })
      << " z.opaque=" << avg([](const Frame& f) { return f.opaqueMs; })
      << " z.torches=" << avg([](const Frame& f) { return f.torchMs; })
      << " z.liquid=" << avg([](const Frame& f) { return f.liquidMs; })
      << " z.upload=" << avg([](const Frame& f) { return f.uploadMs; })
      << " z.syncMesh=" << avg([](const Frame& f) { return f.syncMeshMs; });
    // Worst frame's breakdown, to see what a spike is made of.
    if (!frames.empty()) {
        auto worst = std::max_element(frames.begin(), frames.end(),
                                      [](const Frame& a, const Frame& b) { return a.busyMs < b.busyMs; });
        o << " worst.busy=" << worst->busyMs;
        for (int i = 0; i < SECTION_COUNT; ++i)
            if (worst->sec[static_cast<size_t>(i)] >= 0.5)
                o << " worst." << sectionName(static_cast<Section>(i)) << "=" << worst->sec[static_cast<size_t>(i)];
        o << " worst.upload=" << worst->uploadMs << " worst.uploads=" << worst->meshUploads
          << " worst.syncMesh=" << worst->syncMeshMs << " worst.drain=" << worst->drainMs;
    }
    if (!extra.empty()) o << " " << extra;
    return o.str();
}

} // namespace webbench
