using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Linq;
using System.Security.Cryptography;
using System.Threading;
using System.Threading.Tasks;

namespace CezanneFlasher
{
    /// <summary>An official MIUI fastboot ROM for cezanne on Xiaomi's servers.</summary>
    public sealed class MiuiRom
    {
        public string Version;   // V14.0.5.0.SJNCNXM
        public string Android;   // 12
        public string Date;      // 2023-07-05
        public string File;      // cezanne_images_V14.0.5.0.SJNCNXM_..._cn_1342c50d37.tgz
        public string Md5;
        public long Size;

        /// <summary>"MIUI 14", "MIUI 12.5", "MIUI 12".</summary>
        public string Miui
        {
            get
            {
                var p = Version.TrimStart('V').Split('.');
                return "MIUI " + p[0] + (p.Length > 1 && p[1] != "0" ? "." + p[1] : "");
            }
        }

        public string SizeText { get { return MiuiRoms.Gb(Size); } }

        public string Label
        {
            get { return Version + "   \u00b7   " + Miui + ", Android " + Android + "   \u00b7   " + Date + "   \u00b7   " + SizeText; }
        }
    }

    /// <summary>A mirror that became too slow: measure them again.</summary>
    public sealed class SlowMirrorException : IOException
    {
        public SlowMirrorException(string m) : base(m) { }
    }

    /// <summary>cezanne's stable MIUI fastboot ROMs (the phone is out of
    /// support: the list is final) and their download from Xiaomi's mirrors,
    /// resumed after an interruption and checked against the MD5.</summary>
    public static class MiuiRoms
    {
        /// <summary>Xiaomi's download hosts, tried in turn: bigota answers 503 for
        /// most older files, bn stalled in a test (2026-11-26).</summary>
        public static readonly string[] Mirrors =
        {
            "https://cdnorg.d.miui.com",
            "https://hugeota.d.miui.com",
            "https://bigota.d.miui.com",
            "https://bkt-sgp-miui-ota-update-alisgp.oss-ap-southeast-1.aliyuncs.com",
            "https://bn.d.miui.com",
        };

        static MiuiRom R(string v, string android, string date, string file, string md5, long size)
        {
            return new MiuiRom { Version = v, Android = android, Date = date, File = file, Md5 = md5, Size = size };
        }

