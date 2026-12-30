// MPEStack.cpp - several copies of one instrument plugin behind a single plugin track.
//
// SPDX-License-Identifier: MIT
//
// The MPC loads this library as one instrument. It loads another instrument plugin (the
// "inner" plugin, a VST2 library in the same folder) N times inside itself, deals each MPE
// note to its own copy, and adds the copies' audio together:
//
//     LinnStrument ─► one plugin track: MPE Stack ─┬─ copy 1 (one note, its own bend/Y/Z)
//                                                  ├─ copy 2
//                                                  └─ copy N ─► summed to the track's output
//
// It is a pass-through at the VST2 level, not an SDK framework plugin, for one reason: the
// inner plugin's parameters keep their indices, so its own touch screen (skin), Q-Link map,
// automation and programs work unchanged and drive every copy at once. The stack's own
// settings are appended after them.
//
// tools/make_stack.py builds the folder this needs. What it can and cannot hold is in
// stack/README.md: third-party plugins yes, Akai/AIR's built-in instruments no (they are
// part of the MPC program, not libraries that anything could load).

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <vector>

#include <dlfcn.h>

#include "mpc_vst2_abi.h"
#include "mpe/mpe_router.h"

namespace {

using EntryProc = AEffect* (*)(audioMasterCallback);

enum { kMaxCopies = 16, kMaxEvents = 1024, kMinBlock = 4096 };

// ---- stack.cfg: "key = value" lines beside this library ----------------------------------
struct Config
{
    std::string dir, inner, name = "MPE Stack", vendor = "MPE Tools";
    int uid = 0x4D70536B /* 'MpSk' */, copies = 4, outBend = 2;
    int base = 0;       // index of the stack's first own parameter; 0 = right after the inner plugin's
};

#if defined(__aarch64__)
const char* const kInnerKey = "inner64";
#elif defined(__arm__)
const char* const kInnerKey = "inner32";
#else
const char* const kInnerKey = "innernative";     // desktop tests
#endif

std::string ownFolder()
{
    Dl_info info;
    if (dladdr(reinterpret_cast<void*>(&ownFolder), &info) == 0 || info.dli_fname == nullptr) return "";
    const std::string p = info.dli_fname;
    const size_t slash = p.rfind('/');
    return slash == std::string::npos ? "." : p.substr(0, slash);
}

std::string trimmed(const std::string& s)
{
    const size_t a = s.find_first_not_of(" \t\r\n"), b = s.find_last_not_of(" \t\r\n");
    return a == std::string::npos ? "" : s.substr(a, b - a + 1);
}

bool loadConfig(Config& c)
{
    c.dir = ownFolder();
    FILE* f = std::fopen((c.dir + "/stack.cfg").c_str(), "r");
    if (f == nullptr) return false;
    char line[1024];
    while (std::fgets(line, sizeof(line), f) != nullptr)
    {
        const std::string s = line;
        const size_t eq = s.find('=');
        if (eq == std::string::npos || s[0] == '#') continue;
        const std::string k = trimmed(s.substr(0, eq)), v = trimmed(s.substr(eq + 1));
        if (k == kInnerKey) c.inner = v;
        else if (k == "name") c.name = v;
        else if (k == "vendor") c.vendor = v;
        else if (k == "uid") c.uid = (int)std::strtol(v.c_str(), nullptr, 0);
        else if (k == "copies") c.copies = std::max(1, std::min((int)kMaxCopies, std::atoi(v.c_str())));
        else if (k == "base") c.base = std::max(0, std::min(8192, std::atoi(v.c_str())));
        else if (k == "outbend") c.outBend = std::max(1, std::min(96, std::atoi(v.c_str())));
    }
    std::fclose(f);
    return !c.inner.empty();
}

// ---- the stack's own parameters, after the inner plugin's --------------------------------
// They start at Config::base when that is given, with unused, unnamed parameters in between.
// So the settings page can be made without knowing how many parameters the inner plugin has,
// and a later version of it with more parameters does not move ours.
enum Own { kVoices, kInBend, kOutBend, kMaster, kYDest, kZDest, kYDepth, kZDepth, kZStart, kChsSeen, kNumOwn };
struct OwnInfo { const char* name; int lo, hi, def; };
const char* const kDests[] = {"Off", "Ch Press", "Poly AT", "CC1 Mod", "CC2", "CC11 Expr", "CC74"};   // == mpe::Dest
const char* const kMasters[] = {"1", "16", "None"};
const char* const kZStarts[] = {"Last", "Velocity", "Zero"};

struct Stack;

struct Copy
{
    Stack* owner = nullptr;
    int index = 0;
    AEffect* fx = nullptr;
    // A VstEvents with room for kMaxEvents pointers. It must stay valid until the copy has
    // processed the block, so it lives here rather than on the stack.
    struct { VstInt32 numEvents; VstIntPtr reserved; VstEvent* events[kMaxEvents]; } list{};
    VstMidiEvent midi[kMaxEvents];
    int numMidi = 0;
    std::vector<std::vector<float>> audio;
    std::vector<float*> audioPtrs;

