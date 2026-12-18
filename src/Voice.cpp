#include "Voice.h"

namespace sd
{
namespace
{
const std::shared_ptr<const std::vector<float>>& noiseBuffer (BuildEnv& env, const std::string& type, double density = 0.03)
{
    auto key = type == "crackle" ? type + std::to_string (density) : type;
    auto& slot = (*env.noiseCache)[key];
    if (! slot) slot = std::make_shared<std::vector<float>> (makeNoise (type, env.ctx.sr, density, *env.rng));
    return slot;
}

int waveIndex (const std::string& s)
{
    if (s == "triangle" || s == "tri") return OscSource::Tri;
    if (s == "square" || s == "sqr") return OscSource::Square;
    if (s == "sawtooth" || s == "saw") return OscSource::Saw;
    if (s == "sine" || s == "sin") return OscSource::Sine;
    if (s == "user") return OscSource::User;
    if (s == "one") return OscSource::One;
    return -1;
}

double frequencyFromValue (const Val& v, double defaultNote = 36)
{
    double note = v.num ("note", 0);
    if (note == 0) note = defaultNote; // `note || defaultNote`
    double freq = v.num ("freq", 0);
    if (freq == 0) freq = midiToFreq (note);
    return freq * std::pow (2.0, v.num ("octave", 0));
}

struct Builder
{
    const juce::var& value;
    Val v { value };
    BuildEnv& env;
    Voice& voice;
    std::string& error;
    double duration;
    std::map<std::string, std::map<std::string, std::vector<std::pair<Node*, Modulator*>>>> nodes; // fx key -> name -> nodes

    double invSr() const { return env.ctx.invSr; }

    template <typename T, typename... A>
    T* add (const std::string& fx, const std::string& name, A&&... args)
    {
        auto node = std::make_unique<T> (std::forward<A> (args)...);
        auto* raw = node.get();
        voice.chain.push_back (std::move (node));
        if (! name.empty()) nodes[fx][name].push_back ({ raw, nullptr });
        return raw;
    }
    GainNode* gain (const std::string& fx, const std::string& name, double g)
    {
        auto* n = add<GainNode> (fx, name, g);
        n->dt = invSr();
        return n;
    }
    template <typename T>
    T* addMod (std::unique_ptr<T> m, const std::string& fx = {}, const std::string& name = {})
    {
        auto* raw = m.get();
        voice.mods.push_back (std::move (m));
        if (! name.empty()) nodes[fx][name].push_back ({ nullptr, raw });
        return raw;
    }
    void connect (Modulator* m, Param* target)
    {
        if (! target) return;
        m->targets.push_back (target);
        if (std::find (voice.modTargets.begin(), voice.modTargets.end(), target) == voice.modTargets.end()) voice.modTargets.push_back (target);
    }

    std::unique_ptr<Lfo> lfo (double begin, double end, double frequency, double depth, std::optional<double> dcoffset, std::optional<double> skew,
                              int shape, double time, double phaseoffset, double curve, std::optional<double> mn, std::optional<double> mx)
    {
        auto l = std::make_unique<Lfo> (invSr());
        const double dc = dcoffset.value_or (-0.5);
        l->begin = begin; l->end = end; l->time = time;
        l->frequency.value = frequency; l->depth.value = depth; l->dcoffset.value = dc;
        l->skew.value = skew.value_or (0.5); l->shape.value = shape; l->phaseoffset.value = phaseoffset; l->curve.value = curve;
        l->mn.value = mn.value_or (dc * depth); l->mx.value = mx.value_or (dc * depth + depth);
        return l;
    }
    int shapeOf (const Val& fx, const char* key)
    {
        return fx.has (key) ? modulationShape (fx.str (key), fx.num (key, 0), fx.isNum (key)) : 0;
    }

    // getPitchEnvelope
    void pitchEnvelope (Param& p, double holdEnd)
    {
        if (! (v.has ("pattack") || v.has ("pdecay") || v.has ("psustain") || v.has ("prelease") || v.has ("penv"))) return;
        const double penv = v.num ("penv", 1);
        const bool expo = v.num ("pcurve", 0) == 1;
        auto [a, d, s, r] = adsrValues (v.opt ("pattack"), v.opt ("pdecay"), v.opt ("psustain"), v.opt ("prelease"), std::array<double, 4> { 0.2, 0.001, 1, 0.001 });
        const double anchor = v.num ("panchor", s), cents = penv * 100;
        paramADSR (p, a, d, s, r, 0 - cents * anchor, cents - cents * anchor, 0, holdEnd, expo);
    }

    // getVibratoOscillator
    void vibrato (Param& p)
    {
        const double vib = v.num ("vib", 0);
        if (vib <= 0) return;
        auto m = std::make_unique<ModOsc> (invSr());
        m->frequency.value = vib;
        m->outGain.value = v.num ("vibmod", 0.5) * 100;
        auto* raw = addMod (std::move (m), "main", "vib");
        nodes["main"]["vib_gain"].push_back ({ nullptr, raw });
        connect (raw, &p);
    }

