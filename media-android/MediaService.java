package org.flatpakcompat.media;

import android.app.Notification;
import android.app.NotificationChannel;
import android.app.NotificationManager;
import android.app.PendingIntent;
import android.app.Service;
import android.content.Intent;
import android.content.pm.ServiceInfo;
import android.graphics.ImageFormat;
import android.hardware.camera2.CameraCaptureSession;
import android.hardware.camera2.CameraCharacteristics;
import android.hardware.camera2.CameraDevice;
import android.hardware.camera2.CameraManager;
import android.hardware.camera2.CaptureRequest;
import android.hardware.camera2.params.StreamConfigurationMap;
import android.media.AudioFormat;
import android.media.AudioRecord;
import android.media.Image;
import android.media.ImageReader;
import android.media.MediaRecorder;
import android.os.Build;
import android.os.Handler;
import android.os.HandlerThread;
import android.os.IBinder;
import android.os.PowerManager;
import android.os.SystemClock;
import android.util.Size;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.net.InetAddress;
import java.net.InetSocketAddress;
import java.net.ServerSocket;
import java.net.Socket;
import java.nio.ByteBuffer;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.util.Collections;
import java.util.Comparator;
import java.util.Set;
import java.util.concurrent.ArrayBlockingQueue;
import java.util.concurrent.ConcurrentHashMap;
import java.util.concurrent.CountDownLatch;
import java.util.concurrent.TimeUnit;
import java.util.concurrent.atomic.AtomicBoolean;
import java.util.concurrent.atomic.AtomicReference;

public final class MediaService extends Service {
    static volatile String endpoint;
    static volatile String failure;
    private static final int SAMPLE_RATE = 48000;
    private final Set<Socket> clients = ConcurrentHashMap.newKeySet();
    private final AtomicBoolean micBusy = new AtomicBoolean();
    private final AtomicBoolean cameraBusy = new AtomicBoolean();
    private volatile ServerSocket listener;
    private volatile boolean running;
    private boolean microphone;
    private boolean camera;
    private String token;

    @Override public IBinder onBind(Intent ignored) {
        return null;
    }

    @Override
    public int onStartCommand(Intent intent, int flags, int id) {
        if (intent == null || "stop".equals(intent.getAction())) {
            stopSelf();
            return START_NOT_STICKY;
        }
        if (running) return START_NOT_STICKY;
        failure = null;
        microphone = intent.getBooleanExtra("microphone", false);
        camera = intent.getBooleanExtra("camera", false);
        token = intent.getStringExtra("token");
        if (!(microphone || camera) || token == null || !token.matches("[0-9a-f]{32}")) {
            stopSelf();
            return START_NOT_STICKY;
        }
        NotificationManager manager = getSystemService(NotificationManager.class);
        manager.createNotificationChannel(new NotificationChannel("media", "Media bridge",
                NotificationManager.IMPORTANCE_LOW));
        PendingIntent stop = PendingIntent.getService(this, 0, new Intent(this, MediaService.class)
                .setAction("stop"), PendingIntent.FLAG_IMMUTABLE);
        Notification notice = new Notification.Builder(this, "media")
                .setSmallIcon(android.R.drawable.ic_btn_speak_now)
                .setContentTitle("Flatpak Media Bridge")
                .setContentText("Android media is available to the paired Linux session")
                .addAction(new Notification.Action.Builder(null, "Stop", stop).build())
                .setOngoing(true).build();
        int types = (microphone ? ServiceInfo.FOREGROUND_SERVICE_TYPE_MICROPHONE : 0)
                | (camera ? ServiceInfo.FOREGROUND_SERVICE_TYPE_CAMERA : 0);
        if (Build.VERSION.SDK_INT >= 30) startForeground(1, notice, types);
        else startForeground(1, notice);
        running = true;
        new Thread(this::serve, "Linux media listener").start();
        return START_NOT_STICKY;
    }

    private void serve() {
        try (ServerSocket server = new ServerSocket()) {
            listener = server;
            server.bind(new InetSocketAddress(InetAddress.getByName("127.0.0.1"), 0), 8);
            endpoint = server.getLocalPort() + ":" + token;
            while (running) {
                Socket client = server.accept();
                if (clients.size() >= 8 || !running) client.close();
                else {
                    clients.add(client);
                    new Thread(() -> handle(client), "Linux media client").start();
                }
            }
        } catch (IOException error) {
            if (running) {
                failure = "Could not start the local media connection.";
                android.util.Log.w("FlatpakMedia", "Local media listener failed", error);
                stopSelf();
            }
        } finally {
            endpoint = null;
        }
    }

