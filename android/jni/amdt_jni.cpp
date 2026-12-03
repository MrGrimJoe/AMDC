// JNI glue for the AMDT C API (see src/amdt_c.h). Handles are passed as jlong; byte arrays are copied in 64 KiB slices so
// huge arrays never need a second full copy. Android and desktop JVMs use the same JNI, so the same glue serves both.
#include <jni.h>

#include <algorithm>
#include <vector>

#include "../../src/amdt_c.h"

namespace {
constexpr jsize kSlice = 1 << 16;

bool range_ok(JNIEnv* env, jbyteArray a, jint off, jint len) {
    if (!a || off < 0 || len < 0) return false;
    return jlong(off) + jlong(len) <= jlong(env->GetArrayLength(a));
}
template <class Fn>
jint push_slices(JNIEnv* env, jbyteArray a, jint off, jint len, Fn fn) {
    if (!range_ok(env, a, off, len)) return AMDT_ERR_ARG;
    std::vector<jbyte> tmp(size_t(std::min<jsize>(len, kSlice)));
    for (jint done = 0; done < len;) {
        const jsize k = std::min<jsize>(len - done, kSlice);
        env->GetByteArrayRegion(a, off + done, k, tmp.data());
        if (env->ExceptionCheck()) return AMDT_ERR_INTERNAL;
        const int rc = fn(tmp.data(), size_t(k));
        if (rc != AMDT_OK) return rc;
        done += k;
    }
    return AMDT_OK;
}
template <class Fn>
jint read_slices(JNIEnv* env, jbyteArray a, jint off, jint len, Fn fn) {
    if (!range_ok(env, a, off, len)) return -1;
    std::vector<jbyte> tmp(size_t(std::min<jsize>(len, kSlice)));
    jint total = 0;
    while (total < len) {
        const jsize want = std::min<jsize>(len - total, kSlice);
        const size_t got = fn(tmp.data(), size_t(want));
        if (!got) break;
        env->SetByteArrayRegion(a, off + total, jsize(got), tmp.data());
        if (env->ExceptionCheck()) return -1;
        total += jint(got);
        if (got < size_t(want)) break;
    }
    return total;
}
amdt_encoder* E(jlong h) { return reinterpret_cast<amdt_encoder*>(h); }
amdt_decoder* D(jlong h) { return reinterpret_cast<amdt_decoder*>(h); }
}  // namespace

extern "C" {

#define J(name) JNICALL Java_com_amdt_Amdt_##name

JNIEXPORT jstring J(version)(JNIEnv* env, jclass) { return env->NewStringUTF(amdt_version()); }
JNIEXPORT jboolean J(hasZstd)(JNIEnv*, jclass) { return amdt_has_zstd() ? JNI_TRUE : JNI_FALSE; }

JNIEXPORT jlong J(encoderNew)(JNIEnv*, jclass, jint level, jint blockLog2, jint threads, jdouble linkMbps, jboolean transforms) {
    return reinterpret_cast<jlong>(amdt_encoder_new(level, blockLog2, threads, linkMbps, transforms ? 1 : 0));
}
JNIEXPORT jint J(encoderPush)(JNIEnv* env, jclass, jlong h, jbyteArray a, jint off, jint len) {
    if (!h) return AMDT_ERR_ARG;
    return push_slices(env, a, off, len, [&](const void* p, size_t n) { return amdt_encoder_push(E(h), p, n); });
}
JNIEXPORT jint J(encoderFinish)(JNIEnv*, jclass, jlong h) { return h ? amdt_encoder_finish(E(h)) : AMDT_ERR_ARG; }
JNIEXPORT jint J(encoderRead)(JNIEnv* env, jclass, jlong h, jbyteArray a, jint off, jint len) {
    if (!h) return -1;
    return read_slices(env, a, off, len, [&](void* p, size_t n) { return amdt_encoder_read(E(h), p, n); });
}
JNIEXPORT jint J(encoderPending)(JNIEnv*, jclass, jlong h) { return h ? jint(std::min<size_t>(amdt_encoder_pending(E(h)), 0x7fffffff)) : 0; }
JNIEXPORT void J(encoderFree)(JNIEnv*, jclass, jlong h) { amdt_encoder_free(E(h)); }

JNIEXPORT jlong J(decoderNew)(JNIEnv*, jclass, jlong maxOutput) { return reinterpret_cast<jlong>(amdt_decoder_new(maxOutput < 0 ? 0 : uint64_t(maxOutput))); }
JNIEXPORT jint J(decoderFeed)(JNIEnv* env, jclass, jlong h, jbyteArray a, jint off, jint len) {
    if (!h) return AMDT_ERR_ARG;
    return push_slices(env, a, off, len, [&](const void* p, size_t n) { return amdt_decoder_feed(D(h), p, n); });
}
JNIEXPORT jint J(decoderRead)(JNIEnv* env, jclass, jlong h, jbyteArray a, jint off, jint len) {
    if (!h) return -1;
    return read_slices(env, a, off, len, [&](void* p, size_t n) { return amdt_decoder_read(D(h), p, n); });
}
JNIEXPORT jint J(decoderPending)(JNIEnv*, jclass, jlong h) { return h ? jint(std::min<size_t>(amdt_decoder_pending(D(h)), 0x7fffffff)) : 0; }
JNIEXPORT jboolean J(decoderFinished)(JNIEnv*, jclass, jlong h) { return h && amdt_decoder_finished(D(h)) ? JNI_TRUE : JNI_FALSE; }
JNIEXPORT jstring J(decoderError)(JNIEnv* env, jclass, jlong h) { return env->NewStringUTF(h ? amdt_decoder_error(D(h)) : "null decoder"); }
JNIEXPORT jlong J(decoderNextSeq)(JNIEnv*, jclass, jlong h) { return h ? jlong(amdt_decoder_next_seq(D(h))) : 0; }
JNIEXPORT jlong J(decoderBytesOut)(JNIEnv*, jclass, jlong h) { return h ? jlong(amdt_decoder_bytes_out(D(h))) : 0; }
JNIEXPORT void J(decoderFree)(JNIEnv*, jclass, jlong h) { amdt_decoder_free(D(h)); }

}  // extern "C"
