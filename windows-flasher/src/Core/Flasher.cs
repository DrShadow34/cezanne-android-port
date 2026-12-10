using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Threading;

namespace CezanneFlasher
{
    /// <summary>What the app does with the phone. Every write goes through
    /// EnsureFastboot(): a Redmi K30 Ultra (cezanne), bootloader unlocked.</summary>
    public sealed class Flasher
    {
        public const string Product = "cezanne";

        readonly Tools tools;
        readonly ILog log;

        /// <summary>A yes / no question to the user (answered on the UI thread).</summary>
        public Func<string, bool> Ask = q => false;
        /// <summary>A notice the user must read before it goes on.</summary>
        public Action<string> Tell = m => { };
        /// <summary>Set before each operation.</summary>
        public CancellationToken Token = CancellationToken.None;
        /// <summary>What Windows itself sees on USB when adb and fastboot find
        /// nothing (a phone with USB debugging off, a missing driver), or null.</summary>
        public Func<UsbSeen> UsbScan;
        /// <summary>Offered once per wait when Windows sees the phone without a
        /// driver: asks the user and installs it; true when it was installed.</summary>
        public Func<UsbSeen, bool> FixDriver;

        // product / unlock state per serial and mode: asked once per connection
        readonly Dictionary<string, DeviceState> known = new Dictionary<string, DeviceState>();

        public Flasher(Tools tools, ILog log)
        {
            this.tools = tools;
            this.log = log;
        }

        void Need()
        {
            if (!tools.Present) throw new FlashException("adb / fastboot are missing: download platform-tools first.");
        }

        void Sleep(int ms)
        {
            if (Token.WaitHandle.WaitOne(ms)) throw new OperationCanceledException();
        }

        ProcResult Adb(int timeout, bool echo, params string[] args)
        {
            var r = Runner.Run(tools.Adb, args, log, Token, timeout, echo);
            if (r.Cancelled) throw new OperationCanceledException();
            return r;
        }

        ProcResult Fb(int timeout, bool echo, params string[] args)
        {
            var r = Runner.Run(tools.Fastboot, args, log, Token, timeout, echo);
            if (r.Cancelled) throw new OperationCanceledException();
            return r;
        }

        static bool Failed(ProcResult r)
        {
            return !r.Ok || r.Output.Contains("FAILED");
        }

        // ---------------------------------------------------------------- finding the phone

        /// <summary>The phone's state; product and unlock state are asked once
        /// per connection unless fresh (the check right before writing).</summary>
        public DeviceState Detect(bool fresh = false)
        {
            Need();
            var st = new DeviceState();
            var adb = DeviceParse.Devices(Adb(20, false, "devices").Output);
            var fb = DeviceParse.Devices(Fb(10, false, "devices").Output)
                .Where(d => d.Value.StartsWith("fastboot", StringComparison.OrdinalIgnoreCase)).ToList();
            if (adb.Count + fb.Count == 0)
            {
                known.Clear();
                if (UsbScan != null)
                    try { st.Usb = UsbScan(); } catch (Exception) { }
                return st;
            }
            if (adb.Count + fb.Count > 1) { st.Mode = PhoneMode.Several; return st; }

            if (fb.Count == 1)
            {
                st.Mode = PhoneMode.Fastboot;
                st.Serial = fb[0].Key;
            }
            else
            {
                st.Serial = adb[0].Key;
                switch (adb[0].Value)
                {
                    case "device": st.Mode = PhoneMode.Android; break;
                    case "recovery": st.Mode = PhoneMode.Recovery; break;
                    case "sideload": st.Mode = PhoneMode.Sideload; break;
                    case "unauthorized": st.Mode = PhoneMode.Unauthorized; return st;
                    default: st.Mode = PhoneMode.Offline; return st;
                }
            }

            DeviceState old;
            string key = st.Mode + "/" + st.Serial;
            if (!fresh && known.TryGetValue(key, out old)) return old;
            known.Clear();

            if (st.Mode == PhoneMode.Fastboot)
            {
                st.Product = DeviceParse.GetVar(Fb(10, false, "getvar", "product").Output, "product");
                if (st.Product != null)
                {
                    st.Unlocked = DeviceParse.Unlocked(Fb(10, false, "getvar", "unlocked").Output, null);
                    if (st.Unlocked == null)
                        st.Unlocked = DeviceParse.Unlocked(null, Fb(10, false, "oem", "device-info").Output);
                }
            }
            else if (st.Mode != PhoneMode.Sideload) ReadProps(st);
            // only a complete answer is kept (the bootloader may still be starting)
            if (st.Product != null || st.Mode == PhoneMode.Sideload) known[key] = st;
            return st;
        }

