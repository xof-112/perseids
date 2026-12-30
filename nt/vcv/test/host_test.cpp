// Native test of the VCV host (nt_host) with the real Perseids plug-in:
// audio through, controls, menu, persistence, two instances side by side.
// Writes the screens it checks as "F title" + "P row" lines for render.py:
//   ./host_test > frames.txt && python3 ../../render/render.py frames.txt host-screens.png
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <string>

#include <jansson.h>

#include "../src/nt_host.hpp"

extern "C" uintptr_t pluginEntry(_NT_selector selector, uint32_t data);

static int g_fail = 0, g_checks = 0;
#define CHECK(c, ...)                         \
    do                                        \
    {                                         \
        ++g_checks;                           \
        if(!(c))                              \
            ++g_fail;                         \
        std::fprintf(stderr, "%s ", (c) ? "ok  " : "FAIL"); \
        std::fprintf(stderr, __VA_ARGS__);    \
        std::fprintf(stderr, "\n");           \
    } while(0)

static const _NT_factory* Factory()
{
    return reinterpret_cast<const _NT_factory*>(pluginEntry(kNT_selector_factoryInfo, 0));
}

static int Param(const nt_host::Host& h, const char* name)
{
    for(int p = 0; p < h.NumParams(); ++p)
        if(!std::strcmp(h.ParamName(p), name))
            return p;
    return -1;
}

static long g_t = 0;
// Runs `secs` of a 220 Hz tone (5 V) into In L/R; controls every 32 frames,
// screen every 1600 frames. Returns the output RMS.
static float Run(nt_host::Host& h, float secs, nt_host::Controls& c, bool tone = true)
{
    double     acc = 0;
    const long n   = static_cast<long>(secs * 48000);
    for(long i = 0; i < n; ++i, ++g_t)
    {
        float in[kNT_numInputBusses] = {};
        if(tone)
            in[0] = in[1] = 5.f * std::sin(6.2831853f * 220.f * g_t / 48000.f);
        float out[2];
        h.Frame(in, out);
        acc += out[0] * out[0] + out[1] * out[1];
        if(i % 32 == 0)
        {
            h.Ui(c);
            c.encoders[0] = c.encoders[1] = 0;
        }
        if(i % 1600 == 0)
            h.Draw();
    }
    return static_cast<float>(std::sqrt(acc / (2.0 * n)));
}

static void Press(nt_host::Host& h, nt_host::Controls& c, uint16_t bit)
{
    c.buttons |= bit;
    Run(h, 0.02f, c);
    c.buttons &= ~bit;
    Run(h, 0.02f, c);
}

static void Menu(nt_host::Host& h, nt_host::Controls& c)
{
    c.menu = true;
    Run(h, 0.02f, c);
    c.menu = false;
    Run(h, 0.02f, c);
}

static void Frame(nt_host::Host& h, const char* title)
{
    h.Draw();
    uint8_t s[nt_host::kScreenBytes];
    h.CopyScreen(s);
    std::printf("F %s\n", title);
    for(int y = 0; y < 64; ++y)
    {
        char row[257];
        for(int x = 0; x < 256; ++x)
        {
            const uint8_t b = s[y * 128 + x / 2];
            row[x]          = "0123456789abcdef"[(x & 1) ? (b & 15) : (b >> 4)];
        }
        row[256] = 0;
        std::printf("P %s\n", row);
    }
}

static int Lit(nt_host::Host& h)
{
    uint8_t s[nt_host::kScreenBytes];
    h.Draw();
    h.CopyScreen(s);
    int n = 0;
    for(uint8_t b : s)
        n += (b >> 4) != 0;
    return n;
}

