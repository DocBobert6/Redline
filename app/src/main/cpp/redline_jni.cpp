// JNI bindings for com.redline.camera.nativebridge.RedlineNative.
#include <android/bitmap.h>
#include <jni.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <new>
#include <string>
#include <vector>

#include "bokeh.h"
#include "burst_merge.h"
#include "cube_parser.h"
#include "depth_post.h"
#include "detail.h"
#include "gainmap.h"
#include "raw_pipeline.h"
#include "superres.h"
#include "yuv.h"

namespace {

// Layout returned to Kotlin: [size, domainMin r g b, domainMax r g b, data...] (see RedlineNative.HEADER_FLOATS).
constexpr int kHeaderFloats = 7;

void throwIllegalArgument(JNIEnv* env, const std::string& message) {
    jclass cls = env->FindClass("java/lang/IllegalArgumentException");
    if (cls != nullptr) env->ThrowNew(cls, message.c_str());
}

}  // namespace

extern "C" JNIEXPORT jstring JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeVersion(JNIEnv* env, jclass) {
    return env->NewStringUTF(redline::nativeVersion());
}

extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeParseCube(
    JNIEnv* env, jclass, jbyteArray bytes) {
    if (bytes == nullptr) {
        throwIllegalArgument(env, "no data");
        return nullptr;
    }
    const jsize length = env->GetArrayLength(bytes);
    std::string text(static_cast<std::size_t>(length), '\0');
    if (length > 0) env->GetByteArrayRegion(bytes, 0, length, reinterpret_cast<jbyte*>(&text[0]));
    redline::CubeLut lut;
    const std::string error = redline::parseCube(text.data(), text.size(), lut);
    if (!error.empty()) {
        throwIllegalArgument(env, error);
        return nullptr;
    }
    const jsize total = static_cast<jsize>(kHeaderFloats + lut.data.size());
    jfloatArray out = env->NewFloatArray(total);
    if (out == nullptr) return nullptr;  // OutOfMemoryError is pending
    const jfloat header[kHeaderFloats] = {
        static_cast<jfloat>(lut.size), lut.domainMin[0], lut.domainMin[1], lut.domainMin[2],
        lut.domainMax[0], lut.domainMax[1], lut.domainMax[2]};
    env->SetFloatArrayRegion(out, 0, kHeaderFloats, header);
    env->SetFloatArrayRegion(out, kHeaderFloats, static_cast<jsize>(lut.data.size()), lut.data.data());
    return out;
}

// ---------------------------------------------------------------------------------------------------- B21 RAW pipeline

namespace {

// Float array pinned for the duration of a call (JNI_ABORT on release: never copied back).
class Floats {
public:
    Floats(JNIEnv* env, jfloatArray a) : env_(env), a_(a) {
        if (a != nullptr) {
            n_ = env->GetArrayLength(a);
            p_ = env->GetFloatArrayElements(a, nullptr);
        }
    }
    ~Floats() {
        if (p_ != nullptr) env_->ReleaseFloatArrayElements(a_, p_, JNI_ABORT);
    }
    Floats(const Floats&) = delete;
    Floats& operator=(const Floats&) = delete;
    const float* get() const { return p_; }
    jsize size() const { return n_; }

private:
    JNIEnv* env_;
    jfloatArray a_;
    jfloat* p_ = nullptr;
    jsize n_ = 0;
};

// B25: the gain map accumulation for a render: `out` holds cellsW * cellsH cell sums plus one trailing value (the slope
// the render measured); null = no gain map. The sums are copied back after the render (copyGainMap).
struct GainMapOut {
    std::vector<float> sums;
    redline::GainMapAccum accum;
    bool on = false;
};

std::string prepareGainMap(JNIEnv* env, jfloatArray out, jfloat kneeEv, int width, int height, GainMapOut& g) {
    if (out == nullptr) return "";
    const int k = redline::GainMapAccum::kCell;
    const int cw = (width + k - 1) / k, ch = (height + k - 1) / k;
    if (env->GetArrayLength(out) != cw * ch + 1) return "gain map array size does not match the output";
    g.sums.assign(static_cast<std::size_t>(cw) * ch, 0.0f);
    g.accum.sums = g.sums.data();
    g.accum.cellsW = cw;
    g.accum.cellsH = ch;
    g.accum.kneeEv = kneeEv;
    g.on = true;
    return "";
}

void copyGainMap(JNIEnv* env, jfloatArray out, const GainMapOut& g) {
    if (!g.on) return;
    env->SetFloatArrayRegion(out, 0, static_cast<jsize>(g.sums.size()), g.sums.data());
    const jfloat slope = g.accum.slope;
    env->SetFloatArrayRegion(out, static_cast<jsize>(g.sums.size()), 1, &slope);
}

// Fills RawInput from the Kotlin arguments; returns an error message or "".
std::string rawInput(JNIEnv* env, jobject buffer, jint width, jint height, jint rowStrideBytes, jint cfa, const Floats& black,
                     jfloat white, const Floats& shading, jint shadingRows, jint shadingCols, redline::RawInput& in) {
    if (buffer == nullptr) return "no RAW buffer";
    void* data = env->GetDirectBufferAddress(buffer);
    const jlong capacity = env->GetDirectBufferCapacity(buffer);
    if (data == nullptr || capacity < 0) return "RAW buffer is not direct";
    if (rowStrideBytes <= 0 || (rowStrideBytes & 1) != 0) return "RAW row stride must be a positive even byte count";
    if (width <= 0 || height <= 0 || static_cast<jlong>(rowStrideBytes) * (height - 1) + static_cast<jlong>(width) * 2 > capacity) {
        return "RAW buffer smaller than width x height";
    }
    if (black.size() != 4) return "black level needs 4 values";
    in.data = static_cast<const std::uint16_t*>(data);
    in.width = width;
    in.height = height;
    in.rowStride = rowStrideBytes / 2;
    in.cfa = cfa;
    for (int i = 0; i < 4; ++i) in.black[i] = black.get()[i];
    in.white = white;
    if (shading.get() != nullptr) {
        if (shadingRows <= 0 || shadingCols <= 0 || shading.size() != shadingRows * shadingCols * 4) return "bad lens shading map";
        in.shading = shading.get();
        in.shadingRows = shadingRows;
        in.shadingCols = shadingCols;
    }
    return "";
}

std::string colourSpec(JNIEnv* env, jintArray crop, const Floats& matrix, const Floats& neutral, redline::CropRect& rect,
                       redline::ColourSpec& colour) {
    if (crop == nullptr || env->GetArrayLength(crop) != 4) return "crop needs 4 values";
    jint c[4];
    env->GetIntArrayRegion(crop, 0, 4, c);
    rect = {c[0], c[1], c[2], c[3]};
    if (matrix.size() != 9 || neutral.size() != 3) return "matrix needs 9 values and neutral 3";
    for (int i = 0; i < 9; ++i) colour.matrix[i] = matrix.get()[i];
    for (int i = 0; i < 3; ++i) colour.neutral[i] = neutral.get()[i];
    return "";
}

}  // namespace

extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeRawStats(
    JNIEnv* env, jclass, jobject buffer, jint width, jint height, jint rowStrideBytes, jint cfa, jfloatArray black,
    jfloat white, jfloatArray shading, jint shadingRows, jint shadingCols, jintArray crop, jfloatArray matrix,
    jfloatArray neutral, jint step) {
    const Floats b(env, black), sh(env, shading), m(env, matrix), n(env, neutral);
    redline::RawInput in;
    redline::CropRect rect;
    redline::ColourSpec colour;
    std::string err = rawInput(env, buffer, width, height, rowStrideBytes, cfa, b, white, sh, shadingRows, shadingCols, in);
    if (err.empty()) err = colourSpec(env, crop, m, n, rect, colour);
    redline::RawStats st;
    if (err.empty()) err = redline::rawStats(in, rect, colour, step, st);
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    jfloatArray out = env->NewFloatArray(5);
    if (out == nullptr) return nullptr;
    // B23c: + p98Y; B23c.1: + p25Y
    const jfloat v[5] = {st.medianY, st.clippedFraction, static_cast<jfloat>(st.cells), st.p98Y, st.p25Y};
    env->SetFloatArrayRegion(out, 0, 5, v);
    return out;
}

extern "C" JNIEXPORT jstring JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeRenderRaw(
    JNIEnv* env, jclass, jobject buffer, jint width, jint height, jint rowStrideBytes, jint cfa, jfloatArray black,
    jfloat white, jfloatArray shading, jint shadingRows, jint shadingCols, jintArray crop, jfloatArray matrix,
    jfloatArray neutral, jfloat gain, jfloatArray curve, jfloat curveLo, jfloat curveHi, jfloatArray lut, jint lutSize,
    jint threads, jobject bitmap, jfloatArray vignette, jfloat gainMapKneeEv, jfloatArray gainMapOut) {
    const Floats b(env, black), sh(env, shading), m(env, matrix), n(env, neutral), cv(env, curve), lt(env, lut), vg(env, vignette);
    redline::RawInput in;
    redline::RenderSpec spec;
    std::string err = rawInput(env, buffer, width, height, rowStrideBytes, cfa, b, white, sh, shadingRows, shadingCols, in);
    if (err.empty()) err = colourSpec(env, crop, m, n, spec.crop, spec.colour);
    if (err.empty() && (cv.get() == nullptr || lt.get() == nullptr || lt.size() != lutSize * lutSize * lutSize * 3)) {
        err = "curve or LUT missing or mis-sized";
    }
    AndroidBitmapInfo info{};
    if (err.empty() && (bitmap == nullptr || AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
                        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888)) {
        err = "output must be an ARGB_8888 bitmap";
    }
    if (!err.empty()) return env->NewStringUTF(err.c_str());
    spec.outWidth = static_cast<int>(info.width);
    spec.outHeight = static_cast<int>(info.height);
    spec.gain = gain;
    spec.curve = cv.get();
    spec.curvePoints = cv.size();
    spec.curveLo = curveLo;
    spec.curveHi = curveHi;
    spec.lut = lt.get();
    spec.lutSize = lutSize;
    spec.threads = threads;
    if (vg.get() != nullptr) {  // B24 residual vignette
        spec.vignette = vg.get();
        spec.vignettePoints = vg.size();
    }
    GainMapOut gm;  // B25
    err = prepareGainMap(env, gainMapOut, gainMapKneeEv, spec.outWidth, spec.outHeight, gm);
    if (!err.empty()) return env->NewStringUTF(err.c_str());
    if (gm.on) spec.gainMap = &gm.accum;
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || pixels == nullptr) {
        return env->NewStringUTF("could not lock the bitmap");
    }
    err = redline::renderRaw(in, spec, static_cast<std::uint8_t*>(pixels), info.stride);
    AndroidBitmap_unlockPixels(env, bitmap);
    if (err.empty()) copyGainMap(env, gainMapOut, gm);
    return err.empty() ? nullptr : env->NewStringUTF(err.c_str());
}

// ---------------------------------------------------------------------------------------------------- B22 burst merge

// A RAW frame buffer outside the Java heap (ART backs ByteBuffer.allocateDirect with heap arrays, and a burst needs
// hundreds of MB). Returns null when the allocation fails; the caller frees it with nativeFreeFrame.
extern "C" JNIEXPORT jobject JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeAllocFrame(JNIEnv* env, jclass,
                                                                                                         jlong bytes) {
    if (bytes <= 0) return nullptr;
    void* p = std::malloc(static_cast<std::size_t>(bytes));
    if (p == nullptr) return nullptr;
    jobject buf = env->NewDirectByteBuffer(p, bytes);
    if (buf == nullptr) std::free(p);
    return buf;
}

extern "C" JNIEXPORT void JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeFreeFrame(JNIEnv* env, jclass,
                                                                                                    jobject buffer) {
    if (buffer == nullptr) return;
    std::free(env->GetDirectBufferAddress(buffer));
}

namespace {

// Merge stats as floats: [reference, frames, tilesX, tilesY, pyramidMs, referenceMs, alignMs, mergeMs, finishMs, threads,
// maxHeldFrames, peakNativeMb, then per alternate frame: index, meanDispPx, maxDispPx, meanWeight, rejectedFraction,
// alignMs, mergeMs]. Keep in step with RedlineNative.MERGE_HEADER / MERGE_PER_FRAME.
jfloatArray mergeStats(JNIEnv* env, const redline::BurstResult& r) {
    std::vector<jfloat> v = {static_cast<jfloat>(r.reference), static_cast<jfloat>(r.framesAdded), static_cast<jfloat>(r.tilesX),
                             static_cast<jfloat>(r.tilesY), static_cast<jfloat>(r.pyramidMs), static_cast<jfloat>(r.referenceMs),
                             static_cast<jfloat>(r.alignMs), static_cast<jfloat>(r.mergeMs), static_cast<jfloat>(r.finishMs),
                             static_cast<jfloat>(r.threads), static_cast<jfloat>(r.maxHeldFrames), static_cast<jfloat>(r.peakNativeMb)};
    for (const auto& f : r.frames) {
        v.insert(v.end(), {static_cast<jfloat>(f.index), static_cast<jfloat>(f.meanDispPx), static_cast<jfloat>(f.maxDispPx),
                           static_cast<jfloat>(f.meanWeight), static_cast<jfloat>(f.rejectedFraction), static_cast<jfloat>(f.alignMs),
                           static_cast<jfloat>(f.mergeMs)});
    }
    jfloatArray res = env->NewFloatArray(static_cast<jsize>(v.size()));
    if (res == nullptr) return nullptr;
    env->SetFloatArrayRegion(res, 0, static_cast<jsize>(v.size()), v.data());
    return res;
}

std::string burstParams(JNIEnv* env, jint width, jint height, jfloatArray black, jfloat white, jdouble noiseS, jdouble noiseO,
                        jint reference, jint threads, redline::BurstParams& p) {
    const Floats b(env, black);
    if (width <= 0 || height <= 0) return "bad frame geometry";
    if (b.size() != 4) return "black level needs 4 values";
    p.width = width;
    p.height = height;
    for (int i = 0; i < 4; ++i) p.black[i] = b.get()[i];
    p.white = white;
    p.noiseS = noiseS;
    p.noiseO = noiseO;
    p.threads = threads;
    p.reference = reference;
    return "";
}

// A direct buffer holding a RAW frame of the merger's geometry, or null with `err` set.
const std::uint16_t* frameData(JNIEnv* env, jobject buf, jint width, jint height, jint rowStrideBytes, std::string& err) {
    if (rowStrideBytes < width * 2 || (rowStrideBytes & 1) != 0) {
        err = "bad row stride";
        return nullptr;
    }
    const jlong need = static_cast<jlong>(rowStrideBytes) * (height - 1) + static_cast<jlong>(width) * 2;
    void* data = buf == nullptr ? nullptr : env->GetDirectBufferAddress(buf);
    if (data == nullptr || env->GetDirectBufferCapacity(buf) < need) {
        err = "frame buffer missing, not direct or too small";
        return nullptr;
    }
    return static_cast<const std::uint16_t*>(data);
}

struct MergerHandle {
    redline::BurstMerger merger;
    int width = 0;
    int height = 0;
};

jintArray intArray(JNIEnv* env, const std::vector<int>& v) {
    jintArray a = env->NewIntArray(static_cast<jsize>(v.size()));
    if (a == nullptr) return nullptr;
    std::vector<jint> j(v.begin(), v.end());
    env->SetIntArrayRegion(a, 0, static_cast<jsize>(j.size()), j.data());
    return a;
}

}  // namespace

