package org.flatpakcompat.media;

import android.Manifest;
import android.app.Activity;
import android.content.Intent;
import android.content.pm.PackageManager;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.text.InputType;
import android.widget.Button;
import android.widget.CheckBox;
import android.widget.LinearLayout;
import android.widget.TextView;
import java.security.SecureRandom;
import java.util.Locale;

public final class MediaActivity extends Activity {
    private final Handler statusHandler = new Handler(Looper.getMainLooper());
    private CheckBox microphone;
    private CheckBox camera;
    private TextView status;
    private String token;
    private String statusMessage;

    @Override
    public void onCreate(Bundle state) {
        super.onCreate(state);
        byte[] random = new byte[16];
        new SecureRandom().nextBytes(random);
        StringBuilder code = new StringBuilder();
        for (byte value : random) code.append(String.format(Locale.ROOT, "%02x", value & 255));
        token = code.toString();

        LinearLayout view = new LinearLayout(this);
        view.setOrientation(LinearLayout.VERTICAL);
        int padding = Math.round(24 * getResources().getDisplayMetrics().density);
        view.setPadding(padding, padding, padding, padding);
        TextView title = new TextView(this);
        title.setText("Flatpak Media Bridge");
        title.setTextSize(25);
        view.addView(title);
        microphone = new CheckBox(this);
        microphone.setText("Microphone");
        camera = new CheckBox(this);
        camera.setText("Camera");
        view.addView(microphone);
        view.addView(camera);
        Button start = new Button(this);
        start.setText("Start bridge");
        start.setOnClickListener(ignored -> requestCapture());
        view.addView(start);
        Button stop = new Button(this);
        stop.setText("Stop bridge");
        stop.setOnClickListener(ignored -> stopService(new Intent(this, MediaService.class)));
        view.addView(stop);
        status = new TextView(this);
        status.setTextIsSelectable(true);
        status.setInputType(InputType.TYPE_NULL);
        view.addView(status);
        setContentView(view);
    }

    private void requestCapture() {
        if (microphone.isChecked() && checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[] {Manifest.permission.RECORD_AUDIO}, 1);
        } else if (camera.isChecked() && checkSelfPermission(Manifest.permission.CAMERA)
                != PackageManager.PERMISSION_GRANTED) {
            requestPermissions(new String[] {Manifest.permission.CAMERA}, 2);
        } else {
            startBridge();
        }
    }

    private void startBridge() {
        boolean mic = microphone.isChecked() && checkSelfPermission(Manifest.permission.RECORD_AUDIO)
                == PackageManager.PERMISSION_GRANTED;
        boolean cam = camera.isChecked() && checkSelfPermission(Manifest.permission.CAMERA)
                == PackageManager.PERMISSION_GRANTED;
        if (!mic && !cam) {
            statusMessage = "Enable at least one Android capture permission.";
            return;
        }
        statusMessage = null;
        Intent service = new Intent(this, MediaService.class);
        service.putExtra("microphone", mic).putExtra("camera", cam).putExtra("token", token);
        startForegroundService(service);
    }

    @Override
    public void onRequestPermissionsResult(int request, String[] permissions, int[] results) {
        super.onRequestPermissionsResult(request, permissions, results);
        boolean denied = results.length == 0 || results[0] != PackageManager.PERMISSION_GRANTED;
        if (request == 1 && denied) microphone.setChecked(false);
        if (request == 2 && denied) camera.setChecked(false);
        if (request == 1 || request == 2) requestCapture();
    }

    private final Runnable showStatus = new Runnable() {
        @Override
        public void run() {
            String endpoint = MediaService.endpoint;
            String failure = statusMessage == null ? MediaService.failure : statusMessage;
            status.setText(endpoint == null ? (failure == null ? "Bridge is stopped." : failure)
                    : "Linux desktop pairing code\n" + endpoint);
            statusHandler.postDelayed(this, 500);
        }
    };

    @Override protected void onResume() {
        super.onResume();
        statusHandler.post(showStatus);
    }

    @Override protected void onPause() {
        statusHandler.removeCallbacks(showStatus);
        super.onPause();
    }
}
