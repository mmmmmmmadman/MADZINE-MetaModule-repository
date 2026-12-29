#include "plugin.hpp"
#include "filesystem/async_filebrowser.hh"
#include "filesystem/helpers.hh"
#include "gui/notification.hh"
#include "patch/patch_file.hh"
#include "threads/async_thread.hh"
#include "wav/dr_wav.h"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <climits>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <new>
#include <string>
#include <vector>

// theKICK, MetaModule port of the VCV 2.9.0 module.
// DSP, parameters, curves and patch conversion are copied from MADZINE-VCV src/theKICK.cpp.
// Platform differences are listed in docs/upgrade/kick.md.

// ============================================================================
// Voice engine
// ============================================================================
// The per-sample DSP of theKICK (phase, envelopes, modulation, feedback, tone LPF, drive,
// 2x oversampling, output stage) as a separate object, so the module and the waveform preview
// each run their own instance.
//
// 2026-12-09 sync with the theKICK AU engine (theKICK-AU TKKickCore.cpp processSingleSample /
// tk_kick_render / tk_kick_publish_source, header notes 2, 3, 10, 11), copied:
//   - Modes 0 PM, 1 RM, 2 EXP FM (the former AM slot), 3 SYNC. AM removed (user ruling: same as RM).
//   - Modulation signal m = the loaded WAV (peak-normalized to +-1) played at its own sample rate
//     * RATIO, linear interpolation, looped, restarted at its first sample on every trigger.
//     RATIO does not follow PITCH or the FREQ envelope. Depth d = MOD AMT / 10 * exp(-t / MOD DECAY).
//       PM:     sin(2 pi phase + feedback + 4 pi d m)
//       RM:     carrier * ((1 - d) + d m)
//       EXP FM: oscillator freq * 2^(5 V * d * m)    (+-5 V audio into the 1 V/oct input)
//       SYNC:   oscillator phase restarts at 0 at every upward zero crossing of the WAV, placed at
//               the sub-sample crossing time; oscillator freq * 2^(10 V * d); output = the
//               oscillator only. Stays synced at MOD AMT 0 (only a loaded WAV is required).
//     Oscillator frequency capped at 0.45 of the processing rate.
//   - 2x oversampling processed per output sample (both oversampled samples use that sample's
//     parameter values) and decimated with the AU polyphase IIR allpass halfband (12 coefficients,
//     HIIR method), unity DC gain. Replaces the sst HalfRateFilter 8-sample block.
// Kept from the VCV module (not in the AU): CV inputs, ACCENT input, +-10 V output and clip.
// The source samples are owned by the caller (src / srcCount / srcRate point at them).

// Halfband allpass coefficients (ascending) = theKICK AU TKKickCore kHB (HIIR method,
// transition band 0.02: passband flat to 0.23 fs_os, stopband <= -122 dB).
static constexpr int THEKICK_HB_COEFS = 12;
static const double THEKICK_HB[THEKICK_HB_COEFS] = {
    0.027155856726483182, 0.10300238556004092, 0.2130300459204143, 0.33933626891036317,
    0.4660275201204056, 0.5822470138570045, 0.68259076485235204, 0.76595528238687771,
    0.83396924102510495, 0.88969265368750683, 0.93680311116581516, 0.97923872973422099,
};

/// 2x -> 1x polyphase IIR halfband decimator (theKICK AU HalfbandDecimator, copied).
struct theKICKHalfbandDecimator {
    // Path 0 uses even-index coefficients, path 1 odd-index coefficients.
    float x0[THEKICK_HB_COEFS / 2] = {}, y0[THEKICK_HB_COEFS / 2] = {};
    float x1[THEKICK_HB_COEFS / 2] = {}, y1[THEKICK_HB_COEFS / 2] = {};

    void reset() {
        for (int i = 0; i < THEKICK_HB_COEFS / 2; i++) { x0[i] = y0[i] = x1[i] = y1[i] = 0.f; }
    }

    /// early, late = the two oversampled samples of one output sample (in time order).
    float process(float early, float late) {
        float a = late;
        for (int i = 0; i < THEKICK_HB_COEFS / 2; i++) {
            const float c = (float)THEKICK_HB[2 * i];
            const float y = (a - y0[i]) * c + x0[i];
            x0[i] = a;
            y0[i] = y;
            a = y;
        }
        float b = early;
        for (int i = 0; i < THEKICK_HB_COEFS / 2; i++) {
            const float c = (float)THEKICK_HB[2 * i + 1];
            const float y = (b - y1[i]) * c + x1[i];
            x1[i] = b;
            y1[i] = y;
            b = y;
        }
        return 0.5f * (a + b);
    }
};

struct theKICKEngine {
    static constexpr float PITCH_ENV_AMT_ENV_VOLTS = 10.f;
    static constexpr float PITCH_ENV_FREQ_MAX_RATIO = 0.45f;
    static constexpr float PITCH_ENV_FREQ_MIN_HZ = 1.f;
    // SYNC: MOD envelope full scale into the oscillator 1 V/oct input (AU kSyncEnvVolts).
    static constexpr float SYNC_ENV_VOLTS = 10.f;
    // EXP FM: +-5 V audio into the oscillator 1 V/oct input (AU kExpFmVolts).
    static constexpr float EXP_FM_VOLTS = 5.f;

    enum Mode { MODE_PM = 0, MODE_RM = 1, MODE_EXP_FM = 2, MODE_SYNC = 3 };

    // --- Cached params for processSingleSample ---
    struct ProcessState {
        float pitch = 47.f, sweep = 0.f, pitchTauSec = 0.017f, decayMs = 136.f, fold = 0.f,
              sampleFm = 0.f, fb = 0.f, toneCutoff = 20000.f;
        float ratio = 1.f, modDecayMs = 136.f;
        int mode = 0;
    };

    // --- DSP state ---
    float phase = 0.f;
    float pitchEnvTime = 0.f;
    float ampEnvTime = 0.f;
    bool active = false;

    // Feedback FM state
    float fbY1 = 0.f;
    float fbY2 = 0.f;

    // Accent (sampled on trigger, TR-808/909 style)
    // 0V → non-accented, 10V → fully accented; affects volume/sweep/drive
    float accentVolume = 1.f;      // 0.5 → 1.0 (+6 dB)
    float accentSweepMult = 1.f;   // 1.0x → 1.8x (pitch env depth)
    float accentDriveMult = 1.f;   // 1.0x → 1.26x (+2 dB pre-saturation gain)

    // LPF state (4-pole, 24dB/oct)
    float lpfState[4] = {};

    // MetaModule: cached per-parameter results (LPF coefficient, drive normalization)
    float cachedFc = -1.f;
    float cachedLpAlpha = 0.f;
    float cachedDriveG = -1.f;
    float cachedTanhG = 1.f;

    // Modulation envelope time, WAV read position (source samples), previous WAV value (SYNC
    // zero-crossing detector)
    float modEnvTime = 0.f;
    double srcPos = 0.0;
    float lastSync = 0.f;

    // Modulation source: peak-normalized WAV samples at srcRate (owned by the caller)
    const float* src = nullptr;
    int srcCount = 0;
    float srcRate = 48000.f;

    // --- 2x Oversampling (AU per-sample halfband) ---
    int oversampleRate = 2;
    theKICKHalfbandDecimator downFilter;

    // --- Envelope outputs (PITCH ENV / MOD ENV / AMP ENV / DUCK jacks, 2026-12-10) ---
    // Shapes 0..1 of the three internal envelopes as the engine computed them for the latest
    // processed sample (the last oversampled sub-sample), without Amt / accent / MOD AMT.
    // The MOD envelope is computed in every mode (also when the modulation is bypassed).
    // Each shape below ENV_OFF_THRESHOLD (= the voice stop threshold) is output as exactly 0.
    // After the voice goes silent (amp envelope under the threshold) the pitch / MOD envelope
    // times keep advancing until both shapes are under the threshold too (envRunning).
    static constexpr float ENV_OFF_THRESHOLD = 0.001f;
    float envPitchOut = 0.f;
    float envModOut = 0.f;
    float envAmpOut = 0.f;
    bool envRunning = false;

    struct EnvShapes {
        float pitch = 0.f, mod = 0.f, amp = 0.f;
    };
    // The three envelope shapes at the current envelope times (same expressions as the voice).
    EnvShapes envShapes(const ProcessState& state) const {
        EnvShapes e;
        e.pitch = std::exp(-pitchEnvTime / state.pitchTauSec);
        e.mod = std::exp(-modEnvTime / (state.modDecayMs * 0.001f));
        e.amp = std::exp(-ampEnvTime / (state.decayMs * 0.001f));
        return e;
    }
    void storeEnvOutputs(const EnvShapes& e) {
        envPitchOut = (e.pitch < ENV_OFF_THRESHOLD) ? 0.f : e.pitch;
        envModOut = (e.mod < ENV_OFF_THRESHOLD) ? 0.f : e.mod;
        envAmpOut = (e.amp < ENV_OFF_THRESHOLD) ? 0.f : e.amp;
    }

    // AU tk_kick_publish_source: non-finite samples -> 0, peak-normalized to +-1 (peak > 0.0001).
    static void normalizeSource(std::vector<float>& s) {
        float peak = 0.f;
        for (float& v : s) {
            if (!std::isfinite(v)) v = 0.f;
            peak = std::max(peak, std::fabs(v));
        }
        if (peak > 0.0001f) {
            const float g = 1.f / peak;
            for (float& v : s) v *= g;
        }
    }

    void resetOversampling() {
        downFilter.reset();
    }

    void resetVoice() {
        phase = 0.f;
        pitchEnvTime = 0.f;
        ampEnvTime = 0.f;
        active = false;
        fbY1 = 0.f;
        fbY2 = 0.f;
        accentVolume = 1.f;
        accentSweepMult = 1.f;
        accentDriveMult = 1.f;
        for (int i = 0; i < 4; i++) lpfState[i] = 0.f;
        modEnvTime = 0.f;
        srcPos = 0.0;
        lastSync = 0.f;
        envPitchOut = 0.f;
        envModOut = 0.f;
        envAmpOut = 0.f;
        envRunning = false;
    }

    // Trigger: restart the voice. accentConnected / accentVoltage = the ACCENT input at trigger time.
    void trigger(bool accentConnected, float accentVoltage) {
        phase = 0.f;
        pitchEnvTime = 0.f;
        ampEnvTime = 0.f;
        fbY1 = 0.f;
        fbY2 = 0.f;
        for (int i = 0; i < 4; i++) lpfState[i] = 0.f;
        srcPos = 0.0;
        lastSync = 0.f;
        modEnvTime = 0.f;
        active = true;
        envRunning = true;

        // Restart the oversampling filter (AU tk_kick_trigger)
        downFilter.reset();

        // Sample accent on trigger (TR-808/909 style: multi-parameter)
        // 0V → non-accented baseline, 10V → fully accented
        // Affects: volume (+6 dB), pitch sweep depth (+80%), drive (+2 dB)
        if (accentConnected) {
            float cv = clamp(accentVoltage / 10.f, 0.f, 1.f);
            accentVolume = 0.5f + cv * 0.5f;      // 0.5 → 1.0 (6 dB range)
            accentSweepMult = 1.f + cv * 0.8f;    // 1.0x → 1.8x
            accentDriveMult = 1.f + cv * 0.26f;   // 1.0x → 1.26x (+2 dB)
        } else {
            accentVolume = 1.f;
            accentSweepMult = 1.f;
            accentDriveMult = 1.f;
        }
    }

    // ========================================================================
    // Single sample DSP (called at oversampled rate)
    // ========================================================================

