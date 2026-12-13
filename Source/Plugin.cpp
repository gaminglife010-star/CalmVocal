#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
#include "Dsp.h"

namespace
{
struct Knob { const char* id; const char* name; const char* hint; float def; };

// order: main row first, then second row
const std::array<Knob, 12> knobs {{
    { "clean",    "Clean",     "less rumble and mud",  35 },
    { "smooth",   "Smooth",    "less harsh, metallic", 50 },
    { "deess",    "De-ess",    "softer S and T",       40 },
    { "level",    "Level",     "even loud and soft",   30 },
    { "lift",     "Lift",      "raise weak phrases",   30 },
    { "warmth",   "Warmth",    "more body",            30 },
    { "presence", "Presence",  "voice comes forward",  30 },
    { "air",      "Air",       "brighter top",         20 },
    { "width",    "Width",     "chorus, wider",        10 },
    { "space",    "Space",     "reverb",               25 },
    { "echo",     "Echo",      "repeats on the beat",  10 },
    { "output",   "Output",    "final volume (dB)",     0 } }};

struct Preset { const char* name; float v[11]; };
//                     clean smooth deess level lift warm pres air width space echo
const std::array<Preset, 6> presets {{
    { "Start (gentle)", { 35, 50, 40, 30, 30, 30, 30, 20, 10, 25, 10 } },
    { "Pop Ballad",     { 35, 50, 40, 35, 40, 45, 30, 25,  5, 45, 15 } },
    { "Indie Pop",      { 30, 45, 35, 25, 20, 50, 20, 15, 25, 25, 20 } },
    { "Soul Pop",       { 30, 45, 40, 40, 35, 65, 30, 15,  5, 35, 10 } },
    { "Synth Pop",      { 50, 55, 50, 45, 25, 20, 45, 45, 50, 30, 35 } },
    { "Modern Pop",     { 45, 55, 50, 60, 35, 30, 50, 40, 30, 20, 20 } } }};

juce::AudioProcessorValueTreeState::ParameterLayout makeLayout()
{
    juce::AudioProcessorValueTreeState::ParameterLayout layout;
    for (auto& k : knobs)
    {
        const bool out = juce::String (k.id) == "output";
        layout.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { k.id, 1 }, k.name,
            juce::NormalisableRange<float> (out ? -12.0f : 0.0f, out ? 12.0f : 100.0f, out ? 0.1f : 1.0f), k.def));
    }
    layout.add (std::make_unique<juce::AudioParameterFloat> (juce::ParameterID { "room", 1 }, "Make Room amount",
        juce::NormalisableRange<float> (0.0f, 100.0f, 1.0f), 50.0f));
    layout.add (std::make_unique<juce::AudioParameterBool> (juce::ParameterID { "musicmode", 1 }, "Make Room mode", false));
    layout.add (std::make_unique<juce::AudioParameterBool> (juce::ParameterID { "original", 1 }, "Hear original", false));
    return layout;
}
} // namespace

