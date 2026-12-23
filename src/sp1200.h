/* 12-bit colour for one pad, plus the old record-speed trick.
 * Every sample is soft-clipped first, the way a hot input stage was driven.
 * 33: a 4-pole ladder low-pass (the SSM2044 kind of rolloff, a little peaking,
 * not a sweep), then sample-and-hold at 22.4 kHz and a 12-bit step.
 * 45 > 33 and 78 > 33: no filter in front, so the highs fold back, then the hold
 * plays it at the original pitch and length. Darker and crunchier, same notes.
 * Not an E-mu product.
 * One instance per voice, reset when the pad retriggers, so an exported WAV matches. */
#pragma once
#include <math.h>
#include <stdint.h>
#include <string.h>

struct Sp1200 {
    float z[2][4];
    float hold[2];
    double phase;
    float G, G2, G3, k, norm, makeup;
    float step;          /* hold clock, as a fraction of 44.1 kHz */
    int speed = 0;       /* 0 = 33, 1 = 45 > 33, 2 = 78 > 33 */

    Sp1200() { reset(); }

    /* Cheap tanh. Unity slope at 0, flattens by ±3. */
    static float soft(float x) {
        if (x > 3.f) x = 3.f;
        if (x < -3.f) x = -3.f;
        float x2 = x * x;
        return x * (27.f + x2) / (27.f + 9.f * x2);
    }

    /* About +3 dB into the clip, so a loud hit squashes a little and a quiet one stays quiet.
     * A little even-order bend, the way an unbalanced analog input does. */
    static float drive(float x) {
        float n = x * (1.f / 32768.f);
        const float d = 1.25f;
        float y = soft(n * d) / soft(d);
        y += 0.015f * n * fabsf(n);
        if (y > 1.2f) y = 1.2f;
        if (y < -1.2f) y = -1.2f;
        return y * 32767.f;
    }

    void coeffs_33() {
        const float fc = 11200.f, fs = 44100.f;
        float g = tanf(3.14159265358979323846f * fc / fs);
        G = g / (1.f + g);
        G2 = G * G;
        G3 = G2 * G;
        float G4 = G2 * G2;
        k = 0.45f;                        /* a small bump around 7 kHz, then a steep drop */
        norm = 1.f / (1.f + k * G4);
        makeup = 1.f + 1.96f * k;         /* the feedback pulls the bass down; put it back */
    }

    /* Zero-delay 4-pole ladder. DC stays near unity; the top falls at 24 dB/octave. */
    float ladder(int c, float x) {
        float *s = z[c];
        float S = G3 * s[0] + G2 * s[1] + G * s[2] + s[3];
        float u = (x - k * S) * norm;
        for (int i = 0; i < 4; i++) {
            float v = (u - s[i]) * G;
            float lp = v + s[i];
            s[i] = lp + v;
            if (s[i] > -1.0e-12f && s[i] < 1.0e-12f) s[i] = 0;
            u = lp;
        }
        if (u > 40000.f || u < -40000.f) {
            s[0] = s[1] = s[2] = s[3] = 0;
            u = 0;
        }
        return u * makeup;
    }

    void set_speed(int m) {
        if (m < 0) m = 0;
        if (m > 2) m = 2;
        if (m == speed && step > 0) return;
        speed = m;
        /* 45/33⅓ = 1.35, 78/33⅓ = 2.34. The base rate is 22.4 kHz. */
        static const double div[3] = {1.0, 1.35, 2.34};
        step = (float)((22400.0 / div[m]) / 44100.0);
        if (m == 0) coeffs_33();
    }

    void reset() {
        memset(z, 0, sizeof z);
        hold[0] = hold[1] = 0;
        phase = 1.0;
        int keep = speed;
        speed = -1;
        set_speed(keep < 0 ? 0 : keep);
    }

    static float q12(float x) {
        if (x > 32767.0f) x = 32767.0f;
        if (x < -32768.0f) x = -32768.0f;
        int v = (int)lrintf(x);
        int q = v >= 0 ? (v + 8) & ~15 : -(((-v) + 8) & ~15);
        if (q > 32752) q = 32752;
        if (q < -32768) q = -32768;
        return (float)q;
    }

    void process(float &l, float &r) {
        float y[2] = {drive(l), drive(r)};
        if (speed == 0) {
            y[0] = ladder(0, y[0]);
            y[1] = ladder(1, y[1]);
        }
        phase += step;
        if (phase >= 1.0) {
            phase -= 1.0;
            if (phase >= 1.0) phase = 0;
            hold[0] = q12(y[0]);
            hold[1] = q12(y[1]);
        }
        l = hold[0];
        r = hold[1];
    }
};
