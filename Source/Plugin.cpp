#include <JuceHeader.h>
#include "OutputMeter.h"
#include "MeterBallistics.h"
#include "GainLinkAttachment.h"
#include "LoudnessMatch.h"
#include "Inflator.h"

struct MatchState {
    std::atomic<float> db{0},inputLufs{0},outputLufs{0};
    std::atomic<bool> learned{false};
    void clear() { learned=false; db=0; inputLufs=0; outputLufs=0; }
};
namespace controls {
constexpr const char* ids[]{"input","effect","curve","output","clip","split","in","phase","os","link","match","original"};
constexpr const char* names[]{"Input","Effect","Curve","Output","Clip","Band Split","Effect In","Max Phase","Oversampling","Link Input / Output","Level Match","Original"};
constexpr float initial[]{.5f,0,.5f,1};
constexpr double span[]{24,100,100,12},offset[]{-12,0,-50,-12};
juce::String display(size_t i,double v) {
    return juce::String(v*span[i]+offset[i],2)+(i==1?" %":i==2?"":" dB");
}
double parse(size_t i,const juce::String& text) {
    return (text.getDoubleValue()-offset[i])/span[i];
}
}
class Processor final : public juce::AudioProcessor, private juce::Timer {
public:
    Processor() : AudioProcessor(BusesProperties()
        .withInput("Input",juce::AudioChannelSet::stereo(),true)
        .withOutput("Output",juce::AudioChannelSet::stereo(),true)),
        state(*this,nullptr,"YodoInflatorState",layout()) {

        for(size_t i=0;i<values.size();++i) values[i]=state.getRawParameterValue(controls::ids[i]);
        defaults=state.copyState();
        startTimerHz(10);
    }
    ~Processor() override { stopTimer(); }
    static juce::AudioProcessorValueTreeState::ParameterLayout layout() {
        juce::AudioProcessorValueTreeState::ParameterLayout p;

        for(size_t i=0;i<std::size(controls::ids);++i) {
            const juce::ParameterID id{controls::ids[i],1};
            const auto name=controls::names[i];
            if(i<4) {
                auto attributes=juce::AudioParameterFloatAttributes()
                    .withStringFromValueFunction([i](float v,int) { return controls::display(i,v); })
                    .withValueFromStringFunction([i](const juce::String& text) { return static_cast<float>(controls::parse(i,text)); });

                p.add(std::make_unique<juce::AudioParameterFloat>(id,name,juce::NormalisableRange<float>(0,1),controls::initial[i],attributes));
            } else if(i==8) {
                p.add(std::make_unique<juce::AudioParameterChoice>(id,name,juce::StringArray{"1x","2x","4x","8x"},0));
            } else p.add(std::make_unique<juce::AudioParameterBool>(id,name,i==6 || i==10));
        }
        return p;
    }
    void configure() {
        engine.configure(juce::roundToInt(values[8]->load()),values[7]->load()>.5f);
        if(getLatencySamples()!=engine.latency) setLatencySamples(engine.latency);
    }
    void prepareToPlay(double rate,int maxBlock) override {
        engine.prepare(rate); configure(); peaks[0]=0; peaks[1]=0;
        meterTimeoutSeconds.store(juce::jmax(.15,2.0*maxBlock/rate),std::memory_order_relaxed);
        meterSequence.fetch_add(1,std::memory_order_release);
        loudness.prepare(rate); learning=false; progress=0; command=0;
        gainSmooth.reset(rate,.02); blendSmooth.reset(rate,.005);
        gainSmooth.setCurrentAndTargetValue(targetGain());
        blendSmooth.setCurrentAndTargetValue(values[11]->load()>.5f?0.:1.);
    }

