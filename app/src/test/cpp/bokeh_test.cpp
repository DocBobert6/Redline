// B31 simulated depth of field, host tests: the PLAN 19.5 blur table (model and rendered discs), kernel shape
// (circular wide open, 9 blades stopped down, cat's-eye widths toward the corners), longitudinal CA only at 70 mm f/2.8,
// a synthetic scene (sharp subject edge without halo, background blurred, highlights brighter than a gamma-space blur,
// HDR continuation), no light halo at a blurred near subject's edge (B40), guided-filter edge alignment, gating, RGBA vs float, band/thread independence, and timings.
#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdint>
#include <cstdlib>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "bokeh.h"

namespace {

int failures = 0;

void check(bool ok, const std::string& what) {
    if (!ok) {
        ++failures;
        std::printf("FAIL %s\n", what.c_str());
    }
}

// The 19.5 table: background-at-infinity disc, % of frame width at f/2.8.
const int kFocals[4] = {24, 35, 50, 70};
const double kDist[3] = {1, 2, 4};
const double kTable[4][3] = {{0.59, 0.29, 0.14}, {1.26, 0.62, 0.31}, {2.61, 1.27, 0.63}, {5.23, 2.52, 1.24}};

// sRGB-like curve with a shoulder to 1 at 2^hi (the native table layout).
std::vector<float> toneTable(int n, float lo, float hi) {
    std::vector<float> t(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) {
        const double e = lo + (hi - lo) * i / (n - 1);
        const double x = std::exp2(e - hi);
        double y = x <= 0.0031308 ? 12.92 * x : 1.055 * std::pow(x, 1 / 2.4) - 0.055;
        t[static_cast<std::size_t>(i)] = static_cast<float>(std::min(1.0, y * 1.02));
    }
    t.back() = 1.0f;
    return t;
}

// Identity in the encoded domain (C(x) = x / 2^hi): the "gamma-space" blur reference and a linear readout.
std::vector<float> identityTable(int n, float lo, float hi) {
    std::vector<float> t(static_cast<std::size_t>(n));
    for (int i = 0; i < n; ++i) t[static_cast<std::size_t>(i)] = static_cast<float>(std::exp2(lo + (hi - lo) * i / (n - 1) - hi));
    return t;
}

redline::BokehTone tone(const std::vector<float>& t, float lo, float hi) {
    redline::BokehTone o;
    o.curve = t.data();
    o.curvePoints = static_cast<int>(t.size());
    o.curveLo = lo;
    o.curveHi = hi;
    return o;
}

// Equivalent disc diameter of a blurred point (channel c of a w x h float RGB image, point at (px, py)): a uniform
// disc of diameter D has E[r^2] = D^2 / 8, so D = sqrt(8 E[r^2]) with E the intensity-weighted mean.
double rmsDiameter(const std::vector<float>& img, int w, int h, int px, int py, int c) {
    double s = 0, s2 = 0;
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const double v = img[(static_cast<std::size_t>(y) * w + x) * 3 + c];
            if (v <= 0) continue;
            const double r2 = (x - px) * static_cast<double>(x - px) + (y - py) * static_cast<double>(y - py);
            s += v;
            s2 += v * r2;
        }
    return std::sqrt(8.0 * s2 / s);
}

// Disc diameter (px) of a point at infinity, per channel average, at the frame centre.
double renderedDisc(int focal, double n, double s, int w, double* chans = nullptr) {
    const int h = 360;
    const float lo = -14, hi = 0;
    const std::vector<float> idt = identityTable(256, lo, hi);
    const redline::BokehTone t = tone(idt, lo, hi);
    std::vector<float> img(static_cast<std::size_t>(w) * h * 3, 0.0f);
    const int px = w / 2, py = h / 2;
    for (int c = 0; c < 3; ++c) img[(static_cast<std::size_t>(py) * w + px) * 3 + c] = 1.0f;
    const int dw = 120, dh = 9;
    std::vector<float> depth(static_cast<std::size_t>(dw) * dh, 0.0f);
    for (int y = 1; y < 8; ++y)
        for (int x = 6; x < 18; ++x) depth[static_cast<std::size_t>(y) * dw + x] = 1.0f;  // the subject at s
    redline::BokehDepth d;
    d.depth = depth.data();
    d.width = dw;
    d.height = dh;
    d.confidence = 0.9f;
    redline::BokehParams p;
    p.focalMm = static_cast<float>(focal);
    p.aperture = static_cast<float>(n);
    p.focusM = static_cast<float>(s);
    p.focusX = 11.5f / dw;
    p.focusY = 4.5f / dh;
    p.phoneN = 1e6f;
    p.threads = 2;
    redline::BokehStats st;
    const std::string err = redline::bokehRenderFloat(img.data(), w, h, static_cast<std::size_t>(w) * 3, t, d, p, st);
    if (!err.empty() || !st.applied) return -1;
    double sum = 0;
    for (int c = 0; c < 3; ++c) {
        const double f = rmsDiameter(img, w, h, px, py, c);
        if (chans != nullptr) chans[c] = f;
        sum += f;
    }
    return sum / 3.0;
}

void testTable() {
    double worst = 0;
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 3; ++j) {
            const double got = redline::bokehCocMm(kFocals[i], 2.8, kDist[j], 0) / 36.0 * 100.0;
            const double err = std::fabs(got - kTable[i][j]) / kTable[i][j];
            worst = std::max(worst, err);
            check(err < 0.10, "model table " + std::to_string(kFocals[i]) + "mm s=" + std::to_string(kDist[j]));
            const double r4 = redline::bokehCocMm(kFocals[i], 4.0, kDist[j], 0) / redline::bokehCocMm(kFocals[i], 2.8, kDist[j], 0);
            check(std::fabs(r4 - 0.7) < 0.01, "model f/4 ~0.7x");
        }
    }
    std::printf("model vs PLAN 19.5 table: worst error %.2f %%\n", worst * 100);
    // an object at 2s behind focus has half the infinity disc (|d - s| / d)
    check(std::fabs(redline::bokehCocMm(50, 2.8, 2, 4) / redline::bokehCocMm(50, 2.8, 2, 0) - 0.5) < 1e-9, "model finite distance");
    check(std::fabs(redline::bokehPhoneFactor(2.8, 6.0) - std::sqrt(1 - (2.8 / 6) * (2.8 / 6))) < 1e-12, "phone factor");
    check(redline::bokehPhoneFactor(8.0, 6.0) == 0.0, "phone factor stopped down");

    // rendered discs at 6000 px wide (the 24 mm / 4 m disc is 8.6 px there)
    const int w = 6000;
    double worstR = 0;
    for (int i = 0; i < 4; ++i) {
        for (int j = 0; j < 3; ++j) {
            const double want = kTable[i][j] / 100.0 * w;
            const double got = renderedDisc(kFocals[i], 2.8, kDist[j], w);
            const double err = std::fabs(got - want) / want;
            worstR = std::max(worstR, err);
            std::printf("  rendered disc %2dmm f/2.8 s=%gm: %.1f px (table %.1f px, %+.1f %%)\n", kFocals[i], kDist[j], got, want,
                        (got / want - 1) * 100);
            check(err < 0.10, "rendered table " + std::to_string(kFocals[i]) + "mm s=" + std::to_string(kDist[j]));
        }
    }
    const double r28 = renderedDisc(50, 2.8, 1, w), r4 = renderedDisc(50, 4.0, 1, w);
    std::printf("rendered vs table: worst %.1f %%; f/4 / f/2.8 at 50 mm 1 m = %.3f\n", worstR * 100, r4 / r28);
    check(std::fabs(r4 / r28 - 0.7) < 0.07, "rendered f/4 ~0.7x");
}

struct Extent {
    double radial, tangential;
};

Extent extent(const std::vector<double>& k, int K, double ux, double uy) {
    double mx = 0;
    for (double v : k) mx = std::max(mx, v);
    double amin = 1e9, amax = -1e9, bmin = 1e9, bmax = -1e9;
    const int n = 2 * K + 1;
    for (int y = 0; y < n; ++y)
        for (int x = 0; x < n; ++x) {
            if (k[static_cast<std::size_t>(y) * n + x] <= 0.02 * mx) continue;
            const double dx = x - K, dy = y - K;
            const double a = dx * ux + dy * uy, b = -dx * uy + dy * ux;
            amin = std::min(amin, a);
            amax = std::max(amax, a);
            bmin = std::min(bmin, b);
            bmax = std::max(bmax, b);
        }
    return {amax - amin + 1, bmax - bmin + 1};
}

void testKernel() {
    const double r = 30;
    std::vector<double> k;
    int K = 0;
    redline::bokehKernelDense(r, redline::bokehBladeBeta(2.8), 0, 1, 0, k, K);
    double sum = 0;
    for (double v : k) sum += v;
    check(std::fabs(sum - 1) < 1e-6, "kernel sums to 1");
    double wmin = 1e9, wmax = 0;
    for (int i = 0; i < 12; ++i) {
        const double a = i * 3.14159265358979 / 12;
        const double e = extent(k, K, std::cos(a), std::sin(a)).radial;
        wmin = std::min(wmin, e);
        wmax = std::max(wmax, e);
    }
    std::printf("kernel f/2.8 circularity (min/max width over 12 directions): %.3f\n", wmin / wmax);
    check(wmin / wmax > 0.96, "f/2.8 near circular");
    // faint rim, flat centre, no rings: centre / rim ratio and monotone plateau
    const int n = 2 * K + 1;
    const double centre = k[static_cast<std::size_t>(K) * n + K];
    const double rim = k[static_cast<std::size_t>(K) * n + K + static_cast<int>(r * 0.9)];
    std::printf("kernel rim / centre: %.3f\n", rim / centre);
    check(rim / centre > 1.05 && rim / centre < 1.25, "faint brighter rim");
    // stopped down: the 9-blade polygon shows slightly (radius to the support edge per direction)
    auto radial = [&](const std::vector<double>& kk, int KK, double a) {
        const int nn = 2 * KK + 1;
        double mx = 0;
        for (double v : kk) mx = std::max(mx, v);
        double t = 0;
        for (; t < KK; t += 0.05) {
            const double fx = KK + t * std::cos(a), fy = KK + t * std::sin(a);
            const int x = static_cast<int>(std::floor(fx)), y = static_cast<int>(std::floor(fy));
            const double ux = fx - x, uy = fy - y;
            auto at = [&](int xx, int yy) { return kk[static_cast<std::size_t>(yy) * nn + xx]; };
            const double v = (at(x, y) * (1 - ux) + at(x + 1, y) * ux) * (1 - uy) + (at(x, y + 1) * (1 - ux) + at(x + 1, y + 1) * ux) * uy;
            if (v < 0.5 * centre) break;
        }
        (void)mx;
        return t;
    };
    double cmin = 1e9, cmax = 0;
    for (int i = 0; i < 72; ++i) {
        const double t = radial(k, K, i * 3.14159265358979 / 36);
        cmin = std::min(cmin, t);
        cmax = std::max(cmax, t);
    }
    redline::bokehKernelDense(r, redline::bokehBladeBeta(11.0), 0, 1, 0, k, K);
    double pmin = 1e9, pmax = 0;
    for (int i = 0; i < 72; ++i) {
        const double t = radial(k, K, i * 3.14159265358979 / 36);
        pmin = std::min(pmin, t);
        pmax = std::max(pmax, t);
    }
    std::printf("kernel edge radius min/max: f/2.8 %.3f, f/11 %.3f\n", cmin / cmax, pmin / pmax);
    check(cmin / cmax > 0.97, "f/2.8 edge round");
    check(pmin / pmax < cmin / cmax && pmin / pmax > 0.93, "f/11 polygon slightly visible");
    // cat's-eye at the corner (|v| = 1, diagonal)
    const double v = 1 / std::sqrt(2.0);
    struct Cell {
        int f;
        double n, lo, hi;
    } cells[] = {{24, 2.8, 0.60, 0.70}, {70, 2.8, 0.75, 0.85}, {24, 5.6, 0.97, 1.0}, {70, 5.6, 0.97, 1.0}};
    for (const Cell& c : cells) {
        double h, ux, uy;
        redline::bokehCatEye(r, c.f, c.n, v, v, h, ux, uy);
        redline::bokehKernelDense(r, redline::bokehBladeBeta(c.n), h, ux, uy, k, K);
        const Extent e = extent(k, K, ux, uy);
        const double frac = e.radial / (2 * r + 1);
        std::printf("cat's-eye %dmm f/%.1f corner: radial width %.2f of the disc, tangential %.2f\n", c.f, c.n, frac, e.tangential / (2 * r + 1));
        check(frac >= c.lo && frac <= c.hi, "cat's-eye width " + std::to_string(c.f) + " f/" + std::to_string(c.n));
    }
    double h, ux, uy;
    redline::bokehCatEye(r, 24, 4.0, v, v, h, ux, uy);
    redline::bokehKernelDense(r, redline::bokehBladeBeta(4.0), h, ux, uy, k, K);
    const double f4 = extent(k, K, ux, uy).radial / (2 * r + 1);
    check(f4 > 0.70 && f4 < 0.90, "cat's-eye f/4 between");
    redline::bokehCatEye(r, 24, 2.8, 0, 0, h, ux, uy);
    check(h == 0, "no cat's-eye at the centre");
}

