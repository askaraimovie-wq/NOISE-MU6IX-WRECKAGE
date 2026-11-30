#pragma once
#include "wreckage_params.h"
#include <algorithm>
#include <cctype>
#include <regex>
#include <string>

namespace NoiseMu6ix {

struct ParsedSampleMeta {
    int velocityIndex = 0;
    int rrIndex       = 0;
    MicBus mic        = MicBus::Close;
    bool hasExplicitVel = false;
    bool hasExplicitRR  = false;
    bool hasExplicitMic = false;
    bool isLoopSample   = false;
    float detectedBpm   = 0.0f;
    float detectedBars  = 0.0f;
    std::string cleanInstrumentName;
};

class SampleAutoParser {
public:
    static ParsedSampleMeta parseFilename(const std::string& filenameUtf8) {
        ParsedSampleMeta meta;
        std::string stem = filenameUtf8;
        auto dot = stem.find_last_of('.');
        if (dot != std::string::npos) stem = stem.substr(0, dot);

        std::string lower = stem;
        std::transform(lower.begin(), lower.end(), lower.begin(),
                       [](unsigned char c) { return static_cast<char>(std::tolower(c)); });

        std::smatch m;
        static const std::regex velRe(R"((?:^|[\s_\-])(?:vel|v)0*([1-9][0-9]?)(?:$|[\s_\-]))");
        if (std::regex_search(lower, m, velRe)) {
            meta.velocityIndex = std::clamp(std::stoi(m[1].str()) - 1, 0, kMaxVelLayers - 1);
            meta.hasExplicitVel = true;
        }

        static const std::regex rrRe(R"((?:^|[\s_\-])(?:rr|robin|r)0*([1-9][0-9]?)(?:$|[\s_\-]))");
        if (std::regex_search(lower, m, rrRe)) {
            meta.rrIndex = std::clamp(std::stoi(m[1].str()) - 1, 0, kMaxRoundRobins - 1);
            meta.hasExplicitRR = true;
        }

        // Auto-BPM detection: e.g. "128bpm", "bpm128", "128_bpm", "96 bpm"
        static const std::regex bpmRe1(R"((?:^|[\s_\-])([5-9][0-9]|1[0-9]{2}|2[0-4][0-9])[\s_\-]?bpm(?:$|[\s_\-]))");
        static const std::regex bpmRe2(R"((?:^|[\s_\-])bpm[\s_\-]?([5-9][0-9]|1[0-9]{2}|2[0-4][0-9])(?:$|[\s_\-]))");
        if (std::regex_search(lower, m, bpmRe1) || std::regex_search(lower, m, bpmRe2)) {
            meta.detectedBpm = static_cast<float>(std::clamp(std::stoi(m[1].str()), 40, 260));
            meta.isLoopSample = true;
        }

        // Auto-Bar detection: e.g. "1bar", "2bars", "4_bar", "8bar"
        static const std::regex barRe(R"((?:^|[\s_\-])(1|2|4|8)[\s_\-]?bars?(?:$|[\s_\-]))");
        if (std::regex_search(lower, m, barRe)) {
            meta.detectedBars = static_cast<float>(std::stoi(m[1].str()));
            meta.isLoopSample = true;
        }
        static const std::regex loopWordRe(R"((?:^|[\s_\-])(?:loop|lp|groove|rhythm)(?:$|[\s_\-]))");
        if (std::regex_search(lower, m, loopWordRe)) {
            meta.isLoopSample = true;
        }

        auto hasToken = [&](const std::regex& re) { return std::regex_search(lower, re); };
        if (hasToken(std::regex(R"((?:^|[\s_\-])(?:room|rm)(?:$|[\s_\-]))"))) {
            meta.mic = MicBus::Room; meta.hasExplicitMic = true;
        } else if (hasToken(std::regex(R"((?:^|[\s_\-])(?:hall|far|amb|ambient)(?:$|[\s_\-]))"))) {
            meta.mic = MicBus::Hall; meta.hasExplicitMic = true;
        } else if (hasToken(std::regex(R"((?:^|[\s_\-])(?:lfe|sub)(?:$|[\s_\-]))"))) {
            meta.mic = MicBus::Sub; meta.hasExplicitMic = true;
        } else if (hasToken(std::regex(R"((?:^|[\s_\-])(?:close|cls|dry|spot)(?:$|[\s_\-]))"))) {
            meta.mic = MicBus::Close; meta.hasExplicitMic = true;
        }

        std::string clean = stem;
        if (clean.size() > 16) clean = clean.substr(0, 16);
        meta.cleanInstrumentName = clean;
        return meta;
    }
};

} // namespace NoiseMu6ix
