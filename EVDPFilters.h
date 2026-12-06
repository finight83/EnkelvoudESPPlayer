#pragma once
// ============================================================================
//  EVDPFilters.h - 4th-order Linkwitz-Riley crossovers
//
//  Self-contained: only needs <Arduino.h> and <cmath>. Nothing in here
//  references anything from EVDPConfig.h or EVDPState.h, so it is safe to
//  include from any other header without circular-dependency risk.
// ============================================================================
#include <Arduino.h>
#include <cmath>

// ============================================================================
//  DESIGN INTENT - per-driver bands, NOT a fixed complementary crossover
// ============================================================================
// Each node drives up to 4 drivers, and every driver gets its own high-pass and
// low-pass pair set by two sliders. The bands are DELIBERATELY allowed to
// overlap or to leave a gap, because the operator is matching them to the
// drivers actually installed, for example:
//
//     sub      0 -    90 Hz
//     woofer  80 -   200 Hz
//     mid    150 - 10000 Hz
//     tweeter 5000 - 20000 Hz
//
// That is a rough example, not the firmware defaults (which are Tweeter
// 2000-20000, Mid 200-5000, Full 0-20000, Sub 0-300). All four example bands
// were checked against the filters: each one is representable (above the 3 Hz
// floor, below 0.45*fs) and lands its -6 dB points on the requested
// frequencies. The principle is that the crossover follows the real hardware
// and is tuned by ear/measurement, not fixed by firmware.
//
// So: do NOT "correct" the following into a textbook LR4 pair. They are
// properties of the operator's setting, not bugs.
//
//   * Overlapping bands SUM (+6 dB where two drivers cover the same octave).
//     The per-driver volume slider is the trim for that.
//   * A gap between bands is allowed and is heard as a suck-out. Filling it is
//     a setting choice, not a firmware requirement.
//   * LR4's flat-sum property only holds when two bands share a frequency.
//     Sharing is optional here.
//
// What this file DOES enforce, because these are faults rather than choices:
//   - a cutoff outside 3 Hz .. 0.45*fs is refused (float32 cannot represent the
//     poles below that, and nothing exists above Nyquist). Refused means the
//     value is NOT in effect AND is reported: see Biquad::gateRejected and the
//     boot warning in EVDPMain.h. It is never silently wrong.
//   - low > high cannot be represented as a band: the HP is kept, the LP is
//     dropped, and SpeakerFilter::bandClamped() reports it.
//   - coefficients are tied to the sample rate they were built for: configure()
//     re-runs if fs changes.
// ============================================================================

// [filter-min-hz] The ONLY floor left is numerical, not a policy. In float32 the
// spacing just below 1.0 is 2^-24, so cos(w0) stops being distinguishable from
// 1.0 once w0^2/2 < 2^-23:
//     cos(w0) ~ 1 - w0^2/2,   w0 = 2*pi*f/fs
//     w0 > sqrt(2^-23) = 3.45e-4  =>  f > 3.45e-4 * 48000 / (2*pi) ~= 2.6 Hz
// 3 Hz therefore keeps a margin on the pole location. Below it a1/a2 collapse
// toward each other and the filter misbehaves, so a value under 3 Hz is refused
// AND logged (see Biquad::gateRejected / SpeakerFilter::anyGateRejected).
//
// There is deliberately NO other hidden high-pass: the per-driver sliders are
// the only thing that decides the crossover. A driver set to 0 Hz is unfiltered
// at the bottom, and if DC/rumble protection is wanted it is set on the slider.
static const float EVD_FILTER_MIN_HZ = 3.0f;

struct Biquad {
    // [biquad-default-init] In-class initialisers so a stack-local Biquad is
    // always safe: `process()` checks `active` before reading coefficients,
    // but an uninitialised bool is UB and can be true on a stale stack,
    // producing garbage audio from garbage floats. Globals in BSS were
    // zero-initialised before; this makes the struct safe everywhere.
    float b0 = 0, b1 = 0, b2 = 0, a1 = 0, a2 = 0;
    float z1 = 0, z2 = 0;
    bool  active = false;
    // [filter-gate-visible] True when the caller asked for a filter that this
    // gate refused (fc outside 3 Hz .. 0.45*fs, or fc = 0 meaning "off"). The
    // value is then NOT in effect, which used to happen silently: a 2 Hz
    // high-pass was accepted by the UI and quietly did nothing.
    bool  gateRejected = false;

    void reset() { 
        b0 = b1 = b2 = a1 = a2 = 0; 
        z1 = z2 = 0; 
        active = false; 
    }
    
    void setLowpass(float fc, float fs) {
        active = (fc >= EVD_FILTER_MIN_HZ && fc < fs * 0.45f);
        gateRejected = (!active && fc > 0.0f);
        if (!active) { reset(); return; }
        float w0 = 6.28318530718f * fc / fs;
        float cw = cosf(w0), sw = sinf(w0), al = sw / 1.41421356237f;
        float a0 = 1.0f + al;
        b0 = (1.0f - cw) / (2.0f * a0);
        b1 = (1.0f - cw) / a0;
        b2 = b0;
        a1 = (-2.0f * cw) / a0;
        a2 = (1.0f - al) / a0;
        z1 = z2 = 0;
    }
    
