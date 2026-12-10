using System;
using System.Collections.Generic;
using System.ComponentModel;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;

namespace CezanneFlasher
{
    /// <summary>Google's USB driver (WinUSB with adb's interface GUID, what adb
    /// and fastboot look for) onto the phone's adb and fastboot interfaces.
    /// The INF names LineageOS's ids (18D1:4EE7 ...); the others (the
    /// bootloader's fastboot, MIUI's adb) get it the way Device Manager's
    /// "Have Disk" does. One administrator prompt: this program again,
    /// elevated, with --install-driver.</summary>
    public static class DriverInstall
    {
        const string AndroidClass = "{3F966BD9-FA04-4ec5-991C-D326973B5128}";
        const string Bootloader = "Android Bootloader Interface";
        const string SingleAdb = "Android ADB Interface";
        const string CompositeAdb = "Android Composite ADB Interface";

        /// <summary>The driver's INF, downloaded and unpacked once into the app's folder.</summary>
        public static string GoogleInf(Tools tools, ILog log, CancellationToken ct)
        {
            string dir = Path.Combine(tools.Base, "usb_driver");
            string inf = Path.Combine(dir, "usb_driver", "android_winusb.inf");
            if (File.Exists(inf)) return inf;
            Directory.CreateDirectory(tools.Base);
            string zip = Path.Combine(tools.Base, "usb_driver-windows.zip");
            Tools.Download(Tools.UsbDriverUrl, zip, log, ct);
            if (Directory.Exists(dir)) Directory.Delete(dir, true);
            ZipFile.ExtractToDirectory(zip, dir);
            File.Delete(zip);
            if (!File.Exists(inf)) throw new FlashException("The driver download has no android_winusb.inf.");
            return inf;
        }

        /// <summary>Installs the driver for every phone interface Windows has
        /// none for. True when none is left without one.</summary>
        public static bool Install(Tools tools, IntPtr owner, ILog log, CancellationToken ct)
        {
            var devs = UsbScan.NeedDriver();
            if (devs.Count == 0) { log.Line("No phone without a driver is connected."); return true; }
            foreach (var d in devs)
                log.Line("Without a driver: " + d.Name + " (" + UsbScan.Short(d.Id) + ", " + (d.Fastboot ? "fastboot" : "adb") + ", problem code " + d.Problem + ")");
            string inf = GoogleInf(tools, log, ct);
            Directory.CreateDirectory(tools.LogDir);
            string result = Path.Combine(tools.LogDir, "driver-install-" + DateTime.Now.ToString("yyyyMMdd-HHmmss") + ".txt");
            var args = new List<string> { "--install-driver", inf, result };
            args.AddRange(devs.Select(d => (d.Fastboot ? "F:" : "A:") + d.Id));
            var psi = new ProcessStartInfo(Application.ExecutablePath, Runner.Join(args))
            {
                UseShellExecute = true, Verb = "runas", WindowStyle = ProcessWindowStyle.Hidden, ErrorDialogParentHandle = owner,
            };
            log.Line("Installing Google's USB driver. Windows asks \"Do you want to allow this app to make changes to your device?\": click Yes.");
            log.Progress("Installing the USB driver: answer Windows' prompt...");
            int code;
            try
            {
                using (var p = Process.Start(psi))
                {
                    p.WaitForExit();
                    code = p.ExitCode;
                }
            }
            catch (Win32Exception ex)
            {
                if (ex.NativeErrorCode == 1223) throw new FlashException("Windows' administrator prompt was declined: no driver was installed.");
                throw new FlashException("Could not start the driver installation: " + ex.Message);
            }
            if (File.Exists(result))
                foreach (var l in File.ReadAllLines(result)) log.Line("  " + l);
            else log.Line("  (the installer wrote no result, exit code " + code + ")");
            for (int i = 0; i < 5; i++)
            {
                if (ct.WaitHandle.WaitOne(1000)) throw new OperationCanceledException();
                if (UsbScan.NeedDriver().Count == 0) { log.Line("USB driver installed."); return true; }
            }
            foreach (var d in UsbScan.NeedDriver())
                log.Line("Still without a driver: " + d.Name + " (" + UsbScan.Short(d.Id) + ")");
            return false;
        }

