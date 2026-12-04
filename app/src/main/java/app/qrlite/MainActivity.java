package app.qrlite;

import android.Manifest;
import android.app.Activity;
import android.content.ClipData;
import android.content.ClipboardManager;
import android.content.Context;
import android.content.pm.PackageManager;
import android.graphics.Color;
import android.hardware.Camera;
import android.os.Build;
import android.os.Bundle;
import android.util.DisplayMetrics;
import android.view.Gravity;
import android.view.Surface;
import android.view.SurfaceHolder;
import android.view.SurfaceView;
import android.view.View;
import android.widget.Button;
import android.widget.FrameLayout;
import android.widget.LinearLayout;
import android.widget.TextView;

import com.google.zxing.BarcodeFormat;
import com.google.zxing.BinaryBitmap;
import com.google.zxing.DecodeHintType;
import com.google.zxing.MultiFormatReader;
import com.google.zxing.PlanarYUVLuminanceSource;
import com.google.zxing.Result;
import com.google.zxing.common.HybridBinarizer;

import java.util.ArrayList;
import java.util.EnumMap;
import java.util.List;
import java.util.Map;

/**
 * 超軽量 QR/バーコードリーダー。
 * 旧カメラAPI(android.hardware.Camera)でプレビューを出し、フレームをZXingで解析する。
 * 録画(MediaRecorder/CamcorderProfile)を使わないので media_profile.xml に依存しない。
 */