    // applyFM: up to 8 operators, fmi / fmiIJ matrix
    void fm (Param& carrier)
    {
        std::map<int, ModOsc*> ops;
        std::vector<std::pair<int, std::unique_ptr<Modulator>>> pending; // (source op, connection), rendered after their op
        std::vector<std::pair<int, std::unique_ptr<ModOsc>>> created;
        auto op = [&] (int idx) -> ModOsc*
        {
            if (ops.count (idx)) return ops[idx];
            const std::string s = idx == 1 ? "" : std::to_string (idx);
            auto m = std::make_unique<ModOsc> (invSr());
            const auto wave = v.str (("fmwave" + s).c_str(), "sine");
            if (wave == "white" || wave == "pink" || wave == "brown" || wave == "crackle") m->noise = noiseBuffer (env, wave).get();
            else m->wave = wave == "triangle" ? 0 : wave == "square" ? 2 : wave == "sawtooth" ? 3 : 1;
            m->frequency.value = carrier.value * v.num (("fmh" + s).c_str(), 1);
            auto at = v.opt (("fmattack" + s).c_str()), de = v.opt (("fmdecay" + s).c_str()), su = v.opt (("fmsustain" + s).c_str()), re = v.opt (("fmrelease" + s).c_str());
            if (at || de || su || re)
            {
                auto [a, d, ss, r] = adsrValues (at, de, su, re);
                paramADSR (m->env, a, d, ss, r, 0, 1, 0, duration, v.str (("fmenv" + s).c_str(), "exp") == "exp");
            }
            ops[idx] = m.get();
            created.push_back ({ idx, std::move (m) });
            return ops[idx];
        };
        for (int i = 1; i <= 8; ++i)
            for (int j = 0; j <= 8; ++j)
            {
                const std::string control = i == j + 1 ? "fmi" + (i == 1 ? std::string() : std::to_string (i)) : "fmi" + std::to_string (i) + std::to_string (j);
                const double amt = v.num (control.c_str(), 0);
                if (amt == 0) continue;
                auto* src = op (i);
                Param* target = j == 0 ? &carrier : (op (j)->noise ? nullptr : &op (j)->frequency);
                if (! target) continue;
                auto c = std::make_unique<Connection> (src, amt, src->frequency.value, invSr());
                nodes["main"]["fm_" + std::to_string (i) + "_gain"].push_back ({ nullptr, c.get() });
                connect (c.get(), target);
                pending.push_back ({ i, std::move (c) });
            }
        // render order: highest operator first, each followed by its outgoing connections
        std::sort (created.begin(), created.end(), [] (auto& a, auto& b) { return a.first > b.first; });
        for (auto& [idx, m] : created)
        {
            auto* raw = addMod (std::move (m), "main", "fm_" + std::to_string (idx));
            (void) raw;
            for (auto& [src, c] : pending)
                if (src == idx) voice.mods.push_back (std::move (c));
        }
    }

    // ---- sources -------------------------------------------------------------
    bool synth (int wave, const std::string& s, double& stop)
    {
        auto [a, d, su, r] = adsrValues (v.opt ("attack"), v.opt ("decay"), v.opt ("sustain"), v.opt ("release"), std::array<double, 4> { 0.001, 0.05, 0.6, 0.01 });
        auto* o = add<OscSource> ("main", "source");
        o->invSr = invSr();
        o->type = (OscSource::Type) wave;
        // partials = value.partials ?? value.n; a number means that many partials of weight 1
        const juce::var partials = v.has ("partials") ? value["partials"] : v.has ("n") ? value["n"] : juce::var();
        const bool hasPartials = partials.isArray() ? partials.size() > 0 : (! partials.isVoid() && (double) partials != 0);
        if (wave == OscSource::User && ! hasPartials) o->type = OscSource::Tri;
        else if (hasPartials && wave != OscSource::Sine && wave != OscSource::One) buildPartials (*o, s, partials);
        o->frequency.value = frequencyFromValue (v);
        vibrato (o->detune);
        pitchEnvelope (o->detune, duration);
        fm (o->frequency);
        if (const double nz = v.num ("noise", 0); nz != 0)
        {
            o->noise = noiseBuffer (env, "pink").get();
            auto wetfade = [] (double x) { return x < 0.5 ? 1 : 1 - (x - 0.5) / 0.5; };
            o->dryGain = wetfade (nz); o->wetGain = wetfade (1 - nz);
        }
        gain ("main", {}, 0.3);
        auto* envGain = gain ("main", {}, 1);
        paramADSR (envGain->gain, a, d, su, r, 0, 1, 0, duration, false);
        stop = duration + r + 0.01;
        o->stopAt = stop;
        return true;
    }

    void buildPartials (OscSource& o, const std::string& s, const juce::var& pv)
    {
        std::vector<double> partials;
        if (pv.isArray()) for (auto& x : *pv.getArray()) partials.push_back ((double) x);
        else partials.assign ((size_t) std::clamp ((double) pv, 1.0, 512.0), 1.0);
        if (partials.empty()) return;
        const auto& phases = value["phases"];
        const size_t N = 2048;
        o.table.assign (N, 0);
        for (size_t k = 0; k < partials.size(); ++k)
        {
            const double nn = (double) k + 1, mag = partials[k];
            double re = 0, im = 0;
            if (s == "sawtooth" || s == "saw") im = -1 / nn;
            else if (s == "square" || s == "sqr") im = (int) nn % 2 == 0 ? 0 : 1 / nn;
            else if (s == "triangle" || s == "tri") re = (int) nn % 2 == 0 ? 0 : 1 / (nn * nn);
            else im = 1;
            re *= mag; im *= mag;
            const double ph = phases.isArray() && k < (size_t) phases.size() ? (double) phases[(int) k] : 0;
            if (ph != 0) { const double c = std::cos (TWO_PI * ph), sn = std::sin (TWO_PI * ph); re = c * re - sn * im; im = sn * re + c * im; }
            for (size_t i = 0; i < N; ++i)
            {
                const double w = TWO_PI * nn * (double) i / N;
                o.table[i] += (float) (re * std::cos (w) + im * std::sin (w));
            }
        }
        float peak = 1e-9f;
        for (auto x : o.table) peak = std::max (peak, std::abs (x));
        for (auto& x : o.table) x /= peak;
        o.type = OscSource::User;
    }

    bool noiseSynth (const std::string& s, double& stop)
    {
        auto [a, d, su, r] = adsrValues (v.opt ("attack"), v.opt ("decay"), v.opt ("sustain"), v.opt ("release"), std::array<double, 4> { 0.001, 0.05, 0.6, 0.01 });
        auto* o = add<NoiseSource> ("main", "source");
        o->invSr = invSr();
        o->buf = s == "crackle" ? std::make_shared<std::vector<float>> (makeNoise (s, env.ctx.sr, v.num ("density", 0.03), *env.rng)) : noiseBuffer (env, s);
        gain ("main", {}, 0.3);
        auto* envGain = gain ("main", {}, 1);
        paramADSR (envGain->gain, a, d, su, r, 0, 1, 0, duration, false);
        stop = o->stopAt = duration + r + 0.01;
        return true;
    }

