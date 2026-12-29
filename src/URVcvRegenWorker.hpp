#pragma once
// =============================================================================
// URVcvRegenWorker.hpp - shared by UniversalRhythm.cpp and UniRhythm.cpp (2026-12-09)
//
// Pattern regeneration and phrase composition off the audio thread, same split as the
// MADZINE AU Bundle "Universal Rhythm" AU:
//   - audio side only stores parameters and bumps a serial
//     (UniversalRhythmAU.mm URHandleParamEvents 348-372, URAUCore.hpp ParamStore 188-221);
//   - every 50 ms a non-audio thread checks the serials and regenerates / recomposes
//     (UniversalRhythmAU.mm generateTimerTick / generateChangedRoles / publishLocked);
//   - the result goes back through a seqlock double buffer (URAUCore.hpp SeqlockChannel /
//     SeqlockReader); the audio side only copies, never locks, never allocates.
// MetaModule: there is no std::thread / std::mutex. Each module instance owns one AsyncThread
// (VcvTickThread below) that calls the module's tick every 50 ms and is stopped in the module
// destructor. The VCV genMutex is the VcvGenLock spin flag below. Everything else is unchanged.
// =============================================================================

#include "URVcvPlayback.hpp"
#include <atomic>
#include "threads/async_thread.hh"
#include <chrono>
#include <cstring>
#include <cstdint>

namespace urvcv {

// ---- seqlock double buffer (copy of AU URAUCore.hpp SeqlockChannel / SeqlockReader) ----
template <typename T>
struct VcvSeqlockChannel {
    T staged[2];
    std::atomic<uint32_t> seq{0};          // odd = write in progress, even = stable, 0 = nothing yet
    std::atomic<uint32_t> stagedIndex{0};
    // writer-only (writers are serialized by the module's genMutex; audio never writes)
    uint32_t writerSeq = 0;
    uint32_t writerLastIndex = 1;

    VcvSeqlockChannel() { std::memset(staged, 0, sizeof(staged)); }

    void publish(const T& s) {
        const uint32_t w = writerLastIndex ^ 1u;
        writerSeq += 1;                                   // odd
        seq.store(writerSeq, std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_release);
        std::memcpy(&staged[w], &s, sizeof(T));
        stagedIndex.store(w, std::memory_order_relaxed);
        writerSeq += 1;                                   // even
        seq.store(writerSeq, std::memory_order_release);
        writerLastIndex = w;
    }
};

template <typename T>
struct VcvSeqlockReader {
    T bufA;
    T bufB;
    T* live = &bufA;
    T* scratch = &bufB;
    uint32_t lastSeq = 0;
    bool hasData = false;

    VcvSeqlockReader() { std::memset(&bufA, 0, sizeof(bufA)); std::memset(&bufB, 0, sizeof(bufB)); }

    /// Real-time safe: memcpy into a preallocated buffer, pointer swap when consistent.
    bool pull(const VcvSeqlockChannel<T>& ch) {
        const uint32_t s1 = ch.seq.load(std::memory_order_acquire);
        if ((s1 & 1u) != 0 || s1 == 0 || s1 == lastSeq) return false;
        const uint32_t idx = ch.stagedIndex.load(std::memory_order_relaxed) & 1u;
        std::memcpy(scratch, &ch.staged[idx], sizeof(T));
        std::atomic_thread_fence(std::memory_order_acquire);
        const uint32_t s2 = ch.seq.load(std::memory_order_relaxed);
        if (s1 != s2) return false;                       // writer raced us; retry next sample
        T* t = live; live = scratch; scratch = t;
        lastSeq = s1;
        hasData = true;
        return true;
    }
};

// ---- worker -> audio message (AU LoopPair + what the audio side needs for the synth) ----
struct VcvPublished {
    int64_t cycle;                          // phrase pass of `cur`
    URPatternSnapshot cur;                  // composed phrase for pass `cycle`
    URPatternSnapshot next;                 // pass cycle + 1 (differs only with GHOST)
    int publicStyle[UR_NUM_ROLES];          // style the base of each role was generated with
    int roleLength[UR_NUM_ROLES];           // steps per bar of each role
    uint32_t roleGen[UR_NUM_ROLES];         // +1 whenever the role was regenerated
};

// ---- audio -> worker parameters (AU ParamStore: atomics only, real-time safe) ----
// Guard-variable pattern: values relaxed, serial release (audio) / acquire (worker).
struct VcvGenStore {
    std::atomic<int> style[UR_NUM_ROLES];
    std::atomic<float> density[UR_NUM_ROLES];
    std::atomic<int> length[UR_NUM_ROLES];
    std::atomic<float> overlay[5];          // variation, rest, ghost, accent, phrase fill
    std::atomic<uint32_t> generateSerial{0};    // style / density / length changed
    std::atomic<uint32_t> overlaySerial{0};     // overlay knob changed (recompose only)
    std::atomic<uint32_t> generateRequests{0};  // GENERATE button / trigger
    std::atomic<bool> cvActive{false};          // a style / density CV is patched (AU ramp)
    std::atomic<float> bpm{0.0f};
    std::atomic<int> cycle{0};

