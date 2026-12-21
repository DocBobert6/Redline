// B31 simulated depth of field. calibration/redline_cal/bokeh.py is the contract (see bokeh.h).
#if defined(__linux__) && !defined(_GNU_SOURCE)
#define _GNU_SOURCE  // sched_getcpu, CPU_SET (glibc host builds; bionic and libc++ define it already)
#endif
#include "bokeh.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cerrno>
#include <climits>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <thread>

#if defined(__linux__)
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
#endif

namespace redline {
namespace {

constexpr double kFfWidthMm = 36.0;
constexpr double kBgPct = 0.02;
constexpr double kMinSpan = 0.1;
constexpr double kFocusWin = 0.02;
constexpr double kPersonLo = 0.1, kPersonHi = 0.2;
constexpr double kGfEps = 1e-3;
constexpr double kCertGrad = 0.08;
constexpr double kCertLo = 0.05, kCertHi = 0.2;
constexpr int kLadderFine = 8;
constexpr float kSnap = 0.25f;
constexpr double kR0 = 2.0;
constexpr int kTile = 32;
constexpr double kRim = 0.15;
constexpr double kRimInner = 0.8;
constexpr double kRimMinR = 4.0;
constexpr int kBlades = 9;
constexpr float kCaEps = 0.05f;
constexpr double kCaRampLo = 4.0, kCaRampHi = 12.0;
constexpr double kHdrCapEv = 8.0;
constexpr int kInvPoints = 1024;
constexpr int kMaxThreads = 8;
constexpr int kRearQ = 8;
constexpr double kRearEdgeLo = 0.02, kRearEdgeHi = 0.1, kRearNear = 0.25;
// B33.1: behind sources at the sharp subject's edge (behind_exclusion in the reference) and the full-res edge refinement
constexpr double kExclSharp = 1.0, kExclStep = 0.1;
constexpr int kExclBlock = 8;
constexpr double kExclBlur = 3.0;
constexpr int kEdgeRCells = 2;
constexpr double kEdgeSLo = 0.3, kEdgeSHi = 0.7;
constexpr double kPi = 3.14159265358979323846;
constexpr float kLuma[3] = {0.2126729f, 0.7151522f, 0.0721750f};

using Clock = std::chrono::steady_clock;
double msSince(Clock::time_point t) { return std::chrono::duration<double, std::milli>(Clock::now() - t).count(); }

// ------------------------------------------------------------------------------------------------ workers

// B31.1: what one render's parallel regions run with, and what they saw.
struct Exec {
    int threads = 1;
    int nice = kBokehInheritNice;
    bool bigCores = false;
    int spare = 0;  // B33.2: big cores left out of the pinned set (0 or 1)
    std::atomic<std::uint64_t> cpus{0};
    std::atomic<int> niceSeen{kBokehInheritNice};
    std::atomic<int> regions{0};
};

#if defined(__linux__)
int threadId() { return static_cast<int>(syscall(SYS_gettid)); }
int niceOf(int tid) {
    errno = 0;
    const int v = getpriority(PRIO_PROCESS, static_cast<id_t>(tid));
    return errno != 0 ? kBokehInheritNice : v;
}

// The CPUs above the lowest-capacity cluster (cpu_capacity, else cpuinfo_max_freq), within the process' allowed set;
// empty when the cores are all alike or fewer than two would remain.
cpu_set_t bigCoreSet(bool& any) {
    cpu_set_t allowed;
    CPU_ZERO(&allowed);
    any = false;
    if (sched_getaffinity(0, sizeof(allowed), &allowed) != 0) return allowed;
    long cap[64];
    long lo = LONG_MAX, hi = 0;
    for (int c = 0; c < 64; ++c) {
        cap[c] = -1;
        if (!CPU_ISSET(c, &allowed)) continue;
        char path[96];
        long v = -1;
        for (const char* f : {"cpu_capacity", "cpufreq/cpuinfo_max_freq"}) {
            std::snprintf(path, sizeof(path), "/sys/devices/system/cpu/cpu%d/%s", c, f);
            if (FILE* fp = std::fopen(path, "r")) {
                if (std::fscanf(fp, "%ld", &v) != 1) v = -1;
                std::fclose(fp);
            }
            if (v > 0) break;
        }
        cap[c] = v;
        if (v > 0) {
            lo = std::min(lo, v);
            hi = std::max(hi, v);
        }
    }
    cpu_set_t big;
    CPU_ZERO(&big);
    if (hi <= 0 || hi == lo) return big;
    int n = 0;
    for (int c = 0; c < 64; ++c)
        if (cap[c] > lo) {
            CPU_SET(c, &big);
            ++n;
        }
    any = n >= 2;
    return big;
}

const cpu_set_t& allowedSet() {
    static const cpu_set_t s = [] {
        cpu_set_t a;
        CPU_ZERO(&a);
        sched_getaffinity(0, sizeof(a), &a);
        return a;
    }();
    return s;
}

const cpu_set_t* bigSet() {
    static bool any = false;
    static const cpu_set_t s = bigCoreSet(any);
    return any ? &s : nullptr;
}

// B33.2: the big set less its highest-numbered CPU (left to the camera HAL / ISP threads while the viewfinder shows);
// null when fewer than two would remain.
const cpu_set_t* bigSetSpare() {
    static const cpu_set_t* r = [] () -> const cpu_set_t* {
        const cpu_set_t* b = bigSet();
        if (b == nullptr) return nullptr;
        static cpu_set_t s;
        s = *b;
        int top = -1, n = 0;
        for (int c = 0; c < 64; ++c)
            if (CPU_ISSET(c, &s)) {
                top = c;
                ++n;
            }
        if (n < 3) return nullptr;
        CPU_CLR(top, &s);
        return &s;
    }();
    return r;
}

// mode 0: the allowed set, 1: the big cores, 2: the big cores less one (else the big cores)
void pinThread(int tid, int mode) {
    const cpu_set_t* b = mode >= 2 ? bigSetSpare() : nullptr;
    if (b == nullptr && mode >= 1) b = bigSet();
    sched_setaffinity(tid, sizeof(cpu_set_t), b != nullptr ? b : &allowedSet());
}

void markCpu(Exec& ex) {
    const int c = sched_getcpu();
    if (c >= 0 && c < 64) ex.cpus.fetch_or(std::uint64_t{1} << c, std::memory_order_relaxed);
}
#else
int threadId() { return 0; }
int niceOf(int) { return kBokehInheritNice; }
void pinThread(int, int) {}
void markCpu(Exec&) {}
#endif

// A persistent pool: the workers live across renders, so the scheduler sees long-running busy threads (and moves them
// to the fast cores and clocks) instead of thousands of short-lived ones; each region's nice is applied per worker
// (Linux nice is per thread), optionally pinned to the cores above the little cluster. Regions are serialised.
// B33: a region ends when its TASKS are done, not when every worker has checked in. On the phone the workers run at
// nice 10 beside the viewfinder, and a worker woken late (preempted by the preview) used to hold every one of the ~700
// regions of a render until it was scheduled; now a late worker finds the region drained (or joins the next one) and the
// caller and the punctual workers carry it. A task is claimed with a compare-and-swap on (generation, next index), so a
// late worker can never run a task of a newer region with an older region's function.
class Pool {
public:
    static Pool& get() {
        static Pool* p = new Pool();  // never destroyed (workers may still be parked at exit)
        return *p;
    }

    void run(int tasks, Exec& ex, const std::function<void(int)>& fn) {
        if (tasks <= 0) return;
        const int threads = std::min(std::min(std::max(ex.threads, 1), kMaxThreads), tasks);
        ex.regions.fetch_add(1, std::memory_order_relaxed);
        if (threads <= 1) {
            markCpu(ex);
            for (int i = 0; i < tasks; ++i) fn(i);
            return;
        }
        std::lock_guard<std::mutex> serial(runM_);
        ensure(threads - 1);
        const int nice = ex.nice == kBokehInheritNice ? niceOf(threadId()) : ex.nice;
        std::uint32_t gen;
        {
            std::lock_guard<std::mutex> lk(m_);
            gen = ++gen_;
            fn_ = &fn;
            tasks_ = tasks;
            want_ = threads - 1;
            nice_ = nice;
            big_ = ex.bigCores ? 1 + std::min(std::max(ex.spare, 0), 1) : 0;
            ex_ = &ex;
            done_.store(0, std::memory_order_relaxed);
            claim_.store(static_cast<std::uint64_t>(gen) << 32, std::memory_order_release);
        }
        cv_.notify_all();
        markCpu(ex);
        const int mine = work(gen, tasks, fn);
        if (mine > 0 && done_.fetch_add(mine, std::memory_order_acq_rel) + mine == tasks) return;
        if (mine == 0 && done_.load(std::memory_order_acquire) == tasks) return;
        // the rest is in workers' hands: spin briefly (most tasks end within microseconds of each other), then sleep
        for (int i = 0; i < 2000; ++i)
            if (done_.load(std::memory_order_acquire) == tasks) return;
        std::unique_lock<std::mutex> lk(m_);
        doneCv_.wait(lk, [&] { return done_.load(std::memory_order_acquire) == tasks; });
    }

private:
    // Claims and runs tasks of region [gen] until it is drained (or superseded); returns how many it ran.
    int work(std::uint32_t gen, int tasks, const std::function<void(int)>& fn) {
        int ran = 0;
        for (;;) {
            std::uint64_t v = claim_.load(std::memory_order_acquire);
            int idx = 0;
            for (;;) {
                if (static_cast<std::uint32_t>(v >> 32) != gen) return ran;
                idx = static_cast<int>(v & 0xffffffffu);
                if (idx >= tasks) return ran;
                if (claim_.compare_exchange_weak(v, v + 1, std::memory_order_acq_rel, std::memory_order_acquire)) break;
            }
            fn(idx);
            ++ran;
        }
    }

    void ensure(int n) {
        while (static_cast<int>(workers_.size()) < n) {
            const int idx = static_cast<int>(workers_.size());
            workers_.emplace_back([this, idx] { loop(idx); });
            workers_.back().detach();
        }
    }

    void loop(int idx) {
        std::uint32_t seen = 0;
        int myNice = INT_MIN, myBig = -1;
        const int tid = threadId();
        for (;;) {
            std::unique_lock<std::mutex> lk(m_);
            cv_.wait(lk, [&] { return gen_ != seen && idx < want_; });
            seen = gen_;
            const std::function<void(int)>* fn = fn_;
            Exec* ex = ex_;
            const int tasks = tasks_;
            const int nice = nice_;
            const int big = big_;
            lk.unlock();
#if defined(__linux__)
            if (nice != myNice && nice != kBokehInheritNice) {
                setpriority(PRIO_PROCESS, static_cast<id_t>(tid), nice);
                myNice = nice;
            }
#endif
            if (big != myBig) {
                pinThread(tid, big);
                myBig = big;
            }
            // fn and ex are only touched while a claimed task holds the region (and so the render) open
            int ran = 0;
            bool first = true;
            for (;;) {
                std::uint64_t v = claim_.load(std::memory_order_acquire);
                int i = 0;
                bool got = false;
                for (;;) {
                    if (static_cast<std::uint32_t>(v >> 32) != seen) break;
                    i = static_cast<int>(v & 0xffffffffu);
                    if (i >= tasks) break;
                    if (claim_.compare_exchange_weak(v, v + 1, std::memory_order_acq_rel, std::memory_order_acquire)) {
                        got = true;
                        break;
                    }
                }
                if (!got) break;
                if (first) {
                    ex->niceSeen.store(niceOf(tid), std::memory_order_relaxed);
                    markCpu(*ex);
                    first = false;
                }
                (*fn)(i);
                ++ran;
            }
            if (ran > 0 && done_.fetch_add(ran, std::memory_order_acq_rel) + ran == tasks) {
                lk.lock();  // the caller may be between its check and its wait
                lk.unlock();
                doneCv_.notify_one();
            }
        }
    }

    std::mutex runM_, m_;
    std::condition_variable cv_, doneCv_;
    std::vector<std::thread> workers_;
    const std::function<void(int)>* fn_ = nullptr;
    Exec* ex_ = nullptr;
    std::atomic<std::uint64_t> claim_{0};
    std::atomic<int> done_{0};
    int tasks_ = 0, want_ = 0, nice_ = 0;
    int big_ = 0;
    std::uint32_t gen_ = 0;
};

// Rows [0, rows) in chunks (several per thread, taken dynamically, so a slow core does not hold the region up).
void parallelRows(int rows, Exec& ex, const std::function<void(int, int)>& job) {
    if (rows <= 0) return;
    const int threads = std::min(std::max(ex.threads, 1), kMaxThreads);
    const int chunks = threads == 1 ? 1 : std::min(rows, threads * 8);  // B33: 8 per thread (little cores balance)
    Pool::get().run(chunks, ex, [&](int i) {
        const int a = static_cast<int>(static_cast<long long>(rows) * i / chunks);
        const int b = static_cast<int>(static_cast<long long>(rows) * (i + 1) / chunks);
        if (b > a) job(a, b);
    });
}

// ------------------------------------------------------------------------------------------------ optics / kernel

double catCornerWidth(double f) { return 0.65 + 0.15 * std::min(std::max((f - 24.0) / 46.0, 0.0), 1.0); }
double catStrength(double n) { return std::min(std::max(std::log2(5.6 / n), 0.0), 1.0); }
bool caActive(double f, double n) { return std::fabs(f - 70.0) < 0.5 && n < 2.85; }

bool bladeInside(double x, double y, double r, double beta) {
    const double rho = std::hypot(x, y);
    if (rho == 0.0) return true;
    const double sector = 2.0 * kPi / kBlades;
    const double th = std::atan2(y, x) - kPi / 2.0;
    const double phi = th - sector * std::floor(th / sector) - kPi / kBlades;
    const double edge = r * (1.0 - beta * (1.0 - std::cos(kPi / kBlades) / std::cos(phi)));
    return rho <= edge;
}

bool bladeChord(double y, double r, double beta, double& xl, double& xr) {
    if (!bladeInside(0.0, y, r, beta)) return false;
    double ends[2];
    for (int s = 0; s < 2; ++s) {
        const double sgn = s == 0 ? 1.0 : -1.0;
        double lo = 0.0, hi = r + 1.0;
        for (int i = 0; i < 40; ++i) {
            const double mid = 0.5 * (lo + hi);
            if (bladeInside(sgn * mid, y, r, beta)) lo = mid;
            else hi = mid;
        }
        ends[s] = sgn * 0.5 * (lo + hi);
    }
    xl = ends[1];
    xr = ends[0];
    return true;
}

bool discChord(double y, double cx, double cy, double r, double& xl, double& xr) {
    const double dy = y - cy;
    if (std::fabs(dy) > r) return false;
    const double half = std::sqrt(r * r - dy * dy);
    xl = cx - half;
    xr = cx + half;
    return true;
}

struct Term {
    int dy, lo, hi;
    float cl, ch, w;  // coverage of lo and hi (lo == hi: cl only), weight
};

struct Kernel {
    std::vector<Term> terms;
    int k = 0;
};

// The blade chords at every sub-row of a radius (they do not depend on the tile; the cat's-eye discs do).
struct BladeRows {
    double r = 0, beta = 0;
    int k = 0;
    int shapes = 1;
    double scale[2] = {1.0, kRimInner};
    double weight[2] = {1.0, 0.0};
    // [shape][row][sub] -> valid, xl, xr
    std::vector<unsigned char> valid;
    std::vector<double> xl, xr;

    // rim: on when the disc's output radius (rOut, level radius x level) is at least kRimMinR (B31.1: by the output
    // radius, so the rim does not come and go with the level a layer is gathered at); rOut < 0: r is the output radius
    BladeRows(double r_, double beta_, double rOut = -1.0) : r(r_), beta(beta_) {
        k = static_cast<int>(std::ceil(r)) + 1;
        if ((rOut < 0 ? r : rOut) >= kRimMinR) {
            shapes = 2;
            weight[0] = 1.0 + kRim;
            weight[1] = -kRim;
        }
        const int rows = 2 * k + 1;
        const std::size_t n = static_cast<std::size_t>(shapes) * rows * 4;
        valid.assign(n, 0);
        xl.assign(n, 0.0);
        xr.assign(n, 0.0);
        static const double subs[4] = {-0.375, -0.125, 0.125, 0.375};
        for (int s = 0; s < shapes; ++s) {
            for (int dy = -k; dy <= k; ++dy) {
                for (int j = 0; j < 4; ++j) {
                    const std::size_t i = (static_cast<std::size_t>(s) * rows + (dy + k)) * 4 + j;
                    double a = 0, b = 0;
                    if (bladeChord(dy + subs[j], r * scale[s], beta, a, b)) {
                        valid[i] = 1;
                        xl[i] = a;
                        xr[i] = b;
                    }
                }
            }
        }
    }

