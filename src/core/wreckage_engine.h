#pragma once
#include "wreckage_params.h"
#include "wreckage_themes.h"
#include "wreckage_wav.h"
#include "wreckage_autoparser.h"
#include "wreckage_nm6_pack.h"
#include "wreckage_dsp.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstdlib>
#include <cstring>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

namespace NoiseMu6ix {

struct MultiMicSample {
    std::array<std::shared_ptr<AudioBuffer>, 4> mics;
    std::array<std::string, 4> sourcePathsUtf8;
    float startNorm   = 0.0f;
    float endNorm     = 1.0f;
    float fadeInNorm  = 0.0f;
    float fadeOutNorm = 0.0f;
    float normGain    = 1.0f; // Non-destructive Auto-Normalize multiplier (-1 dB target)

    bool hasMic(MicBus m) const {
        auto idx = static_cast<size_t>(m);
        return idx < 4 && mics[idx] && !mics[idx]->empty();
    }
    int realMicCount() const {
        int c = 0;
        for (int i = 0; i < 4; ++i) if (mics[i] && !mics[i]->empty()) ++c;
        return c;
    }
    std::shared_ptr<AudioBuffer> primarySource() const {
        if (hasMic(MicBus::Close)) return mics[0];
        for (int i = 1; i < 4; ++i) {
            if (mics[static_cast<size_t>(i)] && !mics[static_cast<size_t>(i)]->empty())
                return mics[static_cast<size_t>(i)];
        }
        return nullptr;
    }
};

// User's Custom 4-Phase Hybrid Zero-Collision Round Robin State (0 heap allocs!)
// N == 1 -> 0
// N == 2 -> 0, 1, 0, 1...
// N >= 3 -> Phase 0: Forward (0..N-1)
//           Phase 1: Random Bag A (Boundary-guarded: first != N-1 && last != N-1)
//           Phase 2: Reverse (N-1..0)
//           Phase 3: Random Bag B (Boundary-guarded: first != 0 && last != 0)
struct HybridRRState {
    uint8_t phase = 0; // 0..3
    uint8_t step  = 0;
    uint8_t lastN = 0;
    uint8_t bag[kMaxRoundRobins] = {0,1,2,3,4,5,6,7,8};
    int lastPlayed = -1;

    void reset() {
        phase = 0;
        step = 0;
        lastN = 0;
        lastPlayed = -1;
        for (int i = 0; i < kMaxRoundRobins; ++i) bag[i] = static_cast<uint8_t>(i);
    }

    void buildGuardedBag(int n, uint8_t forbidEdgeVal, uint32_t& rng) {
        for (int i = 0; i < n; ++i) bag[i] = static_cast<uint8_t>(i);
        // Fisher-Yates shuffle
        for (int i = n - 1; i > 0; --i) {
            rng = rng * 1664525u + 1013904223u;
            int j = static_cast<int>((rng >> 16) % static_cast<uint32_t>(i + 1));
            std::swap(bag[i], bag[j]);
        }
        // Boundary Guard: forbidEdgeVal must sit strictly in the interior (1 .. n-2)
        // so both incoming AND outgoing phase transitions NEVER repeat!
        if (n >= 3) {
            if (bag[0] == forbidEdgeVal || bag[n - 1] == forbidEdgeVal) {
                int pos = (bag[0] == forbidEdgeVal) ? 0 : (n - 1);
                rng = rng * 1664525u + 1013904223u;
                int mid = 1 + static_cast<int>((rng >> 16) % static_cast<uint32_t>(n - 2));
                std::swap(bag[pos], bag[mid]);
            }
        }
    }

    int next(int n, uint32_t& rng) {
        if (n <= 1) { lastPlayed = 0; return 0; }
        if (n == 2) {
            int pick = (lastPlayed == 0) ? 1 : 0;
            lastPlayed = pick;
            return pick;
        }
        if (n != static_cast<int>(lastN)) {
            phase = 0;
            step = 0;
            lastN = static_cast<uint8_t>(n);
        }

        if (step == 0) {
            if (phase == 1) buildGuardedBag(n, static_cast<uint8_t>(n - 1), rng);
            else if (phase == 3) buildGuardedBag(n, 0, rng);
        }

        int pick = 0;
        if (phase == 0)      pick = static_cast<int>(step);
        else if (phase == 1) pick = static_cast<int>(bag[step]);
        else if (phase == 2) pick = (n - 1) - static_cast<int>(step);
        else                 pick = static_cast<int>(bag[step]);

        // Absolute zero-repeat safety net
        if (pick == lastPlayed) pick = (pick + 1) % n;

        ++step;
        if (static_cast<int>(step) >= n) {
            step = 0;
            phase = static_cast<uint8_t>((phase + 1) & 3);
        }
        lastPlayed = pick;
        return pick;
    }
};

struct VelocityLayer {
    std::vector<MultiMicSample> rrs; // Max kMaxRoundRobins (9) per velocity layer
    HybridRRState rrState;
};

struct SlotPerfConfig {
    // Visual 3-Handle Velocity Curve + MIDI/Voice Cancel
    float velCurveMin  = 0.0f;  // 0.0 .. 0.90
    float velCurveMax  = 1.0f;  // 0.10 .. 1.0
    float velCurveBend = 0.0f;  // -1.0 (soft/log) .. +1.0 (hard/exp)
    bool  useMidiVel   = true;  // true = MIDI Velocity, false = CC# ModWheel/Expr
    int   ccNumber     = 1;     // 1 = ModWheel, 11 = Expression
    bool  voiceCancel  = false; // Cuts previous active voices of THIS slot (5ms fade)

    // Per-Key Performance Engine
    bool     perfOn           = false;
    PerfMode perfMode         = PerfMode::Flam;
    int      perfLengthIdx    = 2;     // CRESC/SWELL: 0=1/4, 1=1/2, 2=1/1, 3=2/1 | REPEAT: 0=2,1=3,2=4,3=6,4=8,5=16
    float    perfRate         = 0.50f; // 0..1 (CRESC/SWELL/FLAM/ROLL rate; REPEAT maps to 1/4..1/32)
    float    perfAmt          = 0.55f; // 0..1
    int      perfRollSource   = 0;     // 0=VELOCITY, 1=MODWHEEL, 2=EXPRESSION
    bool     perfRepeatLoop   = false;
    int      perfRepeatAccent = 1;     // 0=OFF, 1=UP, 2=DOWN, 3=FIRST, 4=LAST
    bool     perfRepeatRamp   = false; // Accent curve invert/ramp toggle

    // Humanize
    float randTime = 0.0f; // 0..1 -> 0..25 ms
    float randVel  = 0.0f; // 0..1 -> +/- 0..25%
};

struct SlotConfig {
    std::string name = "EMPTY";
    int midiNote = kBaseMidiNote;
    uint32_t keyColor = 0;
    bool hasCustomColor = false;

    float gain = 1.0f; // Linear 1.0f = 0.0 dB
    float pitchSemitones = 0.0f;
    float toneLowDb = 0.0f;
    float toneHighDb = 0.0f;
    float attackMs = 0.0f;
    float decayMs = 4000.0f;   // >= 3500 ms = FULL (no forced decay while held)
    float releaseMs = 4000.0f; // >= 3500 ms = FULL (One-Shot); < 3500 ms = DirectWave/Kontakt Note-Off Release!
    int   chokeGroup = 0;      // 0 = OFF, 1..4 = Cross-Key Choke Group

    // Per-Key Fake RR & Fake Velocity (Fake Mic stays Global)
    bool fakeRR  = false;
    bool fakeVel = false;

    // Reverse, Mute, Solo
    bool reverse = false;
    bool muted   = false;
    bool soloed  = false;

    // Per-Key Tempo-Synced Loop
    LoopMode loopMode     = LoopMode::Off;
    int      syncBarIdx   = 1; // 0=0.5, 1=1, 2=2, 3=4, 4=8 bars
    int      syncRateIdx  = 1; // 0=0.5x, 1=1x, 2=2x

    // Option #1 Vertical Velocity Stack boundaries (1..127) & Crossfade
    std::array<int, 3> velSplits{{36, 72, 104}};
    bool velXfade = false;

    float stageX = 0.0f;
    float stageY = 0.0f;

    SlotPerfConfig perf;

    int linkedSourceSlot = -1; // -1 = own samples, 0..35 = shares AudioBuffer pool (0 MB extra RAM!)
    std::array<VelocityLayer, kMaxVelLayers> velLayers;
    int fakeRRStep = 0;
    int neighborStep = 0;

    bool hasAnySample() const {
        for (int v = 0; v < kMaxVelLayers; ++v) {
            for (const auto& it : velLayers[v].rrs) {
                if (it.realMicCount() > 0) return true;
            }
        }
        return false;
    }

    int activeVelLayerCount() const {
        int lastActive = 0;
        for (int v = 0; v < kMaxVelLayers; ++v) {
            if (!velLayers[v].rrs.empty()) lastActive = v + 1;
        }
        return std::max(1, lastActive);
    }

    int rrCountInLayer(int velLayerIdx) const {
        int vl = std::clamp(velLayerIdx, 0, kMaxVelLayers - 1);
        return static_cast<int>(velLayers[vl].rrs.size());
    }
};

struct ScheduledHit {
    bool active = false;
    int slotIdx = 0;
    int midiNote = 48;
    float vel01 = 0.9f;
    int samplesRemaining = 0;
};

struct HeldPerfState {
    bool active = false;
    int slotIdx = 0;
    int midiNote = 48;
    float baseVel = 0.9f;
    int stepCount = 0;
    double samplesUntilNext = 0.0;
};

struct Voice {
    bool active = false;
    bool decaying = false;
    bool releasing = false;
    bool choking = false;
    int slotIndex = 0;
    int chokeGroup = 0;
    int velLayerIndex = 0;
    int rrIndex = 0;
    int midiNote = 0;
    bool reverse = false;
    bool isMono = false;
    bool unitPitch = true;
    LoopMode loopMode = LoopMode::Off;

    std::array<std::shared_ptr<AudioBuffer>, 4> micBufs;
    std::shared_ptr<AudioBuffer> primaryBuf;
    const float* primL = nullptr;
    const float* primR = nullptr;
    size_t primLen = 0;

    double playPos = 0.0;
    double startFrame = 0.0;
    double endFrame = 0.0;
    double fadeInFrames = 0.0;
    double fadeOutFrames = 0.0;
    double pitchRatio = 1.0;
    float  pitchSnapCents = 0.0f;
    float  pitchSnapDecay = 0.996f;
    float  velSpaceSend = 1.0f;

    // Glitch-Free BPM-Sync Loop state (BpmBeat + BpmPitch)
    int    syncNumSlices = 8;
    int    syncCurSlice = 0;
    double syncSliceLenSrc = 0.0;
    double syncSliceLenHost = 0.0;
    double syncSliceClock = 0.0;
    double syncSliceEndFrame = 0.0;
    double syncSliceFadeFrames = 660.0;
    bool   syncSliceSilent = false;
    double syncPrevPlayPos = 0.0;
    float  syncXfade = 1.0f;
    float  syncXfadeInc = 0.01f;
    double userPitchMul = 1.0;

    float baseGain = 1.0f; // velGain * slotGain * normGain * rrMicroGain * xfadeGain
    float panL = 0.70710678f, panR = 0.70710678f;
    float stageDepth = 0.0f;
    bool  stageEnabled = true;

    double envVal = 0.0;
    double attackInc = 1.0;
    double decayMul = 0.99999;
    double decayStartFrame = 1e12;
    double releaseMul = 0.9999;
    float noteOffReleaseMs = 4000.0f;
    double elapsedHostSamples = 0.0;
    float chokeFade = 1.0f;
    float chokeDec = 0.004f;

    Biquad formantL, formantR;
    Biquad rrShelfL, rrShelfR;
    Biquad velLpfL, velLpfR;
    Biquad velCrackL, velCrackR;
    Biquad velThinL, velThinR;
    bool useVelThin = false;
    Biquad stageLpfL, stageLpfR;
    Biquad toneLowL, toneLowR, toneHiL, toneHiR;
    bool useFormant = false;
    bool useRrShelf = false;
    bool useVelLpf = false;
    bool useVelCrack = false;
    bool useStageLpf = false;
    bool useToneEq = false;
    float velDrive = 0.0f;

    bool synthRoom = false;
    bool synthHall = false;
    bool synthSub  = false;
    bool hasRealRoom = false;
    bool hasRealHall = false;
    bool hasRealSub  = false;

    uint64_t age = 0;
};

struct EngineParams {
    float busGain[4]   = { 1.0f, 1.0f, 1.0f, 1.0f };
    bool  busBypass[4] = { false, true, true, true };

    bool  globalFakeMic = false;
    bool  stageOn       = true;
    bool  lockFx        = false;
    bool  globalRR      = true;
    bool  globalVelRand = false;

    float midiModWheel   = 0.85f; // CC#1 (0..1)
    float midiExpression = 1.00f; // CC#11 (0..1)

    MasterFxParams fx;
    VelocityCurve velCurve = VelocityCurve::Linear;

    int themeIndex = 0;
    int zoomIndex  = 1;
};

struct ProcessBuffers {
    float* mainL = nullptr;
    float* mainR = nullptr;
    float* auxL[4] = { nullptr, nullptr, nullptr, nullptr };
    float* auxR[4] = { nullptr, nullptr, nullptr, nullptr };
    bool   auxActive[4] = { false, false, false, false };
    int    numSamples = 0;
    bool   offlineRender = false;
};

class WreckageEngine {
public:
    WreckageEngine() {
        for (int i = 0; i < kTotalSlots; ++i) {
            slots_[i].midiNote = kBaseMidiNote + i;
            slots_[i].name = "EMPTY";
            slots_[i].stageX = 0.0f;
            slots_[i].stageY = 0.0f;
        }
        ensureScratch(2048);
    }

    void setHostTempo(double bpm) {
        if (std::isfinite(bpm) && bpm >= 30.0 && bpm <= 300.0) {
            hostBpm_.store(bpm, std::memory_order_relaxed);
        }
    }
    double hostTempo() const { return hostBpm_.load(std::memory_order_relaxed); }