        /// <summary>Newest first. Sizes and MD5s as Xiaomi serves them (checked 2026-11-26).</summary>
        public static readonly MiuiRom[] All =
        {
            R("V14.0.5.0.SJNCNXM", "12", "2023-07-05", "cezanne_images_V14.0.5.0.SJNCNXM_20230705.0000.00_12.0_cn_1342c50d37.tgz", "1342c50d373956b036ede312f86b0b13", 5675852185),
            R("V14.0.1.0.SJNCNXM", "12", "2023-03-14", "cezanne_images_V14.0.1.0.SJNCNXM_20230314.0000.00_12.0_cn_86c09cf20b.tgz", "86c09cf20b43b6a371be1a842cfc8f9f", 5675815507),
            R("V13.0.5.0.SJNCNXM", "12", "2022-11-01", "cezanne_images_V13.0.5.0.SJNCNXM_20221101.0000.00_12.0_cn_f27d4344a4.tgz", "f27d4344a41b74e0465fcb5db0c117be", 5634464590),
            R("V13.0.4.0.SJNCNXM", "12", "2022-10-10", "cezanne_images_V13.0.4.0.SJNCNXM_20221010.0000.00_12.0_cn_51efa36843.tgz", "51efa36843b00aeee3bcd024087c9a4a", 5636508744),
            R("V13.0.1.0.SJNCNXM", "12", "2022-06-12", "cezanne_images_V13.0.1.0.SJNCNXM_20220612.0000.00_12.0_cn_df2d40b594.tgz", "df2d40b5946e87798ca1fedb5f3d8727", 5755108848),
            R("V12.5.11.0.RJNCNXM", "11", "2022-03-01", "cezanne_images_V12.5.11.0.RJNCNXM_20220301.0000.00_11.0_cn_7336febc6d.tgz", "7336febc6d6684d5e2b09b0b98c18b2d", 4761915395),
            R("V12.5.7.0.RJNCNXM", "11", "2021-10-25", "cezanne_images_V12.5.7.0.RJNCNXM_20211025.0000.00_11.0_cn_43de77bd5b.tgz", "43de77bd5bbcae6c0323deeb91ee6d7d", 4750969456),
            R("V12.5.5.0.RJNCNXM", "11", "2021-07-16", "cezanne_images_V12.5.5.0.RJNCNXM_20210716.0000.00_11.0_cn_133c3be128.tgz", "133c3be128e437260376cdc4f9012fbb", 4475903979),
            R("V12.5.3.0.RJNCNXM", "11", "2021-05-26", "cezanne_images_V12.5.3.0.RJNCNXM_20210526.0000.00_11.0_cn_eae06dd429.tgz", "eae06dd4291fc7dd6c1f56b3c0294f8a", 4459994510),
            R("V12.0.21.0.QJNCNXM", "10", "2021-04-21", "cezanne_images_V12.0.21.0.QJNCNXM_20210421.0000.00_10.0_cn_895cf7d2f6.tgz", "895cf7d2f6b2189518d6d7a03a7620ea", 4091037486),
            R("V12.0.20.0.QJNCNXM", "10", "2021-02-06", "cezanne_images_V12.0.20.0.QJNCNXM_20210206.0000.00_10.0_cn_4c09d71a60.tgz", "4c09d71a60d09b7f98bb45c42669e50c", 4092956592),
            R("V12.0.19.0.QJNCNXM", "10", "2021-01-23", "cezanne_images_V12.0.19.0.QJNCNXM_20210123.0000.00_10.0_cn_3fd78757ab.tgz", "3fd78757abb14d32b532d34f4ae9926a", 4130269121),
            R("V12.0.18.0.QJNCNXM", "10", "2020-12-17", "cezanne_images_V12.0.18.0.QJNCNXM_20201217.0000.00_10.0_cn_e9b31d4e7e.tgz", "e9b31d4e7ee8be27d8eea15843c47f14", 4057091344),
            R("V12.0.16.0.QJNCNXM", "10", "2020-11-24", "cezanne_images_V12.0.16.0.QJNCNXM_20201124.0000.00_10.0_cn_65ace11d19.tgz", "65ace11d19f15be3cf33f8faa85b1a16", 4175892034),
            R("V12.0.13.0.QJNCNXM", "10", "2020-10-16", "cezanne_images_V12.0.13.0.QJNCNXM_20201016.0000.00_10.0_cn_b0b6717640.tgz", "b0b67176407bb30a5cbba7c580b115eb", 4187483692),
            R("V12.0.11.0.QJNCNXM", "10", "2020-08-31", "cezanne_images_V12.0.11.0.QJNCNXM_20200831.0000.00_10.0_cn_095d8eebf6.tgz", "095d8eebf699958018fe778a005f3fe1", 4133473915),
            R("V12.0.8.0.QJNCNXM", "10", "2020-08-08", "cezanne_images_V12.0.8.0.QJNCNXM_20200808.0000.00_10.0_cn_3c5f270387.tgz", "3c5f270387b9470493215b31548aeb66", 4154797207),
        };

        public static MiuiRom Latest { get { return All[0]; } }

        // a mirror slower than SlowBytesPerSec over SlowWindowMs is measured
        // against the others again, at most every ReprobeMs (tests shorten them)
        public static int SlowWindowMs = 30000;
        public static long SlowBytesPerSec = 512 * 1024;
        public static int ReprobeMs = 120000;

        public static string Url(MiuiRom rom, string mirror)
        {
            return mirror.TrimEnd('/') + "/" + rom.Version + "/" + rom.File;
        }