    void build(double h, double ux, double uy, Kernel& out) const {
        static const double subs[4] = {-0.375, -0.125, 0.125, 0.375};
        const int rows = 2 * k + 1;
        struct Raw {
            int dy;
            double xl, xr, w;
        };
        std::vector<Raw> raw;
        raw.reserve(static_cast<std::size_t>(shapes * rows));
        for (int s = 0; s < shapes; ++s) {
            const double rs = r * scale[s], hs = h * scale[s];
            for (int dy = -k; dy <= k; ++dy) {
                int n = 0;
                double sl = 0, sr = 0;
                for (int j = 0; j < 4; ++j) {
                    const std::size_t i = (static_cast<std::size_t>(s) * rows + (dy + k)) * 4 + j;
                    if (!valid[i]) continue;
                    double a = xl[i], b = xr[i];
                    if (h > 0.0) {
                        bool ok = true;
                        for (int t = 0; t < 2 && ok; ++t) {
                            const double sg = t == 0 ? 1.0 : -1.0;
                            double c, d;
                            if (!discChord(dy + subs[j], sg * hs * ux, sg * hs * uy, rs, c, d)) {
                                ok = false;
                            } else {
                                a = std::max(a, c);
                                b = std::min(b, d);
                            }
                        }
                        if (!ok || b <= a) continue;
                    }
                    ++n;
                    sl += a;
                    sr += b;
                }
                if (n > 0) raw.push_back({dy, sl / n, sr / n, weight[s] * n / 4.0});
            }
        }
        double total = 0;
        for (const Raw& t : raw) total += t.w * (t.xr - t.xl);
        out.k = k;
        out.terms.clear();
        for (const Raw& t : raw) {
            Term m;
            m.dy = t.dy;
            m.lo = static_cast<int>(std::floor(t.xl + 0.5));
            m.hi = std::max(m.lo, static_cast<int>(std::ceil(t.xr - 0.5)));
            auto cov = [&](int dx) { return std::max(0.0, std::min(dx + 0.5, t.xr) - std::max(dx - 0.5, t.xl)); };
            m.cl = static_cast<float>(cov(m.lo));
            m.ch = m.hi > m.lo ? static_cast<float>(cov(m.hi)) : 0.0f;
            m.w = static_cast<float>(t.w / total);
            out.terms.push_back(m);
        }
    }
};

// ------------------------------------------------------------------------------------------------ tone

// log2 from the exponent bits and a 2048-entry mantissa table (linear interpolation, error < 1e-7).
class FastLog2 {
public:
    FastLog2() {
        for (int i = 0; i <= kN; ++i) t_[i] = static_cast<float>(std::log2(1.0 + static_cast<double>(i) / kN));
    }
    float operator()(float x) const {
        std::uint32_t b;
        std::memcpy(&b, &x, sizeof b);
        const int e = static_cast<int>((b >> 23) & 0xff) - 127;
        const std::uint32_t m = b & 0x7fffff;
        const std::uint32_t i = m >> (23 - kBits);
        const float f = static_cast<float>(m & ((1u << (23 - kBits)) - 1)) * (1.0f / static_cast<float>(1u << (23 - kBits)));
        return static_cast<float>(e) + t_[i] + (t_[i + 1] - t_[i]) * f;
    }

private:
    static constexpr int kBits = 11, kN = 1 << kBits;
    float t_[kN + 1];
};

struct Curve {
    const float* t;
    int n;
    float lo, hi, floor_, step_;
    std::shared_ptr<FastLog2> log2_;
    explicit Curve(const BokehTone& s) : t(s.curve), n(s.curvePoints), lo(s.curveLo), hi(s.curveHi), log2_(std::make_shared<FastLog2>()) {
        floor_ = std::exp2(lo);
        step_ = (n - 1) / (hi - lo);
    }
    float operator()(float x) const {
        if (!(x > 0.0f)) return 0.0f;
        if (x < floor_) return std::min(x / floor_ * t[0], 1.0f);
        const float f = ((*log2_)(x) - lo) * step_;
        if (f >= static_cast<float>(n - 1)) return std::min(std::max(t[n - 1], 0.0f), 1.0f);
        const int i = static_cast<int>(f);
        const float u = f - static_cast<float>(i);
        return std::min(std::max(t[i] + (t[i + 1] - t[i]) * u, 0.0f), 1.0f);
    }
};

// B31.1: the curve as one table on the float's exponent and top 7 mantissa bits (32768 nodes, linear in x between
// them: relative node spacing 1/128, error far below one 8-bit step), for the per-pixel re-apply.
class ToneLut {
public:
    explicit ToneLut(const Curve& c) : ToneLut([&c](float x) { return c(x); }, 0) {}
    // B33: any function of a positive float on the same grid (0 at and below 0), e.g. the SDR luminance or the gain of
    // a linear luma, so the per-pixel HDR continuation needs no pow / log2.
    template <typename F>
    ToneLut(F f, int) : t_(kN + 1) {
        for (std::uint32_t i = 0; i <= kN; ++i) {
            const std::uint32_t b = std::min<std::uint32_t>(i, kN - 1) << 16;
            float x;
            std::memcpy(&x, &b, sizeof x);
            t_[i] = i == kN ? t_[kN - 1] : (std::isfinite(x) ? f(x) : f(std::numeric_limits<float>::max()));
        }
    }
    ToneLut() : t_(2, 0.0f) {}
    float operator()(float x) const {
        if (!(x > 0.0f)) return 0.0f;
        std::uint32_t b;
        std::memcpy(&b, &x, sizeof b);
        const std::uint32_t i = b >> 16;
        if (i >= kN - 1) return t_[kN - 1];
        const float f = static_cast<float>(b & 0xffffu) * (1.0f / 65536.0f);
        return t_[i] + (t_[i + 1] - t_[i]) * f;
    }

private:
    static constexpr std::uint32_t kN = 1u << 15;  // sign 0, 8 exponent bits, 7 mantissa bits
    std::vector<float> t_;
};

double srgbDecode(double v) {
    v = std::min(std::max(v, 0.0), 1.0);
    return v <= 0.04045 ? v / 12.92 : std::pow((v + 0.055) / 1.055, 2.4);
}

std::vector<float> inverseTable(const BokehTone& s) {
    const int n = s.curvePoints;
    std::vector<double> env(static_cast<std::size_t>(n)), grid(static_cast<std::size_t>(n));
    double run = -std::numeric_limits<double>::infinity();
    for (int i = 0; i < n; ++i) {
        run = std::max(run, static_cast<double>(s.curve[i]));
        env[static_cast<std::size_t>(i)] = run + i * 1e-9;
        grid[static_cast<std::size_t>(i)] = s.curveLo + (static_cast<double>(s.curveHi) - s.curveLo) * i / (n - 1);
    }
    std::vector<float> out(kInvPoints + 1);
    int i = 0;
    for (int j = 0; j <= kInvPoints; ++j) {
        const double v = static_cast<double>(j) / kInvPoints;
        double x;
        if (v <= env[0]) {
            x = (env[0] > 0 ? v / env[0] : 1.0) * std::exp2(static_cast<double>(s.curveLo));
        } else if (v >= env[static_cast<std::size_t>(n - 1)]) {
            x = std::exp2(static_cast<double>(s.curveHi));
        } else {
            while (i < n - 2 && env[static_cast<std::size_t>(i + 1)] <= v) ++i;
            const double e = grid[i] + (grid[i + 1] - grid[i]) * (v - env[i]) / (env[i + 1] - env[i]);
            x = std::exp2(e);
        }
        out[static_cast<std::size_t>(j)] = static_cast<float>(x);
    }
    return out;
}

inline float invAt(const std::vector<float>& inv, float v) {
    v = std::min(std::max(v, 0.0f), 1.0f) * kInvPoints;
    const int j = std::min(static_cast<int>(v), kInvPoints - 1);
    return inv[static_cast<std::size_t>(j)] + (inv[static_cast<std::size_t>(j) + 1] - inv[static_cast<std::size_t>(j)]) * (v - j);
}

// Bilinear resize sampling plan (half-pixel centres, clamped): per output index, i0, i1, weight.
struct Axis {
    std::vector<int> i0, i1;
    std::vector<float> w;
    void plan(int src, int dst) {
        i0.resize(static_cast<std::size_t>(dst));
        i1.resize(static_cast<std::size_t>(dst));
        w.resize(static_cast<std::size_t>(dst));
        for (int o = 0; o < dst; ++o) {
            double f = (o + 0.5) * src / dst - 0.5;
            f = std::min(std::max(f, 0.0), static_cast<double>(src - 1));
            const int a = std::min(static_cast<int>(std::floor(f)), src - 1);
            i0[static_cast<std::size_t>(o)] = a;
            i1[static_cast<std::size_t>(o)] = std::min(a + 1, src - 1);
            w[static_cast<std::size_t>(o)] = static_cast<float>(f - a);
        }
    }
    // Level up-sampling: x_level = (x + 0.5) / q - 0.5
    void planUp(int lvl, int dst, int q) {
        i0.resize(static_cast<std::size_t>(dst));
        i1.resize(static_cast<std::size_t>(dst));
        w.resize(static_cast<std::size_t>(dst));
        for (int o = 0; o < dst; ++o) {
            double f = (o + 0.5) / q - 0.5;
            f = std::min(std::max(f, 0.0), static_cast<double>(lvl - 1));
            const int a = std::min(static_cast<int>(std::floor(f)), lvl - 1);
            i0[static_cast<std::size_t>(o)] = a;
            i1[static_cast<std::size_t>(o)] = std::min(a + 1, lvl - 1);
            w[static_cast<std::size_t>(o)] = static_cast<float>(f - a);
        }
    }
};

std::vector<float> resizeMap(const float* src, int sw, int sh, int dw, int dh) {
    Axis ax, ay;
    ax.plan(sw, dw);
    ay.plan(sh, dh);
    std::vector<float> out(static_cast<std::size_t>(dw) * dh);
    for (int y = 0; y < dh; ++y) {
        const float* r0 = src + static_cast<std::size_t>(ay.i0[y]) * sw;
        const float* r1 = src + static_cast<std::size_t>(ay.i1[y]) * sw;
        const float wy = ay.w[y];
        for (int x = 0; x < dw; ++x) {
            const float wx = ax.w[x];
            const float a = r0[ax.i0[x]] * (1 - wx) + r0[ax.i1[x]] * wx;
            const float b = r1[ax.i0[x]] * (1 - wx) + r1[ax.i1[x]] * wx;
            out[static_cast<std::size_t>(y) * dw + x] = a * (1 - wy) + b * wy;
        }
    }
    return out;
}

double pct(const float* a, std::size_t n, double q) {
    std::vector<float> s(a, a + n);
    const std::size_t k = static_cast<std::size_t>(std::floor(q * (n - 1) + 0.5));
    std::nth_element(s.begin(), s.begin() + static_cast<std::ptrdiff_t>(k), s.end());
    return s[k];
}

double focusSample(const float* m, int w, int h, double fx, double fy) {
    int r = std::max(1, static_cast<int>(std::lround(kFocusWin * std::max(w, h))));
    r = std::min(r, std::min((w - 1) / 2, (h - 1) / 2));
    const int cx = std::min(std::max(static_cast<int>(std::floor(fx * w)), r), w - 1 - r);
    const int cy = std::min(std::max(static_cast<int>(std::floor(fy * h)), r), h - 1 - r);
    std::vector<float> win;
    for (int y = cy - r; y <= cy + r; ++y)
        for (int x = cx - r; x <= cx + r; ++x) win.push_back(m[static_cast<std::size_t>(y) * w + x]);
    const std::size_t k = (win.size() - 1) / 2;
    std::nth_element(win.begin(), win.begin() + static_cast<std::ptrdiff_t>(k), win.end());
    return win[k];
}

double smoothstep(double a, double b, double x) {
    const double t = std::min(std::max((x - a) / (b - a), 0.0), 1.0);
    return t * t * (3 - 2 * t);
}

double ladderRadius(int k) {
    if (k <= 0) return 0.0;
    if (k <= kLadderFine) return std::exp2((k - 1) / 2.0);
    return std::exp2(3.5) * std::exp2((k - kLadderFine) / 4.0);
}

int ladderMax(double cap) {
    int k = 1;
    while (ladderRadius(k) < cap) ++k;
    return k;
}

// (2r+1)^2 mean, clamped window (divided by the pixels inside), on nc interleaved float channels at once, in place
// (B33: one horizontal and one
// vertical region per call instead of three per channel; the guided filter's 33 single-channel passes become 1 + 3 x 2).
// Separable running sums in double, the stored sums and means in float.
template <int NC>
void boxRowsH(int w, int r, const float* s, float* o) {
    double run[NC];
    for (int c = 0; c < NC; ++c) run[c] = 0.0;
    for (int x = 0; x < std::min(r, w); ++x)
        for (int c = 0; c < NC; ++c) run[c] += s[x * NC + c];
    // the interior (both window ends inside) without branches
    const int xa = std::min(r + 1, w), xb = std::max(xa, w - r);
    for (int x = 0; x < xa; ++x) {
        if (x + r < w)
            for (int c = 0; c < NC; ++c) run[c] += s[(x + r) * NC + c];
        if (x - r - 1 >= 0)
            for (int c = 0; c < NC; ++c) run[c] -= s[(x - r - 1) * NC + c];
        for (int c = 0; c < NC; ++c) o[x * NC + c] = static_cast<float>(run[c]);
    }
    for (int x = xa; x < xb; ++x) {
        const float* ad = s + (x + r) * NC;
        const float* sb = s + (x - r - 1) * NC;
        for (int c = 0; c < NC; ++c) {
            run[c] += static_cast<double>(ad[c]) - static_cast<double>(sb[c]);
            o[x * NC + c] = static_cast<float>(run[c]);
        }
    }
    for (int x = xb; x < w; ++x) {
        if (x + r < w)
            for (int c = 0; c < NC; ++c) run[c] += s[(x + r) * NC + c];
        if (x - r - 1 >= 0)
            for (int c = 0; c < NC; ++c) run[c] -= s[(x - r - 1) * NC + c];
        for (int c = 0; c < NC; ++c) o[x * NC + c] = static_cast<float>(run[c]);
    }
}

void boxMulti(int w, int h, int r, int nc, std::vector<float>& buf, std::vector<float>& tmp, Exec& ex) {
    tmp.resize(buf.size());
    parallelRows(h, ex, [&](int a, int b) {
        for (int y = a; y < b; ++y) {
            const float* s = buf.data() + static_cast<std::size_t>(y) * w * nc;
            float* o = tmp.data() + static_cast<std::size_t>(y) * w * nc;
            if (nc == 9) {
                boxRowsH<9>(w, r, s, o);
            } else {
                boxRowsH<4>(w, r, s, o);
            }
        }
    });
    const int sw = 32;  // pixels per column strip
    const int strips = (w + sw - 1) / sw;
    parallelRows(strips, ex, [&](int a, int b) {
        std::vector<double> run(static_cast<std::size_t>(sw) * nc);
        std::vector<float> invw(static_cast<std::size_t>(sw));
        for (int sIdx = a; sIdx < b; ++sIdx) {
            const int x0 = sIdx * sw, x1 = std::min(x0 + sw, w);
            const int e0 = x0 * nc, n = (x1 - x0) * nc;
            for (int x = x0; x < x1; ++x) invw[static_cast<std::size_t>(x - x0)] = static_cast<float>(std::min(x + r + 1, w) - std::max(x - r, 0));
            std::fill(run.begin(), run.end(), 0.0);
            const std::size_t row = static_cast<std::size_t>(w) * nc;
            for (int y = 0; y < std::min(r, h); ++y) {
                const float* t = tmp.data() + y * row + e0;
                for (int e = 0; e < n; ++e) run[static_cast<std::size_t>(e)] += t[e];
            }
            for (int y = 0; y < h; ++y) {
                if (y + r < h) {
                    const float* t = tmp.data() + (y + r) * row + e0;
                    for (int e = 0; e < n; ++e) run[static_cast<std::size_t>(e)] += t[e];
                }
                if (y - r - 1 >= 0) {
                    const float* t = tmp.data() + (y - r - 1) * row + e0;
                    for (int e = 0; e < n; ++e) run[static_cast<std::size_t>(e)] -= t[e];
                }
                const double hy = std::min(y + r + 1, h) - std::max(y - r, 0);
                float* o = buf.data() + y * row + e0;
                for (int x = 0; x < x1 - x0; ++x) {
                    const double inv = 1.0 / (hy * invw[static_cast<std::size_t>(x)]);
                    for (int c = 0; c < nc; ++c) o[x * nc + c] = static_cast<float>(run[static_cast<std::size_t>(x) * nc + c] * inv);
                }
            }
        }
    });
}

// ------------------------------------------------------------------------------------------------ the still

struct Still {
    std::uint8_t* rgba = nullptr;
    float* rgb = nullptr;
    std::size_t stride = 0;  // bytes (rgba) or floats (rgb)
    int w = 0, h = 0;
    float enc(int x, int y, int c) const {
        if (rgba != nullptr) return rgba[static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * 4 + c] * (1.0f / 255.0f);
        return rgb[static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * 3 + c];
    }
};

std::string radiusMapImpl(const Still& im, const BokehDepth& d, const BokehParams& p, std::vector<float>& map, int& ww, int& hh,
                          BokehStats& st, Exec& ex, std::vector<unsigned char>* excl = nullptr) {
    const int w = im.w, h = im.h;
    const int fw = std::max(1, (std::max(w, h) + p.workMax - 1) / p.workMax);
    ww = (w + fw - 1) / fw;
    hh = (h + fw - 1) / fw;
    // guide: the encoded RGB box-averaged to the working grid (partial edge boxes)
    std::vector<float> guide[3];
    {
        const auto tg = Clock::now();
        std::vector<double> acc(static_cast<std::size_t>(ww) * hh * 3, 0.0), cnt(static_cast<std::size_t>(ww) * hh, 0.0);
        parallelRows(hh, ex, [&](int ga, int gb) {
            if (im.rgba != nullptr) {
                // B33: RGBA in integer sums per cell row (exact), then one division per cell
                std::vector<std::uint32_t> si(static_cast<std::size_t>(ww) * 3);
                for (int gy = ga; gy < gb; ++gy) {
                    std::fill(si.begin(), si.end(), 0u);
                    const int ya = gy * fw, yb = std::min(ya + fw, h);
                    for (int y = ya; y < yb; ++y) {
                        const std::uint8_t* px = im.rgba + static_cast<std::size_t>(y) * im.stride;
                        for (int gx = 0; gx < ww; ++gx) {
                            std::uint32_t r = 0, g = 0, b = 0;
                            for (int x = gx * fw; x < std::min(gx * fw + fw, w); ++x) {
                                r += px[x * 4];
                                g += px[x * 4 + 1];
                                b += px[x * 4 + 2];
                            }
                            si[static_cast<std::size_t>(gx) * 3] += r;
                            si[static_cast<std::size_t>(gx) * 3 + 1] += g;
                            si[static_cast<std::size_t>(gx) * 3 + 2] += b;
                        }
                    }
                    for (int gx = 0; gx < ww; ++gx) {
                        const std::size_t i = static_cast<std::size_t>(gy) * ww + gx;
                        for (int c = 0; c < 3; ++c) acc[i * 3 + c] = si[static_cast<std::size_t>(gx) * 3 + c] * (1.0 / 255.0);
                        cnt[i] = static_cast<double>((yb - ya) * (std::min(gx * fw + fw, w) - gx * fw));
                    }
                }
                return;
            }
            for (int y = ga * fw; y < std::min(gb * fw, h); ++y) {
                const int gy = y / fw;
                for (int x = 0; x < w; ++x) {
                    const std::size_t i = static_cast<std::size_t>(gy) * ww + x / fw;
                    for (int c = 0; c < 3; ++c) acc[i * 3 + c] += im.enc(x, y, c);
                    cnt[i] += 1.0;
                }
            }
        });
        st.guideMs += msSince(tg);
        for (int c = 0; c < 3; ++c) {
            guide[c].resize(cnt.size());
            for (std::size_t i = 0; i < cnt.size(); ++i) guide[c][i] = static_cast<float>(acc[i * 3 + c] / cnt[i]);
        }
    }
    const std::size_t dn = static_cast<std::size_t>(d.width) * d.height;
    const double rf = focusSample(d.depth, d.width, d.height, p.focusX, p.focusY);
    const double rbg = pct(d.depth, dn, kBgPct);
    const double ds = 1.0 / p.focusM;
    const double dfar = (p.farM <= 0.0f || p.farM <= p.focusM) ? 0.0 : 1.0 / p.farM;
    const double a = (ds - dfar) / std::max(rf - rbg, kMinSpan);
    const std::vector<float> rw = resizeMap(d.depth, d.width, d.height, ww, hh);
    const double f = p.focalMm;
    const double base = f * f / (p.aperture * (p.focusM * 1000.0 - f));
    const double kp = bokehPhoneFactor(p.aperture, p.phoneN);
    const double cap = p.maxCoc * w / 2.0;
    std::vector<double> rho(static_cast<std::size_t>(ww) * hh);
    for (std::size_t i = 0; i < rho.size(); ++i) {
        const double dd = std::max(ds + a * (rw[i] - rf), 0.0);
        double dsd = ds - dd;
        // B33.1: the in-focus band (the phone's own depth of field at close range) comes off the defocus
        // B33.2: eased in over a second band width (C1: (x - b)^2 / 2b up to 2b, then x - 1.5 b) instead of a hard knee, so
        // the blur grows gradually with depth from the band's edge
        if (p.focusBandD > 0.0f) {
            const double bd = p.focusBandD, x = std::fabs(dsd);
            const double e = x <= bd ? 0.0 : (x <= 2.0 * bd ? (x - bd) * (x - bd) / (2.0 * bd) : x - 1.5 * bd);
            dsd = std::copysign(e, dsd);
        }
        const double b = base * dsd / ds * kp;
        rho[i] = std::min(std::max(b / kFfWidthMm * w / 2.0, -cap), cap);
    }
    st.onPerson = false;
    if (d.mask != nullptr && focusSample(d.mask, d.width, d.height, p.focusX, p.focusY) >= 0.5) {
        st.onPerson = true;
        const std::vector<float> mw = resizeMap(d.mask, d.width, d.height, ww, hh);
        for (std::size_t i = 0; i < rho.size(); ++i) {
            const double m = mw[i] * (1.0 - smoothstep(kPersonLo, kPersonHi, std::fabs(rw[i] - rf)));
            rho[i] *= 1.0 - std::min(std::max(m, 0.0), 1.0);
        }
    }
    const int gr = std::max(1, static_cast<int>(std::floor(2.0 * std::max(static_cast<double>(ww) / d.width, static_cast<double>(hh) / d.height) + 0.5)));
    map.resize(rho.size());
    float mx = 0;
    if (!p.refine) {
        for (std::size_t i = 0; i < rho.size(); ++i) map[i] = static_cast<float>(rho[i]);
    } else {
        // certainty: low on depth edges and on an undecided person mask (depth grid), up-sampled to the working grid
        std::vector<float> cert(dn);
        for (int y = 0; y < d.height; ++y)
            for (int x = 0; x < d.width; ++x) {
                auto at = [&](int xx, int yy) {
                    xx = std::min(std::max(xx, 0), d.width - 1);
                    yy = std::min(std::max(yy, 0), d.height - 1);
                    return static_cast<double>(d.depth[static_cast<std::size_t>(yy) * d.width + xx]);
                };
                const double gx = (at(x + 1, y) - at(x - 1, y)) * 0.5, gy = (at(x, y + 1) - at(x, y - 1)) * 0.5;
                double c = 1.0 - std::min(std::max(std::sqrt(gx * gx + gy * gy) / kCertGrad, 0.0), 1.0);
                const std::size_t i = static_cast<std::size_t>(y) * d.width + x;
                if (st.onPerson) c = std::min(c, 1.0 - 4.0 * d.mask[i] * (1.0 - static_cast<double>(d.mask[i])));
                if (d.confMap != nullptr) c = std::min(c, static_cast<double>(d.confMap[i]));
                cert[i] = static_cast<float>(c);
            }
        std::vector<float> cw = resizeMap(cert.data(), d.width, d.height, ww, hh);
        for (float& v : cw) v = std::min(std::max(v, 0.0f), 1.0f);
        // He et al. colour guided filter on p = rho / cap, c p and c (the guide's inverse covariance shared). B33: fused
        // multi-channel float box passes (guide moments 9 channels; per p: mean p and mean I p, then mean a and b).
        const auto tgf = Clock::now();
        const std::size_t n = rho.size();
        const auto pfor = [&](const std::function<void(std::size_t, std::size_t)>& f) {
            parallelRows(hh, ex, [&](int ra, int rb) { f(static_cast<std::size_t>(ra) * ww, static_cast<std::size_t>(rb) * ww); });
        };
        std::vector<float> tmp;
        // mi (3) then the symmetric inverse of (Sigma + eps U): 00 01 02 11 12 22 (6), per pixel
        std::vector<float> stat(n * 9);
        pfor([&](std::size_t i0, std::size_t i1) {
            for (std::size_t i = i0; i < i1; ++i) {
                const float g0 = guide[0][i], g1 = guide[1][i], g2 = guide[2][i];
                float* o = stat.data() + i * 9;
                o[0] = g0;
                o[1] = g1;
                o[2] = g2;
                o[3] = g0 * g0;
                o[4] = g0 * g1;
                o[5] = g0 * g2;
                o[6] = g1 * g1;
                o[7] = g1 * g2;
                o[8] = g2 * g2;
            }
        });
        boxMulti(ww, hh, gr, 9, stat, tmp, ex);
        std::vector<float>().swap(tmp);
        pfor([&](std::size_t i0, std::size_t i1) {
            for (std::size_t i = i0; i < i1; ++i) {
                float* o = stat.data() + i * 9;
                const double m0 = o[0], m1 = o[1], m2 = o[2];
                const double a00 = o[3] - m0 * m0 + kGfEps, a01 = o[4] - m0 * m1, a02 = o[5] - m0 * m2;
                const double a11 = o[6] - m1 * m1 + kGfEps, a12 = o[7] - m1 * m2, a22 = o[8] - m2 * m2 + kGfEps;
                const double c00 = a11 * a22 - a12 * a12, c01 = a02 * a12 - a01 * a22, c02 = a01 * a12 - a02 * a11;
                const double c11 = a00 * a22 - a02 * a02, c12 = a01 * a02 - a00 * a12, c22 = a00 * a11 - a01 * a01;
                const double det = a00 * c00 + a01 * c01 + a02 * c02;
                o[3] = static_cast<float>(c00 / det);
                o[4] = static_cast<float>(c01 / det);
                o[5] = static_cast<float>(c02 / det);
                o[6] = static_cast<float>(c11 / det);
                o[7] = static_cast<float>(c12 / det);
                o[8] = static_cast<float>(c22 / det);
            }
        });
        std::vector<float> buf(n * 4);
        auto gf = [&](auto pf) {
            pfor([&](std::size_t i0, std::size_t i1) {
                for (std::size_t i = i0; i < i1; ++i) {
                    const double pv = pf(i);
                    float* o = buf.data() + i * 4;
                    o[0] = static_cast<float>(pv);
                    o[1] = static_cast<float>(static_cast<double>(guide[0][i]) * pv);
                    o[2] = static_cast<float>(static_cast<double>(guide[1][i]) * pv);
                    o[3] = static_cast<float>(static_cast<double>(guide[2][i]) * pv);
                }
            });
            boxMulti(ww, hh, gr, 4, buf, tmp, ex);
            pfor([&](std::size_t i0, std::size_t i1) {
                for (std::size_t i = i0; i < i1; ++i) {
                    const float* st9 = stat.data() + i * 9;
                    float* o = buf.data() + i * 4;
                    const double m0 = st9[0], m1 = st9[1], m2 = st9[2], mpv = o[0];
                    const double v0 = o[1] - m0 * mpv, v1 = o[2] - m1 * mpv, v2 = o[3] - m2 * mpv;
                    const double x0 = st9[3] * v0 + st9[4] * v1 + st9[5] * v2;
                    const double x1 = st9[4] * v0 + st9[6] * v1 + st9[7] * v2;
                    const double x2 = st9[5] * v0 + st9[7] * v1 + st9[8] * v2;
                    o[0] = static_cast<float>(x0);
                    o[1] = static_cast<float>(x1);
                    o[2] = static_cast<float>(x2);
                    o[3] = static_cast<float>(mpv - (x0 * m0 + x1 * m1 + x2 * m2));
                }
            });
            boxMulti(ww, hh, gr, 4, buf, tmp, ex);
            std::vector<float> q(n);
            pfor([&](std::size_t i0, std::size_t i1) {
                for (std::size_t i = i0; i < i1; ++i) {
                    const float* o = buf.data() + i * 4;
                    q[i] = static_cast<float>(static_cast<double>(o[3]) + static_cast<double>(o[0]) * guide[0][i] +
                                              static_cast<double>(o[1]) * guide[1][i] + static_cast<double>(o[2]) * guide[2][i]);
                }
            });
            return q;
        };
        const std::vector<float> qp = gf([&](std::size_t i) { return rho[i] / cap; });
        const std::vector<float> qcp = gf([&](std::size_t i) { return cw[i] * rho[i] / cap; });
        const std::vector<float> qc = gf([&](std::size_t i) { return static_cast<double>(cw[i]); });
        pfor([&](std::size_t i0, std::size_t i1) {
            for (std::size_t i = i0; i < i1; ++i) {
                const double t = smoothstep(kCertLo, kCertHi, qc[i]);
                const double q = t * qcp[i] / std::max(static_cast<double>(qc[i]), kCertLo) + (1.0 - t) * qp[i];
                map[i] = static_cast<float>(std::min(std::max(q * cap, -cap), cap));
            }
        });
        st.guidedMs = msSince(tgf);
    }
    for (std::size_t i = 0; i < rho.size(); ++i) mx = std::max(mx, std::fabs(map[i]));
    if (excl != nullptr && p.refine) {
        // B33.1 (behind_exclusion in the reference): behind cells within 2 gr cells of a sharp subject cell more than
        // kExclStep nearer than themselves, or blurred by kExclBlur px or more, take the background fill's colour (1); behind cells with no subject cell
        // within that window are the fill's sources (2). Separable square max filter of the subject's depth, rows in
        // parallel (a running window over a monotone deque per row / column).
        const auto tx = Clock::now();
        const int e = 2 * gr;
        const float neg = -1e30f;
        std::vector<float> fd(map.size()), tmpm(map.size());
        bool anySubj = false;
        for (std::size_t i = 0; i < map.size(); ++i) {
            const bool s = std::fabs(map[i]) < kExclSharp && rw[i] >= rf - kExclStep;
            fd[i] = s ? rw[i] : neg;
            anySubj = anySubj || s;
        }
        excl->assign(map.size(), 0);
        // the max of v[0..n) over [i - e, i + e] (clamped), strided
        const auto slideMax = [e](const float* v, std::ptrdiff_t stride, int n, float* o, std::vector<int>& dq) {
            dq.clear();
            std::size_t head = 0;
            int next = 0;
            for (int i = 0; i < n; ++i) {
                for (; next < n && next <= i + e; ++next) {
                    while (dq.size() > head && v[dq.back() * stride] <= v[next * stride]) dq.pop_back();
                    dq.push_back(next);
                }
                while (dq[head] < i - e) ++head;
                o[i * stride] = v[dq[head] * stride];
            }
        };
        int nEx = 0;
        if (anySubj) {
            parallelRows(hh, ex, [&](int a, int b) {
                std::vector<int> dq;
                for (int y = a; y < b; ++y)
                    slideMax(fd.data() + static_cast<std::size_t>(y) * ww, 1, ww, tmpm.data() + static_cast<std::size_t>(y) * ww, dq);
            });
            parallelRows(ww, ex, [&](int a, int b) {
                std::vector<int> dq;
                for (int x = a; x < b; ++x) slideMax(tmpm.data() + x, ww, hh, fd.data() + x, dq);
            });
            for (std::size_t i = 0; i < map.size(); ++i) {
                const float m = fd[i];
                if (map[i] >= kExclSharp && m > neg && (static_cast<double>(m) - rw[i] > kExclStep || map[i] >= kExclBlur)) {
                    (*excl)[i] = 1;
                    ++nEx;
                } else if (map[i] >= kExclSharp && !(m > neg)) {
                    (*excl)[i] = 2;
                }
            }
        } else {
            for (std::size_t i = 0; i < map.size(); ++i)
                if (map[i] >= kExclSharp) (*excl)[i] = 2;
        }
        st.excludedCells = nEx;
        st.exclMs = msSince(tx);
    }
    // the guided filter's float maps (3 guide, 9 means/inverse, 4 + 4 box channels, 3 results, certainty) and rho
    st.peakBytes = std::max(st.peakBytes, static_cast<double>(rho.size()) * (24.0 * 4 + 8));
    st.rFocus = static_cast<float>(rf);
    st.rBg = static_cast<float>(rbg);
    st.scale = static_cast<float>(a);
    st.capRadius = static_cast<float>(cap);
    st.workW = ww;
    st.workH = hh;
    st.gfRadius = gr;
    st.maxRadius = mx;
    st.phoneFactor = static_cast<float>(kp);
    return "";
}

// ------------------------------------------------------------------------------------------------ render

struct Layer {
    int k;
    double R;
    int q;
    double r;
    std::unique_ptr<BladeRows> blade;
};

// B31.1: the level kernel's radius. The box down-sample (variance q^2 / 12) and the bilinear up-sample (q^2 / 6) widen
// a disc gathered at level q by q^2 / 4 per axis; a uniform disc of radius R has R^2 / 4, so the level disc is shrunk
// to keep the rendered disc's second moment: r = sqrt((R / q)^2 - 1) for q > 1.
double levelRadius(double rk, int q) {
    const double r = rk / q;
    return q > 1 ? std::sqrt(std::max(r * r - 1.0, 0.25 * r * r)) : r;
}

int levelOf(double rk) {
    int q = 1;
    while (rk / (2 * q) >= kR0) q *= 2;
    return q;
}

// Level-resolution rows [y0, y0 + rows) of width wl, padded by pad zero pixels each side, nc floats per pixel
// (premultiplied r, g, b, then one alpha (nc 4) or one alpha per colour lane (nc 6, the CA case)), with flags on the
// 32 x 32 tiles (global tile grid) that hold anything. Kept all-zero between uses: clear() re-zeroes only the flagged
// tiles, so a sparse layer costs what it covers.
struct TileBuf {
    int y0 = 0, rows = 0, cap = 0, wl = 0, pad = 0, tilesX = 0, ty0 = 0, tyN = 0, nc = 4;
    std::vector<float> v;
    std::vector<unsigned char> flag;
    void init(int y0_, int rows_, int wl_, int pad_, int nc_) {
        wl = wl_;
        pad = pad_;
        cap = rows_;
        nc = nc_;
        v.assign(static_cast<std::size_t>(rows_) * (wl + 2 * pad) * nc, 0.0f);
        tilesX = (wl + kTile - 1) / kTile;
        rebase(y0_, rows_);
    }
    // New row range on the same (all-zero) storage.
    void rebase(int y0_, int rows_) {
        y0 = y0_;
        rows = std::min(rows_, cap);
        ty0 = y0 / kTile;
        tyN = rows > 0 ? (y0 + rows - 1) / kTile - ty0 + 1 : 0;
        flag.assign(static_cast<std::size_t>(std::max(tyN, 0)) * tilesX, 0);
    }
    float* row(int y) { return v.data() + (static_cast<std::size_t>(y - y0) * (wl + 2 * pad) + pad) * nc; }
    const float* row(int y) const { return v.data() + (static_cast<std::size_t>(y - y0) * (wl + 2 * pad) + pad) * nc; }
    void mark(int x, int y) { __atomic_store_n(&flag[static_cast<std::size_t>(y / kTile - ty0) * tilesX + x / kTile], 1, __ATOMIC_RELAXED); }
    bool tile(int tx, int ty) const {
        if (tx < 0 || tx >= tilesX || ty < ty0 || ty >= ty0 + tyN) return false;
        return flag[static_cast<std::size_t>(ty - ty0) * tilesX + tx] != 0;
    }
    bool any() const {
        for (unsigned char f : flag)
            if (f) return true;
        return false;
    }
    template <typename F>
    void forTiles(F f) {
        for (int t = 0; t < tyN; ++t)
            for (int tx = 0; tx < tilesX; ++tx)
                if (flag[static_cast<std::size_t>(t) * tilesX + tx]) {
                    const int ya = std::max((ty0 + t) * kTile, y0), yb = std::min((ty0 + t + 1) * kTile, y0 + rows);
                    f(tx * kTile, std::min((tx + 1) * kTile, wl), ya, yb);
                }
    }
    void clear() {
        forTiles([&](int xa, int xb, int ya, int yb) {
            for (int y = ya; y < yb; ++y) std::fill(row(y) + static_cast<std::size_t>(xa) * nc, row(y) + static_cast<std::size_t>(xb) * nc, 0.0f);
        });
        std::fill(flag.begin(), flag.end(), 0);
    }
    double bytes() const { return static_cast<double>(v.size()) * sizeof(float); }
};

// B33.2: the signed radius map on the working grid (output px of the rendered still), kept for the matte composite.
struct MapOut {
    std::vector<float> map;
    int w = 0, h = 0, fw = 1;
};

class Renderer {
public:
    Renderer(const Still& im, const BokehTone& tone, const BokehParams& p, BokehStats& st, Exec& ex, MapOut* mo = nullptr)
        : im_(im), tone_(tone), curve_(tone), toneLut_(curve_), p_(p), st_(st), ex_(ex), mapOut_(mo) {}