// One-shot merge of all frames (tests): stats as mergeStats.
extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeMergeBurst(
    JNIEnv* env, jclass, jobjectArray buffers, jint width, jint height, jint rowStrideBytes, jfloatArray black, jfloat white,
    jdouble noiseS, jdouble noiseO, jint reference, jint threads, jobject out, jfloat outScale) {
    redline::BurstParams p;
    std::string err = burstParams(env, width, height, black, white, noiseS, noiseO, reference, threads, p);
    std::vector<redline::BurstFrame> frames;
    const jsize n = buffers == nullptr ? 0 : env->GetArrayLength(buffers);
    if (err.empty() && n == 0) err = "no frames";
    for (jsize i = 0; err.empty() && i < n; ++i) {
        jobject buf = env->GetObjectArrayElement(buffers, i);
        const std::uint16_t* data = frameData(env, buf, width, height, rowStrideBytes, err);
        if (data != nullptr) frames.push_back({data, rowStrideBytes / 2});
        if (buf != nullptr) env->DeleteLocalRef(buf);
    }
    void* outData = out == nullptr ? nullptr : env->GetDirectBufferAddress(out);
    const jlong outNeed = static_cast<jlong>(width) * height * 2;
    if (err.empty() && (outData == nullptr || env->GetDirectBufferCapacity(out) < outNeed)) err = "output buffer missing or too small";
    redline::BurstResult r;
    if (err.empty()) err = redline::mergeBurstU16(frames, p, static_cast<std::uint16_t*>(outData), static_cast<std::size_t>(width), outScale, r);
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    return mergeStats(env, r);
}

// B22a streaming merge: create -> add (per frame, as it arrives) -> finish -> destroy. One thread per handle.
extern "C" JNIEXPORT jlong JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeMergerCreate(
    JNIEnv* env, jclass, jint width, jint height, jfloatArray black, jfloat white, jdouble noiseS, jdouble noiseO, jint reference,
    jint threads) {
    redline::BurstParams p;
    std::string err = burstParams(env, width, height, black, white, noiseS, noiseO, reference, threads, p);
    auto* h = new MergerHandle();
    if (err.empty()) err = h->merger.begin(p);
    if (!err.empty()) {
        delete h;
        throwIllegalArgument(env, err);
        return 0;
    }
    h->width = width;
    h->height = height;
    return reinterpret_cast<jlong>(h);
}

// Adds the next frame; returns the indices of frames whose buffers the merger no longer needs.
extern "C" JNIEXPORT jintArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeMergerAdd(JNIEnv* env, jclass,
                                                                                                         jlong handle, jobject frame,
                                                                                                         jint rowStrideBytes) {
    auto* h = reinterpret_cast<MergerHandle*>(handle);
    std::string err;
    std::vector<int> released;
    if (h == nullptr) err = "no merger";
    const std::uint16_t* data = err.empty() ? frameData(env, frame, h->width, h->height, rowStrideBytes, err) : nullptr;
    if (err.empty()) {
        const redline::FrameWorkScope frameWork;  // B23b.1: the merge tail steps aside meanwhile
        err = h->merger.add({data, rowStrideBytes / 2}, released);
    }
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    return intArray(env, released);
}

// Writes the merge (uint16 x outScale) into `out` (null: in place over the reference frame) and returns the stats;
// every frame still held is released by this call.
extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeMergerFinish(
    JNIEnv* env, jclass, jlong handle, jobject out, jint rowStrideBytes, jfloat outScale) {
    auto* h = reinterpret_cast<MergerHandle*>(handle);
    std::string err;
    if (h == nullptr) err = "no merger";
    redline::BurstResult r;
    std::vector<int> released;
    if (err.empty() && out == nullptr) {
        err = h->merger.finishU16(nullptr, 0, outScale, r, released);  // in place over the reference frame
    } else if (err.empty()) {
        const std::uint16_t* data = frameData(env, out, h->width, h->height, rowStrideBytes, err);
        if (data != nullptr) {
            err = h->merger.finishU16(const_cast<std::uint16_t*>(data), static_cast<std::size_t>(rowStrideBytes / 2), outScale, r,
                                      released);
        }
    }
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    return mergeStats(env, r);
}

extern "C" JNIEXPORT void JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeMergerDestroy(JNIEnv*, jclass, jlong handle) {
    delete reinterpret_cast<MergerHandle*>(handle);
}

extern "C" JNIEXPORT jint JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeBurstThreads(JNIEnv*, jclass) {
    return redline::burstRecommendedThreads();
}

extern "C" JNIEXPORT void JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeBurstWorkerNice(JNIEnv*, jclass, jint nice) {
    redline::burstSetWorkerNice(nice);
}

// B23b.1: the calling lane's nice for the pool jobs it starts, and whether it is the merge tail (sliced, yields to adds).
extern "C" JNIEXPORT void JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeBurstLane(JNIEnv*, jclass, jint nice,
                                                                                                    jboolean tail) {
    redline::burstSetLane(nice, tail == JNI_TRUE);
}

// B23b.1: [pool worker nice read back, last job nice, tail yields, tail yield ms, tail slices, render thread nice read back].
extern "C" JNIEXPORT jintArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeWorkerStats(JNIEnv* env, jclass) {
    const redline::WorkerStats w = redline::burstWorkerStats();
    const std::vector<int> v = {w.workerNiceSeen, w.jobNiceLast, w.tailYields,
                                w.tailYieldMs,    w.tailSlices,  redline::renderThreadNiceSeen()};
    return intArray(env, v);
}

// [alignedFraction, noiseRatio, ms]; throws IllegalArgumentException on an internal error.
extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeBurstSelfCheck(JNIEnv* env, jclass,
                                                                                                             jint threads) {
    redline::BurstSelfCheck c;
    const std::string err = redline::burstSelfCheck(threads, c);
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    jfloatArray res = env->NewFloatArray(3);
    if (res == nullptr) return nullptr;
    const jfloat v[3] = {static_cast<jfloat>(c.alignedFraction), static_cast<jfloat>(c.noiseRatio), static_cast<jfloat>(c.ms)};
    env->SetFloatArrayRegion(res, 0, 3, v);
    return res;
}

// ---------------------------------------------------------------------------------------------------- B23 super-resolution

