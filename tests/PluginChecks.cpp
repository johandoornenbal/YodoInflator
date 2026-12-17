#include <juce_audio_utils/juce_audio_utils.h>
#include <iostream>
#include <stdexcept>
void require(bool ok,const char* message) { if(!ok) throw std::runtime_error(message); }
juce::RangedAudioParameter& parameter(juce::AudioProcessor& p,const juce::String& id) {
    for(auto* value:p.getParameters()) if(auto* v=dynamic_cast<juce::RangedAudioParameter*>(value);v && v->paramID==id) return *v;
    throw std::runtime_error("Parameter not found: "+id.toStdString());
}
void savePreview(juce::AudioProcessorEditor& editor) {
    juce::Image image(juce::Image::ARGB,editor.getWidth(),editor.getHeight(),true);
    juce::Graphics g(image); editor.paintEntireComponent(g,true);
    auto name="ui-preview.png";
    auto out=juce::File::getCurrentWorkingDirectory().getChildFile(name).createOutputStream();
    require(out!=nullptr,"Cannot save preview"); out->setPosition(0); out->truncate();
    require(juce::PNGImageFormat().writeImageToStream(image,*out),"PNG render failed");
}
int main() {
    juce::ScopedJuceInitialiser_GUI gui;
    std::unique_ptr<juce::AudioProcessor> p(createPluginFilter());
    auto set=[&](auto id,float v){parameter(*p,id).setValueNotifyingHost(v);};
    p->setRateAndBufferSizeDetails(48000,512);
    p->prepareToPlay(48000,512);
    juce::MidiBuffer midi;
    juce::AudioBuffer<double> b(2,512);
    b.clear(); b.setSample(0,0,.5); b.setSample(1,0,-.5);
    p->processBlock(b,midi);
    require(b.getSample(0,0)==.5 && b.getSample(1,0)==-.5,"Neutral defaults");
    set("effect",1);
    p->processBlock(b,midi);
    require(b.getSample(0,0)==.68359375 && b.getSample(1,0)==-.68359375,"JS curve");
    set("effect",.76f); set("input",.625f); set("output",.75f); set("curve",.62f);
    juce::MemoryBlock state;
    p->getStateInformation(state); set("effect",0);
    p->setStateInformation(state.getData(),static_cast<int>(state.getSize()));
    require(std::abs(parameter(*p,"effect").getValue()-.76f)<.00001f,"Restore effect");
    juce::AudioBuffer<float> audio(2,512);
    for(int i=0;i<512;++i) {
        audio.setSample(0,i,static_cast<float>(.45*std::sin(.1*i)));
        audio.setSample(1,i,static_cast<float>(.32*std::sin(.09*i)));
    }
    p->processBlock(audio,midi);
    std::unique_ptr<juce::AudioProcessorEditor> editor(p->createEditor());
    require(editor->getWidth()==980 && editor->getHeight()==832,"Editor size");
    auto* panel=editor->getChildComponent(0);
    auto click=[&](const char* id) {
        auto* button=dynamic_cast<juce::TextButton*>(panel->findChildWithID(id));
        require(button && button->isEnabled() && button->isVisible(),"Button unavailable");
        button->onClick();
    };
    require(!panel->findChildWithID("blindCompare")->isEnabled(),"Blind mode requires two slots");
    set("effect",.25f); click("saveA"); set("effect",.76f);
    click("learnMatch");
    for(int block=0;block<400;++block) {
        for(int i=0;i<512;++i) {
            const auto t=(block*512+i)/48000.;
            b.setSample(0,i,.31*std::sin(2770*t));
            b.setSample(1,i,.23*std::sin(3110*t));
        }
        p->processBlock(b,midi);
    }
    click("learnMatch"); p->processBlock(b,midi);
    click("saveB"); click("recallB");
    auto readMatch=[&] {
        juce::MemoryBlock bytes;
        p->getStateInformation(bytes);
        auto xml=juce::AudioProcessor::getXmlFromBinary(bytes.getData(),static_cast<int>(bytes.getSize()));
        return xml->getDoubleAttribute("matchDb");
    };
    require(readMatch()<-1 && readMatch()>-5,"Learned LUFS trim");
    savePreview(*editor);
    int faderCount=0;
    for(auto* child:panel->getChildren()) if(auto* slider=dynamic_cast<juce::Slider*>(child)) {
        require(slider->getSliderStyle()==juce::Slider::LinearVertical,"Expected vertical fader");
        ++faderCount;
    }
    require(faderCount==4,"Missing fader");
    auto graph=[&] {
        juce::Image image(juce::Image::ARGB,138,138,true);
        juce::Graphics g(image);
        g.setOrigin(-421,-149);
        panel->paint(g);
        juce::Image::BitmapData pixels(image,juce::Image::BitmapData::readOnly);
        return juce::String::toHexString(pixels.data,138*pixels.lineStride,0);
    };
    const auto reference=graph();
    for(auto id:{"input","effect","curve","output","clip","split","in"}) {
        const float initial=parameter(*p,id).getValue();
        set(id,initial>.5f?0.f:1.f);
        require(graph()!=reference,id);
        set(id,initial);
    }
    p->getStateInformation(state);
    click("resetMatch");
    require(std::abs(readMatch())<1.e-6,"Clear learned trim");
    p->setStateInformation(state.getData(),static_cast<int>(state.getSize()));
    click("blindCompare");
    for(auto* child:panel->getChildren()) {
        const auto id=child->getComponentID();
        require(child->isVisible()==(id=="blindOne" || id=="blindTwo" || id=="reveal"),"Blind mode leaked controls");
    }
    click("blindOne"); const auto first=readMatch();
    click("blindTwo"); require(std::abs(first-readMatch())>1,"Blind recall lost learned trim");
    click("reveal"); click("recallA");
    require(std::abs(parameter(*p,"effect").getValue()-.25f)<.001f,"Restore A");
    click("recallB");
    require(readMatch()<-1,"Restore B");
    auto& size=dynamic_cast<juce::ComboBox&>(*panel->findChildWithID("uiSize"));
    size.setSelectedId(1,juce::sendNotificationSync);
    require(editor->getWidth()==735,"Small UI");
    size.setSelectedId(3,juce::sendNotificationSync);
    require(editor->getWidth()==1225,"Large UI");
    click("resetMatch");
    set("in",0); set("effect",1); set("input",.5); set("output",1);
    const int latency[]{0,49,56,60,3388,3431,3465};
    for(int mode=0;mode<7;++mode) {
        set("os",static_cast<float>(mode>3?mode-3:mode)/3);
        set("phase",mode>3?1:0);
        p->prepareToPlay(48000,512);
        require(p->getLatencySamples()==latency[mode],"Latency report");
        int peak=-1;
        double maxValue=0;
        for(int block=0;block<10;++block) {
            b.clear();
            if(block==0) b.setSample(0,0,1);
            p->processBlock(b,midi);
            for(int i=0;i<512;++i) {
                const auto v=b.getSample(0,i);
                require(std::isfinite(v) && b.getSample(1,i)==0,"Invalid audio or crosstalk");
                if(v>maxValue) { peak=block*512+i; maxValue=v; }
            }
        }
        require(peak==latency[mode],"Impulse alignment");
    }
}