    VcvGenStore() {
        for (int r = 0; r < UR_NUM_ROLES; r++) {
            style[r].store(-1, std::memory_order_relaxed);
            density[r].store(-1.0f, std::memory_order_relaxed);
            length[r].store(-1, std::memory_order_relaxed);
        }
        for (int i = 0; i < 5; i++) overlay[i].store(0.0f, std::memory_order_relaxed);
    }

    /// Audio thread. Effective (CV included) generation values of one role.
    void setRole(int r, int s, float d, int l) {
        bool changed = false;
        if (style[r].exchange(s, std::memory_order_relaxed) != s) changed = true;
        if (density[r].exchange(d, std::memory_order_relaxed) != d) changed = true;
        if (length[r].exchange(l, std::memory_order_relaxed) != l) changed = true;
        if (changed) generateSerial.fetch_add(1, std::memory_order_release);
    }

    /// Audio thread (or creation, before the worker starts).
    void setOverlay(const float ov[5]) {
        bool changed = false;
        for (int i = 0; i < 5; i++)
            if (overlay[i].exchange(ov[i], std::memory_order_relaxed) != ov[i]) changed = true;
        if (changed) overlaySerial.fetch_add(1, std::memory_order_release);
    }
};

// ---- worker bookkeeping (AU MainState serial fields), guarded by the module's genMutex ----
struct VcvWorkerState {
    uint32_t generatedSerial = 0;
    uint32_t lastTickSerial = 0;
    uint32_t composedOverlaySerial = 0;
    uint32_t handledRequests = 0;
    int publishedTempoClass = -1;
    int ghostCycle = 0;
    uint32_t roleGen[UR_NUM_ROLES] = {0, 0, 0, 0};
};

/// Compose one pass (body of VcvPhrasePlayer::composeIfNeeded without the change tracking).
inline void vcvComposePass(VcvPhrasePlayer& gp, const float ov[5], const int publicStyles[UR_NUM_ROLES],
                           float bpm, int cycle, URPatternSnapshot* out) {
    URRoleOverlay overlay[UR_NUM_ROLES];
    for (int r = 0; r < UR_NUM_ROLES; r++) {
        overlay[r].variation = ov[0];
        overlay[r].rest = ov[1];
        overlay[r].ghost = ov[2];
        overlay[r].accent = ov[3];
        overlay[r].fill = kVcvRoleFill[r];
    }
    URPhraseParams phrase;
    phrase.develop = kVcvDevelop;
    phrase.fill = ov[4];
    for (int r = 0; r < UR_NUM_ROLES; r++) phrase.internalStyle[r] = ur_style_internal_index(publicStyles[r]);
    ur_fillseeds_update(&gp.seeds, &gp.rng, ov[4], kVcvRoleFill);
    ur_fillseeds_apply(&gp.seeds, &phrase);
    phrase.tempo = bpm;
    phrase.ghostCycle = cycle;
    ur_compose_phrase(&gp.base, overlay, nullptr, &phrase, out, nullptr);
    gp.dirty = false;
}

// ---- generator lock (VCV: std::mutex genMutex) ----
// The async task runs in an interrupt, so it must never wait: it only uses try_lock() and
// skips the pass when the GUI side holds the lock. The GUI side (constructor, load, reset,
// randomize, menu) may wait: a task that holds the lock is either on the other core, where it
// runs to its end, or on this core, where it has ended before GUI code continues.
// process() never touches this lock.
struct VcvGenLock {
    std::atomic<bool> held{false};

    bool try_lock() { return !held.exchange(true, std::memory_order_acquire); }
    void lock() { while (!try_lock()) {} }
    void unlock() { held.store(false, std::memory_order_release); }
};

struct VcvGenAdopt {};

struct VcvGenGuard {
    VcvGenLock& l;
    explicit VcvGenGuard(VcvGenLock& lock) : l(lock) { l.lock(); }
    VcvGenGuard(VcvGenLock& lock, VcvGenAdopt) : l(lock) {}   // already locked with try_lock()
    ~VcvGenGuard() { l.unlock(); }
    VcvGenGuard(const VcvGenGuard&) = delete;
    VcvGenGuard& operator=(const VcvGenGuard&) = delete;
};

// ---- per-module worker: calls tick() every 50 ms until stop() ----
struct VcvTickThread {
    MetaModule::AsyncThread thread;
    int64_t lastTickMs = 0;
    std::atomic<bool> running{false};

    explicit VcvTickThread(CoreProcessor* module) : thread(module) {}

    static int64_t nowMs() {
        return static_cast<int64_t>(std::chrono::steady_clock::now().time_since_epoch().count() / 1000000LL);
    }

    /// `owner->genTick()` is called with no lock held; it uses try_lock itself.
    template <typename M>
    void start(M* owner) {
        lastTickMs = nowMs();
        thread.start([this, owner]() {
            const int64_t now = nowMs();
            if (now - lastTickMs < 50) return;
            lastTickMs = now;
            // cleared on every exit, also when an allocation in genTick() fails
            struct RunningFlag {
                std::atomic<bool>& f;
                explicit RunningFlag(std::atomic<bool>& flag) : f(flag) { f.store(true, std::memory_order_seq_cst); }
                ~RunningFlag() { f.store(false, std::memory_order_seq_cst); }
            } flag(running);
            owner->genTick();
        });
    }

    void stop() {
        thread.stop();
        while (running.load(std::memory_order_seq_cst)) {}
    }

    ~VcvTickThread() { stop(); }
};

} // namespace urvcv
