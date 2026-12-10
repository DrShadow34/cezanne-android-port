using System;
using System.Collections.Generic;
using System.Text.RegularExpressions;

namespace CezanneFlasher
{
    public enum PhoneMode
    {
        None,          // nothing found
        Android,       // adb, system running
        Unauthorized,  // adb, the "Allow USB debugging?" prompt not accepted
        Recovery,      // adb in a recovery (TWRP / OrangeFox)
        Sideload,      // the recovery's ADB sideload is waiting
        Fastboot,      // bootloader fastboot
        Offline,       // adb sees it but can't talk to it
        Several,       // more than one phone: refuse
    }

    /// <summary>A phone-like USB device Windows itself sees (WMI) while adb
    /// and fastboot see nothing: USB debugging off, or no driver.</summary>
    public sealed class UsbSeen
    {
        public string Name;          // as Device Manager shows it
        public string Id;            // USB\VID_18D1&PID_4EE7\0123...
        public uint Problem;         // ConfigManagerErrorCode: 0 = working, 28 = no driver
        public bool Fastboot;        // an Android fastboot interface (class ff/42/03)
        public bool NoDriver { get { return Problem != 0; } }

        /// <summary>"18D1:4EE7" from the device id, or the id itself.</summary>
        public string UsbId
        {
            get
            {
                var m = Regex.Match(Id ?? "", @"VID_([0-9A-F]{4})&PID_([0-9A-F]{4})", RegexOptions.IgnoreCase);
                return m.Success ? (m.Groups[1].Value + ":" + m.Groups[2].Value).ToUpperInvariant() : Id;
            }
        }
    }

    public sealed class DeviceState
    {
        public const string LineageFirmware = "V14.0.5.0.SJNCNXM";

        public PhoneMode Mode = PhoneMode.None;
        public string Serial;
        public string Product;   // ro.product.device / getvar product
        public string Unlocked;  // "yes", "no" or null: getvar in fastboot, ro.boot.* in Android / recovery
        public string Build;     // ro.build.version.incremental (Android only)
        public string Os;        // "LineageOS 24.0-...", "MIUI V14.0.5.0.SJNCNXM" (Android only)
        public UsbSeen Usb;      // what Windows sees when adb / fastboot see nothing

        public string Describe()
        {
            switch (Mode)
            {
                case PhoneMode.None:
                    if (Usb == null) return "not found";
                    return Usb.NoDriver ? "connected, but Windows has no driver for it" : "connected, but USB debugging is off";
                case PhoneMode.Several: return "more than one phone connected: connect only the one to flash";
                case PhoneMode.Unauthorized: return "Android, USB debugging not allowed yet (see below)";
                case PhoneMode.Offline: return "connected but offline: unplug and plug it in again";
            }
            string s;
            switch (Mode)
            {
                case PhoneMode.Android: s = "Android"; break;
                case PhoneMode.Recovery: s = "recovery"; break;
                case PhoneMode.Sideload: s = "recovery, ADB sideload waiting"; break;
                default: s = "fastboot mode"; break;
            }
            if (Product != null) s += ": " + (IsCezanne ? "Redmi K30 Ultra (cezanne)" : Product + ", NOT a Redmi K30 Ultra");
            if (Os != null) s += ", " + Os;
            return s;
        }

        /// <summary>The bootloader line of the window.</summary>
        public string BootloaderText()
        {
            if (Unlocked == "yes") return "unlocked";
            if (Unlocked == "no") return "LOCKED: nothing can be flashed";
            switch (Mode)
            {
                case PhoneMode.None:
                case PhoneMode.Several:
                case PhoneMode.Offline: return "-";
                case PhoneMode.Unauthorized: return "unknown until USB debugging is allowed";
                case PhoneMode.Sideload: return "unknown in sideload mode";
                default: return "unknown (the phone didn't say)";
            }
        }

