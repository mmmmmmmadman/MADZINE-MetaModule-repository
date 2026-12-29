#include "plugin.hpp"
#include <algorithm>
#include <cmath>

// Biquad Peak EQ Filter (Audio EQ Cookbook)
struct AlexBiquadPeakEQ {
    float b0 = 1.f, b1 = 0.f, b2 = 0.f;
    float a1 = 0.f, a2 = 0.f;
    float z1 = 0.f, z2 = 0.f;

    void setParams(float sampleRate, float freq, float gainDb, float Q = 1.41f) {
        float A = std::pow(10.f, gainDb / 40.f);
        float w0 = 2.f * M_PI * freq / sampleRate;
        float cosw0 = std::cos(w0);
        float sinw0 = std::sin(w0);
        float alpha = sinw0 / (2.f * Q);
        float a0 = 1.f + alpha / A;
        b0 = (1.f + alpha * A) / a0;
        b1 = (-2.f * cosw0) / a0;
        b2 = (1.f - alpha * A) / a0;
        a1 = b1;
        a2 = (1.f - alpha / A) / a0;
    }

    float process(float in) {
        float w = in - a1 * z1 - a2 * z2;
        float out = b0 * w + b1 * z1 + b2 * z2;
        z2 = z1; z1 = w;
        return out;
    }

    void reset() { z1 = z2 = 0.f; }
};

static const int ALEX_TRACKS = 4;
static const int ALEX_EQ_BANDS = 8;
static const float ALEX_EQ_FREQS[ALEX_EQ_BANDS] = {63.f, 125.f, 250.f, 500.f, 1000.f, 2000.f, 4000.f, 8000.f};

static const char* ALEX_EQ_LABELS[ALEX_EQ_BANDS] = {"63", "125", "250", "500", "1K", "2K", "4K", "8K"};

struct ALEXANDERPLATZ : Module {

    enum ParamId {
        ENUMS(LEVEL_PARAM, ALEX_TRACKS),
        ENUMS(DUCK_PARAM, ALEX_TRACKS),
        ENUMS(MUTE_PARAM, ALEX_TRACKS),
        ENUMS(SOLO_PARAM, ALEX_TRACKS),
        ENUMS(EQ_PARAM, ALEX_EQ_BANDS),
        PARAMS_LEN
    };
    enum InputId {
        ENUMS(LEFT_INPUT, ALEX_TRACKS),
        ENUMS(RIGHT_INPUT, ALEX_TRACKS),
        ENUMS(LEVEL_CV_INPUT, ALEX_TRACKS),
        ENUMS(DUCK_INPUT, ALEX_TRACKS),
        ENUMS(MUTE_TRIG_INPUT, ALEX_TRACKS),
        ENUMS(SOLO_TRIG_INPUT, ALEX_TRACKS),
        CHAIN_LEFT_INPUT,
        CHAIN_RIGHT_INPUT,
        INPUTS_LEN
    };
    enum OutputId {
        LEFT_OUTPUT,
        RIGHT_OUTPUT,
        OUTPUTS_LEN
    };
    enum LightId {
        ENUMS(MUTE_LIGHT, ALEX_TRACKS),
        ENUMS(SOLO_LIGHT, ALEX_TRACKS),
        LIGHTS_LEN
    };

    static constexpr int MAX_POLY = PORT_MAX_CHANNELS;  // MetaModule：一條線最多 4 聲道
    static constexpr int DELAY_BUFFER_SIZE = 2048;

    // Haas effect delay buffer for mono-to-stereo (per track, per poly channel)
    float delayBuffer[ALEX_TRACKS][MAX_POLY][DELAY_BUFFER_SIZE] = {};
    int delayWriteIndex[ALEX_TRACKS][MAX_POLY] = {};

    bool muteState[ALEX_TRACKS] = {false};
    bool soloState[ALEX_TRACKS] = {false};
    dsp::SchmittTrigger muteTrigger[ALEX_TRACKS];
    dsp::SchmittTrigger soloTrigger[ALEX_TRACKS];

