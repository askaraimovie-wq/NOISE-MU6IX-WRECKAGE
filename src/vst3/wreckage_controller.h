#pragma once
#include "public.sdk/source/vst/vsteditcontroller.h"
#include "pluginterfaces/vst/ivstmidicontrollers.h"
#include "../core/wreckage_engine.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace NoiseMu6ix {

struct UiWaveItem {
    std::array<float, kWavePeakBins> peaks{};
    uint32_t sampleRate = 44100;
    float startNorm = 0.0f;
    float endNorm   = 1.0f;
    float fadeInNorm = 0.0f;
    float fadeOutNorm = 0.0f;
    float normGain = 1.0f;
};

struct UiVelLayerMirror {
    std::vector<UiWaveItem> rrs; // Max kMaxRoundRobins (9)
};

struct UiSlotMirror {
    std::string name = "EMPTY";
    int midiNote = kBaseMidiNote;
    uint32_t keyColor = 0;
    bool hasCustomColor = false;
    float gainNorm = 0.75f; // 0.75f = 0.0 dB
    float pitch = 0.5f;
    float toneLow = 0.5f;
    float toneHigh = 0.5f;
    float attack = 0.0f;
    float decay = 1.0f;
    float release = 1.0f;
    int chokeGroup = 0;
    int linkedSourceSlot = -1;
    float stageX = 0.0f;
    float stageY = 0.0f;
    bool fakeRR = false;
    bool fakeVel = false;
    bool reverse = false;
    bool muted = false;
    bool soloed = false;
    LoopMode loopMode = LoopMode::Off;
    int syncBarIdx = 1;
    int syncRateIdx = 1;
    std::array<int, 3> velSplits{{36, 72, 104}};
    bool velXfade = false;
    SlotPerfConfig perf;

    int activeVelLayers = 1;
    std::array<int, kMaxVelLayers> rrCounts{{0, 0, 0, 0}};
    int rrCountInLayer(int velLayerIdx) const {
        int v = (velLayerIdx < 0) ? 0 : ((velLayerIdx >= kMaxVelLayers) ? (kMaxVelLayers - 1) : velLayerIdx);
        return rrCounts[v];
    }
    std::array<UiVelLayerMirror, kMaxVelLayers> velLayers;

    bool hasAnySample() const {
        for (int v = 0; v < kMaxVelLayers; ++v) {
            if (rrCounts[v] > 0) return true;
        }
        return false;
    }
};

class WreckageController : public Steinberg::Vst::EditControllerEx1, public Steinberg::Vst::IMidiMapping {
public:
    WreckageController();
    ~WreckageController() override = default;

    static Steinberg::FUnknown* createInstance(void*) {
        return static_cast<Steinberg::Vst::IEditController*>(new WreckageController());
    }

    OBJ_METHODS(WreckageController, EditControllerEx1)
    DEFINE_INTERFACES
        DEF_INTERFACE(Steinberg::Vst::IMidiMapping)
    END_DEFINE_INTERFACES(EditControllerEx1)
    DELEGATE_REFCOUNT(EditControllerEx1)

    Steinberg::tresult PLUGIN_API initialize(Steinberg::FUnknown* context) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API terminate() SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API setComponentState(Steinberg::IBStream* state) SMTG_OVERRIDE;
    Steinberg::IPlugView* PLUGIN_API createView(Steinberg::FIDString name) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API notify(Steinberg::Vst::IMessage* message) SMTG_OVERRIDE;
    Steinberg::tresult PLUGIN_API getMidiControllerAssignment(
        Steinberg::int32 busIndex, Steinberg::int16 channel,
        Steinberg::Vst::CtrlNumber midiControllerNumber,
        Steinberg::Vst::ParamID& id) SMTG_OVERRIDE;

    void uiSetParam(Steinberg::Vst::ParamID id, double normVal, bool beginEnd = true);
    void uiTriggerNote(int midiNote, float vel, bool isOn);
    void uiSelectSlot(int slotIdx, int velLayerIdx);
    void uiPanic();
    void uiRequestFullSync();
    void uiResetKit();
    void uiClearSlot(int slotIdx);
    void uiLinkSlot(int targetSlot, int sourceSlot);
    void uiUnlinkSlot(int targetSlot);
    void uiSetDefaultTheme(int themeIdx);
    void uiSetDefaultZoom(int zoomIdx);
    int defaultThemeIndex() const { return defaultThemeIndex_; }
    int defaultZoomIndex() const { return defaultZoomIndex_; }
    void uiDeleteWaveItem(int slotIdx, int velLayerIdx, int rrIdx);
    void uiAutoSortVel(int slotIdx);
    void uiAutoTrimWave(int slotIdx, int velLayerIdx, int rrIdx);
    void uiAutoNormWave(int slotIdx, int velLayerIdx, int rrIdx);
    void uiResetWaveTrim(int slotIdx, int velLayerIdx, int rrIdx);
    void uiSetVelSplits(int slotIdx, int s0, int s1, int s2);
    void uiSetPerfCfg(int slotIdx);
    void uiCopySlotPerf(int slotIdx);
    void uiPasteSlotPerf(int slotIdx);
    void uiResetStage();
    void uiSetStageXY(int slotIdx, float x, float y);
    void uiSetKeyColor(int slotIdx, uint32_t rgb);
    void uiRenameSlot(int slotIdx, const std::string& newName);
    void uiSetSlotProp(int slotIdx, int prop, int ival, double fval);
    void uiUpdateWaveEdit(int slotIdx, int velLayerIdx, int rrIdx);
    void uiRequestWave(int slotIdx, int velLayerIdx, int rrIdx);
    void uiLoadWavFile(int slotIdx, const std::wstring& widePath, int prefVelLayer = -1);
    void uiExportNm6File(const std::wstring& widePath);
    void uiLoadNm6File(const std::wstring& widePath);
    void loadGlobalConfig();
    void saveGlobalConfig();