    bool sbd (double& stop)
    {
        const double decay = v.num ("decay", 0.5), pdecay = v.num ("pdecay", 0.5), penv = v.num ("penv", 36);
        auto* o = add<SbdSource> ("main", "source");
        o->invSr = invSr();
        o->freq = frequencyFromValue (v, 29);
        o->brown = noiseBuffer (env, "brown");
        o->detune.setValueAtTime (penv * 100, 0);
        o->detune.exponentialRampToValueAtTime (0.001, pdecay);
        o->g.setValueAtTime (1, 0.02);
        o->g.exponentialRampToValueAtTime (0.001, 0.02 + decay);
        o->noiseGain.setValueAtTime (1.2, 0);
        o->noiseGain.exponentialRampToValueAtTime (0.001, 0.025);
        double end = decay + 0.01;
        if (auto clip = v.opt ("clip")) end = std::min (*clip * duration, end);
        o->mix.setValueAtTime (1, end - 0.01);
        o->mix.linearRampToValueAtTime (0, end);
        stop = o->stopAt = end;
        return true;
    }

    bool supersaw (double& stop)
    {
        const double unison = clamp (v.num ("unison", 5), 1, 100);
        const double detune = v.num ("detune", v.num ("n", 0.18));
        auto [a, d, su, r] = adsrValues (v.opt ("attack"), v.opt ("decay"), v.opt ("sustain"), v.opt ("release"), std::array<double, 4> { 0.001, 0.05, 0.6, 0.01 });
        auto* o = add<SupersawSource> ("main", "source");
        o->invSr = invSr();
        o->voices = (int) unison;
        o->phases.resize ((size_t) o->voices);
        for (auto& p : o->phases) p = env.rng->next();
        o->frequency.value = frequencyFromValue (v);
        o->freqspread.value = detune;
        o->panspread.value = unison > 1 ? clamp (v.num ("spread", 0.6), 0, 1) : 0;
        pitchEnvelope (o->detune, duration);
        vibrato (o->detune);
        fm (o->frequency);
        auto* envGain = gain ("main", {}, 1);
        paramADSR (envGain->gain, a, d, su, r, 0, 0.3 / std::sqrt (unison), 0, duration, false);
        stop = o->stopAt = duration + r + 0.01;
        return true;
    }

    bool pulse (double& stop)
    {
        std::optional<double> pwrate = v.opt ("pwrate"), pwsweep = v.opt ("pwsweep");
        if (! pwsweep) pwsweep = pwrate ? 0.3 : 0.0;
        if (! pwrate) pwrate = 1;
        auto [a, d, su, r] = adsrValues (v.opt ("attack"), v.opt ("decay"), v.opt ("sustain"), v.opt ("release"), std::array<double, 4> { 0.001, 0.05, 0.6, 0.01 });
        auto* o = add<PulseSource> ("main", "source");
        o->invSr = invSr();
        o->frequency.value = frequencyFromValue (v);
        o->pulsewidth.value = v.num ("pw", 0.5);
        pitchEnvelope (o->detune, duration);
        vibrato (o->detune);
        fm (o->frequency);
        auto* envGain = gain ("main", {}, 1);
        paramADSR (envGain->gain, a, d, su, r, 0, 1, 0, duration, false);
        stop = o->stopAt = duration + r + 0.01;
        if (*pwsweep != 0)
            connect (addMod (lfo (0, stop, *pwrate, *pwsweep, std::nullopt, std::nullopt, 0, 0, 0, 1, std::nullopt, std::nullopt), "main", "pw_lfo"), &o->pulsewidth);
        return true;
    }

    bool busSource (double& stop)
    {
        auto [a, d, su, r] = adsrValues (v.opt ("attack"), v.opt ("decay"), v.opt ("sustain"), v.opt ("release"), std::array<double, 4> { 0.001, 0.05, 1, 0.01 });
        auto* o = add<BusSource> ("main", "source");
        o->invSr = invSr();
        o->bus = &env.buses[(int) mod (v.num ("n", 0), kNumBuses)];
        auto* envGain = gain ("main", {}, 0);
        paramADSR (envGain->gain, a, d, su, r, 0, 1, 0, duration, false);
        stop = o->stopAt = duration + r + 0.01;
        return true;
    }

    bool pcmSource (double& stop)
    {
        auto [a, d, su, r] = adsrValues (v.opt ("attack"), v.opt ("decay"), v.opt ("sustain"), v.opt ("release"), std::array<double, 4> { 0.001, 0.05, 0.6, 0.01 });
        auto* o = add<PcmSource> ("main", "source");
        o->invSr = invSr();
        o->pcm = *env.pcm;
        o->rate = 1;
        if (v.str ("s").rfind ("z", 0) == 0) // zzfx sounds carry their own envelope
        {
            stop = o->stopAt = (double) o->pcm.size() * env.ctx.invSr;
            return true;
        }
        auto* envGain = gain ("main", {}, 1);
        paramADSR (envGain->gain, a, d, su, r, 0, 1, 0, duration, false);
        stop = o->stopAt = duration + r + 0.01;
        return true;
    }

