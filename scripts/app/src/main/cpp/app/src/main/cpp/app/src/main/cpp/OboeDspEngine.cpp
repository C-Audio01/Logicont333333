#include "OboeDspEngine.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace acousticdsp {

namespace {
constexpr float kPi = 3.14159265358979323846f;
constexpr float kTwoPi = 6.28318530717958647692f;
}

OboeDspEngine::OboeDspEngine()
    : planarBuf_(kMaxFrames * 2, 0.0f),
      singleChL_(kMaxFrames, 0.0f),
      singleChR_(kMaxFrames, 0.0f),
      captureRing_(48000 * 2, 0.0f),
      fftWindowBuf_(512, 0.0f) {}

OboeDspEngine::~OboeDspEngine() {
    stop();
    std::lock_guard<std::mutex> lock(engineMutex_);
    if (engine_ != 0) {
        et_engine_destroy(engine_);
        engine_ = 0;
    }
}

uint32_t OboeDspEngine::resolveKernelHash(const std::string& typeName, uint32_t fallback) const {
    const uint32_t count = et_kernel_count();
    char buf[128];
    for (uint32_t i = 0; i < count; ++i) {
        if (et_kernel_name(i, buf, sizeof(buf)) > 0 && typeName == buf) {
            return et_kernel_params_hash(i);
        }
    }
    return fallback;
}

void OboeDspEngine::recreateEngineLocked() {
    eqLeftInstances_.clear();
    eqRightInstances_.clear();
    fxInstances_.clear();
    if (engine_ != 0) {
        et_engine_destroy(engine_);
        engine_ = 0;
    }
    engine_ = et_engine_create();
    if (engine_ != 0) {
        et_engine_prepare(
            engine_,
            static_cast<float>(sampleRateHz_),
            2u,
            kMaxFrames,
            65536u
        );
    }
    rebuildEqInstancesLocked();
    rebuildFxInstancesLocked();
}

void OboeDspEngine::rebuildEqInstancesLocked() {
    if (engine_ == 0) return;
    for (auto& inst : eqLeftInstances_) {
        if (inst.handle != 0) et_instance_destroy(engine_, inst.handle);
    }
    for (auto& inst : eqRightInstances_) {
        if (inst.handle != 0) et_instance_destroy(engine_, inst.handle);
    }
    eqLeftInstances_.clear();
    eqRightInstances_.clear();

    const uint32_t peqHash = resolveKernelHash("FifteenBandPEQPlugin", eqConfig_.fifteenBandHash);

    for (const auto& block : eqConfig_.peqL) {
        RuntimeInstance inst;
        inst.typeName = "FifteenBandPEQPlugin";
        inst.enabled = true;
        inst.paramsHash = peqHash;
        inst.params.assign(block.begin(), block.end());
        inst.handle = et_instance_create(engine_, "FifteenBandPEQPlugin");
        if (inst.handle != 0) {
            et_instance_set_params(engine_, inst.handle, inst.params.data(),
                                   static_cast<uint32_t>(inst.params.size()), peqHash, 0u);
            eqLeftInstances_.push_back(std::move(inst));
        }
    }

    for (const auto& block : eqConfig_.peqR) {
        RuntimeInstance inst;
        inst.typeName = "FifteenBandPEQPlugin";
        inst.enabled = true;
        inst.paramsHash = peqHash;
        inst.params.assign(block.begin(), block.end());
        inst.handle = et_instance_create(engine_, "FifteenBandPEQPlugin");
        if (inst.handle != 0) {
            et_instance_set_params(engine_, inst.handle, inst.params.data(),
                                   static_cast<uint32_t>(inst.params.size()), peqHash, 0u);
            eqRightInstances_.push_back(std::move(inst));
        }
    }
}

void OboeDspEngine::rebuildFxInstancesLocked() {
    if (engine_ == 0) return;
    for (auto& inst : fxInstances_) {
        if (inst.handle != 0) et_instance_destroy(engine_, inst.handle);
    }
    fxInstances_.clear();

    for (const auto& cfg : fxConfig_) {
        RuntimeInstance inst;
        inst.typeName = cfg.typeName;
        inst.enabled = cfg.enabled;
        inst.paramsHash = resolveKernelHash(cfg.typeName, cfg.paramsHash);
        inst.params = cfg.params;
        inst.handle = et_instance_create(engine_, cfg.typeName.c_str());
        if (inst.handle != 0) {
            if (!inst.params.empty()) {
                et_instance_set_params(engine_, inst.handle, inst.params.data(),
                                       static_cast<uint32_t>(inst.params.size()),
                                       inst.paramsHash, 0u);
            }
            fxInstances_.push_back(std::move(inst));
        }
    }
}

