// Redline native module (B31): simulated depth of field on the rendered still. Pure C++17 (no Android or JNI), tested on
// the CI host (app/src/test/cpp/bokeh_test.cpp) and checked against the Python reference,
// calibration/redline_cal/bokeh.py, whose docstring is the contract:
//   gate (depth confidence >= 0.35, the phone's own depth of field shallower than the chosen aperture) ->
//   thin-lens CoC on a 36 mm full-frame sensor from the affine inverse depth anchored at the focus point and the
//   background percentile, minus the phone's own blur in quadrature, capped -> person matte + guided filter on a working
//   grid -> tone curve inverted (plus the B25 HDR continuation for highlights) -> layered gather (9 rounded blades, faint
//   rim, cat's-eye toward the corners wide open, 70 mm f/2.8 longitudinal CA) at reduced resolution for large radii ->
//   back-to-front composite -> tone curve re-applied.
// B33.1: optional in-focus band (BokehParams::focusBandD), subject-edge behind sources recoloured from the clean
// background, full-res edge refinement of a non-person subject's in-focus boundary (see the reference).
// B33.2 (native only, BokehParams::matte / halfAbove): half-resolution blur for large radii and a soft full-res matte
// composite over the sharp still (bokeh_test covers it; the reference pipeline is the matte-off path).
// Memory: levels down-sampled 4x and more are held whole (1/16 of the frame and less); full and half resolution are
// processed in row bands with their halos, so no full-size float copy of the still exists.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace redline {

constexpr float kBokehUsable = 0.35f;
/** BokehParams::nice: the workers take the calling thread's nice. */
constexpr int kBokehInheritNice = -1000;

/** The tone curve the still was rendered with (RenderSpec's table: log2 gained linear input curveLo..curveHi). */
struct BokehTone {
    const float* curve = nullptr;
    int curvePoints = 0;
    float curveLo = -14.0f;
    float curveHi = 0.0f;
    // Optional B25 HDR continuation: slope p > 0 and a map of the mean log2 HDR gain (any resolution, bilinear).
    float kneeEv = -1.5f;
    float slope = 0.0f;
    const float* gainLog2 = nullptr;
    int gainW = 0, gainH = 0;
    // Optional output (B31 integration): the mean log2 HDR gain per cell of the gainLog2 grid, recomputed from the blurred
    // linear result with the same continuation (log2 L_k + p (log2 y - knee) - log2 L_sdr(y), 0 at or below the knee), so
    // the Ultra HDR gain map lifts the bloomed highlights the blurred base shows. Cells no changed pixel falls in keep
    // their input value. Needs the HDR continuation (gainLog2, slope > 0); untouched when the render is gated.
    float* gainOut = nullptr;
};

/** The B30 maps at their own resolution (still orientation): inverse depth 0..1 (1 near), person mask (nullable). */
struct BokehDepth {
    const float* depth = nullptr;
    const float* mask = nullptr;
    const float* confMap = nullptr;  // accepted, not used yet (the scalar gates)
    int width = 0, height = 0;
    float confidence = 0.0f;
};

