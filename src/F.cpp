// F — MAD REPEATER 的單段 expander。
//
// 致敬 Dale Emmerson 的 DHE Modules「Booster Stage / Stage」系列：
// 一段就是一段，level + curve + duration，接起來才是完整的包絡。
// 這個模組的存在理由完全來自那個想法。
// 模組本身是重寫的，但曲線公式 stageTaper()（widgets/StageCurve.hpp）
// 直接取自 DHE 的 sigmoid.hpp curve()：
//   Copyright 2018-2021 Dale H. Emery，MIT License。
// 出處與授權見 widgets/StageCurve.hpp。

#include "plugin.hpp"
#include "widgets/StageCurve.hpp"

// 模組比對用
extern Model* modelMADREPEATER;
extern Model* modelF;

using namespace madzine::stage;

// F：MAD REPEATER 的單段 expander。所有包絡運算都在左側的 MAD REPEATER 進行，
// 本模組只提供該段的參數與顯示狀態。
struct F : Module, StageExpanderBase {
    enum ParamIds {
        LEVEL_PARAM = STAGE_LEVEL_PARAM,
        CURVE_PARAM = STAGE_CURVE_PARAM,
        DURATION_PARAM = STAGE_DURATION_PARAM,
        SYNC_PARAM = STAGE_SYNC_PARAM,
        NUM_PARAMS = STAGE_NUM_PARAMS
    };
    enum InputIds {
        NUM_INPUTS
    };
    // 兩個輸出的電壓都由 host 每個 sample 直接寫入，F 自己不做包絡運算
    enum OutputIds {
        TRIG_OUTPUT = STAGE_TRIG_OUTPUT,
        OUT_OUTPUT = STAGE_ENV_OUTPUT,
        NUM_OUTPUTS = STAGE_NUM_OUTPUTS
    };
    enum LightIds {
        NUM_LIGHTS = STAGE_NUM_LIGHTS
    };

    int scanCounter = 0;
    static constexpr int SCAN_INTERVAL = 64;
    static constexpr int MAX_STAGES = 64;

    F() {
        config(NUM_PARAMS, NUM_INPUTS, NUM_OUTPUTS, NUM_LIGHTS);
        configParam(LEVEL_PARAM, 0.f, STAGE_MAX_LEVEL, 5.f, "Level", " V");
        configParam(CURVE_PARAM, -1.f, 1.f, 0.f, "Curve");
        configParam<StageDurationQuantity>(DURATION_PARAM, 0.f, 1.f, 0.5f, "Duration", " s",
                    STAGE_MAX_DURATION / STAGE_MIN_DURATION, STAGE_MIN_DURATION);
        dynamic_cast<StageDurationQuantity*>(paramQuantities[DURATION_PARAM])->syncParamId = SYNC_PARAM;
        configSwitch(SYNC_PARAM, 0.f, 1.f, 0.f, "Sync this stage to clock", {"Off", "On"});

        configOutput(TRIG_OUTPUT, "Stage start trigger");
        configOutput(OUT_OUTPUT, "Stage envelope");
    }

    // 往左掃描，中間必須全部是 F，直到遇到 MAD REPEATER 才算接上鏈
    bool scanChained() {
        Module* m = leftExpander.module;
        // MetaModule 的左右相接由使用者指定，不是由面板位置決定，所以加上步數上限；
        // 上限與 MAD REPEATER 的 MAX_STAGES 相同，超過的段 host 不會處理
        for (int i = 0; m && i < MAX_STAGES; i++) {
            if (m->model == modelMADREPEATER) return true;
            if (m->model == modelF) {
                m = m->leftExpander.module;
                continue;
            }
            return false;
        }
        return false;
    }

    void process(const ProcessArgs& args) override {
        if (++scanCounter >= SCAN_INTERVAL) {
            scanCounter = 0;
            bool chained = scanChained();
            stageDisp.chained = chained;
            // 與 host 斷開時自行清除顯示，避免停在最後一次收到的狀態
            if (!chained) {
                stageDisp.active = false;
                stageDisp.phase = 0.f;
                stageDisp.startVoltage = 0.f;
                stageDisp.endVoltage = params[LEVEL_PARAM].getValue();
                stageDisp.curvature = params[CURVE_PARAM].getValue();
            }
        }

        // 沒接 host 就沒人寫輸出，這裡自行維持「未運行 = 終點電壓」的定義
        if (!stageDisp.chained) {
            outputs[TRIG_OUTPUT].setVoltage(0.f);
            outputs[OUT_OUTPUT].setVoltage(params[LEVEL_PARAM].getValue());
        }
    }
};

struct FWidget : ModuleWidget {
    FWidget(F* module) {
        setModule(module);
        setPanel(createPanel(asset::plugin(pluginInstance, "F.png")));
        box.size = Vec(4 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT);

        float W = box.size.x;
        float centerX = W / 2.f;

        StageCurveDisplay* curveDisplay = new StageCurveDisplay(Vec(4, 34), Vec(52.96f, 96));
        curveDisplay->data = module ? &module->stageDisp : nullptr;
        addChild(curveDisplay);

        addParam(createParamCentered<RoundBlackKnob>(Vec(centerX, 172), module, F::LEVEL_PARAM));

        addParam(createParamCentered<RoundBlackKnob>(Vec(centerX, 219), module, F::CURVE_PARAM));

        addParam(createParamCentered<RoundBlackKnob>(Vec(centerX, 265), module, F::DURATION_PARAM));

        addParam(createParamCentered<CKSS>(Vec(centerX, 310), module, F::SYNC_PARAM));

        addOutput(createOutputCentered<PJ301MPort>(Vec(15, 362), module, F::TRIG_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(45, 362), module, F::OUT_OUTPUT));
    }
};

Model* modelF = createModel<F, FWidget>("F");
