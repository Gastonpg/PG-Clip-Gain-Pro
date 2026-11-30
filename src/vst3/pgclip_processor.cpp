#include "pgclip_processor.h"
#include "pgclip_cids.h"

#include "base/source/fstreamer.h"
#include "pluginterfaces/base/fstrdefs.h"
#include "pluginterfaces/vst/ivstparameterchanges.h"
#include "pluginterfaces/vst/ivstprocesscontext.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <type_traits>

namespace Steinberg {
namespace Vst {
namespace {

constexpr int32 kStateMagic = 0x50474350; // "PGCP"
constexpr int32 kStateVersion = 1;

template <typename Sample>
Sample* outputChannel(AudioBusBuffers& bus, int32 channel) noexcept {
    if constexpr (std::is_same_v<Sample, float>) {
        return bus.channelBuffers32 ? bus.channelBuffers32[channel] : nullptr;
    } else {
        return bus.channelBuffers64 ? bus.channelBuffers64[channel] : nullptr;
    }
}

template <typename Sample>
const Sample* inputChannel(const AudioBusBuffers& bus, int32 channel) noexcept {
    if constexpr (std::is_same_v<Sample, float>) {
        return bus.channelBuffers32 ? bus.channelBuffers32[channel] : nullptr;
    } else {
        return bus.channelBuffers64 ? bus.channelBuffers64[channel] : nullptr;
    }
}

template <typename Sample>
double measureInputPeak(const AudioBusBuffers& input,
                        int32 channelCount,
                        int32 sampleCount) noexcept {
    double peak = 0.0;
    for (int32 channel = 0; channel < channelCount; ++channel) {
        const auto* samples = inputChannel<Sample>(input, channel);
        if (samples == nullptr) continue;
        for (int32 i = 0; i < sampleCount; ++i) {
            peak = std::max(peak, std::abs(static_cast<double>(samples[i])));
        }
    }
    return std::clamp(peak, 0.0, 1.0);
}

void publishInputLevel(ProcessData& data, double level) noexcept {
    if (data.outputParameterChanges == nullptr) return;
    int32 queueIndex = 0;
    auto* queue = data.outputParameterChanges->addParameterData(
        kInputLevelParameterId, queueIndex);
    if (queue == nullptr) return;
    int32 pointIndex = 0;
    (void)queue->addPoint(std::max(0, data.numSamples - 1), level, pointIndex);
}

bool copyAudioBus(const AudioBusBuffers& input,
                  AudioBusBuffers& output,
                  int32 channelCount,
                  int32 sampleCount) noexcept {
    const auto bytes32 = static_cast<std::size_t>(sampleCount) * sizeof(float);
    const auto bytes64 = static_cast<std::size_t>(sampleCount) * sizeof(double);

    if (output.channelBuffers32 != nullptr) {
        for (int32 channel = 0; channel < channelCount; ++channel) {
            auto* destination = output.channelBuffers32[channel];
            const auto* source = input.channelBuffers32
                ? input.channelBuffers32[channel] : nullptr;
            if (destination == nullptr) return false;
            const bool silent = (input.silenceFlags &
                (static_cast<uint64>(1) << channel)) != 0U;
            if (silent || source == nullptr) {
                std::memset(destination, 0, bytes32);
                if (source == nullptr) output.silenceFlags |=
                    (static_cast<uint64>(1) << channel);
            } else if (destination != source) {
                std::memcpy(destination, source, bytes32);
            }
        }
        return true;
    }

    for (int32 channel = 0; channel < channelCount; ++channel) {
        auto* destination = output.channelBuffers64
            ? output.channelBuffers64[channel] : nullptr;
        const auto* source = input.channelBuffers64
            ? input.channelBuffers64[channel] : nullptr;
        if (destination == nullptr) return false;
        const bool silent = (input.silenceFlags &
            (static_cast<uint64>(1) << channel)) != 0U;
        if (silent || source == nullptr) {
            std::memset(destination, 0, bytes64);
            if (source == nullptr) output.silenceFlags |=
                (static_cast<uint64>(1) << channel);
        } else if (destination != source) {
            std::memcpy(destination, source, bytes64);
        }
    }
    return true;
}

void handleCaptureParameter(ProcessData& data,
                            pgclip::Vst3CaptureRuntime& runtime,
                            std::uint32_t sampleRate,
                            std::uint32_t channels) noexcept {
    if (data.inputParameterChanges == nullptr) return;

    const int32 queueCount = data.inputParameterChanges->getParameterCount();
    for (int32 queueIndex = 0; queueIndex < queueCount; ++queueIndex) {
        auto* queue = data.inputParameterChanges->getParameterData(queueIndex);
        if (queue == nullptr ||
            queue->getParameterId() != kCaptureEnableParameterId) continue;

        const int32 pointCount = queue->getPointCount();
        for (int32 pointIndex = 0; pointIndex < pointCount; ++pointIndex) {
            int32 sampleOffset = 0;
            ParamValue value = 0.0;
            if (queue->getPoint(pointIndex, sampleOffset, value) != kResultOk) continue;
            (void)sampleOffset;
            if (value >= 0.5) runtime.requestArm(sampleRate, channels);
            else runtime.requestStop();
        }
    }
}

} // namespace

FUnknown* PGClipGainProcessor::createInstance(void*) {
    return static_cast<IAudioProcessor*>(new PGClipGainProcessor());
}

tresult PLUGIN_API PGClipGainProcessor::initialize(FUnknown* context) {
    const tresult result = AudioEffect::initialize(context);
    if (result != kResultOk) return result;

    setControllerClass(PGClipGainControllerUID);

    // The capture engine depends on kPlaying/kCycleActive and project sample
    // positions. VST3 3.7+ hosts may omit ProcessContext entirely unless the
    // processor declares these requirements during initialization.
    processContextRequirements.needTransportState();
    lastFeedbackValues_.fill(-1.0);
    lastPublishedSnapshot_ = nullptr;

    if (addAudioInput(STR16("Audio In"), SpeakerArr::kStereo) == nullptr ||
        addAudioOutput(STR16("Audio Out"), SpeakerArr::kStereo) == nullptr) {
        return kResultFalse;
    }
    return captureRuntime_.start() ? kResultOk : kResultFalse;
}

tresult PLUGIN_API PGClipGainProcessor::terminate() {
    captureRuntime_.shutdown();
    return AudioEffect::terminate();
}

tresult PLUGIN_API PGClipGainProcessor::setupProcessing(ProcessSetup& setup) {
    const tresult result = AudioEffect::setupProcessing(setup);
    if (result == kResultOk && setup.sampleRate > 0.0)
        sampleRate_ = static_cast<std::uint32_t>(setup.sampleRate);
    return result;
}

tresult PLUGIN_API PGClipGainProcessor::setProcessing(TBool state) {
    if (!state) captureRuntime_.requestStop();
    return AudioEffect::setProcessing(state);
}

tresult PLUGIN_API PGClipGainProcessor::getControllerClassId(TUID classId) {
    PGClipGainControllerUID.toTUID(classId);
    return kResultOk;
}

tresult PLUGIN_API PGClipGainProcessor::setBusArrangements(
    SpeakerArrangement* inputs, int32 numIns,
    SpeakerArrangement* outputs, int32 numOuts) {
    if (inputs == nullptr || outputs == nullptr || numIns != 1 || numOuts != 1)
        return kResultFalse;
    const int32 inputChannels = SpeakerArr::getChannelCount(inputs[0]);
    const int32 outputChannels = SpeakerArr::getChannelCount(outputs[0]);
    if (inputChannels != outputChannels ||
        (inputChannels != 1 && inputChannels != 2)) return kResultFalse;
    auto* inputBus = getAudioInput(0);
    auto* outputBus = getAudioOutput(0);
    if (inputBus == nullptr || outputBus == nullptr) return kResultFalse;
    inputBus->setArrangement(inputs[0]);
    outputBus->setArrangement(outputs[0]);
    channelCount_ = static_cast<std::uint32_t>(inputChannels);
    return kResultOk;
}

tresult PLUGIN_API PGClipGainProcessor::canProcessSampleSize(int32 size) {
    return size == kSample32 || size == kSample64 ? kResultTrue : kResultFalse;
}

tresult PLUGIN_API PGClipGainProcessor::process(ProcessData& data) {
    if (data.numSamples < 0) return kResultFalse;

    // VST3 hosts may flush parameter changes with a zero-sample process call.
    // Consume capture start/stop before the audio-buffer early return so those
    // gestures are not silently lost.
    handleCaptureParameter(data, captureRuntime_, sampleRate_, channelCount_);

    if (data.numSamples == 0 || data.numInputs == 0 || data.numOutputs == 0)
        return kResultOk;
    if (data.inputs == nullptr || data.outputs == nullptr) return kResultFalse;

    const auto& input = data.inputs[0];
    auto& output = data.outputs[0];
    if (input.numChannels <= 0 || input.numChannels != output.numChannels)
        return kResultFalse;

    double inputPeak = 0.0;
    if (data.symbolicSampleSize == kSample32)
        inputPeak = measureInputPeak<float>(input, input.numChannels, data.numSamples);
    else if (data.symbolicSampleSize == kSample64)
        inputPeak = measureInputPeak<double>(input, input.numChannels, data.numSamples);
    else
        return kResultFalse;
    publishInputLevel(data, inputPeak);

    output.silenceFlags = input.silenceFlags;
    const bool copied = copyAudioBus(input, output, input.numChannels, data.numSamples);
    if (!copied) return kResultFalse;

    if (data.processContext != nullptr) {
        const auto* curve = captureRuntime_.activeGainCurve();
        const auto captureStart = captureRuntime_.captureStartFrame();
        const auto playbackStart = data.processContext->projectTimeSamples;
        if (curve != nullptr && playbackStart >= captureStart) {
            void* outputChannels[2]{};
            for (int32 channel = 0; channel < output.numChannels; ++channel) {
                outputChannels[channel] = data.symbolicSampleSize == kSample32
                    ? static_cast<void*>(output.channelBuffers32[channel])
                    : static_cast<void*>(output.channelBuffers64[channel]);
            }
            const auto format = data.symbolicSampleSize == kSample32
                ? pgclip::AudioSampleFormat::Float32
                : pgclip::AudioSampleFormat::Float64;
            const auto localStart = static_cast<pgclip::FrameIndex>(
                playbackStart - captureStart);
            (void)pgclip::applyGainCurveToBlock(
                pgclip::MutableAudioBlockView{
                    outputChannels, localStart,
                    static_cast<std::uint32_t>(data.numSamples),
                    static_cast<std::uint32_t>(output.numChannels), format},
                *curve);
        }
    }

    if (captureRuntime_.state() == pgclip::CaptureSessionState::Armed) {
        // Some hosts call process() before playback or omit ProcessContext on
        // idle blocks. Keep the arm request pending until a valid context is
        // available; captureBlock itself waits for kPlaying.
        if (data.processContext != nullptr) {
            const auto flags = data.processContext->state;
            const auto format = data.symbolicSampleSize == kSample32
                ? pgclip::AudioSampleFormat::Float32
                : pgclip::AudioSampleFormat::Float64;
            const void* channelPointers[2]{};
            for (int32 channel = 0; channel < input.numChannels; ++channel) {
                channelPointers[channel] = data.symbolicSampleSize == kSample32
                    ? static_cast<const void*>(input.channelBuffers32[channel])
                    : static_cast<const void*>(input.channelBuffers64[channel]);
            }
            captureRuntime_.captureBlock(
                channelPointers, static_cast<std::uint32_t>(input.numChannels),
                static_cast<std::uint32_t>(data.numSamples),
                data.processContext->projectTimeSamples,
                (flags & ProcessContext::kPlaying) != 0,
                (flags & ProcessContext::kCycleActive) != 0,
                format, input.silenceFlags);
        }
    }

    // Publish compact read-only feedback to the controller. Waveform values are
    // derived from the actual captured analysis snapshot, never the live meter.
    const auto publishFeedback = [&](uint32 parameterId,
                                     std::size_t cacheIndex,
                                     double value) noexcept {
        value = std::clamp(value, 0.0, 1.0);
        if (std::abs(lastFeedbackValues_[cacheIndex] - value) < 0.001 ||
            data.outputParameterChanges == nullptr) {
            return;
        }
        int32 queueIndex = 0;
        auto* queue = data.outputParameterChanges->addParameterData(
            parameterId, queueIndex);
        if (queue == nullptr) return;
        int32 pointIndex = 0;
        if (queue->addPoint(std::max(0, data.numSamples - 1),
                            value, pointIndex) == kResultOk) {
            lastFeedbackValues_[cacheIndex] = value;
        }
    };

    const auto captureState = captureRuntime_.state();
    double stateValue = 0.0;
    switch (captureState) {
        case pgclip::CaptureSessionState::ArmRequested: stateValue = 0.15; break;
        case pgclip::CaptureSessionState::StopAfterArmRequested: stateValue = 0.20; break;
        case pgclip::CaptureSessionState::Armed: stateValue = 0.30; break;
        case pgclip::CaptureSessionState::StopRequested: stateValue = 0.50; break;
        case pgclip::CaptureSessionState::CancelRequested: stateValue = 0.60; break;
        case pgclip::CaptureSessionState::RejectRequested: stateValue = 0.65; break;
        case pgclip::CaptureSessionState::Draining: stateValue = 0.75; break;
        case pgclip::CaptureSessionState::CancelDraining: stateValue = 0.80; break;
        case pgclip::CaptureSessionState::Captured: stateValue = 0.90; break;
        case pgclip::CaptureSessionState::Rejected: stateValue = 1.00; break;
        case pgclip::CaptureSessionState::Cancelled: stateValue = 0.05; break;
        case pgclip::CaptureSessionState::Disarmed: default: stateValue = 0.0; break;
    }
    publishFeedback(kCaptureStateParameterId, 0U, stateValue);

    const auto snapshot = captureRuntime_.latestAnalysisSnapshot();
    const double durationSeconds = snapshot
        ? static_cast<double>(snapshot->totalFrames()) /
              static_cast<double>(snapshot->format().sampleRate)
        : 0.0;
    publishFeedback(kCaptureDurationParameterId, 1U,
                    durationSeconds / 240.0);

    const auto pipeline = captureRuntime_.latestAnalysisResult();
    const double judgeValue = !pipeline ? 0.5 :
        (pipeline->status == pgclip::AnalysisPipelineStatus::Ready
            ? (pipeline->judges.approved ? 1.0 : 0.0) : 0.0);
    publishFeedback(kJudgeApprovalParameterId, 2U, judgeValue);

    if (snapshot && snapshot.get() != lastPublishedSnapshot_) {
        const auto& windows = snapshot->windows();
        for (std::uint32_t bin = 0; bin < kCaptureWaveformBinCount; ++bin) {
            const std::size_t begin = static_cast<std::size_t>(bin) *
                                      windows.size() / kCaptureWaveformBinCount;
            const std::size_t end = static_cast<std::size_t>(bin + 1U) *
                                    windows.size() / kCaptureWaveformBinCount;
            double peak = 0.0;
            for (std::size_t index = begin; index < std::max(begin + 1U, end) &&
                 index < windows.size(); ++index) {
                for (const auto& channel : windows[index].channels) {
                    peak = std::max(peak, channel.peak);
                }
            }
            const double normalized = std::sqrt(std::clamp(peak, 0.0, 1.0));
            publishFeedback(kCaptureWaveformFirstParameterId + bin,
                            static_cast<std::size_t>(bin) + 3U, normalized);
        }
        lastPublishedSnapshot_ = snapshot.get();
    } else if (!snapshot && lastPublishedSnapshot_ != nullptr) {
        for (std::uint32_t bin = 0; bin < kCaptureWaveformBinCount; ++bin) {
            publishFeedback(kCaptureWaveformFirstParameterId + bin,
                            static_cast<std::size_t>(bin) + 3U, 0.0);
        }
        lastPublishedSnapshot_ = nullptr;
    }
    return kResultOk;
}

tresult PLUGIN_API PGClipGainProcessor::setState(IBStream* state) {
    if (state == nullptr) return kResultFalse;
    IBStreamer streamer(state, kLittleEndian);
    int32 magic = 0, version = 0;
    if (!streamer.readInt32(magic) || !streamer.readInt32(version))
        return kResultFalse;
    return magic == kStateMagic && version == kStateVersion
        ? kResultOk : kResultFalse;
}

tresult PLUGIN_API PGClipGainProcessor::getState(IBStream* state) {
    if (state == nullptr) return kResultFalse;
    IBStreamer streamer(state, kLittleEndian);
    if (!streamer.writeInt32(kStateMagic) || !streamer.writeInt32(kStateVersion))
        return kResultFalse;
    return kResultOk;
}

} // namespace Vst
} // namespace Steinberg