    VstIntPtr call(VstInt32 op, VstInt32 index_ = 0, VstIntPtr value = 0, void* ptr = nullptr, float opt = 0.0f)
    { return fx->dispatcher(fx, op, index_, value, ptr, opt); }
};

thread_local Copy* gConstructing = nullptr;    // the copy whose VSTPluginMain is running
VstIntPtr innerHost(AEffect* e, VstInt32 op, VstInt32 index, VstIntPtr value, void* ptr, float opt);

struct Stack
{
    AEffect fx{};
    audioMasterCallback host = nullptr;
    Config cfg;
    std::vector<std::unique_ptr<Copy>> copies;
    int innerParams = 0, ownBase = 0;
    OwnInfo info[kNumOwn];
    std::atomic<float> own[kNumOwn];                       // normalised 0..1
    std::atomic<unsigned> chsSeen{0};
    std::atomic<bool> resetPending{false};
    mpe::Router router;                                    // audio thread only
    int lastFrames = 0;
    std::vector<std::vector<float>> mix;
    std::vector<char> chunk;
    int capacity = 0;
    bool open = false;

    Copy& first() { return *copies[0]; }

    // ---- creation ----
    bool create()
    {
        const std::string path = cfg.inner[0] == '/' ? cfg.inner : cfg.dir + "/" + cfg.inner;
        void* lib = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
        if (lib == nullptr) { std::fprintf(stderr, "MPEStack: cannot load %s: %s\n", path.c_str(), dlerror()); return false; }
        auto entry = reinterpret_cast<EntryProc>(dlsym(lib, "VSTPluginMain"));
        if (entry == nullptr) { std::fprintf(stderr, "MPEStack: %s has no VSTPluginMain\n", path.c_str()); return false; }

        for (int i = 0; i < cfg.copies; ++i)
        {
            std::unique_ptr<Copy> c(new Copy);
            c->owner = this; c->index = i;
            gConstructing = c.get();
            c->fx = entry(&innerHost);
            gConstructing = nullptr;
            if (c->fx == nullptr || c->fx->magic != kEffectMagic || c->fx->processReplacing == nullptr)
            {
                std::fprintf(stderr, "MPEStack: %s did not create copy %d\n", path.c_str(), i + 1);
                for (auto& made : copies) made->call(effClose);
                copies.clear();
                return false;
            }
            c->fx->user = c.get();                         // the host's pointer; we are the inner plugin's host
            for (int k = 0; k < kMaxEvents; ++k) c->list.events[k] = nullptr;
            copies.push_back(std::move(c));
        }

        const AEffect* in = first().fx;
        innerParams = in->numParams;
        ownBase = std::max(innerParams, cfg.base);
        if (cfg.base > 0 && innerParams > cfg.base)
            std::fprintf(stderr, "MPEStack: %s has %d parameters, more than base = %d allows; make the stack again\n", path.c_str(), innerParams, cfg.base);
        const OwnInfo table[kNumOwn] = {
            {"Voices", 1, cfg.copies, cfg.copies}, {"In Bend", 0, 96, 0}, {"Out Bend", 1, 96, cfg.outBend},
            {"Master Ch", 0, 2, 0}, {"Y Dest", 0, 6, (int)mpe::Dest::CC74}, {"Z Dest", 0, 6, (int)mpe::Dest::ChannelPressure},
            {"Y Depth", 0, 200, 100}, {"Z Depth", 0, 200, 100}, {"Z Start", 0, 2, (int)mpe::ZStart::Velocity},
            {"Chs Seen", 0, 1, 0}};
        for (int i = 0; i < kNumOwn; ++i) { info[i] = table[i]; own[i].store(toNorm(i, table[i].def)); }

        fx.magic = kEffectMagic;
        fx.numPrograms = in->numPrograms;
        fx.numParams = ownBase + kNumOwn;
        fx.numInputs = in->numInputs;
        fx.numOutputs = in->numOutputs;
        fx.flags = in->flags & ~(effFlagsHasEditor | effFlagsCanDoubleReplacing);
        fx.initialDelay = in->initialDelay;
        fx.ioRatio = 1.0f;
        fx.object = this;
        fx.uniqueID = cfg.uid;
        fx.version = in->version;
        setCapacity(kMinBlock);
        router.configure(config());
        router.clearOutput();
        return true;
    }