    void resetSlotDefaultsLocked(SlotConfig& s) {
        for (int vl = 0; vl < kMaxVelLayers; ++vl) {
            s.velLayers[vl].rrs.clear();
            s.velLayers[vl].rrState.reset();
        }
        s.name = "EMPTY";
        s.hasCustomColor = false;
        s.keyColor = 0;
        s.stageX = 0.0f;
        s.stageY = 0.0f;
        s.gain = 1.0f;
        s.pitchSemitones = 0.0f;
        s.toneLowDb = 0.0f;
        s.toneHighDb = 0.0f;
        s.attackMs = 0.0f;
        s.decayMs = 4000.0f;
        s.releaseMs = 4000.0f;
        s.chokeGroup = 0;
        s.fakeRR = false;
        s.fakeVel = false;
        s.reverse = false;
        s.muted = false;
        s.soloed = false;
        s.loopMode = LoopMode::Off;
        s.syncBarIdx = 1;
        s.syncRateIdx = 1;
        s.velSplits = {36, 72, 104};
        s.velXfade = false;
        s.perf = SlotPerfConfig{};
        s.linkedSourceSlot = -1;
        s.fakeRRStep = 0;
        s.neighborStep = 0;
    }

    void resetKit() {
        std::lock_guard<std::mutex> lock(stateMutex_);
        for (auto& v : voices_) v.active = false;
        for (auto& sh : schedHits_) sh.active = false;
        for (auto& hp : heldPerfs_) hp.active = false;
        for (int i = 0; i < kTotalSlots; ++i) {
            resetSlotDefaultsLocked(slots_[i]);
        }
        activeVoices_.store(0, std::memory_order_relaxed);
        recalcRamBytesLocked();
    }

    void clearSlot(int idx) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        for (auto& v : voices_) {
            if (v.active && v.slotIndex == idx) v.active = false;
        }
        for (auto& sh : schedHits_) if (sh.active && sh.slotIdx == idx) sh.active = false;
        for (auto& hp : heldPerfs_) if (hp.active && hp.slotIdx == idx) hp.active = false;
        resetSlotDefaultsLocked(slot(idx));
        for (int i = 0; i < kTotalSlots; ++i) {
            if (slots_[i].linkedSourceSlot == idx) {
                slots_[i].linkedSourceSlot = -1;
                if (!slots_[i].hasAnySample()) {
                    slots_[i].name = "EMPTY";
                    slots_[i].hasCustomColor = false;
                }
            }
        }
        recalcRamBytesLocked();
    }

    int resolveSampleSourceSlot(int slotIdx) const {
        int idx = std::clamp(slotIdx, 0, kTotalSlots - 1);
        int lk = slots_[idx].linkedSourceSlot;
        if (lk >= 0 && lk < kTotalSlots && lk != idx && slots_[lk].hasAnySample()) {
            return lk;
        }
        return idx;
    }

    bool slotHasEffectiveSample(int slotIdx) const {
        int src = resolveSampleSourceSlot(slotIdx);
        return slots_[src].hasAnySample();
    }