// ------------------------------------------------------------------------------------------------ synthetic scene

struct Scene {
    int w = 600, h = 400;
    std::vector<float> img;  // encoded RGB
    std::vector<float> depth, mask;
    int dw = 150, dh = 100;
    int sx0, sx1, sy0, sy1;  // subject rect (full res)
};

Scene makeScene(int w, int h, bool highlights) {
    Scene s;
    s.w = w;
    s.h = h;
    s.img.assign(static_cast<std::size_t>(w) * h * 3, 0.0f);
    s.sx0 = w * 4 / 10;
    s.sx1 = w * 6 / 10;
    s.sy0 = h * 3 / 10;
    s.sy1 = h * 9 / 10;
    std::uint32_t seed = 12345;
    auto rnd = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) * (1.0f / 16777216.0f);
    };
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float* p = &s.img[(static_cast<std::size_t>(y) * w + x) * 3];
            const bool subj = x >= s.sx0 && x < s.sx1 && y >= s.sy0 && y < s.sy1;
            if (subj) {
                p[0] = 0.75f + 0.05f * rnd();
                p[1] = 0.2f;
                p[2] = 0.15f;
            } else {
                const float t = 0.5f + 0.5f * std::sin(x * 0.4f) * std::sin(y * 0.3f);
                p[0] = 0.08f;
                p[1] = 0.25f + 0.15f * t;
                p[2] = 0.35f + 0.1f * t;
            }
        }
    if (highlights) {
        for (int i = 0; i < 6; ++i) {
            const int hx = w / 12 + i * (w / 40), hy = h / 6 + (i % 2) * (h / 10);
            for (int y = hy; y < hy + 2; ++y)
                for (int x = hx; x < hx + 2; ++x)
                    for (int c = 0; c < 3; ++c) s.img[(static_cast<std::size_t>(y) * w + x) * 3 + c] = 1.0f;
        }
    }
    s.depth.assign(static_cast<std::size_t>(s.dw) * s.dh, 0.0f);
    s.mask.assign(static_cast<std::size_t>(s.dw) * s.dh, 0.0f);
    for (int y = 0; y < s.dh; ++y)
        for (int x = 0; x < s.dw; ++x) {
            const double fx = (x + 0.5) * w / s.dw, fy = (y + 0.5) * h / s.dh;
            float d = static_cast<float>(0.05 + 0.25 * std::max(0.0, (fy / h - 0.6) / 0.4));  // background + floor coming closer
            if (fx >= s.sx0 && fx < s.sx1 && fy >= s.sy0 && fy < s.sy1) {
                d = 0.8f;
                s.mask[static_cast<std::size_t>(y) * s.dw + x] = 1.0f;
            }
            s.depth[static_cast<std::size_t>(y) * s.dw + x] = d;
        }
    return s;
}

redline::BokehDepth depthOf(const Scene& s) {
    redline::BokehDepth d;
    d.depth = s.depth.data();
    d.mask = s.mask.data();
    d.width = s.dw;
    d.height = s.dh;
    d.confidence = 0.8f;
    return d;
}

redline::BokehParams portrait(const Scene& s) {
    redline::BokehParams p;
    p.focalMm = 50;
    p.aperture = 2.8f;
    p.focusM = 1.5f;
    p.focusX = 0.5f * (s.sx0 + s.sx1) / s.w;
    p.focusY = 0.5f * (s.sy0 + s.sy1) / s.h;
    p.phoneN = 6.0f;
    p.threads = 2;
    return p;
}

void testScene() {
    const float lo = -14, hi = 1;
    const std::vector<float> tt = toneTable(512, lo, hi);
    const redline::BokehTone t = tone(tt, lo, hi);
    Scene s = makeScene(600, 400, true);
    std::vector<float> out = s.img;
    const redline::BokehDepth d = depthOf(s);
    redline::BokehParams p = portrait(s);
    redline::BokehStats st;
    std::string err = redline::bokehRenderFloat(out.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 3, t, d, p, st);
    check(err.empty() && st.applied, "scene renders: " + err + st.reason);
    std::printf("scene 600x400 50mm f/2.8 1.5 m: max radius %.1f px, layers %d, on person %d, %.1f ms\n", st.maxRadius, st.layers,
                st.onPerson ? 1 : 0, st.totalMs);
    // subject interior: untouched beyond N px of its edge
    const int N = 3;
    double inner = 0;
    for (int y = s.sy0 + N; y < s.sy1 - N; ++y)
        for (int x = s.sx0 + N; x < s.sx1 - N; ++x)
            for (int c = 0; c < 3; ++c)
                inner = std::max(inner, static_cast<double>(std::fabs(out[(static_cast<std::size_t>(y) * s.w + x) * 3 + c] -
                                                                       s.img[(static_cast<std::size_t>(y) * s.w + x) * 3 + c])));
    std::printf("subject interior (>= %d px from the edge) max change: %.5f\n", N, inner);
    check(inner < 1e-3, "subject stays sharp");
    // subject edge stays sharp: the step across the left edge spans <= N px
    {
        const int y = (s.sy0 + s.sy1) / 2;
        const float in = out[(static_cast<std::size_t>(y) * s.w + s.sx0 + N) * 3];
        const float outside = out[(static_cast<std::size_t>(y) * s.w + s.sx0 - N - 1) * 3];
        check(in > 0.7f && outside < 0.2f, "edge step within N px");
    }
    // no halo: red from the subject does not bleed into the background beyond N px
    double bleed = 0;
    for (int y = s.sy0; y < s.sy1; ++y)
        for (int x = 0; x < s.w; ++x) {
            const int dx = x < s.sx0 ? s.sx0 - x : (x >= s.sx1 ? x - s.sx1 + 1 : 0);
            if (dx <= N) continue;
            bleed = std::max(bleed, static_cast<double>(out[(static_cast<std::size_t>(y) * s.w + x) * 3] - 0.08f));
        }
    std::printf("subject red bleed into the background beyond %d px: %.4f\n", N, bleed);
    check(bleed < 0.02, "no halo around the subject");
    // background blurred: texture variance well down
    auto var = [&](const std::vector<float>& im) {
        double m = 0, m2 = 0;
        int n = 0;
        for (int y = 10; y < s.sy0 - 10; ++y)
            for (int x = 10; x < s.sx0 - 30; ++x) {
                const double v = im[(static_cast<std::size_t>(y) * s.w + x) * 3 + 1];
                m += v;
                m2 += v * v;
                ++n;
            }
        m /= n;
        return m2 / n - m * m;
    };
    std::printf("background texture variance: before %.5f after %.5f\n", var(s.img), var(out));
    check(var(out) < 0.5 * var(s.img), "background blurred");

    // highlights: linear-light discs stand out more than the same blur in gamma space. Increment of the disc over the
    // same render without highlights, at 70 mm f/2.8 1 m (radius ~13 px here).
    const std::vector<float> idt = identityTable(512, lo, hi);
    const redline::BokehTone ti = tone(idt, lo, hi);
    redline::BokehParams ph = p;
    ph.focalMm = 70;
    ph.focusM = 1.0f;
    const Scene plain = makeScene(600, 400, false);
    const int hx = s.w / 12 + 1, hy = s.h / 6 + 1;
    auto discInc = [&](const redline::BokehTone& tc, const redline::BokehTone* hdrTone) {
        std::vector<float> a = s.img, b = plain.img;
        redline::bokehRenderFloat(a.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 3, hdrTone ? *hdrTone : tc, d, ph, st);
        redline::bokehRenderFloat(b.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 3, hdrTone ? *hdrTone : tc, d, ph, st);
        double inc = 0;
        for (int y = hy - 4; y <= hy + 4; ++y)
            for (int x = hx - 4; x <= hx + 4; ++x)
                inc += a[(static_cast<std::size_t>(y) * s.w + x) * 3 + 1] - b[(static_cast<std::size_t>(y) * s.w + x) * 3 + 1];
        return inc / 81;
    };
    const double incLin = discInc(t, nullptr), incGam = discInc(ti, nullptr);
    std::printf("highlight disc increment (G, encoded, radius %.1f px): linear light %.4f vs gamma space %.4f\n", st.maxRadius, incLin, incGam);
    check(incLin > 1.5 * incGam, "highlights bloom brighter in linear light");
    // HDR continuation: a gain map over the highlights makes the discs brighter still
    {
        std::vector<float> gain(static_cast<std::size_t>(150) * 100, 0.0f);
        for (int y = 0; y < 100; ++y)
            for (int x = 0; x < 150; ++x) {
                const double fy = (y + 0.5) * s.h / 100, fx = (x + 0.5) * s.w / 150;
                if (fy < s.sy0 && fx < s.sx0) gain[static_cast<std::size_t>(y) * 150 + x] = 2.0f;
            }
        redline::BokehTone th = t;
        th.slope = 0.5f;
        th.kneeEv = -1.5f;
        th.gainLog2 = gain.data();
        th.gainW = 150;
        th.gainH = 100;
        const double incHdr = discInc(t, &th);
        std::printf("highlight disc increment with the HDR gain map: %.4f\n", incHdr);
        check(incHdr > 1.2 * incLin, "HDR continuation brightens highlight discs");

        // B31 gain out: the gain map recomputed from the blurred linear result. Cells inside the sharp subject keep their
        // input value exactly; the dark blurred background (below the knee) drops to 0; the result does not depend on
        // the thread count or the band height.
        std::vector<float> gin = gain;
        const int sc0 = s.sx0 * 150 / s.w + 2, sc1 = s.sx1 * 150 / s.w - 2, sr0 = s.sy0 * 100 / s.h + 2, sr1 = s.sy1 * 100 / s.h - 2;
        for (int y = sr0; y < sr1; ++y)
            for (int x = sc0; x < sc1; ++x) gin[static_cast<std::size_t>(y) * 150 + x] = 1.25f;
        auto gainRun = [&](int threads, int band) {
            std::vector<float> a = s.img, go(gin.size(), -1.0f);
            redline::BokehTone tg = th;
            tg.gainLog2 = gin.data();
            tg.gainOut = go.data();
            redline::BokehParams pg = ph;
            pg.threads = threads;
            pg.band = band;
            redline::BokehStats sg;
            const std::string e = redline::bokehRenderFloat(a.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 3, tg, d, pg, sg);
            check(e.empty() && sg.applied, "gain-out render: " + e + sg.reason);
            return go;
        };
        const std::vector<float> g1 = gainRun(1, 64), g3 = gainRun(3, 32);
        bool finite = true, same = true;
        for (std::size_t i = 0; i < g1.size(); ++i) {
            finite = finite && std::isfinite(g1[i]) && g1[i] >= 0.0f;
            same = same && std::fabs(g1[i] - g3[i]) < 1e-5f;
        }
        check(finite, "gain out finite and >= 0");
        check(same, "gain out independent of threads and bands");
        bool kept = true;
        for (int y = sr0; y < sr1; ++y)
            for (int x = sc0; x < sc1; ++x) kept = kept && g1[static_cast<std::size_t>(y) * 150 + x] == 1.25f;
        check(kept, "gain out keeps the sharp subject's cells");
        // a dark background cell far from the highlights (they sit in the top sixth to quarter of the frame)
        const int by = (s.sy0 * 100 / s.h) - 3, bx = 3;
        std::printf("gain out: dark background cell %.3f (input %.3f), highlight cell max %.3f\n", g1[static_cast<std::size_t>(by) * 150 + bx],
                    gin[static_cast<std::size_t>(by) * 150 + bx], *std::max_element(g1.begin(), g1.end()));
        check(gin[static_cast<std::size_t>(by) * 150 + bx] > 1.0f && g1[static_cast<std::size_t>(by) * 150 + bx] == 0.0f,
              "gain out recomputed below the knee");
    }

    // RGBA path == float path within one code value
    {
        std::vector<std::uint8_t> rgba(static_cast<std::size_t>(s.w) * s.h * 4);
        std::vector<float> q(s.img.size());
        for (std::size_t i = 0; i < static_cast<std::size_t>(s.w) * s.h; ++i) {
            for (int c = 0; c < 3; ++c) {
                const std::uint8_t v = static_cast<std::uint8_t>(s.img[i * 3 + c] * 255.0f + 0.5f);
                rgba[i * 4 + c] = v;
                q[i * 3 + c] = v / 255.0f;
            }
            rgba[i * 4 + 3] = 255;
        }
        redline::bokehRenderFloat(q.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 3, t, d, p, st);
        redline::bokehRender(rgba.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 4, t, d, p, st);
        int worst = 0;
        for (std::size_t i = 0; i < static_cast<std::size_t>(s.w) * s.h; ++i)
            for (int c = 0; c < 3; ++c)
                worst = std::max(worst, std::abs(static_cast<int>(rgba[i * 4 + c]) - static_cast<int>(q[i * 3 + c] * 255.0f + 0.5f)));
        check(worst <= 1, "RGBA matches float within 1 code value (" + std::to_string(worst) + ")");
    }
    // bands and threads do not change the result
    {
        std::vector<float> a = s.img, b = s.img;
        redline::BokehParams pa = p, pb = p;
        pa.threads = 1;
        pa.band = 4096;
        pb.threads = 4;
        pb.band = 24;
        pa.aperture = pb.aperture = 2.0f;  // larger discs: level 2 and 4 in play
        redline::bokehRenderFloat(a.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 3, t, d, pa, st);
        redline::bokehRenderFloat(b.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 3, t, d, pb, st);
        double m = 0;
        for (std::size_t i = 0; i < a.size(); ++i) m = std::max(m, static_cast<double>(std::fabs(a[i] - b[i])));
        check(m < 1e-5, "band / thread independent (" + std::to_string(m) + ")");
    }
    // gating
    {
        std::vector<float> a = s.img;
        redline::BokehDepth dl = d;
        dl.confidence = 0.3f;
        err = redline::bokehRenderFloat(a.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 3, t, dl, p, st);
        check(err.empty() && !st.applied && st.reason.find("confidence") != std::string::npos && a == s.img, "low confidence: not applied");
        redline::BokehParams ps = p;
        ps.aperture = 8.0f;
        err = redline::bokehRenderFloat(a.data(), s.w, s.h, static_cast<std::size_t>(s.w) * 3, t, d, ps, st);
        check(err.empty() && !st.applied && st.reason.find("phone") != std::string::npos && a == s.img, "phone deeper: not applied");
    }
}

