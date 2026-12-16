#pragma once

#include "studio/StudioPartners.h"

namespace gocue::livemix::collab
{
class CollabSession;

// Message thread only. MainComponent keeps this alive through the Studio
// controller's teardown. The app owns the session beyond MainComponent.
class CollabPartnerDirectory final : public studio::PartnerDirectory, private juce::Timer
{
public:
    explicit CollabPartnerDirectory (CollabSession&);
    ~CollabPartnerDirectory() override;

    std::vector<studio::PartnerPeer> peers() const override;
    uint64_t request (uint32_t participantId) override;
    void stop (uint32_t participantId, uint64_t handle) override;
    studio::PartnerRequestState state (uint32_t participantId, uint64_t handle) const override;

private:
    struct Entry
    {
        studio::PartnerPeer peer;
        uint64_t handle = 0;
        studio::PartnerRequestState request;
        bool operator== (const Entry&) const;
    };
    std::vector<Entry> readEntries() const;
    void timerCallback() override;

    CollabSession& session;
    std::vector<Entry> previous;
};
}
