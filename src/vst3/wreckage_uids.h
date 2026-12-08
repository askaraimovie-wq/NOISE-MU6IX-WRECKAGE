#pragma once
#include "pluginterfaces/base/funknown.h"
#include "pluginterfaces/vst/vsttypes.h"

#ifndef WRECKAGE_CREATOR
#define WRECKAGE_CREATOR 1
#endif

#if WRECKAGE_CREATOR
#define WRECKAGE_PLUGIN_NAME "WRECKAGE Creator"
#else
#define WRECKAGE_PLUGIN_NAME "WRECKAGE"
#endif

namespace NoiseMu6ix {

#if WRECKAGE_CREATOR
static const Steinberg::FUID kWreckageProcessorUID (0x4E4D3658, 0x57524B45, 0x50524F43, 0x00010000);
static const Steinberg::FUID kWreckageControllerUID(0x4E4D3658, 0x57524B45, 0x4354524C, 0x00010000);
#else
static const Steinberg::FUID kWreckageProcessorUID (0x4E4D3658, 0x57524B43, 0x50524F43, 0x00010001);
static const Steinberg::FUID kWreckageControllerUID(0x4E4D3658, 0x57524B43, 0x4354524C, 0x00010001);
#endif

} // namespace NoiseMu6ix
