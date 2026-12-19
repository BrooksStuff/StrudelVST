#pragma once
// One Strudel hap -> one Voice: a port of superdough() (superdough.mjs) and the sound sources it
// triggers (synth.mjs, sampler.mjs, wavetable.mjs). Voices are built on the worker thread (they
// allocate) and rendered on the audio thread (no allocation).
#include "dsp/Dsp.h"
#include "SampleLibrary.h"
#include <map>
#include <optional>

namespace sd
{
struct Bus
{
    float L[kBlock] {}, R[kBlock] {};
};
constexpr int kNumBuses = 16;

//==============================================================================
struct Val // hap value accessor with superdough's undefined/NaN semantics
{
    const juce::var& v;
    bool has (const char* k) const
    {
        auto* o = v.getDynamicObject();
        if (! o || ! o->hasProperty (k)) return false;
        const auto& x = o->getProperty (k);
        return ! x.isVoid() && ! x.isUndefined();
    }
    std::optional<double> opt (const char* k) const
    {
        if (! has (k)) return std::nullopt;
        const auto& x = v[k];
        if (x.isArray()) return x.size() ? std::optional<double> ((double) x[0]) : std::nullopt;
        const double d = x.isString() ? x.toString().getDoubleValue() : (double) x;
        return std::isnan (d) ? std::nullopt : std::optional<double> (d);
    }
    double num (const char* k, double def) const { return opt (k).value_or (def); }
    std::string str (const char* k, const std::string& def = {}) const { return has (k) ? v[k].toString().toStdString() : def; }
    bool isNum (const char* k) const { return has (k) && (v[k].isDouble() || v[k].isInt() || v[k].isInt64()); }
};

// getADSRValues (helpers.mjs)
inline std::array<double, 4> adsrValues (std::optional<double> a, std::optional<double> d, std::optional<double> s, std::optional<double> r,
                                         std::optional<std::array<double, 4>> defaults = std::nullopt)
{
    const double envmin = 0.001, releaseMin = 0.01, envmax = 1;
    if (! a && ! d && ! s && ! r) return defaults.value_or (std::array<double, 4> { envmin, envmin, envmax, releaseMin });
    const double sustain = s ? *s : ((a && ! d) || (! a && ! d)) ? envmax : envmin;
    return { std::max (a.value_or (0), envmin), std::max (d.value_or (0), envmin), std::min (sustain, envmax), std::max (r.value_or (0), releaseMin) };
}

//==============================================================================
// Sources
struct Source : Node
{
    double stopAt = 1e9;
    double invSr = 1.0 / 48000;
};

struct OscSource : Source // OscillatorNode (+ PeriodicWave for partials, ConstantSource for "one", noise mix)
{
    enum Type { Tri, Square, Saw, Sine, User, One } type = Tri;
    Param frequency { 440 }, detune { 0 };
    std::vector<float> table;
    const std::vector<float>* noise = nullptr;
    double dryGain = 1, wetGain = 0;
    void process (float* L, float* R, int n, double t) override
    {
        float f[kBlock], d[kBlock];
        frequency.render (f, n, t, invSr);
        detune.render (d, n, t, invSr);
        for (int i = 0; i < n; ++i)
        {
            if (t + i * invSr >= stopAt) { L[i] = R[i] = 0; continue; }
            const double inc = f[i] * std::pow (2.0, d[i] / 1200.0) * invSr;
            double x;
            switch (type)
            {
                case Sine: x = std::sin (TWO_PI * phase); break;
                case Saw: x = 2 * phase - 1 - polyBlep (phase, std::abs (inc)); break;
                case Square: x = (phase < 0.5 ? 1 : -1) + polyBlep (phase, std::abs (inc)) - polyBlep (frac (phase + 0.5), std::abs (inc)); break;
                case User:
                {
                    const double p = phase * (double) table.size();
                    const size_t i0 = (size_t) p % table.size(), i1 = (i0 + 1) % table.size();
                    x = lerp (table[i0], table[i1], p - std::floor (p));
                    break;
                }
                case One: x = 1; break;
                default: x = 1 - 4 * std::abs (frac (phase + 0.25) - 0.5); break;
            }
            phase = frac (phase + inc);
            if (noise) x = x * dryGain + (*noise)[(size_t) (npos++ % noise->size())] * wetGain;
            L[i] = R[i] = (float) x;
        }
    }
    Param* param (std::string_view name) override { return name == "frequency" ? &frequency : name == "detune" ? &detune : nullptr; }
    double phase = 0;
    uint64_t npos = 0;
};

struct NoiseSource : Source
{
    std::shared_ptr<const std::vector<float>> buf;
    void process (float* L, float* R, int n, double t) override
    {
        for (int i = 0; i < n; ++i)
        {
            const float x = t + i * invSr >= stopAt ? 0.0f : (*buf)[(size_t) (pos++ % buf->size())];
            L[i] = R[i] = x;
        }
    }
    uint64_t pos = 0;
};

struct SbdSource : Source // synth.mjs 'sbd'
{
    Param detune { 0 }, g { 1 }, noiseGain { 1 }, mix { 1 };
    double freq = 0;
    std::shared_ptr<const std::vector<float>> brown;
    void process (float* L, float* R, int n, double t) override
    {
        float d[kBlock], gg[kBlock], ng[kBlock], m[kBlock];
        detune.render (d, n, t, invSr); g.render (gg, n, t, invSr); noiseGain.render (ng, n, t, invSr); mix.render (m, n, t, invSr);
        for (int i = 0; i < n; ++i)
        {
            if (t + i * invSr >= stopAt) { L[i] = R[i] = 0; continue; }
            const double tri = 1 - 4 * std::abs (frac (phase + 0.25) - 0.5);
            phase = frac (phase + freq * std::pow (2.0, d[i] / 1200.0) * invSr);
            const double nz = (*brown)[(size_t) (pos++ % brown->size())];
            L[i] = R[i] = (float) ((std::tanh (tri * 2) * gg[i] + nz * ng[i]) * m[i]);
        }
    }
    Param* param (std::string_view name) override { return name == "detune" || name == "frequency" ? &detune : nullptr; }
    double phase = 0;
    uint64_t pos = 0;
};

inline double semis (double f, double st) { return f * std::pow (2.0, st / 12); }

struct SupersawSource : Source
{
    Param frequency { 440 }, detune { 0 }, freqspread { 0.2 }, panspread { 0.4 };
    int voices = 5;
    std::vector<double> phases;
    void process (float* L, float* R, int n, double t) override
    {
        float f[kBlock], dt[kBlock], fs[kBlock], ps[kBlock];
        frequency.render (f, n, t, invSr); detune.render (dt, n, t, invSr); freqspread.render (fs, n, t, invSr); panspread.render (ps, n, t, invSr);
        for (int i = 0; i < n; ++i)
        {
            L[i] = R[i] = 0;
            if (t + i * invSr >= stopAt) continue;
            const double pan = ps[i] * 0.5 + 0.5;
            double gL = std::sqrt (1 - pan), gR = std::sqrt (pan);
            const double freq = semis (f[i], dt[i] / 100);
            const double scale = voices < 2 ? 0 : fs[i] / (voices - 1), center = fs[i] * 0.5;
            for (int v = 0; v < voices; ++v)
            {
                const double fv = semis (freq, voices < 2 ? 0 : v * scale - center);
                const double d = frac (fv * invSr);
                auto& ph = phases[(size_t) v];
                const double x = 2 * ph - 1 - polyBlep (ph, d);
                L[i] += (float) (x * gL); R[i] += (float) (x * gR);
                ph += d; if (ph >= 1) ph -= 1;
                std::swap (gL, gR);
            }
        }
    }
    Param* param (std::string_view name) override
    {
        if (name == "frequency") return &frequency;
        if (name == "detune") return &detune;
        if (name == "freqspread") return &freqspread;
        if (name == "panspread") return &panspread;
        return nullptr;
    }
};

struct PulseSource : Source
{
    Param frequency { 440 }, detune { 0 }, pulsewidth { 1 };
    double phi = -PI, Y0 = 0, Y1 = 0, dphif = 0, envf = 0;
    void process (float* L, float* R, int n, double t) override
    {
        float f[kBlock], d[kBlock], pw[kBlock];
        frequency.render (f, n, t, invSr); detune.render (d, n, t, invSr); pulsewidth.render (pw, n, t, invSr);
        double env = 1;
        for (int i = 0; i < n; ++i)
        {
            if (t + i * invSr >= stopAt) { L[i] = R[i] = 0; continue; }
            const double w = (1 - clamp (pw[i], -0.99, 0.99)) * PI;
            const double freq = semis (f[i], d[i] / 100), dphi = freq * TWO_PI * invSr;
            dphif += 0.1 * (dphi - dphif);
            env *= 0.9998;
            envf += 0.1 * (env - envf);
            const double B = std::max (0.0, 2.3 * (1 - 0.0001 * freq));
            phi += dphif;
            if (phi >= PI) phi -= TWO_PI;
            const double o0 = std::cos (phi + B * Y0); Y0 = 0.5 * (o0 + Y0);
            const double o1 = std::cos (phi + B * Y1 + w); Y1 = 0.5 * (o1 + Y1);
            L[i] = R[i] = (float) (0.15 * (o0 - o1) * envf);
        }
    }
    Param* param (std::string_view name) override
    {
        if (name == "frequency") return &frequency;
        if (name == "detune") return &detune;
        if (name == "pulsewidth") return &pulsewidth;
        return nullptr;
    }
};

struct WavetableSource : Source
{
    Param frequency { 440 }, detune { 0 }, freqspread { 0.18 }, position { 0 }, warp { 0 }, warpMode { 0 }, panspread { 0.7 }, phaserand { 0 };
    int voices = 1;
    std::vector<std::vector<float>> frames;
    std::vector<double> phases;
    Rng rng;

