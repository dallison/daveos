// Compile with the boot JDK, then run with the DaveOS java.base image.
import java.nio.file.Files;
import java.nio.file.NoSuchFileException;
import java.nio.file.Path;
import java.util.Arrays;
import java.util.Random;
import java.util.zip.GZIPInputStream;
import java.util.zip.GZIPOutputStream;

public class JavaSmoke {
    private static void rethrow(RuntimeException error) {
        throw error;
    }

    public static void main(String[] args) throws Exception {
        var expected = new IllegalStateException("unwind");
        try {
            rethrow(expected);
            throw new AssertionError("exception lost");
        } catch (IllegalStateException caught) {
            if (caught != expected) throw new AssertionError(caught);
        }
        System.out.println("exception unwind ok");

        byte[] data = new byte[200_000];
        new Random(99).nextBytes(data);
        Path path = Files.createTempFile("daveos", ".gz");
        try {
            try (var out = new GZIPOutputStream(Files.newOutputStream(path))) {
                out.write(data);
            }
            try (var in = new GZIPInputStream(Files.newInputStream(path))) {
                if (!Arrays.equals(data, in.readAllBytes())) throw new AssertionError("gzip mismatch");
            }
        } finally {
            Files.delete(path);
        }
        try {
            Files.readAllBytes(path);
            throw new AssertionError("deleted file still exists");
        } catch (NoSuchFileException caught) {
            System.out.println("gzip and file I/O ok");
        }

        int[] sums = new int[4];
        Thread[] threads = new Thread[sums.length];
        for (int i = 0; i < threads.length; i++) {
            int slot = i;
            threads[i] = new Thread(() -> {
                for (int j = 0; j < 10_000; j++) sums[slot] += j;
            });
            threads[i].start();
        }
        for (Thread thread : threads) thread.join();
        for (int sum : sums) if (sum != 49_995_000) throw new AssertionError("thread sum");
        System.out.println("four threads ok");
        System.gc();
        System.out.println("Java smoke passed: " + Runtime.version());
    }
}
