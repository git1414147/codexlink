package local.codexlink.android;

import android.accessibilityservice.AccessibilityService;
import android.accessibilityservice.GestureDescription;
import android.app.KeyguardManager;
import android.content.BroadcastReceiver;
import android.content.Context;
import android.content.Intent;
import android.content.IntentFilter;
import android.graphics.Bitmap;
import android.graphics.Path;
import android.hardware.HardwareBuffer;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbManager;
import android.os.Bundle;
import android.os.PowerManager;
import android.os.SystemClock;
import android.view.Display;
import android.view.accessibility.AccessibilityEvent;
import android.view.accessibility.AccessibilityNodeInfo;
import java.io.ByteArrayOutputStream;
import java.io.IOException;
import java.nio.charset.StandardCharsets;
import java.security.MessageDigest;
import java.security.SecureRandom;
import java.util.Arrays;
import java.util.Locale;
import java.util.concurrent.CompletableFuture;
import java.util.concurrent.TimeUnit;

public final class ControlService extends AccessibilityService {
    private static final byte[] EMPTY = new byte[0];
    private static final int CHUNK = 470;
    static ControlService instance;
    volatile String message = "无障碍服务已开启，可以配对。";
    private volatile boolean active;
    private Thread worker;

    private final BroadcastReceiver screenOff = new BroadcastReceiver() {
        @Override public void onReceive(Context context, Intent intent) {
            stopControl();
        }
    };

    @Override protected void onServiceConnected() {
        instance = this;
        registerReceiver(screenOff, new IntentFilter(Intent.ACTION_SCREEN_OFF));
    }

    @Override public void onDestroy() {
        stopControl();
        if (instance == this) {
            instance = null;
            unregisterReceiver(screenOff);
        }
        super.onDestroy();
    }

    @Override public void onAccessibilityEvent(AccessibilityEvent event) {}
    @Override public void onInterrupt() { stopControl(); }

    boolean running() { return worker != null && worker.isAlive(); }

    void startControl(UsbDevice device) {
        if (running()) return;
        active = true;
        message = "正在连接 USB…";
        worker = new Thread(() -> control(device), "codexlink-usb");
        worker.start();
    }

    void stopControl() {
        if (running()) active = false;
    }

    private boolean allowed() {
        return active && getSystemService(PowerManager.class).isInteractive() &&
                !getSystemService(KeyguardManager.class).isKeyguardLocked();
    }

    private void control(UsbDevice device) {
        byte[] ticket = EMPTY;
        try (UsbLink link = UsbLink.open(getSystemService(UsbManager.class), device)) {
            try {
                UsbLink.Reply hello = link.exchange(9, EMPTY, EMPTY);
                if (hello.op != 8 || hello.data.length != 32) throw new IOException("请在管理页重新开始 Android 无障碍配对。");
                ticket = hello.data;
                String pin = String.format(Locale.ROOT, "%06d", new SecureRandom().nextInt(1_000_000));
                MessageDigest sha = MessageDigest.getInstance("SHA-256");
                sha.update(ticket);
                byte[] digest = sha.digest(pin.getBytes(StandardCharsets.US_ASCII));
                StringBuilder hex = new StringBuilder();
                for (byte b : digest) hex.append(String.format(Locale.ROOT, "%02x", b & 255));
                byte[] proof = (new String(ticket, StandardCharsets.US_ASCII) + " " + hex).getBytes(StandardCharsets.US_ASCII);
                message = "配对码  " + pin + "\n请在 Codex Link 管理页输入此配对码。";
                UsbLink.Reply response;
                do {
                    if (!allowed()) return;
                    response = link.exchange(10, EMPTY, proof);
                    if (response.op == 1) SystemClock.sleep(350);
                } while (response.op == 1);
                if (response.op != 20) throw new IOException("配对已结束，请在管理页重新开始。");
                response = link.exchange(16, ticket, EMPTY);
                message = "已连接。拔线、锁屏或点「停止控制」即可断开。";
                while (allowed()) {
                    if (response.op == 0) throw new IOException("管理端已断开。");
                    if (response.op == 21) {
                        execute(link, ticket, new String(response.data, StandardCharsets.UTF_8));
                    }
                    SystemClock.sleep(120);
                    if (allowed()) response = link.exchange(11, ticket, EMPTY);
                }
            } finally {
                if (ticket.length != 0) {
                    try { link.exchange(19, ticket, EMPTY); } catch (IOException ignored) {}
                }
            }
        } catch (Exception error) {
            if (active) message = error.getMessage() == null ? "USB 控制已断开。" : error.getMessage();
        } finally {
            if (!active || message.startsWith("已连接") || message.startsWith("配对码")) message = "已停止控制。";
            active = false;
        }
    }

