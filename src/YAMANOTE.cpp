#include "plugin.hpp"

struct YAMANOTE : Module {
    enum ParamId {
        CH1_SEND_A_PARAM,
        CH1_SEND_B_PARAM,
        CH2_SEND_A_PARAM,
        CH2_SEND_B_PARAM,
        CH3_SEND_A_PARAM,
        CH3_SEND_B_PARAM,
        CH4_SEND_A_PARAM,
        CH4_SEND_B_PARAM,
        CH5_SEND_A_PARAM,
        CH5_SEND_B_PARAM,
        CH6_SEND_A_PARAM,
        CH6_SEND_B_PARAM,
        CH7_SEND_A_PARAM,
        CH7_SEND_B_PARAM,
        CH8_SEND_A_PARAM,
        CH8_SEND_B_PARAM,
        PARAMS_LEN
    };
    enum InputId {
        CH1_L_INPUT,
        CH1_R_INPUT,
        CH2_L_INPUT,
        CH2_R_INPUT,
        CH3_L_INPUT,
        CH3_R_INPUT,
        CH4_L_INPUT,
        CH4_R_INPUT,
        CH5_L_INPUT,
        CH5_R_INPUT,
        CH6_L_INPUT,
        CH6_R_INPUT,
        CH7_L_INPUT,
        CH7_R_INPUT,
        CH8_L_INPUT,
        CH8_R_INPUT,
        CHAIN_L_INPUT,
        CHAIN_R_INPUT,
        RETURN_A_L_INPUT,
        RETURN_A_R_INPUT,
        RETURN_B_L_INPUT,
        RETURN_B_R_INPUT,
        INPUTS_LEN
    };
    enum OutputId {
        SEND_A_L_OUTPUT,
        SEND_A_R_OUTPUT,
        SEND_B_L_OUTPUT,
        SEND_B_R_OUTPUT,
        MIX_L_OUTPUT,
        MIX_R_OUTPUT,
        OUTPUTS_LEN
    };
    enum LightId {
        LIGHTS_LEN
    };

    static constexpr int MAX_POLY = PORT_MAX_CHANNELS;  // MetaModule：一條線最多 4 聲道

    // Send 累積資料（供右側 YAMANOTE 透過 expander 讀取）
    float expanderSendAL[MAX_POLY] = {0};
    float expanderSendAR[MAX_POLY] = {0};
    float expanderSendBL[MAX_POLY] = {0};
    float expanderSendBR[MAX_POLY] = {0};
    int expanderSendChannels = 0;

    YAMANOTE() {
        config(PARAMS_LEN, INPUTS_LEN, OUTPUTS_LEN, LIGHTS_LEN);
        
        for (int i = 0; i < 8; ++i) {
            configParam(CH1_SEND_A_PARAM + i * 2, 0.0f, 1.0f, 0.0f, string::f("CH%d Send A", i + 1));
            configParam(CH1_SEND_B_PARAM + i * 2, 0.0f, 1.0f, 0.0f, string::f("CH%d Send B", i + 1));
            
            configInput(CH1_L_INPUT + i * 2, string::f("CH%d Left", i + 1));
            configInput(CH1_R_INPUT + i * 2, string::f("CH%d Right", i + 1));
        }
        
        configInput(CHAIN_L_INPUT, "Chain Left");
        configInput(CHAIN_R_INPUT, "Chain Right");
        configInput(RETURN_A_L_INPUT, "Return A Left");
        configInput(RETURN_A_R_INPUT, "Return A Right");
        configInput(RETURN_B_L_INPUT, "Return B Left");
        configInput(RETURN_B_R_INPUT, "Return B Right");
        
        configOutput(SEND_A_L_OUTPUT, "Send A Left");
        configOutput(SEND_A_R_OUTPUT, "Send A Right");
        configOutput(SEND_B_L_OUTPUT, "Send B Left");
        configOutput(SEND_B_R_OUTPUT, "Send B Right");
        configOutput(MIX_L_OUTPUT, "Mix Left");
        configOutput(MIX_R_OUTPUT, "Mix Right");
    }

