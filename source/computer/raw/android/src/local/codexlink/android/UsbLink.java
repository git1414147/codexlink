package local.codexlink.android;

import android.hardware.usb.UsbConstants;
import android.hardware.usb.UsbDevice;
import android.hardware.usb.UsbDeviceConnection;
import android.hardware.usb.UsbInterface;
import android.hardware.usb.UsbManager;
import java.io.IOException;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.util.Arrays;

final class UsbLink implements AutoCloseable {
    private static final int REPORT_SIZE = 512;
    private static final int TIMEOUT = 1200;
    private static final byte[] DESCRIPTOR_PREFIX = {6, (byte)0xca, (byte)0xff, 9, 1};
    private final UsbDeviceConnection connection;
    private final UsbInterface intf;
    private int sequence;

    private UsbLink(UsbDeviceConnection connection, UsbInterface intf) {
        this.connection = connection;
        this.intf = intf;
    }

    static boolean matches(UsbDevice device) {
        int product = device.getProductId();
        if (device.getVendorId() != 0x18d1 ||
                (product != 0x4ee2 && product != 0x4ee4 && product != 0xd004 &&
                 product != 0x4d04 && product != 0xd001)) return false;
        for (int i = 0; i < device.getInterfaceCount(); i++) {
            if (isDataInterface(device.getInterface(i))) return true;
        }
        return false;
    }

    private static boolean isDataInterface(UsbInterface intf) {
        return intf.getInterfaceClass() == UsbConstants.USB_CLASS_HID &&
                intf.getInterfaceSubclass() == 0 && intf.getInterfaceProtocol() == 0 &&
                intf.getEndpointCount() == 2;
    }

    static UsbLink open(UsbManager manager, UsbDevice device) throws IOException {
        UsbDeviceConnection connection = manager.openDevice(device);
        if (connection == null) throw new IOException("无法打开 USB 设备。");
        for (int i = 0; i < device.getInterfaceCount(); i++) {
            UsbInterface intf = device.getInterface(i);
            if (!isDataInterface(intf) || !connection.claimInterface(intf, true)) continue;
            byte[] descriptor = new byte[128];
            int length = connection.controlTransfer(0x81, 6, 0x2200, intf.getId(),
                    descriptor, descriptor.length, TIMEOUT);
            if (length >= DESCRIPTOR_PREFIX.length &&
                    Arrays.equals(DESCRIPTOR_PREFIX, Arrays.copyOf(descriptor, DESCRIPTOR_PREFIX.length))) {
                return new UsbLink(connection, intf);
            }
            connection.releaseInterface(intf);
        }
        connection.close();
        throw new IOException("找不到 Codex Link 的 USB 控制接口。");
    }

    Reply exchange(int op, byte[] prefix, byte[] payload) throws IOException {
        byte[] packet = new byte[REPORT_SIZE];
        int number = ++sequence;
        ByteBuffer report = ByteBuffer.wrap(packet).order(ByteOrder.LITTLE_ENDIAN);
        report.put((byte)'C').put((byte)'L').put((byte)1).put((byte)op).putInt(number)
                .putShort((short)(prefix.length + payload.length)).put(prefix).put(payload);
        if (connection.controlTransfer(0x21, 9, 0x0300, intf.getId(),
                packet, packet.length, TIMEOUT) != REPORT_SIZE ||
                connection.controlTransfer(0xa1, 1, 0x0300, intf.getId(),
                packet, packet.length, TIMEOUT) != REPORT_SIZE) {
            throw new IOException("USB 控制连接已中断。");
        }
        report.rewind();
        if (report.get() != 'C' || report.get() != 'L' || report.get() != 1) throw new IOException("无效的 USB 响应。");
        int response = report.get() & 255;
        if (report.getInt() != number) throw new IOException("USB 响应序号不匹配。");
        int size = report.getShort() & 65535;
        if (size > report.remaining()) throw new IOException("无效的 USB 响应长度。");
        byte[] data = new byte[size];
        report.get(data);
        return new Reply(response, data);
    }

    @Override public void close() {
        connection.releaseInterface(intf);
        connection.close();
    }

    static final class Reply {
        final int op;
        final byte[] data;

        Reply(int op, byte[] data) {
            this.op = op;
            this.data = data;
        }
    }
}