    private void handle(Socket client) {
        try (Socket connection = client) {
            connection.setSoTimeout(2000);
            InputStream input = connection.getInputStream();
            StringBuilder request = new StringBuilder();
            int value;
            while ((value = input.read()) != -1 && value != '\n' && request.length() < 64)
                request.append((char) value);
            if (value != '\n') return;
            String[] fields = request.toString().split(" ", -1);
            if (fields.length != 2 || !MessageDigest.isEqual(fields[0].getBytes(StandardCharsets.US_ASCII),
                    token.getBytes(StandardCharsets.US_ASCII))) return;
            OutputStream output = connection.getOutputStream();
            if ("status".equals(fields[1])) {
                PowerManager power = getSystemService(PowerManager.class);
                line(output, "OK " + (microphone ? "1" : "0") + " " + (camera ? "1" : "0")
                        + " " + (power.isPowerSaveMode() ? "1" : "0"));
            } else if ("microphone".equals(fields[1]) && microphone && micBusy.compareAndSet(false, true)) {
                try { streamMicrophone(output); }
                finally { micBusy.set(false); }
            } else if ("camera".equals(fields[1]) && camera && cameraBusy.compareAndSet(false, true)) {
                try { streamCamera(output); }
                finally { cameraBusy.set(false); }
            } else {
                line(output, "ERROR device-unavailable-or-busy");
            }
        } catch (Exception unavailable) {
            android.util.Log.d("FlatpakMedia", "Capture connection ended: " + unavailable.getClass().getSimpleName());
        } finally {
            clients.remove(client);
        }
    }

    private static void line(OutputStream output, String text) throws IOException {
        output.write((text + "\n").getBytes(StandardCharsets.US_ASCII));
        output.flush();
    }

    private void streamMicrophone(OutputStream output) throws IOException {
        int minimum = AudioRecord.getMinBufferSize(SAMPLE_RATE, AudioFormat.CHANNEL_IN_MONO,
                AudioFormat.ENCODING_PCM_16BIT);
        AudioRecord recorder = new AudioRecord(MediaRecorder.AudioSource.MIC, SAMPLE_RATE,
                AudioFormat.CHANNEL_IN_MONO, AudioFormat.ENCODING_PCM_16BIT, Math.max(7680, minimum));
        boolean started = false;
        try {
            if (recorder.getState() != AudioRecord.STATE_INITIALIZED) throw new IOException("microphone unavailable");
            recorder.startRecording();
            started = true;
            line(output, "OK 48000 1");
            byte[] block = new byte[1920];
            while (running) {
                int size = recorder.read(block, 0, block.length);
                if (size < 0) throw new IOException("microphone disconnected");
                if (size > 0) output.write(block, 0, size);
            }
        } finally {
            if (started) recorder.stop();
            recorder.release();
        }
    }