// Longitudinal CA: behind focus G spreads wider (green fringe), in front R/B (magenta), only at 70 mm f/2.8.
void testCa() {
    double ch[3];
    const double d70 = renderedDisc(70, 2.8, 2, 3000, ch);
    std::printf("70mm f/2.8 background disc equivalent diameter R %.1f G %.1f B %.1f (mean %.1f)\n", ch[0], ch[1], ch[2], d70);
    check(ch[1] > ch[0] * 1.04 && ch[1] > ch[2] * 1.04, "green wider behind focus at 70 f/2.8");
    renderedDisc(50, 2.8, 1, 3000, ch);
    check(std::fabs(ch[1] - ch[0]) < 0.5, "no CA at 50 mm");
    renderedDisc(70, 4.0, 1, 3000, ch);
    check(std::fabs(ch[1] - ch[0]) < 0.5, "no CA at 70 f/4");
    // in front of focus: focus on the background, a bright point at the near plane
    const int w = 3000, h = 400;
    const float lo = -14, hi = 0;
    const std::vector<float> idt = identityTable(256, lo, hi);
    const redline::BokehTone t = tone(idt, lo, hi);
    std::vector<float> img(static_cast<std::size_t>(w) * h * 3, 0.0f);
    for (int c = 0; c < 3; ++c) img[(static_cast<std::size_t>(h / 2) * w + w / 2) * 3 + c] = 1.0f;
    const int dw = 60, dh = 20;
    std::vector<float> depth(static_cast<std::size_t>(dw) * dh, 0.1f);  // near everywhere (twice the focus inverse depth)
    for (int y = 0; y < 6; ++y)
        for (int x = 0; x < 10; ++x) depth[static_cast<std::size_t>(y) * dw + x] = 0.0f;  // far corner, the focus
    redline::BokehDepth d;
    d.depth = depth.data();
    d.width = dw;
    d.height = dh;
    d.confidence = 0.9f;
    redline::BokehParams p;
    p.focalMm = 70;
    p.aperture = 2.8f;
    p.focusM = 3.0f;
    p.focusX = 1.5f / dw;
    p.focusY = 1.5f / dh;
    p.phoneN = 1e6f;
    p.threads = 2;
    redline::BokehStats st;
    redline::bokehRenderFloat(img.data(), w, h, static_cast<std::size_t>(w) * 3, t, d, p, st);
    double f[3];
    for (int c = 0; c < 3; ++c) f[c] = rmsDiameter(img, w, h, w / 2, h / 2, c);
    std::printf("70mm f/2.8 foreground disc equivalent diameter R %.1f G %.1f B %.1f\n", f[0], f[1], f[2]);
    check(f[0] > f[1] * 1.04 && f[2] > f[1] * 1.04, "magenta (R/B wider) in front of focus");
}

// Guided filter: the radius map's transition follows the image edge, not the soft low-res depth edge.
void testGuided() {
    const int w = 400, h = 200;
    std::vector<float> img(static_cast<std::size_t>(w) * h * 3);
    const int edge = 203;  // image edge (subject left, background right)
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 3; ++c) img[(static_cast<std::size_t>(y) * w + x) * 3 + c] = x < edge ? 0.8f : 0.2f;
    const int dw = 25, dh = 12;  // 16x coarser: the depth edge is a 16 px ramp, off by a few px
    std::vector<float> depth(static_cast<std::size_t>(dw) * dh);
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) depth[static_cast<std::size_t>(y) * dw + x] = (x + 0.5) * 16 < 200 ? 0.9f : 0.1f;
    redline::BokehDepth d;
    d.depth = depth.data();
    d.width = dw;
    d.height = dh;
    d.confidence = 0.9f;
    redline::BokehParams p;
    p.focalMm = 70;
    p.aperture = 2.8f;
    p.focusM = 1.0f;
    p.focusX = 0.25f;
    p.focusY = 0.5f;
    p.phoneN = 6.0f;
    p.workMax = 400;
    std::vector<float> on, off;
    int mw, mh;
    redline::BokehStats st;
    redline::bokehRadiusMap(img.data(), w, h, static_cast<std::size_t>(w) * 3, d, p, on, mw, mh, st);
    p.refine = false;
    redline::bokehRadiusMap(img.data(), w, h, static_cast<std::size_t>(w) * 3, d, p, off, mw, mh, st);
    auto span = [&](const std::vector<float>& m) {
        const float* r = m.data() + static_cast<std::size_t>(h / 2) * w;
        float mx = 0;
        for (int x = 0; x < w; ++x) mx = std::max(mx, std::fabs(r[x]));
        int a = 0, b = 0;
        for (int x = 0; x < w; ++x) {
            if (std::fabs(r[x]) < 0.1f * mx) a = x;
            if (std::fabs(r[x]) < 0.9f * mx) b = x;
        }
        return std::make_pair(a, b);  // last x below 10 % and below 90 %
    };
    const auto s1 = span(on), s0 = span(off);
    std::printf("radius 10-90 %% transition: refined x %d..%d (%d px), bilinear depth x %d..%d (%d px); image edge at %d\n", s1.first,
                s1.second, s1.second - s1.first, s0.first, s0.second, s0.second - s0.first, edge);
    check(s1.second - s1.first < s0.second - s0.first, "guided filter sharpens the transition");
    check(std::abs((s1.first + s1.second) / 2 - edge) <= std::abs((s0.first + s0.second) / 2 - edge), "transition moves toward the image edge");
    check(std::fabs(on[static_cast<std::size_t>(h / 2) * w + edge - 4]) < 0.2f * st.capRadius, "subject side stays sharp next to the edge");
}

void timing(int w, int h) {
    const float lo = -14, hi = 1;
    const std::vector<float> tt = toneTable(1024, lo, hi);
    const redline::BokehTone t = tone(tt, lo, hi);
    Scene s = makeScene(w, h, true);
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
        for (int c = 0; c < 3; ++c) rgba[i * 4 + c] = static_cast<std::uint8_t>(s.img[i * 3 + c] * 255.0f + 0.5f);
        rgba[i * 4 + 3] = 255;
    }
    s.img.clear();
    s.img.shrink_to_fit();
    const redline::BokehDepth d = depthOf(s);
    struct Case {
        int focal;
        float n, s;
    } cases[] = {{50, 2.8f, 1.5f}, {24, 2.8f, 1.0f}, {70, 2.8f, 2.0f}};
    const unsigned hw = std::thread::hardware_concurrency();
    for (const Case& c : cases) {
        for (int threads : {1, 4}) {
            if (std::getenv("BOKEH_T1") != nullptr && threads != 1) continue;
            std::vector<std::uint8_t> im = rgba;
            redline::BokehParams p = portrait(s);
            p.focalMm = static_cast<float>(c.focal);
            p.aperture = c.n;
            p.focusM = c.s;
            p.threads = threads;
            redline::BokehStats st;
            const std::string err = redline::bokehRender(im.data(), w, h, static_cast<std::size_t>(w) * 4, t, d, p, st);
            check(err.empty() && st.applied, "timing render");
            std::printf("timing %dx%d %dmm f/%.1f s=%.1fm threads %d (host cores %u): total %.0f ms (map %.0f, whole levels %.0f, bands %.0f), "
                        "fill %.0f gather %.0f composite %.0f, max radius %.0f px, %d gathers, peak %.0f MB\n",
                        w, h, c.focal, static_cast<double>(c.n), static_cast<double>(c.s), threads, hw, st.totalMs, st.mapMs, st.levelsMs,
                        st.bandsMs, st.fillMs, st.gatherMs, st.compositeMs, static_cast<double>(st.maxRadius), st.layers, st.peakBytes / 1e6);
            std::printf("  stages: guide %.0f guided filter %.0f upsample+masks %.0f invert %.0f rear %.0f lin %.0f tone %.0f gain %.0f "
                        "store %.0f excl %.0f edge %.0f (front %d, regions %d, excluded %d, edge tiles %d)\n",
                        st.guideMs, st.guidedMs, st.upsampleMs, st.invertMs, st.rearMs, st.linMs, st.toneMs, st.gainMs, st.storeMs,
                        st.exclMs, st.edgeMs, st.front ? 1 : 0, st.regions, st.excludedCells, st.edgeTiles);
            check(st.totalMs < 60000, "timing sane");
        }
    }
}


