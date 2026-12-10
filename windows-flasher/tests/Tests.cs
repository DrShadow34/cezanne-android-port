using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Threading;

namespace CezanneFlasher
{
    // Linux harness for the core: fake adb / fastboot (bash) record their calls
    // and play a phone; the flows must issue exactly the expected commands.
    static class Tests
    {
        static int failed, passed;
        static string root, calls;

        sealed class TestLog : ILog
        {
            public readonly List<string> Lines = new List<string>();
            public readonly List<string> Progress = new List<string>();
            public void Line(string t) { lock (Lines) Lines.Add(t); }
            void ILog.Progress(string t) { lock (Progress) Progress.Add(t); }
        }

        static void Check(bool ok, string what)
        {
            if (ok) { passed++; Console.WriteLine("ok   " + what); }
            else { failed++; Console.WriteLine("FAIL " + what); }
        }

        static void Throws<T>(Action a, string what) where T : Exception
        {
            try { a(); Check(false, what + " (no exception)"); }
            catch (T e) { Check(true, what + ": " + e.Message); }
            catch (Exception e) { Check(false, what + " (" + e.GetType().Name + ": " + e.Message + ")"); }
        }

        // ---- by hand only (dotnet run -- --live-miui): a few seconds of the real
        // download from Xiaomi, stopped, continued, stopped; then deleted
        static int LiveMiui()
        {
            string dir = Path.Combine(Path.GetTempPath(), "miui-live-" + Guid.NewGuid().ToString("N"));
            var log = new TestLog();
            var rom = MiuiRoms.Latest;
            string part = Path.Combine(dir, rom.File + ".part");
            try
            {
                for (int round = 0; round < 2; round++)
                {
                    using (var c = new CancellationTokenSource(6000))
                        try { MiuiRoms.Download(rom, dir, MiuiRoms.Mirrors, log, c.Token, true); }
                        catch (OperationCanceledException) { }
                    Console.WriteLine("round " + round + ": .part " + (File.Exists(part) ? new FileInfo(part).Length : 0) + " bytes");
                }
                foreach (var l in log.Lines) Console.WriteLine("  " + l);
                lock (log.Progress) Console.WriteLine("  last progress: " + log.Progress.LastOrDefault());
                return 0;
            }
            finally { try { Directory.Delete(dir, true); } catch (Exception) { } }
        }