    std::string run(const BokehDepth& d) {
        const auto t0 = Clock::now();
        std::string err = radiusMapImpl(im_, d, p_, map_, mw_, mh_, st_, ex_, &excl_);
        if (!err.empty()) return err;
        w_ = im_.w;
        h_ = im_.h;
        fw_ = std::max(1, (std::max(w_, h_) + p_.workMax - 1) / p_.workMax);
        kmax_ = ladderMax(st_.capRadius);
        if (kmax_ > 62) return "blur cap too large";
        ca_ = caActive(p_.focalMm, p_.aperture);
        nc_ = ca_ ? 6 : 4;
        beta_ = bokehBladeBeta(p_.aperture);
        tiled_ = catStrength(p_.aperture) > 0;
        hd_ = std::hypot(static_cast<double>(w_), static_cast<double>(h_)) / 2.0;
        st_.kmax = kmax_;
        st_.ca = ca_;
        st_.beta = static_cast<float>(beta_);
        for (int k = 0; k <= kmax_ + 1; ++k) {
            rad_.push_back(ladderRadius(k));
            rad2_.push_back(rad_.back() * rad_.back());
        }
        const auto tu = Clock::now();
        // the full-resolution signed radius, 1/64 px (int16; see the reference), bilinear from the working grid, and per
        // 32 x 32 tile of the still exactly the layers its pixels feed on any lane (floor(u) and floor(u) + 1 of the
        // lowest and highest lane) and whether it holds a pixel in front of the focus plane. B33: one pass over tile rows
        // (the radius is written and read while hot), the layer bits of each |q| from a table.
        Axis mx, my;
        mx.plan(mw_, w_);
        my.plan(mh_, h_);
        radQ_.resize(static_cast<std::size_t>(w_) * h_);
        // the largest |q| the bilinear map can produce: the map's own maximum
        int qmax = 0;
        for (float v : map_) qmax = std::max(qmax, static_cast<int>(std::min(std::floor(std::fabs(v) * 64.0 + 0.5), 32766.0)));
        ++qmax;  // float rounding in the interpolation (the clamp below keeps every |q| inside the tables)
        {
            // ladder positions by quantised radius (nominal, x(1 + e), x(1 - e) for the colour lanes)
            for (int c = 0; c < 3; ++c) uLut_[c].resize(static_cast<std::size_t>(qmax) + 1);
            for (int i = 0; i <= qmax; ++i) {
                const double a = i / 64.0;
                const double e[3] = {0.0, kCaEps, -kCaEps};
                for (int c = 0; c < 3; ++c) {
                    double u = 0.0;
                    // B31.1: the CA fades in with the blur (none below kCaRampLo px, full from kCaRampHi), so the
                    // partly blurred pixels of an in-focus/out-of-focus seam are not split by colour
                    const double ec = e[c] * smoothstep(kCaRampLo, kCaRampHi, a);
                    if (a >= kSnap) u = a < 1.0 ? a * a : pos(c == 0 ? a : std::max(a * (1.0 + ec), 1.0));
                    uLut_[c][static_cast<std::size_t>(i)] = static_cast<float>(u);
                }
            }
        }
        std::vector<std::uint64_t> bitsOf(static_cast<std::size_t>(qmax) + 1, 0);
        for (int qi = 0; qi <= qmax; ++qi) {
            const float un = uLut_[0][static_cast<std::size_t>(qi)];
            if (un <= 0.0f) continue;
            float ulo = un, uhi = un;
            if (ca_) {
                for (int c = 1; c < 3; ++c) {
                    ulo = std::min(ulo, uLut_[c][static_cast<std::size_t>(qi)]);
                    uhi = std::max(uhi, uLut_[c][static_cast<std::size_t>(qi)]);
                }
            }
            std::uint64_t m = 0;
            for (int j = std::max(static_cast<int>(ulo), 1); j <= std::min(static_cast<int>(uhi) + 1, kmax_); ++j) m |= std::uint64_t{1} << j;
            bitsOf[static_cast<std::size_t>(qi)] = m;
        }
        tilesW_ = (w_ + kTile - 1) / kTile;
        tilesH_ = (h_ + kTile - 1) / kTile;
        layerMask_.assign(static_cast<std::size_t>(tilesW_) * tilesH_, 0);
        layerMaskB_.assign(layerMask_.size(), 0);
        layerMaskF_.assign(layerMask_.size(), 0);
        std::atomic<bool> anyFront{false};
        parallelRows(tilesH_, ex_, [&](int a, int b) {
            bool fr = false;
            for (int ty = a; ty < b; ++ty)
                for (int y = ty * kTile; y < std::min((ty + 1) * kTile, h_); ++y) {
                    const float* r0 = map_.data() + static_cast<std::size_t>(my.i0[y]) * mw_;
                    const float* r1 = map_.data() + static_cast<std::size_t>(my.i1[y]) * mw_;
                    const float wy = my.w[y];
                    std::int16_t* out = radQ_.data() + static_cast<std::size_t>(y) * w_;
                    std::uint64_t* lm = layerMask_.data() + static_cast<std::size_t>(ty) * tilesW_;
                    std::uint64_t* lmB = layerMaskB_.data() + static_cast<std::size_t>(ty) * tilesW_;
                    std::uint64_t* lmF = layerMaskF_.data() + static_cast<std::size_t>(ty) * tilesW_;
                    for (int x0 = 0; x0 < w_; x0 += kTile) {
                        const int x1 = std::min(x0 + kTile, w_);
                        std::uint64_t mB = 0, mF = 0;
                        for (int x = x0; x < x1; ++x) {
                            const float wx = mx.w[x];
                            const float t = r0[mx.i0[x]] * (1 - wx) + r0[mx.i1[x]] * wx;
                            const float u = r1[mx.i0[x]] * (1 - wx) + r1[mx.i1[x]] * wx;
                            const double v = std::floor((t * (1 - wy) + u * wy) * 64.0 + 0.5);
                            const int rq = static_cast<int>(std::min(std::max(v, -static_cast<double>(qmax)), static_cast<double>(qmax)));
                            out[x] = static_cast<std::int16_t>(rq);
                            const std::uint64_t bm = bitsOf[static_cast<std::size_t>(std::abs(rq))];
                            if (rq > 0) {
                                mB |= bm;
                            } else {
                                mF |= bm;  // rq 0 has no bits
                            }
                        }
                        lm[x0 / kTile] |= mB | mF;
                        lmB[x0 / kTile] |= mB;
                        lmF[x0 / kTile] |= mF;
                        fr = fr || mF != 0;
                    }
                }
            if (fr) anyFront.store(true);
        });
        if (mapOut_ != nullptr) {
            mapOut_->map = map_;
            mapOut_->w = mw_;
            mapOut_->h = mh_;
            mapOut_->fw = fw_;
        }
        std::vector<float>().swap(map_);
        front_ = anyFront.load();
        if (p_.refine && !st_.onPerson && !p_.matte) {
            refineEdges(qmax, bitsOf);
            front_ = false;
            for (std::uint64_t m : layerMaskF_) front_ = front_ || m != 0;
        }
        st_.peakBytes = std::max(st_.peakBytes, static_cast<double>(radQ_.size()) * 2);
        st_.upsampleMs = msSince(tu);
        st_.mapMs = msSince(t0);
        const auto ti = Clock::now();
        inv_ = inverseTable(tone_);
        if (im_.rgba != nullptr)
            for (int i = 0; i < 256; ++i) lut_[i] = invAt(inv_, i * (1.0f / 255.0f));
        hdr_ = tone_.gainLog2 != nullptr && tone_.slope > 0 && tone_.gainW > 0 && tone_.gainH > 0;
        if (hdr_) {
            gX_.plan(tone_.gainW, w_);
            gY_.plan(tone_.gainH, h_);
            xk_ = std::exp2(tone_.kneeEv);
            lk_ = srgbDecode(curve_(static_cast<float>(xk_)));
            log2Lk_ = lk_ > 0 ? std::log2(lk_) : 0.0;
            lsdrLut_ = ToneLut([this](float x) { return static_cast<float>(srgbDecode(curve_(x))); }, 0);
        }
        gout_ = hdr_ && tone_.gainOut != nullptr;
        if (gout_) {
            const int gw = tone_.gainW, gh = tone_.gainH;
            const bool quarter = gw == (w_ + 3) / 4 && gh == (h_ + 3) / 4;
            cellX_.resize(static_cast<std::size_t>(w_));
            cellY_.resize(static_cast<std::size_t>(h_));
            for (int x = 0; x < w_; ++x)
                cellX_[static_cast<std::size_t>(x)] = quarter ? x / 4 : std::min(gw - 1, static_cast<int>(static_cast<long long>(x) * gw / w_));
            for (int y = 0; y < h_; ++y)
                cellY_[static_cast<std::size_t>(y)] = quarter ? y / 4 : std::min(gh - 1, static_cast<int>(static_cast<long long>(y) * gh / h_));
            const std::size_t n = static_cast<std::size_t>(gw) * static_cast<std::size_t>(gh);
            gSum_.assign(n, 0.0);
            gCnt_.assign(n, 0);
            gTouch_.assign(n, 0);
            gainLut_ = ToneLut([this](float x) { return gainOfLumaExact(x); }, 0);
        }
        st_.invertMs = msSince(ti);
        if (!excl_.empty()) {
            const auto tx = Clock::now();
            exclusionFill();
            st_.edgeMs += msSince(tx);
        }
        if (front_) {
            const auto tr = Clock::now();
            rearFill();
            st_.rearMs = msSince(tr);
        }
        st_.front = front_;
        for (int k = 1; k <= kmax_; ++k) {
            Layer l;
            l.k = k;
            l.R = rad_[static_cast<std::size_t>(k)];
            l.q = levelOf(l.R);
            l.r = levelRadius(l.R, l.q);
            l.blade = std::make_unique<BladeRows>(l.r, beta_, l.R);
            layers_.push_back(std::move(l));
        }
        const auto t1 = Clock::now();
        wholeLevels();
        st_.levelsMs = msSince(t1);
        const auto t2 = Clock::now();
        bands();
        st_.bandsMs = msSince(t2);
        if (gout_) {
            const auto tg = Clock::now();
            const std::size_t n = gSum_.size();
            for (std::size_t i = 0; i < n; ++i)
                tone_.gainOut[i] = gTouch_[i] && gCnt_[i] > 0 ? static_cast<float>(gSum_[i] / gCnt_[i]) : tone_.gainLog2[i];
            st_.gainMs += msSince(tg);
        }
        st_.totalMs = msSince(t0);
        st_.applied = true;
        return "";
    }

private:
    // B33.1 (refine_edges in the reference): the in-focus boundary of a subject that is not a person re-estimated at full
    // resolution. Tiles holding both a pixel under 1 px and one of 2 px or more, and their 8 neighbours, get the colour
    // guided filter on the full-res encoded guide (radius max(2, kEdgeRCells fw), clamped windows) on the in-focus
    // indicator m and the blurred pixels' p = rho / cap (0 on the in-focus ones): with M = GF(m), s = smoothstep(0.3,
    // 0.7, M), a blurred pixel keeps (1 - s) x its radius, an in-focus one takes (1 - s) x GF(p) / (1 - M) (blended back
    // to its own where 1 - M < 0.05..0.2); clamped to +-qmax and re-quantised; the tiles' layer bits are rebuilt. Each
    // tile is solved on its own region (tile + 2 radii), so tiles run in parallel; results are written once every tile
    // has read the original radius.
    void refineEdges(int qmax, const std::vector<std::uint64_t>& bitsOf) {
        const std::size_t nt = static_cast<std::size_t>(tilesW_) * tilesH_;
        std::vector<unsigned char> band(nt, 0), sel(nt, 0);
        parallelRows(tilesH_, ex_, [&](int a, int b) {
            for (int ty = a; ty < b; ++ty)
                for (int tx = 0; tx < tilesW_; ++tx) {
                    int lo = 1 << 30, hi = -1;
                    for (int y = ty * kTile; y < std::min((ty + 1) * kTile, h_); ++y) {
                        const std::int16_t* r = radQ_.data() + static_cast<std::size_t>(y) * w_;
                        for (int x = tx * kTile; x < std::min((tx + 1) * kTile, w_); ++x) {
                            const int v = std::abs(static_cast<int>(r[x]));
                            lo = std::min(lo, v);
                            hi = std::max(hi, v);
                        }
                    }
                    band[static_cast<std::size_t>(ty) * tilesW_ + tx] = lo < 64 && hi >= 128 ? 1 : 0;
                }
        });
        std::vector<int> todo;
        for (int ty = 0; ty < tilesH_; ++ty)
            for (int tx = 0; tx < tilesW_; ++tx) {
                bool s = false;
                for (int dy = -1; dy <= 1 && !s; ++dy)
                    for (int dx = -1; dx <= 1 && !s; ++dx) {
                        const int yy = ty + dy, xx = tx + dx;
                        if (yy >= 0 && xx >= 0 && yy < tilesH_ && xx < tilesW_ && band[static_cast<std::size_t>(yy) * tilesW_ + xx]) s = true;
                    }
                if (s) todo.push_back(ty * tilesW_ + tx);
            }
        st_.edgeTiles = static_cast<int>(todo.size());
        if (todo.empty()) return;
        const auto te = Clock::now();
        const int rr = std::max(2, kEdgeRCells * fw_);
        const double cap = st_.capRadius;
        std::vector<std::int16_t> out(todo.size() * static_cast<std::size_t>(kTile) * kTile);
        parallelRows(static_cast<int>(todo.size()), ex_, [&](int ta, int tb) {
            std::vector<double> sat, sab;
            std::vector<double> ab;
            for (int ti = ta; ti < tb; ++ti) {
                const int tx = todo[static_cast<std::size_t>(ti)] % tilesW_, ty = todo[static_cast<std::size_t>(ti)] / tilesW_;
                const int x0 = tx * kTile, x1 = std::min(x0 + kTile, w_), y0 = ty * kTile, y1 = std::min(y0 + kTile, h_);
                // region E (tile + 2 rr) for the moments, M (tile + rr) for a and b
                const int ex0 = std::max(0, x0 - 2 * rr), ex1 = std::min(w_, x1 + 2 * rr), ey0 = std::max(0, y0 - 2 * rr), ey1 = std::min(h_, y1 + 2 * rr);
                const int mx0 = std::max(0, x0 - rr), mx1 = std::min(w_, x1 + rr), my0 = std::max(0, y0 - rr), my1 = std::min(h_, y1 + rr);
                const int ew = ex1 - ex0, eh = ey1 - ey0;
                constexpr int kC = 17;  // I (3), I I^T (6), m, p, I m (3), I p (3)
                sat.assign(static_cast<std::size_t>(ew + 1) * (eh + 1) * kC, 0.0);
                const auto S = [&](int x, int y) { return sat.data() + (static_cast<std::size_t>(y) * (ew + 1) + x) * kC; };
                for (int y = 0; y < eh; ++y) {
                    double run[kC] = {};
                    const std::int16_t* r = radQ_.data() + static_cast<std::size_t>(y + ey0) * w_;
                    for (int x = 0; x < ew; ++x) {
                        const double i0 = im_.enc(x + ex0, y + ey0, 0), i1 = im_.enc(x + ex0, y + ey0, 1), i2 = im_.enc(x + ex0, y + ey0, 2);
                        const int aq = std::abs(static_cast<int>(r[x + ex0]));
                        const double mv = aq < 64 ? 1.0 : 0.0;
                        const double pv = aq < 64 ? 0.0 : r[x + ex0] / 64.0 / cap;
                        const double v[kC] = {i0,      i1,      i2,      i0 * i0, i0 * i1, i0 * i2, i1 * i1, i1 * i2,
                                              i2 * i2, mv,      pv,      i0 * mv, i1 * mv, i2 * mv, i0 * pv, i1 * pv, i2 * pv};
                        const double* up = S(x + 1, y);
                        double* o = S(x + 1, y + 1);
                        for (int c = 0; c < kC; ++c) {
                            run[c] += v[c];
                            o[c] = up[c] + run[c];
                        }
                    }
                }
                const int mw = mx1 - mx0, mh = my1 - my0;
                ab.assign(static_cast<std::size_t>(mw) * mh * 8, 0.0);
                for (int y = my0; y < my1; ++y)
                    for (int x = mx0; x < mx1; ++x) {
                        const int wx0 = std::max(0, x - rr) - ex0, wx1 = std::min(w_, x + rr + 1) - ex0;
                        const int wy0 = std::max(0, y - rr) - ey0, wy1 = std::min(h_, y + rr + 1) - ey0;
                        const double n = static_cast<double>(wx1 - wx0) * (wy1 - wy0);
                        double m[kC];
                        const double *a1 = S(wx1, wy1), *a2 = S(wx0, wy1), *a3 = S(wx1, wy0), *a4 = S(wx0, wy0);
                        for (int c = 0; c < kC; ++c) m[c] = (a1[c] - a2[c] - a3[c] + a4[c]) / n;
                        const double a00 = m[3] - m[0] * m[0] + kGfEps, a01 = m[4] - m[0] * m[1], a02 = m[5] - m[0] * m[2];
                        const double a11 = m[6] - m[1] * m[1] + kGfEps, a12 = m[7] - m[1] * m[2], a22 = m[8] - m[2] * m[2] + kGfEps;
                        const double c00 = a11 * a22 - a12 * a12, c01 = a02 * a12 - a01 * a22, c02 = a01 * a12 - a02 * a11;
                        const double c11 = a00 * a22 - a02 * a02, c12 = a01 * a02 - a00 * a12, c22 = a00 * a11 - a01 * a01;
                        const double det = a00 * c00 + a01 * c01 + a02 * c02;
                        double* o = ab.data() + (static_cast<std::size_t>(y - my0) * mw + (x - mx0)) * 8;
                        for (int j = 0; j < 2; ++j) {
                            const double mp = m[9 + j];
                            const double v0 = m[11 + 3 * j] - m[0] * mp, v1 = m[12 + 3 * j] - m[1] * mp, v2 = m[13 + 3 * j] - m[2] * mp;
                            const double k0 = (c00 * v0 + c01 * v1 + c02 * v2) / det;
                            const double k1 = (c01 * v0 + c11 * v1 + c12 * v2) / det;
                            const double k2 = (c02 * v0 + c12 * v1 + c22 * v2) / det;
                            o[4 * j] = k0;
                            o[4 * j + 1] = k1;
                            o[4 * j + 2] = k2;
                            o[4 * j + 3] = mp - (k0 * m[0] + k1 * m[1] + k2 * m[2]);
                        }
                    }
                sab.assign(static_cast<std::size_t>(mw + 1) * (mh + 1) * 8, 0.0);
                const auto B = [&](int x, int y) { return sab.data() + (static_cast<std::size_t>(y) * (mw + 1) + x) * 8; };
                for (int y = 0; y < mh; ++y) {
                    double run[8] = {};
                    for (int x = 0; x < mw; ++x) {
                        const double* v = ab.data() + (static_cast<std::size_t>(y) * mw + x) * 8;
                        const double* up = B(x + 1, y);
                        double* o = B(x + 1, y + 1);
                        for (int c = 0; c < 8; ++c) {
                            run[c] += v[c];
                            o[c] = up[c] + run[c];
                        }
                    }
                }
                std::int16_t* dst = out.data() + static_cast<std::size_t>(ti) * kTile * kTile;
                for (int y = y0; y < y1; ++y)
                    for (int x = x0; x < x1; ++x) {
                        const int wx0 = std::max(0, x - rr) - mx0, wx1 = std::min(w_, x + rr + 1) - mx0;
                        const int wy0 = std::max(0, y - rr) - my0, wy1 = std::min(h_, y + rr + 1) - my0;
                        const double n = static_cast<double>(wx1 - wx0) * (wy1 - wy0);
                        const double *a1 = B(wx1, wy1), *a2 = B(wx0, wy1), *a3 = B(wx1, wy0), *a4 = B(wx0, wy0);
                        double mab[8];
                        for (int c = 0; c < 8; ++c) mab[c] = (a1[c] - a2[c] - a3[c] + a4[c]) / n;
                        const double g0 = im_.enc(x, y, 0), g1 = im_.enc(x, y, 1), g2 = im_.enc(x, y, 2);
                        const double mq = mab[3] + mab[0] * g0 + mab[1] * g1 + mab[2] * g2;
                        const double aq = mab[7] + mab[4] * g0 + mab[5] * g1 + mab[6] * g2;
                        const int own = radQ_[static_cast<std::size_t>(y) * w_ + x];
                        const double pOwn = own / 64.0 / cap;
                        double est = pOwn;
                        if (std::abs(own) < 64) {
                            const double rest = 1.0 - mq;
                            const double t = smoothstep(kCertLo, kCertHi, rest);
                            est = t * aq / std::max(rest, kCertLo) + (1.0 - t) * pOwn;
                        }
                        const double sv = smoothstep(kEdgeSLo, kEdgeSHi, mq);
                        const double v = std::min(std::max((1.0 - sv) * est * cap * 64.0, -static_cast<double>(qmax)), static_cast<double>(qmax));
                        dst[static_cast<std::size_t>(y - y0) * kTile + (x - x0)] = static_cast<std::int16_t>(std::floor(v + 0.5));
                    }
            }
        });
        // write back, and rebuild the refined tiles' layer bits
        parallelRows(static_cast<int>(todo.size()), ex_, [&](int ta, int tb) {
            for (int ti = ta; ti < tb; ++ti) {
                const int tx = todo[static_cast<std::size_t>(ti)] % tilesW_, ty = todo[static_cast<std::size_t>(ti)] / tilesW_;
                const int x0 = tx * kTile, x1 = std::min(x0 + kTile, w_), y0 = ty * kTile, y1 = std::min(y0 + kTile, h_);
                const std::int16_t* src = out.data() + static_cast<std::size_t>(ti) * kTile * kTile;
                std::uint64_t mB = 0, mF = 0;
                for (int y = y0; y < y1; ++y) {
                    std::int16_t* r = radQ_.data() + static_cast<std::size_t>(y) * w_;
                    for (int x = x0; x < x1; ++x) {
                        const int rq = src[static_cast<std::size_t>(y - y0) * kTile + (x - x0)];
                        r[x] = static_cast<std::int16_t>(rq);
                        const std::uint64_t bm = bitsOf[static_cast<std::size_t>(std::abs(rq))];
                        if (rq > 0) {
                            mB |= bm;
                        } else {
                            mF |= bm;
                        }
                    }
                }
                const std::size_t i = static_cast<std::size_t>(ty) * tilesW_ + tx;
                layerMask_[i] = mB | mF;
                layerMaskB_[i] = mB;
                layerMaskF_[i] = mF;
            }
        });
        st_.edgeMs = msSince(te);
    }