class CalmVocalProcessor : public juce::AudioProcessor
{
public:
    CalmVocalProcessor()
        : AudioProcessor (BusesProperties()
              .withInput ("Input", juce::AudioChannelSet::stereo(), true)
              .withOutput ("Output", juce::AudioChannelSet::stereo(), true)
              .withInput ("Vocal Sidechain", juce::AudioChannelSet::stereo(), false)),
          state (*this, nullptr, "CalmVocal", makeLayout())
    {
    }

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        const auto in = l.getMainInputChannelSet(), out = l.getMainOutputChannelSet();
        if (out != juce::AudioChannelSet::stereo() && out != juce::AudioChannelSet::mono()) return false;
        if (in != out && ! (in == juce::AudioChannelSet::mono() && out == juce::AudioChannelSet::stereo())) return false;
        const auto side = l.getChannelSet (true, 1);
        return side.isDisabled() || side == juce::AudioChannelSet::mono() || side == juce::AudioChannelSet::stereo();
    }

    void prepareToPlay (double sampleRate, int maxBlock) override
    {
        engine.prepare (sampleRate, maxBlock);
        engine.prepareDetectors();
        dry.setSize (2, maxBlock);
        right.setSize (1, maxBlock);
        dryPower = wetPower = 0.0f;
        compareMix.reset (sampleRate, 0.03);
        outGain.reset (sampleRate, 0.03);
        compareMix.setCurrentAndTargetValue (value ("original") > 0.5f ? 1.0f : 0.0f);
        outGain.setCurrentAndTargetValue (cv::dbToGain (value ("output")));
        powerCoeff = cv::timeCoeff (1500.0, sampleRate);
    }

    void releaseResources() override {}

    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        juce::ScopedNoDenormals noDenormals;
        const int total = buffer.getNumSamples();
        // some hosts send bigger blocks than announced, so work in pieces
        const int step = juce::jmax (1, dry.getNumSamples());
        for (int start = 0; start < total; start += step)
            processPiece (buffer, start, juce::jmin (step, total - start));
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override { return true; }
    const juce::String getName() const override { return "CalmVocal"; }
    bool acceptsMidi() const override { return false; }
    bool producesMidi() const override { return false; }
    double getTailLengthSeconds() const override { return 4.0; }
    int getNumPrograms() override { return 1; }
    int getCurrentProgram() override { return 0; }
    void setCurrentProgram (int) override {}
    const juce::String getProgramName (int) override { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    void getStateInformation (juce::MemoryBlock& data) override
    {
        auto tree = state.copyState();
        tree.setProperty ("preset", presetIndex, nullptr);
        if (auto xml = tree.createXml()) copyXmlToBinary (*xml, data);
    }

    void setStateInformation (const void* data, int size) override
    {
        if (auto xml = getXmlFromBinary (data, size))
            if (xml->hasTagName (state.state.getType()))
            {
                auto tree = juce::ValueTree::fromXml (*xml);
                presetIndex = tree.getProperty ("preset", 0);
                state.replaceState (tree);
            }
    }

    void applyPreset (int index)
    {
        if (index < 0 || index >= (int) presets.size()) return;
        presetIndex = index;
        for (size_t i = 0; i < 11; ++i)
            if (auto* p = state.getParameter (knobs[i].id))
            {
                p->beginChangeGesture();
                p->setValueNotifyingHost (p->convertTo0to1 (presets[(size_t) index].v[i]));
                p->endChangeGesture();
            }
    }

    juce::AudioProcessorValueTreeState state;
    int presetIndex = 0;

private:
    float value (const char* id) const { return state.getRawParameterValue (id)->load(); }

    void processPiece (juce::AudioBuffer<float>& buffer, int start, int n)
    {
        auto main = getBusBuffer (buffer, false, 0);
        const int outs = main.getNumChannels();
        const int ins = getMainBusNumInputChannels();
        if (outs == 0 || n <= 0) return;

        float* l = main.getWritePointer (0) + start;
        float* r;
        if (outs > 1)
        {
            r = main.getWritePointer (1) + start;
            if (ins < 2) juce::FloatVectorOperations::copy (r, l, n);
        }
        else
        {
            r = right.getWritePointer (0);
            juce::FloatVectorOperations::copy (r, l, n);
        }

        if (value ("musicmode") > 0.5f)
        {
            const float* sl = nullptr;
            const float* sr = nullptr;
            auto* sideBus = getBus (true, 1);
            if (sideBus != nullptr && sideBus->isEnabled())
            {
                auto side = getBusBuffer (buffer, true, 1);
                if (side.getNumChannels() > 0)
                {
                    sl = side.getReadPointer (0) + start;
                    sr = side.getReadPointer (side.getNumChannels() > 1 ? 1 : 0) + start;
                }
            }
            engine.processMusic (l, r, sl, sr, n, value ("room") / 100.0f);
            return;
        }

        dry.copyFrom (0, 0, l, n);
        dry.copyFrom (1, 0, r, n);

        cv::Settings s;
        auto pct = [this] (const char* id) { return value (id) / 100.0f; };
        s.clean = pct ("clean");   s.smooth = pct ("smooth"); s.deess = pct ("deess");
        s.level = pct ("level");   s.lift = pct ("lift");     s.warmth = pct ("warmth");
        s.presence = pct ("presence"); s.air = pct ("air");   s.width = pct ("width");
        s.space = pct ("space");   s.echo = pct ("echo");

        double bpm = 90.0;
        if (auto* head = getPlayHead())
            if (auto pos = head->getPosition())
                if (auto b = pos->getBpm()) bpm = *b;

        engine.processVocal (l, r, n, s, bpm);

        outGain.setTargetValue (cv::dbToGain (value ("output")));
        compareMix.setTargetValue (value ("original") > 0.5f ? 1.0f : 0.0f);

        const float* dl = dry.getReadPointer (0);
        const float* dr = dry.getReadPointer (1);
        for (int i = 0; i < n; ++i)
        {
            const float gain = outGain.getNextValue();
            float wl = l[i] * gain, wr = r[i] * gain;

            const float dp = dl[i] * dl[i] + dr[i] * dr[i];
            const float wp = wl * wl + wr * wr;
            if (dp > 2.0e-5f) // only measure while there is singing
            {
                dryPower = powerCoeff * dryPower + (1 - powerCoeff) * dp;
                wetPower = powerCoeff * wetPower + (1 - powerCoeff) * wp;
            }
            const float match = dryPower > 1.0e-8f ? juce::jlimit (0.25f, 4.0f, std::sqrt (wetPower / dryPower)) : 1.0f;

            const float m = compareMix.getNextValue();
            wl += m * (dl[i] * match - wl);
            wr += m * (dr[i] * match - wr);

            l[i] = safe (wl);
            r[i] = safe (wr);
        }

        if (outs == 1)
            for (int i = 0; i < n; ++i) l[i] = 0.5f * (l[i] + r[i]);
    }

    // untouched below -1.4 dB, rounds off anything above so it never clips hard
    static float safe (float x)
    {
        const float a = std::abs (x);
        if (a <= 0.85f) return x;
        return std::copysign (0.85f + 0.14f * std::tanh ((a - 0.85f) / 0.14f), x);
    }

    cv::Engine engine;
    juce::AudioBuffer<float> dry, right;
    juce::SmoothedValue<float> compareMix, outGain;
    float dryPower = 0, wetPower = 0, powerCoeff = 0;
};

