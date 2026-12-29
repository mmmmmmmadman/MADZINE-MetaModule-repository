#include "plugin.hpp"
#include <algorithm>
#include <cmath>
#include <initializer_list>

// 固定容量容器：MetaModule 的 process() 不可配置記憶體，介面與 VCV 版使用的 std::vector 相同
namespace {
template <typename T, int CAP>
struct FixedVec {
    T data[CAP] = {};
    int count = 0;

    FixedVec() {}
    FixedVec(int n, T value) { for (int i = 0; i < n && i < CAP; i++) push_back(value); }
    FixedVec(std::initializer_list<T> list) { for (T v : list) push_back(v); }

    void push_back(T value) { if (count < CAP) data[count++] = value; }
    void clear() { count = 0; }
    int size() const { return count; }
    bool empty() const { return count == 0; }
    T& operator[](int i) { return data[i]; }
    const T& operator[](int i) const { return data[i]; }
    T* begin() { return data; }
    T* end() { return data + count; }
    const T* begin() const { return data; }
    const T* end() const { return data + count; }
};
} // namespace

namespace {
struct DensityParamQuantity : ParamQuantity {
    std::string getDisplayValueString() override {
        float value = getValue();
        int primaryKnobs = (value < 0.2f) ? 2 : (value < 0.4f) ? 3 : (value < 0.6f) ? 4 : 5;
        return string::f("%d knobs", primaryKnobs);
    }
};

struct DivMultParamQuantity : ParamQuantity {
    std::string getDisplayValueString() override {
        int value = (int)std::round(getValue());
        if (value > 0) {
            return string::f("%dx", value + 1);
        } else if (value < 0) {
            return string::f("1/%dx", -value + 1);
        } else {
            return "1x";
        }
    }
};

FixedVec<bool, 32> generateMADDYEuclideanRhythm(int length, int fill, int shift) {
    FixedVec<bool, 32> pattern(length, false);
    if (fill == 0 || length == 0) return pattern;
    if (fill > length) fill = length;

    for (int i = 0; i < fill; ++i) {
        int index = (int)std::floor((float)i * length / fill);
        pattern[index] = true;
    }
    
    std::rotate(pattern.begin(), pattern.begin() + shift % length, pattern.end());
    return pattern;
}
} // namespace

struct MADDY : Module {

    enum ParamId {
        FREQ_PARAM,
        SWING_PARAM,
        LENGTH_PARAM,
        DECAY_PARAM,
        TRACK1_FILL_PARAM,
        TRACK1_DIVMULT_PARAM,
        TRACK2_FILL_PARAM,
        TRACK2_DIVMULT_PARAM,
        TRACK3_FILL_PARAM,
        TRACK3_DIVMULT_PARAM,
        K1_PARAM, K2_PARAM, K3_PARAM, K4_PARAM, K5_PARAM,
        MODE_PARAM, DENSITY_PARAM, CHAOS_PARAM, CLOCK_SOURCE_PARAM,
        PARAMS_LEN
    };
    enum InputId {
        RESET_INPUT,
        INPUTS_LEN
    };
    enum OutputId {
        CLK_OUTPUT,
        TRACK1_OUTPUT,
        TRACK2_OUTPUT,
        TRACK3_OUTPUT,
        CHAIN_12_OUTPUT,
        CHAIN_23_OUTPUT,
        CHAIN_123_OUTPUT,
        CV_OUTPUT,
        TRIG_OUTPUT,
        OUTPUTS_LEN
    };
    enum LightId {
        MODE_LIGHT_RED,
        MODE_LIGHT_GREEN,
        MODE_LIGHT_BLUE,
        CLOCK_SOURCE_LIGHT_RED,
        CLOCK_SOURCE_LIGHT_GREEN,
        CLOCK_SOURCE_LIGHT_BLUE,
        LIGHTS_LEN
    };

    float phase = 0.0f;
    float secondPhase = 0.0f;  // SwingLFO style second phase
    float prevResetTrigger = 0.0f;
    float lastFreqParam = -100.0f;
    float cachedFreq = 1.0f;
    dsp::PulseGenerator clockPulse;
    float prevSwingPulse = 0.0f;  // For detecting rising edge
    
    struct TrackState {
        int divMultValue = 0;
        int division = 1;
        int multiplication = 1;
        float dividedClockSeconds = 0.5f;
        float multipliedClockSeconds = 0.5f;
        float dividedProgressSeconds = 0.0f;
        float gateSeconds = 0.0f;
        int dividerCount = 0;
        bool shouldStep = false;
        bool prevMultipliedGate = false;
        
        int currentStep = 0;
        int length = 16;
        int fill = 4;
        int shift = 0;
        FixedVec<bool, 32> pattern;
        int patternLength = -1, patternFill = -1, patternShift = -1;
        bool gateState = false;
        dsp::PulseGenerator trigPulse;
        dsp::PulseGenerator patternTrigPulse;
        
        enum Phase {
            IDLE,
            ATTACK,
            DECAY
        };
        
        Phase envelopePhase = IDLE;
        float envelopeOutput = 0.0f;
        float envelopePhaseTime = 0.0f;
        float attackTime = 0.006f;
        float decayTime = 1.0f;
        float curve = 0.0f;
        float lastDecayParam = -1.0f;
        float currentDecayTime = 1.0f;
        float lastUsedDecayParam = 0.3f;
        bool justTriggered = false;
        bool startAtFirstStep = false;

