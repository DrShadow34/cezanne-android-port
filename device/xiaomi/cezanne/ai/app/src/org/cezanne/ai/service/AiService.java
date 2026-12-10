package org.cezanne.ai.service;

import android.app.Service;
import android.content.Intent;
import android.os.IBinder;
import android.os.ParcelFileDescriptor;
import android.os.RemoteException;
import android.os.ServiceManager;
import android.os.ServiceSpecificException;
import android.os.SharedMemory;
import android.util.Log;

import org.cezanne.ai.IAiProgress;
import org.cezanne.ai.IAiService;

import java.io.IOException;

import vendor.cezanne.ai.IAi;
import vendor.cezanne.ai.IProgress;
import vendor.cezanne.ai.Picture;
import vendor.cezanne.ai.PortraitResult;
import vendor.cezanne.ai.Yuv420;

/** org.cezanne.ai.IAiService on top of the vendor service vendor.cezanne.ai. */
public class AiService extends Service {
    private static final String TAG = "CezanneAi";
    private static final String VENDOR = IAi.DESCRIPTOR + "/default";

    private IAi mVendor;

    private synchronized IAi vendor() {
        if (mVendor == null || !mVendor.asBinder().isBinderAlive()) {
            IBinder b = ServiceManager.waitForDeclaredService(VENDOR);
            mVendor = b == null ? null : IAi.Stub.asInterface(b);
        }
        if (mVendor == null)
            throw new ServiceSpecificException(IAiService.ERROR_UNAVAILABLE, "no " + VENDOR);
        return mVendor;
    }

    private static ParcelFileDescriptor pfd(SharedMemory m) {
        try {
            return ParcelFileDescriptor.dup(m.getFileDescriptor());
        } catch (IOException e) {
            throw new ServiceSpecificException(IAiService.ERROR_BAD_INPUT, e.getMessage());
        }
    }

    private static Picture picture(SharedMemory m, int width, int height) {
        if (m == null || width <= 0 || height <= 0 || m.getSize() < (long) width * height * 3)
            throw new ServiceSpecificException(IAiService.ERROR_BAD_INPUT, "bad picture");
        Picture p = new Picture();
        p.memory = pfd(m);
        p.width = width;
        p.height = height;
        return p;
    }

    private static void need(SharedMemory m, long bytes) {
        if (m == null || m.getSize() < bytes)
            throw new ServiceSpecificException(IAiService.ERROR_BAD_INPUT, "output too small");
    }

