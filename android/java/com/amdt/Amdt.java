package com.amdt;

import java.io.ByteArrayOutputStream;

/** AMDT streaming compression: native bindings plus one-shot helpers. See {@link AmdtOutputStream} / {@link AmdtInputStream}. */
public final class Amdt {
    static { System.loadLibrary("amdt"); }
    private Amdt() {}

    /** zstdLevel value that restricts the encoder to the built-in codecs (raw / LZ4-format / fill). */
    public static final int NO_ZSTD = -1000;
    /** A good default: zstd level 3 with per-block transforms, 256 KiB blocks. */
    public static final int DEFAULT_LEVEL = 3;

    public static native String version();
    /** True if the native library was built with the zstd backend (codec 16). Without it zstdLevel is ignored. */
    public static native boolean hasZstd();

    static native long encoderNew(int zstdLevel, int blockLog2, int threads, double linkMbps, boolean transforms);
    static native int encoderPush(long h, byte[] b, int off, int len);
    static native int encoderFinish(long h);
    static native int encoderRead(long h, byte[] b, int off, int len);
    static native int encoderPending(long h);
    static native void encoderFree(long h);
    static native long decoderNew(long maxOutput);
    static native int decoderFeed(long h, byte[] b, int off, int len);
    static native int decoderRead(long h, byte[] b, int off, int len);
    static native int decoderPending(long h);
    static native boolean decoderFinished(long h);
    static native String decoderError(long h);
    static native long decoderNextSeq(long h);
    static native long decoderBytesOut(long h);
    static native void decoderFree(long h);

    static void check(int rc, String what) throws AmdtException {
        if (rc != 0) throw new AmdtException(rc, what + " failed (" + rc + ")");
    }

    /** Compresses a whole array. */
    public static byte[] compress(byte[] data, int zstdLevel) throws AmdtException {
        ByteArrayOutputStream bo = new ByteArrayOutputStream(data.length / 2 + 64);
        try (AmdtOutputStream os = new AmdtOutputStream(bo, zstdLevel)) { os.write(data, 0, data.length); }
        catch (AmdtException e) { throw e; }
        catch (java.io.IOException e) { throw new AmdtException(AmdtException.INTERNAL, e.toString()); }
        return bo.toByteArray();
    }
    public static byte[] compress(byte[] data) throws AmdtException { return compress(data, DEFAULT_LEVEL); }

    /** Decompresses a whole stream; refuses to produce more than maxOutput bytes (0 = library default limit). */
    public static byte[] decompress(byte[] stream, long maxOutput) throws AmdtException {
        try (AmdtDecoder d = new AmdtDecoder(maxOutput)) {
            d.feed(stream, 0, stream.length);
            if (!d.isFinished()) throw new AmdtException(AmdtException.CORRUPT, "truncated stream");
            ByteArrayOutputStream bo = new ByteArrayOutputStream();
            byte[] buf = new byte[1 << 16];
            for (int n; (n = d.read(buf, 0, buf.length)) > 0;) bo.write(buf, 0, n);
            return bo.toByteArray();
        }
    }
    public static byte[] decompress(byte[] stream) throws AmdtException { return decompress(stream, 0); }
}