        void reset(bool resetShift = true) {
            dividedProgressSeconds = 0.0f;
            dividerCount = 0;
            shouldStep = false;
            prevMultipliedGate = false;
            currentStep = 0;
            startAtFirstStep = true;
            if (resetShift) shift = 0;
            pattern.clear();
            gateState = false;
            envelopePhase = IDLE;
            envelopeOutput = 0.0f;
            envelopePhaseTime = 0.0f;
            lastDecayParam = -1.0f;
            currentDecayTime = 1.0f;
            lastUsedDecayParam = 0.3f;  
            justTriggered = false;
        }
        
        float applyCurve(float x, float curvature) {
            x = clamp(x, 0.0f, 1.0f);
            
            if (curvature == 0.0f) {
                return x;
            }
            
            float k = curvature;
            float abs_x = std::abs(x);
            float denominator = k - 2.0f * k * abs_x + 1.0f;
            
            if (std::abs(denominator) < 1e-6f) {
                return x;
            }
            
            return (x - k * x) / denominator;
        }
        
        void updateDivMult(int divMultParam) {
            divMultValue = divMultParam;
            if (divMultValue > 0) {
                division = 1;
                multiplication = divMultValue + 1;
            } else if (divMultValue < 0) {
                division = -divMultValue + 1;
                multiplication = 1;
            } else {
                division = 1;
                multiplication = 1;
            }
        }
        
        bool processClockDivMult(bool globalClock, float globalClockSeconds, float sampleTime) {
            dividedClockSeconds = globalClockSeconds * (float)division;
            multipliedClockSeconds = dividedClockSeconds / (float)multiplication;
            gateSeconds = std::max(0.001f, multipliedClockSeconds * 0.5f);
            
            if (globalClock) {
                if (dividerCount < 1) {
                    dividedProgressSeconds = 0.0f;
                } else {
                    dividedProgressSeconds += sampleTime;
                }
                ++dividerCount;
                if (dividerCount >= division) {
                    dividerCount = 0;
                }
            } else {
                dividedProgressSeconds += sampleTime;
            }
            
            shouldStep = false;
            if (dividedProgressSeconds < dividedClockSeconds) {
                float multipliedProgressSeconds = dividedProgressSeconds / multipliedClockSeconds;
                multipliedProgressSeconds -= (float)(int)multipliedProgressSeconds;
                multipliedProgressSeconds *= multipliedClockSeconds;
                
                bool currentMultipliedGate = multipliedProgressSeconds <= gateSeconds;
                
                if (currentMultipliedGate && !prevMultipliedGate) {
                    shouldStep = true;
                }
                prevMultipliedGate = currentMultipliedGate;
            }
            
            return shouldStep;
        }
        
        void stepTrack() {
               if (startAtFirstStep) {
                   currentStep = 0;
                   startAtFirstStep = false;
               } else {
                   currentStep = (currentStep + 1) % length;
               }
               gateState = !pattern.empty() && pattern[currentStep];
               if (gateState) {
                  trigPulse.trigger(0.001f);
                  envelopePhase = ATTACK;
                  envelopePhaseTime = 0.0f;
                  justTriggered = true;
                }
        }
        
       float processEnvelope(float sampleTime, float decayParam) {
    if (envelopePhase == ATTACK && envelopePhaseTime == 0.0f) {
        float sqrtDecay = std::pow(decayParam, 0.33f);
        float mappedDecay = rescale(sqrtDecay, 0.0f, 1.0f, 0.0f, 0.8f);
        curve = rescale(decayParam, 0.0f, 1.0f, -0.8f, -0.45f);
        currentDecayTime = std::pow(10.0f, (mappedDecay - 0.8f) * 5.0f);
        currentDecayTime = std::max(0.01f, currentDecayTime);
        lastUsedDecayParam = decayParam;
    }
    
    switch (envelopePhase) {
        case IDLE:
            envelopeOutput = 0.0f;
            break;
            
        case ATTACK:
            envelopePhaseTime += sampleTime;
            if (envelopePhaseTime >= attackTime) {
                envelopePhase = DECAY;
                envelopePhaseTime = 0.0f;
                envelopeOutput = 1.0f;
            } else {
                float t = envelopePhaseTime / attackTime;
                envelopeOutput = applyCurve(t, curve);
            }
            break;
            
        case DECAY:
            envelopePhaseTime += sampleTime;
            if (envelopePhaseTime >= currentDecayTime) {
                envelopeOutput = 0.0f;
                envelopePhase = IDLE;
                envelopePhaseTime = 0.0f;
            } else {
                float t = envelopePhaseTime / currentDecayTime;
                envelopeOutput = 1.0f - applyCurve(t, curve);
            }
            break;
    }
    
    envelopeOutput = clamp(envelopeOutput, 0.0f, 1.0f);
    return envelopeOutput * 10.0f;
}
    };
    TrackState tracks[3];

    struct ChainedSequence {
        int currentTrackIndex = 0;
        FixedVec<int, 4> trackIndices;
        int globalClockCount = 0;
        int trackStartClock[3] = {0, 0, 0};
        dsp::PulseGenerator chainTrigPulse;
	dsp::PulseGenerator clockPulse;

        
        void reset() {
            currentTrackIndex = 0;
            globalClockCount = 0;
            for (int i = 0; i < 3; ++i) {
                trackStartClock[i] = 0;
            }
            chainTrigPulse.reset();
	    clockPulse.reset();
        }
        
        int calculateTrackCycleClock(const TrackState& track) {
            return track.length * track.division / track.multiplication;
        }
        
