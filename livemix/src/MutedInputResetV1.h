#pragma once

#include <pluginterfaces/base/funknown.h>

namespace gom::vst3
{
// Only while the audio callback is excluded, before resuming a muted input.
// Clear signal history. Keep parameter values, latency and learned settings.
struct IMutedInputResetV1 : Steinberg::FUnknown
{
    virtual Steinberg::tresult PLUGIN_API discardMutedInput() noexcept = 0;
};

inline constexpr Steinberg::TUID mutedInputResetV1Id =
    INLINE_UID (0xD9D6ED9D, 0xB33E4F60, 0x894DF722, 0x5AEF2B83);
}