    private void execute(UsbLink link, byte[] ticket, String request) throws IOException {
        byte[] data;
        try {
            data = action(request);
        } catch (Exception error) {
            Throwable reason = error.getCause() == null ? error : error.getCause();
            String description = reason.getMessage() == null ? "操作超时或不可用" : reason.getMessage();
            byte[] bytes = description.getBytes(StandardCharsets.UTF_8);
            link.exchange(14, ticket, Arrays.copyOf(bytes, Math.min(CHUNK, bytes.length)));
            return;
        }
        for (int offset = 0; offset < data.length && allowed(); offset += CHUNK) {
            UsbLink.Reply reply = link.exchange(12, ticket, Arrays.copyOfRange(data, offset, Math.min(data.length, offset + CHUNK)));
            if (reply.op != 1) throw new IOException("截图传输已中断。");
        }
        if (allowed()) link.exchange(13, ticket, EMPTY);
    }

    private byte[] action(String input) throws Exception {
        String[] command = input.split(" ", 2);
        String argument = command.length == 2 ? command[1] : "";
        if ("screen".equals(command[0])) return screenshot();
        CompletableFuture<Void> result = new CompletableFuture<>();
        getMainExecutor().execute(() -> {
            try {
                if (!allowed()) throw new IllegalStateException("手机已锁屏或控制已停止");
                switch (command[0]) {
                    case "click": gesture(argument, false, result); break;
                    case "swipe": gesture(argument, true, result); break;
                    case "key": press(argument); result.complete(null); break;
                    case "text": edit(argument); result.complete(null); break;
                    default: throw new IllegalArgumentException("操作无效");
                }
            } catch (RuntimeException error) {
                result.completeExceptionally(error);
            }
        });
        result.get(7, TimeUnit.SECONDS);
        return EMPTY;
    }

    private byte[] screenshot() throws Exception {
        CompletableFuture<ScreenshotResult> result = new CompletableFuture<>();
        getMainExecutor().execute(() -> {
            if (!allowed()) {
                result.completeExceptionally(new IllegalStateException("手机已锁屏或控制已停止"));
                return;
            }
            takeScreenshot(Display.DEFAULT_DISPLAY, getMainExecutor(), new TakeScreenshotCallback() {
                @Override public void onSuccess(ScreenshotResult capture) {
                    if (!result.complete(capture)) capture.getHardwareBuffer().close();
                }
                @Override public void onFailure(int code) {
                    result.completeExceptionally(new IllegalStateException("系统拒绝截图或截图过快（" + code + "）"));
                }
            });
        });
        ScreenshotResult capture;
        try {
            capture = result.get(4, TimeUnit.SECONDS);
        } catch (Exception error) {
            if (!result.cancel(false)) result.thenAccept(value -> value.getHardwareBuffer().close());
            throw error;
        }
        try (HardwareBuffer buffer = capture.getHardwareBuffer()) {
            Bitmap hardware = Bitmap.wrapHardwareBuffer(buffer, capture.getColorSpace());
            if (hardware == null) throw new IOException("无法读取截图");
            Bitmap bitmap = hardware.copy(Bitmap.Config.ARGB_8888, false);
            hardware.recycle();
            if (bitmap == null) throw new IOException("无法复制截图");
            try {
                ByteArrayOutputStream output = new ByteArrayOutputStream();
                for (int quality : new int[]{72, 50, 30}) {
                    output.reset();
                    if (bitmap.compress(Bitmap.CompressFormat.JPEG, quality, output) && output.size() < 4 * 1024 * 1024)
                        return output.toByteArray();
                }
                throw new IOException("截图超出 USB 传输大小限制");
            } finally {
                bitmap.recycle();
            }
        }
    }