        static readonly string[] Props = {
            "ro.product.device", "ro.build.version.incremental", "ro.lineage.version", "ro.miui.ui.version.name",
            "ro.boot.vbmeta.device_state", "ro.boot.flash.locked", "ro.boot.verifiedbootstate" };

        // one shell for all properties (Android and TWRP / OrangeFox have getprop)
        void ReadProps(DeviceState st)
        {
            var cmd = string.Join("; ", Props.Select(p => "getprop " + p).ToArray()) + "; echo END";
            var r = Adb(15, false, "shell", cmd);
            var v = r.Output.Split('\n').Select(l => l.Trim()).ToList();
            int end = v.IndexOf("END");
            if (!r.Ok || end != Props.Length) return;
            Func<int, string> at = i => v[i].Length > 0 ? v[i] : null;
            st.Product = at(0);
            st.Unlocked = DeviceParse.UnlockedFromProps(at(4), at(5), at(6));
            if (st.Mode != PhoneMode.Android) return;
            st.Build = at(1);
            if (at(2) != null) st.Os = "LineageOS " + at(2);
            else if (at(3) != null) st.Os = "MIUI " + (at(1) ?? at(3));
        }

        /// <summary>A new adb server: the phone asks "Allow USB debugging?" again.</summary>
        public void RestartAdb()
        {
            Need();
            log.Line("> adb kill-server; adb start-server");
            Adb(15, true, "kill-server");
            Adb(30, true, "start-server");
            known.Clear();
            log.Line("adb restarted: unlock the phone's screen and look for the prompt.");
        }

        /// <summary>Waits for the phone in a mode. With backToAndroid it returns
        /// early when the phone went away and came back in Android (a restart
        /// the bootloader ignored); the caller checks the mode.</summary>
        DeviceState WaitFor(PhoneMode want, int seconds, string hint, bool backToAndroid = false)
        {
            var sw = Stopwatch.StartNew();
            bool gone = false, offered = false;
            UsbSeen usb = null;
            while (sw.Elapsed.TotalSeconds < seconds)
            {
                var st = Detect();
                if (st.Mode == want) return st;
                if (st.Mode == PhoneMode.Several) throw new FlashException("More than one phone is connected: connect only the one to flash.");
                if (st.Mode == PhoneMode.None)
                {
                    gone = true;
                    if (st.Usb != null && st.Usb.NoDriver)
                    {
                        usb = st.Usb;
                        if (!offered && FixDriver != null)
                        {
                            offered = true;
                            log.Line("Windows sees the phone (" + usb.Name + ", USB ID " + usb.UsbId + ") but has no driver for it.");
                            if (FixDriver(usb)) { sw.Restart(); continue; }
                        }
                    }
                }
                else if (backToAndroid && gone && (st.Mode == PhoneMode.Android || st.Mode == PhoneMode.Unauthorized))
                    return st;
                log.Progress("Waiting for the phone (" + hint + "): " + (int)sw.Elapsed.TotalSeconds + " s");
                Sleep(2000);
            }
            if (usb != null)
                throw new FlashException("Windows sees the phone (USB ID " + usb.UsbId + ") but has no driver for it, so the app can't reach it. Click \"Install driver\" in the main window, then try again.");
            if (want == PhoneMode.Fastboot)
                throw new FlashException("The phone did not show up in fastboot mode. Power it off, hold Volume Down + Power until FASTBOOT shows, connect it, and try again.");
            throw new FlashException("The phone did not show up (" + hint + ").");
        }

        /// <summary>From Android (or a recovery) into fastboot mode. Builds whose
        /// kernel doesn't tell the bootloader start Android again: then the
        /// user starts fastboot mode with the keys.</summary>
        DeviceState RebootToFastboot()
        {
            log.Line("> adb reboot bootloader");
            Adb(30, true, "reboot", "bootloader");
            known.Clear();
            var st = WaitFor(PhoneMode.Fastboot, 150, "restarting into fastboot", true);
            if (st.Mode == PhoneMode.Fastboot) return st;
            log.Line("The phone started Android again instead of fastboot mode.");
            Tell("The phone restarted into Android instead of fastboot mode (it can't be sent there by command).\n\n" +
                 "Start fastboot mode by hand: power the phone off, then hold Volume Down + Power until FASTBOOT shows. " +
                 "Leave the cable connected: the app waits for it (10 minutes).");
            log.Line("Waiting for fastboot mode: power the phone off, then hold Volume Down + Power.");
            return WaitFor(PhoneMode.Fastboot, 600, "fastboot mode: Volume Down + Power");
        }

