package com.amdt;

import java.io.IOException;
import java.io.OutputStream;

/** Compresses everything written to it and writes the AMDT stream to the wrapped stream. close() finishes the stream. */
public final class AmdtOutputStream extends OutputStream {
    private final OutputStream out;
    private final AmdtEncoder enc;
    private final byte[] buf = new byte[1 << 16];
    private boolean closed;

    public AmdtOutputStream(OutputStream out, int zstdLevel) { this(out, new AmdtEncoder(zstdLevel, 18, 1, 0, true)); }
    public AmdtOutputStream(OutputStream out) { this(out, Amdt.DEFAULT_LEVEL); }
    public AmdtOutputStream(OutputStream out, AmdtEncoder enc) { this.out = out; this.enc = enc; }

    private void drain() throws IOException { for (int n; (n = enc.read(buf, 0, buf.length)) > 0;) out.write(buf, 0, n); }
    @Override public void write(int b) throws IOException { write(new byte[] {(byte) b}, 0, 1); }
    @Override public void write(byte[] b, int off, int len) throws IOException {
        if (closed) throw new IOException("stream closed");
        enc.push(b, off, len);
        drain();
    }
    @Override public void flush() throws IOException { out.flush(); }
    @Override public void close() throws IOException {
        if (closed) return;
        closed = true;
        try { enc.finish(); drain(); out.flush(); } finally { enc.close(); out.close(); }
    }
}
