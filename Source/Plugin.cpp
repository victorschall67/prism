// Prism: a pass-through audio effect that draws what it hears.
#include <juce_audio_utils/juce_audio_utils.h>
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <atomic>

//==============================================================================
class PrismProcessor : public juce::AudioProcessor
{
public:
    static constexpr int ringSize = 1 << 14;

    PrismProcessor()
        : AudioProcessor (BusesProperties()
              .withInput  ("Input",  juce::AudioChannelSet::stereo(), true)
              .withOutput ("Output", juce::AudioChannelSet::stereo(), true)) {}

    bool isBusesLayoutSupported (const BusesLayout& l) const override
    {
        const auto out = l.getMainOutputChannelSet();
        return (out == juce::AudioChannelSet::mono() || out == juce::AudioChannelSet::stereo())
               && l.getMainInputChannelSet() == out;
    }

    void prepareToPlay (double sr, int) override { sampleRate = sr; }
    void releaseResources() override {}

    // The audio is never modified; we only copy it for the drawing thread.
    void processBlock (juce::AudioBuffer<float>& buffer, juce::MidiBuffer&) override
    {
        const int channels = getTotalNumInputChannels();
        if (channels == 0) return;

        const float* l = buffer.getReadPointer (0);
        const float* r = buffer.getReadPointer (channels > 1 ? 1 : 0);
        auto w = writePos.load (std::memory_order_relaxed);

        for (int i = 0; i < buffer.getNumSamples(); ++i, ++w)
        {
            ringL[w & (ringSize - 1)].store (l[i], std::memory_order_relaxed);
            ringR[w & (ringSize - 1)].store (r[i], std::memory_order_relaxed);
        }
        writePos.store (w, std::memory_order_release);
    }

    // Copies the most recent n samples.
    juce::uint32 readLatest (float* l, float* r, int n) const
    {
        const auto w = writePos.load (std::memory_order_acquire);
        for (int i = 0; i < n; ++i)
        {
            const auto idx = (w - (juce::uint32) n + (juce::uint32) i) & (ringSize - 1);
            l[i] = ringL[idx].load (std::memory_order_relaxed);
            r[i] = ringR[idx].load (std::memory_order_relaxed);
        }
        return w;
    }

    juce::AudioProcessorEditor* createEditor() override;
    bool hasEditor() const override                        { return true; }
    const juce::String getName() const override            { return "Prism"; }
    bool acceptsMidi() const override                      { return false; }
    bool producesMidi() const override                     { return false; }
    double getTailLengthSeconds() const override           { return 0.0; }
    int getNumPrograms() override                          { return 1; }
    int getCurrentProgram() override                       { return 0; }
    void setCurrentProgram (int) override                  {}
    const juce::String getProgramName (int) override       { return {}; }
    void changeProgramName (int, const juce::String&) override {}

    // Remember the chosen look inside the Logic project.
    void getStateInformation (juce::MemoryBlock& data) override
    {
        juce::MemoryOutputStream out (data, false);
        out.writeInt (mode.load());
        out.writeFloat (sensitivity.load());
    }

    void setStateInformation (const void* data, int size) override
    {
        if (size < 8) return;
        juce::MemoryInputStream in (data, (size_t) size, false);
        mode = juce::jlimit (0, 2, in.readInt());
        sensitivity = juce::jlimit (0.25f, 4.0f, in.readFloat());
    }

    std::atomic<int> mode { 0 };
    std::atomic<float> sensitivity { 1.0f };
    std::atomic<double> sampleRate { 44100.0 };

private:
    std::array<std::atomic<float>, ringSize> ringL {}, ringR {};
    std::atomic<juce::uint32> writePos { 0 };
};

