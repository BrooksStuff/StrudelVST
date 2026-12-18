#pragma once
// C++ port of the WebAudio pieces superdough uses (AudioParam automation, BiquadFilterNode,
// OscillatorNode, StereoPannerNode, DynamicsCompressorNode) and of superdough's AudioWorklets
// (js/node_modules/superdough/worklets.mjs). Function names follow the JS so the two can be compared.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

namespace sd
{
constexpr int kBlock = 128; // WebAudio render quantum; all nodes process at most this many frames
constexpr double PI = 3.14159265358979323846, TWO_PI = 2 * PI;

inline double clamp (double x, double lo, double hi) { return std::min (std::max (x, lo), hi); }
inline double frac (double x) { return x - std::floor (x); }
inline double mod (double n, double m) { return std::fmod (std::fmod (n, m) + m, m); }
inline double lerp (double a, double b, double n) { return n * (b - a) + a; }
inline double midiToFreq (double n) { return std::pow (2.0, (n - 69) / 12) * 440; }
inline double dbToLin (double db) { return std::pow (10.0, db / 20); }

struct Rng // per-voice; Math.random() stand-in
{
    uint64_t s;
    explicit Rng (uint64_t seed = 0x9E3779B97F4A7C15ull) : s (seed | 1) {}
    double next() { s ^= s << 13; s ^= s >> 7; s ^= s << 17; return (s >> 11) * (1.0 / 9007199254740992.0); }
};

//==============================================================================
// AudioParam: intrinsic value + timeline events + summed a-rate modulation inputs.
struct Param
{
    explicit Param (double v = 0, double lo = -3.4e38, double hi = 3.4e38) : value (v), minV (lo), maxV (hi) {}

    double value, minV, maxV;
    enum Type { Set, Linear, Exp };
    struct Ev { Type type; double t; double v; };
    std::vector<Ev> events;
    std::array<float, kBlock> mod {};
    bool hasMod = false;

    void setValueAtTime (double v, double t) { add ({ Set, t, v }); }
    void linearRampToValueAtTime (double v, double t) { add ({ Linear, t, v }); }
    void exponentialRampToValueAtTime (double v, double t) { add ({ Exp, t, v }); }

    // Fills out[0..n) for times t, t+dt, ... (monotonic across calls).
    void render (float* out, int n, double t, double dt)
    {
        for (int i = 0; i < n; ++i)
            out[i] = (float) clamp (automated (t + i * dt) + (hasMod ? mod[i] : 0.0), minV, maxV);
    }
    double first (double t) { return clamp (automated (t) + (hasMod ? mod[0] : 0.0), minV, maxV); } // k-rate read
    void clearMod() { if (hasMod) { mod.fill (0); } }

private:
    void add (Ev e)
    {
        auto it = std::upper_bound (events.begin(), events.end(), e.t, [] (double t, const Ev& x) { return t < x.t; });
        events.insert (it, e);
    }

    double automated (double t)
    {
        if (events.empty()) return value;
        if (idx == 0 && ! started) { cur = value; lastT = 0; started = true; }
        while (idx < events.size() && events[idx].t <= t)
        {
            cur = events[idx].v;
            lastT = events[idx].t;
            ++idx;
        }
        if (idx < events.size())
        {
            const auto& nx = events[idx];
            const double span = nx.t - lastT;
            if (span > 0)
            {
                const double p = (t - lastT) / span;
                if (nx.type == Linear) return cur + (nx.v - cur) * p;
                if (nx.type == Exp && cur * nx.v > 0) return cur * std::pow (nx.v / cur, p);
            }
        }
        return cur;
    }

