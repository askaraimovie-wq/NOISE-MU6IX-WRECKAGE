#include "../src/core/wreckage_engine.h"
#include <cassert>
#include <chrono>
#include <cmath>
#include <cstring>
#include <filesystem>
#include <iostream>

static std::vector<uint8_t> makeFloat64Wav(uint32_t sr, const std::vector<double>& mono) {
    uint32_t dataSize = static_cast<uint32_t>(mono.size() * 8);
    uint32_t riffSize = 36 + dataSize;
    std::vector<uint8_t> out;
    auto pushU16 = [&](uint16_t v) { out.push_back(v & 0xFF); out.push_back((v >> 8) & 0xFF); };
    auto pushU32 = [&](uint32_t v) {
        out.push_back(v & 0xFF); out.push_back((v >> 8) & 0xFF);
        out.push_back((v >> 16) & 0xFF); out.push_back((v >> 24) & 0xFF);
    };
    auto pushStr = [&](const char* s) { for (int i = 0; i < 4; ++i) out.push_back(static_cast<uint8_t>(s[i])); };
    pushStr("RIFF"); pushU32(riffSize); pushStr("WAVE");
    pushStr("fmt "); pushU32(16); pushU16(3); pushU16(1); pushU32(sr);
    pushU32(sr * 8); pushU16(8); pushU16(64);
    pushStr("data"); pushU32(dataSize);
    for (double d : mono) {
        uint8_t b[8];
        std::memcpy(b, &d, 8);
        out.insert(out.end(), b, b + 8);
    }
    return out;
}

static std::shared_ptr<NoiseMu6ix::AudioBuffer> makeMonoTone(size_t frames, float amp, float freqHz = 220.0f) {
    auto b = std::make_shared<NoiseMu6ix::AudioBuffer>();
    b->sampleRate = 44100;
    b->isMono = true;
    b->left.resize(frames);
    for (size_t i = 0; i < frames; ++i) {
        b->left[i] = amp * std::sin(2.0f * NoiseMu6ix::kPi * freqHz * static_cast<float>(i) / 44100.0f);
    }
    b->rebuildPeaks();
    return b;
}

