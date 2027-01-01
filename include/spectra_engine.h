#pragma once

#include "spectra_params.h"

#include "Effects/wavefolder.h"

extern "C" {
#include "arm_math.h"
}

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace perseids
{

// Phase 4 — additive Spectra engine.
// FFT analysis runs in the main loop (ProcessAnalysis); oscillator bank runs
// in the audio callback (Process). Never call arm_rfft_* from AudioCallback.
// Hosts without a main loop (disting NT) call AnalysisSlice() once per audio
// block instead: the same work, cut into slices of bounded cost.
//
// CMSIS-DSP classic F32 RFFT: arm_rfft_fast_f32(S, p, pOut, ifftFlag) — no tmpBuf.
class SpectraEngine
{
  public:
    // 2048-point RFFT. 512 gave 93.75 Hz bins: a 100 Hz fundamental landed on
    // bin 1 (unresolvable), a semitone at 200 Hz was 0.13 bins, and ±1 bin of
    // peak jitter moved a partial by more than a fifth — that bin jitter *was*
    // the "flea/siren" character. 2048 → 23.4 Hz bins.
    static constexpr size_t kFftSize     = 2048;
    static constexpr size_t kHopSize     = 1024;
    static constexpr size_t kBinCount    = kFftSize / 2;
    // Hard cap for audio CPU — registry Partials still 4..64, clamped here.
    static constexpr size_t kMaxPartials = 32;
    static constexpr size_t kMinPartials = 4;
    static constexpr size_t kInputRing   = kFftSize * 4; // power-of-two

    // Large analysis buffers are owned by the platform layer (Daisy: SDRAM;
    // disting NT: plug-in DRAM). Sizes: window kFftSize, mags and mag_smooth
    // kBinCount, input_ring kInputRing floats.
    struct Buffers
    {
        float* window;
        float* mags;
        float* mag_smooth;
        float* input_ring;
        // Optional, for SpectraParamValues::bass (null = not available):
        // kInputRing / 2 and kBassBins floats.
        float* bass_ring   = nullptr;
        float* bass_smooth = nullptr;
    };
    // Bass analysis: input ÷ 4, same FFT → 5.9 Hz bins, 171 ms window.
    static constexpr size_t kBassDecim = 4;
    static constexpr size_t kBassRing  = kInputRing / 2;
    static constexpr size_t kBassBins  = 96;

    void Init(float sample_rate, const Buffers& buffers);

    void SyncFromUi(const SpectraParamValues& params, float pitch_both = 0.f);

    // Audio thread — accumulate analysis input; no FFT here.
    void PushInput(const float* samples, size_t size);

    // Audio thread — oscillator bank only (must stay within block budget).
    // Classic is mono (out_l == out_r allowed); rich needs two buffers.
    void Process(float* out_l, float* out_r, size_t size);

    // Main loop — at most one FFT hop per call; drops backlog if behind.
    void ProcessAnalysis();

    // Audio-thread variant of ProcessAnalysis: advances one analysis hop by
    // one slice (window, FFT, magnitudes, 4 × Umbra/Aurora, smoothing, peak
    // pick). Nine calls complete a hop; a hop arrives every kHopSize samples.
    // Breath and bass detail add three slices each.
    void AnalysisSlice();
    bool AnalysisIdle() const { return stage_ == Stage::Idle; }

  private:
    struct PartialTarget
    {
        float freq_hz;
        float amp;
        // Rich: the slot starts a new partial this frame — jump, never glide.
        bool  born;
    };

    enum class Stage : uint8_t
    {
        Idle,
        Window,
        Fft,
        Mags,
        Breath,
        BreathFft,
        BreathGate,
        Shape,
        Smooth,
        BassWindow,
        BassFft,
        BassMags,
        Pick,
    };

    // ProcessAnalysis, split at its natural seams.
    bool  BeginHop();
    void  RunWindow();
    void  RunFft();
    void  RunMags();
    void  RunSmooth();
    void  RunPick();
    void  RunBreath();
    void  RunBreathGate();
    void  RunBassWindow();
    void  RunBassMags();
    bool  BassOn() const { return params_.rich && params_.bass && buf_.bass_ring && buf_.bass_smooth; }

    void  BuildWindow();
    // Umbra/Aurora: Prepare reads the frame-wide values (macro, peak, formant
    // centres); ApplyRange shapes bins [begin, end).
    void  PrepareUmbraAurora(const float* mags, size_t bins, float f0_hz);
    void  ApplyUmbraAuroraRange(float* mags, size_t begin, size_t end, float bin_hz) const;
    void  PickPartials(const float* mags, size_t bins);
    // Rich mode: own pick (many quiet partials, births need persistence) and
    // own oscillator loop. Slots and targets are shared with classic, so the
    // mode can be switched while playing.
    void  PickPartialsRich(const float* mags, size_t bins);
    void  ProcessRich(float* out_l, float* out_r, size_t size);
    // One oscillator with band-limited waves; amp/freq slew inside.
    struct Voice
    {
        float amp, amp1, freq, freq1, sa, ratio, level, gl, gr;
    };
    void  RenderClean(float& phase, float& fold_x, Voice v, float* out_l, float* out_r, size_t size);
    void  AddBreath(float* out_l, float* out_r, size_t size);
    void  AddMeteors(float* out_l, float* out_r, size_t size);
    void  PublishTargets();
    void  ConsumeTargets();
    float PitchRatio() const;
    static float FastSin(float phase01);

    float sample_rate_;
    float sample_rate_inv_;
    float bin_hz_;

    Buffers                    buf_;
    arm_rfft_fast_instance_f32 rfft_;

    Stage  stage_;
    size_t shape_next_;
    // Umbra/Aurora frame values (set by PrepareUmbraAurora).
    float  shape_macro_;
    float  shape_peak_;
    float  shape_inv_peak_;
    float  shape_f1_;
    float  shape_f2_;
    float  shape_f3_;

    SpectraParamValues params_;
    float              pitch_both_; // Engines PB 0..1 → PSP octave span 1×…2×

    // FFT scratch stays in DTCM (zero wait states, hot inside arm_rfft).
    // Window / magnitudes / input ring live in SDRAM — see spectra_engine.cpp.
    float fft_time_[kFftSize];
    float fft_freq_[kFftSize];
    bool  mag_smooth_valid_;
    // Smoothed f0 across hops — stops multi-Trail sum from flipping the
    // harmonic grid every frame (that read as mild flea / “eiern”).
    float f0_smooth_hz_;
    bool  f0_smooth_valid_;
    // Mono/poly decision with hysteresis — flipping it reshuffles the whole
    // accept order, which is audible as the fundamental dropping out.
    int   poly_score_;
    bool  polyphonic_;

    std::atomic<uint32_t> input_write_;
    std::atomic<uint32_t> input_read_;

    // Analysis scratch (main loop only) → published snapshot for audio.
    PartialTarget         analysis_targets_[kMaxPartials];
    size_t                analysis_count_;
    PartialTarget         pending_targets_[kMaxPartials];
    size_t                pending_count_;
    // Previous published frame (analysis thread only) for peak continuity.
    PartialTarget         prev_targets_[kMaxPartials];
    size_t                prev_count_;
    std::atomic<uint32_t> targets_seq_;
    uint32_t              targets_seen_;

    // Shared wavefolder — morph applied once per block, not 32×.
    daisysp::Wavefolder folder_;
    float               phase_[kMaxPartials];
    float               osc_amp_[kMaxPartials];
    float               osc_freq_[kMaxPartials];
    float               target_amp_[kMaxPartials];
    float               target_freq_[kMaxPartials];
    float               phase_inc_[kMaxPartials];
    // Continuous exp slew toward targets (no per-hop ramp restart — those
    // made a ~50 Hz AM staircase that read as level-proportional crackle).
    // Rich mode: peaks waiting to be born (must persist for a few hops).
    struct Candidate
    {
        float freq;
        int   hops;
    };
    Candidate           cand_[kMaxPartials];
    size_t              n_cand_;
    float               width_smooth_;
    float               center_smooth_;
    // Chorus: second oscillator per partial. fold_x_: last wavefolder input.
    float               phase2_[kMaxPartials];
    float               fold_x_[2][kMaxPartials];

    // Bass analysis (÷ 4): anti-alias filter, write position, samples valid.
    struct Biquad
    {
        float b0, b1, b2, a1, a2, z1, z2;
        float Process(float x)
        {
            const float y = b0 * x + z1;
            z1            = b1 * x - a1 * y + z2;
            z2            = b2 * x - a2 * y;
            return y;
        }
    };
    Biquad   bass_lp_[2];
    uint32_t bass_write_;
    uint32_t bass_phase_;
    bool     bass_valid_;

    // Breath: noise through a bank of bands whose gains follow the noise
    // floor between the partials.
    static constexpr size_t kBreathBands = 8;
    Biquad   breath_bp_[2][kBreathBands];
    size_t   breath_edge_[kBreathBands + 1];
    float    breath_norm_[kBreathBands];
    float    breath_target_[kBreathBands];
    float    breath_quiet_[kBreathBands];   // quietest quarter and mean over
    float    breath_mean_[kBreathBands];    // ~0.15 s: how noise-like
    float    breath_hist_[2][kBreathBands]; // levels of the last two hops
    float    breath_gain_[kBreathBands];
    float    breath_level_[kBreathBands];   // this hop, before the gate
    float    breath_ratio_[kBreathBands];   // 1 = noise-like
    float    breath_verdict_;               // same, over the deciding bands
    // Does the signal repeat? Smoothed autocorrelation of the deciding
    // bands, 5 … 21 ms (pitches of 48–200 Hz).
    static constexpr size_t kAcFrom = 232;
    static constexpr size_t kAcLen  = 768;
    float    breath_ac_[kAcLen];
    float    breath_power_;
    float    breath_aperiodic_; // 1 = does not repeat
    uint32_t breath_rng_;

    // Meteors: an octave of a sounding partial lights up, drifts from one
    // side to the other and burns out.
    struct Meteor
    {
        float freq, phase, age, life, level; // age and life in seconds
        float from;                          // side it enters on, −1 … 1
        float gl, gr;                        // gains at the end of the last block
    };
    static constexpr size_t kMeteors = 5;
    Meteor   meteor_[kMeteors];
    float    meteor_wait_; // seconds to the next one
    uint32_t meteor_rng_;
    float               slew_amp_;
    float               slew_freq_;
    size_t              active_partials_;
    float               waveshape_morph_;
    float               fold_gain_;
};

} // namespace perseids