        float processStep(TrackState tracks[], float sampleTime, bool globalClockTriggered, float decayParam, bool& chainTrigger) {
	    chainTrigger = false;
	    if (trackIndices.empty()) return 0.0f;
    
	    if (globalClockTriggered) {
	        globalClockCount++;
	    }
    
	    if (currentTrackIndex >= (int)trackIndices.size()) {
	        currentTrackIndex = 0;
	    }
    
	    int activeTrackIdx = trackIndices[currentTrackIndex];
	    if (activeTrackIdx < 0 || activeTrackIdx >= 3) {
	        return 0.0f;
	    }
    
	    TrackState& activeTrack = tracks[activeTrackIdx];
	    int trackCycleClock = calculateTrackCycleClock(activeTrack);
	    int elapsedClock = globalClockCount - trackStartClock[activeTrackIdx];
    
	    if (elapsedClock >= trackCycleClock) {
	        currentTrackIndex++;
	        if (currentTrackIndex >= (int)trackIndices.size()) {
	            currentTrackIndex = 0;
	        }
	        activeTrackIdx = trackIndices[currentTrackIndex];
	        trackStartClock[activeTrackIdx] = globalClockCount;
	        chainTrigger = true;
	        chainTrigPulse.trigger(0.001f);
	    }
    
	    chainTrigger = chainTrigger || chainTrigPulse.process(sampleTime) > 0.0f;
	if (tracks[activeTrackIdx].trigPulse.process(sampleTime) > 0.0f) {
	    clockPulse.trigger(0.001f);
	    }

	    return tracks[activeTrackIdx].envelopeOutput * 10.0f;
	}
    };
    ChainedSequence chain12, chain23, chain123;

    float globalClockSeconds = 0.5f;
    bool internalClockTriggered = false;
    bool patternClockTriggered = false;
    
    dsp::SchmittTrigger modeTrigger;
    dsp::SchmittTrigger clockSourceTrigger;
    dsp::PulseGenerator gateOutPulse;
    
    int currentStep = 0, sequenceLength = 16, stepToKnobMapping[64] = {};
    float previousVoltage = -999.0f;
    int modeValue = 1;
    int clockSourceValue = 0;

    // Custom pattern support
    FixedVec<int, 48> customPattern = {0,1,2,0,1,2,3,4,3,4,0,1,2,0,1,2,3,4,3,4,1,3,2,4,0,2,1,3,0,4,2,1};

    MADDY() {
        config(PARAMS_LEN, INPUTS_LEN, OUTPUTS_LEN, LIGHTS_LEN);
        
        configParam(FREQ_PARAM, -3.0f, 7.0f, 2.8073549270629883f, "Frequency", " Hz", 2.0f, 1.0f);
        configParam(SWING_PARAM, 0.0f, 1.0f, 0.0f, "Swing", "°", 0.0f, -90.0f, 180.0f);
        configParam(LENGTH_PARAM, 1.0f, 48.0f, 16.0f, "Length");
        getParamQuantity(LENGTH_PARAM)->snapEnabled = true;
        configParam(DECAY_PARAM, 0.0f, 1.0f, 0.30000001192092896f, "Decay");
        
        configParam(K1_PARAM, -10.0f, 10.0f, 0.0f, "K1", "V");
        configParam(K2_PARAM, -10.0f, 10.0f, 2.0f, "K2", "V");
        configParam(K3_PARAM, -10.0f, 10.0f, 4.0f, "K3", "V");
        configParam(K4_PARAM, -10.0f, 10.0f, 6.0f, "K4", "V");
        configParam(K5_PARAM, -10.0f, 10.0f, 8.0f, "K5", "V");
        
        configParam(MODE_PARAM, 0.0f, 2.0f, 1.0f, "Mode");
        getParamQuantity(MODE_PARAM)->snapEnabled = true;
        configParam(DENSITY_PARAM, 0.0f, 1.0f, 0.5f, "Density");
        delete paramQuantities[DENSITY_PARAM];
        DensityParamQuantity* densityQuantity = new DensityParamQuantity;
        densityQuantity->module = this;
        densityQuantity->paramId = DENSITY_PARAM;
        densityQuantity->minValue = 0.0f;
        densityQuantity->maxValue = 1.0f;
        densityQuantity->defaultValue = 0.5f;
        densityQuantity->name = "Density";
        paramQuantities[DENSITY_PARAM] = densityQuantity;
        configParam(CHAOS_PARAM, 0.0f, 1.0f, 0.0f, "Chaos", "%", 0.f, 100.f);
        configParam(CLOCK_SOURCE_PARAM, 0.0f, 6.0f, 0.0f, "Clock Source");
        getParamQuantity(CLOCK_SOURCE_PARAM)->snapEnabled = true;
        
        // Track 1 預設值
        configParam(TRACK1_FILL_PARAM, 0.0f, 100.0f, 100.0f, "T1 Fill", "%");
        configParam(TRACK1_DIVMULT_PARAM, -3.0f, 3.0f, 0.0f, "T1 Div/Mult");
        getParamQuantity(TRACK1_DIVMULT_PARAM)->snapEnabled = true;
        delete paramQuantities[TRACK1_DIVMULT_PARAM];
        paramQuantities[TRACK1_DIVMULT_PARAM] = new DivMultParamQuantity;
        paramQuantities[TRACK1_DIVMULT_PARAM]->module = this;
        paramQuantities[TRACK1_DIVMULT_PARAM]->paramId = TRACK1_DIVMULT_PARAM;
        paramQuantities[TRACK1_DIVMULT_PARAM]->minValue = -3.0f;
        paramQuantities[TRACK1_DIVMULT_PARAM]->maxValue = 3.0f;
        paramQuantities[TRACK1_DIVMULT_PARAM]->defaultValue = 0.0f;
        paramQuantities[TRACK1_DIVMULT_PARAM]->name = "T1 Div/Mult";
        paramQuantities[TRACK1_DIVMULT_PARAM]->snapEnabled = true;

        // Track 2 預設值
        configParam(TRACK2_FILL_PARAM, 0.0f, 100.0f, 100.0f, "T2 Fill", "%");
        configParam(TRACK2_DIVMULT_PARAM, -3.0f, 3.0f, 0.0f, "T2 Div/Mult");
        getParamQuantity(TRACK2_DIVMULT_PARAM)->snapEnabled = true;
        delete paramQuantities[TRACK2_DIVMULT_PARAM];
        paramQuantities[TRACK2_DIVMULT_PARAM] = new DivMultParamQuantity;
        paramQuantities[TRACK2_DIVMULT_PARAM]->module = this;
        paramQuantities[TRACK2_DIVMULT_PARAM]->paramId = TRACK2_DIVMULT_PARAM;
        paramQuantities[TRACK2_DIVMULT_PARAM]->minValue = -3.0f;
        paramQuantities[TRACK2_DIVMULT_PARAM]->maxValue = 3.0f;
        paramQuantities[TRACK2_DIVMULT_PARAM]->defaultValue = 0.0f;
        paramQuantities[TRACK2_DIVMULT_PARAM]->name = "T2 Div/Mult";
        paramQuantities[TRACK2_DIVMULT_PARAM]->snapEnabled = true;

        // Track 3 預設值
        configParam(TRACK3_FILL_PARAM, 0.0f, 100.0f, 100.0f, "T3 Fill", "%");
        configParam(TRACK3_DIVMULT_PARAM, -3.0f, 3.0f, 0.0f, "T3 Div/Mult");
        getParamQuantity(TRACK3_DIVMULT_PARAM)->snapEnabled = true;
        delete paramQuantities[TRACK3_DIVMULT_PARAM];
        paramQuantities[TRACK3_DIVMULT_PARAM] = new DivMultParamQuantity;
        paramQuantities[TRACK3_DIVMULT_PARAM]->module = this;
        paramQuantities[TRACK3_DIVMULT_PARAM]->paramId = TRACK3_DIVMULT_PARAM;
        paramQuantities[TRACK3_DIVMULT_PARAM]->maxValue = 3.0f;
        paramQuantities[TRACK3_DIVMULT_PARAM]->minValue = -3.0f;
        paramQuantities[TRACK3_DIVMULT_PARAM]->defaultValue = 0.0f;
        paramQuantities[TRACK3_DIVMULT_PARAM]->name = "T3 Div/Mult";
        paramQuantities[TRACK3_DIVMULT_PARAM]->snapEnabled = true;

        for (int i = 0; i < 3; ++i) {
            
            configOutput(TRACK1_OUTPUT + i, string::f("T%d Trigger", i+1));
        }
        
        configInput(RESET_INPUT, "Reset");
        configOutput(CLK_OUTPUT, "Clock");
        configOutput(CHAIN_12_OUTPUT, "Chain 1+2");
        configOutput(CHAIN_23_OUTPUT, "Chain 2+3");
        configOutput(CHAIN_123_OUTPUT, "Chain 1+2+3");
        configOutput(CV_OUTPUT, "CV");
        configOutput(TRIG_OUTPUT, "Trigger");
        
        configLight(MODE_LIGHT_RED, "Mode Red");
        configLight(MODE_LIGHT_GREEN, "Mode Green");
        configLight(MODE_LIGHT_BLUE, "Mode Blue");
        configLight(CLOCK_SOURCE_LIGHT_RED, "Clock Source Red");
        configLight(CLOCK_SOURCE_LIGHT_GREEN, "Clock Source Green");
        configLight(CLOCK_SOURCE_LIGHT_BLUE, "Clock Source Blue");

        chain12.trackIndices = {0, 1};
        chain23.trackIndices = {1, 2};
        chain123.trackIndices = {0, 1, 0, 2};
        
        generateMapping();
    }