    bool sample (const std::string& s, double& stop)
    {
        double transpose = 0;
        const double midi = v.has ("freq") ? 12 * std::log2 (v.num ("freq", 440) / 440) + 69 : v.num ("note", 36);
        const auto file = env.samples->pick (s, v.num ("n", 0), midi, transpose);
        auto buf = env.samples->load (file);
        if (! buf || buf->length() == 0) { error = "could not load sound \"" + s + "\""; return false; }
        const double speed = v.num ("speed", 1);
        if (speed == 0) return false;
        auto [a, d, su, r] = adsrValues (v.opt ("attack"), v.opt ("decay"), v.opt ("sustain"), v.opt ("release"));
        auto* o = add<SampleSource> ("main", "source");
        o->invSr = invSr();
        o->buf = buf;
        const double bufDur = (double) buf->length() / buf->sampleRate;
        double rate = std::abs (speed) * std::pow (2.0, transpose / 12);
        if (v.str ("unit") == "c") rate *= bufDur;
        o->playbackRate.value = rate;
        o->rateScale = buf->sampleRate / env.ctx.sr;
        o->reversed = speed < 0;
        const double begin = v.num ("begin", 0), endFrac = v.num ("end", 1);
        o->pos = begin * (double) buf->length();
        o->start = v.num ("nudge", 0);
        if (v.has ("loop") && v.num ("loop", 0) != 0)
        {
            o->loop = true;
            o->loopStart = v.num ("loopBegin", 0) * (double) buf->length();
            o->loopEnd = v.num ("loopEnd", 1) * (double) buf->length();
        }
        const double sliceDuration = (endFrac - begin) * (bufDur / rate);
        double dur = duration;
        if (! v.has ("clip") && ! v.has ("loop") && ! v.has ("release")) dur = sliceDuration;
        vibrato (o->detune);
        auto* envGain = gain ("main", {}, 1);
        paramADSR (envGain->gain, a, d, su, r, 0, 1, 0, dur, false);
        pitchEnvelope (o->detune, dur);
        stop = o->stopAt = dur + r + 0.01;
        if (v.has ("cut")) voice.cut = (int) v.num ("cut", 0);
        return true;
    }

    bool wavetable (const std::string& s, double& stop)
    {
        double transpose = 0;
        const auto file = env.samples->pick (s, v.num ("n", 0), v.num ("note", 36), transpose);
        auto buf = env.samples->load (file);
        if (! buf || buf->length() == 0) { error = "could not load wavetable \"" + s + "\""; return false; }
        auto [a, d, su, r] = adsrValues (v.opt ("attack"), v.opt ("decay"), v.opt ("sustain"), v.opt ("release"));
        double holdEnd = duration;
        if (auto clip = v.opt ("clip")) holdEnd = std::min (*clip * duration, holdEnd);
        const double endWithRelease = holdEnd + r, envEnd = endWithRelease + 0.01;
        auto* o = add<WavetableSource> ("main", "source");
        o->invSr = invSr();
        o->rng = Rng ((uint64_t) (env.rng->next() * 1e15));
        const size_t frameLen = 2048, numFrames = std::max<size_t> (1, buf->length() / frameLen);
        for (size_t f = 0; f < numFrames; ++f)
        {
            std::vector<float> fr (frameLen, 0);
            for (size_t i = 0; i < frameLen && f * frameLen + i < buf->length(); ++i) fr[i] = buf->ch[0][f * frameLen + i];
            o->frames.push_back (std::move (fr));
        }
        int warpmode = 0;
        if (v.isNum ("warpmode")) warpmode = (int) v.num ("warpmode", 0);
        else if (v.has ("warpmode"))
        {
            static const char* names[] = { "NONE", "ASYM", "MIRROR", "BENDP", "BENDM", "BENDMP", "SYNC", "QUANT", "FOLD", "PWM", "ORBIT",
                                           "SPIN", "CHAOS", "PRIMES", "BINARY", "BROWNIAN", "RECIPROCAL", "WORMHOLE", "LOGISTIC", "SIGMOID", "FRACTAL", "FLIP" };
            const auto m = juce::String (v.str ("warpmode")).toUpperCase().toStdString();
            for (int i = 0; i < 22; ++i) if (m == names[i]) warpmode = i;
        }
        o->voices = (int) std::max (v.num ("unison", 1), 1.0);
        o->phases.assign ((size_t) o->voices, -1.0);
        o->frequency.value = frequencyFromValue (v);
        if (v.has ("detune")) o->freqspread.value = v.num ("detune", 0.18);
        o->position.value = v.num ("wt", 0);
        o->warp.value = v.num ("warp", 0);
        o->warpMode.value = warpmode;
        if (v.has ("spread")) o->panspread.value = v.num ("spread", 0.7);
        o->phaserand.value = (v.has ("wtphaserand") ? v.num ("wtphaserand", 0) != 0 : v.num ("unison", 1) > 1) ? 1 : 0;
        o->stopAt = envEnd;
        parameterModulators (o->position, holdEnd, endWithRelease, v.opt ("wt"), v.opt ("wtenv"), { v.opt ("wtattack"), v.opt ("wtdecay"), v.opt ("wtsustain"), v.opt ("wtrelease") },
                             v.has ("wtsync") ? std::optional<double> (env.cps * v.num ("wtsync", 1)) : v.opt ("wtrate"), v.opt ("wtdepth"), shapeOf (v, "wtshape"), v.opt ("wtskew"), v.num ("wtdc", 0), "wt_lfo");
        parameterModulators (o->warp, holdEnd, endWithRelease, v.opt ("warp"), v.opt ("warpenv"), { v.opt ("warpattack"), v.opt ("warpdecay"), v.opt ("warpsustain"), v.opt ("warprelease") },
                             v.has ("warpsync") ? std::optional<double> (env.cps * v.num ("warpsync", 1)) : v.opt ("warprate"), v.opt ("warpdepth"), shapeOf (v, "warpshape"), v.opt ("warpskew"), v.num ("warpdc", 0), "warp_lfo");
        vibrato (o->detune);
        fm (o->frequency);
        auto* envGain = gain ("main", {}, 1);
        paramADSR (envGain->gain, a, d, su, r, 0, 0.3, 0, holdEnd, false);
        pitchEnvelope (o->detune, holdEnd);
        stop = envEnd;
        return true;
    }