    // B33.1 (behind_sources in the reference): an excluded pixel's colour for the behind layers, its block's clean
    // background mean (exclusionFill); false when the pixel is not excluded (or there is no clean block)
    bool exclFillAt(int x, int y, float* c) const {
        if (exclFill_.empty()) return false;
        const std::size_t i = static_cast<std::size_t>(y / fw_) * mw_ + x / fw_;
        if (excl_[i] != 1) return false;
        for (int k = 0; k < 3; ++k) c[k] = exclFill_[i * 3 + k];
        return true;
    }

    // B33.1: the clean behind cells' mean linear colour propagated to every cell (nearest clean cell, nearest_fill's
    // chamfer order), read by exclFillAt. Runs after the tone tables (linAt) and before the layers.
    const std::vector<unsigned char>& cleanOf() const { return excl_; }  // 2: a clean behind cell (the fill's source)

    void exclusionFill() {
        const std::vector<unsigned char>& clean = cleanOf();
        bool any = false;
        for (unsigned char e : excl_) any = any || e == 1;
        if (!any) return;
        // blocks of kExclBlock x kExclBlock working cells: the mean of their clean cells' mean linear colours; a block
        // with under half of its cells clean is no source (a lone speckle at the clean region's rim)
        const int bw = (mw_ + kExclBlock - 1) / kExclBlock, bh = (mh_ + kExclBlock - 1) / kExclBlock, nb = bw * bh;
        const auto blockOf = [&](std::size_t i) {
            return static_cast<int>((i / mw_) / kExclBlock) * bw + static_cast<int>((i % mw_) / kExclBlock);
        };
        std::vector<int> cnt(static_cast<std::size_t>(nb), 0), cells(static_cast<std::size_t>(nb), 0);
        for (std::size_t i = 0; i < clean.size(); ++i) {
            ++cells[static_cast<std::size_t>(blockOf(i))];
            if (clean[i] == 2) ++cnt[static_cast<std::size_t>(blockOf(i))];
        }
        std::vector<int> src(static_cast<std::size_t>(nb), -1);
        bool anyClean = false;
        for (int i = 0; i < nb; ++i)
            if (cnt[static_cast<std::size_t>(i)] > 0 && 2 * cnt[static_cast<std::size_t>(i)] >= cells[static_cast<std::size_t>(i)]) {
                src[static_cast<std::size_t>(i)] = i;
                anyClean = true;
            }
        if (!anyClean) return;
        const int cw = bw, chh = bh;
        const auto d2 = [&](int i, int j) {
            const long dx = i % cw - j % cw, dy = i / cw - j / cw;
            return dx * dx + dy * dy;
        };
        const auto relax = [&](int i, int nx, int ny) {
            if (nx < 0 || ny < 0 || nx >= cw || ny >= chh) return;
            const int c = src[static_cast<std::size_t>(ny) * cw + nx];
            if (c < 0) return;
            int& s = src[static_cast<std::size_t>(i)];
            if (s < 0 || d2(i, c) < d2(i, s)) s = c;
        };
        for (int y = 0; y < chh; ++y)
            for (int x = 0; x < cw; ++x) {
                const int i = y * cw + x;
                relax(i, x - 1, y);
                relax(i, x - 1, y - 1);
                relax(i, x, y - 1);
                relax(i, x + 1, y - 1);
            }
        for (int y = chh - 1; y >= 0; --y)
            for (int x = cw - 1; x >= 0; --x) {
                const int i = y * cw + x;
                relax(i, x + 1, y);
                relax(i, x + 1, y + 1);
                relax(i, x, y + 1);
                relax(i, x - 1, y + 1);
            }
        // the source blocks some excluded cell takes, and their clean cells' mean colours
        std::vector<unsigned char> need(static_cast<std::size_t>(nb), 0);
        for (std::size_t i = 0; i < excl_.size(); ++i)
            if (excl_[i] == 1) need[static_cast<std::size_t>(src[static_cast<std::size_t>(blockOf(i))])] = 1;
        std::vector<double> bsum(static_cast<std::size_t>(nb) * 3, 0.0);
        parallelRows(bh, ex_, [&](int a, int b) {
            for (int by = a; by < b; ++by)
                for (int bx = 0; bx < bw; ++bx) {
                    const int bi = by * bw + bx;
                    if (!need[static_cast<std::size_t>(bi)]) continue;
                    for (int cy = by * kExclBlock; cy < std::min((by + 1) * kExclBlock, mh_); ++cy)
                        for (int cx = bx * kExclBlock; cx < std::min((bx + 1) * kExclBlock, mw_); ++cx) {
                            if (clean[static_cast<std::size_t>(cy) * mw_ + cx] != 2) continue;
                            double sum[3] = {0, 0, 0};
                            int n = 0;
                            for (int y = cy * fw_; y < std::min((cy + 1) * fw_, h_); ++y)
                                for (int x = cx * fw_; x < std::min((cx + 1) * fw_, w_); ++x) {
                                    float c[3];
                                    linAt(x, y, c);
                                    for (int k = 0; k < 3; ++k) sum[k] += c[k];
                                    ++n;
                                }
                            for (int k = 0; k < 3; ++k) bsum[static_cast<std::size_t>(bi) * 3 + k] += sum[k] / n;
                        }
                }
        });
        exclFill_.assign(excl_.size() * 3, 0.0f);
        for (std::size_t i = 0; i < excl_.size(); ++i)
            if (excl_[i] == 1) {
                const std::size_t sb = static_cast<std::size_t>(src[static_cast<std::size_t>(blockOf(i))]);
                for (int k = 0; k < 3; ++k) exclFill_[i * 3 + k] = static_cast<float>(bsum[sb * 3 + k] / cnt[sb]);
            }
    }

    // Encoded -> linear (curve input units) with the HDR continuation, one pixel.
    void linAt(int x, int y, float* o) const {
        if (im_.rgba != nullptr) {
            const std::uint8_t* px = im_.rgba + static_cast<std::size_t>(y) * im_.stride + static_cast<std::size_t>(x) * 4;
            o[0] = lut_[px[0]];
            o[1] = lut_[px[1]];
            o[2] = lut_[px[2]];
        } else {
            const float* px = im_.rgb + static_cast<std::size_t>(y) * im_.stride + static_cast<std::size_t>(x) * 3;
            o[0] = invAt(inv_, px[0]);
            o[1] = invAt(inv_, px[1]);
            o[2] = invAt(inv_, px[2]);
        }
        if (!hdr_) return;
        const double yl = kLuma[0] * static_cast<double>(o[0]) + kLuma[1] * static_cast<double>(o[1]) + kLuma[2] * static_cast<double>(o[2]);
        if (!(yl > xk_)) return;
        const float* g0 = tone_.gainLog2 + static_cast<std::size_t>(gY_.i0[y]) * tone_.gainW;
        const float* g1 = tone_.gainLog2 + static_cast<std::size_t>(gY_.i1[y]) * tone_.gainW;
        const float wx = gX_.w[x], wy = gY_.w[y];
        const float a = g0[gX_.i0[x]] * (1 - wx) + g0[gX_.i1[x]] * wx;
        const float b = g1[gX_.i0[x]] * (1 - wx) + g1[gX_.i1[x]] * wx;
        const double g = a * (1 - wy) + b * wy;
        if (!(g > 0)) return;
        // yh = xk (lsdr 2^g / lk)^(1 / p), in log2 (B33: lsdr from its table, no pow)
        const double lsdr = lsdrLut_(static_cast<float>(yl));
        const double e = (std::log2(std::max(lsdr, 1e-30)) + g - log2Lk_) / tone_.slope;
        const double yh = xk_ * std::exp2(std::max(e, -39.863137 / tone_.slope));
        const float s = static_cast<float>(std::min(std::max(yh / std::max(yl, 1e-12), 1.0), std::exp2(kHdrCapEv)));
        o[0] *= s;
        o[1] *= s;
        o[2] *= s;
    }

    // The band's linear pixels when the row is held there, else computed.
    void lin(int x, int y, float* o) const {
        if (y >= linY0_ && y < linY1_) {
            const float* s = linBand_.data() + (static_cast<std::size_t>(y - linY0_) * w_ + x) * 3;
            o[0] = s[0];
            o[1] = s[1];
            o[2] = s[2];
            return;
        }
        linAt(x, y, o);
    }

    // B31 gain out: the log2 HDR gain of a linear (curve input) luma y, the B25 GainTable continuation (B33: tabled).
    float gainOfLuma(double y) const {
        if (!(y > xk_)) return 0.0f;
        return gainLut_(static_cast<float>(y));
    }
    float gainOfLumaExact(double y) const {
        if (!(y > xk_)) return 0.0f;
        const double lsdr = srgbDecode(curve_(static_cast<float>(y)));
        if (!(lsdr > 0.0)) return 0.0f;
        return static_cast<float>(std::max(0.0, log2Lk_ + tone_.slope * (std::log2(y) - tone_.kneeEv) - std::log2(lsdr)));
    }

    // B31 gain out: an unchanged pixel's own gain, estimated as the input map (bilinear) where its SDR luma is above the
    // knee and 0 below it (only read for cells that also hold a changed pixel).
    float gainUnchanged(int x, int y) const {
        float c[3];
        if (im_.rgba != nullptr) {
            const std::uint8_t* px = im_.rgba + static_cast<std::size_t>(y) * im_.stride + static_cast<std::size_t>(x) * 4;
            c[0] = lut_[px[0]];
            c[1] = lut_[px[1]];
            c[2] = lut_[px[2]];
        } else {
            const float* px = im_.rgb + static_cast<std::size_t>(y) * im_.stride + static_cast<std::size_t>(x) * 3;
            for (int l = 0; l < 3; ++l) c[l] = invAt(inv_, px[l]);
        }
        const double yl = kLuma[0] * static_cast<double>(c[0]) + kLuma[1] * static_cast<double>(c[1]) + kLuma[2] * static_cast<double>(c[2]);
        if (!(yl > xk_)) return 0.0f;
        const float* g0 = tone_.gainLog2 + static_cast<std::size_t>(gY_.i0[y]) * tone_.gainW;
        const float* g1 = tone_.gainLog2 + static_cast<std::size_t>(gY_.i1[y]) * tone_.gainW;
        const float wx = gX_.w[x], wy = gY_.w[y];
        const float a = g0[gX_.i0[x]] * (1 - wx) + g0[gX_.i1[x]] * wx;
        const float b = g1[gX_.i0[x]] * (1 - wx) + g1[gX_.i1[x]] * wx;
        return std::max(0.0f, a * (1 - wy) + b * wy);
    }

