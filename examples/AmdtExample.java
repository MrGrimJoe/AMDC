import com.amdt.*;
import java.io.*;
import java.util.Arrays;

/** Minimal use of the Java/Android API: wrap any stream. Run with -Djava.library.path=<dir containing libamdt.so>. */
public class AmdtExample {
    public static void main(String[] args) throws IOException {
        byte[] data = new byte[1 << 20];
        for (int i = 0; i + 16 <= data.length; i += 16) { data[i] = (byte) (i >> 4); data[i + 8] = (byte) ((i >> 4) % 7); }

        // compress while writing (here to memory; use a socket's or file's OutputStream the same way). close() writes the end frame.
        ByteArrayOutputStream wire = new ByteArrayOutputStream();
        try (OutputStream os = new AmdtOutputStream(wire, Amdt.DEFAULT_LEVEL)) { os.write(data); }
        System.out.println("compressed " + data.length + " -> " + wire.size() + " bytes (zstd backend: " + Amdt.hasZstd() + ")");

        // decompress while reading. A damaged or truncated stream throws AmdtException; you never see unverified bytes.
        // Pass a maximum output size when the input is untrusted.
        byte[] back;
        try (InputStream is = new AmdtInputStream(new ByteArrayInputStream(wire.toByteArray()), 64L << 20)) { back = is.readAllBytes(); }
        if (!Arrays.equals(back, data)) throw new IllegalStateException("mismatch");
        System.out.println("round trip identical");

        // truncation is detected, not silently accepted
        byte[] cut = Arrays.copyOf(wire.toByteArray(), wire.size() - 10);
        try (InputStream is = new AmdtInputStream(new ByteArrayInputStream(cut))) { is.readAllBytes(); throw new IllegalStateException("truncation accepted"); }
        catch (AmdtException expected) { System.out.println("truncated stream rejected: " + expected.getMessage()); }
    }
}