    // Sidechain envelope follower 狀態（每軌每個 poly channel 一份，0..1）
    float duckEnv[ALEX_TRACKS][MAX_POLY] = {};
    float duckAttackCoeff = 0.0f;
    float duckReleaseCoeff = 0.0f;
    float duckCoeffSampleRate = 0.0f;

    // EQ filters (per poly channel, stereo)
    AlexBiquadPeakEQ eqFiltersL[MAX_POLY][ALEX_EQ_BANDS];
    AlexBiquadPeakEQ eqFiltersR[MAX_POLY][ALEX_EQ_BANDS];
    float lastEqGains[ALEX_EQ_BANDS] = {0.f};
    float lastSampleRate = 0.f;

    ALEXANDERPLATZ() {
        config(PARAMS_LEN, INPUTS_LEN, OUTPUTS_LEN, LIGHTS_LEN);

        for (int t = 0; t < ALEX_TRACKS; t++) {
            configParam(LEVEL_PARAM + t, 0.0f, 2.0f, 1.0f, string::f("Track %d Level", t + 1));
            configParam(DUCK_PARAM + t, 0.0f, 1.0f, 0.0f, string::f("Track %d Duck", t + 1));
            configSwitch(MUTE_PARAM + t, 0.0f, 1.0f, 0.0f, string::f("Track %d Mute", t + 1), {"Unmuted", "Muted"});
            configSwitch(SOLO_PARAM + t, 0.0f, 1.0f, 0.0f, string::f("Track %d Solo", t + 1), {"Off", "Solo"});

            configInput(LEFT_INPUT + t, string::f("Track %d Left", t + 1));
            configInput(RIGHT_INPUT + t, string::f("Track %d Right", t + 1));
            configInput(LEVEL_CV_INPUT + t, string::f("Track %d Level CV", t + 1));
            configInput(DUCK_INPUT + t, string::f("Track %d Duck", t + 1));
            configInput(MUTE_TRIG_INPUT + t, string::f("Track %d Mute Trigger", t + 1));
            configInput(SOLO_TRIG_INPUT + t, string::f("Track %d Solo Trigger", t + 1));
        }

        configInput(CHAIN_LEFT_INPUT, "Chain Left");
        configInput(CHAIN_RIGHT_INPUT, "Chain Right");
        configOutput(LEFT_OUTPUT, "Mix Left");
        configOutput(RIGHT_OUTPUT, "Mix Right");

        // EQ parameters
        for (int b = 0; b < ALEX_EQ_BANDS; b++) {
            configParam(EQ_PARAM + b, -12.f, 12.f, 0.f, string::f("Master EQ %s Hz", ALEX_EQ_LABELS[b]), " dB");
        }
    }

    void resetDuckEnvelopes() {
        for (int t = 0; t < ALEX_TRACKS; t++) {
            for (int ch = 0; ch < MAX_POLY; ch++) {
                duckEnv[t][ch] = 0.0f;
            }
        }
    }

    void onReset(const ResetEvent& e) override {
        Module::onReset(e);
        resetDuckEnvelopes();
    }

    void onSampleRateChange() override {
        resetDuckEnvelopes();
    }