        // ---- MIUI download: a local server playing Xiaomi's mirrors
        static void MiuiDownloadTests(string dir)
        {
            var all = MiuiRoms.All;
            Check(all.Length == 17 && MiuiRoms.Latest.Version == DeviceState.LineageFirmware, "MIUI list: 17 stable fastboot ROMs, the newest is LineageOS's firmware");
            Check(all.All(r => r.Md5.Length == 32 && r.File.Contains("_" + r.Md5.Substring(0, 10) + ".tgz") && r.File.StartsWith("cezanne_images_" + r.Version + "_")),
                "  every file name carries its version and MD5");
            Check(all.Zip(all.Skip(1), (x1, x2) => string.CompareOrdinal(x1.Date, x2.Date) > 0).All(x => x), "  newest first");
            Check(MiuiRoms.Latest.Miui == "MIUI 14" && all.First(r => r.Version.StartsWith("V12.5")).Miui == "MIUI 12.5" && all.Last().Miui == "MIUI 12", "  MIUI names: " + MiuiRoms.Latest.Label);
            Check(MiuiRoms.Url(MiuiRoms.Latest, MiuiRoms.Mirrors[0]) == "https://cdnorg.d.miui.com/V14.0.5.0.SJNCNXM/" + MiuiRoms.Latest.File, "  URL");

            var data = new byte[3 << 20];
            new Random(7).NextBytes(data);
            string md5;
            using (var m = MD5.Create()) md5 = BitConverter.ToString(m.ComputeHash(data)).Replace("-", "").ToLowerInvariant();
            var rom = new MiuiRom { Version = "V99.0.0.0.TEST", Android = "12", Date = "2099-01-01", File = "cezanne_images_TEST.tgz", Md5 = md5, Size = data.Length };
            var reqs = new List<string>();
            int port;
            { var t = new System.Net.Sockets.TcpListener(System.Net.IPAddress.Loopback, 0); t.Start(); port = ((System.Net.IPEndPoint)t.LocalEndpoint).Port; t.Stop(); }
            string b = "http://127.0.0.1:" + port;
            var http = new System.Net.HttpListener();
            http.Prefixes.Add(b + "/");
            http.Start();
            System.Threading.Tasks.Task.Run(() =>
            {
                while (http.IsListening)
                {
                    System.Net.HttpListenerContext c;
                    try { c = http.GetContext(); } catch (Exception) { break; }
                    System.Threading.Tasks.Task.Run(() => Serve(c, data, reqs));
                }
            });
            var log = new TestLog();
            string file = Path.Combine(dir, rom.File);
            try
            {
                string got = MiuiRoms.Download(rom, dir, new[] { b + "/bad", b + "/ok" }, log, CancellationToken.None);
                Check(got == file && File.ReadAllBytes(got).SequenceEqual(data) && reqs.Count == 2 && reqs[0].StartsWith("/bad/"),
                    "MIUI download: a mirror answering 503 is skipped");
                Check(log.Lines.Any(l => l.StartsWith("MD5 matches")) && !File.Exists(file + ".part"), "  checked, the .part renamed");

                reqs.Clear();
                MiuiRoms.Download(rom, dir, new[] { b + "/bad" }, log, CancellationToken.None);
                Check(reqs.Count == 0, "  downloaded before: only checked again");

                File.Delete(file); reqs.Clear();
                MiuiRoms.Download(rom, dir, new[] { b + "/cut", b + "/ok" }, log, CancellationToken.None);
                Check(File.ReadAllBytes(file).SequenceEqual(data) && reqs.Count == 2 && reqs[1] == "/cut/V99.0.0.0.TEST/cezanne_images_TEST.tgz bytes=" + (data.Length / 2) + "-",
                    "  cut off halfway: continued from there (same mirror, a range)\n       " + string.Join("\n       ", reqs.ToArray()));

                File.Delete(file); reqs.Clear();
                using (var c = new CancellationTokenSource(700))
                    Throws<OperationCanceledException>(() => MiuiRoms.Download(rom, dir, new[] { b + "/slow" }, log, c.Token), "  stopped");
                long kept = File.Exists(file + ".part") ? new FileInfo(file + ".part").Length : 0;
                Check(kept > 0 && kept < data.Length && !File.Exists(file), "  the .part is kept (" + kept + " bytes)");
                reqs.Clear();
                MiuiRoms.Download(rom, dir, new[] { b + "/ok" }, log, CancellationToken.None);
                Check(File.ReadAllBytes(file).SequenceEqual(data) && reqs.Count == 1 && reqs[0].EndsWith("bytes=" + kept + "-"), "  the next run continues it");

                File.Delete(file);
                File.WriteAllBytes(file + ".part", data.Take(1000).ToArray());
                reqs.Clear();
                MiuiRoms.Download(rom, dir, new[] { b + "/norange" }, log, CancellationToken.None);
                Check(File.ReadAllBytes(file).SequenceEqual(data), "  a server ignoring the range: from the start");

                File.Delete(file);
                var bad = new MiuiRom { Version = rom.Version, Android = "12", Date = rom.Date, File = rom.File, Md5 = new string('0', 32), Size = rom.Size };
                Throws<FlashException>(() => MiuiRoms.Download(bad, dir, new[] { b + "/ok" }, log, CancellationToken.None), "  a wrong MD5 refused");
                Check(!File.Exists(file) && !File.Exists(file + ".part"), "  and deleted");

                File.Delete(file); reqs.Clear(); log.Lines.Clear();
                MiuiRoms.Download(rom, dir, new[] { b + "/bad", b + "/slow", b + "/ok" }, log, CancellationToken.None, true);
                var after = reqs.Where(r => !r.Contains("bytes=0-")).ToList();
                Check(File.ReadAllBytes(file).SequenceEqual(data) && reqs.Count(r => r.Contains("bytes=0-")) == 3 && after.Count == 1 && after[0].StartsWith("/ok/"),
                    "  fastest first: measured, then from the fast one\n       " + log.Lines.FirstOrDefault(l => l.StartsWith("Xiaomi's servers")));

                // fast when measured, then a trickle: measured again, on from the other one
                File.Delete(file); reqs.Clear(); log.Lines.Clear();
                MiuiRoms.SlowWindowMs = 300; MiuiRoms.ReprobeMs = 0;
                try { MiuiRoms.Download(rom, dir, new[] { b + "/ok2", b + "/fade" }, log, CancellationToken.None, true); }
                finally { MiuiRoms.SlowWindowMs = 30000; MiuiRoms.ReprobeMs = 120000; }
                Check(File.ReadAllBytes(file).SequenceEqual(data) && log.Lines.Any(l => l.Contains("got slow")) &&
                      reqs.Last().StartsWith("/ok2/") && reqs.Last().Contains("bytes=") && !reqs.Last().Contains("bytes=0-"),
                    "  a mirror that gets slow: measured again, continued from the faster one");

                File.Delete(file); reqs.Clear();
                Throws<FlashException>(() => MiuiRoms.Download(rom, dir, new[] { b + "/bad", b + "/bad2" }, log, CancellationToken.None), "  every mirror failing: gives up");
                Check(reqs.Count == 4, "  after two rounds (" + reqs.Count + " requests)");
            }
            finally { http.Stop(); }
        }

        static void Serve(System.Net.HttpListenerContext c, byte[] data, List<string> reqs)
        {
            string path = c.Request.Url.AbsolutePath, range = c.Request.Headers["Range"];
            lock (reqs) reqs.Add(path + (range != null ? " " + range : ""));
            var resp = c.Response;
            try
            {
                if (path.StartsWith("/bad")) { resp.StatusCode = 503; resp.Close(); return; }
                // ok2: slower to answer a measurement than the first answer of fade
                if (path.StartsWith("/ok2") && range != null && !range.EndsWith("-")) Thread.Sleep(400);
                int fadeCount;
                lock (reqs) fadeCount = reqs.Count(r => r.StartsWith("/fade"));
                if (path.StartsWith("/fade") && fadeCount > 1)
                {
                    // after its first answer: 4 KB every 50 ms
                    long f0 = range != null ? long.Parse(range.Substring(6).Split('-')[0]) : 0;
                    if (range != null) { resp.StatusCode = 206; resp.Headers["Content-Range"] = "bytes " + f0 + "-" + (data.Length - 1) + "/" + data.Length; }
                    resp.ContentLength64 = data.Length - f0;
                    for (long i = f0; i < data.Length; i += 4096)
                    {
                        resp.OutputStream.Write(data, (int)i, (int)Math.Min(4096, data.Length - i));
                        resp.OutputStream.Flush();
                        Thread.Sleep(50);
                    }
                    resp.Close();
                    return;
                }
                long from = 0;
                if (range != null && !path.StartsWith("/norange") && range.StartsWith("bytes="))
                {
                    var fromTo = range.Substring(6).Split('-');
                    from = long.Parse(fromTo[0]);
                    if (fromTo.Length > 1 && fromTo[1].Length > 0 && long.Parse(fromTo[1]) < data.Length - 1)
                    {
                        // a probe (bytes=0-N): that part only
                        int len = (int)(long.Parse(fromTo[1]) - from + 1);
                        resp.StatusCode = 206;
                        resp.ContentLength64 = len;
                        resp.OutputStream.Write(data, (int)from, len);
                        resp.Close();
                        return;
                    }
                    resp.StatusCode = 206;
                    resp.Headers["Content-Range"] = "bytes " + from + "-" + (data.Length - 1) + "/" + data.Length;
                }
                resp.ContentLength64 = data.Length - from;
                var o = resp.OutputStream;
                int half = data.Length / 2;
                bool firstCut = path.StartsWith("/cut") && from == 0;
                if (firstCut || path.StartsWith("/slow"))
                {
                    o.Write(data, (int)from, half - (int)from);
                    o.Flush();
                    if (firstCut) { resp.Abort(); return; }
                    Thread.Sleep(3000);
                    o.Write(data, half, data.Length - half);
                }
                else o.Write(data, (int)from, data.Length - (int)from);
                resp.Close();
            }
            catch (Exception) { try { resp.Abort(); } catch (Exception) { } }
        }

