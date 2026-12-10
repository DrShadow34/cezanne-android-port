package org.cezanne.ai;

import android.content.ComponentName;
import android.content.Context;
import android.content.Intent;
import android.content.ServiceConnection;
import android.graphics.Bitmap;
import android.os.IBinder;
import android.os.RemoteException;
import android.os.SharedMemory;
import android.system.ErrnoException;

import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.FloatBuffer;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;

/**
 * Client of the Redmi K30 Ultra's APU networks (the CezanneAi system app).
 * Blocking calls: use a background thread.
 *
 * <pre>
 *   try (CezanneAi ai = CezanneAi.connect(context, 5000)) {
 *       CezanneAi.Map mask = ai.segment(bitmap, CezanneAi.MODEL_PEOPLE);
 *       CezanneAi.Map depth = ai.depth(bitmap);
 *       Bitmap big = ai.upscale(bitmap, (done, total) -> ...);
 *   }
 * </pre>
 */
public final class CezanneAi implements AutoCloseable {
    public static final String ACTION_BIND = "org.cezanne.ai.BIND";
    public static final String PACKAGE = "org.cezanne.ai";
    public static final int MODEL_OBJECTS = IAiService.MODEL_OBJECTS;
    public static final int MODEL_PEOPLE = IAiService.MODEL_PEOPLE;

    /** A float map (mask in [0, 1] or relative inverse depth), row by row. */
    public static final class Map {
        public final int width, height;
        public final float[] data;

        Map(int width, int height, float[] data) {
            this.width = width;
            this.height = height;
            this.data = data;
        }

        /** Bilinear sample at normalised coordinates (0..1). */
        public float sample(float u, float v) {
            float x = Math.max(0, Math.min(width - 1, u * width - 0.5f));
            float y = Math.max(0, Math.min(height - 1, v * height - 0.5f));
            int x0 = (int) x, y0 = (int) y;
            int x1 = Math.min(x0 + 1, width - 1), y1 = Math.min(y0 + 1, height - 1);
            float fx = x - x0, fy = y - y0;
            float a = data[y0 * width + x0] * (1 - fx) + data[y0 * width + x1] * fx;
            float b = data[y1 * width + x0] * (1 - fx) + data[y1 * width + x1] * fx;
            return a * (1 - fy) + b * fy;
        }
    }

    public interface ProgressListener {
        void onProgress(int done, int total);
    }

    private final Context mContext;
    private final ServiceConnection mConnection;
    private final IAiService mService;

    private CezanneAi(Context context, ServiceConnection connection, IAiService service) {
        mContext = context;
        mConnection = connection;
        mService = service;
    }

    /** Whether the device has the service (the Redmi K30 Ultra build). */
    public static boolean isAvailable(Context context) {
        Intent i = new Intent(ACTION_BIND).setPackage(PACKAGE);
        return !context.getPackageManager().queryIntentServices(i, 0).isEmpty();
    }

    /** Binds the service; null if it is not there or did not answer in time. */
    public static CezanneAi connect(Context context, long timeoutMs) throws InterruptedException {
        final IAiService[] service = new IAiService[1];
        final CountDownLatch bound = new CountDownLatch(1);
        ServiceConnection conn = new ServiceConnection() {
            @Override
            public void onServiceConnected(ComponentName name, IBinder binder) {
                service[0] = IAiService.Stub.asInterface(binder);
                bound.countDown();
            }

            @Override
            public void onServiceDisconnected(ComponentName name) {
                service[0] = null;
            }
        };
        Context app = context.getApplicationContext() != null ? context.getApplicationContext() : context;
        Intent i = new Intent(ACTION_BIND).setPackage(PACKAGE);
        if (!app.bindService(i, conn, Context.BIND_AUTO_CREATE)) {
            app.unbindService(conn);
            return null;
        }
        if (!bound.await(timeoutMs, TimeUnit.MILLISECONDS) || service[0] == null) {
            app.unbindService(conn);
            return null;
        }
        return new CezanneAi(app, conn, service[0]);
    }

    @Override
    public void close() {
        mContext.unbindService(mConnection);
    }