namespace {

// A streaming super-resolution merge and, after finish, its output (planar float camera RGB at the output size).
struct SrHandle {
    redline::SuperResMerger merger;
    int width = 0;
    int height = 0;
    int outWidth = 0;
    int outHeight = 0;
    std::vector<float> image;
    bool finished = false;
    redline::LinearRgb linear() const {
        const std::size_t plane = static_cast<std::size_t>(outWidth) * outHeight;
        return redline::LinearRgb{image.data(), outWidth, outHeight, static_cast<std::size_t>(outWidth), plane};
    }
};

// Stats as floats: [reference, frames, region l t w h, tilesX, tilesY, coverage, sigmaG, sigmaRB, copyMs, referenceMs,
// alignMs, robustMs, gatherMs, threads, maxRegionsHeld, peakNativeMb, outputMb, then per alternate frame: index,
// meanDispPx, meanSubpixPx, meanRobustness, rejectedFraction, modelResolved, model (0/1), motionY, motionX, alignMs,
// robustMs]. Keep in step with RedlineNative.SR_HEADER / SR_PER_FRAME.
jfloatArray srStats(JNIEnv* env, const redline::SuperResResult& r, double outputMb) {
    std::vector<jfloat> v = {static_cast<jfloat>(r.reference), static_cast<jfloat>(r.framesAdded), static_cast<jfloat>(r.region[0]),
                             static_cast<jfloat>(r.region[1]), static_cast<jfloat>(r.region[2]), static_cast<jfloat>(r.region[3]),
                             static_cast<jfloat>(r.tilesX), static_cast<jfloat>(r.tilesY), static_cast<jfloat>(r.coverage),
                             static_cast<jfloat>(r.sigmaG), static_cast<jfloat>(r.sigmaRB), static_cast<jfloat>(r.copyMs),
                             static_cast<jfloat>(r.referenceMs), static_cast<jfloat>(r.alignMs), static_cast<jfloat>(r.robustMs),
                             static_cast<jfloat>(r.gatherMs), static_cast<jfloat>(r.threads), static_cast<jfloat>(r.maxRegionsHeld),
                             static_cast<jfloat>(r.peakNativeMb), static_cast<jfloat>(outputMb)};
    for (const auto& f : r.frames) {
        v.insert(v.end(), {static_cast<jfloat>(f.index), static_cast<jfloat>(f.meanDispPx), static_cast<jfloat>(f.meanSubpixPx),
                           static_cast<jfloat>(f.meanRobustness), static_cast<jfloat>(f.rejectedFraction),
                           static_cast<jfloat>(f.modelResolved), f.model ? 1.0f : 0.0f, static_cast<jfloat>(f.motionPx[0]),
                           static_cast<jfloat>(f.motionPx[1]), static_cast<jfloat>(f.alignMs), static_cast<jfloat>(f.robustMs)});
    }
    jfloatArray res = env->NewFloatArray(static_cast<jsize>(v.size()));
    if (res == nullptr) return nullptr;
    env->SetFloatArrayRegion(res, 0, static_cast<jsize>(v.size()), v.data());
    return res;
}

}  // namespace

extern "C" JNIEXPORT jlong JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeSrCreate(
    JNIEnv* env, jclass, jint width, jint height, jint cfa, jfloatArray black, jfloat white, jdouble noiseS, jdouble noiseO,
    jfloatArray shading, jint shadingRows, jint shadingCols, jintArray crop, jint outWidth, jint outHeight, jint reference, jint threads) {
    const Floats b(env, black), sh(env, shading);
    std::string err;
    redline::SuperResParams p;
    if (b.size() != 4) err = "black level needs 4 values";
    if (err.empty() && (crop == nullptr || env->GetArrayLength(crop) != 4)) err = "crop needs 4 values";
    if (err.empty() && sh.get() != nullptr && (shadingRows <= 0 || shadingCols <= 0 || sh.size() != shadingRows * shadingCols * 4)) {
        err = "bad lens shading map";
    }
    auto* h = new SrHandle();
    if (err.empty()) {
        jint c[4];
        env->GetIntArrayRegion(crop, 0, 4, c);
        p.width = width;
        p.height = height;
        p.cfa = cfa;
        for (int i = 0; i < 4; ++i) p.black[i] = b.get()[i];
        p.white = white;
        p.noiseS = noiseS;
        p.noiseO = noiseO;
        if (sh.get() != nullptr) {
            p.shading = sh.get();  // copied by begin
            p.shadingRows = shadingRows;
            p.shadingCols = shadingCols;
        }
        p.crop = redline::CropRect{c[0], c[1], c[2], c[3]};
        p.outWidth = outWidth;
        p.outHeight = outHeight;
        p.reference = reference;
        p.threads = threads;
        err = h->merger.begin(p);
    }
    if (!err.empty()) {
        delete h;
        throwIllegalArgument(env, err);
        return 0;
    }
    h->width = width;
    h->height = height;
    h->outWidth = outWidth;
    h->outHeight = outHeight;
    return reinterpret_cast<jlong>(h);
}

// Copies the frame's region; returns the indices of frames the merger no longer needs (always the frame just added).
extern "C" JNIEXPORT jintArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeSrAdd(JNIEnv* env, jclass, jlong handle,
                                                                                                     jobject frame, jint rowStrideBytes) {
    auto* h = reinterpret_cast<SrHandle*>(handle);
    std::string err;
    std::vector<int> released;
    if (h == nullptr) err = "no merger";
    const std::uint16_t* data = err.empty() ? frameData(env, frame, h->width, h->height, rowStrideBytes, err) : nullptr;
    if (err.empty()) {
        const redline::FrameWorkScope frameWork;  // B23b.1: the merge tail steps aside meanwhile
        err = h->merger.add({data, rowStrideBytes / 2}, released);
    }
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    return intArray(env, released);
}

// Gathers all frames into the handle's output image (with the lens shading map of a burst frame's result, or none);
// returns the stats.
extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeSrFinish(
    JNIEnv* env, jclass, jlong handle, jfloatArray shading, jint shadingRows, jint shadingCols) {
    auto* h = reinterpret_cast<SrHandle*>(handle);
    std::string err;
    if (h == nullptr) err = "no merger";
    redline::SuperResResult r;
    {
        const Floats sh(env, shading);
        if (err.empty() && sh.get() != nullptr) {
            if (shadingRows <= 0 || shadingCols <= 0 || sh.size() != shadingRows * shadingCols * 4) err = "bad lens shading map";
            if (err.empty()) err = h->merger.setShading(sh.get(), shadingRows, shadingCols);
        }
    }
    if (err.empty()) {
        const std::size_t plane = static_cast<std::size_t>(h->outWidth) * h->outHeight;
        try {
            h->image.assign(plane * 3, 0.0f);
        } catch (const std::bad_alloc&) {
            err = "out of memory for the output";
        }
        if (err.empty()) err = h->merger.finish(h->image.data(), static_cast<std::size_t>(h->outWidth), plane, r);
        if (err.empty()) h->finished = true;
    }
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    return srStats(env, r, static_cast<double>(h->image.size() * sizeof(float)) / (1024.0 * 1024.0));
}