    // applyParameterModulators
    void parameterModulators (Param& p, double holdEnd, double end, std::optional<double> offset, std::optional<double> amount,
                              std::array<std::optional<double>, 4> adsr, std::optional<double> rate, std::optional<double> depth, int shape,
                              std::optional<double> skew, double dc, const char* lfoName)
    {
        const bool hasAdsr = adsr[0] || adsr[1] || adsr[2] || adsr[3];
        const double amt = amount.value_or (hasAdsr ? 0.5 : 0);
        const double mn = offset.value_or (0), mx = amt + mn;
        if (std::abs (mx - mn) > 0)
        {
            auto [a, d, s, r] = adsrValues (adsr[0], adsr[1], adsr[2], adsr[3], std::array<double, 4> { 0, 0.5, 0, 0.1 });
            paramADSR (p, a, d, s, r, mn, mx, 0, holdEnd, false);
        }
        const bool hasLfo = rate || skew || shape != 0;
        const double dep = depth.value_or (hasLfo ? 0.5 : 0);
        if (dep != 0)
            connect (addMod (lfo (0, end, rate.value_or (1), dep, dc, skew, shape, 0, 0, 1, std::nullopt, std::nullopt), "main", lfoName), &p);
    }

    // ---- effects -------------------------------------------------------------
    void filter (const std::string& fx, const Val& f, const char* type, const char* freqKey, const char* qKey, const char* pre,
                 const std::string& name, double end, bool twice)
    {
        for (int k = 0; k < (twice ? 2 : 1); ++k)
        {
            const double frequency = f.num (freqKey, 350);
            const bool ladder = value["ftype"].toString() == "ladder" || (v.isNum ("ftype") && (int) mod (v.num ("ftype", 0), 3) == 1);
            Param* freqParam;
            if (ladder && std::string (type) == "lowpass")
            {
                auto* l = add<Ladder> (fx, name, invSr());
                l->frequency.value = frequency;
                l->q.value = f.num (qKey, 1);
                l->drive.value = f.num ("drive", 0.69);
                freqParam = &l->frequency;
            }
            else
            {
                auto* b = add<Biquad> (fx, name, std::string (type) == "lowpass" ? Biquad::Lowpass : std::string (type) == "highpass" ? Biquad::Highpass : Biquad::Bandpass, env.ctx);
                b->frequency.value = frequency;
                b->Q.value = f.num (qKey, 1);
                freqParam = &b->frequency;
            }
            auto key = [&] (const char* suffix) { return std::string (pre) + suffix; };
            auto at = f.opt (key ("attack").c_str()), de = f.opt (key ("decay").c_str()), su = f.opt (key ("sustain").c_str()), re = f.opt (key ("release").c_str());
            auto envAmt = f.opt (key ("env").c_str());
            if (at || de || su || re || envAmt)
            {
                auto [a, d, s, r] = adsrValues (at, de, su, re, std::array<double, 4> { 0.005, 0.14, 0, 0.1 });
                const double e = envAmt.value_or (1), anchor = f.num ("fanchor", 0), ea = std::abs (e), offset = ea * anchor;
                double mn = clamp (std::pow (2.0, -offset) * frequency, 0, 20000), mx = clamp (std::pow (2.0, ea - offset) * frequency, 0, 20000);
                if (e < 0) std::swap (mn, mx);
                paramADSR (*freqParam, a, d, s, r, mn, mx, 0, end, true);
            }
            std::optional<double> rate = f.opt (key ("rate").c_str());
            if (auto sync = f.opt (key ("sync").c_str())) rate = env.cps * *sync;
            auto depth = f.opt (key ("depth").c_str()), depthf = f.opt (key ("depthfrequency").c_str()), skew = f.opt (key ("skew").c_str());
            const bool hasShape = f.has (key ("shape").c_str());
            if (depth || depthf || skew || hasShape || rate)
            {
                const double modDepth = depthf.value_or (depth.value_or (1) * frequency);
                if (modDepth != 0)
                    connect (addMod (lfo (0, end, rate.value_or (env.cps), modDepth, f.opt (key ("dc").c_str()).value_or (-0.5), skew, shapeOf (f, key ("shape").c_str()),
                                          env.cycle / env.cps, 0, 1, -frequency + 30, 20000 - frequency), fx, name + "_lfo"),
                             freqParam);
            }
        }
    }

