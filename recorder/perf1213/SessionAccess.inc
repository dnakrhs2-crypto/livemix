// The real session owns the device, renderer, both video lanes and transport.
// Bypass only hardware discovery and expose counters to the timing probe.
struct StabilityTestAccess
{
    static void bind(RecorderSession& s) { s.device = s.audio.deviceInfo(); }
    static auto output(RecorderSession& s)
    { return std::make_pair(&s.playback->transport, &s.playback->renderer.queue()); }
};
void bindSyntheticDevice(RecorderSession& s) { StabilityTestAccess::bind(s); }
std::pair<TimelineTransport*, PlaybackBlockQueue*> liveOutput(RecorderSession& s)
{ return StabilityTestAccess::output(s); }
