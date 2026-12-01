// hc_dynEQ's DSP, portable: the iOS kernel (crate-engine-version/ios/
// homecrate dyneq/DSP/homecrate_dyneqDSPKernel.mm) with its math verbatim and
// its platform layer removed (os_unfair_lock, os_log, mach timing, the
// process-global EnvelopeBus). The bus level arrives as an argument to
// process(): the host owns the bus (in the browser, a global in the worklet
// realm that every hc_send voice publishes to).
//
// Chain: in x inputGain -> [comp if PRE] -> 5-band duck EQ -> [comp if POST]
// -> fade-in -> clamp x outputGain. TRUE stereo, stereo-linked compressor.
//
// FINISH stage (limOn): after the chain above, x outputGain, then RELIEF,
// PUSH, and a stereo-linked lookahead true-peak limiter at CEILING. With the
// stage off the render path is the one above, untouched. The stage's code is
// the .mm's with two Accelerate calls written out as loops and its atomics
// made plain members (one thread here); the summing order of one of those
// loops is the only place the two can differ, by a rounding bit.
//
// Keep in step with the .mm: when its DSP changes, change it here.
#pragma once

#include <array>
#include <cstdint>

namespace hcdyneq {

// Parameter addresses, as homecrate_dyneqParameterAddresses.h.
enum Address {
    inputGain = 0,
    outputGain = 1,
    eqBand0 = 10, eqBand1, eqBand2, eqBand3, eqBand4,
    duckDepth0 = 20, duckDepth1, duckDepth2, duckDepth3, duckDepth4,
    duckAttack = 30,
    duckRelease = 31,
    compThresh = 40,
    compRatio = 41,
    compAttack = 42,
    compRelease = 43,
    compMakeup = 44,
    compKey = 45,
    compPlacement = 46,
    dyneqBusIndex = 50,
    // FINISH stage: the limiter. Defaults are "stage off".
    limOn = 60,
    limPush = 61,
    limCeiling = 62,
    limRelease = 63,
    limRelief = 64,
    limTarget = 65,
    // Momentary in the AU (never saved): 1 = MATCH, 2 = reset the meter.
    hcLinkLimCommand = 70,
    // Momentary in the AU (never saved): 0 off, 1 BEFORE, 2 AFTER.
    hcLinkLimAudition = 71,
};

class Kernel {
public:
    explicit Kernel(double sampleRate);

    void setParameter(int address, float value);
    // `bus` is the raw external level this block (max over live senders).
    // in_r / out_r may be null for mono.
    void process(const float *in_l, const float *in_r, float *out_l, float *out_r, int n, float bus);

    float followerLevel() const { return mFollower; }
    float gainReduction() const { return mGR; }

    // FINISH stage. Latency is the limiter's lookahead and exists only while
    // the stage is on.
    static constexpr int kLimScouts = 13;
    int   limiterLatencySamples() const { return mLimOn ? mLim.delay : 0; }
    float limGainReductionDb() const { return mLimGRDbAtomic; }
    float limLoudnessOut() const { return mLimLoudOutAtomic; }
    float limLoudnessIn() const { return mLimLoudInAtomic; }
    float limLoudnessShort() const { return mLimLoudShortAtomic; }
    float limHeardSeconds() const { return mLimHeardAtomic; }
    float limScoutLoudness(int index) const {
        return (index < 0 || index >= kLimScouts) ? -100.f : mLimScoutAtomic[index];
    }
    float limReliefDb(int band) const { return (band < 0 || band >= kEQBands) ? 0.f : mLimReliefAtomic[band]; }
    int   limAuditionState() const { return mLimAudition; }
    // The AU does these two in Swift (homecrate_dyneqAudioUnit.swift); they
    // live in the kernel here so every host gets the same answer.
    // Integrated LUFS the limiter would deliver at `push` for everything
    // heard; -100 until about 3 s have been heard.
    float predictedLoudness(float push) const;
    // The same, at the PUSH now dialled in: the SONG figure on the AU's glass.
    float songLoudness() const { return predictedLoudness(mLimPushDB); }
    // The PUSH that lands the heard audio on limTarget; the current PUSH
    // when there is nothing to go on.
    float matchPush() const;

private:
    static constexpr int kEQBands = 5;
    struct BiquadCoeffs { double b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0; };
    struct BiquadState  { double x1 = 0, x2 = 0, y1 = 0, y2 = 0; };