    float processSingleSample(const ProcessState& state, float sampleTime) {
        if (!active) return 0.f;

        // Pitch envelope (modular style): 0..10 V envelope env = 10 * exp(-t / tau),
        // attenuated by Amt (-1..1, attenuverter), driving pitch 1 V/Oct: freq = pitch * 2^(env * Amt).
        // Negative Amt = attack starts below PITCH and rises back to it.
        // tau = PITCH ENV DECAY in seconds (old BEND: tau = 0.015 / bend, same sound for same tau)
        // Accent multiplies Amt by up to 1.8x (more envelope depth, either polarity) for snappier attack.
        // Frequency is capped below Nyquist of the current (oversampled) processing rate,
        // and a downward sweep is floored at min(PITCH, 1 Hz).
        // All three envelope shapes for this sample (envelope times are only advanced at the end
        // of this function); also published for the envelope output jacks.
        const EnvShapes env = envShapes(state);
        storeEnvOutputs(env);
        float pitchEnvShape = env.pitch;  // 0..1
        float pitchEnvVolts = PITCH_ENV_AMT_ENV_VOLTS * pitchEnvShape * state.sweep * accentSweepMult;
        float freq = state.pitch * std::exp2(pitchEnvVolts);
        freq = std::min(freq, PITCH_ENV_FREQ_MAX_RATIO / sampleTime);
        freq = std::max(freq, std::min(state.pitch, PITCH_ENV_FREQ_MIN_HZ));

        // Self-feedback PM
        float fbPhase = 0.f;
        if (state.fb > 0.001f) {
            fbPhase = state.fb * 0.5f * (fbY1 + fbY2);
        }

        // Modulation signal (AU header notes 10, 11): the WAV at its original speed * RATIO,
        // looped. SYNC stays patched at every MOD AMT; the other modes are bypassed at 0.
        float m = 0.f;
        float d = 0.f;
        const bool isSync = state.mode == MODE_SYNC;
        const bool useMod = src != nullptr && srcCount >= 2 && (isSync || state.sampleFm > 0.01f);
        if (useMod) {
            const double n = (double)srcCount;
            if (srcPos >= n) srcPos = std::fmod(srcPos, n);
            const int i0 = (int)srcPos;
            const int i1 = (i0 + 1 < srcCount) ? i0 + 1 : 0;
            const float frac = (float)(srcPos - (double)i0);
            m = src[i0] * (1.f - frac) + src[i1] * frac;
            d = (state.sampleFm / 10.f) * env.mod;
            srcPos += (double)state.ratio * (double)srcRate * (double)sampleTime;
            while (srcPos >= n) srcPos -= n;
        }

        // Oscillator frequency with the 1 V/oct modulation of EXP FM / SYNC (AU header note 11).
        float oscFreq = freq;
        if (useMod && state.mode == MODE_EXP_FM) {
            oscFreq = freq * std::exp2(EXP_FM_VOLTS * d * m);
        } else if (useMod && isSync) {
            oscFreq = freq * std::exp2(SYNC_ENV_VOLTS * d);
        }
        oscFreq = std::min(oscFreq, PITCH_ENV_FREQ_MAX_RATIO / sampleTime);

        // Phase accumulator
        phase += oscFreq * sampleTime;
        while (phase >= 1.f) phase -= 1.f;
        while (phase < 0.f) phase += 1.f;
        // Hard sync: restart at 0 on every upward zero crossing of the WAV, placed at the
        // sub-sample crossing time (VCV Fundamental VCO).
        if (useMod && isSync) {
            if (lastSync < 0.f && m >= 0.f) {
                const float crossing = -lastSync / (m - lastSync);       // 0..1 within the sample
                phase = (1.f - crossing) * oscFreq * sampleTime;
                while (phase >= 1.f) phase -= 1.f;
            }
            lastSync = m;
        }

        float osc;
        if (useMod && state.mode == MODE_PM) {
            osc = std::sin(2.f * M_PI * phase + fbPhase + 4.f * M_PI * d * m);
        } else if (useMod && state.mode == MODE_RM) {
            osc = std::sin(2.f * M_PI * phase + fbPhase) * ((1.f - d) + d * m);
        } else {
            osc = std::sin(2.f * M_PI * phase + fbPhase);
        }

        // Update feedback state
        fbY2 = fbY1;
        fbY1 = osc;

        // Tone LPF (4-pole, 24dB/oct cascaded one-pole with frequency warping)
        float fc = state.toneCutoff * sampleTime;
        fc = clamp(fc, 0.0001f, 0.4999f);
        // MetaModule: tan only when fc changes (same value as computing it every sample).
        if (fc != cachedFc) {
            cachedFc = fc;
            const float wc = std::tan(M_PI * fc);
            cachedLpAlpha = wc / (1.f + wc);
        }
        const float lpAlpha = cachedLpAlpha;
        lpfState[0] = osc * lpAlpha + lpfState[0] * (1.f - lpAlpha);
        lpfState[1] = lpfState[0] * lpAlpha + lpfState[1] * (1.f - lpAlpha);
        lpfState[2] = lpfState[1] * lpAlpha + lpfState[2] * (1.f - lpAlpha);
        lpfState[3] = lpfState[2] * lpAlpha + lpfState[3] * (1.f - lpAlpha);
        float filtered = lpfState[3];

        // Post-LPF Drive: tanh saturation
        // Accent adds +2 dB pre-saturation gain for more harmonic punch
        if (state.fold > 0.01f) {
            float g = (1.f + state.fold * 0.5f) * accentDriveMult;  // 1~6x gain, accent boosts
            // MetaModule: tanh(g) only when g changes (same value as computing it every sample).
            if (g != cachedDriveG) {
                cachedDriveG = g;
                cachedTanhG = std::tanh(g);
            }
            filtered = std::tanh(filtered * g) / cachedTanhG;
        }

        // Amplitude envelope: simple exponential decay
        float ampEnv = env.amp;

        // Output: ±10V peak. |osc| <= 1 in every mode (sine; RM gain (1 - d) + d m with |m| <= 1),
        // unity-gain one-pole LPF cascade, drive normalized by tanh(g).
        // (The AU uses 8 V here before its / 10 output scaling; the VCV module keeps 10 V.)
        float output = filtered * ampEnv * 10.f;

        // Advance envelope times
        pitchEnvTime += sampleTime;
        ampEnvTime += sampleTime;
        modEnvTime += sampleTime;

        // Deactivate when silent
        if (ampEnv < 0.001f) {
            active = false;
        }

        return output;
    }

    // One output sample at the host rate (AU tk_kick_render inner loop) + accent volume + ±10V clip.
    float process(const ProcessState& state, float sampleTime) {
        // Envelope output tail: voice already silent, but the pitch / MOD envelopes are still
        // above the threshold -> keep advancing the envelope times and publish the shapes.
        if (!active) {
            if (envRunning) {
                storeEnvOutputs(envShapes(state));
                pitchEnvTime += sampleTime;
                ampEnvTime += sampleTime;
                modEnvTime += sampleTime;
            } else {
                envPitchOut = envModOut = envAmpOut = 0.f;
            }
        }

        float outputFinal;
        if (oversampleRate == 1) {
            outputFinal = processSingleSample(state, sampleTime);
        } else if (!active) {
            // Silent voice: keep feeding the decimator zeros so its tail rings out.
            outputFinal = downFilter.process(0.f, 0.f);
        } else {
            const float osSampleTime = sampleTime / 2.f;
            const float a = processSingleSample(state, osSampleTime);
            const float b = processSingleSample(state, osSampleTime);
            // Downsample 2x -> 1x. The halfband has unity DC gain: 1x and 2x give the same level.
            outputFinal = downFilter.process(a, b);
        }

        // Voice silent: the amp envelope output is 0; the tail ends when all three are 0.
        if (!active) {
            envAmpOut = 0.f;
            if (envPitchOut == 0.f && envModOut == 0.f) envRunning = false;
        }

        // Hard clip at ±10V (halfband overshoot safety; no limiter in this module)
        return clamp(outputFinal * accentVolume, -10.f, 10.f);
    }
};

// ============================================================================
// Modulation source (one loaded WAV, immutable after construction)
// ============================================================================
// Created and freed on the GUI side only. The audio thread and the preview thread get a raw
// pointer and each publish the newest generation they have moved on to; a replaced source is
// freed when both are past it (theKICK::collectSources). No shared_ptr crosses threads.

struct theKICKSource {
    std::vector<float> samples;   // peak-normalized, empty = no Modulation OSC
    float rate = 48000.f;
    int gen = 0;
};

// ============================================================================
// Waveform preview (same algorithm as the VCV module)
// ============================================================================
// A separate theKICKEngine renders one hit offline from the current knob values: 48 kHz, accent
// equivalent of MIDI velocity 100, until the amplitude envelope reaches -60 dB (6.91 x DECAY),
// capped at 7 s; per-column min / max. Requests are latest-only.
//
// MetaModule: no std::thread. work() is called by an AsyncThread and renders at most
// SAMPLES_PER_CALL samples per call, so a long hit never holds up the GUI. Only the per-column
// min / max is kept (VCV keeps the whole buffer for its ZOOM, which needs a mouse).
// Request and result hand-off: three slots with an atomic middle slot, as in the VCV module.

struct theKICKPreview {
    // One column per screen pixel: the plot is 205.84 Rack px = 130 px at the 240 px panel height.
    static constexpr int COLUMNS = 130;
    static constexpr float SAMPLE_RATE = 48000.f;
    static constexpr float SECONDS_MAX = 7.f;
    static constexpr float DECAY_TO_60DB = 6.91f;
    // Velocity 100 / 127 = accent cv 0..1; ACCENT volts = cv * 10.
    static constexpr float ACCENT_VOLTS = 10.f * 100.f / 127.f;
    static constexpr int SAMPLES_PER_CALL = 64;

    struct Request {
        theKICKEngine::ProcessState state;
        int oversampleRate = 2;
        bool accentConnected = false;
        const theKICKSource* source = nullptr;
        int sourceGen = 0;
    };

    struct Result {
        float peaks[COLUMNS * 2] = {};   // min, max per column (volts)
        float peak = 0.f;                // largest |sample| of the whole hit (volts)
        // Scope height reference (volts): peak at full accent.
        float fullScale = 0.f;
        float lengthMs = 0.f;
        bool valid = false;
    };

    // Length of the preview time axis in seconds for a DECAY value (ms).
    static float lengthSeconds(float decayMs) {
        return std::min(SECONDS_MAX, decayMs / 1000.f * DECAY_TO_60DB);
    }

    static constexpr int NEW_BIT = 4;

    // --- requests (writer: GUI, reader: async) ---
    Request requests[3];
    std::atomic<int> reqMiddle{1};
    int reqBack = 2;    // GUI
    int reqFront = 0;   // async

    // --- results (writer: async, reader: GUI) ---
    Result results[3];
    std::atomic<int> resMiddle{1};
    int resBack = 2;    // async
    int resFront = 0;   // GUI

    // Source generation in use on the GUI side / reached by the async side.
    std::atomic<int> wantedGen{0};
    std::atomic<int> reachedGen{0};

    // --- running job (async only) ---
    theKICKEngine engine;
    Request job;
    bool running = false;
    int pos = 0;
    int total = 0;
    int column = 0;
    int columnEnd = 0;
    float lo = 0.f;
    float hi = 0.f;
    float peak = 0.f;

    // GUI
    void request(const Request& r) {
        requests[reqBack] = r;
        const int prev = reqMiddle.exchange(reqBack | NEW_BIT, std::memory_order_acq_rel);
        reqBack = prev & 3;
    }

    // GUI: latest finished result (valid == false until the first one).
    const Result& latest() {
        if (resMiddle.load(std::memory_order_relaxed) & NEW_BIT) {
            const int got = resMiddle.exchange(resFront, std::memory_order_acq_rel);
            resFront = got & 3;
        }
        return results[resFront];
    }

    int columnLimit(int c) const {
        return std::max((int)((int64_t)c * total / COLUMNS) + 1,
                        (int)((int64_t)(c + 1) * total / COLUMNS));
    }

    void start(const Request& r) {
        job = r;
        engine = theKICKEngine();
        engine.oversampleRate = (r.oversampleRate == 1) ? 1 : 2;
        engine.resetOversampling();
        if (r.source && r.source->samples.size() >= 2) {
            engine.src = r.source->samples.data();
            engine.srcCount = (int)r.source->samples.size();
            engine.srcRate = r.source->rate;
        }
        engine.trigger(r.accentConnected, ACCENT_VOLTS);
        total = std::max(COLUMNS, (int)(lengthSeconds(r.state.decayMs) * SAMPLE_RATE));
        pos = 0;
        column = 0;
        columnEnd = columnLimit(0);
        lo = hi = peak = 0.f;
        running = true;
    }