class CalmVocalEditor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit CalmVocalEditor (CalmVocalProcessor& p) : AudioProcessorEditor (p), proc (p)
    {
        look.setColour (juce::Slider::rotarySliderFillColourId, accent);
        look.setColour (juce::Slider::rotarySliderOutlineColourId, juce::Colour (0xff39424f));
        look.setColour (juce::Slider::thumbColourId, juce::Colours::white);
        look.setColour (juce::Slider::textBoxOutlineColourId, juce::Colours::transparentBlack);
        look.setColour (juce::Slider::trackColourId, accent);
        look.setColour (juce::ComboBox::backgroundColourId, juce::Colour (0xff2a313c));
        look.setColour (juce::PopupMenu::backgroundColourId, juce::Colour (0xff2a313c));
        look.setColour (juce::TextButton::buttonColourId, juce::Colour (0xff2a313c));
        look.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0xffb7791f));
        setLookAndFeel (&look);

        for (size_t i = 0; i < knobs.size(); ++i)
        {
            auto& sl = sliders[i];
            sl.setSliderStyle (juce::Slider::RotaryHorizontalVerticalDrag);
            sl.setTextBoxStyle (juce::Slider::TextBoxBelow, false, 60, 18);
            addAndMakeVisible (sl);
            attachments[i] = std::make_unique<SA> (proc.state, knobs[i].id, sl);
            setupLabel (names[i], knobs[i].name, 16.0f, juce::Colours::white);
            setupLabel (hints[i], knobs[i].hint, 12.0f, juce::Colour (0xff9aa6b5));
        }

        for (size_t i = 0; i < presets.size(); ++i)
            presetBox.addItem (presets[i].name, (int) i + 1);
        presetBox.setSelectedId (proc.presetIndex + 1, juce::dontSendNotification);
        presetBox.onChange = [this] { proc.applyPreset (presetBox.getSelectedId() - 1); };
        addAndMakeVisible (presetBox);

        compare.setButtonText ("Hear original (same volume)");
        compare.setClickingTogglesState (true);
        addAndMakeVisible (compare);
        compareAtt = std::make_unique<BA> (proc.state, "original", compare);

        musicMode.setButtonText ("Make Room mode (for music tracks)");
        musicMode.setClickingTogglesState (true);
        addAndMakeVisible (musicMode);
        musicAtt = std::make_unique<BA> (proc.state, "musicmode", musicMode);

        room.setSliderStyle (juce::Slider::LinearHorizontal);
        room.setTextBoxStyle (juce::Slider::TextBoxRight, false, 50, 22);
        addAndMakeVisible (room);
        roomAtt = std::make_unique<SA> (proc.state, "room", room);
        setupLabel (roomLabel, "Make Room amount", 14.0f, juce::Colours::white);

        setSize (780, 470);
        startTimerHz (10);
        timerCallback();
    }

    ~CalmVocalEditor() override { setLookAndFeel (nullptr); }

    void paint (juce::Graphics& g) override
    {
        g.fillAll (juce::Colour (0xff1b2028));
        g.setColour (accent);
        g.setFont (juce::FontOptions (26.0f, juce::Font::bold));
        g.drawText ("CalmVocal", 20, 12, 200, 34, juce::Justification::centredLeft);
        g.setColour (juce::Colour (0xff39424f));
        g.drawHorizontalLine (396, 20.0f, (float) getWidth() - 20.0f);
    }

    void resized() override
    {
        presetBox.setBounds (210, 16, 230, 30);
        compare.setBounds (getWidth() - 260, 16, 240, 30);

        const int w = (getWidth() - 20) / 6;
        for (size_t i = 0; i < knobs.size(); ++i)
        {
            const int x = 10 + (int) (i % 6) * w;
            const int y = 62 + (int) (i / 6) * 162;
            names[i].setBounds (x, y, w, 20);
            sliders[i].setBounds (x + 10, y + 22, w - 20, 108);
            hints[i].setBounds (x, y + 130, w, 18);
        }

        musicMode.setBounds (20, 414, 270, 34);
        roomLabel.setBounds (300, 414, 140, 34);
        room.setBounds (440, 414, 320, 34);
    }