//==============================================================================
class PrismEditor : public juce::AudioProcessorEditor, private juce::Timer
{
public:
    explicit PrismEditor (PrismProcessor& p) : AudioProcessorEditor (p), proc (p)
    {
        const char* names[] = { "Waves", "Shapes", "Particles" };
        for (int i = 0; i < 3; ++i)
        {
            auto& b = buttons[(size_t) i];
            b.setButtonText (names[i]);
            b.setClickingTogglesState (true);
            b.setRadioGroupId (1);
            b.setColour (juce::TextButton::buttonColourId, juce::Colour (0x22ffffff));
            b.setColour (juce::TextButton::buttonOnColourId, juce::Colour (0x66ffffff));
            b.onClick = [this, i] { proc.mode = i; };
            addAndMakeVisible (b);
        }

        gain.setSliderStyle (juce::Slider::LinearHorizontal);
        gain.setTextBoxStyle (juce::Slider::NoTextBox, false, 0, 0);
        gain.setRange (0.25, 4.0);
        gain.setSkewFactorFromMidPoint (1.0);
        gain.setValue (proc.sensitivity.load(), juce::dontSendNotification);
        gain.onValueChange = [this] { proc.sensitivity = (float) gain.getValue(); };
        addAndMakeVisible (gain);

        setResizable (true, true);
        setResizeLimits (420, 300, 1600, 1000);
        setSize (800, 500);
        startTimerHz (60);
    }

    void paint (juce::Graphics& g) override
    {
        g.drawImage (canvas, getLocalBounds().toFloat());
        g.setColour (juce::Colours::white.withAlpha (0.5f));
        g.setFont (juce::FontOptions (12.0f));
        g.drawText ("Sensitivity", gain.getX() - 80, gain.getY(), 74, gain.getHeight(),
                    juce::Justification::centredRight);
    }

    void resized() override
    {
        canvas = juce::Image (juce::Image::ARGB, getWidth(), getHeight(), true);
        for (int i = 0; i < 3; ++i)
            buttons[(size_t) i].setBounds (10 + i * 84, 10, 80, 24);
        gain.setBounds (getWidth() - 130, 10, 110, 24);
    }

private:
    static constexpr int fftOrder = 11, fftSize = 1 << fftOrder, numBands = 64;

    struct Particle { float x, y, vx, vy, life, size, hue; };

    void timerCallback() override
    {
        buttons[(size_t) proc.mode.load()].setToggleState (true, juce::dontSendNotification);
        analyse();
        render();
        repaint();
    }

    void analyse()
    {
        const auto pos = proc.readLatest (left.data(), right.data(), fftSize);

        // Logic may stop calling processBlock when idle: fade to silence then.
        if (pos == lastPos) { left.fill (0.0f); right.fill (0.0f); }
        lastPos = pos;

        float sum = 0.0f;
        fft.fill (0.0f);
        for (int i = 0; i < fftSize; ++i)
        {
            const float mono = 0.5f * (left[(size_t) i] + right[(size_t) i]);
            fft[(size_t) i] = mono;
            sum += mono * mono;
        }
        window.multiplyWithWindowingTable (fft.data(), (size_t) fftSize);
        transform.performFrequencyOnlyForwardTransform (fft.data());

        const float sens = proc.sensitivity.load();
        const float sr = (float) proc.sampleRate.load();

        for (int b = 0; b < numBands; ++b)
        {
            // log-spaced bands, 30 Hz to 16 kHz
            const float f0 = 30.0f * std::pow (16000.0f / 30.0f, (float) b / numBands);
            const float f1 = 30.0f * std::pow (16000.0f / 30.0f, (float) (b + 1) / numBands);
            const int lo = juce::jlimit (1, fftSize / 2 - 1, (int) (f0 * fftSize / sr));
            const int hi = juce::jlimit (lo + 1, fftSize / 2, (int) (f1 * fftSize / sr) + 1);

            float peak = 0.0f;
            for (int k = lo; k < hi; ++k) peak = juce::jmax (peak, fft[(size_t) k]);

            const float db = juce::Decibels::gainToDecibels (peak * sens * 4.0f / fftSize, -100.0f);
            const float target = juce::jlimit (0.0f, 1.0f, juce::jmap (db, -66.0f, -6.0f, 0.0f, 1.0f));
            auto& v = bands[(size_t) b];
            v = target > v ? target : v * 0.88f + target * 0.12f;
        }

        const float rms = std::sqrt (sum / fftSize) * sens;
        const float target = juce::jlimit (0.0f, 1.0f, rms * 3.0f);
        level = target > level ? target : level * 0.9f + target * 0.1f;

        float low = 0.0f;
        for (int b = 0; b < 14; ++b) low += bands[(size_t) b];
        low /= 14.0f;
        beat = low > 0.3f && low > bassAverage * 1.18f && cooldown <= 0;
        if (beat) cooldown = 9;
        --cooldown;
        bassAverage = bassAverage * 0.93f + low * 0.07f;
        bass = low;
    }