        /// <summary>The phone in fastboot mode, checked: cezanne, unlocked.</summary>
        public DeviceState EnsureFastboot()
        {
            var st = Detect();
            switch (st.Mode)
            {
                case PhoneMode.Several:
                    throw new FlashException("More than one phone is connected: connect only the one to flash.");
                case PhoneMode.Unauthorized:
                    throw new FlashException("USB debugging is not allowed on the phone yet: accept the prompt on its screen (tick \"Always allow\"), or start fastboot by hand: power off, then hold Volume Down + Power.");
                case PhoneMode.Offline:
                    throw new FlashException("The phone is connected but offline: unplug it, plug it in again and retry.");
                case PhoneMode.Fastboot:
                    break;
                case PhoneMode.None:
                    log.Line("Waiting for the phone in fastboot mode: power it off, hold Volume Down + Power until the FASTBOOT screen shows, and connect it.");
                    st = WaitFor(PhoneMode.Fastboot, 600, "fastboot mode");
                    break;
                default:
                    if (st.Product != null && !st.IsCezanne)
                        throw new FlashException("This phone is \"" + st.Product + "\", not a Redmi K30 Ultra (cezanne). Nothing was written.");
                    if (st.Unlocked == "no")
                        throw new FlashException("The bootloader is locked (the phone says so). Unlock it first with Xiaomi's Mi Unlock tool; nothing can be flashed before that.");
                    log.Line("Restarting the phone into fastboot mode");
                    st = RebootToFastboot();
                    break;
            }
            // asked again right before writing; the bootloader may need a
            // moment before it answers getvar
            st = Detect(true);
            for (int i = 0; st.Product == null && i < 5; i++)
            {
                Sleep(1000);
                st = Detect(true);
            }
            if (st.Mode != PhoneMode.Fastboot || st.Product == null)
                throw new FlashException("The bootloader does not answer. Unplug the phone, plug it in again and retry.");
            if (!st.IsCezanne)
                throw new FlashException("This phone is \"" + st.Product + "\", not a Redmi K30 Ultra (cezanne). Nothing was written.");
            if (st.Unlocked == "no")
                throw new FlashException("The bootloader is locked. Unlock it first with Xiaomi's Mi Unlock tool; nothing can be flashed before that.");
            if (st.Unlocked == null && !Ask("The bootloader did not say whether it is unlocked. On a locked phone the flashing fails and nothing is written.\n\nContinue?"))
                throw new OperationCanceledException();
            log.Line("Phone: " + st.Describe());
            return st;
        }

        // ---------------------------------------------------------------- fastboot steps

        void Flash(string partition, string file, params string[] options)
        {
            Token.ThrowIfCancellationRequested();
            var args = new List<string>(options) { "flash", partition, file };
            log.Line("> fastboot " + string.Join(" ", options.Concat(new[] { "flash", partition, Path.GetFileName(file) }).ToArray()));
            var r = Fb(0, true, args.ToArray());
            if (Failed(r))
                throw new FlashException("Writing " + partition + " failed (see the log). The phone is still in fastboot mode: fix the cause and run this again.");
        }

        void Erase(string partition)
        {
            log.Line("> fastboot erase " + partition);
            Fb(120, true, "erase", partition);   // errors are fine: the zero image follows
        }

        void RecoveryByKeys()
        {
            Tell("The bootloader can't start the recovery by command.\n\nPress and HOLD Volume Up on the phone now, then click OK. The phone restarts; keep holding Volume Up until the recovery shows.");
            Fb(30, true, "reboot");
        }

        void StartRecoveryFromFastboot()
        {
            log.Line("> fastboot reboot recovery");
            var r = Fb(30, true, "reboot", "recovery");
            if (Failed(r)) RecoveryByKeys();
        }

        public void Reboot(string target)
        {
            var st = Detect();
            if (st.Mode == PhoneMode.Fastboot)
            {
                if (target == "recovery") { StartRecoveryFromFastboot(); return; }
                log.Line(target == "system" ? "> fastboot reboot" : "> fastboot reboot " + target);
                var r = target == "system" ? Fb(30, true, "reboot") : Fb(30, true, "reboot", target);
                if (Failed(r)) throw new FlashException("The restart failed: see the log.");
            }
            else if (st.IsAdb && target == "bootloader")
            {
                RebootToFastboot();
                log.Line("The phone is in fastboot mode.");
            }
            else if (st.IsAdb)
            {
                log.Line(target == "system" ? "> adb reboot" : "> adb reboot " + target);
                var r = target == "system" ? Adb(30, true, "reboot") : Adb(30, true, "reboot", target);
                if (!r.Ok) throw new FlashException("The restart failed: see the log.");
            }
            else throw new FlashException("No phone to restart: " + st.Describe());
            known.Clear();
        }