private:
    using SA = juce::AudioProcessorValueTreeState::SliderAttachment;
    using BA = juce::AudioProcessorValueTreeState::ButtonAttachment;

    void setupLabel (juce::Label& l, const juce::String& text, float size, juce::Colour colour)
    {
        l.setText (text, juce::dontSendNotification);
        l.setFont (juce::FontOptions (size));
        l.setColour (juce::Label::textColourId, colour);
        l.setJustificationType (juce::Justification::centred);
        addAndMakeVisible (l);
    }

    void timerCallback() override
    {
        const bool music = proc.state.getRawParameterValue ("musicmode")->load() > 0.5f;
        for (auto& s : sliders) s.setEnabled (! music);
        presetBox.setEnabled (! music);
        compare.setEnabled (! music);
        room.setEnabled (music);
        roomLabel.setEnabled (music);
    }

    const juce::Colour accent { 0xff4fd1c5 };
    CalmVocalProcessor& proc;
    juce::LookAndFeel_V4 look;
    std::array<juce::Slider, 12> sliders;
    std::array<juce::Label, 12> names, hints;
    std::array<std::unique_ptr<SA>, 12> attachments;
    juce::ComboBox presetBox;
    juce::TextButton compare, musicMode;
    juce::Slider room;
    juce::Label roomLabel;
    std::unique_ptr<BA> compareAtt, musicAtt;
    std::unique_ptr<SA> roomAtt;
};

juce::AudioProcessorEditor* CalmVocalProcessor::createEditor() { return new CalmVocalEditor (*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new CalmVocalProcessor(); }