    private void gesture(String argument, boolean swipe, CompletableFuture<Void> result) {
        String[] values = argument.trim().split(" +");
        if ((!swipe && values.length != 2) || (swipe && values.length != 4 && values.length != 5))
            throw new IllegalArgumentException(swipe ? "用法：swipe X1 Y1 X2 Y2 [毫秒]" : "用法：click X Y");
        Path path = new Path();
        path.moveTo(Integer.parseInt(values[0]), Integer.parseInt(values[1]));
        if (swipe) path.lineTo(Integer.parseInt(values[2]), Integer.parseInt(values[3]));
        int duration = values.length == 5 ? Integer.parseInt(values[4]) : swipe ? 300 : 70;
        if (duration < 1 || duration > 4000) throw new IllegalArgumentException("持续时间必须在 1 到 4000 毫秒之间");
        GestureDescription gesture = new GestureDescription.Builder()
                .addStroke(new GestureDescription.StrokeDescription(path, 0, duration)).build();
        if (!dispatchGesture(gesture, new GestureResultCallback() {
            @Override public void onCompleted(GestureDescription value) { result.complete(null); }
            @Override public void onCancelled(GestureDescription value) {
                result.completeExceptionally(new IllegalStateException("触摸操作已取消"));
            }
        }, null)) throw new IllegalStateException("系统未接受触摸操作");
    }

    private void press(String name) {
        int action;
        switch (name.toUpperCase(Locale.ROOT)) {
            case "BACK": action = GLOBAL_ACTION_BACK; break;
            case "HOME": action = GLOBAL_ACTION_HOME; break;
            case "RECENTS": action = GLOBAL_ACTION_RECENTS; break;
            case "NOTIFICATIONS": action = GLOBAL_ACTION_NOTIFICATIONS; break;
            case "ENTER":
                AccessibilityNodeInfo node = findFocus(AccessibilityNodeInfo.FOCUS_INPUT);
                if (node != null) {
                    try {
                        if (node.performAction(AccessibilityNodeInfo.AccessibilityAction.ACTION_IME_ENTER.getId())) return;
                    } finally { node.recycle(); }
                }
                throw new IllegalStateException("当前输入框不支持确认键");
            default: throw new IllegalArgumentException("可用按键：BACK、HOME、RECENTS、NOTIFICATIONS、ENTER");
        }
        if (!performGlobalAction(action)) throw new IllegalStateException("当前界面不支持此按键");
    }

    private void edit(String input) {
        AccessibilityNodeInfo node = findFocus(AccessibilityNodeInfo.FOCUS_INPUT);
        if (node == null) throw new IllegalStateException("请先点击输入框");
        try {
            if (!node.isEditable() || node.isPassword()) throw new IllegalStateException("当前输入框无法远程输入");
            CharSequence text = node.getText();
            String original = text == null || node.isShowingHintText() ? "" : text.toString();
            int start = node.getTextSelectionStart(), end = node.getTextSelectionEnd();
            if (start < 0 || end < start || end > original.length()) start = end = original.length();
            Bundle args = new Bundle();
            args.putCharSequence(AccessibilityNodeInfo.ACTION_ARGUMENT_SET_TEXT_CHARSEQUENCE,
                    original.substring(0, start) + input + original.substring(end));
            if (!node.performAction(AccessibilityNodeInfo.ACTION_SET_TEXT, args))
                throw new IllegalStateException("当前应用不接受无障碍文字输入");
        } finally {
            node.recycle();
        }
    }
}
