#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <oboe/Oboe.h>
#include "effetune/abi.h"

namespace acousticdsp {

enum class MonitorSource : int32_t {
    Off = 0,
    PinkNoise = 1,
    WarmChord = 2,
    PcmLoop = 3
};

struct FxChainNodeConfig {
    std::string typeName;
    bool enabled = true;
    uint32_t paramsHash = 0;
    std::vector<float> params;
};

struct EqBankConfig {
    float preGainDb = 0.0f;
    // Packed 76 floats per FifteenBandPEQPlugin instance (up to 2 cascaded = 30 bands)
    std::vector<std::array<float, 76>> peqL;
    std::vector<std::array<float, 76>> peqR;
    uint32_t fifteenBandHash = 0x5b2fb687u;
};

class OboeDspEngine : public oboe::AudioStreamDataCallback,
                      public oboe::AudioStreamErrorCallback {
public:
    OboeDspEngine();
    ~OboeDspEngine() override;

    bool start(int32_t sampleRateHz);
    void stop();
    void restart(int32_t sampleRateHz);

    void setDspEnabled(bool enabled);
    void setMonitorSource(MonitorSource source);
    void setPcmLoopBuffer(const float* interleavedStereo, int32_t frameCount);
    void pushCaptureFrames(const float* interleavedStereo, int32_t frameCount);

    void updateEq(const EqBankConfig& config);
    void updateFxChain(const std::vector<FxChainNodeConfig>& chain);

    int32_t getKernelCount() const;
    std::string getKernelName(int32_t index) const;
    uint32_t getKernelParamsHash(int32_t index) const;
    bool requiresAsset(int32_t index) const;

    void copySpectrumBins(float* outBins, int32_t binCount);
    float getEstimatedGrDb() const;
    int32_t getActiveSampleRate() const;

    oboe::DataCallbackResult onAudioReady(
        oboe::AudioStream* audioStream,
        void* audioData,
        int32_t numFrames) override;

    void onErrorAfterClose(oboe::AudioStream* oldStream, oboe::Result error) override;

private:
    struct RuntimeInstance {
        std::string typeName;
        et_instance handle = 0;
        bool enabled = true;
        uint32_t paramsHash = 0;
        std::vector<float> params;
    };

    void recreateEngineLocked();
    void rebuildEqInstancesLocked();
    void rebuildFxInstancesLocked();
    uint32_t resolveKernelHash(const std::string& typeName, uint32_t fallback) const;
    void generateMonitorInput(float* left, float* right, int32_t frames);
    void analyzeSpectrum(const float* left, const float* right, int32_t frames);

    mutable std::mutex engineMutex_;
    std::shared_ptr<oboe::AudioStream> stream_;

    et_engine engine_ = 0;
    int32_t sampleRateHz_ = 48000;
    static constexpr uint32_t kMaxFrames = 2048;

    std::atomic<bool> dspEnabled_{true};
    std::atomic<int32_t> monitorSource_{0};
    std::atomic<float> grEstimateDb_{0.0f};
    double streamTimeSeconds_ = 0.0;

    // Pink noise & synth state
    uint32_t noiseSeed_ = 0x12345678u;
    float b0_ = 0, b1_ = 0, b2_ = 0, b3_ = 0, b4_ = 0, b5_ = 0, b6_ = 0;
    double chordPhase_[7]{};
    int32_t chordStep_ = 0;
    int32_t chordSampleCounter_ = 0;

    // PCM loop / capture ring
    std::mutex pcmMutex_;
    std::vector<float> pcmLoop_;
    size_t pcmLoopReadPos_ = 0;
    std::vector<float> captureRing_;
    size_t captureReadPos_ = 0;
    size_t captureWritePos_ = 0;
    size_t captureAvailable_ = 0;

    // EQ & FX active configs
    EqBankConfig eqConfig_;
    std::vector<RuntimeInstance> eqLeftInstances_;
    std::vector<RuntimeInstance> eqRightInstances_;

    std::vector<FxChainNodeConfig> fxConfig_;
    std::vector<RuntimeInstance> fxInstances_;

    // Planar work buffers (2 channels * kMaxFrames)
    std::vector<float> planarBuf_;
    std::vector<float> singleChL_;
    std::vector<float> singleChR_;

    // Lightweight spectrum snapshot (64 log bins in [0, 1])
    std::mutex specMutex_;
    std::array<float, 64> spectrumBins_{};
    std::vector<float> fftWindowBuf_;
};

} // namespace acousticdsp