    // Async: one slice.
    void work() {
        // Source replaced on the GUI side: drop a job that reads the old one, then report it.
        const int want = wantedGen.load(std::memory_order_acquire);
        if (want != reachedGen.load(std::memory_order_relaxed)) {
            running = false;
            reachedGen.store(want, std::memory_order_release);
        }
        if (!running) {
            if (!(reqMiddle.load(std::memory_order_relaxed) & NEW_BIT)) return;
            const int got = reqMiddle.exchange(reqFront, std::memory_order_acq_rel);
            reqFront = got & 3;
            // Asked for another source: the display sends a new request for the current one.
            if (requests[reqFront].sourceGen != want) return;
            start(requests[reqFront]);
        }

        Result& out = results[resBack];
        const float sampleTime = 1.f / SAMPLE_RATE;
        const int end = std::min(total, pos + SAMPLES_PER_CALL);
        for (; pos < end; pos++) {
            float v = engine.process(job.state, sampleTime);
            if (!std::isfinite(v)) v = 0.f;
            lo = std::min(lo, v);
            hi = std::max(hi, v);
            peak = std::max(peak, std::fabs(v));
            if (pos + 1 >= columnEnd && column < COLUMNS) {
                out.peaks[column * 2] = lo;
                out.peaks[column * 2 + 1] = hi;
                lo = hi = 0.f;
                column++;
                columnEnd = columnLimit(column);
            }
        }
        if (pos < total) return;

        out.peak = peak;
        out.fullScale = (engine.accentVolume > 0.f) ? peak / engine.accentVolume : peak;
        out.lengthMs = lengthSeconds(job.state.decayMs) * 1000.f;
        out.valid = true;
        const int prev = resMiddle.exchange(resBack | NEW_BIT, std::memory_order_acq_rel);
        resBack = prev & 3;
        running = false;
    }
};

// ============================================================================
// Module
// ============================================================================

struct theKICK : Module {
    enum ParamId {
        PITCH_PARAM,
        SWEEP_PARAM,
        BEND_PARAM,
        DECAY_PARAM,
        FOLD_PARAM,
        SAMPLE_PARAM,      // MOD AMT (id kept; was SAMPLE)
        FB_PARAM,
        TONE_PARAM,
        MODE_PARAM,        // PM / RM / EXP FM / SYNC, set from the context menu (not on the panel)
        RATIO_PARAM,       // log2 of the modulator ratio (-2..4 = 0.25x..16x), display 2^x
        MOD_DECAY_PARAM,   // modulation envelope time constant, knob travel (5 / 80 / 500 ms curve)
        PARAMS_LEN
    };
    enum InputId {
        TRIGGER_INPUT,
        PITCH_CV_INPUT,
        SWEEP_CV_INPUT,
        BEND_CV_INPUT,
        DECAY_CV_INPUT,
        FOLD_CV_INPUT,
        FB_CV_INPUT,
        TONE_CV_INPUT,
        SAMPLE_CV_INPUT,
        ACCENT_INPUT,
        RATIO_CV_INPUT,
        MOD_DECAY_CV_INPUT,
        INPUTS_LEN
    };
    enum OutputId {
        OUT_OUTPUT,
        // 2026-12-10: envelope outputs (added after the existing output, old patches keep ids)
        PITCH_ENV_OUTPUT,
        MOD_ENV_OUTPUT,
        AMP_ENV_OUTPUT,
        DUCK_OUTPUT,
        OUTPUTS_LEN
    };
    enum LightId {
        MODE_LIGHT_RED,
        MODE_LIGHT_GREEN,
        MODE_LIGHT_BLUE,
        LIGHTS_LEN
    };

    // --- DSP state ---
    // Voice DSP lives in theKICKEngine (the waveform preview runs its own instance).
    theKICKEngine engine;
    dsp::SchmittTrigger triggerDetect;

    // --- Scope display (audio thread writes, display reads) ---
    // While a hit plays the display draws the signal actually sent to OUT. MetaModule: the audio
    // thread stores the min / max of each display column (a column = hit length / COLUMNS)
    // instead of the whole signal; without ZOOM the window is always the whole hit.
    static constexpr int SCOPE_BINS = theKICKPreview::COLUMNS * 2;   // ring, twice the window
    std::atomic<float> scopeLo[SCOPE_BINS] = {};
    std::atomic<float> scopeHi[SCOPE_BINS] = {};
    std::atomic<int> scopeCount{0};           // finished columns (ring index = count % SCOPE_BINS)
    std::atomic<bool> scopePlaying{false};    // from the trigger until the hit length has elapsed
    int scopeBinSamples = 0;                  // audio thread only, from here down
    int scopeBinPos = 0;
    int scopeHitSamples = 0;
    int scopeElapsed = 0;
    float scopeBinLo = 0.f;
    float scopeBinHi = 0.f;

    // --- Modulation source ---
    static constexpr float DEFAULT_SOURCE_RATE = 48000.f;
    // Largest WAV: 8388608 frames = 32 MB of samples (the MetaModule has no virtual memory).
    static constexpr uint64_t MAX_SOURCE_FRAMES = (uint64_t)1 << 23;
    // GUI side: current source and replaced ones still in use by another thread.
    std::unique_ptr<theKICKSource> modSource;
    std::vector<std::unique_ptr<theKICKSource>> retiredSources;
    int sourceGen = 0;
    float sourceRate = DEFAULT_SOURCE_RATE;
    bool hasSample = false;
    // Hand-off to the audio thread: newest source / newest generation it has switched to.
    std::atomic<const theKICKSource*> publishedSource{nullptr};
    std::atomic<int> audioGen{0};
    const theKICKSource* audioSource = nullptr;   // audio thread only
    // Display name of the loaded file, and its full path (saved, so the WAV is read again).
    std::string sampleName;
    std::string samplePath;
    // The source is the table of a patch saved before version 7, not a WAV file.
    bool sourceIsOldTable = false;

    // --- 2048-point table (AU _tableData / tk_table_from_source, copied) ---
    // No mode reads the table any more (AU header note 11). The AU still builds it from the
    // source with the frame size and keeps the frame size in its state; the frame size menu was
    // removed from the AU (and from here). Kept here as the JSON fallback of the source for
    // presets / copy-paste, which do not carry the patch storage file (see dataFromJson).
    static constexpr int TABLE_SIZE = 2048;
    float sampleTable[TABLE_SIZE] = {};
    // Frame size = window length in source samples (AU kFrameSizeOptions / TK_FRAME_SIZE_DEFAULT).
    // No longer user settable; patches keep their saved value.
    static constexpr int WAVE_POINT_OPTIONS[5] = {256, 512, 1024, 2048, 4096};
    static constexpr int WAVE_POINTS_DEFAULT = 2048;
    int wavePoints = WAVE_POINTS_DEFAULT;

    // AU tk_frame_size_sanitize: invalid value -> 2048.
    static int sanitizeWavePoints(int v) {
        for (int o : WAVE_POINT_OPTIONS) if (o == v) return v;
        return WAVE_POINTS_DEFAULT;
    }

    // --- Per-sample parameter smoothing (AU header note 2: one-pole, 10 ms, per output sample) ---
    // Applied to the knob values; CV is added after smoothing (the AU has no CV inputs, note 4),
    // so CV keeps its full speed. Each knob is smoothed in its own parameter domain: RATIO is
    // stored as log2 (= AU log-domain smoothing); PITCH ENV DECAY and MOD DECAY in knob travel on
    // their curves (the AU smooths ln(ms) / ms; here the CV acts on the travel, so the travel is
    // the domain the CV is added to).
    static constexpr float SMOOTH_MS = 10.f;   // AU kSmoothMs
    static constexpr int SMOOTH_COUNT = 10;
    static constexpr int SMOOTH_IDS[SMOOTH_COUNT] = {
        PITCH_PARAM, SWEEP_PARAM, BEND_PARAM, DECAY_PARAM, FOLD_PARAM,
        SAMPLE_PARAM, FB_PARAM, TONE_PARAM, RATIO_PARAM, MOD_DECAY_PARAM};
    float smoothed[PARAMS_LEN] = {};
    float smoothCoeff = 0.f;
    float smoothRate = 0.f;
    bool snapSmoothing = true;
    // Cached conversions, recomputed only when their input changes (AU lastToneKnob / exp2 only
    // while RATIO moves).
    float cachedToneKnob = NAN;
    float cachedToneCutoff = 20000.f;
    float cachedRatioLog2 = NAN;
    float cachedRatio = 1.f;

    // MetaModule: cached 2^(FREQ CV)
    float cachedPitchCv = NAN;
    float cachedPitchCvMult = 1.f;

    // --- Mode (modulation type) ---
    // 0=PM, 1=RM, 2=EXP FM, 3=SYNC (AM removed, old AM patches load as RM)
    int modeValue = 0;

    // --- 2x Oversampling (set from the menu, taken over by the audio thread) ---
    std::atomic<int> oversampleRate{2};

    // Cached travel -> ms conversions (recomputed only when the travel changes)
    float cachedPitchEnvDecayTravel = -1.f;
    float cachedPitchEnvDecayMs = 15.f / 0.88f;
    float cachedModDecayTravel = -1.f;
    float cachedModDecayMs = 136.f;

    // Patch format version of a loaded state whose knob values still have to be converted,
    // 0 = none (see convertPending).
    std::atomic<int> pendingVersion{0};

    // Waveform preview; the thread is declared last so it is destroyed first.
    theKICKPreview preview;

    // --- Cached params for processSingleSample ---
    using ProcessState = theKICKEngine::ProcessState;

    // RATIO / MOD DECAY ranges and defaults = theKICK AU TKKickCore kParams.
    // RATIO is stored as log2(ratio) so the knob travel is logarithmic (AU DisplayLogarithmic).
    static constexpr float RATIO_LOG2_MIN = -2.f;   // 0.25x
    static constexpr float RATIO_LOG2_MAX = 4.f;    // 16x
    // MOD DECAY: parameter value = knob travel x in [0, 1].
    // Since version 7 = AU kParams MOD DECAY curve (AU header note 7, second): 5 / 80 / 500 ms
    // (min / mid travel / max), same formula as PITCH ENV DECAY with MIN = 5 ms.
    // Version 6 used the PITCH ENV DECAY curve (3.75 / 80 / 500 ms); converted by ms on load.
    // Default = 136 ms (AU default).
    static constexpr double MOD_DECAY_MIN_MS = 5.0;
    static constexpr double MOD_DECAY_MID_MS = 80.0;
    static constexpr double MOD_DECAY_MAX_MS = 500.0;
    static constexpr double MOD_DECAY_DEFAULT_MS = 136.0;
    // Patches v4/v5 stored MOD DECAY in ms, 5 - 2000 ms linear (AU range).
    static constexpr double MOD_DECAY_V5_MIN_MS = 5.0;
    static constexpr double MOD_DECAY_V5_MAX_MS = 2000.0;
    // MOD DECAY CV: +1V = +0.1 of knob travel (same as PITCH ENV DECAY CV), clamped to 0..1.
    static constexpr float MOD_DECAY_CV_TRAVEL_PER_V = 0.1f;
    // Patches saved before version 4 had no MOD DECAY: the modulation followed the pitch
    // envelope shape (tau = PITCH ENV DECAY). On load MOD DECAY is set to that time (clamped).
    // Version key: "pitchEnvDecayVersion" (see PITCH_ENV_DECAY_VERSION).

