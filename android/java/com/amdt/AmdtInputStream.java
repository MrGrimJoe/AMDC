package com.amdt;

import java.io.IOException;
import java.io.InputStream;

/** Decodes an AMDT stream read from the wrapped stream. A damaged or truncated stream throws AmdtException, never wrong data. */
public final class AmdtInputStream extends InputStream {
    private final InputStream in;
    private final AmdtDecoder dec;
    private final byte[] inbuf = new byte[1 << 16];
    private boolean eof, closed;

    public AmdtInputStream(InputStream in, long maxOutput) { this.in = in; this.dec = new AmdtDecoder(maxOutput); }
    public AmdtInputStream(InputStream in) { this(in, 0); }

    @Override public int read() throws IOException { byte[] one = new byte[1]; return read(one, 0, 1) < 0 ? -1 : one[0] & 0xff; }
    @Override public int read(byte[] b, int off, int len) throws IOException {
        if (closed) throw new IOException("stream closed");
        if (len == 0) return 0;
        for (;;) {
            int n = dec.read(b, off, len);
            if (n > 0) return n;
            if (dec.isFinished()) return -1;
            if (eof) throw new AmdtException(AmdtException.CORRUPT, "truncated AMDT stream");
            int got = in.read(inbuf, 0, inbuf.length);
            if (got < 0) eof = true; else dec.feed(inbuf, 0, got);
        }
    }
    @Override public int available() { return closed ? 0 : dec.pending(); }
    @Override public void close() throws IOException { if (!closed) { closed = true; dec.close(); in.close(); } }
}