    double pos(double a) const {  // ladderPos with the tables
        if (a < 1.0) return a * a;
        int k = a < rad_[kLadderFine] ? 1 + static_cast<int>(std::floor(2.0 * std::log2(a)))
                                      : kLadderFine + static_cast<int>(std::floor(4.0 * std::log2(a / rad_[kLadderFine])));
        k = std::min(std::max(k, 1), kmax_);
        for (int i = 0; i < 2; ++i) {
            if (k < kmax_ && rad_[static_cast<std::size_t>(k) + 1] <= a) ++k;
            if (k > 1 && rad_[static_cast<std::size_t>(k)] > a) --k;
        }
        if (k >= kmax_) return kmax_;
        const double r0 = rad2_[static_cast<std::size_t>(k)], r1 = rad2_[static_cast<std::size_t>(k) + 1];
        return k + std::min(std::max((a * a - r0) / (r1 - r0), 0.0), 1.0);
    }

    // Ladder positions per colour lane (r, g, b) and the nominal one ([3]) of the quantised radius |q| on its side.
    void lanes(int qi, bool behind, float u[4]) const {
        const std::size_t i = static_cast<std::size_t>(qi);
        u[3] = uLut_[0][i];
        if (!ca_) {
            u[0] = u[1] = u[2] = u[3];
            return;
        }
        // behind focus G +e, R/B -e; in front the reverse
        const float up = uLut_[1][i], dn = uLut_[2][i];
        u[0] = u[2] = behind ? dn : up;
        u[1] = behind ? up : dn;
    }

    // B31.1: the occluded background behind front pixels (see rear_fill in the reference): the non-front pixels' linear
    // colour from 8 x 8 cells, B40: each empty cell takes its nearest non-empty cell's (no longer a push-pull).
    void rearFill() {
        const int q = kRearQ;
        const int cw = (w_ + q - 1) / q, chh = (h_ + q - 1) / q;
        struct Lv {
            int w, h;
            std::vector<double> c;  // C r g b, W, N per cell
        };
        std::vector<Lv> lv;
        lv.push_back({cw, chh, std::vector<double>(static_cast<std::size_t>(cw) * chh * 5, 0.0)});
        {
            Lv& l0 = lv[0];
            parallelRows(chh, ex_, [&](int a, int b) {
                for (int cy = a; cy < b; ++cy)
                    for (int y = cy * q; y < std::min((cy + 1) * q, h_); ++y) {
                        const std::int16_t* rr = radQ_.data() + static_cast<std::size_t>(y) * w_;
                        for (int cx = 0; cx < cw; ++cx) {
                            float s0 = 0, s1 = 0, s2 = 0;
                            int nw = 0;
                            const int xa = cx * q, xb = std::min(xa + q, w_);
                            for (int x = xa; x < xb; ++x) {
                                const int rq = rr[x];
                                if (rq < 0 && uLut_[0][static_cast<std::size_t>(-rq)] > 0.0f) continue;
                                float c[3];
                                linAt(x, y, c);
                                s0 += c[0];
                                s1 += c[1];
                                s2 += c[2];
                                ++nw;
                            }
                            double* o = l0.c.data() + (static_cast<std::size_t>(cy) * cw + cx) * 5;
                            o[0] += s0;
                            o[1] += s1;
                            o[2] += s2;
                            o[3] += nw;
                            o[4] += xb - xa;
                        }
                    }
            });
        }
        while (lv.back().w > 1 || lv.back().h > 1) {
            const Lv& f = lv.back();
            Lv n{(f.w + 1) / 2, (f.h + 1) / 2, {}};
            n.c.assign(static_cast<std::size_t>(n.w) * n.h * 5, 0.0);
            for (int y = 0; y < f.h; ++y)
                for (int x = 0; x < f.w; ++x)
                    for (int k = 0; k < 5; ++k) n.c[(static_cast<std::size_t>(y / 2) * n.w + x / 2) * 5 + k] += f.c[(static_cast<std::size_t>(y) * f.w + x) * 5 + k];
            lv.push_back(std::move(n));
        }
        // the non-front share per cell of every level (read at the level about a front pixel's blur radius)
        nearLv_.clear();
        for (std::size_t li = 0; li < lv.size(); ++li) {
            NearLevel nl;
            nl.w = lv[li].w;
            nl.h = lv[li].h;
            nl.share.resize(static_cast<std::size_t>(nl.w) * nl.h);
            for (std::size_t i = 0; i < nl.share.size(); ++i) nl.share[i] = static_cast<float>(lv[li].c[i * 5 + 3] / lv[li].c[i * 5 + 4]);
            nl.ax.planUp(nl.w, w_, q << li);
            nl.ay.planUp(nl.h, h_, q << li);
            nearLv_.push_back(std::move(nl));
        }
        // B40: the hidden colour of a cell with no non-front pixel is the mean of the NEAREST cell that has some
        // (two-pass chamfer propagation of the nearest source cell, exact squared distances, fixed scan order; see
        // rear_fill in the reference). The B31.1 push-pull blended every cell with its coarser levels by the non-front
        // share, so behind a front edge it pulled in colour from far away (a bright wall beyond a mid-grey door) and lit
        // a rim brighter than both the subject and the background next to it.
        const Lv& l0 = lv[0];
        const int n0 = cw * chh;
        std::vector<int> src(static_cast<std::size_t>(n0), -1);
        for (int i = 0; i < n0; ++i)
            if (l0.c[static_cast<std::size_t>(i) * 5 + 3] > 0) src[static_cast<std::size_t>(i)] = i;
        const auto d2 = [&](int i, int j) {
            const long dx = i % cw - j % cw, dy = i / cw - j / cw;
            return dx * dx + dy * dy;
        };
        const auto relax = [&](int i, int nx, int ny) {
            if (nx < 0 || ny < 0 || nx >= cw || ny >= chh) return;
            const int c = src[static_cast<std::size_t>(ny) * cw + nx];
            if (c < 0) return;
            int& s = src[static_cast<std::size_t>(i)];
            if (s < 0 || d2(i, c) < d2(i, s)) s = c;
        };
        for (int y = 0; y < chh; ++y)
            for (int x = 0; x < cw; ++x) {
                const int i = y * cw + x;
                relax(i, x - 1, y);
                relax(i, x - 1, y - 1);
                relax(i, x, y - 1);
                relax(i, x + 1, y - 1);
            }
        for (int y = chh - 1; y >= 0; --y)
            for (int x = cw - 1; x >= 0; --x) {
                const int i = y * cw + x;
                relax(i, x + 1, y);
                relax(i, x + 1, y + 1);
                relax(i, x, y + 1);
                relax(i, x - 1, y + 1);
            }
        std::vector<float> v(static_cast<std::size_t>(n0) * 3, 0.0f);
        for (int i = 0; i < n0; ++i) {
            const int s = src[static_cast<std::size_t>(i)];
            if (s < 0) continue;
            const double* c = l0.c.data() + static_cast<std::size_t>(s) * 5;
            for (int k = 0; k < 3; ++k) v[static_cast<std::size_t>(i) * 3 + k] = static_cast<float>(c[k] / c[3]);
        }
        const int vw = cw, vh = chh;
        rear_.swap(v);
        rearW_ = vw;
        rearH_ = vh;
        rearX_.planUp(vw, w_, q);
        rearY_.planUp(vh, h_, q);
    }

    // The non-front share near (x, y) at the scale of blur radius a (px).
    float nearAt(int x, int y, double a) const {
        const int n = static_cast<int>(nearLv_.size());
        const int li = std::min(std::max(static_cast<int>(std::floor(std::log2(std::max(a, 1.0) / kRearQ) + 0.5)), 0), n - 1);
        const NearLevel& l = nearLv_[static_cast<std::size_t>(li)];
        const int x0 = l.ax.i0[static_cast<std::size_t>(x)], x1 = l.ax.i1[static_cast<std::size_t>(x)];
        const int y0 = l.ay.i0[static_cast<std::size_t>(y)], y1 = l.ay.i1[static_cast<std::size_t>(y)];
        const float wx = l.ax.w[static_cast<std::size_t>(x)], wy = l.ay.w[static_cast<std::size_t>(y)];
        const auto at = [&](int yy, int xx) { return l.share[static_cast<std::size_t>(yy) * l.w + xx]; };
        return (at(y0, x0) * (1 - wx) + at(y0, x1) * wx) * (1 - wy) + (at(y1, x0) * (1 - wx) + at(y1, x1) * wx) * wy;
    }

    void rearAt(int x, int y, float* o) const {
        const int x0 = rearX_.i0[static_cast<std::size_t>(x)], x1 = rearX_.i1[static_cast<std::size_t>(x)];
        const int y0 = rearY_.i0[static_cast<std::size_t>(y)], y1 = rearY_.i1[static_cast<std::size_t>(y)];
        const float wx = rearX_.w[static_cast<std::size_t>(x)], wy = rearY_.w[static_cast<std::size_t>(y)];
        for (int k = 0; k < 3; ++k) {
            const auto at = [&](int yy, int xx) { return rear_[(static_cast<std::size_t>(yy) * rearW_ + xx) * 3 + k]; };
            o[k] = (at(y0, x0) * (1 - wx) + at(y0, x1) * wx) * (1 - wy) + (at(y1, x0) * (1 - wx) + at(y1, x1) * wx) * wy;
        }
    }

    // B33: one 32 x 32 tile (rows [y0, y1), columns [x0, x1)) of a layer's fill. Row pointers per row, one tile flag per
    // side per tile (a 32-px tile of the still lies inside one level tile at every q), one weight without the CA.
    template <int NC>
    void fillTile(int q, float kf, int x0, int x1, int y0, int y1, TileBuf* side[2]) {
        bool hit[2] = {false, false};
        for (int y = y0; y < y1; ++y) {
            const std::int16_t* rr = radQ_.data() + static_cast<std::size_t>(y) * w_;
            const int lyy = y / q;
            float* rowB[2] = {side[0]->row(lyy), side[1]->row(lyy)};
            for (int x = x0; x < x1; ++x) {
                const int rq = rr[x];
                const int qi = std::abs(rq);
                const float un = uLut_[0][static_cast<std::size_t>(qi)];
                if (un <= 0.0f || un < kf - 1.5f || un > kf + 1.5f) continue;
                const int behind = rq > 0 ? 0 : 1;
                float wl[3];
                if (NC == 4) {
                    wl[0] = std::max(0.0f, 1.0f - std::fabs(un - kf));
                    if (!(wl[0] > 0.0f)) continue;
                    wl[1] = wl[2] = wl[0];
                } else {
                    float u[4];
                    lanes(qi, behind == 0, u);
                    for (int l = 0; l < 3; ++l) wl[l] = std::max(0.0f, 1.0f - std::fabs(u[l] - kf));
                    if (!(wl[0] > 0.0f || wl[1] > 0.0f || wl[2] > 0.0f)) continue;
                }
                float c[3];
                if (behind != 0 || !exclFillAt(x, y, c)) lin(x, y, c);
                float* o = rowB[behind] + static_cast<std::size_t>(x / q) * NC;
                o[0] += wl[0] * c[0];
                o[1] += wl[1] * c[1];
                o[2] += wl[2] * c[2];
                o[3] += wl[0];
                if (NC == 6) {
                    o[4] += wl[1];
                    o[5] += wl[2];
                }
                hit[behind] = true;
            }
        }
        for (int s = 0; s < 2; ++s)
            if (hit[s]) side[s]->mark(x0 / q, y0 / q);
    }

    // Layer k's premultiplied input on both sides from full-res rows [fy0, fy1), box-averaged into level q.
    void fill(const Layer& L, int fy0, int fy1, TileBuf* side[2]) {
        const auto tf = Clock::now();
        const int q = L.q, k = L.k;
        const float kf = static_cast<float>(k);
        const int nc = nc_;
        // threads on groups of full-res rows that never share a level pixel (max(q, 32) rows, aligned); tile flags
        // shared between groups are set with relaxed atomic stores
        const int g = std::max(q, kTile);
        const int t0 = fy0 / g, t1 = (fy1 - 1) / g + 1;
        const std::uint64_t bit = std::uint64_t{1} << k;
        parallelRows(t1 - t0, ex_, [&](int a, int b) {
            for (int ty = t0 + a; ty < t0 + b; ++ty) {
                const int ya = std::max(ty * g, fy0), yb = std::min((ty + 1) * g, fy1);
                for (int fty = ya / kTile; fty * kTile < yb; ++fty) {
                    const int y0 = std::max(fty * kTile, ya), y1 = std::min((fty + 1) * kTile, yb);
                    for (int ftx = 0; ftx < tilesW_; ++ftx) {
                        if (!(layerMask_[static_cast<std::size_t>(fty) * tilesW_ + ftx] & bit)) continue;
                        const int x0 = ftx * kTile, x1 = std::min(x0 + kTile, w_);
                        if (nc == 6) {
                            fillTile<6>(q, kf, x0, x1, y0, y1, side);
                        } else {
                            fillTile<4>(q, kf, x0, x1, y0, y1, side);
                        }
                    }
                }
            }
        });
        if (q > 1) {
            for (int s = 0; s < 2; ++s)
                side[s]->forTiles([&](int xa, int xb, int ya, int yb) {
                    for (int ly = ya; ly < yb; ++ly) {
                        const int ny = std::min(q, h_ - ly * q);
                        float* r = side[s]->row(ly);
                        for (int lx = xa; lx < xb; ++lx) {
                            const float inv = 1.0f / static_cast<float>(std::min(q, w_ - lx * q) * ny);
                            for (int c = 0; c < nc; ++c) r[static_cast<std::size_t>(lx) * nc + c] *= inv;
                        }
                    }
                });
        }
        st_.fillMs += msSince(tf);
    }

    const Kernel& kernelFor(const Layer& L, int tx, int ty, std::vector<Kernel>& cache, std::vector<unsigned char>& have, int tilesX,
                            int tyBase) const {
        const std::size_t idx = tiled_ ? static_cast<std::size_t>(ty - tyBase) * tilesX + tx : 0;
        if (!have[idx]) {
            double h = 0, ux = 1, uy = 0;
            if (tiled_) {
                const double vx = ((tx * kTile + kTile / 2.0) * L.q - w_ / 2.0) / hd_;
                const double vy = ((ty * kTile + kTile / 2.0) * L.q - h_ / 2.0) / hd_;
                bokehCatEye(L.r, p_.focalMm, p_.aperture, vx, vy, h, ux, uy);
            }
            L.blade->build(h, ux, uy, cache[idx]);
            have[idx] = 1;
        }
        return cache[idx];
    }

    // One output row segment [x0, x1) of the gather (NC floats per pixel).
    template <int NC>
    static void gatherRow(const Kernel& K, const TileBuf& in, int hl, int y, int x0, int x1, float* orow) {
        for (const Term& t : K.terms) {
            const int sy = y - t.dy;
            if (sy < 0 || sy >= hl) continue;
            const float* src = in.row(sy);
            const float wgt = t.w;
            if (t.lo == t.hi) {
                const float c = wgt * t.cl;
                for (int x = x0; x < x1; ++x) {
                    const float* s = src + static_cast<std::ptrdiff_t>(x - t.lo) * NC;
                    float* o = orow + static_cast<std::size_t>(x) * NC;
                    for (int l = 0; l < NC; ++l) o[l] += c * s[l];
                }
                continue;
            }
            float acc[NC];
            for (int l = 0; l < NC; ++l) acc[l] = 0.0f;
            for (int j = x0 - t.hi + 1; j <= x0 - t.lo - 1; ++j)
                for (int l = 0; l < NC; ++l) acc[l] += src[static_cast<std::ptrdiff_t>(j) * NC + l];
            const float cl = t.cl, chh = t.ch;
            for (int x = x0; x < x1; ++x) {
                const float* sl = src + static_cast<std::ptrdiff_t>(x - t.lo) * NC;
                const float* sh = src + static_cast<std::ptrdiff_t>(x - t.hi) * NC;
                const float* sd = src + static_cast<std::ptrdiff_t>(x - t.hi + 1) * NC;
                float* o = orow + static_cast<std::size_t>(x) * NC;
                for (int l = 0; l < NC; ++l) {
                    o[l] += wgt * (acc[l] + cl * sl[l] + chh * sh[l]);
                    acc[l] += sl[l] - sd[l];
                }
            }
        }
    }

    // Accumulates into out rows [oy0, oy1) (a TileBuf without padding) the gather of `in` with layer L.
    void gather(const Layer& L, const TileBuf& in, int hl, int oy0, int oy1, TileBuf& out) {
        const auto tg = Clock::now();
        const int wl = in.wl;
        const int tilesX = in.tilesX;
        const int ty0 = oy0 / kTile, ty1 = (oy1 - 1) / kTile;
        const int nty = ty1 - ty0 + 1;
        std::vector<unsigned char> work(static_cast<std::size_t>(nty) * tilesX, 0);
        const std::size_t nk = tiled_ ? static_cast<std::size_t>(nty) * tilesX : 1;
        std::vector<Kernel> cache(nk);
        std::vector<unsigned char> have(nk, 0);
        for (int ty = ty0; ty <= ty1; ++ty)
            for (int tx = 0; tx < tilesX; ++tx) {
                bool any = false;
                for (int yy = ty - 1; yy <= ty + 1 && !any; ++yy)
                    for (int xx = tx - 1; xx <= tx + 1 && !any; ++xx) any = in.tile(xx, yy);
                if (!any) continue;
                work[static_cast<std::size_t>(ty - ty0) * tilesX + tx] = 1;
                kernelFor(L, tx, ty, cache, have, tilesX, ty0);
                // flag the output tile (rows inside [oy0, oy1))
                out.mark(tx * kTile, std::max(ty * kTile, oy0));
            }
        st_.layers++;
        const bool six = nc_ == 6;
        parallelRows(oy1 - oy0, ex_, [&](int a, int b) {
            for (int y = oy0 + a; y < oy0 + b; ++y) {
                const int ty = y / kTile;
                float* orow = out.row(y);
                const unsigned char* wr = work.data() + static_cast<std::size_t>(ty - ty0) * tilesX;
                int tx = 0;
                while (tx < tilesX) {
                    if (!wr[tx]) {
                        ++tx;
                        continue;
                    }
                    int tx1 = tx + 1;
                    if (!tiled_)
                        while (tx1 < tilesX && wr[tx1]) ++tx1;
                    const Kernel& K = cache[tiled_ ? static_cast<std::size_t>(ty - ty0) * tilesX + tx : 0];
                    const int x0 = tx * kTile, x1 = std::min(tx1 * kTile, wl);
                    if (six) {
                        gatherRow<6>(K, in, hl, y, x0, x1, orow);
                    } else {
                        gatherRow<4>(K, in, hl, y, x0, x1, orow);
                    }
                    tx = tx1;
                }
            }
        });
        st_.gatherMs += msSince(tg);
    }

    int maxK(int q) const {
        int k = 0;
        for (const Layer& L : layers_)
            if (L.q == q) k = std::max(k, L.blade->k);
        return k;
    }

    bool hasLevel(int q) const {
        for (const Layer& L : layers_)
            if (L.q == q) return true;
        return false;
    }

    struct Level {
        int q = 0, wl = 0, hl = 0;
        TileBuf acc[2];  // [0] behind, [1] in front
        Axis ax, ay;
    };