    // PITCH ENV DECAY (was BEND). Parameter value = knob travel x in [0, 1].
    // ms(x) = MIN + (MAX - MIN) * (u^(2x) - 1) / (u^2 - 1), u = (MAX - MIN) / (MID - MIN) - 1,
    // so x = 0 -> 3.75 ms, x = 0.5 -> 80 ms, x = 1 -> 500 ms (monotonic, exponential-shaped).
    // (Before version 6: same formula with MAX = 5000 ms, see PITCH_ENV_DECAY_V5_MAX_MS.)
    // tau = ms / 1000 s (old BEND: tau = 0.015 / bend s, same sound for same tau).
    // Default = 15 / 0.88 ms (old BEND default 0.88).
    static constexpr double PITCH_ENV_DECAY_MIN_MS = 3.75;
    static constexpr double PITCH_ENV_DECAY_MID_MS = 80.0;
    static constexpr double PITCH_ENV_DECAY_MAX_MS = 500.0;
    static constexpr double PITCH_ENV_DECAY_V5_MAX_MS = 5000.0;
    static constexpr double PITCH_ENV_DECAY_DEFAULT_MS = 15.0 / 0.88;
    // Pitch env CV: +1V = +0.1 of knob travel (positive = longer), clamped to the knob range.
    static constexpr float PITCH_ENV_DECAY_CV_TRAVEL_PER_V = 0.1f;
    // Saved-patch format version (JSON key "pitchEnvDecayVersion"):
    //   key absent = v1: BEND value (0.5 - 4) in BEND_PARAM slot, Pitch Env Amt in Hz (0 - 500)
    //   2 = Pitch Env Decay stored as knob travel, Pitch Env Amt still in Hz (0 - 500)
    //   3 = Pitch Env Amt stored as attenuator 0..1 of a 10 V exponential envelope (1 V/Oct);
    //       the parameter later became an attenuverter -1..1, same key (v3 values are in range)
    //   4 = adds RATIO / MOD DECAY (modulation oscillator); pitch env values unchanged from v3
    //   5 = Modulation OSC table 2048 points, built from the source samples (patch storage) with
    //       the points setting (default 2048, no "whole file"); "sampleTable" holds the 2048 table.
    //       Before 5: "sampleTable" = 1024-point table, "wavePoints" 0 = whole file.
    //   6 = PITCH ENV DECAY curve max 5000 -> 500 ms (travel re-mapped by ms, > 500 ms clamped);
    //       MOD DECAY stored as knob travel on the same curve (was ms 5 - 2000).
    //   7 = theKICK AU 2026-12-09 engine: modes PM / RM / EXP FM / SYNC (old AM = 2 -> RM),
    //       modulation = the WAV source itself at its sample rate ("modOscSourceRate", missing ->
    //       48000), MOD DECAY curve 5 / 80 / 500 ms (v6 travel re-mapped by ms).
    static constexpr int PITCH_ENV_DECAY_VERSION = 7;

    // PITCH ENV AMT. The pitch envelope is a 0..10 V signal env(t) = 10 * exp(-t / tau).
    // Amt is its attenuverter (-1..1, shown as -100%..+100%, center = 0). The attenuated envelope
    // drives pitch 1 V/Oct:
    //   freq = PITCH * 2^(env(t) * Amt)   ->  Amt +100% = start 10 octaves above PITCH,
    //                                         Amt -100% = start 10 octaves below PITCH, rising back.
    // Default = old default converted: log2((47 + 260) / 47) / 10 (old: 260 Hz over PITCH 47 Hz).
    // v3 patches stored 0..1 in the same slot, so they load unchanged (no version bump).
    static constexpr float PITCH_ENV_AMT_ENV_VOLTS = theKICKEngine::PITCH_ENV_AMT_ENV_VOLTS;
    static constexpr float PITCH_ENV_AMT_DEFAULT = 0.27075f;
    // Pitch Env Amt CV: +1V = +0.1 (10%) of attenuverter, sum clamped to -1..1.
    static constexpr float PITCH_ENV_AMT_CV_PER_V = 0.1f;
    // Oscillator frequency ceiling as a fraction of the (oversampled) processing rate,
    // keeps the exponential sweep below Nyquist.
    static constexpr float PITCH_ENV_FREQ_MAX_RATIO = theKICKEngine::PITCH_ENV_FREQ_MAX_RATIO;
    // Floor for a negative (downward) sweep: the envelope may not pull the oscillator below 1 Hz.
    // Applied as max(freq, min(PITCH, 1 Hz)) so a PITCH that CV already put under 1 Hz is not
    // raised, and positive Amt (freq >= PITCH) is bit-identical to before.
    // Without the floor freq stays > 0 anyway (exp2 > 0; worst case 20 Hz * 2^-18), this only
    // keeps the downward sweep in an audible / DC-free range.
    static constexpr float PITCH_ENV_FREQ_MIN_HZ = theKICKEngine::PITCH_ENV_FREQ_MIN_HZ;

    // v1/v2 patches stored Pitch Env Amt as Hz added on top of PITCH. Same starting frequency:
    // PITCH * 2^(10 * amt) = PITCH + a  ->  amt = log2((p + a) / p) / 10.
    static float pitchEnvAmtFromLegacyHz(double a, double p) {
        if (!std::isfinite(a)) a = 260.0;
        if (!std::isfinite(p)) p = 47.0;
        a = std::max(a, 0.0);
        p = std::min(std::max(p, 20.0), 200.0);
        double amt = std::log2((p + a) / p) / (double)PITCH_ENV_AMT_ENV_VOLTS;
        return (float)std::min(std::max(amt, 0.0), 1.0);
    }

    static double pitchEnvDecayU() {
        return (PITCH_ENV_DECAY_MAX_MS - PITCH_ENV_DECAY_MIN_MS) / (PITCH_ENV_DECAY_MID_MS - PITCH_ENV_DECAY_MIN_MS) - 1.0;
    }
    static float pitchEnvDecayTravelToMs(float x) {
        double u = pitchEnvDecayU();
        double xc = std::isfinite(x) ? std::min(std::max((double)x, 0.0), 1.0) : 0.0;
        return (float)(PITCH_ENV_DECAY_MIN_MS + (PITCH_ENV_DECAY_MAX_MS - PITCH_ENV_DECAY_MIN_MS)
                       * (std::pow(u, 2.0 * xc) - 1.0) / (u * u - 1.0));
    }
    // Pre-version-6 curve (MAX = 5000 ms), only used to convert old patches.
    static double pitchEnvDecayV5TravelToMs(double x) {
        double u = (PITCH_ENV_DECAY_V5_MAX_MS - PITCH_ENV_DECAY_MIN_MS) / (PITCH_ENV_DECAY_MID_MS - PITCH_ENV_DECAY_MIN_MS) - 1.0;
        double xc = std::isfinite(x) ? std::min(std::max(x, 0.0), 1.0) : 0.0;
        return PITCH_ENV_DECAY_MIN_MS + (PITCH_ENV_DECAY_V5_MAX_MS - PITCH_ENV_DECAY_MIN_MS)
               * (std::pow(u, 2.0 * xc) - 1.0) / (u * u - 1.0);
    }
    static float pitchEnvDecayMsToTravel(double ms) {
        double u = pitchEnvDecayU();
        if (!std::isfinite(ms)) ms = PITCH_ENV_DECAY_DEFAULT_MS;
        double m = std::min(std::max(ms, PITCH_ENV_DECAY_MIN_MS), PITCH_ENV_DECAY_MAX_MS);
        double x = std::log(1.0 + (m - PITCH_ENV_DECAY_MIN_MS) * (u * u - 1.0) / (PITCH_ENV_DECAY_MAX_MS - PITCH_ENV_DECAY_MIN_MS))
                   / (2.0 * std::log(u));
        return (float)std::min(std::max(x, 0.0), 1.0);
    }

    struct PitchEnvDecayQuantity : ParamQuantity {
        float getDisplayValue() override {
            return pitchEnvDecayTravelToMs(getValue());
        }
        void setDisplayValue(float displayValue) override {
            if (!std::isfinite(displayValue)) return;
            setValue(pitchEnvDecayMsToTravel(displayValue));
        }
        std::string getDisplayValueString() override {
            return string::f("%.2f", getDisplayValue());
        }
    };

    // MOD DECAY curve (5 / 80 / 500 ms), same formula as PITCH ENV DECAY.
    static double modDecayU() {
        return (MOD_DECAY_MAX_MS - MOD_DECAY_MIN_MS) / (MOD_DECAY_MID_MS - MOD_DECAY_MIN_MS) - 1.0;
    }
    static float modDecayTravelToMs(float x) {
        double u = modDecayU();
        double xc = std::isfinite(x) ? std::min(std::max((double)x, 0.0), 1.0) : 0.0;
        return (float)(MOD_DECAY_MIN_MS + (MOD_DECAY_MAX_MS - MOD_DECAY_MIN_MS)
                       * (std::pow(u, 2.0 * xc) - 1.0) / (u * u - 1.0));
    }
    static float modDecayMsToTravel(double ms) {
        double u = modDecayU();
        if (!std::isfinite(ms)) ms = MOD_DECAY_DEFAULT_MS;
        double m = std::min(std::max(ms, MOD_DECAY_MIN_MS), MOD_DECAY_MAX_MS);
        double x = std::log(1.0 + (m - MOD_DECAY_MIN_MS) * (u * u - 1.0) / (MOD_DECAY_MAX_MS - MOD_DECAY_MIN_MS))
                   / (2.0 * std::log(u));
        return (float)std::min(std::max(x, 0.0), 1.0);
    }

    struct ModDecayQuantity : ParamQuantity {
        float getDisplayValue() override {
            return modDecayTravelToMs(getValue());
        }
        void setDisplayValue(float displayValue) override {
            if (!std::isfinite(displayValue)) return;
            setValue(modDecayMsToTravel(displayValue));
        }
        std::string getDisplayValueString() override {
            return string::f("%.2f", getDisplayValue());
        }
    };

    // ========================================================================
    // Constructor
    // ========================================================================

    theKICK() {
        config(PARAMS_LEN, INPUTS_LEN, OUTPUTS_LEN, LIGHTS_LEN);

        configParam(PITCH_PARAM, 20.f, 200.f, 47.f, "Freq", " Hz");
        // Attenuverter -1..1 of 10 V env (1 V/Oct).
        // MetaModule: adding a module or resetting it writes the defaultValue of every knob after
        // onReset(), so the defaultValue is the new-module starting value here (VCV: 0, with the
        // starting value written separately).
        configParam(SWEEP_PARAM, -1.f, 1.f, PITCH_ENV_AMT_DEFAULT, "Freq Amt", "%", 0.f, 100.f);
        params[SWEEP_PARAM].setValue(PITCH_ENV_AMT_DEFAULT);
        configParam<PitchEnvDecayQuantity>(BEND_PARAM, 0.f, 1.f,
                    pitchEnvDecayMsToTravel(PITCH_ENV_DECAY_DEFAULT_MS), "F. Decay", " ms");
        configParam(DECAY_PARAM, 10.f, 1000.f, 136.f, "Decay", " ms");
        configParam(FOLD_PARAM, 0.f, 10.f, 0.3f, "Fold");
        configParam(SAMPLE_PARAM, 0.f, 10.f, 0.f, "Mod Amt");
        configParam(FB_PARAM, 0.f, 1.f, 0.f, "Feedback");
        configParam(TONE_PARAM, 0.f, 10.f, 10.f, "LPF");
        configSwitch(MODE_PARAM, 0.f, 3.f, 0.f, "Mod Mode", {"PM", "RM", "EXP FM", "SYNC"});
        configParam(RATIO_PARAM, RATIO_LOG2_MIN, RATIO_LOG2_MAX, 0.f, "Ratio", "x", 2.f);
        configParam<ModDecayQuantity>(MOD_DECAY_PARAM, 0.f, 1.f,
                    modDecayMsToTravel(MOD_DECAY_DEFAULT_MS), "M. Decay", " ms");

        configInput(TRIGGER_INPUT, "Trigger");
        configInput(PITCH_CV_INPUT, "Freq CV (V/Oct)");
        configInput(SWEEP_CV_INPUT, "Freq Amt CV");
        configInput(BEND_CV_INPUT, "F. Decay CV");
        configInput(DECAY_CV_INPUT, "Decay CV");
        configInput(FOLD_CV_INPUT, "Fold CV");
        configInput(FB_CV_INPUT, "Feedback CV");
        configInput(TONE_CV_INPUT, "LPF CV");
        configInput(SAMPLE_CV_INPUT, "Mod Amt CV");
        configInput(ACCENT_INPUT, "Accent");
        configInput(RATIO_CV_INPUT, "Ratio CV (1V/Oct)");
        configInput(MOD_DECAY_CV_INPUT, "M. Decay CV");

        configOutput(OUT_OUTPUT, "Kick Output");
        configOutput(PITCH_ENV_OUTPUT, "Pitch envelope (F. Decay, 0-10 V)");
        configOutput(MOD_ENV_OUTPUT, "Mod envelope (M. Decay, 0-10 V)");
        configOutput(AMP_ENV_OUTPUT, "Amp envelope (Decay, 0-10 V)");
        configOutput(DUCK_OUTPUT, "Duck (10 V - amp envelope)");

        configLight(MODE_LIGHT_RED, "Mode Red");
        configLight(MODE_LIGHT_GREEN, "Mode Green");
        configLight(MODE_LIGHT_BLUE, "Mode Blue");

        previewThread.start();
    }