bool OboeDspEngine::start(int32_t sampleRateHz) {
    stop();
    {
        std::lock_guard<std::mutex> lock(engineMutex_);
        sampleRateHz_ = (sampleRateHz == 96000) ? 96000 : 48000;
        recreateEngineLocked();
    }

    oboe::AudioStreamBuilder builder;
    builder.setDirection(oboe::Direction::Output)
           ->setPerformanceMode(oboe::PerformanceMode::LowLatency)
           ->setSharingMode(oboe::SharingMode::Shared)
           ->setFormat(oboe::AudioFormat::Float)
           ->setChannelCount(oboe::ChannelCount::Stereo)
           ->setSampleRate(sampleRateHz_)
           ->setDataCallback(this)
           ->setErrorCallback(this);

    oboe::Result result = builder.openStream(stream_);
    if (result != oboe::Result::OK || !stream_) {
        return false;
    }

    {
        std::lock_guard<std::mutex> lock(engineMutex_);
        int32_t actualSr = stream_->getSampleRate();
        if (actualSr > 0 && actualSr != sampleRateHz_) {
            sampleRateHz_ = actualSr;
            recreateEngineLocked();
        }
    }

    return stream_->requestStart() == oboe::Result::OK;
}

void OboeDspEngine::stop() {
    if (stream_) {
        stream_->requestStop();
        stream_->close();
        stream_.reset();
    }
}

void OboeDspEngine::restart(int32_t sampleRateHz) {
    start(sampleRateHz);
}

void OboeDspEngine::setDspEnabled(bool enabled) {
    dspEnabled_.store(enabled, std::memory_order_relaxed);
}

void OboeDspEngine::setMonitorSource(MonitorSource source) {
    monitorSource_.store(static_cast<int32_t>(source), std::memory_order_relaxed);
}

void OboeDspEngine::setPcmLoopBuffer(const float* interleavedStereo, int32_t frameCount) {
    std::lock_guard<std::mutex> lock(pcmMutex_);
    if (interleavedStereo == nullptr || frameCount <= 0) {
        pcmLoop_.clear();
        pcmLoopReadPos_ = 0;
        return;
    }
    pcmLoop_.assign(interleavedStereo, interleavedStereo + static_cast<size_t>(frameCount) * 2u);
    pcmLoopReadPos_ = 0;
}

void OboeDspEngine::pushCaptureFrames(const float* interleavedStereo, int32_t frameCount) {
    if (!interleavedStereo || frameCount <= 0) return;
    std::lock_guard<std::mutex> lock(pcmMutex_);
    const size_t cap = captureRing_.size();
    const size_t samples = static_cast<size_t>(frameCount) * 2u;
    for (size_t i = 0; i < samples; ++i) {
        captureRing_[captureWritePos_] = interleavedStereo[i];
        captureWritePos_ = (captureWritePos_ + 1u) % cap;
        if (captureAvailable_ < cap) {
            ++captureAvailable_;
        } else {
            captureReadPos_ = (captureReadPos_ + 1u) % cap;
        }
    }
}

void OboeDspEngine::updateEq(const EqBankConfig& config) {
    std::lock_guard<std::mutex> lock(engineMutex_);
    const bool countChanged = (config.peqL.size() != eqLeftInstances_.size()) ||
                              (config.peqR.size() != eqRightInstances_.size());
    eqConfig_ = config;
    if (countChanged || engine_ == 0) {
        rebuildEqInstancesLocked();
        return;
    }
    for (size_t i = 0; i < eqLeftInstances_.size(); ++i) {
        eqLeftInstances_[i].params.assign(config.peqL[i].begin(), config.peqL[i].end());
        et_instance_set_params(engine_, eqLeftInstances_[i].handle,
                               eqLeftInstances_[i].params.data(),
                               static_cast<uint32_t>(eqLeftInstances_[i].params.size()),
                               eqLeftInstances_[i].paramsHash, 0u);
    }
    for (size_t i = 0; i < eqRightInstances_.size(); ++i) {
        eqRightInstances_[i].params.assign(config.peqR[i].begin(), config.peqR[i].end());
        et_instance_set_params(engine_, eqRightInstances_[i].handle,
                               eqRightInstances_[i].params.data(),
                               static_cast<uint32_t>(eqRightInstances_[i].params.size()),
                               eqRightInstances_[i].paramsHash, 0u);
    }
}