struct BokehParams {
    float focalMm = 50.0f;
    float aperture = 2.8f;
    float focusM = 2.0f;           // focus distance from AF or tap, metres
    float focusX = 0.5f, focusY = 0.5f;  // focus point, 0..1 of the still
    float phoneN = 6.0f;           // the phone's full-frame-equivalent f-number for the crop being rendered
    float farM = 0.0f;             // distance of the background percentile; <= 0 or <= focusM: infinity
    float maxCoc = 0.08f;          // cap on the disc diameter, fraction of the width
    int workMax = 1024;            // long side of the matte/guided-filter grid
    int threads = 1;
    bool refine = true;            // guided-filter edge refinement (off only for tests and diagnostics)
    int band = 64;                 // row band height of the full/half resolution levels (memory vs halo overhead)
    // B31.1: the persistent worker pool's nice for this render (kBokehInheritNice: the caller's) and whether the workers
    // (and the caller, for the render) are pinned to the cores above the little cluster (Linux; ignored elsewhere).
    int nice = kBokehInheritNice;
    bool bigCores = false;
    // B33.1: half-width (diopters) of the in-focus band around the focus depth, taken off the defocus (0: none). The app
    // passes the phone's own depth of field at close range only.
    float focusBandD = 0.0f;
    // B33.2: the soft matte composite (see bokehRender): the blur is composited over the full-res sharp still through a
    // per-pixel alpha (1 - smoothstep(0.5, 1.5, |radius|)) refined by one grey guided filter on the still's luma over the
    // whole transition region (no tiles), instead of the B33.1 tiled edge refinement. Off: the reference pipeline.
    bool matte = false;
    // B33.2: with the matte, render the blur at half resolution when the predicted background radius (thin lens at the
    // far anchor, capped) is at least this many output px (0: never). The in-focus pixels come from the full-res still.
    float halfAbove = 0.0f;
    // B33.2: with bigCores, leave this many of the big cores (the highest-numbered: the fastest cluster on the baseline
    // device) to the camera; ignored when fewer than two big cores would remain.
    int spareBigCores = 0;
    // B33.3: the focus guard. After the render, the detail (mean squared luma gradient) in each guard window (centre
    // guardX/Y[i], 0..1 of the still, half side guardHalf of the frame diagonal) is compared with the sharp still's; when
    // any window kept less than 1 - guardMaxLoss of it, the render is reported not applied (reason "focus_region_blurred
    // (ratio r)"). The buffer then holds the rejected render: the caller keeps its sharp copy. Windows with too little
    // detail in the sharp still (featureless) are not judged. guardCount 0: off.
    int guardCount = 0;
    float guardX[2] = {0.5f, 0.5f}, guardY[2] = {0.5f, 0.5f};
    float guardHalf = 0.04f;
    float guardMaxLoss = 0.15f;
};

struct BokehStats {
    bool applied = false;
    std::string reason;            // why not applied
    float rFocus = 0, rBg = 0, scale = 0, capRadius = 0, maxRadius = 0, phoneFactor = 0, beta = 0;
    int kmax = 0, workW = 0, workH = 0, gfRadius = 0, layers = 0;
    bool ca = false, onPerson = false;
    double mapMs = 0, levelsMs = 0, bandsMs = 0, totalMs = 0, peakBytes = 0;
    double fillMs = 0, gatherMs = 0, compositeMs = 0;  // summed over levels and bands
    // B31.1 stage timings (ms): guide box-down, guided filter, radius up-sample + layer masks, tone inversion tables,
    // occluded-background fill, band linearisation, tone re-applied, gain map out, write-back.
    // B33: the tone curve is re-applied inside the write-back (toneMs stays 0, storeMs holds both).
    double guideMs = 0, guidedMs = 0, upsampleMs = 0, invertMs = 0, rearMs = 0, linMs = 0, toneMs = 0, gainMs = 0, storeMs = 0;
    bool front = false;               // pixels in front of the focus plane (the occluded-background fill ran)
    int threads = 0, workerNice = 0, callerNice = 0, regions = 0;
    std::uint64_t cpuMask = 0;        // CPUs the render ran on (bit per CPU id)
    bool bigCoresAvailable = false;
    // B33.1: working cells whose behind sources took the clean background's colour (subject edge), full-res tiles the
    // edge refinement re-ran
    int excludedCells = 0, edgeTiles = 0;
    double edgeMs = 0, exclMs = 0;  // B33.1: refinement + exclusion fill; the exclusion mask (inside the map stage)
    // B33.2: the scale the blur was rendered at (1 or 2), half-res down-sample, matte (alpha + guided filter), and the
    // up-sample + composite (ms); rows the matte's guided filter covered; cores left to the camera.
    int renderScale = 1, matteRows = 0, spareCores = 0;
    double downMs = 0, matteMs = 0, upMs = 0;
    // B33.3: the focus guard: the lowest blurred / sharp detail ratio over the judged windows (-1: none judged), and
    // whether it rejected the render.
    float focusRatio = -1.0f;
    bool focusGuarded = false;
    // B33.4: the matte's colour decision (band pixels the depth matte had as background and the colour made object, and
    // the reverse), the render px of the background fill's hole and the working cells whose radius it replaced
    int matteToFg = 0, matteToBg = 0, bgFilledPx = 0, mapFilledCells = 0;
    // B33.5: the subject (objects on the matte path): the working cells of the connected in-focus region grown from the
    // focus point (radius 0 now), the cells whose radius the subject rule lowered, the tile guard over the subject (worst
    // blurred / sharp detail ratio, -1: no tile judged) and the tiles it judged; render px of object fragments the
    // matte dropped (not connected to the subject) and of holes it filled; tasks that found a thread off its pinned
    // CPU set and pinned it again.
    int subjectCells = 0, subjectLowered = 0, subjectTiles = 0, fragmentPx = 0, holePx = 0, cpuRepins = 0;
    float subjectTileRatio = -1.0f;
    // B33.5: the subject mask on the working grid (1: in the subject), subjectW x subjectH; empty when not computed
    std::vector<unsigned char> subjectMask;
    int subjectW = 0, subjectH = 0;
};

