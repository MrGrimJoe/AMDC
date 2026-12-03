package com.amdt;

/** Push-style encoder. Not thread-safe. Always close() it (it owns native memory). */
public final class AmdtEncoder implements AutoCloseable {
    private long h;
    /** @param threads 1 = encode on the calling thread; @param linkMbps &gt; 0 enables link-adaptive mode (MB/s of the destination) */
    public AmdtEncoder(int zstdLevel, int blockLog2, int threads, double linkMbps, boolean transforms) {
        h = Amdt.encoderNew(zstdLevel, blockLog2, threads, linkMbps, transforms);
        if (h == 0) throw new IllegalArgumentException("invalid encoder arguments");
    }
    public AmdtEncoder() { this(Amdt.DEFAULT_LEVEL, 18, 1, 0, true); }
    private long handle() { if (h == 0) throw new IllegalStateException("closed"); return h; }
    public void push(byte[] b, int off, int len) throws AmdtException { Amdt.check(Amdt.encoderPush(handle(), b, off, len), "push"); }
    public void finish() throws AmdtException { Amdt.check(Amdt.encoderFinish(handle()), "finish"); }
    /** Copies up to len bytes of ready output; returns how many (0 = nothing ready). */
    public int read(byte[] b, int off, int len) {
        int n = Amdt.encoderRead(handle(), b, off, len);
        if (n < 0) throw new IndexOutOfBoundsException();
        return n;
    }
    public int pending() { return Amdt.encoderPending(handle()); }
    @Override public void close() { if (h != 0) { Amdt.encoderFree(h); h = 0; } }
}