    void render()
    {
        juce::Graphics g (canvas);
        const auto area = canvas.getBounds().toFloat();
        const int mode = proc.mode.load();

        // Painting a see-through background each frame leaves soft trails.
        g.setColour (juce::Colour (0xff07070f).withAlpha (mode == 2 ? 0.22f : 0.32f));
        g.fillAll();

        time += 1.0f / 60.0f;
        hue = std::fmod (hue + 0.0008f + level * 0.002f, 1.0f);

        if (mode == 0)      drawWaves (g, area);
        else if (mode == 1) drawShapes (g, area);
        else                drawParticles (g, area);
    }

    juce::Colour colour (float offset, float alpha = 1.0f) const
    {
        const float h = hue + offset;
        return juce::Colour::fromHSV (h - std::floor (h), 0.75f, 1.0f, alpha);
    }

    static void glow (juce::Graphics& g, const juce::Path& p, juce::Colour c, float thickness)
    {
        g.setColour (c.withMultipliedAlpha (0.18f));
        g.strokePath (p, juce::PathStrokeType (thickness * 4.0f));
        g.setColour (c);
        g.strokePath (p, juce::PathStrokeType (thickness));
    }

    void drawWaves (juce::Graphics& g, juce::Rectangle<float> a)
    {
        const float sens = proc.sensitivity.load();

        // start on a rising zero crossing so the wave holds still
        int start = 0;
        for (int i = 1; i < fftSize / 2; ++i)
            if (left[(size_t) i - 1] <= 0.0f && left[(size_t) i] > 0.0f) { start = i; break; }

        // spectrum mountains along the bottom
        juce::Path hills;
        hills.startNewSubPath (0.0f, a.getBottom());
        for (int b = 0; b < numBands; ++b)
            hills.lineTo (a.getWidth() * (float) b / (numBands - 1),
                          a.getBottom() - bands[(size_t) b] * a.getHeight() * 0.35f);
        hills.lineTo (a.getRight(), a.getBottom());
        hills.closeSubPath();
        g.setColour (colour (0.55f, 0.20f));
        g.fillPath (hills);

        for (int layer = 0; layer < 3; ++layer)
        {
            const auto& src = layer == 1 ? right : left;
            juce::Path p;
            constexpr int points = 256;
            for (int i = 0; i < points; ++i)
            {
                const float t = (float) i / (points - 1);
                const int idx = start + (int) (t * (fftSize / 2 - 1));
                const float edge = std::sin (t * juce::MathConstants<float>::pi);
                const float drift = std::sin (t * 9.0f + time * (1.2f + layer) + layer * 2.0f) * 6.0f;
                const float s = juce::jlimit (-1.0f, 1.0f, src[(size_t) idx] * sens * (layer == 2 ? 0.6f : 1.0f));
                const float y = a.getCentreY() + (layer - 1) * a.getHeight() * 0.07f
                                + drift - s * edge * a.getHeight() * 0.42f;
                if (i == 0) p.startNewSubPath (0.0f, y);
                else        p.lineTo (t * a.getWidth(), y);
            }
            glow (g, p, colour (layer * 0.16f, 0.9f), 2.0f);
        }
    }