// B31.1 (device run: a saturated, stair-stepped green fringe at the subject edge at 70 mm f/2.8): a neutral grey
// subject, sharp, in front of a neutral background far behind, with the longitudinal CA on. Each colour lane is
// normalised by its own alpha, so the seam carries no chroma beyond a small threshold (uniform background: none at
// all; a neutral textured background: only the slight lane-footprint difference), and the green never dominates.
void testSeamChroma() {
    const float lo = -14, hi = 1;
    const std::vector<float> tt = toneTable(512, lo, hi);
    const redline::BokehTone t = tone(tt, lo, hi);
    const int w = 600, h = 240, dw = 60, dh = 24;
    for (int textured = 0; textured < 2; ++textured) {
        std::vector<float> img(static_cast<std::size_t>(w) * h * 3);
        const auto subjectAt = [&](double x, double y) { return x < 0.42 * w + 0.35 * (y - h / 2.0); };  // diagonal edge
        for (int y = 0; y < h; ++y)
            for (int x = 0; x < w; ++x) {
                float v = 0.6f;
                if (!subjectAt(x + 0.5, y + 0.5)) v = textured ? 0.15f + 0.12f * ((x / 7 + y / 5) % 2) : 0.2f;
                for (int c = 0; c < 3; ++c) img[(static_cast<std::size_t>(y) * w + x) * 3 + c] = v;
            }
        std::vector<float> depth(static_cast<std::size_t>(dw) * dh), mask(depth.size());
        for (int y = 0; y < dh; ++y)
            for (int x = 0; x < dw; ++x) {
                const bool s = subjectAt((x + 0.5) * w / dw, (y + 0.5) * h / dh);  // the coarse, stair-stepped depth edge
                depth[static_cast<std::size_t>(y) * dw + x] = s ? 0.85f : 0.05f;
                mask[static_cast<std::size_t>(y) * dw + x] = s ? 1.0f : 0.0f;
            }
        redline::BokehDepth d;
        d.depth = depth.data();
        d.mask = mask.data();
        d.width = dw;
        d.height = dh;
        d.confidence = 0.9f;
        redline::BokehParams p;
        p.focalMm = 70;
        p.aperture = 2.8f;
        p.focusM = 0.6f;
        p.focusX = 0.15f;
        p.focusY = 0.5f;
        p.phoneN = 20.0f;
        p.threads = 2;
        std::vector<float> out = img;
        redline::BokehStats st;
        const std::string err = redline::bokehRenderFloat(out.data(), w, h, static_cast<std::size_t>(w) * 3, t, d, p, st);
        check(err.empty() && st.applied && st.ca, "seam scene renders with CA: " + err + st.reason);
        double worst = 0, greenExcess = 0;
        for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
            const float* o = &out[i * 3];
            const double mx = std::max(o[0], std::max(o[1], o[2])), mn = std::min(o[0], std::min(o[1], o[2]));
            worst = std::max(worst, mx - mn);
            greenExcess = std::max(greenExcess, static_cast<double>(o[1]) - std::max(o[0], o[2]));
        }
        std::printf("seam chroma (70mm f/2.8, CA on, %s neutral background, max radius %.0f px): max %.4f, green excess %.4f\n",
                    textured ? "textured" : "uniform", static_cast<double>(st.maxRadius), worst, greenExcess);
        check(worst < (textured ? 0.03 : 0.005), "neutral seam chroma below threshold");
        check(greenExcess < (textured ? 0.02 : 0.005), "no green fringe at the seam");
    }
}

// B31.1 (device run: a blurred near arm/leg ended at a hard edge on the in-focus subject): a bright foreground band in
// front of a sharp background. Its blur must spread both ways across its edge (what shows through its fringe is the
// occluded background, not its own colour): the ramp is near-symmetric about the edge.
void testForegroundSpread() {
    const float lo = -14, hi = 1;
    const std::vector<float> tt = identityTable(512, lo, hi);  // encoded = linear / 2^hi: the ramp reads linearly
    const redline::BokehTone t = tone(tt, lo, hi);
    const int w = 400, h = 120, dw = 100, dh = 30, edge = 200;
    std::vector<float> img(static_cast<std::size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            for (int c = 0; c < 3; ++c) img[(static_cast<std::size_t>(y) * w + x) * 3 + c] = x >= edge ? 0.8f : 0.2f;
    std::vector<float> depth(static_cast<std::size_t>(dw) * dh);
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) depth[static_cast<std::size_t>(y) * dw + x] = x >= dw / 2 ? 0.95f : 0.5f;
    redline::BokehDepth d;
    d.depth = depth.data();
    d.width = dw;
    d.height = dh;
    d.confidence = 0.9f;
    redline::BokehParams p;
    p.focalMm = 50;
    p.aperture = 2.8f;
    p.focusM = 1.0f;
    p.focusX = 0.2f;
    p.focusY = 0.5f;
    p.phoneN = 24.0f;
    p.maxCoc = 0.08f;
    p.refine = false;
    p.threads = 2;
    std::vector<float> out = img;
    redline::BokehStats st;
    const std::string err = redline::bokehRenderFloat(out.data(), w, h, static_cast<std::size_t>(w) * 3, t, d, p, st);
    check(err.empty() && st.applied && st.front, "foreground scene renders: " + err + st.reason);
    const int y = h / 2;
    auto at = [&](int x) { return static_cast<double>(out[(static_cast<std::size_t>(y) * w + x) * 3 + 1]); };
    // distance from the edge at which the ramp reaches 10 % / 90 % of the step on each side
    int outer = 0, inner = 0;
    for (int x = edge - 1; x >= 0 && at(x) > 0.2 + 0.06; --x) outer = edge - x;
    for (int x = edge; x < w && at(x) < 0.8 - 0.06; ++x) inner = x - edge + 1;
    std::printf("foreground blur across its edge (radius %.1f px): spreads %d px over the background, %d px into itself; "
                "edge value %.3f, 3 px inside %.3f\n",
                static_cast<double>(st.maxRadius), outer, inner, at(edge), at(edge + 3));
    check(inner >= outer / 2 && inner > 3, "foreground blur spreads across its own edge (no hard edge)");
    check(at(edge + 3) < 0.75, "the occluded background shows through the foreground's fringe");
}

// B40: a dark near subject, strongly blurred, over a sharp mid-grey background (the focus plane behind it). [wall]: the
// frame beyond the grey also holds a bright wall (top and right), at least 40 px from the subject's lower-left edge.
std::vector<float> haloRender(bool wall, int focal, bool& ok) {
    const float lo = -14, hi = 1;
    const std::vector<float> tt = toneTable(256, lo, hi);
    const redline::BokehTone t = tone(tt, lo, hi);
    const int w = 360, h = 240, dw = 60, dh = 40, cx = 170, cy = 120;
    auto inSubj = [&](double x, double y) { return std::pow((x - cx) / 60.0, 2) + std::pow((y - cy) / 80.0, 2) < 1; };
    std::vector<float> img(static_cast<std::size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float v = (wall && (y < cy - 10 || x > cx + 20)) ? 1.0f : 0.5f;
            if (inSubj(x, y)) v = 0.08f;
            for (int c = 0; c < 3; ++c) img[(static_cast<std::size_t>(y) * w + x) * 3 + c] = v;
        }
    std::vector<float> depth(static_cast<std::size_t>(dw) * dh), mask(depth.size());
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            const bool s = inSubj((x + 0.5) / dw * w, (y + 0.5) / dh * h);
            depth[static_cast<std::size_t>(y) * dw + x] = s ? 1.0f : 0.2f;
            mask[static_cast<std::size_t>(y) * dw + x] = s ? 1.0f : 0.0f;
        }
    redline::BokehDepth d;
    d.depth = depth.data();
    d.mask = mask.data();
    d.width = dw;
    d.height = dh;
    d.confidence = 0.9f;
    redline::BokehParams p;
    p.focalMm = static_cast<float>(focal);
    p.aperture = 2.8f;
    p.focusM = 8.0f;
    p.focusX = 0.03f;
    p.focusY = 0.97f;
    p.phoneN = 20.0f;
    p.threads = 2;
    redline::BokehStats st;
    const std::string err = redline::bokehRenderFloat(img.data(), w, h, static_cast<std::size_t>(w) * 3, t, d, p, st);
    ok = err.empty() && st.applied && st.front;
    return img;
}

void testNoHalo() {
    const int w = 360, h = 240, cx = 170, cy = 120;
    for (int focal : {35, 50, 70}) {
        bool ok1 = false, ok2 = false;
        const std::vector<float> grey = haloRender(false, focal, ok1);
        const std::vector<float> wall = haloRender(true, focal, ok2);
        check(ok1 && ok2, "halo scenes render with a front layer at " + std::to_string(focal) + " mm");
        // two tones: nothing brighter than the brighter of the subject (0.08) and the background (0.5)
        float mx = 0;
        for (float v : grey) mx = std::max(mx, v);
        // the grey side (lower left, >= 40 px from the wall): the wall far away does not change the subject's edge there
        double diff = 0;
        for (int y = cy + 30; y < h; ++y)
            for (int x = 0; x < cx - 30; ++x)
                for (int c = 0; c < 3; ++c) {
                    const std::size_t i = (static_cast<std::size_t>(y) * w + x) * 3 + c;
                    diff = std::max(diff, std::fabs(static_cast<double>(wall[i]) - grey[i]));
                }
        std::printf("halo %d mm: two-tone max %.4f, grey-side change from a far bright wall %.4f\n", focal, static_cast<double>(mx), diff);
        check(mx <= 0.5f + 1.0f / 255.0f, "no rim brighter than both a dark blurred subject and the sharp grey behind it");
        check(diff < 0.005, "the occluded fill behind a front edge comes from the nearest background, not a far bright wall");
    }
}

// B33: the host benchmark (`bokeh_test bench [reps]`): 4000 x 2667 RGBA with the quarter-res HDR gain map in and out
// (as on the phone), 3 and 4 threads (BENCH_THREADS overrides, e.g. "1,3,4"), per-stage ms, the fastest of [reps].
// Run it on an aarch64 build (glibc) for the closest host proxy of the phone's cores.
// B33.2 (device run: a small object at 0.18 m read as a person; a hard cut-out with stair steps along its edge, block
// artifacts and a streak in the blurred counter): a tilted rounded object close up over a smoothly textured, receding
// background, with noisy coarse depth and a blocky 144 x 256-style mask. Measures the object's edge (per-row position of
// the half-way crossing: jitter about a straight line, row-to-row jumps) and the seam energy at the 32 px tile and 64 px
// band boundaries in the blurred background, for the reference pipeline (with the mask: the B33.1 device path) and the
// matte composite at full and half resolution.
struct CloseShot {
    double jitter = 0, maxJump = 0, seamCol = 0, seamRow = 0, interior = 0, ms = 0;
    std::vector<float> out;
};

