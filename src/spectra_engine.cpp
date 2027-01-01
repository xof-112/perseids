#include "spectra_engine.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace perseids
{

namespace
{
constexpr float kTwoPi = 6.28318530718f;

// Umbra/Aurora bins shaped per AnalysisSlice() call (4 slices per frame).
constexpr size_t kShapeSliceBins = SpectraEngine::kBinCount / 4;

inline float Clampf(float x, float lo, float hi)
{
    if(x < lo)
        return lo;
    if(x > hi)
        return hi;
    return x;
}

inline float Lerp(float a, float b, float t) { return a + (b - a) * t; }

inline float BipolarNorm(float v, float min_v, float max_v)
{
    const float mid  = 0.5f * (min_v + max_v);
    const float half = 0.5f * (max_v - min_v);
    if(half <= 0.f)
        return 0.f;
    return Clampf((v - mid) / half, -1.f, 1.f);
}

// Hann coherent gain ≈ 0.5 → unit sine peak mag ≈ N/4 → amp ≈ 1.
// Keep makeup ≤ ~1.0: ×1.4+ brought level-proportional crackle back (~50% Trail).
constexpr float MagToAmp()
{
    return 4.f / static_cast<float>(SpectraEngine::kFftSize);
}

// Magnitudes scale with N, so absolute thresholds tuned at FFT 512 must too.
constexpr float kMagScale = static_cast<float>(SpectraEngine::kFftSize) / 512.f;

// A-weighting response (linear). Peaks near 2.5 kHz, drops steeply in the bass
// — a usable stand-in for the ear's sensitivity at moderate listening levels.
inline float AWeightLinear(float f_hz)
{
    const float f2 = f_hz * f_hz;
    const float num = 12194.f * 12194.f * f2 * f2;
    const float den = (f2 + 20.6f * 20.6f)
                      * std::sqrt((f2 + 107.7f * 107.7f)
                                  * (f2 + 737.9f * 737.9f))
                      * (f2 + 12194.f * 12194.f);
    return (den > 1e-30f) ? (num / den) : 0.f;
}

// Perceived-loudness weighting for one partial. At equal amplitude a high
// Trail outshines low ones, so partials above the reference are attenuated —
// never boosting the bass, which would only eat headroom. Partial strength
// (kLoudTilt) keeps a bright source bright; the clamp stops the top octaves
// from being buried.
inline float LoudnessWeight(float f_hz)
{
    constexpr float kLoudRefHz = 250.f;
    constexpr float kLoudTilt  = 0.6f; // 1.0 = full inverse A-weighting
    constexpr float kLoudFloor = 0.35f;

    const float ra = AWeightLinear(f_hz);
    if(ra <= 1e-20f)
        return 1.f;
    const float ratio = AWeightLinear(kLoudRefHz) / ra;
    if(ratio >= 1.f)
        return 1.f; // at or below the reference: leave as is
    const float w = std::pow(ratio, kLoudTilt);
    return w < kLoudFloor ? kLoudFloor : w;
}
} // namespace

// Window / magnitudes / smoothed magnitudes / input ring come from the
// platform layer (Buffers): on the Daisy at FFT 2048 these four are 48 KB in
// SDRAM, which would otherwise push DTCM past 95%.

float SpectraEngine::FastSin(float phase01)
{
    // Parabolic sine approx, phase in [0,1). Good enough for additive bank.
    float x = phase01;
    x = x - static_cast<float>(static_cast<int>(x)); // wrap [0,1)
    if(x < 0.f)
        x += 1.f;
    x = (x < 0.5f) ? (4.f * x - 1.f) : (3.f - 4.f * x);
    return x * (1.f - 0.25f * x * x);
}

void SpectraEngine::Init(float sample_rate, const Buffers& buffers)
{
    buf_             = buffers;
    stage_           = Stage::Idle;
    shape_next_      = 1;
    shape_macro_     = 0.f;
    shape_peak_      = 1e-6f;
    shape_inv_peak_  = 1.f;
    shape_f1_ = shape_f2_ = shape_f3_ = 0.f;
    sample_rate_     = sample_rate > 1.f ? sample_rate : 48000.f;
    sample_rate_inv_ = 1.f / sample_rate_;
    bin_hz_          = sample_rate_ / static_cast<float>(kFftSize);
    params_          = SpectraParamValues{};
    pitch_both_      = 0.f;
    input_write_.store(0, std::memory_order_relaxed);
    input_read_.store(0, std::memory_order_relaxed);
    analysis_count_ = 0;
    pending_count_  = 0;
    prev_count_     = 0;
    targets_seq_.store(0, std::memory_order_relaxed);
    targets_seen_      = 0;
    active_partials_   = 0;
    waveshape_morph_   = 0.f;
    fold_gain_         = 1.f;
    n_cand_            = 0;
    width_smooth_      = 0.f;
    center_smooth_     = 0.f;
    bass_write_        = 0;
    bass_phase_        = 0;
    bass_valid_        = false;
    breath_rng_        = 0x2545F491u;
    meteor_rng_        = 0x1F123BB5u;
    meteor_wait_       = 0.3f;
    for(Meteor& m : meteor_)
        m = {0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f, 0.f};
    breath_verdict_ = breath_power_ = breath_aperiodic_ = 0.f;
    std::memset(breath_ac_, 0, sizeof(breath_ac_));
    std::memset(breath_level_, 0, sizeof(breath_level_));
    std::memset(breath_ratio_, 0, sizeof(breath_ratio_));
    if(buf_.bass_ring)
        std::memset(buf_.bass_ring, 0, kBassRing * sizeof(float));
    if(buf_.bass_smooth)
        std::memset(buf_.bass_smooth, 0, kBassBins * sizeof(float));
    // 4th-order Butterworth low-pass at 2 kHz: flat to 500 Hz, and what the
    // decimation would fold back there is more than 60 dB down.
    for(int k = 0; k < 2; ++k)
    {
        const float w  = kTwoPi * 2000.f * sample_rate_inv_;
        const float q  = k == 0 ? 0.5411961f : 1.3065630f;
        const float al = std::sin(w) / (2.f * q);
        const float c  = std::cos(w);
        const float a0 = 1.f / (1.f + al);
        const float b  = 0.5f * (1.f - c) * a0;
        bass_lp_[k]    = {b, 2.f * b, b, -2.f * c * a0, (1.f - al) * a0, 0.f, 0.f};
    }
    // Breath bands: 0.6 octaves each, 500 Hz … 9.2 kHz.
    for(size_t b = 0; b < kBreathBands; ++b)
    {
        const float f    = 500.f * std::pow(2.f, 0.6f * static_cast<float>(b));
        const float w    = kTwoPi * f * sample_rate_inv_;
        const float al   = std::sin(w) / (2.f * 2.4f);
        const float a0   = 1.f / (1.f + al);
        const Biquad q   = {al * a0, 0.f, -al * a0, -2.f * std::cos(w) * a0, (1.f - al) * a0, 0.f, 0.f};
        breath_bp_[0][b] = breath_bp_[1][b] = q;
        breath_edge_[b] = static_cast<size_t>(f * 0.8123f / bin_hz_);
        breath_edge_[b + 1] = static_cast<size_t>(f * 1.2311f / bin_hz_);
        // Quietest-quarter magnitude → gain for uniform noise (variance 1/3)
        // so that the band carries the measured noise power (1.15: the
        // lowest of three hops reads low).
        breath_norm_[b] = 1.15f * std::sqrt(3.f * 0.42f / 0.6545f
                                    / (0.2877f * 0.375f * static_cast<float>(kFftSize)));
        breath_target_[b] = breath_gain_[b] = 0.f;
        breath_quiet_[b] = breath_mean_[b] = breath_hist_[0][b] = breath_hist_[1][b] = 0.f;
    }


    std::memset(buf_.input_ring, 0, kInputRing * sizeof(float));
    std::memset(fft_time_, 0, sizeof(fft_time_));
    std::memset(fft_freq_, 0, sizeof(fft_freq_));
    std::memset(buf_.mags, 0, kBinCount * sizeof(float));
    std::memset(buf_.mag_smooth, 0, kBinCount * sizeof(float));
    mag_smooth_valid_ = false;
    f0_smooth_hz_     = 110.f;
    f0_smooth_valid_  = false;
    poly_score_       = 0;
    polyphonic_       = false;
    std::memset(analysis_targets_, 0, sizeof(analysis_targets_));
    std::memset(pending_targets_, 0, sizeof(pending_targets_));
    std::memset(prev_targets_, 0, sizeof(prev_targets_));

    BuildWindow();
    arm_rfft_fast_init_f32(&rfft_, static_cast<uint16_t>(kFftSize));

    folder_.Init();
    folder_.SetGain(1.f);
    for(size_t i = 0; i < kMaxPartials; ++i)
    {
        phase_[i]       = static_cast<float>(i) * 0.017f;
        phase2_[i]      = static_cast<float>(i) * 0.017f;
        fold_x_[0][i] = fold_x_[1][i] = 0.f;
        osc_amp_[i]     = 0.f;
        osc_freq_[i]    = 110.f;
        target_amp_[i]  = 0.f;
        target_freq_[i] = 110.f;
        phase_inc_[i]   = 110.f * sample_rate_inv_;
    }
    slew_amp_  = 0.f;
    slew_freq_ = 0.f;
}

void SpectraEngine::BuildWindow()
{
    const float denom = static_cast<float>(kFftSize - 1);
    for(size_t i = 0; i < kFftSize; ++i)
    {
        const float t    = static_cast<float>(i) / denom;
        buf_.window[i] = 0.5f * (1.f - std::cos(kTwoPi * t));
    }
}

void SpectraEngine::SyncFromUi(const SpectraParamValues& params, float pitch_both)
{
    params_     = params;
    pitch_both_ = pitch_both;
}

float SpectraEngine::PitchRatio() const
{
    // Pitch Both expands PSP's octave span from ±1 (PB=0) to ±2 (PB=1) —
    // it is not an extra pitch offset. Up to ±2 oct can alias.
    const float span = 1.f + Clampf(pitch_both_, 0.f, 1.f);
    return std::pow(2.f, BipolarNorm(params_.pitch_spectra, -1.f, 1.f) * span);
}

void SpectraEngine::PushInput(const float* samples, size_t size)
{
    uint32_t w = input_write_.load(std::memory_order_relaxed);
    for(size_t i = 0; i < size; ++i)
    {
        buf_.input_ring[w & (kInputRing - 1)] = samples[i];
        ++w;
    }
    input_write_.store(w, std::memory_order_release);

    if(!BassOn())
    {
        bass_write_ = 0;
        return;
    }
    for(size_t i = 0; i < size; ++i)
    {
        const float x = bass_lp_[1].Process(bass_lp_[0].Process(samples[i]));
        if(++bass_phase_ >= kBassDecim)
        {
            bass_phase_ = 0;
            buf_.bass_ring[bass_write_ & (kBassRing - 1)] = x;
            ++bass_write_;
        }
    }
}

void SpectraEngine::PrepareUmbraAurora(const float* mags,
                                       size_t       bins,
                                       float        f0_hz)
{
    shape_macro_ = BipolarNorm(params_.umbra_aurora, -1.f, 1.f);
    if(std::fabs(shape_macro_) < 0.001f)
        return;

    if(shape_macro_ < 0.f)
    {
        float peak = 1e-6f;
        for(size_t i = 1; i < bins; ++i)
            if(mags[i] > peak)
                peak = mags[i];
        shape_peak_     = peak;
        shape_inv_peak_ = 1.f / peak;
    }
    else
    {
        const float f0 = f0_hz > 40.f ? f0_hz : 110.f;
        shape_f1_      = 500.f * (f0 / 110.f);
        shape_f2_      = 1500.f * (f0 / 110.f);
        shape_f3_      = 2500.f * (f0 / 110.f);
    }
}

void SpectraEngine::ApplyUmbraAuroraRange(float* mags,
                                          size_t begin,
                                          size_t end,
                                          float  bin_hz) const
{
    const float macro = shape_macro_;
    if(std::fabs(macro) < 0.001f)
        return;

    if(macro < 0.f)
    {
        const float depth    = -macro;
        const float peak     = shape_peak_;
        const float inv_peak = shape_inv_peak_;
        for(size_t i = begin; i < end; ++i)
        {
            const float hz   = static_cast<float>(i) * bin_hz;
            const float low  = Clampf(1.f - hz / 2000.f, 0.f, 1.f);
            const float loud = mags[i] * inv_peak;
            mags[i] *= (1.f - depth * low * loud);
            mags[i] += depth * (1.f - loud) * 0.35f * peak * 0.15f;
        }
    }
    else
    {
        const float depth = macro;
        const float f1    = shape_f1_;
        const float f2    = shape_f2_;
        const float f3    = shape_f3_;
        for(size_t i = begin; i < end; ++i)
        {
            const float hz = static_cast<float>(i) * bin_hz;
            const float d1 = (hz - f1) / (f1 * 0.35f + 30.f);
            const float d2 = (hz - f2) / (f2 * 0.35f + 30.f);
            const float d3 = (hz - f3) / (f3 * 0.35f + 30.f);
            const float env
                = 0.35f
                  + depth
                        * (0.9f * std::exp(-d1 * d1) + 0.7f * std::exp(-d2 * d2)
                           + 0.5f * std::exp(-d3 * d3));
            mags[i] *= env;
        }
    }
}

void SpectraEngine::PickPartials(const float* mags, size_t bins)
{
    const size_t want = static_cast<size_t>(
        Clampf(params_.partials + 0.5f,
               static_cast<float>(kMinPartials),
               static_cast<float>(kMaxPartials)));

    struct Peak
    {
        float mag;
        float freq;
    };
    Peak   peaks[64];
    size_t npeaks = 0;

    const size_t max_bin = static_cast<size_t>(
        Clampf(12000.f / bin_hz_, 2.f, static_cast<float>(bins - 2)));

    // Absolute silence floor — below this the frame is treated as quiet.
    // Unit sine ≈ N/4; keep this low so soft Trails still resynthesize.
    constexpr float kSilenceMag = 0.08f * kMagScale;

    // Bin 2 ≈ 47 Hz at FFT 2048 — below musical Trail content, and low enough
    // that fundamentals are resolved instead of being read as overtones.
    float max_mag = 0.f;
    for(size_t i = 2; i < max_bin; ++i)
        if(mags[i] > max_mag)
            max_mag = mags[i];

    if(max_mag < kSilenceMag)
    {
        mag_smooth_valid_ = false;
        f0_smooth_valid_  = false;
        analysis_count_   = prev_count_;
        for(size_t i = 0; i < kMaxPartials; ++i)
        {
            analysis_targets_[i].freq_hz
                = (i < prev_count_) ? prev_targets_[i].freq_hz : 110.f;
            analysis_targets_[i].amp  = 0.f;
            analysis_targets_[i].born = false;
        }
        return;
    }

    // Relative floor ≈ −12 dB — above Hann sidelobes, keeps strong body.
    constexpr float kAbsPeakFloor = 1.f * kMagScale;
    float           floor_mag     = max_mag * 0.25f;
    if(floor_mag < kAbsPeakFloor)
        floor_mag = kAbsPeakFloor;

    for(size_t i = 2; i < max_bin; ++i)
    {
        const float a = mags[i - 1];
        const float b = mags[i];
        const float c = mags[i + 1];
        if(!(b > a && b > c && b > floor_mag))
            continue;

        const float denom = (a - 2.f * b + c);
        float       delta = 0.f;
        if(std::fabs(denom) > 1e-12f)
            delta = 0.5f * (a - c) / denom;
        delta = Clampf(delta, -0.5f, 0.5f);

        if(npeaks < 64)
        {
            peaks[npeaks].mag  = b;
            peaks[npeaks].freq = (static_cast<float>(i) + delta) * bin_hz_;
            ++npeaks;
        }
    }

    // Instant f0 = lowest strong peak; EMA across hops for a stable grid.
    constexpr float kF0Rel = 0.35f;
    float           f0_raw = 0.f;
    for(size_t i = 0; i < npeaks; ++i)
    {
        if(peaks[i].mag < max_mag * kF0Rel)
            continue;
        if(f0_raw <= 0.f || peaks[i].freq < f0_raw)
            f0_raw = peaks[i].freq;
    }
    if(f0_raw <= 0.f && npeaks > 0)
        f0_raw = peaks[0].freq;

    // Hysteresis: an anchor keeps its job while its peak is merely quieter
    // (kF0KeepRel), not only while it wins kF0Rel. On rich material the
    // fundamental drifts across a single threshold every few seconds, and
    // each crossing reshuffles the accept order below.
    constexpr float kF0KeepRel = 0.18f;
    float           f0_target  = f0_raw;
    if(f0_smooth_valid_)
    {
        float keep_d = 0.06f * f0_smooth_hz_;
        for(size_t i = 0; i < npeaks; ++i)
        {
            if(peaks[i].mag < max_mag * kF0KeepRel)
                continue;
            const float d = std::fabs(peaks[i].freq - f0_smooth_hz_);
            if(d < keep_d)
            {
                keep_d    = d;
                f0_target = peaks[i].freq;
            }
        }
    }

    float f0_hz = f0_target;
    if(f0_target > 40.f)
    {
        if(!f0_smooth_valid_)
        {
            f0_smooth_hz_    = f0_target;
            f0_smooth_valid_ = true;
        }
        else
        {
            const float rel = std::fabs(f0_target - f0_smooth_hz_)
                              / (f0_smooth_hz_ > 1.f ? f0_smooth_hz_ : 1.f);
            const float a   = (rel > 0.10f) ? 0.55f : 0.12f;
            f0_smooth_hz_ += a * (f0_target - f0_smooth_hz_);
        }
        f0_hz = f0_smooth_hz_;
    }

    // Multi-Trail roots: strong peaks that are not harmonics of a lower root.
    // ≥2 roots → true polyphony (hold several pitches), not one flipping f0.
    constexpr size_t kMaxRoots = 8;
    size_t           cand_idx[64];
    size_t           n_cand = 0;
    for(size_t i = 0; i < npeaks; ++i)
    {
        if(peaks[i].mag < max_mag * kF0Rel)
            continue;
        cand_idx[n_cand++] = i;
    }
    // Low frequency first — each new root is an independent voice.
    for(size_t i = 0; i < n_cand; ++i)
    {
        size_t best = i;
        for(size_t j = i + 1; j < n_cand; ++j)
            if(peaks[cand_idx[j]].freq < peaks[cand_idx[best]].freq)
                best = j;
        if(best != i)
        {
            const size_t tmp = cand_idx[i];
            cand_idx[i]      = cand_idx[best];
            cand_idx[best]   = tmp;
        }
    }
    auto is_harm_of = [](float freq, float root) -> bool {
        if(root < 40.f)
            return false;
        const float n       = freq / root;
        const float nearest = std::round(n);
        return nearest >= 1.f && std::fabs(n - nearest) <= 0.08f;
    };
    size_t root_idx[kMaxRoots];
    size_t n_roots = 0;
    for(size_t i = 0; i < n_cand && n_roots < kMaxRoots; ++i)
    {
        const float f     = peaks[cand_idx[i]].freq;
        bool        child = false;
        for(size_t r = 0; r < n_roots; ++r)
        {
            const float rf = peaks[root_idx[r]].freq;
            if(is_harm_of(f, rf) || std::fabs(f - rf) < 2.f * bin_hz_)
            {
                child = true;
                break;
            }
        }
        if(!child)
            root_idx[n_roots++] = cand_idx[i];
    }

    // Hysteresis on the mono/poly decision. A bare "n_roots >= 2" flipped mid
    // note on rich material, and every flip reshuffles the whole accept order.
    poly_score_ += (n_roots >= 2) ? 1 : -1;
    if(poly_score_ > 4)
        poly_score_ = 4;
    if(poly_score_ < 0)
        poly_score_ = 0;
    polyphonic_           = polyphonic_ ? (poly_score_ >= 1) : (poly_score_ >= 3);
    const bool polyphonic = polyphonic_;

    auto harmonic_n = [f0_hz](float freq) -> int {
        if(f0_hz < 40.f)
            return 1;
        const float n       = freq / f0_hz;
        const float nearest = std::round(n);
        if(nearest < 1.f || std::fabs(n - nearest) > 0.08f)
            return 0;
        return static_cast<int>(nearest);
    };

    const float pitch = PitchRatio();
    Peak        accepted[64];
    size_t      n_acc = 0;
    bool        used[64];
    for(size_t i = 0; i < 64; ++i)
        used[i] = false;
    // Hann main lobe spans ±2 bins — closer "peaks" are the same lobe.
    const float min_sep_hz = 2.f * bin_hz_;
    const float rel_match  = polyphonic ? 0.04f : 0.03f;
    const float abs_match  = 0.75f * bin_hz_;

    auto too_near_accepted = [&](float freq) -> bool {
        for(size_t a = 0; a < n_acc; ++a)
            if(std::fabs(freq - accepted[a].freq) < min_sep_hz)
                return true;
        return false;
    };

    // Continuation outranks every ranking below: a partial that is already
    // sounding keeps its peak. Otherwise a reshuffle (f0 or mono/poly flip)
    // can push the fundamental out of the top `want` while it is still
    // clearly audible — heard as the tone cutting out with a jump.
    for(size_t s = 0; s < prev_count_ && n_acc < want; ++s)
    {
        if(prev_targets_[s].amp < 1e-4f)
            continue;
        const float pref = prev_targets_[s].freq_hz;
        float       best_d
            = abs_match > rel_match * pref ? abs_match : (rel_match * pref);
        size_t best_i = npeaks;
        for(size_t i = 0; i < npeaks; ++i)
        {
            if(used[i])
                continue;
            const float d = std::fabs(peaks[i].freq * pitch - pref);
            if(d < best_d)
            {
                best_d = d;
                best_i = i;
            }
        }
        if(best_i < npeaks && !too_near_accepted(peaks[best_i].freq))
        {
            used[best_i]      = true;
            accepted[n_acc++] = peaks[best_i];
        }
    }

    if(polyphonic)
    {
        // Stable chord: roots first, then their 2f/3f if present — never
        // "loudest mover of the frame" (that was mal-dies-mal-das).
        for(size_t r = 0; r < n_roots && n_acc < want; ++r)
        {
            const size_t i = root_idx[r];
            if(used[i] || too_near_accepted(peaks[i].freq))
                continue;
            used[i]           = true;
            accepted[n_acc++] = peaks[i];
        }

        for(size_t r = 0; r < n_roots && n_acc < want; ++r)
        {
            for(int h = 2; h <= 3; ++h)
            {
                if(n_acc >= want)
                    break;
                const float target
                    = peaks[root_idx[r]].freq * static_cast<float>(h);
                size_t best_i = npeaks;
                float  best_d = 0.06f * target;
                if(best_d < min_sep_hz)
                    best_d = min_sep_hz;
                for(size_t i = 0; i < npeaks; ++i)
                {
                    if(used[i])
                        continue;
                    const float d = std::fabs(peaks[i].freq - target);
                    if(d < best_d)
                    {
                        best_d = d;
                        best_i = i;
                    }
                }
                if(best_i >= npeaks || too_near_accepted(peaks[best_i].freq))
                    continue;
                used[best_i]      = true;
                accepted[n_acc++] = peaks[best_i];
            }
        }
    }
    else
    {
        // Mono: f0 → harmonics → (if Partials>8) inharmonics. The used flags
        // travel with the peaks through the sort, so continuation survives.
        for(size_t i = 0; i < npeaks; ++i)
        {
            size_t best = i;
            for(size_t j = i + 1; j < npeaks; ++j)
            {
                const int  nj = harmonic_n(peaks[j].freq);
                const int  nb = harmonic_n(peaks[best].freq);
                const bool j_f0
                    = (f0_hz > 0.f && std::fabs(peaks[j].freq - f0_hz) < 3.f);
                const bool b_f0
                    = (f0_hz > 0.f
                       && std::fabs(peaks[best].freq - f0_hz) < 3.f);
                bool take_j = false;
                if(j_f0 && !b_f0)
                    take_j = true;
                else if(j_f0 == b_f0)
                {
                    if(nj > 0 && nb == 0)
                        take_j = true;
                    else if((nj == 0) == (nb == 0))
                    {
                        if(nj > 0 && nb > 0 && nj < nb)
                            take_j = true;
                        else if(nj == nb && peaks[j].mag > peaks[best].mag)
                            take_j = true;
                        else if(nj == 0 && nb == 0
                                && peaks[j].mag > peaks[best].mag)
                            take_j = true;
                    }
                }
                if(take_j)
                    best = j;
            }
            if(best != i)
            {
                const Peak tmp = peaks[i];
                peaks[i]       = peaks[best];
                peaks[best]    = tmp;
                const bool ut  = used[i];
                used[i]        = used[best];
                used[best]     = ut;
            }
        }

        const bool allow_inharm = (want > 8);
        for(size_t i = 0; i < npeaks && n_acc < want; ++i)
        {
            if(used[i])
                continue;
            if(!allow_inharm && harmonic_n(peaks[i].freq) == 0)
                continue;
            if(too_near_accepted(peaks[i].freq))
                continue;
            used[i]           = true;
            accepted[n_acc++] = peaks[i];
        }
    }

    const size_t take  = n_acc;
    const float  scale = MagToAmp();
    auto         peak_amp = [scale, max_mag](float mag, float out_hz) -> float {
        float rel = mag / max_mag;
        if(rel < 0.f)
            rel = 0.f;
        if(rel > 1.f)
            rel = 1.f;
        return mag * scale * (0.35f + 0.65f * rel) * LoudnessWeight(out_hz);
    };

    bool claimed[64];
    for(size_t i = 0; i < 64; ++i)
        claimed[i] = false;

    PartialTarget out[kMaxPartials];
    for(size_t i = 0; i < kMaxPartials; ++i)
    {
        out[i].freq_hz = 110.f;
        out[i].amp     = 0.f;
        out[i].born    = false;
    }

    for(size_t s = 0; s < prev_count_ && s < kMaxPartials; ++s)
    {
        if(prev_targets_[s].amp < 1e-4f)
            continue;

        const float pref  = prev_targets_[s].freq_hz;
        const float max_d = abs_match > rel_match * pref ? abs_match
                                                         : (rel_match * pref);

        size_t best_p = take;
        float  best_d = max_d;
        for(size_t p = 0; p < take; ++p)
        {
            if(claimed[p])
                continue;
            const float f = accepted[p].freq * pitch;
            const float d = std::fabs(f - pref);
            if(d < best_d)
            {
                best_d = d;
                best_p = p;
            }
        }
        if(best_p < take)
        {
            claimed[best_p] = true;
            const float new_f
                = Clampf(accepted[best_p].freq * pitch, 20.f, 16000.f);
            // A match is a small move now, so light smoothing is enough —
            // the heavy stickiness only existed to hide 93.75 Hz bin jitter.
            const float follow = polyphonic ? 0.35f : 0.5f;
            out[s].freq_hz     = pref + (new_f - pref) * follow;
            out[s].amp = peak_amp(accepted[best_p].mag, out[s].freq_hz);
        }
        else if(polyphonic)
        {
            // Beat null / brief miss: linger — don't kill the voice (flip).
            out[s].freq_hz = pref;
            out[s].amp     = prev_targets_[s].amp * 0.85f;
            if(out[s].amp < 1e-4f)
                out[s].amp = 0.f;
        }
        else
        {
            out[s].freq_hz = pref;
            out[s].amp     = 0.f;
        }
    }

    // Births: poly → only unmatched roots; mono → strong/f0.
    constexpr float kBirthRel = 0.4f;
    for(size_t p = 0; p < take; ++p)
    {
        if(claimed[p])
            continue;
        bool ok = false;
        if(polyphonic)
        {
            for(size_t r = 0; r < n_roots; ++r)
            {
                if(std::fabs(accepted[p].freq - peaks[root_idx[r]].freq) < 3.f)
                {
                    ok = true;
                    break;
                }
            }
        }
        else
        {
            const bool is_f0
                = (f0_hz > 0.f && std::fabs(accepted[p].freq - f0_hz) < 3.f);
            ok = is_f0 || accepted[p].mag >= max_mag * kBirthRel;
        }
        if(!ok)
            continue;
        size_t slot = kMaxPartials;
        for(size_t s = 0; s < want; ++s)
        {
            if(out[s].amp < 1e-5f)
            {
                slot = s;
                break;
            }
        }
        if(slot >= kMaxPartials)
            break;
        out[slot].freq_hz
            = Clampf(accepted[p].freq * pitch, 20.f, 16000.f);
        out[slot].amp = peak_amp(accepted[p].mag, out[slot].freq_hz);
    }

    // Active count may be << UI Partials (e.g. one sine → one partial).
    size_t active = 0;
    for(size_t i = 0; i < kMaxPartials; ++i)
    {
        if(out[i].amp > 1e-5f)
            active = i + 1;
    }
    analysis_count_ = active;
    for(size_t i = 0; i < kMaxPartials; ++i)
        analysis_targets_[i] = out[i];
}

void SpectraEngine::PickPartialsRich(const float* mags, size_t bins)
{
    const size_t want = static_cast<size_t>(
        Clampf(params_.partials + 0.5f,
               static_cast<float>(kMinPartials),
               static_cast<float>(kMaxPartials)));
    const size_t max_bin = static_cast<size_t>(
        Clampf(12000.f / bin_hz_, 2.f, static_cast<float>(bins - 2)));

    constexpr float kSilenceMag = 0.08f * kMagScale; // as classic
    constexpr float kAbsFloor   = 0.15f * kMagScale;
    // A sounding partial may fall to −34 dB below the strongest peak; a new
    // one needs −28 dB and must be there for kBirthHops frames (~85 ms).
    // Strong peaks (−8 dB, classic's birth rule) start at once.
    constexpr float  kKeepRel   = 0.020f;
    constexpr float  kBirthRel  = 0.040f;
    constexpr float  kStrongRel = 0.4f;
    constexpr int    kBirthHops = 4;
    constexpr float  kKeepBonus = 4.f; // +12 dB for partials already sounding
    constexpr float  kLinger    = 0.9f; // per hop, without a peak
    constexpr float  kToneBirth = 3.5f;
    constexpr float  kToneKeep  = 1.8f;
    constexpr size_t kMaxPeaks  = 64;

    PartialTarget out[kMaxPartials];
    for(size_t s = 0; s < kMaxPartials; ++s)
    {
        out[s].freq_hz = s < prev_count_ ? prev_targets_[s].freq_hz : 110.f;
        out[s].amp     = 0.f;
        out[s].born    = false;
    }

    // Below 500 Hz the fine bass analysis takes over once it has data.
    const bool   bass     = bass_valid_ && BassOn();
    const float  fine_hz  = bin_hz_ / static_cast<float>(kBassDecim);
    const size_t fine_end = static_cast<size_t>(500.f / fine_hz);
    const size_t main_beg = bass ? static_cast<size_t>(500.f / bin_hz_) + 1 : 2;

    float max_mag = 0.f;
    for(size_t i = main_beg; i < max_bin; ++i)
        if(mags[i] > max_mag)
            max_mag = mags[i];
    if(bass)
        for(size_t i = 5; i <= fine_end; ++i)
            if(buf_.bass_smooth[i] > max_mag)
                max_mag = buf_.bass_smooth[i];

    if(max_mag < kSilenceMag)
    {
        mag_smooth_valid_ = false;
        f0_smooth_valid_  = false;
        n_cand_           = 0;
        analysis_count_   = prev_count_;
        for(size_t s = 0; s < kMaxPartials; ++s)
            analysis_targets_[s] = out[s];
        return;
    }

    struct Peak
    {
        float mag;
        float freq;
        float rank;
        int   slot; // sounding slot it continues, −1 = new
        float bin;  // bin width of the analysis it comes from
        float tone; // height above the valleys beside it (noise: about 2)
    };
    Peak   peaks[kMaxPeaks];
    size_t npeaks = 0;

    const float floor_mag
        = max_mag * kKeepRel > kAbsFloor ? max_mag * kKeepRel : kAbsFloor;
    auto scan = [&](const float* mags, size_t from, size_t to, float bin_hz, size_t bins_end) {
        for(size_t i = from; i < to; ++i)
        {
            const float a = mags[i - 1];
            const float b = mags[i];
            const float c = mags[i + 1];
            if(!(b > a && b > c && b > floor_mag))
                continue;
            size_t at = npeaks;
            if(npeaks < kMaxPeaks)
                ++npeaks;
            else
            {
                // Full (noise): the quietest one makes room.
                at = 0;
                for(size_t k = 1; k < kMaxPeaks; ++k)
                    if(peaks[k].mag < peaks[at].mag)
                        at = k;
                if(peaks[at].mag >= b)
                    continue;
            }
            // Hann main lobe: with r = larger neighbour / peak a sine sits
            // (2r − 1)/(r + 1) bins off centre. Exact, where the parabola over
            // linear magnitudes was up to ~20 cents sharp or flat in the bass.
            const float r     = (c > a ? c : a) / b;
            float       delta = Clampf((2.f * r - 1.f) / (r + 1.f), 0.f, 0.5f);
            if(a > c)
                delta = -delta;
            peaks[at].mag  = b;
            peaks[at].freq = (static_cast<float>(i) + delta) * bin_hz;
            peaks[at].rank = b;
            peaks[at].slot = -1;
            peaks[at].bin  = bin_hz;
            float vl = b, vr = b;
            for(size_t k = 2; k <= 4; ++k)
            {
                if(i >= k + 1 && mags[i - k] < vl)
                    vl = mags[i - k];
                if(i + k < bins_end && mags[i + k] < vr)
                    vr = mags[i + k];
            }
            const float valley = vl > vr ? vl : vr;
            peaks[at].tone     = b / (valley + 1e-9f);
        }
    };
    if(bass)
        scan(buf_.bass_smooth, 5, fine_end + 1, fine_hz, kBassBins);
    scan(mags, main_beg, max_bin, bin_hz_, bins);

    // 1) Continuity: every sounding slot claims its nearest peak.
    const float pitch      = PitchRatio();
    auto close = [](const Peak& a, const Peak& b) { // Hann main lobe
        return std::fabs(a.freq - b.freq) < 2.f * (a.bin > b.bin ? a.bin : b.bin);
    };
    for(size_t s = 0; s < prev_count_; ++s)
    {
        if(prev_targets_[s].amp < 1e-5f)
            continue;
        const float pref = prev_targets_[s].freq_hz;
        float       best_d = 1e9f;
        size_t      best   = npeaks;
        for(size_t p = 0; p < npeaks; ++p)
        {
            if(peaks[p].slot >= 0)
                continue;
            const float d   = std::fabs(peaks[p].freq * pitch - pref);
            // Above 800 Hz a partial may not wander off, and a peak that does
            // not stand out from its surroundings is noise: both ring like
            // sheet metal when they are held as sines.
            const float rel = pref > 800.f ? 0.012f : 0.03f;
            const float tol = 0.75f * peaks[p].bin > rel * pref ? 0.75f * peaks[p].bin
                                                                : rel * pref;
            if(peaks[p].freq > 600.f && peaks[p].tone < kToneKeep)
                continue;
            if(d < tol && d < best_d)
            {
                best_d = d;
                best   = p;
            }
        }
        if(best < npeaks)
        {
            peaks[best].slot = static_cast<int>(s);
            peaks[best].rank = peaks[best].mag * kKeepBonus;
        }
    }

    // 2) The `want` strongest peaks, sounding ones preferred. A new loud note
    // therefore always gets in, whatever quiet partials fill the bank.
    Peak   acc[kMaxPartials];
    size_t n_acc = 0;
    while(n_acc < want)
    {
        size_t best = npeaks;
        float  rank = 0.f;
        for(size_t p = 0; p < npeaks; ++p)
            if(peaks[p].rank > rank)
            {
                rank = peaks[p].rank;
                best = p;
            }
        if(best >= npeaks)
            break;
        peaks[best].rank = 0.f; // taken
        bool near = false;
        for(size_t k = 0; k < n_acc && !near; ++k)
            near = close(peaks[best], acc[k]);
        if(!near)
            acc[n_acc++] = peaks[best];
    }

    const float scale = MagToAmp();
    // Classic turns quiet partials down once more (up to −9 dB); here they
    // keep their measured level, otherwise the added ones stay inaudible.
    auto amp_of = [scale](float mag, float out_hz) -> float {
        return mag * scale * LoudnessWeight(out_hz);
    };

    // 3) Sounding partials follow their peak; without one they fade out over
    // a few hops instead of being cut (beat nulls).
    bool held[kMaxPartials] = {};
    for(size_t k = 0; k < n_acc; ++k)
    {
        if(acc[k].slot < 0)
            continue;
        const size_t s   = static_cast<size_t>(acc[k].slot);
        const float  tgt = Clampf(acc[k].freq * pitch, 20.f, 16000.f);
        const float  ref = prev_targets_[s].freq_hz;
        held[s]          = true;
        out[s].freq_hz   = ref + (tgt - ref) * 0.4f;
        out[s].amp       = amp_of(acc[k].mag, out[s].freq_hz);
    }
    for(size_t s = 0; s < prev_count_; ++s)
    {
        if(held[s])
            continue;
        // Treble does not linger: it is what decays first in nature.
        const float f = prev_targets_[s].freq_hz;
        out[s].amp    = prev_targets_[s].amp * (f > 600.f ? 0.6f : kLinger);
        if(out[s].amp < 1e-4f)
            out[s].amp = 0.f;
    }

    // 4) Births.
    Candidate next[kMaxPartials];
    size_t    n_next = 0;
    for(size_t k = 0; k < n_acc; ++k)
    {
        if(acc[k].slot >= 0 || acc[k].mag < max_mag * kBirthRel)
            continue;
        if(acc[k].freq > 600.f && acc[k].tone < kToneBirth)
            continue;
        int hops = 1;
        for(size_t c = 0; c < n_cand_; ++c)
            if(std::fabs(cand_[c].freq - acc[k].freq) < 0.75f * acc[k].bin)
            {
                hops = cand_[c].hops + 1;
                break;
            }
        // Treble passed the tone test and decays fast: waiting long would only
        // let it chime in after the attack.
        const int need = acc[k].freq > 1500.f ? 2 : kBirthHops;
        if(hops < need && acc[k].mag < max_mag * kStrongRel)
        {
            next[n_next].freq = acc[k].freq;
            next[n_next].hops = hops;
            ++n_next;
            continue;
        }
        // Only a slot that has faded out — a quiet partial waits for one, a
        // clearly louder one (+12 dB) may take the quietest still fading.
        // Without that margin noise swaps partials all the time.
        size_t slot = kMaxPartials;
        float  low  = 1e9f;
        for(size_t s = 0; s < kMaxPartials; ++s)
        {
            if(held[s])
                continue;
            const float level = out[s].amp + (s < prev_count_ ? prev_targets_[s].amp : 0.f);
            if(level < low)
            {
                low  = level;
                slot = s;
            }
        }
        if(slot >= kMaxPartials)
            break;
        const float out_hz = Clampf(acc[k].freq * pitch, 20.f, 16000.f);
        const float amp    = amp_of(acc[k].mag, out_hz);
        if(low > 2e-3f && amp < 4.f * low)
        {
            next[n_next].freq = acc[k].freq;
            next[n_next].hops = hops;
            ++n_next;
            continue;
        }
        held[slot]        = true;
        out[slot].born    = true;
        out[slot].freq_hz = out_hz;
        out[slot].amp     = amp;
    }
    n_cand_ = n_next;
    for(size_t c = 0; c < n_next; ++c)
        cand_[c] = next[c];

    size_t active = 0;
    for(size_t s = 0; s < kMaxPartials; ++s)
    {
        if(out[s].amp > 1e-5f)
            active = s + 1;
        analysis_targets_[s] = out[s];
    }
    analysis_count_ = active;
}

void SpectraEngine::PublishTargets()
{
    // Seqlock: odd = write in progress, even = stable snapshot for audio.
    const uint32_t seq = targets_seq_.load(std::memory_order_relaxed);
    targets_seq_.store(seq + 1, std::memory_order_release); // odd

    pending_count_ = analysis_count_;
    for(size_t i = 0; i < kMaxPartials; ++i)
        pending_targets_[i] = analysis_targets_[i];

    targets_seq_.store(seq + 2, std::memory_order_release); // even

    // Continuity snapshot after publish (analysis thread only).
    prev_count_ = analysis_count_;
    for(size_t i = 0; i < kMaxPartials; ++i)
        prev_targets_[i] = analysis_targets_[i];
}

bool SpectraEngine::BeginHop()
{
    const uint32_t w         = input_write_.load(std::memory_order_acquire);
    uint32_t       r         = input_read_.load(std::memory_order_relaxed);
    uint32_t       available = w - r;

    // Drop backlog so UI never waits on a queue of FFTs (mux starvation).
    while(available >= kHopSize * 2)
    {
        r += kHopSize;
        available -= kHopSize;
    }
    if(available < kHopSize)
    {
        input_read_.store(r, std::memory_order_relaxed);
        return false;
    }

    r += kHopSize;
    if(w < kFftSize || r < kFftSize)
    {
        input_read_.store(r, std::memory_order_relaxed);
        return false;
    }

    const uint32_t start = r - kFftSize;
    for(size_t i = 0; i < kFftSize; ++i)
        fft_time_[i] = buf_.input_ring[(start + static_cast<uint32_t>(i))
                                       & (kInputRing - 1)];
    input_read_.store(r, std::memory_order_relaxed);
    return true;
}

void SpectraEngine::RunWindow()
{
    arm_mult_f32(
        fft_time_, buf_.window, fft_time_, static_cast<uint32_t>(kFftSize));
}

void SpectraEngine::RunFft()
{
    arm_rfft_fast_f32(&rfft_, fft_time_, fft_freq_, 0);
}

void SpectraEngine::RunMags()
{
    float* const mags = buf_.mags;
    mags[0]           = std::fabs(fft_freq_[0]);
    arm_cmplx_mag_f32(
        &fft_freq_[2], &mags[1], static_cast<uint32_t>(kBinCount - 1));

    float        f0     = 110.f;
    float        best_m = 0.f;
    const size_t f0_max = static_cast<size_t>(
        Clampf(1000.f / bin_hz_, 2.f, static_cast<float>(kBinCount - 1)));
    for(size_t i = 2; i < f0_max; ++i)
    {
        if(mags[i] > best_m)
        {
            best_m = mags[i];
            f0     = static_cast<float>(i) * bin_hz_;
        }
    }

    PrepareUmbraAurora(mags, kBinCount, f0);
}

void SpectraEngine::RunSmooth()
{
    // Smooth magnitudes across analysis frames before peak pick — multi-Trail
    // / Elements spectra hop less between frames (fewer flea births).
    constexpr float kMagSmooth = 0.28f; // slightly stickier — multi-Trail beat
    const float*    mags       = buf_.mags;
    float*          smooth     = buf_.mag_smooth;
    if(!mag_smooth_valid_)
    {
        for(size_t i = 0; i < kBinCount; ++i)
            smooth[i] = mags[i];
        mag_smooth_valid_ = true;
    }
    else
    {
        // Rich: treble follows faster (its partials decay in a few hops).
        const size_t split
            = params_.rich ? static_cast<size_t>(800.f / bin_hz_) : kBinCount;
        for(size_t i = 0; i < split; ++i)
            smooth[i] += kMagSmooth * (mags[i] - smooth[i]);
        for(size_t i = split; i < kBinCount; ++i)
            smooth[i] += 0.5f * (mags[i] - smooth[i]);
    }
}

void SpectraEngine::RunBassWindow()
{
    if(!BassOn())
        return;
    const uint32_t start = bass_write_ - static_cast<uint32_t>(kFftSize);
    for(size_t i = 0; i < kFftSize; ++i)
        fft_time_[i] = buf_.bass_ring[(start + static_cast<uint32_t>(i)) & (kBassRing - 1)]
                       * buf_.window[i];
}

void SpectraEngine::RunBassMags()
{
    if(!BassOn())
        return;
    float mags[kBassBins];
    mags[0] = 0.f;
    arm_cmplx_mag_f32(&fft_freq_[2], &mags[1], static_cast<uint32_t>(kBassBins - 1));
    ApplyUmbraAuroraRange(mags, 1, kBassBins, bin_hz_ / static_cast<float>(kBassDecim));
    for(size_t i = 0; i < kBassBins; ++i)
        buf_.bass_smooth[i] += 0.28f * (mags[i] - buf_.bass_smooth[i]);
    bass_valid_ = true;
}

void SpectraEngine::RunBreath()
{
    // Noise floor per band: the quietest quarter of the bins. Partials only
    // fill a few bins each, so they do not count; breath or bow noise lifts
    // all of them. fft_time_ is free between two transforms.
    const float amount = 2.f * Clampf(params_.breath, 0.f, 1.f);
    float* const level = breath_level_;
    float* const flat  = breath_ratio_;
    for(size_t b = 0; b < kBreathBands; ++b)
    {
        const size_t lo = breath_edge_[b];
        const size_t n  = (breath_edge_[b + 1] < kBinCount ? breath_edge_[b + 1] : kBinCount) - lo;
        float        sum = 1e-9f;
        for(size_t i = 0; i < n; ++i)
        {
            fft_time_[i] = buf_.mags[lo + i];
            sum += fft_time_[i];
        }
        std::nth_element(fft_time_, fft_time_ + n / 4, fft_time_ + n);
        const float quiet = fft_time_[n / 4];
        level[b]          = quiet * breath_norm_[b] * amount;
        // In noise the quarter sits at 0.6 of the mean (flat = 1); between
        // partials the valleys are deeper. Judged over ~0.15 s and not per
        // hop, because vibrato looks like noise for a moment in every swing
        // (that was a drum roll at 5 Hz). Both sides are averaged before
        // dividing, so the near-silence of a gap does not count.
        breath_quiet_[b] += 0.16f * (quiet - breath_quiet_[b]);
        breath_mean_[b] += 0.16f * (sum / static_cast<float>(n) - breath_mean_[b]);
        flat[b] = breath_quiet_[b] / (0.6f * breath_mean_[b] + 1e-9f);
    }
    // The verdict needs bands with enough bins, so the upper four must agree
    // before any band opens. Chords stay near 0.65 there, several Trails at
    // once below 0.79, with real breath added at 0.9. Rather silent than
    // wrong; with Analysis = Per Trail every Trail is judged by itself.
    // Dark noise (wind, a muffled breath) has nothing up there: then the
    // highest bands that do carry signal decide, without the one that the
    // noise ends in. The lowest band (9 bins) never decides alone.
    float top = 0.f;
    for(size_t b = 0; b < kBreathBands; ++b)
        if(breath_mean_[b] > top)
            top = breath_mean_[b];
    size_t last = kBreathBands - 1;
    while(last > 0 && breath_mean_[last] < 0.01f * top)
        --last;
    if(last < kBreathBands - 1 && last > 0)
        --last;
    float all   = 0.f;
    int   votes = 0;
    for(size_t b = last; b > 0 && votes < 4; --b, ++votes)
        all += flat[b];
    all = votes > 0 ? all / static_cast<float>(votes) : 0.f;
    breath_verdict_ = all;

    // Power of the deciding bands as a spectrum: its inverse transform is
    // the autocorrelation (next slice).
    const size_t from = breath_edge_[last > 4 ? last - 3 : 1];
    const size_t to   = breath_edge_[last + 1] < kBinCount ? breath_edge_[last + 1] : kBinCount;
    std::memset(fft_freq_, 0, sizeof(fft_freq_));
    for(size_t i = from; i < to; ++i)
        fft_freq_[2 * i] = buf_.mags[i] * buf_.mags[i];
}

void SpectraEngine::RunBreathGate()
{
    // Strings around 55 Hz: their overtones are too close for this FFT and
    // look like noise, but they repeat and noise does not.
    breath_power_ += 0.16f * (fft_time_[0] - breath_power_);
    float peak = 0.f;
    for(size_t seg = 0; seg < kAcLen; seg += 16)
    {
        float top = 0.f;
        for(size_t i = seg; i < seg + 16; ++i)
        {
            breath_ac_[i] += 0.16f * (fft_time_[kAcFrom + i] - breath_ac_[i]);
            if(breath_ac_[i] > top)
                top = breath_ac_[i];
        }
        // The Hann window's own autocorrelation, to compare long lags fairly.
        const float x = static_cast<float>(kAcFrom + seg + 8) / static_cast<float>(kFftSize);
        float h = (1.f - x) * (2.f + std::cos(kTwoPi * x)) * (1.f / 3.f)
                  + std::sin(kTwoPi * x) * (1.f / kTwoPi);
        if(h < 0.12f)
            h = 0.12f;
        if(top > peak * h)
            peak = top / h;
    }
    const float repeats = peak / (breath_power_ + 1e-12f);
    const float ap      = Clampf((0.50f - repeats) * (1.f / 0.15f), 0.f, 1.f);
    breath_aperiodic_ += (ap < breath_aperiodic_ ? 0.6f : 0.1f) * (ap - breath_aperiodic_);

    const float* const level = breath_level_;
    const float* const flat  = breath_ratio_;
    const float        all   = breath_verdict_;
    for(size_t b = 0; b < kBreathBands; ++b)
    {
        const float own  = b == 0 && flat[1] < flat[0] ? flat[1] : flat[b];
        const float open = Clampf(((own < all ? own : all) - 0.80f) * (1.f / 0.10f), 0.f, 1.f);
        // The lowest of three hops: a short burst is an attack or a slide.
        float g = level[b];
        for(int k = 0; k < 2; ++k)
            if(breath_hist_[k][b] < g)
                g = breath_hist_[k][b];
        breath_hist_[1][b] = breath_hist_[0][b];
        breath_hist_[0][b] = level[b];
        g *= open * open * (3.f - 2.f * open) * breath_aperiodic_;
        breath_target_[b] += 0.25f * (g - breath_target_[b]);
    }
}

void SpectraEngine::RunPick()
{
    if(params_.rich)
        PickPartialsRich(buf_.mag_smooth, kBinCount);
    else
        PickPartials(buf_.mag_smooth, kBinCount);
    PublishTargets();
}

void SpectraEngine::ProcessAnalysis()
{
    if(!BeginHop())
        return;
    RunWindow();
    RunFft();
    RunMags();
    if(params_.rich && params_.breath > 0.f)
    {
        RunBreath();
        arm_rfft_fast_f32(&rfft_, fft_freq_, fft_time_, 1);
        RunBreathGate();
    }
    ApplyUmbraAuroraRange(buf_.mags, 1, kBinCount, bin_hz_);
    RunSmooth();
    bass_valid_ = false;
    if(BassOn() && bass_write_ >= kFftSize)
    {
        RunBassWindow();
        RunFft();
        RunBassMags();
    }
    RunPick();
}

void SpectraEngine::AnalysisSlice()
{
    switch(stage_)
    {
        case Stage::Idle:
            if(BeginHop())
                stage_ = Stage::Window;
            break;
        case Stage::Window:
            RunWindow();
            stage_ = Stage::Fft;
            break;
        case Stage::Fft:
            RunFft();
            stage_ = Stage::Mags;
            break;
        case Stage::Mags:
            RunMags();
            shape_next_ = 1;
            stage_      = params_.rich && params_.breath > 0.f ? Stage::Breath : Stage::Shape;
            break;
        case Stage::Breath:
            RunBreath();
            stage_ = Stage::BreathFft;
            break;
        case Stage::BreathFft:
            arm_rfft_fast_f32(&rfft_, fft_freq_, fft_time_, 1);
            stage_ = Stage::BreathGate;
            break;
        case Stage::BreathGate:
            RunBreathGate();
            stage_ = Stage::Shape;
            break;
        case Stage::Shape:
        {
            size_t end = shape_next_ + kShapeSliceBins;
            if(end > kBinCount)
                end = kBinCount;
            ApplyUmbraAuroraRange(buf_.mags, shape_next_, end, bin_hz_);
            shape_next_ = end;
            if(shape_next_ >= kBinCount)
                stage_ = Stage::Smooth;
            break;
        }
        case Stage::Smooth:
            RunSmooth();
            bass_valid_ = false;
            stage_      = BassOn() && bass_write_ >= kFftSize ? Stage::BassWindow : Stage::Pick;
            break;
        case Stage::BassWindow:
            RunBassWindow();
            stage_ = Stage::BassFft;
            break;
        case Stage::BassFft:
            RunFft();
            stage_ = Stage::BassMags;
            break;
        case Stage::BassMags:
            RunBassMags();
            stage_ = Stage::Pick;
            break;
        case Stage::Pick:
            RunPick();
            stage_ = Stage::Idle;
            break;
    }
}

void SpectraEngine::ConsumeTargets()
{
    const uint32_t seq = targets_seq_.load(std::memory_order_acquire);
    if((seq & 1u) != 0u)
        return;
    if(seq == targets_seen_)
        return;
    targets_seen_ = seq;

    active_partials_ = pending_count_;
    if(active_partials_ > kMaxPartials)
        active_partials_ = kMaxPartials;

    const float drift        = Clampf(params_.ensemble, 0.f, 1.f);
    const float detune_ratio = 1.f + drift * 0.008f;

    // Continuous exp slew. Stick against hop jitter; follow real pitch moves
    // faster so Elements / PSP changes stay roughly proportional.
    const float tau_s = Lerp(0.180f, 0.320f, drift);
    const float a     = 1.f - std::exp(-sample_rate_inv_ / tau_s);
    slew_amp_  = a;
    slew_freq_ = a * 0.55f;

    for(size_t i = 0; i < kMaxPartials; ++i)
    {
        float freq = pending_targets_[i].freq_hz;
        float amp  = (i < active_partials_) ? pending_targets_[i].amp : 0.f;
        if(drift > 0.001f && i < active_partials_ && amp > 1e-5f
           && !(params_.rich && params_.chorus))
        {
            if((i & 1u) == 0u)
                freq *= detune_ratio;
            else
                freq /= detune_ratio;
        }
        target_freq_[i] = Clampf(freq, 20.f, 16000.f);
        target_amp_[i]  = amp;

        // A silent or reassigned slot must jump, never glide. Sliding a
        // recycled oscillator from its old partial to its new one is what drew
        // the periodic 200 → 300 Hz sweeps in the spectrogram. Below ~-60 dB
        // the jump is inaudible; a >25% move can only be a slot reassignment,
        // since matched partials are held to a few percent per hop.
        const float cur = osc_freq_[i];
        const float rel
            = (cur > 1.f) ? (std::fabs(target_freq_[i] - cur) / cur) : 1.f;
        if(osc_amp_[i] < 1e-3f || rel > 0.25f || pending_targets_[i].born)
        {
            osc_freq_[i]  = target_freq_[i];
            phase_inc_[i] = osc_freq_[i] * sample_rate_inv_;
        }
    }
}

void SpectraEngine::Process(float* out_l, float* out_r, size_t size)
{
    ConsumeTargets();

    waveshape_morph_ = BipolarNorm(params_.waveshape, -1.f, 1.f);
    fold_gain_       = 1.f + std::fabs(waveshape_morph_) * 2.5f;
    folder_.SetGain(fold_gain_);

    if(params_.rich)
    {
        ProcessRich(out_l, out_r, size);
        return;
    }

    const size_t n_act    = active_partials_;
    const float  morph    = waveshape_morph_;
    const bool   do_saw   = morph < -0.02f;
    const bool   do_fold  = morph > 0.02f;
    const float  saw_amt  = do_saw ? -morph : 0.f;
    const float  fold_amt = do_fold ? morph : 0.f;
    const float  sa       = slew_amp_ > 0.f ? slew_amp_ : 0.001f;
    const float  sf       = slew_freq_ > 0.f ? slew_freq_ : 0.001f;

    for(size_t n = 0; n < size; ++n)
    {
        for(size_t i = 0; i < kMaxPartials; ++i)
        {
            const float amp1 = (i < n_act) ? target_amp_[i] : 0.f;
            osc_amp_[i] += sa * (amp1 - osc_amp_[i]);
            osc_freq_[i] += sf * (target_freq_[i] - osc_freq_[i]);
            phase_inc_[i] = osc_freq_[i] * sample_rate_inv_;
        }

        // Render every oscillator that is still audible, not only the first
        // n_act: when a frame shrinks the active count (down to 0 on a silent
        // or unmatched frame), the dropped partials must fade on the amp slew
        // above. Stopping at n_act cut them off mid-wave and restarted them
        // mid-fade when the count grew again — a click both ways.
        float mix = 0.f;
        for(size_t i = 0; i < kMaxPartials; ++i)
        {
            if(osc_amp_[i] < 1e-4f)
                continue;

            phase_[i] += phase_inc_[i];
            if(phase_[i] >= 1.f)
                phase_[i] -= 1.f;

            const float sine = FastSin(phase_[i]);
            float       s    = sine;
            if(do_saw)
            {
                const float saw = 2.f * phase_[i] - 1.f;
                s               = Lerp(sine, saw, saw_amt);
            }
            else if(do_fold)
            {
                s = Lerp(sine, folder_.Process(sine), fold_amt);
            }
            mix += s * osc_amp_[i];
        }

        mix      = std::tanh(mix);
        out_l[n] = mix;
        out_r[n] = mix;
    }
}

namespace
{
constexpr float kRichSineLevel = 0.6954f; // see ProcessRich

// The wavefolder's curve (gain already applied) and its integral. Taking the
// slope of the integral between two samples band-limits the folding. Valid
// for |x| <= 3; the sine times the largest gain (3.5) stays below 2.5.
inline float FoldCurve(float x)
{
    return x > 1.f ? 2.f - x : (x < -1.f ? -2.f - x : x);
}
inline float FoldIntegral(float x)
{
    const float a = std::fabs(x);
    return a < 1.f ? 0.5f * (a * a - 1.f) : 2.f * a - 0.5f * a * a - 1.5f;
}
} // namespace

void SpectraEngine::RenderClean(float& phase,
                                float& fold_x,
                                Voice  v,
                                float* out_l,
                                float* out_r,
                                size_t size)
{
    const float morph    = waveshape_morph_;
    const bool  do_saw   = morph < -0.02f;
    const bool  do_fold  = morph > 0.02f;
    const bool  clean    = params_.clean;
    const float saw_amt  = do_saw ? -morph : 0.f;
    const float fold_amt = do_fold ? morph : 0.f;
    const float sa       = v.sa;
    const float sf       = slew_freq_ > 0.f ? slew_freq_ : 0.001f;
    const float inc      = v.ratio * sample_rate_inv_;
    float       ph       = phase;
    float       fx       = fold_x;

    for(size_t n = 0; n < size; ++n)
    {
        v.amp += sa * (v.amp1 - v.amp);
        v.freq += sf * (v.freq1 - v.freq);
        const float dt = v.freq * inc;
        ph += dt;
        if(ph >= 1.f)
            ph -= 1.f;

        const float x  = ph < 0.5f ? 4.f * ph - 1.f : 3.f - 4.f * ph;
        const float x2 = x * x;
        const float sine
            = kRichSineLevel * x * (1.5706268f + x2 * (-0.6432292f + x2 * 0.0727102f));
        float s = sine;
        if(do_saw)
        {
            float saw = 2.f * ph - 1.f;
            if(clean) // PolyBLEP
            {
                if(ph < dt)
                {
                    const float t = ph / dt;
                    saw -= t + t - t * t - 1.f;
                }
                else if(ph > 1.f - dt)
                {
                    const float t = (ph - 1.f) / dt;
                    saw -= t * t + t + t + 1.f;
                }
            }
            s = Lerp(sine, saw, saw_amt);
        }
        else if(do_fold)
        {
            float f;
            if(clean)
            {
                const float in = sine * fold_gain_;
                const float d  = in - fx;
                f              = std::fabs(d) > 2e-3f
                                     ? (FoldIntegral(in) - FoldIntegral(fx)) / d
                                     : FoldCurve(0.5f * (in + fx));
                fx             = in;
            }
            else
                f = folder_.Process(sine);
            s = Lerp(sine, f, fold_amt);
        }
        s *= v.amp * v.level;
        out_l[n] += s * v.gl;
        out_r[n] += s * v.gr;
    }
    phase  = ph;
    fold_x = fx;
}

void SpectraEngine::AddBreath(float* out_l, float* out_r, size_t size)
{
    const bool on   = params_.breath > 0.f;
    bool       loud = false;
    for(size_t b = 0; b < kBreathBands; ++b)
    {
        if(!on)
            breath_target_[b] = 0.f;
        loud = loud || breath_target_[b] > 1e-5f || breath_gain_[b] > 1e-5f;
    }
    if(!loud)
        return;

    const float w    = 0.8f * width_smooth_;
    const float norm = 1.f / std::sqrt(1.f + w * w);
    const float cl   = std::sqrt(1.f - 0.9f * center_smooth_ * width_smooth_);
    const float cr   = std::sqrt(1.f + 0.9f * center_smooth_ * width_smooth_);
    float       k    = static_cast<float>(size) * sample_rate_inv_ * 40.f; // 25 ms
    if(k > 1.f)
        k = 1.f;
    float step[kBreathBands];
    for(size_t b = 0; b < kBreathBands; ++b)
        step[b] = k * (breath_target_[b] - breath_gain_[b]) / static_cast<float>(size);

    uint32_t r = breath_rng_;
    for(size_t n = 0; n < size; ++n)
    {
        r ^= r << 13;
        r ^= r >> 17;
        r ^= r << 5;
        const float mid  = static_cast<float>(static_cast<int32_t>(r)) * (1.f / 2147483648.f);
        const float side = w * static_cast<float>(static_cast<int32_t>(r * 0x9E3779B1u)) * (1.f / 2147483648.f);
        const float nl   = (mid + side) * norm;
        const float nr   = (mid - side) * norm;
        float       l = 0.f, q = 0.f;
        for(size_t b = 0; b < kBreathBands; ++b)
        {
            breath_gain_[b] += step[b];
            l += breath_bp_[0][b].Process(nl) * breath_gain_[b];
            q += breath_bp_[1][b].Process(nr) * breath_gain_[b];
        }
        out_l[n] += l * cl;
        out_r[n] += q * cr;
    }
    breath_rng_ = r;
}

void SpectraEngine::AddMeteors(float* out_l, float* out_r, size_t size)
{
    const float amount = Clampf(params_.meteors, 0.f, 1.f);
    const float dt     = static_cast<float>(size) * sample_rate_inv_;
    auto        rnd    = [this]() -> float {
        meteor_rng_ ^= meteor_rng_ << 13;
        meteor_rng_ ^= meteor_rng_ >> 17;
        meteor_rng_ ^= meteor_rng_ << 5;
        return static_cast<float>(meteor_rng_ >> 8) * (1.f / 16777216.f);
    };

    if(amount > 0.f)
        meteor_wait_ -= dt;
    if(amount > 0.f && meteor_wait_ <= 0.f)
    {
        // 0.2 … 3 per second, never in step.
        meteor_wait_ = (0.4f + 1.2f * rnd()) / (0.2f + 2.8f * amount * amount);

        size_t slot = 0;
        while(slot < kMeteors && meteor_[slot].life > 0.f)
            ++slot;
        // Any partial that is clearly heard may send one.
        float  power = 0.f, top = 0.f;
        size_t n = 0;
        size_t pick[kMaxPartials];
        for(size_t i = 0; i < kMaxPartials; ++i)
        {
            power += osc_amp_[i] * osc_amp_[i];
            if(osc_amp_[i] > top)
                top = osc_amp_[i];
        }
        for(size_t i = 0; i < kMaxPartials; ++i)
            if(osc_amp_[i] > 0.05f * top && osc_freq_[i] > 60.f && osc_freq_[i] < 3600.f)
                pick[n++] = i;
        if(slot < kMeteors && n > 0 && power > 1e-6f)
        {
            size_t k = static_cast<size_t>(rnd() * static_cast<float>(n));
            k        = k < n ? k : n - 1;
            float f  = osc_freq_[pick[k]];
            // Octaves of it, so a meteor always belongs to the harmony.
            const float floor_hz = rnd() < 0.5f ? 900.f : 1800.f;
            while(f < floor_hz)
                f *= 2.f;
            // Per Trail runs several engines: what each one plays stirs the
            // dice, so they do not fire together.
            meteor_rng_ ^= static_cast<uint32_t>(f * 977.f) | 1u;
            if(meteor_rng_ == 0)
                meteor_rng_ = 1;

            Meteor& m = meteor_[slot];
            m.freq    = f;
            m.phase   = 0.25f; // starts at zero crossing of the triangle
            m.age     = 0.f;
            m.life    = 0.9f + 1.6f * rnd();
            m.level   = std::sqrt(power) * (0.13f + 0.13f * amount) * (0.5f + 0.5f * rnd())
                        * std::sqrt(900.f / f);
            m.from    = (rnd() < 0.5f ? -1.f : 1.f) * (0.6f + 0.4f * rnd());
            m.gl = m.gr = 0.f;
        }
    }

    for(Meteor& m : meteor_)
    {
        if(m.life <= 0.f)
            continue;
        m.age += dt;
        const float u   = m.age < m.life ? m.age / m.life : 1.f;
        const float a   = m.age < 0.05f ? m.age * 20.f : 1.f;
        const float v   = 1.f - u;
        const float env = m.level * a * a * (3.f - 2.f * a) * v * v * v; // glows out
        const float x   = Clampf((m.from * (1.f - 2.f * u) + 0.3f * center_smooth_) * width_smooth_,
                                 -0.985f, 0.985f);
        const float gl  = env * std::sqrt(1.f - x);
        const float gr  = env * std::sqrt(1.f + x);
        const float sl  = (gl - m.gl) / static_cast<float>(size);
        const float sr  = (gr - m.gr) / static_cast<float>(size);
        // Falls by about 20 cents on its way.
        const float inc  = m.freq * (1.f - 0.012f * u) * sample_rate_inv_;
        const float tail = 0.3f * v; // octave above, fades first
        float       ph   = m.phase;
        for(size_t n = 0; n < size; ++n)
        {
            ph += inc;
            if(ph >= 1.f)
                ph -= 1.f;
            float p2 = 2.f * ph;
            if(p2 >= 1.f)
                p2 -= 1.f;
            const float x1 = ph < 0.5f ? 4.f * ph - 1.f : 3.f - 4.f * ph;
            const float x2 = p2 < 0.5f ? 4.f * p2 - 1.f : 3.f - 4.f * p2;
            const float s1 = x1 * (1.5706268f + x1 * x1 * (-0.6432292f + x1 * x1 * 0.0727102f));
            const float s2 = x2 * (1.5706268f + x2 * x2 * (-0.6432292f + x2 * x2 * 0.0727102f));
            const float s  = s1 + tail * s2;
            m.gl += sl;
            m.gr += sr;
            out_l[n] += s * m.gl;
            out_r[n] += s * m.gr;
        }
        m.phase = ph;
        if(u >= 1.f)
            m.life = 0.f;
    }
}

void SpectraEngine::ProcessRich(float* out_l, float* out_r, size_t size)
{
    // Side of each slot: golden-ratio sequence, so any few neighbours are
    // spread evenly between left and right, none of them dead centre.
    static constexpr float kSide[kMaxPartials] = {
        0.503f, -0.693f, 0.810f, -0.386f, -0.883f, 0.620f, -0.576f, 0.927f,
        0.431f, -0.765f, 0.738f, -0.459f, -0.955f, 0.548f, -0.648f, 0.855f,
        0.358f, -0.838f, 0.665f, -0.531f, 0.972f, 0.475f, -0.721f, 0.782f,
        -0.414f, -0.910f, 0.593f, -0.603f, 0.900f, 0.403f, -0.793f, 0.710f};
    // Level of classic's sine approximation (its fundamental), so the switch
    // changes the colour and not the loudness.
    constexpr float kSineLevel = kRichSineLevel;

    const float morph    = waveshape_morph_;
    const bool  do_saw   = morph < -0.02f;
    const bool  do_fold  = morph > 0.02f;
    const float saw_amt  = do_saw ? -morph : 0.f;
    const float fold_amt = do_fold ? morph : 0.f;
    const float sa0      = slew_amp_ > 0.f ? slew_amp_ : 0.001f;
    const float sf       = slew_freq_ > 0.f ? slew_freq_ : 0.001f;

    const float width_a = static_cast<float>(size) * sample_rate_inv_ * 20.f;
    width_smooth_ += (width_a < 1.f ? width_a : 1.f)
                     * (Clampf(params_.width, 0.f, 1.f) - width_smooth_);
    center_smooth_ += (width_a < 1.f ? width_a : 1.f)
                      * (Clampf(params_.center, -1.f, 1.f) - center_smooth_);
    const float spread = params_.spread;

    // Chorus: the second oscillator fades in over the first tenth of
    // Ensemble; both keep the level of one.
    const float ens    = Clampf(params_.ensemble, 0.f, 1.f);
    const bool  chorus = params_.chorus && ens > 0.f;
    const float second = chorus ? 0.7f * (ens < 0.1f ? ens * 10.f : 1.f) : 0.f; // 0.7: no full beat nulls
    const float pair   = 1.f / std::sqrt(1.f + second * second);

    for(size_t n = 0; n < size; ++n)
        out_l[n] = out_r[n] = 0.f;

    for(size_t i = 0; i < kMaxPartials; ++i)
    {
        const float amp1  = i < active_partials_ ? target_amp_[i] : 0.f;
        float       amp   = osc_amp_[i];
        if(amp < 1e-4f && amp1 < 1e-4f)
        {
            osc_amp_[i] = 0.f; // silent slot costs nothing
            continue;
        }
        float       freq  = osc_freq_[i];
        float       ph    = phase_[i];
        const float freq1 = target_freq_[i];
        // The amplitude slew (180 ms and up) is right for the bass. Higher
        // partials follow their decay faster, or every pluck rings on.
        const float up  = freq < 4500.f ? 1.f + freq * (1.f / 1500.f) : 4.f;
        const float dn  = freq < 4200.f ? 1.f + freq * (1.f / 600.f) : 8.f;
        const float sa  = sa0 * (amp1 > amp ? up : dn);

        // Bass stays in the middle, the width opens towards 1 kHz.
        const float open = freq > 120.f ? 1.f - 120.f / freq : 0.f;
        const float side = Clampf((kSide[i] * spread + center_smooth_) * width_smooth_ * open,
                                  -0.985f, 0.985f);
        if(chorus || params_.clean)
        {
            Voice v = {amp, amp1, freq, freq1, sa, 1.f, pair, std::sqrt(1.f - side), std::sqrt(1.f + side)};
            if(!chorus)
                RenderClean(phase_[i], fold_x_[0][i], v, out_l, out_r, size);
            else
            {
                // Beats of about 1 Hz in the bass and 5 Hz in the treble at
                // full Ensemble, a little different for every partial.
                const float d = ens * 0.014f * 300.f / (300.f + freq)
                                * (0.6f + 0.4f * std::fabs(kSide[i]));
                const float pan = 0.8f * width_smooth_ * open * second;
                const float a   = Clampf(side - pan, -0.985f, 0.985f);
                const float b   = Clampf(side + pan, -0.985f, 0.985f);
                v.ratio = 1.f + d;
                v.gl    = std::sqrt(1.f - a);
                v.gr    = std::sqrt(1.f + a);
                RenderClean(phase_[i], fold_x_[0][i], v, out_l, out_r, size);
                v.ratio = 1.f - d;
                v.level = pair * second;
                v.gl    = std::sqrt(1.f - b);
                v.gr    = std::sqrt(1.f + b);
                RenderClean(phase2_[i], fold_x_[1][i], v, out_l, out_r, size);
            }
            for(size_t n = 0; n < size; ++n)
            {
                amp += sa * (amp1 - amp);
                freq += sf * (freq1 - freq);
            }
            osc_amp_[i]   = amp;
            osc_freq_[i]  = freq;
            phase_inc_[i] = freq * sample_rate_inv_;
            continue;
        }
        const float gl   = std::sqrt(1.f - side);
        const float gr   = std::sqrt(1.f + side);

        for(size_t n = 0; n < size; ++n)
        {
            amp += sa * (amp1 - amp);
            freq += sf * (freq1 - freq);
            ph += freq * sample_rate_inv_;
            if(ph >= 1.f)
                ph -= 1.f;

            // sin(π/2·x) on a triangle, 5th order: smooth at the peaks,
            // harmonics below −85 dB (classic: 4 % distortion).
            const float x  = ph < 0.5f ? 4.f * ph - 1.f : 3.f - 4.f * ph;
            const float x2 = x * x;
            const float sine
                = kSineLevel * x * (1.5706268f + x2 * (-0.6432292f + x2 * 0.0727102f));
            float s = sine;
            if(do_saw)
                s = Lerp(sine, 2.f * ph - 1.f, saw_amt);
            else if(do_fold)
                s = Lerp(sine, folder_.Process(sine), fold_amt);
            s *= amp;
            out_l[n] += s * gl;
            out_r[n] += s * gr;
        }

        osc_amp_[i]   = amp;
        osc_freq_[i]  = freq;
        phase_inc_[i] = freq * sample_rate_inv_;
        phase_[i]     = ph;
    }

    AddBreath(out_l, out_r, size);

    for(size_t n = 0; n < size; ++n)
    {
        out_l[n] = std::tanh(out_l[n]);
        out_r[n] = std::tanh(out_r[n]);
    }

    // Behind the saturation: in front of it every meteor hissed against the
    // chord (intermodulation).
    AddMeteors(out_l, out_r, size);
}

} // namespace perseids
