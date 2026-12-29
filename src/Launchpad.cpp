#include "plugin.hpp"
#include "filesystem/async_filebrowser.hh"
#include "filesystem/helpers.hh"
#include "patch/patch_file.hh"
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

// Industrial color scheme
namespace LaunchpadColors {
    static const NVGcolor EMPTY = nvgRGB(50, 52, 55);
    static const NVGcolor HAS_CONTENT = nvgRGB(140, 100, 70);
    static const NVGcolor PLAYING = nvgRGB(60, 130, 100);
    static const NVGcolor RECORDING = nvgRGB(160, 70, 60);
    static const NVGcolor QUEUED = nvgRGB(180, 150, 80);
    static const NVGcolor STOP_QUEUED = nvgRGB(120, 90, 60);  // Darker, fading out
    static const NVGcolor RECORD_QUEUED = nvgRGB(180, 100, 80);  // Waiting to record

    // Waveform colors (brighter versions)
    static const NVGcolor WAVE_CONTENT = nvgRGB(180, 140, 100);
    static const NVGcolor WAVE_PLAYING = nvgRGB(100, 180, 140);
    static const NVGcolor WAVE_RECORDING = nvgRGB(200, 110, 100);
}

// Maximum recording length in samples (10 seconds at 48kHz)
static constexpr int MAX_BUFFER_SIZE = 48000 * 10;
static constexpr int MAX_WAVEFORM_WIDTH = 64;  // Max display width for waveform cache

static constexpr int MAX_WAVE_PATH = 256;      // Stored WAV path length (including null)
static constexpr size_t CELL_BUFFER_BYTES = MAX_BUFFER_SIZE * sizeof(float);

// Cell state enum
enum CellState {
    CELL_EMPTY,
    CELL_HAS_CONTENT,
    CELL_PLAYING,
    CELL_RECORDING,
    CELL_QUEUED,
    CELL_STOP_QUEUED,       // Waiting for quantize boundary to stop
    CELL_RECORD_QUEUED      // Waiting for quantize boundary to start recording
};

// Fade duration in samples (2ms at 48kHz)
static const int FADE_SAMPLES = 96;

// Speed conversion functions (non-linear mapping like weiii documenta)
// 0-0.25 → -8x to 0x (reverse), 0.25-0.5 → 0x to 1x, 0.5-1.0 → 1x to 8x
static inline float knobToSpeed(float knob) {
    if (knob < 0.25f) {
        return -8.0f + knob * 32.0f;
    } else if (knob < 0.5f) {
        return (knob - 0.25f) * 4.0f;
    } else {
        return 1.0f + (knob - 0.5f) * 14.0f;
    }
}

static inline float speedToKnob(float speed) {
    if (speed < 0.0f) {
        return (speed + 8.0f) / 32.0f;
    } else if (speed < 1.0f) {
        return 0.25f + speed / 4.0f;
    } else {
        return 0.5f + (speed - 1.0f) / 14.0f;
    }
}

// Cell data structure - MetaModule compatible (fixed arrays, no std::vector)
struct CellData {
    float* buffer = nullptr;  // Points into Launchpad::bufferPool (MAX_BUFFER_SIZE samples)
    int recordedLength = 0;  // Actual recorded samples
    int loopClocks = 0;      // Loop length in clocks
    CellState state = CELL_EMPTY;
    int playPosition = 0;
    int recordPosition = 0;

    // Playback speed (1.0 = normal, 0.5 = half speed, 2.0 = double speed, negative = reverse)
    float playbackSpeed = 1.0f;
    float playbackPhase = 0.0f;  // Fractional position accumulator for non-integer speeds

    // Fade envelope state
    float fadeGain = 0.0f;       // Current fade gain (0.0 to 1.0)
    bool fadingIn = false;       // Currently fading in
    bool fadingOut = false;      // Currently fading out
    int fadeSamples = 0;         // Samples remaining in fade

    // Waveform cache for display (downsampled)
    float waveformCache[MAX_WAVEFORM_WIDTH];
    int waveformCacheSize = 0;
    bool waveformDirty = true;

    // Path of the WAV loaded into this cell (empty = recorded or empty cell)
    char wavePath[MAX_WAVE_PATH] = {0};

    CellData() {
        memset(waveformCache, 0, sizeof(waveformCache));
    }

    void clear() {
        memset(buffer, 0, CELL_BUFFER_BYTES);
        wavePath[0] = '\0';
        recordedLength = 0;
        loopClocks = 0;
        state = CELL_EMPTY;
        playPosition = 0;
        recordPosition = 0;
        playbackSpeed = 1.0f;
        playbackPhase = 0.0f;
        fadeGain = 0.0f;
        fadingIn = false;
        fadingOut = false;
        fadeSamples = 0;
        memset(waveformCache, 0, sizeof(waveformCache));
        waveformCacheSize = 0;
        waveformDirty = true;
    }

    // Start fade in
    void startFadeIn() {
        fadingIn = true;
        fadingOut = false;
        fadeSamples = FADE_SAMPLES;
        fadeGain = 0.0f;
    }

    // Start fade out
    void startFadeOut() {
        fadingIn = false;
        fadingOut = true;
        fadeSamples = FADE_SAMPLES;
        // fadeGain keeps current value
    }

    // Process fade and return current gain
    float processFade() {
        if (fadingIn) {
            fadeGain += 1.0f / FADE_SAMPLES;
            fadeSamples--;
            if (fadeSamples <= 0 || fadeGain >= 1.0f) {
                fadeGain = 1.0f;
                fadingIn = false;
            }
        } else if (fadingOut) {
            fadeGain -= 1.0f / FADE_SAMPLES;
            fadeSamples--;
            if (fadeSamples <= 0 || fadeGain <= 0.0f) {
                fadeGain = 0.0f;
                fadingOut = false;
            }
        }
        return fadeGain;
    }

    // Check if fade out is complete
    bool isFadeOutComplete() const {
        return !fadingOut && fadeGain <= 0.0f;
    }

    void updateWaveformCache(int displayWidth) {
        if (displayWidth > MAX_WAVEFORM_WIDTH) displayWidth = MAX_WAVEFORM_WIDTH;
        if (!waveformDirty && waveformCacheSize == displayWidth) return;

        waveformCacheSize = displayWidth;

        // Use recordPosition during recording, recordedLength otherwise
        int length = (state == CELL_RECORDING) ? recordPosition : recordedLength;

        if (length == 0) {
            for (int i = 0; i < displayWidth; i++) {
                waveformCache[i] = 0.f;
            }
            return;
        }

        // Store actual waveform samples (not envelope)
        for (int i = 0; i < displayWidth; i++) {
            int sampleIndex = i * length / displayWidth;
            if (sampleIndex < recordedLength || (state == CELL_RECORDING && sampleIndex < recordPosition)) {
                waveformCache[i] = buffer[sampleIndex];
            } else {
                waveformCache[i] = 0.f;
            }
        }
        waveformDirty = false;
    }
};

// Forward declaration
struct Launchpad;

// NOTE: LaunchpadLabel removed for MetaModule compatibility
// Labels should be part of the panel PNG

// Cell widget for grid display
struct CellWidget : OpaqueWidget {
    Launchpad* module = nullptr;
    int row = 0;
    int col = 0;
    float pressTime = 0.f;
    bool pressed = false;
    static constexpr float HOLD_TIME = 0.5f;  // 500ms for clear

    CellWidget() {
        box.size = Vec(40, 40);
    }

    void onButton(const event::Button& e) override;
    void onDragStart(const event::DragStart& e) override;
    void onDragEnd(const event::DragEnd& e) override;

    void draw(const DrawArgs& args) override;
    void drawWaveform(const DrawArgs& args, CellData& cell);
};