// Renders the finished merge into `bitmap` (ARGB_8888 at the output size) through B21 stages 4-8.
extern "C" JNIEXPORT jstring JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeSrRender(
    JNIEnv* env, jclass, jlong handle, jfloatArray matrix, jfloatArray neutral, jfloat gain, jfloatArray curve, jfloat curveLo,
    jfloat curveHi, jfloatArray lut, jint lutSize, jint threads, jobject bitmap, jfloatArray vignette, jfloat gainMapKneeEv,
    jfloatArray gainMapOut) {
    auto* h = reinterpret_cast<SrHandle*>(handle);
    if (h == nullptr || !h->finished) return env->NewStringUTF("no finished merge");
    const Floats m(env, matrix), n(env, neutral), cv(env, curve), lt(env, lut), vg(env, vignette);
    redline::RenderSpec spec;
    if (m.size() != 9 || n.size() != 3) return env->NewStringUTF("matrix needs 9 values and neutral 3");
    for (int i = 0; i < 9; ++i) spec.colour.matrix[i] = m.get()[i];
    for (int i = 0; i < 3; ++i) spec.colour.neutral[i] = n.get()[i];
    if (cv.get() == nullptr || lt.get() == nullptr || lt.size() != lutSize * lutSize * lutSize * 3) {
        return env->NewStringUTF("curve or LUT missing or mis-sized");
    }
    AndroidBitmapInfo info{};
    if (bitmap == nullptr || AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) {
        return env->NewStringUTF("output must be an ARGB_8888 bitmap");
    }
    spec.outWidth = static_cast<int>(info.width);
    spec.outHeight = static_cast<int>(info.height);
    spec.gain = gain;
    spec.curve = cv.get();
    spec.curvePoints = cv.size();
    spec.curveLo = curveLo;
    spec.curveHi = curveHi;
    spec.lut = lt.get();
    spec.lutSize = lutSize;
    spec.threads = threads;
    if (vg.get() != nullptr) {  // B24 residual vignette
        spec.vignette = vg.get();
        spec.vignettePoints = vg.size();
    }
    GainMapOut gm;  // B25
    std::string err = prepareGainMap(env, gainMapOut, gainMapKneeEv, spec.outWidth, spec.outHeight, gm);
    if (!err.empty()) return env->NewStringUTF(err.c_str());
    if (gm.on) spec.gainMap = &gm.accum;
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || pixels == nullptr) {
        return env->NewStringUTF("could not lock the bitmap");
    }
    err = redline::renderLinear(h->linear(), spec, static_cast<std::uint8_t*>(pixels), info.stride);
    AndroidBitmap_unlockPixels(env, bitmap);
    if (err.empty()) copyGainMap(env, gainMapOut, gm);
    return err.empty() ? nullptr : env->NewStringUTF(err.c_str());
}

// [medianY, clippedFraction, cells, p98Y, p25Y] of the finished merge. B24b: `region` (left, top, width, height on the
// output grid; null = the whole merge) restricts the stats to a tapped region (a view into the same planes).
extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeSrStats(JNIEnv* env, jclass, jlong handle,
                                                                                                        jfloatArray matrix,
                                                                                                        jfloatArray neutral, jint step,
                                                                                                        jintArray region) {
    auto* h = reinterpret_cast<SrHandle*>(handle);
    const Floats m(env, matrix), n(env, neutral);
    std::string err;
    if (h == nullptr || !h->finished) err = "no finished merge";
    redline::ColourSpec colour;
    if (err.empty() && (m.size() != 9 || n.size() != 3)) err = "matrix needs 9 values and neutral 3";
    redline::RawStats st;
    if (err.empty()) {
        for (int i = 0; i < 9; ++i) colour.matrix[i] = m.get()[i];
        for (int i = 0; i < 3; ++i) colour.neutral[i] = n.get()[i];
        redline::LinearRgb lin = h->linear();
        if (region != nullptr) {
            jint r[4] = {0, 0, 0, 0};
            if (env->GetArrayLength(region) != 4) {
                err = "region needs 4 values";
            } else {
                env->GetIntArrayRegion(region, 0, 4, r);
                if (r[0] < 0 || r[1] < 0 || r[2] < 1 || r[3] < 1 || r[0] + r[2] > lin.width || r[1] + r[3] > lin.height) {
                    err = "region outside the merge";
                } else {
                    lin.data += static_cast<std::size_t>(r[1]) * lin.rowStride + static_cast<std::size_t>(r[0]);
                    lin.width = r[2];
                    lin.height = r[3];
                }
            }
        }
        if (err.empty()) err = redline::linearStats(lin, colour, step, st);
    }
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    jfloatArray out = env->NewFloatArray(5);
    if (out == nullptr) return nullptr;
    // B23c: + p98Y; B23c.1: + p25Y
    const jfloat v[5] = {st.medianY, st.clippedFraction, static_cast<jfloat>(st.cells), st.p98Y, st.p25Y};
    env->SetFloatArrayRegion(out, 0, 5, v);
    return out;
}

extern "C" JNIEXPORT void JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeSrDestroy(JNIEnv*, jclass, jlong handle) {
    delete reinterpret_cast<SrHandle*>(handle);
}

// [flowErrorPx, coverage, rmseMerge, rmseSingle, gain, ms]; throws IllegalArgumentException on an internal error.
extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeSrSelfCheck(JNIEnv* env, jclass,
                                                                                                          jint threads) {
    redline::SuperResSelfCheck c;
    const std::string err = redline::superResSelfCheck(threads, c);
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    jfloatArray res = env->NewFloatArray(6);
    if (res == nullptr) return nullptr;
    const jfloat v[6] = {static_cast<jfloat>(c.flowErrorPx), static_cast<jfloat>(c.coverage), static_cast<jfloat>(c.rmseMerge),
                         static_cast<jfloat>(c.rmseSingle), static_cast<jfloat>(c.gain), static_cast<jfloat>(c.ms)};
    env->SetFloatArrayRegion(res, 0, 6, v);
    return res;
}

// ---------------------------------------------------------------------------------------------------- B24 detail post-pass

// In place on an ARGB_8888 bitmap: distortion (optional), sharpening, grain. Returns
// [total, distort, sharpen, noise, grain ms, distortScale, measured x7 (-1 = no estimate), added x7, peak working MB (B24.1)]; throws
// IllegalArgumentException on bad input.
extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeApplyDetail(
    JNIEnv* env, jclass, jobject bitmap, jboolean distort, jfloat distA, jfloat distB, jfloat distC, jfloat sharpenSigma,
    jfloat sharpenAmount, jfloat sharpenThreshold, jfloatArray grainTarget, jfloat grainKernelW, jfloat grainKappa, jint seed,
    jint threads) {
    const Floats gt(env, grainTarget);
    redline::DetailSpec s;
    s.distort = distort == JNI_TRUE;
    s.distA = distA;
    s.distB = distB;
    s.distC = distC;
    s.sharpenSigma = sharpenSigma;
    s.sharpenAmount = sharpenAmount;
    s.sharpenThreshold = sharpenThreshold;
    std::string err;
    if (gt.get() != nullptr) {
        if (gt.size() != redline::kNoiseBins) {
            err = "grain target needs 7 values";
        } else {
            s.grain = true;
            for (int i = 0; i < redline::kNoiseBins; ++i) s.grainTarget[i] = gt.get()[i];
        }
    }
    s.grainKernelW = grainKernelW;
    s.grainKappa = grainKappa;
    s.seed = static_cast<std::uint32_t>(seed);
    s.threads = threads;
    AndroidBitmapInfo info{};
    if (err.empty() && (bitmap == nullptr || AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
                        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888)) {
        err = "detail needs an ARGB_8888 bitmap";
    }
    void* pixels = nullptr;
    if (err.empty() && (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || pixels == nullptr)) {
        err = "could not lock the bitmap";
        pixels = nullptr;
    }
    redline::DetailStats st;
    if (err.empty()) {
        err = redline::applyDetail(static_cast<std::uint8_t*>(pixels), static_cast<int>(info.width), static_cast<int>(info.height),
                                   info.stride, s, st);
        AndroidBitmap_unlockPixels(env, bitmap);
    }
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    constexpr int kN = 6 + 2 * redline::kNoiseBins + 1;
    jfloat v[kN];
    v[0] = static_cast<jfloat>(st.totalMs);
    v[1] = static_cast<jfloat>(st.distortMs);
    v[2] = static_cast<jfloat>(st.sharpenMs);
    v[3] = static_cast<jfloat>(st.noiseMs);
    v[4] = static_cast<jfloat>(st.grainMs);
    v[5] = st.distortScale;
    for (int i = 0; i < redline::kNoiseBins; ++i) {
        v[6 + i] = st.measured[i];
        v[6 + redline::kNoiseBins + i] = st.added[i];
    }
    v[6 + 2 * redline::kNoiseBins] = static_cast<jfloat>(st.peakBytes / (1024.0 * 1024.0));
    jfloatArray out = env->NewFloatArray(kN);
    if (out == nullptr) return nullptr;
    env->SetFloatArrayRegion(out, 0, kN, v);
    return out;
}