    /** The subject mask (320 x 320): the input is scaled to that first. */
    public Map segment(Bitmap src, int model) throws RemoteException {
        int n = IAiService.SEGMENT_SIZE;
        return map(src, n, (rgb, out) -> mService.segment(rgb, n, n, model, out));
    }

    /** Relative inverse depth (256 x 256, larger = nearer). */
    public Map depth(Bitmap src) throws RemoteException {
        int n = IAiService.DEPTH_SIZE;
        return map(src, n, (rgb, out) -> mService.depth(rgb, n, n, out));
    }

    /**
     * Portrait on an I420 picture in shared memory (the camera's layout:
     * {@link IAiService#portrait}); returns the subject's share, 0: none
     * (out = in). For camera pipelines that have YUV already.
     */
    public float portrait(SharedMemory i420, int width, int height, int rotation, int model,
            float strength, SharedMemory result) throws RemoteException {
        return mService.portrait(i420, width, height, rotation, model, strength, result);
    }

    /**
     * Night: merges a burst of I420 pictures (back to back in burst) into
     * result; returns the reference frame's index.
     */
    public int night(SharedMemory burst, int frames, int width, int height, SharedMemory result)
            throws RemoteException {
        return mService.night(burst, frames, width, height, result);
    }

    /**
     * HDR: fuses an exposure bracket of I420 pictures (back to back in burst;
     * exposures: exposure time x gain of each) into result; returns the
     * reference frame's index.
     */
    public int hdr(SharedMemory burst, int frames, float[] exposures, int width, int height,
            SharedMemory result) throws RemoteException {
        return mService.hdr(burst, frames, exposures, width, height, result);
    }

    /**
     * Portrait on a bitmap (the background blurred around the subject);
     * rotation: degrees clockwise that make it upright. Null when no
     * subject was found. Odd sizes lose their last row / column.
     */
    public Bitmap portrait(Bitmap src, int rotation, int model, float strength)
            throws RemoteException {
        int w = src.getWidth() & ~1, h = src.getHeight() & ~1;
        int n = w * h, c = (w / 2) * (h / 2);
        Bitmap b = src.getConfig() == Bitmap.Config.ARGB_8888 ? src
                : src.copy(Bitmap.Config.ARGB_8888, false);
        try (SharedMemory in = SharedMemory.create("cezanne-ai-in", n + 2 * c);
                SharedMemory out = SharedMemory.create("cezanne-ai-out", n + 2 * c)) {
            ByteBuffer m = in.mapReadWrite();
            int[] px = new int[w * 2];
            byte[] uRow = new byte[w / 2], vRow = new byte[w / 2];
            for (int y = 0; y < h; y += 2) {
                b.getPixels(px, 0, w, 0, y, w, 2);
                for (int x = 0; x < w * 2; x++) {
                    int p = px[x], r = (p >> 16) & 0xff, g = (p >> 8) & 0xff, bl = p & 0xff;
                    m.put((y + x / w) * w + x % w,
                            (byte) Math.round(0.299f * r + 0.587f * g + 0.114f * bl));
                }
                for (int x = 0; x < w / 2; x++) {
                    float r = 0, g = 0, bl = 0;
                    for (int k : new int[] {2 * x, 2 * x + 1, w + 2 * x, w + 2 * x + 1}) {
                        r += (px[k] >> 16) & 0xff;
                        g += (px[k] >> 8) & 0xff;
                        bl += px[k] & 0xff;
                    }
                    r /= 4; g /= 4; bl /= 4;
                    uRow[x] = (byte) Math.round(Math.max(0, Math.min(255,
                            128 - 0.168736f * r - 0.331264f * g + 0.5f * bl)));
                    vRow[x] = (byte) Math.round(Math.max(0, Math.min(255,
                            128 + 0.5f * r - 0.418688f * g - 0.081312f * bl)));
                }
                m.position(n + (y / 2) * (w / 2));
                m.put(uRow);
                m.position(n + c + (y / 2) * (w / 2));
                m.put(vRow);
            }
            SharedMemory.unmap(m);
            float subject = mService.portrait(in, w, h, rotation, model, strength, out);
            if (subject <= 0)
                return null;
            ByteBuffer o = out.mapReadOnly();
            int[] row = new int[w];
            Bitmap res = Bitmap.createBitmap(w, h, Bitmap.Config.ARGB_8888);
            for (int y = 0; y < h; y++) {
                for (int x = 0; x < w; x++) {
                    float Y = o.get(y * w + x) & 0xff;
                    int ci = (y / 2) * (w / 2) + x / 2;
                    float U = (o.get(n + ci) & 0xff) - 128, V = (o.get(n + c + ci) & 0xff) - 128;
                    int r = clamp(Y + 1.402f * V), g = clamp(Y - 0.344136f * U - 0.714136f * V),
                            bl = clamp(Y + 1.772f * U);
                    row[x] = 0xff000000 | r << 16 | g << 8 | bl;
                }
                res.setPixels(row, 0, w, 0, y, w, 1);
            }
            SharedMemory.unmap(o);
            return res;
        } catch (ErrnoException e) {
            throw new RemoteException("shared memory: " + e.getMessage());
        }
    }

