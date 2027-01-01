#pragma once

#include <cstdint>

namespace perseids
{

// Parameter IDs — Block 3 (Engines, partial) + Block 4 (Spectra).
// Pitch Swarm / Engine A/B live in swarm_params.h (Phase 5).
enum SpectraParamId : uint16_t
{
    kEnginesPitchSpectra = 30,

    // Block 4 — Spectra Parameters
    kSpectraPartials  = 40,
    kSpectraWaveshape = 41,
    kSpectraUmbraAurora = 42,
    kSpectraEnsemble  = 43,
};

struct SpectraParamValues
{
    float pitch_spectra = 0.f;  // bipolar ±1 octave (4 % deadzone → 0)
    float partials      = 16.f; // 4..32 (audio CPU cap; UI max matches)
    float waveshape     = 0.f;  // bipolar: −1 Sine←center, +1 →Fold via Saw
    float umbra_aurora  = 0.f;  // bipolar: Umbra←0→Aurora
    float ensemble      = 0.f;  // unipolar 0..1 — slew + odd/even detune
    // Not registered in the firmware UI: at the defaults the engine is
    // bit-identical to the Phase 4 contract (disting NT / VCV set them).
    bool  rich  = false; // quiet partials, true pitch, clean sine, stereo
    float width = 0.f;   // rich only: stereo width of the partials 0..1
    // All rich only.
    bool  chorus = false; // Ensemble = two beating oscillators, left and right
    bool  clean  = false; // band-limited saw and fold
    float breath = 0.f;   // 0..1 — noise share of the input, 0.5 = as measured
    float meteors = 0.f;  // 0..1 — single partials flare up and cross the picture
    bool  bass   = false; // second, 4× finer analysis below 500 Hz
    float spread = 1.f;   // how far partials scatter around `center`
    float center = 0.f;   // −1..1 — position of the whole set (per-Trail use)
};

} // namespace perseids
