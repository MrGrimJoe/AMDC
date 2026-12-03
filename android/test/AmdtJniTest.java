import com.amdt.*;
import java.io.*;
import java.util.Arrays;
import java.util.Random;

/** Desktop-JVM test of the JNI layer (the same JNI an Android app uses). Run with -Djava.library.path=<dir containing libamdt.so>. */
public class AmdtJniTest {
    static int checks, failed;
    static void check(boolean c, String m) { checks++; if (!c) { failed++; System.out.println("FAIL: " + m); } }

    static byte[] records(int n, long seed) {   // 24-byte records: id, timestamp, slowly changing value, flags
        Random r = new Random(seed); byte[] b = new byte[n]; long ts = 1700000000000L; int v = 1000, id = 0;
        for (int i = 0; i + 24 <= n; i += 24) {
            ts += 1 + r.nextInt(50); v += r.nextInt(7) - 3; id++;
            for (int k = 0; k < 4; k++) b[i + k] = (byte) (id >> (8 * k));
            for (int k = 0; k < 8; k++) b[i + 4 + k] = (byte) (ts >> (8 * k));
            for (int k = 0; k < 4; k++) b[i + 12 + k] = (byte) (v >> (8 * k));
            b[i + 16] = (byte) (r.nextInt(10) < 7 ? 0 : r.nextInt(4));
        }
        return b;
    }
    static byte[] text(int n, long seed) {
        Random r = new Random(seed); String[] w = {"alpha ", "beta ", "gamma\n", "delta ", "transfer ", "block "};
        StringBuilder sb = new StringBuilder(); while (sb.length() < n) sb.append(w[r.nextInt(w.length)]);
        return sb.substring(0, n).getBytes();
    }

    static byte[] viaStreams(byte[] data, int level, int writeChunk, int readChunk) throws IOException {
        ByteArrayOutputStream bo = new ByteArrayOutputStream();
        try (AmdtOutputStream os = new AmdtOutputStream(bo, level)) {
            for (int off = 0; off < data.length; off += writeChunk) os.write(data, off, Math.min(writeChunk, data.length - off));
        }
        byte[] z = bo.toByteArray();
        ByteArrayOutputStream back = new ByteArrayOutputStream();
        try (AmdtInputStream is = new AmdtInputStream(new ByteArrayInputStream(z))) {
            byte[] buf = new byte[readChunk]; for (int n; (n = is.read(buf)) > 0;) back.write(buf, 0, n);
        }
        check(Arrays.equals(back.toByteArray(), data), "stream round trip level=" + level + " n=" + data.length);
        return z;
    }