struct Launchpad : Module {
    enum ParamId {
        QUANTIZE_PARAM,
        STOP_ALL_PARAM,
        // Scene triggers
        SCENE_1_PARAM, SCENE_2_PARAM, SCENE_3_PARAM, SCENE_4_PARAM,
        SCENE_5_PARAM, SCENE_6_PARAM, SCENE_7_PARAM, SCENE_8_PARAM,
        // Per-row controls (8 rows × 4 params)
        SEND_A_1_PARAM, SEND_B_1_PARAM, PAN_1_PARAM, LEVEL_1_PARAM,
        SEND_A_2_PARAM, SEND_B_2_PARAM, PAN_2_PARAM, LEVEL_2_PARAM,
        SEND_A_3_PARAM, SEND_B_3_PARAM, PAN_3_PARAM, LEVEL_3_PARAM,
        SEND_A_4_PARAM, SEND_B_4_PARAM, PAN_4_PARAM, LEVEL_4_PARAM,
        SEND_A_5_PARAM, SEND_B_5_PARAM, PAN_5_PARAM, LEVEL_5_PARAM,
        SEND_A_6_PARAM, SEND_B_6_PARAM, PAN_6_PARAM, LEVEL_6_PARAM,
        SEND_A_7_PARAM, SEND_B_7_PARAM, PAN_7_PARAM, LEVEL_7_PARAM,
        SEND_A_8_PARAM, SEND_B_8_PARAM, PAN_8_PARAM, LEVEL_8_PARAM,
        PARAMS_LEN
    };

    enum InputId {
        CLOCK_INPUT,
        RESET_INPUT,
        // Stop all trigger input
        STOP_ALL_TRIG_INPUT,
        // Row inputs
        ROW_1_INPUT, ROW_2_INPUT, ROW_3_INPUT, ROW_4_INPUT,
        ROW_5_INPUT, ROW_6_INPUT, ROW_7_INPUT, ROW_8_INPUT,
        // Return inputs
        RETURN_A_L_INPUT, RETURN_A_R_INPUT,
        RETURN_B_L_INPUT, RETURN_B_R_INPUT,
        // Scene trigger inputs. VCV has these after RESET_INPUT; here they are last so the
        // jack numbers stored in existing MetaModule patches stay valid.
        SCENE_1_TRIG_INPUT, SCENE_2_TRIG_INPUT, SCENE_3_TRIG_INPUT, SCENE_4_TRIG_INPUT,
        SCENE_5_TRIG_INPUT, SCENE_6_TRIG_INPUT, SCENE_7_TRIG_INPUT, SCENE_8_TRIG_INPUT,
        INPUTS_LEN
    };

    enum OutputId {
        // Row outputs
        ROW_1_OUTPUT, ROW_2_OUTPUT, ROW_3_OUTPUT, ROW_4_OUTPUT,
        ROW_5_OUTPUT, ROW_6_OUTPUT, ROW_7_OUTPUT, ROW_8_OUTPUT,
        // Send outputs
        SEND_A_L_OUTPUT, SEND_A_R_OUTPUT,
        SEND_B_L_OUTPUT, SEND_B_R_OUTPUT,
        // Mix output
        MIX_L_OUTPUT, MIX_R_OUTPUT,
        OUTPUTS_LEN
    };

    enum LightId {
        LIGHTS_LEN
    };

    // 8x8 grid of cells
    CellData cells[8][8];

    // Audio memory: one buffer per cell plus one spare. Loading a WAV fills the spare and
    // the audio thread swaps pointers, so nothing is allocated or copied in process().
    float bufferPool[65][MAX_BUFFER_SIZE];

    // WAV load handoff: the GUI context reads and decodes the file into loadSlotBuffer,
    // the audio thread swaps it into the cell at the start of process().
    enum LoadSlotState {
        LOAD_IDLE,   // Slot owned by the GUI context
        LOAD_READY,  // Decoded data waiting for the audio thread
        LOAD_BUSY,   // Audio thread is swapping
        LOAD_DONE    // Swap finished, slot owned by the GUI context again
    };
    std::atomic<int> loadSlotState{LOAD_IDLE};
    float* loadSlotBuffer = nullptr;
    int loadSlotRow = -1;
    int loadSlotCol = -1;
    int loadSlotLength = 0;
    char loadSlotPath[MAX_WAVE_PATH] = {0};

    // Clock tracking
    dsp::SchmittTrigger clockTrigger;
    dsp::SchmittTrigger resetTrigger;
    dsp::SchmittTrigger sceneTriggers[8];        // For button params
    dsp::SchmittTrigger sceneInputTriggers[8];   // For input jacks
    dsp::SchmittTrigger stopAllTrigger;          // For button param
    dsp::SchmittTrigger stopAllInputTrigger;     // For input jack
    int clockCount = 0;
    int samplesPerClock = 0;
    int samplesSinceLastClock = 0;
    float lastClockTime = 0.f;

    // Queued actions for quantize timing
    bool queuedScenes[8] = {false};
    bool queuedStopAll = false;
    bool queuedRecordStop = false;  // Queue recording stop for quantize

    // Recording state
    int recordingRow = -1;
    int recordingCol = -1;
    int recordStartClock = 0;

    // Pending fade-out stops (cells that need to complete fade before fully stopping)
    struct PendingStop {
        int row = -1;
        int col = -1;
        bool active = false;
    };
    PendingStop pendingStops[64];  // Max 8x8 cells

    // Quantize values: 0=Free, 1=1, 2=8, 3=16, 4=32, 5=64
    const int quantizeValues[6] = {0, 1, 8, 16, 32, 64};

    Launchpad() {
        config(PARAMS_LEN, INPUTS_LEN, OUTPUTS_LEN, LIGHTS_LEN);

        memset(bufferPool, 0, sizeof(bufferPool));
        for (int r = 0; r < 8; r++) {
            for (int c = 0; c < 8; c++) {
                cells[r][c].buffer = bufferPool[r * 8 + c];
            }
        }
        loadSlotBuffer = bufferPool[64];

        // Quantize knob
        configSwitch(QUANTIZE_PARAM, 0.f, 5.f, 0.f, "Quantize",
            {"Free", "1", "8", "16", "32", "64"});

        // Stop all button
        configButton(STOP_ALL_PARAM, "Stop All");

        // Scene triggers
        for (int i = 0; i < 8; i++) {
            configButton(SCENE_1_PARAM + i, string::f("Scene %d", i + 1));
        }

        // Per-row controls
        for (int i = 0; i < 8; i++) {
            configParam(SEND_A_1_PARAM + i * 4, 0.f, 1.f, 0.f, string::f("Row %d Send A", i + 1));
            configParam(SEND_B_1_PARAM + i * 4, 0.f, 1.f, 0.f, string::f("Row %d Send B", i + 1));
            configParam(PAN_1_PARAM + i * 4, -1.f, 1.f, 0.f, string::f("Row %d Pan", i + 1));
            configParam(LEVEL_1_PARAM + i * 4, 0.f, 1.f, 1.f, string::f("Row %d Level", i + 1));
        }

        // Inputs
        configInput(CLOCK_INPUT, "Clock");
        configInput(RESET_INPUT, "Reset");
        for (int i = 0; i < 8; i++) {
            configInput(SCENE_1_TRIG_INPUT + i, string::f("Scene %d Trigger", i + 1));
        }
        configInput(STOP_ALL_TRIG_INPUT, "Stop All Trigger");
        for (int i = 0; i < 8; i++) {
            configInput(ROW_1_INPUT + i, string::f("Row %d", i + 1));
        }
        configInput(RETURN_A_L_INPUT, "Return A Left");
        configInput(RETURN_A_R_INPUT, "Return A Right");
        configInput(RETURN_B_L_INPUT, "Return B Left");
        configInput(RETURN_B_R_INPUT, "Return B Right");

        // Outputs
        for (int i = 0; i < 8; i++) {
            configOutput(ROW_1_OUTPUT + i, string::f("Row %d", i + 1));
        }
        configOutput(SEND_A_L_OUTPUT, "Send A Left");
        configOutput(SEND_A_R_OUTPUT, "Send A Right");
        configOutput(SEND_B_L_OUTPUT, "Send B Left");
        configOutput(SEND_B_R_OUTPUT, "Send B Right");
        configOutput(MIX_L_OUTPUT, "Mix Left");
        configOutput(MIX_R_OUTPUT, "Mix Right");
    }