    UiSlotMirror& slotMirror(int idx) { return slots_[std::clamp(idx, 0, kTotalSlots - 1)]; }
    std::wstring& rootLibraryDir() { return rootLibraryDir_; }
    std::wstring& lastSavedNm6Path() { return lastSavedNm6Path_; }
    std::string& activePresetName() { return activePresetName_; }

    int liveVoices() const { return liveVoices_; }
    uint64_t liveRamBytes() const { return liveRamBytes_; }
    float liveCpuPct() const { return liveCpuPct_; }
    float liveGrDb() const { return liveGrDb_; }
    float liveOutLevel() const { return liveOutLevel_; }
    double liveHostBpm() const { return liveHostBpm_; }
    int liveLastVel127() const { return liveLastVel127_; }
    float livePlayheadNorm() const { return livePlayheadNorm_; }
    int liveActiveVelLayer() const { return liveActiveVelLayer_; }
    int liveActiveRR() const { return liveActiveRR_; }
    int liveLastMidiNote() const { return liveLastMidiNote_; }
    uint32_t liveMidiNoteSeq() const { return liveMidiNoteSeq_; }
    int liveVoiceSlot() const { return liveVoiceSlot_; }
    int liveVoiceVel() const { return liveVoiceVel_; }
    int liveVoiceRR() const { return liveVoiceRR_; }
    uint32_t liveVoiceSeq() const { return liveVoiceSeq_; }
    uint32_t waveFocusSeq() const { return waveFocusSeq_; }
    int waveFocusSlot() const { return waveFocusSlot_; }
    int waveFocusVel() const { return waveFocusVel_; }
    int waveFocusRR() const { return waveFocusRR_; }
    uint32_t uiDirtySeq() const { return uiDirtySeq_; }
    bool isNotePulsing(int note) const {
        return (note >= 0 && note < 128) && (notePulseTicks_[static_cast<size_t>(note)] > 0);
    }
    void tickNotePulses() {
        for (int i = 0; i < 128; ++i) {
            if (notePulseTicks_[static_cast<size_t>(i)] > 0) --notePulseTicks_[static_cast<size_t>(i)];
        }
    }
    bool isMidiNoteLive(int note) const {
        if (note < 0 || note >= 128) return false;
        uint64_t mask = (note < 64) ? notesLo_ : notesHi_;
        return ((mask >> (note & 63)) & 1ULL) != 0;
    }
    int saveFlashTicks() const { return saveFlashTicks_; }
    void decSaveFlash() { if (saveFlashTicks_ > 0) --saveFlashTicks_; }

private:
    std::array<UiSlotMirror, kTotalSlots> slots_;
    std::wstring rootLibraryDir_;
    std::wstring lastSavedNm6Path_;
    std::string activePresetName_ = "DEFAULT";
    int liveVoices_ = 0;
    uint64_t liveRamBytes_ = 0;
    float liveCpuPct_ = 0.0f;
    float liveGrDb_ = 0.0f;
    float liveOutLevel_ = 0.0f;
    double liveHostBpm_ = 120.0;
    int liveLastVel127_ = 100;
    float livePlayheadNorm_ = -1.0f;
    int liveActiveVelLayer_ = -1;
    int liveActiveRR_ = -1;
    int liveLastMidiNote_ = -1;
    uint32_t liveMidiNoteSeq_ = 0;
    int liveVoiceSlot_ = -1;
    int liveVoiceVel_ = -1;
    int liveVoiceRR_ = -1;
    uint32_t liveVoiceSeq_ = 0;
    uint32_t waveFocusSeq_ = 0;
    int waveFocusSlot_ = -1;
    int waveFocusVel_ = 0;
    int waveFocusRR_ = 0;
    uint32_t uiDirtySeq_ = 0;
    std::array<int, 128> notePulseTicks_{};
    uint64_t notesLo_ = 0;
    uint64_t notesHi_ = 0;
    int saveFlashTicks_ = 0;
    int defaultThemeIndex_ = 0;
    int defaultZoomIndex_ = 1;
};

} // namespace NoiseMu6ix