    void setCapacity(int frames)       // UI thread, never while processing (host contract: the plugin is suspended)
    {
        if (frames <= capacity) return;
        capacity = frames;
        const size_t outs = (size_t)std::max(1, (int)fx.numOutputs);
        mix.assign(outs, std::vector<float>((size_t)frames, 0.0f));
        for (auto& c : copies)
        {
            c->audio.assign(outs, std::vector<float>((size_t)frames, 0.0f));
            c->audioPtrs.clear();
            for (auto& ch : c->audio) c->audioPtrs.push_back(ch.data());
        }
    }

    // ---- own parameters ----
    float toNorm(int i, int v) const { return info[i].hi > info[i].lo ? (float)(v - info[i].lo) / (float)(info[i].hi - info[i].lo) : 0.0f; }
    int plain(int i) const { return info[i].lo + (int)std::lround(own[i].load(std::memory_order_relaxed) * (float)(info[i].hi - info[i].lo)); }
    std::string display(int i) const
    {
        const int v = plain(i);
        char b[48];
        switch (i)
        {
            case kInBend: if (v == 0) return "Auto"; break;
            case kMaster: return kMasters[v];
            case kYDest: case kZDest: return kDests[v];
            case kZStart: return kZStarts[v];
            case kChsSeen:                                  // which channels notes have arrived on, e.g. "2,3,5"
            {
                std::string s;
                const unsigned m = chsSeen.load(std::memory_order_relaxed);
                for (int c = 0; c < 16;)
                {
                    if (!(m & (1u << c))) { ++c; continue; }
                    int e = c; while (e + 1 < 16 && (m & (1u << (e + 1)))) ++e;
                    if (!s.empty()) s += ",";
                    s += std::to_string(c + 1);
                    if (e > c) s += "-" + std::to_string(e + 1);
                    c = e + 1;
                }
                return s.empty() ? "none" : s.substr(0, 20);
            }
            default: break;
        }
        std::snprintf(b, sizeof(b), "%d", v);
        return b;
    }
    mpe::RouterConfig config() const
    {
        mpe::RouterConfig c;
        c.mode = mpe::Mode::Rotate;
        c.voices = plain(kVoices);
        c.firstChannel = 0;                                // router channel = index of the copy
        const int m = plain(kMaster);
        c.master = m == 0 ? 0 : (m == 1 ? 15 : (int)mpe::kNoMaster);
        c.inBendRange = plain(kInBend);
        c.outBendRange = plain(kOutBend);
        c.yDest = (mpe::Dest)plain(kYDest); c.zDest = (mpe::Dest)plain(kZDest);
        c.yDepth = plain(kYDepth); c.zDepth = plain(kZDepth);
        c.zStart = (mpe::ZStart)plain(kZStart);
        return c;
    }