    void onReset() override {
        for (int r = 0; r < 8; r++) {
            for (int c = 0; c < 8; c++) {
                cells[r][c].clear();
            }
        }
        clockCount = 0;
        recordingRow = -1;
        recordingCol = -1;
        for (int i = 0; i < 8; i++) {
            queuedScenes[i] = false;
        }
        queuedStopAll = false;
        queuedRecordStop = false;
        for (int i = 0; i < 64; i++) {
            pendingStops[i].active = false;
        }
    }

    // Cell interaction
    void onCellClick(int row, int col) {
        if (row < 0 || row >= 8 || col < 0 || col >= 8) return;  // Bounds guard (8x8 grid)
        CellData& cell = cells[row][col];

        if (cell.state == CELL_EMPTY) {
            // Start recording (with quantize)
            int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
            if (quantize == 0) {
                startRecording(row, col);
            } else {
                // Queue for next quantize boundary
                cell.state = CELL_RECORD_QUEUED;
            }
        } else if (cell.state == CELL_RECORD_QUEUED) {
            // Cancel queued recording
            cell.state = CELL_EMPTY;
        } else if (cell.state == CELL_RECORDING) {
            // Stop recording (with quantize)
            int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
            if (quantize == 0) {
                stopRecording();
            } else {
                // Queue for next quantize boundary
                queuedRecordStop = true;
            }
        } else if (cell.state == CELL_PLAYING) {
            // Stop playing (with quantize)
            int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
            if (quantize == 0) {
                // Free mode: start fade out, then stop
                cell.startFadeOut();
                addPendingStop(row, col);
            } else {
                // Quantize mode: queue for stop at next boundary
                cell.state = CELL_STOP_QUEUED;
            }
        } else if (cell.state == CELL_STOP_QUEUED) {
            // Cancel stop queue - resume playing
            cell.state = CELL_PLAYING;
        } else if (cell.state == CELL_HAS_CONTENT || cell.state == CELL_QUEUED) {
            // Start playing (with quantize)
            int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
            if (quantize == 0) {
                // Free - immediate
                startPlaying(row, col);
            } else {
                // Queue for next quantize boundary
                cell.state = CELL_QUEUED;
            }
        }
    }

    // Add a cell to pending stop list (waiting for fade out to complete)
    void addPendingStop(int row, int col) {
        for (int i = 0; i < 64; i++) {
            if (!pendingStops[i].active) {
                pendingStops[i].row = row;
                pendingStops[i].col = col;
                pendingStops[i].active = true;
                return;
            }
        }
    }

    // Process pending stops (call each sample)
    void processPendingStops() {
        for (int i = 0; i < 64; i++) {
            if (pendingStops[i].active) {
                CellData& cell = cells[pendingStops[i].row][pendingStops[i].col];
                if (cell.isFadeOutComplete()) {
                    cell.state = CELL_HAS_CONTENT;
                    cell.playPosition = 0;
                    cell.fadeGain = 0.0f;
                    pendingStops[i].active = false;
                }
            }
        }
    }

    void onCellHold(int row, int col) {
        // Clear cell
        if (row < 0 || row >= 8 || col < 0 || col >= 8) return;  // Bounds guard (8x8 grid)
        cells[row][col].clear();
    }

    void startRecording(int row, int col) {
        // Stop any current recording
        if (recordingRow >= 0) {
            stopRecording();
        }

        CellData& cell = cells[row][col];
        // The old samples are not cleared: this can run in process(), and nothing reads past
        // recordPosition / recordedLength.
        cell.wavePath[0] = '\0';
        cell.recordPosition = 0;
        cell.recordedLength = 0;
        cell.state = CELL_RECORDING;
        cell.waveformDirty = true;

        recordingRow = row;
        recordingCol = col;
        recordStartClock = clockCount;
    }

    void stopRecording() {
        if (recordingRow < 0) return;

        CellData& cell = cells[recordingRow][recordingCol];
        cell.recordedLength = cell.recordPosition;
        cell.loopClocks = clockCount - recordStartClock;
        if (cell.loopClocks < 1) cell.loopClocks = 1;
        cell.state = cell.recordedLength > 0 ? CELL_HAS_CONTENT : CELL_EMPTY;
        cell.waveformDirty = true;

        recordingRow = -1;
        recordingCol = -1;
    }

    void startPlaying(int row, int col) {
        // Session mode: stop other cells in the same row (with fade out)
        for (int c = 0; c < 8; c++) {
            if (c != col && (cells[row][c].state == CELL_PLAYING || cells[row][c].state == CELL_QUEUED || cells[row][c].state == CELL_STOP_QUEUED)) {
                if (cells[row][c].state == CELL_PLAYING || cells[row][c].state == CELL_STOP_QUEUED) {
                    // Start fade out for currently playing cell
                    cells[row][c].startFadeOut();
                    cells[row][c].state = CELL_STOP_QUEUED;  // Change state to show fading out
                    addPendingStop(row, c);
                } else {
                    cells[row][c].state = CELL_HAS_CONTENT;
                    cells[row][c].playPosition = 0;
                }
            }
        }

        CellData& cell = cells[row][col];
        cell.state = CELL_PLAYING;
        cell.playPosition = 0;
        cell.startFadeIn();  // Start with fade in
    }

    void stopAll() {
        // Stop all playing and queued cells (respects quantize setting)
        int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
        for (int r = 0; r < 8; r++) {
            for (int c = 0; c < 8; c++) {
                CellData& cell = cells[r][c];
                if (cell.state == CELL_PLAYING) {
                    if (quantize == 0) {
                        // Free mode: fade out then stop
                        cell.startFadeOut();
                        cell.state = CELL_STOP_QUEUED;  // Change state to show fading out
                        addPendingStop(r, c);
                    } else {
                        // Quantize mode: queue for stop at next boundary
                        cell.state = CELL_STOP_QUEUED;
                    }
                } else if (cell.state == CELL_QUEUED) {
                    // Queued cells can be cancelled immediately
                    cell.state = CELL_HAS_CONTENT;
                    cell.playPosition = 0;
                }
            }
        }
    }

    // Stop cell at quantize boundary (with fade)
    void stopCellAtQuantize(int row, int col) {
        CellData& cell = cells[row][col];
        cell.startFadeOut();
        cell.state = CELL_STOP_QUEUED;  // Ensure state reflects fading out
        addPendingStop(row, col);
    }

    // ---- WAV loading (GUI context) ----

    // Take the slot back for the GUI context. BUSY only lasts for a pointer swap, so the
    // wait is short and bounded (no yield available here); a load that was
    // never picked up is replaced by the new one.
    bool acquireLoadSlot() {
        for (int i = 0; i < 10000; i++) {
            int s = loadSlotState.load(std::memory_order_acquire);
            if (s == LOAD_IDLE) return true;
            if (s == LOAD_DONE || s == LOAD_READY) {
                int expected = s;
                if (loadSlotState.compare_exchange_strong(expected, LOAD_IDLE, std::memory_order_acq_rel))
                    return true;
            }
        }
        return false;
    }