    public static void main(String[] args) throws Exception {
        System.out.println(Amdt.version() + "  hasZstd=" + Amdt.hasZstd());
        check(Amdt.hasZstd(), "library built with zstd backend");

        // one-shot round trips, all sizes that matter
        for (int n : new int[] {0, 1, 23, 24, 4096, 70000, 500000})
            for (int level : new int[] {Amdt.NO_ZSTD, 3, -5, 9}) {
                byte[] d = records(n, n + 1), z = Amdt.compress(d, level);
                check(Arrays.equals(Amdt.decompress(z), d), "one-shot n=" + n + " level=" + level);
            }
        // structured data really is smaller with the zstd backend than without
        byte[] big = records(2_000_000, 7);
        int zz = Amdt.compress(big, 3).length, lz = Amdt.compress(big, Amdt.NO_ZSTD).length;
        System.out.println("records 2 MB: zstd+transforms=" + zz + " B, built-in codecs=" + lz + " B");
        check(zz * 3 < lz && zz < big.length / 4, "zstd backend wins on structured data");
        byte[] txt = text(1_000_000, 3);
        check(Amdt.compress(txt, 3).length < txt.length / 3, "text compresses");
        byte[] noise = new byte[400000]; new Random(5).nextBytes(noise);
        check(Amdt.compress(noise, 3).length < noise.length + 2000, "random data is not expanded");

        // streams with awkward chunking
        viaStreams(records(300000, 9), 3, 1000, 7);
        viaStreams(records(300000, 9), 3, 65536, 65536);
        viaStreams(txt, Amdt.NO_ZSTD, 333, 4096);
        viaStreams(new byte[0], 3, 10, 10);

        // encoder with several threads gives the same bytes as one thread (deterministic output)
        byte[] z1, z4;
        try (AmdtEncoder e = new AmdtEncoder(3, 16, 1, 0, true)) { z1 = drain(e, big); }
        try (AmdtEncoder e = new AmdtEncoder(3, 16, 4, 0, true)) { z4 = drain(e, big); }
        check(Arrays.equals(z1, z4), "identical output for 1 and 4 threads (ignoring clock-derived stream id)");

        // damaged / truncated / limited input: IOException or identical, never wrong bytes
        byte[] d = records(200000, 11), z = Amdt.compress(d, 3);
        int rejected = 0, wrong = 0;
        for (int pos = 24; pos < z.length; pos += 211) {
            byte[] bad = z.clone(); bad[pos] ^= 0x10;
            try { byte[] out = Amdt.decompress(bad); if (!Arrays.equals(out, d)) wrong++; } catch (AmdtException e) { rejected++; }
        }
        check(wrong == 0 && rejected > 0, "damaged streams: rejected=" + rejected + " wrong=" + wrong);
        try { Amdt.decompress(Arrays.copyOf(z, z.length - 5)); check(false, "truncated accepted"); } catch (AmdtException e) { check(e.code == AmdtException.CORRUPT, "truncated -> CORRUPT"); }
        try { Amdt.decompress(z, 1000); check(false, "limit ignored"); } catch (AmdtException e) { check(e.code == AmdtException.SMALL, "max output enforced"); }
        try { new AmdtInputStream(new ByteArrayInputStream(Arrays.copyOf(z, z.length / 2))).readAllBytes(); check(false, "truncated stream accepted"); }
        catch (AmdtException e) { check(true, "truncated input stream throws"); }

        // misuse
        AmdtDecoder dec = new AmdtDecoder(); dec.close(); dec.close();
        try { dec.feed(z, 0, 1); check(false, "use after close"); } catch (IllegalStateException e) { check(true, "use after close"); }
        try { new AmdtEncoder(3, 99, 1, 0, true); check(false, "bad block size"); } catch (IllegalArgumentException e) { check(true, "bad block size rejected"); }
        try (AmdtEncoder e = new AmdtEncoder()) { e.push(new byte[4], 0, 4);
            try { e.push(new byte[4], 3, 4); check(false, "range"); } catch (AmdtException ex) { check(ex.code == AmdtException.ARG, "bad range -> ARG"); } }

        // resume point after an interrupted transfer
        byte[] multi = Amdt.compress(records(2_000_000, 13), Amdt.NO_ZSTD);   // several 256 KiB blocks
        try (AmdtDecoder part = new AmdtDecoder()) {
            part.feed(multi, 0, multi.length * 2 / 3);
            check(part.nextSeq() > 0 && part.bytesOut() > 0 && !part.isFinished(), "partial decode reports resume point (next block " + part.nextSeq() + ")");
        }

        // independent handles on parallel threads
        Thread[] ts = new Thread[4]; final boolean[] ok = new boolean[4];
        for (int i = 0; i < ts.length; i++) { final int k = i; ts[i] = new Thread(() -> { try { byte[] x = records(300000, 100 + k); ok[k] = Arrays.equals(Amdt.decompress(Amdt.compress(x, 3)), x); } catch (Exception e) { ok[k] = false; } }); ts[i].start(); }
        for (Thread t : ts) t.join();
        check(ok[0] && ok[1] && ok[2] && ok[3], "parallel use of independent handles");

        System.out.println(checks + " checks, " + failed + " failed");
        System.exit(failed == 0 ? 0 : 1);
    }

    static byte[] drain(AmdtEncoder e, byte[] data) throws IOException {
        ByteArrayOutputStream bo = new ByteArrayOutputStream(); byte[] buf = new byte[1 << 16];
        for (int off = 0; off < data.length; off += 100000) { e.push(data, off, Math.min(100000, data.length - off)); for (int n; (n = e.read(buf, 0, buf.length)) > 0;) bo.write(buf, 0, n); }
        e.finish(); for (int n; (n = e.read(buf, 0, buf.length)) > 0;) bo.write(buf, 0, n);
        byte[] z = bo.toByteArray(); Arrays.fill(z, 8, 16, (byte) 0);   // mask the clock-derived stream id
        return z;
    }
}