    size_t idx = 0;
    double cur = 0, lastT = 0;
    bool started = false;
};

// getParamADSR (helpers.mjs)
inline void paramADSR (Param& param, double attack, double decay, double sustain, double release, double mn, double mx,
                       double begin, double end, bool exponential)
{
    if (exponential) { mn = mn == 0 ? 0.001 : mn; mx = mx == 0 ? 0.001 : mx; }
    auto ramp = [&] (double v, double t) { exponential ? param.exponentialRampToValueAtTime (v, t) : param.linearRampToValueAtTime (v, t); };
    const double range = mx - mn, sustainVal = mn + sustain * range, duration = end - begin;
    auto slope = [] (double y1, double y2, double x1, double x2) { return x2 - x1 == 0 ? 0 : (y2 - y1) / (x2 - x1); };
    auto envValAtTime = [&] (double time)
    {
        double val = attack > time ? time * slope (mn, mx, 0, attack) + mn : (time - attack) * slope (mx, sustainVal, 0, decay) + mx;
        if (exponential && val == 0) val = 0.001;
        return val;
    };
    param.setValueAtTime (mn, begin);
    if (attack > duration) ramp (envValAtTime (duration), end);
    else if (attack + decay > duration)
    {
        ramp (envValAtTime (attack), begin + attack);
        ramp (envValAtTime (duration), end);
    }
    else
    {
        ramp (envValAtTime (attack), begin + attack);
        ramp (envValAtTime (attack + decay), begin + attack + decay);
        param.setValueAtTime (sustainVal, end);
    }
    ramp (mn, end + release);
}

//==============================================================================
// Nodes process stereo blocks in place. Sources write into (cleared) buffers.
struct Ctx
{
    double sr = 48000, invSr = 1.0 / 48000;
};

struct Node
{
    virtual ~Node() = default;
    virtual void process (float* L, float* R, int n, double t) = 0;
    virtual Param* param (std::string_view) { return nullptr; }
};

struct GainNode : Node
{
    Param gain;
    explicit GainNode (double g) : gain (g) {}
    void process (float* L, float* R, int n, double t) override
    {
        if (gain.events.empty() && ! gain.hasMod)
        {
            const float g = (float) gain.value;
            for (int i = 0; i < n; ++i) { L[i] *= g; R[i] *= g; }
            return;
        }
        float g[kBlock];
        gain.render (g, n, t, dt);
        for (int i = 0; i < n; ++i) { L[i] *= g[i]; R[i] *= g[i]; }
    }
    Param* param (std::string_view name) override { return name == "gain" ? &gain : nullptr; }
    double dt = 1.0 / 48000;
};

// BiquadFilterNode with the WebAudio spec's coefficient formulas (Q in dB for lowpass/highpass).
struct Biquad : Node
{
    enum Type { Lowpass, Highpass, Bandpass, Notch } type;
    Param frequency { 350, 0, 24000 }, Q { 1 }, detune { 0 }, gain { 0 };
    Biquad (Type ty, const Ctx& c) : type (ty), ctx (c) { frequency.maxV = c.sr / 2; }

