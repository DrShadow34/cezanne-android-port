using System;
using System.IO;
using System.IO.Compression;
using System.Net;
using System.Threading;

namespace CezanneFlasher
{
    /// <summary>Google's platform-tools (adb, fastboot) in the app's own folder,
    /// and the downloads it offers.</summary>
    public sealed class Tools
    {
        public const string PlatformToolsUrl = "https://dl.google.com/android/repository/platform-tools-latest-windows.zip";
        public const string UsbDriverUrl = "https://dl.google.com/android/repository/usb_driver_r13-windows.zip";
        public const string ZadigUrl = "https://github.com/pbatard/libwdi/releases/download/v1.5.1/zadig-2.9.exe";

        /// <summary>The folder for tools, downloads and logs: next to the program
        /// if that is writable, else in the user's local app data.</summary>
        public readonly string Base;

        public Tools(string baseDir)
        {
            Base = baseDir;
        }

        public static string PickBase(string programDir)
        {
            try
            {
                string probe = Path.Combine(programDir, ".write-test-" + Guid.NewGuid().ToString("N"));
                File.WriteAllText(probe, "");
                File.Delete(probe);
                return programDir;
            }
            catch (Exception)
            {
                string d = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "CezanneFlasher");
                Directory.CreateDirectory(d);
                return d;
            }
        }

        public string Dir { get { return Path.Combine(Base, "platform-tools"); } }
        public string LogDir { get { return Path.Combine(Base, "logs"); } }
        public string Adb { get { return Path.Combine(Dir, Runner.IsWindows ? "adb.exe" : "adb"); } }
        public string Fastboot { get { return Path.Combine(Dir, Runner.IsWindows ? "fastboot.exe" : "fastboot"); } }
        public bool Present { get { return File.Exists(Adb) && File.Exists(Fastboot); } }

        /// <summary>fastboot's version line, or null.</summary>
        public string Version(CancellationToken ct)
        {
            if (!Present) return null;
            var r = Runner.Run(Fastboot, new[] { "--version" }, null, ct, 15, false);
            foreach (var l in r.Output.Split('\n'))
                if (l.StartsWith("fastboot version", StringComparison.OrdinalIgnoreCase))
                    return l.Trim();
            return r.Ok ? "fastboot (version unknown)" : null;
        }

        /// <summary>adb's key of this computer (created when adb first starts).</summary>
        public static string AdbKeyFile()
        {
            string home = Environment.GetEnvironmentVariable("ANDROID_USER_HOME");
            if (string.IsNullOrEmpty(home))
            {
                string sdk = Environment.GetEnvironmentVariable("ANDROID_SDK_HOME");
                home = Path.Combine(string.IsNullOrEmpty(sdk)
                    ? Environment.GetFolderPath(Environment.SpecialFolder.UserProfile) : sdk, ".android");
            }
            return Path.Combine(home, "adbkey.pub");
        }

        /// <summary>The fingerprint Android shows in "Allow USB debugging?": MD5 of
        /// the decoded key, hex pairs with colons (AdbDebuggingManager).</summary>
        public static string Fingerprint(string publicKeyText)
        {
            try
            {
                string b64 = publicKeyText.Trim().Split(new[] { ' ', '\t', '\n', '\r' }, StringSplitOptions.RemoveEmptyEntries)[0];
                using (var md5 = System.Security.Cryptography.MD5.Create())
                {
                    var h = md5.ComputeHash(Convert.FromBase64String(b64));
                    return BitConverter.ToString(h).Replace("-", ":");
                }
            }
            catch (Exception) { return null; }
        }

        public static string AdbKeyFingerprint()
        {
            string f = AdbKeyFile();
            return File.Exists(f) ? Fingerprint(File.ReadAllText(f)) : null;
        }

        public static void EnableTls()
        {
            try { ServicePointManager.SecurityProtocol |= SecurityProtocolType.Tls12; }
            catch (NotSupportedException) { }
        }

        /// <summary>Downloads url to file with progress; a partial file is removed.</summary>
        public static void Download(string url, string file, ILog log, CancellationToken ct)
        {
            EnableTls();
            log.Line("Downloading " + url);
            string part = file + ".part";
            var req = (HttpWebRequest)WebRequest.Create(url);
            req.UserAgent = "CezanneFlasher";
            req.Timeout = 30000;
            req.ReadWriteTimeout = 30000;
            try
            {
                using (var resp = (HttpWebResponse)req.GetResponse())
                using (var input = resp.GetResponseStream())
                using (var output = File.Create(part))
                {
                    long total = resp.ContentLength, done = 0;
                    var buf = new byte[1 << 16];
                    int n, lastPct = -1;
                    using (ct.Register(() => req.Abort()))
                    {
                        while ((n = input.Read(buf, 0, buf.Length)) > 0)
                        {
                            ct.ThrowIfCancellationRequested();
                            output.Write(buf, 0, n);
                            done += n;
                            if (total > 0)
                            {
                                int pct = (int)(done * 100 / total);
                                if (pct != lastPct) { lastPct = pct; log.Progress("Downloading: " + pct + " % of " + (total >> 20) + " MB"); }
                            }
                        }
                    }
                    if (total > 0 && done != total)
                        throw new FlashException("The download stopped early (" + done + " of " + total + " bytes).");
                }
                if (File.Exists(file)) File.Delete(file);
                File.Move(part, file);
            }
            catch (WebException e)
            {
                TryDelete(part);
                if (ct.IsCancellationRequested) throw new OperationCanceledException();
                throw new FlashException("Download failed: " + e.Message);
            }
            catch (Exception)
            {
                TryDelete(part);
                throw;
            }
        }

        static void TryDelete(string f)
        {
            try { if (File.Exists(f)) File.Delete(f); } catch (Exception) { }
        }

        /// <summary>Fresh platform-tools from Google into Dir.</summary>
        public void InstallPlatformTools(ILog log, CancellationToken ct)
        {
            Directory.CreateDirectory(Base);
            string zip = Path.Combine(Base, "platform-tools-latest-windows.zip");
            Download(PlatformToolsUrl, zip, log, ct);
            if (Present)
            {
                // a running adb server keeps adb.exe locked
                Runner.Run(Adb, new[] { "kill-server" }, null, ct, 15, false);
                Thread.Sleep(500);
            }
            string tmp = Path.Combine(Base, "platform-tools.new");
            if (Directory.Exists(tmp)) Directory.Delete(tmp, true);
            log.Line("Unpacking platform-tools");
            ZipFile.ExtractToDirectory(zip, tmp);
            string inner = Path.Combine(tmp, "platform-tools");
            if (!File.Exists(Path.Combine(inner, "fastboot.exe")))
                throw new FlashException("The platform-tools download has no fastboot.exe.");
            if (Directory.Exists(Dir))
            {
                try { Directory.Delete(Dir, true); }
                catch (Exception e) { throw new FlashException("Could not replace the old platform-tools (still in use?): " + e.Message); }
            }
            Directory.Move(inner, Dir);
            Directory.Delete(tmp, true);
            File.Delete(zip);
            log.Line("Platform-tools installed in " + Dir);
        }
    }
}