    void renderSegment(const float *in_l, const float *in_r, float *out_l, float *out_r, int n, float bus);

    // ── FINISH stage (limiter) ────────────────────────────────────────────────
    // Everything below is fixed-size and allocation free, as the AU's.
    static constexpr int kLimRing     = 512;   // power of two, >= lookahead + 7
    static constexpr int kLimTPTaps   = 24;    // taps per phase of the peak estimator
    static constexpr int kLimTPHist   = 32;    // power of two >= kLimTPTaps
    static constexpr int kLimTPPhases = 8;     // oversampling factor of the estimator
    static constexpr int kLimChunk    = 32;    // RELIEF control rate, in frames
    static constexpr int kLoudBins    = 800;   // 0.1 LU bins, -70...+10 LUFS
    static constexpr int kLoudHops    = 30;    // 3 s of 100 ms hops

    struct TDF2 { double z1 = 0, z2 = 0; };

    // BS.1770 loudness: K-weighted mean square in 100 ms hops, 400 ms gating
    // blocks into a histogram, so the integrated figure costs fixed memory
    // however long the song is.
    struct LoudMeter {
        std::array<std::array<TDF2, 2>, 2> k = {};      // [channel][shelf, highpass]
        double hopSum   = 0;
        int    hopFill  = 0;
        std::array<double, kLoudHops> hops = {};
        int    hopIdx   = 0;
        int    hopCount = 0;
        std::array<uint32_t, kLoudBins> hist = {};
        int    binLo = kLoudBins, binHi = -1;           // occupied histogram span
        uint32_t gatedBlocks = 0;
        float  integrated = -100.f;
        float  shortTerm  = -100.f;
    };

    // A scout is the limiter's gain computer run at a drive the user has not
    // dialled in, with no audio path: just the envelope and the loudness the
    // result would have. Thirteen of them cover the whole PUSH range, which is
    // how MATCH lands on a target in one press and how the readout answers a
    // turn of PUSH for the whole song without replaying it.
    struct Scout {
        float  drive   = 1.f;
        float  envFast = 1.f, envSlow = 1.f;
        double hopSum  = 0;
        std::array<double, 4> hops = {};
        std::array<uint32_t, kLoudBins> hist = {};
        int    binLo = kLoudBins, binHi = -1;
        uint32_t gatedBlocks = 0;
        float  integrated = -100.f;
    };

    struct LimiterStage {
        // Derived from the sample rate in initialize().
        int   lookahead = 96;     // gain smoothing window
        int   delay     = 108;    // audio delay = reported latency
        int   hold      = 109;    // peak hold window
        int   hopLen    = 4800;
        float mixCoef   = 0.f;    // audition crossfade
        float smoothCoef = 0.f;   // PUSH / CEILING glide
        float bandECoef = 0.f;
        float pkRelCoef = 0.f;
        float demandAtk = 0.f;
        float demandRel = 0.f;
        std::array<std::array<float, kLimTPTaps>, kLimTPPhases> tp = {};
        BiquadCoeffs kShelf, kHP;
        std::array<BiquadCoeffs, kEQBands> bandBP = {};
        std::array<double, kLoudBins> binEnergy = {};

        // Derived from parameters (limRecompute).
        float relFast = 0.f, relSlow = 0.f, atkSlow = 0.f;
        float pushTarget = 1.f, ceilTarget = 0.891f;

        // Audio state.
        std::array<std::array<float, kLimRing>, 2> wetRing = {};
        std::array<std::array<float, kLimRing>, 2> dryRing = {};
        int   w = 0;
        // Written twice, kLimTPHist apart, so the newest kLimTPTaps samples are
        // always one contiguous run and the tap loops vectorise.
        std::array<std::array<float, kLimTPHist * 2>, 2> tpHist = {};
        int   tpPos = 0;
        std::array<float, kLimRing> envRing = {};
        int   envPos = 0;
        std::array<float, kLimRing> boxRing = {};
        int   boxPos = 0;
        double boxSum = 0;
        float envFast = 1.f, envSlow = 1.f;
        float pushSm = 1.f, ceilSm = 0.891f;
        float gWet = 1.f, gDry = 0.f;