        // ------------------------------------------------------------ the elevated half

        /// <summary>CezanneFlasher.exe --install-driver inf result F:|A:id...;
        /// writes what it did into the result file. Exit code 0: every device
        /// has the driver.</summary>
        public static int Elevated(string[] args)
        {
            var log = new List<string>();
            string result = args.Length > 2 ? args[2] : null;
            int code;
            try
            {
                string inf = args[1];
                // 1. into the driver store, and onto every device the INF names
                int pc = RunCapture(PnpUtil(), "/add-driver " + Runner.Quote(inf) + " /install", log);
                log.Add("pnputil: exit code " + pc + (pc == 259 ? " (added; no connected device it names)" : pc == 3010 ? " (Windows wants a restart)" : ""));
                Thread.Sleep(2000);
                // 2. the interfaces it doesn't name
                string staged = Stage(inf, log);
                bool all = true;
                foreach (var a in args.Skip(3))
                {
                    bool fastboot = a.StartsWith("F:");
                    string id = a.Length > 2 && a[1] == ':' ? a.Substring(2) : a;
                    if (Works(id)) { log.Add(UsbScan.Short(id) + ": driver working"); continue; }
                    string want = fastboot ? Bootloader : id.IndexOf("&MI_", StringComparison.OrdinalIgnoreCase) >= 0 ? CompositeAdb : SingleAdb;
                    if (staged == null || !ForceInstall(staged, id, want, log)) all = false;
                }
                code = all ? 0 : 1;
            }
            catch (Exception e)
            {
                log.Add("ERROR: " + e.Message);
                code = 2;
            }
            if (result != null)
                try { File.WriteAllLines(result, log); } catch (Exception) { }
            return code;
        }