    void generateMapping() {
        float density = params[DENSITY_PARAM].getValue();
        float chaos = params[CHAOS_PARAM].getValue();

        // sequenceLength 由 LENGTH_PARAM 決定（與 Euclidean 同步）
        sequenceLength = (int)params[LENGTH_PARAM].getValue();
        sequenceLength = clamp(sequenceLength, 1, 48);

        // density 只決定使用幾個旋鈕
        int primaryKnobs = (density < 0.2f) ? 2 : (density < 0.4f) ? 3 : (density < 0.6f) ? 4 : 5;
        
        for (int i = 0; i < 64; i++) stepToKnobMapping[i] = 0;
        
        switch (modeValue) {
            case 0:
                for (int i = 0; i < sequenceLength; i++) {
                    stepToKnobMapping[i] = i % primaryKnobs;
                }
                break;
            case 1: { // Custom - use customPattern
                int patternLen = customPattern.size();
                if (patternLen == 0) {
                    for (int i = 0; i < sequenceLength; i++) {
                        stepToKnobMapping[i] = i % primaryKnobs;
                    }
                } else {
                    for (int i = 0; i < sequenceLength; i++) {
                        int val = customPattern[i % patternLen];
                        stepToKnobMapping[i] = clamp(val % primaryKnobs, 0, primaryKnobs - 1);
                    }
                }
                break;
            }
            case 2: {
                int jumpPattern[5] = {0, 2, 4, 1, 3};
                for (int i = 0; i < sequenceLength; i++) {
                    stepToKnobMapping[i] = jumpPattern[i % 5] % primaryKnobs;
                }
                break;
            }
        }
        
        if (chaos > 0.0f) {
            int chaosSteps = (int)(chaos * sequenceLength * 0.5f);
            for (int i = 0; i < chaosSteps; i++) {
                int randomStep = random::u32() % sequenceLength;
                if (chaos > 0.5f && primaryKnobs < 5) {
                    // Select knobs outside the density range
                    stepToKnobMapping[randomStep] = primaryKnobs + (random::u32() % (5 - primaryKnobs));
                } else {
                    stepToKnobMapping[randomStep] = random::u32() % 5;
                }
            }
        }
    }