    // ========================================================================
    // Oversampling setup
    // ========================================================================

    void onSampleRateChange() override {
        engine.resetOversampling();
        scopeBinSamples = 0;
    }

    // Called with the audio paused (new module / empty state).
    void onReset() override {
        pendingVersion.store(0);
        params[SWEEP_PARAM].setValue(PITCH_ENV_AMT_DEFAULT);
        engine.resetVoice();
        modeValue = 0;
        params[MODE_PARAM].setValue(0.f);   // no panel control, so nothing else resets it here
        wavePoints = WAVE_POINTS_DEFAULT;
        clearSample();
        snapSmoothing = true;
        engine.resetOversampling();
    }

    // ========================================================================
    // Sample loading (GUI side)
    // ========================================================================

    void loadSampleFromFile() {
        async_open_file("", "wav,WAV", "Load Modulation OSC", [this](char* path) {
            if (!path) return;
            std::string p = path;
            free(path);
            const char* error = nullptr;
            if (loadSampleTable(p, error)) {
                MetaModule::Patch::mark_patch_modified();
            } else {
                MetaModule::Gui::notify_user(error, 3000);
            }
        });
    }

    // First channel of the whole WAV at its own rate. On failure the current source stays.
    bool loadSampleTable(const std::string& path, const char*& error) {
        error = "theKICK: could not read the WAV file";
        drwav wav;
        if (!drwav_init_file(&wav, path.c_str(), NULL)) return false;
        const uint64_t frames = wav.totalPCMFrameCount;
        const unsigned channels = wav.channels;
        const float rate = (float)wav.sampleRate;
        constexpr unsigned CHUNK = 4096;   // samples
        if (frames < 2 || channels == 0 || channels > CHUNK || !(rate > 0.f)) {
            drwav_uninit(&wav);
            return false;
        }
        if (frames > MAX_SOURCE_FRAMES) {
            drwav_uninit(&wav);
            error = "theKICK: the WAV file is too long";
            return false;
        }
        bool ok = false;
        try {
            std::vector<float> source;
            source.reserve((size_t)frames);
            std::vector<float> chunk(CHUNK);
            const unsigned chunkFrames = CHUNK / channels;
            while (source.size() < (size_t)frames) {
                const drwav_uint64 want = std::min<uint64_t>(chunkFrames, frames - source.size());
                const drwav_uint64 got = drwav_read_pcm_frames_f32(&wav, want, chunk.data());
                if (got == 0) break;
                for (drwav_uint64 i = 0; i < got; i++) source.push_back(chunk[(size_t)i * channels]);
            }
            if (source.size() >= 2) ok = installSource(std::move(source), system::getFilename(path), rate);
        } catch (std::bad_alloc&) {
            error = "theKICK: not enough memory for the WAV file";
            ok = false;
        }
        drwav_uninit(&wav);
        if (ok) {
            samplePath = path;
            sourceIsOldTable = false;
        }
        return ok;
    }

    // theKICK AU tk_table_from_source (HONKI WavetableLibrary.loadFrames), copied verbatim:
    //   - windows of frameSize samples when count is an integer multiple of it (>= 1 window),
    //     at most 31 windows (evenly spaced, first and last kept); otherwise the whole file is
    //     one window,
    //   - each window linearly resampled to TABLE_SIZE points (identity when equal),
    //   - global peak normalization over all windows (> 0.0001 only),
    //   - the table is the first window (theKICK has no POSITION).
    // Returns false when count < 2 (no table).
    static bool tableFromSource(const float* samples, int count, int frameSize, float* outTable) {
        if (!samples || !outTable || count < 2) return false;
        const int win = sanitizeWavePoints(frameSize);   // window length
        const int outSize = TABLE_SIZE;                  // fixed table length
        // HONKI: 32 frames including the prepended sine -> at most 31 file windows.
        const int maxFrames = 31;

        // --- which windows (start indices) ---
        std::vector<int> starts;
        if (count >= win && count % win == 0) {
            const int total = count / win;
            if (total <= maxFrames) {
                for (int f = 0; f < total; f++) starts.push_back(f * win);
            } else {
                // evenly spaced total -> maxFrames, first and last kept
                for (int f = 0; f < maxFrames; f++) {
                    int src = (int)std::llround((double)f * (double)(total - 1) / (double)(maxFrames - 1));
                    src = std::min(std::max(src, 0), total - 1);
                    starts.push_back(src * win);
                }
            }
        } else {
            starts.push_back(0);
        }
        // whole file as one window
        const int winLen = (starts.size() == 1 && starts[0] == 0 && count % win != 0) ? count : win;

        // --- each window linearly resampled to outSize points ---
        std::vector<float> out(starts.size() * (size_t)outSize, 0.f);
        for (size_t f = 0; f < starts.size(); f++) {
            const int s = starts[f];
            const int avail = std::min(winLen, count - s);
            if (avail <= 1) continue;
            float* dst = out.data() + f * (size_t)outSize;
            if (avail == outSize) {
                // identity: frame size 2048 copies the samples bit for bit
                for (int i = 0; i < outSize; i++) dst[i] = samples[s + i];
                continue;
            }
            const float last = (float)(avail - 1);
            for (int i = 0; i < outSize; i++) {
                const float pos = (float)i * last / (float)(outSize - 1);
                const int i0 = (int)pos;
                const int i1 = std::min(i0 + 1, avail - 1);
                const float frac = pos - (float)i0;
                dst[i] = samples[s + i0] * (1.f - frac) + samples[s + i1] * frac;
            }
        }

        // --- global peak normalization (all windows, not per window) ---
        float peak = 0.f;
        for (float v : out) peak = std::max(peak, std::fabs(v));
        if (peak > 0.0001f) {
            for (float& v : out) v /= peak;
        }

        // theKICK has no POSITION: the table is the first window (HONKI frame 1, after the sine).
        std::memcpy(outTable, out.data(), sizeof(float) * (size_t)outSize);
        return true;
    }

    // Build the table, normalize the source and hand it to the audio thread. The source is
    // normalized in place (VCV keeps an unnormalized copy only for its patch storage file).
    bool installSource(std::vector<float> source, const std::string& name, float rate) {
        if (source.size() < 2 || source.size() > (size_t)INT32_MAX) return false;
        for (float& v : source) if (!std::isfinite(v)) v = 0.f;
        std::vector<float> table(TABLE_SIZE);
        if (!tableFromSource(source.data(), (int)source.size(), wavePoints, table.data())) return false;
        theKICKEngine::normalizeSource(source);
        auto next = std::make_unique<theKICKSource>();
        next->samples = std::move(source);
        next->rate = (rate > 0.f && std::isfinite(rate)) ? rate : DEFAULT_SOURCE_RATE;
        std::string newName = name;
        const float newRate = next->rate;
        publishSource(std::move(next));   // last step that can fail for lack of memory
        std::memcpy(sampleTable, table.data(), sizeof(sampleTable));
        sourceRate = newRate;
        sampleName = std::move(newName);
        hasSample = true;
        return true;
    }

    void clearSample() {
        hasSample = false;
        sampleName.clear();
        samplePath.clear();
        sourceIsOldTable = false;
        sourceRate = DEFAULT_SOURCE_RATE;
        for (int i = 0; i < TABLE_SIZE; i++) sampleTable[i] = 0.f;
        publishSource(std::make_unique<theKICKSource>());
    }

    void publishSource(std::unique_ptr<theKICKSource> next) {
        if (modSource) retiredSources.reserve(retiredSources.size() + 1);
        next->gen = ++sourceGen;
        publishedSource.store(next.get(), std::memory_order_release);
        preview.wantedGen.store(sourceGen, std::memory_order_release);
        if (modSource) retiredSources.push_back(std::move(modSource));
        modSource = std::move(next);
        collectSources();
    }

    // Free replaced sources that neither the audio thread nor the preview can still read.
    void collectSources() {
        if (retiredSources.empty()) return;
        const int reached = std::min(audioGen.load(std::memory_order_acquire),
                                     preview.reachedGen.load(std::memory_order_acquire));
        retiredSources.erase(
            std::remove_if(retiredSources.begin(), retiredSources.end(),
                           [reached](const std::unique_ptr<theKICKSource>& s) { return s->gen < reached; }),
            retiredSources.end());
    }

    // Audio thread: switch to the newest source, then report its generation.
    void pickUpSource() {
        const theKICKSource* s = publishedSource.load(std::memory_order_acquire);
        if (s == audioSource || !s) return;
        audioSource = s;
        if (s->samples.size() >= 2) {
            engine.src = s->samples.data();
            engine.srcCount = (int)s->samples.size();
            engine.srcRate = s->rate;
        } else {
            engine.src = nullptr;
            engine.srcCount = 0;
            engine.srcRate = DEFAULT_SOURCE_RATE;
        }
        audioGen.store(s->gen, std::memory_order_release);
    }

    // ========================================================================
    // Conversion of old patches (formulas of the VCV module's fromJson)
    // ========================================================================

    // Raw knob values as stored by the old version.
    struct OldValues {
        double pitch = 47.0;
        double sweep = 260.0;
        double bend = 0.88;
        double modDecay = MOD_DECAY_DEFAULT_MS;
        bool hasSweep = true;
        bool hasBend = true;
        bool hasModDecay = true;
    };

    void convertOldParams(int version, const OldValues& old) {
        // < v7: AM removed; old AM patches play as RM.
        if (version < 7 && (int)std::round(params[MODE_PARAM].getValue()) == 2) {
            modeValue = 1;
            params[MODE_PARAM].setValue(1.f);
        }
        // PITCH ENV DECAY of the old patch in ms, -1 = not in the patch.
        double oldPitchEnvMs = -1.0;
        if (version < 2) {
            if (old.hasBend) {
                const float b = std::isfinite(old.bend) ? clamp((float)old.bend, 0.5f, 4.f) : 0.88f;
                oldPitchEnvMs = 15.0 / (double)b;
            }
        } else if (version < 6 && old.hasBend) {
            oldPitchEnvMs = pitchEnvDecayV5TravelToMs(old.bend);
        }
        if (oldPitchEnvMs >= 0.0) {
            params[BEND_PARAM].setValue(pitchEnvDecayMsToTravel(oldPitchEnvMs));
        }
        if (version < 3 && old.hasSweep) {
            params[SWEEP_PARAM].setValue(pitchEnvAmtFromLegacyHz(old.sweep, old.pitch));
        }
        if (version < 4) {
            // The modulation envelope followed the pitch envelope; RATIO did not exist (1x).
            double ms = (oldPitchEnvMs >= 0.0) ? oldPitchEnvMs
                                               : (double)pitchEnvDecayTravelToMs(params[BEND_PARAM].getValue());
            if (!std::isfinite(ms)) ms = MOD_DECAY_DEFAULT_MS;
            ms = std::min(std::max(ms, MOD_DECAY_V5_MIN_MS), MOD_DECAY_V5_MAX_MS);
            params[MOD_DECAY_PARAM].setValue(modDecayMsToTravel(ms));
            params[RATIO_PARAM].setValue(0.f);
        } else if (version < 6) {
            if (old.hasModDecay) {
                double ms = std::isfinite(old.modDecay) ? old.modDecay : MOD_DECAY_DEFAULT_MS;
                ms = std::min(std::max(ms, MOD_DECAY_V5_MIN_MS), MOD_DECAY_V5_MAX_MS);
                params[MOD_DECAY_PARAM].setValue(modDecayMsToTravel(ms));
            }
        } else if (version == 6) {
            const double ms = pitchEnvDecayTravelToMs(params[MOD_DECAY_PARAM].getValue());
            params[MOD_DECAY_PARAM].setValue(modDecayMsToTravel(ms));
        }
        snapSmoothing = true;
    }