    // Decodes into the spare buffer. Returns the frame count, 0 on failure.
    // On success the caller owns the slot and must publish it or put it back to LOAD_IDLE.
    int decodeWaveToSlot(const std::string& path) {
        INFO("Loading WAV file: %s", path.c_str());
        FILE* file = std::fopen(path.c_str(), "rb");
        if (!file) {
            WARN("Could not load WAV file: %s", path.c_str());
            return 0;
        }

        // Read RIFF header
        char riff[4] = {0};
        uint32_t fileSize = 0;
        char wave[4] = {0};
        if (std::fread(riff, 1, 4, file) != 4 ||
            std::fread(&fileSize, 4, 1, file) != 1 ||
            std::fread(wave, 1, 4, file) != 4 ||
            std::memcmp(riff, "RIFF", 4) != 0 || std::memcmp(wave, "WAVE", 4) != 0) {
            std::fclose(file);
            WARN("Invalid WAV file: %s", path.c_str());
            return 0;
        }

        // Find fmt and data chunks
        uint16_t numChannels = 0;
        uint32_t sampleRate = 0;
        uint16_t bitsPerSample = 0;
        uint32_t dataSize = 0;
        long dataPos = 0;
        bool headerOk = true;

        while (!std::feof(file)) {
            char chunkId[4] = {0};
            uint32_t chunkSize = 0;

            if (std::fread(chunkId, 1, 4, file) != 4) break;
            if (std::fread(&chunkSize, 4, 1, file) != 1) break;

            if (std::memcmp(chunkId, "fmt ", 4) == 0) {
                uint16_t audioFormat = 0;
                if (chunkSize < 16 ||
                    std::fread(&audioFormat, 2, 1, file) != 1 ||
                    std::fread(&numChannels, 2, 1, file) != 1 ||
                    std::fread(&sampleRate, 4, 1, file) != 1 ||
                    std::fseek(file, 6, SEEK_CUR) != 0 || // skip byteRate and blockAlign
                    std::fread(&bitsPerSample, 2, 1, file) != 1 ||
                    std::fseek(file, chunkSize - 16, SEEK_CUR) != 0) { // skip any extra fmt data
                    headerOk = false;
                    break;
                }
            } else if (std::memcmp(chunkId, "data", 4) == 0) {
                dataSize = chunkSize;
                dataPos = std::ftell(file);
                break;
            } else {
                if (std::fseek(file, chunkSize, SEEK_CUR) != 0) { // skip unknown chunk
                    headerOk = false;
                    break;
                }
            }
        }

        if (!headerOk || dataSize == 0 || dataPos <= 0) {
            std::fclose(file);
            WARN("No audio data found in WAV file: %s", path.c_str());
            return 0;
        }

        // Validate header fields before using them as divisors / sizes
        int bytesPerSample = bitsPerSample / 8;
        uint32_t frameBytes = (uint32_t)numChannels * (uint32_t)bytesPerSample;
        if (numChannels == 0 || bytesPerSample == 0 || sampleRate == 0 || frameBytes == 0) {
            std::fclose(file);
            WARN("Invalid WAV format: %s", path.c_str());
            return 0;
        }
        if (bitsPerSample != 16 && bitsPerSample != 24) {
            std::fclose(file);
            WARN("Unsupported WAV bit depth %d (16 or 24 only): %s", bitsPerSample, path.c_str());
            return 0;
        }

        // Clamp the data size to what the file actually contains
        long fileEnd = -1;
        if (std::fseek(file, 0, SEEK_END) == 0)
            fileEnd = std::ftell(file);
        if (fileEnd < dataPos || std::fseek(file, dataPos, SEEK_SET) != 0) {
            std::fclose(file);
            WARN("Could not read WAV data: %s", path.c_str());
            return 0;
        }
        if ((unsigned long)(fileEnd - dataPos) < (unsigned long)dataSize) {
            WARN("WAV data is truncated: %s", path.c_str());
            dataSize = (uint32_t)(fileEnd - dataPos);
        }

        uint32_t frameCount = dataSize / frameBytes;
        if (frameCount == 0 || frameCount > 0x7FFFFFFFu) {
            std::fclose(file);
            WARN("No audio data found in WAV file: %s", path.c_str());
            return 0;
        }
        int numFrames = (int)frameCount;
        int framesToCopy = std::min(numFrames, MAX_BUFFER_SIZE);

        INFO("WAV info: bits=%d bytes=%d frames=%d toCopy=%d channels=%d",
             bitsPerSample, bytesPerSample, numFrames, framesToCopy, numChannels);

        if (!acquireLoadSlot()) {
            std::fclose(file);
            WARN("WAV load slot busy, load skipped: %s", path.c_str());
            return 0;
        }

        // Decode into the spare buffer first so a failed read leaves the cell untouched.
        // Same voltage scale as weiiidocumenta (full scale = +-10V).
        // Mono files are used as is; 2+ channels: average of the first two channels.
        float* loaded = loadSlotBuffer;
        bool readOk = true;

        for (int i = 0; i < framesToCopy; i++) {
            float sampleL = 0.0f;
            float sampleR = 0.0f;

            if (bitsPerSample == 16) {
                int16_t sample16 = 0;
                if (std::fread(&sample16, 2, 1, file) != 1) { readOk = false; break; }
                sampleL = (sample16 / 32768.0f) * 10.0f;

                if (numChannels >= 2) {
                    if (std::fread(&sample16, 2, 1, file) != 1) { readOk = false; break; }
                    sampleR = (sample16 / 32768.0f) * 10.0f;
                    if (numChannels > 2 &&
                        std::fseek(file, (numChannels - 2) * 2, SEEK_CUR) != 0) { readOk = false; break; }
                } else {
                    sampleR = sampleL;
                }
            } else {
                // 24-bit samples (3 bytes, little-endian)
                uint8_t bytes[3] = {0, 0, 0};
                if (std::fread(bytes, 3, 1, file) != 1) { readOk = false; break; }
                int32_t sample24 = (bytes[2] << 16) | (bytes[1] << 8) | bytes[0];
                if (sample24 & 0x800000) sample24 |= 0xFF000000;  // sign extend
                sampleL = (sample24 / 8388608.0f) * 10.0f;

                if (numChannels >= 2) {
                    if (std::fread(bytes, 3, 1, file) != 1) { readOk = false; break; }
                    sample24 = (bytes[2] << 16) | (bytes[1] << 8) | bytes[0];
                    if (sample24 & 0x800000) sample24 |= 0xFF000000;
                    sampleR = (sample24 / 8388608.0f) * 10.0f;
                    if (numChannels > 2 &&
                        std::fseek(file, (numChannels - 2) * 3, SEEK_CUR) != 0) { readOk = false; break; }
                } else {
                    sampleR = sampleL;
                }
            }

            loaded[i] = 0.5f * (sampleL + sampleR);
        }

        std::fclose(file);

        if (!readOk) {
            WARN("Could not read WAV data: %s", path.c_str());
            return 0;
        }

        // Rest of the buffer stays silent, like a recorded cell
        memset(loaded + framesToCopy, 0, (MAX_BUFFER_SIZE - framesToCopy) * sizeof(float));
        return framesToCopy;
    }

    void loadWaveToCell(int row, int col, std::string path) {
        if (row < 0 || row >= 8 || col < 0 || col >= 8) return;  // Bounds guard (8x8 grid)

        int length = decodeWaveToSlot(path);
        if (length <= 0) return;

        loadSlotRow = row;
        loadSlotCol = col;
        loadSlotLength = length;
        setWavePath(loadSlotPath, path);
        loadSlotState.store(LOAD_READY, std::memory_order_release);

        MetaModule::Patch::mark_patch_modified();
    }

    // A path that does not fit is dropped, the samples themselves are saved instead
    static void setWavePath(char* dest, const std::string& path) {
        dest[0] = '\0';
        if (path.size() < (size_t)MAX_WAVE_PATH) {
            memcpy(dest, path.c_str(), path.size() + 1);
        } else {
            WARN("WAV path too long to store: %s", path.c_str());
        }
    }

    // ---- WAV loading (audio thread) ----

    // Swap a decoded WAV into its cell. Mirrors the state a finished recording leaves behind.
    void applyPendingLoad() {
        if (loadSlotState.load(std::memory_order_acquire) != LOAD_READY) return;
        int expected = LOAD_READY;
        if (!loadSlotState.compare_exchange_strong(expected, LOAD_BUSY, std::memory_order_acq_rel)) return;

        int row = loadSlotRow;
        int col = loadSlotCol;
        int length = loadSlotLength;
        if (row >= 0 && row < 8 && col >= 0 && col < 8 &&
            length > 0 && length <= MAX_BUFFER_SIZE) {
            CellData& cell = cells[row][col];

            // Loading overwrites the cell: stop recording into it
            if (recordingRow == row && recordingCol == col) {
                recordingRow = -1;
                recordingCol = -1;
                queuedRecordStop = false;
            }
            // Drop any pending fade-out stop for this cell
            for (int i = 0; i < 64; i++) {
                if (pendingStops[i].active && pendingStops[i].row == row && pendingStops[i].col == col) {
                    pendingStops[i].active = false;
                }
            }

            std::swap(cell.buffer, loadSlotBuffer);
            memcpy(cell.wavePath, loadSlotPath, sizeof(cell.wavePath));
            cell.recordedLength = length;
            cell.recordPosition = length;
            if (samplesPerClock > 0) {
                cell.loopClocks = (length + samplesPerClock / 2) / samplesPerClock;
            } else {
                cell.loopClocks = 1;
            }
            if (cell.loopClocks < 1) cell.loopClocks = 1;
            cell.state = CELL_HAS_CONTENT;
            cell.playPosition = 0;
            cell.playbackSpeed = 1.0f;
            cell.playbackPhase = 0.0f;
            cell.fadeGain = 0.0f;
            cell.fadingIn = false;
            cell.fadingOut = false;
            cell.fadeSamples = 0;
            cell.waveformDirty = true;
        }

        loadSlotState.store(LOAD_DONE, std::memory_order_release);
    }