CloseShot closeShot(bool withMask, bool matte, float halfAbove) {
    const float lo = -14, hi = 1;
    static const std::vector<float> tt = toneTable(512, lo, hi);
    const redline::BokehTone t = tone(tt, lo, hi);
    const int w = 1500, h = 1000, dw = 210, dh = 140, mw = 128, mh = 72;
    const double th = 0.08, cx = 0.45 * w, cy = 0.5 * h, hu = 0.17 * w, hv = 0.3 * h, rc = 30;
    const auto inside = [&](double x, double y) {
        const double u = (x - cx) * std::cos(th) + (y - cy) * std::sin(th), v = -(x - cx) * std::sin(th) + (y - cy) * std::cos(th);
        const double du = std::max(std::fabs(u) - hu + rc, 0.0), dv = std::max(std::fabs(v) - hv + rc, 0.0);
        return std::hypot(du, dv) < rc;
    };
    std::vector<float> img(static_cast<std::size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float* o = &img[(static_cast<std::size_t>(y) * w + x) * 3];
            if (inside(x + 0.5, y + 0.5)) {
                o[0] = 0.12f, o[1] = 0.15f, o[2] = 0.32f;
            } else {
                const float v = static_cast<float>(0.7 + 0.08 * std::sin(x * 0.043 + y * 0.011) * std::cos(y * 0.037 - x * 0.007));
                o[0] = o[1] = o[2] = v;
            }
        }
    // depth: the background recedes to the left (inverse depth 0.25 .. 0.75), the object at 0.85; coarse, with noise
    std::vector<float> depth(static_cast<std::size_t>(dw) * dh), mask(static_cast<std::size_t>(dw) * dh);
    std::uint32_t seed = 12345u;
    const auto rnd = [&]() {
        seed = seed * 1664525u + 1013904223u;
        return (seed >> 8) * (1.0 / 16777216.0) - 0.5;
    };
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            const double X = (x + 0.5) * w / dw, Y = (y + 0.5) * h / dh;
            const double bg = 0.25 + 0.5 * X / w;
            depth[static_cast<std::size_t>(y) * dw + x] = static_cast<float>((inside(X, Y) ? 0.85 : bg) + 0.04 * rnd());
            // the segmenter's grid (mw x mh), nearest
            const double MX = (std::floor(X / w * mw) + 0.5) * w / mw, MY = (std::floor(Y / h * mh) + 0.5) * h / mh;
            mask[static_cast<std::size_t>(y) * dw + x] = inside(MX, MY) ? 0.8f : 0.02f;
        }
    redline::BokehDepth d;
    d.depth = depth.data();
    d.mask = withMask ? mask.data() : nullptr;
    d.width = dw;
    d.height = dh;
    d.confidence = 1.0f;
    redline::BokehParams p;
    p.focalMm = 35;
    p.aperture = 2.8f;
    p.focusM = 0.19f;
    p.focusX = 0.45f;
    p.focusY = 0.5f;
    p.phoneN = 13.1f;
    p.focusBandD = 0.322f;
    p.workMax = 512;  // the phone's still is ~3x its 1024 working grid; this still is ~3x 512
    p.threads = 2;
    p.matte = matte;
    p.halfAbove = halfAbove;
    CloseShot r;
    r.out = img;
    redline::BokehStats st;
    const auto t0 = std::chrono::steady_clock::now();
    const std::string err = redline::bokehRenderFloat(r.out.data(), w, h, static_cast<std::size_t>(w) * 3, t, d, p, st);
    r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    check(err.empty() && st.applied, "close shot renders: " + err + st.reason);
    check(!matte || halfAbove <= 0 || st.renderScale == 2, "large radius renders at half resolution");
    // the object's right edge, rows in the middle: the first x (from inside) where the blue channel is half-way to the
    // local background
    std::vector<double> xs;
    for (int y = static_cast<int>(0.3 * h); y < static_cast<int>(0.7 * h); ++y) {
        const double ui = cx + hu * std::cos(th) - (y - cy) * std::tan(th);  // approximately the true edge
        const int x0 = static_cast<int>(ui) - 60, x1 = static_cast<int>(ui) + 60;
        const float* row = &r.out[static_cast<std::size_t>(y) * w * 3];
        const double obj = 0.32, bgv = row[static_cast<std::size_t>(x1) * 3 + 2];
        double xb = x1;
        for (int x = x0; x < x1; ++x)
            if (std::fabs(row[static_cast<std::size_t>(x) * 3 + 2] - obj) > 0.5 * std::fabs(bgv - obj)) {
                const double a = std::fabs(row[static_cast<std::size_t>(x - 1) * 3 + 2] - obj), b = std::fabs(row[static_cast<std::size_t>(x) * 3 + 2] - obj);
                const double tgt = 0.5 * std::fabs(bgv - obj);
                xb = x - 1 + (tgt - a) / std::max(b - a, 1e-9);
                break;
            }
        xs.push_back(xb);
    }
    // jitter about the least-squares line, and the largest row-to-row jump
    double sx = 0, sy = 0, sxx = 0, sxy = 0;
    const double n = static_cast<double>(xs.size());
    for (std::size_t i = 0; i < xs.size(); ++i) {
        sx += i;
        sy += xs[i];
        sxx += static_cast<double>(i) * i;
        sxy += i * xs[i];
    }
    const double sl = (n * sxy - sx * sy) / (n * sxx - sx * sx), ic = (sy - sl * sx) / n;
    double ss = 0;
    for (std::size_t i = 0; i < xs.size(); ++i) {
        ss += (xs[i] - ic - sl * i) * (xs[i] - ic - sl * i);
        if (i > 0) r.maxJump = std::max(r.maxJump, std::fabs(xs[i] - xs[i - 1]));
    }
    r.jitter = std::sqrt(ss / n);
    // seams: mean |d/dx| on the columns across a 32 px tile boundary vs the rest, and |d/dy| across 32 / 64 px rows, in the
    // blurred background right of the object (luma)
    double on = 0, off = 0, onR = 0, offR = 0;
    int nOn = 0, nOff = 0, nOnR = 0, nOffR = 0;
    const auto lum = [&](int x, int y) { return static_cast<double>(r.out[(static_cast<std::size_t>(y) * w + x) * 3 + 1]); };
    for (int y = 40; y < h - 40; ++y)
        for (int x = static_cast<int>(cx + hu + 120); x < w - 40; ++x) {
            const double gx = std::fabs(lum(x + 1, y) - lum(x, y)), gy = std::fabs(lum(x, y + 1) - lum(x, y));
            if ((x + 1) % 32 == 0) {
                on += gx;
                ++nOn;
            } else {
                off += gx;
                ++nOff;
            }
            if ((y + 1) % 32 == 0) {
                onR += gy;
                ++nOnR;
            } else {
                offR += gy;
                ++nOffR;
            }
        }
    r.seamCol = (on / nOn) / std::max(off / nOff, 1e-12);
    r.seamRow = (onR / nOnR) / std::max(offR / nOffR, 1e-12);
    // the object's interior (20 px in) against the sharp still
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x)
            if (inside(x + 0.5, y + 0.5) && inside(x - 19.5, y + 0.5) && inside(x + 20.5, y + 0.5) && inside(x + 0.5, y - 19.5) &&
                inside(x + 0.5, y + 20.5))
                for (int c = 0; c < 3; ++c)
                    r.interior = std::max(r.interior, static_cast<double>(std::fabs(r.out[(static_cast<std::size_t>(y) * w + x) * 3 + c] -
                                                                                     img[(static_cast<std::size_t>(y) * w + x) * 3 + c])));
    return r;
}

void testCloseMatte() {
    const CloseShot before = closeShot(true, false, 0);
    const CloseShot ref = closeShot(false, false, 0);
    const CloseShot full = closeShot(false, true, 0);
    const CloseShot half = closeShot(false, true, 24);
    const CloseShot halfMask = closeShot(true, true, 24);
    const char* names[5] = {"B33.1 person path", "reference (no mask)", "matte full-res", "matte half-res", "matte half-res, mask"};
    const CloseShot* shots[5] = {&before, &ref, &full, &half, &halfMask};
    for (int i = 0; i < 5; ++i)
        std::printf("close object %-22s edge jitter %.2f px, max row jump %.2f px, seam ratio cols %.3f rows %.3f, interior %.4f, %.0f ms\n",
                    names[i], shots[i]->jitter, shots[i]->maxJump, shots[i]->seamCol, shots[i]->seamRow, shots[i]->interior, shots[i]->ms);
    for (const CloseShot* s : {&full, &half, &halfMask}) {
        // with the blocky mask (a real person's path) the steps are the mask's own; the matte still bounds the jumps
        if (s != &halfMask) check(s->jitter < 0.6, "matte: the close object's edge follows a straight line (no stair steps)");
        check(s->maxJump < 2.0, "matte: no row-to-row jump along the close object's edge");
        check(s->seamCol < 1.15 && s->seamRow < 1.15, "matte: no tile / band seams in the blurred background");
        check(s->interior < 0.01, "matte: the object's interior stays sharp");
    }
    // half resolution vs full: the blurred background agrees
    double diff = 0;
    int cnt = 0;
    const int w = 1500, h = 1000;
    for (int y = 40; y < h - 40; y += 2)
        for (int x = 1150; x < w - 40; x += 2) {
            diff += std::fabs(half.out[(static_cast<std::size_t>(y) * w + x) * 3 + 1] - full.out[(static_cast<std::size_t>(y) * w + x) * 3 + 1]);
            ++cnt;
        }
    std::printf("close object half vs full res, blurred background: mean |diff| %.4f\n", diff / cnt);
    check(diff / cnt < 0.01, "half-resolution blur matches the full-resolution blur in the background");
}

// B33.4 (device run of alpha.4: a small glossy black object with blue side panels and a thin mouthpiece on a speckled
// white counter, AF 0.185 m): a dark ragged fringe along the silhouette, a dark smeared halo in the background around it
// and the mouthpiece's top blurred. The scene: a black glossy body (highlight streaks, one near its edge) with a marbled
// light-blue side panel and a thin mouthpiece on top, over a light speckled background that recedes; the depth map is
// coarse (10 px cells), soft at the object's edge and misses the mouthpiece's top 60 px. The ground truth background is
// the same render of the background alone (the object's depth only at the focus point, so the anchors match).
constexpr int kEW = 1500, kEH = 1000, kEDW = 150, kEDH = 100;
struct EdgeShot {
    double haloDark = 0, haloFrac = 0, protrusion = 0, ringErr = 0, ms = 0;
    int fringeOut = 0, fringeIn = 0;
    int fragments = 0, fragmentPx = 0;  // B33.5: sharp object-coloured components left in the background
    redline::BokehStats st;
    std::vector<float> out, gt;
};

// 0 background, 1 body, 2 panel, 3 mouthpiece
int edgePart(double x, double y) {
    const auto rrect = [](double x, double y, double x0, double y0, double x1, double y1, double rc) {
        const double cx = (x0 + x1) / 2, cy = (y0 + y1) / 2, hu = (x1 - x0) / 2, hv = (y1 - y0) / 2;
        const double du = std::max(std::fabs(x - cx) - hu + rc, 0.0), dv = std::max(std::fabs(y - cy) - hv + rc, 0.0);
        return std::hypot(du, dv) < rc && std::fabs(x - cx) < hu && std::fabs(y - cy) < hv;
    };
    if (rrect(x, y, 600, 380, 900, 1000, 45)) return 1;
    if (rrect(x, y, 860, 420, 975, 975, 20)) return 2;
    // the mouthpiece: a slightly tapered thin top
    if (y >= 200 && y < 395) {
        const double half = 55 + 10 * (y - 200) / 195.0;
        if (std::fabs(x - 750) < half && rrect(x, y, 750 - half - 1, 200, 750 + half + 1, 420, 18)) return 3;
    }
    return 0;
}

float edgeHash(int x, int y) {
    std::uint32_t s = static_cast<std::uint32_t>(x) * 73856093u ^ static_cast<std::uint32_t>(y) * 19349663u;
    s ^= s >> 13;
    s *= 0x5bd1e995u;
    s ^= s >> 15;
    return (s & 0xffffff) / 16777216.0f;
}

// B33.5: dark shadows in the background beside the mouthpiece and the shoulders (glossy black object, dark shadows behind
// it: alpha.5's floating chips)
bool gEdgeShadows = false;