    // MetaModule patch files hold each knob as 0..1 of its range, apart from the module state, and
    // the firmware applies them after dataFromJson() to the range of the current version. So an
    // old value arrives scaled to the new range; undo that with the old range, then convert.
    // Called once, before the first processed sample after loading. No allocation.
    void convertPending() {
        const int version = pendingVersion.load(std::memory_order_relaxed);
        if (version <= 0) return;
        OldValues old;
        old.pitch = params[PITCH_PARAM].getValue();                      // 20..200 in all versions
        const double sweep01 = (params[SWEEP_PARAM].getValue() + 1.0) * 0.5;
        old.sweep = 500.0 * sweep01;                                     // v1, v2: 0..500 Hz
        const double bend01 = params[BEND_PARAM].getValue();
        old.bend = (version < 2) ? 0.5 + 3.5 * bend01 : bend01;          // v1: 0.5..4
        old.modDecay = MOD_DECAY_V5_MIN_MS                               // v4, v5: 5..2000 ms
            + (MOD_DECAY_V5_MAX_MS - MOD_DECAY_V5_MIN_MS) * (double)params[MOD_DECAY_PARAM].getValue();
        convertOldParams(version, old);
        pendingVersion.store(0, std::memory_order_relaxed);
    }

    // Preset files carry the raw knob values and are read after dataFromJson(): convert from them.
    void paramsFromJson(json_t* rootJ) override {
        Module::paramsFromJson(rootJ);
        const int version = pendingVersion.exchange(0);
        if (version <= 0 || !rootJ || !json_is_array(rootJ)) return;
        OldValues old;
        old.hasSweep = old.hasBend = old.hasModDecay = false;
        size_t i;
        json_t* paramJ;
        json_array_foreach(rootJ, i, paramJ) {
            json_t* idJ = json_object_get(paramJ, "id");
            json_t* valueJ = json_object_get(paramJ, "value");
            if (!valueJ) continue;
            const size_t paramId = idJ ? (size_t)json_integer_value(idJ) : i;
            const double v = json_number_value(valueJ);
            if (paramId == (size_t)PITCH_PARAM) old.pitch = v;
            else if (paramId == (size_t)SWEEP_PARAM) { old.sweep = v; old.hasSweep = true; }
            else if (paramId == (size_t)BEND_PARAM) { old.bend = v; old.hasBend = true; }
            else if (paramId == (size_t)MOD_DECAY_PARAM) { old.modDecay = v; old.hasModDecay = true; }
        }
        convertOldParams(version, old);
    }

    // ========================================================================
    // Main process
    // ========================================================================

    void process(const ProcessArgs& args) override {
        // Knob values of an old patch (once after loading)
        convertPending();

        // Newest modulation source from the GUI side
        pickUpSource();

        // Per-sample knob smoothing (AU tk_kick_render): current = target + coeff * (current - target)
        if (smoothRate != args.sampleRate) {
            smoothRate = args.sampleRate;
            smoothCoeff = std::exp(-1.f / (SMOOTH_MS * 0.001f * args.sampleRate));
        }
        for (int id : SMOOTH_IDS) {
            const float t = params[id].getValue();
            if (snapSmoothing || !std::isfinite(smoothed[id])) smoothed[id] = t;
            else smoothed[id] = t + smoothCoeff * (smoothed[id] - t);
        }
        snapSmoothing = false;

        // Read parameters (smoothed knob values; CV is added below, unsmoothed)
        float pitch = smoothed[PITCH_PARAM];
        float sweep = smoothed[SWEEP_PARAM];
        float pitchEnvDecayTravel = smoothed[BEND_PARAM];  // knob travel 0..1
        float decayMs = smoothed[DECAY_PARAM];
        float fold = smoothed[FOLD_PARAM];
        float sampleMix = smoothed[SAMPLE_PARAM];
        float fb = smoothed[FB_PARAM];
        float toneKnob = smoothed[TONE_PARAM];
        float ratioLog2 = smoothed[RATIO_PARAM];
        float modDecayTravel = smoothed[MOD_DECAY_PARAM];  // knob travel 0..1

        // RATIO CV: added in the log2 domain (1V/Oct), clamped to 0.25x..16x
        if (inputs[RATIO_CV_INPUT].isConnected()) {
            float cv = inputs[RATIO_CV_INPUT].getVoltage();
            ratioLog2 += cv;
        }
        if (!std::isfinite(ratioLog2)) ratioLog2 = 0.f;
        ratioLog2 = clamp(ratioLog2, RATIO_LOG2_MIN, RATIO_LOG2_MAX);
        // exp2 only while RATIO moves (AU)
        if (!(ratioLog2 == cachedRatioLog2)) {
            cachedRatioLog2 = ratioLog2;
            cachedRatio = std::exp2(ratioLog2);
        }
        float ratio = cachedRatio;

        // MOD DECAY CV: acts on knob travel, +1V = +0.1 travel (positive = longer), clamped to 0..1
        if (inputs[MOD_DECAY_CV_INPUT].isConnected()) {
            float cv = inputs[MOD_DECAY_CV_INPUT].getVoltage();
            modDecayTravel += cv * MOD_DECAY_CV_TRAVEL_PER_V;
        }
        if (!std::isfinite(modDecayTravel)) modDecayTravel = 0.f;
        modDecayTravel = clamp(modDecayTravel, 0.f, 1.f);
        if (modDecayTravel != cachedModDecayTravel) {
            cachedModDecayTravel = modDecayTravel;
            cachedModDecayMs = modDecayTravelToMs(modDecayTravel);
        }
        float modDecayMs = cachedModDecayMs;

        // MODE: parameter (set from the context menu), mirrored in modeValue
        modeValue = clamp((int)std::round(params[MODE_PARAM].getValue()), 0, 3);

        // Apply CV modulation
        if (inputs[PITCH_CV_INPUT].isConnected()) {
            float cv = inputs[PITCH_CV_INPUT].getVoltage();
            // MetaModule: pow only when the CV changes
            if (!(cv == cachedPitchCv)) {
                cachedPitchCv = cv;
                cachedPitchCvMult = std::pow(2.f, cv);
            }
            pitch *= cachedPitchCvMult;
        }

        if (inputs[SWEEP_CV_INPUT].isConnected()) {
            float cv = inputs[SWEEP_CV_INPUT].getVoltage();
            sweep += cv * PITCH_ENV_AMT_CV_PER_V;
        }
        // Pitch Env Amt: attenuverter, knob + CV clamped to -1..1
        if (!std::isfinite(sweep)) sweep = 0.f;
        sweep = clamp(sweep, -1.f, 1.f);

        // PITCH ENV DECAY CV: acts on knob travel, +1V = +0.1 travel (positive = longer), clamped to 0..1
        if (inputs[BEND_CV_INPUT].isConnected()) {
            float cv = inputs[BEND_CV_INPUT].getVoltage();
            pitchEnvDecayTravel += cv * PITCH_ENV_DECAY_CV_TRAVEL_PER_V;
        }
        if (!std::isfinite(pitchEnvDecayTravel)) pitchEnvDecayTravel = 0.f;
        pitchEnvDecayTravel = clamp(pitchEnvDecayTravel, 0.f, 1.f);
        if (pitchEnvDecayTravel != cachedPitchEnvDecayTravel) {
            cachedPitchEnvDecayTravel = pitchEnvDecayTravel;
            cachedPitchEnvDecayMs = pitchEnvDecayTravelToMs(pitchEnvDecayTravel);
        }

        if (inputs[DECAY_CV_INPUT].isConnected()) {
            float cv = inputs[DECAY_CV_INPUT].getVoltage();
            decayMs += cv * 100.f;
            decayMs = clamp(decayMs, 10.f, 2000.f);
        }

        if (inputs[FOLD_CV_INPUT].isConnected()) {
            float cv = inputs[FOLD_CV_INPUT].getVoltage();
            fold += cv;
            fold = clamp(fold, 0.f, 10.f);
        }

        if (inputs[SAMPLE_CV_INPUT].isConnected()) {
            float cv = inputs[SAMPLE_CV_INPUT].getVoltage();
            sampleMix += cv;
            sampleMix = clamp(sampleMix, 0.f, 10.f);
        }

        if (inputs[FB_CV_INPUT].isConnected()) {
            float cv = inputs[FB_CV_INPUT].getVoltage();
            fb += cv * 0.1f;
            fb = clamp(fb, 0.f, 1.f);
        }

        if (inputs[TONE_CV_INPUT].isConnected()) {
            float cv = inputs[TONE_CV_INPUT].getVoltage();
            toneKnob += cv;
            toneKnob = clamp(toneKnob, 0.f, 10.f);
        }

        // Tone knob to frequency: 0=40Hz, 10=20kHz (logarithmic). Recomputed only on change (AU).
        if (!(toneKnob == cachedToneKnob)) {
            cachedToneKnob = toneKnob;
            cachedToneCutoff = 40.f * std::pow(500.f, toneKnob / 10.f);
        }
        float toneCutoff = cachedToneCutoff;

        // The MODE lights have no widget in the 2.9.0 layout, so they are not written here.

        // Trigger detection
        if (triggerDetect.process(inputs[TRIGGER_INPUT].getVoltage(), 0.1f, 2.f)) {
            const bool accentConnected = inputs[ACCENT_INPUT].isConnected();
            engine.trigger(accentConnected, accentConnected ? inputs[ACCENT_INPUT].getVoltage() : 0.f);
            startScope(args.sampleRate);
        }

        // Build process state
        ProcessState state;
        state.pitch = pitch;
        state.sweep = sweep;
        state.pitchTauSec = cachedPitchEnvDecayMs * 0.001f;
        state.decayMs = decayMs;
        state.fold = fold;
        state.sampleFm = sampleMix;
        state.fb = fb;
        state.toneCutoff = toneCutoff;
        state.ratio = ratio;
        state.modDecayMs = modDecayMs;
        state.mode = modeValue;

        // Process with oversampling (engine), accent volume and ±10V clip
        const int os = oversampleRate.load(std::memory_order_relaxed);
        if (os != engine.oversampleRate) {
            engine.oversampleRate = os;
            engine.resetOversampling();
        }
        const float out = engine.process(state, args.sampleTime);
        outputs[OUT_OUTPUT].setVoltage(out);

        // Envelope outputs (engine state of this sample, shape x 10 V; mono like OUT)
        outputs[PITCH_ENV_OUTPUT].setVoltage(10.f * engine.envPitchOut);
        outputs[MOD_ENV_OUTPUT].setVoltage(10.f * engine.envModOut);
        outputs[AMP_ENV_OUTPUT].setVoltage(10.f * engine.envAmpOut);
        outputs[DUCK_OUTPUT].setVoltage(10.f - 10.f * engine.envAmpOut);

        writeScope(out);
    }

    // Audio thread, at a trigger: column width from the DECAY knob (= the preview length).
    void startScope(float sampleRate) {
        const float seconds = theKICKPreview::lengthSeconds(params[DECAY_PARAM].getValue());
        const int hit = std::max(theKICKPreview::COLUMNS, (int)(seconds * sampleRate));
        const int bin = std::max(1, hit / theKICKPreview::COLUMNS);
        if (bin != scopeBinSamples) {
            // Older columns have another width: start with an empty picture.
            scopeBinSamples = bin;
            scopeBinPos = 0;
            scopeBinLo = scopeBinHi = 0.f;
            scopeCount.store(0, std::memory_order_release);
        }
        scopeHitSamples = hit;
        scopeElapsed = 0;
        scopePlaying.store(true, std::memory_order_relaxed);
    }

    void writeScope(float out) {
        if (scopeBinSamples <= 0) return;   // no trigger yet
        if (out < scopeBinLo) scopeBinLo = out;
        if (out > scopeBinHi) scopeBinHi = out;
        if (++scopeBinPos >= scopeBinSamples) {
            const int n = scopeCount.load(std::memory_order_relaxed);
            const int i = n % SCOPE_BINS;
            scopeLo[i].store(scopeBinLo, std::memory_order_relaxed);
            scopeHi[i].store(scopeBinHi, std::memory_order_relaxed);
            // Wrap in whole ring lengths, always keeping a full window in the count
            scopeCount.store(n + 1 >= SCOPE_BINS * 1024 ? n + 1 - SCOPE_BINS * 1023 : n + 1,
                             std::memory_order_release);
            scopeBinPos = 0;
            scopeBinLo = scopeBinHi = 0.f;
        }
        if (scopeElapsed < scopeHitSamples && ++scopeElapsed >= scopeHitSamples)
            scopePlaying.store(false, std::memory_order_relaxed);
    }

    // ========================================================================
    // Preview request (GUI side)
    // ========================================================================

