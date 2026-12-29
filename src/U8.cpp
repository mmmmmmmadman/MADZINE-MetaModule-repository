#include "plugin.hpp"
#include <algorithm>
#include <cmath>

struct U8 : Module {

    enum ParamId {
        LEVEL_PARAM,
        DUCK_LEVEL_PARAM,
        MUTE_PARAM,
        SOLO_PARAM,
        PARAMS_LEN
    };
    enum InputId {
        LEFT_INPUT,
        RIGHT_INPUT,
        DUCK_INPUT,
        LEVEL_CV_INPUT,
        MUTE_TRIG_INPUT,
        SOLO_TRIG_INPUT,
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
        MUTE_LIGHT,
        SOLO_LIGHT,
        LIGHTS_LEN
    };

    static constexpr int DELAY_BUFFER_SIZE = 2048;
    static constexpr int MAX_POLY = PORT_MAX_CHANNELS;  // MetaModule：一條線最多 4 聲道
    float delayBuffer[MAX_POLY][DELAY_BUFFER_SIZE] = {};
    int delayWriteIndex[MAX_POLY] = {};

    bool muteState = false;
    dsp::SchmittTrigger muteTrigger;
    bool soloState = false;
    dsp::SchmittTrigger soloTrigger;

    // Sidechain envelope follower 狀態（每個 poly channel 一份，0..1）
    float duckEnv[MAX_POLY] = {};
    float duckAttackCoeff = 0.0f;
    float duckReleaseCoeff = 0.0f;
    float duckCoeffSampleRate = 0.0f;

    U8() {
        config(PARAMS_LEN, INPUTS_LEN, OUTPUTS_LEN, LIGHTS_LEN);

        configParam(LEVEL_PARAM, 0.0f, 2.0f, 1.0f, "Level");
        configParam(DUCK_LEVEL_PARAM, 0.0f, 1.0f, 0.0f, "Duck Level");
        configSwitch(MUTE_PARAM, 0.0f, 1.0f, 0.0f, "Mute", {"Unmuted", "Muted"});
        configSwitch(SOLO_PARAM, 0.0f, 1.0f, 0.0f, "Solo", {"Off", "Solo"});

        configInput(LEFT_INPUT, "Left Audio");
        configInput(RIGHT_INPUT, "Right Audio");
        configInput(DUCK_INPUT, "Duck Signal");
        configInput(LEVEL_CV_INPUT, "Level CV");
        configInput(MUTE_TRIG_INPUT, "Mute Trigger");
        configInput(SOLO_TRIG_INPUT, "Solo Trigger");
        configInput(CHAIN_LEFT_INPUT, "Chain Left");
        configInput(CHAIN_RIGHT_INPUT, "Chain Right");

        configOutput(LEFT_OUTPUT, "Left Audio");
        configOutput(RIGHT_OUTPUT, "Right Audio");

        configLight(MUTE_LIGHT, "Mute Indicator");
        configLight(SOLO_LIGHT, "Solo Indicator");

        // Initialize delay buffers
        for (int c = 0; c < MAX_POLY; c++) {
            for (int i = 0; i < DELAY_BUFFER_SIZE; i++) {
                delayBuffer[c][i] = 0.0f;
            }
            delayWriteIndex[c] = 0;
        }
    }

    void onReset(const ResetEvent& e) override {
        Module::onReset(e);
        for (int c = 0; c < MAX_POLY; c++) {
            duckEnv[c] = 0.0f;
        }
    }

    void onSampleRateChange() override {
        for (int c = 0; c < MAX_POLY; c++) {
            duckEnv[c] = 0.0f;
        }
    }