    template<class T> void process(juce::AudioBuffer<T>& b,bool bypass=false) {
        juce::ScopedNoDenormals guard;
        if(b.getNumChannels()<2) { b.clear(); return; }
        configure();
        handleCommand();
        engine.input=std::exp(static_cast<float>(std::log(10.f)*(24.*values[0]->load()-12.)/20.));
        engine.effect=values[1]->load();
        engine.shape=Shape(values[2]->load()-.5);
        engine.output=std::exp(static_cast<float>(std::log(10.f)*(12.*values[3]->load()-12.)/20.));
        engine.clip=values[4]->load()>.5f;
        engine.split=values[5]->load()>.5f;
        engine.enabled=values[6]->load()>.5f;
        const double blendTarget=values[11]->load()>.5f?0.:1.;
        if(comparisonChanged.exchange(false)) {
            gainSmooth.setCurrentAndTargetValue(targetGain());
            blendSmooth.setCurrentAndTargetValue(blendTarget);
        }
        gainSmooth.setTargetValue(targetGain());
        blendSmooth.setTargetValue(blendTarget);
        auto* left=b.getWritePointer(0);
        auto* right=b.getWritePointer(1);
        juce::Point<float> point;
        for(int i=0;i<b.getNumSamples();++i) {
            double l,r;
            const auto wetL=engine.tick(0,left[i],l);
            const auto wetR=engine.tick(1,right[i],r);
            // Publish one aligned pair per block, before the optional LUFS trim.
            if(std::abs(l)>std::abs(point.x)) point={static_cast<float>(l),static_cast<float>(wetL)};
            if(std::abs(r)>std::abs(point.x)) point={static_cast<float>(r),static_cast<float>(wetR)};
            if(!bypass && loudness.learning()) {
                loudness.sample(l,r,wetL,wetR);
                if(loudness.complete()) { finishLearn(); gainSmooth.setTargetValue(targetGain()); }
            }
            const double gain=gainSmooth.getNextValue(),mix=blendSmooth.getNextValue();
            left[i]=static_cast<T>(bypass?l:l*(1-mix)+wetL*gain*mix);
            right[i]=static_cast<T>(bypass?r:r*(1-mix)+wetR*gain*mix);
        }
        marker.store(point,std::memory_order_relaxed);
        progress=loudness.seconds();
        publishMeters(b);
    }
    void releaseResources() override { peaks[0]=0; peaks[1]=0; meterSequence.fetch_add(1,std::memory_order_release); }
    bool isBusesLayoutSupported(const BusesLayout& b) const override {
        return b.getMainInputChannelSet()==juce::AudioChannelSet::stereo()
            && b.getMainOutputChannelSet()==juce::AudioChannelSet::stereo();
    }
    template<class T> void publishMeters(juce::AudioBuffer<T>& b) {
        for(int c=0;c<2;++c) {
            const auto peak=static_cast<float>(b.getMagnitude(c,0,b.getNumSamples()));
            auto old=peaks[c].load(std::memory_order_relaxed);
            while(old<peak && !peaks[c].compare_exchange_weak(old,peak,std::memory_order_relaxed)) {}
        }
        meterSequence.fetch_add(1,std::memory_order_release);
    }
    void processBlock(juce::AudioBuffer<float>& b,juce::MidiBuffer&) override { process(b); }
    void processBlock(juce::AudioBuffer<double>& b,juce::MidiBuffer&) override { process(b); }
    void processBlockBypassed(juce::AudioBuffer<float>& b,juce::MidiBuffer&) override { process(b,true); }
    void processBlockBypassed(juce::AudioBuffer<double>& b,juce::MidiBuffer&) override { process(b,true); }
    bool supportsDoublePrecisionProcessing() const override { return true; }
    const juce::String getName() const override { return "YodoInflator"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 2.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram(int) override {}
    const juce::String getProgramName(int) override { return "Default"; }
    void changeProgramName(int,const juce::String&) override {}
    bool hasEditor() const override { return true; }
    juce::AudioProcessorEditor* createEditor() override;
    void saveComparison(int slot) {
        {
            const juce::ScopedLock lock(getCallbackLock());
            comparisons[static_cast<size_t>(slot)]=captureSound();
            savedComparisons.fetch_or(1u << slot);
            lastComparison=slot;
        }
        markComparisonChanged();
    }
    void recallComparison(int slot) {
        {
            // JUCE's VST3 wrapper uses this lock around processBlock.
            const juce::ScopedLock lock(getCallbackLock());
            const auto& saved=comparisons[static_cast<size_t>(slot)];
            if(!saved.isValid()) return;
            restoreSound(saved.createCopy());
            comparisonChanged=true;
            lastComparison=slot;
        }
        markComparisonChanged();
    }
    bool hasComparison(int slot) const { return (savedComparisons.load() & (1u << slot)) != 0; }
    int selectedComparison() const { return lastComparison.load(); }
    bool isBlind() const { return blind.load(); }
    void startBlind() {
        if(!hasComparison(0) || !hasComparison(1)) return;
        blindFirstSlot=random.nextInt(2);
        blind=true;
        selectBlind(0);
    }
    void selectBlind(int choice) {
        if(isBlind()) recallComparison(blindFirstSlot ^ choice);
    }
    int selectedBlindChoice() const { return selectedComparison() ^ blindFirstSlot; }
    void revealComparison() { blind=false; }

    void getStateInformation(juce::MemoryBlock& dst) override {
        juce::ValueTree saved;
        {
            const juce::ScopedLock lock(getCallbackLock());
            saved=captureSound();
            saved.setProperty("uiSize",uiSize.load(),nullptr);
            saved.setProperty("lastComparison",lastComparison.load(),nullptr);
            for(size_t i=0;i<comparisons.size();++i) {
                if(!comparisons[i].isValid()) continue;
                juce::ValueTree slot(slotTypes[i]);
                slot.appendChild(comparisons[i].createCopy(),nullptr);
                saved.appendChild(slot,nullptr);
            }
        }
        if(auto xml=saved.createXml()) copyXmlToBinary(*xml,dst);
    }
    void setStateInformation(const void* data,int size) override {
        if(auto xml=getXmlFromBinary(data,size); xml && xml->hasTagName(state.state.getType())) {
            auto restored=juce::ValueTree::fromXml(*xml);
            const juce::ScopedLock lock(getCallbackLock());
            for(size_t i=0;i<comparisons.size();++i) {
                const auto slot=restored.getChildWithName(slotTypes[i]);
                comparisons[i]=slot.getChildWithName(defaults.getType());
                if(slot.isValid()) restored.removeChild(slot,nullptr);
            }
            savedComparisons=(comparisons[0].isValid()?1u:0u) | (comparisons[1].isValid()?2u:0u);
            const auto selected=static_cast<int>(restored.getProperty("lastComparison",-1));
            lastComparison=selected>=0 && selected<2 && hasComparison(selected)?selected:-1;
            blind=false; comparisonChanged=false;
            uiSize=juce::jlimit(1,3,static_cast<int>(restored.getProperty("uiSize",2)));
            restored.removeProperty("uiSize",nullptr);
            restored.removeProperty("lastComparison",nullptr);
            restoreSound(restored);
        }
    }

    double targetGain() const {
        return match.learned.load() && values[10]->load()>.5f ? std::pow(10.,match.db.load()/20.) : 1.;
    }
    void requestLearn() { command=learning.load()?2:1; }
    void resetMatch() {
        const juce::ScopedLock lock(getCallbackLock());
        match.clear(); learning=false; progress=0; learnResult=0; command=4;
        matchRevision.fetch_add(1);
    }
    MatchState match;
    std::atomic<int> learnResult{0};
    std::atomic<bool> learning{false};
    std::atomic<float> progress{0};
    std::atomic<int> command{0};
    std::atomic<uint32_t> matchRevision{0};
    std::atomic<int> uiSize{2};
    juce::AudioProcessorValueTreeState state;
    std::atomic<juce::Point<float>> marker{juce::Point<float>{}};
    std::atomic<float> peaks[2]{};
    std::atomic<uint32_t> meterSequence{0};
    std::atomic<double> meterTimeoutSeconds{.15};
private:
    juce::ValueTree captureSound() {
        auto saved=state.copyState();
        saved.setProperty("matchDb",match.db.load(),nullptr);
        saved.setProperty("hasMatch",match.learned.load(),nullptr);
        saved.setProperty("inputLufs",match.inputLufs.load(),nullptr);
        saved.setProperty("outputLufs",match.outputLufs.load(),nullptr);
        return saved;
    }
    void restoreSound(juce::ValueTree restored) {
        for(const auto& child:defaults) {
            const auto id=child.getProperty("id");
            if(!restored.getChildWithProperty("id",id).isValid()) restored.addChild(child.createCopy(),-1,nullptr);
        }
        const auto db=static_cast<float>(restored.getProperty("matchDb",0.f));
        match.db=std::isfinite(db)?juce::jlimit(-24.f,24.f,db):0.f;
        match.learned=std::isfinite(db)&&static_cast<bool>(restored.getProperty("hasMatch",false));
        const auto in=static_cast<float>(restored.getProperty("inputLufs",0.f));
        const auto out=static_cast<float>(restored.getProperty("outputLufs",0.f));
        match.inputLufs=std::isfinite(in)?in:0.f; match.outputLufs=std::isfinite(out)?out:0.f;
        command=4; learning=false; progress=0; learnResult=0;
        state.replaceState(restored);
    }
    void markComparisonChanged() {
        updateHostDisplay(ChangeDetails{}.withNonParameterStateChanged(true));
    }

    static constexpr const char* slotTypes[]{"ComparisonA","ComparisonB"};
    std::array<juce::ValueTree,2> comparisons;
    std::atomic<unsigned> savedComparisons{0};
    std::atomic<int> lastComparison{-1};
    std::atomic<bool> blind{false},comparisonChanged{false};
    juce::Random random;
    int blindFirstSlot=0;

    void finishLearn() {
        const auto result=loudness.finish();
        if(result==LoudnessMatch::Result::success || result==LoudnessMatch::Result::limited) {
            match.db=static_cast<float>(loudness.trimDb);
            match.inputLufs=static_cast<float>(loudness.inputLufs); match.outputLufs=static_cast<float>(loudness.outputLufs);
            match.learned=true; matchRevision.fetch_add(1);
        }
        learnResult=static_cast<int>(result); learning=false;
    }

    void handleCommand() {
        switch(command.exchange(0)) {
            case 4: loudness.cancel(); learning=false; break;
            case 1: loudness.start(); learning=true; progress=0; learnResult=0; break;
            case 2: if(learning.load()) finishLearn(); break;
        }
    }
    void timerCallback() override {
        const auto revision=matchRevision.load();
        if(revision!=notifiedRevision) {
            notifiedRevision=revision;
            updateHostDisplay(ChangeDetails{}.withNonParameterStateChanged(true));
        }
    }
    LoudnessMatch loudness;
    juce::SmoothedValue<double> gainSmooth{1.},blendSmooth{1.};

    uint32_t notifiedRevision=0;
    Inflator engine;
    std::array<std::atomic<float>*,12> values{};
    juce::ValueTree defaults;
};

namespace style {
const juce::Colour cream{0xfff4eddb}, ink{0xff252b29}, gold{0xffd7ac61}, muted{0xff858b80};
class Look final : public juce::LookAndFeel_V4 {
public:
    Look() {
        setColour(juce::Slider::textBoxTextColourId, gold);
        setColour(juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        setColour(juce::Slider::textBoxBackgroundColourId, juce::Colour(0xff171d19));
        setColour(juce::TextEditor::highlightColourId, gold.withAlpha(.4f));
    }
    int getSliderThumbRadius(juce::Slider&) override { return 31; }
    void drawLinearSlider(juce::Graphics& g,int x,int y,int w,int h,float pos,float,float,
                          juce::Slider::SliderStyle,juce::Slider& slider) override {
        const float cx=static_cast<float>(x+w/2),top=static_cast<float>(y),height=static_cast<float>(h);
        const auto id=slider.getName();
        const int steps=(id=="Effect" || id=="Curve")?10:12;
        g.setFont(juce::FontOptions(12.f));
        for(int i=0;i<=steps;++i) {
            const float row=top+height*static_cast<float>(i)/static_cast<float>(steps);
            const bool major=id=="Curve" || i%2==0;
            const float len=major?17.f:8.f;
            g.setColour(cream.withAlpha(major?.7f:.32f));
            g.drawLine(cx-15-len,row,cx-15,row);
            g.drawLine(cx+15,row,cx+15+len,row);
            if(major) {
                const int v=id=="Input"?12-i*2:id=="Output"?-i:id=="Effect"?100-i*10:50-i*10;
                const auto label=(v>0 && id!="Effect"?"+":"")+juce::String(v);
                g.drawText(label,juce::roundToInt(cx)+39,juce::roundToInt(row)-8,43,16,juce::Justification::left);
            }
        }
        g.setColour(cream.withAlpha(.15f)); g.fillRoundedRectangle(cx-6,top-5,12,height+12,6);
        g.setColour(juce::Colour(0xff101613)); g.fillRoundedRectangle(cx-6,top-6,12,height+12,6);
        g.setColour(gold.withAlpha(.8f)); g.fillRoundedRectangle(cx-1.5f,pos,3,top+height-pos+2,1.5f);
        const juce::Rectangle<float> cap(cx-21,pos-26,42,52);
        g.setColour(juce::Colours::black.withAlpha(.55f)); g.fillRoundedRectangle(cap.expanded(1).translated(0,3),5);
        juce::ColourGradient metal(juce::Colour(0xff858b80),cx,pos-26,juce::Colour(0xff171d19),cx,pos+26,false);
        metal.addColour(.18,juce::Colour(0xff424a43));
        metal.addColour(.5,ink); metal.addColour(.83,juce::Colour(0xff4c554d));
        g.setGradientFill(metal); g.fillRoundedRectangle(cap,4);
        g.setColour(cream.withAlpha(.35f)); g.drawRoundedRectangle(cap,4,1);
        for(float offset:{-12.f,-7.f,7.f,12.f}) {
            g.setColour(ink.darker()); g.drawLine(cx-10,pos+offset,cx+10,pos+offset);
            g.setColour(cream.withAlpha(.22f)); g.drawLine(cx-10,pos+offset+1,cx+10,pos+offset+1);
        }
        g.setColour(gold); g.fillRect(cx-21,pos-1.5f,42.f,3.f);
    }
};
}

class Panel final : public juce::Component, private juce::Timer {
public:
    explicit Panel(Processor& p) : processor(p) {
        setLookAndFeel(&look);
        for(size_t i=0;i<faders.size();++i) {
            auto& slider=faders[i]; addAndMakeVisible(slider);
            slider.setSliderStyle(juce::Slider::LinearVertical);
            slider.setTextBoxStyle(juce::Slider::TextBoxAbove,false,115,23);
        }
        linkToggle.setButtonText("Link Input / Output");
        linkToggle.setName("Link Input / Output");
        linkToggle.setTooltip("Move Output by the opposite gain change when editing Input. Output edits set a new reference. Compensation stops at the output range limits.");
        linkToggle.setColour(juce::ToggleButton::textColourId,style::ink);
        linkToggle.setColour(juce::ToggleButton::tickColourId,style::ink);
        linkToggle.setColour(juce::ToggleButton::tickDisabledColourId,style::ink.withAlpha(.55f));
        addAndMakeVisible(linkToggle);
        for(auto* button:{&learnButton,&resetMatchButton,&enableMatchButton,&originalButton}) {
            addAndMakeVisible(*button);
            button->setColour(juce::TextButton::buttonColourId,style::ink.brighter(.15f));
            button->setColour(juce::TextButton::textColourOffId,style::cream);
        }
        learnButton.setComponentID("learnMatch"); resetMatchButton.setComponentID("resetMatch");
        enableMatchButton.setComponentID("matchEnabled"); originalButton.setComponentID("abOriginal");
        learnButton.onClick=[this] { processor.requestLearn(); refreshMatch(); };
        resetMatchButton.onClick=[this] { processor.resetMatch(); refreshMatch(); };
        enableMatchButton.setClickingTogglesState(true); originalButton.setClickingTogglesState(true);
        learnButton.setTooltip("Learn a fixed LUFS level match  from up to 15 seconds of audible audio. Finish after at least 3 seconds.");
        resetMatchButton.setTooltip("Clear only the learned adjustment. Inflator controls, linking and A/B remain as set.");
        enableMatchButton.setTooltip("Enable or disable the saved level match.");
        originalButton.setTooltip("Compare original input with the processed path, using a short crossfade. Original is delayed to match oversampling latency.");
        addAndMakeVisible(matchReadout); addAndMakeVisible(matchStatus);
        matchReadout.setComponentID("matchReadout"); matchStatus.setComponentID("matchStatus");
        matchReadout.setColour(juce::Label::textColourId,style::gold);
        matchReadout.setFont(juce::FontOptions(13.f)); matchReadout.setJustificationType(juce::Justification::right);
        matchStatus.setColour(juce::Label::textColourId,style::cream.withAlpha(.7f));
        matchStatus.setFont(juce::FontOptions(11.f));

        using namespace controls;
        for(size_t i=0;i<4;++i) {
            auto& slider=faders[i];
            slider.setName(names[i]);
            if(i==1 || i==2)
                attachments[i]=std::make_unique<juce::AudioProcessorValueTreeState::SliderAttachment>(processor.state,ids[i],slider);
            slider.textFromValueFunction=[i](double v){return display(i,v);};
            slider.valueFromTextFunction=[i](const juce::String& t){return parse(i,t);};
            slider.setDoubleClickReturnValue(true,initial[i]);
            slider.updateText();
            auto& button=switches[i];
            addAndMakeVisible(button);
            button.setButtonText(i==0?"Clip  0 dB":names[i+4]);
            button.setClickingTogglesState(true);
            button.setColour(juce::TextButton::buttonColourId,style::ink.brighter(.12f));
            button.setColour(juce::TextButton::buttonOnColourId,style::gold);
            button.setColour(juce::TextButton::textColourOffId,style::cream);
            button.setColour(juce::TextButton::textColourOnId,style::ink);
            toggles[i]=std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment>(processor.state,ids[i+4],button);
        }
        gainLinkAttachment=std::make_unique<GainLinkAttachment>(*processor.state.getParameter("input"),
            *processor.state.getParameter("output"),*processor.state.getParameter("link"),faders[0],faders[3],linkToggle);
        enableMatchAttachment=std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment>(processor.state,"match",enableMatchButton);
        originalAttachment=std::make_unique<juce::AudioProcessorValueTreeState::ButtonAttachment>(processor.state,"original",originalButton);
        refreshMatch();
        selector.setName("Oversampling");
        selector.addItemList({"1x","2x","4x","8x"},1);
        selector.setColour(juce::ComboBox::backgroundColourId,style::ink);
        selector.setColour(juce::ComboBox::textColourId,style::gold);
        selector.setColour(juce::ComboBox::outlineColourId,style::gold.withAlpha(.4f));
        addAndMakeVisible(selector);
        selectorAttachment=std::make_unique<juce::AudioProcessorValueTreeState::ComboBoxAttachment>(processor.state,"os",selector);
        reset.setComponentID("resetParameters");
        reset.setButtonText("RESET TO DEFAULT"); reset.setTooltip("Restore the JS Inflator controls to their defaults.");
        reset.onClick=[this] {

            for(size_t i=0;i<=8;++i) {
                auto* parameter=processor.state.getParameter(controls::ids[i]);
                parameter->beginChangeGesture(); parameter->setValueNotifyingHost(parameter->getDefaultValue()); parameter->endChangeGesture();
            }
        };
        addAndMakeVisible(reset);
        reset.setColour(juce::TextButton::buttonColourId,style::ink);
        reset.setColour(juce::TextButton::textColourOffId,style::gold);
        addAndMakeVisible(leftMeter); addAndMakeVisible(rightMeter);
        lastMeterSequence=processor.meterSequence.load(std::memory_order_acquire);
        for(int c=0;c<2;++c) {
            targets[static_cast<size_t>(c)]=processor.peaks[c].exchange(0,std::memory_order_relaxed);
            ballistics[static_cast<size_t>(c)].resetPeak(targets[static_cast<size_t>(c)]);
        }
        leftMeter.setLevelDb(ballistics[0].getLevelDb()); rightMeter.setLevelDb(ballistics[1].getLevelDb());
        lastMeterTime=juce::Time::getMillisecondCounterHiRes();
        addAndMakeVisible(sizeChoice);
        sizeChoice.setComponentID("uiSize"); sizeChoice.setName("Interface size");
        sizeChoice.setTooltip("Interface size: Small 75%, Medium 100%, or Large 125%.");
        sizeChoice.addItem("Small (75%)",1);
        sizeChoice.addItem("Medium (100%)",2);
        sizeChoice.addItem("Large (125%)",3);
        sizeChoice.setColour(juce::ComboBox::backgroundColourId,style::ink);
        sizeChoice.setColour(juce::ComboBox::textColourId,style::gold);
        sizeChoice.setColour(juce::ComboBox::outlineColourId,style::gold.withAlpha(.4f));
        sizeChoice.setSelectedId(processor.uiSize.load(),juce::dontSendNotification);
        sizeChoice.onChange=[this] {
            processor.uiSize=sizeChoice.getSelectedId();
            processor.updateHostDisplay(juce::AudioProcessor::ChangeDetails{}.withNonParameterStateChanged(true));
            if(sizeChanged) sizeChanged();
        };
        for(auto* button : {&slotA,&slotB,&saveA,&saveB,&blindCompare,&blindOne,&blindTwo,&reveal}) {
            addChildComponent(*button);
            button->setColour(juce::TextButton::buttonColourId,style::ink.brighter(.15f));
            button->setColour(juce::TextButton::buttonOnColourId,style::gold.darker(.15f));
            button->setColour(juce::TextButton::textColourOffId,style::cream);
            button->setColour(juce::TextButton::textColourOnId,style::ink);
        }
        slotA.setComponentID("recallA"); slotB.setComponentID("recallB");
        saveA.setComponentID("saveA"); saveB.setComponentID("saveB");
        blindCompare.setComponentID("blindCompare"); blindOne.setComponentID("blindOne"); blindTwo.setComponentID("blindTwo"); reveal.setComponentID("reveal");
        slotA.setTooltip("Recall saved settings and LUFS compensation from slot A.");
        slotB.setTooltip("Recall saved settings and LUFS compensation from slot B.");
        saveA.setTooltip("Save the current settings and learned LUFS compensation to slot A.");
        saveB.setTooltip("Save the current settings and learned LUFS compensation to slot B.");
        blindCompare.setTooltip("Save both slots first. Then listen with the settings and meters hidden.");
        const auto save=[this](int slot) { processor.saveComparison(slot); refreshComparison(); };
        const auto recall=[this](int slot) { processor.recallComparison(slot); refreshComparison(); refreshMatch(); };
        saveA.onClick=[save] { save(0); }; saveB.onClick=[save] { save(1); };
        slotA.onClick=[recall] { recall(0); }; slotB.onClick=[recall] { recall(1); };
        blindCompare.onClick=[this] { processor.startBlind(); refreshComparison(); };
        blindOne.onClick=[this] { processor.selectBlind(0); refreshComparison(); };
        blindTwo.onClick=[this] { processor.selectBlind(1); refreshComparison(); };
        reveal.onClick=[this] { processor.revealComparison(); refreshComparison(); refreshMatch(); };
        refreshComparison();
        setSize(980,832); startTimerHz(60);
    }
    ~Panel() override { stopTimer(); setLookAndFeel(nullptr); }
    std::function<void()> sizeChanged;
    static constexpr int centres[]{131,324,656,849};
    void resized() override {
        sizeChoice.setBounds(750,10,180,26);

        for(int i=0;i<4;++i) {
            faders[static_cast<size_t>(i)].setBounds(centres[i]-85,379,170,316);
            switches[static_cast<size_t>(i)].setBounds(430,412+i*47,120,34);
        }
        leftMeter.setBounds(48,139,365,182);
        rightMeter.setBounds(567,139,365,182);
        linkToggle.setBounds(540,14,200,24);

        selector.setBounds(430,608,120,32);
        switches[3].setBounds(430,649,120,32);
        reset.setBounds(335,50,175,30);
        slotA.setBounds(540,54,36,23); saveA.setBounds(581,54,58,23);
        slotB.setBounds(649,54,36,23); saveB.setBounds(690,54,58,23);
        blindCompare.setBounds(770,54,160,23);
        blindOne.setBounds(339,397,82,38); blindTwo.setBounds(433,397,82,38); reveal.setBounds(527,397,114,38);
        learnButton.setBounds(48,731,140,28); resetMatchButton.setBounds(200,731,110,28);
        enableMatchButton.setBounds(322,731,110,28); originalButton.setBounds(444,731,140,28);
        matchReadout.setBounds(602,731,330,28); matchStatus.setBounds(48,766,884,20);
    }
    void paint(juce::Graphics& g) override {
        using namespace style;
        if(blindVisible) { g.fillAll(ink); return; }
        g.fillAll(cream);
        g.setColour(ink); g.setFont(juce::FontOptions(11.f));
        g.drawText("YODO AUDIO    /    JS INFLATOR DSP",32,17,650,20,juce::Justification::left);
        g.setFont(juce::FontOptions(40.f)); g.drawText("YodoInflator",30,40,440,55,juce::Justification::left);
        g.setGradientFill(juce::ColourGradient(juce::Colour(0xff343d36),0,108,juce::Colour(0xff1b2420),0,792,false));
        g.fillRoundedRectangle(16,108,948,682,16);
        g.setColour(gold.withAlpha(.2f)); g.drawRoundedRectangle({17.f,109.f,946.f,680.f},15,1);
        for(float x:{30.f,950.f}) for(float y:{122.f,776.f}) {
            g.setColour(juce::Colour(0xff111a15)); g.fillEllipse(x-4,y-4,8,8);
            g.setColour(juce::Colour(0xff646c5b)); g.drawLine(x-2,y+1,x+2,y-1,1);
        }

        drawTransfer(g);
        g.setColour(gold); g.setFont(juce::FontOptions(11.f));
        g.drawText("OVERSAMPLING",420,581,140,20,juce::Justification::centred);
        g.setColour(cream); g.setFont(juce::FontOptions(17.f));
        for(int i=0;i<4;++i)
            g.drawText(juce::String(controls::names[i]).toUpperCase(),centres[i]-85,348,170,25,juce::Justification::centred);
        g.setColour(cream.withAlpha(.15f));
        for(int x:{227,753}) g.drawVerticalLine(x,347,689);
        g.drawHorizontalLine(571,430,550);
        g.drawHorizontalLine(711,48,932);
        g.setColour(ink); g.setFont(juce::FontOptions(12.f));
        g.drawText("JS Inflator by Kiriki-liszt   /   Independent studio edition",32,798,650,24,juce::Justification::left);
        g.drawText("STEREO  /  FLOAT / DOUBLE",700,798,248,24,juce::Justification::right);
    }
private:
    void drawTransfer(juce::Graphics& g) {
        using namespace style;
        const double drive=std::pow(10.,(24*faders[0].getValue()-12)/20.);
        const double trim=std::pow(10.,(12*faders[3].getValue()-12)/20.);
        const Shape shape(faders[2].getValue()-.5);
        const double amount=switches[2].getToggleState()?faders[1].getValue():0.;
        const bool clip=switches[0].getToggleState(),split=switches[1].getToggleState();
        const double limit=clip?1.:2.;
        Inflator::Split bands;
        bands.reset(96000.);
        auto transfer=[&](double x) {
            const double dry=std::clamp(x*drive,-limit,limit);
            const double wet=split?bands.process(dry,shape):shape(dry);
            return trim*((1-amount)*dry+amount*(clip?std::clamp(wet,-1.,1.):wet));
        };
        g.setColour(ink.darker(.35f)); g.fillRoundedRectangle(421,149,138,138,7);
        g.setColour(cream.withAlpha(.17f));
        for(int offset:{-60,0,60}) {
            g.drawVerticalLine(490+offset,153,283);
            g.drawHorizontalLine(218+offset,425,555);
        }
        g.drawLine(425,283,555,153);
        juce::Path path;
        // A crossover has memory. Trace a settled 1 kHz cycle in split mode.
        const int count=split?96:260;
        for(int i=split?-960:0;i<=count;++i) {
            const double x=split?std::sin(juce::MathConstants<double>::twoPi*i/96.):(i-130)/120.;
            const double y=transfer(x);
            if(i<0) continue;
            const float px=490+60*static_cast<float>(x),py=218-60*static_cast<float>(y);
            if(i==0) path.startNewSubPath(px,py);
            else path.lineTo(px,py);
        }
        g.setColour(gold); g.setFont(juce::FontOptions(11.f));
        g.drawText(split?"SPLIT  /  1 kHz":"T R A N S F E R",420,289,140,20,juce::Justification::centred);
        juce::Graphics::ScopedSaveState save(g);
        g.reduceClipRegion(423,151,134,134);
        g.strokePath(path,juce::PathStrokeType(2.2f));
        const auto point=processor.marker.load(std::memory_order_relaxed);
        if(idleSeconds<processor.meterTimeoutSeconds.load() && std::abs(point.x)>.0001f) {
            const float x=490+60*point.x,y=218-60*point.y;
            g.setColour(gold.withAlpha(.35f)); g.fillEllipse(x-8,y-8,16,16);
            g.setColour(cream); g.fillEllipse(x-4,y-4,8,8);
        }
    }
    void refreshComparison() {
        const auto isBlind=processor.isBlind();
        if(!visibilityReady || isBlind!=blindVisible) {
            blindVisible=isBlind;
            visibilityReady=true;
            tooltip.hideTip();
            for(auto* child:getChildren()) child->setVisible(isBlind==(child==&blindOne || child==&blindTwo || child==&reveal));
            repaint();
        }
        if(isBlind) {
            blindOne.setToggleState(processor.selectedBlindChoice()==0,juce::dontSendNotification);
            blindTwo.setToggleState(processor.selectedBlindChoice()==1,juce::dontSendNotification);
        }
        slotA.setEnabled(processor.hasComparison(0));
        slotB.setEnabled(processor.hasComparison(1));
        blindCompare.setEnabled(processor.hasComparison(0) && processor.hasComparison(1));
        slotA.setToggleState(processor.selectedComparison()==0,juce::dontSendNotification);
        slotB.setToggleState(processor.selectedComparison()==1,juce::dontSendNotification);
    }