void edgeBackground(double x, double y, float* o) {
    // a light speckled counter / wall with soft colour patches far away
    const double v = 0.78 + 0.05 * std::sin(x * 0.031 + y * 0.017) * std::cos(y * 0.023 - x * 0.011);
    o[0] = static_cast<float>(v + 0.06 * std::exp(-((x - 1250) * (x - 1250) + (y - 250) * (y - 250)) / 30000.0));
    o[1] = static_cast<float>(v + 0.04 * std::exp(-((x - 1250) * (x - 1250) + (y - 250) * (y - 250)) / 30000.0));
    o[2] = static_cast<float>(v - 0.25 * std::exp(-((x - 1250) * (x - 1250) + (y - 250) * (y - 250)) / 30000.0));
    // speckles: small dark and grey flecks on a 9 px lattice
    if (gEdgeShadows) {
        // irregular dark shadow blobs just outside the mouthpiece and the left shoulder, and a dark streak along the panel
        // (5-17 px clear of the silhouette: a shadow touching the object is the object's colour at the background's
        // depth, which nothing here can tell apart)
        const double b1 = std::hypot((x - 842) / 25.0, (y - 300) / 40.0), b2 = std::hypot((x - 578) / 14.0, (y - 360) / 14.0);
        const double b3 = std::hypot((x - 650) / 25.0, (y - 250) / 30.0), b4 = std::fabs(x - 1002) < 4 && y > 500 && y < 900 ? 0.0 : 9.0;
        const double b = std::min(std::min(b1, b2), std::min(b3, b4)) + 0.15 * std::sin(x * 0.2) * std::sin(y * 0.17);
        // and small dark chips tied to the silhouette by 2 px dark lines (a crack / a shadow's edge in the counter): the
        // colour alone reaches them from the object
        const bool chip = std::hypot(x - 852, y - 335) < 11 || std::hypot(x - 1022, y - 650) < 8 || (std::fabs(y - 335) < 1.0 && x > 800 && x < 845) ||
                          (std::fabs(y - 650) < 1.0 && x > 970 && x < 1016);
        if (b < 1.0 || chip) {
            o[0] = o[1] = 0.09f;
            o[2] = 0.1f;
            return;
        }
    }
    const int gx = static_cast<int>(x) / 9, gy = static_cast<int>(y) / 9;
    const float hsh = edgeHash(gx, gy);
    if (hsh < 0.18f) {
        const double sx = gx * 9 + 2 + 5 * edgeHash(gy, gx), sy = gy * 9 + 2 + 5 * edgeHash(gx + 7, gy + 3);
        if (std::hypot(x - sx, y - sy) < 1.6) {
            const float dv = hsh < 0.06f ? 0.45f : 0.65f;
            o[0] = o[1] = o[2] = dv;
        }
    }
}

void edgeObject(int part, double x, double y, float* o) {
    if (part == 2) {  // marbled light blue
        const double m = 0.5 + 0.5 * std::sin(x * 0.09 + 3 * std::sin(y * 0.021) + y * 0.013);
        o[0] = static_cast<float>(0.35 + 0.25 * m);
        o[1] = static_cast<float>(0.62 + 0.18 * m);
        o[2] = static_cast<float>(0.88 + 0.08 * m);
        return;
    }
    o[0] = o[1] = o[2] = 0.05f;
    o[2] = 0.07f;
    // glossy highlights: a streak 25 px inside the body's left edge, a patch on the mouthpiece, a band across the shoulder
    if (part == 1 && x > 622 && x < 638 && y > 440 && y < 900) o[0] = o[1] = o[2] = 0.92f;
    if (part == 3 && std::hypot(x - 775, y - 300) < 14) o[0] = o[1] = o[2] = 0.95f;
    if (part == 1 && y > 400 && y < 412 && x > 660 && x < 840) o[0] = o[1] = o[2] = 0.85f;
}

// inverse depth: the background recedes from the bottom (0.6) to the top (0.25); the object at 0.85
double edgeBgDepth(double y) { return 0.25 + 0.35 * std::pow(y / kEH, 2.0); }

EdgeShot edgeShot(float halfAbove) {
    const float lo = -14, hi = 1;
    static const std::vector<float> tt = toneTable(512, lo, hi);
    const redline::BokehTone t = tone(tt, lo, hi);
    const int w = kEW, h = kEH, dw = kEDW, dh = kEDH;
    std::vector<float> img(static_cast<std::size_t>(w) * h * 3), bg(img.size());
    std::vector<unsigned char> part(static_cast<std::size_t>(w) * h);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * w + x;
            // 2x2 supersampled coverage of the object for anti-aliased edges
            float acc[3] = {0, 0, 0}, b[3];
            edgeBackground(x + 0.5, y + 0.5, b);
            int pc = 0;
            for (int sy = 0; sy < 2; ++sy)
                for (int sx = 0; sx < 2; ++sx) {
                    const double X = x + 0.25 + 0.5 * sx, Y = y + 0.25 + 0.5 * sy;
                    const int pt = edgePart(X, Y);
                    float o[3];
                    if (pt != 0) {
                        edgeObject(pt, X, Y, o);
                        ++pc;
                    } else {
                        for (int c = 0; c < 3; ++c) o[c] = b[c];
                    }
                    for (int c = 0; c < 3; ++c) acc[c] += o[c] * 0.25f;
                }
            part[i] = static_cast<unsigned char>(edgePart(x + 0.5, y + 0.5));
            for (int c = 0; c < 3; ++c) {
                img[i * 3 + c] = acc[c];
                bg[i * 3 + c] = b[c];
            }
            (void)pc;
        }
    // the coarse depth: the object as the model sees it (no mouthpiece above y 260), soft at its edge (3x3 cell box)
    std::vector<float> depth(static_cast<std::size_t>(dw) * dh), depthBg(depth.size());
    std::vector<float> raw(depth.size());
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            const double X = (x + 0.5) * w / dw, Y = (y + 0.5) * h / dh;
            const int pt = edgePart(X, Y);
            const bool seen = pt != 0 && !(pt == 3 && Y < 260);
            raw[static_cast<std::size_t>(y) * dw + x] = static_cast<float>(seen ? 0.85 : edgeBgDepth(Y));
            // ground truth: the object's depth only at the focus point
            depthBg[static_cast<std::size_t>(y) * dw + x] = static_cast<float>(std::hypot(X - 750, Y - 700) < 25 ? 0.85 : edgeBgDepth(Y));
        }
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            double s = 0;
            int n = 0;
            for (int dy = -1; dy <= 1; ++dy)
                for (int dx = -1; dx <= 1; ++dx) {
                    const int xx = std::min(std::max(x + dx, 0), dw - 1), yy = std::min(std::max(y + dy, 0), dh - 1);
                    s += raw[static_cast<std::size_t>(yy) * dw + xx];
                    ++n;
                }
            depth[static_cast<std::size_t>(y) * dw + x] = static_cast<float>(s / n);
        }
    redline::BokehParams p;
    p.focalMm = 35;
    p.aperture = 2.8f;
    p.focusM = 0.19f;
    p.focusX = 0.5f;
    p.focusY = 0.7f;
    p.phoneN = 13.1f;
    p.focusBandD = 0.322f;
    p.workMax = 512;
    p.threads = 2;
    p.matte = true;
    p.halfAbove = halfAbove;
    redline::BokehDepth d;
    d.depth = depth.data();
    d.width = dw;
    d.height = dh;
    d.confidence = 1.0f;
    EdgeShot r;
    r.out = img;
    const auto t0 = std::chrono::steady_clock::now();
    const std::string err = redline::bokehRenderFloat(r.out.data(), w, h, static_cast<std::size_t>(w) * 3, t, d, p, r.st);
    r.ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    if (!err.empty() || !r.st.applied) std::printf("edge shot not rendered: %s %s\n", err.c_str(), r.st.reason.c_str());
    redline::BokehDepth dg = d;
    dg.depth = depthBg.data();
    redline::BokehStats sg;
    r.gt = bg;
    redline::bokehRenderFloat(r.gt.data(), w, h, static_cast<std::size_t>(w) * 3, t, dg, p, sg);
    // distance (px, chamfer) to the true silhouette, outside and inside
    std::vector<float> dOut(part.size()), dIn(part.size());
    for (std::size_t i = 0; i < part.size(); ++i) {
        dOut[i] = part[i] != 0 ? 0.0f : 1e9f;
        dIn[i] = part[i] == 0 ? 0.0f : 1e9f;
    }
    for (std::vector<float>* dd : {&dOut, &dIn}) {
        std::vector<float>& D = *dd;
        for (int pass = 0; pass < 2; ++pass)
            for (int k = 0; k < w * h; ++k) {
                const int i = pass == 0 ? k : w * h - 1 - k;
                const int x = i % w, y = i / w, s = pass == 0 ? -1 : 1;
                float v = D[static_cast<std::size_t>(i)];
                if (x + s >= 0 && x + s < w) v = std::min(v, D[static_cast<std::size_t>(i + s)] + 1.0f);
                if (y + s >= 0 && y + s < h) {
                    v = std::min(v, D[static_cast<std::size_t>(i + s * w)] + 1.0f);
                    if (x - 1 >= 0) v = std::min(v, D[static_cast<std::size_t>(i + s * w - 1)] + 1.41421f);
                    if (x + 1 < w) v = std::min(v, D[static_cast<std::size_t>(i + s * w + 1)] + 1.41421f);
                }
                D[static_cast<std::size_t>(i)] = v;
            }
    }
    const auto luma = [](const std::vector<float>& a, std::size_t i) { return 0.2126 * a[i * 3] + 0.7152 * a[i * 3 + 1] + 0.0722 * a[i * 3 + 2]; };
    double sum = 0, err2 = 0;
    int n = 0, dark = 0;
    for (std::size_t i = 0; i < part.size(); ++i) {
        const int y = static_cast<int>(i) / w;
        if (y < 20 || y > h - 20) continue;
        if (dOut[i] >= 3 && dOut[i] <= 40) {
            const double dl = luma(r.gt, i) - luma(r.out, i);
            sum += dl;
            err2 += std::fabs(dl);
            dark += dl > 0.05 ? 1 : 0;
            ++n;
        }
        if (dOut[i] >= 1 && dOut[i] <= 6 && luma(r.out, i) < luma(r.gt, i) - 0.1) ++r.fringeOut;
        if (dIn[i] >= 2 && std::fabs(luma(r.out, i) - luma(img, i)) > 0.1) ++r.fringeIn;
    }
    r.haloDark = sum / std::max(n, 1);
    r.haloFrac = static_cast<double>(dark) / std::max(n, 1);
    r.ringErr = err2 / std::max(n, 1);
    // the mouthpiece's top (the part the depth map misses), 3 px in from its edge: detail kept against the sharp still
    double gs = 0, go = 0;
    for (int y = 203; y < 258; ++y)
        for (int x = 1; x < w - 1; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * w + x;
            if (part[i] != 3 || dIn[i] < 3) continue;
            for (const std::vector<float>* a : {&img, &r.out}) {
                const double gx = luma(*a, i + 1) - luma(*a, i - 1), gy = luma(*a, i + w) - luma(*a, i - w);
                (a == &img ? gs : go) += gx * gx + gy * gy;
            }
        }
    // the top's own silhouette (its edge against the background, 6 px either side) carries the detail: measure that band
    double es = 0, eo = 0;
    for (int y = 196; y < 258; ++y)
        for (int x = 1; x < w - 1; ++x) {
            const std::size_t i = static_cast<std::size_t>(y) * w + x;
            if (!(x > 680 && x < 820) || (part[i] != 3 && dOut[i] > 6) || (part[i] == 3 && dIn[i] > 6)) continue;
            for (const std::vector<float>* a : {&img, &r.out}) {
                const double gx = luma(*a, i + 1) - luma(*a, i - 1), gy = luma(*a, i + w) - luma(*a, i - w);
                (a == &img ? es : eo) += gx * gx + gy * gy;
            }
        }
    (void)gs;
    (void)go;
    r.protrusion = eo / std::max(es, 1e-12);
    // B33.5: fragments: 8-connected components (>= 6 px) of output px at least 8 px outside the silhouette that are
    // darker than the object-free render by > 0.15 AND keep the sharp still's local detail there (a sharp chip, not a
    // smear): the object's or its edge's pixels floating in the blurred background
    {
        std::vector<unsigned char> f(part.size(), 0);
        for (int y = 2; y < h - 2; ++y)
            for (int x = 2; x < w - 2; ++x) {
                const std::size_t i = static_cast<std::size_t>(y) * w + x;
                if (dOut[i] < 8 || dOut[i] > 120) continue;
                if (luma(r.gt, i) - luma(r.out, i) <= 0.15) continue;
                const double so = std::fabs(luma(r.out, i + 1) - luma(r.out, i - 1)) + std::fabs(luma(r.out, i + w) - luma(r.out, i - w));
                const double sg = std::fabs(luma(r.gt, i + 1) - luma(r.gt, i - 1)) + std::fabs(luma(r.gt, i + w) - luma(r.gt, i - w));
                if (so > sg + 0.04 || luma(r.out, i) < 0.3) f[i] = 1;
            }
        std::vector<int> q;
        for (std::size_t s0 = 0; s0 < f.size(); ++s0) {
            if (f[s0] != 1) continue;
            q.assign(1, static_cast<int>(s0));
            f[s0] = 2;
            for (std::size_t k = 0; k < q.size(); ++k) {
                const int x = q[k] % w, y = q[k] / w;
                for (int dy = -1; dy <= 1; ++dy)
                    for (int dx = -1; dx <= 1; ++dx) {
                        const int xx = x + dx, yy = y + dy;
                        if (xx < 0 || yy < 0 || xx >= w || yy >= h) continue;
                        const std::size_t j = static_cast<std::size_t>(yy) * w + xx;
                        if (f[j] == 1) {
                            f[j] = 2;
                            q.push_back(static_cast<int>(j));
                        }
                    }
            }
            if (q.size() >= 6) {
                if (std::getenv("FRAG_DBG") != nullptr) {
                    int bx0 = w, by0 = h, bx1 = 0, by1 = 0;
                    for (int v : q) {
                        bx0 = std::min(bx0, v % w), bx1 = std::max(bx1, v % w), by0 = std::min(by0, v / w), by1 = std::max(by1, v / w);
                    }
                    std::printf("  fragment %zu px at x %d..%d y %d..%d\n", q.size(), bx0, bx1, by0, by1);
                }
                ++r.fragments;
                r.fragmentPx += static_cast<int>(q.size());
            }
        }
    }
    return r;
}

