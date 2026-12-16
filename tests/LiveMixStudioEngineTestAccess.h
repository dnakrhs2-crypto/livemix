#pragma once
#include "MixDocument.h"
#include <type_traits>

namespace gocue::livemix::studio
{
// Offline equivalent of the graph-locked part of one callback. No collab transport.
struct StudioEngineTestAccess
{
    static_assert (! std::is_convertible_v<collab::contracts::AudioSourceView, PartnerRawBlock>);
    static_assert (! std::is_invocable_v<decltype (&StudioEngine::capturePartnerRaw), StudioEngine&,
                                         const collab::contracts::RenderedSources&>);
    static void chunk (StudioEngine& engine, const MixSession& mixer, const juce::AudioBuffer<float>& mic,
                       const PartnerRawBlocks& raw, juce::AudioBuffer<float>& playback)
    {
        const int n = mic.getNumSamples();
        engine.beginChunk (mic.getArrayOfReadPointers(), 2, 0, n);
        for (const auto& ch : mixer.channels) engine.captureRaw (ch.id, mic);
        engine.captureRaw (juce::Uuid::null(), mic);
        engine.renderPlaybackChunk (playback, n);
        engine.capturePartnerRaw (raw);
        engine.commitChunk (n);
    }
    static void removeNullChannel (StudioEngine& e) { e.stopIfRecordingChannel (juce::Uuid::null()); }
};
}