    // ---- MIDI (audio thread) ----
    void queue(Copy& c, VstEvent* e) { if (c.list.numEvents < kMaxEvents) c.list.events[c.list.numEvents++] = e; }
    void flushRouter(int delta)
    {
        for (int i = 0; i < router.outputCount(); ++i)
        {
            const mpe::Msg& m = router.output(i);
            const size_t k = (size_t)(m.d[0] & 15);
            if (k >= copies.size()) continue;              // e.g. a panic for channels no copy has
            Copy& c = *copies[k];
            if (c.numMidi >= kMaxEvents) continue;
            VstMidiEvent& v = c.midi[c.numMidi++];
            std::memset(&v, 0, sizeof(v));
            v.type = kVstMidiType; v.byteSize = (VstInt32)sizeof(v); v.deltaFrames = delta;
            v.midiData[0] = (char)(m.d[0] & 0xF0);         // every copy hears channel 1
            v.midiData[1] = (char)m.d[1]; v.midiData[2] = (char)m.d[2];
            queue(c, reinterpret_cast<VstEvent*>(&v));
        }
        router.clearOutput();
    }
    void events(const VstEvents* in)
    {
        for (auto& c : copies) { c->list.numEvents = 0; c->numMidi = 0; }
        router.clearOutput();
        if (resetPending.exchange(false, std::memory_order_acq_rel)) router.resetAndRelease();
        router.configure(config());                        // releases held notes first when the voices change
        router.tick(lastFrames);
        flushRouter(0);
        const int n = in != nullptr ? in->numEvents : 0;
        for (int i = 0; i < n; ++i)
        {
            VstEvent* e = in->events[i];
            if (e == nullptr) continue;
            const uint8_t status = (uint8_t)reinterpret_cast<VstMidiEvent*>(e)->midiData[0];
            if (e->type != kVstMidiType || status >= 0xF0) { for (auto& c : copies) queue(*c, e); continue; }
            if (status < 0x80) continue;
            const uint8_t* m = reinterpret_cast<const uint8_t*>(reinterpret_cast<VstMidiEvent*>(e)->midiData);
            if ((status & 0xF0) == 0x90 && m[2] > 0) chsSeen.fetch_or(1u << (status & 15), std::memory_order_relaxed);
            const int len = (status & 0xE0) == 0xC0 ? 2 : 3;
            router.handle(m, len);
            flushRouter(e->deltaFrames);
        }
        for (auto& c : copies) c->call(effProcessEvents, 0, 0, &c->list);
    }

    // ---- audio ----
    void render(float** in, float** out, int frames)
    {
        lastFrames = frames;
        const int outs = fx.numOutputs, ins = fx.numInputs;
        float* inAt[64];
        for (int done = 0; done < frames;)
        {
            const int n = std::min(frames - done, capacity);
            for (int i = 0; i < ins && i < 64; ++i) inAt[i] = in[i] + done;
            for (int ch = 0; ch < outs; ++ch) std::fill_n(mix[(size_t)ch].data(), n, 0.0f);
            for (auto& c : copies)
            {
                for (int ch = 0; ch < outs; ++ch) std::fill_n(c->audioPtrs[(size_t)ch], n, 0.0f);
                c->fx->processReplacing(c->fx, ins > 0 ? inAt : in, c->audioPtrs.data(), n);
                for (int ch = 0; ch < outs; ++ch)
                {
                    const float* s = c->audioPtrs[(size_t)ch]; float* d = mix[(size_t)ch].data();
                    for (int k = 0; k < n; ++k) d[k] += s[k];
                }
            }
            // Only now: the host's input and output buffers may be the same memory.
            for (int ch = 0; ch < outs; ++ch) std::copy_n(mix[(size_t)ch].data(), n, out[ch] + done);
            done += n;
        }
    }