void testDarkObjectEdges() {
    for (float half : {24.0f, 0.0f}) {
        const EdgeShot r = edgeShot(half);
        std::printf("dark object edges (%s): halo darkening %.4f (ring px darker by > 0.05: %.3f, mean |err| %.4f), fringe px %d outside + %d inside, "
                    "protrusion edge detail %.3f, colour flips to object %d / to background %d, %.0f ms (matte %.0f)\n",
                    half > 0 ? "half res" : "full res", r.haloDark, r.haloFrac, r.ringErr, r.fringeOut, r.fringeIn, r.protrusion, r.st.matteToFg,
                    r.st.matteToBg, r.ms, r.st.matteMs);
        check(r.st.applied, "dark object edges: the render is applied");
        check(r.haloDark < 0.003 && r.haloFrac < 0.005, "dark object edges: no dark halo in the background around the object");
        check(r.ringErr < 0.01, "dark object edges: the background beside the object matches the object-free render");
        check(r.fringeOut < 400 && r.fringeIn < 100, "dark object edges: no dark fringe outside / no holes inside the silhouette");
        check(r.protrusion > 0.8, "dark object edges: the thin top the depth map missed stays sharp");
    }
}

void bench(int reps) {
    const int w = 4000, h = 2667;
    const float lo = -14, hi = 1;
    const std::vector<float> tt = toneTable(1024, lo, hi);
    redline::BokehTone t = tone(tt, lo, hi);
    Scene s = makeScene(w, h, true);
    std::vector<std::uint8_t> rgba(static_cast<std::size_t>(w) * h * 4);
    for (std::size_t i = 0; i < static_cast<std::size_t>(w) * h; ++i) {
        for (int c = 0; c < 3; ++c) rgba[i * 4 + c] = static_cast<std::uint8_t>(s.img[i * 3 + c] * 255.0f + 0.5f);
        rgba[i * 4 + 3] = 255;
    }
    s.img.clear();
    s.img.shrink_to_fit();
    const int gw = (w + 3) / 4, gh = (h + 3) / 4;
    std::vector<float> gain(static_cast<std::size_t>(gw) * gh, 0.0f), gainOut(gain.size());
    for (int y = 0; y < gh; ++y)
        for (int x = 0; x < gw; ++x) gain[static_cast<std::size_t>(y) * gw + x] = (x / 40 + y / 40) % 5 == 0 ? 1.5f : 0.0f;
    t.kneeEv = -1.5f;
    t.slope = 0.6f;
    t.gainLog2 = gain.data();
    t.gainW = gw;
    t.gainH = gh;
    t.gainOut = gainOut.data();
    if (std::getenv("BENCH_NOGAIN") != nullptr) {
        t.slope = 0.0f;
        t.gainLog2 = nullptr;
        t.gainOut = nullptr;
    }
    const redline::BokehDepth d = depthOf(s);
    struct Case {
        int focal;
        float n, s;
    } cases[] = {{50, 2.8f, 1.5f}, {24, 2.8f, 1.0f}, {35, 2.8f, 1.2f}, {70, 2.8f, 2.0f}, {35, 2.8f, 0.6f}};  // the last: a near child (device run radius ~116 px)
    std::vector<int> threadList = {3, 4};
    if (const char* e = std::getenv("BENCH_THREADS")) {
        threadList.clear();
        for (const char* c = e; *c != 0; ++c)
            if (*c >= '1' && *c <= '8') threadList.push_back(*c - '0');
    }
    std::printf("bench %dx%d, host cores %u, best of %d\n", w, h, std::thread::hardware_concurrency(), reps);
    for (const Case& c : cases) {
        for (int threads : threadList) {
            redline::BokehStats best;
            best.totalMs = 1e30;
            for (int r = 0; r < reps; ++r) {
                std::vector<std::uint8_t> im = rgba;
                redline::BokehParams p = portrait(s);
                p.focalMm = static_cast<float>(c.focal);
                p.aperture = c.n;
                p.focusM = c.s;
                p.threads = threads;
                if (const char* e = std::getenv("BENCH_BAND")) p.band = std::atoi(e);
                if (const char* e = std::getenv("BENCH_NICE")) p.nice = std::atoi(e);
                redline::BokehStats st;
                const std::string err = redline::bokehRender(im.data(), w, h, static_cast<std::size_t>(w) * 4, t, d, p, st);
                check(err.empty() && st.applied, "bench render");
                if (st.totalMs < best.totalMs) best = st;
                // BENCH_DUMP=prefix: the output RGBA of each case (first thread count, last rep), for old/new comparisons
                if (const char* e = std::getenv("BENCH_DUMP"))
                    if (threads == threadList.front() && r == reps - 1) {
                        const std::string path = std::string(e) + "_" + std::to_string(c.focal) + ".rgba";
                        if (FILE* f = std::fopen(path.c_str(), "wb")) {
                            std::fwrite(im.data(), 1, im.size(), f);
                            std::fclose(f);
                        }
                    }
            }
            const redline::BokehStats& st = best;
            std::printf("bench %2dmm f/%.1f s=%.1fm threads %d: total %6.0f ms | map %4.0f (guide %3.0f gf %4.0f up %3.0f) invert %3.0f rear %3.0f | "
                        "levels %4.0f bands %4.0f | fill %4.0f gather %4.0f composite %4.0f lin %3.0f tone %3.0f gain %3.0f store %3.0f | "
                        "max r %.0f, %d gathers, regions %d, peak %.0f MB\n",
                        c.focal, static_cast<double>(c.n), static_cast<double>(c.s), threads, st.totalMs, st.mapMs, st.guideMs, st.guidedMs,
                        st.upsampleMs, st.invertMs, st.rearMs, st.levelsMs, st.bandsMs, st.fillMs, st.gatherMs, st.compositeMs, st.linMs,
                        st.toneMs, st.gainMs, st.storeMs, static_cast<double>(st.maxRadius), st.layers, st.regions, st.peakBytes / 1e6);
        }
    }
}

}  // namespace

// B33.3: the focus guard. A textured close object at the AF point (frame centre) in front of a textured, receding
// background. With the focus point on the object the guard passes (the object keeps its detail); with the focus plane
// taken from the background (the device's 148331: the in-focus plane landed on the laptop screen behind the object) the
// object blurs, and the guard rejects the render with "focus_region_blurred".
struct GuardShot {
    redline::BokehStats st;
    std::string err;
};

GuardShot guardShot(float fx, float fy, bool textured, int guards, float halfAbove) {
    const float lo = -14, hi = 1;
    static const std::vector<float> tt = toneTable(512, lo, hi);
    const redline::BokehTone t = tone(tt, lo, hi);
    const int w = 900, h = 600, dw = 168, dh = 112;
    const auto inside = [&](double x, double y) { return std::fabs(x - 0.5 * w) < 0.17 * w && std::fabs(y - 0.5 * h) < 0.3 * h; };
    std::vector<float> img(static_cast<std::size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float* o = &img[(static_cast<std::size_t>(y) * w + x) * 3];
            if (inside(x + 0.5, y + 0.5)) {
                const float v = textured ? ((x / 3 + y / 5) % 2 == 0 ? 0.55f : 0.15f) : 0.3f;  // printed text / a plain cap
                o[0] = 0.5f * v, o[1] = 0.6f * v, o[2] = v;
            } else {
                const float v = static_cast<float>(0.55 + 0.25 * std::sin(x * 0.31) * std::cos(y * 0.23));
                o[0] = o[1] = o[2] = v;
            }
        }
    std::vector<float> depth(static_cast<std::size_t>(dw) * dh);
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            const double X = (x + 0.5) * w / dw, Y = (y + 0.5) * h / dh;
            depth[static_cast<std::size_t>(y) * dw + x] = static_cast<float>(inside(X, Y) ? 0.85 : 0.2 + 0.3 * Y / h);
        }
    redline::BokehDepth d;
    d.depth = depth.data();
    d.width = dw;
    d.height = dh;
    d.confidence = 1.0f;
    redline::BokehParams p;
    p.focalMm = 35;
    p.aperture = 2.8f;
    p.focusM = 0.19f;
    p.focusX = fx;
    p.focusY = fy;
    p.phoneN = 13.1f;
    p.focusBandD = 0.322f;
    p.workMax = 320;
    p.threads = 2;
    p.matte = true;
    p.halfAbove = halfAbove;
    p.guardCount = guards;
    p.guardX[0] = 0.5f;  // the AF region (no tap: the frame centre)
    p.guardY[0] = 0.5f;
    p.guardX[1] = fx;  // the focus point the bokeh sampled
    p.guardY[1] = fy;
    GuardShot r;
    std::vector<float> out = img;
    r.err = redline::bokehRenderFloat(out.data(), w, h, static_cast<std::size_t>(w) * 3, t, d, p, r.st);
    return r;
}

