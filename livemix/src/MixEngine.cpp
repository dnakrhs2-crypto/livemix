#include "Localisation.h"
#include "MixEngine.h"
#include "AudioBackends.h"
#include "MonitorOutput.h"
#include "MutedInputResetV1.h"

#include <pluginterfaces/vst/ivstcomponent.h>

#include <algorithm>
#include <utility>

namespace gocue::livemix
{

namespace
{
    // The component is borrowed. Only the optional interface comes with a reference.
    PluginChain::ResetResult discardMutedInput (juce::AudioPluginInstance& plugin)
    {
        using Result = PluginChain::ResetResult;
        using Interface = gom::vst3::IMutedInputResetV1;
        auto* client = plugin.getVST3Client();
        auto* component = client != nullptr ? client->getIComponentPtr() : nullptr;
        void* raw = nullptr;
        if (component == nullptr || component->queryInterface (gom::vst3::mutedInputResetV1Id, &raw) != Steinberg::kResultOk)
            return Result::unsupported;

        const auto reset = Steinberg::IPtr<Interface>::adopt (static_cast<Interface*> (raw));
        return reset != nullptr && reset->discardMutedInput() == Steinberg::kResultOk ? Result::success : Result::failed;
    }

    juce::String obsBase (const juce::String& requested)
    {
        if (requested.isNotEmpty()) return requested;
        const auto overrideName = juce::SystemStats::getEnvironmentVariable ("LIVEMIX_OBS_RING", {});
        return overrideName.isNotEmpty() ? overrideName : juce::String ("Local\\LiveMix.ObsAudio.v1");
    }
    juce::String peerRing (const juce::String& base, const char* variable, const char* suffix)
    {
        const auto overrideName = juce::SystemStats::getEnvironmentVariable (variable, {});
        return overrideName.isNotEmpty() ? overrideName : obsBase (base) + suffix;
    }
    std::pair<int, bool> preferredFormat (const juce::String& choice)
    {
        if (choice == "int16") return { 16, false };
        if (choice == "int24") return { 24, false };
        if (choice == "int32") return { 32, false };
        if (choice == "float32") return { 32, true };
        return { 0, false };
    }

    void applySampleFormat (const juce::String& choice)
    {
       #if JUCE_WINDOWS && JUCE_WASAPI
        const auto [bits, isFloat] = preferredFormat (choice);
        juce::setWasapiExclusivePreferredFormat (bits, isFloat);
       #else
        juce::ignoreUnused (choice);
       #endif
    }

    void selectDeviceType (juce::AudioDeviceManager& manager, const juce::String& type)
    {
        if (manager.getCurrentAudioDeviceType() == type) return;
        // JUCE's setCurrentAudioDeviceType opens remembered/default endpoints, possibly a duplex pair with
        // independent clocks. An empty internal setup selects ONLY the type; the explicit setup follows.
        // This is never persisted: LiveMix settings and its public startup API use MixDevice JSON.
        juce::XmlElement typeOnly ("DEVICESETUP");
        typeOnly.setAttribute ("deviceType", type);
        manager.initialise (0, 0, &typeOnly, false);
    }

    void copyDeviceInput (juce::AudioBuffer<float>& buffer, const float* const* inputs, int numInputs,
                          int first, bool stereo, int offset, int n) noexcept
    {
        for (int side = 0; side < 2; ++side)
        {
            const int index = first + (stereo ? side : 0);
            if (inputs != nullptr && index >= 0 && index < numInputs && inputs[index] != nullptr)
                buffer.copyFrom (side, 0, inputs[index] + offset, n);
            else
                buffer.clear (side, 0, n);
        }
    }

    void foldToMono (juce::AudioBuffer<float>& buffer, int n) noexcept
    {
        buffer.addFrom (0, 0, buffer, 1, 0, n);
        buffer.applyGain (0, 0, n, 0.5f);
        buffer.copyFrom (1, 0, buffer, 0, 0, n);
    }

    float rampEnd (float start, float target, float step) noexcept
    {
        if (juce::approximatelyEqual (start, target))
            return start;
        return start < target ? juce::jmin (target, start + step) : juce::jmax (target, start - step);
    }

    void addRoute (float* const* outputs, int count, int first, int offset, int width,
                   const juce::AudioBuffer<float>& source, int n, int& level, bool enabled, int rampFrames) noexcept
    {
        const int target = enabled ? rampFrames : 0;
        if (level < 0) level = target;   // a new graph starts at the saved level
        if (level == 0 && ! enabled) return;
        const int ramp = std::min (n, std::abs (target - level));
        const int step = enabled ? 1 : -1;
        for (int side = 0; side < width && first + side < count; ++side)
        {
            if (! outputs[first + side]) continue;
            auto* dest = outputs[first + side] + offset;
            const auto* src = source.getReadPointer (side);
            for (int i = 0; i < ramp; ++i)
                dest[i] += src[i] * ((float) (level + step * i) / (float) rampFrames);
            if (enabled && n > ramp)
                juce::FloatVectorOperations::add (dest + ramp, src + ramp, n - ramp);
        }
        level += step * ramp;
    }

    void applyPanRamp (juce::AudioBuffer<float>& buffer, int n, std::array<float, 2>& current,
                       const std::array<float, 2>& target, int& remaining) noexcept
    {
        const int samples = juce::jmin (n, remaining);
        for (int side = 0; side < 2; ++side)
        {
            const float to = target[(size_t) side];
            if (samples > 0)
            {
                const float from = current[(size_t) side];
                const float next = samples == remaining ? to : from + (to - from) * (float) samples / (float) remaining;
                buffer.applyGainRamp (side, 0, samples, from, next);
                current[(size_t) side] = next;
            }
            if (n > samples && to != 1.0f)
                buffer.applyGain (side, samples, n - samples, to);
        }
        remaining -= samples;
    }

    float clampedPan (double pan) noexcept
    {
        return (float) juce::jlimit (-1.0, 1.0, std::isfinite (pan) ? pan : 0.0);
    }