        const string FakeFastboot = @"#!/bin/bash
D=$(cd ""$(dirname ""$0"")/.."" && pwd)
echo ""fastboot $*"" >> ""$D/calls.log""
mode=$(cat ""$D/mode"")
opts=()
while [[ ""$1"" == --* ]]; do opts+=(""$1""); shift; done
case ""$1"" in
devices) [ ""$mode"" = fastboot ] && printf 'FAKE123\tfastboot\n'; exit 0;;
--version) echo 'fastboot version 35.0.2-12147458'; exit 0;;
getvar)
  case ""$2"" in
  product) echo ""product: ${FAKE_PRODUCT:-cezanne}"" >&2;;
  unlocked) [ -n ""$FAKE_NO_UNLOCKED_VAR"" ] && echo 'getvar:unlocked FAILED (remote: unknown)' >&2 || echo ""unlocked: ${FAKE_UNLOCKED:-yes}"" >&2;;
  partition-size:recovery) echo 'partition-size:recovery: 0x4000000' >&2;;
  esac
  echo 'Finished. Total time: 0.001s' >&2; exit 0;;
oem) [ ""$2"" = device-info ] && printf '(bootloader) Device unlocked: %s\nOKAY\n' ""${FAKE_DEVINFO:-true}"" >&2; exit 0;;
reboot)
  if [ ""$2"" = recovery ]; then echo ""FAILED (remote: 'unknown command')"" >&2; exit 1; fi
  if [ ""$2"" = bootloader ]; then echo fastboot > ""$D/mode""; else echo android > ""$D/mode""; fi
  echo 'Rebooting' >&2; exit 0;;
flash)
  [ -f ""$3"" ] || { echo ""error: cannot load '$3'"" >&2; exit 1; }
  [ -n ""$FAKE_FAIL_FLASH"" ] && [ ""$2"" = ""$FAKE_FAIL_FLASH"" ] && { echo ""FAILED (remote: 'write error')"" >&2; exit 1; }
  printf ""Sending '%s' (%d KB)   OKAY\nWriting '%s'   OKAY\nFinished. Total time: 0.1s\n"" ""$2"" $(( $(stat -c %s ""$3"") / 1024 )) ""$2"" >&2; exit 0;;
erase) printf ""Erasing '%s'   OKAY\n"" ""$2"" >&2; exit 0;;
esac
exit 0
";

        const string FakeAdb = @"#!/bin/bash
D=$(cd ""$(dirname ""$0"")/.."" && pwd)
echo ""adb $*"" >> ""$D/calls.log""
mode=$(cat ""$D/mode"")
case ""$1"" in
devices) echo 'List of devices attached'
  case $mode in gone0) echo android > ""$D/mode""; printf 'FAKE123\tdevice\n';; gone*) echo gone$(( ${mode#gone} - 1 )) > ""$D/mode"";; android) printf 'FAKE123\tdevice\n';; recovery) printf 'FAKE123\trecovery\n';; sideload) printf 'FAKE123\tsideload\n';; unauthorized) printf 'FAKE123\tunauthorized\n';; esac
  echo; exit 0;;
kill-server) exit 0;;
shell) getprop() { case ""$1"" in
    ro.product.device) echo ""${FAKE_PRODUCT:-cezanne}"";;
    ro.build.version.incremental) echo ""${FAKE_INCREMENTAL:-V14.0.5.0.SJNCNXM}"";;
    ro.miui.ui.version.name) [ -z ""$FAKE_LINEAGE"" ] && echo V140 || echo;;
    ro.lineage.version) echo ""$FAKE_LINEAGE"";;
    ro.boot.vbmeta.device_state) echo ""${FAKE_VBSTATE-unlocked}"";;
    ro.boot.verifiedbootstate) echo ""${FAKE_VBOOT:-orange}"";;
    *) echo;; esac; }
  eval ""$2""; exit 0;;
reboot) case ""$2"" in bootloader) [ -n ""$FAKE_IGNORE_BOOTLOADER"" ] && echo gone2 > ""$D/mode"" || echo fastboot > ""$D/mode"";; recovery) echo recovery > ""$D/mode"";; *) echo android > ""$D/mode"";; esac; exit 0;;
sideload) for p in 10 50 100; do printf ""serving: '%s'  (~%d%%)    \r"" ""$(basename ""$2"")"" $p >&2; sleep 0.05; done
  printf '\nTotal xfer: 1.00x\n'; echo recovery > ""$D/mode""; exit 0;;