// ---------------------------------------------------------------------------------------------------- B25 Ultra HDR gain map

// Encodes the cell sums (gainMapOut of a render, without its trailing slope) into `out` (cellsW x cellsH bytes, rows
// `outStride` apart). Returns [written 1/0, headroom stops, p99.9 stops, max stops, fraction of cells above the knee,
// skip code (0 none, 1 no highlights above the knee, 2 headroom below minStops)]; throws IllegalArgumentException.
extern "C" JNIEXPORT jfloatArray JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeFinishGainMap(
    JNIEnv* env, jclass, jfloatArray sums, jint outWidth, jint outHeight, jfloat capStops, jfloat minStops, jbyteArray out,
    jint outStride) {
    const Floats s(env, sums);
    const int k = redline::GainMapAccum::kCell;
    const int cw = (outWidth + k - 1) / k, ch = (outHeight + k - 1) / k;
    if (s.get() == nullptr || s.size() < cw * ch || out == nullptr || env->GetArrayLength(out) < outStride * ch) {
        throwIllegalArgument(env, "gain map buffers mis-sized");
        return nullptr;
    }
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(outStride) * ch, 0);
    redline::GainMapResult r;
    const std::string err = redline::finishGainMap(s.get(), cw, ch, outWidth, outHeight, capStops, minStops, bytes.data(),
                                                   static_cast<std::size_t>(outStride), r);
    if (!err.empty()) {
        throwIllegalArgument(env, err);
        return nullptr;
    }
    env->SetByteArrayRegion(out, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<const jbyte*>(bytes.data()));
    const jfloat skip = r.written ? 0.0f : (r.aboveKneeFraction == 0.0f ? 1.0f : 2.0f);
    const jfloat v[6] = {r.written ? 1.0f : 0.0f, r.headroomStops, r.p999Stops, r.maxStops, r.aboveKneeFraction, skip};
    jfloatArray res = env->NewFloatArray(6);
    if (res == nullptr) return nullptr;
    env->SetFloatArrayRegion(res, 0, 6, v);
    return res;
}

// Warps the gain map in place with the still's RAW-feel distortion (lensfun ptlens a, b, c at the still's size).
// Returns null on success, else the error.
extern "C" JNIEXPORT jstring JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeWarpGainMap(
    JNIEnv* env, jclass, jbyteArray map, jint mapWidth, jint mapHeight, jint mapStride, jint imageWidth, jint imageHeight, jfloat distA,
    jfloat distB, jfloat distC) {
    if (map == nullptr || env->GetArrayLength(map) < mapStride * mapHeight) return env->NewStringUTF("gain map mis-sized");
    std::vector<std::uint8_t> bytes(static_cast<std::size_t>(env->GetArrayLength(map)));
    env->GetByteArrayRegion(map, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<jbyte*>(bytes.data()));
    redline::DetailSpec spec;
    spec.distort = true;
    spec.distA = distA;
    spec.distB = distB;
    spec.distC = distC;
    const std::string err =
        redline::warpGainMap(bytes.data(), mapWidth, mapHeight, static_cast<std::size_t>(mapStride), imageWidth, imageHeight, spec);
    if (!err.empty()) return env->NewStringUTF(err.c_str());
    env->SetByteArrayRegion(map, 0, static_cast<jsize>(bytes.size()), reinterpret_cast<const jbyte*>(bytes.data()));
    return nullptr;
}

// ---------------------------------------------------------------------------------------------------- B30 HEIF input

// Converts one tile of an ARGB_8888 bitmap to YUV 4:2:0 straight into the encoder's input image planes (direct buffers).
// Returns null on success, else the error.
extern "C" JNIEXPORT jstring JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeRgbaToYuvTile(
    JNIEnv* env, jclass, jobject bitmap, jint x0, jint y0, jint tileW, jint tileH, jobject yBuf, jint yRowStride, jint yPixelStride,
    jobject uBuf, jobject vBuf, jint uvRowStride, jint uvPixelStride) {
    AndroidBitmapInfo info{};
    if (bitmap == nullptr || AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) {
        return env->NewStringUTF("input must be an ARGB_8888 bitmap");
    }
    auto* y = static_cast<std::uint8_t*>(yBuf != nullptr ? env->GetDirectBufferAddress(yBuf) : nullptr);
    auto* u = static_cast<std::uint8_t*>(uBuf != nullptr ? env->GetDirectBufferAddress(uBuf) : nullptr);
    auto* v = static_cast<std::uint8_t*>(vBuf != nullptr ? env->GetDirectBufferAddress(vBuf) : nullptr);
    if (y == nullptr || u == nullptr || v == nullptr) return env->NewStringUTF("planes must be direct buffers");
    // Every written byte must lie inside its plane's buffer.
    const jlong yCap = env->GetDirectBufferCapacity(yBuf), uCap = env->GetDirectBufferCapacity(uBuf), vCap = env->GetDirectBufferCapacity(vBuf);
    const jlong yNeed = static_cast<jlong>(tileH - 1) * yRowStride + static_cast<jlong>(tileW - 1) * yPixelStride + 1;
    const jlong uvNeed = static_cast<jlong>(tileH / 2 - 1) * uvRowStride + static_cast<jlong>(tileW / 2 - 1) * uvPixelStride + 1;
    if (tileW < 2 || tileH < 2 || yCap < yNeed || uCap < uvNeed || vCap < uvNeed) return env->NewStringUTF("planes smaller than the tile");
    redline::Yuv420Dst dst;
    dst.y = y;
    dst.yRowStride = yRowStride;
    dst.yPixelStride = yPixelStride;
    dst.u = u;
    dst.v = v;
    dst.uvRowStride = uvRowStride;
    dst.uvPixelStride = uvPixelStride;
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || pixels == nullptr) {
        return env->NewStringUTF("could not lock the bitmap");
    }
    const char* err = redline::rgbaToYuv420Tile(static_cast<const std::uint8_t*>(pixels), static_cast<int>(info.width),
                                                static_cast<int>(info.height), static_cast<int>(info.stride), x0, y0, tileW, tileH, dst);
    AndroidBitmap_unlockPixels(env, bitmap);
    return err[0] == 0 ? nullptr : env->NewStringUTF(err);
}

// ---------------------------------------------------------------------------------------------------- B30 depth

namespace {

float* directFloats(JNIEnv* env, jobject buf, std::size_t count) {
    if (buf == nullptr) return nullptr;
    void* p = env->GetDirectBufferAddress(buf);
    if (p == nullptr || env->GetDirectBufferCapacity(buf) < static_cast<jlong>(count * sizeof(float))) return nullptr;
    return static_cast<float*>(p);
}

}  // namespace