    void process(const ProcessArgs& args) override {
        // Determine maximum polyphonic channels across all inputs
        int maxChannels = 1;

        // Check channel inputs
        for (int i = 0; i < 8; ++i) {
            int leftChannels = inputs[CH1_L_INPUT + i * 2].getChannels();
            int rightChannels = inputs[CH1_R_INPUT + i * 2].getChannels();
            maxChannels = std::max({maxChannels, leftChannels, rightChannels});
        }

        // Check return and chain inputs
        maxChannels = std::max({maxChannels,
            inputs[CHAIN_L_INPUT].getChannels(),
            inputs[CHAIN_R_INPUT].getChannels(),
            inputs[RETURN_A_L_INPUT].getChannels(),
            inputs[RETURN_A_R_INPUT].getChannels(),
            inputs[RETURN_B_L_INPUT].getChannels(),
            inputs[RETURN_B_R_INPUT].getChannels()
        });

        // Set output channels
        outputs[SEND_A_L_OUTPUT].setChannels(maxChannels);
        outputs[SEND_A_R_OUTPUT].setChannels(maxChannels);
        outputs[SEND_B_L_OUTPUT].setChannels(maxChannels);
        outputs[SEND_B_R_OUTPUT].setChannels(maxChannels);
        outputs[MIX_L_OUTPUT].setChannels(maxChannels);
        outputs[MIX_R_OUTPUT].setChannels(maxChannels);

        // 左側相鄰的 YAMANOTE（未相鄰時為 null）
        Module* leftMod = leftExpander.module;
        YAMANOTE* leftYam = (leftMod && leftMod->model == modelYAMANOTE) ? dynamic_cast<YAMANOTE*>(leftMod) : nullptr;

        // Process each polyphonic channel
        for (int c = 0; c < maxChannels; c++) {
            float sendAL = 0.0f, sendAR = 0.0f;
            float sendBL = 0.0f, sendBR = 0.0f;
            float mixL = 0.0f, mixR = 0.0f;

            // Process each input channel
            for (int i = 0; i < 8; ++i) {
                int leftChannels = inputs[CH1_L_INPUT + i * 2].getChannels();
                int rightChannels = inputs[CH1_R_INPUT + i * 2].getChannels();

                float inputL = 0.0f, inputR = 0.0f;

                // Get input voltages (use channel 0 if current channel doesn't exist)
                if (inputs[CH1_L_INPUT + i * 2].isConnected()) {
                    int useChan = (c < leftChannels) ? c : 0;
                    inputL = inputs[CH1_L_INPUT + i * 2].getPolyVoltage(useChan);
                }

                if (inputs[CH1_R_INPUT + i * 2].isConnected()) {
                    int useChan = (c < rightChannels) ? c : 0;
                    inputR = inputs[CH1_R_INPUT + i * 2].getPolyVoltage(useChan);
                } else if (inputs[CH1_L_INPUT + i * 2].isConnected()) {
                    // If only left is connected, use it for right as well
                    inputR = inputL;
                }

                float sendALevel = params[CH1_SEND_A_PARAM + i * 2].getValue();
                float sendBLevel = params[CH1_SEND_B_PARAM + i * 2].getValue();

                sendAL += inputL * sendALevel;
                sendAR += inputR * sendALevel;
                sendBL += inputL * sendBLevel;
                sendBR += inputR * sendBLevel;
            }

            // 從左邊 YAMANOTE 讀取 Send 累積信號（透過 Expander）
            float leftSendAL = 0.0f, leftSendAR = 0.0f;
            float leftSendBL = 0.0f, leftSendBR = 0.0f;
            if (leftYam && c < leftYam->expanderSendChannels) {
                leftSendAL = leftYam->expanderSendAL[c];
                leftSendAR = leftYam->expanderSendAR[c];
                leftSendBL = leftYam->expanderSendBL[c];
                leftSendBR = leftYam->expanderSendBR[c];
            }

            // Send 輸出 = 自己的 CH Send + 左邊累積的 Send
            float totalSendAL = sendAL + leftSendAL;
            float totalSendAR = sendAR + leftSendAR;
            float totalSendBL = sendBL + leftSendBL;
            float totalSendBR = sendBR + leftSendBR;

            // 防爆音：限制輸出在 ±10V
            totalSendAL = clamp(totalSendAL, -10.f, 10.f);
            totalSendAR = clamp(totalSendAR, -10.f, 10.f);
            totalSendBL = clamp(totalSendBL, -10.f, 10.f);
            totalSendBR = clamp(totalSendBR, -10.f, 10.f);

            outputs[SEND_A_L_OUTPUT].setVoltage(totalSendAL, c);
            outputs[SEND_A_R_OUTPUT].setVoltage(totalSendAR, c);
            outputs[SEND_B_L_OUTPUT].setVoltage(totalSendBL, c);
            outputs[SEND_B_R_OUTPUT].setVoltage(totalSendBR, c);

            // 儲存 Send 累積值供右邊 YAMANOTE 讀取
            expanderSendAL[c] = totalSendAL;
            expanderSendAR[c] = totalSendAR;
            expanderSendBL[c] = totalSendBL;
            expanderSendBR[c] = totalSendBR;

            // Process returns and chain
            float returnAL = 0.0f, returnAR = 0.0f;
            float returnBL = 0.0f, returnBR = 0.0f;
            float chainL = 0.0f, chainR = 0.0f;

            if (inputs[RETURN_A_L_INPUT].isConnected()) {
                int chanCount = inputs[RETURN_A_L_INPUT].getChannels();
                int useChan = (c < chanCount) ? c : 0;
                returnAL = inputs[RETURN_A_L_INPUT].getPolyVoltage(useChan);
            }

            if (inputs[RETURN_A_R_INPUT].isConnected()) {
                int chanCount = inputs[RETURN_A_R_INPUT].getChannels();
                int useChan = (c < chanCount) ? c : 0;
                returnAR = inputs[RETURN_A_R_INPUT].getPolyVoltage(useChan);
            }

            if (inputs[RETURN_B_L_INPUT].isConnected()) {
                int chanCount = inputs[RETURN_B_L_INPUT].getChannels();
                int useChan = (c < chanCount) ? c : 0;
                returnBL = inputs[RETURN_B_L_INPUT].getPolyVoltage(useChan);
            }

            if (inputs[RETURN_B_R_INPUT].isConnected()) {
                int chanCount = inputs[RETURN_B_R_INPUT].getChannels();
                int useChan = (c < chanCount) ? c : 0;
                returnBR = inputs[RETURN_B_R_INPUT].getPolyVoltage(useChan);
            }

            if (inputs[CHAIN_L_INPUT].isConnected()) {
                int chanCount = inputs[CHAIN_L_INPUT].getChannels();
                int useChan = (c < chanCount) ? c : 0;
                chainL = inputs[CHAIN_L_INPUT].getPolyVoltage(useChan);
            }

            if (inputs[CHAIN_R_INPUT].isConnected()) {
                int chanCount = inputs[CHAIN_R_INPUT].getChannels();
                int useChan = (c < chanCount) ? c : 0;
                chainR = inputs[CHAIN_R_INPUT].getPolyVoltage(useChan);
            }

            // Mix outputs（防爆音：限制在 ±10V）
            mixL = clamp(returnAL + returnBL + chainL, -10.f, 10.f);
            mixR = clamp(returnAR + returnBR + chainR, -10.f, 10.f);

            outputs[MIX_L_OUTPUT].setVoltage(mixL, c);
            outputs[MIX_R_OUTPUT].setVoltage(mixR, c);
        }

        // 供右側 YAMANOTE 讀取
        expanderSendChannels = maxChannels;
    }