    void resetState(bool resetShift) {
        phase = 0.0f;
        secondPhase = 0.0f;
        prevSwingPulse = 0.0f;
        globalClockSeconds = 0.5f;
        for (int i = 0; i < 3; ++i) {
            tracks[i].reset(resetShift);
        }
        chain12.reset();
        chain23.reset();
        chain123.reset();

        currentStep = 0;
        generateMapping();
        previousVoltage = -999.0f;
    }

    void onReset() override {
        resetState(true);
    }

json_t* dataToJson() override {
        json_t* rootJ = json_object();
        json_object_set_new(rootJ, "modeValue", json_integer(modeValue));
        json_object_set_new(rootJ, "clockSourceValue", json_integer(clockSourceValue));

        // 儲存所有軌道的攻擊時間
        json_t* attackTimesJ = json_array();
        for (int i = 0; i < 3; ++i) {
            json_array_append_new(attackTimesJ, json_real(tracks[i].attackTime));
        }
        json_object_set_new(rootJ, "attackTimes", attackTimesJ);

	// 儲存所有軌道的 shift 設定
	json_t* shiftsJ = json_array();
	for (int i = 0; i < 3; ++i) {
   	 json_array_append_new(shiftsJ, json_integer(tracks[i].shift));
	}
	json_object_set_new(rootJ, "shifts", shiftsJ);

        // 儲存 customPattern
        json_t* customPatternJ = json_array();
        for (int step : customPattern) {
            json_array_append_new(customPatternJ, json_integer(step));
        }
        json_object_set_new(rootJ, "customPattern", customPatternJ);

        return rootJ;
    }

    void dataFromJson(json_t* rootJ) override {

   	 json_t* modeJ = json_object_get(rootJ, "modeValue");
	    if (modeJ) {
	        modeValue = json_integer_value(modeJ);
	        params[MODE_PARAM].setValue((float)modeValue);
    	}
    
    	json_t* clockSourceJ = json_object_get(rootJ, "clockSourceValue");
    	if (clockSourceJ) {
        	clockSourceValue = json_integer_value(clockSourceJ);
        	params[CLOCK_SOURCE_PARAM].setValue((float)clockSourceValue);
    	}
    
    	json_t* attackTimesJ = json_object_get(rootJ, "attackTimes");
    	if (attackTimesJ) {
        	for (int i = 0; i < 3; ++i) {
            	json_t* attackTimeJ = json_array_get(attackTimesJ, i);
            	if (attackTimeJ) {
                	tracks[i].attackTime = json_real_value(attackTimeJ);
            		}
        	}
    	}
    
    	json_t* shiftsJ = json_object_get(rootJ, "shifts");
    	if (shiftsJ) {
        	for (int i = 0; i < 3; ++i) {
            	json_t* shiftJ = json_array_get(shiftsJ, i);
            	if (shiftJ) {
                	tracks[i].shift = json_integer_value(shiftJ);
            		}
        	}
            }

        // 讀取 customPattern
        json_t* customPatternJ = json_object_get(rootJ, "customPattern");
        if (customPatternJ) {
            customPattern.clear();
            size_t arraySize = json_array_size(customPatternJ);
            for (size_t i = 0; i < arraySize; i++) {
                json_t* stepJ = json_array_get(customPatternJ, i);
                if (stepJ) {
                    customPattern.push_back(json_integer_value(stepJ));
                }
            }
        }
	}