void OboeDspEngine::updateFxChain(const std::vector<FxChainNodeConfig>& chain) {
    std::lock_guard<std::mutex> lock(engineMutex_);
    bool structureChanged = chain.size() != fxInstances_.size();
    if (!structureChanged) {
        for (size_t i = 0; i < chain.size(); ++i) {
            if (chain[i].typeName != fxInstances_[i].typeName) {
                structureChanged = true;
                break;
            }
        }
    }
    fxConfig_ = chain;
    if (structureChanged || engine_ == 0) {
        rebuildFxInstancesLocked();
        return;
    }
    for (size_t i = 0; i < chain.size(); ++i) {
        fxInstances_[i].enabled = chain[i].enabled;
        fxInstances_[i].params = chain[i].params;
        if (!fxInstances_[i].params.empty() && fxInstances_[i].handle != 0) {
            et_instance_set_params(engine_, fxInstances_[i].handle,
                                   fxInstances_[i].params.data(),
                                   static_cast<uint32_t>(fxInstances_[i].params.size()),
                                   fxInstances_[i].paramsHash, 0u);
        }
    }
}

void OboeDspEngine::generateMonitorInput(float* left, float* right, int32_t frames) {
    const auto src = static_cast<MonitorSource>(monitorSource_.load(std::memory_order_relaxed));
    if (src == MonitorSource::Off) {
        std::lock_guard<std::mutex> pcmLock(pcmMutex_);
        if (captureAvailable_ >= static_cast<size_t>(frames) * 2u) {
            const size_t cap = captureRing_.size();
            for (int32_t i = 0; i < frames; ++i) {
                left[i] = captureRing_[captureReadPos_];
                captureReadPos_ = (captureReadPos_ + 1u) % cap;
                right[i] = captureRing_[captureReadPos_];
                captureReadPos_ = (captureReadPos_ + 1u) % cap;
            }
            captureAvailable_ -= static_cast<size_t>(frames) * 2u;
        } else {
            std::memset(left, 0, sizeof(float) * static_cast<size_t>(frames));
            std::memset(right, 0, sizeof(float) * static_cast<size_t>(frames));
        }
        return;
    }

    if (src == MonitorSource::PcmLoop) {
        std::lock_guard<std::mutex> pcmLock(pcmMutex_);
        if (pcmLoop_.size() >= 2u) {
            const size_t loopSamples = pcmLoop_.size();
            for (int32_t i = 0; i < frames; ++i) {
                left[i] = pcmLoop_[pcmLoopReadPos_];
                right[i] = pcmLoop_[(pcmLoopReadPos_ + 1u) % loopSamples];
                pcmLoopReadPos_ = (pcmLoopReadPos_ + 2u) % loopSamples;
            }
            return;
        }
    }

    if (src == MonitorSource::PinkNoise) {
        for (int32_t i = 0; i < frames; ++i) {
            noiseSeed_ = noiseSeed_ * 1664525u + 1013904223u;
            const float white = (static_cast<float>(noiseSeed_ >> 8) / 8388608.0f) - 1.0f;
            b0_ = 0.99886f * b0_ + white * 0.0555179f;
            b1_ = 0.99332f * b1_ + white * 0.0750759f;
            b2_ = 0.96900f * b2_ + white * 0.1538520f;
            b3_ = 0.86650f * b3_ + white * 0.3104856f;
            b4_ = 0.55000f * b4_ + white * 0.5329522f;
            b5_ = -0.7616f * b5_ - white * 0.0168980f;
            const float sample = (b0_ + b1_ + b2_ + b3_ + b4_ + b5_ + b6_ + white * 0.5362f) * 0.055f;
            b6_ = white * 0.115926f;
            left[i] = sample;
            right[i] = sample;
        }
        return;
    }

    // WarmChord
    static constexpr double kChords[4][7] = {
        {110.0, 164.81, 220.0, 277.18, 329.63, 440.0, 659.25},
        {98.0, 146.83, 196.0, 246.94, 293.66, 392.0, 587.33},
        {130.81, 196.0, 261.63, 329.63, 392.0, 523.25, 783.99},
        {123.47, 185.0, 246.94, 311.13, 369.99, 493.88, 739.99},
    };
    const double sr = static_cast<double>(sampleRateHz_);
    for (int32_t i = 0; i < frames; ++i) {
        if (++chordSampleCounter_ >= sampleRateHz_ * 2) {
            chordSampleCounter_ = 0;
            chordStep_ = (chordStep_ + 1) % 4;
        }
        float accL = 0.0f;
        float accR = 0.0f;
        for (int v = 0; v < 7; ++v) {
            chordPhase_[v] += kChords[chordStep_][v] / sr;
            if (chordPhase_[v] >= 1.0) chordPhase_[v] -= 1.0;
            const float saw = static_cast<float>(2.0 * chordPhase_[v] - 1.0);
            const float tri = 1.0f - 4.0f * std::fabs(static_cast<float>(chordPhase_[v]) - 0.5f);
            const float sig = ((v % 2 == 0) ? saw * 0.45f : tri) / std::sqrt(static_cast<float>(v + 1));
            accL += sig * (v % 2 == 0 ? 1.0f : 0.85f);
            accR += sig * (v % 2 == 0 ? 0.85f : 1.0f);
        }
        left[i] = accL * 0.045f;
        right[i] = accR * 0.045f;
    }
}