    void refreshMatch() {
        const auto& match=processor.match;
        const bool learned=match.learned.load();
        const bool active=processor.learning.load();
        const float db=match.db.load();
        const auto trim=(db>=0?juce::String("+"):juce::String{})+juce::String(db,1)+" dB";
        matchReadout.setText(learned?"Match "+trim:"Match -- dB",juce::dontSendNotification);
        learnButton.setButtonText(active?"Finish Learning":"Learn Match");
        enableMatchButton.setButtonText(enableMatchButton.getToggleState()?"Match ON":"Match OFF");
        originalButton.setButtonText(originalButton.getToggleState()?"Listen: Original":"Listen: Processed");
        juce::String text;
        if(active) text= "Learning: "+juce::String(processor.progress.load(),1)+" / 15 s of audio";
        else if(processor.learnResult.load()==static_cast<int>(LoudnessMatch::Result::tooShort)) text="Not enough audio. Play at least 3 seconds and retry.";
        else if(processor.learnResult.load()==static_cast<int>(LoudnessMatch::Result::noOutput)) text="No measurable inflator output. Check the inflator settings and retry.";
        else if(learned) {
            text="Input "+juce::String(match.inputLufs.load(),1)+" / Inflator "+juce::String(match.outputLufs.load(),1)+" LUFS";
            if(std::abs(match.inputLufs.load()-match.outputLufs.load()-db)>.1f) text+=" | Gain capped at 24 dB";
            if(originalButton.getToggleState()) text+=" | Listening to original";
            else if(!enableMatchButton.getToggleState()) text+=" | Compensation disabled";
            else text+=" | Fixed gain applied";
        } else text="Play a representative section, then Learn Match.";
        matchStatus.setText(text,juce::dontSendNotification);
    }
    void timerCallback() override {
        if(sizeChoice.getSelectedId()!=processor.uiSize.load()) {
            sizeChoice.setSelectedId(processor.uiSize.load(),juce::dontSendNotification);
            if(sizeChanged) sizeChanged();
        }
        refreshComparison();
        if(blindVisible) {
            lastMeterTime=juce::Time::getMillisecondCounterHiRes();
            return;
        }
        refreshMatch();
        const auto now=juce::Time::getMillisecondCounterHiRes();
        const auto elapsed=(now-lastMeterTime)*.001;
        lastMeterTime=now;
        const auto sequence=processor.meterSequence.load(std::memory_order_acquire);
        if(sequence!=lastMeterSequence) {
            lastMeterSequence=sequence; idleSeconds=0;
            for(int c=0;c<2;++c) targets[static_cast<size_t>(c)]=processor.peaks[c].exchange(0,std::memory_order_relaxed);
        } else {
            idleSeconds+=elapsed;
            if(idleSeconds>processor.meterTimeoutSeconds.load(std::memory_order_relaxed)) targets.fill(0);
        }
        for(size_t c=0;c<2;++c) ballistics[c].advance(targets[c],elapsed);
        leftMeter.setLevelDb(ballistics[0].getLevelDb()); rightMeter.setLevelDb(ballistics[1].getLevelDb());
        repaint(48,139,884,183);
    }
    OutputMeter leftMeter{"LEFT"},rightMeter{"RIGHT"};
    Processor& processor;
    style::Look look;
    std::array<juce::Slider,4> faders;
    std::array<std::unique_ptr<juce::AudioProcessorValueTreeState::SliderAttachment>,4> attachments;
    juce::ToggleButton linkToggle;
    std::unique_ptr<GainLinkAttachment> gainLinkAttachment;
    juce::ComboBox selector,sizeChoice;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ComboBoxAttachment> selectorAttachment;