    void process (float* L, float* R, int n, double t) override
    {
        float f[kBlock], q[kBlock], d[kBlock];
        frequency.render (f, n, t, ctx.invSr);
        Q.render (q, n, t, ctx.invSr);
        detune.render (d, n, t, ctx.invSr);
        for (int i = 0; i < n; ++i)
        {
            if (i == 0 || f[i] != lf || q[i] != lq || d[i] != ld) coeffs (f[i], q[i], d[i]);
            L[i] = tick (L[i], 0);
            R[i] = tick (R[i], 1);
        }
    }
    Param* param (std::string_view name) override
    {
        if (name == "frequency") return &frequency;
        if (name == "Q") return &Q;
        if (name == "detune") return &detune;
        return nullptr;
    }

private:
    void coeffs (float fr, float q, float dt)
    {
        lf = fr; lq = q; ld = dt;
        const double nyq = ctx.sr / 2;
        const double f0 = clamp (fr * std::pow (2.0, dt / 1200.0), 0, nyq) / ctx.sr;
        const double w0 = TWO_PI * f0, cw = std::cos (w0), sw = std::sin (w0);
        double b0, b1, b2, a0, a1, a2;
        if (type == Lowpass || type == Highpass)
        {
            const double alpha = sw / (2 * std::pow (10.0, q / 20));
            const double s = type == Lowpass ? 1 - cw : 1 + cw;
            b0 = s / 2; b1 = type == Lowpass ? s : -s; b2 = s / 2;
            a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha;
            if (f0 >= 0.5) { b0 = type == Lowpass ? 1 : 0; b1 = b2 = 0; a0 = 1; a1 = a2 = 0; }
        }
        else
        {
            const double alpha = sw / (2 * std::max ((double) q, 1e-4));
            if (type == Bandpass) { b0 = alpha; b1 = 0; b2 = -alpha; }
            else { b0 = 1; b1 = -2 * cw; b2 = 1; }
            a0 = 1 + alpha; a1 = -2 * cw; a2 = 1 - alpha;
        }
        c[0] = b0 / a0; c[1] = b1 / a0; c[2] = b2 / a0; c[3] = a1 / a0; c[4] = a2 / a0;
    }
    float tick (float x, int ch)
    {
        auto& s = st[ch];
        const double y = c[0] * x + s[0];
        s[0] = c[1] * x - c[3] * y + s[1];
        s[1] = c[2] * x - c[4] * y;
        return (float) y;
    }
    Ctx ctx;
    double c[5] {};
    double st[2][2] {};
    float lf = -1, lq = -1, ld = -1;
};

struct StereoPanner : Node
{
    Param pan { 0, -1, 1 };
    double dt;
    explicit StereoPanner (double invSr) : dt (invSr) {}
    void process (float* L, float* R, int n, double t) override
    {
        float p[kBlock];
        pan.render (p, n, t, dt);
        for (int i = 0; i < n; ++i) // WebAudio stereo-input panning algorithm
        {
            const double x = p[i] <= 0 ? p[i] + 1 : p[i];
            const double gL = std::cos (x * PI / 2), gR = std::sin (x * PI / 2);
            const float l = L[i], r = R[i];
            if (p[i] <= 0) { L[i] = (float) (l + r * gL); R[i] = (float) (r * gR); }
            else { L[i] = (float) (l * gL); R[i] = (float) (r + l * gR); }
        }
    }
    Param* param (std::string_view name) override { return name == "pan" ? &pan : nullptr; }
};

//==============================================================================
// Modulators write into Param::mod of their targets.
struct Modulator
{
    virtual ~Modulator() = default;
    virtual void render (int n, double t) = 0;
    virtual Param* param (std::string_view) { return nullptr; }
    std::vector<Param*> targets;
    void emit (const float* v, int n)
    {
        for (auto* p : targets) { p->hasMod = true; for (int i = 0; i < n; ++i) p->mod[i] += v[i]; }
    }
};

// lfo-processor
inline double waveshape (int shape, double phase, double skew, double dt = 0)
{
    switch (shape)
    {
        case 0: { const double x = 1 - skew; return phase >= skew ? 1 / x - phase / x : phase / skew; } // tri
        case 1: return std::sin (TWO_PI * phase) * 0.5 + 0.5;
        case 2: return phase;
        case 3: return 1 - phase;
        case 4: return phase >= skew ? 0 : 1;
        default: (void) dt; return phase;
    }
}
inline int modulationShape (const std::string& s, double num, bool isNum)
{
    if (isNum) return (int) std::fmod (num, 5);
    if (s == "sine") return 1;
    if (s == "ramp") return 2;
    if (s == "saw") return 3;
    if (s == "square") return 4;
    return 0;
}

struct Lfo : Modulator
{
    Param frequency { 0.5 }, skew { 0.5 }, depth { 1 }, phaseoffset { 0 }, shape { 0 }, curve { 1 }, dcoffset { 0 }, mn { -1e9 }, mx { 1e9 };
    double begin = 0, end = 0, time = 0, invSr;
    explicit Lfo (double inv) : invSr (inv) {}
    void render (int n, double t) override
    {
        if (t >= end || t + n * invSr <= begin) return;
        const double f = frequency.first (t), dep = depth.first (t), sk = skew.first (t), cu = curve.first (t), dc = dcoffset.first (t);
        const double lo = mn.first (t), hi = mx.first (t);
        const int sh = (int) shape.first (t);
        if (phase < 0) phase = frac (time * f + phaseoffset.first (t));
        const double dt = f * invSr;
        float out[kBlock];
        for (int i = 0; i < n; ++i)
        {
            double v = (waveshape (sh, phase, sk) + dc) * dep;
            v = cu == 1 ? v : std::pow (v, cu);
            out[i] = (float) clamp (std::isnan (v) ? 0 : v, lo, hi);
            phase += dt;
            if (phase > 1) phase -= 1;
        }
        emit (out, n);
    }
    Param* param (std::string_view name) override
    {
        if (name == "frequency" || name == "rate") return &frequency;
        if (name == "depth") return &depth;
        if (name == "skew") return &skew;
        if (name == "curve") return &curve;
        if (name == "dcoffset" || name == "dc") return &dcoffset;
        if (name == "phase") return &phaseoffset;
        if (name == "shape") return &shape;
        return nullptr;
    }
    double phase = -1;
};

// envelope-processor
struct Envelope : Modulator
{
    Param attack { 0.01 }, decay { 0.1 }, sustain { 0.5 }, release { 0.1 }, aCurve { 0 }, dCurve { 0 }, rCurve { 0 }, depth { 1 }, mn { -1e9 }, mx { 1e9 };
    double begin = 0, end = 0, holdEnd = 0, invSr;
    explicit Envelope (double inv) : invSr (inv) {}
    static double warp (double p, double c, double s = 8)
    {
        if (p == 0 || p == 1) return p;
        return c > 0 ? 1 - std::pow (1 - p, 1 + s * c) : std::pow (p, 1 - s * c);
    }
    void render (int n, double t) override
    {
        if (t >= end) return;
        float out[kBlock];
        for (int i = 0; i < n; ++i)
        {
            const double now = t + i * invSr;
            if (now <= begin) { out[i] = 0; continue; }
            const double a = attack.first (t), d = decay.first (t), s = sustain.first (t), r = release.first (t);
            const double el = now - begin, sus = holdEnd - begin;
            if (el < a) val = start + (1 - start) * warp (std::min (1.0, el / std::max (a, 1e-9)), aCurve.first (t));
            else if (el < a + d) val = 1 + (s - 1) * warp (std::min (1.0, el / std::max (a + d, 1e-9)), dCurve.first (t));
            else if (el < sus) val = s;
            else if (el < sus + r) val = s * (1 - warp (std::min (1.0, el / std::max (sus + r, 1e-9)), rCurve.first (t)));
            else val = 0;
            out[i] = (float) clamp (val * depth.first (t), mn.first (t), mx.first (t));
        }
        emit (out, n);
    }
    Param* param (std::string_view name) override
    {
        if (name == "attack") return &attack;
        if (name == "decay") return &decay;
        if (name == "sustain") return &sustain;
        if (name == "release") return &release;
        if (name == "depth") return &depth;
        return nullptr;
    }
    double val = 0, start = 0;
};

// Plain oscillator used as a modulator (vibrato, FM operators). Sine/square/saw/triangle or looped noise.
struct ModOsc : Modulator
{
    Param frequency { 440 }, detune { 0 };
    int wave = 1; // 0 tri 1 sine 2 square 3 saw 4+ noise (uses buffer)
    const std::vector<float>* noise = nullptr;
    Param outGain { 1 }; // fm amount * modfreq, or vibmod*100
    Param env { 1 };     // optional ADSR gain
    double begin = 0, end = 1e9, invSr;
    explicit ModOsc (double inv) : invSr (inv) {}
    float last[kBlock] {};
    void render (int n, double t) override
    {
        float f[kBlock], dtn[kBlock], g[kBlock], e[kBlock];
        frequency.render (f, n, t, invSr);
        detune.render (dtn, n, t, invSr);
        outGain.render (g, n, t, invSr);
        env.render (e, n, t, invSr);
        for (int i = 0; i < n; ++i)
        {
            const double now = t + i * invSr;
            if (now < begin || now >= end) { last[i] = 0; continue; }
            double x;
            if (noise) x = (*noise)[(size_t) (noisePos++ % noise->size())];
            else
            {
                switch (wave)
                {
                    case 0: x = 1 - 4 * std::abs (phase - 0.5); x = -x; break;
                    case 2: x = phase < 0.5 ? 1 : -1; break;
                    case 3: x = 2 * phase - 1; break;
                    default: x = std::sin (TWO_PI * phase); break;
                }
                phase = frac (phase + f[i] * std::pow (2.0, dtn[i] / 1200.0) * invSr);
            }
            last[i] = (float) (x * e[i]);
            const float o = (float) (last[i] * g[i]);
            for (auto* p : targets) { p->hasMod = true; p->mod[i] += o; }
        }
    }
    Param* param (std::string_view name) override
    {
        if (name == "frequency") return &frequency;
        if (name == "detune") return &detune;
        if (name == "gain") return &outGain;
        return nullptr;
    }
    double phase = 0;
    uint64_t noisePos = 0;
};

//==============================================================================
// Effect worklets
struct Coarse : Node
{
    Param coarse { 1 };
    void process (float* L, float* R, int n, double t) override
    {
        const int c = (int) std::max (1.0, coarse.first (t));
        for (int i = 0; i < n; ++i)
        {
            if (count++ % c == 0) { hl = L[i]; hr = R[i]; }
            L[i] = hl; R[i] = hr;
        }
    }
    Param* param (std::string_view name) override { return name == "coarse" ? &coarse : nullptr; }
    float hl = 0, hr = 0;
    uint64_t count = 0;
};

struct Crush : Node
{
    Param crush { 8 };
    void process (float* L, float* R, int n, double t) override
    {
        const double x = std::pow (2.0, std::max (1.0, crush.first (t)) - 1);
        for (int i = 0; i < n; ++i) { L[i] = (float) (std::round (L[i] * x) / x); R[i] = (float) (std::round (R[i] * x) / x); }
    }
    Param* param (std::string_view name) override { return name == "crush" ? &crush : nullptr; }
};

struct Shape : Node
{
    Param shape { 0 }, postgain { 1 };
    void process (float* L, float* R, int n, double t) override
    {
        double s = shape.first (t);
        s = s < 1 ? s : 1.0 - 4e-10;
        s = (2.0 * s) / (1.0 - s);
        const double pg = clamp (postgain.first (t), 0.001, 1);
        auto f = [&] (float x) { return (float) (((1 + s) * x) / (1 + s * std::abs (x)) * pg); };
        for (int i = 0; i < n; ++i) { L[i] = f (L[i]); R[i] = f (R[i]); }
    }
    Param* param (std::string_view name) override { return name == "shape" ? &shape : name == "postgain" ? &postgain : nullptr; }
};

// Distortion algorithms (helpers.mjs)
inline double dsoft (double x, double k) { return std::tanh (x * (1 + k)); }
inline double dfold (double x, double k) { const double y = (1 + 0.5 * k) * x; return 1 - std::abs (mod (y + 1, 4) - 2); }
inline double ddiode (double x, double k, bool asym)
{
    const double g = 1 + 2 * k, sq = std::log1p (k), t = sq / (1 + sq), bias = 0.07 * t;
    const double pos = dsoft (x + bias, 2 * k), neg = dsoft (asym ? bias : -x + bias, 2 * k);
    const double sech = 1 / std::cosh (g * bias);
    return dsoft ((pos - neg) / std::max (1e-8, (asym ? 1 : 2) * g * sech * sech), k);
}
inline double distortAlgo (int algo, double x, double k)
{
    switch (algo % 9)
    {
        case 0: return ((1 + k) * x) / (1 + k * std::abs (x));            // scurve
        case 1: return dsoft (x, k);                                     // soft
        case 2: return clamp ((1 + k) * x, -1, 1);                       // hard
        case 3: { const double sq = std::log1p (k), t = sq / (1 + sq);   // cubic
                  return dsoft ((x - (t / 3) * x * x * x) / (1 - t / 3), k); }
        case 4: return ddiode (x, k, false);                             // diode
        case 5: return ddiode (x, k, true);                              // asym
        case 6: return dfold (x, k);                                     // fold
        case 7: return std::sin (PI / 2 * dfold (x, k));                 // sinefold
        default:                                                         // chebyshev
        {
            const double kl = 10 * std::log1p (k);
            double tnm1 = 1, tnm2 = x, y = 0;
            for (int i = 1; i < 64; ++i)
            {
                if (i < 2) { y += tnm2; continue; }
                const double tn = 2 * x * tnm1 - tnm2;
                tnm2 = tnm1; tnm1 = tn;
                if (i % 2 == 0) y += std::min ((1.3 * kl) / i, 2.0) * tn;
            }
            return dsoft (y, kl / 20);
        }
    }
}
inline int distortAlgoIndex (const std::string& name)
{
    static const char* names[] = { "scurve", "soft", "hard", "cubic", "diode", "asym", "fold", "sinefold", "chebyshev" };
    for (int i = 0; i < 9; ++i) if (name == names[i]) return i;
    return 0;
}

struct Distort : Node
{
    Param distort { 0 }, postgain { 1 };
    int algo = 0;
    double invSr;
    explicit Distort (double inv) : invSr (inv) {}
    void process (float* L, float* R, int n, double t) override
    {
        float d[kBlock], pg[kBlock];
        distort.render (d, n, t, invSr);
        postgain.render (pg, n, t, invSr);
        for (int i = 0; i < n; ++i)
        {
            const double k = std::expm1 (d[i]), g = clamp (pg[i], 0.001, 1);
            L[i] = (float) (g * distortAlgo (algo, L[i], k));
            R[i] = (float) (g * distortAlgo (algo, R[i], k));
        }
    }
    Param* param (std::string_view name) override { return name == "distort" ? &distort : name == "postgain" ? &postgain : nullptr; }
};

inline double fastTanh (double x) { const double x2 = x * x; return (x * (27.0 + x2)) / (27.0 + 9.0 * x2); }

struct Ladder : Node
{
    Param frequency { 500 }, q { 1 }, drive { 0.69 };
    double invSr;
    explicit Ladder (double inv) : invSr (inv) {}
    void process (float* L, float* R, int n, double t) override
    {
        const double res = q.first (t), dr = clamp (std::exp (drive.first (t)), 0.1, 2000);
        double cutoff = frequency.first (t) * TWO_PI * invSr;
        cutoff = cutoff > 1 ? 1 : cutoff;
        const double k = std::min (8.0, res * 0.13), makeup = (1 / dr) * std::min (1.75, 1 + k);
        for (int i = 0; i < n; ++i)
            for (int ch = 0; ch < 2; ++ch)
            {
                float* io = ch ? R : L;
                auto& s = p[ch];
                const double out = s[3] * 0.360891 + s[4] * 0.41729 + s[5] * 0.177896 + s[6] * 0.0439725;
                s[6] = s[5]; s[5] = s[4]; s[4] = s[3];
                s[0] += (fastTanh (io[i] * dr - k * out) - fastTanh (s[0])) * cutoff;
                s[1] += (fastTanh (s[0]) - fastTanh (s[1])) * cutoff;
                s[2] += (fastTanh (s[1]) - fastTanh (s[2])) * cutoff;
                s[3] += (fastTanh (s[2]) - fastTanh (s[3])) * cutoff;
                io[i] = (float) (out * makeup);
            }
    }
    Param* param (std::string_view name) override
    {
        if (name == "frequency") return &frequency;
        if (name == "Q" || name == "q") return &q;
        if (name == "drive") return &drive;
        return nullptr;
    }
    double p[2][7] {};
};

// vowel.mjs: five parallel bandpass formants, makeup gain 8
struct Vowel : Node
{
    struct Formant { double f, g, q; };
    std::vector<std::unique_ptr<Biquad>> filters;
    std::array<double, 5> gains {};
    Vowel (const std::string& letter, const Ctx& c, bool& ok)
    {
        static const struct { const char* name; double f[5], g[5], q[5]; } table[] = {
            { "a", { 660, 1120, 2750, 3000, 3350 }, { 1, 0.5012, 0.0708, 0.0631, 0.0126 }, { 80, 90, 120, 130, 140 } },
            { "e", { 440, 1800, 2700, 3000, 3300 }, { 1, 0.1995, 0.1259, 0.1, 0.1 }, { 70, 80, 100, 120, 120 } },
            { "i", { 270, 1850, 2900, 3350, 3590 }, { 1, 0.0631, 0.0631, 0.0158, 0.0158 }, { 40, 90, 100, 120, 120 } },
            { "o", { 430, 820, 2700, 3000, 3300 }, { 1, 0.3162, 0.0501, 0.0794, 0.01995 }, { 40, 80, 100, 120, 120 } },
            { "u", { 370, 630, 2750, 3000, 3400 }, { 1, 0.1, 0.0708, 0.0316, 0.01995 }, { 40, 60, 100, 120, 120 } },
            { "ae", { 650, 1515, 2400, 3000, 3350 }, { 1, 0.5, 0.1008, 0.0631, 0.0126 }, { 80, 90, 120, 130, 140 } },
            { "aa", { 560, 900, 2570, 3000, 3300 }, { 1, 0.5, 0.0708, 0.0631, 0.0126 }, { 80, 90, 120, 130, 140 } },
            { "oe", { 500, 1430, 2300, 3000, 3300 }, { 1, 0.2, 0.0708, 0.0316, 0.01995 }, { 40, 60, 100, 120, 120 } },
            { "ue", { 250, 1750, 2150, 3200, 3300 }, { 1, 0.1, 0.0708, 0.0316, 0.01995 }, { 40, 60, 100, 120, 120 } },
            { "y", { 400, 1460, 2400, 3000, 3300 }, { 1, 0.2, 0.0708, 0.0316, 0.02995 }, { 40, 60, 100, 120, 120 } },
            { "uh", { 600, 1250, 2100, 3100, 3500 }, { 1, 0.3, 0.0608, 0.0316, 0.01995 }, { 40, 70, 100, 120, 130 } },
            { "un", { 500, 1240, 2280, 3000, 3500 }, { 1, 0.1, 0.1708, 0.0216, 0.02995 }, { 40, 60, 100, 120, 120 } },
            { "en", { 600, 1480, 2450, 3200, 3300 }, { 1, 0.15, 0.0708, 0.0316, 0.02995 }, { 40, 60, 100, 120, 120 } },
            { "an", { 700, 1050, 2500, 3000, 3300 }, { 1, 0.1, 0.0708, 0.0316, 0.02995 }, { 40, 60, 100, 120, 120 } },
            { "on", { 500, 1080, 2350, 3000, 3300 }, { 1, 0.1, 0.0708, 0.0316, 0.02995 }, { 40, 60, 100, 120, 120 } },
        };
        std::string l = letter;
        if (l == "\xC3\xA6") l = "ae"; else if (l == "\xC3\xB8" || l == "\xC3\xB6") l = "oe";
        else if (l == "\xC9\x91" || l == "\xC3\xA5") l = "aa"; else if (l == "\xC3\xBC") l = "ue"; else if (l == "\xC4\xB1") l = "y";
        ok = false;
        for (auto& v : table)
            if (l == v.name)
            {
                ok = true;
                for (int i = 0; i < 5; ++i)
                {
                    auto b = std::make_unique<Biquad> (Biquad::Bandpass, c);
                    b->frequency.value = v.f[i];
                    b->Q.value = v.q[i];
                    filters.push_back (std::move (b));
                    gains[(size_t) i] = v.g[i];
                }
            }
    }
    void process (float* L, float* R, int n, double t) override
    {
        float sumL[kBlock] {}, sumR[kBlock] {}, l[kBlock], r[kBlock];
        for (size_t f = 0; f < filters.size(); ++f)
        {
            std::copy (L, L + n, l);
            std::copy (R, R + n, r);
            filters[f]->process (l, r, n, t);
            for (int i = 0; i < n; ++i) { sumL[i] += (float) (l[i] * gains[f]); sumR[i] += (float) (r[i] * gains[f]); }
        }
        for (int i = 0; i < n; ++i) { L[i] = sumL[i] * 8; R[i] = sumR[i] * 8; }
    }
    Param* param (std::string_view name) override { return filters.empty() ? nullptr : filters[0]->param (name); }
};

// DynamicsCompressorNode (simplified Chrome algorithm: peak detector, soft knee, makeup, 6 ms lookahead).
struct Compressor : Node
{
    Param threshold { -24 }, knee { 30 }, ratio { 12 }, attack { 0.003 }, release { 0.25 };
    double invSr;
    std::vector<float> dl[2];
    size_t dw = 0;
    explicit Compressor (double inv) : invSr (inv)
    {
        const auto len = (size_t) std::max (1.0, 0.006 / inv); // Chrome's pre-delay
        dl[0].assign (len, 0); dl[1].assign (len, 0);
    }
    void process (float* L, float* R, int n, double t) override
    {
        const double th = threshold.first (t), kn = std::max (0.0, knee.first (t)), ra = std::max (1.0, ratio.first (t));
        const double ac = std::exp (-invSr / std::max (attack.first (t), 1e-4)), rc = std::exp (-invSr / std::max (release.first (t), 1e-3));
        auto curve = [&] (double db)
        {
            if (db < th - kn / 2) return db;
            if (kn > 0 && db < th + kn / 2) { const double x = db - th + kn / 2; return db + (1 / ra - 1) * x * x / (2 * kn); }
            return th + (db - th) / ra;
        };
        const double makeup = std::pow (dbToLin (-curve (0)), 0.6); // Chrome's empirical makeup
        for (int i = 0; i < n; ++i)
        {
            const double in = std::max (std::abs (L[i]), std::abs (R[i]));
            const double db = 20 * std::log10 (std::max (in, 1e-9));
            const double red = db - curve (db); // dB of gain reduction wanted
            env = red > env ? ac * env + (1 - ac) * red : rc * env + (1 - rc) * red;
            const float g = (float) (dbToLin (-env) * makeup);
            const float l = dl[0][dw], r = dl[1][dw];
            dl[0][dw] = L[i]; dl[1][dw] = R[i];
            dw = (dw + 1) % dl[0].size();
            L[i] = l * g; R[i] = r * g;
        }
    }
    Param* param (std::string_view name) override
    {
        if (name == "threshold") return &threshold;
        if (name == "ratio") return &ratio;
        if (name == "knee") return &knee;
        if (name == "attack") return &attack;
        if (name == "release") return &release;
        return nullptr;
    }
    double env = 0;
};

struct Transient : Node
{
    double attackCoeff, sustainCoeff, gainCoeff, attackAmt, sustainAmt, scaling, mix, avgGain = 1;
    double attEnv[2] {}, susEnv[2] {};
    Transient (double invSr, double attack, double sustain)
    {
        auto tc = [invSr] (double t) { return 1 - std::exp (-invSr / t); };
        attackCoeff = tc (0.003); sustainCoeff = tc (0.08); gainCoeff = tc (0.2);
        attackAmt = clamp (attack, -1, 1); sustainAmt = clamp (sustain, -1, 1);
        scaling = 0.5 + 5 * 0.1; mix = 1;
    }
    void process (float* L, float* R, int n, double) override
    {
        double avg = avgGain;
        for (int ch = 0; ch < 2; ++ch)
        {
            float* io = ch ? R : L;
            double a = attEnv[ch], s = susEnv[ch];
            avg = avgGain;
            for (int i = 0; i < n; ++i)
            {
                const double x = std::abs (io[i]);
                a = lerp (a, x, attackCoeff);
                s = lerp (s, x, sustainCoeff);
                const double peak = clamp ((scaling * (a - s)) / (s + 1e-6), -1.5, 1.5);
                const double g = clamp (dbToLin (attackAmt * std::max (peak, 0.0) * 18) * dbToLin (sustainAmt * std::max (-peak, 0.0) * 36), 0, 8);
                avg = lerp (avg, g, gainCoeff);
                double y = lerp (io[i], io[i] * g * (avg > 1e-3 ? 1 / avg : 1), mix);
                io[i] = (float) (y / (1 + std::abs (y)));
            }
            attEnv[ch] = a; susEnv[ch] = s;
        }
        avgGain = avg;
    }
};

// phase-vocoder-processor (OLA, 2048-point, hop 512), naive DFT-free version using a radix-2 FFT.
struct FFT
{
    int n;
    std::vector<double> cosT, sinT;
    explicit FFT (int size) : n (size), cosT ((size_t) size / 2), sinT ((size_t) size / 2)
    {
        for (int i = 0; i < size / 2; ++i) { cosT[(size_t) i] = std::cos (TWO_PI * i / size); sinT[(size_t) i] = std::sin (TWO_PI * i / size); }
    }
    void transform (std::vector<double>& re, std::vector<double>& im, bool inverse) const
    {
        for (int i = 1, j = 0; i < n; ++i)
        {
            int bit = n >> 1;
            for (; j & bit; bit >>= 1) j ^= bit;
            j ^= bit;
            if (i < j) { std::swap (re[(size_t) i], re[(size_t) j]); std::swap (im[(size_t) i], im[(size_t) j]); }
        }
        for (int len = 2; len <= n; len <<= 1)
            for (int i = 0; i < n; i += len)
                for (int k = 0; k < len / 2; ++k)
                {
                    const size_t w = (size_t) (k * (n / len));
                    const double wr = cosT[w], wi = inverse ? sinT[w] : -sinT[w];
                    const size_t a = (size_t) (i + k), b = (size_t) (i + k + len / 2);
                    const double xr = re[b] * wr - im[b] * wi, xi = re[b] * wi + im[b] * wr;
                    re[b] = re[a] - xr; im[b] = im[a] - xi;
                    re[a] += xr; im[a] += xi;
                }
    }
};

struct PhaseVocoder : Node
{
    static constexpr int N = 2048, hop = N / 4;
    Param pitchFactor { 1 };
    FFT fft { N };
    std::vector<float> inBuf[2], outBuf[2];
    std::vector<double> win, re, im, sre, sim, mags;
    std::vector<int> peaks;
    int filled = 0;
    double timeCursor = 0;
    PhaseVocoder()
        : win (N), re (N), im (N), sre (N), sim (N), mags (N / 2 + 1), peaks (N / 2 + 1)
    {
        for (int c = 0; c < 2; ++c) { inBuf[c].assign (N, 0); outBuf[c].assign (N + hop, 0); }
        for (int i = 0; i < N; ++i) win[(size_t) i] = 0.5 * (1 - std::cos (TWO_PI * i / N));
    }
    void process (float* L, float* R, int n, double t) override
    {
        for (int i = 0; i < n; ++i)
        {
            for (int c = 0; c < 2; ++c)
            {
                float* io = c ? R : L;
                inBuf[c][(size_t) (N - hop + filled)] = io[i];
                io[i] = outBuf[c][(size_t) filled];
            }
            if (++filled == hop)
            {
                double pf = pitchFactor.first (t);
                pf = std::max (0.0, (pf < 0 ? pf * 0.25 : pf) + 1);
                for (int c = 0; c < 2; ++c) frame (c, pf);
                timeCursor += hop;
                filled = 0;
            }
        }
    }
    void frame (int c, double pf)
    {
        auto& in = inBuf[c];
        for (int i = 0; i < N; ++i) { re[(size_t) i] = in[(size_t) i] * win[(size_t) i] * 1.62; im[(size_t) i] = 0; }
        fft.transform (re, im, false);
        const int M = N / 2 + 1;
        for (int i = 0; i < M; ++i) mags[(size_t) i] = re[(size_t) i] * re[(size_t) i] + im[(size_t) i] * im[(size_t) i];
        int nb = 0;
        for (int i = 2; i < M - 2;)
        {
            const double m = mags[(size_t) i];
            if (mags[(size_t) i - 1] >= m || mags[(size_t) i - 2] >= m || mags[(size_t) i + 1] >= m || mags[(size_t) i + 2] >= m) { ++i; continue; }
            peaks[(size_t) nb++] = i;
            i += 2;
        }
        std::fill (sre.begin(), sre.end(), 0.0);
        std::fill (sim.begin(), sim.end(), 0.0);
        for (int p = 0; p < nb; ++p)
        {
            const int pk = peaks[(size_t) p], pks = (int) std::floor (pk * pf + 0.5);
            if (pks > M) break;
            int startIdx = 0, endIdx = N;
            if (p > 0) startIdx = pk - (int) std::floor ((pk - peaks[(size_t) p - 1]) / 2.0 + 0.5);
            if (p < nb - 1) endIdx = pk + (int) std::floor ((peaks[(size_t) p + 1] - pk) / 2.0 + 1);
            const double omega = TWO_PI / N * (pks - pk);
            const double cr = std::cos (omega * timeCursor), ci = std::sin (omega * timeCursor);
            for (int j = startIdx - pk; j < endIdx - pk; ++j)
            {
                const int b = pk + j, bs = pks + j;
                if (bs >= M) break;
                if (b < 0 || bs < 0) continue;
                const double vr = re[(size_t) b], vi = im[(size_t) b];
                sre[(size_t) bs] += vr * cr - vi * ci;
                sim[(size_t) bs] += vr * ci + vi * cr;
            }
        }
        for (int i = 1; i < N / 2; ++i) { sre[(size_t) (N - i)] = sre[(size_t) i]; sim[(size_t) (N - i)] = -sim[(size_t) i]; }
        fft.transform (sre, sim, true);
        auto& out = outBuf[c];
        std::copy (out.begin() + hop, out.end(), out.begin());
        std::fill (out.end() - hop, out.end(), 0.0f);
        for (int i = 0; i < N; ++i) out[(size_t) i] += (float) (sre[(size_t) i] / N * win[(size_t) i] * 1.62 / 4);
        std::copy (in.begin() + hop, in.end(), in.begin());
    }
    Param* param (std::string_view name) override { return name == "pitchFactor" ? &pitchFactor : nullptr; }
};

//==============================================================================
// Noise buffers (noise.mjs), 2 seconds, looped.
inline std::vector<float> makeNoise (const std::string& type, double sr, double density, Rng& rng)
{
    std::vector<float> out ((size_t) (2 * sr));
    double last = 0, b0 = 0, b1 = 0, b2 = 0, b3 = 0, b4 = 0, b5 = 0, b6 = 0;
    for (auto& o : out)
    {
        const double white = rng.next() * 2 - 1;
        if (type == "brown") { last = (last + 0.02 * white) / 1.02; o = (float) last; }
        else if (type == "pink")
        {
            b0 = 0.99886 * b0 + white * 0.0555179; b1 = 0.99332 * b1 + white * 0.0750759;
            b2 = 0.969 * b2 + white * 0.153852;    b3 = 0.8665 * b3 + white * 0.3104856;
            b4 = 0.55 * b4 + white * 0.5329522;    b5 = -0.7616 * b5 - white * 0.016898;
            o = (float) ((b0 + b1 + b2 + b3 + b4 + b5 + b6 + white * 0.5362) * 0.11);
            b6 = white * 0.115926;
        }
        else if (type == "crackle") o = rng.next() < density * 0.01 ? (float) (rng.next() * 2 - 1) : 0.0f;
        else o = (float) white;
    }
    return out;
}

inline double polyBlep (double phase, double dt)
{
    dt = std::min (dt, 1 - dt);
    if (phase < dt) { phase /= dt; return 2 * phase - phase * phase - 1; }
    if (phase > 1 - dt) { phase = (phase - 1) / dt; return phase * phase + 2 * phase + 1; }
    return 0;
}
} // namespace sd
