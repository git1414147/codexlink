using System;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.Runtime.InteropServices;
using System.Security.Cryptography;
using Microsoft.Win32.SafeHandles;

static class UsbHid
{
    const int PayloadMax = 502;
    const int ReportSize = 513; // Win32 includes a leading report-ID byte even when the descriptor has no IDs.
    const ushort VendorUsage = 0xffca;
    const ushort DataUsage = 1;
    const uint ReadWrite = 0xc0000000;
    const uint Overlapped = 0x40000000;

    [StructLayout(LayoutKind.Sequential)]
    struct InterfaceData
    {
        public uint Size;
        public Guid Class;
        public uint Flags;
        public IntPtr Reserved;
    }

    [DllImport("hid.dll")]
    static extern void HidD_GetHidGuid(out Guid guid);

    [DllImport("hid.dll")]
    [return: MarshalAs(UnmanagedType.U1)]
    static extern bool HidD_GetPreparsedData(SafeFileHandle handle, out IntPtr preparsed);

    [DllImport("hid.dll")]
    [return: MarshalAs(UnmanagedType.U1)]
    static extern bool HidD_FreePreparsedData(IntPtr preparsed);

    [DllImport("hid.dll")]
    static extern int HidP_GetCaps(IntPtr preparsed, IntPtr caps);

    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern IntPtr SetupDiGetClassDevs(ref Guid guid, string enumerator, IntPtr parent, uint flags);

    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiEnumDeviceInterfaces(IntPtr set, IntPtr device, ref Guid guid, uint index, ref InterfaceData data);

    [DllImport("setupapi.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern bool SetupDiGetDeviceInterfaceDetail(IntPtr set, ref InterfaceData data, IntPtr detail,
        uint detailSize, out uint requiredSize, IntPtr deviceInfo);

    [DllImport("setupapi.dll", SetLastError = true)]
    static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);

    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    static extern SafeFileHandle CreateFile(string path, uint access, uint share, IntPtr attributes,
        uint disposition, uint flags, IntPtr template);

    static bool IsDataInterface(SafeFileHandle handle)
    {
        IntPtr preparsed;
        if (!HidD_GetPreparsedData(handle, out preparsed)) return false;
        IntPtr caps = Marshal.AllocHGlobal(128);
        try
        {
            return HidP_GetCaps(preparsed, caps) == 0x00110000 &&
                (ushort)Marshal.ReadInt16(caps, 0) == DataUsage &&
                (ushort)Marshal.ReadInt16(caps, 2) == VendorUsage &&
                Marshal.ReadInt16(caps, 4) == ReportSize && Marshal.ReadInt16(caps, 6) == ReportSize;
        }
        finally
        {
            Marshal.FreeHGlobal(caps);
            HidD_FreePreparsedData(preparsed);
        }
    }

    public static SafeFileHandle OpenDataInterface()
    {
        Guid guid;
        HidD_GetHidGuid(out guid);
        IntPtr set = SetupDiGetClassDevs(ref guid, null, IntPtr.Zero, 0x12);
        if (set == new IntPtr(-1)) throw new Win32Exception();
        SafeFileHandle selected = null;
        try
        {
            for (uint index = 0; ; index++)
            {
                var data = new InterfaceData { Size = (uint)Marshal.SizeOf(typeof(InterfaceData)) };
                if (!SetupDiEnumDeviceInterfaces(set, IntPtr.Zero, ref guid, index, ref data))
                {
                    if (Marshal.GetLastWin32Error() != 259) throw new Win32Exception();
                    break;
                }
                uint size;
                SetupDiGetDeviceInterfaceDetail(set, ref data, IntPtr.Zero, 0, out size, IntPtr.Zero);
                if (size < 8 || size > 16384) continue;
                IntPtr detail = Marshal.AllocHGlobal((int)size);
                string path;
                try
                {
                    Marshal.WriteInt32(detail, IntPtr.Size == 8 ? 8 : 6);
                    if (!SetupDiGetDeviceInterfaceDetail(set, ref data, detail, size, out size, IntPtr.Zero))
                        continue;
                    path = Marshal.PtrToStringUni(new IntPtr(detail.ToInt64() + 4));
                }
                finally { Marshal.FreeHGlobal(detail); }
                if (path == null || path.IndexOf("vid_18d1&pid_", StringComparison.OrdinalIgnoreCase) < 0)
                    continue;
                var handle = CreateFile(path, ReadWrite, 3, IntPtr.Zero, 3, Overlapped, IntPtr.Zero);
                if (handle.IsInvalid || !IsDataInterface(handle))
                {
                    handle.Dispose();
                    continue;
                }
                if (selected != null)
                {
                    handle.Dispose();
                    throw new InvalidOperationException("More than one codexlink interface matches the probe.");
                }
                selected = handle;
            }
            if (selected == null) throw new InvalidOperationException("No matching vendor-defined codexlink HID interface.");
            return selected;
        }
        catch
        {
            if (selected != null) selected.Dispose();
            throw;
        }
        finally { SetupDiDestroyDeviceInfoList(set); }
    }

    public static void Wait(IAsyncResult operation, string direction)
    {
        if (!operation.AsyncWaitHandle.WaitOne(3000)) throw new TimeoutException("Timed out during USB " + direction + ".");
    }

}