    void triggerScene(int col) {
        // Trigger cells in the target column (Ableton Live style)
        // Scene acts as a "snapshot" - cells not in this scene get stopped
        for (int r = 0; r < 8; r++) {
            CellData& cell = cells[r][col];
            if (cell.state == CELL_HAS_CONTENT) {
                // Scene cell has content: play it
                int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
                if (quantize == 0) {
                    // Free mode: immediate start (startPlaying stops other cells)
                    startPlaying(r, col);
                } else {
                    // Quantize mode: queue this cell
                    // Cancel any other QUEUED in this row (only one can be queued)
                    for (int c = 0; c < 8; c++) {
                        if (c != col && cells[r][c].state == CELL_QUEUED) {
                            cells[r][c].state = CELL_HAS_CONTENT;
                        }
                    }
                    cell.state = CELL_QUEUED;
                }
            } else if (cell.state == CELL_EMPTY) {
                // Scene cell is empty: stop any playing cells in this row
                int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
                for (int c = 0; c < 8; c++) {
                    if (cells[r][c].state == CELL_PLAYING) {
                        if (quantize == 0) {
                            // Free mode: immediate stop
                            cells[r][c].state = CELL_HAS_CONTENT;
                            cells[r][c].playPosition = 0;
                        } else {
                            // Quantize mode: queue for stop
                            cells[r][c].state = CELL_STOP_QUEUED;
                        }
                    } else if (cells[r][c].state == CELL_QUEUED) {
                        // Cancel queued play
                        cells[r][c].state = CELL_HAS_CONTENT;
                    }
                }
            }
        }
    }

    void process(const ProcessArgs& args) override {
        applyPendingLoad();

        // Process reset
        if (resetTrigger.process(inputs[RESET_INPUT].getVoltage(), 0.1f, 1.f)) {
            clockCount = 0;
            for (int r = 0; r < 8; r++) {
                for (int c = 0; c < 8; c++) {
                    if (cells[r][c].state == CELL_PLAYING) {
                        cells[r][c].playPosition = 0;
                    }
                }
            }
        }

        // Process clock
        bool clockTriggered = clockTrigger.process(inputs[CLOCK_INPUT].getVoltage(), 0.1f, 1.f);

        if (clockTriggered) {
            // Calculate samples per clock for accurate loop timing
            if (samplesSinceLastClock > 0) {
                samplesPerClock = samplesSinceLastClock;
            }
            samplesSinceLastClock = 0;
            clockCount++;

            // Check quantize triggers
            int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
            if (quantize > 0 && (clockCount % quantize) == 0) {
                // Process queued cells
                for (int r = 0; r < 8; r++) {
                    for (int c = 0; c < 8; c++) {
                        if (cells[r][c].state == CELL_QUEUED) {
                            startPlaying(r, c);
                        } else if (cells[r][c].state == CELL_STOP_QUEUED) {
                            // Stop at quantize boundary with fade
                            stopCellAtQuantize(r, c);
                        } else if (cells[r][c].state == CELL_RECORD_QUEUED) {
                            // Start recording at quantize boundary
                            startRecording(r, c);
                        }
                    }
                }

                // Process queued record stop at quantize boundary
                if (queuedRecordStop && recordingRow >= 0) {
                    stopRecording();
                    queuedRecordStop = false;
                }

                // Process queued scene triggers at quantize boundary
                for (int i = 0; i < 8; i++) {
                    if (queuedScenes[i]) {
                        triggerScene(i);
                        queuedScenes[i] = false;
                    }
                }

                // Process queued stop all at quantize boundary
                if (queuedStopAll) {
                    stopAll();
                    queuedStopAll = false;
                }
            }
        }
        samplesSinceLastClock++;

        // Process stop all button (immediate or queue based on quantize)
        if (stopAllTrigger.process(params[STOP_ALL_PARAM].getValue())) {
            stopAll();
        }

        // Process stop all input trigger (respects quantize)
        if (stopAllInputTrigger.process(inputs[STOP_ALL_TRIG_INPUT].getVoltage(), 0.1f, 1.f)) {
            int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
            if (quantize == 0) {
                stopAll();
            } else {
                queuedStopAll = true;
            }
        }

        // Process scene button triggers (immediate)
        for (int i = 0; i < 8; i++) {
            if (sceneTriggers[i].process(params[SCENE_1_PARAM + i].getValue())) {
                triggerScene(i);
            }
        }

        // Process scene input triggers (respects quantize)
        for (int i = 0; i < 8; i++) {
            if (sceneInputTriggers[i].process(inputs[SCENE_1_TRIG_INPUT + i].getVoltage(), 0.1f, 1.f)) {
                int quantize = quantizeValues[(int)params[QUANTIZE_PARAM].getValue()];
                if (quantize == 0) {
                    triggerScene(i);
                } else {
                    queuedScenes[i] = true;
                }
            }
        }

        // Process recording
        if (recordingRow >= 0 && recordingCol >= 0) {
            CellData& cell = cells[recordingRow][recordingCol];
            float inputVoltage = inputs[ROW_1_INPUT + recordingRow].getVoltage();

            if (cell.recordPosition < MAX_BUFFER_SIZE) {
                cell.buffer[cell.recordPosition++] = inputVoltage;
                cell.waveformDirty = true;
            } else {
                // Buffer full, stop recording
                stopRecording();
            }
        }

        // Process pending fade-out stops
        processPendingStops();

        // Mixing
        float mixL = 0.f, mixR = 0.f;
        float sendAL = 0.f, sendAR = 0.f;
        float sendBL = 0.f, sendBR = 0.f;

        for (int r = 0; r < 8; r++) {
            float rowOutput = 0.f;
            bool rowPlayed = false;

            // Find playing cell in this row
            for (int c = 0; c < 8; c++) {
                CellData& cell = cells[r][c];
                // STOP_QUEUED continues playing until quantize boundary
                if ((cell.state == CELL_PLAYING || cell.state == CELL_STOP_QUEUED) && cell.recordedLength > 0) {
                    if (rowPlayed) {
                        // Not in VCV: a cell fading out to the right of the audible one is never
                        // reached there, so it stays STOP_QUEUED and its scene cannot be
                        // triggered again. Finish its fade silently; the audio is unchanged.
                        if (cell.fadingOut) cell.processFade();
                        continue;
                    }

                    float speed = cell.playbackSpeed;
                    bool isReverse = speed < 0.0f;
                    float absSpeed = std::fabs(speed);

                    // Get sample with interpolation for non-integer positions
                    int pos = cell.playPosition;
                    float frac = cell.playbackPhase;

                    // Clamp position to valid range
                    if (pos < 0) pos = 0;
                    if (pos >= cell.recordedLength) pos = cell.recordedLength - 1;

                    float sample;
                    if (absSpeed == 0.0f) {
                        // Speed 0: output silence
                        sample = 0.0f;
                    } else {
                        // Linear interpolation between samples
                        int nextPos = isReverse ? pos - 1 : pos + 1;
                        if (nextPos < 0) nextPos = cell.recordedLength - 1;
                        if (nextPos >= cell.recordedLength) nextPos = 0;

                        float s1 = cell.buffer[pos];
                        float s2 = cell.buffer[nextPos];
                        sample = s1 + frac * (s2 - s1);

                        // Apply crossfade at loop boundaries (only for forward playback at normal-ish speeds)
                        if (!isReverse && absSpeed <= 2.0f) {
                            int samplesFromEnd = cell.recordedLength - cell.playPosition;
                            if (samplesFromEnd <= FADE_SAMPLES && cell.recordedLength > FADE_SAMPLES * 2) {
                                float fadeOut = (float)samplesFromEnd / FADE_SAMPLES;
                                float fadeIn = 1.0f - fadeOut;
                                int crossfadePos = FADE_SAMPLES - samplesFromEnd;
                                if (crossfadePos >= 0 && crossfadePos < cell.recordedLength) {
                                    sample = sample * fadeOut + cell.buffer[crossfadePos] * fadeIn;
                                }
                            }
                        }
                    }

                    // Apply fade envelope (for start/stop fades)
                    float fadeGain = cell.processFade();
                    rowOutput = sample * fadeGain;

                    // Advance play position using phase accumulation
                    cell.playbackPhase += absSpeed;
                    int positionDelta = (int)cell.playbackPhase;
                    cell.playbackPhase -= (float)positionDelta;

                    if (isReverse) {
                        cell.playPosition -= positionDelta;
                        // Loop backwards
                        while (cell.playPosition < 0) {
                            cell.playPosition += cell.recordedLength;
                        }
                    } else {
                        cell.playPosition += positionDelta;
                        // Loop forwards
                        if (cell.playPosition >= cell.recordedLength) {
                            if (cell.recordedLength > FADE_SAMPLES * 2) {
                                cell.playPosition = FADE_SAMPLES + (cell.playPosition - cell.recordedLength);
                            } else {
                                cell.playPosition = cell.playPosition % cell.recordedLength;
                            }
                        }
                    }
                    rowPlayed = true;  // Session mode: only one cell per row
                }
            }

            // Apply level
            float level = params[LEVEL_1_PARAM + r * 4].getValue();
            rowOutput *= level;

            // Apply pan
            float pan = params[PAN_1_PARAM + r * 4].getValue();
            float panL = (pan <= 0) ? 1.f : (1.f - pan);
            float panR = (pan >= 0) ? 1.f : (1.f + pan);

            float rowL = rowOutput * panL;
            float rowR = rowOutput * panR;

            // Send to outputs
            outputs[ROW_1_OUTPUT + r].setVoltage(rowOutput);

            // Accumulate sends
            float sendA = params[SEND_A_1_PARAM + r * 4].getValue();
            float sendB = params[SEND_B_1_PARAM + r * 4].getValue();
            sendAL += rowL * sendA;
            sendAR += rowR * sendA;
            sendBL += rowL * sendB;
            sendBR += rowR * sendB;

            // Accumulate mix
            mixL += rowL;
            mixR += rowR;
        }

        // Add returns to mix
        mixL += inputs[RETURN_A_L_INPUT].getVoltage() + inputs[RETURN_B_L_INPUT].getVoltage();
        mixR += inputs[RETURN_A_R_INPUT].getVoltage() + inputs[RETURN_B_R_INPUT].getVoltage();

        // Output sends
        outputs[SEND_A_L_OUTPUT].setVoltage(sendAL);
        outputs[SEND_A_R_OUTPUT].setVoltage(sendAR);
        outputs[SEND_B_L_OUTPUT].setVoltage(sendBL);
        outputs[SEND_B_R_OUTPUT].setVoltage(sendBR);

        // Output mix
        outputs[MIX_L_OUTPUT].setVoltage(mixL);
        outputs[MIX_R_OUTPUT].setVoltage(mixR);
    }