        static string PnpUtil()
        {
            string sysnative = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Windows), "Sysnative", "pnputil.exe");
            if (!Environment.Is64BitProcess && Environment.Is64BitOperatingSystem && File.Exists(sysnative)) return sysnative;
            return Path.Combine(Environment.SystemDirectory, "pnputil.exe");
        }

        static int RunCapture(string exe, string args, List<string> log)
        {
            var psi = new ProcessStartInfo(exe, args)
            {
                UseShellExecute = false, CreateNoWindow = true, RedirectStandardOutput = true, RedirectStandardError = true,
            };
            using (var p = Process.Start(psi))
            {
                var err = p.StandardError.ReadToEndAsync();
                string output = p.StandardOutput.ReadToEnd();
                p.WaitForExit();
                foreach (var l in (output + err.Result).Split('\n'))
                    if (l.Trim().Length > 0) log.Add("pnputil: " + l.Trim());
                return p.ExitCode;
            }
        }

        static string Win32Error(string what)
        {
            int e = Marshal.GetLastWin32Error();
            return what + " failed: " + new Win32Exception(e).Message + " (0x" + e.ToString("X8") + ")";
        }

        /// <summary>The INF's copy in the driver store (C:\Windows\INF\oemNN.inf).</summary>
        static string Stage(string inf, List<string> log)
        {
            var dest = new StringBuilder(520);
            int needed;
            if (!SetupCopyOEMInf(inf, null, SPOST_PATH, 0, dest, dest.Capacity, out needed, IntPtr.Zero))
            {
                log.Add(Win32Error("Adding the driver to the driver store"));
                return null;
            }
            return dest.ToString();
        }

        static bool Works(string id)
        {
            uint inst, status, problem;
            if (CM_Locate_DevNode(out inst, id, 0) != 0) return false;
            if (CM_Get_DevNode_Status(out status, out problem, inst, 0) != 0) return false;
            return (status & DN_HAS_PROBLEM) == 0 && problem == 0;
        }

        /// <summary>Device Manager's "Have Disk": the INF's model onto this
        /// device although the INF doesn't name its id.</summary>
        static bool ForceInstall(string inf, string id, string want, List<string> log)
        {
            string name = UsbScan.Short(id);
            IntPtr set = SetupDiCreateDeviceInfoList(IntPtr.Zero, IntPtr.Zero);
            if (set == new IntPtr(-1)) { log.Add(name + ": " + Win32Error("SetupDiCreateDeviceInfoList")); return false; }
            try
            {
                var dev = new SP_DEVINFO_DATA { cbSize = (uint)Marshal.SizeOf(typeof(SP_DEVINFO_DATA)) };
                if (!SetupDiOpenDeviceInfo(set, id, IntPtr.Zero, 0, ref dev)) { log.Add(name + ": " + Win32Error("Opening the device")); return false; }
                if (dev.ClassGuid != new Guid(AndroidClass))
                {
                    byte[] v = Encoding.Unicode.GetBytes(AndroidClass + "\0");
                    if (!SetupDiSetDeviceRegistryProperty(set, ref dev, SPDRP_CLASSGUID, v, (uint)v.Length))
                        log.Add(name + ": " + Win32Error("Setting the device class") + " (going on)");
                }
                var ip = new SP_DEVINSTALL_PARAMS { cbSize = (uint)Marshal.SizeOf(typeof(SP_DEVINSTALL_PARAMS)) };
                if (!SetupDiGetDeviceInstallParams(set, ref dev, ref ip)) { log.Add(name + ": " + Win32Error("SetupDiGetDeviceInstallParams")); return false; }
                ip.Flags |= DI_ENUMSINGLEINF;
                ip.FlagsEx |= DI_FLAGSEX_ALLOWEXCLUDEDDRVS;
                ip.DriverPath = inf;
                if (!SetupDiSetDeviceInstallParams(set, ref dev, ref ip)) { log.Add(name + ": " + Win32Error("SetupDiSetDeviceInstallParams")); return false; }
                if (!SetupDiBuildDriverInfoList(set, ref dev, SPDIT_CLASSDRIVER)) { log.Add(name + ": " + Win32Error("Reading the driver's models")); return false; }
                var pick = new SP_DRVINFO_DATA_V2();
                bool found = false;
                for (uint i = 0; ; i++)
                {
                    var d = new SP_DRVINFO_DATA_V2 { cbSize = (uint)Marshal.SizeOf(typeof(SP_DRVINFO_DATA_V2)) };
                    if (!SetupDiEnumDriverInfo(set, ref dev, SPDIT_CLASSDRIVER, i, ref d)) break;
                    if (!found || d.Description == want) { pick = d; found = true; }
                    if (d.Description == want) break;
                }
                if (!found) { log.Add(name + ": the driver offers no model for this device"); return false; }
                if (!SetupDiSetSelectedDriver(set, ref dev, ref pick)) { log.Add(name + ": " + Win32Error("Selecting the driver")); return false; }
                SetupDiInstallClass(IntPtr.Zero, inf, 0, IntPtr.Zero);   // the "Android Device" class, if new
                bool reboot;
                if (!DiInstallDevice(IntPtr.Zero, set, ref dev, ref pick, DIIDFLAG_NOFINISHINSTALLUI, out reboot))
                {
                    log.Add(name + ": " + Win32Error("Installing \"" + pick.Description + "\""));
                    return false;
                }
                log.Add(name + ": installed \"" + pick.Description + "\"" + (reboot ? " (Windows wants a restart)" : ""));
                return true;
            }
            finally { SetupDiDestroyDeviceInfoList(set); }
        }

        // ------------------------------------------------------------ SetupAPI

        const uint SPDIT_CLASSDRIVER = 1;
        const uint DI_ENUMSINGLEINF = 0x00010000;
        const uint DI_FLAGSEX_ALLOWEXCLUDEDDRVS = 0x00000800;
        const uint SPDRP_CLASSGUID = 0x8;
        const uint SPOST_PATH = 1;
        const uint DIIDFLAG_NOFINISHINSTALLUI = 0x2;
        const uint DN_HAS_PROBLEM = 0x400;

        [StructLayout(LayoutKind.Sequential)]
        struct SP_DEVINFO_DATA
        {
            public uint cbSize;
            public Guid ClassGuid;
            public uint DevInst;
            public IntPtr Reserved;
        }

        // 32-bit setupapi packs to 1 byte, 64-bit to 8: these fields line up in both
        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        struct SP_DEVINSTALL_PARAMS
        {
            public uint cbSize;
            public uint Flags;
            public uint FlagsEx;
            public IntPtr hwndParent;
            public IntPtr InstallMsgHandler;
            public IntPtr InstallMsgHandlerContext;
            public IntPtr FileQueue;
            public UIntPtr ClassInstallReserved;
            public uint Reserved;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 260)] public string DriverPath;
        }

        [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
        struct SP_DRVINFO_DATA_V2
        {
            public uint cbSize;
            public uint DriverType;
            public UIntPtr Reserved;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string Description;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string MfgName;
            [MarshalAs(UnmanagedType.ByValTStr, SizeConst = 256)] public string ProviderName;
            public uint DriverDateLow, DriverDateHigh;        // FILETIME
            public uint DriverVersionLow, DriverVersionHigh;  // DWORDLONG
        }

        [DllImport("setupapi.dll", SetLastError = true)]
        static extern IntPtr SetupDiCreateDeviceInfoList(IntPtr classGuid, IntPtr hwndParent);
        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern bool SetupDiOpenDeviceInfo(IntPtr set, string instanceId, IntPtr hwndParent, uint flags, ref SP_DEVINFO_DATA data);
        [DllImport("setupapi.dll", SetLastError = true, EntryPoint = "SetupDiSetDeviceRegistryPropertyW")]
        static extern bool SetupDiSetDeviceRegistryProperty(IntPtr set, ref SP_DEVINFO_DATA data, uint property, byte[] buffer, uint size);
        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern bool SetupDiGetDeviceInstallParams(IntPtr set, ref SP_DEVINFO_DATA data, ref SP_DEVINSTALL_PARAMS p);
        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern bool SetupDiSetDeviceInstallParams(IntPtr set, ref SP_DEVINFO_DATA data, ref SP_DEVINSTALL_PARAMS p);
        [DllImport("setupapi.dll", SetLastError = true)]
        static extern bool SetupDiBuildDriverInfoList(IntPtr set, ref SP_DEVINFO_DATA data, uint type);
        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern bool SetupDiEnumDriverInfo(IntPtr set, ref SP_DEVINFO_DATA data, uint type, uint index, ref SP_DRVINFO_DATA_V2 d);
        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern bool SetupDiSetSelectedDriver(IntPtr set, ref SP_DEVINFO_DATA data, ref SP_DRVINFO_DATA_V2 d);
        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern bool SetupDiInstallClass(IntPtr hwnd, string inf, uint flags, IntPtr fileQueue);
        [DllImport("setupapi.dll", SetLastError = true)]
        static extern bool SetupDiDestroyDeviceInfoList(IntPtr set);
        [DllImport("setupapi.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern bool SetupCopyOEMInf(string source, string mediaLocation, uint mediaType, uint copyStyle,
            StringBuilder dest, int destSize, out int required, IntPtr component);
        [DllImport("newdev.dll", SetLastError = true, CharSet = CharSet.Unicode)]
        static extern bool DiInstallDevice(IntPtr hwnd, IntPtr set, ref SP_DEVINFO_DATA data, ref SP_DRVINFO_DATA_V2 d, uint flags, out bool needReboot);
        [DllImport("cfgmgr32.dll", CharSet = CharSet.Unicode)]
        static extern int CM_Locate_DevNode(out uint devInst, string id, uint flags);
        [DllImport("cfgmgr32.dll")]
        static extern int CM_Get_DevNode_Status(out uint status, out uint problem, uint devInst, uint flags);
    }
}