    std::array<juce::TextButton,4> switches;
    std::array<std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment>,4> toggles;
    juce::TextButton reset;
    juce::TextButton learnButton{"Learn Match"},resetMatchButton{"Reset Match"},enableMatchButton{"Match ON"},originalButton{"Listen: Processed"};
    juce::TextButton slotA{"A"},slotB{"B"},saveA{"Save A"},saveB{"Save B"};
    juce::TextButton blindCompare{"Blind Compare"},blindOne{"1"},blindTwo{"2"},reveal{"Reveal"};
    bool visibilityReady=false,blindVisible=false;
    juce::Label matchReadout,matchStatus;
    std::unique_ptr<juce::AudioProcessorValueTreeState::ButtonAttachment> enableMatchAttachment,originalAttachment;
    juce::TooltipWindow tooltip{this,600};
    std::array<MeterBallistics,2> ballistics;
    std::array<float,2> targets{};
    uint32_t lastMeterSequence=0;
    double lastMeterTime=0,idleSeconds=0;
};
// Keep logical layout and hit testing together; host/HiDPI scaling remains independent.
class Editor final : public juce::AudioProcessorEditor {
public:
    explicit Editor(Processor& p) : AudioProcessorEditor(p), processor(p), panel(p) {
        addAndMakeVisible(panel);
        setResizable(false,false);
        panel.sizeChanged=[this] { applySize(); };
        applySize();
    }
private:
    void applySize() {
        const float scale=processor.uiSize.load()==1?.75f:processor.uiSize.load()==3?1.25f:1.f;
        panel.setTransform(juce::AffineTransform::scale(scale));
        panel.setBounds(0,0,980,832);
        setSize(juce::roundToInt(980*scale),juce::roundToInt(832*scale));
    }
    Processor& processor;
    Panel panel;
};
juce::AudioProcessorEditor* Processor::createEditor() { return new Editor(*this); }
juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new Processor; }