    private final IAiService.Stub mBinder = new IAiService.Stub() {
        @Override
        public int getVersion() {
            return VERSION;
        }

        @Override
        public void segment(SharedMemory rgb, int width, int height, int model, SharedMemory mask)
                throws RemoteException {
            need(mask, (long) SEGMENT_SIZE * SEGMENT_SIZE * 4);
            long t = System.nanoTime();
            vendor().segment(picture(rgb, width, height),
                    model == MODEL_PEOPLE ? vendor.cezanne.ai.SegmentModel.PEOPLE
                                          : vendor.cezanne.ai.SegmentModel.OBJECTS,
                    pfd(mask));
            Log.d(TAG, "segment " + width + "x" + height + " uid " + getCallingUid() + " in "
                    + (System.nanoTime() - t) / 1000000 + " ms");
        }

        @Override
        public void depth(SharedMemory rgb, int width, int height, SharedMemory depth)
                throws RemoteException {
            need(depth, (long) DEPTH_SIZE * DEPTH_SIZE * 4);
            long t = System.nanoTime();
            vendor().depth(picture(rgb, width, height), pfd(depth));
            Log.d(TAG, "depth " + width + "x" + height + " uid " + getCallingUid() + " in "
                    + (System.nanoTime() - t) / 1000000 + " ms");
        }

        @Override
        public float portrait(SharedMemory i420, int width, int height, int rotation, int model,
                float strength, SharedMemory result) throws RemoteException {
            long bytes = (long) width * height + 2L * (width / 2) * (height / 2);
            if (i420 == null || width <= 0 || height <= 0 || (width & 1) != 0 || (height & 1) != 0
                    || i420.getSize() < bytes)
                throw new ServiceSpecificException(ERROR_BAD_INPUT, "bad I420 picture");
            need(result, bytes);
            Yuv420 in = new Yuv420();
            in.memory = pfd(i420);
            in.width = width;
            in.height = height;
            long t = System.nanoTime();
            PortraitResult r = vendor().portrait(in, pfd(result), rotation,
                    model == MODEL_OBJECTS ? vendor.cezanne.ai.SegmentModel.OBJECTS
                                           : vendor.cezanne.ai.SegmentModel.PEOPLE,
                    strength);
            Log.d(TAG, "portrait " + width + "x" + height + " uid " + getCallingUid() + ": subject "
                    + r.subject + (r.depth ? ", depth" : "") + " in "
                    + (System.nanoTime() - t) / 1000000 + " ms");
            return r.subject;
        }

        @Override
        public int night(SharedMemory burst, int frames, int width, int height,
                SharedMemory result) throws RemoteException {
            long bytes = (long) width * height + 2L * (width / 2) * (height / 2);
            if (burst == null || frames < 2 || frames > 8 || width <= 0 || height <= 0
                    || (width & 1) != 0 || (height & 1) != 0 || burst.getSize() < bytes * frames)
                throw new ServiceSpecificException(ERROR_BAD_INPUT, "bad burst");
            need(result, bytes);
            Yuv420 in = new Yuv420();
            in.memory = pfd(burst);
            in.width = width;
            in.height = height;
            long t = System.nanoTime();
            int ref = vendor().night(in, frames, pfd(result));
            Log.d(TAG, "night " + frames + " x " + width + "x" + height + " uid "
                    + getCallingUid() + ": reference " + ref + " in "
                    + (System.nanoTime() - t) / 1000000 + " ms");
            return ref;
        }

        @Override
        public int hdr(SharedMemory burst, int frames, float[] exposures, int width, int height,
                SharedMemory result) throws RemoteException {
            long bytes = (long) width * height + 2L * (width / 2) * (height / 2);
            if (burst == null || frames < 2 || frames > 5 || width <= 0 || height <= 0
                    || (width & 1) != 0 || (height & 1) != 0 || burst.getSize() < bytes * frames
                    || exposures == null || exposures.length != frames)
                throw new ServiceSpecificException(ERROR_BAD_INPUT, "bad bracket");
            for (float e : exposures) {
                if (!(e > 0)) throw new ServiceSpecificException(ERROR_BAD_INPUT, "bad exposure");
            }
            need(result, bytes);
            Yuv420 in = new Yuv420();
            in.memory = pfd(burst);
            in.width = width;
            in.height = height;
            long t = System.nanoTime();
            int ref = vendor().hdr(in, frames, exposures, pfd(result));
            Log.d(TAG, "hdr " + frames + " x " + width + "x" + height + " uid "
                    + getCallingUid() + ": reference " + ref + " in "
                    + (System.nanoTime() - t) / 1000000 + " ms");
            return ref;
        }

        @Override
        public void upscale(SharedMemory rgb, int width, int height, SharedMemory out,
                IAiProgress progress) throws RemoteException {
            need(out, 16L * width * height * 3);
            IProgress p = progress == null ? null : new IProgress.Stub() {
                @Override
                public void progress(int done, int total) {
                    try {
                        progress.progress(done, total);
                    } catch (RemoteException e) {
                        // the client went away: the job finishes anyway
                    }
                }

                @Override
                public int getInterfaceVersion() {
                    return IProgress.VERSION;
                }

                @Override
                public String getInterfaceHash() {
                    return IProgress.HASH;
                }
            };
            vendor().upscale(picture(rgb, width, height), pfd(out), p);
        }
    };

    @Override
    public IBinder onBind(Intent intent) {
        return mBinder;
    }
}