    void fxStage (const juce::var& fxValue, const std::string& key, double end, double endWithRelease)
    {
        const Val f { fxValue };
        const bool main = key == "main";

        if (f.has ("stretch")) add<PhaseVocoder> (key, "stretch")->pitchFactor.value = f.num ("stretch", 0);
        if (f.has ("transient")) add<Transient> (key, "transient", invSr(), f.num ("transient", 0), f.num ("transsustain", 0));

        const double g = f.num ("gain", 0.8) * f.num ("velocity", 1);
        gain (key, "gain", g);

        const int ftype = v.isNum ("ftype") ? (int) mod (v.num ("ftype", 0), 3) : value["ftype"].toString() == "24db" ? 2 : 0;
        const bool twice = ftype == 2;
        if (f.has ("cutoff")) filter (key, f, "lowpass", "cutoff", "resonance", "lp", "lpf", end, twice);
        if (f.has ("hcutoff")) filter (key, f, "highpass", "hcutoff", "hresonance", "hp", "hpf", end, twice);
        if (f.has ("bandf")) filter (key, f, "bandpass", "bandf", "bandq", "bp", "bpf", end, twice);

        if (f.has ("vowel"))
        {
            bool ok = false;
            auto vowel = std::make_unique<Vowel> (f.str ("vowel"), env.ctx, ok);
            if (! ok) { error = "vowel: unknown vowel " + f.str ("vowel"); }
            else
            {
                nodes[key]["vowel"].push_back ({ vowel.get(), nullptr });
                voice.chain.push_back (std::move (vowel));
            }
        }
        if (f.has ("coarse")) add<Coarse> (key, "coarse")->coarse.value = f.num ("coarse", 1);
        if (f.has ("crush")) add<Crush> (key, "crush")->crush.value = f.num ("crush", 8);
        if (f.has ("shape"))
        {
            auto* s = add<Shape> (key, "shape");
            s->shape.value = f.num ("shape", 0);
            s->postgain.value = f.num ("shapevol", 1);
        }
        if (f.has ("distort"))
        {
            auto* d = add<Distort> (key, "distort", invSr());
            d->distort.value = f.num ("distort", 0);
            d->postgain.value = f.num ("distortvol", 1);
            d->algo = f.isNum ("distorttype") ? (int) f.num ("distorttype", 0) : distortAlgoIndex (f.str ("distorttype", "scurve"));
        }

        std::optional<double> tremolo = f.opt ("tremolo");
        if (auto ts = f.opt ("tremolosync")) tremolo = env.cps * *ts;
        if (tremolo)
        {
            const double depth = f.num ("tremolodepth", 1);
            auto* am = gain (key, "tremolo_gain", std::max (1 - depth, 0.0));
            auto skew = f.opt ("tremoloskew").value_or (f.has ("tremoloshape") ? 0.5 : 1);
            connect (addMod (lfo (0, endWithRelease, *tremolo, depth, 0.0, skew, shapeOf (f, "tremoloshape"), env.cycle / env.cps, f.num ("tremolophase", 0), 1.5, 0.0, 1.0), key, "tremolo"), &am->gain);
        }

        if (f.has ("compressor"))
        {
            auto* c = add<Compressor> (key, "compressor", invSr());
            c->threshold.value = f.num ("compressor", -3);
            c->ratio.value = f.num ("compressorRatio", 10);
            c->knee.value = f.num ("compressorKnee", 10);
            c->attack.value = f.num ("compressorAttack", 0.005);
            c->release.value = f.num ("compressorRelease", 0.05);
        }

        if (f.has ("pan")) add<StereoPanner> (key, "pan", invSr())->pan.value = 2 * f.num ("pan", 0.5) - 1;

        const double phaserdepth = f.num ("phaserdepth", 0.75);
        if (f.has ("phaserrate") && phaserdepth > 0)
        {
            auto* notch = add<Biquad> (key, "phaser", Biquad::Notch, env.ctx);
            notch->frequency.value = f.num ("phasercenter", 1000) + 282;
            notch->Q.value = 2 - std::min (std::max (phaserdepth * 2, 0.0), 1.9);
            connect (addMod (lfo (0, endWithRelease, f.num ("phaserrate", 1), f.num ("phasersweep", 2000) * 2, std::nullopt, std::nullopt, 0, 0, 0, 1, std::nullopt, std::nullopt), key, "phaser_lfo"),
                     &notch->detune);
        }

        if (! main)
        {
            const double delay = f.num ("delay", 0), fb = clamp (f.num ("delayfeedback", 0.5), 0, 0.98);
            const double dtime = f.opt ("delaytime").value_or (f.num ("delaysync", 3.0 / 16) / env.cps);
            if (delay > 0 && dtime > 0 && fb > 0)
            {
                add<InlineDelay> (key, "delay", env.ctx.sr, dtime, fb, delay, f.num ("dry", 1));
                voice.end = std::max (voice.end, endWithRelease + std::min (10.0, dtime * std::log (0.001) / std::log (fb)));
            }
            if (f.num ("room", 0) > 0) voice.room = std::max (voice.room, f.num ("room", 0)); // inline reverbs share the orbit reverb
        }
    }

    Param* nodeParam (const std::pair<Node*, Modulator*>& n, const std::string& name)
    {
        Param* p = n.first ? n.first->param (name) : n.second->param (name);
        if (! p && name == "frequency")
        {
            p = n.first ? n.first->param ("detune") : n.second->param ("detune");
            if (! p && n.first) p = n.first->param ("playbackRate");
        }
        return p;
    }