void testFocusGuard() {
    const GuardShot good = guardShot(0.5f, 0.5f, true, 2, 24);
    std::printf("focus guard, plane on the object: applied %d, ratio %.3f, reason '%s'\n", good.st.applied ? 1 : 0,
                static_cast<double>(good.st.focusRatio), good.st.reason.c_str());
    check(good.err.empty() && good.st.applied && !good.st.focusGuarded, "focus guard: a correct render passes");
    check(good.st.focusRatio > 0.95f, "focus guard: the object at the AF point keeps its detail");
    for (float half : {0.0f, 24.0f}) {
        const GuardShot bad = guardShot(0.9f, 0.85f, true, 2, half);
        std::printf("focus guard, plane on the background (half above %.0f): applied %d, ratio %.3f, reason '%s'\n",
                    static_cast<double>(half), bad.st.applied ? 1 : 0, static_cast<double>(bad.st.focusRatio), bad.st.reason.c_str());
        check(bad.err.empty() && !bad.st.applied && bad.st.focusGuarded, "focus guard: a render that blurs the AF region is rejected");
        check(bad.st.focusRatio >= 0.0f && bad.st.focusRatio < 0.85f, "focus guard: the ratio shows the lost detail");
        check(bad.st.reason.rfind("focus_region_blurred (ratio ", 0) == 0, "focus guard: the skip reason names it");
    }
    const GuardShot off = guardShot(0.9f, 0.85f, true, 0, 24);
    check(off.err.empty() && off.st.applied && off.st.focusRatio < 0.0f, "focus guard: off when no windows are given");
    const GuardShot flat = guardShot(0.9f, 0.85f, false, 1, 24);
    std::printf("focus guard, featureless AF region: applied %d, ratio %.3f, subject tiles %d ratio %.3f cells %d, reason '%s'\n", flat.st.applied ? 1 : 0,
                static_cast<double>(flat.st.focusRatio), flat.st.subjectTiles, static_cast<double>(flat.st.subjectTileRatio), flat.st.subjectCells,
                flat.st.reason.c_str());
    check(flat.st.applied && flat.st.focusRatio < 0.0f, "focus guard: a featureless window is not judged");
}

// B33.5 (a): the dark object with dark shadows behind it (alpha.5's floating chips beside the mouthpiece, specks along
// the panel): no object-coloured fragment may stay in the background; the thin top stays sharp.
void testFragments() {
    gEdgeShadows = true;
    for (float half : {24.0f, 0.0f}) {
        const EdgeShot r = edgeShot(half);
        std::printf("dark object over dark shadows (%s): fragments %d (%d px), fringe px %d outside + %d inside, protrusion edge detail %.3f, "
                    "halo darkening %.4f, matte fragments dropped %d px / holes filled %d px, %.0f ms (matte %.0f)\n",
                    half > 0 ? "half res" : "full res", r.fragments, r.fragmentPx, r.fringeOut, r.fringeIn, r.protrusion, r.haloDark, r.st.fragmentPx,
                    r.st.holePx, r.ms, r.st.matteMs);
        if (const char* e = std::getenv("EDGE_DUMP")) {
            // EDGE_DUMP=prefix: the output, the object-free truth and the sharp still (PPM) for inspection
            const std::string path = std::string(e) + (half > 0 ? "_half.ppm" : "_full.ppm");
            if (FILE* f = std::fopen(path.c_str(), "wb")) {
                std::fprintf(f, "P6 %d %d 255\n", kEW, kEH);
                for (float v : r.out) std::fputc(static_cast<int>(std::min(std::max(v, 0.0f), 1.0f) * 255.0f + 0.5f), f);
                std::fclose(f);
            }
        }
        check(r.st.applied, "fragments: the render is applied");
        check(r.fragments == 0, "fragments: no object-coloured component outside the subject");
        check(r.fringeIn < 100, "fragments: no holes inside the silhouette");
        check(r.protrusion > 0.8, "fragments: the thin top stays sharp");
    }
    gEdgeShadows = false;
}

// B33.5 (b) and (c): a flat textured subject whose depth carries a +-20 % distance ramp error from top (farther) to
// bottom (nearer), in front of a textured background [behind] m farther; AF at the centre (subject distance sM).
struct RampShot {
    redline::BokehStats st;
    std::string err;
    double worstInside = 1e9, meanInside = 0, bgRatio = 0;
    int tilesInside = 0;
};

RampShot rampShot(float sM, float behind, double rampErr, float halfAbove) {
    const float lo = -14, hi = 1;
    static const std::vector<float> tt = toneTable(512, lo, hi);
    const redline::BokehTone t = tone(tt, lo, hi);
    const int w = 1200, h = 900, dw = 224, dh = 168;
    const double x0 = 0.3 * w, x1 = 0.7 * w, y0 = 0.1 * h, y1 = 0.92 * h;
    const auto inside = [&](double x, double y) { return x >= x0 && x < x1 && y >= y0 && y < y1; };
    std::vector<float> img(static_cast<std::size_t>(w) * h * 3);
    for (int y = 0; y < h; ++y)
        for (int x = 0; x < w; ++x) {
            float* o = &img[(static_cast<std::size_t>(y) * w + x) * 3];
            if (inside(x + 0.5, y + 0.5)) {
                // printed text on a dark face: thin light strokes on a 7 px / 11 px lattice
                const bool ink = ((x / 2) % 7 == 0 && (y / 9) % 3 != 2) || ((y / 2) % 11 == 0 && (x / 13) % 2 == 0);
                const float v = ink ? 0.75f : 0.08f;
                o[0] = 0.6f * v, o[1] = 0.8f * v, o[2] = v;
            } else {
                const float v = static_cast<float>(0.55 + 0.25 * std::sin(x * 0.41) * std::cos(y * 0.37));
                o[0] = o[1] = o[2] = v;
            }
        }
    const double sBg = sM + behind;
    std::vector<float> depth(static_cast<std::size_t>(dw) * dh);
    const double norm = 1.0 / (sM * (1.0 - rampErr)) * 1.05;  // inverse depth 1 at slightly nearer than the nearest
    for (int y = 0; y < dh; ++y)
        for (int x = 0; x < dw; ++x) {
            const double X = (x + 0.5) * w / dw, Y = (y + 0.5) * h / dh;
            double dist = sBg;
            if (inside(X, Y)) {
                const double tt2 = (Y - y0) / (y1 - y0) * 2.0 - 1.0;  // -1 top, 1 bottom
                dist = sM * (1.0 - rampErr * tt2);                     // top farther, bottom nearer
            }
            depth[static_cast<std::size_t>(y) * dw + x] = static_cast<float>((1.0 / dist) / norm);
        }
    redline::BokehDepth d;
    d.depth = depth.data();
    d.width = dw;
    d.height = dh;
    d.confidence = 1.0f;
    redline::BokehParams p;
    p.focalMm = 35;
    p.aperture = 2.8f;
    p.focusM = sM;
    p.focusX = 0.5f;
    p.focusY = static_cast<float>((y0 + y1) / 2 / h);
    p.phoneN = 13.1f;
    p.farM = static_cast<float>(sBg);
    p.focusBandD = sM <= 0.3f ? 0.322f : 0.0f;
    p.workMax = 512;
    p.threads = 2;
    p.matte = true;
    p.halfAbove = halfAbove;
    p.guardCount = 1;
    p.guardX[0] = 0.5f;
    p.guardY[0] = p.focusY;
    RampShot r;
    std::vector<float> out = img;
    r.err = redline::bokehRenderFloat(out.data(), w, h, static_cast<std::size_t>(w) * 3, t, d, p, r.st);
    const auto det = [&](const std::vector<float>& a, int tx0, int ty0, int tx1, int ty1) {
        double sum = 0;
        for (int y = ty0; y < ty1; ++y)
            for (int x = tx0; x < tx1; ++x) {
                const auto L = [&](int xx, int yy) {
                    const float* q = &a[(static_cast<std::size_t>(yy) * w + xx) * 3];
                    return 0.299 * q[0] + 0.587 * q[1] + 0.114 * q[2];
                };
                const double gx = L(x + 1, y) - L(x - 1, y), gy = L(x, y + 1) - L(x, y - 1);
                sum += gx * gx + gy * gy;
            }
        return sum;
    };
    // tiles of 48 px wholly inside the subject (6 px margin): detail kept against the sharp still
    const int T = 48;
    double sumR = 0;
    for (int ty = static_cast<int>(y0) + 6; ty + T <= static_cast<int>(y1) - 6; ty += T)
        for (int tx = static_cast<int>(x0) + 6; tx + T <= static_cast<int>(x1) - 6; tx += T) {
            const double a = det(img, tx, ty, tx + T, ty + T), b = det(out, tx, ty, tx + T, ty + T);
            const double ratio = a > 0 ? b / a : 1.0;
            r.worstInside = std::min(r.worstInside, ratio);
            sumR += ratio;
            ++r.tilesInside;
        }
    r.meanInside = sumR / std::max(r.tilesInside, 1);
    // the background (left strip, away from the subject): detail kept (low = blurred)
    r.bgRatio = det(out, 20, 100, static_cast<int>(x0) - 80, h - 100) / std::max(det(img, 20, 100, static_cast<int>(x0) - 80, h - 100), 1e-12);
    return r;
}

void testWholeSubject() {
    for (float half : {24.0f, 0.0f}) {
        const RampShot r = rampShot(0.14f, 0.4f, 0.2, half);
        std::printf("flat subject, +-20 %% depth ramp (%s): applied %d, subject tiles worst %.3f mean %.3f (%d tiles), background detail %.3f, "
                    "subject cells %d lowered %d, guard tiles %d ratio %.3f, reason '%s', %.0f ms\n",
                    half > 0 ? "half res" : "full res", r.st.applied ? 1 : 0, r.worstInside, r.meanInside, r.tilesInside, r.bgRatio, r.st.subjectCells,
                    r.st.subjectLowered, r.st.subjectTiles, static_cast<double>(r.st.subjectTileRatio), r.st.reason.c_str(), r.st.totalMs);
        check(r.err.empty() && r.st.applied, "whole subject: the render is applied");
        check(r.worstInside >= 0.9, "whole subject: every tile inside a flat subject with a depth ramp error stays sharp (>= 0.9)");
        check(r.bgRatio < 0.3, "whole subject: the background is still blurred");
    }
    // (c) moderate separation: the object at 0.35 m, the background 0.2-0.6 m behind it
    for (float behind : {0.2f, 0.6f}) {
        const RampShot r = rampShot(0.35f, behind, 0.0, 24.0f);
        std::printf("moderate separation (object 0.35 m, background %.2f m behind): applied %d, max radius %.1f px, background detail %.3f, "
                    "subject worst %.3f, reason '%s'\n",
                    static_cast<double>(behind), r.st.applied ? 1 : 0, static_cast<double>(r.st.maxRadius), r.bgRatio, r.worstInside, r.st.reason.c_str());
        check(r.err.empty() && r.st.applied, "moderate separation: the render is applied");
        check(r.bgRatio < 0.6, "moderate separation: the background shows visible blur");
        check(r.worstInside >= 0.9, "moderate separation: the subject stays sharp");
    }
}

int main(int argc, char** argv) {
    const bool quick = argc > 1 && std::string(argv[1]) == "quick";
    if (argc > 1 && std::string(argv[1]) == "bench") {
        bench(argc > 2 ? std::max(1, std::atoi(argv[2])) : 3);
        return failures > 0 ? 1 : 0;
    }
    testTable();
    testKernel();
    testScene();
    testCa();
    testGuided();
    testSeamChroma();
    testForegroundSpread();
    testNoHalo();
    testCloseMatte();
    testDarkObjectEdges();
    testFocusGuard();
    testFragments();
    testWholeSubject();
    if (!quick) {
        timing(4000, 2667);
        timing(3000, 2000);
    }
    if (failures > 0) {
        std::printf("%d failure(s)\n", failures);
        return 1;
    }
    std::printf("bokeh_test: all passed\n");
    return 0;
}