    static double mirror (double x) { return 1 - std::abs (2 * x - 1); }
    static double toBitsN (double amt, double mn, double mx) { return std::floor (std::pow (2.0, mx + (mn - mx) * amt) + 0.5); }
    static uint32_t hash32 (uint32_t u)
    {
        u = u + 0x7ed55d16 + (u << 12); u = u ^ 0xc761c23c ^ (u >> 19); u = u + 0x165667b1 + (u << 5);
        u = (u + 0xd3a2646c) ^ (u << 9); u = u + 0xfd7046c5 + (u << 3); u = u ^ 0xb55a4f09 ^ (u >> 16);
        return u;
    }
    static double hash01 (int64_t i) { return (hash32 ((uint32_t) i) >> 8) / 16777216.0; }
    static double vnoise (double x) { const double i = std::floor (x), f = x - i; const double a = hash01 ((int64_t) i), b = hash01 ((int64_t) i + 1); return a + (b - a) * f; }
    static double brownian (double x)
    {
        double amp = 0.5, sum = 0, norm = 0, fr = 1;
        for (int o = 0; o < 4; ++o) { sum += amp * vnoise (x * fr); norm += amp; amp *= 0.5; fr *= 2; }
        return (sum / norm) * 2 - 1;
    }
    double warpPhase (double phase, double amt, int mode)
    {
        switch (mode)
        {
            case 1: { const double a = 0.01 + 0.99 * amt; return phase < a ? (0.5 * phase) / a : 0.5 + (0.5 * (phase - a)) / (1 - a); }
            case 2: return mirror (warpPhase (phase, amt, 1));
            case 3: return std::pow (phase, 1 + 3 * amt);
            case 4: return std::pow (phase, 1 / (1 + 3 * amt));
            case 5: return amt < 0.5 ? warpPhase (phase, 1 - 2 * amt, 3) : warpPhase (phase, 2 * amt - 1, 2);
            case 6: return std::fmod (phase * std::pow (16.0, amt * amt), 1.0);
            case 7: { const double n = toBitsN (amt, 2, 12); return std::floor (phase * n) / n; }
            case 8: { const double k = 1 + std::max (1.0, std::floor (7 * amt + 0.5)); return std::abs (frac (k * phase) - 0.5) * 2; }
            case 9: { const double w = clamp (0.5 + 0.49 * (2 * amt - 1), 0, 1); return phase < w ? (phase / w) * 0.5 : 0.5 + ((phase - w) / (1 - w)) * 0.5; }
            case 10: return frac (phase + 0.5 * amt * std::sin (TWO_PI * 3 * phase));
            case 11: return frac (phase + 0.5 * amt * std::sin (TWO_PI * toBitsN (amt, 1, 6) * phase));
            case 12: { const double r = 3.7 + 0.3 * amt; return clamp ((1 - amt) * phase + amt * r * phase * (1 - phase), 0, 1); }
            case 13:
            {
                auto isPrime = [] (int64_t n) { if (n < 2) return false; if (n % 2 == 0) return n == 2; for (int64_t d = 3; d * d <= n; d += 2) if (n % d == 0) return false; return true; };
                auto n = (int64_t) toBitsN (amt, 3, 12);
                while (! isPrime (n)) ++n;
                return std::floor (phase * (double) n) / (double) n;
            }
            case 14:
            {
                const int b = (int) std::floor (12 + (3 - 12) * amt + 0.5), n = 1 << b;
                int idx = (int) std::floor (phase * n), r = 0;
                for (int i = 0; i < b; ++i) { r = (r << 1) | (idx & 1); idx >>= 1; }
                return (double) r / n;
            }
            case 15: return frac (phase + 0.25 * amt * brownian (64 * phase));
            case 16: { const double g = 2 + 4 * amt, num = phase * g, den = phase + (1 - phase) * g; return clamp (den > 1e-12 ? num / den : 0, 0, 1); }
            case 17:
            {
                const double gap = clamp (0.8 * amt, 0, 1), a = 0.5 * (1 - gap), b = 0.5 * (1 + gap);
                if (phase < a) return (phase / a) * 0.5;
                if (phase > b) return 0.5 * (1 + (phase - b) / (1 - b));
                return 0.5;
            }
            case 18: { double x = phase; const double r = 3.6 + 0.4 * amt; const int it = 1 + (int) std::floor (2 * amt + 0.5); for (int i = 0; i < it; ++i) x = r * x * (1 - x); return clamp (x, 0, 1); }
            case 19:
            {
                const double k = 1 + 10 * amt, y = 1 / (1 + std::exp (-k * (phase - 0.5)));
                const double y0 = 1 / (1 + std::exp (0.5 * k)), y1 = 1 / (1 + std::exp (-0.5 * k));
                return (y - y0) / (y1 - y0);
            }
            case 20: return frac (phase + 0.5 * std::sin (TWO_PI * phase) * amt);
            default: return phase;
        }
    }
    static double sampleFrame (const std::vector<float>& fr, double ph)
    {
        const double pos = ph * (double) fr.size();
        size_t i = (size_t) pos;
        if (i >= fr.size()) i = 0;
        const size_t i1 = i + 1 >= fr.size() ? 0 : i + 1;
        return fr[i] + (fr[i1] - fr[i]) * (pos - std::floor (pos));
    }
    void process (float* L, float* R, int n, double t) override
    {
        float f[kBlock], d[kBlock], fs[kBlock], pos[kBlock], wp[kBlock], wm[kBlock], ps[kBlock], pr[kBlock];
        frequency.render (f, n, t, invSr); detune.render (d, n, t, invSr); freqspread.render (fs, n, t, invSr);
        position.render (pos, n, t, invSr); warp.render (wp, n, t, invSr); warpMode.render (wm, n, t, invSr);
        panspread.render (ps, n, t, invSr); phaserand.render (pr, n, t, invSr);
        const double numFrames = (double) frames.size();
        for (int i = 0; i < n; ++i)
        {
            L[i] = R[i] = 0;
            if (t + i * invSr >= stopAt || frames.empty()) continue;
            const double idx = clamp (pos[i], 0, 1) * (numFrames - 1);
            const size_t fIdx = (size_t) idx;
            const double interp = idx - (double) fIdx, amt = clamp (wp[i], 0, 1);
            const int mode = (int) wm[i];
            const double spread = voices > 1 ? clamp (ps[i], 0, 1) : 0;
            const double g1 = std::sqrt (0.5 - 0.5 * spread), g2 = std::sqrt (0.5 + 0.5 * spread);
            const double fr = semis (f[i], d[i] / 100), norm = 1 / std::sqrt ((double) voices);
            const double scale = voices < 2 ? 0 : fs[i] / (voices - 1), center = fs[i] * 0.5;
            for (int v = 0; v < voices; ++v)
            {
                auto& ph = phases[(size_t) v];
                if (ph < 0) ph = rng.next() * clamp (pr[i], 0, 1);
                const double wph = warpPhase (ph, amt, mode);
                double s = lerp (sampleFrame (frames[fIdx], wph), sampleFrame (frames[std::min (frames.size() - 1, fIdx + 1)], wph), interp);
                if (mode == 21 && ph < amt) s = -s;
                const bool odd = v & 1;
                L[i] += (float) (s * (odd ? g2 : g1) * norm);
                R[i] += (float) (s * (odd ? g1 : g2) * norm);
                ph = frac (ph + semis (fr, voices < 2 ? 0 : v * scale - center) * invSr);
            }
        }
    }
    Param* param (std::string_view name) override
    {
        if (name == "frequency") return &frequency;
        if (name == "detune") return &detune;
        if (name == "freqspread") return &freqspread;
        if (name == "position") return &position;
        if (name == "warp") return &warp;
        if (name == "panspread") return &panspread;
        return nullptr;
    }
};

struct SampleSource : Source // AudioBufferSourceNode
{
    std::shared_ptr<const SampleBuffer> buf;
    Param playbackRate { 1 }, detune { 0 };
    double pos = 0, start = 0, rateScale = 1, loopStart = 0, loopEnd = 0;
    bool loop = false, reversed = false, begun = false;
    void process (float* L, float* R, int n, double t) override
    {
        float r[kBlock], d[kBlock];
        playbackRate.render (r, n, t, invSr); detune.render (d, n, t, invSr);
        const double len = (double) buf->length();
        for (int i = 0; i < n; ++i)
        {
            const double now = t + i * invSr;
            if (now < start || now >= stopAt || (! loop && (pos >= len || pos < 0))) { L[i] = R[i] = 0; continue; }
            const size_t i0 = (size_t) pos, i1 = std::min (i0 + 1, buf->length() - 1);
            const double fr = pos - std::floor (pos);
            auto at = [&] (int c, size_t k) { return buf->ch[c][reversed ? buf->length() - 1 - k : k]; };
            L[i] = (float) lerp (at (0, i0), at (0, i1), fr);
            R[i] = (float) lerp (at (1, i0), at (1, i1), fr);
            pos += r[i] * std::pow (2.0, d[i] / 1200.0) * rateScale;
            if (loop && loopEnd > loopStart && pos >= loopEnd) pos = loopStart + std::fmod (pos - loopStart, loopEnd - loopStart);
        }
    }
    Param* param (std::string_view name) override
    {
        if (name == "playbackRate" || name == "frequency") return &playbackRate;
        if (name == "detune") return &detune;
        return nullptr;
    }
};

struct PcmSource : Source // pre-rendered by the JS engine (bytebeat, zzfx)
{
    std::vector<float> pcm;
    double rate = 1, pos = 0;
    void process (float* L, float* R, int n, double t) override
    {
        for (int i = 0; i < n; ++i)
        {
            const size_t k = (size_t) pos;
            L[i] = R[i] = (t + i * invSr >= stopAt || k >= pcm.size()) ? 0.0f : pcm[k];
            pos += rate;
        }
    }
};

struct BusSource : Source
{
    const Bus* bus = nullptr;
    void process (float* L, float* R, int n, double t) override
    {
        for (int i = 0; i < n; ++i)
        {
            const bool on = t + i * invSr < stopAt;
            L[i] = on ? bus->L[i] : 0.0f;
            R[i] = on ? bus->R[i] : 0.0f;
        }
    }
};

// FeedbackDelayNode for inline FX-chain delays (orbit delays live in Orbit).
struct InlineDelay : Node
{
    std::vector<float> line[2];
    size_t w = 0, len;
    double wet, dry, fb;
    InlineDelay (double sr, double time, double feedback, double wetAmt, double dryAmt)
        : len ((size_t) std::max (1.0, time * sr)), wet (wetAmt), dry (dryAmt), fb (feedback)
    {
        line[0].assign (len, 0); line[1].assign (len, 0);
    }
    void process (float* L, float* R, int n, double) override
    {
        for (int i = 0; i < n; ++i)
        {
            for (int c = 0; c < 2; ++c)
            {
                float* io = c ? R : L;
                const float del = line[c][w];
                line[c][w] = (float) (io[i] + del * fb);
                io[i] = (float) (io[i] * dry + del * wet);
            }
            w = (w + 1) % len;
        }
    }
};

//==============================================================================
struct Connection : Modulator // FM operator output * amount * modulator frequency -> target
{
    const ModOsc* src;
    Param amt;
    double scale, invSr;
    Connection (const ModOsc* s, double a, double sc, double inv) : src (s), amt (a), scale (sc), invSr (inv) {}
    void render (int n, double t) override
    {
        float a[kBlock], o[kBlock];
        amt.render (a, n, t, invSr);
        for (int i = 0; i < n; ++i) o[i] = (float) (src->last[i] * a[i] * scale);
        emit (o, n);
    }
    Param* param (std::string_view name) override { return name == "gain" ? &amt : nullptr; }
};

struct BusMod : Modulator // connectBusModulator
{
    const Bus* bus;
    double dc, depth, lo, hi;
    void render (int n, double) override
    {
        float o[kBlock];
        for (int i = 0; i < n; ++i) o[i] = (float) clamp ((0.5 * (bus->L[i] + bus->R[i]) + dc) * depth, lo, hi);
        emit (o, n);
    }
};

//==============================================================================
struct Voice
{
    std::vector<std::unique_ptr<Node>> chain; // chain[0] is the source
    std::vector<std::unique_ptr<Modulator>> mods;
    std::vector<Param*> modTargets;
    double t = 0, end = 1, invSr = 1.0 / 48000;

