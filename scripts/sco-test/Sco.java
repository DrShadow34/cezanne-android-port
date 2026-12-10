import android.content.AttributionSource;
import android.content.Context;
import android.content.ContextWrapper;
import android.media.AudioManager;
import android.os.Looper;
import java.lang.reflect.Constructor;
import java.lang.reflect.Field;

/** adb shell tool: opens the Bluetooth SCO link (a "virtual call") for N seconds. */
public class Sco {
    static class Shell extends ContextWrapper {
        Shell(Context base) { super(base); }
        @Override public String getPackageName() { return "com.android.shell"; }
        @Override public String getOpPackageName() { return "com.android.shell"; }
        @Override public AttributionSource getAttributionSource() {
            return new AttributionSource.Builder(android.os.Process.myUid())
                    .setPackageName("com.android.shell").build();
        }
        @Override public Context getApplicationContext() { return this; }
        @Override public Object getSystemService(String name) {
            Object s = super.getSystemService(name);
            return s;
        }
    }

    public static void main(String[] args) throws Exception {
        int secs = args.length > 0 ? Integer.parseInt(args[0]) : 10;
        Looper.prepareMainLooper();
        Class<?> atc = Class.forName("android.app.ActivityThread");
        Constructor<?> c = atc.getDeclaredConstructor();
        c.setAccessible(true);
        Object at = c.newInstance();
        Field cur = atc.getDeclaredField("sCurrentActivityThread");
        cur.setAccessible(true);
        cur.set(null, at);
        Context sys = (Context) atc.getDeclaredMethod("getSystemContext").invoke(at);
        Context ctx = new Shell(sys);
        AudioManager am = AudioManager.class.getConstructor(Context.class).newInstance(ctx);
        System.out.println("mode " + am.getMode() + ", sco available off call "
                + am.isBluetoothScoAvailableOffCall());
        am.setMode(AudioManager.MODE_IN_COMMUNICATION);
        android.media.AudioDeviceInfo sco = null;
        for (android.media.AudioDeviceInfo d : am.getAvailableCommunicationDevices()) {
            System.out.println("communication device type " + d.getType());
            if (d.getType() == android.media.AudioDeviceInfo.TYPE_BLUETOOTH_SCO) sco = d;
        }
        if (sco == null) { System.out.println("no SCO device"); return; }
        System.out.println("setCommunicationDevice " + am.setCommunicationDevice(sco));
        final int rate = 16000;
        android.media.AudioAttributes attr = new android.media.AudioAttributes.Builder()
                .setUsage(android.media.AudioAttributes.USAGE_VOICE_COMMUNICATION)
                .setContentType(android.media.AudioAttributes.CONTENT_TYPE_SPEECH).build();
        android.media.AudioFormat of = new android.media.AudioFormat.Builder().setSampleRate(rate)
                .setEncoding(android.media.AudioFormat.ENCODING_PCM_16BIT)
                .setChannelMask(android.media.AudioFormat.CHANNEL_OUT_MONO).build();
        final android.media.AudioTrack track = new android.media.AudioTrack.Builder()
                .setAudioAttributes(attr).setAudioFormat(of).setBufferSizeInBytes(rate)
                .setTransferMode(android.media.AudioTrack.MODE_STREAM).build();
        track.play();
        final boolean[] run = {true};
        Thread player = new Thread(() -> {
            short[] buf = new short[rate / 10];
            long n = 0;
            while (run[0]) {
                // 440 Hz in bursts of half a second
                for (int i = 0; i < buf.length; i++, n++) {
                    boolean on = (n / (rate / 2)) % 2 == 0;
                    buf[i] = on ? (short) (8000 * Math.sin(2 * Math.PI * 440 * n / rate)) : 0;
                }
                track.write(buf, 0, buf.length);
            }
        });
        player.start();
        android.media.AudioRecord rec = null;
        try {
            rec = new android.media.AudioRecord.Builder()
                    .setAudioSource(android.media.MediaRecorder.AudioSource.VOICE_COMMUNICATION)
                    .setAudioFormat(new android.media.AudioFormat.Builder().setSampleRate(rate)
                            .setEncoding(android.media.AudioFormat.ENCODING_PCM_16BIT)
                            .setChannelMask(android.media.AudioFormat.CHANNEL_IN_MONO).build())
                    .setBufferSizeInBytes(rate * 2).build();
            rec.startRecording();
        } catch (Throwable t) {
            System.out.println("record: " + t);
        }
        short[] in = new short[rate];
        for (int i = 0; i < secs; i++) {
            double rms = -1;
            if (rec != null) {
                int got = rec.read(in, 0, in.length);
                double sum = 0;
                for (int k = 0; k < got; k++) sum += (double) in[k] * in[k];
                rms = got > 0 ? Math.sqrt(sum / got) : -1;
                android.media.AudioDeviceInfo rd = rec.getRoutedDevice();
                System.out.println("mic rms " + (int) rms + " from device type "
                        + (rd == null ? -1 : rd.getType()) + ", sco on " + am.isBluetoothScoOn()
                        + ", out type " + (track.getRoutedDevice() == null ? -1
                                : track.getRoutedDevice().getType()));
            } else {
                Thread.sleep(1000);
                System.out.println("sco on " + am.isBluetoothScoOn());
            }
        }
        run[0] = false;
        player.join();
        track.release();
        if (rec != null) rec.release();
        am.clearCommunicationDevice();
        am.stopBluetoothSco();
        am.setMode(AudioManager.MODE_NORMAL);
        System.out.println("done");
    }
}