    void process(const ProcessArgs& args) override {
        int maxChannels = 1;
        for (int t = 0; t < ALEX_TRACKS; t++) {
            maxChannels = std::max(maxChannels, inputs[LEFT_INPUT + t].getChannels());
            maxChannels = std::max(maxChannels, inputs[RIGHT_INPUT + t].getChannels());
        }
        maxChannels = std::max(maxChannels, inputs[CHAIN_LEFT_INPUT].getChannels());
        maxChannels = std::max(maxChannels, inputs[CHAIN_RIGHT_INPUT].getChannels());

        outputs[LEFT_OUTPUT].setChannels(maxChannels);
        outputs[RIGHT_OUTPUT].setChannels(maxChannels);

        // Sidechain envelope follower：全波整流 + attack/release 單極濾波
        // 接 audio 時取包絡而非瞬時電壓；接慢速 CV 時幾乎等同直通
        // 放在主迴圈外，確保每個 sample 只推進一次，且不受 mute/solo 跳過影響
        // 係數只隨取樣率變，快取以省 CPU
        if (args.sampleRate != duckCoeffSampleRate) {
            duckCoeffSampleRate = args.sampleRate;
            duckAttackCoeff = 1.0f - expf(-1.0f / (0.005f * args.sampleRate));
            duckReleaseCoeff = 1.0f - expf(-1.0f / (0.1f * args.sampleRate));
        }
        for (int t = 0; t < ALEX_TRACKS; t++) {
            int duckChannels = inputs[DUCK_INPUT + t].getChannels();
            for (int ch = 0; ch < duckChannels; ch++) {
                float rect = clamp(std::fabs(inputs[DUCK_INPUT + t].getVoltage(ch)) / 10.0f, 0.0f, 1.0f);
                float coeff = (rect > duckEnv[t][ch]) ? duckAttackCoeff : duckReleaseCoeff;
                duckEnv[t][ch] += (rect - duckEnv[t][ch]) * coeff;
            }
            for (int ch = duckChannels; ch < MAX_POLY; ch++) {
                duckEnv[t][ch] = 0.0f;
            }
        }

        // 跨模組 Solo 邏輯：檢查整個 chain 是否有任何軌道被 solo
        bool chainHasSolo = false;
        for (int t = 0; t < ALEX_TRACKS && !chainHasSolo; t++) {
            if (params[SOLO_PARAM + t].getValue() > 0.5f) chainHasSolo = true;
        }

        // 往左追蹤（使用硬編碼索引：U8 SOLO=3, ALEX SOLO=12+t, SHINJUKU SOLO=24+t）
        Module* mod = leftExpander.module;
        while (mod && !chainHasSolo) {
            if (mod->model == modelU8) {
                if (mod->params[3].getValue() > 0.5f) chainHasSolo = true; // U8::SOLO_PARAM
            } else if (mod->model == modelALEXANDERPLATZ) {
                for (int t = 0; t < ALEX_TRACKS && !chainHasSolo; t++) {
                    if (mod->params[12 + t].getValue() > 0.5f) chainHasSolo = true; // SOLO_PARAM + t
                }
            } else if (mod->model == modelSHINJUKU) {
                for (int t = 0; t < 8 && !chainHasSolo; t++) {
                    if (mod->params[24 + t].getValue() > 0.5f) chainHasSolo = true; // SHINJUKU::SOLO_PARAM + t
                }
            } else {
                break;
            }
            mod = mod->leftExpander.module;
        }

        // 往右追蹤
        mod = rightExpander.module;
        while (mod && !chainHasSolo) {
            if (mod->model == modelU8) {
                if (mod->params[3].getValue() > 0.5f) chainHasSolo = true;
            } else if (mod->model == modelALEXANDERPLATZ) {
                for (int t = 0; t < ALEX_TRACKS && !chainHasSolo; t++) {
                    if (mod->params[12 + t].getValue() > 0.5f) chainHasSolo = true;
                }
            } else if (mod->model == modelSHINJUKU) {
                for (int t = 0; t < 8 && !chainHasSolo; t++) {
                    if (mod->params[24 + t].getValue() > 0.5f) chainHasSolo = true;
                }
            } else {
                break;
            }
            mod = mod->rightExpander.module;
        }

        for (int c = 0; c < maxChannels; c++) {
            float mixL = 0.0f;
            float mixR = 0.0f;

            for (int t = 0; t < ALEX_TRACKS; t++) {
                // Mute trigger 處理
                if (c == 0 && inputs[MUTE_TRIG_INPUT + t].isConnected()) {
                    if (muteTrigger[t].process(inputs[MUTE_TRIG_INPUT + t].getVoltage())) {
                        muteState[t] = !muteState[t];
                        params[MUTE_PARAM + t].setValue(muteState[t] ? 1.0f : 0.0f);
                    }
                }

                // Solo trigger 處理
                if (c == 0 && inputs[SOLO_TRIG_INPUT + t].isConnected()) {
                    if (soloTrigger[t].process(inputs[SOLO_TRIG_INPUT + t].getVoltage())) {
                        soloState[t] = !soloState[t];
                        params[SOLO_PARAM + t].setValue(soloState[t] ? 1.0f : 0.0f);
                    }
                }

                bool muted = params[MUTE_PARAM + t].getValue() > 0.5f;
                bool soloed = params[SOLO_PARAM + t].getValue() > 0.5f;
                bool soloMuted = chainHasSolo && !soloed;

                if (c == 0) {
                    // mute 燈在被 solo 靜音時也要亮起
                    lights[MUTE_LIGHT + t].setBrightness((muted || soloMuted) ? 1.0f : 0.0f);
                    lights[SOLO_LIGHT + t].setBrightness(soloed ? 1.0f : 0.0f);
                }

                // 如果 chain 有 solo 但此軌道沒有 solo，則跳過
                if (soloMuted) continue;
                if (muted) continue;

                float leftIn = inputs[LEFT_INPUT + t].getPolyVoltage(c);
                float rightIn;
                if (inputs[RIGHT_INPUT + t].isConnected()) {
                    rightIn = inputs[RIGHT_INPUT + t].getPolyVoltage(c);
                } else if (inputs[LEFT_INPUT + t].isConnected()) {
                    // Haas effect: 20ms delayed copy for stereo widening
                    int delaySamples = (int)(0.02f * args.sampleRate);
                    delaySamples = clamp(delaySamples, 1, DELAY_BUFFER_SIZE - 1);
                    int readIndex = (delayWriteIndex[t][c] - delaySamples + DELAY_BUFFER_SIZE) % DELAY_BUFFER_SIZE;
                    rightIn = delayBuffer[t][c][readIndex];
                    delayBuffer[t][c][delayWriteIndex[t][c]] = leftIn;
                    delayWriteIndex[t][c] = (delayWriteIndex[t][c] + 1) % DELAY_BUFFER_SIZE;
                } else {
                    rightIn = 0.0f;
                }

                float level = params[LEVEL_PARAM + t].getValue();
                if (inputs[LEVEL_CV_INPUT + t].isConnected()) {
                    float cv = clamp(inputs[LEVEL_CV_INPUT + t].getPolyVoltage(c) / 10.0f, -1.0f, 1.0f);
                    level = clamp(level + cv, 0.0f, 2.0f);
                }

                float duck = 1.0f;
                if (inputs[DUCK_INPUT + t].isConnected()) {
                    int duckChan = (inputs[DUCK_INPUT + t].getChannels() == 1) ? 0 : std::min(c, MAX_POLY - 1);
                    float duckCV = duckEnv[t][duckChan];
                    float duckAmount = params[DUCK_PARAM + t].getValue();
                    duck = clamp(1.0f - (duckCV * duckAmount * 3.0f), 0.0f, 1.0f);
                }

                mixL += leftIn * level * duck;
                mixR += rightIn * level * duck;

            }

            mixL += inputs[CHAIN_LEFT_INPUT].getPolyVoltage(c);
            mixR += inputs[CHAIN_RIGHT_INPUT].getPolyVoltage(c);

            // Apply EQ
            for (int b = 0; b < ALEX_EQ_BANDS; b++) {
                mixL = eqFiltersL[c][b].process(mixL);
                mixR = eqFiltersR[c][b].process(mixR);
            }

            // 防爆音：限制輸出在 ±10V
            outputs[LEFT_OUTPUT].setVoltage(clamp(mixL, -10.f, 10.f), c);
            outputs[RIGHT_OUTPUT].setVoltage(clamp(mixR, -10.f, 10.f), c);
        }

        // Update EQ filter coefficients when params change
        bool needsUpdate = (args.sampleRate != lastSampleRate);
        for (int b = 0; b < ALEX_EQ_BANDS; b++) {
            float gain = params[EQ_PARAM + b].getValue();
            if (gain != lastEqGains[b]) {
                needsUpdate = true;
                lastEqGains[b] = gain;
            }
        }
        if (needsUpdate) {
            lastSampleRate = args.sampleRate;
            for (int c = 0; c < MAX_POLY; c++) {
                for (int b = 0; b < ALEX_EQ_BANDS; b++) {
                    eqFiltersL[c][b].setParams(args.sampleRate, ALEX_EQ_FREQS[b], lastEqGains[b]);
                    eqFiltersR[c][b].setParams(args.sampleRate, ALEX_EQ_FREQS[b], lastEqGains[b]);
                }
            }
        }
    }
};