    json_t* dataToJson() override {
        json_t* rootJ = json_object();
// Save cell data
        json_t* cellsJ = json_array();
        for (int r = 0; r < 8; r++) {
            for (int c = 0; c < 8; c++) {
                json_t* cellJ = json_object();
                CellData& cell = cells[r][c];

                json_object_set_new(cellJ, "loopClocks", json_integer(cell.loopClocks));
                json_object_set_new(cellJ, "recordedLength", json_integer(cell.recordedLength));
                json_object_set_new(cellJ, "playbackSpeed", json_real(cell.playbackSpeed));

                // A cell loaded from a WAV stores the file path and is read again from the
                // file on load; writing up to 480000 samples as text is too much here.
                if (cell.wavePath[0] != '\0') {
                    json_object_set_new(cellJ, "wavePath", json_string(cell.wavePath));
                } else if (cell.recordedLength > 0) {
                    json_t* bufferJ = json_array();
                    for (int i = 0; i < cell.recordedLength; i++) {
                        json_array_append_new(bufferJ, json_real(cell.buffer[i]));
                    }
                    json_object_set_new(cellJ, "buffer", bufferJ);
                }

                json_array_append_new(cellsJ, cellJ);
            }
        }
        json_object_set_new(rootJ, "cells", cellsJ);

        return rootJ;
    }

    void dataFromJson(json_t* rootJ) override {
json_t* cellsJ = json_object_get(rootJ, "cells");
        if (cellsJ) {
            int index = 0;
            for (int r = 0; r < 8; r++) {
                for (int c = 0; c < 8; c++) {
                    json_t* cellJ = json_array_get(cellsJ, index++);
                    if (!cellJ) continue;

                    CellData& cell = cells[r][c];

                    json_t* loopClocksJ = json_object_get(cellJ, "loopClocks");
                    if (loopClocksJ) cell.loopClocks = json_integer_value(loopClocksJ);

                    json_t* recordedLengthJ = json_object_get(cellJ, "recordedLength");
                    if (recordedLengthJ) cell.recordedLength = clamp((int)json_integer_value(recordedLengthJ), 0, MAX_BUFFER_SIZE);

                    json_t* speedJ = json_object_get(cellJ, "playbackSpeed");
                    if (speedJ) {
                        // Same range as the menu; a bad value must not reach the play position
                        float speed = json_number_value(speedJ);
                        cell.playbackSpeed = std::isfinite(speed) ? clamp(speed, -8.0f, 8.0f) : 1.0f;
                    }

                    json_t* bufferJ = json_object_get(cellJ, "buffer");
                    if (bufferJ && cell.recordedLength > 0) {
                        memset(cell.buffer, 0, CELL_BUFFER_BYTES);
                        int loadCount = cell.recordedLength;
                        if (loadCount > MAX_BUFFER_SIZE) loadCount = MAX_BUFFER_SIZE;
                        if (loadCount > (int)json_array_size(bufferJ)) loadCount = (int)json_array_size(bufferJ);
                        for (int i = 0; i < loadCount; i++) {
                            cell.buffer[i] = json_real_value(json_array_get(bufferJ, i));
                        }
                        cell.state = CELL_HAS_CONTENT;
                        cell.waveformDirty = true;
                    }

                    const char* wavePath = json_string_value(json_object_get(cellJ, "wavePath"));
                    if (wavePath && wavePath[0] != '\0') {
                        // Keep the path even if the file is missing, so saving again does not lose it
                        setWavePath(cell.wavePath, wavePath);
                        std::string localPath = MetaModule::Filesystem::translate_path_to_local(
                            wavePath, MetaModule::Patch::get_dir());
                        int length = decodeWaveToSlot(localPath);
                        if (length > 0) {
                            std::swap(cell.buffer, loadSlotBuffer);
                            loadSlotState.store(LOAD_IDLE, std::memory_order_release);
                            cell.recordedLength = length;
                            cell.recordPosition = length;
                            if (cell.loopClocks < 1) cell.loopClocks = 1;
                            cell.state = CELL_HAS_CONTENT;
                        } else {
                            cell.recordedLength = 0;
                            cell.state = CELL_EMPTY;
                        }
                        cell.playPosition = 0;
                        cell.waveformDirty = true;
                    }
                }
            }
        }
    }
};

// CellWidget implementations
void CellWidget::onButton(const event::Button& e) {
    if (e.action == GLFW_PRESS && e.button == GLFW_MOUSE_BUTTON_LEFT) {
        pressed = true;
        pressTime = 0.f;
        e.consume(this);
    }
}

void CellWidget::onDragStart(const event::DragStart& e) {
    pressed = true;
    pressTime = 0.f;
}