        /// <summary>MIUI on the phone, but not the version LineageOS's firmware comes from.</summary>
        public bool OtherMiui
        {
            get { return Os != null && Os.StartsWith("MIUI") && Build != null && Build != LineageFirmware; }
        }

        public bool IsCezanne { get { return string.Equals(Product, Flasher.Product, StringComparison.OrdinalIgnoreCase); } }
        public bool IsAdb { get { return Mode == PhoneMode.Android || Mode == PhoneMode.Recovery || Mode == PhoneMode.Sideload; } }
    }

    public static class DeviceParse
    {
        /// <summary>"serial state" pairs from "adb devices" / "fastboot devices".</summary>
        public static List<KeyValuePair<string, string>> Devices(string output)
        {
            var list = new List<KeyValuePair<string, string>>();
            foreach (var raw in output.Split('\n'))
            {
                string line = raw.Trim();
                if (line.Length == 0 || line.StartsWith("List of devices") || line.StartsWith("*")) continue;
                string[] parts = line.Split(new[] { '\t' }, StringSplitOptions.RemoveEmptyEntries);
                if (parts.Length < 2) parts = line.Split(new[] { ' ' }, StringSplitOptions.RemoveEmptyEntries);
                if (parts.Length < 2) continue;
                list.Add(new KeyValuePair<string, string>(parts[0].Trim(), parts[parts.Length - 1].Trim()));
            }
            return list;
        }

        /// <summary>A variable from "fastboot getvar" output ("name: value", with or
        /// without the "(bootloader)" prefix older bootloaders print).</summary>
        public static string GetVar(string output, string name)
        {
            var m = Regex.Match(output, @"^\s*(?:\(bootloader\)\s*)?" + Regex.Escape(name) + @":\s*(\S+)\s*$",
                RegexOptions.Multiline | RegexOptions.IgnoreCase);
            return m.Success ? m.Groups[1].Value : null;
        }

        /// <summary>"yes" / "no" from "getvar unlocked" or "oem device-info".</summary>
        public static string Unlocked(string getvarOutput, string deviceInfoOutput)
        {
            string v = getvarOutput == null ? null : GetVar(getvarOutput, "unlocked");
            if (v != null)
            {
                v = v.ToLowerInvariant();
                if (v == "yes" || v == "true" || v == "1") return "yes";
                if (v == "no" || v == "false" || v == "0") return "no";
            }
            if (deviceInfoOutput != null)
            {
                var m = Regex.Match(deviceInfoOutput, @"Device unlocked:\s*(\w+)", RegexOptions.IgnoreCase);
                string d = m.Success ? m.Groups[1].Value.ToLowerInvariant() : null;
                if (d == "true" || d == "yes") return "yes";
                if (d == "false" || d == "no") return "no";
            }
            return null;
        }

        /// <summary>"yes" / "no" from the properties the bootloader passes to Android
        /// (and to recoveries): ro.boot.vbmeta.device_state, ro.boot.flash.locked,
        /// ro.boot.verifiedbootstate (orange: unlocked).</summary>
        public static string UnlockedFromProps(string deviceState, string flashLocked, string verifiedBootState)
        {
            string d = (deviceState ?? "").Trim().ToLowerInvariant();
            if (d == "unlocked") return "yes";
            if (d == "locked") return "no";
            string f = (flashLocked ?? "").Trim();
            if (f == "0") return "yes";
            if (f == "1") return "no";
            string v = (verifiedBootState ?? "").Trim().ToLowerInvariant();
            if (v == "orange") return "yes";
            if (v == "green" || v == "yellow") return "no";
            return null;
        }

        /// <summary>A size from "getvar partition-size:x" (hex), or -1.</summary>
        public static long Size(string value)
        {
            if (string.IsNullOrEmpty(value)) return -1;
            try
            {
                return value.StartsWith("0x", StringComparison.OrdinalIgnoreCase)
                    ? Convert.ToInt64(value.Substring(2), 16) : Convert.ToInt64(value);
            }
            catch (FormatException) { return -1; }
            catch (OverflowException) { return -1; }
        }
    }
}