    // routing (superdough's orbit/bus/analyser sends), applied by the mixer
    int orbit = 1, bus = -1, analyze = 0, cut = -1;
    double delay = 0, delaytime = 0, delayfeedback = 0, room = 0, busgain = 1, dry = -1, djf = -1;
    std::optional<double> roomsize, roomfade, roomlp, roomdim;
    juce::File roomIr;
    double irspeed = 1, irbegin = 0;
    struct Duck { int orbit; double onset, attack, depth; };
    std::vector<Duck> ducks;
    float fade = 1, fadeStep = 0; // voice stealing / cut groups
    bool preview = false; // the sound browser's, faded by Mixer::fadePreviews

    void render (float* L, float* R, int n)
    {
        for (auto* p : modTargets) p->clearMod();
        for (auto& m : mods) m->render (n, t);
        std::fill (L, L + n, 0.0f);
        std::fill (R, R + n, 0.0f);
        for (auto& node : chain) node->process (L, R, n, t);
        if (fadeStep != 0)
            for (int i = 0; i < n; ++i) { fade = std::max (0.0f, fade - fadeStep); L[i] *= fade; R[i] *= fade; }
        t += n * invSr;
    }
    bool done() const { return t >= end || (fadeStep != 0 && fade <= 0); }
};

//==============================================================================
struct BuildEnv
{
    Ctx ctx;
    double cps = 0.5, cycle = 0;
    SampleLibrary* samples = nullptr;
    Bus* buses = nullptr;
    std::map<std::string, std::shared_ptr<const std::vector<float>>>* noiseCache = nullptr;
    const std::vector<float>* pcm = nullptr; // rendered by the JS engine (bytebeat/zzfx), at ctx.sr
    Rng* rng = nullptr;
};

std::unique_ptr<Voice> buildVoice (const juce::var& value, double hapDuration, BuildEnv& env, std::string& error);
} // namespace sd