    // Knob values only (no CV), same conversions as process() takes when no CV is connected.
    ProcessState previewState() {
        ProcessState s;
        s.pitch = params[PITCH_PARAM].getValue();
        float sweep = params[SWEEP_PARAM].getValue();
        if (!std::isfinite(sweep)) sweep = 0.f;
        s.sweep = clamp(sweep, -1.f, 1.f);
        float pitchEnvDecayTravel = params[BEND_PARAM].getValue();
        if (!std::isfinite(pitchEnvDecayTravel)) pitchEnvDecayTravel = 0.f;
        s.pitchTauSec = pitchEnvDecayTravelToMs(clamp(pitchEnvDecayTravel, 0.f, 1.f)) * 0.001f;
        s.decayMs = params[DECAY_PARAM].getValue();
        s.fold = params[FOLD_PARAM].getValue();
        s.sampleFm = params[SAMPLE_PARAM].getValue();
        s.fb = params[FB_PARAM].getValue();
        s.toneCutoff = 40.f * std::pow(500.f, params[TONE_PARAM].getValue() / 10.f);
        float ratioLog2 = params[RATIO_PARAM].getValue();
        if (!std::isfinite(ratioLog2)) ratioLog2 = 0.f;
        s.ratio = std::exp2(clamp(ratioLog2, RATIO_LOG2_MIN, RATIO_LOG2_MAX));
        float modDecayTravel = params[MOD_DECAY_PARAM].getValue();
        if (!std::isfinite(modDecayTravel)) modDecayTravel = 0.f;
        s.modDecayMs = modDecayTravelToMs(clamp(modDecayTravel, 0.f, 1.f));
        s.mode = clamp((int)std::round(params[MODE_PARAM].getValue()), 0, 3);
        return s;
    }

    // ========================================================================
    // JSON serialization
    // ========================================================================

    json_t* dataToJson() override {
        json_t* rootJ = json_object();
        json_object_set_new(rootJ, "modeValue",
            json_integer(clamp((int)std::round(params[MODE_PARAM].getValue()), 0, 3)));
        json_object_set_new(rootJ, "oversampleRate", json_integer(oversampleRate.load()));
        json_object_set_new(rootJ, "wavePoints", json_integer(wavePoints));
        // Saved before the knob values were converted (audio never ran): keep the old version.
        const int pending = pendingVersion.load();
        json_object_set_new(rootJ, "pitchEnvDecayVersion",
            json_integer(pending > 0 ? pending : PITCH_ENV_DECAY_VERSION));

        // Modulation OSC: file path, name, rate and the 2048-point table. No patch storage on the
        // MetaModule: the WAV is read again from its path; the table is the fallback.
        if (hasSample) {
            json_object_set_new(rootJ, "hasSample", json_true());
            if (!samplePath.empty())
                json_object_set_new(rootJ, "samplePath", json_string(samplePath.c_str()));
            if (sourceIsOldTable)
                json_object_set_new(rootJ, "modOscIsTable", json_true());
            json_object_set_new(rootJ, "modOscName", json_string(sampleName.c_str()));
            json_object_set_new(rootJ, "modOscSourceRate", json_real(sourceRate));
            json_t* tableJ = json_array();
            for (int i = 0; i < TABLE_SIZE; i++) {
                json_array_append_new(tableJ, json_real(sampleTable[i]));
            }
            json_object_set_new(rootJ, "sampleTable", tableJ);
        }

        return rootJ;
    }

    static bool hasWavExtension(const std::string& s) {
        if (s.size() < 5) return false;
        std::string e = s.substr(s.size() - 4);
        for (char& c : e) if (c >= 'A' && c <= 'Z') c = (char)(c - 'A' + 'a');
        return e == ".wav";
    }

    // Called with the audio paused.
    void dataFromJson(json_t* rootJ) override {
        json_t* modeJ = json_object_get(rootJ, "modeValue");
        if (modeJ) {
            modeValue = clamp((int)json_integer_value(modeJ), 0, 3);
            params[MODE_PARAM].setValue((float)modeValue);
        }

        json_t* osJ = json_object_get(rootJ, "oversampleRate");
        if (osJ) {
            const int os = (int)json_integer_value(osJ);
            oversampleRate = (os == 1) ? 1 : 2;
        }

        // Points: missing or invalid (incl. the old 0 = whole file) = 2048
        json_t* wpJ = json_object_get(rootJ, "wavePoints");
        wavePoints = sanitizeWavePoints(wpJ ? (int)json_integer_value(wpJ) : WAVE_POINTS_DEFAULT);

        // Key missing = version 1 = MetaModule 2.6.1 and older.
        json_t* verJ = json_object_get(rootJ, "pitchEnvDecayVersion");
        const int version = verJ ? std::max(1, (int)json_integer_value(verJ)) : 1;
        pendingVersion.store(version < PITCH_ENV_DECAY_VERSION ? version : 0);
        snapSmoothing = true;

        json_t* rateJ = json_object_get(rootJ, "modOscSourceRate");
        float rate = rateJ ? (float)json_number_value(rateJ) : DEFAULT_SOURCE_RATE;
        if (!(rate > 0.f) || !std::isfinite(rate)) rate = DEFAULT_SOURCE_RATE;

        clearSample();
        if (json_is_true(json_object_get(rootJ, "hasSample"))) {
            std::vector<float> source;
            json_t* tableJ = json_object_get(rootJ, "sampleTable");
            if (tableJ && json_is_array(tableJ)) {
                const size_t len = json_array_size(tableJ);
                source.resize(len);
                for (size_t i = 0; i < len; i++) {
                    float v = (float)json_number_value(json_array_get(tableJ, i));
                    source[i] = std::isfinite(v) ? v : 0.f;
                }
            }
            json_t* nameJ = json_object_get(rootJ, "modOscName");
            json_t* pathJ = json_object_get(rootJ, "samplePath");
            const std::string path = (pathJ && json_is_string(pathJ)) ? json_string_value(pathJ) : "";
            std::string name;
            if (nameJ && json_is_string(nameJ)) name = json_string_value(nameJ);
            else if (!path.empty()) name = system::getFilename(path);
            if (name.empty()) name = "Modulation OSC";

            // Before version 5 the table (1024 points) becomes the source, resampled to 2048.
            if (version < 5) wavePoints = WAVE_POINTS_DEFAULT;
            const bool keepTable = version >= 5 && source.size() == (size_t)TABLE_SIZE;
            const std::vector<float> savedTable = keepTable ? source : std::vector<float>();
            installSource(std::move(source), name, rate);
            if (hasSample && keepTable) std::memcpy(sampleTable, savedTable.data(), sizeof(sampleTable));

            // Version 7: read the WAV itself again, from its path or, for a patch made in VCV
            // Rack, from a file of that name next to the patch file. Older patches keep the table
            // as the source, as in the VCV module.
            sourceIsOldTable = version < 7 || json_is_true(json_object_get(rootJ, "modOscIsTable"));
            const std::string file = !path.empty() ? path : (hasWavExtension(name) ? name : "");
            if (!sourceIsOldTable && !file.empty()) {
                const std::string dir = MetaModule::Patch::get_dir();
                const std::string direct = MetaModule::Filesystem::translate_path_to_local(file, dir);
                const std::string beside = MetaModule::Filesystem::translate_path_to_local(
                    system::getFilename(file), dir);
                const char* error = nullptr;
                if (!loadSampleTable(direct, error) && (beside == direct || !loadSampleTable(beside, error))) {
                    samplePath = path;   // saving again does not lose the path
                    MetaModule::Gui::notify_user("theKICK: WAV not found, using a short part of it", 3000);
                }
            }
        }

        engine.resetOversampling();
    }

    // Last member: destroyed before everything work() uses.
    MetaModule::AsyncThread previewThread{this, [this]() { preview.work(); }};
};

// ============================================================================
// Waveform display
// ============================================================================
// At rest: the whole hit from the knob values (offline preview), normalized to its peak.
// While a hit plays: the signal actually sent to OUT (CV and ACCENT included).
// Text in the bands shows the mode and the loaded WAV; both are changed in the module menu
// (the VCV dropdowns and ZOOM bar need a mouse). Everything stays inside the box.

struct theKICKWaveformDisplay : TransparentWidget {
    theKICK* module = nullptr;

    // Inner layout (px), as in the VCV module.
    static constexpr float pad = 4.f;
    static constexpr float topBand = 12.f;
    static constexpr float labelBand = 12.f;
    static constexpr float labelFontSize = 8.f;
    static constexpr float minLabelSpacing = 40.f;
    static constexpr float labelEdgeSkip = 15.f;
    static constexpr float textPad = 3.f;
    static constexpr float fillOpacity = 0.35f;
    // Text cannot be measured or clipped on the MetaModule, so names are cut by length.
    static constexpr int NAME_CHARS = 18;

    NVGcolor bgColor = nvgRGB(20, 20, 20);
    NVGcolor borderColor = nvgRGB(100, 100, 100);
    NVGcolor gridColor = nvgRGBA(255, 255, 255, 20);
    NVGcolor centerColor = nvgRGBA(255, 255, 255, 40);
    NVGcolor labelColor = nvgRGB(160, 160, 160);
    NVGcolor previewColor = nvgRGB(255, 200, 0);
    NVGcolor menuTextColor = nvgRGB(220, 220, 220);

    // Last request key (knob values, oversampling, source, accent connection).
    static constexpr int KEY_PARAMS = 11;
    float lastValues[KEY_PARAMS] = {};
    int lastOversample = 0;
    int lastSourceGen = -1;
    bool lastAccent = false;
    bool haveKey = false;

    theKICKWaveformDisplay(Vec pos, Vec size, theKICK* m) {
        box.pos = pos;
        box.size = size;
        module = m;
    }

    void step() override {
        if (module) {
            module->collectSources();
            maybeRequest();
        }
        TransparentWidget::step();
    }

    // Re-render when any knob, the oversampling setting, the source or the ACCENT connection
    // changed.
    void maybeRequest() {
        if (module->pendingVersion.load(std::memory_order_relaxed) > 0) return;
        static const int ids[KEY_PARAMS] = {
            theKICK::PITCH_PARAM, theKICK::SWEEP_PARAM, theKICK::BEND_PARAM, theKICK::DECAY_PARAM,
            theKICK::FOLD_PARAM, theKICK::SAMPLE_PARAM, theKICK::FB_PARAM, theKICK::TONE_PARAM,
            theKICK::MODE_PARAM, theKICK::RATIO_PARAM, theKICK::MOD_DECAY_PARAM};
        float values[KEY_PARAMS];
        for (int i = 0; i < KEY_PARAMS; i++) values[i] = module->params[ids[i]].getValue();
        const int os = module->oversampleRate.load(std::memory_order_relaxed);
        const bool accent = module->inputs[theKICK::ACCENT_INPUT].isConnected();

        bool same = haveKey && os == lastOversample && module->sourceGen == lastSourceGen && accent == lastAccent;
        for (int i = 0; same && i < KEY_PARAMS; i++) same = (values[i] == lastValues[i]);
        if (same) return;

        for (int i = 0; i < KEY_PARAMS; i++) lastValues[i] = values[i];
        lastOversample = os;
        lastSourceGen = module->sourceGen;
        lastAccent = accent;
        haveKey = true;

        theKICKPreview::Request r;
        r.state = module->previewState();
        r.oversampleRate = os;
        r.accentConnected = accent;
        r.source = module->modSource.get();
        r.sourceGen = module->sourceGen;
        module->preview.request(r);
    }

    // 1-2-5 step (ms) so labels are at least minSpacing apart.
    static double gridStep(double lengthMs, float width, float minSpacing) {
        const double maxLines = std::max(1.0, (double)(width / minSpacing));
        const double raw = lengthMs / maxLines;
        const double mag = std::pow(10.0, std::floor(std::log10(raw)));
        const double ms[4] = {1.0, 2.0, 5.0, 10.0};
        for (double m : ms) if (m * mag >= raw) return m * mag;
        return 10.0 * mag;
    }

    static std::string timeLabel(double t, double step) {
        if (t == 0.0) return "0";
        if (step >= 1000.0) return string::f("%.0f s", t / 1000.0);
        if (step >= 100.0 && t >= 1000.0) return string::f("%.1f s", t / 1000.0);
        if (step < 1.0) return string::f("%.1f ms", t);
        return string::f("%.0f ms", t);
    }

