#pragma once
// User sample folder -> Strudel sound names, the way strudel.cc's samples() registers them:
//  - every folder that directly holds audio files is a sound named after the folder (files sorted = n index)
//  - a strudel.json anywhere in the tree is honoured ({ name: [files] } or { name: { note: [files] } }, _base)
//  - names are lowercased; "wt_" names are wavetables
// Decoding is lazy and cached; called from the worker thread only.
#include <juce_audio_formats/juce_audio_formats.h>
#include <map>
#include <mutex>

struct SampleBuffer
{
    std::vector<float> ch[2];
    double sampleRate = 44100;
    size_t length() const { return ch[0].size(); }
};

struct SoundEntry
{
    std::vector<juce::File> files;                       // plain bank
    std::map<double, std::vector<juce::File>> pitched;   // midi note -> files
};

class SampleLibrary
{
public:
    SampleLibrary() { formats.registerBasicFormats(); }

    // Returns the number of sounds found.
    int scan (const juce::File& root)
    {
        std::map<std::string, SoundEntry> found;
        if (root.isDirectory())
        {
            scanDir (root, found);
            for (auto& json : root.findChildFiles (juce::File::findFiles, true, "strudel.json"))
                readStrudelJson (json, found);
        }
        std::lock_guard lock (mutex);
        sounds = std::move (found);
        return (int) sounds.size();
    }

    // Adds sounds from a folder or strudel.json given in code via samples('C:/...').
    int addFromPath (const juce::File& f)
    {
        std::map<std::string, SoundEntry> found;
        if (f.isDirectory()) scanDir (f, found);
        else if (f.existsAsFile()) readStrudelJson (f, found);
        std::lock_guard lock (mutex);
        for (auto& [k, v] : found) sounds[k] = v;
        return (int) found.size();
    }

    std::vector<std::pair<std::string, int>> list()
    {
        std::lock_guard lock (mutex);
        std::vector<std::pair<std::string, int>> out;
        for (auto& [k, v] : sounds)
        {
            int n = (int) v.files.size();
            for (auto& [_, fs] : v.pitched) n += (int) fs.size();
            out.push_back ({ k, n });
        }
        return out;
    }

    bool has (const std::string& name)
    {
        std::lock_guard lock (mutex);
        return sounds.count (name) > 0;
    }

    // getCommonSampleInfo: picks the file for (n, midi) and the transpose in semitones.
    juce::File pick (const std::string& name, double n, double midi, double& transpose)
    {
        std::lock_guard lock (mutex);
        auto it = sounds.find (name);
        if (it == sounds.end()) return {};
        auto idx = [] (double nn, size_t size) { const long r = std::lround (nn); return (size_t) (((r % (long) size) + (long) size) % (long) size); };
        transpose = midi - 36;
        if (! it->second.files.empty()) return it->second.files[idx (n, it->second.files.size())];
        if (it->second.pitched.empty()) return {};
        auto best = it->second.pitched.begin();
        for (auto p = it->second.pitched.begin(); p != it->second.pitched.end(); ++p)
            if (std::abs (p->first - midi) < std::abs (best->first - midi)) best = p;
        transpose = midi - best->first;
        return best->second[idx (n, best->second.size())];
    }

    std::shared_ptr<const SampleBuffer> load (const juce::File& file)
    {
        const auto key = file.getFullPathName();
        {
            std::lock_guard lock (mutex);
            if (auto it = cache.find (key); it != cache.end()) return it->second;
        }
        std::unique_ptr<juce::AudioFormatReader> reader (formats.createReaderFor (file));
        if (! reader) return nullptr;
        auto buf = std::make_shared<SampleBuffer>();
        buf->sampleRate = reader->sampleRate;
        const auto len = (int) std::min<juce::int64> (reader->lengthInSamples, (juce::int64) reader->sampleRate * 600);
        juce::AudioBuffer<float> tmp ((int) std::min (2u, reader->numChannels), len);
        reader->read (&tmp, 0, len, 0, true, true);
        for (int c = 0; c < 2; ++c)
        {
            const float* src = tmp.getReadPointer (std::min (c, tmp.getNumChannels() - 1));
            buf->ch[c].assign (src, src + len);
        }
        std::lock_guard lock (mutex);
        cache[key] = buf;
        return buf;
    }

private:
    bool isAudio (const juce::File& f) const
    {
        return f.hasFileExtension ("wav;aif;aiff;flac;ogg;mp3;m4a;wma");
    }

    void scanDir (const juce::File& dir, std::map<std::string, SoundEntry>& out)
    {
        auto files = dir.findChildFiles (juce::File::findFiles, false);
        files.removeIf ([this] (const juce::File& f) { return ! isAudio (f); });
        if (! files.isEmpty())
        {
            files.sort();
            auto& e = out[key (dir.getFileName())];
            e.files.assign (files.begin(), files.end());
        }
        for (auto& sub : dir.findChildFiles (juce::File::findDirectories, false))
            scanDir (sub, out);
    }

    void readStrudelJson (const juce::File& json, std::map<std::string, SoundEntry>& out)
    {
        auto parsed = juce::JSON::parse (json);
        auto* obj = parsed.getDynamicObject();
        if (! obj) return;
        auto base = json.getParentDirectory();
        if (auto b = parsed["_base"].toString(); b.isNotEmpty() && ! b.startsWith ("http") && ! b.startsWith ("github:"))
            base = base.getChildFile (b);
        auto fileFor = [&] (const juce::var& rel) { return base.getChildFile (rel.toString()); };
        for (auto& [name, val] : obj->getProperties())
        {
            if (name.toString().startsWith ("_")) continue;
            SoundEntry e;
            if (val.isString()) e.files.push_back (fileFor (val));
            else if (val.isArray()) for (auto& f : *val.getArray()) e.files.push_back (fileFor (f));
            else if (auto* notes = val.getDynamicObject())
                for (auto& [note, fs] : notes->getProperties())
                {
                    auto& list = e.pitched[noteToMidi (note.toString())];
                    if (fs.isArray()) for (auto& f : *fs.getArray()) list.push_back (fileFor (f));
                    else list.push_back (fileFor (fs));
                }
            out[key (name.toString())] = std::move (e);
        }
    }

    static double noteToMidi (const juce::String& s)
    {
        if (s.containsOnly ("0123456789.")) return s.getDoubleValue();
        static const int chroma[] = { 9, 11, 0, 2, 4, 5, 7 }; // a b c d e f g
        auto t = s.toLowerCase();
        if (t.isEmpty() || t[0] < 'a' || t[0] > 'g') return 36;
        int note = chroma[t[0] - 'a'], i = 1;
        for (; i < t.length() && juce::String ("#bsf").containsChar (t[i]); ++i) note += (t[i] == '#' || t[i] == 's') ? 1 : -1;
        const int oct = i < t.length() ? t.substring (i).getIntValue() : 3;
        return (oct + 1) * 12 + note;
    }

    static std::string key (const juce::String& s) { return s.toLowerCase().replaceCharacters (" \t", "__").toStdString(); }

    juce::AudioFormatManager formats;
    std::mutex mutex;
    std::map<std::string, SoundEntry> sounds;
    std::map<juce::String, std::shared_ptr<const SampleBuffer>> cache;
};