void OboeDspEngine::analyzeSpectrum(const float* left, const float* right, int32_t frames) {
    const int32_t n = std::min<int32_t>(frames, static_cast<int32_t>(fftWindowBuf_.size()));
    if (n < 64) return;
    for (int32_t i = 0; i < n; ++i) {
        const float w = 0.5f * (1.0f - std::cos(kTwoPi * static_cast<float>(i) / static_cast<float>(n - 1)));
        fftWindowBuf_[i] = 0.5f * (left[i] + right[i]) * w;
    }

    std::array<float, 64> nextBins{};
    const float sr = static_cast<float>(sampleRateHz_);
    for (int b = 0; b < 64; ++b) {
        const float t = static_cast<float>(b) / 63.0f;
        const float freq = 20.0f * std::pow(1000.0f, t);
        if (freq >= sr * 0.48f) {
            nextBins[b] = 0.0f;
            continue;
        }
        const float omega = kTwoPi * freq / sr;
        const float coeff = 2.0f * std::cos(omega);
        float s1 = 0.0f, s2 = 0.0f;
        for (int32_t i = 0; i < n; ++i) {
            const float s0 = fftWindowBuf_[i] + coeff * s1 - s2;
            s2 = s1;
            s1 = s0;
        }
        const float power = std::max(1e-12f, (s1 * s1 + s2 * s2 - coeff * s1 * s2) / static_cast<float>(n * n));
        const float db = 10.0f * std::log10(power);
        nextBins[b] = std::clamp((db + 84.0f) / 84.0f, 0.0f, 1.0f);
    }

    std::lock_guard<std::mutex> lock(specMutex_);
    for (int b = 0; b < 64; ++b) {
        spectrumBins_[b] = spectrumBins_[b] * 0.65f + nextBins[b] * 0.35f;
    }
}