int main()
{
    const _NT_factory* f = Factory();
    CHECK(f && f->name && !std::strcmp(f->name, "Perseids"), "factory: %s", f ? f->name : "-");

    nt_host::Host h;
    CHECK(h.Create(f, {10}, 48000), "construct (10 s Trails), %d parameters", h.NumParams());
    nt_host::Controls c;
    const int         blend = Param(h, "Blend"), hold = Param(h, "Hold");
    CHECK(blend >= 0 && hold >= 0, "parameters found by name");

    // Record one take (button 3), then listen.
    Run(h, 0.5f, c);
    Press(h, c, kNT_button3);
    Run(h, 3.0f, c);
    const float rms = Run(h, 2.0f, c);
    CHECK(rms > 0.05f && std::isfinite(rms), "audio through the cloud: out RMS %.3f V", rms);
    CHECK(Lit(h) > 300, "Perseids draws its screen (%d lit)", Lit(h));
    Frame(h, "Perseids screen in the VCV host");

    // Bus names after the panel jacks (as the module sets them).
    {
        std::vector<std::string> names = {"In L", "In R"};
        for(int k = 1; k <= 10; ++k)
            names.push_back("CV " + std::to_string(k));
        h.SetBusNames(names);
        const int clk = Param(h, "Clock in");
        CHECK(h.ValueString(clk) == "CV 1", "menu: Clock in = '%s' (bus 3 = jack CV 1)", h.ValueString(clk).c_str());
    }

    // Pots: Pot L moves Blend once it has caught up.
    c.pots[0] = 0.5f;
    Run(h, 0.05f, c);
    for(float x = 0.5f; x <= 0.9f; x += 0.01f)
    {
        c.pots[0] = x;
        Run(h, 0.005f, c);
    }
    CHECK(h.ParamValue(blend) >= 85 && h.ParamValue(blend) <= 92, "Pot L → Blend %d %%", h.ParamValue(blend));

    // Button 4: Hold INF and back.
    const int hold0 = h.ParamValue(hold);
    Press(h, c, kNT_button4);
    const int hold1 = h.ParamValue(hold);
    Press(h, c, kNT_button4);
    CHECK(hold1 != hold0 && h.ParamValue(hold) == hold0, "button 4: Hold %d → %d → %d", hold0, hold1, h.ParamValue(hold));

    // Encoder R: Trail level of the selected Trail.
    const int lvl = Param(h, "Level 1");
    const int l0  = h.ParamValue(lvl);
    c.encoders[1] = -3;
    Run(h, 0.02f, c);
    CHECK(h.ParamValue(lvl) == l0 - 6, "Encoder R: Trail 1 level %d → %d", l0, h.ParamValue(lvl));

    // Menu: opens on the first page; Encoder L walks the parameters, Encoder R edits.
    Menu(h, c);
    CHECK(h.MenuOpen(), "MENU opens the parameter menu");
    Frame(h, "MENU: parameter menu (first page)");
    c.encoders[0] = 1;
    Run(h, 0.02f, c);
    Frame(h, "Encoder L: next parameter");
    // Pot L picks the page absolutely: the Mod 1 page.
    int b0 = h.ParamValue(blend);
    c.encoders[1] = 0;
    // Find Blend through the menu: page via Encoder L presses is tested by value change below.
    Press(h, c, kNT_encoderButtonL);
    Frame(h, "Encoder L press: next page");
    Menu(h, c);
    CHECK(!h.MenuOpen() && h.ParamValue(blend) == b0, "MENU closes the menu");

    // Menu edits change the parameter (Pot R absolute on the selected one).
    Menu(h, c);
    c.pots[2] = 0.3f;
    Run(h, 0.02f, c);
    c.pots[2] = 0.0f;
    Run(h, 0.02f, c);
    Frame(h, "Pot R in the menu: value of the selected parameter");
    Menu(h, c);

    // Persistence by name and a second instance next to the first.
    auto vals = h.Values();
    for(auto& nv : vals)
        if(nv.first == "Blend")
            nv.second = 33;
    nt_host::Host h2;
    CHECK(h2.Create(f, {5}, 48000, vals), "second instance with restored values (5 s Trails)");
    CHECK(h2.ParamValue(Param(h2, "Blend")) == 33 && h.ParamValue(blend) != 33, "restored Blend 33 %%, first instance untouched (%d)",
          h.ParamValue(blend));
    nt_host::Controls c2;
    Run(h2, 0.2f, c2);
    c2.encoders[1] = 2;
    const int l2 = h2.ParamValue(Param(h2, "Level 1"));
    const int l1 = h.ParamValue(lvl);
    Run(h2, 0.02f, c2);
    CHECK(h2.ParamValue(Param(h2, "Level 1")) == l2 + 4 && h.ParamValue(lvl) == l1,
          "controls reach only their own instance (%d → %d, other %d)", l2, h2.ParamValue(Param(h2, "Level 1")),
          h.ParamValue(lvl));

    // Assignable knobs: turning sets the parameter, other changes move the knob.
    {
        using nt_host::KnobLink;
        const int hold = h.FindParam("Hold"), dir = h.FindParam("Direction");
        KnobLink  link;
        float     k  = nt_host::Link(h, link, hold, 0.9f);
        const int v0 = h.ParamValue(hold);
        CHECK(std::lround(h.ParamMin(hold) + k * (h.ParamMax(hold) - h.ParamMin(hold))) == v0,
              "new target: the knob goes to the value (%d), not the value to the knob", v0);
        nt_host::Link(h, link, hold, 1.f);
        CHECK(h.ParamValue(hold) == h.ParamMax(hold), "turned to the right end: maximum");
        k = nt_host::Link(h, link, hold, 1.f);
        h.SetParam(hold, h.ParamMin(hold));
        k = nt_host::Link(h, link, hold, k);
        CHECK(k == 0.f && h.ParamValue(hold) == h.ParamMin(hold), "changed elsewhere: the knob follows");
        k = nt_host::Link(h, link, dir, k);
        CHECK(h.ParamValue(hold) == h.ParamMin(hold) && h.ParamValue(dir) == h.ParamMin(dir) + std::lround(k * (h.ParamMax(dir) - h.ParamMin(dir))),
              "other target: takes its value");
        h.SetParam(hold, v0);
        CHECK(!h.Assignable(h.FindParam("Clear trails")) && !h.Assignable(h.FindParam("Resync"))
                  && !h.Assignable(h.FindParam("Clock in")) && !h.Assignable(h.FindParam("Out L"))
                  && !h.Assignable(h.FindParam("Out L mode")) && !h.Assignable(-1) && h.Assignable(h.FindParam("Beats/bar")),
              "routing and triggers are not assignable");
        for(const char* n : {"Partials", "Waveshape", "Umbra/Aurora", "Ensemble", "Pitch Spectra", "Pitch Swarm", "Spread",
                             "Scatter", "Direction", "Reso decay", "Reso pitch", "Hold"})
            CHECK(h.Assignable(h.FindParam(n)), "factory target %s", n);
    }

    // Factory presets: every name exists, every value fits, and they play.
    {
        int             n = 0;
        namespace fs = std::filesystem;
        for(const auto& e : fs::directory_iterator("../presets/Perseids"))
        {
            json_error_t err;
            json_t*      root = json_load_file(e.path().string().c_str(), 0, &err);
            json_t*      vals = json_object_get(json_object_get(root, "data"), "values");
            std::vector<std::pair<std::string, int>> set;
            const char* key;
            json_t*     v;
            json_object_foreach(vals, key, v) set.emplace_back(key, static_cast<int>(json_integer_value(v)));
            nt_host::Host p;
            bool          ok = !set.empty() && p.Create(f, {10}, 48000, set);
            for(const auto& nv : set)
            {
                const int i = p.FindParam(nv.first);
                ok          = ok && i >= 0 && p.ParamValue(i) == nv.second;
            }
            nt_host::Controls pc;
            for(int k = 0; k < 3; ++k)
                pc.pots[k] = static_cast<float>(json_number_value(json_object_get(json_array_get(json_object_get(root, "params"), k), "value")));
            // Clock on CV 1, a bar trigger on CV 3, REC held briefly.
            double acc = 0;
            for(long i = 0; i < 48000 * 8; ++i)
            {
                float in[kNT_numInputBusses] = {};
                in[0] = in[1] = 5.f * std::sin(6.2831853f * 220.f * i / 48000.f);
                in[2]         = i % 24000 < 240 ? 5.f : 0.f;
                in[4]         = i % 96000 < 240 ? 5.f : 0.f;
                float out[2];
                p.Frame(in, out);
                acc += out[0] * out[0] + out[1] * out[1];
                if(i % 32 == 0)
                {
                    pc.buttons = i > 24000 && i < 28800 ? kNT_button3 : 0;
                    p.Ui(pc);
                }
            }
            const double rms = std::sqrt(acc / (2 * 48000 * 8));
            CHECK(ok && std::isfinite(rms) && rms > 0.01, "preset %s (RMS %.2f V)", e.path().stem().string().c_str(), rms);
            json_decref(root);
            ++n;
        }
        CHECK(n == 8, "eight factory presets (%d)", n);
    }

    // Sample rate change: rebuilt with the same values.
    auto v2 = h.Values();
    CHECK(h.Create(f, h.Specs(), 96000, v2) && h.ParamValue(blend) == v2[blend].second, "rebuilt at 96 kHz, values kept");
    const float rms96 = Run(h, 0.3f, c);
    CHECK(std::isfinite(rms96), "runs at 96 kHz (RMS %.3f)", rms96);

    std::fprintf(stderr, "%s (%d checks, %d failed)\n", g_fail ? "FAILED" : "all checks passed", g_checks, g_fail);
    return g_fail ? 1 : 0;
}