    void process(const ProcessArgs& args) override {
        float freqParam = params[FREQ_PARAM].getValue();
        if (freqParam != lastFreqParam) {
            lastFreqParam = freqParam;
            cachedFreq = std::pow(2.0f, freqParam) * 1.0f;
        }
        float freq = cachedFreq;
        
        float swingParam = params[SWING_PARAM].getValue();
        float swing = clamp(swingParam, 0.0f, 1.0f);

        float resetTrigger = inputs[RESET_INPUT].getVoltage();
        if (resetTrigger >= 2.0f && prevResetTrigger < 2.0f) {
            resetState(false);
        }
        prevResetTrigger = resetTrigger;

        float deltaPhase = freq * args.sampleTime;
        phase += deltaPhase;
        if (phase >= 1.0f) {
            phase -= 1.0f;
        }

        // SwingLFO style: calculate second phase with swing offset
        float phaseOffset = (180.0f - swing * 90.0f) * M_PI / 180.0f;
        secondPhase = phase + (phaseOffset / (2.0f * M_PI));
        while (secondPhase >= 1.0f)
            secondPhase -= 1.0f;

        // Generate swing pulse (shape=0 → pulseWidth=0.01, mix=0.5)
        float pulseWidth = 0.01f;
        float mainPulse = (phase < pulseWidth) ? 10.0f : 0.0f;
        float secondPulse = (secondPhase < pulseWidth) ? 10.0f : 0.0f;
        float mixedPulse = (mainPulse * 0.5f + secondPulse * 0.5f) * 2.0f;  // Mix 50%, double output to 0-10V

        // Detect rising edge as clock trigger
        internalClockTriggered = false;
        if (mixedPulse > 0.0f && prevSwingPulse == 0.0f) {
            clockPulse.trigger(0.001f);
            internalClockTriggered = true;
            globalClockSeconds = 0.5f / freq;  // Approximate half period
        }
        prevSwingPulse = mixedPulse;

        float clockOutput = clockPulse.process(args.sampleTime) ? 10.0f : 0.0f;
        outputs[CLK_OUTPUT].setVoltage(clockOutput);

        int globalLength = (int)std::round(params[LENGTH_PARAM].getValue());
        globalLength = clamp(globalLength, 1, 32);
        
        float decayParam = params[DECAY_PARAM].getValue();

        for (int i = 0; i < 3; ++i) {
            TrackState& track = tracks[i];
            
            int divMultParam = (int)std::round(params[TRACK1_DIVMULT_PARAM + i * 2].getValue());
            track.updateDivMult(divMultParam);

            track.length = globalLength;

            float fillParam = params[TRACK1_FILL_PARAM + i * 2].getValue();
            float fillPercentage = clamp(fillParam, 0.0f, 100.0f);
            track.fill = (int)std::round((fillPercentage / 100.0f) * track.length);

            // 只在參數改變（或重置清空）時重算，結果與每個取樣重算相同
            if (track.pattern.empty() || track.length != track.patternLength || track.fill != track.patternFill || track.shift != track.patternShift) {
                track.pattern = generateMADDYEuclideanRhythm(track.length, track.fill, track.shift);
                track.patternLength = track.length;
                track.patternFill = track.fill;
                track.patternShift = track.shift;
            }

            bool trackClockTrigger = track.processClockDivMult(internalClockTriggered, globalClockSeconds, args.sampleTime);

            if (trackClockTrigger && !track.pattern.empty()) {
                track.stepTrack();
            }
            
            float envelopeOutput = track.processEnvelope(args.sampleTime, decayParam);
            outputs[TRACK1_OUTPUT + i].setVoltage(envelopeOutput);
        }
        
        bool chain12Trigger, chain23Trigger, chain123Trigger;
        float chain12Output = chain12.processStep(tracks, args.sampleTime, internalClockTriggered, decayParam, chain12Trigger);
        outputs[CHAIN_12_OUTPUT].setVoltage(chain12Output);
        
        float chain23Output = chain23.processStep(tracks, args.sampleTime, internalClockTriggered, decayParam, chain23Trigger);
        outputs[CHAIN_23_OUTPUT].setVoltage(chain23Output);
        
        float chain123Output = chain123.processStep(tracks, args.sampleTime, internalClockTriggered, decayParam, chain123Trigger);
        outputs[CHAIN_123_OUTPUT].setVoltage(chain123Output);
        
        if (modeTrigger.process(params[MODE_PARAM].getValue())) {
            modeValue = (modeValue + 1) % 3;
            params[MODE_PARAM].setValue((float)modeValue);
            generateMapping();
        }
        
        if (clockSourceTrigger.process(params[CLOCK_SOURCE_PARAM].getValue())) {
            clockSourceValue = (clockSourceValue + 1) % 7;
            params[CLOCK_SOURCE_PARAM].setValue((float)clockSourceValue);
        }
        
        lights[CLOCK_SOURCE_LIGHT_RED].setBrightness(0.0f);
        lights[CLOCK_SOURCE_LIGHT_GREEN].setBrightness(0.0f);
        lights[CLOCK_SOURCE_LIGHT_BLUE].setBrightness(0.0f);
        
        switch (clockSourceValue) {
            case 0:
                lights[CLOCK_SOURCE_LIGHT_RED].setBrightness(1.0f);
                break;
            case 1:
                lights[CLOCK_SOURCE_LIGHT_GREEN].setBrightness(1.0f);
                break;
            case 2:
                lights[CLOCK_SOURCE_LIGHT_BLUE].setBrightness(1.0f);
                break;
            case 3:
                lights[CLOCK_SOURCE_LIGHT_RED].setBrightness(1.0f);
                lights[CLOCK_SOURCE_LIGHT_GREEN].setBrightness(1.0f);
                break;
            case 4:
                lights[CLOCK_SOURCE_LIGHT_RED].setBrightness(1.0f);
                lights[CLOCK_SOURCE_LIGHT_BLUE].setBrightness(1.0f);
                break;
            case 5:
                lights[CLOCK_SOURCE_LIGHT_GREEN].setBrightness(1.0f);
                lights[CLOCK_SOURCE_LIGHT_BLUE].setBrightness(1.0f);
                break;
            case 6:
                lights[CLOCK_SOURCE_LIGHT_RED].setBrightness(1.0f);
                lights[CLOCK_SOURCE_LIGHT_GREEN].setBrightness(1.0f);
                lights[CLOCK_SOURCE_LIGHT_BLUE].setBrightness(1.0f);
                break;
        }
        
        patternClockTriggered = false;
	switch (clockSourceValue) {
	    case 0:
	        patternClockTriggered = internalClockTriggered;
	        break;
	    case 1:
	        patternClockTriggered = tracks[0].justTriggered;
	        tracks[0].justTriggered = false;
	        break;
	    case 2:
	        patternClockTriggered = tracks[1].justTriggered;
	        tracks[1].justTriggered = false;
	        break;
	    case 3:
	        patternClockTriggered = tracks[2].justTriggered;
	        tracks[2].justTriggered = false;
	        break;
	    case 4:
	        patternClockTriggered = chain12.clockPulse.process(args.sampleTime) > 0.0f;
	        break;
	    case 5:
	        patternClockTriggered = chain23.clockPulse.process(args.sampleTime) > 0.0f;
	        break;
	    case 6:
	        patternClockTriggered = chain123.clockPulse.process(args.sampleTime) > 0.0f;
	        break;
	}
        
        lights[MODE_LIGHT_RED].setBrightness(modeValue == 0 ? 1.0f : 0.0f);
        lights[MODE_LIGHT_GREEN].setBrightness(modeValue == 1 ? 1.0f : 0.0f);
        lights[MODE_LIGHT_BLUE].setBrightness(modeValue == 2 ? 1.0f : 0.0f);
        
        if (patternClockTriggered) {
            currentStep = (currentStep + 1) % sequenceLength;
            generateMapping();
            
            int newActiveKnob = stepToKnobMapping[currentStep];
            float newVoltage = params[K1_PARAM + newActiveKnob].getValue();
            
            if (newVoltage != previousVoltage) gateOutPulse.trigger(0.01f);
            previousVoltage = newVoltage;
        }
        
        int activeKnob = stepToKnobMapping[currentStep];
        outputs[CV_OUTPUT].setVoltage(params[K1_PARAM + activeKnob].getValue());
        outputs[TRIG_OUTPUT].setVoltage(gateOutPulse.process(args.sampleTime) ? 10.0f : 0.0f);
    }
};