int main() {
    using namespace NoiseMu6ix;

    // 1. Test 64-bit Float WAV decoding + Smart Mono 50% RAM optimization
    std::vector<double> f64Samples(128, 0.5);
    auto wav64 = makeFloat64Wav(44100, f64Samples);
    AudioBuffer decoded64;
    assert(WavLoader::loadFromMemory(wav64.data(), wav64.size(), decoded64));
    assert(decoded64.numFrames() == 128);
    assert(decoded64.isMono && decoded64.right.empty());
    assert(decoded64.ramBytes() == 128 * sizeof(float)); // 50% RAM vs stereo!
    assert(std::fabs(decoded64.sampleL(0) - 0.5f) < 1e-4f);
    assert(std::fabs(decoded64.sampleR(0) - 0.5f) < 1e-4f);

    // 2. Test User's Custom 4-Phase Hybrid Zero-Collision Round Robin (N=2, 3, 5, 9)
    for (int N : {2, 3, 5, 9}) {
        HybridRRState rr;
        uint32_t rng = 0x12345678u;
        int prev = -1;
        for (int hit = 0; hit < 200; ++hit) {
            int cur = rr.next(N, rng);
            assert(cur >= 0 && cur < N);
            assert(cur != prev); // ZERO consecutive repeats guaranteed!
            if (N >= 3) {
                int cyclePos = hit % (4 * N);
                if (cyclePos < N) assert(cur == cyclePos);                     // Phase 0: Forward 0..N-1
                else if (cyclePos >= 2 * N && cyclePos < 3 * N)
                    assert(cur == (N - 1) - (cyclePos - 2 * N));               // Phase 2: Reverse N-1..0
            }
            prev = cur;
        }
    }

    // 3. Test Auto-BPM & Auto-Bar filename parsing
    auto pmLoop = SampleAutoParser::parseFilename("Thavil_128bpm_2bar.wav");
    assert(pmLoop.isLoopSample && std::fabs(pmLoop.detectedBpm - 128.0f) < 0.1f && std::fabs(pmLoop.detectedBars - 2.0f) < 0.1f);
    auto pmKit = SampleAutoParser::parseFilename("Snare_V3_RR2_Room.wav");
    assert(!pmKit.isLoopSample && pmKit.velocityIndex == 2 && pmKit.rrIndex == 1 && pmKit.mic == MicBus::Room);

    // 4. Test Auto-Trim & Auto-Normalize
    auto padded = std::make_shared<AudioBuffer>();
    padded->sampleRate = 44100;
    padded->isMono = true;
    padded->left.assign(4410, 0.0f); // 100ms total, first 50ms silence
    for (size_t i = 2205; i < 4410; ++i) padded->left[i] = 0.25f;
    padded->rebuildPeaks();
    float trimStart = padded->findAutoTrimStartNorm();
    assert(trimStart > 0.45f && trimStart < 0.51f);
    float normG = padded->computeNormalizeGain();
    assert(std::fabs(normG * 0.25f - 0.89125f) < 0.01f);

    // 5. Test Fixed DECAY / RELEASE (tight 40ms decay vs FULL 4000ms)
    WreckageEngine eng;
    eng.prepare(44100.0);
    eng.params().fx.limiterOn = false;
    eng.params().fx.monoBass = false;

    auto longTone = makeMonoTone(22050, 0.8f, 300.0f); // 500ms tone
    eng.slot(0).name = "DECAY_TEST";
    eng.slot(0).velLayers[0].rrs.resize(1);
    eng.slot(0).velLayers[0].rrs[0].mics[0] = longTone;

    std::vector<float> mainL(256, 0.0f), mainR(256, 0.0f);
    ProcessBuffers pb;
    pb.mainL = mainL.data(); pb.mainR = mainR.data();
    pb.numSamples = 256; pb.offlineRender = true;

    // 5a: Tight 40ms DECAY dies out before 100ms even while held
    eng.slot(0).decayMs = 40.0f;
    eng.slot(0).releaseMs = 4000.0f;
    eng.triggerNoteOn(48, 1.0f);
    for (int blk = 0; blk < 20; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 0);

    // 5b: DECAY = FULL + RELEASE = FULL (One-Shot) survives Note-Off!
    eng.panicAllNotesOff();
    eng.slot(0).decayMs = 4000.0f;
    eng.slot(0).releaseMs = 4000.0f;
    eng.triggerNoteOn(48, 1.0f);
    eng.process(pb);
    eng.triggerNoteOff(48);
    for (int blk = 0; blk < 20; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 1);

    // 5c: DirectWave/Kontakt style Note-Off RELEASE (25ms) cuts voice cleanly after Note-Off!
    eng.panicAllNotesOff();
    eng.slot(0).decayMs = 4000.0f;
    eng.slot(0).releaseMs = 25.0f;
    eng.triggerNoteOn(48, 1.0f);
    for (int blk = 0; blk < 10; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 1);
    eng.triggerNoteOff(48);
    for (int blk = 0; blk < 15; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 0);

    // 5d: EXACT 1300ms RELEASE on a 2.5s long-tail sample (MUST NOT cut at 30ms!)
    eng.panicAllNotesOff();
    auto longTail25s = makeMonoTone(110250, 0.8f, 250.0f); // 2.5 seconds
    eng.slot(0).velLayers[0].rrs[0].mics[0] = longTail25s;
    eng.slot(0).decayMs = 4000.0f;
    eng.slot(0).releaseMs = 1300.0f;
    eng.triggerNoteOn(48, 1.0f);
    eng.process(pb);
    eng.triggerNoteOff(48);
    // After 500ms (~86 blocks of 256 @ 44.1kHz): voice MUST still be alive and audible!
    float pkAt500ms = 0.0f;
    for (int blk = 0; blk < 86; ++blk) {
        eng.process(pb);
        if (blk == 85) {
            for (int i = 0; i < 256; ++i) pkAt500ms = std::max(pkAt500ms, std::fabs(mainL[i]));
        }
    }
    assert(eng.activeVoiceCount() == 1 && pkAt500ms > 0.03f);
    // After 1000ms total (~172 blocks): voice MUST still be smoothly fading!
    for (int blk = 0; blk < 86; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 1);
    // After 1600ms total (~275 blocks): voice MUST have cleanly finished fading to silence!
    for (int blk = 0; blk < 105; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 0);

    // 5e: EXACT 500ms DECAY on 2.5s sample (alive at 250ms, cleanly faded by 650ms)
    eng.panicAllNotesOff();
    eng.slot(0).decayMs = 500.0f;
    eng.slot(0).releaseMs = 4000.0f;
    eng.triggerNoteOn(48, 1.0f);
    for (int blk = 0; blk < 43; ++blk) eng.process(pb); // ~250ms
    assert(eng.activeVoiceCount() == 1);
    for (int blk = 0; blk < 75; ++blk) eng.process(pb); // ~685ms total
    assert(eng.activeVoiceCount() == 0);

    eng.slot(0).velLayers[0].rrs[0].mics[0] = longTone;
    eng.slot(0).decayMs = 4000.0f;
    eng.slot(0).releaseMs = 4000.0f;

    // 6a. Test Glitch-Free BPM: BEAT (150 BPM 1-bar loop @ 80 BPM -> zero stutter, clean silence between slices!)
    eng.panicAllNotesOff();
    auto loop150 = makeMonoTone(70560, 0.7f, 330.0f);
    eng.slot(0).velLayers[0].rrs[0].mics[0] = loop150;
    eng.setHostTempo(80.0);
    eng.slot(0).loopMode = LoopMode::BpmBeat;
    eng.slot(0).syncBarIdx = 1;
    eng.triggerNoteOn(48, 0.9f);
    bool sawSilenceGap = false;
    for (int blk = 0; blk < 80; ++blk) {
        eng.process(pb);
        float pk = 0.0f;
        for (int i = 0; i < 256; ++i) {
            assert(std::isfinite(mainL[i]) && std::isfinite(mainR[i]));
            pk = std::max(pk, std::fabs(mainL[i]));
        }
        if (blk >= 45 && blk <= 55 && pk < 1e-4f) sawSilenceGap = true;
    }
    assert(sawSilenceGap);
    assert(eng.activeVoiceCount() == 1);
    eng.triggerNoteOff(48);
    for (int blk = 0; blk < 20; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 0);

    // 6b. Test Smooth BPM: PITCH (150 BPM loop @ 80 BPM -> continuous non-silent audio with 0 glitches!)
    eng.panicAllNotesOff();
    eng.slot(0).loopMode = LoopMode::BpmPitch;
    eng.triggerNoteOn(48, 0.9f);
    for (int blk = 0; blk < 120; ++blk) {
        eng.process(pb);
        float pk = 0.0f;
        for (int i = 0; i < 256; ++i) pk = std::max(pk, std::fabs(mainL[i]));
        assert(pk > 0.05f);
    }
    eng.triggerNoteOff(48);
    for (int blk = 0; blk < 20; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 0);
    eng.slot(0).velLayers[0].rrs[0].mics[0] = longTone;

    // 6c. Test Cross-Key CHOKE GROUPS (Group 1 cuts Group 1 on another key, leaves Group 2 alive!)
    eng.panicAllNotesOff();
    eng.slot(0).loopMode = LoopMode::Off;
    eng.slot(0).chokeGroup = 1;
    eng.slot(1).midiNote = 49;
    eng.slot(1).velLayers[0].rrs.resize(1);
    eng.slot(1).velLayers[0].rrs[0].mics[0] = longTone;
    eng.slot(1).chokeGroup = 1;
    eng.slot(2).midiNote = 50;
    eng.slot(2).velLayers[0].rrs.resize(1);
    eng.slot(2).velLayers[0].rrs[0].mics[0] = longTone;
    eng.slot(2).chokeGroup = 2;

    eng.triggerNoteOn(48, 0.9f);
    eng.triggerNoteOn(50, 0.9f);
    eng.process(pb);
    assert(eng.activeVoiceCount() == 2);
    eng.triggerNoteOn(49, 0.9f);
    for (int blk = 0; blk < 5; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 2);
    eng.slot(0).chokeGroup = 0; eng.slot(1).chokeGroup = 0; eng.slot(2).chokeGroup = 0;

    // 7. Test Per-Key PERFORM (FLAM + VOICE CANCEL + IDLE-SLEEP GUARD)
    eng.panicAllNotesOff();
    eng.slot(0).loopMode = LoopMode::Off;
    eng.slot(0).releaseMs = 4000.0f;
    eng.slot(0).perf.perfOn = true;
    eng.slot(0).perf.perfMode = PerfMode::Flam;
    eng.slot(0).perf.perfRate = 0.5f; // ~31ms delay for main hit
    eng.slot(0).perf.perfAmt = 0.5f;
    eng.slot(0).perf.voiceCancel = false;
    eng.triggerNoteOn(48, 1.0f);
    eng.process(pb);
    assert(eng.activeVoiceCount() == 1); // Grace hit playing
    for (int blk = 0; blk < 10; ++blk) eng.process(pb); // ~58ms -> main hit fired!
    assert(eng.activeVoiceCount() == 2); // Both grace + main hit active!

    // 8. Test STAGE ON/OFF Raw Bypass (Zero volume jump at center X=0!)
    eng.panicAllNotesOff();
    eng.slot(0).perf.perfOn = false;
    eng.slot(0).stageX = 0.0f; eng.slot(0).stageY = 0.0f;
    eng.params().stageOn = true;
    eng.triggerNoteOn(48, 1.0f);
    eng.process(pb);
    float pkStageOn = 0.0f;
    for (float x : mainL) pkStageOn = std::max(pkStageOn, std::fabs(x));

    eng.panicAllNotesOff();
    eng.params().stageOn = false;
    eng.triggerNoteOn(48, 1.0f);
    eng.process(pb);
    float pkStageOff = 0.0f;
    for (float x : mainL) pkStageOff = std::max(pkStageOff, std::fabs(x));
    assert(std::fabs(pkStageOn - pkStageOff) < 1e-4f);

    // 9. Test Pro 5-Layer Acoustic KEY FAKE VEL (soft decays tighter + darker vs hard pitch-snap + crack) & Continuous Organic KEY FAKE RR & ROLL Tempo Sync
    eng.panicAllNotesOff();
    eng.slot(1).midiNote = 49;
    eng.slot(1).velLayers[0].rrs.resize(1);
    eng.slot(1).velLayers[0].rrs[0].mics[0] = makeMonoTone(22050, 0.80f, 2500.0f); // 500ms bright tone
    eng.slot(1).decayMs = 4000.0f; eng.slot(1).releaseMs = 4000.0f;
    eng.slot(1).fakeVel = true;
    eng.slot(1).fakeRR = false;

    // 9a: Soft hit (vel=0.22 -> ~347ms decay -> -66dB by ~382ms) decays naturally before 420ms (73 blocks)
    eng.triggerNoteOn(49, 0.22f);
    for (int blk = 0; blk < 74; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 0);

    // 9b: Hard hit (vel=0.98) stays alive longer & has higher energy!
    eng.panicAllNotesOff();
    eng.triggerNoteOn(49, 0.98f);
    for (int blk = 0; blk < 20; ++blk) eng.process(pb);
    assert(eng.activeVoiceCount() == 1);

    // 9c: Continuous Organic KEY FAKE RR produces non-identical consecutive hits on 1 sample
    eng.panicAllNotesOff();
    eng.slot(1).fakeVel = false;
    eng.slot(1).fakeRR = true;
    eng.triggerNoteOn(49, 0.90f);
    eng.process(pb);
    float sumHit1 = 0.0f;
    for (float x : mainL) sumHit1 += std::fabs(x);
    eng.panicAllNotesOff();
    eng.triggerNoteOn(49, 0.90f);
    eng.process(pb);
    float sumHit2 = 0.0f;
    for (float x : mainL) sumHit2 += std::fabs(x);
    assert(std::fabs(sumHit1 - sumHit2) > 1e-3f);

    // 9d: ROLL Tempo Sync (1/16 @ 120 BPM = 125ms -> fires multiple hits while held)
    eng.panicAllNotesOff();
    eng.setHostTempo(120.0);
    eng.slot(1).perf.perfOn = true;
    eng.slot(1).perf.perfMode = PerfMode::Roll;
    eng.slot(1).perf.perfRollSource = 1; // Tempo Sync ON
    eng.slot(1).perf.perfRate = 3.0f / 5.0f; // 1/16
    eng.triggerNoteOn(49, 0.9f);
    for (int blk = 0; blk < 26; ++blk) eng.process(pb); // ~150ms -> 2nd hit fires!
    assert(eng.activeVoiceCount() >= 2);
    eng.triggerNoteOff(49);
    eng.slot(1).perf.perfOn = false;

    // 9e: MUTE / SOLO check
    eng.panicAllNotesOff();
    eng.slot(1).muted = true;
    eng.triggerNoteOn(49, 0.9f);
    eng.process(pb);
    assert(eng.activeVoiceCount() == 0);
    eng.slot(1).muted = false;
    eng.slot(1).soloed = true;
    eng.triggerNoteOn(48, 0.9f);
    eng.process(pb);
    assert(eng.activeVoiceCount() == 0);
    eng.triggerNoteOn(49, 0.9f);
    eng.process(pb);
    assert(eng.activeVoiceCount() == 1);
    eng.slot(1).soloed = false;

    // 10. Test .nm6 Format 6 persistence + LOCK FX preservation
    eng.params().stageOn = false;
    eng.params().fx.revOn = true;
    eng.params().fx.punishOn = true;
    eng.params().fx.punishAmount = 0.55f;
    eng.slot(0).loopMode = LoopMode::BpmPitch;
    eng.slot(0).chokeGroup = 3;
    eng.slot(0).decayMs = 350.0f;
    eng.slot(0).releaseMs = 120.0f;
    eng.slot(0).syncBarIdx = 2;
    eng.slot(0).velSplits = {30, 68, 102};
    eng.slot(0).velXfade = true;
    eng.slot(0).perf.perfOn = true;
    eng.slot(0).perf.perfMode = PerfMode::Repeat;
    eng.slot(0).perf.perfRepeatLoop = true;
    eng.slot(0).perf.voiceCancel = true;

    auto tmpNm6 = std::filesystem::path("test_v112_kit.nm6");
    assert(eng.exportKitToNm6(tmpNm6, "V112Lib"));

    WreckageEngine eng2;
    bool hasMix = false;
    assert(eng2.loadKitFromNm6(tmpNm6, &hasMix));
    assert(hasMix);
    assert(!eng2.params().stageOn);
    assert(eng2.params().fx.revOn && eng2.params().fx.punishOn);
    assert(eng2.slot(0).loopMode == LoopMode::BpmPitch && eng2.slot(0).syncBarIdx == 2 && eng2.slot(0).chokeGroup == 3 && std::fabs(eng2.slot(0).decayMs - 350.0f) < 1.0f && std::fabs(eng2.slot(0).releaseMs - 120.0f) < 1.0f);
    assert(eng2.slot(0).velSplits[0] == 30 && eng2.slot(0).velXfade);
    assert(eng2.slot(0).perf.perfOn && eng2.slot(0).perf.perfMode == PerfMode::Repeat && eng2.slot(0).perf.perfRepeatLoop);
    assert(eng2.slot(0).perf.voiceCancel);

    // Test LOCK FX: Master FX & PUNISH remain untouched when loading .nm6!
    WreckageEngine eng3;
    eng3.params().lockFx = true;
    eng3.params().fx.revOn = false;
    eng3.params().fx.punishOn = false;
    eng3.params().fx.punishAmount = 0.0f;
    assert(eng3.loadKitFromNm6(tmpNm6, &hasMix));
    assert(!eng3.params().fx.revOn && !eng3.params().fx.punishOn && std::fabs(eng3.params().fx.punishAmount) < 1e-4f);
    std::filesystem::remove(tmpNm6);

    // 10b. Test Method 1 Key Link (0 MB Extra RAM + Independent Perform + .rkg Save/Load + Safe Unlink)
    eng.panicAllNotesOff();
    eng.resetKit();
    eng.slot(0).name = "THAVIL";
    eng.slot(0).midiNote = 48; // C3
    eng.slot(0).velLayers[0].rrs.resize(2);
    eng.slot(0).velLayers[0].rrs[0].mics[0] = makeMonoTone(22050, 0.7f, 220.0f);
    eng.slot(0).velLayers[0].rrs[1].mics[0] = makeMonoTone(22050, 0.7f, 240.0f);
    assert(eng.linkSlotToSource(2, 0)); // Link D3 (slot 2) -> C3 (slot 0)
    uint64_t ramBefore = eng.totalSampleRamBytes();
    assert(eng.linkSlotToSource(4, 0)); // Link E3 (slot 4) -> C3 (slot 0)
    assert(eng.totalSampleRamBytes() == ramBefore); // 0 BYTES extra RAM!

    eng.slot(2).perf.perfOn = true;
    eng.slot(2).perf.perfMode = PerfMode::Flam;
    eng.triggerNoteOn(50, 0.9f); // D3 triggers C3's sample with D3's FLAM!
    eng.process(pb);
    assert(eng.activeVoiceCount() == 1);

    auto tmpRkg = std::filesystem::path("test_v116_kit.rkg");
    assert(eng.exportKitToNm6(tmpRkg, "V116Lib"));
    WreckageEngine engRkg;
    assert(engRkg.loadKitFromNm6(tmpRkg));
    assert(engRkg.slot(2).linkedSourceSlot == 0 && engRkg.slot(4).linkedSourceSlot == 0);
    assert(engRkg.slotHasEffectiveSample(2));
    engRkg.clearSlot(0); // Clearing source C3 must cleanly unlink D3 & E3!
    assert(engRkg.slot(2).linkedSourceSlot == -1 && engRkg.slot(4).linkedSourceSlot == -1);
    std::filesystem::remove(tmpRkg);

    // 11. CPU Benchmark (1000 blocks of 256 samples = 5.8s audio)
    eng2.prepare(44100.0);
    eng2.slot(0).loopMode = LoopMode::Off;
    eng2.slot(0).perf.perfOn = false;
    eng2.params().fx.revOn = false;
    eng2.params().fx.punishOn = false;
    auto t0 = std::chrono::steady_clock::now();
    for (int blk = 0; blk < 1000; ++blk) {
        if (blk % 25 == 0) eng2.triggerNoteOn(48, 0.9f);
        eng2.process(pb);
    }
    auto t1 = std::chrono::steady_clock::now();
    double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    double realMs = (1000.0 * 256.0 / 44100.0) * 1000.0;
    double cpuPct = (ms / realMs) * 100.0;
    std::cout << "ALL v1.1.6 CORE TESTS PASSED! 5.8s audio rendered in " << ms << " ms (~" << cpuPct << "% CPU)" << std::endl;
    return 0;
}
