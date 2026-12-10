using System;
using System.Collections.Generic;
using System.Linq;
using System.Management;

namespace CezanneFlasher
{
    /// <summary>The USB devices Windows knows (WMI): finds the phone when adb and
    /// fastboot can't (USB debugging off, no driver), and the devices that need
    /// the Android USB driver.</summary>
    public static class UsbScan
    {
        public sealed class Dev
        {
            public string Name, Id;
            public string[] Compatible;   // USB\Class_ff&SubClass_42&Prot_01 ... (null if Windows didn't say)
            public uint Problem;          // ConfigManagerErrorCode: 0 = working, 28 = no driver

            public bool NoDriver { get { return Problem != 0; } }
            public bool Ours { get { return Has(Name, "K30 Ultra") || Has(Name, "M2006J10C") || Has(Name, "cezanne"); } }
            public bool Xiaomi { get { return Has(Id, "VID_2717"); } }
            public bool Google { get { return Has(Id, "VID_18D1"); } }   // LineageOS's gadget, most bootloaders
            public bool Mediatek { get { return Has(Id, "VID_0E8D"); } }  // the boot ROM / preloader ports: not for this driver
            /// <summary>An Android interface: adb (ff/42/01) or fastboot (ff/42/03).</summary>
            public bool AndroidInterface { get { return Compatible != null && Compatible.Any(c => Has(c, "Class_ff&SubClass_42")); } }
            public bool Fastboot { get { return Compatible != null && Compatible.Any(c => Has(c, "Class_ff&SubClass_42&Prot_03")); } }
            public bool PhoneLike { get { return Ours || Xiaomi || Google || Mediatek || AndroidInterface || Has(Name, "Android"); } }

            /// <summary>Gets the Android driver: an adb / fastboot interface without
            /// a driver (or, when Windows lists no compatible ids, a Google /
            /// Xiaomi device without one).</summary>
            public bool NeedsAndroidDriver
            {
                get { return NoDriver && !Mediatek && (AndroidInterface || (Compatible == null && (Google || Xiaomi || Has(Name, "Android")))); }
            }

            public UsbSeen Seen()
            {
                return new UsbSeen { Name = Name, Id = Id, Problem = Problem, Fastboot = Fastboot };
            }
        }

        static bool Has(string s, string part)
        {
            return s != null && s.IndexOf(part, StringComparison.OrdinalIgnoreCase) >= 0;
        }

        static List<Dev> Query(bool compat)
        {
            string wql = "SELECT Name, DeviceID, ConfigManagerErrorCode" + (compat ? ", CompatibleID" : "") +
                         " FROM Win32_PnPEntity WHERE DeviceID LIKE 'USB%'";
            var list = new List<Dev>();
            using (var q = new ManagementObjectSearcher(wql))
            using (var rows = q.Get())
                foreach (ManagementObject o in rows)
                    using (o)
                        list.Add(new Dev
                        {
                            Name = (o["Name"] as string) ?? "(no name)",
                            Id = (o["DeviceID"] as string) ?? "",
                            Compatible = compat ? o["CompatibleID"] as string[] : null,
                            Problem = o["ConfigManagerErrorCode"] == null ? 0 : Convert.ToUInt32(o["ConfigManagerErrorCode"]),
                        });
            return list;
        }

        public static List<Dev> Devices()
        {
            try { return Query(true); }
            catch (ManagementException) { return Query(false); }   // a WMI without CompatibleID
        }

        /// <summary>USB\VID_18D1&amp;PID_D00D\0123 -> VID_18D1&amp;PID_D00D</summary>
        public static string Short(string id)
        {
            string[] p = id.Split('\\');
            return p.Length > 1 ? p[1] : id;
        }

        /// <summary>The phone as Windows sees it while adb and fastboot see
        /// nothing: one without a driver first, else one with USB debugging off.</summary>
        public static UsbSeen Find()
        {
            List<Dev> devs;
            try { devs = Devices(); }
            catch (Exception) { return null; }
            var noDriver = devs.FirstOrDefault(d => d.NeedsAndroidDriver);
            if (noDriver != null) return noDriver.Seen();
            Dev seen = null;
            foreach (var d in devs)
                if (!d.NoDriver && (d.Ours || d.Xiaomi || d.Google) && (seen == null || d.Ours)) seen = d;
            return seen == null ? null : seen.Seen();
        }

        /// <summary>The devices "Install driver" works on.</summary>
        public static List<Dev> NeedDriver()
        {
            try { return Devices().Where(d => d.NeedsAndroidDriver).ToList(); }
            catch (Exception) { return new List<Dev>(); }
        }
    }
}