void CellWidget::onDragEnd(const event::DragEnd& e) {
    if (pressed && module) {
        if (pressTime >= HOLD_TIME) {
            // Hold - clear
            module->onCellHold(row, col);
        } else {
            // Click - toggle
            module->onCellClick(row, col);
        }
    }
    pressed = false;
}

void CellWidget::draw(const DrawArgs& args) {
    // Update press time
    if (pressed) {
        pressTime += APP->engine->getSampleTime() * 1000;  // Approximate
    }

    // Get cell state
    CellState state = CELL_EMPTY;
    if (module) {
        state = module->cells[row][col].state;
    }

    // Choose color based on state
    NVGcolor bgColor;
    switch (state) {
        case CELL_HAS_CONTENT: bgColor = LaunchpadColors::HAS_CONTENT; break;
        case CELL_PLAYING: bgColor = LaunchpadColors::PLAYING; break;
        case CELL_RECORDING: bgColor = LaunchpadColors::RECORDING; break;
        case CELL_QUEUED: bgColor = LaunchpadColors::QUEUED; break;
        case CELL_STOP_QUEUED: bgColor = LaunchpadColors::STOP_QUEUED; break;
        case CELL_RECORD_QUEUED: bgColor = LaunchpadColors::RECORD_QUEUED; break;
        default: bgColor = LaunchpadColors::EMPTY; break;
    }

    // Draw cell background with depth effect
    float x = 0, y = 0, w = box.size.x, h = box.size.y;

    // Outer shadow
    nvgBeginPath(args.vg);
    nvgRoundedRect(args.vg, x + 1, y + 1, w, h, 3);
    nvgFillColor(args.vg, nvgRGBA(0, 0, 0, 60));
    nvgFill(args.vg);

    // Main background
    nvgBeginPath(args.vg);
    nvgRoundedRect(args.vg, x, y, w, h, 3);
    nvgFillColor(args.vg, bgColor);
    nvgFill(args.vg);

    // Inner highlight (top-left)
    nvgBeginPath(args.vg);
    nvgRoundedRect(args.vg, x + 1, y + 1, w - 2, h / 2, 2);
    nvgFillColor(args.vg, nvgRGBA(255, 255, 255, 15));
    nvgFill(args.vg);

    // Draw waveform if has content
    if (module && (state == CELL_HAS_CONTENT || state == CELL_PLAYING || state == CELL_RECORDING || state == CELL_QUEUED || state == CELL_STOP_QUEUED)) {
        drawWaveform(args, module->cells[row][col]);
    }

    // Draw loop length indicator
    if (module && module->cells[row][col].loopClocks > 0) {
        char buf[16];
        snprintf(buf, sizeof(buf), "%d", module->cells[row][col].loopClocks);

        nvgFontSize(args.vg, 9);
        nvgFontFaceId(args.vg, APP->window->uiFont->handle);
        nvgTextAlign(args.vg, NVG_ALIGN_RIGHT | NVG_ALIGN_BOTTOM);
        nvgFillColor(args.vg, nvgRGBA(255, 255, 255, 180));
        nvgText(args.vg, w - 3, h - 2, buf, NULL);
    }

    // Border
    nvgBeginPath(args.vg);
    nvgRoundedRect(args.vg, x + 0.5f, y + 0.5f, w - 1, h - 1, 3);
    nvgStrokeColor(args.vg, nvgRGBA(0, 0, 0, 100));
    nvgStrokeWidth(args.vg, 1.0f);
    nvgStroke(args.vg);

    // Pressed effect
    if (pressed) {
        nvgBeginPath(args.vg);
        nvgRoundedRect(args.vg, x, y, w, h, 3);
        nvgFillColor(args.vg, nvgRGBA(255, 255, 255, 30));
        nvgFill(args.vg);
    }
}

void CellWidget::drawWaveform(const DrawArgs& args, CellData& cell) {
    // Use recordPosition during recording, recordedLength otherwise
    int length = (cell.state == CELL_RECORDING) ? cell.recordPosition : cell.recordedLength;
    if (length == 0) return;

    int displayWidth = (int)box.size.x - 8;
    cell.updateWaveformCache(displayWidth);

    // Choose waveform color
    NVGcolor waveColor;
    switch (cell.state) {
        case CELL_PLAYING: waveColor = LaunchpadColors::WAVE_PLAYING; break;
        case CELL_STOP_QUEUED: waveColor = LaunchpadColors::WAVE_PLAYING; break;  // Still playing
        case CELL_RECORDING: waveColor = LaunchpadColors::WAVE_RECORDING; break;
        default: waveColor = LaunchpadColors::WAVE_CONTENT; break;
    }

    float centerY = box.size.y / 2;
    float maxHeight = box.size.y / 2 - 4;  // Leave 4px margin top/bottom

    // Find max amplitude for auto-scaling
    float maxAmp = 0.001f;  // Minimum to avoid division by zero
    for (int i = 0; i < displayWidth; i++) {
        float absVal = std::abs(cell.waveformCache[i]);
        if (absVal > maxAmp) maxAmp = absVal;
    }

    // Draw actual waveform as connected line (auto-scaled)
    nvgBeginPath(args.vg);
    bool first = true;
    for (int i = 0; i < displayWidth; i++) {
        float voltage = cell.waveformCache[i];
        float y = centerY - (voltage / maxAmp) * maxHeight;  // Auto-scaled
        y = clamp(y, 2.f, box.size.y - 2.f);

        float x = 4 + i;
        if (first) {
            nvgMoveTo(args.vg, x, y);
            first = false;
        } else {
            nvgLineTo(args.vg, x, y);
        }
    }
    nvgStrokeColor(args.vg, waveColor);
    nvgStrokeWidth(args.vg, 1.0f);
    nvgStroke(args.vg);

    // Draw recording progress bar at bottom
    if (cell.state == CELL_RECORDING && cell.recordPosition > 0) {
        float progress = (float)cell.recordPosition / MAX_BUFFER_SIZE;
        float barWidth = progress * (box.size.x - 4);

        nvgBeginPath(args.vg);
        nvgRect(args.vg, 2, box.size.y - 3, barWidth, 2);
        nvgFillColor(args.vg, nvgRGBA(255, 100, 100, 200));
        nvgFill(args.vg);
    }

    // Draw playhead if playing (including STOP_QUEUED which continues until quantize)
    if ((cell.state == CELL_PLAYING || cell.state == CELL_STOP_QUEUED) && cell.recordedLength > 0) {
        float playPos = (float)cell.playPosition / cell.recordedLength;
        float x = 4 + playPos * displayWidth;

        nvgBeginPath(args.vg);
        nvgMoveTo(args.vg, x, 2);
        nvgLineTo(args.vg, x, box.size.y - 2);
        nvgStrokeColor(args.vg, nvgRGBA(255, 255, 255, 200));
        nvgStrokeWidth(args.vg, 1.5f);
        nvgStroke(args.vg);
    }
}

struct SpeedSlider : ui::Slider {
    Launchpad* launchpad;
    int cellRow, cellCol;

    struct SpeedQuantity : Quantity {
        Launchpad* launchpad;
        int cellRow, cellCol;

        SpeedQuantity(Launchpad* l, int r, int c) : launchpad(l), cellRow(r), cellCol(c) {}

        void setValue(float value) override {
            if (launchpad) {
                launchpad->cells[cellRow][cellCol].playbackSpeed = knobToSpeed(clamp(value, 0.0f, 1.0f));
                MetaModule::Patch::mark_patch_modified();
            }
        }
        float getValue() override {
            if (!launchpad) return 0.5f;
            return speedToKnob(launchpad->cells[cellRow][cellCol].playbackSpeed);
        }
        float getMinValue() override { return 0.0f; }
        float getMaxValue() override { return 1.0f; }
        float getDefaultValue() override { return 0.5f; }  // 1x speed
        std::string getLabel() override { return "Speed"; }
        std::string getUnit() override { return ""; }
        int getDisplayPrecision() override { return 2; }
        std::string getDisplayValueString() override {
            float speed = knobToSpeed(getValue());
            char buf[32];
            if (speed < 0) {
                snprintf(buf, sizeof(buf), "%.2fx (Rev)", speed);
            } else {
                snprintf(buf, sizeof(buf), "%.2fx", speed);
            }
            return buf;
        }
    };

