#pragma once
#include <juce_audio_basics/juce_audio_basics.h>
#include <juce_dsp/juce_dsp.h>
#include <array>
#include <cmath>

namespace cv
{
constexpr double pi = 3.14159265358979323846;

inline float dbToGain (float db) { return std::pow (10.0f, db * 0.05f); }
inline float gainToDb (float g)  { return 20.0f * std::log10 (std::max (g, 1.0e-9f)); }
inline float timeCoeff (double ms, double sr) { return (float) std::exp (-1.0 / (0.001 * ms * sr)); }

// Biquad (RBJ cookbook), transposed direct form II, stereo state.
struct Biquad
{
    float b0 = 1, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1[2] {}, z2[2] {};

    void reset() { z1[0] = z1[1] = z2[0] = z2[1] = 0; }

    void set (double B0, double B1, double B2, double A0, double A1, double A2)
    {
        b0 = (float) (B0 / A0); b1 = (float) (B1 / A0); b2 = (float) (B2 / A0);
        a1 = (float) (A1 / A0); a2 = (float) (A2 / A0);
    }

    float process (int ch, float x)
    {
        const float y = b0 * x + z1[ch];
        z1[ch] = b1 * x - a1 * y + z2[ch];
        z2[ch] = b2 * x - a2 * y;
        return y;
    }

    void highPass (double sr, double f, double q)
    {
        const double w = 2 * pi * f / sr, c = std::cos (w), al = std::sin (w) / (2 * q);
        set ((1 + c) / 2, -(1 + c), (1 + c) / 2, 1 + al, -2 * c, 1 - al);
    }

    void lowPass (double sr, double f, double q)
    {
        const double w = 2 * pi * f / sr, c = std::cos (w), al = std::sin (w) / (2 * q);
        set ((1 - c) / 2, 1 - c, (1 - c) / 2, 1 + al, -2 * c, 1 - al);
    }

    // band-pass with 0 dB peak: x - (1 - g) * bandPass(x) is a clean cut of gain g
    void bandPass (double sr, double f, double q)
    {
        const double w = 2 * pi * f / sr, c = std::cos (w), al = std::sin (w) / (2 * q);
        set (al, 0, -al, 1 + al, -2 * c, 1 - al);
    }

    void peak (double sr, double f, double q, double db)
    {
        const double A = std::pow (10.0, db / 40.0);
        const double w = 2 * pi * f / sr, c = std::cos (w), al = std::sin (w) / (2 * q);
        set (1 + al * A, -2 * c, 1 - al * A, 1 + al / A, -2 * c, 1 - al / A);
    }

