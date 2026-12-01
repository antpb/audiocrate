// See dyneq_kernel.h. Every expression below is the .mm's, in its types.
#include "dyneq_kernel.h"

#include <algorithm>
#include <cmath>
#include <cstdint>

#ifndef M_PI
#define M_PI 3.14159265358979323846
#endif

namespace hcdyneq {

Kernel::Kernel(double sampleRate) : mSampleRate(sampleRate) {
    limPrepare();
    limResetAudio();
}

void Kernel::setParameter(int address, float value) {
    switch (address) {
        case inputGain: mInputGain = value; break;
        case outputGain: mOutputGain = value; break;
        case eqBand0: case eqBand1: case eqBand2: case eqBand3: case eqBand4:
            mEQGainDB[address - eqBand0] = value;
            mEQDirty = true;
            break;
        case duckDepth0: case duckDepth1: case duckDepth2: case duckDepth3: case duckDepth4:
            mDuckDepthDB[address - duckDepth0] = value;
            mEQDirty = true;
            break;
        case duckAttack: mDuckAtkMs = value; mDynDirty = true; break;
        case duckRelease: mDuckRelMs = value; mDynDirty = true; break;
        case compThresh: mCompThreshDB = value; mDynDirty = true; break;
        case compRatio: mCompRatio = value; mDynDirty = true; break;
        case compAttack: mCompAtkMs = value; mDynDirty = true; break;
        case compRelease: mCompRelMs = value; mDynDirty = true; break;
        case compMakeup: mCompMakeupDB = value; mDynDirty = true; break;
        case compKey: mCompKey = std::clamp(static_cast<int>(value + 0.5f), 0, 1); break;
        case compPlacement: mCompPlacement = std::clamp(static_cast<int>(value + 0.5f), 0, 1); break;
        case limOn: mLimOn = value >= 0.5f ? 1 : 0; break;
        case limPush: mLimPushDB = value; mLimDirty = true; break;
        case limCeiling: mLimCeilDB = value; mLimDirty = true; break;
        case limRelease: mLimRelMs = value; mLimDirty = true; break;
        case limRelief: mLimRelief = std::clamp(value, 0.f, 1.f); break;
        case limTarget: mLimTargetLUFS = value; break;
        case hcLinkLimCommand: {
            // The AU queues MATCH for its main-queue tick, which writes PUSH
            // back to the parameter tree. A kernel cannot write a host's
            // parameter, so here MATCH is read (matchPush) and set by the
            // host; only the meter reset acts in place.
            if (std::clamp(static_cast<int>(value + 0.5f), 0, 2) == 2) mLimMeterReset = true;
            break;
        }
        case hcLinkLimAudition: mLimAudition = std::clamp(static_cast<int>(value + 0.5f), 0, 2); break;
        default: break;
    }
}

// On/off switch ramp for the FINISH stage, in frames. Turning the limiter on or
// off changes the plugin's latency, so the two paths cannot be crossfaded
// sample for sample: the output dips to zero, the path switches, and it comes
// back, all inside about 5 ms.
static constexpr float kLimToggleStep = 1.f / 128.f;

void Kernel::process(const float *in_l, const float *in_r, float *out_l, float *out_r, int n, float bus) {
    // Steady state is one renderSegment over the whole block, which with the
    // stage off is the legacy path bit for bit. Only while a switch is in
    // flight is the block cut in two, so the ramp reaches zero and the path
    // changes on an exact frame whatever the block size.
    const bool wantLim = mLimOn != 0;
    if (mLimActive != wantLim && mFadeInRemaining >= mFadeInSamples) {
        // Nothing rendered yet: adopt the state silently.
        mLimActive = wantLim;
        limResetAudio();
        mToggleGain = 1.f;
    }

    if (mLimActive == wantLim && mToggleGain >= 1.f) {
        renderSegment(in_l, in_r, out_l, out_r, n, bus);
        return;
    }
    int done = 0;
    while (done < n) {
        if (mLimActive != wantLim && mToggleGain <= 0.f) {
            mLimActive = wantLim;
            limResetAudio();
        }
        int seg = n - done;
        if (mLimActive != wantLim) {
            const int toZero = static_cast<int>(std::ceil(mToggleGain / kLimToggleStep));
            seg = std::min(seg, std::max(1, toZero));
        }
        renderSegment(in_l + done, in_r ? in_r + done : nullptr, out_l + done, out_r ? out_r + done : nullptr, seg, bus);
        done += seg;
    }
}

void Kernel::renderSegment(const float *in_l, const float *in_r, float *out_l, float *out_r, int n, float bus) {
    const float inGain = mInputGain;
    const float outGain = mOutputGain;
    const bool lim = mLimActive;

    if (mDynDirty) {
        mDynDirty = false;
        recomputeCompCoeffs();
    }
    const bool eqParamsDirty = mEQDirty;
    mEQDirty = false;
    if (lim && mLimDirty) {
        mLimDirty = false;
        limRecompute();
    }

    // Envelope-bus read -> smoothed follower (closed-form one-pole over the block).
    {
        float raw = std::clamp(bus, 0.f, 2.f);
        const float k = (raw > mFollower) ? mDuckEnvA : mDuckEnvR;
        mFollower = raw + (mFollower - raw) * std::pow(1.f - k, static_cast<float>(n));
        if (mFollower < 1e-5f) mFollower = 0.f;
    }

    // Duck EQ coefficients: on param change or follower motion past 0.01.
    {
        const float f = std::min(mFollower, 1.f);
        if (eqParamsDirty || std::fabs(f - mLastAppliedFollower) > 0.01f) recomputeEQCoeffs(f);
    }

    const float *src_r = in_r ? in_r : in_l;
    for (int f = 0; f < n; ++f) out_l[f] = in_l[f] * inGain;
    if (out_r) for (int f = 0; f < n; ++f) out_r[f] = src_r[f] * inGain;

    if (mCompPlacement == 0) runComp(out_l, out_r, n);
    applyEQ(out_l, n, 0);
    if (out_r) applyEQ(out_r, n, 1);
    if (mCompPlacement == 1) runComp(out_l, out_r, n);

    float *outs[2] = {out_l, out_r};

    // FINISH stage: output gain moves in FRONT of the limiter while it is on,
    // so no knob sits between the ceiling and the outside world.
    if (lim) {
        if (outGain != 1.f) {
            for (float *out : outs) {
                if (!out) continue;
                for (int f = 0; f < n; ++f) out[f] *= outGain;
            }
        }
        runLimiter(out_l, out_r, n);
    } else {
        mLimGRDbAtomic = 0.f;
    }

    // 0->1 fade-in at start + hard safety clamp at 1.5. Stage on: output gain
    // was applied ahead of the limiter, and the limited signal was clamped at
    // the ceiling inside the stage.
    const float postGain = lim ? 1.f : outGain;
    const int fadeRemaining = mFadeInRemaining;
    const float total = static_cast<float>(mFadeInSamples > 0 ? mFadeInSamples : 1);
    for (float *out : outs) {
        if (!out) continue;
        for (int f = 0; f < n; ++f) {
            float gain = postGain;
            if (fadeRemaining > 0) {
                const int remaining = fadeRemaining - f;
                if (remaining > 0) gain *= 1.f - (static_cast<float>(remaining) / total);
            }
            out[f] = std::clamp(out[f] * gain, -1.5f, 1.5f);
        }
    }
    if (fadeRemaining > 0) mFadeInRemaining = std::max(0, fadeRemaining - n);

    // On/off switch ramp: down while the running path is not the wanted one,
    // back up once it is. Never entered in steady state.
    const bool wantLim = mLimOn != 0;
    if (mLimActive != wantLim || mToggleGain < 1.f) {
        const float step = (mLimActive != wantLim) ? -kLimToggleStep : kLimToggleStep;
        float tg = mToggleGain;
        for (int f = 0; f < n; ++f) {
            tg = std::clamp(tg + step, 0.f, 1.f);
            for (float *out : outs)
                if (out) out[f] *= tg;
        }
        mToggleGain = tg;
    }
}

// As homecrate_dyneqAudioUnit.predictedLoudness: the scouts sit every 3 dB
// from -12 to +24 over the ceiling.
float Kernel::predictedLoudness(float push) const {
    if (mLimHeardAtomic < 3.f) return -100.f;
    const int last = kLimScouts - 1;
    const float drive = std::min(std::max(push - mLimCeilDB, -12.f), static_cast<float>(last) * 3.f - 12.f);
    const float pos = (drive + 12.f) / 3.f;
    const int i = std::min(static_cast<int>(pos), last - 1);
    const float a = mLimScoutAtomic[i], b = mLimScoutAtomic[i + 1];
    if (a <= -99.f || b <= -99.f) return -100.f;
    const float f = pos - static_cast<float>(i);
    return a * (1.f - f) + b * f + mLimCeilDB;
}

// As homecrate_dyneqAudioUnit.matchPush: stops short of the target where
// reaching it would mean the limiter eating more than 6 dB of loudness.
float Kernel::matchPush() const {
    static constexpr float kMin = -12.f, kMax = 18.f;
    if (predictedLoudness(0.f) <= -99.f) return mLimPushDB;
    const float heardIn = mLimLoudInAtomic;
    float best = kMin;
    float push = kMin;
    while (push <= kMax + 0.001f) {
        const float out = predictedLoudness(push);
        if (out <= -99.f) break;
        if (heardIn + push - out > 6.f) break;
        best = push;
        if (out >= mLimTargetLUFS) break;
        push += 0.05f;
    }
    best = std::round(best * 10.f) / 10.f;
    return std::min(std::max(best, kMin), kMax);
}

void Kernel::runComp(float *chL, float *chR, int n) {
    const bool active = (mCompThreshDB < -0.01f) || (mCompMakeupDB > 0.01f);
    if (!active || !chL) {
        mGR = 1.f;
        return;
    }
    const float followerDet = std::min(mFollower, 2.f);
    float minG = 1.f;
    for (int f = 0; f < n; ++f) {
        float a;
        if (mCompKey == 1) {
            a = followerDet;
        } else {
            const float l = std::fabs(chL[f]);
            const float r = chR ? std::fabs(chR[f]) : l;
            a = std::max(l, r);
        }
        mCompEnv += (a > mCompEnv ? mCompEnvA : mCompEnvR) * (a - mCompEnv);
        float g = 1.f;
        if (mCompEnv > mCompThrLin) g = std::pow(mCompEnv / mCompThrLin, mCompGrExp);
        if (g < minG) minG = g;
        const float gm = g * mCompMakeupLin;
        chL[f] *= gm;
        if (chR) chR[f] *= gm;
    }
    mGR = minG;
}

void Kernel::recomputeCompCoeffs() {
    const float sr = static_cast<float>(mSampleRate);
    mCompEnvA = 1.f - std::exp(-1.f / (std::max(0.0001f, mCompAtkMs * 0.001f) * sr));
    mCompEnvR = 1.f - std::exp(-1.f / (std::max(0.001f, mCompRelMs * 0.001f) * sr));
    mCompThrLin = std::pow(10.f, mCompThreshDB / 20.f);
    mCompGrExp = 1.f / std::max(1.f, mCompRatio) - 1.f;
    mCompMakeupLin = std::pow(10.f, mCompMakeupDB / 20.f);
    mDuckEnvA = 1.f - std::exp(-1.f / (std::max(0.0005f, mDuckAtkMs * 0.001f) * sr));
    mDuckEnvR = 1.f - std::exp(-1.f / (std::max(0.005f, mDuckRelMs * 0.001f) * sr));
}

void Kernel::recomputeEQCoeffs(float follower) {
    static constexpr double kFreqs[kEQBands] = {100.0, 300.0, 1200.0, 3500.0, 10000.0};
    static constexpr double kQ = 0.9;
    for (int b = 0; b < kEQBands; ++b) {
        const double gainDB = double(mEQGainDB[b]) + double(mDuckDepthDB[b]) * double(follower);
        if (std::abs(gainDB) < 0.01) {
            mEQCoeffs[b] = {};
            continue;
        }
        const double A = std::pow(10.0, gainDB / 40.0);
        const double w0 = 2.0 * M_PI * kFreqs[b] / mSampleRate;
        const double alpha = std::sin(w0) / (2.0 * kQ);
        const double cosw0 = std::cos(w0);
        const double b0 = 1.0 + alpha * A;
        const double b1 = -2.0 * cosw0;
        const double b2 = 1.0 - alpha * A;
        const double a0 = 1.0 + alpha / A;
        const double a1 = -2.0 * cosw0;
        const double a2 = 1.0 - alpha / A;
        mEQCoeffs[b] = {b0 / a0, b1 / a0, b2 / a0, a1 / a0, a2 / a0};
    }
    mLastAppliedFollower = follower;
}

void Kernel::applyEQ(float *buf, int n, int ch) {
    auto &state = (ch == 0) ? mEQState : mEQStateR;
    for (int b = 0; b < kEQBands; ++b) {
        const auto &c = mEQCoeffs[b];
        if (c.b0 == 1.0 && c.b1 == 0.0 && c.b2 == 0.0 && c.a1 == 0.0 && c.a2 == 0.0) continue;
        auto &s = state[b];
        for (int f = 0; f < n; ++f) {
            const double x = buf[f];
            const double y = c.b0 * x + c.b1 * s.x1 + c.b2 * s.x2 - c.a1 * s.y1 - c.a2 * s.y2;
            s.x2 = s.x1; s.x1 = x;
            s.y2 = s.y1; s.y1 = y;
            buf[f] = static_cast<float>(y);
        }
    }
}

// ── FINISH stage (limiter) ────────────────────────────────────────────────────
//
// Signal path while the stage is on, per frame:
//
//   stage input (after EQ/comp and output gain)
//     -> RELIEF: five peaking dips at the EQ centers, driven by how far the
//        input sits over the ceiling and by which band holds the energy
//     -> PUSH
//     -> true-peak detector (the sample itself plus an 8x polyphase estimate
//        of what lies between samples)
//     -> gain envelope: instant attack, program dependent release
//     -> peak hold over the lookahead, then a moving average of the same
//        length, so the gain is already all the way down when the delayed
//        peak arrives and nothing ever overshoots
//     -> delayed audio * gain, clamped at CEILING
//
// Two BS.1770 loudness meters ride along, one on the stage input and one on
// the limited output. They feed the readouts, MATCH, and the level-matched
// BEFORE / AFTER audition.

static constexpr double kLimBandFreqs[5] = { 100.0, 300.0, 1200.0, 3500.0, 10000.0 };
static constexpr double kLimBandQ = 0.9;
static constexpr float  kLimReliefMaxDb = 9.f;

Kernel::BiquadCoeffs
Kernel::peakingCoeffs(double gainDB, double freq, double q, double sr) {
    BiquadCoeffs c;
    if (std::abs(gainDB) < 0.01 || sr <= 0.0 || freq >= sr * 0.49) return c;   // unity
    const double A     = std::pow(10.0, gainDB / 40.0);
    const double w0    = 2.0 * M_PI * freq / sr;
    const double alpha = std::sin(w0) / (2.0 * q);
    const double cosw0 = std::cos(w0);
    const double a0    = 1.0 + alpha / A;
    c.b0 = (1.0 + alpha * A) / a0;
    c.b1 = (-2.0 * cosw0) / a0;
    c.b2 = (1.0 - alpha * A) / a0;
    c.a1 = (-2.0 * cosw0) / a0;
    c.a2 = (1.0 - alpha / A) / a0;
    return c;
}

// Non-RT (initialize): everything that depends only on the sample rate.
void Kernel::limPrepare() {
    auto& s = mLim;
    const double sr = mSampleRate > 0.0 ? mSampleRate : 48000.0;

    // 2 ms of lookahead. The true-peak estimator sees a sample about 12
    // frames late, so the audio waits 12 more and the hold window covers both.
    s.lookahead = std::clamp(static_cast<int>(std::lround(0.002 * sr)), 16, kLimRing - 16);
    s.delay     = s.lookahead + kLimTPTaps / 2;
    s.hold      = s.delay + 1;
    s.hopLen    = std::max(1, static_cast<int>(std::lround(0.1 * sr)));

    s.mixCoef    = 1.f - std::exp(-1.f / (0.005f * static_cast<float>(sr)));
    s.smoothCoef = 1.f - std::exp(-1.f / (0.020f * static_cast<float>(sr)));
    s.bandECoef  = 1.f - std::exp(-1.f / (0.030f * static_cast<float>(sr)));
    s.pkRelCoef  = 1.f - std::exp(-1.f / (0.150f * static_cast<float>(sr)));
    const float chunkRate = static_cast<float>(sr) / static_cast<float>(kLimChunk);
    s.demandAtk  = 1.f - std::exp(-1.f / (0.010f * chunkRate));
    s.demandRel  = 1.f - std::exp(-1.f / (0.200f * chunkRate));

    // 8x polyphase interpolator: 192-tap Kaiser-windowed sinc (24 per
    // phase), each phase normalised to unity DC gain. The cutoff sits a
    // little ABOVE Nyquist on purpose: for a limiter the safe error is
    // reading a peak slightly high, and a cutoff at Nyquist droops across the
    // top octave and reads low. Eight looks between every pair of samples
    // keeps the worst-case miss at fs/4 near 0.04 dB (4x misses 0.17 dB).
    // These three numbers were chosen with the AU's harness
    // (crate-engine-version/ios/dyneq-tools/run.sh); a wider cutoff or fewer
    // phases fails its ceiling checks.
    {
        const int taps = kLimTPTaps * kLimTPPhases;
        const double centre = (taps - 1) * 0.5;
        const double beta = 6.0, cutoff = 1.08;
        auto bessel0 = [](double x) {
            double sum = 1.0, term = 1.0;
            for (int i = 1; i < 32; ++i) { term *= (x / (2.0 * i)) * (x / (2.0 * i)); sum += term; }
            return sum;
        };
        const double i0Beta = bessel0(beta);
        for (int p = 0; p < kLimTPPhases; ++p) {
            double sum = 0.0;
            for (int j = 0; j < kLimTPTaps; ++j) {
                const int k = p + kLimTPPhases * j;
                const double x = cutoff * (k - centre) / kLimTPPhases;
                const double sinc = (std::abs(x) < 1e-9) ? 1.0 : std::sin(M_PI * x) / (M_PI * x);
                const double u = (k - centre) / centre;
                const double win = bessel0(beta * std::sqrt(std::max(0.0, 1.0 - u * u))) / i0Beta;
                const double h = sinc * win;
                // Stored oldest-sample-first to match the history run.
                s.tp[p][kLimTPTaps - 1 - j] = static_cast<float>(h);
                sum += h;
            }
            if (std::abs(sum) > 1e-9)
                for (int j = 0; j < kLimTPTaps; ++j)
                    s.tp[p][j] = static_cast<float>(s.tp[p][j] / sum);
        }
    }

    // BS.1770 K-weighting, derived for the running sample rate.
    {
        const double f0 = 1681.974450955533, G = 3.999843853973347, Q = 0.7071752369554196;
        const double K  = std::tan(M_PI * f0 / sr);
        const double Vh = std::pow(10.0, G / 20.0);
        const double Vb = std::pow(Vh, 0.4996667741545416);
        const double a0 = 1.0 + K / Q + K * K;
        s.kShelf.b0 = (Vh + Vb * K / Q + K * K) / a0;
        s.kShelf.b1 = 2.0 * (K * K - Vh) / a0;
        s.kShelf.b2 = (Vh - Vb * K / Q + K * K) / a0;
        s.kShelf.a1 = 2.0 * (K * K - 1.0) / a0;
        s.kShelf.a2 = (1.0 - K / Q + K * K) / a0;
    }
    {
        const double f0 = 38.13547087602444, Q = 0.5003270373238773;
        const double K  = std::tan(M_PI * f0 / sr);
        const double a0 = 1.0 + K / Q + K * K;
        s.kHP.b0 = 1.0;
        s.kHP.b1 = -2.0;
        s.kHP.b2 = 1.0;
        s.kHP.a1 = 2.0 * (K * K - 1.0) / a0;
        s.kHP.a2 = (1.0 - K / Q + K * K) / a0;
    }

    // RELIEF band detectors: constant 0 dB peak bandpass at the EQ centres.
    for (int b = 0; b < kEQBands; ++b) {
        BiquadCoeffs c;
        const double f = std::min(kLimBandFreqs[b], sr * 0.45);
        const double w0    = 2.0 * M_PI * f / sr;
        const double alpha = std::sin(w0) / (2.0 * kLimBandQ);
        const double a0    = 1.0 + alpha;
        c.b0 = alpha / a0;
        c.b1 = 0.0;
        c.b2 = -alpha / a0;
        c.a1 = (-2.0 * std::cos(w0)) / a0;
        c.a2 = (1.0 - alpha) / a0;
        s.bandBP[b] = c;
    }

    // Scout drives: -12...+24 dB over the ceiling in 3 dB steps.
    for (int c = 0; c < kLimScouts; ++c)
        s.scouts[c].drive = std::pow(10.f, (-12.f + 3.f * c) / 20.f);

    // Energy at the centre of each 0.1 LU histogram bin.
    for (int b = 0; b < kLoudBins; ++b) {
        const double lufs = -70.0 + (b + 0.5) * 0.1;
        s.binEnergy[b] = std::pow(10.0, (lufs + 0.691) / 10.0);
    }
}

void Kernel::limRecompute() {
    auto& s = mLim;
    const float sr  = static_cast<float>(mSampleRate > 0.0 ? mSampleRate : 48000.0);
    const float rel = std::clamp(mLimRelMs, 20.f, 800.f) * 0.001f;
    // Two envelopes share the work. The fast one follows RELEASE and handles
    // single peaks; the slow one settles at the average reduction of a dense
    // passage and holds it, so sustained loudness is turned down steadily
    // instead of being re-clamped on every cycle of the bass.
    s.relFast = 1.f - std::exp(-1.f / (rel * sr));
    s.relSlow = 1.f - std::exp(-1.f / (rel * 6.f * sr));
    s.atkSlow = 1.f - std::exp(-1.f / (0.080f * sr));
    s.pushTarget = std::pow(10.f, std::clamp(mLimPushDB, -12.f, 18.f) / 20.f);
    s.ceilTarget = std::pow(10.f, std::clamp(mLimCeilDB, -6.f, 0.f) / 20.f);
}

void Kernel::limResetMeters() {
    for (LoudMeter* m : { &mLim.pre, &mLim.post }) {
        m->k = {};
        m->hopSum = 0; m->hopFill = 0;
        m->hops = {}; m->hopIdx = 0; m->hopCount = 0;
        m->hist = {}; m->gatedBlocks = 0;
        m->binLo = kLoudBins; m->binHi = -1;
        m->integrated = -100.f; m->shortTerm = -100.f;
    }
    for (auto& sc : mLim.scouts) {
        sc.envFast = 1.f; sc.envSlow = 1.f;
        sc.hopSum = 0; sc.hops = {};
        sc.hist = {}; sc.binLo = kLoudBins; sc.binHi = -1;
        sc.gatedBlocks = 0; sc.integrated = -100.f;
    }
    mLim.scoutHopIdx = 0; mLim.scoutHopCount = 0; mLim.scoutTurn = 0;
    mLimScoutAtomic.fill(-100.f);
    mLimLoudOutAtomic = -100.f;
    mLimLoudInAtomic = -100.f;
    mLimLoudShortAtomic = -100.f;
    mLimHeardAtomic = 0.f;
}

void Kernel::limResetAudio() {
    auto& s = mLim;
    limRecompute();
    mLimDirty = false;
    for (auto& r : s.wetRing) r.fill(0.f);
    for (auto& r : s.dryRing) r.fill(0.f);
    for (auto& r : s.tpHist)  r.fill(0.f);
    s.w = 0; s.tpPos = 0;
    s.envRing.fill(1.f); s.envPos = 0;
    s.boxRing.fill(1.f); s.boxPos = 0;
    s.boxSum  = static_cast<double>(s.lookahead);
    s.envFast = 1.f; s.envSlow = 1.f;
    s.pushSm  = s.pushTarget;
    s.ceilSm  = s.ceilTarget;
    s.gWet = 1.f; s.gDry = 0.f;
    s.detState = {}; s.bandE = {}; s.reliefDb = {};
    for (auto& c : s.reliefCoef) c = {};
    s.reliefState = {};
    s.pkEnv = 0.f; s.demand = 0.f; s.chunkPos = 0; s.reliefLive = false;
    s.audFrames = 0;
    mLimReliefAtomic.fill(0.f);
    mLimGRDbAtomic = 0.f;
    limResetMeters();
}

// Once per 32 frames: how far over the ceiling is the pushed input, and which
// band is carrying it. Feed-forward (measured ahead of the dips it sets), so
// there is no loop to go unstable.
void Kernel::limReliefUpdate() {
    auto& s = mLim;
    const float amount = mLimRelief;
    if (amount <= 0.001f) {
        if (s.reliefLive) {
            for (int b = 0; b < kEQBands; ++b) { s.reliefDb[b] = 0.f; s.reliefCoef[b] = {}; }
            s.reliefState = {};
            s.demand = 0.f;
            s.reliefLive = false;
        }
        return;
    }
    s.reliefLive = true;

    const float over = s.pkEnv * s.pushSm / std::max(s.ceilSm, 1e-6f);
    const float want = over > 1.f ? 20.f * std::log10(over) : 0.f;
    s.demand += (want - s.demand) * (want > s.demand ? s.demandAtk : s.demandRel);

    float total = 1e-12f;
    for (int b = 0; b < kEQBands; ++b) total += s.bandE[b];
    for (int b = 0; b < kEQBands; ++b) {
        const float share = s.bandE[b] / total;
        float dip = -std::min(kLimReliefMaxDb, amount * s.demand * std::min(1.f, 1.5f * share));
        if (dip > -0.05f) dip = 0.f;
        if (std::fabs(dip - s.reliefDb[b]) > 0.05f || (dip == 0.f && s.reliefDb[b] != 0.f)) {
            s.reliefDb[b]   = dip;
            s.reliefCoef[b] = peakingCoeffs(dip, kLimBandFreqs[b], kLimBandQ, mSampleRate);
        }
    }
}

// End of a 100 ms hop: momentary block into the gating histogram, then the
// short-term and integrated figures.
void Kernel::limMeterHop(LoudMeter& m) {
    const double ms = m.hopSum / static_cast<double>(std::max(1, m.hopFill));
    m.hopSum = 0; m.hopFill = 0;
    m.hops[m.hopIdx] = ms;
    m.hopIdx = (m.hopIdx + 1) % kLoudHops;
    if (m.hopCount < kLoudHops) ++m.hopCount;
    if (m.hopCount < 4) return;

    auto meanOfLast = [&](int count) {
        double e = 0;
        for (int i = 1; i <= count; ++i)
            e += m.hops[(m.hopIdx - i + kLoudHops) % kLoudHops];
        return e / count;
    };
    auto toLufs = [](double e) {
        return e > 1e-12 ? -0.691 + 10.0 * std::log10(e) : -120.0;
    };

    const double momentary = toLufs(meanOfLast(4));
    if (momentary > -70.0) {
        const int bin = std::clamp(static_cast<int>((momentary + 70.0) * 10.0), 0, kLoudBins - 1);
        ++m.hist[bin];
        ++m.gatedBlocks;
        m.binLo = std::min(m.binLo, bin);
        m.binHi = std::max(m.binHi, bin);
    }
    m.shortTerm = static_cast<float>(toLufs(meanOfLast(m.hopCount)));
    m.integrated = limIntegrate(m.hist, m.binLo, m.binHi);
}

// Gated integrated loudness from a histogram of 400 ms blocks (the -70 LUFS
// absolute gate was applied on the way in; this adds the -10 LU relative one).
float Kernel::limIntegrate(const std::array<uint32_t, kLoudBins>& hist,
                                             int lo, int hi) const {
    if (hi < lo) return -100.f;
    const auto& energy = mLim.binEnergy;
    double sum = 0; uint64_t count = 0;
    for (int b = lo; b <= hi; ++b)
        if (hist[b]) { sum += hist[b] * energy[b]; count += hist[b]; }
    if (count == 0 || sum <= 0) return -100.f;
    const double ungated = -0.691 + 10.0 * std::log10(sum / static_cast<double>(count));
    const int gate = std::clamp(static_cast<int>((ungated - 10.0 + 70.0) * 10.0), lo, hi);
    sum = 0; count = 0;
    for (int b = gate; b <= hi; ++b)
        if (hist[b]) { sum += hist[b] * energy[b]; count += hist[b]; }
    if (count == 0 || sum <= 0) return -100.f;
    return static_cast<float>(-0.691 + 10.0 * std::log10(sum / static_cast<double>(count)));
}

// Scouts share the input meter's 100 ms hop. Each gets its 400 ms block into
// its own histogram every hop; the integrated figures are refreshed a few
// scouts per hop so no single block carries all thirteen.
void Kernel::limScoutHop() {
    auto& s = mLim;
    const double inv = 1.0 / static_cast<double>(std::max(1, s.hopLen));
    if (s.scoutHopCount < 4) ++s.scoutHopCount;
    for (auto& sc : s.scouts) {
        sc.hops[s.scoutHopIdx] = sc.hopSum * inv;
        sc.hopSum = 0;
        if (s.scoutHopCount < 4) continue;
        const double e = 0.25 * (sc.hops[0] + sc.hops[1] + sc.hops[2] + sc.hops[3]);
        const double momentary = e > 1e-12 ? -0.691 + 10.0 * std::log10(e) : -120.0;
        if (momentary > -70.0) {
            const int bin = std::clamp(static_cast<int>((momentary + 70.0) * 10.0), 0, kLoudBins - 1);
            ++sc.hist[bin];
            ++sc.gatedBlocks;
            sc.binLo = std::min(sc.binLo, bin);
            sc.binHi = std::max(sc.binHi, bin);
        }
    }
    s.scoutHopIdx = (s.scoutHopIdx + 1) & 3;
    for (int i = 0; i < 4; ++i) {
        Scout& sc = s.scouts[s.scoutTurn];
        sc.integrated = limIntegrate(sc.hist, sc.binLo, sc.binHi);
        mLimScoutAtomic[s.scoutTurn] = sc.integrated;
        s.scoutTurn = (s.scoutTurn + 1) % kLimScouts;
    }
}

void Kernel::runLimiter(float* L, float* R, int n) {
    auto& s = mLim;
    static constexpr int kMask = kLimRing - 1;

    if (mLimMeterReset) {
        mLimMeterReset = false;
        limResetMeters();
    }

    // ── Audition targets (BEFORE / AFTER at one loudness) ─────────────────────
    // The louder of the two is turned DOWN to meet the other, never the
    // quieter one up, so neither side can exceed what it would normally peak
    // at. A held pad that never gets its release (editor torn down mid-press)
    // lets go on its own after a minute.
    int aud = mLimAudition;
    if (aud != 0) {
        s.audFrames += static_cast<uint64_t>(n);
        if (s.audFrames > static_cast<uint64_t>(60.0 * mSampleRate)) {
            mLimAudition = 0;
            aud = 0;
        }
    }
    if (aud == 0) s.audFrames = 0;
    float gWetT = 1.f, gDryT = 0.f;
    if (aud != 0) {
        float d = (s.post.shortTerm > -70.f && s.pre.shortTerm > -70.f)
            ? s.post.shortTerm - s.pre.shortTerm
            : 20.f * std::log10(std::max(s.pushSm, 1e-4f));
        d = std::clamp(d, -24.f, 24.f);
        const float wetScale = d > 0.f ? std::pow(10.f, -d / 20.f) : 1.f;
        const float dryScale = d < 0.f ? std::pow(10.f,  d / 20.f) : 1.f;
        if (aud == 1) { gWetT = 0.f;      gDryT = dryScale; }
        else          { gWetT = wetScale; gDryT = 0.f; }
    }

    const BiquadCoeffs& ks = s.kShelf;
    const BiquadCoeffs& kh = s.kHP;
    auto kWeight = [&](LoudMeter& m, float l, float r) -> double {
        double e = 0;
        for (int ch = 0; ch < 2; ++ch) {
            const double x = ch == 0 ? l : r;
            TDF2& a = m.k[ch][0];
            const double y1 = ks.b0 * x + a.z1;
            a.z1 = ks.b1 * x - ks.a1 * y1 + a.z2;
            a.z2 = ks.b2 * x - ks.a2 * y1;
            TDF2& b = m.k[ch][1];
            const double y2 = kh.b0 * y1 + b.z1;
            b.z1 = kh.b1 * y1 - kh.a1 * y2 + b.z2;
            b.z2 = kh.b2 * y1 - kh.a2 * y2;
            e += y2 * y2;
        }
        m.hopSum += e;
        return e;
    };

    const int   hold = s.hold;
    const int   box  = s.lookahead;
    float minG = 1.f;

    for (int f = 0; f < n; ++f) {
        if (s.chunkPos == 0) limReliefUpdate();
        if (++s.chunkPos >= kLimChunk) s.chunkPos = 0;

        float l = L[f];
        float r = R ? R[f] : l;

        const float preEnergy = static_cast<float>(kWeight(s.pre, l, r));
        s.dryRing[0][s.w] = l;
        s.dryRing[1][s.w] = r;

        // ── RELIEF ────────────────────────────────────────────────────────────
        if (s.reliefLive) {
            const double mono = 0.5 * (static_cast<double>(l) + static_cast<double>(r));
            for (int b = 0; b < kEQBands; ++b) {
                const BiquadCoeffs& c = s.bandBP[b];
                TDF2& z = s.detState[b];
                const double y = c.b0 * mono + z.z1;
                z.z1 = c.b1 * mono - c.a1 * y + z.z2;
                z.z2 = c.b2 * mono - c.a2 * y;
                const float e = static_cast<float>(y * y);
                s.bandE[b] += (e - s.bandE[b]) * s.bandECoef;
            }
            const float a = std::max(std::fabs(l), std::fabs(r));
            s.pkEnv = a > s.pkEnv ? a : s.pkEnv + (a - s.pkEnv) * s.pkRelCoef;

            double dl = l, dr = r;
            for (int b = 0; b < kEQBands; ++b) {
                const BiquadCoeffs& c = s.reliefCoef[b];
                TDF2& zl = s.reliefState[0][b];
                const double yl = c.b0 * dl + zl.z1;
                zl.z1 = c.b1 * dl - c.a1 * yl + zl.z2;
                zl.z2 = c.b2 * dl - c.a2 * yl;
                dl = yl;
                TDF2& zr = s.reliefState[1][b];
                const double yr = c.b0 * dr + zr.z1;
                zr.z1 = c.b1 * dr - c.a1 * yr + zr.z2;
                zr.z2 = c.b2 * dr - c.a2 * yr;
                dr = yr;
            }
            l = static_cast<float>(dl);
            r = static_cast<float>(dr);
        }

        // ── PUSH ──────────────────────────────────────────────────────────────
        s.pushSm += (s.pushTarget - s.pushSm) * s.smoothCoef;
        s.ceilSm += (s.ceilTarget - s.ceilSm) * s.smoothCoef;
        l *= s.pushSm;
        r *= s.pushSm;
        if (!std::isfinite(l)) l = 0.f;
        if (!std::isfinite(r)) r = 0.f;

        // ── True-peak detector ────────────────────────────────────────────────
        s.tpHist[0][s.tpPos] = l;  s.tpHist[0][s.tpPos + kLimTPHist] = l;
        s.tpHist[1][s.tpPos] = r;  s.tpHist[1][s.tpPos + kLimTPHist] = r;
        float pk = std::max(std::fabs(l), std::fabs(r));
        {
            // The newest kLimTPTaps samples end at tpPos + kLimTPHist.
            const float* hl = s.tpHist[0].data() + s.tpPos + kLimTPHist - (kLimTPTaps - 1);
            const float* hr = s.tpHist[1].data() + s.tpPos + kLimTPHist - (kLimTPTaps - 1);
            for (int p = 0; p < kLimTPPhases; ++p) {
                const float* tap = s.tp[p].data();
                float accL = 0.f, accR = 0.f;
                for (int j = 0; j < kLimTPTaps; ++j) {
                    accL += tap[j] * hl[j];
                    accR += tap[j] * hr[j];
                }
                pk = std::max(pk, std::max(std::fabs(accL), std::fabs(accR)));
            }
        }
        s.tpPos = (s.tpPos + 1) & (kLimTPHist - 1);

        // ── Gain envelope ─────────────────────────────────────────────────────
        const float ceilLin = s.ceilSm;
        // The deeper the reduction, the faster the gain itself is moving, and
        // a moving gain smears a little energy between samples that no
        // detector on the input can see. So deep reduction aims slightly
        // under the ceiling: nothing at 3 dB, 0.2 dB at 6, 0.5 dB at 16.
        float need = pk > ceilLin ? ceilLin / pk : 1.f;
        need *= 1.f - 0.08f * (1.f - need) * (1.f - need);
        s.envFast = std::min(need, s.envFast + (1.f - s.envFast) * s.relFast);
        s.envSlow += (s.envFast - s.envSlow) * (s.envFast < s.envSlow ? s.atkSlow : s.relSlow);
        const float env = std::min(s.envFast, s.envSlow);

        // ── Scouts ────────────────────────────────────────────────────────────
        // Same gain computer at thirteen other drives, relative to the
        // ceiling. Loudness is taken as input energy * gain^2: the gain moves
        // far slower than the K-weighting filter rings, so weighting before
        // or after it comes to the same figure.
        {
            const float base = pk / std::max(s.pushSm, 1e-6f);   // peak before PUSH
            for (auto& sc : s.scouts) {
                const float p = base * sc.drive;
                float scNeed = p > 1.f ? 1.f / p : 1.f;
                scNeed *= 1.f - 0.08f * (1.f - scNeed) * (1.f - scNeed);
                sc.envFast = std::min(scNeed, sc.envFast + (1.f - sc.envFast) * s.relFast);
                sc.envSlow += (sc.envFast - sc.envSlow) * (sc.envFast < sc.envSlow ? s.atkSlow : s.relSlow);
                const float a = sc.drive * std::min(sc.envFast, sc.envSlow);
                sc.hopSum += static_cast<double>(preEnergy * a * a);
            }
        }
        if (++s.pre.hopFill >= s.hopLen) { limMeterHop(s.pre); limScoutHop(); }

        // Hold the deepest value across the window, then average it. The
        // hold is one frame longer than the audio delay and the average is
        // twelve frames shorter, so every value in the average was already held
        // down by the peak that is now leaving the delay line.
        s.envRing[s.envPos] = env;
        if (++s.envPos >= hold) s.envPos = 0;
        float held = s.envRing[0];           // the AU does this with Accelerate
        for (int i = 1; i < hold; ++i) held = std::min(held, s.envRing[i]);

        s.boxSum += static_cast<double>(held) - static_cast<double>(s.boxRing[s.boxPos]);
        s.boxRing[s.boxPos] = held;
        if (++s.boxPos >= box) {
            s.boxPos = 0;
            float exact = 0.f;                       // kill running-sum drift
            for (int i = 0; i < box; ++i) exact += s.boxRing[i];
            s.boxSum = exact;
        }
        // Double division so an idle limiter is exactly unity, not unity minus
        // a rounding bit.
        const float g = std::min(1.f, static_cast<float>(s.boxSum / static_cast<double>(box)));
        if (g < minG) minG = g;

        // ── Delayed audio * gain ──────────────────────────────────────────────
        s.wetRing[0][s.w] = l;
        s.wetRing[1][s.w] = r;
        const int rd = (s.w - s.delay) & kMask;
        const float wl = std::clamp(s.wetRing[0][rd] * g, -ceilLin, ceilLin);
        const float wr = std::clamp(s.wetRing[1][rd] * g, -ceilLin, ceilLin);
        kWeight(s.post, wl, wr);
        if (++s.post.hopFill >= s.hopLen) limMeterHop(s.post);

        s.gWet += (gWetT - s.gWet) * s.mixCoef;
        s.gDry += (gDryT - s.gDry) * s.mixCoef;
        L[f] = wl * s.gWet + s.dryRing[0][rd] * s.gDry;
        if (R) R[f] = wr * s.gWet + s.dryRing[1][rd] * s.gDry;

        s.w = (s.w + 1) & kMask;
    }

    // ── Readouts ──────────────────────────────────────────────────────────────
    mLimGRDbAtomic = 20.f * std::log10(std::max(minG, 1e-4f));
    mLimLoudOutAtomic = s.post.integrated;
    mLimLoudInAtomic = s.pre.integrated;
    mLimLoudShortAtomic = s.post.shortTerm;
    mLimHeardAtomic = static_cast<float>(s.post.gatedBlocks) * 0.1f;
    for (int b = 0; b < kEQBands; ++b)
        mLimReliefAtomic[b] = s.reliefDb[b];
}

}  // namespace hcdyneq