    private static int clamp(float v) {
        return Math.max(0, Math.min(255, Math.round(v)));
    }

    /** 4x super-resolution (Real-ESRGAN x4plus): minutes for big pictures. */
    public Bitmap upscale(Bitmap src, ProgressListener listener) throws RemoteException {
        int w = src.getWidth(), h = src.getHeight();
        try (SharedMemory rgb = toRgb(src);
                SharedMemory out = SharedMemory.create("cezanne-ai-out", 16 * w * h * 3)) {
            IAiProgress progress = listener == null ? null : new IAiProgress.Stub() {
                @Override
                public void progress(int done, int total) {
                    listener.onProgress(done, total);
                }
            };
            mService.upscale(rgb, w, h, out, progress);
            ByteBuffer b = out.mapReadOnly();
            int[] px = new int[16 * w * h];
            for (int i = 0; i < px.length; i++)
                px[i] = 0xff000000 | (b.get() & 0xff) << 16 | (b.get() & 0xff) << 8 | (b.get() & 0xff);
            SharedMemory.unmap(b);
            return Bitmap.createBitmap(px, 4 * w, 4 * h, Bitmap.Config.ARGB_8888);
        } catch (ErrnoException e) {
            throw new RemoteException("shared memory: " + e.getMessage());
        }
    }

    private interface Job {
        void run(SharedMemory rgb, SharedMemory out) throws RemoteException;
    }

    private Map map(Bitmap src, int n, Job job) throws RemoteException {
        Bitmap s = src.getWidth() == n && src.getHeight() == n ? src
                : Bitmap.createScaledBitmap(src, n, n, true);
        try (SharedMemory rgb = toRgb(s);
                SharedMemory out = SharedMemory.create("cezanne-ai-map", n * n * 4)) {
            job.run(rgb, out);
            ByteBuffer b = out.mapReadOnly();
            FloatBuffer f = b.order(ByteOrder.LITTLE_ENDIAN).asFloatBuffer();
            float[] data = new float[n * n];
            f.get(data);
            SharedMemory.unmap(b);
            return new Map(n, n, data);
        } catch (ErrnoException e) {
            throw new RemoteException("shared memory: " + e.getMessage());
        }
    }

    private static SharedMemory toRgb(Bitmap src) throws ErrnoException {
        Bitmap b = src.getConfig() == Bitmap.Config.ARGB_8888 ? src
                : src.copy(Bitmap.Config.ARGB_8888, false);
        int w = b.getWidth(), h = b.getHeight();
        SharedMemory m = SharedMemory.create("cezanne-ai-in", w * h * 3);
        ByteBuffer out = m.mapReadWrite();
        int[] row = new int[w];
        for (int y = 0; y < h; y++) {
            b.getPixels(row, 0, w, 0, y, w, 1);
            for (int p : row) {
                out.put((byte) (p >> 16));
                out.put((byte) (p >> 8));
                out.put((byte) p);
            }
        }
        SharedMemory.unmap(out);
        return m;
    }
}