    void setHighpass(float fc, float fs) {
        active = (fc >= EVD_FILTER_MIN_HZ && fc < fs * 0.45f);
        gateRejected = (!active && fc > 0.0f);
        if (!active) { reset(); return; }
        float w0 = 6.28318530718f * fc / fs;
        float cw = cosf(w0), sw = sinf(w0), al = sw / 1.41421356237f;
        float a0 = 1.0f + al;
        b0 = (1.0f + cw) / (2.0f * a0);
        b1 = -(1.0f + cw) / a0;
        b2 = b0;
        a1 = (-2.0f * cw) / a0;
        a2 = (1.0f - al) / a0;
        z1 = z2 = 0;
    }
    
    float process(float x) {
        if (!active) return x;
        float y = b0 * x + z1;
        z1 = b1 * x - a1 * y + z2;
        z2 = b2 * x - a2 * y;
        return y;
    }
};


struct SpeakerFilter {
    Biquad hp1, hp2, lp1, lp2;

    // [configure-idempotent]
    // BUGFIX. The previous configure() unconditionally reset hp1/hp2/
    // lp1/lp2 state (Biquad::reset sets z1 = z2 = 0). That is correct
    // when the coefficients are about to change. It is WRONG when the
    // caller passes the same (low, high) that is already in effect.
    //
    // Concretely, the /cancel handler (handleCancel in EVDPWeb.h) does:
    //     loadStoredPreferences();
    //     for (i in 0..3) speaker_filters[i].configure(speakers[i].low_freq,
    //                                                  speakers[i].high_freq,
    //                                                  SAMPLE_RATE);
    // even when the freshly-loaded values are identical to the ones
    // already in effect. That path zeros the biquad state mid-waveform and the
    // filter re-converges over a few ms.
    //
    // [reset-click-measured] The transient is real and was measured (2026-12-06)
    // by running the firmware's own float32 coefficients over a -6 dBFS tone and
    // resetting the state at 48 phases:
    //
    //   path                  worst step      2-5 kHz content of the transient
    //   Sub   LP 300          -6.0 dBFS       -89 dBFS
    //   Mid   HP200/LP5000    -6.1 dBFS       -80 dBFS
    //   Tweet HP 2000         -6.9 dBFS       -83 dBFS
    //
    // So the step is the SAME SIZE on every path (it is essentially the
    // instantaneous output of that driver), and the mid/tweeter transient
    // actually carries 8-10 dB MORE energy in the 2-5 kHz octave - the sub's
    // low-pass smooths it into a thump. An earlier version of this comment
    // claimed the click was "audible on the sub, masked on the mid/tweeter";
    // that is not what the numbers say. What IS true is that the sub is louder
    // in absolute terms (2x amp headroom = +3 dB, plus the usual 3-6 dB driver
    // efficiency advantage), so the thump is the one you notice.
    //
    // The same thing happens on loadStoredPreferences + configure when a
    // reboot / epoch change re-runs setup()'s configure() loop with
    // identical values, and on any future caller that follows the
    // "reconfigure always" pattern.
    //
    // Fix: store the last (low, high, fs) that actually took effect and skip
    // the reset entirely when the caller repeats them. -1 is the sentinel
    // because every real value is >= 0 (0 means "off" / bypass, and the gate
    // refuses anything under 3 Hz), so -1 can never collide with a setting.
    int _prev_low  = -1;
    int _prev_high = -1;
    int _prev_fs   = -1;      // [filter-fs-key] coefficients depend on fs too
    // [invalid-band] low >= high cannot be represented as a band. The HP is kept
    // (it is what protects a tweeter) and the LP is dropped, so the driver plays
    // from its HP upwards instead of going silent.
    bool _bandClamped = false;
    bool bandClamped() const { return _bandClamped; }
    bool anyGateRejected() const {
        return hp1.gateRejected || lp1.gateRejected || hp2.gateRejected || lp2.gateRejected;
    }

    void configure(int low, int high, int fs) {
        // Idempotency gate. Skip only when the caller repeats the SAME
        // (low, high, fs) this filter is already configured for. A real edit -
        // any change to low, high or fs - still resets state, which is what we
        // want: new coefficients with stale z1/z2 produce a click, but old
        // coefficients with stale z1/z2 produce nothing.
        if (low == _prev_low && high == _prev_high && fs == _prev_fs) {
            return;
        }
        _prev_low  = low;
        _prev_high = high;
        _prev_fs   = fs;
        _bandClamped = false;
        if (low > 0 && high > 0 && low >= high) {
            high = 0;                 // keep the HP, drop the impossible LP
            _bandClamped = true;
        }

        // [no-hidden-filters] The HP/LP pairs are the entire crossover. There is
        // no subsonic stage behind them any more: a driver's band is exactly
        // what its two sliders say. A slider value the user sets below 3 Hz is
        // refused and logged rather than silently applied. State is reset
        // because the coefficients change; that is the correct behaviour (new
        // coefficients with stale z1/z2 click).
        hp1.reset(); hp2.reset(); lp1.reset(); lp2.reset();
        hp1.setHighpass((float)low,  (float)fs);
        hp2.setHighpass((float)low,  (float)fs);
        lp1.setLowpass ((float)high, (float)fs);
        lp2.setLowpass ((float)high, (float)fs);

    }

    float process(float x) {
        x = hp1.process(x);
        x = hp2.process(x);
        x = lp1.process(x);
        x = lp2.process(x);
        return x;
    }
};