// The model inputs from the rendered still: rgbCanvas (canvasW x canvasH x 3 float, letterboxed upright) and segIn
// (segW x segH x 3). rect receives the active rect [ax, ay, aw, ah]. Returns null or the error.
extern "C" JNIEXPORT jstring JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeDepthPrep(
    JNIEnv* env, jclass, jobject bitmap, jint rot, jobject rgbCanvas, jint canvasW, jint canvasH, jobject segIn, jint segW, jint segH,
    jintArray rect) {
    AndroidBitmapInfo info{};
    if (bitmap == nullptr || AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) {
        return env->NewStringUTF("still must be an ARGB_8888 bitmap");
    }
    float* canvas = directFloats(env, rgbCanvas, static_cast<std::size_t>(canvasW) * canvasH * 3);
    float* seg = directFloats(env, segIn, static_cast<std::size_t>(segW) * segH * 3);
    if (canvas == nullptr || seg == nullptr) return env->NewStringUTF("model input buffers missing or too small");
    if (rect == nullptr || env->GetArrayLength(rect) < 4) return env->NewStringUTF("rect needs 4 ints");
    const redline::DepthCanvas c = redline::depthCanvas(static_cast<int>(info.width), static_cast<int>(info.height), rot, canvasW, canvasH);
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || pixels == nullptr) {
        return env->NewStringUTF("could not lock the bitmap");
    }
    const std::string err = redline::depthPrep(static_cast<const std::uint8_t*>(pixels), static_cast<int>(info.width),
                                               static_cast<int>(info.height), info.stride, c, canvas, seg, segW, segH);
    AndroidBitmap_unlockPixels(env, bitmap);
    if (!err.empty()) return env->NewStringUTF(err.c_str());
    const jint r[4] = {c.ax, c.ay, c.aw, c.ah};
    env->SetIntArrayRegion(rect, 0, 4, r);
    return nullptr;
}

// The model outputs -> packed RGB16 (depth, person mask, confidence) in the still's pixel orientation, warped with
// distortion (a, b, c; null = none). out receives outW * outH * 3 shorts; stats (17 floats): confidence, usable, p2, p98,
// spread, range score, edge agree (-1 none), edge score, person coverage, person nearer (-1 none), person score, dmin,
// dmax, outW, outH, ms, then (B31.1, 20 floats) mask clarity, matte score, depth confidence, matte confidence. Returns
// null or the error.
extern "C" JNIEXPORT jstring JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeDepthFinish(
    JNIEnv* env, jclass, jobject depthOut, jobject segOut, jint segW, jint segH, jobject rgbCanvas, jint canvasW, jint canvasH,
    jintArray rect, jint rot, jint imageW, jint imageH, jfloatArray distortion, jshortArray out, jfloatArray stats) {
    const float* d = directFloats(env, depthOut, static_cast<std::size_t>(canvasW) * canvasH);
    const float* s = directFloats(env, segOut, static_cast<std::size_t>(segW) * segH);
    const float* c = directFloats(env, rgbCanvas, static_cast<std::size_t>(canvasW) * canvasH * 3);
    if (d == nullptr || s == nullptr || c == nullptr) return env->NewStringUTF("model buffers missing or too small");
    if (rect == nullptr || env->GetArrayLength(rect) < 4 || stats == nullptr || env->GetArrayLength(stats) < 20 || out == nullptr) {
        return env->NewStringUTF("rect, stats or out mis-sized");
    }
    jint r[4];
    env->GetIntArrayRegion(rect, 0, 4, r);
    redline::DepthCanvas cv;
    cv.canvasW = canvasW;
    cv.canvasH = canvasH;
    cv.ax = r[0];
    cv.ay = r[1];
    cv.aw = r[2];
    cv.ah = r[3];
    cv.rot = ((rot % 360) + 360) % 360;
    redline::DetailSpec spec;
    if (distortion != nullptr && env->GetArrayLength(distortion) >= 3) {
        jfloat k[3];
        env->GetFloatArrayRegion(distortion, 0, 3, k);
        spec.distort = true;
        spec.distA = k[0];
        spec.distB = k[1];
        spec.distC = k[2];
    }
    const auto t0 = std::chrono::steady_clock::now();
    std::vector<std::uint16_t> packed;
    int ow = 0, oh = 0;
    redline::DepthAnalysis a;
    const std::string err = redline::depthFinish(d, s, segW, segH, c, cv, imageW, imageH, spec, packed, ow, oh, a);
    if (!err.empty()) return env->NewStringUTF(err.c_str());
    if (env->GetArrayLength(out) < static_cast<jsize>(packed.size())) return env->NewStringUTF("out too small");
    env->SetShortArrayRegion(out, 0, static_cast<jsize>(packed.size()), reinterpret_cast<const jshort*>(packed.data()));
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
    const jfloat v[20] = {a.confidence, a.usable ? 1.0f : 0.0f, a.p2, a.p98, a.spread, a.rangeScore, a.edgeAgree, a.edgeScore,
                          a.personCoverage, a.personNearer, a.personScore, a.dmin, a.dmax, static_cast<jfloat>(ow), static_cast<jfloat>(oh),
                          static_cast<jfloat>(ms), a.maskClarity, a.matteScore, a.depthConfidence, a.matteConfidence};
    env->SetFloatArrayRegion(stats, 0, 20, v);
    return nullptr;
}

// ---------------------------------------------------------------------------------------------------- B31 bokeh