        static string Amount(long bytes)
        {
            return bytes < 1073741824 ? (bytes >> 20) + " MB" : Gb(bytes);
        }

        public static string Gb(long bytes)
        {
            return (bytes / 1073741824.0).ToString("0.0", System.Globalization.CultureInfo.InvariantCulture) + " GB";
        }

        /// <summary>C:\miui: Xiaomi's flash scripts need a path without spaces.</summary>
        public static string DefaultFolder(string fallback)
        {
            if (!Runner.IsWindows) return Path.Combine(fallback, "miui");
            string root = Path.GetPathRoot(Environment.GetFolderPath(Environment.SpecialFolder.Windows));
            return Path.Combine(string.IsNullOrEmpty(root) ? @"C:\" : root, "miui");
        }

        static long Free(string folder)
        {
            try
            {
                string root = Path.GetPathRoot(Path.GetFullPath(folder));
                return new DriveInfo(root).AvailableFreeSpace;
            }
            catch (Exception) { return -1; }
        }

        static long Have(string file)
        {
            return System.IO.File.Exists(file) ? new FileInfo(file).Length : 0;
        }

        /// <summary>Null when there is room for the download and for unpacking it
        /// later (beside the archive, about 2.5 times its size); else what is short.</summary>
        public static string SpaceNote(string folder, MiuiRom rom, out bool tooLittle)
        {
            tooLittle = false;
            long free = Free(folder);
            if (free < 0) return null;
            long left = rom.Size - Have(Path.Combine(folder, rom.File + ".part"));
            if (System.IO.File.Exists(Path.Combine(folder, rom.File))) left = 0;
            tooLittle = free < left + (200L << 20);
            if (tooLittle)
                return "Not enough free space: the download needs " + Gb(left) + ", the drive has " + Gb(free) + ".";
            if (free < left + rom.Size * 5 / 2)
                return "The drive has " + Gb(free) + " free: enough for the download, but flashing unpacks the ROM beside it (about " +
                       Gb(rom.Size * 5 / 2) + " more). Free some space before flashing, or pick another folder.";
            return null;
        }

        /// <summary>Downloads the ROM into folder (continuing a .part left by an
        /// interruption, switching mirrors on errors) and checks its size and
        /// MD5. Returns the file. A stop keeps the .part for the next run.</summary>
        public static string Download(MiuiRom rom, string folder, IList<string> mirrors, ILog log, CancellationToken ct, bool fastestFirst = false)
        {
            Tools.EnableTls();
            Directory.CreateDirectory(folder);
            string file = Path.Combine(folder, rom.File), part = file + ".part";
            if (System.IO.File.Exists(file))
            {
                if (Have(file) == rom.Size)
                {
                    log.Line("Already downloaded: " + file + ". Checking it.");
                    if (Md5Matches(file, rom, log, ct)) return file;
                }
                log.Line("The file there is damaged: downloading it again.");
                System.IO.File.Delete(file);
            }
            long free = Free(folder), left = rom.Size - Have(part);
            if (free >= 0 && free < left + (200L << 20))
                throw new FlashException("Not enough free space in " + folder + ": the download needs " + Gb(left) + ", the drive has " + Gb(free) + ".");

            bool probing = fastestFirst && mirrors.Count > 1;
            if (probing && Have(part) != rom.Size) mirrors = BySpeed(rom, mirrors, log, ct);
            var sinceProbe = Stopwatch.StartNew();
            int failures = 0, mirror = 0;
            while (Have(part) != rom.Size)
            {
                if (Have(part) > rom.Size) System.IO.File.Delete(part);
                long before = Have(part);
                string url = Url(rom, mirrors[mirror % mirrors.Count]);
                try { Fetch(url, part, rom, log, ct, probing && sinceProbe.ElapsedMilliseconds >= ReprobeMs); }
                catch (SlowMirrorException e)
                {
                    log.Line(Host(url) + " got slow (" + e.Message + "): measuring the servers again.");
                    mirrors = BySpeed(rom, mirrors, log, ct);
                    mirror = 0;
                    failures = 0;
                    sinceProbe.Restart();
                }
                catch (Exception e) when (e is WebException || e is IOException)
                {
                    ct.ThrowIfCancellationRequested();
                    if (Have(part) > before) failures = 0;   // it moved: same mirror again
                    else { failures++; mirror++; }
                    if (failures >= 2 * mirrors.Count)
                        throw new FlashException("The download from Xiaomi keeps failing (" + e.Message + "). Try again later: it continues where it stopped.");
                    log.Line("Download interrupted (" + Host(url) + ": " + e.Message + "); going on" +
                             (Have(part) > before ? "" : " from " + Host(Url(rom, mirrors[mirror % mirrors.Count]))) + ".");
                    if (ct.WaitHandle.WaitOne(2000)) throw new OperationCanceledException();
                }
            }
            if (!Md5Matches(part, rom, log, ct))
            {
                System.IO.File.Delete(part);
                throw new FlashException("The downloaded ROM is damaged (its MD5 doesn't match Xiaomi's): it was deleted. Download it again.");
            }
            System.IO.File.Move(part, file);
            log.Line("Downloaded and checked: " + file);
            return file;
        }

        /// <summary>The mirrors, fastest first: each sends up to 4 MB for up to
        /// 4 s, all at once (Xiaomi's hosts differ by 100 times from one place).</summary>
        static IList<string> BySpeed(MiuiRom rom, IList<string> mirrors, ILog log, CancellationToken ct)
        {
            log.Progress("Finding the fastest Xiaomi server...");
            var speed = new double[mirrors.Count];
            var tasks = Enumerable.Range(0, mirrors.Count)
                .Select(i => Task.Run(() => speed[i] = Probe(Url(rom, mirrors[i]), ct))).ToArray();
            try { Task.WaitAll(tasks, ct); }
            catch (AggregateException) { }
            ct.ThrowIfCancellationRequested();
            var order = Enumerable.Range(0, mirrors.Count).OrderByDescending(i => speed[i]).ToList();
            log.Line("Xiaomi's servers from here: " + string.Join(", ", order.Select(i => Host(mirrors[i]) + " " +
                (speed[i] < 0 ? "no answer" : (speed[i] / 1048576).ToString("0.0", System.Globalization.CultureInfo.InvariantCulture) + " MB/s")).ToArray()));
            return order.Select(i => mirrors[i]).ToList();
        }

        static double Probe(string url, CancellationToken ct)
        {
            const int want = 4 << 20;
            try
            {
                var req = (HttpWebRequest)WebRequest.Create(url);
                req.UserAgent = "CezanneFlasher";
                req.Timeout = 5000;
                req.ReadWriteTimeout = 5000;
                req.AddRange(0, want - 1);
                var sw = Stopwatch.StartNew();
                long got = 0;
                using (ct.Register(() => req.Abort()))
                using (var resp = (HttpWebResponse)req.GetResponse())
                using (var input = resp.GetResponseStream())
                {
                    var buf = new byte[1 << 16];
                    int n;
                    while (got < want && sw.ElapsedMilliseconds < 4000 && (n = input.Read(buf, 0, buf.Length)) > 0) got += n;
                }
                return got / Math.Max(0.05, sw.Elapsed.TotalSeconds);
            }
            catch (Exception) { return -1; }
        }

        static string Host(string url)
        {
            try { return new Uri(url).Host; } catch (UriFormatException) { return url; }
        }

        static void Fetch(string url, string part, MiuiRom rom, ILog log, CancellationToken ct, bool slowEnds)
        {
            long have = Have(part);
            log.Line((have > 0 ? "Continuing at " + Amount(have) + " from " : "Downloading from ") + url);
            var req = (HttpWebRequest)WebRequest.Create(url);
            req.UserAgent = "CezanneFlasher";
            req.Timeout = 30000;
            req.ReadWriteTimeout = 60000;
            if (have > 0) req.AddRange(have);
            using (ct.Register(() => req.Abort()))
            using (var resp = (HttpWebResponse)req.GetResponse())
            {
                if (have > 0 && resp.StatusCode != HttpStatusCode.PartialContent) have = 0;   // the range was ignored: from the start
                if (resp.ContentLength >= 0 && resp.ContentLength != rom.Size - have)
                    throw new IOException("the server offers " + resp.ContentLength + " bytes, " + (rom.Size - have) + " were expected");
                using (var input = resp.GetResponseStream())
                using (var output = new FileStream(part, have > 0 ? FileMode.Append : FileMode.Create, FileAccess.Write, FileShare.Read, 1 << 20))
                {
                    var buf = new byte[1 << 20];
                    var sw = Stopwatch.StartNew();
                    long done = have, start = have, shown = 0, windowStart = 0, windowBytes = done;
                    int n;
                    while ((n = input.Read(buf, 0, buf.Length)) > 0)
                    {
                        ct.ThrowIfCancellationRequested();
                        output.Write(buf, 0, n);
                        done += n;
                        if (sw.ElapsedMilliseconds - windowStart >= SlowWindowMs)
                        {
                            double r = (done - windowBytes) * 1000.0 / (sw.ElapsedMilliseconds - windowStart);
                            if (slowEnds && r < SlowBytesPerSec)
                                throw new SlowMirrorException((r / 1048576).ToString("0.00", System.Globalization.CultureInfo.InvariantCulture) + " MB/s");
                            windowStart = sw.ElapsedMilliseconds;
                            windowBytes = done;
                        }
                        if (sw.ElapsedMilliseconds - shown >= 500)
                        {
                            shown = sw.ElapsedMilliseconds;
                            double rate = (done - start) / Math.Max(0.001, sw.Elapsed.TotalSeconds);
                            long eta = rate > 0 ? (long)((rom.Size - done) / rate) : -1;
                            log.Progress("Downloading MIUI " + rom.Version + ": " + (done * 100 / rom.Size) + " % of " + rom.SizeText +
                                         ", " + (rate / 1048576).ToString("0.0", System.Globalization.CultureInfo.InvariantCulture) + " MB/s" +
                                         (eta >= 0 ? ", about " + (eta >= 90 ? (eta + 30) / 60 + " min" : eta + " s") + " left" : ""));
                        }
                    }
                    if (done != rom.Size) throw new IOException("the connection ended early");
                }
            }
        }

        static bool Md5Matches(string file, MiuiRom rom, ILog log, CancellationToken ct)
        {
            using (var md5 = MD5.Create())
            using (var fs = new FileStream(file, FileMode.Open, FileAccess.Read, FileShare.Read, 1 << 20))
            {
                var buf = new byte[1 << 20];
                long done = 0, len = fs.Length;
                int n, lastPct = -1;
                while ((n = fs.Read(buf, 0, buf.Length)) > 0)
                {
                    ct.ThrowIfCancellationRequested();
                    md5.TransformBlock(buf, 0, n, null, 0);
                    done += n;
                    int pct = len > 0 ? (int)(done * 100 / len) : 100;
                    if (pct != lastPct) { lastPct = pct; log.Progress("Checking the ROM (MD5): " + pct + " %"); }
                }
                md5.TransformFinalBlock(buf, 0, 0);
                string got = BitConverter.ToString(md5.Hash).Replace("-", "").ToLowerInvariant();
                bool ok = got == rom.Md5.ToLowerInvariant();
                log.Line(ok ? "MD5 matches Xiaomi's (" + rom.Md5 + ")." : "MD5 " + got + ", Xiaomi's is " + rom.Md5 + ".");
                return ok;
            }
        }
    }
}