    void shelf (double sr, double f, double db, bool high)
    {
        const double A = std::pow (10.0, db / 40.0);
        const double w = 2 * pi * f / sr, c = std::cos (w), al = std::sin (w) / 2 * std::sqrt (2.0);
        const double k = 2 * std::sqrt (A) * al, s = high ? 1.0 : -1.0;
        set (A * ((A + 1) + s * (A - 1) * c + k),
             -2 * s * A * ((A - 1) + s * (A + 1) * c),
             A * ((A + 1) + s * (A - 1) * c - k),
             (A + 1) - s * (A - 1) * c + k,
             2 * s * ((A - 1) - s * (A + 1) * c),
             (A + 1) - s * (A - 1) * c - k);
    }
};

// Peak-style envelope follower
struct Env
{
    float v = 0, att = 0, rel = 0;
    void prepare (double sr, double attMs, double relMs) { att = timeCoeff (attMs, sr); rel = timeCoeff (relMs, sr); v = 0; }
    float process (float x) { const float c = x > v ? att : rel; v = c * v + (1 - c) * x; return v; }
};

// Settings, all 0..1
struct Settings
{
    float clean = 0, smooth = 0, deess = 0, level = 0, lift = 0, warmth = 0,
          presence = 0, air = 0, width = 0, space = 0, echo = 0, room = 0.5f;
};

class Engine
{
public:
    void prepare (double sampleRate, int maxBlock)
    {
        sr = sampleRate;
        hp.reset(); mud.reset(); body.reset(); pres.reset(); air.reset();
        sibDetect.reset(); sendHp.reset(); sendLp.reset(); roomBand.reset();

        for (int i = 0; i < numBands; ++i)
        {
            const double f = 1800.0 * std::pow (11000.0 / 1800.0, i / double (numBands - 1));
            bands[(size_t) i].freq = std::min (f, sr * 0.45);
            bands[(size_t) i].filter.bandPass (sr, bands[(size_t) i].freq, 6.0);
            bands[(size_t) i].filter.reset();
            bands[(size_t) i].env.prepare (sr, 5.0, 60.0);
            bands[(size_t) i].gain = 1.0f;
        }

        sibDetect.highPass (sr, std::min (6000.0, sr * 0.4), 0.707);
        sendHp.highPass (sr, 250.0, 0.707);
        sendLp.lowPass (sr, std::min (7000.0, sr * 0.4), 0.707);
        roomBand.bandPass (sr, 2500.0, 0.6);
        lpCoeff = (float) (1.0 - std::exp (-2 * pi * 5000.0 / sr));
        lpState[0] = lpState[1] = 0;

        fullEnv.prepare (sr, 1.0, 40.0);
        sibEnv.prepare (sr, 1.0, 40.0);
        compEnv.prepare (sr, 8.0, 130.0);
        liftEnv.prepare (sr, 60.0, 250.0);
        duckEnv.prepare (sr, 10.0, 350.0);
        sideEnv.prepare (sr, 15.0, 300.0);
        refPower = dbToGain (-20.0f) * dbToGain (-20.0f);
        liftGain = 1.0f; deessGain = 1.0f;

        chorus.setMaximumDelayInSamples ((int) (sr * 0.05) + 4);
        chorus.prepare ({ sr, (juce::uint32) maxBlock, 2 });
        preDelay.setMaximumDelayInSamples ((int) (sr * 0.1) + 4);
        preDelay.prepare ({ sr, (juce::uint32) maxBlock, 2 });
        echoLine.setMaximumDelayInSamples ((int) (sr * 2.0) + 4);
        echoLine.prepare ({ sr, (juce::uint32) maxBlock, 2 });
        chorus.reset(); preDelay.reset(); echoLine.reset();
        echoLp[0] = echoLp[1] = 0;
        phase1 = 0; phase2 = 0.25;

        reverb.setSampleRate (sr);
        juce::Reverb::Parameters rp;
        rp.roomSize = 0.62f; rp.damping = 0.55f; rp.wetLevel = 0.33f; rp.dryLevel = 0.0f; rp.width = 1.0f;
        reverb.setParameters (rp);
        reverb.reset();
    }