    // Levels q >= 4: whole level images. B33: one scan of the still per level fills all of its layers at once (each
    // pixel linearised once per level instead of once per layer, its tiles visited once) into sparse 32 x 32 level
    // tiles allocated only where the layer bits say a layer can be non-zero; then per layer the tiles are copied
    // (box-normalised) into the padded input and gathered as before. The front side is only allocated with a front.
    void wholeLevels() {
        int qmax = 1;
        for (const Layer& L : layers_) qmax = std::max(qmax, L.q);
        for (int q = 4; q <= qmax; q *= 2) {
            if (!hasLevel(q)) continue;
            const int wl = (w_ + q - 1) / q, hl = (h_ + q - 1) / q;
            levels_.emplace_back();
            Level& lv = levels_.back();
            lv.q = q;
            lv.wl = wl;
            lv.hl = hl;
            const int sides = front_ ? 2 : 1;
            TileBuf in[2];
            for (int s = 0; s < sides; ++s) {
                lv.acc[s].init(0, hl, wl, 0, nc_);
                in[s].init(0, hl, wl, maxK(q) + 2, nc_);
            }
            levelBytes_ += lv.acc[0].bytes() * sides;
            // the level's layers and their sparse tiles
            std::vector<const Layer*> ls;
            std::uint64_t levelBits = 0;
            for (const Layer& L : layers_)
                if (L.q == q) {
                    ls.push_back(&L);
                    levelBits |= std::uint64_t{1} << L.k;
                }
            const int kLo = ls.front()->k, nL = static_cast<int>(ls.size());
            const int ltx = (wl + kTile - 1) / kTile, lty = (hl + kTile - 1) / kTile;
            const std::size_t tileFloats = static_cast<std::size_t>(kTile) * kTile * nc_;
            // [side][layer][level tile] -> offset + 1 into the pool (0: not allocated)
            std::vector<std::uint32_t> slot(static_cast<std::size_t>(sides) * nL * ltx * lty, 0);
            const auto slotAt = [&](int s, int li, int tx, int ty) -> std::uint32_t& {
                return slot[((static_cast<std::size_t>(s) * nL + li) * lty + ty) * ltx + tx];
            };
            std::uint32_t nTiles = 0;
            for (int fty = 0; fty < tilesH_; ++fty)
                for (int ftx = 0; ftx < tilesW_; ++ftx) {
                    const std::size_t fi = static_cast<std::size_t>(fty) * tilesW_ + ftx;
                    for (int s = 0; s < sides; ++s) {
                        const std::uint64_t m = (s == 0 ? layerMaskB_[fi] : layerMaskF_[fi]) & levelBits;
                        if (m == 0) continue;
                        for (int li = 0; li < nL; ++li) {
                            if (!(m & (std::uint64_t{1} << (kLo + li)))) continue;
                            std::uint32_t& sl = slotAt(s, li, ftx * kTile / q / kTile, fty * kTile / q / kTile);
                            if (sl == 0) sl = ++nTiles;
                        }
                    }
                }
            std::vector<float> pool(static_cast<std::size_t>(nTiles) * tileFloats, 0.0f);
            std::vector<unsigned char> hit(static_cast<std::size_t>(nTiles) + 1, 0);
            st_.peakBytes = std::max(st_.peakBytes, levelBytes_ + in[0].bytes() * sides + static_cast<double>(pool.size()) * 4 +
                                                        static_cast<double>(radQ_.size()) * 2);
            {
                const auto tf = Clock::now();
                const int g = std::max(q, kTile);
                const int groups = (h_ + g - 1) / g;
                parallelRows(groups, ex_, [&](int a, int b) {
                    for (int gy = a; gy < b; ++gy)
                        for (int fty = gy * g / kTile; fty * kTile < std::min((gy + 1) * g, h_); ++fty)
                            for (int ftx = 0; ftx < tilesW_; ++ftx) {
                                if (!(layerMask_[static_cast<std::size_t>(fty) * tilesW_ + ftx] & levelBits)) continue;
                                if (nc_ == 6) {
                                    scanTile<6>(q, kLo, nL, ftx, fty, ltx, lty, sides, slot, pool, hit);
                                } else {
                                    scanTile<4>(q, kLo, nL, ftx, fty, ltx, lty, sides, slot, pool, hit);
                                }
                            }
                });
                st_.fillMs += msSince(tf);
            }
            for (int li = 0; li < nL; ++li) {
                const Layer& L = *ls[static_cast<std::size_t>(li)];
                for (int s = 0; s < sides; ++s) {
                    // copy the layer's hit tiles into the padded input, box-normalised
                    const auto tf = Clock::now();
                    std::vector<int> todo;
                    for (int ty = 0; ty < lty; ++ty)
                        for (int tx = 0; tx < ltx; ++tx) {
                            const std::uint32_t sl = slotAt(s, li, tx, ty);
                            if (sl != 0 && hit[sl]) todo.push_back(ty * ltx + tx);
                        }
                    if (todo.empty()) continue;
                    parallelRows(static_cast<int>(todo.size()), ex_, [&](int ta, int tb) {
                        for (int ti = ta; ti < tb; ++ti) {
                            const int tx = todo[static_cast<std::size_t>(ti)] % ltx, ty = todo[static_cast<std::size_t>(ti)] / ltx;
                            const float* src = pool.data() + static_cast<std::size_t>(slotAt(s, li, tx, ty) - 1) * tileFloats;
                            const int lx0 = tx * kTile, lx1 = std::min(lx0 + kTile, wl), ly0 = ty * kTile, ly1 = std::min(ly0 + kTile, hl);
                            for (int ly = ly0; ly < ly1; ++ly) {
                                const int ny = std::min(q, h_ - ly * q);
                                float* r = in[s].row(ly);
                                const float* sr = src + static_cast<std::size_t>(ly - ly0) * kTile * nc_;
                                for (int lx = lx0; lx < lx1; ++lx) {
                                    const float inv = 1.0f / static_cast<float>(std::min(q, w_ - lx * q) * ny);
                                    for (int c = 0; c < nc_; ++c)
                                        r[static_cast<std::size_t>(lx) * nc_ + c] = sr[static_cast<std::size_t>(lx - lx0) * nc_ + c] * inv;
                                }
                            }
                            in[s].mark(lx0, ly0);
                        }
                    });
                    st_.fillMs += msSince(tf);
                    gather(L, in[s], hl, 0, hl, lv.acc[s]);
                    in[s].clear();
                }
            }
            lv.ax.planUp(wl, w_, q);
            lv.ay.planUp(hl, h_, q);
        }
    }

    // B33: one 32 x 32 tile of the still into all layers of level q (layers kLo .. kLo + nL - 1), sparse level tiles.
    template <int NC>
    void scanTile(int q, int kLo, int nL, int ftx, int fty, int ltx, int lty, int sides, const std::vector<std::uint32_t>& slot,
                  std::vector<float>& pool, std::vector<unsigned char>& hit) {
        const int x0 = ftx * kTile, x1 = std::min(x0 + kTile, w_);
        const int y0 = fty * kTile, y1 = std::min(y0 + kTile, h_);
        const int ltxi = x0 / q / kTile, ltyi = y0 / q / kTile;  // the level tile (one per 32-px tile of the still)
        const std::size_t tileFloats = static_cast<std::size_t>(kTile) * kTile * NC;
        float* base[2][16];
        int nLc = std::min(nL, 16);
        for (int s = 0; s < 2; ++s)
            for (int li = 0; li < nLc; ++li) {
                base[s][li] = nullptr;
                if (s >= sides) continue;
                const std::uint32_t sl = slot[((static_cast<std::size_t>(s) * nL + li) * lty + ltyi) * ltx + ltxi];
                if (sl != 0) base[s][li] = pool.data() + static_cast<std::size_t>(sl - 1) * tileFloats;
            }
        bool touched[2][16] = {};
        const int lx0 = ltxi * kTile, ly0 = ltyi * kTile;
        for (int y = y0; y < y1; ++y) {
            const std::int16_t* rr = radQ_.data() + static_cast<std::size_t>(y) * w_;
            const int lyo = (y / q - ly0) * kTile;
            for (int x = x0; x < x1; ++x) {
                const int rq = rr[x];
                const int qi = std::abs(rq);
                const float un = uLut_[0][static_cast<std::size_t>(qi)];
                if (un <= 0.0f) continue;
                const int side = rq > 0 ? 0 : 1;
                float u[4];
                if (NC == 6) {
                    lanes(qi, side == 0, u);
                } else {
                    u[0] = u[1] = u[2] = un;
                }
                const float ulo = std::min(u[0], std::min(u[1], u[2])), uhi = std::max(u[0], std::max(u[1], u[2]));
                const int ka = std::max(static_cast<int>(ulo), kLo), kb = std::min(static_cast<int>(uhi) + 1, kLo + nLc - 1);
                if (ka > kb) continue;
                float c[3];
                bool have = false;
                for (int k = ka; k <= kb; ++k) {
                    const float kf = static_cast<float>(k);
                    // the per-layer pass's own window and weights (fill / fillTile)
                    if (un < kf - 1.5f || un > kf + 1.5f) continue;
                    float wl[3];
                    for (int l = 0; l < 3; ++l) wl[l] = std::max(0.0f, 1.0f - std::fabs(u[l] - kf));
                    if (!(wl[0] > 0.0f || wl[1] > 0.0f || wl[2] > 0.0f)) continue;
                    const int li = k - kLo;
                    float* tb = base[side][li];
                    if (tb == nullptr) continue;  // cannot happen: the bits allocated it
                    if (!have) {
                        if (side != 0 || !exclFillAt(x, y, c)) lin(x, y, c);
                        have = true;
                    }
                    float* o = tb + static_cast<std::size_t>(lyo + (x / q - lx0)) * NC;
                    o[0] += wl[0] * c[0];
                    o[1] += wl[1] * c[1];
                    o[2] += wl[2] * c[2];
                    o[3] += wl[0];
                    if (NC == 6) {
                        o[4] += wl[1];
                        o[5] += wl[2];
                    }
                    touched[side][li] = true;
                }
            }
        }
        for (int s = 0; s < sides; ++s)
            for (int li = 0; li < nLc; ++li)
                if (touched[s][li]) {
                    const std::uint32_t sl = slot[((static_cast<std::size_t>(s) * nL + li) * lty + ltyi) * ltx + ltxi];
                    __atomic_store_n(&hit[sl], 1, __ATOMIC_RELAXED);
                }
    }

    template <int NC>
    static void bilinearT(const TileBuf& acc, const Axis& ax, const Axis& ay, int x, int y, float* P) {
        const int x0 = ax.i0[static_cast<std::size_t>(x)], x1 = ax.i1[static_cast<std::size_t>(x)];
        const float* r0 = acc.row(ay.i0[static_cast<std::size_t>(y)]);
        const float* r1 = acc.row(ay.i1[static_cast<std::size_t>(y)]);
        const float wx = ax.w[static_cast<std::size_t>(x)], wy = ay.w[static_cast<std::size_t>(y)];
        for (int l = 0; l < NC; ++l) {
            const float t = r0[x0 * NC + l] * (1 - wx) + r0[x1 * NC + l] * wx;
            const float v = r1[x0 * NC + l] * (1 - wx) + r1[x1 * NC + l] * wx;
            P[l] += t * (1 - wy) + v * wy;
        }
    }

    struct Pending {
        int y0 = 0, rows = 0, next = 0;
        std::vector<float> px;  // rows x w x 3 linear results (NaN: untouched)
    };

    // Levels 1 and 2 in row bands, then the composite.
    void bands() {
        const int K1 = maxK(1), K2 = maxK(2);
        const int band = std::max(p_.band, 8);
        const bool has2 = hasLevel(2);
        const int wl2 = (w_ + 1) / 2, hl2 = (h_ + 1) / 2;
        Axis up2x, up2y, idx, idy;
        idx.planUp(w_, w_, 1);
        idy.planUp(h_, h_, 1);
        idx.i1 = idx.i0;  // identity: no neighbour (the band accumulator ends at the band)
        idy.i1 = idy.i0;
        if (has2) {
            up2x.planUp(wl2, w_, 2);
            up2y.planUp(hl2, h_, 2);
        }
        std::vector<const Layer*> l1, l2;
        for (const Layer& L : layers_) {
            if (L.q == 1) l1.push_back(&L);
            if (L.q == 2) l2.push_back(&L);
        }
        // The full-res rows band [Y0, Y1) reads: its own rows plus the level-1 and level-2 halos (whole 2x2 boxes).
        auto region = [&](int Y0, int Y1, int& ly0, int& ly1, int& ry0, int& ry1) {
            ly0 = ly1 = 0;
            ry0 = std::max(Y0 - K1, 0);
            ry1 = std::min(Y1 + K1, h_);
            if (has2) {
                ly0 = up2y.i0[static_cast<std::size_t>(Y0)];
                ly1 = up2y.i1[static_cast<std::size_t>(Y1 - 1)] + 1;
                const int iy0 = std::max(ly0 - K2, 0), iy1 = std::min(ly1 + K2, hl2);
                ry0 = std::min(ry0, iy0 * 2);
                ry1 = std::max(ry1, std::min(iy1 * 2, h_));
            }
            ry0 &= ~1;
            ry1 = std::min(ry1 + (ry1 & 1), h_);
        };
        const int nc = nc_;
        // buffers reused across bands (kept zero)
        const int maxRows = std::min(h_, band + 4 * std::max(K1, K2) + 16);
        TileBuf in1[2], in2[2], acc1[2], acc2[2];
        for (int s = 0; s < 2; ++s) {
            in1[s].init(0, maxRows, w_, K1 + 2, nc);
            acc1[s].init(0, band, w_, 0, nc);
            if (has2) {
                in2[s].init(0, maxRows / 2 + 2, wl2, K2 + 2, nc);
                acc2[s].init(0, band / 2 + 4, wl2, 0, nc);
            }
        }
        linBand_.assign(static_cast<std::size_t>(maxRows + 2) * w_ * 3, 0.0f);
        double bytes = levelBytes_ + static_cast<double>(radQ_.size()) * 2 + static_cast<double>(linBand_.size()) * 4;
        for (int s = 0; s < 2; ++s) bytes += in1[s].bytes() + in2[s].bytes() + acc1[s].bytes() + acc2[s].bytes();
        // The still is written in place, so a finished row is held back until no later band reads it.
        std::vector<Pending> pending, spare;
        auto flush = [&](int below) {
            const auto ts = Clock::now();
            for (Pending& pb : pending) {
                const int stop = std::min(pb.y0 + pb.rows, below);
                if (stop > pb.next) {
                    const int a0 = pb.next;
                    parallelRows(stop - a0, ex_, [&](int a, int b) {
                        for (int y = a0 + a; y < a0 + b; ++y) {
                            const float* r = pb.px.data() + static_cast<std::size_t>(y - pb.y0) * w_ * 3;
                            for (int x = 0; x < w_; ++x) {
                                if (std::isnan(r[x * 3])) continue;
                                const float e[3] = {toneLut_(r[x * 3]), toneLut_(r[x * 3 + 1]), toneLut_(r[x * 3 + 2])};
                                store(x, y, e);
                            }
                        }
                    });
                    pb.next = stop;
                }
            }
            std::size_t keep = 0;
            for (std::size_t i = 0; i < pending.size(); ++i) {
                if (pending[i].next >= pending[i].y0 + pending[i].rows) {
                    spare.push_back(std::move(pending[i]));
                } else {
                    if (keep != i) pending[keep] = std::move(pending[i]);
                    ++keep;
                }
            }
            pending.resize(keep);
            st_.storeMs += msSince(ts);
        };
        std::vector<float> gBand(gout_ ? static_cast<std::size_t>(band) * w_ : 0);
        std::vector<std::uint8_t> tBand(gout_ ? static_cast<std::size_t>(band) * w_ : 0);
        bytes += static_cast<double>(band) * w_ * 3 * 4 * 3;
        st_.peakBytes = std::max(st_.peakBytes, bytes);
        for (int Y0 = 0; Y0 < h_; Y0 += band) {
            const int Y1 = std::min(Y0 + band, h_);
            const int bandRows = Y1 - Y0;
            int ly0, ly1, ry0, ry1;
            region(Y0, Y1, ly0, ly1, ry0, ry1);
            // the band's linear pixels (read by the fills and the composite), before any of its rows is overwritten
            {
                const auto tl = Clock::now();
                const int la = ry0, lb = std::min(ry1, ry0 + maxRows + 2);
                // B33: the rows the previous band already linearised (its lower halo) are moved, not recomputed
                int from = la;
                if (linY1_ > la && linY0_ <= la && linY1_ <= lb) {
                    std::memmove(linBand_.data(), linBand_.data() + static_cast<std::size_t>(la - linY0_) * w_ * 3,
                                 static_cast<std::size_t>(linY1_ - la) * w_ * 3 * sizeof(float));
                    from = linY1_;
                }
                linY0_ = linY1_ = 0;
                const int f0 = from;
                parallelRows(lb - f0, ex_, [&](int a, int b) {
                    for (int y = f0 + a; y < f0 + b; ++y)
                        for (int x = 0; x < w_; ++x) linAt(x, y, linBand_.data() + (static_cast<std::size_t>(y - la) * w_ + x) * 3);
                });
                linY0_ = la;
                linY1_ = lb;
                st_.linMs += msSince(tl);
            }
            for (int s = 0; s < 2; ++s) {
                acc1[s].clear();
                acc1[s].rebase(Y0, bandRows);
                in1[s].rebase(ry0, ry1 - ry0);
                if (has2) {
                    acc2[s].clear();
                    acc2[s].rebase(ly0, ly1 - ly0);
                    in2[s].rebase(ry0 / 2, (ry1 + 1) / 2 - ry0 / 2);
                }
            }
            TileBuf* s1[2] = {&in1[0], &in1[1]};
            for (const Layer* L : l1) {
                fill(*L, ry0, ry1, s1);
                for (int s = 0; s < 2; ++s) {
                    if (!in1[s].any()) continue;
                    gather(*L, in1[s], h_, Y0, Y1, acc1[s]);
                    in1[s].clear();
                }
            }
            if (has2) {
                TileBuf* s2[2] = {&in2[0], &in2[1]};
                for (const Layer* L : l2) {
                    fill(*L, ry0, ry1, s2);
                    for (int s = 0; s < 2; ++s) {
                        if (!in2[s].any()) continue;
                        gather(*L, in2[s], hl2, ly0, ly1, acc2[s]);
                        in2[s].clear();
                    }
                }
            }
            Pending pb;
            if (!spare.empty()) {
                pb = std::move(spare.back());
                spare.pop_back();
            }
            pb.y0 = Y0;
            pb.rows = bandRows;
            pb.next = Y0;
            pb.px.resize(static_cast<std::size_t>(band) * w_ * 3);
            std::fill(pb.px.begin(), pb.px.end(), std::numeric_limits<float>::quiet_NaN());
            const auto tc = Clock::now();
            std::vector<Src> srcs;
            for (int sd = 0; sd < 2; ++sd) {
                srcs.push_back({&acc1[sd], &idx, &idy, sd, 1});
                if (has2) srcs.push_back({&acc2[sd], &up2x, &up2y, sd, 2});
                for (const Level& lv : levels_) srcs.push_back({&lv.acc[sd], &lv.ax, &lv.ay, sd, lv.q});
            }
            const int xt = tilesW_;
            parallelRows(bandRows, ex_, [&](int a, int b) {
                if (nc == 6) {
                    compositeRows<6>(srcs.data(), srcs.size(), Y0, a, b, xt, pb, gBand, tBand);
                } else {
                    compositeRows<4>(srcs.data(), srcs.size(), Y0, a, b, xt, pb, gBand, tBand);
                }
            });
            st_.compositeMs += msSince(tc);
            // B33: the tone curve is re-applied as the rows are stored (flush), one pass less over the band
            if (gout_) {
                // B33: in parallel over groups of rows sharing a gain cell row (disjoint cells)
                const auto tg = Clock::now();
                const int gw = tone_.gainW;
                std::vector<int> starts;
                for (int i = 0; i < bandRows; ++i)
                    if (i == 0 || cellY_[static_cast<std::size_t>(Y0 + i)] != cellY_[static_cast<std::size_t>(Y0 + i - 1)]) starts.push_back(i);
                starts.push_back(bandRows);
                parallelRows(static_cast<int>(starts.size()) - 1, ex_, [&](int ga, int gb) {
                    for (int i = starts[static_cast<std::size_t>(ga)]; i < starts[static_cast<std::size_t>(gb)]; ++i) {
                        const std::size_t row = static_cast<std::size_t>(cellY_[static_cast<std::size_t>(Y0 + i)]) * gw;
                        const float* gr = gBand.data() + static_cast<std::size_t>(i) * w_;
                        const std::uint8_t* tr = tBand.data() + static_cast<std::size_t>(i) * w_;
                        // runs of pixels in the same cell summed first (4 wide on the quarter grid)
                        for (int x = 0; x < w_;) {
                            const int cx = cellX_[static_cast<std::size_t>(x)];
                            double sum = 0.0;
                            int n = 0;
                            std::uint8_t t = 0;
                            for (; x < w_ && cellX_[static_cast<std::size_t>(x)] == cx; ++x, ++n) {
                                sum += gr[x];
                                t |= tr[x];
                            }
                            const std::size_t ci = row + static_cast<std::size_t>(cx);
                            gSum_[ci] += sum;
                            gCnt_[ci] += n;
                            gTouch_[ci] |= t;
                        }
                    }
                });
                st_.gainMs += msSince(tg);
            }
            pending.push_back(std::move(pb));
            int nly0, nly1, nry0 = h_, nry1;
            if (Y1 < h_) region(Y1, std::min(Y1 + band, h_), nly0, nly1, nry0, nry1);
            flush(nry0);
        }
        flush(h_);
    }

    struct Src {
        const TileBuf* acc;
        const Axis* ax;
        const Axis* ay;
        int side;
        int q;
    };