    void process(const ProcessArgs& args) override {
        // Handle mute trigger (monophonic)
        if (inputs[MUTE_TRIG_INPUT].isConnected()) {
            if (muteTrigger.process(inputs[MUTE_TRIG_INPUT].getVoltage())) {
                muteState = !muteState;
                params[MUTE_PARAM].setValue(muteState ? 1.0f : 0.0f);
            }
        }

        // Handle solo trigger (monophonic)
        if (inputs[SOLO_TRIG_INPUT].isConnected()) {
            if (soloTrigger.process(inputs[SOLO_TRIG_INPUT].getVoltage())) {
                soloState = !soloState;
                params[SOLO_PARAM].setValue(soloState ? 1.0f : 0.0f);
            }
        }

        bool muted = params[MUTE_PARAM].getValue() > 0.5f;
        bool soloed = params[SOLO_PARAM].getValue() > 0.5f;

        // 跨模組 Solo 邏輯：檢查整個 chain 是否有任何軌道被 solo
        bool chainHasSolo = soloed;

        // 往左追蹤（使用硬編碼索引：U8 SOLO=3, ALEX SOLO=12+t, SHINJUKU SOLO=24+t）
        Module* mod = leftExpander.module;
        while (mod && !chainHasSolo) {
            if (mod->model == modelU8) {
                if (mod->params[3].getValue() > 0.5f) chainHasSolo = true; // SOLO_PARAM
            } else if (mod->model == modelALEXANDERPLATZ) {
                for (int t = 0; t < 4 && !chainHasSolo; t++) {
                    if (mod->params[12 + t].getValue() > 0.5f) chainHasSolo = true; // ALEX::SOLO_PARAM + t
                }
            } else if (mod->model == modelSHINJUKU) {
                for (int t = 0; t < 8 && !chainHasSolo; t++) {
                    if (mod->params[24 + t].getValue() > 0.5f) chainHasSolo = true; // SHINJUKU::SOLO_PARAM + t
                }
            } else {
                break; // 遇到非 mixer 模組停止
            }
            mod = mod->leftExpander.module;
        }

        // 往右追蹤
        mod = rightExpander.module;
        while (mod && !chainHasSolo) {
            if (mod->model == modelU8) {
                if (mod->params[3].getValue() > 0.5f) chainHasSolo = true;
            } else if (mod->model == modelALEXANDERPLATZ) {
                for (int t = 0; t < 4 && !chainHasSolo; t++) {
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

        // 如果 chain 有 solo 但自己沒有 solo，則視為 muted
        bool soloMuted = chainHasSolo && !soloed;
        if (soloMuted) {
            muted = true;
        }

        // 燈號：mute 燈在被 solo 靜音時也要亮起
        lights[MUTE_LIGHT].setBrightness((params[MUTE_PARAM].getValue() > 0.5f || soloMuted) ? 1.0f : 0.0f);
        lights[SOLO_LIGHT].setBrightness(soloed ? 1.0f : 0.0f);

        // Get polyphonic channel counts
        int leftChannels = inputs[LEFT_INPUT].getChannels();
        int rightChannels = inputs[RIGHT_INPUT].getChannels();
        int chainLeftChannels = inputs[CHAIN_LEFT_INPUT].getChannels();
        int chainRightChannels = inputs[CHAIN_RIGHT_INPUT].getChannels();

        // Determine output channel count
        int outputLeftChannels = std::max({leftChannels, chainLeftChannels, 1});
        int outputRightChannels = std::max({rightChannels, chainRightChannels, 1});

        // If left is connected but right isn't, use delay for stereo effect
        bool useDelay = inputs[LEFT_INPUT].isConnected() && !inputs[RIGHT_INPUT].isConnected();
        if (useDelay) {
            outputRightChannels = outputLeftChannels;
        }

        outputs[LEFT_OUTPUT].setChannels(outputLeftChannels);
        outputs[RIGHT_OUTPUT].setChannels(outputRightChannels);

        // Get duck and level parameters (can be polyphonic)
        int duckChannels = inputs[DUCK_INPUT].getChannels();
        int levelCvChannels = inputs[LEVEL_CV_INPUT].getChannels();

        float levelParam = params[LEVEL_PARAM].getValue();
        float duckAmount = params[DUCK_LEVEL_PARAM].getValue();

        // Sidechain envelope follower：全波整流 + attack/release 單極濾波
        // 接 audio 時取包絡而非瞬時電壓；接慢速 CV 時幾乎等同直通
        // 係數只隨取樣率變，快取以省 CPU
        if (args.sampleRate != duckCoeffSampleRate) {
            duckCoeffSampleRate = args.sampleRate;
            duckAttackCoeff = 1.0f - expf(-1.0f / (0.005f * args.sampleRate));
            duckReleaseCoeff = 1.0f - expf(-1.0f / (0.1f * args.sampleRate));
        }
        for (int c = 0; c < duckChannels; c++) {
            float rect = clamp(std::fabs(inputs[DUCK_INPUT].getVoltage(c)) / 10.0f, 0.0f, 1.0f);
            float coeff = (rect > duckEnv[c]) ? duckAttackCoeff : duckReleaseCoeff;
            duckEnv[c] += (rect - duckEnv[c]) * coeff;
        }
        for (int c = duckChannels; c < MAX_POLY; c++) {
            duckEnv[c] = 0.0f;
        }

        // Process left output channels
        for (int c = 0; c < outputLeftChannels; c++) {
            float leftInput = (c < leftChannels) ? inputs[LEFT_INPUT].getPolyVoltage(c) : 0.0f;
            float chainLeftInput = (c < chainLeftChannels) ? inputs[CHAIN_LEFT_INPUT].getPolyVoltage(c) : 0.0f;

            // Apply ducking (use matching channel or channel 0)
            float duckCV = 0.0f;
            if (inputs[DUCK_INPUT].isConnected()) {
                int duckChan = (c < duckChannels) ? c : 0;
                duckCV = duckEnv[duckChan];
            }
            float sidechainCV = clamp(1.0f - (duckCV * duckAmount * 3.0f), 0.0f, 1.0f);

            // Apply level control (±5V = 滿範圍)
            float level = levelParam;
            if (inputs[LEVEL_CV_INPUT].isConnected()) {
                int levelChan = (c < levelCvChannels) ? c : 0;
                float cvNorm = clamp(inputs[LEVEL_CV_INPUT].getPolyVoltage(levelChan) / 10.0f, -1.0f, 1.0f);
                // CV 直接加到旋鈕值上（以 1.0 為單位）
                level = levelParam + cvNorm;
                level = clamp(level, 0.0f, 2.0f);
            }

            leftInput *= level * sidechainCV;

            if (muted) {
                leftInput = 0.0f;
            }

            // 防爆音：限制輸出在 ±10V
            outputs[LEFT_OUTPUT].setVoltage(clamp(leftInput + chainLeftInput, -10.f, 10.f), c);
        }

        // Process right output channels
        for (int c = 0; c < outputRightChannels; c++) {
            float rightInput = 0.0f;

            if (useDelay && c < leftChannels) {
                // Use delay for right channel when only left is connected
                int delaySamples = (int)(0.02f * args.sampleRate);
                delaySamples = clamp(delaySamples, 1, DELAY_BUFFER_SIZE - 1);

                int readIndex = (delayWriteIndex[c] - delaySamples + DELAY_BUFFER_SIZE) % DELAY_BUFFER_SIZE;
                rightInput = delayBuffer[c][readIndex];

                // Store left input in delay buffer
                delayBuffer[c][delayWriteIndex[c]] = inputs[LEFT_INPUT].getPolyVoltage(c);
                delayWriteIndex[c] = (delayWriteIndex[c] + 1) % DELAY_BUFFER_SIZE;
            } else if (c < rightChannels) {
                rightInput = inputs[RIGHT_INPUT].getPolyVoltage(c);
            }

            float chainRightInput = (c < chainRightChannels) ? inputs[CHAIN_RIGHT_INPUT].getPolyVoltage(c) : 0.0f;

            // Apply ducking
            float duckCV = 0.0f;
            if (inputs[DUCK_INPUT].isConnected()) {
                int duckChan = (c < duckChannels) ? c : 0;
                duckCV = duckEnv[duckChan];
            }
            float sidechainCV = clamp(1.0f - (duckCV * duckAmount * 3.0f), 0.0f, 1.0f);

            // Apply level control (±5V = 滿範圍)
            float level = levelParam;
            if (inputs[LEVEL_CV_INPUT].isConnected()) {
                int levelChan = (c < levelCvChannels) ? c : 0;
                float cvNorm = clamp(inputs[LEVEL_CV_INPUT].getPolyVoltage(levelChan) / 10.0f, -1.0f, 1.0f);
                // CV 直接加到旋鈕值上（以 1.0 為單位）
                level = levelParam + cvNorm;
                level = clamp(level, 0.0f, 2.0f);
            }

            rightInput *= level * sidechainCV;

            if (muted) {
                rightInput = 0.0f;
            }

            // 防爆音：限制輸出在 ±10V
            outputs[RIGHT_OUTPUT].setVoltage(clamp(rightInput + chainRightInput, -10.f, 10.f), c);
        }
    }

    void processBypass(const ProcessArgs& args) override {
        int chainLeftChannels = inputs[CHAIN_LEFT_INPUT].getChannels();
        int chainRightChannels = inputs[CHAIN_RIGHT_INPUT].getChannels();

        outputs[LEFT_OUTPUT].setChannels(chainLeftChannels);
        outputs[RIGHT_OUTPUT].setChannels(chainRightChannels);

        for (int c = 0; c < chainLeftChannels; c++) {
            outputs[LEFT_OUTPUT].setVoltage(clamp(inputs[CHAIN_LEFT_INPUT].getPolyVoltage(c), -10.f, 10.f), c);
        }

        for (int c = 0; c < chainRightChannels; c++) {
            outputs[RIGHT_OUTPUT].setVoltage(clamp(inputs[CHAIN_RIGHT_INPUT].getPolyVoltage(c), -10.f, 10.f), c);
        }
    }
};

struct U8Widget : ModuleWidget {
    U8Widget(U8* module) {
        setModule(module);
        setPanel(createPanel(asset::plugin(pluginInstance, "U8.png")));
        
        box.size = Vec(4 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT);

        float centerX = box.size.x / 2;

        addInput(createInputCentered<PJ301MPort>(Vec(15, 59), module, U8::LEFT_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(centerX + 15, 59), module, U8::RIGHT_INPUT));

        addParam(createParamCentered<RoundBlackKnob>(Vec(centerX, 123), module, U8::LEVEL_PARAM));
        addInput(createInputCentered<PJ301MPort>(Vec(centerX, 161), module, U8::LEVEL_CV_INPUT));
        
        addParam(createParamCentered<RoundBlackKnob>(Vec(centerX, 216), module, U8::DUCK_LEVEL_PARAM));
        addInput(createInputCentered<PJ301MPort>(Vec(centerX, 254), module, U8::DUCK_INPUT));
        
        // Mute / Solo（座標照 VCV 2.9.0）
        addParam(createLightParamCentered<VCVLightLatch<MediumSimpleLight<RedLight>>>(Vec(15, 292), module, U8::MUTE_PARAM, U8::MUTE_LIGHT));
        addParam(createLightParamCentered<VCVLightLatch<MediumSimpleLight<GreenLight>>>(Vec(box.size.x - 15, 292), module, U8::SOLO_PARAM, U8::SOLO_LIGHT));
        addInput(createInputCentered<PJ301MPort>(Vec(15, 316), module, U8::MUTE_TRIG_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(box.size.x - 15, 316), module, U8::SOLO_TRIG_INPUT));
        
        addInput(createInputCentered<PJ301MPort>(Vec(15, 343), module, U8::CHAIN_LEFT_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(15, 368), module, U8::CHAIN_RIGHT_INPUT));
        
        addOutput(createOutputCentered<PJ301MPort>(Vec(centerX + 15, 343), module, U8::LEFT_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(centerX + 15, 368), module, U8::RIGHT_OUTPUT));
    }
};

Model* modelU8 = createModel<U8, U8Widget>("U8");