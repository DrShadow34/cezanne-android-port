import android.content.AttributionSource;
import android.content.Context;
import android.content.ContextWrapper;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraConstrainedHighSpeedCaptureSession;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.media.MediaCodec;
import android.media.MediaCodecInfo;
import android.media.MediaFormat;
import android.media.MediaMuxer;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.Looper;
import android.os.Process;
import android.util.Range;
import android.view.Surface;

import java.lang.reflect.Constructor;
import java.lang.reflect.Field;
import java.nio.ByteBuffer;
import java.util.Arrays;
import java.util.List;

/* a constrained high-speed recording through Camera2: HsTest <fps> <w> <h> <seconds> <out.mp4> */
public class HsTest {
    static volatile CameraDevice device;
    static volatile CameraCaptureSession session;
    static volatile String failure;

    public static void main(String[] args) throws Exception {
        final int fps = Integer.parseInt(args[0]);
        final int w = Integer.parseInt(args[1]), h = Integer.parseInt(args[2]);
        final int seconds = Integer.parseInt(args[3]);
        final String out = args[4];
        final String mime = args.length > 5 ? args[5] : "video/avc";

        Looper.prepareMainLooper();
        Class<?> atc = Class.forName("android.app.ActivityThread");
        Constructor<?> c = atc.getDeclaredConstructor();
        c.setAccessible(true);
        Object at = c.newInstance();
        Field f = atc.getDeclaredField("sCurrentActivityThread");
        f.setAccessible(true);
        f.set(null, at);
        Context sys = (Context) atc.getDeclaredMethod("getSystemContext").invoke(at);
        final String pkg = Process.myUid() == 2000 ? "com.android.shell" : "android";
        Context ctx = new ContextWrapper(sys) {
            @Override public String getPackageName() { return pkg; }
            @Override public String getOpPackageName() { return pkg; }
            @Override public AttributionSource getAttributionSource() {
                return new AttributionSource.Builder(Process.myUid()).setPackageName(pkg).build();
            }
            @Override public int getDeviceId() { return 0; }
            @Override public Context getApplicationContext() { return this; }
        };
        Constructor<CameraManager> cmc = CameraManager.class.getDeclaredConstructor(Context.class);
        cmc.setAccessible(true);
        CameraManager cm = cmc.newInstance(ctx);

        MediaFormat fmt = MediaFormat.createVideoFormat(mime, w, h);
        fmt.setInteger(MediaFormat.KEY_COLOR_FORMAT,
                MediaCodecInfo.CodecCapabilities.COLOR_FormatSurface);
        fmt.setInteger(MediaFormat.KEY_BIT_RATE, 40000000);
        fmt.setInteger(MediaFormat.KEY_FRAME_RATE, fps);
        fmt.setInteger(MediaFormat.KEY_I_FRAME_INTERVAL, 1);
        MediaCodec enc = MediaCodec.createEncoderByType(mime);
        enc.configure(fmt, null, null, MediaCodec.CONFIGURE_FLAG_ENCODE);
        final Surface encSurface = enc.createInputSurface();
        enc.start();
        System.out.println("encoder " + enc.getName());

        HandlerThread ht = new HandlerThread("camera");
        ht.start();
        final Handler handler = new Handler(ht.getLooper());
        cm.openCamera("0", new CameraDevice.StateCallback() {
            @Override public void onOpened(CameraDevice d) { device = d; }
            @Override public void onDisconnected(CameraDevice d) { failure = "disconnected"; }
            @Override public void onError(CameraDevice d, int e) { failure = "device error " + e; }
        }, handler);
        for (int i = 0; i < 100 && device == null && failure == null; i++) Thread.sleep(50);
        if (device == null) { System.out.println("open failed: " + failure); System.exit(1); }

        final List<Surface> surfaces = Arrays.asList(encSurface);
        device.createConstrainedHighSpeedCaptureSession(surfaces,
                new CameraCaptureSession.StateCallback() {
                    @Override public void onConfigured(CameraCaptureSession s) { session = s; }
                    @Override public void onConfigureFailed(CameraCaptureSession s) {
                        failure = "configure failed";
                    }
                }, handler);
        for (int i = 0; i < 200 && session == null && failure == null; i++) Thread.sleep(50);
        if (session == null) { System.out.println("session failed: " + failure); System.exit(1); }

        CaptureRequest.Builder b = device.createCaptureRequest(CameraDevice.TEMPLATE_RECORD);
        b.addTarget(encSurface);
        b.set(CaptureRequest.CONTROL_AE_TARGET_FPS_RANGE, new Range<Integer>(fps, fps));
        List<CaptureRequest> burst = ((CameraConstrainedHighSpeedCaptureSession) session)
                .createHighSpeedRequestList(b.build());
        System.out.println("batch of " + burst.size());
        session.setRepeatingBurst(burst, null, handler);

        MediaMuxer mux = new MediaMuxer(out, MediaMuxer.OutputFormat.MUXER_OUTPUT_MPEG_4);
        int track = -1, frames = 0;
        long first = -1, last = 0;
        MediaCodec.BufferInfo info = new MediaCodec.BufferInfo();
        final long end = System.nanoTime() + seconds * 1000000000L;
        int[] perSecond = new int[seconds + 2];
        while (System.nanoTime() < end && failure == null) {
            int i = enc.dequeueOutputBuffer(info, 100000);
            if (i == MediaCodec.INFO_OUTPUT_FORMAT_CHANGED) {
                track = mux.addTrack(enc.getOutputFormat());
                mux.start();
            } else if (i >= 0) {
                ByteBuffer buf = enc.getOutputBuffer(i);
                if (track >= 0 && info.size > 0
                        && (info.flags & MediaCodec.BUFFER_FLAG_CODEC_CONFIG) == 0) {
                    mux.writeSampleData(track, buf, info);
                    if (first < 0) first = info.presentationTimeUs;
                    last = info.presentationTimeUs;
                    int sec = (int) ((last - first) / 1000000);
                    if (sec < perSecond.length) perSecond[sec]++;
                    frames++;
                }
                enc.releaseOutputBuffer(i, false);
            }
        }
        if (failure != null) System.out.println("failure: " + failure);
        System.out.printf("video: %d frames, %.1f fps (pts) -> %s%n", frames,
                frames > 1 ? (frames - 1) / ((last - first) / 1e6) : 0.0, out);
        System.out.println("per second: " + Arrays.toString(perSecond));
        try { session.stopRepeating(); session.close(); } catch (Exception e) { }
        device.close();
        try { enc.stop(); if (track >= 0) mux.stop(); } catch (Exception e) { }
        System.exit(0);
    }
}
