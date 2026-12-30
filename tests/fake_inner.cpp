// fake_inner.cpp - a tiny channel-blind VST2 "instrument" for test_stack.cpp. Like most ordinary
// synths it ignores MIDI channels, so two bends on two channels are only kept apart if MPE Stack
// really gives each note its own copy.
//
// SPDX-License-Identifier: MIT
#include <cstring>
#include "mpc_vst2_abi.h"

struct Fake { AEffect fx{}; audioMasterCallback host; float p[2] = {0, 0}; int bend = 0; bool on[128] = {}; float chunk[2]; };

static VstIntPtr disp(AEffect* e, VstInt32 op, VstInt32 i, VstIntPtr v, void* ptr, float)
{
    Fake* f = (Fake*)e->object;
    if (op == effClose) { delete f; return 1; }
    if (op == effGetParamName) { std::strcpy((char*)ptr, i == 0 ? "Tone" : "Other"); return 1; }
    if (op == effGetChunk) { std::memcpy(f->chunk, f->p, sizeof(f->p)); *(void**)ptr = f->chunk; return sizeof(f->p); }
    if (op == effSetChunk) { if (v != sizeof(f->p)) return 0; std::memcpy(f->p, ptr, sizeof(f->p)); return 1; }
    if (op == effProcessEvents)
    {
        VstEvents* list = (VstEvents*)ptr;
        for (int k = 0; k < list->numEvents; ++k)
        {
            const unsigned char* m = (const unsigned char*)((VstMidiEvent*)list->events[k])->midiData;
            if ((m[0] & 0xF0) == 0x90 && m[2]) f->on[m[1]] = true;
            else if ((m[0] & 0xF0) == 0x80 || (m[0] & 0xF0) == 0x90) f->on[m[1]] = false;
            else if ((m[0] & 0xF0) == 0xE0) f->bend = (m[1] | (m[2] << 7)) - 8192;
        }
        return 1;
    }
    return 0;
}
static void process(AEffect* e, float**, float** out, VstInt32 n)
{
    Fake* f = (Fake*)e->object;
    float sum = 0, held = 0;
    for (int k = 0; k < 128; ++k) if (f->on[k]) { sum += (float)k + (float)f->bend / 8192.0f * 2.0f; held += 1.0f + f->p[0]; }
    for (int k = 0; k < n; ++k) { out[0][k] = sum; out[1][k] = held; }
}
static void setP(AEffect* e, VstInt32 i, float v) { Fake* f = (Fake*)e->object; f->p[i] = v; f->host(e, audioMasterAutomate, i, 0, nullptr, v); }
static float getP(AEffect* e, VstInt32 i) { return ((Fake*)e->object)->p[i]; }

extern "C" __attribute__((visibility("default"))) AEffect* VSTPluginMain(audioMasterCallback host)
{
    Fake* f = new Fake; f->host = host;
    f->fx.magic = kEffectMagic; f->fx.object = f; f->fx.dispatcher = disp; f->fx.setParameter = setP; f->fx.getParameter = getP;
    f->fx.processReplacing = process; f->fx.numParams = 2; f->fx.numPrograms = 1; f->fx.numOutputs = 2;
    f->fx.flags = effFlagsIsSynth | effFlagsCanReplacing | effFlagsProgramChunks; f->fx.uniqueID = 0x46616B65;
    return &f->fx;
}