esac
exit 0
";

        static void Mode(string m) { File.WriteAllText(Path.Combine(root, "mode"), m + "\n"); }
        static List<string> Calls()
        {
            return File.Exists(calls) ? File.ReadAllLines(calls).ToList() : new List<string>();
        }
        static void ResetCalls() { if (File.Exists(calls)) File.Delete(calls); }
        // the writes: flash / erase / reboot, partition and file name
        static List<string> Writes()
        {
            return Calls().Where(c => c.StartsWith("fastboot ") && (c.Contains(" flash ") || c.Contains(" erase ") || c.Contains(" reboot")))
                .Select(c => string.Join(" ", c.Split(' ').Select(w => w.Contains("/") ? Path.GetFileName(w) : w).ToArray())).ToList();
        }

        static void Write(string file, byte[] data) { Directory.CreateDirectory(Path.GetDirectoryName(file)); File.WriteAllBytes(file, data); }
        static byte[] Bytes(string magic, int size)
        {
            var b = new byte[size];
            new Random(size).NextBytes(b);
            Encoding.ASCII.GetBytes(magic).CopyTo(b, 0);
            return b;
        }
        static string Sha(string f)
        {
            using (var s = SHA256.Create()) using (var fs = File.OpenRead(f))
                return BitConverter.ToString(s.ComputeHash(fs)).Replace("-", "").ToLowerInvariant();
        }
        static void Sh(string cmd)
        {
            var p = Process.Start(new ProcessStartInfo("bash", "-c " + Runner.Quote(cmd)) { UseShellExecute = false });
            p.WaitForExit();
            if (p.ExitCode != 0) throw new Exception("shell failed: " + cmd);
        }

        static string LineageFastbootDir(string parent)
        {
            string d = Path.Combine(parent, "lineage-24.0-20261126-UNOFFICIAL-cezanne-fastboot");
            Write(Path.Combine(d, "boot.img"), Bytes("ANDROID!", 300000));
            Write(Path.Combine(d, "super.img"), Bytes("\u003a\u00ff\u0026\u00ed", 900000));
            foreach (var p in new[] { "userdata", "metadata", "cache" }) Write(Path.Combine(d, "zero-" + p + ".img"), new byte[4096]);
            File.WriteAllText(Path.Combine(d, "flash-all.bat"), "@echo off\r\n");
            File.WriteAllText(Path.Combine(d, "README.txt"), "LineageOS 24\nVersion  24.0-20261126-UNOFFICIAL-cezanne\nBuilt  x\n");
            File.WriteAllText(Path.Combine(d, "SHA256SUMS"),
                Sha(Path.Combine(d, "boot.img")) + "  boot.img\n" + Sha(Path.Combine(d, "super.img")) + "  super.img\n");
            return d;
        }

        static string MiuiDir(string parent, string product)
        {
            string d = Path.Combine(parent, "cezanne_images_V14.0.5.0.SJNCNXM_20230113.0000.00_12.0_cn");
            Write(Path.Combine(d, "images", "boot.img"), Bytes("ANDROID!", 1000));
            Write(Path.Combine(d, "images", "super.img"), Bytes("SUPER", 2000));
            string check = "fastboot $* getvar product 2>&1 | grep \"^product: *" + product + "\" || exit 1\n";
            File.WriteAllText(Path.Combine(d, "flash_all.sh"), check + "fastboot $* flash boot `dirname $0`/images/boot.img || exit 1\nfastboot $* flash super `dirname $0`/images/super.img || exit 1\nfastboot $* erase userdata\nfastboot $* reboot\n");
            File.WriteAllText(Path.Combine(d, "flash_all_except_storage.sh"), check + "fastboot $* flash boot `dirname $0`/images/boot.img || exit 1\nfastboot $* reboot\n");
            File.WriteAllText(Path.Combine(d, "flash_all_lock.sh"), "fastboot $* flashing lock\n");
            File.WriteAllText(Path.Combine(d, "flash_all.bat"), "fastboot %* getvar product 2>&1 | findstr /r /c:\"^product: *" + product + "\" || exit /B 1\r\n");
            return d;
        }

        static int Main(string[] argv)
        {
            if (argv.Length > 0 && argv[0] == "--live-miui") return LiveMiui();
            if (argv.Length > 1 && argv[0] == "--inspect-recovery")
            {
                var pi = Packages.InspectRecovery(argv[1]);
                Console.WriteLine(pi.Kind + ": " + (pi.Problem ?? pi.Describe()));
                return 0;
            }
            root = Path.Combine(Path.GetTempPath(), "czf-test-" + Guid.NewGuid().ToString("N").Substring(0, 8));
            calls = Path.Combine(root, "calls.log");
            Directory.CreateDirectory(Path.Combine(root, "platform-tools"));
            foreach (var t in new[] { new[] { "fastboot", FakeFastboot }, new[] { "adb", FakeAdb } })
            {
                string f = Path.Combine(root, "platform-tools", t[0]);
                File.WriteAllText(f, t[1].Replace("\r\n", "\n"));
                Sh("chmod +x " + Runner.Quote(f));
            }
            var tools = new Tools(root);
            var log = new TestLog();
            int tells = 0;
            var asked = new List<string>();
            bool answer = true;
            var fl = new Flasher(tools, log) { Ask = q => { asked.Add(q); return answer; }, Tell = m => tells++ };
            var ct = CancellationToken.None;
            DeviceState st0;
            try
            {
                // ---- Runner
                var args = new[] { "plain", "with space", "quote\"inside", "trail\\", "back\\\\slash \"q\" end", "" };
                var r = Runner.Run("printf", new[] { "%s|\\n" }.Concat(args).ToArray(), null, ct, 10, false);
                Check(r.Output.TrimEnd('\n') == string.Join("|\n", args) + "|", "argument quoting round trip");
                var pl = new TestLog();
                r = Runner.Run("bash", new[] { "-c", "printf 'a\\rb\\r\\nc\\n'; printf 'err\\n' >&2; exit 3" }, pl, ct, 10, true);
                Check(r.ExitCode == 3, "exit code");
                Check(pl.Progress.Contains("a") && pl.Progress.Contains("b"), "progress lines (\\r)");
                Check(pl.Lines.Contains("b") && pl.Lines.Contains("c") && pl.Lines.Contains("err") && !pl.Lines.Contains("a"), "lines, CRLF, stderr");
                r = Runner.Run("sleep", new[] { "5" }, null, ct, 1, false);
                Check(r.TimedOut && !r.Ok, "timeout kills");
                using (var c = new CancellationTokenSource(300))
                {
                    r = Runner.Run("sleep", new[] { "5" }, null, c.Token, 0, false);
                    Check(r.Cancelled, "cancel kills");
                }
                Check(Runner.RunRaw("bash", "-c \"echo $X1\"", null, ct, 5, false, null, "/nonexistent").Ok, "RunRaw with a PATH prefix");

                // ---- parsing
                var devs = DeviceParse.Devices("* daemon not running; starting now at tcp:5037\n* daemon started successfully\nList of devices attached\nsoxk123\tdevice\n\n");
                Check(devs.Count == 1 && devs[0].Key == "soxk123" && devs[0].Value == "device", "adb devices");
                Check(DeviceParse.Devices("FAKE123         fastboot\n")[0].Value == "fastboot", "fastboot devices (spaces)");
                Check(DeviceParse.GetVar("product: cezanne\nFinished. Total time: 0.001s\n", "product") == "cezanne", "getvar");
                Check(DeviceParse.GetVar("(bootloader) product: cezanne\nOKAY\n", "product") == "cezanne", "getvar (bootloader) prefix");
                Check(DeviceParse.GetVar("getvar:product FAILED (remote: 'unknown')\n", "product") == null, "getvar failure");
                Check(DeviceParse.Unlocked("unlocked: yes\n", null) == "yes" && DeviceParse.Unlocked("unlocked: no\n", null) == "no", "unlocked");
                Check(DeviceParse.Unlocked("", "(bootloader) Device unlocked: false\n") == "no", "oem device-info");
                Check(DeviceParse.Size("0x4000000") == 0x4000000 && DeviceParse.Size("zz") == -1, "partition size");
                Check(DeviceParse.UnlockedFromProps("unlocked", "", "orange") == "yes" && DeviceParse.UnlockedFromProps("locked", "", "green") == "no", "lock state: vbmeta.device_state");
                Check(DeviceParse.UnlockedFromProps("", "0", "") == "yes" && DeviceParse.UnlockedFromProps(null, "1", null) == "no", "lock state: flash.locked");
                Check(DeviceParse.UnlockedFromProps("", "", "orange") == "yes" && DeviceParse.UnlockedFromProps("", "", "yellow") == "no"
                    && DeviceParse.UnlockedFromProps("", "", "") == null, "lock state: verifiedbootstate");
                var keyBlob = new byte[524];
                new Random(7).NextBytes(keyBlob);
                string expectFp;
                using (var md5 = MD5.Create()) expectFp = BitConverter.ToString(md5.ComputeHash(keyBlob)).Replace("-", ":");
                string fp = Tools.Fingerprint(Convert.ToBase64String(keyBlob) + " user@host\n");
                Check(fp == expectFp && fp.Length == 47 && fp == fp.ToUpperInvariant(), "adb key fingerprint as Android shows it: " + fp.Substring(0, 8) + "...");
                Check(Tools.Fingerprint("not base64!") == null, "  a broken key file gives none");

                // ---- packages
                string pk = Path.Combine(root, "pk");
                string los = LineageFastbootDir(pk);
                string losZip = Path.Combine(root, "dl", "lineage-24.0-20261126-UNOFFICIAL-cezanne-fastboot.zip");
                Directory.CreateDirectory(Path.GetDirectoryName(losZip));
                ZipFile.CreateFromDirectory(los, losZip, CompressionLevel.Fastest, true);
                var p = Packages.InspectLineage(losZip);
                Check(p.Kind == PackageKind.LineageFastboot && p.IsArchive && p.Version == "24.0-20261126-UNOFFICIAL-cezanne", "LineageOS fastboot zip: " + p.Describe());
                p = Packages.InspectLineage(pk);
                Check(p.Kind == PackageKind.LineageFastboot && p.Dir == los, "LineageOS folder (one level up)");
                string rz = Path.Combine(root, "rz");
                Write(Path.Combine(rz, "META-INF", "com", "google", "android", "update-binary"), Encoding.ASCII.GetBytes("#!/sbin/sh\n"));
                Write(Path.Combine(rz, "super.img.gz"), new byte[100]);
                File.WriteAllText(Path.Combine(rz, "README.txt"), "Version  24.0-x\n");
                string recZipL = Path.Combine(root, "dl", "lineage-recovery.zip");
                ZipFile.CreateFromDirectory(rz, recZipL);
                p = Packages.InspectLineage(recZipL);
                Check(p.Kind == PackageKind.LineageRecovery && p.Version == "24.0-x", "LineageOS recovery zip");
                Check(Packages.InspectLineage(rz).Problem != null, "unpacked recovery package refused");

                string md = MiuiDir(Path.Combine(root, "miui"), "cezanne");
                string tgz = Path.Combine(root, "dl", "cezanne_images_V14.0.5.0.SJNCNXM_20230113.0000.00_12.0_cn_abc.tgz");
                Sh("tar czf " + Runner.Quote(tgz) + " -C " + Runner.Quote(Path.Combine(root, "miui")) + " " + Path.GetFileName(md));
                p = Packages.InspectMiui(tgz);
                Check(p.Kind == PackageKind.MiuiFastboot && p.IsArchive, "MIUI tgz");
                p = Packages.InspectMiui(Path.Combine(root, "miui"));
                Check(p.Kind == PackageKind.MiuiFastboot && p.Dir == md, "MIUI folder");
                Check(Packages.InspectMiui(MiuiDir(Path.Combine(root, "other"), "apollo")).Problem.Contains("apollo"), "MIUI ROM for another phone refused");
                Check(Packages.InspectMiui(losZip).Problem != null && Packages.InspectLineage(tgz).Problem != null, "wrong tab detected");

                string img = Path.Combine(root, "dl", "twrp-3.7.0-cezanne.img");
                Write(img, Bytes("ANDROID!", 50000));
                Check(Packages.InspectRecovery(img).Kind == PackageKind.RecoveryImage, "recovery img");
                string fox = Path.Combine(root, "fox");
                Write(Path.Combine(fox, "recovery.img"), Bytes("ANDROID!", 60000));
                Write(Path.Combine(fox, "META-INF", "x"), new byte[1]);
                string foxZip = Path.Combine(root, "dl", "OrangeFox-cezanne.zip");
                ZipFile.CreateFromDirectory(fox, foxZip);
                p = Packages.InspectRecovery(foxZip);
                Check(p.Kind == PackageKind.RecoveryImage && p.ZipEntry == "recovery.img", "recovery in a zip");

                // a Chinese pack: the image scrambled for its own flashing tool, a non-UTF-8 name, an .exe
                var b64 = Encoding.ASCII.GetBytes(Convert.ToBase64String(Bytes("x", 225)) + "\n");
                var scrambled = BitConverter.GetBytes((ulong)b64.Length).Concat(b64).Concat(Bytes("\u00ff", 50000)).ToArray();
                string cnZip = Path.Combine(root, "dl", "K30+Ultra-11.0-OrangeFox-recovery.zip");
                using (var z = ZipFile.Open(cnZip, ZipArchiveMode.Create, Encoding.Latin1))
                {
                    using (var s = z.CreateEntry("K30\u00e9-OrangeFox-recovery-\u00e8.img").Open()) s.Write(scrambled, 0, scrambled.Length);
                    using (var s = z.CreateEntry("tool\u00e9.exe").Open()) s.Write(new byte[100], 0, 100);
                }
                p = Packages.InspectRecovery(cnZip);
                Check(p.Kind == PackageKind.Unknown && p.Problem.Contains("scrambled") && p.Problem.StartsWith("The .img in this zip"),
                    "scrambled image in a zip: explained, no garbled name\n       " + p.Problem);
                string cnImg = Path.Combine(root, "dl", "scrambled.img");
                File.WriteAllBytes(cnImg, scrambled);
                Check(Packages.InspectRecovery(cnImg).Problem.StartsWith("This image is scrambled"), "  the same as a bare .img");
                string latinZip = Path.Combine(root, "dl", "fox-latin.zip");
                using (var z = ZipFile.Open(latinZip, ZipArchiveMode.Create, Encoding.Latin1))
                using (var s = z.CreateEntry("r\u00e9covery.img").Open()) s.Write(Bytes("ANDROID!", 60000), 0, 60000);
                string junk = Path.Combine(root, "dl", "junk.img");
                Write(junk, Bytes("NOTBOOT!", 100));
                Check(Packages.InspectRecovery(junk).Problem != null, "non-boot image refused");

                // ---- flows
                Mode("android"); ResetCalls();
                fl.InstallLineage(Packages.InspectLineage(losZip), false);
                var w = Writes();
                var expect = new[] {
                    "fastboot flash boot boot.img", "fastboot flash super super.img",
                    "fastboot erase userdata", "fastboot erase metadata", "fastboot erase cache",
                    "fastboot flash userdata zero-userdata.img", "fastboot flash metadata zero-metadata.img", "fastboot flash cache zero-cache.img",
                    "fastboot reboot" };
                Check(w.SequenceEqual(expect), "LineageOS clean install = flash-all.bat\n       " + string.Join("\n       ", w.ToArray()));
                Check(Calls().Contains("adb reboot bootloader"), "  from Android: adb reboot bootloader");
                Check(Directory.Exists(Path.Combine(root, "dl", "lineage-24.0-20261126-UNOFFICIAL-cezanne-fastboot", "lineage-24.0-20261126-UNOFFICIAL-cezanne-fastboot")), "  unpacked beside the zip");

                Mode("fastboot"); ResetCalls(); log.Lines.Clear();
                fl.InstallLineage(Packages.InspectLineage(losZip), true);
                Check(Writes().SequenceEqual(new[] { "fastboot flash boot boot.img", "fastboot flash super super.img", "fastboot reboot" }), "LineageOS keep data: boot + super only");
                Check(log.Lines.Any(l => l.Contains("already unpacked")), "  second run reuses the unpacked files");

                string bad = Path.Combine(root, "dl", "lineage-24.0-20261126-UNOFFICIAL-cezanne-fastboot", "lineage-24.0-20261126-UNOFFICIAL-cezanne-fastboot", "super.img");
                var bytes = File.ReadAllBytes(bad); bytes[1000] ^= 0xff; File.WriteAllBytes(bad, bytes);
                Mode("fastboot"); ResetCalls();
                Throws<FlashException>(() => fl.InstallLineage(Packages.InspectLineage(Path.GetDirectoryName(bad)), false), "damaged super.img (folder) refused");
                Check(Writes().Count == 0, "  nothing written");
                Mode("fastboot"); ResetCalls(); log.Lines.Clear();
                fl.InstallLineage(Packages.InspectLineage(losZip), true);
                Check(log.Lines.Contains("The unpacked copy doesn't match: unpacking the zip again") && Writes().Count == 3, "damaged unpacked copy of a zip: unpacked again, installed");

                Mode("fastboot"); ResetCalls(); tells = 0;
                fl.FlashRecovery(Packages.InspectRecovery(img), true, null);
                Check(Writes().SequenceEqual(new[] { "fastboot flash recovery twrp-3.7.0-cezanne.img", "fastboot reboot recovery", "fastboot reboot" }) && tells == 1,
                    "recovery: flash, reboot recovery refused -> keys notice + reboot");
                string vb = Path.Combine(root, "dl", "vbmeta.img");
                Write(vb, Bytes("AVB0", 4096));
                Mode("fastboot"); ResetCalls();
                fl.FlashRecovery(Packages.InspectRecovery(foxZip), false, vb);
                Check(Writes().SequenceEqual(new[] { "fastboot flash recovery recovery.img", "fastboot --disable-verity --disable-verification flash vbmeta vbmeta.img" }),
                    "recovery from zip + vbmeta, stays in fastboot\n       " + string.Join("\n       ", Writes().ToArray()));
                Throws<FlashException>(() => fl.FlashRecovery(Packages.InspectRecovery(img), false, junk), "a non-vbmeta file refused");
                Mode("fastboot"); ResetCalls();
                fl.FlashRecovery(Packages.InspectRecovery(latinZip), false, null);
                Check(Writes().SequenceEqual(new[] { "fastboot flash recovery recovery.img" }), "a recovery with a non-ASCII name in a zip: taken out as recovery.img");

                Environment.SetEnvironmentVariable("FAKE_UNLOCKED", "no");
                Mode("fastboot"); ResetCalls();
                Throws<FlashException>(() => fl.FlashRecovery(Packages.InspectRecovery(img), true, null), "locked bootloader refused");
                Check(Writes().Count == 0, "  nothing written");
                Environment.SetEnvironmentVariable("FAKE_UNLOCKED", null);

                Environment.SetEnvironmentVariable("FAKE_NO_UNLOCKED_VAR", "1");
                Mode("fastboot"); ResetCalls();
                fl.FlashRecovery(Packages.InspectRecovery(img), false, null);
                Check(Writes().Count == 1 && asked.Count == 0, "unlock state from oem device-info");
                Environment.SetEnvironmentVariable("FAKE_DEVINFO", "garbage");
                Mode("fastboot"); ResetCalls(); answer = false;
                Throws<OperationCanceledException>(() => fl.FlashRecovery(Packages.InspectRecovery(img), false, null), "unknown unlock state: asked, declined");
                Check(asked.Count == 1 && Writes().Count == 0, "  nothing written");
                answer = true;
                Environment.SetEnvironmentVariable("FAKE_NO_UNLOCKED_VAR", null);
                Environment.SetEnvironmentVariable("FAKE_DEVINFO", null);

                Environment.SetEnvironmentVariable("FAKE_PRODUCT", "apollo");
                Mode("android"); ResetCalls();
                try { fl.InstallLineage(Packages.InspectLineage(los), false); Check(false, "another phone (Android) refused"); }
                catch (FlashException e) { Check(e.Message.Contains("apollo"), "another phone (Android) refused: " + e.Message); }
                Check(!Calls().Contains("adb reboot bootloader"), "  not even restarted");
                Mode("fastboot"); ResetCalls();
                Throws<FlashException>(() => fl.FlashRecovery(Packages.InspectRecovery(img), true, null), "another phone (fastboot) refused");
                Check(Writes().Count == 0, "  nothing written");
                Environment.SetEnvironmentVariable("FAKE_PRODUCT", null);

                Environment.SetEnvironmentVariable("FAKE_FAIL_FLASH", "super");
                Mode("fastboot"); ResetCalls();
                Throws<FlashException>(() => fl.InstallLineage(Packages.InspectLineage(los), false), "a failed write stops");
                Check(Writes().Last() == "fastboot flash super super.img", "  nothing after it");
                Environment.SetEnvironmentVariable("FAKE_FAIL_FLASH", null);

                Mode("unauthorized"); ResetCalls();
                Throws<FlashException>(() => fl.InstallLineage(Packages.InspectLineage(los), false), "unauthorized adb refused");

                Mode("fastboot"); ResetCalls(); log.Lines.Clear();
                fl.FlashMiui(Packages.InspectMiui(tgz), false);
                w = Writes();
                Check(w.SequenceEqual(new[] { "fastboot flash boot boot.img", "fastboot flash super super.img", "fastboot erase userdata", "fastboot reboot" }),
                    "MIUI clean: the ROM's flash_all, fastboot from PATH\n       " + string.Join("\n       ", w.ToArray()));
                Mode("fastboot"); ResetCalls(); log.Lines.Clear();
                fl.FlashMiui(Packages.InspectMiui(tgz), true);
                Check(Writes().SequenceEqual(new[] { "fastboot flash boot boot.img", "fastboot reboot" }), "MIUI keep data: flash_all_except_storage");
                Check(log.Lines.Any(l => l.StartsWith("Using the ROM unpacked before")), "  unpacked once");
                Check(!Calls().Any(c => c.Contains("flashing lock")), "  never lock");
                File.WriteAllText(Path.Combine(md, "flash_all.sh"), "fastboot $* getvar product 2>&1 | grep '^product: *cezanne' || exit 1\nexit 1\n");
                Mode("fastboot"); ResetCalls();
                Throws<FlashException>(() => fl.FlashMiui(Packages.InspectMiui(md), false), "a failing ROM script reported");

                Mode("sideload"); ResetCalls(); tells = 0;
                fl.InstallLineage(Packages.InspectLineage(recZipL), false);
                Check(Calls().Any(c => c.StartsWith("adb sideload") && c.EndsWith("lineage-recovery.zip")) && tells == 1 && Writes().Count == 0, "LineageOS recovery package: adb sideload, format notice");
                Mode("android"); ResetCalls(); asked.Clear(); answer = false;
                Throws<OperationCanceledException>(() => fl.InstallLineage(Packages.InspectLineage(recZipL), false), "sideload from Android: asked first");
                Check(asked.Count == 1 && !Calls().Any(c => c.StartsWith("adb reboot")), "  declined: not restarted");
                answer = true;

                Mode("fastboot"); ResetCalls();
                using (var c = new CancellationTokenSource())
                {
                    c.Cancel();
                    fl.Token = c.Token;
                    Throws<OperationCanceledException>(() => fl.InstallLineage(Packages.InspectLineage(los), true), "cancelled before the start");
                    fl.Token = CancellationToken.None;
                }
                Check(Writes().Count == 0, "  nothing written");

                Environment.SetEnvironmentVariable("FAKE_VBSTATE", "locked");
                Environment.SetEnvironmentVariable("FAKE_VBOOT", "green");
                Mode("none"); fl.Detect(); Mode("android"); ResetCalls();
                st0 = fl.Detect();
                Check(st0.Unlocked == "no" && st0.BootloaderText().StartsWith("LOCKED"), "locked bootloader seen from Android");
                Throws<FlashException>(() => fl.InstallLineage(Packages.InspectLineage(los), false), "locked (Android): refused");
                Check(!Calls().Contains("adb reboot bootloader"), "  not even restarted");
                Environment.SetEnvironmentVariable("FAKE_VBSTATE", null);
                Environment.SetEnvironmentVariable("FAKE_VBOOT", null);

                Environment.SetEnvironmentVariable("FAKE_INCREMENTAL", "V13.0.3.0.SJNCNXM");
                Mode("none"); fl.Detect(); Mode("android");
                st0 = fl.Detect();
                Check(st0.Os == "MIUI V13.0.3.0.SJNCNXM" && st0.OtherMiui && st0.Unlocked == "yes", "MIUI of another version: " + st0.Describe());
                Environment.SetEnvironmentVariable("FAKE_INCREMENTAL", null);
                Environment.SetEnvironmentVariable("FAKE_LINEAGE", "24.0-20261126-UNOFFICIAL-cezanne");
                Mode("none"); fl.Detect(); Mode("android");
                st0 = fl.Detect();
                Check(st0.Os == "LineageOS 24.0-20261126-UNOFFICIAL-cezanne" && !st0.OtherMiui, "LineageOS on the phone: " + st0.Describe());
                Environment.SetEnvironmentVariable("FAKE_LINEAGE", null);
                Mode("recovery"); st0 = fl.Detect();
                Check(st0.Mode == PhoneMode.Recovery && st0.IsCezanne && st0.Unlocked == "yes" && st0.Os == null, "recovery: product and lock state");
                Mode("unauthorized"); st0 = fl.Detect();
                Check(st0.Unlocked == null && st0.BootloaderText().Contains("USB debugging"), "unauthorized: lock state unknown");

                Mode("none"); ResetCalls();
                var seen = new UsbSeen { Name = "Android", Id = @"USB\VID_18D1&PID_D00D\0123456789", Problem = 28, Fastboot = true };
                fl.UsbScan = () => seen;
                st0 = fl.Detect();
                Check(st0.Mode == PhoneMode.None && st0.Usb == seen && st0.Usb.NoDriver && st0.Usb.UsbId == "18D1:D00D", "nothing on adb / fastboot: Windows' USB scan asked");
                Check(st0.Describe().Contains("no driver"), "  " + st0.Describe());
                fl.UsbScan = () => { throw new InvalidOperationException("wmi"); };
                Check(fl.Detect().Usb == null, "  a failing scan is ignored");

                // fastboot mode without a driver: offered once, installed, then flashed
                Mode("none"); ResetCalls(); int fixes = 0;
                fl.UsbScan = () => seen;
                fl.FixDriver = u => { fixes++; Mode("fastboot"); return true; };
                fl.FlashRecovery(Packages.InspectRecovery(img), false, null);
                Check(fixes == 1 && Writes().SequenceEqual(new[] { "fastboot flash recovery twrp-3.7.0-cezanne.img" }), "no fastboot driver: install offered once, then flashed");
                Mode("none"); ResetCalls(); fixes = 0;
                fl.FixDriver = u => { fixes++; return false; };
                using (var c = new CancellationTokenSource(5000))
                {
                    fl.Token = c.Token;
                    Throws<OperationCanceledException>(() => fl.FlashRecovery(Packages.InspectRecovery(img), false, null), "  declined: keeps waiting (stopped)");
                    fl.Token = CancellationToken.None;
                }
                Check(fixes == 1 && Writes().Count == 0, "  asked only once, nothing written");
                fl.FixDriver = null;
                fl.UsbScan = null;

                // a bootloader that ignores "reboot bootloader": back in Android, the keys
                Environment.SetEnvironmentVariable("FAKE_IGNORE_BOOTLOADER", "1");
                Mode("android"); ResetCalls(); tells = 0;
                fl.Tell = m => { tells++; Mode("fastboot"); };
                fl.FlashRecovery(Packages.InspectRecovery(img), false, null);
                Check(tells == 1 && Writes().SequenceEqual(new[] { "fastboot flash recovery twrp-3.7.0-cezanne.img" }), "reboot bootloader ignored: the keys notice, then flashed");
                Mode("android"); ResetCalls(); tells = 0;
                fl.Reboot("bootloader");
                Check(tells == 1 && Calls().Contains("adb reboot bootloader"), "  the same from Restart > fastboot mode");
                Environment.SetEnvironmentVariable("FAKE_IGNORE_BOOTLOADER", null);
                fl.Tell = m => tells++;
                Mode("android"); ResetCalls(); tells = 0;
                fl.Reboot("bootloader");
                Check(tells == 0, "  a bootloader that obeys: no notice");
                Mode("none");
                Check(fl.Detect().Mode == PhoneMode.None, "no phone");
                Mode("android");
                var st = fl.Detect();
                Check(st.Mode == PhoneMode.Android && st.IsCezanne && st.Build == "V14.0.5.0.SJNCNXM", "Android detect: " + st.Describe());
                int n = Calls().Count;
                fl.Detect();
                Check(Calls().Count - n == 2, "  second detect only lists devices");

                MiuiDownloadTests(Path.Combine(root, "miui"));
            }
            catch (Exception e)
            {
                failed++;
                Console.WriteLine("FAIL unexpected: " + e);
            }
            finally
            {
                try { Directory.Delete(root, true); } catch (Exception) { }
            }
            Console.WriteLine(passed + " passed, " + failed + " failed");
            return failed == 0 ? 0 : 1;
        }
    }
}
