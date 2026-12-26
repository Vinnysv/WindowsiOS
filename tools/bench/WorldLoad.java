// SPDX-License-Identifier: GPL-2.0-or-later
import java.util.Arrays;
import java.util.Locale;
import java.util.SplittableRandom;
import java.util.zip.Deflater;
import java.util.zip.Inflater;

// Fixed Java simulation of saving and loading arrays of block IDs.
// Includes allocation, zlib, validation and per-column scans.
public class WorldLoad {
    static long run(int count) throws Exception {
        var random = new SplittableRandom(17);
        var compressor = new Deflater(1);
        var reader = new Inflater();
        long sum = 0;
        try {
            for (int n=0; n<count; n++) {
                byte[] cells = new byte[16*16*128];
                for (int c=0; c<256; c++) {
                    int height = 55+random.nextInt(20);
                    for (int y=0; y<height; y++)
                        cells[c*128+y] = (byte)(random.nextInt(15)==0?2:1);
                }
                var packed = new byte[cells.length+1024];
                compressor.reset();
                compressor.setInput(cells);
                compressor.finish();
                int bytes=compressor.deflate(packed);
                if (!compressor.finished()) throw new IllegalStateException("compression");
                reader.reset();
                reader.setInput(packed,0,bytes);
                var loaded = new byte[cells.length];
                if (reader.inflate(loaded)!=loaded.length || !Arrays.equals(cells,loaded))
                    throw new IllegalStateException("load");
                for (int c=0; c<256; c++) {
                    int y=127;
                    while(y>0 && loaded[c*128+y]==0) y--;
                    sum+=y;
                }
            }
        } finally {compressor.end(); reader.end();}
        return sum;
    }
    public static void main(String[] args) throws Exception {
        System.out.println(System.getProperty("java.runtime.version")+" "+System.getProperty("os.arch"));
        run(16);
        long begin=System.nanoTime();
        long checksum=run(256);
        double seconds=(System.nanoTime()-begin)*1e-9;
        System.out.printf(Locale.ROOT,"256 Java save/load cycles in %.4f s, %.1f cycles/s, checksum %d%n",
            seconds, 256/seconds, checksum);
    }
}