namespace {
struct ModeParamQuantity : ParamQuantity {
    std::string getDisplayValueString() override {
        MADDY* module = dynamic_cast<MADDY*>(this->module);
        if (!module) return "Custom";

        switch (module->modeValue) {
            case 0: return "Sequential";
            case 1: return "Custom";
            case 2: return "Jump";
            default: return "Custom";
        }
    }
    
    std::string getLabel() override {
        return "Mode";
    }
};

struct ClockSourceParamQuantity : ParamQuantity {
    std::string getDisplayValueString() override {
        MADDY* module = dynamic_cast<MADDY*>(this->module);
        if (!module) return "LFO";
        
        switch (module->clockSourceValue) {
            case 0: return "LFO";
            case 1: return "T1";
            case 2: return "T2";
            case 3: return "T3";
            case 4: return "12";
            case 5: return "23";
            case 6: return "1213";
            default: return "LFO";
        }
    }
    
    std::string getLabel() override {
        return "Clock Source";
    }
};
} // namespace

struct MADDYWidget : ModuleWidget {
    MADDYWidget(MADDY* module) {
        setModule(module);
        setPanel(createPanel(asset::plugin(pluginInstance, "MADDY.png")));
        
        box.size = Vec(8 * RACK_GRID_WIDTH, RACK_GRID_HEIGHT);
        
        addInput(createInputCentered<PJ301MPort>(Vec(60, 52), module, MADDY::RESET_INPUT));

        addParam(createParamCentered<RoundSmallBlackKnob>(Vec(98, 52), module, MADDY::FREQ_PARAM));
        
        addParam(createParamCentered<RoundSmallBlackKnob>(Vec(60, 85), module, MADDY::SWING_PARAM));
        
        addOutput(createOutputCentered<PJ301MPort>(Vec(98, 85), module, MADDY::CLK_OUTPUT));
        
        addParam(createParamCentered<RoundBlackKnob>(Vec(20, 52), module, MADDY::LENGTH_PARAM));
        
        addParam(createParamCentered<RoundBlackKnob>(Vec(20, 85), module, MADDY::DECAY_PARAM));
        
        float trackY[3] = {107, 183, 259};
        
        for (int i = 0; i < 3; ++i) {
            float y = trackY[i];
            
            addParam(createParamCentered<RoundBlackKnob>(Vec(20, y + 20), module, MADDY::TRACK1_FILL_PARAM + i * 2));
            
            addParam(createParamCentered<RoundSmallBlackKnob>(Vec(20, y + 53), module, MADDY::TRACK1_DIVMULT_PARAM + i * 2));
        }
        
        float cvY[5] = {127, 172, 217, 262, 307};
        for (int i = 0; i < 5; ++i) {
            addParam(createParamCentered<RoundBlackKnob>(Vec(60, cvY[i] - 5), module, MADDY::K1_PARAM + i));
        }
        
        addChild(createLightCentered<MediumLight<RedGreenBlueLight>>(Vec(98, 116), module, MADDY::MODE_LIGHT_RED));
        addParam(createParamCentered<VCVButton>(Vec(98, 116), module, MADDY::MODE_PARAM));

        addParam(createParamCentered<RoundBlackKnob>(Vec(98, 154), module, MADDY::DENSITY_PARAM));
        
        addParam(createParamCentered<RoundBlackKnob>(Vec(98, 194), module, MADDY::CHAOS_PARAM));
        
        addOutput(createOutputCentered<PJ301MPort>(Vec(98, 234), module, MADDY::CV_OUTPUT));
        
        addOutput(createOutputCentered<PJ301MPort>(Vec(98, 274), module, MADDY::TRIG_OUTPUT));
        
        addChild(createLightCentered<MediumLight<RedGreenBlueLight>>(Vec(98, 308), module, MADDY::CLOCK_SOURCE_LIGHT_RED));
        addParam(createParamCentered<VCVButton>(Vec(98, 308), module, MADDY::CLOCK_SOURCE_PARAM));
        
        addOutput(createOutputCentered<PJ301MPort>(Vec(24, 343), module, MADDY::TRACK1_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(24, 368), module, MADDY::CHAIN_12_OUTPUT));
        
        addOutput(createOutputCentered<PJ301MPort>(Vec(64, 343), module, MADDY::TRACK2_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(64, 368), module, MADDY::CHAIN_23_OUTPUT));
        
        addOutput(createOutputCentered<PJ301MPort>(Vec(102, 343), module, MADDY::TRACK3_OUTPUT));
        addOutput(createOutputCentered<PJ301MPort>(Vec(102, 368), module, MADDY::CHAIN_123_OUTPUT));
        
        if (module) {
            delete module->paramQuantities[MADDY::MODE_PARAM];
            ModeParamQuantity* modeQuantity = new ModeParamQuantity;
            modeQuantity->module = module;
            modeQuantity->paramId = MADDY::MODE_PARAM;
            modeQuantity->minValue = 0.0f;
            modeQuantity->maxValue = 2.0f;
            modeQuantity->defaultValue = 1.0f;
            modeQuantity->name = "Mode";
            modeQuantity->snapEnabled = true;
            module->paramQuantities[MADDY::MODE_PARAM] = modeQuantity;

            delete module->paramQuantities[MADDY::CLOCK_SOURCE_PARAM];
            ClockSourceParamQuantity* clockSourceQuantity = new ClockSourceParamQuantity;
            clockSourceQuantity->module = module;
            clockSourceQuantity->paramId = MADDY::CLOCK_SOURCE_PARAM;
            clockSourceQuantity->minValue = 0.0f;
            clockSourceQuantity->maxValue = 6.0f;
            clockSourceQuantity->defaultValue = 0.0f;
            clockSourceQuantity->name = "Clock Source";
            clockSourceQuantity->snapEnabled = true;
            module->paramQuantities[MADDY::CLOCK_SOURCE_PARAM] = clockSourceQuantity;
        }
    }