    // Vocal processing. l and r are processed in place (r may be a copy of l for mono).
    void processVocal (float* l, float* r, int n, const Settings& s, double bpm)
    {
        hp.highPass (sr, 20.0 + 100.0 * s.clean, 0.707);
        mud.peak (sr, 320.0, 1.0, -4.5 * s.clean);
        body.shelf (sr, 220.0, 2.0 * s.warmth, false);
        pres.peak (sr, 3500.0, 0.8, 4.0 * s.presence);
        air.shelf (sr, std::min (11000.0, sr * 0.4), 5.0 * s.air, true);

        const float liftSmooth = timeCoeff (80.0, sr);
        const float refCoeff = timeCoeff (3000.0, sr);
        const double echoSamples = juce::jlimit (1.0, sr * 1.9, 60.0 / juce::jlimit (40.0, 240.0, bpm) * sr);

        for (int i = 0; i < n; ++i)
        {
            float x[2] = { l[i], r[i] };

            for (int c = 0; c < 2; ++c)
                x[c] = mud.process (c, hp.process (c, x[c]));

            // long-term loudness of the singing (silence is ignored)
            const float power = 0.5f * (x[0] * x[0] + x[1] * x[1]);
            const float slow = liftEnv.process (power);
            if (slow > 1.0e-5f)
                refPower = refCoeff * refPower + (1 - refCoeff) * slow;
            const float refDb = 10.0f * std::log10 (std::max (refPower, 1.0e-9f));

            // Smooth: cut narrow bands that stick out above their neighbours
            {
                const float mono = 0.5f * (x[0] + x[1]);
                std::array<float, numBands> e {};
                for (int b = 0; b < numBands; ++b)
                {
                    auto& band = bands[(size_t) b];
                    // detector uses its own state (channel 0 of a copy)
                    e[(size_t) b] = band.env.process (std::abs (band.detector.process (0, mono)));
                }
                for (int b = 0; b < numBands; ++b)
                {
                    auto& band = bands[(size_t) b];
                    float sum = 0; int count = 0;
                    for (int k = std::max (0, b - 3); k <= std::min (numBands - 1, b + 3); ++k)
                        if (k != b) { sum += e[(size_t) k]; ++count; }
                    const float excess = gainToDb (e[(size_t) b] + 1.0e-7f) - gainToDb (sum / (float) count + 1.0e-7f);
                    const float cutDb = juce::jlimit (0.0f, 10.0f, (excess - 2.0f) * 1.2f) * s.smooth;
                    const float target = dbToGain (-cutDb);
                    band.gain += 0.02f * (target - band.gain);
                    for (int c = 0; c < 2; ++c)
                        x[c] -= (1.0f - band.gain) * band.filter.process (c, x[c]);
                }
            }

            // De-ess: turn down the top only while "s" sounds dominate
            {
                const float mono = 0.5f * (x[0] + x[1]);
                const float full = fullEnv.process (std::abs (mono));
                const float sib = sibEnv.process (std::abs (sibDetect.process (0, mono)));
                const float ratio = sib / (full + 1.0e-6f);
                const float cutDb = full > 0.003f ? juce::jlimit (0.0f, 12.0f, (ratio - 0.3f) * 30.0f) * s.deess : 0.0f;
                deessGain += 0.05f * (dbToGain (-cutDb) - deessGain);
                for (int c = 0; c < 2; ++c)
                {
                    lpState[c] += lpCoeff * (x[c] - lpState[c]);
                    x[c] = lpState[c] + deessGain * (x[c] - lpState[c]);
                }
            }

            // Lift: bring up soft phrases, but leave silence and bleed alone
            {
                const float slowDb = 10.0f * std::log10 (std::max (slow, 1.0e-9f));
                float upDb = 0;
                if (slowDb > refDb - 24.0f && slowDb < refDb)
                    upDb = std::min (6.0f, (refDb - slowDb) * 0.6f) * s.lift;
                liftGain = liftSmooth * liftGain + (1 - liftSmooth) * dbToGain (upDb);
                x[0] *= liftGain; x[1] *= liftGain;
            }

            // Level: soft-knee compressor that follows the loudness of this take
            {
                const float env = compEnv.process (std::max (std::abs (x[0]), std::abs (x[1])));
                const float over = gainToDb (env) - (refDb + 8.0f - 8.0f * s.level);
                const float ratio = 1.0f + 3.0f * s.level;
                const float knee = 6.0f;
                float shaped = 0;
                if (over > knee * 0.5f)        shaped = over;
                else if (over > -knee * 0.5f)  shaped = (over + knee * 0.5f) * (over + knee * 0.5f) / (2 * knee);
                const float g = dbToGain (-shaped * (1.0f - 1.0f / ratio) + 3.5f * s.level);
                x[0] *= g; x[1] *= g;
            }

            // Warmth, Presence, Air
            for (int c = 0; c < 2; ++c)
            {
                const float sat = std::tanh (2.5f * x[c]) / 2.5f;
                x[c] += 0.8f * s.warmth * (sat - x[c]);
                x[c] = air.process (c, pres.process (c, body.process (c, x[c])));
            }

            // Width: gentle two-voice chorus, opposite movement left and right
            {
                phase1 += 0.45 / sr; if (phase1 >= 1) phase1 -= 1;
                phase2 += 0.62 / sr; if (phase2 >= 1) phase2 -= 1;
                const float m1 = (float) std::sin (2 * pi * phase1), m2 = (float) std::sin (2 * pi * phase2);
                const float mono = 0.5f * (x[0] + x[1]);
                chorus.pushSample (0, mono); chorus.pushSample (1, mono);
                const float wl = chorus.popSample (0, (float) (sr * (0.012 + 0.0016 * m1)));
                const float wr = chorus.popSample (1, (float) (sr * (0.017 - 0.0016 * m2)));
                const float amt = 0.45f * s.width;
                x[0] = x[0] * (1 - 0.3f * amt) + amt * wl;
                x[1] = x[1] * (1 - 0.3f * amt) + amt * wr;
            }

            // Space and Echo, ducked while the voice is singing
            {
                const float level = duckEnv.process (std::abs (0.5f * (x[0] + x[1])));
                const float over = juce::jlimit (0.0f, 1.0f, (gainToDb (level) - (refDb - 12.0f)) / 15.0f);
                const float duck = 1.0f - 0.5f * over;

                float send[2];
                for (int c = 0; c < 2; ++c)
                    send[c] = sendLp.process (c, sendHp.process (c, x[c]));

                float pre[2];
                for (int c = 0; c < 2; ++c)
                {
                    preDelay.pushSample (c, send[c]);
                    pre[c] = preDelay.popSample (c, (float) (sr * 0.03));
                }
                reverb.processStereo (&pre[0], &pre[1], 1);

                float ec[2];
                for (int c = 0; c < 2; ++c)
                    ec[c] = echoLine.popSample (c, (float) echoSamples);
                for (int c = 0; c < 2; ++c)
                {
                    echoLp[c] += 0.35f * (ec[c] - echoLp[c]);
                    echoLine.pushSample (c, send[c] * s.echo + 0.3f * echoLp[c]);
                }

                for (int c = 0; c < 2; ++c)
                    x[c] += duck * (s.space * pre[c] + 0.35f * echoLp[c]);
            }

            l[i] = x[0]; r[i] = x[1];
        }
    }

