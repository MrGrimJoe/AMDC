package com.amdt;

/** Push-style decoder; any chunking of the input works. Not thread-safe. Always close() it. */
public final class AmdtDecoder implements AutoCloseable {
    private long h;
    public AmdtDecoder(long maxOutput) {
        h = Amdt.decoderNew(maxOutput);
        if (h == 0) throw new IllegalStateException("out of memory");
    }
    public AmdtDecoder() { this(0); }
    private long handle() { if (h == 0) throw new IllegalStateException("closed"); return h; }
    /** Throws AmdtException on damaged data; after that the decoder is unusable. Data delivered before the error is verified. */
    public void feed(byte[] b, int off, int len) throws AmdtException {
        int rc = Amdt.decoderFeed(handle(), b, off, len);
        if (rc != 0) throw new AmdtException(rc, Amdt.decoderError(h).isEmpty() ? "feed failed (" + rc + ")" : Amdt.decoderError(h));
    }
    public int read(byte[] b, int off, int len) {
        int n = Amdt.decoderRead(handle(), b, off, len);
        if (n < 0) throw new IndexOutOfBoundsException();
        return n;
    }
    public int pending() { return Amdt.decoderPending(handle()); }
    public boolean isFinished() { return Amdt.decoderFinished(handle()); }
    /** First block not yet delivered: where to resume a transfer. */
    public long nextSeq() { return Amdt.decoderNextSeq(handle()); }
    public long bytesOut() { return Amdt.decoderBytesOut(handle()); }
    @Override public void close() { if (h != 0) { Amdt.decoderFree(h); h = 0; } }
}