    void drawShapes (juce::Graphics& g, juce::Rectangle<float> a)
    {
        const auto c = a.getCentre();
        const float unit = juce::jmin (a.getWidth(), a.getHeight());

        // mirrored spectrum wrapped into a blob
        for (int ring = 0; ring < 3; ++ring)
        {
            juce::Path p;
            const int points = numBands * 2;
            for (int i = 0; i <= points; ++i)
            {
                const int j = i % points;
                const int b = j < numBands ? j : points - 1 - j;
                const float angle = juce::MathConstants<float>::twoPi * (float) j / points
                                    + time * 0.15f * (ring - 1);
                const float radius = unit * (0.11f + ring * 0.04f + bass * 0.07f
                                             + bands[(size_t) b] * (0.16f + ring * 0.03f));
                const auto pt = c.getPointOnCircumference (radius, angle);
                if (i == 0) p.startNewSubPath (pt);
                else        p.lineTo (pt);
            }
            p.closeSubPath();
            g.setColour (colour (ring * 0.14f, 0.06f));
            g.fillPath (p);
            glow (g, p, colour (ring * 0.14f, 0.85f), 1.6f);
        }

        // spinning polygons, one each for lows, mids and highs
        const int sides[] = { 3, 4, 6 };
        for (int s = 0; s < 3; ++s)
        {
            float e = 0.0f;
            for (int b = s * 21; b < (s + 1) * 21; ++b) e += bands[(size_t) b];
            e /= 21.0f;

            juce::Path p;
            p.addPolygon (c, sides[s], unit * (0.03f + 0.025f * s + e * 0.12f),
                          time * (s == 1 ? -0.8f : 0.6f) * (1.0f + s * 0.4f));
            glow (g, p, colour (0.45f + s * 0.12f, 0.3f + e * 0.7f), 2.0f);
        }
    }

    void drawParticles (juce::Graphics& g, juce::Rectangle<float> a)
    {
        auto& rng = juce::Random::getSystemRandom();
        const auto c = a.getCentre();
        const int count = (beat ? 70 : 0) + (int) (level * 8.0f);

        for (int i = 0; i < count && particles.size() < 900; ++i)
        {
            const int b = rng.nextInt (numBands);
            if (bands[(size_t) b] < 0.15f) continue;
            const float angle = rng.nextFloat() * juce::MathConstants<float>::twoPi;
            const float speed = 1.0f + bands[(size_t) b] * 4.0f + (beat ? 2.5f : 0.0f);
            particles.push_back ({ c.x, c.y, std::cos (angle) * speed, std::sin (angle) * speed,
                                   1.0f, 2.0f + bands[(size_t) b] * 6.0f, (float) b / numBands * 0.6f });
        }

        for (auto& p : particles)
        {
            p.x += p.vx;  p.y += p.vy;
            p.vx *= 0.985f;  p.vy *= 0.985f;
            p.life -= 0.012f;
            g.setColour (colour (p.hue, juce::jmax (0.0f, p.life)));
            g.fillEllipse (p.x - p.size * 0.5f, p.y - p.size * 0.5f, p.size, p.size);
        }
        particles.erase (std::remove_if (particles.begin(), particles.end(),
                                         [] (const Particle& p) { return p.life <= 0.0f; }),
                         particles.end());

        const float r = juce::jmin (a.getWidth(), a.getHeight()) * (0.04f + bass * 0.12f);
        g.setColour (colour (0.0f, 0.25f));
        g.fillEllipse (juce::Rectangle<float> (r * 2.6f, r * 2.6f).withCentre (c));
        g.setColour (colour (0.0f, 0.8f));
        g.fillEllipse (juce::Rectangle<float> (r, r).withCentre (c));
    }

    PrismProcessor& proc;
    std::array<juce::TextButton, 3> buttons;
    juce::Slider gain;
    juce::Image canvas;

    juce::dsp::FFT transform { fftOrder };
    juce::dsp::WindowingFunction<float> window { (size_t) fftSize,
                                                 juce::dsp::WindowingFunction<float>::hann };
    std::array<float, fftSize> left {}, right {};
    std::array<float, fftSize * 2> fft {};
    std::array<float, numBands> bands {};
    std::vector<Particle> particles;

    juce::uint32 lastPos = 0;
    float level = 0, bass = 0, bassAverage = 0, time = 0, hue = 0.55f;
    int cooldown = 0;
    bool beat = false;
};

juce::AudioProcessorEditor* PrismProcessor::createEditor() { return new PrismEditor (*this); }

juce::AudioProcessor* JUCE_CALLTYPE createPluginFilter() { return new PrismProcessor(); }