    // "Make Room": used on the music; dips the voice range while the sidechain vocal sings.
    void processMusic (float* l, float* r, const float* sl, const float* sr_, int n, float amount)
    {
        for (int i = 0; i < n; ++i)
        {
            const float key = sl != nullptr ? std::max (std::abs (sl[i]), std::abs (sr_[i])) : 0.0f;
            const float env = sideEnv.process (key);
            const float on = juce::jlimit (0.0f, 1.0f, (gainToDb (env) + 42.0f) / 18.0f);
            const float midGain = dbToGain (-6.0f * amount * on);
            const float allGain = dbToGain (-2.0f * amount * on);
            float* out[2] = { l + i, r + i };
            for (int c = 0; c < 2; ++c)
            {
                const float x = *out[c];
                *out[c] = allGain * (x - (1.0f - midGain) * roomBand.process (c, x));
            }
        }
    }

    void prepareDetectors()
    {
        for (auto& b : bands) { b.detector.bandPass (sr, b.freq, 6.0); b.detector.reset(); }
    }

private:
    static constexpr int numBands = 14;
    struct Band { double freq = 2000; Biquad filter, detector; Env env; float gain = 1; };

    double sr = 44100, phase1 = 0, phase2 = 0.25;
    std::array<Band, numBands> bands;
    Biquad hp, mud, body, pres, air, sibDetect, sendHp, sendLp, roomBand;
    Env fullEnv, sibEnv, compEnv, liftEnv, duckEnv, sideEnv;
    float lpCoeff = 0.5f, lpState[2] {}, echoLp[2] {}, refPower = 0.01f, liftGain = 1, deessGain = 1;
    juce::dsp::DelayLine<float, juce::dsp::DelayLineInterpolationTypes::Linear> chorus, preDelay, echoLine;
    juce::Reverb reverb;
};
} // namespace cv