    void processBypass(const ProcessArgs& args) override {
        int chainLeftChannels = inputs[CHAIN_L_INPUT].getChannels();
        int chainRightChannels = inputs[CHAIN_R_INPUT].getChannels();
        int maxChannels = std::max(chainLeftChannels, chainRightChannels);

        outputs[MIX_L_OUTPUT].setChannels(maxChannels);
        outputs[MIX_R_OUTPUT].setChannels(maxChannels);

        for (int c = 0; c < maxChannels; c++) {
            float chainL = (c < chainLeftChannels) ? inputs[CHAIN_L_INPUT].getPolyVoltage(c) : 0.0f;
            float chainR = (c < chainRightChannels) ? inputs[CHAIN_R_INPUT].getPolyVoltage(c) : 0.0f;

            outputs[MIX_L_OUTPUT].setVoltage(chainL, c);
            outputs[MIX_R_OUTPUT].setVoltage(chainR, c);
        }
    }
};

struct YAMANOTEWidget : ModuleWidget {
    YAMANOTEWidget(YAMANOTE* module) {
        setModule(module);
        setPanel(createPanel(asset::plugin(pluginInstance, "YAMANOTE.png")));
        
        box.size = Vec(8 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT);

        float startY = 52;
        float rowHeight = 33;
        
        for (int i = 0; i < 8; ++i) {
            float y = startY + i * rowHeight;
            
            addInput(createInputCentered<PJ301MPort>(Vec(15, y), module, YAMANOTE::CH1_L_INPUT + i * 2));
            addInput(createInputCentered<PJ301MPort>(Vec(45, y), module, YAMANOTE::CH1_R_INPUT + i * 2));
            addParam(createParamCentered<Trimpot>(Vec(75, y), module, YAMANOTE::CH1_SEND_A_PARAM + i * 2));
            addParam(createParamCentered<Trimpot>(Vec(105, y), module, YAMANOTE::CH1_SEND_B_PARAM + i * 2));
        }

        addOutput(createOutputCentered<PJ301MPort>(Vec(15, 315), module, YAMANOTE::SEND_A_L_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(45, 315), module, YAMANOTE::SEND_A_R_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(75, 315), module, YAMANOTE::SEND_B_L_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(105, 315), module, YAMANOTE::SEND_B_R_OUTPUT));
        
        addOutput(createOutputCentered<PJ301MPort>(Vec(105, 343), module, YAMANOTE::MIX_L_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(105, 368), module, YAMANOTE::MIX_R_OUTPUT));
        
        addInput(createInputCentered<PJ301MPort>(Vec(15, 343), module, YAMANOTE::CHAIN_L_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(15, 368), module, YAMANOTE::CHAIN_R_INPUT));
        
        addInput(createInputCentered<PJ301MPort>(Vec(45, 343), module, YAMANOTE::RETURN_A_L_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(45, 368), module, YAMANOTE::RETURN_A_R_INPUT));
        
        addInput(createInputCentered<PJ301MPort>(Vec(75, 343), module, YAMANOTE::RETURN_B_L_INPUT));
        addInput(createInputCentered<PJ301MPort>(Vec(75, 368), module, YAMANOTE::RETURN_B_R_INPUT));
    }
};

Model* modelYAMANOTE = createModel<YAMANOTE, YAMANOTEWidget>("YAMANOTE");