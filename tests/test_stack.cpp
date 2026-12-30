// test_stack.cpp - loads MPE Stack around a fake inner plugin (tests/fake_inner.cpp) and checks
// that MPE notes really end up in separate copies, through the VST2 interface the MPC uses.
//
// SPDX-License-Identifier: MIT
//
// Run by tools/run_tests.sh. Usage: test_stack <folder with stack.so, inner.so, stack.cfg>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>
#include <dlfcn.h>
#include "mpc_vst2_abi.h"

static int failures = 0;
#define CHECK(c) do { if (!(c)) { std::printf("FAIL %s:%d  %s\n", __FILE__, __LINE__, #c); ++failures; } } while (0)

static int automateCalls = 0;
static VstIntPtr host(AEffect*, VstInt32 op, VstInt32, VstIntPtr, void*, float)
{
    if (op == audioMasterVersion) return 2400;
    if (op == audioMasterAutomate) ++automateCalls;
    return 0;
}

struct Rig
{
    AEffect* fx;
    std::vector<float> l = std::vector<float>(128), r = std::vector<float>(128);
    VstIntPtr call(int op, int i = 0, VstIntPtr v = 0, void* p = nullptr, float o = 0) { return fx->dispatcher(fx, op, i, v, p, o); }
    // Sends the messages in one block; returns the block's output (left, right).
    void block(std::vector<std::vector<int>> msgs)
    {
        struct { VstInt32 n; VstIntPtr r; VstEvent* e[64]; } list{};
        VstMidiEvent ev[64]; std::memset(ev, 0, sizeof(ev));
        for (auto& m : msgs)
        {
            VstMidiEvent& v = ev[list.n];
            v.type = kVstMidiType; v.byteSize = sizeof(v);
            for (size_t k = 0; k < m.size(); ++k) v.midiData[k] = (char)m[k];
            list.e[list.n++] = reinterpret_cast<VstEvent*>(&v);
        }
        call(effProcessEvents, 0, 0, &list);
        float* out[2] = {l.data(), r.data()};
        fx->processReplacing(fx, out, out, 128);
    }
    float param(int i) { return fx->getParameter(fx, i); }
};

// The fake inner plugin outputs, on the left, the sum over its held notes of (note + bend in
// semitones at +-2), and on the right the number of held notes times 1 + its parameter 0.
static bool near(float a, float b) { return std::fabs(a - b) < 0.01f; }