    private void streamCamera(OutputStream output) throws Exception {
        CameraManager manager = getSystemService(CameraManager.class);
        String id = null;
        for (String candidate : manager.getCameraIdList()) {
            if (id == null) id = candidate;
            Integer facing = manager.getCameraCharacteristics(candidate).get(CameraCharacteristics.LENS_FACING);
            if (facing != null && facing == CameraCharacteristics.LENS_FACING_BACK) {
                id = candidate;
                break;
            }
        }
        if (id == null) throw new IOException("no camera");
        StreamConfigurationMap formats = manager.getCameraCharacteristics(id)
                .get(CameraCharacteristics.SCALER_STREAM_CONFIGURATION_MAP);
        Size[] sizes = formats == null ? null : formats.getOutputSizes(ImageFormat.YUV_420_888);
        if (sizes == null) throw new IOException("no YUV camera output");
        Size chosen = java.util.Arrays.stream(sizes).filter(size -> size.getWidth() <= 640 && size.getHeight() <= 480)
                .max(Comparator.comparingInt(size -> size.getWidth() * size.getHeight()))
                .orElseThrow(() -> new IOException("no supported camera size"));
        HandlerThread thread = new HandlerThread("Linux camera capture");
        thread.start();
        Handler handler = new Handler(thread.getLooper());
        AtomicReference<CameraDevice> device = new AtomicReference<>();
        AtomicReference<CameraCaptureSession> session = new AtomicReference<>();
        CountDownLatch opened = new CountDownLatch(1);
        CountDownLatch configured = new CountDownLatch(1);
        ArrayBlockingQueue<byte[]> frames = new ArrayBlockingQueue<>(1);
        AtomicBoolean streaming = new AtomicBoolean(true);
        try (ImageReader reader = ImageReader.newInstance(chosen.getWidth(), chosen.getHeight(),
                ImageFormat.YUV_420_888, 3)) {
            reader.setOnImageAvailableListener(new ImageReader.OnImageAvailableListener() {
                long previous;
                @Override public void onImageAvailable(ImageReader source) {
                    if (!streaming.get()) return;
                    try (Image image = source.acquireLatestImage()) {
                        long now = SystemClock.elapsedRealtime();
                        if (image == null || now - previous < 75) return;
                        previous = now;
                        frames.poll();
                        frames.offer(toBgrx(image));
                    } catch (IllegalStateException ignored) {
                        if (streaming.get()) android.util.Log.d("FlatpakMedia", "Camera image unavailable");
                    }
                }
            }, handler);
            manager.openCamera(id, new CameraDevice.StateCallback() {
                @Override public void onOpened(CameraDevice camera) {
                    if (streaming.get()) device.set(camera);
                    else camera.close();
                    opened.countDown();
                }
                @Override public void onDisconnected(CameraDevice camera) {
                    streaming.set(false);
                    camera.close();
                    opened.countDown();
                }
                @Override public void onError(CameraDevice camera, int error) {
                    onDisconnected(camera);
                }
            }, handler);
            if (!opened.await(5, TimeUnit.SECONDS) || device.get() == null) throw new IOException("camera open failed");
            CameraDevice openedDevice = device.get();
            openedDevice.createCaptureSession(Collections.singletonList(reader.getSurface()),
                    new CameraCaptureSession.StateCallback() {
                        @Override public void onConfigured(CameraCaptureSession capture) {
                            if (streaming.get()) session.set(capture);
                            else capture.close();
                            configured.countDown();
                        }
                        @Override public void onConfigureFailed(CameraCaptureSession capture) {
                            capture.close();
                            configured.countDown();
                        }
                    }, handler);
            if (!configured.await(5, TimeUnit.SECONDS) || session.get() == null)
                throw new IOException("camera configuration failed");
            CaptureRequest.Builder request = openedDevice.createCaptureRequest(CameraDevice.TEMPLATE_PREVIEW);
            request.addTarget(reader.getSurface());
            session.get().setRepeatingRequest(request.build(), null, handler);
            line(output, "OK " + chosen.getWidth() + " " + chosen.getHeight());
            while (running && streaming.get()) {
                byte[] frame = frames.poll(3, TimeUnit.SECONDS);
                if (frame == null) throw new IOException("camera did not produce a frame");
                output.write(frame);
            }
        } finally {
            streaming.set(false);
            if (session.get() != null) session.get().close();
            if (device.get() != null) device.get().close();
            thread.quitSafely();
        }
    }

    private static byte[] toBgrx(Image image) {
        int width = image.getWidth(), height = image.getHeight();
        Image.Plane[] planes = image.getPlanes();
        ByteBuffer y = planes[0].getBuffer(), u = planes[1].getBuffer(), v = planes[2].getBuffer();
        int ys = planes[0].getRowStride(), us = planes[1].getRowStride(), vs = planes[2].getRowStride();
        int yp = planes[0].getPixelStride(), up = planes[1].getPixelStride(), vp = planes[2].getPixelStride();
        byte[] frame = new byte[width * height * 4];
        for (int row = 0, offset = 0; row < height; row++) {
            for (int col = 0; col < width; col++) {
                int luma = Math.max(0, (y.get(row * ys + col * yp) & 255) - 16);
                int cb = (u.get(row / 2 * us + col / 2 * up) & 255) - 128;
                int cr = (v.get(row / 2 * vs + col / 2 * vp) & 255) - 128;
                frame[offset++] = channel((298 * luma + 516 * cb + 128) >> 8);
                frame[offset++] = channel((298 * luma - 100 * cb - 208 * cr + 128) >> 8);
                frame[offset++] = channel((298 * luma + 409 * cr + 128) >> 8);
                frame[offset++] = 0;
            }
        }
        return frame;
    }

    private static byte channel(int value) {
        return (byte) Math.max(0, Math.min(255, value));
    }

    @Override public void onDestroy() {
        running = false;
        if (listener != null) {
            try { listener.close(); } catch (IOException ignored) {}
        }
        for (Socket client : clients) {
            try { client.close(); } catch (IOException ignored) {}
        }
        endpoint = null;
        super.onDestroy();
    }
}