public class MainActivity extends Activity
        implements SurfaceHolder.Callback, Camera.PreviewCallback {

    private static final int REQ_CAMERA = 1;
    private static final long DECODE_INTERVAL_MS = 250;

    private SurfaceView surfaceView;
    private TextView statusView;
    private TextView resultView;
    private Button switchButton;

    private Camera camera;
    private int cameraId = 0;
    private boolean surfaceReady = false;
    private boolean permissionAsked = false;

    private int previewW, previewH;
    private long lastDecode = 0;
    private int frames = 0;
    private int decodeTries = 0;
    private String lastResult = "";

    private final MultiFormatReader reader = new MultiFormatReader();

    @Override
    protected void onCreate(Bundle savedInstanceState) {
        super.onCreate(savedInstanceState);
        buildUi();

        Map<DecodeHintType, Object> hints = new EnumMap<>(DecodeHintType.class);
        List<BarcodeFormat> formats = new ArrayList<>();
        formats.add(BarcodeFormat.QR_CODE);
        formats.add(BarcodeFormat.EAN_13);
        formats.add(BarcodeFormat.EAN_8);
        formats.add(BarcodeFormat.UPC_A);
        formats.add(BarcodeFormat.UPC_E);
        formats.add(BarcodeFormat.CODE_128);
        formats.add(BarcodeFormat.CODE_39);
        formats.add(BarcodeFormat.ITF);
        formats.add(BarcodeFormat.CODABAR);
        formats.add(BarcodeFormat.DATA_MATRIX);
        hints.put(DecodeHintType.POSSIBLE_FORMATS, formats);
        hints.put(DecodeHintType.TRY_HARDER, Boolean.TRUE);
        reader.setHints(hints);
    }

    private void buildUi() {
        LinearLayout root = new LinearLayout(this);
        root.setOrientation(LinearLayout.VERTICAL);
        root.setBackgroundColor(Color.BLACK);

        FrameLayout previewFrame = new FrameLayout(this);
        surfaceView = new SurfaceView(this);
        surfaceView.getHolder().addCallback(this);
        previewFrame.addView(surfaceView, new FrameLayout.LayoutParams(
                FrameLayout.LayoutParams.MATCH_PARENT, FrameLayout.LayoutParams.MATCH_PARENT));
        root.addView(previewFrame, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, 0, 1f));

        statusView = new TextView(this);
        statusView.setTextColor(Color.LTGRAY);
        statusView.setTextSize(12);
        statusView.setPadding(16, 8, 16, 0);
        root.addView(statusView);

        resultView = new TextView(this);
        resultView.setTextColor(Color.WHITE);
        resultView.setTextSize(18);
        resultView.setPadding(16, 8, 16, 8);
        resultView.setMinLines(2);
        resultView.setText("QRコード/バーコードを映してください");
        root.addView(resultView);

        LinearLayout buttons = new LinearLayout(this);
        buttons.setOrientation(LinearLayout.HORIZONTAL);
        buttons.setGravity(Gravity.CENTER);

        switchButton = new Button(this);
        switchButton.setText("前/背面");
        switchButton.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                switchCamera();
            }
        });
        buttons.addView(switchButton, new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        Button copy = new Button(this);
        copy.setText("コピー");
        copy.setOnClickListener(new View.OnClickListener() {
            @Override
            public void onClick(View v) {
                copyResult();
            }
        });
        buttons.addView(copy, new LinearLayout.LayoutParams(0,
                LinearLayout.LayoutParams.WRAP_CONTENT, 1f));

        root.addView(buttons, new LinearLayout.LayoutParams(
                LinearLayout.LayoutParams.MATCH_PARENT, LinearLayout.LayoutParams.WRAP_CONTENT));

        setContentView(root);
    }

    // ---- ライフサイクル ----

    @Override
    protected void onResume() {
        super.onResume();
        if (Build.VERSION.SDK_INT >= 23
                && checkSelfPermission(Manifest.permission.CAMERA)
                != PackageManager.PERMISSION_GRANTED) {
            if (!permissionAsked) {
                permissionAsked = true;
                requestPermissions(new String[]{Manifest.permission.CAMERA}, REQ_CAMERA);
            }
            return;
        }
        startCamera();
    }

    @Override
    protected void onPause() {
        stopCamera();
        super.onPause();
    }

    @Override
    public void onRequestPermissionsResult(int requestCode, String[] permissions,
                                           int[] grantResults) {
        if (requestCode == REQ_CAMERA && grantResults.length > 0
                && grantResults[0] == PackageManager.PERMISSION_GRANTED) {
            startCamera();
        } else {
            statusView.setText("カメラの権限がありません");
        }
    }

    // ---- Surface ----

    @Override
    public void surfaceCreated(SurfaceHolder holder) {
        surfaceReady = true;
        startCamera();
    }

    @Override
    public void surfaceChanged(SurfaceHolder holder, int format, int width, int height) {
    }

    @Override
    public void surfaceDestroyed(SurfaceHolder holder) {
        surfaceReady = false;
        stopCamera();
    }

    // ---- カメラ ----

    private void startCamera() {
        if (camera != null || !surfaceReady) return;
        if (Camera.getNumberOfCameras() <= 0) {
            statusView.setText("カメラが見つかりません");
            return;
        }
        if (cameraId >= Camera.getNumberOfCameras()) cameraId = 0;
        switchButton.setVisibility(Camera.getNumberOfCameras() > 1 ? View.VISIBLE : View.GONE);

        try {
            camera = Camera.open(cameraId);
            Camera.Parameters p = camera.getParameters();

            // 640x480以下で最大のプレビューサイズを選ぶ(軽量・LEGACY端末向け)
            Camera.Size best = null;
            for (Camera.Size s : p.getSupportedPreviewSizes()) {
                if (s.width > 640 || s.height > 480) continue;
                if (best == null || s.width * s.height > best.width * best.height) best = s;
            }
            if (best == null) best = p.getPreviewSize();
            previewW = best.width;
            previewH = best.height;
            p.setPreviewSize(previewW, previewH);

            // オートフォーカスが無い端末が多いので、使えるものだけ設定
            List<String> modes = p.getSupportedFocusModes();
            if (modes != null) {
                if (modes.contains(Camera.Parameters.FOCUS_MODE_CONTINUOUS_PICTURE)) {
                    p.setFocusMode(Camera.Parameters.FOCUS_MODE_CONTINUOUS_PICTURE);
                } else if (modes.contains(Camera.Parameters.FOCUS_MODE_AUTO)) {
                    p.setFocusMode(Camera.Parameters.FOCUS_MODE_AUTO);
                }
            }
            camera.setParameters(p);

            int rotation = computeDisplayOrientation();
            camera.setDisplayOrientation(rotation);
            applyPreviewAspect(rotation);

            camera.setPreviewDisplay(surfaceView.getHolder());
            camera.setPreviewCallback(this);
            camera.startPreview();
            frames = 0;
            decodeTries = 0;
            statusView.setText("カメラ" + cameraId + " " + previewW + "x" + previewH);
        } catch (Exception e) {
            statusView.setText("カメラを開けません: " + e.getMessage());
            stopCamera();
        }
    }

    private void stopCamera() {
        if (camera != null) {
            try {
                camera.setPreviewCallback(null);
                camera.stopPreview();
            } catch (Exception ignored) {
            }
            try {
                camera.release();
            } catch (Exception ignored) {
            }
            camera = null;
        }
    }

    private void switchCamera() {
        int n = Camera.getNumberOfCameras();
        if (n < 2) return;
        stopCamera();
        cameraId = (cameraId + 1) % n;
        startCamera();
    }

    private int computeDisplayOrientation() {
        Camera.CameraInfo info = new Camera.CameraInfo();
        Camera.getCameraInfo(cameraId, info);
        int degrees = 0;
        switch (getWindowManager().getDefaultDisplay().getRotation()) {
            case Surface.ROTATION_90: degrees = 90; break;
            case Surface.ROTATION_180: degrees = 180; break;
            case Surface.ROTATION_270: degrees = 270; break;
            default: degrees = 0;
        }
        if (info.facing == Camera.CameraInfo.CAMERA_FACING_FRONT) {
            int r = (info.orientation + degrees) % 360;
            return (360 - r) % 360;
        }
        return (info.orientation - degrees + 360) % 360;
    }

    /** プレビューが引き伸ばされないよう、SurfaceViewの縦横比を合わせる。 */
    private void applyPreviewAspect(int displayRotation) {
        DisplayMetrics dm = getResources().getDisplayMetrics();
        int viewW = dm.widthPixels;
        int viewH;
        if (displayRotation == 90 || displayRotation == 270) {
            viewH = viewW * previewW / previewH;
        } else {
            viewH = viewW * previewH / previewW;
        }
        FrameLayout.LayoutParams lp = new FrameLayout.LayoutParams(viewW, viewH);
        lp.gravity = Gravity.TOP | Gravity.CENTER_HORIZONTAL;
        surfaceView.setLayoutParams(lp);
    }

    // ---- 解析 ----

    @Override
    public void onPreviewFrame(byte[] data, Camera cam) {
        frames++;
        long now = System.currentTimeMillis();
        if (now - lastDecode < DECODE_INTERVAL_MS) return;
        lastDecode = now;
        decodeTries++;

        if (frames % 8 == 0) {
            statusView.setText("カメラ" + cameraId + " " + previewW + "x" + previewH
                    + "  フレーム:" + frames + " 解析:" + decodeTries);
        }

        try {
            PlanarYUVLuminanceSource source = new PlanarYUVLuminanceSource(
                    data, previewW, previewH, 0, 0, previewW, previewH, false);
            BinaryBitmap bitmap = new BinaryBitmap(new HybridBinarizer(source));
            Result r = reader.decodeWithState(bitmap);
            String text = r.getText();
            if (text != null && !text.equals(lastResult)) {
                lastResult = text;
                resultView.setText(r.getBarcodeFormat() + "\n" + text);
            }
        } catch (Exception ignored) {
            // 見つからない/読めないフレームは無視
        } finally {
            reader.reset();
        }
    }

    private void copyResult() {
        if (lastResult.length() == 0) return;
        ClipboardManager cm = (ClipboardManager) getSystemService(Context.CLIPBOARD_SERVICE);
        if (cm != null) {
            cm.setPrimaryClip(ClipData.newPlainText("qr", lastResult));
            statusView.setText("コピーしました");
        }
    }
}