int main(int argc, char** argv)
{
    if (argc < 2) return 2;
    void* lib = dlopen((std::string(argv[1]) + "/stack.so").c_str(), RTLD_NOW);
    if (lib == nullptr) { std::printf("FAIL %s\n", dlerror()); return 1; }
    auto entry = (AEffect * (*)(audioMasterCallback)) dlsym(lib, "VSTPluginMain");
    Rig a{entry(host)};
    if (a.fx == nullptr) { std::printf("FAIL no effect\n"); return 1; }
    const int own = 8;                                     // stack.cfg says base = 8; the fake has 2 parameters
    CHECK(a.fx->numParams == own + 10);
    a.call(effOpen); a.call(effSetBlockSize, 0, 128); a.call(effMainsChanged, 0, 1);
    char text[64];
    a.call(effGetEffectName, 0, 0, text); CHECK(std::string(text) == "Fake Stack");
    a.call(effGetParamName, 0, 0, text); CHECK(std::string(text) == "Tone");          // inner parameter kept its index
    a.call(effGetParamName, own, 0, text); CHECK(std::string(text) == "Voices");

    a.call(effGetParamName, 5, 0, text); CHECK(std::string(text) == "-");             // unused, and not automatable
    CHECK(a.call(effCanBeAutomated, 5) == 0); a.fx->setParameter(a.fx, 5, 1.0f); CHECK(a.param(5) == 0.0f);

    // Two notes on channels 2 and 3, bent opposite ways by 1 semitone at the default +-48 range.
    const int up = 8192 + 171, down = 8192 - 171;          // 171/8192*48 = 1.002 semitones
    a.block({{0x91, 60, 100}, {0x92, 64, 100}});
    CHECK(near(a.l[0], 124)); CHECK(near(a.r[0], 2));
    a.block({{0xE1, up & 127, up >> 7}});
    CHECK(near(a.l[0], 125.0f));                           // only one note moved
    a.block({{0xE2, down & 127, down >> 7}});
    CHECK(near(a.l[0], 124.0f));                           // and the other moved the other way
    a.call(effGetParamDisplay, own + 9, 0, text); CHECK(std::string(text) == "2-3");
    a.block({{0x81, 60, 0}});
    CHECK(near(a.l[0], 63.0f)); CHECK(near(a.r[0], 1));    // the held note keeps its own bend
    a.block({{0x82, 64, 0}}); CHECK(near(a.r[0], 0));

    a.block({{0xE1, 0, 64}, {0xE2, 0, 64}});               // a controller re-centres before its next note

    // Four copies: the fifth note steals the oldest; nothing hangs.
    a.block({{0x91, 50, 9}, {0x92, 51, 9}, {0x93, 52, 9}, {0x94, 53, 9}, {0x95, 54, 9}});
    CHECK(near(a.r[0], 4)); CHECK(near(a.l[0], 51 + 52 + 53 + 54));
    // Fewer voices while notes sound: everything is released first.
    a.fx->setParameter(a.fx, own, 1.0f / 3.0f);            // Voices = 2
    a.block({}); CHECK(near(a.r[0], 0));
    a.block({{0x91, 50, 9}, {0x92, 51, 9}, {0x93, 52, 9}}); CHECK(near(a.r[0], 2));
    a.block({{0x81, 50, 0}, {0x82, 51, 0}, {0x83, 52, 0}}); CHECK(near(a.r[0], 0));

    // Master channel bend moves all notes; an ordinary one-channel keyboard still plays chords.
    a.block({{0x90, 60, 90}, {0x90, 62, 90}}); CHECK(near(a.r[0], 2));
    a.block({{0x80, 60, 0}, {0x80, 62, 0}}); CHECK(near(a.r[0], 0));

    // A suspend and resume in the middle of a note does not leave it hanging.
    a.block({{0x91, 60, 90}}); a.call(effMainsChanged, 0, 0); a.call(effMainsChanged, 0, 1);
    a.block({}); CHECK(near(a.r[0], 0));

    // One parameter write reaches every copy, and is reported to the host once.
    automateCalls = 0;
    a.fx->setParameter(a.fx, 0, 0.5f);
    CHECK(automateCalls == 1);                             // the fake reports each write
    a.block({{0x91, 60, 90}, {0x92, 60, 90}}); CHECK(near(a.r[0], 3));       // 2 notes x 1.5
    a.block({{0x81, 60, 0}, {0x82, 60, 0}});

    // State: into a second instance, inner settings (all copies) and ours.
    void* data = nullptr;
    const VstIntPtr n = a.call(effGetChunk, 0, 0, &data);
    std::vector<char> saved((char*)data, (char*)data + n);
    Rig b{entry(host)};
    b.call(effOpen); b.call(effSetBlockSize, 0, 128); b.call(effMainsChanged, 0, 1);
    b.call(effSetChunk, 0, n, saved.data());
    CHECK(near(b.param(0), 0.5f)); CHECK(near(b.param(own), 1.0f / 3.0f));
    b.block({{0x91, 60, 90}, {0x92, 60, 90}}); CHECK(near(b.r[0], 3));
    // A chunk saved by the plain inner plugin is accepted too.
    float plain[2] = {1.0f, 0.0f};
    b.call(effSetChunk, 0, sizeof(plain), plain); CHECK(near(b.param(0), 1.0f));

    a.call(effClose); b.call(effClose);
    std::printf(failures ? "test_stack: %d FAILED\n" : "test_stack: all passed\n", failures);
    return failures ? 1 : 0;
}