    // B33: the composite of band rows [a, b) (band starting at Y0). Per output row, each side's sources are summed
    // row-wise first (level rows lerped vertically at level resolution, then horizontally into the row, only on the
    // 32-px tiles a source can reach), then each pixel is finished from the two sums. Same arithmetic as the per-pixel
    // bilinear of every source it replaces, in a different order (float rounding only).
    template <int NC>
    void compositeRows(const Src* srcs, std::size_t ns, int Y0, int a, int b, int xt, Pending& pb, std::vector<float>& gBand,
                       std::vector<std::uint8_t>& tBand) {
        // per-thread scratch, all-zero between uses (only touched tiles are re-zeroed)
        thread_local std::vector<float> sum[2];
        thread_local std::vector<unsigned char> touched[2];
        thread_local std::vector<float> vrow;
        thread_local std::vector<unsigned char> fl;
        fl.resize(ns * static_cast<std::size_t>(xt));
        for (int s = 0; s < 2; ++s) {
            if (sum[s].size() != static_cast<std::size_t>(w_) * NC || touched[s].size() != static_cast<std::size_t>(xt)) {
                sum[s].assign(static_cast<std::size_t>(w_) * NC, 0.0f);
                touched[s].assign(static_cast<std::size_t>(xt), 0);
            }
        }
        for (int i = a; i < b; ++i) {
            const int y = Y0 + i;
            const int tyFull = y / kTile;
            const std::uint64_t* lm = layerMask_.data() + static_cast<std::size_t>(tyFull) * tilesW_;
            // which sources can be non-zero in each 32-px column tile of this row
            bool anyFront = false;
            for (std::size_t si = 0; si < ns; ++si) {
                const Src& sr = srcs[si];
                const int r0 = sr.ay->i0[static_cast<std::size_t>(y)] / kTile, r1 = sr.ay->i1[static_cast<std::size_t>(y)] / kTile;
                for (int t = 0; t < xt; ++t) {
                    bool f = false;
                    // the background does not show through a sharp pixel: a tile of sharp pixels only takes the front
                    if (sr.side == 1 || lm[t] != 0) {
                        const int c0 = sr.ax->i0[static_cast<std::size_t>(t) * kTile] / kTile;
                        const int c1 = sr.ax->i1[static_cast<std::size_t>(std::min(t * kTile + kTile - 1, w_ - 1))] / kTile;
                        for (int c = c0; c <= c1 && !f; ++c) f = sr.acc->tile(c, r0) || sr.acc->tile(c, r1);
                    }
                    fl[si * xt + t] = f ? 1 : 0;
                    anyFront = anyFront || (f && sr.side == 1);
                }
            }
            // the two sums over the flagged tiles
            for (int s = 0; s < 2; ++s)
                for (int t = 0; t < xt; ++t)
                    if (touched[s][static_cast<std::size_t>(t)]) {
                        const int x0 = t * kTile, x1 = std::min(x0 + kTile, w_);
                        std::fill(sum[s].begin() + static_cast<std::ptrdiff_t>(x0) * NC, sum[s].begin() + static_cast<std::ptrdiff_t>(x1) * NC, 0.0f);
                        touched[s][static_cast<std::size_t>(t)] = 0;
                    }
            for (std::size_t si = 0; si < ns; ++si) {
                const Src& sr = srcs[si];
                const unsigned char* f = fl.data() + si * xt;
                float* S = sum[sr.side].data();
                unsigned char* tch = touched[sr.side].data();
                if (sr.q == 1) {
                    const float* row = sr.acc->row(y);
                    for (int t = 0; t < xt; ++t) {
                        if (!f[t]) continue;
                        tch[t] = 1;
                        const int e0 = t * kTile * NC, e1 = std::min(t * kTile + kTile, w_) * NC;
                        for (int e = e0; e < e1; ++e) S[e] += row[e];
                    }
                    continue;
                }
                const float* r0 = sr.acc->row(sr.ay->i0[static_cast<std::size_t>(y)]);
                const float* r1 = sr.acc->row(sr.ay->i1[static_cast<std::size_t>(y)]);
                const float wy = sr.ay->w[static_cast<std::size_t>(y)];
                const int* i0 = sr.ax->i0.data();
                const int* i1 = sr.ax->i1.data();
                const float* wxs = sr.ax->w.data();
                for (int t = 0; t < xt;) {
                    if (!f[t]) {
                        ++t;
                        continue;
                    }
                    int t1 = t + 1;
                    while (t1 < xt && f[t1]) ++t1;
                    const int x0 = t * kTile, x1 = std::min(t1 * kTile, w_);
                    for (int tt = t; tt < t1; ++tt) tch[tt] = 1;
                    // the level columns this run reads, lerped vertically once
                    const int l0 = i0[x0], l1 = i1[x1 - 1];
                    vrow.resize(static_cast<std::size_t>(l1 - l0 + 1) * NC);
                    for (int lx = l0; lx <= l1; ++lx)
                        for (int l = 0; l < NC; ++l)
                            vrow[static_cast<std::size_t>(lx - l0) * NC + l] = r0[lx * NC + l] * (1 - wy) + r1[lx * NC + l] * wy;
                    const float* v = vrow.data() - static_cast<std::ptrdiff_t>(l0) * NC;
                    for (int x = x0; x < x1; ++x) {
                        const float wx = wxs[x];
                        const float* va = v + static_cast<std::ptrdiff_t>(i0[x]) * NC;
                        const float* vb = v + static_cast<std::ptrdiff_t>(i1[x]) * NC;
                        float* o = S + static_cast<std::size_t>(x) * NC;
                        for (int l = 0; l < NC; ++l) o[l] += va[l] * (1 - wx) + vb[l] * wx;
                    }
                    t = t1;
                }
            }
            const std::int16_t* rr = radQ_.data() + static_cast<std::size_t>(y) * w_;
            float* orow = pb.px.data() + static_cast<std::size_t>(i) * w_ * 3;
            const float zero[NC] = {};
            const float* linRow = (y >= linY0_ && y < linY1_) ? linBand_.data() + static_cast<std::size_t>(y - linY0_) * w_ * 3 : nullptr;
            const float* uN = uLut_[0].data();
            float* gRow = gout_ ? gBand.data() + static_cast<std::size_t>(i) * w_ : nullptr;
            std::uint8_t* tRow = gout_ ? tBand.data() + static_cast<std::size_t>(i) * w_ : nullptr;
            for (int x = 0; x < w_; ++x) {
                const int rq = rr[x];
                const float un = uN[std::abs(rq)];
                const float w0 = std::max(0.0f, 1.0f - un);
                if (gout_) {
                    tRow[x] = 0;
                    gRow[x] = 0.0f;
                }
                if (w0 >= 1.0f && !anyFront) {
                    if (gout_) gRow[x] = gainUnchanged(x, y);
                    continue;
                }
                const int t = x / kTile;
                const float* P0 = touched[0][static_cast<std::size_t>(t)] && w0 < 1.0f ? sum[0].data() + static_cast<std::size_t>(x) * NC : zero;
                const float* P1 = touched[1][static_cast<std::size_t>(t)] ? sum[1].data() + static_cast<std::size_t>(x) * NC : zero;
                float af[3], ab[3];
                for (int l = 0; l < 3; ++l) {
                    af[l] = P1[NC == 6 ? 3 + l : 3];
                    ab[l] = P0[NC == 6 ? 3 + l : 3];
                }
                const float afMax = std::max(af[0], std::max(af[1], af[2]));
                if (w0 >= 1.0f && afMax < 1e-6f) {  // untouched: keep the input exactly
                    if (gout_) gRow[x] = gainUnchanged(x, y);
                    continue;
                }
                float c[3];
                if (linRow != nullptr) {
                    c[0] = linRow[x * 3];
                    c[1] = linRow[x * 3 + 1];
                    c[2] = linRow[x * 3 + 2];
                } else {
                    linAt(x, y, c);
                }
                const bool fr = rq < 0 && un > 0.0f;
                float rc[3] = {0, 0, 0};
                float nearS = 0.0f;
                if (fr) {
                    rearAt(x, y, rc);
                    nearS = static_cast<float>(smoothstep(0.0, kRearNear, nearAt(x, y, -rq / 64.0)));
                }
                // one reciprocal per alpha (per lane with the CA)
                float rf[3], rb[3];
                for (int l = 0; l < (NC == 6 ? 3 : 1); ++l) {
                    rf[l] = af[l] > 1e-4f ? 1.0f / af[l] : 0.0f;
                    rb[l] = ab[l] > 1e-4f ? 1.0f / ab[l] : 0.0f;
                }
                if (NC == 4) {
                    rf[1] = rf[2] = rf[0];
                    rb[1] = rb[2] = rb[0];
                }
                float* o = orow + static_cast<std::size_t>(x) * 3;
                float yb = 0.0f;
                for (int l = 0; l < 3; ++l) {
                    const float fgn = af[l] > 1e-4f ? P1[l] * rf[l] : c[l];
                    const float bgb = ab[l] > 1e-4f ? P0[l] * rb[l] : fgn;
                    float lv;
                    if (!fr) {
                        const float mid = w0 * c[l] + (1.0f - w0) * bgb;
                        const float a1 = std::min(af[l], 1.0f);  // overlapping front spreads are normalised
                        lv = a1 * fgn + (1.0f - a1) * mid;
                    } else {
                        // a pixel in front: covered by the front blur and its own sharp share; the rest shows what is
                        // behind it (the behind blur, else the occluded background at its edge)
                        const float cov = af[l] + w0;
                        const float own = P1[l] + w0 * c[l];
                        if (cov >= 1.0f) {
                            lv = own / cov;
                        } else {
                            float hid = bgb;
                            if (!(ab[l] > 1e-4f)) {
                                const float se = static_cast<float>(smoothstep(kRearEdgeLo, kRearEdgeHi, 1.0 - cov)) * nearS;
                                hid = se * rc[l] + (1.0f - se) * fgn;
                            }
                            lv = own + (1.0f - cov) * hid;
                        }
                    }
                    yb += kLuma[l] * lv;
                    o[l] = lv;
                }
                if (gout_) {
                    gRow[x] = gainOfLuma(yb);
                    tRow[x] = 1;
                }
            }
        }
        for (int s = 0; s < 2; ++s)
            for (int t = 0; t < xt; ++t)
                if (touched[s][static_cast<std::size_t>(t)]) {
                    const int x0 = t * kTile, x1 = std::min(x0 + kTile, w_);
                    std::fill(sum[s].begin() + static_cast<std::ptrdiff_t>(x0) * NC, sum[s].begin() + static_cast<std::ptrdiff_t>(x1) * NC, 0.0f);
                    touched[s][static_cast<std::size_t>(t)] = 0;
                }
    }

    void store(int x, int y, const float o[3]) {
        if (im_.rgba != nullptr) {
            std::uint8_t* px = im_.rgba + static_cast<std::size_t>(y) * im_.stride + static_cast<std::size_t>(x) * 4;
            for (int c = 0; c < 3; ++c) px[c] = static_cast<std::uint8_t>(std::min(std::max(o[c], 0.0f), 1.0f) * 255.0f + 0.5f);
        } else {
            float* px = im_.rgb + static_cast<std::size_t>(y) * im_.stride + static_cast<std::size_t>(x) * 3;
            for (int c = 0; c < 3; ++c) px[c] = o[c];
        }
    }