    std::array<float, 2> channelPanGains (float pan, bool stereo) noexcept
    {
        if (pan == 0.0f)
            return { 1.0f, 1.0f };   // exactly the old centre sound, including stereo produced by a mono mic's chain

        if (stereo)
        {
            const float attenuated = std::abs (pan) >= 1.0f ? 0.0f : (float) std::cos ((double) pan * juce::MathConstants<double>::halfPi);
            return pan < 0.0f ? std::array<float, 2> { 1.0f, attenuated } : std::array<float, 2> { attenuated, 1.0f };
        }

        // Mono already enters the chain at unity on BOTH sides. Constant power with sqrt(2) compensation keeps
        // that centre level: L = sqrt(2) cos(theta), R = sqrt(2) sin(theta), theta = (pan + 1) pi/4.
        const double theta = ((double) pan + 1.0) * juce::MathConstants<double>::pi / 4.0;
        const double gain = std::sqrt (2.0);
        return { pan >= 1.0f ? 0.0f : (float) (gain * std::cos (theta)),
                 pan <= -1.0f ? 0.0f : (float) (gain * std::sin (theta)) };
    }
}

// Sequential consistency orders reader entry before pointer acquisition and unpublishing before the
// reader-count check. A reader of the old pointer must finish before the message thread can reclaim it.
// No retry, allocation, lock or wait on the audio thread (including the busy-graph silence path).
struct MixEngine::MonitorAccess
{
    explicit MonitorAccess (MixEngine& e) noexcept : engine (e)
    {
        engine.monitorReaders.fetch_add (1);
        output = engine.publishedMonitor.load();
    }
    ~MonitorAccess() { engine.monitorReaders.fetch_sub (1); }
    MixEngine& engine;
    MonitorOutput* output = nullptr;
};
static_assert (std::atomic<MonitorOutput*>::is_always_lock_free && std::atomic<unsigned>::is_always_lock_free);

MixEngine::MixEngine (const juce::String& obsMappingName)
    : obsSender (obsBase (obsMappingName)),
      peerRingNames { peerRing (obsMappingName, "LIVEMIX_OBS_PEER_RING", ".Peer"),
                      peerRing (obsMappingName, "LIVEMIX_OBS_PEER2_RING", ".Peer2") },
      collab (peerRingNames[0], peerRingNames[1])
{
    master.chain->setTimingHook (&transport);
    studioEngine.useGraphLock (lock);
    prepare (48000.0, 256);
    studioEngine.deviceStopped(); // the constructor sizes the graph before a device has opened
}

MixEngine::~MixEngine()
{
    shutdown();
}

bool MixEngine::startRecording (const recording::Options& options)
{
    // Both recorders share the callback. Its active rate drops to zero on stop, unlike the cached writer format.
    if (studioEngine.deviceRate() <= 0) return false;
    auto request = recordingContext;
    request.options = options;
    return recorder.start (request);
}

void MixEngine::setRecordingContext (bool open, const std::array<recording::TrackIdentity, 3>& people)
{
    for (unsigned slot = 1; slot <= 2; ++slot)
        if (recordingContext.people[slot].participantId != people[slot].participantId) collabMeters[slot - 1].take();
    recordingContext.collabAtStart = open;
    recordingContext.people = people;
    for (unsigned slot = 1; slot <= 2; ++slot) recorder.noteSeatOccupant (slot, people[slot]);
}

//==============================================================================
juce::String MixEngine::initialise (const MixDevice* saved)
{
    juce::String error;
    if (saved != nullptr && saved->input.isNotEmpty())
    {
        error = openDevice (*saved);
        if (error.isEmpty()) return {};
    }
    for (const auto& name : AudioBackends::availableTypes (deviceManager))
        if (name.containsIgnoreCase ("ASIO"))
        {
            auto* type = findType (name);
            type->scanForDevices();
            const auto names = type->getDeviceNames (false);
            if (! names.isEmpty())
            {
                error = openDevice ({ name, names[0], names[0], 0, 0.0 });
                if (error.isEmpty()) return {};
            }
        }
    if (auto* type = findType ("Windows Audio"))
    {
        type->scanForDevices();
        const auto inputs = type->getDeviceNames (true), outputs = type->getDeviceNames (false);
        if (! inputs.isEmpty())
            return openDevice ({ type->getTypeName(), inputs[juce::jmax (0, type->getDefaultDeviceIndex (true))],
                                 outputs[juce::jmax (0, type->getDefaultDeviceIndex (false))], 0, 0.0 });
    }
    return error.isNotEmpty() ? error : tr ("오디오 장치를 열지 못했습니다.");
}

juce::AudioIODeviceType* MixEngine::findType (const juce::String& name)
{
    for (auto* type : deviceManager.getAvailableDeviceTypes())
        if (type->getTypeName() == name) return type;
    return nullptr;
}

void MixEngine::ensureCallback()
{
    startTimer (50);
    if (! callbackAdded)
    {
        monitorRestartRequested.store (false, std::memory_order_release);
        publishedMonitor.store (monitor.get());
        deviceManager.addAudioCallback (this);
        callbackAdded = true;
    }
}

void MixEngine::removeCallback()
{
    if (callbackAdded)
    {
        deviceManager.removeAudioCallback (this);
        callbackAdded = false;
    }
    publishedMonitor.store (nullptr);
    monitorRestartRequested.store (false, std::memory_order_release);
}

juce::String MixEngine::openAllChannels()
{
    auto* device = deviceManager.getCurrentAudioDevice();

    if (device == nullptr)
        return {};

    const int ins = device->getInputChannelNames().size();
    const int outs = device->getOutputChannelNames().size();
    auto setup = deviceManager.getAudioDeviceSetup();
    juce::BigInteger allIn, allOut;
    if (setup.inputDeviceName.isNotEmpty())
        allIn.setRange (0, juce::jmin (ins, maxDeviceChannels), true);
    if (setup.outputDeviceName.isNotEmpty())
        allOut.setRange (0, juce::jmin (outs, device->getTypeName().containsIgnoreCase ("ASIO") ? maxDeviceChannels : 2), true);

    if (setup.inputChannels == allIn && setup.outputChannels == allOut && ! setup.useDefaultInputChannels && ! setup.useDefaultOutputChannels)
        return {};

    const auto previous = setup;
    setup.useDefaultInputChannels = false;
    setup.useDefaultOutputChannels = false;
    setup.inputChannels = allIn;
    setup.outputChannels = allOut;
    const auto error = deviceManager.setAudioDeviceSetup (setup, true);

    if (error.isEmpty())
        return {};

    // JUCE closed the device on the refusal: back to the channels that worked
    const auto rollback = deviceManager.setAudioDeviceSetup (previous, true);
    return trf ("모든 채널을 열지 못했습니다: {0}{1}", error, (rollback.isNotEmpty() ? trf (" (이전 채널 구성으로 되돌리기도 실패: {0})", rollback)
                                    : tr (" (이전 채널 구성을 유지합니다)")));
}

juce::String MixEngine::openDevice (const MixDevice& requested)
{
    ++openCount;
    MixDevice wanted = requested;
    if (wanted.isAsio())
    {
        if (wanted.input.isEmpty()) wanted.input = getOpenDevice().input;
        wanted.output = wanted.input;
    }
    auto* type = findType (wanted.type);
    if (type == nullptr || (! wanted.isAsio() && ! AudioBackends::isWindows (wanted.type)))
        return trf ("오디오 장치 타입을 쓸 수 없습니다: {0}", wanted.type);
    if (wanted.input.isEmpty())
        return tr ("입력 장치를 선택하세요.");
    type->scanForDevices();
    if (! type->getDeviceNames (true).contains (wanted.input)
        || (wanted.output.isNotEmpty() && ! type->getDeviceNames (false).contains (wanted.output)))
        return tr ("선택한 오디오 장치가 이 PC에 없습니다.");

    const bool split = ! wanted.isAsio() && wanted.output.isNotEmpty()
                       && ! AudioBackends::sameContainer (wanted.input, wanted.output);
    auto* previousDevice = deviceManager.getCurrentAudioDevice();
    const bool hadDevice = previousDevice != nullptr && previousDevice->isOpen();
    const auto previousType = deviceManager.getCurrentAudioDeviceType();
    const auto previous = deviceManager.getAudioDeviceSetup();
    const auto previousInfo = getOpenDevice();
    const bool previousSplit = isSplitMonitor();
    const bool previousStereoOnly = stereoOutputsOnly.load (std::memory_order_relaxed);

    removeCallback(); // joins the producer before replacing its monitor or staging storage
    auto previousMonitor = std::move (monitor);
    const double previousMonitorRate = previousMonitor != nullptr ? previousMonitor->getOutputSampleRate() : 0.0;
    const int previousMonitorPeriod = previousMonitor != nullptr ? previousMonitor->getOutputPeriod() : 0;
    if (previousMonitor != nullptr) previousMonitor->stop();
    deviceManager.closeAudioDevice();
    splitMonitor.store (false, std::memory_order_release);

    applySampleFormat (wanted.sampleFormat);
    selectDeviceType (deviceManager, wanted.type);
    juce::AudioDeviceManager::AudioDeviceSetup setup;
    setup.inputDeviceName = wanted.input;
    setup.outputDeviceName = split ? juce::String() : wanted.output;
    setup.sampleRate = wanted.sampleRate;
    setup.bufferSize = wanted.bufferSize;
    setup.useDefaultInputChannels = setup.useDefaultOutputChannels = false;
    setup.inputChannels.setRange (0, maxDeviceChannels, true);
    if (setup.outputDeviceName.isNotEmpty())
        setup.outputChannels.setRange (0, wanted.isAsio() ? maxDeviceChannels : 2, true);
    auto error = deviceManager.setAudioDeviceSetup (setup, true);
    if (error.isEmpty())
    {
        auto* opened = deviceManager.getCurrentAudioDevice();
        if (opened == nullptr || ! opened->isOpen())
            error = tr ("오디오 장치를 시작하지 못했습니다.");
        else
            error = openAllChannels();
    }
    if (error.isEmpty() && split)
    {
        auto* input = deviceManager.getCurrentAudioDevice();
        monitor = std::make_unique<MonitorOutput>();
        error = monitor->start (*type, wanted.output, input->getCurrentSampleRate(), input->getCurrentBufferSizeSamples());
    }
    if (error.isNotEmpty())
    {
        if (monitor != nullptr) monitor->stop();
        monitor.reset();
        deviceManager.closeAudioDevice();
        juce::String rollback;
        applySampleFormat (previousInfo.sampleFormat);
        if (deviceManager.getCurrentAudioDeviceType() != previousType && findType (previousType) != nullptr)
            selectDeviceType (deviceManager, previousType);
        if (hadDevice)
        {
            rollback = deviceManager.setAudioDeviceSetup (previous, true);
            if (rollback.isEmpty() && deviceManager.getAudioDeviceSetup() != previous)
                rollback = tr ("이전 장치의 샘플레이트, 버퍼 또는 채널을 복원하지 못했습니다.");
            if (rollback.isEmpty() && previousMonitor != nullptr)
            {
                if (auto* oldType = findType (previousType))
                    rollback = previousMonitor->start (*oldType, previousInfo.output, previousInfo.sampleRate,
                                                        previousInfo.bufferSize, previousMonitorPeriod, previousMonitorRate);
                else
                    rollback = tr ("이전 모니터 장치 타입이 없습니다.");
                if (rollback.isEmpty() && (previousMonitor->getOutputSampleRate() != previousMonitorRate
                                           || previousMonitor->getOutputPeriod() != previousMonitorPeriod))
                    rollback = tr ("이전 모니터의 샘플레이트 또는 버퍼를 복원하지 못했습니다.");
            }
        }
        monitor = std::move (previousMonitor);
        openedDevice = previousInfo;
        splitMonitor.store (previousSplit && hadDevice, std::memory_order_release);
        stereoOutputsOnly.store (previousStereoOnly, std::memory_order_relaxed);
        // A failed rollback must not leave a half-working split graph that the UI reports as running.
        if (rollback.isNotEmpty())
        {
            deviceManager.closeAudioDevice();
            if (monitor != nullptr) monitor->stop();
        }
        ensureCallback();
        return trf ("오디오 장치를 열지 못했습니다: {0}{1}", error, (! hadDevice ? juce::String()
               : rollback.isNotEmpty() ? trf (" (이전 장치로 되돌리기도 실패: {0})", rollback)
                                       : tr (" (이전 장치로 되돌렸습니다)")));
    }

    openedDevice = wanted;
    splitMonitor.store (split, std::memory_order_release);
    stereoOutputsOnly.store (! wanted.isAsio(), std::memory_order_relaxed);
    ensureCallback();
    openedDevice = getOpenDevice();
    recoverDevice = openedDevice;   // what recoverStoppedDevice() brings back, at the rate and buffer it runs at now
    recoverDueMs = 0.0;
    recoverTries = 0;
    return {};
}

MixDevice MixEngine::getOpenDevice() const
{
    if (auto* device = deviceManager.getCurrentAudioDevice(); device != nullptr && device->isOpen())
    {
        const auto setup = deviceManager.getAudioDeviceSetup();
        return { deviceManager.getCurrentAudioDeviceType(), setup.inputDeviceName,
                 isSplitMonitor() ? openedDevice.output : setup.outputDeviceName,
                 device->getCurrentBufferSizeSamples(), device->getCurrentSampleRate(), openedDevice.sampleFormat };
    }
    return {};
}

#if JUCE_WINDOWS && JUCE_WASAPI
MixEngine::DeviceFormat MixEngine::describeDeviceFormat (DeviceFormat::Kind kind, const juce::WasapiFormatInfo& input,
                                                        const juce::WasapiFormatInfo& output, const juce::String& choice, int asioBits)
{
    DeviceFormat result;
    result.kind = kind;
    if (kind == DeviceFormat::Kind::none) return result;
    if (kind == DeviceFormat::Kind::asio)
    {
        result.inputBits = result.outputBits = asioBits;
        return result;
    }
    const auto [wantedBits, wantedFloat] = preferredFormat (choice);
    auto direction = [&] (const juce::WasapiFormatInfo& info, int& bits, bool& isFloat, double& rate, int& accepted, bool& refused)
    {
        if (info.streamBits <= 0) return;
        if (kind == DeviceFormat::Kind::windowsShared)
        {
            bits = info.deviceBits;
            isFloat = bits > 0 && info.deviceIsFloat;
            rate = info.deviceSampleRate;
        }
        else
        {
            bits = info.streamBits;
            isFloat = info.streamIsFloat;
            accepted = info.exclusiveFormats;
            refused = wantedBits > 0 && (bits != wantedBits || isFloat != wantedFloat);
        }
    };
    direction (input, result.inputBits, result.inputFloat, result.inputDeviceRate, result.inputAccepted, result.inputRefused);
    direction (output, result.outputBits, result.outputFloat, result.outputDeviceRate, result.outputAccepted, result.outputRefused);
    return result;
}
#endif

MixEngine::DeviceFormat MixEngine::getDeviceFormat() const
{
    DeviceFormat result;
    auto* inputDevice = deviceManager.getCurrentAudioDevice();
    if (inputDevice == nullptr || ! inputDevice->isOpen() || ! isDeviceRunning()) return result;
    const auto type = inputDevice->getTypeName();
    if (type.containsIgnoreCase ("ASIO"))
    {
        result.kind = DeviceFormat::Kind::asio;
        result.inputBits = result.outputBits = inputDevice->getCurrentBitDepth();
        if (! inputDevice->getActiveInputChannels().isZero()) result.inputStreamRate = inputDevice->getCurrentSampleRate();
        if (! inputDevice->getActiveOutputChannels().isZero()) result.outputStreamRate = inputDevice->getCurrentSampleRate();
        return result;
    }
    if (! AudioBackends::isWindows (type)) return result;
    result.kind = type == "Windows Audio (Exclusive Mode)" ? DeviceFormat::Kind::windowsExclusive : DeviceFormat::Kind::windowsShared;
    auto* outputDevice = isSplitMonitor() ? (monitor != nullptr ? monitor->getDevice() : nullptr) : inputDevice;
    bool inputKnown = false, outputKnown = false;
   #if JUCE_WINDOWS && JUCE_WASAPI
    juce::WasapiFormatInfo input, output;
    inputKnown = outputKnown = juce::getWasapiFormatInfo (*inputDevice, input, output);
    if (isSplitMonitor())
    {
        output = {};
        juce::WasapiFormatInfo unused;
        outputKnown = outputDevice != nullptr && outputDevice->isOpen()
                      && juce::getWasapiFormatInfo (*outputDevice, unused, output);
    }
    result = describeDeviceFormat (result.kind, input, output, openedDevice.sampleFormat);
   #endif
    if (! inputDevice->getActiveInputChannels().isZero()) result.inputStreamRate = inputDevice->getCurrentSampleRate();
    if (outputDevice != nullptr && outputDevice->isOpen() && isMonitorRunning() && ! outputDevice->getActiveOutputChannels().isZero())
        result.outputStreamRate = outputDevice->getCurrentSampleRate();
    if (result.kind == DeviceFormat::Kind::windowsExclusive)
    {
        // Non-WASAPI devices (test fakes) know only their bit count, never supported formats or refusal.
        if (! inputKnown && ! inputDevice->getActiveInputChannels().isZero())
            result.inputBits = inputDevice->getCurrentBitDepth();
        if (! outputKnown && outputDevice != nullptr && outputDevice->isOpen() && ! outputDevice->getActiveOutputChannels().isZero())
            result.outputBits = outputDevice->getCurrentBitDepth();
    }
    return result;
}

juce::String MixEngine::setBufferSize (int samples)
{
    const auto current = getOpenDevice();
    if (current.type == "Windows Audio") return {}; // the shared-mode period is chosen by Windows
    if (current.input.isEmpty())
        return tr ("열린 오디오 장치가 없습니다.");
    if (samples <= 0 || current.bufferSize == samples) return {};
    auto wanted = current;
    wanted.bufferSize = samples;
    return openDevice (wanted);
}

juce::String MixEngine::restartDevice()
{
    auto current = getOpenDevice();
    if (current.input.isEmpty()) current = openedDevice;
    if (current.input.isEmpty())
        return tr ("장치를 다시 열지 못했습니다. 설정에서 장치를 다시 고르세요.");
    return openDevice (current);
}

juce::String MixEngine::openSessionDevice (const MixDevice& device)
{
    if (device.input.isEmpty()) return {};
    const auto current = getOpenDevice();
    if (isRunningWhole() && current.type == device.type && current.input == device.input
        && current.output == (device.isAsio() ? device.input : device.output)
        && (device.type != "Windows Audio (Exclusive Mode)" || current.sampleFormat == device.sampleFormat)
        && (device.bufferSize <= 0 || device.type == "Windows Audio" || current.bufferSize == device.bufferSize)
        && (device.sampleRate <= 0.0 || juce::approximatelyEqual (current.sampleRate, device.sampleRate)))
    {
        applySampleFormat (device.sampleFormat);
        openedDevice.sampleFormat = device.sampleFormat;
        const auto error = openAllChannels();
        ensureCallback();
        return error;
    }
    const auto error = openDevice (device);
    return error.isEmpty() ? juce::String() : trf ("세션의 {0}", error);
}

void MixEngine::shutdown()
{
    stopTimer();
    recoverDevice = {};
    recorder.requestStop(); // stop accepting new recording input before joining the device callback
    removeCallback();
    studioEngine.deviceStopped();
    recorder.finish();
    setObsEnabled (false);
    deviceManager.closeAudioDevice();
    if (monitor != nullptr) monitor->stop();
    monitor.reset();
    splitMonitor.store (false, std::memory_order_release);
}

bool MixEngine::isMonitorRunning() const noexcept
{
    return isDeviceRunning() && (isSplitMonitor() ? monitor != nullptr && monitor->isRunning()
                                && publishedMonitor.load() != nullptr && ! monitorRestartRequested.load (std::memory_order_acquire)
                                : getNumDeviceOutputs() > 0);
}

void MixEngine::recoverStoppedDevice()
{
    // Only with no device open at all: one that is open (a driver's control panel on screen, a split monitor being
    // rebuilt) is left to its own handling.
    if (recoverDevice.input.isEmpty() || isDeviceRunning() || getOpenDevice().input.isNotEmpty())
    {
        recoverDueMs = 0.0;
        recoverTries = 0;
        return;
    }
    const double now = juce::Time::getMillisecondCounterHiRes();
    if (recoverDueMs <= 0.0)
    {
        recoverDueMs = now + 1000.0;   // the first try a second after the stop: the interface is still coming back
        return;
    }
    if (now < recoverDueMs) return;

    const auto wanted = recoverDevice;
    if (openDevice (wanted).isEmpty()) return;   // running again; openDevice() cleared the schedule

    // not back yet: every second, from the tenth try every 5 s (a driver loads for each try while it is unplugged)
    ++recoverTries;
    recoverDueMs = juce::Time::getMillisecondCounterHiRes() + (recoverTries < 10 ? 1000.0 : 5000.0);
    if (openedDevice.input.isEmpty()) openedDevice = wanted;   // as before the try: the settings' restart still knows it
}

void MixEngine::timerCallback()
{
    recoverStoppedDevice();
    if (! isSplitMonitor() || monitor == nullptr || ! isDeviceRunning()) return;
    auto* input = deviceManager.getCurrentAudioDevice();
    auto* type = findType (openedDevice.type);
    if (input == nullptr || type == nullptr || ! input->isOpen()) return;
    // Consume only requests made before this attempt; input restarts during close/open must survive it.
    const bool inputRestart = monitorRestartRequested.exchange (false, std::memory_order_acq_rel);
    if (! monitor->needsRestart() && ! inputRestart) return;

    // Leave input DSP and OBS running throughout output close/open/start. A callback holding the old
    // pointer finishes normally; new callbacks skip monitor delivery until the replacement is ready.
    publishedMonitor.store (nullptr);
    if (monitorReaders.load() != 0)
    {
        monitorRestartRequested.store (true, std::memory_order_release);
        return; // retry on the next timer tick, never wait for the graph
    }
    monitor->stop(); // join the output callback before reading its last announced format
    const auto rate = monitor->getRestartOutputRate();
    const auto period = monitor->getRestartOutputPeriod();
    monitor = std::make_unique<MonitorOutput>();
    monitor->start (*type, openedDevice.output, input->getCurrentSampleRate(), input->getCurrentBufferSizeSamples(), period, rate);
    publishedMonitor.store (monitor.get()); // a failed rebuild stays stopped and visible until the operator retries
    openedDevice = getOpenDevice();
}

double MixEngine::getLatencyMs() const
{
    return inputLatencyMs.load (std::memory_order_relaxed) + outputLatencyMs.load (std::memory_order_relaxed)
           + (isSplitMonitor() && monitor != nullptr ? monitor->getLatencyMs() : 0.0);
}

int MixEngine::getXRunCount() const
{
    int count = 0;
    if (auto* device = deviceManager.getCurrentAudioDevice())
        count = juce::jmax (0, device->getXRunCount());
    if (isSplitMonitor() && monitor != nullptr)
        count += (int) juce::jmin<std::uint64_t> (1000000000, monitor->getUnderruns() + monitor->getOverruns());
    return count;
}

//==============================================================================
void MixEngine::prepare (double newSampleRate, int newBlockSize, const juce::BigInteger& activeInputs)
{
    newBlockSize = juce::jmax (16, newBlockSize);
    const juce::ScopedLock sl (lock);
    if (sampleRate.load() != newSampleRate) ++recordingFormatEpoch;
    recorder.prepareFormat ({ newSampleRate, newBlockSize, recordingFormatEpoch });
    studioEngine.prepare (newSampleRate, newBlockSize, activeInputs);
    transport.prepare (newSampleRate);
    sampleRate.store (newSampleRate, std::memory_order_relaxed);
    blockSize.store (newBlockSize, std::memory_order_relaxed);
    chBuf.setSize (2, newBlockSize, false, true, true);
    preBuf.setSize (2, newBlockSize, false, true, true);
    masterBus.setSize (2, newBlockSize, false, true, true);
    monitorStage.setSize (2, newBlockSize, false, true, true);
    studioPlayback.setSize (2, newBlockSize, false, true, true);
    studioSend.setSize (2, newBlockSize, false, true, true);
    partnerRawSend.setSize (2, newBlockSize, false, true, true);
    monitorPairs.initial = true;

    for (auto& b : fxBus)
        b.setSize (2, newBlockSize, false, true, true);

    for (auto& c : channels)
    {
        c->output.reset();
        c->chain->prepare (newSampleRate, newBlockSize);
    }

    for (auto& a : auxNodes)
    {
        a->bus.setSize (2, newBlockSize, false, true, true);
        a->chain->prepare (newSampleRate, newBlockSize);
        a->monoApplied = a->mono.load (std::memory_order_relaxed);
        a->switchGain = 1.0f;
        a->output.reset();
        a->directFirstApplied = a->output.directFirst.load (std::memory_order_relaxed);
        a->panCurrent = a->panTarget = channelPanGains (a->pan.load (std::memory_order_relaxed), ! a->monoApplied);
        a->panRemaining = 0;
    }

    for (auto& f : fxNodes)
    {
        f->output.reset();
        f->chain->prepare (newSampleRate, newBlockSize);
    }

    master.chain->prepare (newSampleRate, newBlockSize);
    loudness.prepare (newSampleRate);
    obsSender.deviceStarted (newSampleRate);
    collab.prepare (newSampleRate, newBlockSize);
}

void MixEngine::setObsEnabled (bool enabled)
{
    obsSender.setEnabled (enabled);
    collab.setObsEnabled (enabled);
}

void MixEngine::finishOutput (float* const* outputs, int numOutputs, int offset, const collab::contracts::RenderedSources& sources,
                             float* const* splitBuffer, MonitorOutput* monitorOutput,
                             collab::contracts::AudioSourceView masterSource) noexcept
{
    const int frames = sources.frames;
    recorder.push (masterSource, sources.remote[0], sources.remote[1], frames);
    for (size_t slot = 0; slot < sources.remote.size(); ++slot)
    {
        const auto& source = sources.remote[slot];
        float left = 0, right = 0;
        for (int n = 0; n < sources.frames; ++n)
        {
            if (source.left) left = std::max (left, std::abs (source.left[n]));
            if (source.right) right = std::max (right, std::abs (source.right[n]));
        }
        collabMeters[slot].push (left, right);
    }
    // The partner joins after the master on the master's pair, on a pair of its own, or nowhere when it is heard
    // through OBS monitoring; never the master bus, which the partner and the 'LiveMix' OBS source receive.
    using Route = collab::CollabAudio::Route;
    const auto route = collab.getRoute();
    const int first = outputFirst (route == Route::direct ? collab.getRouteFirst() : master.outputFirst.load (std::memory_order_relaxed));
    const int count = splitBuffer != nullptr ? 2 : numOutputs;
    // renderMonitor resolves the configured route. Alias its requested pair to the
    // actual device pair, including the existing stereo-only split-output remap.
    std::array<float*, maxDeviceChannels> routed {};
    const int requested = route == Route::direct ? collab.getRouteFirst() : 0;
    for (int ch = 0; ch < 2 && route != Route::obs; ++ch)
        if (first + ch < count && requested + ch < maxDeviceChannels)
            routed[(size_t) (requested + ch)] = splitBuffer != nullptr ? splitBuffer[first + ch]
                : (outputs[first + ch] != nullptr ? outputs[first + ch] + offset : nullptr);
    collab.renderMonitor (sources, routed.data(), maxDeviceChannels, requested);
    if (splitBuffer != nullptr && monitorOutput != nullptr)
        monitorOutput->push (splitBuffer[0], splitBuffer[1], frames);
}

void MixEngine::addToOutputs (float* const* outputs, int numOutputs, int first, const juce::AudioBuffer<float>& source, int offset, int numSamples) noexcept
{
    for (int k = 0; k < 2; ++k)
    {
        const int idx = first + k;

        if (idx >= 0 && idx < numOutputs && outputs[idx] != nullptr)
            juce::FloatVectorOperations::add (outputs[idx] + offset, source.getReadPointer (k), numSamples);
    }
}

void MixEngine::renderBlock (const float* const* inputs, int numInputs, float* const* outputs, int numOutputs, int numSamples)
{
    const auto rawTicket = collab.rawTicket(); // one capture boundary for all chunks of this callback
    const juce::ScopedNoDenormals noDenormals;   // a decaying tail must not slide into subnormal arithmetic on the callback
    for (int ch = 0; ch < numOutputs; ++ch)
        if (outputs[ch] != nullptr)
            juce::FloatVectorOperations::clear (outputs[ch], numSamples);

    if (numSamples <= 0)
        return;

    const MonitorAccess monitorAccess (*this);
    auto* const monitorOutput = monitorAccess.output;
    // the graph is swapped on the message thread under this lock (a structural edit, a session): the callback never
    // waits for it. A busy graph sends local silence; the independent peer still reaches the output.
    const juce::ScopedTryLock sl (lock);

    if (! sl.isLocked())
    {
        obsSender.writeSilence (numSamples);
        collab.pushLocal (nullptr, nullptr, numSamples, { rawTicket, nullptr, nullptr });
        const int chunk = juce::jlimit (1, 512, blockSize.load());
        for (int offset = 0; offset < numSamples; offset += chunk)
        {
            const int n = juce::jmin (chunk, numSamples - offset);
            float* silence[2] { collabMonitorSilence[0].data(), collabMonitorSilence[1].data() };
            const bool split = isSplitMonitor();
            if (split) { std::fill_n (silence[0], n, 0.0f); std::fill_n (silence[1], n, 0.0f); }
            finishOutput (outputs, numOutputs, offset, collab.renderSources (n), split ? silence : nullptr, monitorOutput, {});
        }
        return; // the graph did not run: the sample clock does not advance
    }

    const int chunkSize = juce::jmax (1, masterBus.getNumSamples());   // a driver may deliver more than announced: chunk, never grow
    transport.beginBlock(); // only the graph callback, after the early return on a busy graph
    const double sr = sampleRate.load (std::memory_order_relaxed);
    const float rampStepPerSample = (float) (1.0 / juce::jmax (1.0, onOffRampSeconds * sr));
    const int routeRamp = juce::jmax (1, (int) std::ceil (onOffRampSeconds * sr));
    const int panRampSamples = juce::jmax (1, juce::roundToInt (panRampSeconds * sr));

    for (int offset = 0; offset < numSamples; offset += chunkSize)
    {
        transport.setChunkOffset (offset);
        const int n = juce::jmin (chunkSize, numSamples - offset);
        const bool split = isSplitMonitor();
        if (split) monitorStage.clear (0, n);
        auto* const* routedOutputs = split ? monitorStage.getArrayOfWritePointers() : outputs;
        const int routedCount = split ? 2 : numOutputs;
        const int routedOffset = split ? 0 : offset;
        masterBus.clear (0, n);
        const auto toMaster = [&] (OutputRoutes& route, const juce::AudioBuffer<float>& source)
        {
            addRoute (masterBus.getArrayOfWritePointers(), 2, 0, 0, 2, source, n, route.masterLevel,
                      route.toMaster.load (std::memory_order_relaxed), routeRamp);
        };
        const auto toDevice = [&] (OutputPairs& pairs, const juce::AudioBuffer<float>& source, int first, bool enabled, int width)
        {
            if (pairs.initial)
            {
                pairs.levels.fill (0);
                if (enabled) pairs.levels[(size_t) first] = routeRamp;
                pairs.initial = false;
            }
            for (int i = 0; i < maxDeviceChannels; ++i)
            {
                auto& level = pairs.levels[(size_t) i];
                if (level != 0 || (enabled && i == first))
                    addRoute (routedOutputs, routedCount, i, routedOffset, width, source, n, level, enabled && i == first, routeRamp);
            }
        };
        const auto toDirect = [&] (OutputRoutes& route, const juce::AudioBuffer<float>& source, int first, bool mono = false)
        {
            const int width = mono && ! stereoOutputsOnly.load (std::memory_order_relaxed) ? 1 : 2;
            toDevice (route.pairs, source, outputFirst (first, mono), route.direct.load (std::memory_order_relaxed), width);
        };
        const auto studioSource = studioEngine.collabSource();
        const bool sendRaw = studioSource == studio::StudioEngine::CollabSource::raw;
        if (sendRaw) studioSend.clear (0, n);
        if (rawTicket) partnerRawSend.clear (0, n);
        studioEngine.beginChunk (inputs, numInputs, offset, n);
        const int numFx = juce::jmin (maxFx, (int) fxNodes.size());

        for (int f = 0; f < numFx; ++f)
            fxBus[(size_t) f].clear (0, n);

        for (auto& node : auxNodes)
            node->bus.clear (0, n);

        for (auto& node : channels)
        {
            const bool stereo = node->stereo.load (std::memory_order_relaxed);
            copyDeviceInput (chBuf, inputs, numInputs, node->inputFirst.load (std::memory_order_relaxed), stereo, offset, n);
            studioEngine.captureRaw (node->id, chBuf);
            if (studioSource)
                node->rawInputMeter.push (chBuf.getMagnitude (0, 0, n), chBuf.getMagnitude (1, 0, n));

            // mic ON/OFF: a short linear ramp (applied below, to the sends as well). Worked out first: a mic that is
            // fully off skips its chain when asked to - no plugin CPU for a mic nobody hears, like an archived track
            const float target = node->on.load (std::memory_order_relaxed) && ! node->muted.load (std::memory_order_relaxed)
                                     && ! allChannelsMuted.load (std::memory_order_relaxed) ? 1.0f : 0.0f;
            if (target > 0 && node->processedWhileOff) continue;   // resumeMutedChains is clearing this chain
            const float start = node->onGain;
            const float end = rampEnd (start, target, rampStepPerSample * (float) n);

            if (sendRaw && (start > 0 || end > 0))
                for (int side = 0; side < 2; ++side)
                    studioSend.addFromWithRamp (side, 0, chBuf.getReadPointer (side), n, start, end);
            if (rawTicket && (start > 0 || end > 0))
                for (int side = 0; side < 2; ++side)
                    partnerRawSend.addFromWithRamp (side, 0, chBuf.getReadPointer (side), n, start, end);
            node->onGain = end;
            const bool fullyOff = start <= 0.0f && end <= 0.0f;

            if (fullyOff)
                for (auto& send : node->auxSends)
                    send.current = send.enabled.load (std::memory_order_relaxed) ? 1.0f : 0.0f;

            const auto panTarget = channelPanGains (node->pan.load (std::memory_order_relaxed), stereo);

            if (panTarget != node->panTarget)
            {
                node->panTarget = panTarget;
                node->panRemaining = panRampSamples;   // retarget from the gain the preceding block reached
            }

            if (fullyOff)
            {
                node->output.reset();
                node->panCurrent = panTarget;   // a pan moved while off must not start from a stale position on unmute
                node->panRemaining = 0;
            }

            if (fullyOff && skipChainWhenOff.load (std::memory_order_relaxed))
            {
                node->meter.push (chBuf.getMagnitude (0, 0, n), chBuf.getMagnitude (1, 0, n));   // the mic itself: it is alive

                if (node->chain->isParameterDeliveryPending())
                {
                    // a value set from outside (Stream Deck) while the mic sleeps: one silent block hands it to the
                    // plugins, so a save before the mic returns keeps it. Nobody hears it: the mic stays skipped below.
                    chBuf.clear (0, n);
                    node->chain->process (chBuf, n);
                }

                node->chain->markProcessingSkipped();   // bypass changes made while silent must be settled before audio returns

                for (int f = 0; f < numFx; ++f)   // a send fader moved while off: no ramp from a stale level when the mic returns
                    node->sends[(size_t) f].current = node->sends[(size_t) f].amount.load (std::memory_order_relaxed);

                continue;
            }

            // the sends, read once per block: the pre tap and the routing below see the same amounts and pre / post
            // flags. A moved fader ramps from the level the last block ended on (no zipper click).
            float sendAmount[(size_t) maxFx] = {};
            float sendFrom[(size_t) maxFx] = {};
            bool sendPre[(size_t) maxFx] = {};
            bool anyPre = false;

            for (int f = 0; f < numFx; ++f)
            {
                sendAmount[(size_t) f] = node->sends[(size_t) f].amount.load (std::memory_order_relaxed);
                sendFrom[(size_t) f] = node->sends[(size_t) f].current;
                sendPre[(size_t) f] = node->sends[(size_t) f].pre.load (std::memory_order_relaxed);
                anyPre = anyPre || (sendPre[(size_t) f] && (sendAmount[(size_t) f] > 0.0f || sendFrom[(size_t) f] > 0.0f));
            }

            if (anyPre)
            {
                preBuf.copyFrom (0, 0, chBuf, 0, 0, n);
                preBuf.copyFrom (1, 0, chBuf, 1, 0, n);
            }

            node->chain->process (chBuf, n);
            node->meter.push (chBuf.getMagnitude (0, 0, n), chBuf.getMagnitude (1, 0, n));   // what the chain delivers, before the switch

            if (fullyOff)
            {
                node->processedWhileOff = node->chain->getNumSlots() > 0;
                for (int f = 0; f < numFx; ++f)   // the sends follow their faders silently while the mic is off
                    node->sends[(size_t) f].current = sendAmount[(size_t) f];

                continue;   // off (the chain kept running, as asked): nothing reaches the buses, the sends included
            }

            if (! juce::approximatelyEqual (start, 1.0f) || ! juce::approximatelyEqual (end, 1.0f))
            {
                chBuf.applyGainRamp (0, n, start, end);

                if (anyPre)
                    preBuf.applyGainRamp (0, n, start, end);
            }

            for (int f = 0; f < numFx; ++f)
            {
                const float amount = sendAmount[(size_t) f];
                const float from = sendFrom[(size_t) f];
                node->sends[(size_t) f].current = amount;

                if (amount <= 0.0f && from <= 0.0f)
                    continue;

                const auto& source = sendPre[(size_t) f] ? preBuf : chBuf;
                fxBus[(size_t) f].addFromWithRamp (0, 0, source.getReadPointer (0), n, from, amount);
                fxBus[(size_t) f].addFromWithRamp (1, 0, source.getReadPointer (1), n, from, amount);
            }

            // Aux sends are unity, post-chain and post-switch, before the mic's pan and output routing.
            for (size_t a = 0; a < auxNodes.size(); ++a)
            {
                auto& send = node->auxSends[a];
                const float from = send.current;
                const float to = rampEnd (from, send.enabled.load (std::memory_order_relaxed) ? 1.0f : 0.0f,
                                          rampStepPerSample * (float) n);
                send.current = to;
                if (from <= 0.0f && to <= 0.0f)
                    continue;
                for (int side = 0; side < 2; ++side)
                    auxNodes[a]->bus.addFromWithRamp (side, 0, chBuf.getReadPointer (side), n, from, to);
            }

            // FX and aux sends keep their stereo image; only the mic's own outputs are panned.
            applyPanRamp (chBuf, n, node->panCurrent, panTarget, node->panRemaining);

            toMaster (node->output, chBuf);
            toDirect (node->output, chBuf, node->output.directFirst.load (std::memory_order_relaxed));
        }

        // All mic sends for this chunk are ready. Auxes reach the master in this same chunk, with no block delay.
        for (auto& node : auxNodes)
        {
            auto& bus = node->bus;
            const bool requestedMono = node->mono.load (std::memory_order_relaxed);
            const int requestedFirst = node->output.directFirst.load (std::memory_order_relaxed);
            const float pan = node->pan.load (std::memory_order_relaxed);
            const float target = node->on.load (std::memory_order_relaxed) ? 1.0f : 0.0f;
            if (target > 0 && node->processedWhileOff) continue;
            const float start = node->onGain;
            const float end = rampEnd (start, target, rampStepPerSample * (float) n);
            node->onGain = end;
            const bool fullyOff = start <= 0.0f && end <= 0.0f;
            if (fullyOff)
            {
                node->output.reset();
                node->monoApplied = requestedMono;
                node->switchGain = 1.0f;
            }
            if (node->monoApplied == requestedMono)
                node->directFirstApplied = requestedFirst;
            const bool mono = node->monoApplied;
            const float switchStart = node->switchGain;
            const float switchTarget = mono == requestedMono ? 1.0f : 0.0f;
            const int switchSamples = juce::jmin (n, (int) std::ceil (std::abs (switchTarget - switchStart) / rampStepPerSample));
            const float switchEnd = rampEnd (switchStart, switchTarget, rampStepPerSample * (float) switchSamples);
            node->switchGain = switchEnd;

            if (mono)
                foldToMono (bus, n);
            const auto panTarget = channelPanGains (pan, ! mono);
            if (panTarget != node->panTarget)
            {
                node->panTarget = panTarget;
                node->panRemaining = panRampSamples;
            }
            if (fullyOff)
            {
                node->panCurrent = panTarget;
                node->panRemaining = 0;
            }
            if (fullyOff && skipChainWhenOff.load (std::memory_order_relaxed))
            {
                if (node->chain->isParameterDeliveryPending())
                {
                    chBuf.clear (0, n);   // as for a mic: one silent block (not this aux's signal) that nobody hears
                    node->chain->process (chBuf, n);
                }
                node->chain->markProcessingSkipped();
            }
            else
            {
                node->chain->process (bus, n);
                if (fullyOff) node->processedWhileOff = node->chain->getNumSlots() > 0;
            }

            if (mono)
                foldToMono (bus, n);

            // Same as a mic: post-chain before the switch, or raw input when the sleeping chain is skipped.
            node->meter.push (bus.getMagnitude (0, 0, n), bus.getMagnitude (1, 0, n));
            if (fullyOff)
                continue;
            if (! juce::approximatelyEqual (start, 1.0f) || ! juce::approximatelyEqual (end, 1.0f))
                bus.applyGainRamp (0, n, start, end);
            // Multiply the ON ramp by a separate 5 ms mode ramp on both output paths. A large chunk stays
            // silent after the fade, so the mode can change at its end without stretching the fade itself.
            if (switchSamples > 0)
                bus.applyGainRamp (0, switchSamples, switchStart, switchEnd);
            if (n > switchSamples && switchEnd != 1.0f)
                bus.applyGain (switchSamples, n - switchSamples, switchEnd);

            // A mono direct output is independent of pan. Stereo-only endpoints receive the same mono on both sides.
            if (mono) toDirect (node->output, bus, node->directFirstApplied, true);
            applyPanRamp (bus, n, node->panCurrent, panTarget, node->panRemaining);
            toMaster (node->output, bus);
            if (! mono) toDirect (node->output, bus, node->directFirstApplied);

            if (mono != requestedMono && switchEnd == 0.0f)
            {
                node->monoApplied = requestedMono;
                node->directFirstApplied = requestedFirst;
                node->output.pairs.initial = true;   // the mode ramp has already brought the old pair to silence
                node->panCurrent = node->panTarget = channelPanGains (pan, ! requestedMono);
                node->panRemaining = 0;   // never carry a mono pan coefficient into stereo direct output
            }
        }

        for (int f = 0; f < numFx; ++f)
        {
            auto& fx = *fxNodes[(size_t) f];
            auto& bus = fxBus[(size_t) f];
            fx.chain->process (bus, n);
            const float ret = fx.muted.load (std::memory_order_relaxed) || allFxMuted.load (std::memory_order_relaxed)
                                      || ! fx.on.load (std::memory_order_relaxed)
                                  ? 0.0f : fx.returnAmount.load (std::memory_order_relaxed);
            const float retFrom = fx.returnCurrent;
            fx.returnCurrent = ret;

            if (! juce::approximatelyEqual (ret, 1.0f) || ! juce::approximatelyEqual (retFrom, 1.0f))
                bus.applyGainRamp (0, n, retFrom, ret);   // a moved return fader ramps across the block

            if (fx.mono.load (std::memory_order_relaxed))
            {
                // mono: the two sides summed at half level on both outputs (an identical pair keeps its level)
                bus.addFrom (0, 0, bus, 1, 0, n);
                bus.applyGain (0, 0, n, 0.5f);
                bus.copyFrom (1, 0, bus, 0, 0, n);
            }

            fx.meter.push (bus.getMagnitude (0, 0, n), bus.getMagnitude (1, 0, n));

            toMaster (fx.output, bus);
            toDirect (fx.output, bus, fx.output.directFirst.load (std::memory_order_relaxed));
        }

        master.chain->process (masterBus, n);
        master.meter.push (masterBus.getMagnitude (0, 0, n), masterBus.getMagnitude (1, 0, n));
        loudness.process (masterBus.getReadPointer (0), masterBus.getReadPointer (1), n);
        obsSender.write (masterBus.getReadPointer (0), masterBus.getReadPointer (1), n);
        const bool hasPlayback = studioEngine.renderPlaybackChunk (studioPlayback, n);
        const auto* send = &masterBus;
        if (sendRaw || (studioSource && hasPlayback))
        {
            for (int side = 0; side < 2; ++side)
            {
                if (! sendRaw) studioSend.copyFrom (side, 0, masterBus, side, 0, n);
                if (hasPlayback) studioSend.addFrom (side, 0, studioPlayback, side, 0, n);
            }
            send = &studioSend;
        }
        collab.pushLocal (send->getReadPointer (0), send->getReadPointer (1), n,
                          { rawTicket, partnerRawSend.getReadPointer (0), partnerRawSend.getReadPointer (1) });
        const int mainFirst = outputFirst (master.outputFirst.load (std::memory_order_relaxed));
        toDevice (monitorPairs, masterBus, mainFirst, ! isMonitorMuted(), 2);
        if (hasPlayback)
        {
            // 녹음 모니터 (gom 2026-12-10 "같은 asio 장치 내에서 아웃풋을 다른걸 고르게"): another output pair of this
            // same device, or the master's pair (기본). A pair this device does not have plays on the master's pair.
            const int wanted = playbackFirst.load (std::memory_order_relaxed);
            const int first = wanted < 0 ? mainFirst : outputFirst (wanted);
            const bool hasPair = first + 1 < routedCount && routedOutputs[first] != nullptr && routedOutputs[first + 1] != nullptr;
            addToOutputs (routedOutputs, routedCount, hasPair ? first : mainFirst, studioPlayback, routedOffset, n);
        }
        const auto sources = collab.renderSources (n, [&] (const auto& raw, const auto& plans)
        {
            studio::PartnerRawBlocks partners {};
            static_assert (studio::maxConnectedPartners == collab::contracts::remoteSlots);
            for (size_t i = 0; i < partners.size(); ++i)
            {
                const auto& b = raw[i];
                if (! plans[i] || ! plans[i]->span.frames) continue;
                // Stamp the current transport block. The delayed PCM belongs
                // to a different block and must never enter this reservation.
                partners[i] = { b.participantId, b.handle, b.streamEpoch, b.channels, n, nullptr, nullptr, true, 0, 0, plans[i] };
            }
            studioEngine.capturePartnerRaw (partners);
        });
        studioEngine.commitChunk (n);
        finishOutput (outputs, numOutputs, offset, sources, split ? monitorStage.getArrayOfWritePointers() : nullptr, monitorOutput,
                      { masterBus.getReadPointer (0), masterBus.getReadPointer (1) });
    }
    transport.advance (numSamples); // once for the full device callback, never per chain or chunk
}

//==============================================================================
void MixEngine::audioDeviceIOCallbackWithContext (const float* const* inputChannelData, int numInputChannels,
                                                  float* const* outputChannelData, int numOutputChannels,
                                                  int numSamples, const juce::AudioIODeviceCallbackContext&)
{
    const auto t0 = juce::Time::getHighResolutionTicks();
    renderBlock (inputChannelData, numInputChannels, outputChannelData, numOutputChannels, numSamples);
    const double seconds = juce::Time::highResolutionTicksToSeconds (juce::Time::getHighResolutionTicks() - t0);
    const double blockSeconds = numSamples / juce::jmax (1.0, sampleRate.load (std::memory_order_relaxed));
    const double load = seconds / juce::jmax (1.0e-6, blockSeconds);
    dspLoad.store (dspLoad.load (std::memory_order_relaxed) * 0.9 + load * 0.1, std::memory_order_relaxed);
}

void MixEngine::audioDeviceAboutToStart (juce::AudioIODevice* device)
{
    const double sr = device->getCurrentSampleRate();
    const int bs = device->getCurrentBufferSizeSamples();
    const MonitorAccess monitorAccess (*this);
    if (isSplitMonitor())
    {
        if (auto* output = monitorAccess.output)
        {
            if (output->getInputSampleRate() != sr || output->getInputPeriod() != bs)
                output->requestRestart();
        }
        else
            monitorRestartRequested.store (true, std::memory_order_release);
    }
    const double inputMs = 1000.0 * device->getInputLatencyInSamples() / juce::jmax (1.0, sr);
    inputLatencyMs.store (inputMs, std::memory_order_relaxed);
    outputLatencyMs.store (1000.0 * device->getOutputLatencyInSamples() / juce::jmax (1.0, sr), std::memory_order_relaxed);
    // prepare() publishes the new rate or rewinds the v2 source clock; the transport
    // must see the new device latency when it detects either restart signal.
    collab.setDeviceLatencyMs (inputMs, juce::jmax (0.0, getLatencyMs() - inputMs));
    const auto activeInputs = device->getActiveInputChannels();
    prepare (sr > 0.0 ? sr : 48000.0, bs > 0 ? bs : 256, activeInputs);
    numDeviceInputs.store (activeInputs.countNumberOfSetBits(), std::memory_order_relaxed);
    numDeviceOutputs.store (isSplitMonitor() ? 2 : device->getActiveOutputChannels().countNumberOfSetBits(), std::memory_order_relaxed);
    deviceRunning.store (device->isOpen(), std::memory_order_release);   // JUCE's ASIO reset starts the callback even when the reopen failed
    if (! device->isOpen()) studioEngine.deviceStopped();
}

void MixEngine::audioDeviceStopped()
{
    studioEngine.deviceStopped();
    deviceRunning.store (false, std::memory_order_release);
    const MonitorAccess monitorAccess (*this);
    if (isSplitMonitor())
    {
        if (auto* output = monitorAccess.output) output->requestRestart();
        else monitorRestartRequested.store (true, std::memory_order_release);
    }
    dspLoad.store (0.0, std::memory_order_relaxed);
}

void MixEngine::audioDeviceError (const juce::String&)
{
    studioEngine.deviceStopped();
    deviceRunning.store (false, std::memory_order_release);   // the status line says "오디오 멈춤" instead of pretending
    const MonitorAccess monitorAccess (*this);
    if (isSplitMonitor())
    {
        if (auto* output = monitorAccess.output) output->requestRestart();
        else monitorRestartRequested.store (true, std::memory_order_release);
    }
}

//==============================================================================
MixEngine::ChannelNode* MixEngine::findChannel (const juce::Uuid& id) const noexcept
{
    for (auto& c : channels)
        if (c->id == id)
            return c.get();

    return nullptr;
}

MixEngine::AuxNode* MixEngine::findAux (const juce::Uuid& id) const noexcept
{
    for (auto& a : auxNodes)
        if (a->id == id)
            return a.get();

    return nullptr;
}

MixEngine::FxNode* MixEngine::findFx (const juce::Uuid& id) const noexcept
{
    for (auto& f : fxNodes)
        if (f->id == id)
            return f.get();

    return nullptr;
}

int MixEngine::outputFirst (int requested, bool mono) const noexcept
{
    return stereoOutputsOnly.load (std::memory_order_relaxed) ? 0 : juce::jlimit (0, maxDeviceChannels - (mono ? 1 : 2), requested);
}

void MixEngine::OutputRoutes::set (const MixOutput& output, bool mono)
{
    directFirst.store (juce::jlimit (0, maxDeviceChannels - (mono ? 1 : 2), output.directFirst), std::memory_order_relaxed);
    toMaster.store (output.master, std::memory_order_relaxed);
    direct.store (output.direct, std::memory_order_relaxed);
}

void MixEngine::applySession (const MixSession& session, juce::StringArray* errors, bool restoreChains)
{
    if (studioEngine.isRecording())
        for (const auto& old : channels)
            if (const auto* next = session.findChannel (old->id); ! next || next->stereo != old->stereo.load())
                studioEngine.stopIfRecordingChannel (old->id);

    if (deviceManager.getCurrentAudioDevice() == nullptr)
        stereoOutputsOnly.store (! session.device.isAsio(), std::memory_order_relaxed);
    const double sr = getSampleRate();
    const int bs = getBlockSize();
    const auto factory = pluginHost.makeFactory (sr, bs);
    std::vector<juce::Uuid> oldFxOrder;   // the send ramps are indexed by FX position: a changed order snaps them
    std::vector<juce::Uuid> oldAuxOrder;  // keep each aux send's ramp with its id across a structural edit

    for (const auto& old : auxNodes)
        oldAuxOrder.push_back (old->id);

    for (const auto& old : fxNodes)
        if (old != nullptr)
            oldFxOrder.push_back (old->id);

    auto restore = [&] (PluginChain& chain, const std::vector<PluginSlotState>& states)
    {
        chain.setTimingHook (&transport);
        chain.prepare (sr, bs);
        const auto chainErrors = chain.restore (states, factory);

        if (errors != nullptr)
            errors->addArray (chainErrors);
    };

    // Everything the callback will see is built here, outside the lock. With 'restoreChains' (a file opened) every
    // node and the master chain are new and their plugins are restored before the graph knows them: the callback runs
    // the old graph until the one swap below, never a mix of the two, and no plugin restore happens under the graph
    // lock. A structural edit keeps the existing nodes (their live chains untouched) and builds only what was added.
    std::vector<std::unique_ptr<FxNode>> freshFx;
    std::vector<std::unique_ptr<ChannelNode>> freshChannels;
    std::vector<std::unique_ptr<AuxNode>> freshAuxes;
    std::unique_ptr<PluginChain> freshMaster;

    for (const auto& f : session.fx)
    {
        if (! restoreChains && findFx (f.id) != nullptr)
            continue;

        auto node = std::make_unique<FxNode>();
        node->id = f.id;
        if (allFxMuted.load (std::memory_order_relaxed))
            node->returnCurrent = 0.0f;   // every FX muted: an FX added now starts silent
        restore (*node->chain, f.chain);
        freshFx.push_back (std::move (node));
    }

    for (const auto& a : session.auxes)
    {
        if (! restoreChains && findAux (a.id) != nullptr)
            continue;

        auto node = std::make_unique<AuxNode>();
        node->id = a.id;
        node->onGain = a.on ? 1.0f : 0.0f;
        node->monoApplied = a.mono;
        node->switchGain = 1.0f;
        node->directFirstApplied = juce::jlimit (0, maxDeviceChannels - (a.mono ? 1 : 2), a.output.directFirst);
        node->bus.setSize (2, bs);
        node->panCurrent = node->panTarget = channelPanGains (clampedPan (a.pan), ! a.mono);
        restore (*node->chain, a.chain);
        freshAuxes.push_back (std::move (node));
    }

    for (const auto& c : session.channels)
    {
        if (! restoreChains && findChannel (c.id) != nullptr)
            continue;

        auto node = std::make_unique<ChannelNode>();
        node->id = c.id;
        node->onGain = c.on && ! allChannelsMuted.load (std::memory_order_relaxed) ? 1.0f : 0.0f;   // every mic muted: starts silent
        node->panCurrent = node->panTarget = channelPanGains (clampedPan (c.pan), c.stereo);
        restore (*node->chain, c.chain);
        freshChannels.push_back (std::move (node));
    }

    if (restoreChains)
    {
        freshMaster = std::make_unique<PluginChain>();
        restore (*freshMaster, session.master.chain);
    }

    // the lists the graph switches to, sized now: the swap allocates nothing under the lock
    std::vector<std::unique_ptr<FxNode>> newFx, retiredFx;
    std::vector<std::unique_ptr<ChannelNode>> newChannels, retiredChannels;
    std::vector<std::unique_ptr<AuxNode>> newAuxes, retiredAuxes;
    std::unique_ptr<PluginChain> retiredMaster;
    newFx.reserve (session.fx.size());
    newChannels.reserve (session.channels.size());
    newAuxes.reserve (session.auxes.size());
    retiredFx.reserve (fxNodes.size() + freshFx.size());
    retiredChannels.reserve (channels.size() + freshChannels.size());
    retiredAuxes.reserve (auxNodes.size() + freshAuxes.size());

    {
        const juce::ScopedLock sl (lock);

        for (const auto& a : session.auxes)
        {
            std::unique_ptr<AuxNode> node;
            for (auto& fresh : freshAuxes)
                if (fresh != nullptr && fresh->id == a.id)
                    node = std::move (fresh);
            if (node == nullptr)
                for (auto& old : auxNodes)
                    if (old != nullptr && old->id == a.id)
                        node = std::move (old);
            if (node == nullptr)
                continue;

            node->on.store (a.on, std::memory_order_relaxed);
            node->mono.store (a.mono, std::memory_order_relaxed);
            node->pan.store (clampedPan (a.pan), std::memory_order_relaxed);
            node->output.set (a.output, a.mono);
            newAuxes.push_back (std::move (node));
            if ((int) newAuxes.size() >= maxAux)
                break;
        }

        // FX first: the channels' sends are indexed by FX position
        for (const auto& f : session.fx)
        {
            std::unique_ptr<FxNode> node;

            for (auto& fresh : freshFx)
                if (fresh != nullptr && fresh->id == f.id)
                    node = std::move (fresh);

            if (node == nullptr)
                for (auto& old : fxNodes)
                    if (old != nullptr && old->id == f.id)
                        node = std::move (old);

            if (node == nullptr)
                continue;   // beyond the limit (the session is sanitised, so this does not happen)

            node->returnAmount.store ((float) juce::jlimit (0.0, 1.0, f.returnAmount), std::memory_order_relaxed);
            node->on.store (f.on, std::memory_order_relaxed);

            if (restoreChains)   // fresh: starts at its level (silent while every FX is muted)
                node->returnCurrent = f.on && ! allFxMuted.load (std::memory_order_relaxed) ? (float) juce::jlimit (0.0, 1.0, f.returnAmount) : 0.0f;

            node->mono.store (f.mono, std::memory_order_relaxed);
            node->output.set (f.output);
            newFx.push_back (std::move (node));

            if ((int) newFx.size() >= maxFx)
                break;
        }

        bool fxOrderChanged = oldFxOrder.size() != newFx.size();

        for (size_t i = 0; ! fxOrderChanged && i < newFx.size(); ++i)
            fxOrderChanged = newFx[i]->id != oldFxOrder[i];

        for (const auto& c : session.channels)
        {
            std::unique_ptr<ChannelNode> node;
            bool freshChannel = false;

            for (auto& fresh : freshChannels)
                if (fresh != nullptr && fresh->id == c.id)
                {
                    node = std::move (fresh);
                    freshChannel = true;
                }

            if (node == nullptr)
                for (auto& old : channels)
                    if (old != nullptr && old->id == c.id)
                        node = std::move (old);

            if (node == nullptr)
                continue;

            node->on.store (c.on, std::memory_order_relaxed);
            node->inputFirst.store (juce::jlimit (0, maxDeviceChannels - 1, c.inputFirst), std::memory_order_relaxed);
            node->stereo.store (c.stereo, std::memory_order_relaxed);
            node->pan.store (clampedPan (c.pan), std::memory_order_relaxed);
            node->output.set (c.output);

            std::array<float, (size_t) maxAux> oldAuxGains {};
            for (size_t a = 0; a < oldAuxGains.size(); ++a)
                oldAuxGains[a] = node->auxSends[a].current;
            for (size_t a = 0; a < node->auxSends.size(); ++a)
            {
                const bool enabled = a < newAuxes.size()
                    && std::find (c.auxSends.begin(), c.auxSends.end(), newAuxes[a]->id) != c.auxSends.end();
                auto& send = node->auxSends[a];
                send.enabled.store (enabled, std::memory_order_relaxed);
                send.current = enabled ? 1.0f : 0.0f;
                if (! freshChannel && a < newAuxes.size())
                    for (size_t old = 0; old < oldAuxOrder.size(); ++old)
                        if (oldAuxOrder[old] == newAuxes[a]->id)
                            send.current = oldAuxGains[old];
            }

            for (int f = 0; f < maxFx; ++f)
            {
                float amount = 0.0f;
                bool pre = false;

                if (f < (int) newFx.size())
                    for (const auto& s : c.sends)
                        if (s.fx == newFx[(size_t) f]->id)
                        {
                            amount = (float) juce::jlimit (0.0, 1.0, s.amount);
                            pre = s.pre;
                        }

                node->sends[(size_t) f].amount.store (amount, std::memory_order_relaxed);
                node->sends[(size_t) f].pre.store (pre, std::memory_order_relaxed);

                if (restoreChains || fxOrderChanged)
                    node->sends[(size_t) f].current = amount;   // a fresh node starts at its level; a reordered FX list must not ramp from another FX's level
            }

            newChannels.push_back (std::move (node));

            if ((int) newChannels.size() >= maxChannels)
                break;
        }

        master.outputFirst.store (juce::jlimit (0, maxDeviceChannels - 2, session.master.outputFirst), std::memory_order_relaxed);

        if (freshMaster != nullptr)
        {
            monitorPairs.initial = true;
            retiredMaster = std::move (master.chain);
            master.chain = std::move (freshMaster);
        }

        // whatever was not moved over is retired (destroyed after the lock: plugin teardown is slow)
        for (auto& old : auxNodes)
            if (old != nullptr)
                retiredAuxes.push_back (std::move (old));

        for (auto& fresh : freshAuxes)
            if (fresh != nullptr)
                retiredAuxes.push_back (std::move (fresh));

        for (auto& old : fxNodes)
            if (old != nullptr)
                retiredFx.push_back (std::move (old));

        for (auto& fresh : freshFx)
            if (fresh != nullptr)
                retiredFx.push_back (std::move (fresh));

        for (auto& old : channels)
            if (old != nullptr)
                retiredChannels.push_back (std::move (old));

        for (auto& fresh : freshChannels)
            if (fresh != nullptr)
                retiredChannels.push_back (std::move (fresh));

        fxNodes.swap (newFx);
        auxNodes.swap (newAuxes);
        channels.swap (newChannels);
    }

    if (! restoreChains) resumeMutedChains();   // a reused node's ON switch may have changed
    // the retired nodes, their chains and the old master chain are destroyed here, outside the lock
}

bool MixEngine::captureLivePluginStates (MixSession& session) const
{
    bool complete = true;

    for (auto& a : session.auxes)
        if (auto* node = findAux (a.id))
            a.chain = node->chain->getStates (&complete);

    for (auto& c : session.channels)
        if (auto* node = findChannel (c.id))
            c.chain = node->chain->getStates (&complete);

    for (auto& f : session.fx)
        if (auto* node = findFx (f.id))
            f.chain = node->chain->getStates (&complete);

    session.master.chain = master.chain->getStates (&complete);
    return complete;
}

//==============================================================================
void MixEngine::resumeMutedChains() noexcept
{
    // Synchronise with the last muted block. A chain that kept processing real input for its
    // meter must discard both plugin tails and the host's dry delay before reaching any bus.
    const juce::ScopedLock guard (lock);
    const auto resume = [this] (auto& node)
    {
        if (! node.processedWhileOff) return;
        {
            const juce::ScopedUnlock unlock (lock);   // reset() may block. Other channels keep running.
            node.chain->resetProcessing (discardMutedInput);
        }
        node.processedWhileOff = false;
    };
    if (! areAllChannelsMuted())
        for (auto& c : channels)
            if (c->on.load() && ! c->muted.load()) resume (*c);
    for (auto& a : auxNodes)
        if (a->on.load()) resume (*a);
}

void MixEngine::setAuxOn (const juce::Uuid& id, bool on)
{
    if (auto* node = findAux (id))
        if (node->on.exchange (on) != on && on) resumeMutedChains();
}

void MixEngine::setAuxMono (const juce::Uuid& id, bool mono)
{
    if (auto* node = findAux (id))
    {
        if (node->mono.load (std::memory_order_relaxed) == mono)
            return;
        int first = juce::jlimit (0, maxDeviceChannels - (mono ? 1 : 2), node->output.directFirst.load (std::memory_order_relaxed));
        if (! mono)
            first -= first % 2;
        node->output.directFirst.store (first, std::memory_order_relaxed);
        node->mono.store (mono, std::memory_order_relaxed);
    }
}

void MixEngine::setAuxOutput (const juce::Uuid& id, const MixOutput& output)
{
    if (auto* node = findAux (id))
        node->output.set (output, node->mono.load (std::memory_order_relaxed));
}

void MixEngine::setAuxPan (const juce::Uuid& id, double pan)
{
    if (auto* node = findAux (id))
        node->pan.store (clampedPan (pan), std::memory_order_relaxed);
}

void MixEngine::setChannelAuxSend (const juce::Uuid& channelId, const juce::Uuid& auxId, bool send)
{
    if (auto* node = findChannel (channelId))
        for (size_t a = 0; a < auxNodes.size(); ++a)
            if (auxNodes[a]->id == auxId)
                node->auxSends[a].enabled.store (send, std::memory_order_relaxed);
}

void MixEngine::setChannelOn (const juce::Uuid& id, bool on)
{
    if (auto* node = findChannel (id))
        if (node->on.exchange (on) != on && on) resumeMutedChains();
}

void MixEngine::setChannelMuted (const juce::Uuid& id, bool muted)
{
    if (auto* node = findChannel (id))
        if (node->muted.exchange (muted) != muted && ! muted) resumeMutedChains();
}

void MixEngine::setAllChannelsMuted (bool muted) noexcept
{
    if (allChannelsMuted.exchange (muted) != muted && ! muted) resumeMutedChains();
}

void MixEngine::setChannelInput (const juce::Uuid& id, int first, bool stereo)
{
    if (auto* node = findChannel (id))
    {
        if (node->stereo.load (std::memory_order_relaxed) != stereo)
            studioEngine.stopIfRecordingChannel (id);
        node->inputFirst.store (juce::jlimit (0, maxDeviceChannels - 1, first), std::memory_order_relaxed);
        node->stereo.store (stereo, std::memory_order_relaxed);
    }
}

void MixEngine::setChannelOutput (const juce::Uuid& id, const MixOutput& output)
{
    if (auto* node = findChannel (id))
        node->output.set (output);
}

void MixEngine::setChannelPan (const juce::Uuid& id, double pan)
{
    if (auto* node = findChannel (id))
        node->pan.store (clampedPan (pan), std::memory_order_relaxed);
}

void MixEngine::setSend (const juce::Uuid& channelId, const juce::Uuid& fxId, double amount, bool pre)
{
    auto* node = findChannel (channelId);

    if (node == nullptr)
        return;

    for (size_t f = 0; f < fxNodes.size() && f < (size_t) maxFx; ++f)
    {
        if (fxNodes[f]->id == fxId)
        {
            node->sends[f].pre.store (pre, std::memory_order_relaxed);
            node->sends[f].amount.store ((float) juce::jlimit (0.0, 1.0, amount), std::memory_order_relaxed);
        }
    }
}

void MixEngine::setFxReturn (const juce::Uuid& fxId, double amount)
{
    if (auto* node = findFx (fxId))
        node->returnAmount.store ((float) juce::jlimit (0.0, 1.0, amount), std::memory_order_relaxed);
}

void MixEngine::setFxMono (const juce::Uuid& fxId, bool mono)
{
    if (auto* node = findFx (fxId))
        node->mono.store (mono, std::memory_order_relaxed);
}

void MixEngine::setFxOn (const juce::Uuid& fxId, bool on)
{
    if (auto* node = findFx (fxId))
        node->on.store (on, std::memory_order_relaxed);
}

void MixEngine::setFxMuted (const juce::Uuid& fxId, bool muted)
{
    if (auto* node = findFx (fxId))
        node->muted.store (muted, std::memory_order_relaxed);
}

void MixEngine::setFxOutput (const juce::Uuid& fxId, const MixOutput& output)
{
    if (auto* node = findFx (fxId))
        node->output.set (output);
}

void MixEngine::setMasterOutput (int first)
{
    master.outputFirst.store (juce::jlimit (0, maxDeviceChannels - 2, first), std::memory_order_relaxed);
}

PluginChain* MixEngine::getChannelChain (const juce::Uuid& id) const noexcept
{
    auto* node = findChannel (id);
    return node != nullptr ? node->chain.get() : nullptr;
}

PluginChain* MixEngine::getAuxChain (const juce::Uuid& id) const noexcept
{
    auto* node = findAux (id);
    return node != nullptr ? node->chain.get() : nullptr;
}

PluginChain* MixEngine::getFxChain (const juce::Uuid& id) const noexcept
{
    auto* node = findFx (id);
    return node != nullptr ? node->chain.get() : nullptr;
}

void MixEngine::forEachChain (const std::function<void (PluginChain&)>& fn) const
{
    for (auto& c : channels)
        fn (*c->chain);

    for (auto& a : auxNodes)
        fn (*a->chain);

    for (auto& f : fxNodes)
        fn (*f->chain);

    fn (*master.chain);
}

MixEngine::Meter MixEngine::readChannelMeter (const juce::Uuid& id)
{
    auto* node = findChannel (id);
    return node != nullptr ? node->meter.take() : Meter();
}

MixEngine::Meter MixEngine::readAuxMeter (const juce::Uuid& id)
{
    auto* node = findAux (id);
    return node != nullptr ? node->meter.take() : Meter();
}

MixEngine::Meter MixEngine::readFxMeter (const juce::Uuid& id)
{
    auto* node = findFx (id);
    return node != nullptr ? node->meter.take() : Meter();
}

MixEngine::Meter MixEngine::readMasterMeter()
{
    return master.meter.take();
}

} // namespace gocue::livemix