   void appendContextMenu(Menu* menu) override {
        MADDY* module = getModule<MADDY>();
        if (!module) return;

        menu->addChild(new MenuSeparator);
        menu->addChild(createMenuLabel("Attack Time"));

        float currentAttackTime = module->tracks[0].attackTime;
        std::string currentLabel = string::f("Current: %.3fms", currentAttackTime * 1000.0f);
        menu->addChild(createMenuLabel(currentLabel));

        struct AttackTimeSlider : ui::Slider {
            struct AttackTimeQuantity : Quantity {
                MADDY* module;
                AttackTimeQuantity(MADDY* module) : module(module) {}
            
                void setValue(float value) override {
                    if (module) {
                        value = clamp(value, 0.0f, 1.0f);
                        float attackTime = rescale(value, 0.0f, 1.0f, 0.0005f, 0.020f);
                        for (int i = 0; i < 3; ++i) {
                            module->tracks[i].attackTime = attackTime;
                        }
                    }
                }
            
                float getValue() override {
                    if (module) {
                        return rescale(module->tracks[0].attackTime, 0.0005f, 0.020f, 0.0f, 1.0f);
                    }
                    return 0.3f;
                }
            
                float getMinValue() override { return 0.0f; }
                float getMaxValue() override { return 1.0f; }            
                float getDefaultValue() override { return 0.275f; }
                std::string getLabel() override { return "Attack Time"; }
                std::string getUnit() override { return " ms"; }
                std::string getDisplayValueString() override {
                    if (module) {
                        return string::f("%.2f", module->tracks[0].attackTime * 1000.0f);
                    }
                    return "6.00";
                }
            };
        
            AttackTimeSlider(MADDY* module) {
                box.size.x = 200.0f;
                quantity = new AttackTimeQuantity(module);
            }
        
            ~AttackTimeSlider() {
                delete quantity;
            }
        };

        AttackTimeSlider* slider = new AttackTimeSlider(module);
        
        menu->addChild(slider);

        // Shift 控制 - 修改為固定選單方式
        menu->addChild(new MenuSeparator);	
        menu->addChild(createMenuLabel("Shift Settings"));

        for (int trackId = 0; trackId < 3; trackId++) {
            std::string trackLabel = string::f("Track %d Shift", trackId + 1);
            menu->addChild(createMenuLabel(trackLabel));
            
            // 為每個軌道建立子選單
            struct TrackShiftMenu : MenuItem {
                MADDY* module;
                int trackIndex;
                
                TrackShiftMenu(MADDY* module, int trackIndex) : module(module), trackIndex(trackIndex) {
                    text = string::f("Track %d Shift", trackIndex + 1);
                    rightText = string::f("%d step", module ? module->tracks[trackIndex].shift : 0);
                }
                
                Menu* createChildMenu() override {
                    Menu* menu = new Menu();
                    
                    for (int shift = 0; shift <= 4; shift++) {
                        struct ShiftMenuItem : MenuItem {
                            MADDY* module;
                            int trackIndex;
                            int shiftValue;
                            
                            ShiftMenuItem(MADDY* module, int trackIndex, int shiftValue) 
                                : module(module), trackIndex(trackIndex), shiftValue(shiftValue) {
                                text = string::f("%d step", shiftValue);
                                if (module && module->tracks[trackIndex].shift == shiftValue) {
                                    rightText = CHECKMARK_STRING;
                                }
                            }
                            
                            void onAction(const event::Action& e) override {
                                if (module && trackIndex >= 0 && trackIndex < 3) {
                                    module->tracks[trackIndex].shift = shiftValue;
                                }
                            }
                        };
                        
                        menu->addChild(new ShiftMenuItem(module, trackIndex, shift));
                    }
                    
                    return menu;
                }
            };
            
            menu->addChild(new TrackShiftMenu(module, trackId));
        }

        // Custom Pattern
        menu->addChild(new MenuSeparator);
        menu->addChild(createMenuLabel("Custom Pattern (for Custom mode)"));

        // Show current pattern
        if (!module->customPattern.empty()) {
            std::string currentPattern = "Current: ";
            for (int step : module->customPattern) {
                currentPattern += std::to_string(step + 1);
            }
            menu->addChild(createMenuLabel(currentPattern));
        }


        // Reset Custom button
        struct ResetCustomItem : ui::MenuItem {
            MADDY* module;

            ResetCustomItem(MADDY* module) : module(module) {
                text = "Reset to Default";
            }

            void onAction(const event::Action& e) override {
                if (module) {
                    module->customPattern = {0,1,2,0,1,2,3,4,3,4,0,1,2,0,1,2,3,4,3,4,1,3,2,4,0,2,1,3,0,4,2,1};
                    module->generateMapping();
                }
            }
        };
        menu->addChild(new ResetCustomItem(module));

    }
}; 

Model* modelMADDY = createModel<MADDY, MADDYWidget>("MADDY");