    SpeedSlider(Launchpad* l, int r, int c) : launchpad(l), cellRow(r), cellCol(c) {
        quantity = new SpeedQuantity(l, r, c);
        box.size.x = 200.0f;
    }
    ~SpeedSlider() {
        delete quantity;
    }
};

// Playback speed menu of one cell (VCV opens it by right-clicking the cell)
static void addSpeedMenu(ui::Menu* menu, Launchpad* module, int row, int col) {
    if (module->cells[row][col].state == CELL_EMPTY) {
        menu->addChild(createMenuLabel("Empty cell"));  // Speed options only for cells with content
        return;
    }

    static const struct { const char* name; float speed; } speeds[] = {
        {"-8x (Reverse fast)", -8.0f},
        {"-4x", -4.0f},
        {"-2x", -2.0f},
        {"-1x (Reverse)", -1.0f},
        {"-0.5x", -0.5f},
        {"0.5x (Half)", 0.5f},
        {"1x (Normal)", 1.0f},
        {"2x (Double)", 2.0f},
        {"4x", 4.0f},
        {"8x (Fast)", 8.0f}
    };

    for (const auto& sp : speeds) {
        float speed = sp.speed;
        menu->addChild(createCheckMenuItem(sp.name, "",
            [module, row, col, speed]() { return module->cells[row][col].playbackSpeed == speed; },
            [module, row, col, speed]() {
                module->cells[row][col].playbackSpeed = speed;
                module->cells[row][col].playbackPhase = 0.0f;
                MetaModule::Patch::mark_patch_modified();
            }));
    }

    // Custom speed slider
    menu->addChild(new MenuSeparator);
    menu->addChild(new SpeedSlider(module, row, col));
}

// NOTE: WhiteBottomPanel40HP removed for MetaModule compatibility
// Background should be part of the panel PNG

struct LaunchpadWidget : ModuleWidget {
    // Fixed array instead of std::vector for MetaModule compatibility
    CellWidget* cellWidgets[64];  // 8x8 = 64 cells
    int cellWidgetCount = 0;

    LaunchpadWidget(Launchpad* module) {
        setModule(module);
        setPanel(createPanel(asset::plugin(pluginInstance, "Launchpad.png")));
        box.size = Vec(40 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT);

        // NOTE: Labels and white panel removed for MetaModule - use panel PNG

        // Clock, Reset, Quantize inputs
        addInput(createInputCentered<PJ301MPort>(Vec(475, 50), module, Launchpad::CLOCK_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(520, 50), module, Launchpad::RESET_INPUT));
        addParam(createParamCentered<RoundSmallBlackKnob>(Vec(565, 50), module, Launchpad::QUANTIZE_PARAM));

        // Stop All input and button
        addInput(createInputCentered<PJ301MPort>(Vec(20, 355), module, Launchpad::STOP_ALL_TRIG_INPUT));
        addParam(createParamCentered<VCVButton>(Vec(45, 355), module, Launchpad::STOP_ALL_PARAM));

        // Scene trigger inputs (above scene buttons)
        float cellStartX = 70;
        float cellSpacing = 44;
        for (int i = 0; i < 8; i++) {
            float x = cellStartX + i * cellSpacing;
            addInput(createInputCentered<PJ301MPort>(Vec(x, 48), module, Launchpad::SCENE_1_TRIG_INPUT + i));
        }

        // Scene buttons (aligned with cells)
        for (int i = 0; i < 8; i++) {
            float x = cellStartX + i * cellSpacing;
            addParam(createParamCentered<VCVButton>(Vec(x, 75), module, Launchpad::SCENE_1_PARAM + i));
        }

        // 8 rows
        float rowStartY = 100;
        float rowSpacing = 28;

        for (int r = 0; r < 8; r++) {
            float y = rowStartY + r * rowSpacing;

            // Row input
            addInput(createInputCentered<PJ301MPort>(Vec(27, y + 3), module, Launchpad::ROW_1_INPUT + r));

            // 8 cells per row
            for (int c = 0; c < 8; c++) {
                CellWidget* cellWidget = new CellWidget();
                cellWidget->module = module;
                cellWidget->row = r;
                cellWidget->col = c;
                cellWidget->box.pos = Vec(cellStartX + c * cellSpacing - 20, y - 11);
                cellWidget->box.size = Vec(40, 28);
                addChild(cellWidget);
                if (cellWidgetCount < 64) {
                    cellWidgets[cellWidgetCount++] = cellWidget;
                }
            }

            // Per-row knobs
            addParam(createParamCentered<RoundSmallBlackKnob>(Vec(430, y + 3), module, Launchpad::SEND_A_1_PARAM + r * 4));
            addParam(createParamCentered<RoundSmallBlackKnob>(Vec(468, y + 3), module, Launchpad::SEND_B_1_PARAM + r * 4));
            addParam(createParamCentered<RoundSmallBlackKnob>(Vec(506, y + 3), module, Launchpad::PAN_1_PARAM + r * 4));
            addParam(createParamCentered<RoundSmallBlackKnob>(Vec(544, y + 3), module, Launchpad::LEVEL_1_PARAM + r * 4));

            // Row output
            addOutput(createOutputCentered<PJ301MPort>(Vec(577, y + 3), module, Launchpad::ROW_1_OUTPUT + r));
        }

        // Bottom section - Send/Return/Mix outputs and inputs
        // Send A
        addOutput(createOutputCentered<PJ301MPort>(Vec(80, 355), module, Launchpad::SEND_A_L_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(110, 355), module, Launchpad::SEND_A_R_OUTPUT));

        // Return A
        addInput(createInputCentered<PJ301MPort>(Vec(155, 355), module, Launchpad::RETURN_A_L_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(185, 355), module, Launchpad::RETURN_A_R_INPUT));

        // Send B
        addOutput(createOutputCentered<PJ301MPort>(Vec(245, 355), module, Launchpad::SEND_B_L_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(275, 355), module, Launchpad::SEND_B_R_OUTPUT));

        // Return B
        addInput(createInputCentered<PJ301MPort>(Vec(330, 355), module, Launchpad::RETURN_B_L_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(360, 355), module, Launchpad::RETURN_B_R_INPUT));

        // Mix
        addOutput(createOutputCentered<PJ301MPort>(Vec(535, 355), module, Launchpad::MIX_L_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(565, 355), module, Launchpad::MIX_R_OUTPUT));
    }

    // MetaModule has no mouse on the cells: Load WAV / Playback Speed > Row > Column
    void appendContextMenu(ui::Menu* menu) override {
        Launchpad* module = dynamic_cast<Launchpad*>(this->module);
        if (!module) return;

        menu->addChild(new MenuSeparator);
        menu->addChild(createSubmenuItem("Load WAV", "", [module](ui::Menu* rowMenu) {
            for (int r = 0; r < 8; r++) {
                rowMenu->addChild(createSubmenuItem(string::f("Row %d", r + 1), "", [module, r](ui::Menu* colMenu) {
                    for (int c = 0; c < 8; c++) {
                        colMenu->addChild(createMenuItem(string::f("Column %d", c + 1), "", [module, r, c]() {
                            async_open_file("", "wav,WAV", "Load WAV", [module, r, c](char* path) {
                                if (path) {
                                    module->loadWaveToCell(r, c, path);
                                    free(path);
                                }
                            });
                        }));
                    }
                }));
            }
        }));
        menu->addChild(createSubmenuItem("Playback Speed", "", [module](ui::Menu* rowMenu) {
            for (int r = 0; r < 8; r++) {
                rowMenu->addChild(createSubmenuItem(string::f("Row %d", r + 1), "", [module, r](ui::Menu* colMenu) {
                    for (int c = 0; c < 8; c++) {
                        colMenu->addChild(createSubmenuItem(string::f("Column %d", c + 1), "", [module, r, c](ui::Menu* speedMenu) {
                            addSpeedMenu(speedMenu, module, r, c);
                        }));
                    }
                }));
            }
        }));
    }
};

Model* modelLaunchpad = createModel<Launchpad, LaunchpadWidget>("Launchpad");