    void modulators (const juce::var& fxValue, const std::string& key, double endWithRelease)
    {
        static const std::map<std::string, std::pair<std::string, std::string>> targets = {
            { "stretch", { "stretch", "pitchFactor" } }, { "gain", { "gain", "gain" } }, { "postgain", { "post", "gain" } }, { "pan", { "pan", "pan" } },
            { "tremolo", { "tremolo", "frequency" } }, { "tremolosync", { "tremolo", "frequency" } }, { "tremolodepth", { "tremolo_gain", "gain" } },
            { "tremoloskew", { "tremolo", "skew" } }, { "tremolophase", { "tremolo", "phase" } }, { "tremoloshape", { "tremolo", "shape" } },
            { "lfo", { "lfo", "frequency" } }, { "lfo_rate", { "lfo", "frequency" } }, { "lfo_sync", { "lfo", "frequency" } }, { "lfo_depth", { "lfo", "depth" } },
            { "lfo_depthabs", { "lfo", "depth" } }, { "lfo_skew", { "lfo", "skew" } }, { "lfo_curve", { "lfo", "curve" } }, { "lfo_dcoffset", { "lfo", "dcoffset" } },
            { "env", { "env", "depth" } }, { "env_attack", { "env", "attack" } }, { "env_decay", { "env", "decay" } }, { "env_sustain", { "env", "sustain" } },
            { "env_release", { "env", "release" } }, { "bmod", { "bmod", "depth" } }, { "cutoff", { "lpf", "frequency" } }, { "resonance", { "lpf", "Q" } },
            { "lprate", { "lpf_lfo", "rate" } }, { "lpdepth", { "lpf_lfo", "depth" } }, { "lpskew", { "lpf_lfo", "skew" } }, { "lpdc", { "lpf_lfo", "dcoffset" } },
            { "hcutoff", { "hpf", "frequency" } }, { "hresonance", { "hpf", "Q" } }, { "hprate", { "hpf_lfo", "rate" } }, { "hpdepth", { "hpf_lfo", "depth" } },
            { "bandf", { "bpf", "frequency" } }, { "bandq", { "bpf", "Q" } }, { "bprate", { "bpf_lfo", "rate" } }, { "bpdepth", { "bpf_lfo", "depth" } },
            { "vowel", { "vowel", "frequency" } }, { "coarse", { "coarse", "coarse" } }, { "crush", { "crush", "crush" } }, { "shape", { "shape", "shape" } },
            { "shapevol", { "shape", "postgain" } }, { "distort", { "distort", "distort" } }, { "distortvol", { "distort", "postgain" } },
            { "compressor", { "compressor", "threshold" } }, { "compressorRatio", { "compressor", "ratio" } }, { "compressorKnee", { "compressor", "knee" } },
            { "compressorAttack", { "compressor", "attack" } }, { "compressorRelease", { "compressor", "release" } },
            { "phaserrate", { "phaser_lfo", "frequency" } }, { "phasersweep", { "phaser_lfo", "depth" } }, { "phasercenter", { "phaser", "frequency" } },
            { "phaserdepth", { "phaser", "Q" } }, { "dry", { "dry", "gain" } }, { "s", { "source", "frequency" } }, { "detune", { "source", "freqspread" } },
            { "wt", { "source", "position" } }, { "warp", { "source", "warp" } }, { "freq", { "source", "frequency" } }, { "note", { "source", "frequency" } },
            { "wtskew", { "wt_lfo", "skew" } }, { "wtrate", { "wt_lfo", "frequency" } }, { "wtdepth", { "wt_lfo", "depth" } },
            { "warpskew", { "warp_lfo", "skew" } }, { "warprate", { "warp_lfo", "frequency" } }, { "warpdepth", { "warp_lfo", "depth" } },
            { "fmi", { "fm_1_gain", "gain" } }, { "fmh", { "fm_1", "frequency" } }, { "pw", { "source", "pulsewidth" } }, { "pwrate", { "pw_lfo", "frequency" } },
            { "pwsweep", { "pw_lfo", "depth" } }, { "vib", { "vib", "frequency" } }, { "vibmod", { "vib_gain", "gain" } }, { "spread", { "source", "panspread" } },
            { "transient", { "transient", "attack" } },
        };
        auto lookup = [&] (const std::string& control, const std::string& sub) -> std::optional<std::pair<std::string, std::string>>
        {
            const auto base = control.substr (0, control.find ('_'));
            if (auto it = targets.find (base + "_" + sub); ! sub.empty() && it != targets.end()) return it->second;
            if (auto it = targets.find (base); it != targets.end()) return it->second;
            for (int i = 2; i <= 8; ++i)
            {
                if (base == "fmi" + std::to_string (i)) return std::pair<std::string, std::string> { "fm_" + std::to_string (i) + "_gain", "gain" };
                if (base == "fmh" + std::to_string (i)) return std::pair<std::string, std::string> { "fm_" + std::to_string (i), "frequency" };
            }
            return std::nullopt;
        };
        auto resolve = [&] (const juce::var& params, std::vector<Param*>& out, double& current) -> bool
        {
            const auto control = params["control"].toString().toStdString();
            const auto sub = params["subControl"].toString().toStdString();
            const auto fxi = params.hasProperty ("fxi") ? params["fxi"].toString().toStdString() : key;
            auto info = lookup (control, sub);
            if (! info) { error = "Could not find control data for target '" + control + "'. It may not be modulatable."; return false; }
            auto& group = nodes[fxi];
            const auto nodeKey = group.count (info->first) ? info->first : control;
            if (! group.count (nodeKey)) { error = "Could not connect to target '" + nodeKey + "' - it does not exist."; return false; }
            for (auto& n : group[nodeKey])
                if (auto* p = nodeParam (n, info->second)) out.push_back (p);
            if (out.empty()) return false;
            current = out[0]->value == 0 ? 1 : out[0]->value;
            return true;
        };
        auto range = [&] (const juce::var& params, double current, std::optional<double>& mn, std::optional<double>& mx)
        {
            const auto control = params["control"].toString().toStdString();
            auto info = lookup (control, params["subControl"].toString().toStdString());
            if (info && info->second == "frequency" && current >= 30) { mn = 20 - current; mx = 24000 - current; }
        };
        auto each = [&] (const char* type, auto&& fn)
        {
            const auto& list = fxValue[type];
            if (list.isArray()) for (auto& p : *list.getArray()) fn (p);
        };
        each ("lfo", [&] (const juce::var& p)
        {
            std::vector<Param*> out; double current = 1;
            if (! resolve (p, out, current)) return;
            std::optional<double> mn, mx;
            range (p, current, mn, mx);
            const Val pv { p };
            const double depth = pv.has ("depthabs") ? pv.num ("depthabs", 1) : pv.num ("depth", 1) * current;
            const double freq = pv.has ("sync") ? pv.num ("sync", 1) * env.cps : pv.num ("rate", 1);
            auto l = lfo (0, endWithRelease, freq, depth, pv.opt ("dcoffset"), pv.opt ("skew"), shapeOf (pv, "shape"), env.cycle / env.cps, pv.num ("phaseoffset", 0), pv.num ("curve", 1), mn, mx);
            auto* raw = addMod (std::move (l), "main", "lfo_" + p["id"].toString().toStdString());
            for (auto* t : out) connect (raw, t);
        });
        each ("env", [&] (const juce::var& p)
        {
            std::vector<Param*> out; double current = 1;
            if (! resolve (p, out, current)) return;
            std::optional<double> mn, mx;
            range (p, current, mn, mx);
            const Val pv { p };
            auto e = std::make_unique<Envelope> (invSr());
            e->begin = 0; e->end = e->holdEnd = endWithRelease;
            e->depth.value = pv.has ("depthabs") ? pv.num ("depthabs", 1) : pv.num ("depth", 1) * current;
            e->attack.value = pv.num ("attack", 0.01); e->decay.value = pv.num ("decay", 0.1);
            e->sustain.value = pv.num ("sustain", 0.5); e->release.value = pv.num ("release", 0.1);
            e->aCurve.value = pv.num ("acurve", 0); e->dCurve.value = pv.num ("dcurve", 0); e->rCurve.value = pv.num ("rcurve", 0);
            if (mn) e->mn.value = *mn;
            if (mx) e->mx.value = *mx;
            auto* raw = addMod (std::move (e), "main", "env_" + p["id"].toString().toStdString());
            for (auto* t : out) connect (raw, t);
        });
        each ("bmod", [&] (const juce::var& p)
        {
            std::vector<Param*> out; double current = 1;
            if (! resolve (p, out, current)) return;
            std::optional<double> mn, mx;
            range (p, current, mn, mx);
            const Val pv { p };
            auto b = std::make_unique<BusMod>();
            b->bus = &env.buses[(int) mod (pv.num ("bus", 0), kNumBuses)];
            b->dc = pv.num ("dc", 0);
            b->depth = (pv.has ("depthabs") ? pv.num ("depthabs", 1) : pv.num ("depth", 1) * current) / 0.3;
            b->lo = mn.value_or (-3.4e38); b->hi = mx.value_or (3.4e38);
            auto* raw = addMod (std::move (b));
            for (auto* t : out) connect (raw, t);
        });
    }
};
} // namespace

std::unique_ptr<Voice> buildVoice (const juce::var& value, double hapDuration, BuildEnv& env, std::string& error)
{
    if (! value.isObject())
    {
        error = "expected hap.value to be an object. Hint: append .note() or .s() to the end";
        return nullptr;
    }
    auto voice = std::make_unique<Voice>();
    voice->invSr = env.ctx.invSr;
    Builder b { value, Val { value }, env, *voice, error, hapDuration, {} };
    const Val& v = b.v;

    std::string s = v.str ("s", "triangle");
    if (s == "-" || s == "~" || s == "_") return nullptr;
    if (v.has ("bank")) s = v.str ("bank") + "_" + s;
    s = juce::String (s).toLowerCase().replaceCharacters (" \t", "__").toStdString();

    const double release = v.num ("release", 0.01);
    const double fxRelease = v.num ("FXrelease", 0);
    const double end = hapDuration, endWithRelease = end + std::max (release, fxRelease);
    double stop = endWithRelease;

    bool ok;
    const int wave = waveIndex (s);
    if (wave >= 0) ok = b.synth (wave, s, stop);
    else if (s == "white" || s == "pink" || s == "brown" || s == "crackle") ok = b.noiseSynth (s, stop);
    else if (s == "sbd") ok = b.sbd (stop);
    else if (s == "supersaw") ok = b.supersaw (stop);
    else if (s == "pulse") ok = b.pulse (stop);
    else if (s == "bus") ok = b.busSource (stop);
    else if (env.pcm) ok = b.pcmSource (stop);
    else if (env.samples && env.samples->has (s)) ok = s.rfind ("wt_", 0) == 0 ? b.wavetable (s, stop) : b.sample (s, stop);
    else
    {
        error = "sound " + s + " not found! Is it loaded? (set a sample folder in settings)";
        return nullptr;
    }
    if (! ok) return nullptr;

    // FX chains: every entry of `FX` gets its own stage, then the main value
    std::vector<std::pair<juce::var, std::string>> fxList;
    if (value["FX"].isArray())
        for (int i = 0; i < value["FX"].size(); ++i) fxList.push_back ({ value["FX"][i], std::to_string (i) });
    fxList.push_back ({ value, "main" });
    for (auto& [fx, key] : fxList) b.fxStage (fx, key, end, endWithRelease);

    if (fxRelease > release)
    {
        auto* rel = b.gain ("main", {}, 1);
        rel->gain.setValueAtTime (1, end + release);
        rel->gain.linearRampToValueAtTime (0, endWithRelease);
    }
    b.gain ("main", "post", v.num ("postgain", 1));

    // routing, applied by the mixer when the voice starts
    voice->orbit = (int) v.num ("orbit", 1);
    voice->delay = v.num ("delay", 0);
    voice->delayfeedback = clamp (v.num ("delayfeedback", 0.5), 0, 0.98);
    voice->delaytime = v.opt ("delaytime").value_or (v.num ("delaysync", 3.0 / 16) / env.cps);
    voice->room = std::max (voice->room, v.num ("room", 0));
    voice->roomsize = v.opt ("roomsize"); voice->roomfade = v.opt ("roomfade");
    voice->roomlp = v.opt ("roomlp"); voice->roomdim = v.opt ("roomdim");
    if (v.has ("ir") && env.samples)
    {
        double tr = 0;
        voice->roomIr = env.samples->pick (juce::String (v.str ("ir")).toLowerCase().toStdString(), v.num ("i", 1), 36, tr);
        voice->irspeed = v.num ("irspeed", 1);
        voice->irbegin = v.num ("irbegin", 0);
    }
    if (v.has ("bus")) { voice->bus = (int) mod (v.num ("bus", 0), kNumBuses); voice->busgain = v.num ("busgain", 1); }
    if (v.has ("djf")) voice->djf = v.num ("djf", 0.5);
    if (v.has ("analyze")) voice->analyze = (int) v.num ("analyze", 1);
    if (v.has ("dry")) voice->dry = v.num ("dry", 1);
    if (v.has ("duckorbit"))
    {
        auto arr = [&] (const char* k, double def)
        {
            std::vector<double> out;
            const auto& x = value[k];
            if (x.isArray()) for (auto& e : *x.getArray()) out.push_back ((double) e);
            else if (v.has (k)) out.push_back (v.num (k, def));
            if (out.empty()) out.push_back (def);
            return out;
        };
        auto orbits = arr ("duckorbit", 1), onsets = arr ("duckonset", 0), attacks = arr ("duckattack", 0.1), depths = arr ("duckdepth", 1);
        for (size_t i = 0; i < orbits.size(); ++i)
        {
            auto at = [] (const std::vector<double>& a, size_t k) { return k < a.size() ? a[k] : a[0]; };
            voice->ducks.push_back ({ (int) orbits[i], at (onsets, i), std::max (at (attacks, i), 0.002), at (depths, i) });
        }
    }

    for (auto& [fx, key] : fxList) b.modulators (fx, key, endWithRelease);

    voice->end = std::max ({ voice->end, stop, endWithRelease }) + 0.02;
    return voice;
}
} // namespace sd