/** In place on RGBA8 (alpha kept). Empty string = success (applied or gated; see stats), else an error. */
std::string bokehRender(std::uint8_t* rgba, int width, int height, std::size_t strideBytes, const BokehTone& tone, const BokehDepth& depth,
                        const BokehParams& p, BokehStats& stats);

/** The same on float encoded RGB 0..1 (row stride in floats; the host parity tool). No rounding. */
std::string bokehRenderFloat(float* rgb, int width, int height, std::size_t strideFloats, const BokehTone& tone, const BokehDepth& depth,
                             const BokehParams& p, BokehStats& stats);

// ---- the model, exposed for the host tests
/** Thin-lens blur disc diameter in mm on the full-frame sensor (dM <= 0: infinity). */
/**
 * B33.3: detail of a window of an encoded still for the focus guard: the mean squared luma gradient (central
 * differences, luma 0..255) over [x0, x1) x [y0, y1), clamped to the frame. rgba (stride bytes) or rgb floats (stride floats).
 */
double bokehWindowDetail(const std::uint8_t* rgba, const float* rgb, std::size_t stride, int w, int h, int x0, int y0, int x1, int y1);

/** B33.3: the guard window of (fx, fy) (0..1) with half side half x the diagonal, clamped: x0, y0, x1, y1. */
void bokehGuardWindow(int w, int h, float fx, float fy, float half, int& x0, int& y0, int& x1, int& y1);

/** B33.3: below this sharp-still detail a guard window is featureless and not judged. */
constexpr double kGuardMinDetail = 4.0;

/**
 * B33.3: pins the calling thread, with spare true, to the big cores but the highest-numbered one (B33.4; the fastest
 * cluster on the baseline device, left to the camera while the viewfinder shows; with fewer than three big cores, every
 * allowed CPU but the top big one), or back to every allowed CPU (false). Threads the caller spawns afterwards inherit the
 * mask. Returns the pinned set as a bit mask (0: not pinned / not Linux).
 */
std::uint64_t bokehPinCallerSpareTop(bool spare);

double bokehCocMm(double focalMm, double n, double focusM, double dM);
/** Share of the full-frame disc added after the phone's own blur: sqrt(max(0, 1 - (n / phoneN)^2)). */
double bokehPhoneFactor(double n, double phoneN);
double bokehBladeBeta(double n);
/** Cat's-eye offset h (level px) and radial unit vector for a kernel of radius r at normalised frame position (vx, vy). */
void bokehCatEye(double r, double focalMm, double n, double vx, double vy, double& h, double& ux, double& uy);
/** Dense kernel ((2K+1)^2, row-major, sums to 1) at radius r. */
void bokehKernelDense(double r, double beta, double h, double ux, double uy, std::vector<double>& k, int& kHalf);
/** The signed radius map (output px) on the working grid (radius_map in the reference). */
std::string bokehRadiusMap(const float* rgb, int width, int height, std::size_t strideFloats, const BokehDepth& depth, const BokehParams& p,
                           std::vector<float>& map, int& mapW, int& mapH, BokehStats& stats);

}  // namespace redline
