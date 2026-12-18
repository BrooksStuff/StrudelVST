#pragma once
// Runs the bundled Strudel JS (js/entry.js) in QuickJS. Not thread-safe: callers serialise access.
#include <quickjs.h>
#include <cstring>
#include <functional>
#include <string>
#include <vector>

class StrudelEngine
{
public:
    // Called from JS as __hostCall(name, jsonArgs) -> string (e.g. getDuration asks for a sample length).
    std::function<std::string (const std::string&, const std::string&)> hostCall;

    StrudelEngine (const char* bundle, size_t size)
    {
        rt = JS_NewRuntime();
        ctx = JS_NewContext (rt);
        JS_SetContextOpaque (ctx, this);
        auto global = JS_GetGlobalObject (ctx);
        JS_SetPropertyStr (ctx, global, "__hostCall", JS_NewCFunction (ctx, &StrudelEngine::callHost, "__hostCall", 2));
        JS_FreeValue (ctx, global);
        run ("globalThis.console = { log() {}, info() {}, warn() {}, error() {}, debug() {} };");
        run (std::string (bundle, size)); // JS_Eval needs a NUL-terminated buffer
    }

    ~StrudelEngine()
    {
        JS_FreeContext (ctx);
        JS_FreeRuntime (rt);
    }

    // Returns "" on success, else the error message. On error the previous pattern keeps playing.
    std::string evaluate (const std::string& code) { return awaitCall ("__strudelEval", { str (code) }); }

    // Shift+Enter: evaluates only the block [from, to) of doc; blocksJson is the editor's block list
    std::string evaluateBlock (const std::string& doc, int from, int to, const std::string& blocksJson)
    {
        return awaitCall ("__strudelEvalBlock", { str (doc), JS_NewInt32 (ctx, from), JS_NewInt32 (ctx, to), str (blocksJson) });
    }

    // Ctrl+.: blocks overlapping [from, to) go silent from atCycle; returns how many
    int stopBlocks (int from, int to, const std::string& blocksJson, double atCycle)
    {
        auto v = call ("__strudelStopBlocks", { JS_NewInt32 (ctx, from), JS_NewInt32 (ctx, to), str (blocksJson), JS_NewFloat64 (ctx, atCycle) });
        int32_t n = 0;
        JS_ToInt32 (ctx, &n, v);
        JS_FreeValue (ctx, v);
        return n;
    }

    std::string blocks() { return callString ("__strudelBlocks", {}); }

    std::string awaitCall (const char* fn, std::vector<JSValue> args)
    {
        auto promise = call (fn, std::move (args));
        if (JS_IsException (promise))
            return takeException();
        JSContext* jobCtx;
        while (JS_ExecutePendingJob (rt, &jobCtx) > 0) {}
        std::string result;
        switch (JS_PromiseState (ctx, promise))
        {
            case JS_PROMISE_FULFILLED: result = toString (JS_PromiseResult (ctx, promise)); break;
            case JS_PROMISE_REJECTED:  result = toString (JS_PromiseResult (ctx, promise)); break;
            default:                   result = "evaluation awaited something that never resolved"; break;
        }
        JS_FreeValue (ctx, promise);
        return result;
    }

    // JSON array of events with onsets in [beginCycle, endCycle); see js/entry.js.
    std::string query (double beginCycle, double endCycle, double cps, double sampleRate, bool midiMode)
    {
        return callString ("__strudelQuery", { JS_NewFloat64 (ctx, beginCycle), JS_NewFloat64 (ctx, endCycle), JS_NewFloat64 (ctx, cps),
                                               JS_NewFloat64 (ctx, sampleRate), JS_NewBool (ctx, midiMode) });
    }

    // Audio rendered in JS for event p of the last query (bytebeat, zzfx).
    std::vector<float> pcm (int index)
    {
        std::vector<float> out;
        auto res = call ("__strudelPcm", { JS_NewInt32 (ctx, index) });
        size_t offset = 0, length = 0, bpe = 0, bufSize = 0;
        auto buf = JS_GetTypedArrayBuffer (ctx, res, &offset, &length, &bpe);
        if (auto* data = JS_GetArrayBuffer (ctx, &bufSize, buf); data && bpe == sizeof (float))
            out.assign ((const float*) (data + offset), (const float*) (data + offset + length));
        JS_FreeValue (ctx, buf);
        JS_FreeValue (ctx, res);
        return out;
    }

    std::string settings() { return callString ("__strudelSettings", {}); }
    std::string logs() { return callString ("__strudelLogs", {}); }
    void setSlider (const std::string& id, double v) { JS_FreeValue (ctx, call ("__strudelSetSlider", { str (id), JS_NewFloat64 (ctx, v) })); }
    void setCC (int chan, int cc, double v) { JS_FreeValue (ctx, call ("__strudelSetCC", { JS_NewInt32 (ctx, chan), JS_NewInt32 (ctx, cc), JS_NewFloat64 (ctx, v) })); }

    void setNote (int note, bool held, int presses) { JS_FreeValue (ctx, call ("__strudelSetNote", { JS_NewInt32 (ctx, note), JS_NewBool (ctx, held), JS_NewInt32 (ctx, presses) })); }

    // Mouse/key events from the editor, for mousex/mousey/keyDown. json is the event object.
    void dispatch (const std::string& type, const std::string& json)
    {
        auto ev = JS_ParseJSON (ctx, json.c_str(), json.size(), "<event>");
        JS_FreeValue (ctx, call ("__strudelDispatch", { str (type), ev }));
    }

private:
    JSValue call (const char* fn, std::vector<JSValue> args)
    {
        JS_UpdateStackTop (rt); // callers may be on different threads
        auto global = JS_GetGlobalObject (ctx);
        auto f = JS_GetPropertyStr (ctx, global, fn);
        auto res = JS_Call (ctx, f, JS_UNDEFINED, (int) args.size(), args.data());
        for (auto& a : args) JS_FreeValue (ctx, a);
        JS_FreeValue (ctx, f);
        JS_FreeValue (ctx, global);
        return res;
    }

    std::string callString (const char* fn, std::vector<JSValue> args)
    {
        auto res = call (fn, std::move (args));
        if (JS_IsException (res)) { lastError = takeException(); return {}; }
        return toString (res);
    }

    static JSValue callHost (JSContext* ctx, JSValueConst, int argc, JSValueConst* argv)
    {
        auto* self = (StrudelEngine*) JS_GetContextOpaque (ctx);
        if (! self->hostCall || argc < 2) return JS_UNDEFINED;
        auto name = self->toString (JS_DupValue (ctx, argv[0])), args = self->toString (JS_DupValue (ctx, argv[1]));
        auto r = self->hostCall (name, args);
        return JS_NewStringLen (ctx, r.data(), r.size());
    }

    JSValue str (const std::string& s) { return JS_NewStringLen (ctx, s.data(), s.size()); }

    void run (const std::string& src)
    {
        JS_FreeValue (ctx, JS_Eval (ctx, src.c_str(), src.size(), "<strudel>", JS_EVAL_TYPE_GLOBAL));
        JSContext* jobCtx;
        while (JS_ExecutePendingJob (rt, &jobCtx) > 0) {}
    }

    std::string takeException() { return toString (JS_GetException (ctx)); }

    std::string toString (JSValue v)
    {
        std::string s;
        if (auto* c = JS_ToCString (ctx, v))
        {
            s = c;
            JS_FreeCString (ctx, c);
        }
        JS_FreeValue (ctx, v);
        return s;
    }

    JSRuntime* rt;
    JSContext* ctx;

public:
    std::string lastError;
};