    const Still& im_;
    const BokehTone& tone_;
    Curve curve_;
    ToneLut toneLut_;
    ToneLut lsdrLut_, gainLut_;  // B33: the HDR continuation's SDR luminance and the gain out of a linear luma
    const BokehParams& p_;
    BokehStats& st_;
    Exec& ex_;
    MapOut* mapOut_ = nullptr;
    std::vector<float> map_;
    std::vector<std::int16_t> radQ_;
    std::vector<double> rad_, rad2_;
    int mw_ = 0, mh_ = 0, w_ = 0, h_ = 0, kmax_ = 1, tilesW_ = 0, tilesH_ = 0, nc_ = 4;
    int fw_ = 1;  // B33.1: the working grid's cell size (px)
    std::vector<unsigned char> excl_;  // B33.1: 1 = behind sources take the clean background's colour, 2 = a clean cell
    std::vector<float> exclFill_;      // B33.1: that colour per working cell (empty: none)
    std::vector<std::uint64_t> layerMask_, layerMaskB_, layerMaskF_;  // B33: all, behind (q > 0), front (q < 0)
    std::vector<float> uLut_[3];
    Axis gX_, gY_;
    bool ca_ = false, tiled_ = false, hdr_ = false, gout_ = false, front_ = false;
    std::vector<int> cellX_, cellY_;
    std::vector<double> gSum_;
    std::vector<int> gCnt_;
    std::vector<std::uint8_t> gTouch_;
    double log2Lk_ = 0;
    double beta_ = 0, hd_ = 1, xk_ = 0, lk_ = 1, levelBytes_ = 0;
    std::vector<float> inv_;
    float lut_[256] = {};
    std::vector<Layer> layers_;
    std::vector<Level> levels_;
    std::vector<float> linBand_;
    int linY0_ = 0, linY1_ = 0;
    std::vector<float> rear_;
    int rearW_ = 1, rearH_ = 1;
    struct NearLevel {
        int w = 1, h = 1;
        std::vector<float> share;
        Axis ax, ay;
    };
    std::vector<NearLevel> nearLv_;
    Axis rearX_, rearY_;
};

std::string validate(const Still& im, const BokehTone& t, const BokehDepth& d, const BokehParams& p) {
    if (im.w < 2 || im.h < 2 || im.w > 20000 || im.h > 20000) return "still size out of range";
    if (t.curve == nullptr || t.curvePoints < 2 || !(t.curveHi > t.curveLo)) return "bad tone curve";
    if (d.depth == nullptr || d.width < 3 || d.height < 3) return "depth map missing";
    if (!(p.focalMm > 1.0f) || !(p.aperture > 0.5f) || !(p.phoneN > 0.5f)) return "bad lens parameters";
    if (!(p.focusM * 1000.0f > p.focalMm * 1.01f)) return "focus distance inside the focal length";
    if (!(p.maxCoc > 0.0f) || p.maxCoc > 0.25f || p.workMax < 16) return "bad cap or working size";
    if (t.gainLog2 != nullptr && (t.gainW < 1 || t.gainH < 1)) return "bad gain map size";
    return "";
}

std::string renderImpl(Still& im, const BokehTone& tone, const BokehDepth& d, const BokehParams& p, BokehStats& st, MapOut* mo = nullptr) {
    st = BokehStats();
    const std::string err = validate(im, tone, d, p);
    if (!err.empty()) return err;
    if (!(d.confidence >= kBokehUsable)) {
        char buf[96];
        std::snprintf(buf, sizeof(buf), "depth confidence %.2f below %.2f", static_cast<double>(d.confidence), static_cast<double>(kBokehUsable));
        st.reason = buf;
        return "";
    }
    if (!(bokehPhoneFactor(p.aperture, p.phoneN) > 0.0)) {
        char buf[128];
        std::snprintf(buf, sizeof(buf), "phone depth of field (f/%g equivalent) already as deep as f/%g", static_cast<double>(p.phoneN),
                      static_cast<double>(p.aperture));
        st.reason = buf;
        st.phoneFactor = 0;
        return "";
    }
    Exec ex;
    ex.threads = std::min(std::max(p.threads, 1), kMaxThreads);
    ex.nice = p.nice;
    ex.bigCores = p.bigCores;
    ex.spare = p.spareBigCores > 0 ? 1 : 0;
#if defined(__linux__)
    // the calling thread joins every region: pin it with the workers for the render, then restore its mask
    cpu_set_t prev;
    CPU_ZERO(&prev);
    const int tid = threadId();
    const bool pinned = p.bigCores && bigSet() != nullptr && sched_getaffinity(tid, sizeof(prev), &prev) == 0;
    if (pinned) pinThread(tid, p.spareBigCores > 0 ? 2 : 1);
#endif
    std::string res;
    {
        Renderer r(im, tone, p, st, ex, mo);
        res = r.run(d);
    }
#if defined(__linux__)
    if (pinned) sched_setaffinity(tid, sizeof(prev), &prev);
    st.bigCoresAvailable = bigSet() != nullptr;
    st.spareCores = p.bigCores && p.spareBigCores > 0 && bigSetSpare() != nullptr ? 1 : 0;
#endif
    st.threads = ex.threads;
    st.cpuMask = ex.cpus.load();
    st.workerNice = ex.niceSeen.load();
    st.callerNice = niceOf(threadId());
    st.regions = ex.regions.load();
    return res;
}

// ------------------------------------------------------------------------------------------------ B33.2 matte

constexpr double kMatteLo = 0.5, kMatteHi = 1.5;  // alpha 1 below 0.5 px of blur, 0 from 1.5 px (output px)
constexpr double kMatteEps = 2e-3;                // grey guided filter regulariser (encoded luma 0..1)
constexpr int kMatteRMin = 4, kMatteRMax = 12;

// The background's predicted blur radius (output px of a still [w] wide): the thin-lens disc at the far anchor (infinity
// when unset), less the in-focus band, times the phone factor, capped. What the half-resolution decision looks at.
double predictedBgRadius(const BokehParams& p, int w) {
    const double f = p.focalMm;
    const double base = f * f / (p.aperture * (p.focusM * 1000.0 - f));
    const double ds = 1.0 / p.focusM;
    const double dfar = (p.farM <= 0.0f || p.farM <= p.focusM) ? 0.0 : 1.0 / p.farM;
    const double x = std::max(ds - dfar - 1.5 * static_cast<double>(std::max(p.focusBandD, 0.0f)), 0.0);
    const double b = base * x / ds * bokehPhoneFactor(p.aperture, p.phoneN);
    return std::min(b / kFfWidthMm * w / 2.0, p.maxCoc * w / 2.0);
}

// Separable box mean (radius r, clamped windows) of nc interleaved channels over rows [0, h) x cols [0, w).
void boxMean(std::vector<float>& v, int w, int h, int nc, int r, Exec& ex) {
    std::vector<float> t(v.size());
    parallelRows(h, ex, [&](int a, int b) {
        std::vector<double> acc(static_cast<std::size_t>(nc));
        for (int y = a; y < b; ++y) {
            const float* s = v.data() + static_cast<std::size_t>(y) * w * nc;
            float* o = t.data() + static_cast<std::size_t>(y) * w * nc;
            std::fill(acc.begin(), acc.end(), 0.0);
            int lo = 0, hi = -1;  // window [lo, hi]
            for (int x = 0; x < w; ++x) {
                const int nlo = std::max(x - r, 0), nhi = std::min(x + r, w - 1);
                while (hi < nhi) {
                    ++hi;
                    for (int c = 0; c < nc; ++c) acc[c] += s[static_cast<std::size_t>(hi) * nc + c];
                }
                while (lo < nlo) {
                    for (int c = 0; c < nc; ++c) acc[c] -= s[static_cast<std::size_t>(lo) * nc + c];
                    ++lo;
                }
                const double inv = 1.0 / (hi - lo + 1);
                for (int c = 0; c < nc; ++c) o[static_cast<std::size_t>(x) * nc + c] = static_cast<float>(acc[c] * inv);
            }
        }
    });
    parallelRows(w, ex, [&](int a, int b) {
        std::vector<double> acc(static_cast<std::size_t>(nc) * (b - a));
        int lo = 0, hi = -1;
        for (int y = 0; y < h; ++y) {
            const int nlo = std::max(y - r, 0), nhi = std::min(y + r, h - 1);
            while (hi < nhi) {
                ++hi;
                const float* s = t.data() + (static_cast<std::size_t>(hi) * w + a) * nc;
                for (std::size_t i = 0; i < acc.size(); ++i) acc[i] += s[i];
            }
            while (lo < nlo) {
                const float* s = t.data() + (static_cast<std::size_t>(lo) * w + a) * nc;
                for (std::size_t i = 0; i < acc.size(); ++i) acc[i] -= s[i];
                ++lo;
            }
            const double inv = 1.0 / (hi - lo + 1);
            float* o = v.data() + (static_cast<std::size_t>(y) * w + a) * nc;
            for (std::size_t i = 0; i < acc.size(); ++i) o[i] = static_cast<float>(acc[i] * inv);
        }
    });
}

// B33.2: the blur (at full or half resolution) composited over the sharp still through a soft full-res alpha matte.
// alpha0 = 1 - smoothstep(0.5, 1.5, |radius|) from the working grid's radius map (bilinear, output px); one grey guided
// filter (He et al.) on the sharp still's encoded luma moves the alpha transition onto the image edge. It runs over the
// whole bounding box of the transition (no tiles, so no seams); outside it alpha is exactly 0 or 1. The radius itself
// (and so the blur) still follows the depth continuously; the matte only decides how much of the sharp pixel shows.
// B33.3: the caller pinned with the workers for the whole matte render (alpha.3: renderImpl restored the caller's mask
// on return, so the matte and up-sample stages ran on any CPU, little cores included: cpus [0..6] on the device).
struct CallerPin {
#if defined(__linux__)
    cpu_set_t prev;
    int tid = 0;
    bool pinned = false;
#endif
    explicit CallerPin(const BokehParams& p) {
#if defined(__linux__)
        CPU_ZERO(&prev);
        tid = threadId();
        pinned = p.bigCores && bigSet() != nullptr && sched_getaffinity(tid, sizeof(prev), &prev) == 0;
        if (pinned) pinThread(tid, p.spareBigCores > 0 ? 2 : 1);
#else
        (void)p;
#endif
    }
    ~CallerPin() {
#if defined(__linux__)
        if (pinned) sched_setaffinity(tid, sizeof(prev), &prev);
#endif
    }
};

std::string renderMatte(Still& im, const BokehTone& tone, const BokehDepth& d, const BokehParams& p, BokehStats& st) {
    const auto t0 = Clock::now();
    const CallerPin callerPin(p);
    const int w = im.w, h = im.h;
    const int q = (p.halfAbove > 0.0f && w >= 64 && h >= 64 && predictedBgRadius(p, w) >= p.halfAbove) ? 2 : 1;
    MapOut mo;
    std::string err;
    BokehParams p2 = p;
    p2.matte = true;
    std::vector<float> half;
    std::vector<std::uint8_t> sharp;  // full-res mode: the sharp still (RGBA8 rows or float RGB as bytes)
    const int w2 = (w + q - 1) / q, h2 = (h + q - 1) / q;
    double downMs = 0;
    Exec ex;
    ex.threads = std::min(std::max(p.threads, 1), kMaxThreads);
    ex.nice = p.nice;
    ex.bigCores = p.bigCores;
    ex.spare = p.spareBigCores > 0 ? 1 : 0;
    // the half still (box 2x2 of the encoded values)
    if (q == 2) {
        half.assign(static_cast<std::size_t>(w2) * h2 * 3, 0.0f);
        const auto td = Clock::now();
        parallelRows(h2, ex, [&](int a, int b) {
            for (int yy = a; yy < b; ++yy) {
                for (int x2 = 0; x2 < w2; ++x2) {
                    float acc[3] = {0, 0, 0};
                    int n = 0;
                    for (int y = yy * 2; y < std::min(yy * 2 + 2, h); ++y)
                        for (int x = x2 * 2; x < std::min(x2 * 2 + 2, w); ++x) {
                            for (int c = 0; c < 3; ++c) acc[c] += im.enc(x, y, c);
                            ++n;
                        }
                    float* o = half.data() + (static_cast<std::size_t>(yy) * w2 + x2) * 3;
                    for (int c = 0; c < 3; ++c) o[c] = acc[c] / n;
                }
            }
        });
        downMs = msSince(td);
    }
    Still hs;
    if (q == 2) {
        hs.rgb = half.data();
        hs.stride = static_cast<std::size_t>(w2) * 3;
        hs.w = w2;
        hs.h = h2;
        err = renderImpl(hs, tone, d, p2, st, &mo);
    } else {
        // keep the sharp pixels (the render works in place)
        const std::size_t rowBytes = im.rgba != nullptr ? static_cast<std::size_t>(w) * 4 : static_cast<std::size_t>(w) * 3 * sizeof(float);
        sharp.resize(rowBytes * h);
        for (int y = 0; y < h; ++y) {
            const std::uint8_t* src = im.rgba != nullptr ? im.rgba + static_cast<std::size_t>(y) * im.stride
                                                         : reinterpret_cast<const std::uint8_t*>(im.rgb + static_cast<std::size_t>(y) * im.stride);
            std::memcpy(sharp.data() + rowBytes * y, src, rowBytes);
        }
        err = renderImpl(im, tone, d, p2, st, &mo);
    }
    st.renderScale = q;
    st.downMs = downMs;
    if (!err.empty() || !st.applied || mo.map.empty()) return err;
    // the sharp encoded value (full res): the untouched buffer at half resolution, else the copy
    const auto sharpAt = [&](int x, int y, int c) -> float {
        if (q == 2) return im.enc(x, y, c);
        if (im.rgba != nullptr) return sharp[(static_cast<std::size_t>(y) * w + x) * 4 + c] * (1.0f / 255.0f);
        float f;
        std::memcpy(&f, sharp.data() + ((static_cast<std::size_t>(y) * w + x) * 3 + c) * sizeof(float), sizeof(float));
        return f;
    };
    // ---- the matte
    const auto tm = Clock::now();
    std::vector<float> alpha(static_cast<std::size_t>(w) * h);
    const double sx = static_cast<double>(mo.w) / (static_cast<double>(w) / q), sy = static_cast<double>(mo.h) / (static_cast<double>(h) / q);
    // bilinear taps per column (x0, x1, weight of x1) on the working grid, and |radius| -> alpha by table (1/64 px)
    std::vector<int> cx0(static_cast<std::size_t>(w)), cx1(static_cast<std::size_t>(w));
    std::vector<float> cfx(static_cast<std::size_t>(w));
    for (int x = 0; x < w; ++x) {
        const double u = std::min(std::max((x + 0.5) / q * sx - 0.5, 0.0), mo.w - 1.0);
        cx0[static_cast<std::size_t>(x)] = std::min(static_cast<int>(u), mo.w - 1);
        cx1[static_cast<std::size_t>(x)] = std::min(cx0[static_cast<std::size_t>(x)] + 1, mo.w - 1);
        cfx[static_cast<std::size_t>(x)] = static_cast<float>(u - cx0[static_cast<std::size_t>(x)]);
    }
    constexpr int kAlphaSteps = 64;
    const int aMax = static_cast<int>(kMatteHi * kAlphaSteps) + 1;
    std::vector<float> aLut(static_cast<std::size_t>(aMax) + 1);
    for (int i = 0; i <= aMax; ++i) aLut[static_cast<std::size_t>(i)] = static_cast<float>(1.0 - smoothstep(kMatteLo, kMatteHi, static_cast<double>(i) / kAlphaSteps));
    std::vector<int> rowLo(static_cast<std::size_t>(h), w), rowHi(static_cast<std::size_t>(h), -1);
    parallelRows(h, ex, [&](int a, int b) {
        std::vector<float> line(static_cast<std::size_t>(mo.w));
        for (int y = a; y < b; ++y) {
            const double v = std::min(std::max((y + 0.5) / q * sy - 0.5, 0.0), mo.h - 1.0);
            const int y0 = std::min(static_cast<int>(v), mo.h - 1), y1 = std::min(y0 + 1, mo.h - 1);
            const float fy = static_cast<float>(v - y0);
            const float* r0 = mo.map.data() + static_cast<std::size_t>(y0) * mo.w;
            const float* r1 = mo.map.data() + static_cast<std::size_t>(y1) * mo.w;
            for (int i = 0; i < mo.w; ++i) line[static_cast<std::size_t>(i)] = (r0[i] + (r1[i] - r0[i]) * fy) * q;
            for (int x = 0; x < w; ++x) {
                const float l0 = line[static_cast<std::size_t>(cx0[static_cast<std::size_t>(x)])], l1 = line[static_cast<std::size_t>(cx1[static_cast<std::size_t>(x)])];
                const float r = std::fabs(l0 + (l1 - l0) * cfx[static_cast<std::size_t>(x)]);
                const int ri = static_cast<int>(r * kAlphaSteps + 0.5f);
                const float al = ri >= aMax ? 0.0f : aLut[static_cast<std::size_t>(ri)];
                alpha[static_cast<std::size_t>(y) * w + x] = al;
                if (al > 0.0f && al < 1.0f) {
                    rowLo[static_cast<std::size_t>(y)] = std::min(rowLo[static_cast<std::size_t>(y)], x);
                    rowHi[static_cast<std::size_t>(y)] = x;
                }
            }
        }
    });
    struct PendingBand {
        int ya, yb, bx0, bw;
        std::vector<float> v;
    };
    std::vector<PendingBand> pending;
    // the guided filter in row bands of kMatteBand rows, each over the columns of the transitions within reach, with a
    // 4-radius margin of rows and columns: every output pixel's two box windows lie inside its band's buffer, so the
    // result equals one pass over the whole frame (no seams); a pixel farther than 2 radii from any transition keeps its
    // exact 0 / 1 either way (a constant alpha in the window gives a = 0, b = alpha). Bands without a transition are
    // skipped.
    const int rr = std::min(std::max(2 * q * mo.fw, kMatteRMin), kMatteRMax);
    const int mg = 4 * rr;
    constexpr int kMatteBand = 128;
    std::vector<float> m4, ab, out;
    int rowsDone = 0;
    for (int ya = 0; ya < h; ya += kMatteBand) {
        const int yb = std::min(ya + kMatteBand, h);
        int lo = w, hi = -1;
        for (int y = std::max(ya - 2 * rr, 0); y < std::min(yb + 2 * rr, h); ++y)
            if (rowHi[static_cast<std::size_t>(y)] >= 0) {
                lo = std::min(lo, rowLo[static_cast<std::size_t>(y)]);
                hi = std::max(hi, rowHi[static_cast<std::size_t>(y)]);
            }
        if (hi < 0) continue;
        const int bx0 = std::max(lo - mg, 0), bx1 = std::min(hi + mg, w - 1);
        const int by0 = std::max(ya - mg, 0), by1 = std::min(yb - 1 + mg, h - 1);
        const int bw = bx1 - bx0 + 1, bh = by1 - by0 + 1;
        rowsDone += yb - ya;
        m4.resize(static_cast<std::size_t>(bw) * bh * 4);
        ab.resize(static_cast<std::size_t>(bw) * bh * 2);
        parallelRows(bh, ex, [&](int a, int b) {
            for (int y = a; y < b; ++y)
                for (int x = 0; x < bw; ++x) {
                    const std::size_t g = static_cast<std::size_t>(y + by0) * w + (x + bx0);
                    const float I = kLuma[0] * sharpAt(x + bx0, y + by0, 0) + kLuma[1] * sharpAt(x + bx0, y + by0, 1) + kLuma[2] * sharpAt(x + bx0, y + by0, 2);
                    const float pv = alpha[g];
                    float* o = m4.data() + (static_cast<std::size_t>(y) * bw + x) * 4;
                    o[0] = I;
                    o[1] = pv;
                    o[2] = I * I;
                    o[3] = I * pv;
                }
        });
        boxMean(m4, bw, bh, 4, rr, ex);
        parallelRows(bh, ex, [&](int a, int b) {
            for (int i = a * bw; i < b * bw; ++i) {
                const float* o = m4.data() + static_cast<std::size_t>(i) * 4;
                const double var = o[2] - static_cast<double>(o[0]) * o[0], cov = o[3] - static_cast<double>(o[0]) * o[1];
                const double ak = cov / (var + kMatteEps);
                ab[static_cast<std::size_t>(i) * 2] = static_cast<float>(ak);
                ab[static_cast<std::size_t>(i) * 2 + 1] = static_cast<float>(o[1] - ak * o[0]);
            }
        });
        boxMean(ab, bw, bh, 2, rr, ex);
        // written for this band's own rows only (the next band reads the original alpha in its margin: hold them)
        out.resize(static_cast<std::size_t>(bw) * (yb - ya));
        parallelRows(yb - ya, ex, [&](int a, int b) {
            for (int yy = a; yy < b; ++yy) {
                const int y = ya + yy;
                for (int x = 0; x < bw; ++x) {
                    const std::size_t g = static_cast<std::size_t>(y) * w + (x + bx0);
                    const float* o = ab.data() + (static_cast<std::size_t>(y - by0) * bw + x) * 2;
                    const float a0 = alpha[g];
                    const float I = kLuma[0] * sharpAt(x + bx0, y, 0) + kLuma[1] * sharpAt(x + bx0, y, 1) + kLuma[2] * sharpAt(x + bx0, y, 2);
                    float v = std::min(std::max(o[0] * I + o[1], 0.0f), 1.0f);
                    if (a0 >= 1.0f && v > 0.999f) v = 1.0f;
                    if (a0 <= 0.0f && v < 0.001f) v = 0.0f;
                    out[static_cast<std::size_t>(yy) * bw + x] = v;
                }
            }
        });
        pending.push_back({ya, yb, bx0, bw, out});
    }
    for (const auto& pb : pending)
        for (int y = pb.ya; y < pb.yb; ++y)
            std::memcpy(alpha.data() + static_cast<std::size_t>(y) * w + pb.bx0, pb.v.data() + static_cast<std::size_t>(y - pb.ya) * pb.bw, sizeof(float) * pb.bw);
    st.matteRows = rowsDone;
    st.matteMs = msSince(tm);
    // ---- composite: out = alpha sharp + (1 - alpha) blur
    const auto tc = Clock::now();
    std::vector<int> hx0(static_cast<std::size_t>(w)), hx1(static_cast<std::size_t>(w));
    std::vector<float> hfx(static_cast<std::size_t>(w));
    if (q == 2)
        for (int x = 0; x < w; ++x) {
            const double u = std::min(std::max((x + 0.5) / 2.0 - 0.5, 0.0), w2 - 1.0);
            hx0[static_cast<std::size_t>(x)] = std::min(static_cast<int>(u), w2 - 1);
            hx1[static_cast<std::size_t>(x)] = std::min(hx0[static_cast<std::size_t>(x)] + 1, w2 - 1);
            hfx[static_cast<std::size_t>(x)] = static_cast<float>(u - hx0[static_cast<std::size_t>(x)]);
        }
    parallelRows(h, ex, [&](int a, int b) {
        for (int y = a; y < b; ++y) {
            const float* h0 = nullptr;
            const float* h1 = nullptr;
            float fy = 0;
            if (q == 2) {
                const double v = std::min(std::max((y + 0.5) / 2.0 - 0.5, 0.0), h2 - 1.0);
                const int y0 = std::min(static_cast<int>(v), h2 - 1), y1 = std::min(y0 + 1, h2 - 1);
                fy = static_cast<float>(v - y0);
                h0 = half.data() + static_cast<std::size_t>(y0) * w2 * 3;
                h1 = half.data() + static_cast<std::size_t>(y1) * w2 * 3;
            }
            for (int x = 0; x < w; ++x) {
                const float al = alpha[static_cast<std::size_t>(y) * w + x];
                if (q == 1 && al <= 0.0f) continue;  // the render's own pixel
                if (q == 2 && al >= 1.0f) continue;  // the sharp pixel (the full-res buffer was not touched)
                float bl[3], sh[3];
                if (q == 2) {
                    const std::size_t i0 = static_cast<std::size_t>(hx0[static_cast<std::size_t>(x)]) * 3, i1 = static_cast<std::size_t>(hx1[static_cast<std::size_t>(x)]) * 3;
                    const float fx = hfx[static_cast<std::size_t>(x)];
                    for (int c = 0; c < 3; ++c) {
                        const float t0 = h0[i0 + c] + (h0[i1 + c] - h0[i0 + c]) * fx, t1 = h1[i0 + c] + (h1[i1 + c] - h1[i0 + c]) * fx;
                        bl[c] = t0 + (t1 - t0) * fy;
                        sh[c] = al > 0.0f ? im.enc(x, y, c) : 0.0f;
                    }
                } else {
                    for (int c = 0; c < 3; ++c) {
                        bl[c] = im.enc(x, y, c);
                        sh[c] = sharpAt(x, y, c);
                    }
                }
                for (int c = 0; c < 3; ++c) {
                    const float o = al * sh[c] + (1.0f - al) * bl[c];
                    if (im.rgba != nullptr) {
                        im.rgba[static_cast<std::size_t>(y) * im.stride + static_cast<std::size_t>(x) * 4 + c] =
                            static_cast<std::uint8_t>(std::min(std::max(o, 0.0f), 1.0f) * 255.0f + 0.5f);
                    } else {
                        im.rgb[static_cast<std::size_t>(y) * im.stride + static_cast<std::size_t>(x) * 3 + c] = o;
                    }
                }
            }
        }
    });
    st.upMs = msSince(tc);
    st.maxRadius *= static_cast<float>(q);
    st.capRadius *= static_cast<float>(q);
    st.totalMs = msSince(t0);
    return "";
}

}  // namespace

double bokehCocMm(double f, double n, double sM, double dM) {
    const double s = sM * 1000.0;
    const double base = f * f / (n * (s - f));
    if (dM <= 0.0 || std::isinf(dM)) return base;
    const double d = dM * 1000.0;
    return base * std::fabs(d - s) / d;
}

double bokehPhoneFactor(double n, double phoneN) { return std::sqrt(std::max(0.0, 1.0 - (n / phoneN) * (n / phoneN))); }

double bokehBladeBeta(double n) { return std::min(0.5, std::max(0.0, 0.25 * std::log2(n / 2.8))); }

void bokehCatEye(double r, double f, double n, double vx, double vy, double& h, double& ux, double& uy) {
    const double t = catStrength(n);
    const double m = std::hypot(vx, vy);
    if (t <= 0.0 || m < 1e-6) {
        h = 0.0;
        ux = 1.0;
        uy = 0.0;
        return;
    }
    const double w = 1.0 - (1.0 - catCornerWidth(f)) * std::min(m, 1.0) * t;
    h = r * (1.0 - w);
    ux = vx / m;
    uy = vy / m;
}

void bokehKernelDense(double r, double beta, double h, double ux, double uy, std::vector<double>& k, int& kHalf) {
    BladeRows b(r, beta);
    Kernel K;
    b.build(h, ux, uy, K);
    kHalf = K.k;
    const int n = 2 * K.k + 1;
    k.assign(static_cast<std::size_t>(n) * n, 0.0);
    for (const Term& t : K.terms) {
        for (int dx = t.lo; dx <= t.hi; ++dx) {
            double c = 1.0;
            if (dx == t.lo) c = t.cl;
            else if (dx == t.hi) c = t.ch;
            k[static_cast<std::size_t>(t.dy + K.k) * n + (dx + K.k)] += t.w * c;
        }
    }
}

std::string bokehRadiusMap(const float* rgb, int width, int height, std::size_t strideFloats, const BokehDepth& depth, const BokehParams& p,
                           std::vector<float>& map, int& mapW, int& mapH, BokehStats& stats) {
    Still im;
    im.rgb = const_cast<float*>(rgb);
    im.stride = strideFloats;
    im.w = width;
    im.h = height;
    if (depth.depth == nullptr || depth.width < 3 || depth.height < 3) return "depth map missing";
    Exec ex;
    ex.threads = std::min(std::max(p.threads, 1), kMaxThreads);
    return radiusMapImpl(im, depth, p, map, mapW, mapH, stats, ex);
}

namespace {

// B33.3: the focus guard around a render (see BokehParams::guardCount).
struct Guard {
    struct Win {
        int x0, y0, x1, y1;
        double sharp;
    };
    std::vector<Win> wins;
    Guard(const Still& im, const BokehParams& p) {
        for (int i = 0; i < std::min(std::max(p.guardCount, 0), 2); ++i) {
            Win g{};
            bokehGuardWindow(im.w, im.h, p.guardX[i], p.guardY[i], p.guardHalf, g.x0, g.y0, g.x1, g.y1);
            g.sharp = bokehWindowDetail(im.rgba, im.rgb, im.stride, im.w, im.h, g.x0, g.y0, g.x1, g.y1);
            wins.push_back(g);
        }
    }
    void judge(const Still& im, const BokehParams& p, BokehStats& st) const {
        if (!st.applied) return;
        float worst = -1.0f;
        for (const Win& g : wins) {
            if (!(g.sharp >= kGuardMinDetail)) continue;
            const double after = bokehWindowDetail(im.rgba, im.rgb, im.stride, im.w, im.h, g.x0, g.y0, g.x1, g.y1);
            const float r = static_cast<float>(after / g.sharp);
            if (worst < 0.0f || r < worst) worst = r;
        }
        st.focusRatio = worst;
        if (worst >= 0.0f && worst < 1.0f - p.guardMaxLoss) {
            char buf[64];
            std::snprintf(buf, sizeof(buf), "focus_region_blurred (ratio %.2f)", static_cast<double>(worst));
            st.reason = buf;
            st.applied = false;
            st.focusGuarded = true;
        }
    }
};

std::string guarded(Still& im, const BokehTone& tone, const BokehDepth& depth, const BokehParams& p, BokehStats& stats) {
    const Guard g(im, p);
    const std::string err = p.matte ? renderMatte(im, tone, depth, p, stats) : renderImpl(im, tone, depth, p, stats);
    if (err.empty()) g.judge(im, p, stats);
    return err;
}

}  // namespace

void bokehGuardWindow(int w, int h, float fx, float fy, float half, int& x0, int& y0, int& x1, int& y1) {
    const double diag = std::hypot(static_cast<double>(w), static_cast<double>(h));
    const int r = std::max(2, static_cast<int>(std::lround(std::max(half, 0.0f) * diag)));
    const int cx = std::min(std::max(static_cast<int>(std::floor(static_cast<double>(fx) * w)), 0), w - 1);
    const int cy = std::min(std::max(static_cast<int>(std::floor(static_cast<double>(fy) * h)), 0), h - 1);
    x0 = std::max(cx - r, 0);
    y0 = std::max(cy - r, 0);
    x1 = std::min(cx + r + 1, w);
    y1 = std::min(cy + r + 1, h);
}

double bokehWindowDetail(const std::uint8_t* rgba, const float* rgb, std::size_t stride, int w, int h, int x0, int y0, int x1, int y1) {
    x0 = std::max(x0, 1);
    y0 = std::max(y0, 1);
    x1 = std::min(x1, w - 1);
    y1 = std::min(y1, h - 1);
    if (x1 <= x0 || y1 <= y0 || (rgba == nullptr && rgb == nullptr)) return 0.0;
    const auto luma = [&](int x, int y) -> double {
        if (rgba != nullptr) {
            const std::uint8_t* q = rgba + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * 4;
            return 0.299 * q[0] + 0.587 * q[1] + 0.114 * q[2];
        }
        const float* q = rgb + static_cast<std::size_t>(y) * stride + static_cast<std::size_t>(x) * 3;
        return 255.0 * (0.299 * q[0] + 0.587 * q[1] + 0.114 * q[2]);
    };
    double sum = 0;
    for (int y = y0; y < y1; ++y)
        for (int x = x0; x < x1; ++x) {
            const double gx = 0.5 * (luma(x + 1, y) - luma(x - 1, y));
            const double gy = 0.5 * (luma(x, y + 1) - luma(x, y - 1));
            sum += gx * gx + gy * gy;
        }
    return sum / (static_cast<double>(x1 - x0) * (y1 - y0));
}

std::uint64_t bokehPinCallerSpareTop(bool spare) {
#if defined(__linux__)
    const int tid = threadId();
    const cpu_set_t& all = allowedSet();
    cpu_set_t s = all;
    const cpu_set_t* b = bigSet();
    if (spare && b != nullptr) {
        int top = -1;
        for (int c = 0; c < 64; ++c)
            if (CPU_ISSET(c, b)) top = c;
        if (top >= 0) CPU_CLR(top, &s);
    }
    if (CPU_COUNT(&s) < 1 || sched_setaffinity(tid, sizeof(s), &s) != 0) return 0;
    std::uint64_t m = 0;
    for (int c = 0; c < 64; ++c)
        if (CPU_ISSET(c, &s)) m |= std::uint64_t{1} << c;
    return m;
#else
    (void)spare;
    return 0;
#endif
}

std::string bokehRender(std::uint8_t* rgba, int width, int height, std::size_t strideBytes, const BokehTone& tone, const BokehDepth& depth,
                        const BokehParams& p, BokehStats& stats) {
    if (rgba == nullptr || strideBytes < static_cast<std::size_t>(width) * 4) return "bad still buffer";
    Still im;
    im.rgba = rgba;
    im.stride = strideBytes;
    im.w = width;
    im.h = height;
    return guarded(im, tone, depth, p, stats);
}

std::string bokehRenderFloat(float* rgb, int width, int height, std::size_t strideFloats, const BokehTone& tone, const BokehDepth& depth,
                             const BokehParams& p, BokehStats& stats) {
    if (rgb == nullptr || strideFloats < static_cast<std::size_t>(width) * 3) return "bad still buffer";
    Still im;
    im.rgb = rgb;
    im.stride = strideFloats;
    im.w = width;
    im.h = height;
    return guarded(im, tone, depth, p, stats);
}

}  // namespace redline