    bool linkSlotToSource(int targetSlot, int sourceSlot) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        int t = std::clamp(targetSlot, 0, kTotalSlots - 1);
        int s = std::clamp(sourceSlot, 0, kTotalSlots - 1);
        // Resolve source to root (prevent chained links)
        if (slots_[s].linkedSourceSlot >= 0 && slots_[s].linkedSourceSlot < kTotalSlots) {
            s = slots_[s].linkedSourceSlot;
        }
        if (t == s || !slots_[s].hasAnySample()) return false;
        // Clear any own samples on target so RAM is freed cleanly
        for (int vl = 0; vl < kMaxVelLayers; ++vl) {
            slots_[t].velLayers[vl].rrs.clear();
            slots_[t].velLayers[vl].rrState.reset();
        }
        slots_[t].linkedSourceSlot = s;
        if (slots_[t].name == "EMPTY") slots_[t].name = slots_[s].name;
        if (!slots_[t].hasCustomColor && slots_[s].hasCustomColor) {
            slots_[t].keyColor = slots_[s].keyColor;
            slots_[t].hasCustomColor = true;
        }
        slots_[t].fakeVel = slots_[s].fakeVel;
        recalcRamBytesLocked();
        return true;
    }

    void unlinkSlot(int targetSlot) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        int t = std::clamp(targetSlot, 0, kTotalSlots - 1);
        if (slots_[t].linkedSourceSlot >= 0) {
            slots_[t].linkedSourceSlot = -1;
            if (!slots_[t].hasAnySample()) {
                slots_[t].name = "EMPTY";
                slots_[t].hasCustomColor = false;
            }
            recalcRamBytesLocked();
        }
    }

    void deleteWaveItem(int slotIdx, int velLayerIdx, int rrIdx) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        for (auto& v : voices_) {
            if (v.active && v.slotIndex == slotIdx) v.active = false;
        }
        auto& s = slot(slotIdx);
        int vl = std::clamp(velLayerIdx, 0, kMaxVelLayers - 1);
        auto& rrs = s.velLayers[vl].rrs;
        if (rrIdx >= 0 && rrIdx < static_cast<int>(rrs.size())) {
            rrs.erase(rrs.begin() + rrIdx);
            s.velLayers[vl].rrState.reset();
            if (!s.hasAnySample()) {
                s.name = "EMPTY";
                s.hasCustomColor = false;
                s.stageX = 0.0f;
                s.stageY = 0.0f;
            }
            recalcRamBytesLocked();
        }
    }

    // Auto-Sort all samples in a slot across V1..V4 by RMS loudness (Soft -> Max)
    bool autoSortVelocityLayers(int slotIdx) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        auto& s = slot(slotIdx);
        std::vector<MultiMicSample> all;
        for (int vl = 0; vl < kMaxVelLayers; ++vl) {
            for (auto& it : s.velLayers[vl].rrs) {
                if (it.realMicCount() > 0) all.push_back(std::move(it));
            }
            s.velLayers[vl].rrs.clear();
            s.velLayers[vl].rrState.reset();
        }
        if (all.empty()) return false;

        std::sort(all.begin(), all.end(), [](const MultiMicSample& a, const MultiMicSample& b) {
            auto pa = a.primarySource();
            auto pb = b.primarySource();
            float ra = pa ? pa->rmsLevel : 0.0f;
            float rb = pb ? pb->rmsLevel : 0.0f;
            return ra < rb;
        });

        size_t n = all.size();
        if (n <= static_cast<size_t>(kMaxVelLayers)) {
            for (size_t i = 0; i < n; ++i) {
                s.velLayers[i].rrs.push_back(std::move(all[i]));
            }
        } else {
            for (size_t i = 0; i < n; ++i) {
                int bucket = std::clamp(static_cast<int>((i * kMaxVelLayers) / n), 0, kMaxVelLayers - 1);
                if (static_cast<int>(s.velLayers[bucket].rrs.size()) < kMaxRoundRobins) {
                    s.velLayers[bucket].rrs.push_back(std::move(all[i]));
                }
            }
        }
        recalcRamBytesLocked();
        return true;
    }

    bool autoTrimWave(int slotIdx, int velLayerIdx, int rrIdx) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        auto& s = slot(slotIdx);
        int vl = std::clamp(velLayerIdx, 0, kMaxVelLayers - 1);
        auto& rrs = s.velLayers[vl].rrs;
        if (rrIdx < 0 || rrIdx >= static_cast<int>(rrs.size())) return false;
        auto& it = rrs[static_cast<size_t>(rrIdx)];
        auto prim = it.primarySource();
        if (!prim) return false;
        float trimStart = prim->findAutoTrimStartNorm();
        it.startNorm = std::min(trimStart, it.endNorm - 0.02f);
        return true;
    }

    bool toggleAutoNormalizeWave(int slotIdx, int velLayerIdx, int rrIdx) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        auto& s = slot(slotIdx);
        int vl = std::clamp(velLayerIdx, 0, kMaxVelLayers - 1);
        auto& rrs = s.velLayers[vl].rrs;
        if (rrIdx < 0 || rrIdx >= static_cast<int>(rrs.size())) return false;
        auto& it = rrs[static_cast<size_t>(rrIdx)];
        auto prim = it.primarySource();
        if (!prim) return false;
        if (std::fabs(it.normGain - 1.0f) > 0.02f) it.normGain = 1.0f;
        else it.normGain = prim->computeNormalizeGain();
        return true;
    }

    bool resetWaveTrim(int slotIdx, int velLayerIdx, int rrIdx) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        auto& s = slot(slotIdx);
        int vl = std::clamp(velLayerIdx, 0, kMaxVelLayers - 1);
        auto& rrs = s.velLayers[vl].rrs;
        if (rrIdx < 0 || rrIdx >= static_cast<int>(rrs.size())) return false;
        auto& it = rrs[static_cast<size_t>(rrIdx)];
        it.startNorm = 0.0f;
        it.endNorm = 1.0f;
        it.fadeInNorm = 0.0f;
        it.fadeOutNorm = 0.0f;
        it.normGain = 1.0f;
        return true;
    }

    void resetStagePositions() {
        std::lock_guard<std::mutex> lock(stateMutex_);
        for (int i = 0; i < kTotalSlots; ++i) {
            slots_[i].stageX = 0.0f;
            slots_[i].stageY = 0.0f;
        }
    }

    void prepare(double sampleRate) {
        sr_ = static_cast<float>(std::max(8000.0, sampleRate));
        roomBus_.prepare(sr_, 8.0f, 0.75f, 120.0f, 9000.0f);
        hallBus_.prepare(sr_, 24.0f, 3.20f, 120.0f, 8500.0f);
        subBus_.prepare(sr_);
        masterFx_.prepare(sr_);
        wasRoomRun_ = false;
        wasHallRun_ = false;
        for (auto& v : voices_) v.active = false;
        for (auto& sh : schedHits_) sh.active = false;
        for (auto& hp : heldPerfs_) hp.active = false;
        ensureScratch(4096);
    }

    EngineParams& params() { return params_; }
    const EngineParams& params() const { return params_; }

    SlotConfig& slot(int idx) { return slots_[std::clamp(idx, 0, kTotalSlots - 1)]; }
    const SlotConfig& slot(int idx) const { return slots_[std::clamp(idx, 0, kTotalSlots - 1)]; }

    int activeVoiceCount() const { return activeVoices_.load(std::memory_order_relaxed); }
    float currentGrDb() const { return masterFx_.currentGrDb(); }
    float currentOutLevel() const { return masterFx_.currentOutLevel(); }
    int lastMidiVelocity127() const { return lastMidiVel127_.load(std::memory_order_relaxed); }

    void getLastTriggeredVoice(int& outSlot, int& outVelLayer, int& outRR, uint32_t& outSeq) const {
        outSlot = lastVoiceSlot_.load(std::memory_order_relaxed);
        outVelLayer = lastVoiceVel_.load(std::memory_order_relaxed);
        outRR = lastVoiceRR_.load(std::memory_order_relaxed);
        outSeq = voiceSeq_.load(std::memory_order_relaxed);
    }

    void getSlotLivePlayback(int slotIdx, float& outPlayheadNorm, int& outActiveVelLayer, int& outActiveRR) {
        std::unique_lock<std::mutex> lock(stateMutex_, std::try_to_lock);
        outPlayheadNorm = -1.0f;
        outActiveVelLayer = -1;
        outActiveRR = -1;
        if (!lock.owns_lock()) return;
        uint64_t latestAge = 0;
        for (const auto& v : voices_) {
            if (v.active && v.slotIndex == slotIdx && v.primaryBuf && v.age >= latestAge) {
                latestAge = v.age;
                outActiveVelLayer = v.velLayerIndex;
                outActiveRR = v.rrIndex;
                double totalF = static_cast<double>(v.primLen);
                if (totalF > 1.0) {
                    outPlayheadNorm = std::clamp(static_cast<float>(v.playPos / totalF), 0.0f, 1.0f);
                }
            }
        }
    }

    uint64_t totalSampleRamBytes() const { return totalRamBytes_.load(std::memory_order_relaxed); }
    bool isIdleSleeping() const { return idleSleeping_.load(std::memory_order_relaxed); }

    bool isNotePlaying(int midiNote) const {
        if (midiNote < 0 || midiNote >= 128) return false;
        return notePlaying_[midiNote].load(std::memory_order_relaxed) > 0;
    }

    void panicAllNotesOff() {
        std::lock_guard<std::mutex> lock(stateMutex_);
        for (auto& v : voices_) v.active = false;
        for (auto& sh : schedHits_) sh.active = false;
        for (auto& hp : heldPerfs_) hp.active = false;
        for (int i = 0; i < 128; ++i) notePlaying_[i].store(0, std::memory_order_relaxed);
        activeVoices_.store(0, std::memory_order_relaxed);
        roomBus_.reset();
        hallBus_.reset();
        subBus_.reset();
        masterFx_.resetTails();
        idleSamples_ = 1000000;
        idleSleeping_.store(true, std::memory_order_relaxed);
    }

    bool reloadWavIntoExactLocation(int slotIdx, int vl, int rr, int mic,
                                    const std::filesystem::path& filePath, const std::string& pathUtf8,
                                    float startNorm, float endNorm, float fadeInNorm, float fadeOutNorm,
                                    float normGain = 1.0f) {
        if (slotIdx < 0 || slotIdx >= kTotalSlots || vl < 0 || vl >= kMaxVelLayers ||
            rr < 0 || rr >= kMaxRoundRobins || mic < 0 || mic >= 4) return false;
        auto buf = std::make_shared<AudioBuffer>();
        if (!WavLoader::loadFromFile(filePath, *buf)) return false;

        std::lock_guard<std::mutex> lock(stateMutex_);
        auto& s = slots_[slotIdx];
        auto& rrs = s.velLayers[vl].rrs;
        if (static_cast<int>(rrs.size()) <= rr) rrs.resize(static_cast<size_t>(rr + 1));
        auto& it = rrs[static_cast<size_t>(rr)];
        it.mics[static_cast<size_t>(mic)] = buf;
        it.sourcePathsUtf8[static_cast<size_t>(mic)] = pathUtf8;
        it.startNorm   = std::clamp(startNorm, 0.0f, 0.98f);
        it.endNorm     = std::clamp(endNorm, it.startNorm + 0.02f, 1.0f);
        it.fadeInNorm  = std::clamp(fadeInNorm, 0.0f, 0.5f);
        it.fadeOutNorm = std::clamp(fadeOutNorm, 0.0f, 0.5f);
        it.normGain    = std::clamp(normGain, 0.25f, 8.0f);
        recalcRamBytesLocked();
        return true;
    }

    bool loadSampleIntoSlot(int slotIdx, const std::filesystem::path& filePath, int preferredVelLayer = -1,
                            int* outVelLayer = nullptr, int* outRR = nullptr, const std::string& pathUtf8 = "") {
        auto buf = std::make_shared<AudioBuffer>();
        if (!WavLoader::loadFromFile(filePath, *buf)) return false;

        std::string fname = filePath.filename().u8string();
        std::string fullU8 = pathUtf8.empty() ? filePath.u8string() : pathUtf8;
        auto meta = SampleAutoParser::parseFilename(fname);

        std::lock_guard<std::mutex> lock(stateMutex_);
        auto& s = slot(slotIdx);
        if (s.linkedSourceSlot >= 0) s.linkedSourceSlot = -1;
        bool firstLoad = !s.hasAnySample();

        (void)preferredVelLayer;
        int vl = 0; // Single-Velocity + 9 Round Robin workflow

        auto& rrs = s.velLayers[vl].rrs;
        int targetIdx = -1;
        if (meta.hasExplicitMic && meta.mic != MicBus::Close) {
            int desiredRR = meta.hasExplicitRR ? meta.rrIndex : std::max(0, static_cast<int>(rrs.size()) - 1);
            desiredRR = std::clamp(desiredRR, 0, kMaxRoundRobins - 1);
            if (desiredRR < static_cast<int>(rrs.size()) && !rrs[static_cast<size_t>(desiredRR)].hasMic(meta.mic)) {
                targetIdx = desiredRR;
            }
        }
        if (targetIdx < 0) {
            if (static_cast<int>(rrs.size()) >= kMaxRoundRobins) {
                return false;
            }
            MultiMicSample mm;
            rrs.push_back(std::move(mm));
            targetIdx = static_cast<int>(rrs.size()) - 1;
        }
        rrs[static_cast<size_t>(targetIdx)].mics[static_cast<size_t>(meta.mic)] = buf;
        rrs[static_cast<size_t>(targetIdx)].sourcePathsUtf8[static_cast<size_t>(meta.mic)] = fullU8;

        if (s.name == "EMPTY") s.name = meta.cleanInstrumentName;
        if (!s.hasCustomColor) {
            s.keyColor = kStudioKeyColors[slotIdx % kNumKeyColors];
            s.hasCustomColor = true;
        }
        if (firstLoad) {
            s.stageX = 0.0f;
            s.stageY = 0.0f;
            s.fakeVel = true; // Pro 5-Layer Acoustic Fake Velocity ON by default
            if (meta.isLoopSample) {
                s.loopMode = LoopMode::BpmBeat;
                float bars = meta.detectedBars;
                if (bars <= 0.0f && meta.detectedBpm > 0.0f && buf->sampleRate > 0) {
                    double durSec = static_cast<double>(buf->numFrames()) / static_cast<double>(buf->sampleRate);
                    bars = static_cast<float>((durSec * (meta.detectedBpm / 60.0)) / 4.0);
                }
                if (bars > 0.0f) s.syncBarIdx = barsToSyncBarIndex(bars);
                else s.syncBarIdx = 1; // 1 BAR default
            }
        }
        recalcRamBytesLocked();
        if (outVelLayer) *outVelLayer = vl;
        if (outRR) *outRR = targetIdx;
        return true;
    }

    void triggerNoteOn(int midiNote, float velocity01) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        velocity01 = std::clamp(velocity01, 0.01f, 1.0f);
        lastMidiVel127_.store(std::clamp(static_cast<int>(std::round(velocity01 * 127.0f)), 1, 127), std::memory_order_relaxed);

        if (midiNote >= 0 && midiNote < 128)
            notePlaying_[midiNote].fetch_add(1, std::memory_order_relaxed);

        bool anySolo = false;
        for (int i = 0; i < kTotalSlots; ++i) {
            if (slots_[i].soloed) { anySolo = true; break; }
        }

        for (int sIdx = 0; sIdx < kTotalSlots; ++sIdx) {
            auto& s = slots_[sIdx];
            if (s.midiNote != midiNote || !slotHasEffectiveSample(sIdx)) continue;
            if (s.muted) continue;
            if (anySolo && !s.soloed) continue;

            float effVel = shapeSlotVelocity(s, velocity01);
            idleSamples_ = 0;
            idleSleeping_.store(false, std::memory_order_relaxed);

            if (!s.perf.perfOn || s.loopMode != LoopMode::Off) {
                // Direct hit (with optional Random Time humanize delay)
                int delaySamp = computeHumanizeDelaySamples(s.perf.randTime);
                float hVel = applyHumanizeVel(effVel, s.perf.randVel);
                if (delaySamp <= 0) {
                    fireSlotHitLocked(sIdx, midiNote, hVel);
                } else {
                    scheduleHitLocked(sIdx, midiNote, hVel, delaySamp);
                }
            } else {
                triggerPerformanceLocked(sIdx, midiNote, effVel);
            }
        }
    }

    void triggerNoteOff(int midiNote) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (midiNote >= 0 && midiNote < 128) {
            int cur = notePlaying_[midiNote].load(std::memory_order_relaxed);
            notePlaying_[midiNote].store(std::max(0, cur - 1), std::memory_order_relaxed);
        }
        // Stop held Roll / Repeat-Loop performance on Note-Off
        for (auto& hp : heldPerfs_) {
            if (hp.active && hp.midiNote == midiNote) hp.active = false;
        }
        // DirectWave / Kontakt style Note-Off Release:
        // - Looped voices ALWAYS stop on Note-Off (using releaseMs if < 3500ms, else smooth 25ms)
        // - Regular hits stop on Note-Off whenever RELEASE < FULL (< 3500ms); FULL = One-Shot!
        for (auto& v : voices_) {
            if (!v.active || v.midiNote != midiNote || v.releasing) continue;
            float liveRelMs = slots_[std::clamp(v.slotIndex, 0, kTotalSlots - 1)].releaseMs;
            if (v.loopMode != LoopMode::Off) {
                v.releasing = true;
                float rMs = (liveRelMs < 3500.0f) ? std::max(5.0f, liveRelMs) : 25.0f;
                double fadeSamp = std::max(32.0, static_cast<double>(sr_) * static_cast<double>(rMs) * 0.001);
                v.releaseMul = std::exp(-6.907755278982137 / fadeSamp);
            } else if (liveRelMs < 3500.0f) {
                v.releasing = true;
                double fadeSamp = std::max(32.0, static_cast<double>(sr_) * static_cast<double>(std::max(5.0f, liveRelMs)) * 0.001);
                v.releaseMul = std::exp(-6.907755278982137 / fadeSamp);
            }
        }
    }

    static std::string fmtFloatC(float v) {
        if (!std::isfinite(v)) v = 0.0f;
        std::ostringstream oss;
        oss.imbue(std::locale::classic());
        oss.precision(6);
        oss << std::fixed << v;
        return oss.str();
    }

    static float parseFloatC(const char* s) {
        if (!s) return 0.0f;
        std::istringstream iss(s);
        iss.imbue(std::locale::classic());
        float v = 0.0f;
        iss >> v;
        return std::isfinite(v) ? v : 0.0f;
    }

    static std::string sanitizeJsonStr(const std::string& in) {
        std::string out;
        out.reserve(in.size());
        for (char c : in) {
            if (c == '"' || c == '\\' || c == '\n' || c == '\r') continue;
            out.push_back(c);
        }
        return out.empty() ? "SLOT" : out;
    }

    // Format 6: Saves all 36 slots (including Loop/Sync, VelSplits/Xfade, Tone, Mute/Solo, full Perform config)
    // + 4-Bus Mixer + Stage ON/OFF + Global RR/VelRand + 6 Master FX + PUNISH
    bool exportKitToNm6(const std::filesystem::path& targetPath, const std::string& libName) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        Nm6Pack pack;
        pack.libraryName = sanitizeJsonStr(libName);

        const auto& p = params_;
        const auto& fx = p.fx;
        std::string json = "{\"format\":6,\"mix\":{";
        json += "\"bg0\":" + fmtFloatC(p.busGain[0]) +
                ",\"bg1\":" + fmtFloatC(p.busGain[1]) +
                ",\"bg2\":" + fmtFloatC(p.busGain[2]) +
                ",\"bg3\":" + fmtFloatC(p.busGain[3]) +
                ",\"bb0\":" + std::to_string(p.busBypass[0] ? 1 : 0) +
                ",\"bb1\":" + std::to_string(p.busBypass[1] ? 1 : 0) +
                ",\"bb2\":" + std::to_string(p.busBypass[2] ? 1 : 0) +
                ",\"bb3\":" + std::to_string(p.busBypass[3] ? 1 : 0) +
                ",\"gfm\":" + std::to_string(p.globalFakeMic ? 1 : 0) +
                ",\"stg\":" + std::to_string(p.stageOn ? 1 : 0) +
                ",\"grr\":" + std::to_string(p.globalRR ? 1 : 0) +
                ",\"gvr\":" + std::to_string(p.globalVelRand ? 1 : 0) +
                ",\"fon\":" + std::to_string(fx.filterOn ? 1 : 0) +
                ",\"ftp\":" + std::to_string(fx.filterType) +
                ",\"fco\":" + fmtFloatC(fx.filterCutoffHz) +
                ",\"frs\":" + fmtFloatC(fx.filterRes) +
                ",\"eon\":" + std::to_string(fx.eqOn ? 1 : 0) +
                ",\"elf\":" + fmtFloatC(fx.eqLowFreq) +
                ",\"elg\":" + fmtFloatC(fx.eqLowGain) +
                ",\"emf\":" + fmtFloatC(fx.eqMidFreq) +
                ",\"emg\":" + fmtFloatC(fx.eqMidGain) +
                ",\"ehf\":" + fmtFloatC(fx.eqHighFreq) +
                ",\"ehg\":" + fmtFloatC(fx.eqHighGain) +
                ",\"con\":" + std::to_string(fx.compOn ? 1 : 0) +
                ",\"cth\":" + fmtFloatC(fx.compThreshDb) +
                ",\"crt\":" + fmtFloatC(fx.compRatio) +
                ",\"cat\":" + fmtFloatC(fx.compAttackMs) +
                ",\"crl\":" + fmtFloatC(fx.compReleaseMs) +
                ",\"ckn\":" + fmtFloatC(fx.compKneeDb) +
                ",\"cmk\":" + fmtFloatC(fx.compMakeupDb) +
                ",\"son\":" + std::to_string(fx.satOn ? 1 : 0) +
                ",\"smd\":" + std::to_string(fx.satMode) +
                ",\"sdr\":" + fmtFloatC(fx.satDrive) +
                ",\"swm\":" + fmtFloatC(fx.satWarmth) +
                ",\"smx\":" + fmtFloatC(fx.satMix) +
                ",\"don\":" + std::to_string(fx.delayOn ? 1 : 0) +
                ",\"dmd\":" + std::to_string(fx.delayMode) +
                ",\"dtm\":" + fmtFloatC(fx.delayTimeMs) +
                ",\"dfb\":" + fmtFloatC(fx.delayFeedback) +
                ",\"dtn\":" + fmtFloatC(fx.delayTone) +
                ",\"dwd\":" + fmtFloatC(fx.delayWidth) +
                ",\"dmx\":" + fmtFloatC(fx.delayMix) +
                ",\"ron\":" + std::to_string(fx.revOn ? 1 : 0) +
                ",\"rmd\":" + std::to_string(fx.revMode) +
                ",\"rpd\":" + fmtFloatC(fx.revPreDelayMs) +
                ",\"rdc\":" + fmtFloatC(fx.revDecaySec) +
                ",\"rsz\":" + fmtFloatC(fx.revSize) +
                ",\"rlc\":" + fmtFloatC(fx.revLowCutHz) +
                ",\"rhc\":" + fmtFloatC(fx.revHighCutHz) +
                ",\"rmx\":" + fmtFloatC(fx.revMix) +
                ",\"lim\":" + std::to_string(fx.limiterOn ? 1 : 0) +
                ",\"mbs\":" + std::to_string(fx.monoBass ? 1 : 0) +
                ",\"pon\":" + std::to_string(fx.punishOn ? 1 : 0) +
                ",\"pam\":" + fmtFloatC(fx.punishAmount) +
                ",\"pmd\":" + std::to_string(static_cast<int>(fx.punishMode));
        json += "},\"slots\":[";
        for (int i = 0; i < kTotalSlots; ++i) {
            const auto& s = slots_[i];
            const auto& pf = s.perf;
            if (i > 0) json += ",";
            json += "{\"i\":" + std::to_string(i) +
                    ",\"n\":\"" + sanitizeJsonStr(s.name) + "\"" +
                    ",\"m\":" + std::to_string(s.midiNote) +
                    ",\"c\":" + std::to_string(s.hasCustomColor ? s.keyColor : 0u) +
                    ",\"x\":" + fmtFloatC(s.stageX) +
                    ",\"y\":" + fmtFloatC(s.stageY) +
                    ",\"g\":" + fmtFloatC(s.gain) +
                    ",\"p\":" + fmtFloatC(s.pitchSemitones) +
                    ",\"tl\":" + fmtFloatC(s.toneLowDb) +
                    ",\"th\":" + fmtFloatC(s.toneHighDb) +
                    ",\"a\":" + fmtFloatC(s.attackMs) +
                    ",\"dc\":" + fmtFloatC(s.decayMs) +
                    ",\"r\":" + fmtFloatC(s.releaseMs) +
                    ",\"cg\":" + std::to_string(s.chokeGroup) +
                    ",\"lk\":" + std::to_string(s.linkedSourceSlot) +
                    ",\"fr\":" + std::to_string(s.fakeRR ? 1 : 0) +
                    ",\"fv\":" + std::to_string(s.fakeVel ? 1 : 0) +
                    ",\"rv\":" + std::to_string(s.reverse ? 1 : 0) +
                    ",\"mu\":" + std::to_string(s.muted ? 1 : 0) +
                    ",\"so\":" + std::to_string(s.soloed ? 1 : 0) +
                    ",\"lm\":" + std::to_string(static_cast<int>(s.loopMode)) +
                    ",\"sb\":" + std::to_string(s.syncBarIdx) +
                    ",\"sr\":" + std::to_string(s.syncRateIdx) +
                    ",\"vs0\":" + std::to_string(s.velSplits[0]) +
                    ",\"vs1\":" + std::to_string(s.velSplits[1]) +
                    ",\"vs2\":" + std::to_string(s.velSplits[2]) +
                    ",\"vx\":" + std::to_string(s.velXfade ? 1 : 0) +
                    ",\"vmn\":" + fmtFloatC(pf.velCurveMin) +
                    ",\"vmx\":" + fmtFloatC(pf.velCurveMax) +
                    ",\"vbd\":" + fmtFloatC(pf.velCurveBend) +
                    ",\"umv\":" + std::to_string(pf.useMidiVel ? 1 : 0) +
                    ",\"ccn\":" + std::to_string(pf.ccNumber) +
                    ",\"vc\":" + std::to_string(pf.voiceCancel ? 1 : 0) +
                    ",\"po\":" + std::to_string(pf.perfOn ? 1 : 0) +
                    ",\"pm\":" + std::to_string(static_cast<int>(pf.perfMode)) +
                    ",\"pl\":" + std::to_string(pf.perfLengthIdx) +
                    ",\"pr\":" + fmtFloatC(pf.perfRate) +
                    ",\"pa\":" + fmtFloatC(pf.perfAmt) +
                    ",\"prs\":" + std::to_string(pf.perfRollSource) +
                    ",\"prl\":" + std::to_string(pf.perfRepeatLoop ? 1 : 0) +
                    ",\"pra\":" + std::to_string(pf.perfRepeatAccent) +
                    ",\"prp\":" + std::to_string(pf.perfRepeatRamp ? 1 : 0) +
                    ",\"rt\":" + fmtFloatC(pf.randTime) +
                    ",\"rvl\":" + fmtFloatC(pf.randVel) +
                    ",\"s\":[";
            bool firstSamp = true;
            for (int vl = 0; vl < kMaxVelLayers; ++vl) {
                const auto& rrs = s.velLayers[vl].rrs;
                for (size_t r = 0; r < rrs.size(); ++r) {
                    const auto& it = rrs[r];
                    for (int mic = 0; mic < 4; ++mic) {
                        const auto& ptr = it.mics[static_cast<size_t>(mic)];
                        if (!ptr || ptr->empty()) continue;
                        uint32_t sid = pack.addOrFindSample(*ptr);
                        if (!firstSamp) json += ",";
                        firstSamp = false;
                        json += "[" + std::to_string(vl) + "," + std::to_string(r) + "," + std::to_string(mic) + "," +
                                std::to_string(sid) + "," + fmtFloatC(it.startNorm) + "," + fmtFloatC(it.endNorm) + "," +
                                fmtFloatC(it.fadeInNorm) + "," + fmtFloatC(it.fadeOutNorm) + "," + fmtFloatC(it.normGain) + "]";
                    }
                }
            }
            json += "]}";
        }
        json += "]}";
        pack.kitMetadataJson = json;
        return pack.saveAtomic(targetPath);
    }

    bool loadKitFromNm6(const std::filesystem::path& packPath, bool* outHasMixParams = nullptr, bool loadMixParams = true) {
        Nm6Pack pack;
        if (!pack.loadFromFile(packPath)) return false;

        std::vector<std::shared_ptr<AudioBuffer>> decoded(pack.samples.size());
        for (size_t i = 0; i < pack.samples.size(); ++i) {
            auto b = std::make_shared<AudioBuffer>();
            if (pack.decodeSample(static_cast<uint32_t>(i), *b)) decoded[i] = b;
        }

        std::lock_guard<std::mutex> lock(stateMutex_);
        for (auto& v : voices_) v.active = false;
        for (auto& sh : schedHits_) sh.active = false;
        for (auto& hp : heldPerfs_) hp.active = false;
        for (int i = 0; i < kTotalSlots; ++i) {
            resetSlotDefaultsLocked(slots_[i]);
        }

        const std::string& js = pack.kitMetadataJson;
        bool hasMix = false;
        auto mixPos = js.find("\"mix\":{");
        if (loadMixParams && mixPos != std::string::npos) {
            auto mixEnd = js.find("},\"slots\"", mixPos);
            if (mixEnd != std::string::npos) {
                hasMix = true;
                std::string mChunk = js.substr(mixPos, mixEnd - mixPos + 1);
                auto readMInt = [&](const char* k, int& dst) {
                    auto kp = mChunk.find(k);
                    if (kp != std::string::npos) dst = std::atoi(mChunk.c_str() + kp + std::strlen(k));
                };
                auto readMBool = [&](const char* k, bool& dst) {
                    auto kp = mChunk.find(k);
                    if (kp != std::string::npos) dst = (std::atoi(mChunk.c_str() + kp + std::strlen(k)) != 0);
                };
                auto readMFlt = [&](const char* k, float& dst) {
                    auto kp = mChunk.find(k);
                    if (kp != std::string::npos) dst = parseFloatC(mChunk.c_str() + kp + std::strlen(k));
                };
                auto& p = params_;
                readMFlt("\"bg0\":", p.busGain[0]); readMFlt("\"bg1\":", p.busGain[1]);
                readMFlt("\"bg2\":", p.busGain[2]); readMFlt("\"bg3\":", p.busGain[3]);
                readMBool("\"bb0\":", p.busBypass[0]); readMBool("\"bb1\":", p.busBypass[1]);
                readMBool("\"bb2\":", p.busBypass[2]); readMBool("\"bb3\":", p.busBypass[3]);
                readMBool("\"gfm\":", p.globalFakeMic);
                readMBool("\"stg\":", p.stageOn);
                readMBool("\"grr\":", p.globalRR);
                readMBool("\"gvr\":", p.globalVelRand);

                // Respect LOCK FX when loading presets!
                if (!p.lockFx) {
                    auto& fx = p.fx;
                    readMBool("\"fon\":", fx.filterOn); readMInt("\"ftp\":", fx.filterType);
                    readMFlt("\"fco\":", fx.filterCutoffHz); readMFlt("\"frs\":", fx.filterRes);
                    readMBool("\"eon\":", fx.eqOn);
                    readMFlt("\"elf\":", fx.eqLowFreq); readMFlt("\"elg\":", fx.eqLowGain);
                    readMFlt("\"emf\":", fx.eqMidFreq); readMFlt("\"emg\":", fx.eqMidGain);
                    readMFlt("\"ehf\":", fx.eqHighFreq); readMFlt("\"ehg\":", fx.eqHighGain);
                    readMBool("\"con\":", fx.compOn); readMFlt("\"cth\":", fx.compThreshDb);
                    readMFlt("\"crt\":", fx.compRatio); readMFlt("\"cat\":", fx.compAttackMs);
                    readMFlt("\"crl\":", fx.compReleaseMs); readMFlt("\"ckn\":", fx.compKneeDb);
                    readMFlt("\"cmk\":", fx.compMakeupDb);
                    readMBool("\"son\":", fx.satOn); readMInt("\"smd\":", fx.satMode);
                    readMFlt("\"sdr\":", fx.satDrive); readMFlt("\"swm\":", fx.satWarmth); readMFlt("\"smx\":", fx.satMix);
                    readMBool("\"don\":", fx.delayOn); readMInt("\"dmd\":", fx.delayMode);
                    readMFlt("\"dtm\":", fx.delayTimeMs); readMFlt("\"dfb\":", fx.delayFeedback);
                    readMFlt("\"dtn\":", fx.delayTone); readMFlt("\"dwd\":", fx.delayWidth); readMFlt("\"dmx\":", fx.delayMix);
                    readMBool("\"ron\":", fx.revOn); readMInt("\"rmd\":", fx.revMode);
                    readMFlt("\"rpd\":", fx.revPreDelayMs); readMFlt("\"rdc\":", fx.revDecaySec);
                    readMFlt("\"rsz\":", fx.revSize); readMFlt("\"rlc\":", fx.revLowCutHz);
                    readMFlt("\"rhc\":", fx.revHighCutHz); readMFlt("\"rmx\":", fx.revMix);
                    readMBool("\"lim\":", fx.limiterOn); readMBool("\"mbs\":", fx.monoBass);
                    readMBool("\"pon\":", fx.punishOn); readMFlt("\"pam\":", fx.punishAmount);
                    int pmd = static_cast<int>(fx.punishMode);
                    readMInt("\"pmd\":", pmd);
                    fx.punishMode = static_cast<PunishMode>(std::clamp(pmd, 0, 2));
                }
            }
        }
        if (outHasMixParams) *outHasMixParams = hasMix;

        size_t pos = 0;
        while ((pos = js.find("{\"i\":", pos)) != std::string::npos) {
            int idx = std::atoi(js.c_str() + pos + 5);
            size_t endObj = js.find("]}", pos);
            if (endObj == std::string::npos) break;
            std::string chunk = js.substr(pos, endObj - pos + 2);
            if (idx >= 0 && idx < kTotalSlots) {
                auto& s = slots_[idx];
                auto& pf = s.perf;
                auto nPos = chunk.find("\"n\":\"");
                if (nPos != std::string::npos) {
                    auto nEnd = chunk.find("\"", nPos + 5);
                    if (nEnd != std::string::npos) s.name = chunk.substr(nPos + 5, nEnd - (nPos + 5));
                }
                auto readIntKey = [&](const char* k, int& dst) {
                    auto kp = chunk.find(k);
                    if (kp != std::string::npos) dst = std::atoi(chunk.c_str() + kp + std::strlen(k));
                };
                auto readBoolKey = [&](const char* k, bool& dst) {
                    auto kp = chunk.find(k);
                    if (kp != std::string::npos) dst = (std::atoi(chunk.c_str() + kp + std::strlen(k)) != 0);
                };
                auto readFltKey = [&](const char* k, float& dst) {
                    auto kp = chunk.find(k);
                    if (kp != std::string::npos) dst = parseFloatC(chunk.c_str() + kp + std::strlen(k));
                };
                readIntKey("\"m\":", s.midiNote);
                auto cPos = chunk.find("\"c\":");
                if (cPos != std::string::npos) {
                    s.keyColor = static_cast<uint32_t>(std::strtoul(chunk.c_str() + cPos + 4, nullptr, 10));
                    s.hasCustomColor = (s.keyColor != 0);
                }
                readFltKey("\"x\":", s.stageX);
                readFltKey("\"y\":", s.stageY);
                readFltKey("\"g\":", s.gain);
                readFltKey("\"p\":", s.pitchSemitones);
                readFltKey("\"tl\":", s.toneLowDb);
                readFltKey("\"th\":", s.toneHighDb);
                readFltKey("\"a\":", s.attackMs);
                if (chunk.find("\"dc\":") != std::string::npos) {
                    readFltKey("\"dc\":", s.decayMs);
                    readFltKey("\"r\":", s.releaseMs);
                } else {
                    readFltKey("\"r\":", s.decayMs);
                    s.releaseMs = 4000.0f;
                }
                readIntKey("\"cg\":", s.chokeGroup);
                s.chokeGroup = std::clamp(s.chokeGroup, 0, 4);
                int lkVal = -1;
                if (chunk.find("\"lk\":") != std::string::npos) {
                    readIntKey("\"lk\":", lkVal);
                    s.linkedSourceSlot = (lkVal >= 0 && lkVal < kTotalSlots && lkVal != idx) ? lkVal : -1;
                }
                readBoolKey("\"fr\":", s.fakeRR);
                readBoolKey("\"fv\":", s.fakeVel);
                readBoolKey("\"rv\":", s.reverse);
                readBoolKey("\"mu\":", s.muted);
                readBoolKey("\"so\":", s.soloed);
                int lmInt = 0;
                if (chunk.find("\"lm\":") != std::string::npos) {
                    readIntKey("\"lm\":", lmInt);
                    s.loopMode = static_cast<LoopMode>(std::clamp(lmInt, 0, 3));
                }
                readIntKey("\"sb\":", s.syncBarIdx); s.syncBarIdx = std::clamp(s.syncBarIdx, 0, 4);
                readIntKey("\"sr\":", s.syncRateIdx); s.syncRateIdx = std::clamp(s.syncRateIdx, 0, 2);
                readIntKey("\"vs0\":", s.velSplits[0]);
                readIntKey("\"vs1\":", s.velSplits[1]);
                readIntKey("\"vs2\":", s.velSplits[2]);
                clampVelSplits(s.velSplits);
                readBoolKey("\"vx\":", s.velXfade);

                readFltKey("\"vmn\":", pf.velCurveMin);
                readFltKey("\"vmx\":", pf.velCurveMax);
                readFltKey("\"vbd\":", pf.velCurveBend);
                readBoolKey("\"umv\":", pf.useMidiVel);
                readIntKey("\"ccn\":", pf.ccNumber);
                readBoolKey("\"vc\":", pf.voiceCancel);
                readBoolKey("\"po\":", pf.perfOn);
                int pmInt = static_cast<int>(pf.perfMode);
                readIntKey("\"pm\":", pmInt); pf.perfMode = static_cast<PerfMode>(std::clamp(pmInt, 0, 4));
                readIntKey("\"pl\":", pf.perfLengthIdx); pf.perfLengthIdx = std::clamp(pf.perfLengthIdx, 0, 5);
                readFltKey("\"pr\":", pf.perfRate);
                readFltKey("\"pa\":", pf.perfAmt);
                readIntKey("\"prs\":", pf.perfRollSource); pf.perfRollSource = std::clamp(pf.perfRollSource, 0, 2);
                readBoolKey("\"prl\":", pf.perfRepeatLoop);
                readIntKey("\"pra\":", pf.perfRepeatAccent); pf.perfRepeatAccent = std::clamp(pf.perfRepeatAccent, 0, 4);
                readBoolKey("\"prp\":", pf.perfRepeatRamp);
                readFltKey("\"rt\":", pf.randTime);
                readFltKey("\"rvl\":", pf.randVel);

                auto sArr = chunk.find("\"s\":[");
                if (sArr != std::string::npos) {
                    size_t p = sArr + 5;
                    while ((p = chunk.find('[', p)) != std::string::npos) {
                        size_t closeBr = chunk.find(']', p);
                        if (closeBr == std::string::npos) break;
                        std::string tupleStr = chunk.substr(p + 1, closeBr - (p + 1));
                        std::replace(tupleStr.begin(), tupleStr.end(), ',', ' ');
                        std::istringstream tiss(tupleStr);
                        tiss.imbue(std::locale::classic());
                        int vl = 0, r = 0, mic = 0, sid = 0;
                        float st = 0.0f, en = 1.0f, fi = 0.0f, fo = 0.0f, ng = 1.0f;
                        if (tiss >> vl >> r >> mic >> sid) {
                            tiss >> st >> en >> fi >> fo;
                            if (!(tiss >> ng)) ng = 1.0f;
                            if (vl >= 0 && vl < kMaxVelLayers && r >= 0 && r < kMaxRoundRobins &&
                                mic >= 0 && mic < 4 && sid >= 0 && static_cast<size_t>(sid) < decoded.size() && decoded[sid]) {
                                auto& rrs = s.velLayers[vl].rrs;
                                if (static_cast<int>(rrs.size()) <= r) rrs.resize(static_cast<size_t>(r + 1));
                                auto& it = rrs[static_cast<size_t>(r)];
                                it.mics[static_cast<size_t>(mic)] = decoded[sid];
                                it.startNorm = st; it.endNorm = en; it.fadeInNorm = fi; it.fadeOutNorm = fo;
                                it.normGain = std::clamp(ng, 0.25f, 8.0f);
                            }
                        }
                        p = closeBr + 1;
                    }
                }
            }
            pos = endObj + 2;
        }
        // Flatten any legacy multi-velocity layers (v1.1.1/v1.1.2) cleanly into single layer (velLayers[0], max 9 RRs)
        for (int i = 0; i < kTotalSlots; ++i) {
            auto& sl = slots_[i];
            auto& baseRRs = sl.velLayers[0].rrs;
            for (int vl = 1; vl < kMaxVelLayers; ++vl) {
                for (auto& it : sl.velLayers[vl].rrs) {
                    if (it.realMicCount() > 0 && static_cast<int>(baseRRs.size()) < kMaxRoundRobins) {
                        baseRRs.push_back(std::move(it));
                    }
                }
                sl.velLayers[vl].rrs.clear();
                sl.velLayers[vl].rrState.reset();
            }
        }
        recalcRamBytesLocked();
        return true;
    }

    static void clampVelSplits(std::array<int, 3>& sp) {
        sp[0] = std::clamp(sp[0], 4, 115);
        sp[1] = std::clamp(sp[1], sp[0] + 4, 119);
        sp[2] = std::clamp(sp[2], sp[1] + 4, 123);
    }

    // Ultra-Low CPU Block-Based Audio Processing (Mono Fast-Path + Perf Scheduler + BPM-Sync Loop + Zero-CPU Sleep)
    void process(ProcessBuffers& pb) {
        if (!pb.mainL || !pb.mainR || pb.numSamples <= 0) return;

        const int N = pb.numSamples;
        bool runClose = !params_.busBypass[0] && params_.busGain[0] > 0.0001f;
        bool runRoom  = !params_.busBypass[1] && params_.busGain[1] > 0.0001f;
        bool runHall  = !params_.busBypass[2] && params_.busGain[2] > 0.0001f;
        bool runSub   = !params_.busBypass[3] && params_.busGain[3] > 0.0001f;

        std::unique_lock<std::mutex> lock(stateMutex_, std::try_to_lock);
        if (!lock.owns_lock() && !pb.offlineRender) {
            std::fill(pb.mainL, pb.mainL + N, 0.0f);
            std::fill(pb.mainR, pb.mainR + N, 0.0f);
            return;
        }
        if (!lock.owns_lock() && pb.offlineRender) lock.lock();

        // 1. Advance Sample-Accurate Performance Scheduler (CRESC/SWELL/FLAM/ROLL/REPEAT/RANDOM TIME)
        bool hasPendingPerf = advancePerformanceSchedulerLocked(N);

        // 2. Collect ONLY active voices once per block
        Voice* activeList[kMaxVoices];
        int activeCount = 0;
        for (auto& v : voices_) {
            if (v.active && v.primaryBuf && v.primLen >= 4) {
                activeList[activeCount++] = &v;
            }
        }

        if (activeCount == 0 && !hasPendingPerf && idleSleeping_.load(std::memory_order_relaxed)) {
            std::fill(pb.mainL, pb.mainL + N, 0.0f);
            std::fill(pb.mainR, pb.mainR + N, 0.0f);
            for (int b = 0; b < 4; ++b) {
                if (pb.auxActive[b] && pb.auxL[b] && pb.auxR[b]) {
                    std::fill(pb.auxL[b], pb.auxL[b] + N, 0.0f);
                    std::fill(pb.auxR[b], pb.auxR[b] + N, 0.0f);
                }
            }
            activeVoices_.store(0, std::memory_order_relaxed);
            return;
        }

        ensureScratch(N);
        float* cL = scratchCloseL_.data(); float* cR = scratchCloseR_.data();
        float* rrL = scratchRoomRealL_.data(); float* rrR = scratchRoomRealR_.data();
        float* srL = scratchSendRoomL_.data(); float* srR = scratchSendRoomR_.data();
        float* hrL = scratchHallRealL_.data(); float* hrR = scratchHallRealR_.data();
        float* shL = scratchSendHallL_.data(); float* shR = scratchSendHallR_.data();
        float* sbL = scratchSubRealL_.data();  float* sbR = scratchSubRealR_.data();
        float* ssL = scratchSendSubL_.data();  float* ssR = scratchSendSubR_.data();

        std::fill(cL, cL + N, 0.0f); std::fill(cR, cR + N, 0.0f);
        if (runRoom) {
            std::fill(rrL, rrL + N, 0.0f); std::fill(rrR, rrR + N, 0.0f);
            std::fill(srL, srL + N, 0.0f); std::fill(srR, srR + N, 0.0f);
        }
        if (runHall) {
            std::fill(hrL, hrL + N, 0.0f); std::fill(hrR, hrR + N, 0.0f);
            std::fill(shL, shL + N, 0.0f); std::fill(shR, shR + N, 0.0f);
        }
        if (runSub) {
            std::fill(sbL, sbL + N, 0.0f); std::fill(sbR, sbR + N, 0.0f);
            std::fill(ssL, ssL + N, 0.0f); std::fill(ssR, ssR + N, 0.0f);
        }

        if (runRoom && !wasRoomRun_) roomBus_.reset();
        wasRoomRun_ = runRoom;
        if (runHall && !wasHallRun_) hallBus_.reset();
        wasHallRun_ = runHall;

        const double curBpm = hostBpm_.load(std::memory_order_relaxed);
        const bool stageActive = params_.stageOn;

        int remainingActive = 0;
        for (int vi = 0; vi < activeCount; ++vi) {
            Voice& v = *activeList[vi];
            const double regionLen = std::max(8.0, v.endFrame - v.startFrame);
            const float depth = stageActive ? std::clamp(v.stageDepth, 0.0f, 1.0f) : 0.0f;
            const float closeDryScale = 1.0f - depth * 0.62f;
            const float roomDepthSend = (stageActive ? (0.35f + depth * 1.15f) : 0.55f) * v.velSpaceSend;
            const float hallDepthSend = (stageActive ? (0.20f + depth * 1.85f) : 0.45f) * v.velSpaceSend;
            const bool needRoomSend = !v.hasRealRoom && v.synthRoom && runRoom;
            const bool needHallSend = !v.hasRealHall && v.synthHall && runHall;
            const bool needSubSend  = !v.hasRealSub  && v.synthSub  && runSub;
            const bool needRealRoom = v.hasRealRoom && runRoom;
            const bool needRealHall = v.hasRealHall && runHall;
            const bool needRealSub  = v.hasRealSub  && runSub;
            const bool hasExtraDsp  = v.useToneEq || v.useFormant || v.useRrShelf || v.useVelLpf || v.useVelThin || v.useVelCrack || (v.velDrive > 0.01f) || (stageActive && v.useStageLpf);
            const float panL = stageActive ? v.panL : 0.70710678f;
            const float panR = stageActive ? v.panR : 0.70710678f;

            // Dynamically track DAW tempo for BPM-Synced loops (BpmBeat & BpmPitch)
            double stepPitchRatio = v.pitchRatio;
            if (v.loopMode == LoopMode::BpmBeat || v.loopMode == LoopMode::BpmPitch) {
                const auto& sl = slots_[v.slotIndex];
                float bars = syncBarIndexToBars(sl.syncBarIdx);
                float mult = (sl.syncRateIdx == 0) ? 0.5f : ((sl.syncRateIdx == 2) ? 2.0f : 1.0f);
                double targetLoopSec = (bars * 4.0 * 60.0) / std::max(30.0, curBpm * mult);
                double targetLoopSamp = std::max(64.0, targetLoopSec * static_cast<double>(sr_));
                if (v.loopMode == LoopMode::BpmBeat) {
                    v.syncSliceLenHost = std::max(32.0, targetLoopSamp / static_cast<double>(v.syncNumSlices));
                } else {
                    stepPitchRatio = std::clamp((regionLen / targetLoopSamp) * v.userPitchMul, 0.125, 8.0);
                    v.unitPitch = false;
                }
            }

            for (int n = 0; n < N; ++n) {
                if (v.choking) {
                    v.chokeFade -= v.chokeDec;
                    if (v.chokeFade <= 0.0f) { v.active = false; break; }
                }

                float sliceEndFade = 1.0f;
                // Handle BpmBeat (Glitch-Free Beat-Slice), BpmPitch (Smooth Tape Sync) & Free Loop
                if (v.loopMode == LoopMode::BpmBeat) {
                    v.syncSliceClock += 1.0;
                    if (v.syncSliceClock >= v.syncSliceLenHost) {
                        v.syncSliceClock -= v.syncSliceLenHost;
                        v.syncPrevPlayPos = v.playPos;
                        bool prevWasSilent = v.syncSliceSilent;
                        v.syncCurSlice = (v.syncCurSlice + 1) % v.syncNumSlices;
                        double sStart = v.startFrame + static_cast<double>(v.syncCurSlice) * v.syncSliceLenSrc;
                        v.playPos = sStart;
                        v.syncSliceEndFrame = std::min(v.endFrame, sStart + v.syncSliceLenSrc);
                        v.syncSliceSilent = false;
                        // Only crossfade with previous slice if previous slice was still audibly running
                        v.syncXfade = prevWasSilent ? 1.0f : 0.0f;
                    }
                    if (v.playPos >= v.syncSliceEndFrame) {
                        // Cleanly finished this beat slice BEFORE next beat (e.g. 150 BPM -> 80 BPM):
                        // Stay silent until exact next beat arrives -> ZERO stutter, ZERO double hits!
                        v.syncSliceSilent = true;
                        sliceEndFade = 0.0f;
                    } else {
                        double remSlice = v.syncSliceEndFrame - v.playPos;
                        if (v.syncSliceFadeFrames > 1.0 && remSlice < v.syncSliceFadeFrames) {
                            sliceEndFade = std::clamp(static_cast<float>(remSlice / v.syncSliceFadeFrames), 0.0f, 1.0f);
                        }
                        double fromSliceStart = v.playPos - (v.startFrame + static_cast<double>(v.syncCurSlice) * v.syncSliceLenSrc);
                        double deClick = std::min(88.0, v.syncSliceLenSrc * 0.08);
                        if (deClick > 1.0 && fromSliceStart >= 0.0 && fromSliceStart < deClick && v.syncXfade >= 0.99f) {
                            sliceEndFade *= static_cast<float>(fromSliceStart / deClick);
                        }
                    }
                } else if (v.loopMode == LoopMode::BpmPitch || v.loopMode == LoopMode::Free) {
                    if (v.playPos >= v.endFrame) {
                        v.syncPrevPlayPos = v.endFrame - 1.0;
                        v.playPos = v.startFrame + std::fmod(v.playPos - v.startFrame, regionLen);
                        v.syncXfade = 0.0f;
                    }
                } else {
                    double relPos = v.playPos - v.startFrame;
                    if (relPos < 0.0 || relPos >= regionLen) {
                        v.active = false;
                        break;
                    }
                }

                // True DirectWave / Kontakt Envelope: Attack -> Decay (if < FULL) + Release (on Note-Off if < FULL)
                if (!v.releasing) {
                    if (!v.decaying) {
                        if (v.envVal < 1.0) v.envVal = std::min(1.0, v.envVal + v.attackInc);
                        if (v.loopMode == LoopMode::Off && v.elapsedHostSamples >= v.decayStartFrame) {
                            v.decaying = true;
                        }
                    } else {
                        v.envVal *= v.decayMul;
                        if (v.envVal <= 0.0005) { v.active = false; break; }
                    }
                } else {
                    v.envVal *= v.releaseMul;
                    if (v.envVal <= 0.0005) { v.active = false; break; }
                }

                float waveEnv = sliceEndFade;
                if (v.loopMode == LoopMode::Off) {
                    double relPos = v.playPos - v.startFrame;
                    if (v.fadeInFrames > 1.0 && relPos < v.fadeInFrames) {
                        float tIn = static_cast<float>(relPos / v.fadeInFrames);
                        waveEnv *= tIn * tIn;
                    }
                    double rem = regionLen - relPos;
                    if (v.fadeOutFrames > 1.0 && rem < v.fadeOutFrames) {
                        float tOut = static_cast<float>(std::max(0.0, rem) / v.fadeOutFrames);
                        waveEnv *= tOut * tOut;
                    }
                }

                if (v.syncSliceSilent) {
                    v.elapsedHostSamples += 1.0;
                    continue;
                }

                float totalGain = static_cast<float>(v.envVal) * waveEnv * v.chokeFade * v.baseGain;

                float sL = 0.0f, sR = 0.0f;
                if (v.unitPitch) {
                    size_t idx = v.reverse
                        ? static_cast<size_t>(std::clamp<int64_t>(static_cast<int64_t>(v.primLen - 1) - static_cast<int64_t>(v.playPos), 0, static_cast<int64_t>(v.primLen - 1)))
                        : static_cast<size_t>(std::clamp<int64_t>(static_cast<int64_t>(v.playPos), 0, static_cast<int64_t>(v.primLen - 1)));
                    sL = v.primL[idx];
                    sR = v.isMono ? sL : v.primR[idx];
                } else {
                    if (!readHermite(*v.primaryBuf, v.playPos, v.reverse, sL, sR)) {
                        if (v.loopMode == LoopMode::Off) { v.active = false; break; }
                    }
                }

                // Seamless 5ms micro-crossfade across loop / beat-slice transitions (zero clicks!)
                if (v.loopMode != LoopMode::Off && v.syncXfade < 1.0f) {
                    float oL = 0.0f, oR = 0.0f;
                    if (readHermite(*v.primaryBuf, v.syncPrevPlayPos, v.reverse, oL, oR)) {
                        float a = v.syncXfade;
                        sL = oL * (1.0f - a) + sL * a;
                        sR = oR * (1.0f - a) + sR * a;
                    }
                    v.syncPrevPlayPos += stepPitchRatio;
                    v.syncXfade = std::min(1.0f, v.syncXfade + v.syncXfadeInc);
                }

                // Mono Voice Fast-Path: run per-voice filters ONCE when mono (saves ~50% voice DSP CPU!)
                if (hasExtraDsp) {
                    if (v.isMono) {
                        if (v.useToneEq)   sL = v.toneHiL.process(v.toneLowL.process(sL));
                        if (v.useFormant)  sL = v.formantL.process(sL);
                        if (v.useRrShelf)  sL = v.rrShelfL.process(sL);
                        if (v.useVelLpf)   sL = v.velLpfL.process(sL);
                        if (v.useVelThin)  sL = v.velThinL.process(sL);
                        if (v.useVelCrack) sL = v.velCrackL.process(sL);
                        if (v.velDrive > 0.01f) {
                            float d = 1.0f + v.velDrive * 1.8f;
                            sL = fastTanh(sL * d) / d * 1.18f;
                        }
                        if (stageActive && v.useStageLpf) sL = v.stageLpfL.process(sL);
                        sR = sL;
                    } else {
                        if (v.useToneEq) {
                            sL = v.toneHiL.process(v.toneLowL.process(sL));
                            sR = v.toneHiR.process(v.toneLowR.process(sR));
                        }
                        if (v.useFormant) {
                            sL = v.formantL.process(sL);
                            sR = v.formantR.process(sR);
                        }
                        if (v.useRrShelf) {
                            sL = v.rrShelfL.process(sL);
                            sR = v.rrShelfR.process(sR);
                        }
                        if (v.useVelLpf) {
                            sL = v.velLpfL.process(sL);
                            sR = v.velLpfR.process(sR);
                        }
                        if (v.useVelThin) {
                            sL = v.velThinL.process(sL);
                            sR = v.velThinR.process(sR);
                        }
                        if (v.useVelCrack) {
                            sL = v.velCrackL.process(sL);
                            sR = v.velCrackR.process(sR);
                        }
                        if (v.velDrive > 0.01f) {
                            float d = 1.0f + v.velDrive * 1.8f;
                            sL = fastTanh(sL * d) / d * 1.18f;
                            sR = fastTanh(sR * d) / d * 1.18f;
                        }
                        if (stageActive && v.useStageLpf) {
                            sL = v.stageLpfL.process(sL);
                            sR = v.stageLpfR.process(sR);
                        }
                    }
                }

                float stagedL = sL * totalGain * panL;
                float stagedR = sR * totalGain * panR;

                cL[n] += stagedL * closeDryScale;
                cR[n] += stagedR * closeDryScale;

                if (needRealRoom) {
                    float rl = 0.0f, rr = 0.0f;
                    if (readHermite(*v.micBufs[1], v.playPos, v.reverse, rl, rr)) {
                        rrL[n] += rl * totalGain * panL * roomDepthSend;
                        rrR[n] += rr * totalGain * panR * roomDepthSend;
                    }
                } else if (needRoomSend) {
                    srL[n] += stagedL * roomDepthSend;
                    srR[n] += stagedR * roomDepthSend;
                }

                if (needRealHall) {
                    float hl = 0.0f, hr = 0.0f;
                    if (readHermite(*v.micBufs[2], v.playPos, v.reverse, hl, hr)) {
                        hrL[n] += hl * totalGain * panL * hallDepthSend;
                        hrR[n] += hr * totalGain * panR * hallDepthSend;
                    }
                } else if (needHallSend) {
                    shL[n] += stagedL * hallDepthSend;
                    shR[n] += stagedR * hallDepthSend;
                }

                if (needRealSub) {
                    float ll = 0.0f, lr = 0.0f;
                    if (readHermite(*v.micBufs[3], v.playPos, v.reverse, ll, lr)) {
                        float m = 0.5f * (ll + lr) * totalGain;
                        sbL[n] += m; sbR[n] += m;
                    }
                } else if (needSubSend) {
                    ssL[n] += stagedL; ssR[n] += stagedR;
                }

                if (v.pitchSnapCents > 0.05f) {
                    v.playPos += stepPitchRatio * (1.0 + static_cast<double>(v.pitchSnapCents) * 0.00057762);
                    v.pitchSnapCents *= v.pitchSnapDecay;
                } else {
                    v.playPos += stepPitchRatio;
                }
                v.elapsedHostSamples += 1.0;
            }
            if (v.active) ++remainingActive;
        }

        // Mix 4 Mic Buses + Master FX + Multi-Out Aux peak tracking
        float blockPeak = 0.0f;
        const float g0 = params_.busGain[0], g1 = params_.busGain[1], g2 = params_.busGain[2], g3 = params_.busGain[3];

        for (int n = 0; n < N; ++n) {
            float busL[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
            float busR[4] = { 0.0f, 0.0f, 0.0f, 0.0f };

            if (runClose) { busL[0] = cL[n] * g0; busR[0] = cR[n] * g0; }
            if (runRoom) {
                float sL = 0.0f, sR = 0.0f;
                roomBus_.process(srL[n], srR[n], sL, sR);
                busL[1] = (rrL[n] + sL) * g1;
                busR[1] = (rrR[n] + sR) * g1;
            }
            if (runHall) {
                float sL = 0.0f, sR = 0.0f;
                hallBus_.process(shL[n], shR[n], sL, sR);
                busL[2] = (hrL[n] + sL) * g2;
                busR[2] = (hrR[n] + sR) * g2;
            }
            if (runSub) {
                float sL = 0.0f, sR = 0.0f;
                subBus_.process(ssL[n], ssR[n], sL, sR);
                busL[3] = (sbL[n] + sL) * g3;
                busR[3] = (sbR[n] + sR) * g3;
            }

            float mainL = 0.0f, mainR = 0.0f;
            for (int b = 0; b < 4; ++b) {
                if (pb.auxActive[b] && pb.auxL[b] && pb.auxR[b]) {
                    pb.auxL[b][n] = busL[b]; pb.auxR[b][n] = busR[b];
                    float auxPk = std::max(std::fabs(busL[b]), std::fabs(busR[b]));
                    if (auxPk > blockPeak) blockPeak = auxPk;
                } else {
                    mainL += busL[b]; mainR += busR[b];
                }
            }

            masterFx_.process(mainL, mainR, params_.fx);
            pb.mainL[n] = mainL;
            pb.mainR[n] = mainR;
            float mPk = std::max(std::fabs(mainL), std::fabs(mainR));
            if (mPk > blockPeak) blockPeak = mPk;
        }

        activeVoices_.store(remainingActive, std::memory_order_relaxed);
        if (remainingActive == 0 && !hasPendingPerf && blockPeak < 1e-5f) {
            idleSamples_ += N;
            if (idleSamples_ > static_cast<int>(sr_ * 0.25f)) {
                idleSleeping_.store(true, std::memory_order_relaxed);
            }
        } else {
            idleSamples_ = 0;
            idleSleeping_.store(false, std::memory_order_relaxed);
        }
    }

private:
    void ensureScratch(int n) {
        if (static_cast<int>(scratchCloseL_.size()) >= n) return;
        size_t sz = static_cast<size_t>(std::max(n, 2048));
        scratchCloseL_.assign(sz, 0.0f);    scratchCloseR_.assign(sz, 0.0f);
        scratchRoomRealL_.assign(sz, 0.0f); scratchRoomRealR_.assign(sz, 0.0f);
        scratchSendRoomL_.assign(sz, 0.0f); scratchSendRoomR_.assign(sz, 0.0f);
        scratchHallRealL_.assign(sz, 0.0f); scratchHallRealR_.assign(sz, 0.0f);
        scratchSendHallL_.assign(sz, 0.0f); scratchSendHallR_.assign(sz, 0.0f);
        scratchSubRealL_.assign(sz, 0.0f);  scratchSubRealR_.assign(sz, 0.0f);
        scratchSendSubL_.assign(sz, 0.0f);  scratchSendSubR_.assign(sz, 0.0f);
    }

    float nextRand01() {
        rngState_ = rngState_ * 1664525u + 1013904223u;
        return static_cast<float>((rngState_ >> 8) & 0xFFFFFFu) / 16777216.0f;
    }

    float shapeSlotVelocity(const SlotConfig& s, float rawVel01) const {
        float v = rawVel01;
        if (params_.velCurve == VelocityCurve::Soft) v = std::pow(v, 0.65f);
        else if (params_.velCurve == VelocityCurve::Hard) v = std::pow(v, 1.55f);
        // Apply per-key Visual Velocity Curve (Min / Max / Bend)
        float expPow = std::pow(2.5f, std::clamp(s.perf.velCurveBend, -1.0f, 1.0f));
        float curved = std::pow(std::clamp(v, 0.001f, 1.0f), expPow);
        float lo = std::clamp(s.perf.velCurveMin, 0.0f, 0.90f);
        float hi = std::clamp(s.perf.velCurveMax, lo + 0.05f, 1.0f);
        return std::clamp(lo + curved * (hi - lo), 0.01f, 1.0f);
    }

    int computeHumanizeDelaySamples(float randTime01) {
        if (randTime01 <= 0.005f) return 0;
        float ms = nextRand01() * randTime01 * 25.0f;
        return static_cast<int>(ms * 0.001f * sr_);
    }

    float applyHumanizeVel(float vel01, float slotRandVel01) {
        float totalR = slotRandVel01 + (params_.globalVelRand ? 0.25f : 0.0f);
        if (totalR <= 0.005f) return vel01;
        float delta = (nextRand01() * 2.0f - 1.0f) * std::min(0.35f, totalR * 0.25f);
        return std::clamp(vel01 + delta, 0.02f, 1.0f);
    }

    void scheduleHitLocked(int slotIdx, int midiNote, float vel01, int delaySamples) {
        for (auto& sh : schedHits_) {
            if (!sh.active) {
                sh.active = true;
                sh.slotIdx = slotIdx;
                sh.midiNote = midiNote;
                sh.vel01 = std::clamp(vel01, 0.01f, 1.0f);
                sh.samplesRemaining = std::max(0, delaySamples);
                return;
            }
        }
    }

    double repeatRateIdxToBeatFraction(float rate01) const {
        static constexpr double kDivs[6] = { 1.0, 0.5, 1.0 / 3.0, 0.25, 1.0 / 6.0, 0.125 }; // 1/4, 1/8, 1/8T, 1/16, 1/16T, 1/32
        int idx = std::clamp(static_cast<int>(std::round(rate01 * 5.0f)), 0, 5);
        return kDivs[idx];
    }

    void triggerPerformanceLocked(int sIdx, int midiNote, float effVel) {
        const auto& s = slots_[sIdx];
        const auto& pf = s.perf;
        const double bpm = std::max(30.0, hostBpm_.load(std::memory_order_relaxed));
        const double beatSamp = (60.0 / bpm) * static_cast<double>(sr_);

        if (pf.perfMode == PerfMode::Flam) {
            // Soft grace note immediately, main hit 8..55 ms later
            float graceVel = std::clamp(effVel * (0.28f + pf.perfAmt * 0.55f), 0.05f, 0.95f);
            double flamMs = 8.0 + (1.0 - std::clamp(pf.perfRate, 0.0f, 1.0f)) * 47.0;
            int mainDelay = static_cast<int>(flamMs * 0.001 * sr_) + computeHumanizeDelaySamples(pf.randTime);
            fireSlotHitLocked(sIdx, midiNote, applyHumanizeVel(graceVel, pf.randVel));
            scheduleHitLocked(sIdx, midiNote, applyHumanizeVel(effVel, pf.randVel), mainDelay);
            return;
        }

        if (pf.perfMode == PerfMode::Cresc || pf.perfMode == PerfMode::Swell) {
            static constexpr double kLenBars[4] = { 0.25, 0.5, 1.0, 2.0 };
            double bars = kLenBars[std::clamp(pf.perfLengthIdx, 0, 3)];
            double totalSamp = bars * 4.0 * beatSamp;
            double stepBeats = 0.125 + (1.0 - std::clamp(pf.perfRate, 0.0f, 1.0f)) * 0.375; // 1/32 .. 1/8
            double stepSamp = std::max(static_cast<double>(sr_) * 0.035, stepBeats * beatSamp);
            int numHits = std::clamp(static_cast<int>(totalSamp / stepSamp), 2, 24);
            for (int k = 0; k < numHits; ++k) {
                float u = static_cast<float>(k) / static_cast<float>(std::max(1, numHits - 1));
                float shape = 1.0f;
                if (pf.perfMode == PerfMode::Cresc) {
                    float floorV = std::clamp(1.0f - pf.perfAmt * 0.85f, 0.10f, 1.0f);
                    shape = floorV + (1.0f - floorV) * (u * u);
                } else {
                    float floorV = std::clamp(1.0f - pf.perfAmt * 0.85f, 0.10f, 1.0f);
                    float env = std::sin(u * kPi);
                    shape = floorV + (1.0f - floorV) * env;
                }
                int dSamp = static_cast<int>(k * stepSamp) + computeHumanizeDelaySamples(pf.randTime);
                float hv = applyHumanizeVel(effVel * shape, pf.randVel);
                if (dSamp <= 0) fireSlotHitLocked(sIdx, midiNote, hv);
                else scheduleHitLocked(sIdx, midiNote, hv, dSamp);
            }
            return;
        }

        if (pf.perfMode == PerfMode::Roll) {
            fireSlotHitLocked(sIdx, midiNote, applyHumanizeVel(effVel, pf.randVel));

            HeldPerfState* slotHp = nullptr;
            for (auto& hp : heldPerfs_) {
                if (hp.active && hp.slotIdx == sIdx && hp.midiNote == midiNote) { slotHp = &hp; break; }
            }
            if (!slotHp) {
                for (auto& hp : heldPerfs_) if (!hp.active) { slotHp = &hp; break; }
            }
            if (slotHp) {
                bool rollSync = (pf.perfRollSource != 0);
                double stepSamp = rollSync
                    ? std::max(static_cast<double>(sr_) * 0.028, repeatRateIdxToBeatFraction(pf.perfRate) * beatSamp)
                    : ((35.0 + (1.0 - std::clamp(pf.perfRate, 0.0f, 1.0f)) * 165.0) * 0.001 * sr_);
                slotHp->active = true;
                slotHp->slotIdx = sIdx;
                slotHp->midiNote = midiNote;
                slotHp->baseVel = effVel;
                slotHp->stepCount = 1;
                slotHp->samplesUntilNext = stepSamp;
            }
            return;
        }

        if (pf.perfMode == PerfMode::Repeat) {
            static constexpr int kRepLens[6] = { 2, 3, 4, 6, 8, 16 };
            int nHits = kRepLens[std::clamp(pf.perfLengthIdx, 0, 5)];
            double stepSamp = std::max(static_cast<double>(sr_) * 0.030, repeatRateIdxToBeatFraction(pf.perfRate) * beatSamp);

            auto calcRepeatVel = [&](int idx, int total) -> float {
                float u = (total > 1) ? (static_cast<float>(idx) / static_cast<float>(total - 1)) : 1.0f;
                float amt = std::clamp(pf.perfAmt, 0.0f, 1.0f);
                float gain = 1.0f;
                if (pf.perfRepeatAccent == 1)      gain = (1.0f - amt * 0.75f) + amt * 0.75f * u;           // UP
                else if (pf.perfRepeatAccent == 2) gain = 1.0f - amt * 0.75f * u;                            // DOWN
                else if (pf.perfRepeatAccent == 3) gain = (idx == 0) ? 1.0f : (1.0f - amt * 0.65f);          // FIRST
                else if (pf.perfRepeatAccent == 4) gain = (idx == total - 1) ? 1.0f : (1.0f - amt * 0.65f);  // LAST
                if (pf.perfRepeatRamp) gain = 1.15f - gain * 0.65f;
                return std::clamp(effVel * gain, 0.05f, 1.0f);
            };

            if (pf.perfRepeatLoop) {
                fireSlotHitLocked(sIdx, midiNote, applyHumanizeVel(calcRepeatVel(0, nHits), pf.randVel));
                HeldPerfState* slotHp = nullptr;
                for (auto& hp : heldPerfs_) {
                    if (hp.active && hp.slotIdx == sIdx && hp.midiNote == midiNote) { slotHp = &hp; break; }
                }
                if (!slotHp) {
                    for (auto& hp : heldPerfs_) if (!hp.active) { slotHp = &hp; break; }
                }
                if (slotHp) {
                    slotHp->active = true;
                    slotHp->slotIdx = sIdx;
                    slotHp->midiNote = midiNote;
                    slotHp->baseVel = effVel;
                    slotHp->stepCount = 1;
                    slotHp->samplesUntilNext = stepSamp;
                }
            } else {
                for (int k = 0; k < nHits; ++k) {
                    int dSamp = static_cast<int>(k * stepSamp) + computeHumanizeDelaySamples(pf.randTime);
                    float hv = applyHumanizeVel(calcRepeatVel(k, nHits), pf.randVel);
                    if (dSamp <= 0) fireSlotHitLocked(sIdx, midiNote, hv);
                    else scheduleHitLocked(sIdx, midiNote, hv, dSamp);
                }
            }
        }
    }

    bool advancePerformanceSchedulerLocked(int numSamples) {
        bool anyPending = false;
        for (auto& sh : schedHits_) {
            if (!sh.active) continue;
            sh.samplesRemaining -= numSamples;
            if (sh.samplesRemaining <= 0) {
                sh.active = false;
                fireSlotHitLocked(sh.slotIdx, sh.midiNote, sh.vel01);
            } else {
                anyPending = true;
            }
        }

        const double bpm = std::max(30.0, hostBpm_.load(std::memory_order_relaxed));
        const double beatSamp = (60.0 / bpm) * static_cast<double>(sr_);

        for (auto& hp : heldPerfs_) {
            if (!hp.active) continue;
            anyPending = true;
            hp.samplesUntilNext -= static_cast<double>(numSamples);
            if (hp.samplesUntilNext <= 0.0) {
                const auto& s = slots_[hp.slotIdx];
                const auto& pf = s.perf;
                if (!pf.perfOn) { hp.active = false; continue; }

                if (pf.perfMode == PerfMode::Roll) {
                    fireSlotHitLocked(hp.slotIdx, hp.midiNote, applyHumanizeVel(hp.baseVel, pf.randVel));
                    bool rollSync = (pf.perfRollSource != 0);
                    double baseSamp = rollSync
                        ? std::max(static_cast<double>(sr_) * 0.028, repeatRateIdxToBeatFraction(pf.perfRate) * beatSamp)
                        : ((35.0 + (1.0 - std::clamp(pf.perfRate, 0.0f, 1.0f)) * 165.0) * 0.001 * sr_);
                    double jitterSamp = (nextRand01() - 0.5) * pf.randTime * 10.0 * 0.001 * sr_;
                    hp.samplesUntilNext = std::max(static_cast<double>(sr_) * 0.025, baseSamp + jitterSamp);
                    ++hp.stepCount;
                } else if (pf.perfMode == PerfMode::Repeat && pf.perfRepeatLoop) {
                    static constexpr int kRepLens[6] = { 2, 3, 4, 6, 8, 16 };
                    int nHits = kRepLens[std::clamp(pf.perfLengthIdx, 0, 5)];
                    int idx = hp.stepCount % nHits;
                    float u = (nHits > 1) ? (static_cast<float>(idx) / static_cast<float>(nHits - 1)) : 1.0f;
                    float amt = std::clamp(pf.perfAmt, 0.0f, 1.0f);
                    float gain = 1.0f;
                    if (pf.perfRepeatAccent == 1)      gain = (1.0f - amt * 0.75f) + amt * 0.75f * u;
                    else if (pf.perfRepeatAccent == 2) gain = 1.0f - amt * 0.75f * u;
                    else if (pf.perfRepeatAccent == 3) gain = (idx == 0) ? 1.0f : (1.0f - amt * 0.65f);
                    else if (pf.perfRepeatAccent == 4) gain = (idx == nHits - 1) ? 1.0f : (1.0f - amt * 0.65f);
                    if (pf.perfRepeatRamp) gain = 1.15f - gain * 0.65f;
                    fireSlotHitLocked(hp.slotIdx, hp.midiNote, applyHumanizeVel(std::clamp(hp.baseVel * gain, 0.05f, 1.0f), pf.randVel));
                    double stepSamp = std::max(static_cast<double>(sr_) * 0.030, repeatRateIdxToBeatFraction(pf.perfRate) * beatSamp);
                    hp.samplesUntilNext = stepSamp;
                    ++hp.stepCount;
                } else {
                    hp.active = false;
                }
            }
        }
        return anyPending;
    }

    static bool readHermite(const AudioBuffer& buf, double pos, bool rev, float& outL, float& outR) {
        size_t n = buf.numFrames();
        if (n < 4) return false;
        double maxIdx = static_cast<double>(n - 1);
        double idxF = rev ? (maxIdx - pos) : pos;
        if (idxF < 0.0 || idxF > maxIdx) return false;

        int i1 = std::min(static_cast<int>(idxF), static_cast<int>(n - 1));
        float t = static_cast<float>(idxF - static_cast<double>(i1));
        if (t <= 1e-6f) {
            outL = buf.sampleL(static_cast<size_t>(i1));
            outR = buf.sampleR(static_cast<size_t>(i1));
            return true;
        }
        int i0 = std::max(0, i1 - 1);
        int i2 = std::min(static_cast<int>(n - 1), i1 + 1);
        int i3 = std::min(static_cast<int>(n - 1), i1 + 2);

        auto hermite = [&](const float* ch) -> float {
            float y0 = ch[i0], y1 = ch[i1], y2 = ch[i2], y3 = ch[i3];
            float c0 = y1;
            float c1 = 0.5f * (y2 - y0);
            float c2 = y0 - 2.5f * y1 + 2.0f * y2 - 0.5f * y3;
            float c3 = 0.5f * (y3 - y0) + 1.5f * (y1 - y2);
            return ((c3 * t + c2) * t + c1) * t + c0;
        };
        outL = hermite(buf.left.data());
        outR = buf.isMono ? outL : hermite(buf.right.data());
        return true;
    }

    int selectVelocityLayer(const SlotConfig& s, int vel127, int* outXfadeNeighbor = nullptr, float* outXfadeWeight = nullptr) const {
        if (outXfadeNeighbor) *outXfadeNeighbor = -1;
        if (outXfadeWeight) *outXfadeWeight = 0.0f;

        int populated[kMaxVelLayers];
        int popCount = 0;
        for (int vl = 0; vl < kMaxVelLayers; ++vl) {
            if (!s.velLayers[vl].rrs.empty()) populated[popCount++] = vl;
        }
        if (popCount == 0) return 0;
        if (popCount == 1) return populated[0];

        int bucket = 0;
        if (vel127 > s.velSplits[2]) bucket = 3;
        else if (vel127 > s.velSplits[1]) bucket = 2;
        else if (vel127 > s.velSplits[0]) bucket = 1;
        else bucket = 0;

        int chosen = bucket;
        if (s.velLayers[bucket].rrs.empty()) {
            chosen = populated[0];
            int bestDist = std::abs(chosen - bucket);
            for (int i = 1; i < popCount; ++i) {
                int d = std::abs(populated[i] - bucket);
                if (d < bestDist) { bestDist = d; chosen = populated[i]; }
            }
        }

        // Optional Velocity Crossfade (+/- 6 MIDI velocity units around split points)
        if (s.velXfade && outXfadeNeighbor && outXfadeWeight) {
            constexpr float kXfadeHalf = 6.0f;
            if (chosen < 3 && !s.velLayers[chosen + 1].rrs.empty()) {
                float dist = static_cast<float>(s.velSplits[chosen] - vel127);
                if (dist >= 0.0f && dist < kXfadeHalf) {
                    *outXfadeNeighbor = chosen + 1;
                    *outXfadeWeight = 0.5f * (1.0f - dist / kXfadeHalf);
                }
            }
            if (*outXfadeNeighbor < 0 && chosen > 0 && !s.velLayers[chosen - 1].rrs.empty()) {
                float dist = static_cast<float>(vel127 - s.velSplits[chosen - 1]);
                if (dist >= 0.0f && dist < kXfadeHalf) {
                    *outXfadeNeighbor = chosen - 1;
                    *outXfadeWeight = 0.5f * (1.0f - dist / kXfadeHalf);
                }
            }
        }
        return chosen;
    }

    void fireSlotHitLocked(int slotIdx, int midiNote, float vel01) {
        auto& s = slots_[slotIdx];
        if (!slotHasEffectiveSample(slotIdx)) return;

        // Cross-Key CHOKE GROUP (1..4) + Per-Key VOICE CANCEL (5ms click-free fade)
        float chokeDec = 1.0f / std::max(1.0f, sr_ * 0.005f);
        if (s.chokeGroup > 0) {
            for (auto& v : voices_) {
                if (v.active && v.chokeGroup == s.chokeGroup) {
                    v.choking = true;
                    v.chokeDec = chokeDec;
                }
            }
        }
        if (s.perf.voiceCancel || s.loopMode != LoopMode::Off) {
            for (auto& v : voices_) {
                if (v.active && v.slotIndex == slotIdx) {
                    v.choking = true;
                    v.chokeDec = chokeDec;
                }
            }
        }

        spawnVoice(slotIdx, midiNote, vel01, 0, 1.0f, false);
    }

    void spawnVoice(int slotIdx, int midiNote, float vel, int vlIdx, float layerMixGain, bool isXfadeSecondary) {
        auto& s = slots_[slotIdx];
        int srcIdx = resolveSampleSourceSlot(slotIdx);
        auto& srcSlot = slots_[srcIdx];
        auto& srcLayer = srcSlot.velLayers[vlIdx];
        int numRRs = static_cast<int>(srcLayer.rrs.size());
        if (numRRs <= 0) return;

        int actualVl = vlIdx;
        float borrowGainMatch = 1.0f;
        auto& useSrcLayer = srcSlot.velLayers[actualVl];
        int useNumRRs = static_cast<int>(useSrcLayer.rrs.size());
        if (useNumRRs <= 0) return;

        // Independent per-key 4-Phase RR state even when sharing sample pool!
        int chosenRR = 0;
        if (params_.globalRR && useNumRRs > 1) {
            chosenRR = s.velLayers[actualVl].rrState.next(useNumRRs, rngState_);
        }
        const auto& mm = useSrcLayer.rrs[static_cast<size_t>(chosenRR)];
        auto prim = mm.primarySource();
        if (!prim || prim->numFrames() < 4) return;

        Voice* target = nullptr;
        uint64_t oldestAge = UINT64_MAX;
        for (auto& v : voices_) {
            if (!v.active) { target = &v; break; }
            if (v.age < oldestAge) { oldestAge = v.age; target = &v; }
        }
        if (!target) return;

        // Continuous Organic 1,000-RR Fake RR + Pro 5-Layer Acoustic Fake Velocity
        float rrStrength  = (s.fakeRR && s.loopMode == LoopMode::Off) ? ((useNumRRs <= 2) ? 1.0f : 0.62f) : 0.0f;
        float velStrength = s.fakeVel ? 1.0f : 0.0f;
        bool enableFakeMics = params_.globalFakeMic;

        Voice& v = *target;
        v.active = true;
        v.decaying = false;
        v.releasing = false;
        v.choking = false;
        v.slotIndex = slotIdx;
        v.chokeGroup = s.chokeGroup;
        v.velLayerIndex = actualVl;
        v.rrIndex = chosenRR;
        v.midiNote = midiNote;
        v.reverse = s.reverse;
        v.loopMode = s.loopMode;
        v.micBufs = mm.mics;
        v.primaryBuf = prim;
        v.isMono = prim->isMono || (prim->right.size() != prim->left.size());
        v.primL = prim->left.data();
        v.primR = v.isMono ? prim->left.data() : prim->right.data();
        v.primLen = prim->numFrames();
        v.stageDepth = s.stageY;
        v.stageEnabled = params_.stageOn;
        v.chokeFade = 1.0f;
        v.elapsedHostSamples = 0.0;
        v.age = ++voiceCounter_;

        if (!isXfadeSecondary) {
            lastVoiceSlot_.store(slotIdx, std::memory_order_relaxed);
            lastVoiceVel_.store(vlIdx, std::memory_order_relaxed);
            lastVoiceRR_.store(chosenRR, std::memory_order_relaxed);
            voiceSeq_.fetch_add(1, std::memory_order_relaxed);
        }

        idleSamples_ = 0;
        idleSleeping_.store(false, std::memory_order_relaxed);

        double totalF = static_cast<double>(v.primLen);
        v.startFrame = std::min(std::max(0.0, totalF - 4.0), std::clamp(static_cast<double>(mm.startNorm), 0.0, 0.98) * totalF);
        v.endFrame   = std::min(totalF, std::max(v.startFrame + 4.0, std::clamp(static_cast<double>(mm.endNorm), 0.02, 1.0) * totalF));
        double regLen = std::max(8.0, v.endFrame - v.startFrame);
        v.fadeInFrames  = std::clamp(static_cast<double>(mm.fadeInNorm), 0.0, 0.5) * regLen;
        v.fadeOutFrames = std::clamp(static_cast<double>(mm.fadeOutNorm), 0.0, 0.5) * regLen;

        // Continuous Organic Left/Right Hand Fake RR (non-repeating micro-variations -> 1,000+ RR feel!)
        int handSign = ((s.fakeRRStep & 1) == 0) ? 1 : -1;
        if (!isXfadeSecondary) ++s.fakeRRStep;

        float rrPitchCents = 0.0f;
        float rrFormantHz  = 600.0f;
        float rrFormantDb  = 0.0f;
        float rrShelfDb    = 0.0f;
        float rrPanNudge   = 0.0f;
        float rrMicroGain  = 1.0f;
        float rrStartMs    = 0.0f;
        if (rrStrength > 0.01f) {
            float r1 = nextRand01(); // 0..1
            float r2 = nextRand01();
            float r3 = nextRand01();
            float r4 = nextRand01();
            float r5 = nextRand01();
            rrPitchCents = static_cast<float>(handSign) * (4.0f + r1 * 14.0f) * rrStrength; // +/- 4..18 cents
            rrFormantHz  = 320.0f + r2 * 930.0f;                                            // 320..1250 Hz
            rrFormantDb  = static_cast<float>(handSign) * (1.2f + r3 * 2.0f) * rrStrength;  // +/- 1.2..3.2 dB
            rrShelfDb    = static_cast<float>(-handSign) * (1.0f + r4 * 2.2f) * rrStrength; // +/- 1.0..3.2 dB
            rrPanNudge   = static_cast<float>(handSign) * (0.018f + r5 * 0.028f) * rrStrength;
            rrMicroGain  = 1.0f + ((r3 - 0.5f) * 0.16f) * rrStrength;                       // +/- ~0.8 dB
            rrStartMs    = r5 * 1.4f * rrStrength;                                          // 0..1.4 ms
        }

        float effStageX = std::clamp(s.stageX + rrPanNudge, -1.0f, 1.0f);
        if (std::fabs(effStageX) < 0.005f) {
            v.panL = 0.70710678f;
            v.panR = 0.70710678f;
        } else {
            float pan01 = (effStageX + 1.0f) * 0.5f;
            v.panL = std::cos(pan01 * kPi * 0.5f);
            v.panR = std::sin(pan01 * kPi * 0.5f);
        }

        v.useStageLpf = (s.stageY > 0.01f);
        if (v.useStageLpf) {
            float depthCutoff = 19500.0f - std::clamp(s.stageY, 0.0f, 1.0f) * 12500.0f;
            v.stageLpfL.setLowPass(sr_, depthCutoff); v.stageLpfR.setLowPass(sr_, depthCutoff);
            v.stageLpfL.reset(); v.stageLpfR.reset();
        }

        v.useToneEq = (std::fabs(s.toneLowDb) > 0.05f || std::fabs(s.toneHighDb) > 0.05f);
        if (v.useToneEq) {
            v.toneLowL.setPeaking(sr_, 110.0f, 0.8f, s.toneLowDb);
            v.toneLowR.setPeaking(sr_, 110.0f, 0.8f, s.toneLowDb);
            v.toneHiL.setHighShelf(sr_, 5500.0f, s.toneHighDb);
            v.toneHiR.setHighShelf(sr_, 5500.0f, s.toneHighDb);
            v.toneLowL.reset(); v.toneLowR.reset(); v.toneHiL.reset(); v.toneHiR.reset();
        }

        // Pitch: User Pitch + Organic Fake RR Drift + Soft-Hit Pitch Drop + Hard-Hit 20ms Pitch-Snap!
        double sampleRateRatio = static_cast<double>(prim->sampleRate) / static_cast<double>(sr_);
        double centsOffset = static_cast<double>(rrPitchCents);
        if (velStrength > 0.01f && vel < 0.52f) {
            centsOffset -= (1.0 - (vel / 0.52)) * 22.0 * velStrength;
        }
        double totalSemi = static_cast<double>(s.pitchSemitones) + centsOffset / 100.0;
        v.userPitchMul = (std::fabs(totalSemi) < 1e-4) ? 1.0 : std::pow(2.0, totalSemi / 12.0);
        v.pitchRatio = sampleRateRatio * v.userPitchMul;

        // Layer 2 of Pro Fake Vel: Hard-Hit Acoustic Drumhead Pitch-Snap (decays over ~20ms)
        if (velStrength > 0.05f && vel > 0.72f && s.loopMode == LoopMode::Off) {
            v.pitchSnapCents = ((vel - 0.72f) / 0.28f) * 28.0f * velStrength;
            v.pitchSnapDecay = fastExp(-1.0f / std::max(8.0f, sr_ * 0.008f)); // ~20ms to fade out
        } else {
            v.pitchSnapCents = 0.0f;
            v.pitchSnapDecay = 0.996f;
        }
        v.unitPitch = (std::fabs(v.pitchRatio - 1.0) < 1e-6) && (v.pitchSnapCents <= 0.05f);

        double rrStartOffset = (rrStrength > 0.01f && !s.reverse && s.loopMode == LoopMode::Off)
            ? (static_cast<double>(rrStartMs) * 0.001 * prim->sampleRate) : 0.0;
        v.playPos = std::min(v.endFrame - 4.0, v.startFrame + rrStartOffset);

        // Initialize Glitch-Free BPM-Sync Loop state
        v.syncXfade = 1.0f;
        v.syncXfadeInc = 1.0f / std::max(16.0f, sr_ * 0.005f);
        v.syncPrevPlayPos = v.playPos;
        v.syncSliceSilent = false;
        v.syncSliceEndFrame = v.endFrame;
        v.syncSliceFadeFrames = 0.0;
        if (s.loopMode == LoopMode::BpmBeat) {
            float bars = syncBarIndexToBars(s.syncBarIdx);
            float mult = (s.syncRateIdx == 0) ? 0.5f : ((s.syncRateIdx == 2) ? 2.0f : 1.0f);
            v.syncNumSlices = std::clamp(static_cast<int>(std::round(bars * 8.0f)), 4, 64);
            v.syncCurSlice = 0;
            v.syncSliceLenSrc = regLen / static_cast<double>(v.syncNumSlices);
            v.syncSliceEndFrame = std::min(v.endFrame, v.startFrame + v.syncSliceLenSrc);
            // Smooth 15ms tail fade inside each beat slice so slow tempos NEVER stutter or click!
            v.syncSliceFadeFrames = std::min(v.syncSliceLenSrc * 0.25, static_cast<double>(prim->sampleRate) * 0.015);
            double curBpm = std::max(30.0, hostBpm_.load(std::memory_order_relaxed));
            double targetLoopSec = (bars * 4.0 * 60.0) / std::max(30.0, curBpm * mult);
            v.syncSliceLenHost = std::max(32.0, (targetLoopSec * static_cast<double>(sr_)) / static_cast<double>(v.syncNumSlices));
            v.syncSliceClock = 0.0;
            v.playPos = v.startFrame;
        } else if (s.loopMode == LoopMode::BpmPitch) {
            v.unitPitch = false;
            v.playPos = v.startFrame;
        }

        v.useFormant = (rrStrength > 0.05f);
        v.useRrShelf = (rrStrength > 0.05f);
        if (v.useFormant) {
            v.formantL.setPeaking(sr_, rrFormantHz, 1.15f, rrFormantDb);
            v.formantR.setPeaking(sr_, rrFormantHz, 1.15f, rrFormantDb);
            v.formantL.reset(); v.formantR.reset();
            v.rrShelfL.setHighShelf(sr_, 3800.0f, rrShelfDb);
            v.rrShelfR.setHighShelf(sr_, 3800.0f, rrShelfDb);
            v.rrShelfL.reset(); v.rrShelfR.reset();
        }

        float velGain = std::pow(vel, 1.35f);
        v.baseGain = velGain * s.gain * mm.normGain * rrMicroGain * borrowGainMatch * layerMixGain;

        // Layer 3 of Pro Fake Vel: Velocity-to-Room/Hall Send (soft = intimate dry, hard = exciting room!)
        v.velSpaceSend = (velStrength > 0.05f) ? (0.35f + 0.85f * std::pow(vel, 1.2f)) : 1.0f;

        // Layer 4 of Pro Fake Vel: Soft-Attack shaping (+0..24 ms on soft hits)
        float extraAttackMs = (velStrength > 0.01f && vel < 0.72f && s.loopMode == LoopMode::Off)
            ? (std::pow(1.0f - (vel / 0.72f), 1.45f) * 24.0f * velStrength) : 0.0f;
        float totalAttackMs = std::max(0.2f, s.attackMs + extraAttackMs);
        double attSamples = static_cast<double>(sr_) * static_cast<double>(totalAttackMs) * 0.001;
        v.attackInc = (attSamples <= 1.0) ? 1.0 : (1.0 / attSamples);

        // Separate DECAY (while held / one-shot tail) vs RELEASE (DirectWave/Kontakt Note-Off fade!)
        float effectiveDecayMs = s.decayMs;
        if (velStrength > 0.05f && vel < 0.68f && s.loopMode == LoopMode::Off) {
            float uVel = std::clamp(vel / 0.68f, 0.0f, 1.0f);
            float softCapMs = 110.0f + std::pow(uVel, 1.6f) * 1450.0f;
            if (effectiveDecayMs >= 3500.0f) effectiveDecayMs = softCapMs;
            else effectiveDecayMs = std::min(effectiveDecayMs, softCapMs);
        }

        if (effectiveDecayMs >= 3500.0f || s.loopMode != LoopMode::Off) {
            v.decayStartFrame = 1e12;
            v.decayMul = 0.99999;
        } else {
            double decSamples = std::max(32.0, static_cast<double>(sr_) * static_cast<double>(std::max(15.0f, effectiveDecayMs)) * 0.001);
            v.decayMul = std::exp(-6.907755278982137 / decSamples);
            v.decayStartFrame = attSamples;
        }
        v.noteOffReleaseMs = s.releaseMs;
        v.releaseMul = 0.9999;
        v.envVal = (attSamples <= 1.0) ? 1.0 : 0.0;

        // Layer 5 of Pro Fake Vel: Deep Soft LPF + Low-Mid Thinning + Hard Stick Crack & Sizzle
        v.useVelLpf = (velStrength > 0.05f && vel < 0.85f);
        if (v.useVelLpf) {
            float u = std::clamp(vel / 0.85f, 0.0f, 1.0f);
            float cutoff = 750.0f * std::pow(22.0f, u * u); // 750 Hz .. 16.5 kHz
            v.velLpfL.setLowPass(sr_, cutoff, 0.74f);
            v.velLpfR.setLowPass(sr_, cutoff, 0.74f);
            v.velLpfL.reset(); v.velLpfR.reset();
        }
        v.useVelThin = (velStrength > 0.05f && vel < 0.55f);
        if (v.useVelThin) {
            float thinDb = -(1.0f - (vel / 0.55f)) * 2.8f * velStrength;
            v.velThinL.setPeaking(sr_, 120.0f, 0.85f, thinDb);
            v.velThinR.setPeaking(sr_, 120.0f, 0.85f, thinDb);
            v.velThinL.reset(); v.velThinR.reset();
        }
        v.useVelCrack = (velStrength > 0.05f && vel > 0.70f);
        if (v.useVelCrack) {
            float crackDb = ((vel - 0.70f) / 0.30f) * 4.2f * velStrength;
            v.velCrackL.setPeaking(sr_, 4200.0f, 0.95f, crackDb);
            v.velCrackR.setPeaking(sr_, 4200.0f, 0.95f, crackDb);
            v.velCrackL.reset(); v.velCrackR.reset();
        }
        v.velDrive = (vel > 0.70f) ? (((vel - 0.70f) / 0.30f) * 1.25f * velStrength) : 0.0f;

        v.hasRealRoom = mm.hasMic(MicBus::Room) && (mm.mics[1] != prim);
        v.hasRealHall = mm.hasMic(MicBus::Hall) && (mm.mics[2] != prim);
        v.hasRealSub  = mm.hasMic(MicBus::Sub)  && (mm.mics[3] != prim);

        v.synthRoom = enableFakeMics && !v.hasRealRoom;
        v.synthHall = enableFakeMics && !v.hasRealHall;
        v.synthSub  = enableFakeMics && !v.hasRealSub;
    }

    void recalcRamBytesLocked() {
        uint64_t bytes = 0;
        std::vector<const AudioBuffer*> seen;
        seen.reserve(128);
        for (const auto& s : slots_) {
            for (int vl = 0; vl < kMaxVelLayers; ++vl) {
                for (const auto& it : s.velLayers[vl].rrs) {
                    for (int m = 0; m < 4; ++m) {
                        const AudioBuffer* ptr = it.mics[static_cast<size_t>(m)].get();
                        if (ptr && std::find(seen.begin(), seen.end(), ptr) == seen.end()) {
                            seen.push_back(ptr);
                            bytes += ptr->ramBytes();
                        }
                    }
                }
            }
        }
        totalRamBytes_.store(bytes, std::memory_order_relaxed);
    }

    float sr_ = 44100.0f;
    std::atomic<double> hostBpm_{120.0};
    EngineParams params_;
    std::array<SlotConfig, kTotalSlots> slots_;
    std::array<Voice, kMaxVoices> voices_;
    std::array<ScheduledHit, 64> schedHits_;
    std::array<HeldPerfState, 16> heldPerfs_;
    std::array<std::atomic<int>, 128> notePlaying_{};

    std::atomic<int> activeVoices_{0};
    std::atomic<uint64_t> totalRamBytes_{0};
    std::atomic<bool> idleSleeping_{true};
    std::atomic<int> lastMidiVel127_{100};
    int idleSamples_ = 1000000;
    bool wasRoomRun_ = false;
    bool wasHallRun_ = false;

    std::atomic<int> lastVoiceSlot_{-1};
    std::atomic<int> lastVoiceVel_{-1};
    std::atomic<int> lastVoiceRR_{-1};
    std::atomic<uint32_t> voiceSeq_{0};
    uint64_t voiceCounter_ = 0;
    uint32_t rngState_ = 0x9E3779B9u;
    std::mutex stateMutex_;

    std::vector<float> scratchCloseL_, scratchCloseR_;
    std::vector<float> scratchRoomRealL_, scratchRoomRealR_, scratchSendRoomL_, scratchSendRoomR_;
    std::vector<float> scratchHallRealL_, scratchHallRealR_, scratchSendHallL_, scratchSendHallR_;
    std::vector<float> scratchSubRealL_, scratchSubRealR_, scratchSendSubL_, scratchSendSubR_;

    StereoSpaceBus roomBus_;
    StereoSpaceBus hallBus_;
    SubBassBus subBus_;
    MasterFxRack masterFx_;
};

} // namespace NoiseMu6ix
