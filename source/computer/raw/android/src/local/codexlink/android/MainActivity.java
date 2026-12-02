package local.codexlink.android;

import android.app.Activity;
import android.app.PendingIntent;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.net.Uri;
import android.os.Build;
import android.os.Bundle;
import android.os.Handler;
import android.os.Looper;
import android.provider.Settings;
import android.widget.Button;
import android.widget.LinearLayout;
import android.widget.ScrollView;
import android.widget.TextView;

public final class MainActivity extends Activity {
    private static final String USB_PERMISSION = "local.codexlink.android.USB_PERMISSION";
    private final Handler handler = new Handler(Looper.getMainLooper());
    private TextView status;
    private Button connect;
    private UsbDevice pending;
    private String notice = "";

    private final BroadcastReceiver permission = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            UsbDevice device = pending;
            pending = null;
            if (device == null) return;
            if (!getSystemService(UsbManager.class).hasPermission(device)) {
                notice = "需要在手机上允许 Codex Link 访问这台 USB 设备。";
            } else {
                start(device);
            }
            refresh();
        }
    };

    private final Runnable ticker = new Runnable() {
        @Override public void run() {
            refresh();
            handler.postDelayed(this, 400);
        }
    };

    @Override public void onCreate(Bundle state) {
        super.onCreate(state);
        LinearLayout content = new LinearLayout(this);
        content.setOrientation(LinearLayout.VERTICAL);
        int pad = Math.round(20 * getResources().getDisplayMetrics().density);
        content.setPadding(pad, pad, pad, pad);
        TextView title = new TextView(this);
        title.setText("Codex Link · USB 控制");
        title.setTextSize(25);
        content.addView(title);
        TextView guide = new TextView(this);
        guide.setText("\n在管理页选择「Android 手机 → 无障碍」。在手机的无障碍设置中找到 Codex Link 并开启，再回到这里点击「允许控制」。\n\n如果系统提示受限设置，请在应用信息右上角选择「允许受限设置」，再开启无障碍。\n");
        content.addView(guide);
        button(content, "打开无障碍设置", () -> startActivity(new Intent(Settings.ACTION_ACCESSIBILITY_SETTINGS)));
        if (Build.VERSION.SDK_INT >= 33) {
            button(content, "打开应用信息", () -> startActivity(new Intent(Settings.ACTION_APPLICATION_DETAILS_SETTINGS,
                    Uri.fromParts("package", getPackageName(), null))));
        }
        connect = button(content, "允许控制", this::authorize);
        button(content, "停止控制", () -> {
            notice = "已停止控制。";
            if (ControlService.instance != null) ControlService.instance.stopControl();
            refresh();
        });
        status = new TextView(this);
        status.setTextSize(18);
        status.setAccessibilityLiveRegion(TextView.ACCESSIBILITY_LIVE_REGION_POLITE);
        content.addView(status);
        ScrollView scroll = new ScrollView(this);
        scroll.addView(content);
        setContentView(scroll);
        IntentFilter filter = new IntentFilter(USB_PERMISSION);
        if (Build.VERSION.SDK_INT >= 33) registerReceiver(permission, filter, Context.RECEIVER_NOT_EXPORTED);
        else registerReceiver(permission, filter);
    }

    private Button button(LinearLayout layout, String label, Runnable action) {
        Button button = new Button(this);
        button.setText(label);
        button.setOnClickListener(view -> action.run());
        layout.addView(button);
        return button;
    }

    private void authorize() {
        UsbManager manager = getSystemService(UsbManager.class);
        UsbDevice device = null;
        for (UsbDevice candidate : manager.getDeviceList().values()) {
            if (!UsbLink.matches(candidate)) continue;
            if (device != null) {
                notice = "请只连接一台 Codex Link。";
                return;
            }
            device = candidate;
        }
        if (device == null) {
            notice = "未找到 Codex Link。请检查手机端 OTG 数据线并在管理页开始配对。";
        } else if (manager.hasPermission(device)) {
            start(device);
        } else {
            pending = device;
            Intent intent = new Intent(USB_PERMISSION).setPackage(getPackageName());
            int flags = PendingIntent.FLAG_ONE_SHOT;
            if (Build.VERSION.SDK_INT >= 31) flags |= PendingIntent.FLAG_MUTABLE;
            manager.requestPermission(device, PendingIntent.getBroadcast(this, 0, intent, flags));
        }
    }

    private void start(UsbDevice device) {
        ControlService service = ControlService.instance;
        if (service == null) {
            notice = "请先开启 Codex Link 无障碍服务。";
            return;
        }
        notice = "";
        service.startControl(device);
    }

    private void refresh() {
        ControlService service = ControlService.instance;
        connect.setEnabled(service != null && !service.running() && pending == null);
        String message = service == null ? "等待开启无障碍服务" : (notice.isEmpty() ? service.message : notice);
        if (!message.contentEquals(status.getText())) status.setText(message);
    }

    @Override protected void onResume() {
        super.onResume();
        handler.post(ticker);
    }

    @Override protected void onPause() {
        handler.removeCallbacks(ticker);
        super.onPause();
    }

    @Override protected void onDestroy() {
        unregisterReceiver(permission);
        super.onDestroy();
    }
}