        // ---------------------------------------------------------------- recovery

        public void FlashRecovery(PackageInfo pkg, bool startIt, string vbmeta)
        {
            if (pkg.Kind != PackageKind.RecoveryImage) throw new FlashException(pkg.Describe());
            string img = pkg.Path;
            if (pkg.ZipEntry != null)
            {
                string dir = Path.Combine(tools.Base, "recovery-from-zip");
                Directory.CreateDirectory(dir);
                img = Path.Combine(dir, "recovery.img");   // the name in the zip may be garbled (Chinese packs)
                log.Line("Taking the recovery image out of the zip");
                using (var z = ZipFile.OpenRead(pkg.Path))
                    z.GetEntry(pkg.ZipEntry).ExtractToFile(img, true);
            }
            if (vbmeta != null && !Packages.FileHasMagic(vbmeta, "AVB0"))
                throw new FlashException("The vbmeta file is not a vbmeta image.");
            EnsureFastboot();
            string sz = DeviceParse.GetVar(Fb(10, false, "getvar", "partition-size:recovery").Output, "partition-size:recovery");
            long size = DeviceParse.Size(sz), len = new FileInfo(img).Length;
            if (size > 0 && len > size)
                throw new FlashException("The image (" + len + " bytes) is larger than the phone's recovery partition (" + size + " bytes): it is not a recovery for this phone. Nothing was written.");
            Flash("recovery", img);
            if (vbmeta != null) Flash("vbmeta", vbmeta, "--disable-verity", "--disable-verification");
            known.Clear();
            if (startIt)
            {
                StartRecoveryFromFastboot();
                log.Line("Done. The phone starts the new recovery.");
            }
            else log.Line("Done. The phone stays in fastboot mode.");
        }

        // ---------------------------------------------------------------- LineageOS

        public void InstallLineage(PackageInfo pkg, bool keepData)
        {
            if (pkg.Kind == PackageKind.LineageRecovery) { Sideload(pkg); return; }
            if (pkg.Kind != PackageKind.LineageFastboot) throw new FlashException(pkg.Describe());
            string dir = pkg.Dir;
            string dest = pkg.IsArchive ? Packages.UnpackDir(pkg.Path) : null;
            if (pkg.IsArchive) dir = Unpack(pkg.Path, dest);
            log.Line("Checking the images");
            try { Packages.VerifySums(dir, log, Token); }
            catch (FlashException) when (pkg.IsArchive)
            {
                // a copy unpacked before (kept by its size) is damaged: once more from the zip
                log.Line("The unpacked copy doesn't match: unpacking the zip again");
                Directory.Delete(dest, true);
                dir = Unpack(pkg.Path, dest);
                Packages.VerifySums(dir, log, Token);
            }
            string boot = Path.Combine(dir, "boot.img"), super = Path.Combine(dir, "super.img");
            if (!Packages.FileHasMagic(boot, "ANDROID!")) throw new FlashException("boot.img is not a boot image.");

            EnsureFastboot();
            Flash("boot", boot);
            Flash("super", super);
            if (keepData) log.Line("User data kept (as asked).");
            else
            {
                // as flash-all.bat: erase, then zero the start of each (Android formats them)
                var parts = new[] { "userdata", "metadata", "cache" };
                foreach (var p in parts) Erase(p);
                foreach (var p in parts)
                {
                    string zero = Path.Combine(dir, "zero-" + p + ".img");
                    if (File.Exists(zero)) Flash(p, zero);
                    else log.Line("(no zero-" + p + ".img in the package: " + p + " only erased)");
                }
            }
            log.Line("> fastboot reboot");
            Fb(30, true, "reboot");
            known.Clear();
            log.Line("Done. The first start takes a few minutes: the bootloader's \"unlocked\" warning, the Redmi logo, then the LineageOS animation and the setup wizard.");
        }

        string Unpack(string zip, string dest)
        {
            log.Line("Unpacking " + Path.GetFileName(zip) + " to " + dest);
            Packages.ExtractZip(zip, dest, log, Token);
            string dir = Packages.FindDirWith(dest, 2, "boot.img", "super.img");
            if (dir == null) throw new FlashException("The unpacked package has no boot.img and super.img.");
            return dir;
        }