        // RELIEF: band detectors on the stage input, dips applied before PUSH.
        std::array<TDF2, kEQBands>  detState = {};
        std::array<float, kEQBands> bandE = {};
        std::array<float, kEQBands> reliefDb = {};
        std::array<BiquadCoeffs, kEQBands> reliefCoef = {};
        std::array<std::array<TDF2, kEQBands>, 2> reliefState = {};
        float pkEnv  = 0.f;
        float demand = 0.f;
        int   chunkPos = 0;
        bool  reliefLive = false;

        LoudMeter pre, post;
        std::array<Scout, kLimScouts> scouts = {};
        int       scoutHopIdx = 0, scoutHopCount = 0, scoutTurn = 0;
        uint64_t  audFrames = 0;
    };

    void limPrepare();                       // non-RT: sample-rate dependent tables
    void limRecompute();                     // parameter dependent coefficients
    void limResetAudio();                    // clear rings, envelopes and meters
    void limResetMeters();
    void limReliefUpdate();
    void limMeterHop(LoudMeter& m);
    void limScoutHop();
    float limIntegrate(const std::array<uint32_t, kLoudBins>& hist, int lo, int hi) const;
    void runLimiter(float* L, float* R, int n);
    static BiquadCoeffs peakingCoeffs(double gainDB, double freq, double q, double sr);

    int   mLimOn = 0;
    float mLimPushDB = 0.f;
    float mLimCeilDB = -1.f;
    float mLimRelMs = 120.f;
    float mLimRelief = 0.f;
    float mLimTargetLUFS = -14.f;
    int   mLimAudition = 0;
    bool  mLimDirty = true;
    bool  mLimMeterReset = false;

    bool  mLimActive = false;    // what the render is running right now
    float mToggleGain = 1.f;     // on/off switch ramp
    LimiterStage mLim;

    // Readouts (named as the AU's atomics, plain here).
    float mLimGRDbAtomic = 0.f;
    float mLimLoudOutAtomic = -100.f;
    float mLimLoudInAtomic = -100.f;
    float mLimLoudShortAtomic = -100.f;
    float mLimHeardAtomic = 0.f;
    std::array<float, kEQBands> mLimReliefAtomic = {};
    std::array<float, kLimScouts> mLimScoutAtomic = {};

    void recomputeEQCoeffs(float follower);
    void applyEQ(float *buf, int n, int ch);
    void recomputeCompCoeffs();
    void runComp(float *chL, float *chR, int n);

    double mSampleRate;
    int mFadeInSamples = 1024;
    int mFadeInRemaining = 1024;

    float mInputGain = 1.f;
    float mOutputGain = 1.f;
    std::array<float, kEQBands> mEQGainDB = {};
    std::array<float, kEQBands> mDuckDepthDB = {};
    std::array<BiquadCoeffs, kEQBands> mEQCoeffs = {};
    std::array<BiquadState, kEQBands> mEQState = {};
    std::array<BiquadState, kEQBands> mEQStateR = {};
    bool mEQDirty = true;

    float mDuckAtkMs = 5.f;
    float mDuckRelMs = 120.f;
    float mCompThreshDB = 0.f;
    float mCompRatio = 4.f;
    float mCompAtkMs = 5.f;
    float mCompRelMs = 120.f;
    float mCompMakeupDB = 0.f;
    int mCompKey = 0;
    int mCompPlacement = 1;
    bool mDynDirty = true;

    float mCompEnvA = 0.f, mCompEnvR = 0.f, mCompThrLin = 1.f, mCompGrExp = 0.f, mCompMakeupLin = 1.f;
    float mDuckEnvA = 0.f, mDuckEnvR = 0.f;

    float mFollower = 0.f;
    float mLastAppliedFollower = -1.f;
    float mCompEnv = 0.f;
    float mGR = 1.f;
};

}  // namespace hcdyneq