    // ---- state: a small header with our settings, then the inner plugin's own chunk ----
    struct Header { char magic[4]; int32_t version, numOwn; float own[32]; };
    VstIntPtr getChunk(int index, void** out)
    {
        void* data = nullptr;
        const VstIntPtr n = first().call(effGetChunk, index, 0, &data);
        Header h{}; std::memcpy(h.magic, "MPSK", 4); h.version = 1; h.numOwn = kNumOwn;
        for (int i = 0; i < kNumOwn; ++i) h.own[i] = i == kChsSeen ? 0.0f : (float)plain(i);    // plain values: copies may change
        chunk.resize(sizeof(h) + (size_t)std::max<VstIntPtr>(0, n));
        std::memcpy(chunk.data(), &h, sizeof(h));
        if (n > 0 && data != nullptr) std::memcpy(chunk.data() + sizeof(h), data, (size_t)n);
        *out = chunk.data();
        return (VstIntPtr)chunk.size();
    }
    VstIntPtr setChunk(int index, const char* data, VstIntPtr size)
    {
        if (data == nullptr || size <= 0) return 0;
        Header h;
        if (size >= (VstIntPtr)sizeof(h) && std::memcmp(data, "MPSK", 4) == 0)
        {
            std::memcpy(&h, data, sizeof(h));
            for (int i = 0; i < kNumOwn && i < h.numOwn && i < 32; ++i)
            {
                if (i == kChsSeen || !std::isfinite(h.own[i])) continue;
                const float v = std::max((float)info[i].lo, std::min((float)info[i].hi, h.own[i]));
                own[i].store(toNorm(i, (int)std::lround(v)), std::memory_order_relaxed);
            }
            data += sizeof(h); size -= (VstIntPtr)sizeof(h);
        }                                                  // otherwise: a chunk of the plain inner plugin
        VstIntPtr r = 1;
        if (size > 0)
            for (auto& c : copies)
            {
                std::vector<char> mine(data, data + size);  // each copy gets its own, in case it writes to it
                r = c->call(effSetChunk, index, size, mine.data());
            }
        return r;
    }
};

// ---- what the inner plugins hear from "their host" ---------------------------------------
VstIntPtr innerHost(AEffect* e, VstInt32 op, VstInt32 index, VstIntPtr value, void* ptr, float opt)
{
    Copy* c = e != nullptr && e->user != nullptr ? static_cast<Copy*>(e->user) : gConstructing;
    if (c == nullptr) return op == audioMasterVersion ? kVstVersion : 0;
    Stack* s = c->owner;
    switch (op)
    {
        case audioMasterProcessEvents:   // MIDI out would be discarded by the MPC anyway
        case audioMasterVendorSpecific:
            return 0;
        case audioMasterAutomate: case audioMasterBeginEdit: case audioMasterEndEdit:
        case audioMasterUpdateDisplay: case audioMasterIOChanged: case audioMasterSizeWindow:
            if (c->index != 0) return 1;                   // the copies move together; report it once
            if (op == audioMasterIOChanged && c->fx != nullptr) s->fx.initialDelay = c->fx->initialDelay;
            break;
        default: break;
    }
    // Before our own effect exists for the host, ask without one, as VSTPluginMain itself does.
    return s->host(s->open ? &s->fx : nullptr, op, index, value, ptr, opt);
}

// ---- what the MPC calls -------------------------------------------------------------------
void copyText(void* dst, const std::string& s, size_t max)
{
    const size_t n = std::min(s.size(), max);
    std::memcpy(dst, s.data(), n);
    static_cast<char*>(dst)[n] = 0;
}

VstIntPtr dispatcher(AEffect* e, VstInt32 op, VstInt32 index, VstIntPtr value, void* ptr, float opt)
{
    Stack* s = static_cast<Stack*>(e->object);
    const int mine = index - s->ownBase;
    const bool isOwn = mine >= 0 && mine < kNumOwn;
    const bool isGap = index >= s->innerParams && index < s->ownBase;
    switch (op)
    {
        case effClose:
            for (auto& c : s->copies) c->call(effClose);
            delete s;                                      // the library stays loaded, as the MPC keeps ours
            return 1;

        case effProcessEvents: s->events(static_cast<const VstEvents*>(ptr)); return 1;
        case effGetChunk: return ptr != nullptr ? s->getChunk(index, static_cast<void**>(ptr)) : 0;
        case effSetChunk: return s->setChunk(index, static_cast<const char*>(ptr), value);

        case effGetEffectName: copyText(ptr, s->cfg.name, kVstMaxEffectNameLen - 1); return 1;
        case effGetProductString: copyText(ptr, s->cfg.name, kVstMaxProductStrLen - 1); return 1;
        case effGetVendorString: copyText(ptr, s->cfg.vendor, kVstMaxVendorStrLen - 1); return 1;
        case effCanDo:
            if (ptr != nullptr && std::strcmp(static_cast<const char*>(ptr), "MPE") == 0) return 1;
            if (ptr != nullptr && std::strcmp(static_cast<const char*>(ptr), "receiveVstMidiEvent") == 0) return 1;
            if (ptr != nullptr && std::strcmp(static_cast<const char*>(ptr), "mpcMPESettings") == 0) return 0;
            break;
        case effVendorSpecific: return 0;
        case effEditGetRect: case effEditOpen: return 0;

        case effGetParamName:
            if (isGap) { copyText(ptr, "-", 1); return 1; }
            if (isOwn) { copyText(ptr, s->info[mine].name, 24); return 1; }
            break;
        case effGetParamDisplay:
            if (isGap) { copyText(ptr, "", 0); return 1; }
            if (isOwn) { copyText(ptr, s->display(mine), 24); return 1; }
            break;
        case effGetParamLabel:
            if (isGap) { copyText(ptr, "", 0); return 1; }
            if (isOwn) { copyText(ptr, mine == kOutBend || (mine == kInBend && s->plain(kInBend) > 0) ? "st" : (mine == kYDepth || mine == kZDepth ? "%" : ""), 8); return 1; }
            break;
        case effCanBeAutomated:
            if (isGap) return 0;
            if (isOwn) return mine == kChsSeen ? 0 : 1;
            break;
        case effString2Parameter: case effGetParameterProperties: if (isOwn || isGap) return 0; break;

        case effMainsChanged:
            if (value == 0) s->resetPending.store(true, std::memory_order_release);
            break;
        case effSetBlockSize: s->setCapacity((int)value); break;
        default: break;
    }

    // Everything that changes a copy goes to all of them; questions go to the first.
    switch (op)
    {
        case effOpen: case effSetProgram: case effSetProgramName: case effSetSampleRate: case effSetBlockSize:
        case effMainsChanged: case effString2Parameter: case effSetSpeakerArrangement: case effSetBypass:
        case effBeginSetProgram: case effEndSetProgram: case effStartProcess: case effStopProcess: case effSetPanLaw:
        case effSetProcessPrecision: case effBeginLoadBank: case effBeginLoadProgram: case effSetTotalSampleToProcess:
        {
            VstIntPtr r = 0;
            for (size_t i = s->copies.size(); i-- > 0;) r = s->copies[i]->call(op, index, value, ptr, opt);
            s->fx.initialDelay = s->first().fx->initialDelay;
            return r;
        }
        default: return s->first().call(op, index, value, ptr, opt);
    }
}

void setParameter(AEffect* e, VstInt32 index, float v)
{
    Stack* s = static_cast<Stack*>(e->object);
    if (index < 0) return;
    if (index < s->innerParams) { for (auto& c : s->copies) c->fx->setParameter(c->fx, index, v); return; }
    const int i = index - s->ownBase;
    if (i < 0 || i >= kNumOwn || !std::isfinite(v)) return;
    if (i == kChsSeen && v >= 0.5f) s->chsSeen.store(0, std::memory_order_relaxed);     // turn it up to clear it
    s->own[i].store(std::max(0.0f, std::min(1.0f, v)), std::memory_order_relaxed);
}

float getParameter(AEffect* e, VstInt32 index)
{
    Stack* s = static_cast<Stack*>(e->object);
    if (index < 0) return 0.0f;
    if (index < s->innerParams) return s->first().fx->getParameter(s->first().fx, index);
    const int i = index - s->ownBase;
    return i >= 0 && i < kNumOwn ? s->own[i].load(std::memory_order_relaxed) : 0.0f;
}

void processReplacing(AEffect* e, float** in, float** out, VstInt32 frames)
{
    if (frames > 0) static_cast<Stack*>(e->object)->render(in, out, frames);
}

} // namespace

extern "C" __attribute__((visibility("default"))) AEffect* VSTPluginMain(audioMasterCallback host)
{
    if (host == nullptr || host(nullptr, audioMasterVersion, 0, 0, nullptr, 0.0f) == 0) return nullptr;
    std::unique_ptr<Stack> s(new Stack);
    s->host = host;
    if (!loadConfig(s->cfg)) { std::fprintf(stderr, "MPEStack: no usable stack.cfg in %s\n", s->cfg.dir.c_str()); return nullptr; }
    if (!s->create()) return nullptr;
    s->fx.dispatcher = &dispatcher;
    s->fx.setParameter = &setParameter;
    s->fx.getParameter = &getParameter;
    s->fx.processReplacing = &processReplacing;
    s->open = true;
    return &s.release()->fx;
}