        void Sideload(PackageInfo pkg)
        {
            var st = Detect();
            if (st.Mode == PhoneMode.Several) throw new FlashException("More than one phone is connected: connect only the one to flash.");
            if (st.Mode != PhoneMode.Sideload)
            {
                if (st.Mode == PhoneMode.Android || st.Mode == PhoneMode.Fastboot)
                {
                    if (!Ask("The recovery package is installed from TWRP or OrangeFox. Restart the phone into its recovery now?\n\n(MIUI's own recovery can't install it: use the fastboot package then.)"))
                        throw new OperationCanceledException();
                    if (st.Mode == PhoneMode.Android) { log.Line("> adb reboot recovery"); Adb(30, true, "reboot", "recovery"); }
                    else StartRecoveryFromFastboot();
                }
                log.Line("On the phone, start ADB sideload: OrangeFox: Menu > ADB & Sideload > swipe; TWRP: Advanced > ADB Sideload > swipe. Leave the wipe options there unticked.");
                st = WaitFor(PhoneMode.Sideload, 900, "ADB sideload in the recovery");
            }
            log.Line("Sending " + Path.GetFileName(pkg.Path) + " to the recovery (about ten minutes)");
            var r = Adb(0, true, "sideload", pkg.Path);
            if (!r.Ok)
            {
                if (r.Output.Contains("Total xfer")) log.Line("adb reported an error after the transfer: check the phone's screen.");
                else throw new FlashException("Sending the package failed: see the log and the phone's screen.");
            }
            known.Clear();
            Tell("Check the phone's screen: the installer must end with \"Installed.\".\n\nThen, on the phone: Wipe > Format Data > type yes. This is required: LineageOS can't start with the old data.\n\nThen Reboot > System. If the recovery offers to install its app or to patch anything, decline.");
            log.Line("Sent. Next on the phone: Format Data, then Reboot > System.");
        }

        // ---------------------------------------------------------------- MIUI

        static string Script(string dir, string name)
        {
            string f = Path.Combine(dir, name + (Runner.IsWindows ? ".bat" : ".sh"));
            return File.Exists(f) ? f : null;
        }

        public void FlashMiui(PackageInfo pkg, bool keepData)
        {
            if (pkg.Kind != PackageKind.MiuiFastboot) throw new FlashException(pkg.Describe());
            string dir = pkg.Dir;
            string bat = Runner.IsWindows ? "flash_all.bat" : "flash_all.sh";
            if (pkg.IsArchive)
            {
                string dest = Packages.UnpackDir(pkg.Path);
                string found = Directory.Exists(dest) ? Packages.FindDirWith(dest, 3, bat, "images") : null;
                if (found != null) log.Line("Using the ROM unpacked before: " + found);
                else
                {
                    log.Line("Unpacking " + Path.GetFileName(pkg.Path) + " to " + dest + " (several minutes)");
                    if (pkg.Path.EndsWith(".zip", StringComparison.OrdinalIgnoreCase)) Packages.ExtractZip(pkg.Path, dest, log, Token);
                    else Packages.ExtractTar(pkg.Path, dest, log, Token);
                    found = Packages.FindDirWith(dest, 3, bat, "images");
                    if (found == null) throw new FlashException("The archive has no " + bat + " with an images folder: not a MIUI fastboot ROM.");
                }
                var chk = Packages.CheckMiuiDir(new PackageInfo { Path = pkg.Path }, found);
                if (chk.Problem != null) throw new FlashException(chk.Problem);
                dir = found;
            }
            // never flash_all_lock: relocking a modified phone can leave it unbootable
            string script = keepData
                ? (Script(dir, "flash_all_except_storage") ?? Script(dir, "flash_all_except_data_storage"))
                : Script(dir, "flash_all");
            if (script == null)
                throw new FlashException("The ROM has no " + (keepData ? "flash_all_except_storage" : "flash_all") + " script.");

            EnsureFastboot();
            log.Line("Running " + Path.GetFileName(script) + " from the ROM (several minutes; the phone restarts at the end)");
            ProcResult r;
            if (Runner.IsWindows)
                r = Runner.RunRaw(Environment.GetEnvironmentVariable("ComSpec") ?? "cmd.exe", "/s /c \"\"" + script + "\"\"",
                    log, Token, 0, true, dir, tools.Dir);
            else
                r = Runner.Run("bash", new[] { script }, log, Token, 0, true, dir, tools.Dir);
            if (r.Cancelled) throw new OperationCanceledException();
            known.Clear();
            if (!r.Ok)
                throw new FlashException("The ROM's flash script stopped with an error (exit code " + r.ExitCode + "): see the log. If the phone is still in fastboot mode, leave it there and run this again.");
            log.Line("Done. The phone restarts into MIUI; the first start takes a few minutes.");
        }
    }
}