oboe::DataCallbackResult OboeDspEngine::onAudioReady(
    oboe::AudioStream* /*audioStream*/,
    void* audioData,
    int32_t numFrames) {
    auto* out = static_cast<float*>(audioData);
    const int32_t frames = std::min<int32_t>(numFrames, static_cast<int32_t>(kMaxFrames));
    float* planarL = planarBuf_.data();
    float* planarR = planarBuf_.data() + frames;

    generateMonitorInput(planarL, planarR, frames);

    if (dspEnabled_.load(std::memory_order_relaxed)) {
        std::unique_lock<std::mutex> lock(engineMutex_, std::try_to_lock);
        if (lock.owns_lock() && engine_ != 0) {
            // Input RMS before dynamics for lightweight GR telemetry
            float prePeak = 0.0f;
            const float preLinear = std::pow(10.0f, eqConfig_.preGainDb / 20.0f);
            for (int32_t i = 0; i < frames; ++i) {
                planarL[i] *= preLinear;
                planarR[i] *= preLinear;
                singleChL_[i] = planarL[i];
                singleChR_[i] = planarR[i];
                prePeak = std::max(prePeak, std::max(std::fabs(planarL[i]), std::fabs(planarR[i])));
            }

            for (const auto& inst : eqLeftInstances_) {
                if (inst.enabled && inst.handle != 0) {
                    et_instance_process(engine_, inst.handle, singleChL_.data(), 1u,
                                        static_cast<uint32_t>(frames), streamTimeSeconds_);
                }
            }
            for (const auto& inst : eqRightInstances_) {
                if (inst.enabled && inst.handle != 0) {
                    et_instance_process(engine_, inst.handle, singleChR_.data(), 1u,
                                        static_cast<uint32_t>(frames), streamTimeSeconds_);
                }
            }
            std::memcpy(planarL, singleChL_.data(), sizeof(float) * static_cast<size_t>(frames));
            std::memcpy(planarR, singleChR_.data(), sizeof(float) * static_cast<size_t>(frames));

            for (const auto& inst : fxInstances_) {
                if (inst.enabled && inst.handle != 0) {
                    et_instance_process(engine_, inst.handle, planarBuf_.data(), 2u,
                                        static_cast<uint32_t>(frames), streamTimeSeconds_);
                }
            }

            float postPeak = 0.0f;
            for (int32_t i = 0; i < frames; ++i) {
                postPeak = std::max(postPeak, std::max(std::fabs(planarL[i]), std::fabs(planarR[i])));
            }
            if (prePeak > 1e-4f && postPeak < prePeak) {
                const float diffDb = 20.0f * std::log10(prePeak / std::max(postPeak, 1e-6f));
                grEstimateDb_.store(std::clamp(diffDb, 0.0f, 24.0f), std::memory_order_relaxed);
            } else {
                grEstimateDb_.store(0.0f, std::memory_order_relaxed);
            }
            streamTimeSeconds_ += static_cast<double>(frames) / static_cast<double>(sampleRateHz_);
        }
    } else {
        grEstimateDb_.store(0.0f, std::memory_order_relaxed);
    }

    analyzeSpectrum(planarL, planarR, frames);

    for (int32_t i = 0; i < frames; ++i) {
        out[i * 2] = std::clamp(planarL[i], -1.0f, 1.0f);
        out[i * 2 + 1] = std::clamp(planarR[i], -1.0f, 1.0f);
    }
    if (numFrames > frames) {
        std::memset(out + frames * 2, 0, sizeof(float) * static_cast<size_t>(numFrames - frames) * 2u);
    }
    return oboe::DataCallbackResult::Continue;
}

void OboeDspEngine::onErrorAfterClose(oboe::AudioStream* /*oldStream*/, oboe::Result /*error*/) {
    start(sampleRateHz_);
}

int32_t OboeDspEngine::getKernelCount() const {
    return static_cast<int32_t>(et_kernel_count());
}

std::string OboeDspEngine::getKernelName(int32_t index) const {
    if (index < 0) return "";
    char buf[128]{};
    const int32_t len = et_kernel_name(static_cast<uint32_t>(index), buf, sizeof(buf));
    return len > 0 ? std::string(buf) : "";
}

uint32_t OboeDspEngine::getKernelParamsHash(int32_t index) const {
    if (index < 0) return 0u;
    return et_kernel_params_hash(static_cast<uint32_t>(index));
}

bool OboeDspEngine::requiresAsset(int32_t index) const {
    if (index < 0) return false;
    return et_kernel_asset_capacity(static_cast<uint32_t>(index), 0u) > 0u;
}

void OboeDspEngine::copySpectrumBins(float* outBins, int32_t binCount) {
    if (!outBins || binCount <= 0) return;
    std::lock_guard<std::mutex> lock(specMutex_);
    const int32_t count = std::min<int32_t>(binCount, static_cast<int32_t>(spectrumBins_.size()));
    std::memcpy(outBins, spectrumBins_.data(), sizeof(float) * static_cast<size_t>(count));
}

float OboeDspEngine::getEstimatedGrDb() const {
    return grEstimateDb_.load(std::memory_order_relaxed);
}

int32_t OboeDspEngine::getActiveSampleRate() const {
    return sampleRateHz_;
}

} // namespace acousticdsp