    // Middle truncation with "..." (does not cut inside a UTF-8 character).
    static std::string shortName(const std::string& s) {
        if ((int)s.size() <= NAME_CHARS) return s;
        auto continuation = [&](size_t i) { return i < s.size() && ((unsigned char)s[i] & 0xC0) == 0x80; };
        size_t head = (NAME_CHARS - 3 + 1) / 2;
        size_t tail = s.size() - (NAME_CHARS - 3) / 2;
        while (head > 0 && continuation(head)) head--;
        while (continuation(tail)) tail++;
        return s.substr(0, head) + "..." + s.substr(tail);
    }

    void draw(const DrawArgs& args) override {
        nvgBeginPath(args.vg);
        nvgRect(args.vg, 0, 0, box.size.x, box.size.y);
        nvgFillColor(args.vg, bgColor);
        nvgFill(args.vg);

        if (module) drawContent(args);

        // Border inside the box
        nvgBeginPath(args.vg);
        nvgRect(args.vg, 0.5f, 0.5f, box.size.x - 1.f, box.size.y - 1.f);
        nvgStrokeWidth(args.vg, 1.f);
        nvgStrokeColor(args.vg, borderColor);
        nvgStroke(args.vg);
    }

    // Shape through per-column max (left to right) and min (right to left), closed.
    void drawShape(const DrawArgs& args, const float* peaks, float gain, float x0, float width, float mid, float half) {
        const int cols = theKICKPreview::COLUMNS;
        nvgBeginPath(args.vg);
        for (int c = 0; c < cols; c++) {
            const float x = x0 + (float)c / (float)(cols - 1) * width;
            const float y = mid - clamp(peaks[c * 2 + 1] * gain, -1.f, 1.f) * half;
            if (c == 0) nvgMoveTo(args.vg, x, y);
            else nvgLineTo(args.vg, x, y);
        }
        for (int c = cols - 1; c >= 0; c--) {
            const float x = x0 + (float)c / (float)(cols - 1) * width;
            nvgLineTo(args.vg, x, mid - clamp(peaks[c * 2] * gain, -1.f, 1.f) * half);
        }
        nvgClosePath(args.vg);
        nvgFillColor(args.vg, nvgTransRGBAf(previewColor, fillOpacity));
        nvgFill(args.vg);
        nvgStrokeColor(args.vg, previewColor);
        nvgStrokeWidth(args.vg, 1.f);
        nvgStroke(args.vg);
    }

    void drawContent(const DrawArgs& args) {
        static const char* const MODE_NAMES[4] = {
            "PHASE MODULATION", "RING MODULATION", "EXPONENTIAL FM", "HARD SYNC"};
        const float px = pad, py = topBand + 1.f;
        const float pw = box.size.x - 2.f * pad;
        const float ph = box.size.y - py - labelBand - 1.f;

        const theKICKPreview::Result& r = module->preview.latest();

        std::shared_ptr<Font> font = APP->window->loadFont(asset::system("res/fonts/DejaVuSans.ttf"));
        const bool haveFont = font && font->handle >= 0;
        if (haveFont) {
            nvgFontSize(args.vg, labelFontSize);
            nvgFontFaceId(args.vg, font->handle);
            const float y = topBand / 2.f;
            const int mode = clamp((int)std::round(module->params[theKICK::MODE_PARAM].getValue()), 0, 3);
            nvgFillColor(args.vg, menuTextColor);
            nvgTextAlign(args.vg, NVG_ALIGN_LEFT | NVG_ALIGN_MIDDLE);
            nvgText(args.vg, px + textPad, y, MODE_NAMES[mode], NULL);
            const std::string wav = module->hasSample ? shortName(module->sampleName) : std::string("NO MODULATION OSC");
            nvgFillColor(args.vg, module->hasSample ? menuTextColor : labelColor);
            nvgTextAlign(args.vg, NVG_ALIGN_RIGHT | NVG_ALIGN_MIDDLE);
            nvgText(args.vg, px + pw - textPad, y, wav.c_str(), NULL);
        }

        // Time grid + labels
        if (r.valid && r.lengthMs > 0.f) {
            const double visMs = r.lengthMs;
            const double stepMs = gridStep(visMs, pw, minLabelSpacing);
            const float labelY = box.size.y - labelBand / 2.f;
            for (int k = 0; k <= 100; k++) {
                const double t = k * stepMs;
                if (t > visMs + 0.001) break;
                const float x = std::min(std::round(px + (float)(t / visMs) * pw) + 0.5f, px + pw - 0.5f);
                nvgBeginPath(args.vg);
                nvgRect(args.vg, x - 0.5f, py, 1.f, ph);
                nvgFillColor(args.vg, gridColor);
                nvgFill(args.vg);
                if (haveFont && (k == 0 || x < px + pw - labelEdgeSkip)) {
                    nvgTextAlign(args.vg, (k == 0 ? NVG_ALIGN_LEFT : NVG_ALIGN_CENTER) | NVG_ALIGN_MIDDLE);
                    nvgFillColor(args.vg, labelColor);
                    nvgText(args.vg, x, labelY, timeLabel(t, stepMs).c_str(), NULL);
                }
            }
        }

        // Center line
        const float mid = std::round(py + ph / 2.f) + 0.5f;
        nvgBeginPath(args.vg);
        nvgRect(args.vg, px, mid - 0.5f, pw, 1.f);
        nvgFillColor(args.vg, centerColor);
        nvgFill(args.vg);

        if (!r.valid) return;
        const float half = ph / 2.f - 1.f;

        if (r.fullScale > 1e-6f && module->scopePlaying.load(std::memory_order_relaxed)) {
            // Newest columns of the OUT signal, right edge = now
            const int cols = theKICKPreview::COLUMNS;
            const int n = module->scopeCount.load(std::memory_order_acquire);
            for (int c = 0; c < cols; c++) {
                const int i = n - cols + c;
                float lo = 0.f, hi = 0.f;
                if (i >= 0) {
                    lo = module->scopeLo[i % theKICK::SCOPE_BINS].load(std::memory_order_relaxed);
                    hi = module->scopeHi[i % theKICK::SCOPE_BINS].load(std::memory_order_relaxed);
                }
                scopePeaks[c * 2] = std::isfinite(lo) ? lo : 0.f;
                scopePeaks[c * 2 + 1] = std::isfinite(hi) ? hi : 0.f;
            }
            drawShape(args, scopePeaks, 1.f / r.fullScale, px, pw, mid, half);
            return;
        }

        drawShape(args, r.peaks, r.peak > 1e-6f ? 1.f / r.peak : 1.f, px, pw, mid, half);
    }

    float scopePeaks[theKICKPreview::COLUMNS * 2] = {};
};

// ============================================================================
// Widget
// ============================================================================
// Text, zone names, white area and zero dot are on the panel PNG.
// Coordinates = VCV 2.9.0 (16HP).

struct theKICKWidget : ModuleWidget {
    theKICKWidget(theKICK* module) {
        setModule(module);
        setPanel(createPanel(asset::plugin(pluginInstance, "theKICK.png")));
        box.size = Vec(16 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT);

        const float panelW = 16.f * 15.24f;
        const float col3[3] = {25.8f, 81.8f, 137.8f};
        const float col3s[3] = {22.3f, 59.6f, 96.9f};
        const float row1Y = 156.8f;    // MAIN knobs
        const float row2Y = 223.95f;   // MOD knobs
        const float row3Y = 291.1f;    // OUTPUT knobs

        addChild(new theKICKWaveformDisplay(Vec(15.f, 32.f), Vec(panelW - 30.f, 89.1f), module));

        // --- MAIN row ---
        addParam(createParamCentered<RoundLargeBlackKnob>(Vec(col3[0], row1Y), module, theKICK::PITCH_PARAM));
        addParam(createParamCentered<RoundLargeBlackKnob>(Vec(col3[1], row1Y), module, theKICK::SWEEP_PARAM));
        addParam(createParamCentered<RoundLargeBlackKnob>(Vec(col3[2], row1Y), module, theKICK::BEND_PARAM));

        // --- MOD row ---
        addParam(createParamCentered<RoundLargeBlackKnob>(Vec(col3[0], row2Y), module, theKICK::RATIO_PARAM));
        addParam(createParamCentered<RoundLargeBlackKnob>(Vec(col3[1], row2Y), module, theKICK::SAMPLE_PARAM));
        addParam(createParamCentered<RoundLargeBlackKnob>(Vec(col3[2], row2Y), module, theKICK::MOD_DECAY_PARAM));

        // --- OUTPUT row ---
        addParam(createParamCentered<RoundBlackKnob>(Vec(col3s[0], row3Y), module, theKICK::FOLD_PARAM));
        addParam(createParamCentered<RoundBlackKnob>(Vec(col3s[1], row3Y), module, theKICK::FB_PARAM));
        addParam(createParamCentered<RoundBlackKnob>(Vec(col3s[2], row3Y), module, theKICK::TONE_PARAM));
        addParam(createParamCentered<RoundLargeBlackKnob>(Vec(col3[2], row3Y), module, theKICK::DECAY_PARAM));

        // --- CV strip (right): two columns, five rows ---
        const int cvIds[5][2] = {
            {theKICK::PITCH_CV_INPUT, theKICK::SWEEP_CV_INPUT},
            {theKICK::BEND_CV_INPUT, theKICK::RATIO_CV_INPUT},
            {theKICK::SAMPLE_CV_INPUT, theKICK::MOD_DECAY_CV_INPUT},
            {theKICK::FOLD_CV_INPUT, theKICK::FB_CV_INPUT},
            {theKICK::TONE_CV_INPUT, theKICK::DECAY_CV_INPUT}};
        const float cvX[2] = {183.3f, 219.3f};
        for (int r = 0; r < 5; r++) {
            for (int c = 0; c < 2; c++) {
                addInput(createInputCentered<PJ301MPort>(Vec(cvX[c], 147.3f + (float)r * 41.175f), module, cvIds[r][c]));
            }
        }

        // --- I/O in the white area ---
        const float ioY = 362.f;
        addInput(createInputCentered<PJ301MPort>(Vec(15.f, ioY), module, theKICK::TRIGGER_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(50.f, ioY), module, theKICK::ACCENT_INPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(85.f, ioY), module, theKICK::PITCH_ENV_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(120.f, ioY), module, theKICK::MOD_ENV_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(155.f, ioY), module, theKICK::AMP_ENV_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(190.f, ioY), module, theKICK::DUCK_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(225.f, ioY), module, theKICK::OUT_OUTPUT));
    }

    void appendContextMenu(ui::Menu* menu) override {
        theKICK* module = dynamic_cast<theKICK*>(this->module);
        if (!module) return;

        menu->addChild(new MenuSeparator());
        menu->addChild(createMenuLabel("Mode"));
        static const char* const names[4] = {
            "Phase Modulation", "Ring Modulation", "Exponential FM", "Hard Sync"};
        for (int i = 0; i < 4; i++) {
            const bool cur = clamp((int)std::round(module->params[theKICK::MODE_PARAM].getValue()), 0, 3) == i;
            menu->addChild(createMenuItem(names[i], CHECKMARK(cur), [=]() {
                module->params[theKICK::MODE_PARAM].setValue((float)i);
                MetaModule::Patch::mark_patch_modified();
            }));
        }

        menu->addChild(new MenuSeparator());
        menu->addChild(createMenuLabel("Modulation OSC"));
        menu->addChild(createMenuItem("Load Modulation OSC", "", [=]() {
            module->loadSampleFromFile();
        }));
        if (module->hasSample) {
            menu->addChild(createMenuItem("Clear Modulation OSC", "", [=]() {
                module->clearSample();
                MetaModule::Patch::mark_patch_modified();
            }));
        }

        menu->addChild(new MenuSeparator());
        menu->addChild(createMenuLabel("Oversampling"));
        menu->addChild(createMenuItem("2x Oversample", CHECKMARK(module->oversampleRate == 2), [=]() {
            module->oversampleRate = (module->oversampleRate == 2) ? 1 : 2;
            MetaModule::Patch::mark_patch_modified();
        }));
    }
};

Model* modeltheKICK = createModel<theKICK, theKICKWidget>("theKICK");