struct ALEXANDERPLATZWidget : ModuleWidget {
    ALEXANDERPLATZWidget(ALEXANDERPLATZ* module) {
        setModule(module);
        setPanel(createPanel(asset::plugin(pluginInstance, "ALEXANDERPLATZ.png")));
        box.size = Vec(16 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT);

        float trackWidth = 4 * RACK_GRID_WIDTH;

        for (int t = 0; t < ALEX_TRACKS; t++) {
            float trackX = t * trackWidth;
            float centerX = trackX + trackWidth / 2;

            // L/R inputs
            addInput(createInputCentered<PJ301MPort>(Vec(centerX - 15, 59), module, ALEXANDERPLATZ::LEFT_INPUT + t));
            addInput(createInputCentered<PJ301MPort>(Vec(centerX + 15, 59), module, ALEXANDERPLATZ::RIGHT_INPUT + t));

            // Level knob + CV
            addParam(createParamCentered<RoundBlackKnob>(Vec(centerX, 123), module, ALEXANDERPLATZ::LEVEL_PARAM + t));
            addInput(createInputCentered<PJ301MPort>(Vec(centerX, 161), module, ALEXANDERPLATZ::LEVEL_CV_INPUT + t));

            // Duck knob + CV
            addParam(createParamCentered<RoundBlackKnob>(Vec(centerX, 216), module, ALEXANDERPLATZ::DUCK_PARAM + t));
            addInput(createInputCentered<PJ301MPort>(Vec(centerX, 254), module, ALEXANDERPLATZ::DUCK_INPUT + t));

            // Mute / Solo buttons
            addParam(createLightParamCentered<VCVLightLatch<MediumSimpleLight<RedLight>>>(Vec(centerX - 15, 292), module, ALEXANDERPLATZ::MUTE_PARAM + t, ALEXANDERPLATZ::MUTE_LIGHT + t));
            addParam(createLightParamCentered<VCVLightLatch<MediumSimpleLight<GreenLight>>>(Vec(centerX + 15, 292), module, ALEXANDERPLATZ::SOLO_PARAM + t, ALEXANDERPLATZ::SOLO_LIGHT + t));
            addInput(createInputCentered<PJ301MPort>(Vec(centerX - 15, 316), module, ALEXANDERPLATZ::MUTE_TRIG_INPUT + t));
            addInput(createInputCentered<PJ301MPort>(Vec(centerX + 15, 316), module, ALEXANDERPLATZ::SOLO_TRIG_INPUT + t));
        }

        // Chain inputs
        addInput(createInputCentered<PJ301MPort>(Vec(15, 343), module, ALEXANDERPLATZ::CHAIN_LEFT_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(15, 368), module, ALEXANDERPLATZ::CHAIN_RIGHT_INPUT));

        // Mix outputs
        addOutput(createOutputCentered<PJ301MPort>(Vec(box.size.x - 15, 343), module, ALEXANDERPLATZ::LEFT_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(box.size.x - 15, 368), module, ALEXANDERPLATZ::RIGHT_OUTPUT));

        // EQ knobs
        float eqStartX = 38.f;
        float eqEndX = box.size.x - 38.f;
        float eqSpacing = (eqEndX - eqStartX) / (ALEX_EQ_BANDS - 1);
        for (int b = 0; b < ALEX_EQ_BANDS; b++) {
            float x = eqStartX + b * eqSpacing;
            addParam(createParamCentered<RoundSmallBlackKnob>(Vec(x, 355), module, ALEXANDERPLATZ::EQ_PARAM + b));
        }
    }
};

Model* modelALEXANDERPLATZ = createModel<ALEXANDERPLATZ, ALEXANDERPLATZWidget>("ALEXANDERPLATZ");