// Simulated depth of field on the rendered still, in place (ARGB_8888). lens (9 floats): focal mm, f-number, focus
// distance m, focus x, focus y (0..1), phone full-frame-equivalent f-number, far distance m (<= 0: infinity), max CoC
// (fraction of the width), confidence. tone (4 floats): curveLo, curveHi, kneeEv, slope (0: no HDR); curve: the
// RenderSpec table; gain: mean log2 HDR gain (gainW x gainH) or null. depth / mask / conf: depthW x depthH (mask, conf
// nullable). gainOut (nullable, gainW x gainH): the gain map recomputed from the blurred result (written when applied
// with the HDR continuation). stats (16 floats): applied, maxRadius, capRadius, rFocus, rBg, scale, phoneFactor, kmax, gathers,
// onPerson, ca, mapMs, levelsMs, bandsMs, totalMs, peak MB; B31.1 (36 floats): stage ms (guide, guided filter,
// upsample + masks, tone invert, occluded fill, linearise, fill, gather, composite, tone re-apply, gain map, write
// back), threads, worker nice, CPU mask (24 bits), big cores available, front, caller nice, regions, 0; B33.2 (42): render
// scale, down-sample / matte / up-sample ms, matte rows, big cores spared; B33.3 (44): focus guard ratio, guarded; B33.4 (48): matte colour flips to object / to background, background
// fill px, radius cells filled; B33.5 (55): subject cells, cells lowered, subject tile ratio, tiles judged, fragment px dropped,
// hole px filled, CPU re-pins. lens (13):
// ..., focus band, matte, halfAbove, spare big cores; B33.3 (20): guard count, guard x0, y0, x1, y1, half side, max loss. nice: the
// worker pool's nice (-1000: the caller's); bigCores: pin to the cores above the little cluster. Returns null when
// rendered, "skip: <reason>" when gated (the still untouched), else the error.
extern "C" JNIEXPORT jstring JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativeBokehRender(
    JNIEnv* env, jclass, jobject bitmap, jfloatArray lens, jfloatArray curve, jfloatArray tone, jfloatArray gain, jint gainW, jint gainH,
    jfloatArray depth, jfloatArray mask, jfloatArray conf, jint depthW, jint depthH, jint workMax, jint threads, jfloatArray stats,
    jfloatArray gainOut, jint nice, jboolean bigCores) {
    const Floats ln(env, lens), cv(env, curve), tn(env, tone), gn(env, gain), dp(env, depth), mk(env, mask), cf(env, conf);
    if (ln.size() < 9 || tn.size() < 4 || cv.size() < 2) return env->NewStringUTF("lens, tone or curve mis-sized");
    const jsize dn = depthW * depthH;
    if (depthW < 3 || depthH < 3 || dp.size() < dn || (mask != nullptr && mk.size() < dn) || (conf != nullptr && cf.size() < dn)) {
        return env->NewStringUTF("depth maps mis-sized");
    }
    if (gain != nullptr && (gainW < 1 || gainH < 1 || gn.size() < gainW * gainH)) return env->NewStringUTF("gain map mis-sized");
    if (gainOut != nullptr && (gain == nullptr || env->GetArrayLength(gainOut) < gainW * gainH)) return env->NewStringUTF("gain out mis-sized");
    std::vector<float> gOut(gainOut != nullptr ? static_cast<std::size_t>(gainW) * static_cast<std::size_t>(gainH) : 0);
    if (stats == nullptr || env->GetArrayLength(stats) < 55) return env->NewStringUTF("stats needs 55 floats");
    AndroidBitmapInfo info{};
    if (bitmap == nullptr || AndroidBitmap_getInfo(env, bitmap, &info) != ANDROID_BITMAP_RESULT_SUCCESS ||
        info.format != ANDROID_BITMAP_FORMAT_RGBA_8888) {
        return env->NewStringUTF("still must be an ARGB_8888 bitmap");
    }
    const float* l = ln.get();
    redline::BokehParams p;
    p.focalMm = l[0];
    p.aperture = l[1];
    p.focusM = l[2];
    p.focusX = l[3];
    p.focusY = l[4];
    p.phoneN = l[5];
    p.farM = l[6];
    p.maxCoc = l[7];
    if (ln.size() >= 10) p.focusBandD = l[9];  // B33.1: the in-focus band (diopters), 0 = none
    if (ln.size() >= 13) {
        // B33.2: soft matte composite, half resolution from this background radius (px, 0 never), big cores left free
        p.matte = l[10] > 0.5f;
        p.halfAbove = l[11];
        p.spareBigCores = static_cast<int>(l[12]);
    }
    if (ln.size() >= 20) {
        // B33.3: the focus guard: window count (0..2), two centres (0..1), half side (of the diagonal), max detail loss
        p.guardCount = std::min(std::max(static_cast<int>(l[13]), 0), 2);
        p.guardX[0] = l[14];
        p.guardY[0] = l[15];
        p.guardX[1] = l[16];
        p.guardY[1] = l[17];
        p.guardHalf = l[18];
        p.guardMaxLoss = l[19];
    }
    p.workMax = workMax > 0 ? workMax : p.workMax;
    p.threads = threads;
    p.nice = nice;
    p.bigCores = bigCores == JNI_TRUE;
    redline::BokehTone t;
    t.curve = cv.get();
    t.curvePoints = cv.size();
    t.curveLo = tn.get()[0];
    t.curveHi = tn.get()[1];
    t.kneeEv = tn.get()[2];
    t.slope = tn.get()[3];
    if (gain != nullptr) {
        t.gainLog2 = gn.get();
        t.gainW = gainW;
        t.gainH = gainH;
        if (gainOut != nullptr) t.gainOut = gOut.data();
    }
    redline::BokehDepth d;
    d.depth = dp.get();
    d.mask = mask != nullptr ? mk.get() : nullptr;
    d.confMap = conf != nullptr ? cf.get() : nullptr;
    d.width = depthW;
    d.height = depthH;
    d.confidence = l[8];
    void* pixels = nullptr;
    if (AndroidBitmap_lockPixels(env, bitmap, &pixels) != ANDROID_BITMAP_RESULT_SUCCESS || pixels == nullptr) {
        return env->NewStringUTF("could not lock the bitmap");
    }
    redline::BokehStats st;
    const std::string err = redline::bokehRender(static_cast<std::uint8_t*>(pixels), static_cast<int>(info.width), static_cast<int>(info.height),
                                                 info.stride, t, d, p, st);
    AndroidBitmap_unlockPixels(env, bitmap);
    if (!err.empty()) return env->NewStringUTF(err.c_str());
    if (gainOut != nullptr && st.applied) env->SetFloatArrayRegion(gainOut, 0, static_cast<jsize>(gOut.size()), gOut.data());
    const jfloat v[55] = {st.applied ? 1.0f : 0.0f, st.maxRadius, st.capRadius, st.rFocus, st.rBg, st.scale, st.phoneFactor,
                          static_cast<jfloat>(st.kmax), static_cast<jfloat>(st.layers), st.onPerson ? 1.0f : 0.0f, st.ca ? 1.0f : 0.0f,
                          static_cast<jfloat>(st.mapMs), static_cast<jfloat>(st.levelsMs), static_cast<jfloat>(st.bandsMs),
                          static_cast<jfloat>(st.totalMs), static_cast<jfloat>(st.peakBytes / 1e6),
                          // B31.1: stage timings, threads, worker nice, CPUs, big cores, front, caller nice, regions
                          static_cast<jfloat>(st.guideMs), static_cast<jfloat>(st.guidedMs), static_cast<jfloat>(st.upsampleMs),
                          static_cast<jfloat>(st.invertMs), static_cast<jfloat>(st.rearMs), static_cast<jfloat>(st.linMs),
                          static_cast<jfloat>(st.fillMs), static_cast<jfloat>(st.gatherMs), static_cast<jfloat>(st.compositeMs),
                          static_cast<jfloat>(st.toneMs), static_cast<jfloat>(st.gainMs), static_cast<jfloat>(st.storeMs),
                          static_cast<jfloat>(st.threads), static_cast<jfloat>(st.workerNice),
                          static_cast<jfloat>(st.cpuMask & 0xffffffu), st.bigCoresAvailable ? 1.0f : 0.0f, st.front ? 1.0f : 0.0f,
                          static_cast<jfloat>(st.callerNice), static_cast<jfloat>(st.regions), 0.0f,
                          // B33.2: render scale, down-sample, matte, up-sample + composite (ms), matte rows, cores spared
                          static_cast<jfloat>(st.renderScale), static_cast<jfloat>(st.downMs), static_cast<jfloat>(st.matteMs),
                          static_cast<jfloat>(st.upMs), static_cast<jfloat>(st.matteRows), static_cast<jfloat>(st.spareCores),
                          // B33.3: the focus guard's detail ratio (-1: not judged) and whether it rejected the render
                          st.focusRatio, st.focusGuarded ? 1.0f : 0.0f,
                          // B33.4: the colour matte's flips (render px), the background fill's px and radius cells
                          static_cast<jfloat>(st.matteToFg), static_cast<jfloat>(st.matteToBg), static_cast<jfloat>(st.bgFilledPx),
                          static_cast<jfloat>(st.mapFilledCells),
                          // B33.5: the subject (cells in focus, cells lowered), its tile guard (worst ratio, tiles judged),
                          // matte fragments dropped and holes filled (full-res px), CPU re-pins
                          static_cast<jfloat>(st.subjectCells), static_cast<jfloat>(st.subjectLowered), st.subjectTileRatio,
                          static_cast<jfloat>(st.subjectTiles), static_cast<jfloat>(st.fragmentPx), static_cast<jfloat>(st.holePx),
                          static_cast<jfloat>(st.cpuRepins)};
    env->SetFloatArrayRegion(stats, 0, 55, v);
    if (!st.applied) return env->NewStringUTF(("skip: " + st.reason).c_str());
    return nullptr;
}

// B33.3: pins the calling thread (and the threads it spawns afterwards) to every allowed CPU but the highest-numbered big
// core (spare), or back to every allowed CPU. Returns the CPU set as a bit mask (0: not pinned).
extern "C" JNIEXPORT jlong JNICALL Java_com_redline_camera_nativebridge_RedlineNative_nativePinCallerSpareTop(JNIEnv*, jclass, jboolean spare) {
    return static_cast<jlong>(redline::bokehPinCallerSpareTop(spare == JNI_TRUE));
}
