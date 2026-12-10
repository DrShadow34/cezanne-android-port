using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;

namespace CezanneFlasher
{
    public enum PackageKind
    {
        Unknown,
        LineageFastboot,  // lineage-*-fastboot.zip or its folder: boot.img, super.img, zero-*.img
        LineageRecovery,  // lineage-*-recovery.zip: for TWRP / OrangeFox (ADB sideload)
        MiuiFastboot,     // MIUI fastboot ROM (.tgz or folder with flash_all.bat + images)
        RecoveryImage,    // a recovery .img (or a zip with one)
    }

    public sealed class PackageInfo
    {
        public PackageKind Kind = PackageKind.Unknown;
        public string Path;        // what the user picked
        public bool IsArchive;     // must be unpacked first
        public string Dir;         // folder with the files (folders only, else after unpacking)
        public string Name;
        public string Version;
        public string ZipEntry;    // recovery image inside a zip
        public string Problem;     // why it can't be used (Kind stays Unknown)

        public string Describe()
        {
            if (Problem != null) return Problem;
            switch (Kind)
            {
                case PackageKind.LineageFastboot: return "LineageOS fastboot package" + (Version != null ? ", version " + Version : "") + (IsArchive ? " (unpacked next to the zip first)" : "");
                case PackageKind.LineageRecovery: return "LineageOS recovery package" + (Version != null ? ", version " + Version : "") + ": installed through TWRP / OrangeFox with ADB sideload";
                case PackageKind.MiuiFastboot: return "MIUI fastboot ROM " + Name + (IsArchive ? " (unpacked next to the archive first)" : "");
                case PackageKind.RecoveryImage: return "Recovery image " + Name + (ZipEntry != null ? " (" + ZipEntry + " in the zip)" : "");
            }
            return "Not recognised";
        }
    }

    public static class Packages
    {
        static readonly string[] TarExt = { ".tgz", ".tar.gz", ".tar", ".gz" };

        static bool HasExt(string path, params string[] exts)
        {
            foreach (var e in exts)
                if (path.EndsWith(e, StringComparison.OrdinalIgnoreCase)) return true;
            return false;
        }

        /// <summary>The name of an archive without its extension(s).</summary>
        public static string Stem(string path)
        {
            string n = System.IO.Path.GetFileName(path);
            foreach (var e in new[] { ".tar.gz", ".tgz", ".tar", ".zip", ".gz" })
                if (n.EndsWith(e, StringComparison.OrdinalIgnoreCase)) return n.Substring(0, n.Length - e.Length);
            return n;
        }

        /// <summary>Where an archive is unpacked: a folder of its name beside it.</summary>
        public static string UnpackDir(string archive)
        {
            return System.IO.Path.Combine(System.IO.Path.GetDirectoryName(System.IO.Path.GetFullPath(archive)), Stem(archive));
        }

        /// <summary>The first folder (breadth first, up to depth levels down)
        /// that has all the given files.</summary>
        public static string FindDirWith(string root, int depth, params string[] files)
        {
            var level = new List<string> { root };
            for (int d = 0; d <= depth && level.Count > 0; d++)
            {
                var next = new List<string>();
                foreach (var dir in level)
                {
                    if (files.All(f => File.Exists(System.IO.Path.Combine(dir, f)) || Directory.Exists(System.IO.Path.Combine(dir, f))))
                        return dir;
                    try { next.AddRange(Directory.GetDirectories(dir)); }
                    catch (Exception) { }
                }
                level = next;
            }
            return null;
        }

        static string ReadmeVersion(string text)
        {
            if (text == null) return null;
            var m = Regex.Match(text, @"^Version\s+(\S+)", RegexOptions.Multiline);
            return m.Success ? m.Groups[1].Value : null;
        }

        static string EntryText(ZipArchive z, ZipArchiveEntry e)
        {
            if (e == null || e.Length > 1 << 20) return null;
            using (var r = new StreamReader(e.Open(), Encoding.UTF8)) return r.ReadToEnd();
        }

        // ---------------------------------------------------------------- LineageOS

        public static PackageInfo InspectLineage(string path)
        {
            var p = new PackageInfo { Path = path, Name = System.IO.Path.GetFileName(path) };
            if (Directory.Exists(path))
            {
                string d = FindDirWith(path, 2, "boot.img", "super.img");
                if (d != null)
                {
                    p.Kind = PackageKind.LineageFastboot;
                    p.Dir = d;
                    string readme = System.IO.Path.Combine(d, "README.txt");
                    p.Version = File.Exists(readme) ? ReadmeVersion(File.ReadAllText(readme)) : null;
                    return p;
                }
                if (FindDirWith(path, 2, "META-INF", "super.img.gz") != null)
                    p.Problem = "This is an unpacked recovery package: pick the zip itself (it is installed as a whole).";
                else if (FindDirWith(path, 3, "flash_all.bat") != null)
                    p.Problem = "This is a MIUI ROM: use the Stock MIUI tab.";
                else
                    p.Problem = "No boot.img and super.img in this folder: not a LineageOS fastboot package.";
                return p;
            }
            if (!File.Exists(path)) { p.Problem = "File not found."; return p; }
            if (!HasExt(path, ".zip"))
            {
                p.Problem = HasExt(path, TarExt) ? "This looks like a MIUI ROM: use the Stock MIUI tab." : "Pick the LineageOS zip or its unpacked folder.";
                return p;
            }
            try
            {
                using (var z = ZipFile.OpenRead(path))
                {
                    var names = z.Entries.Select(e => e.FullName.Replace('\\', '/')).ToList();
                    string boot = names.FirstOrDefault(n => n == "boot.img" || n.EndsWith("/boot.img"));
                    string prefix = boot == null ? null : boot.Substring(0, boot.Length - "boot.img".Length);
                    if (boot != null && names.Contains(prefix + "super.img"))
                    {
                        p.Kind = PackageKind.LineageFastboot;
                        p.IsArchive = true;
                        p.Version = ReadmeVersion(EntryText(z, z.GetEntry(prefix + "README.txt")));
                        return p;
                    }
                    if (names.Contains("META-INF/com/google/android/update-binary") && names.Contains("super.img.gz"))
                    {
                        p.Kind = PackageKind.LineageRecovery;
                        p.Version = ReadmeVersion(EntryText(z, z.GetEntry("README.txt")));
                        return p;
                    }
                    if (names.Any(n => n.EndsWith("flash_all.bat")) || names.Contains("payload.bin"))
                        p.Problem = "This is a MIUI ROM: use the Stock MIUI tab.";
                    else if (names.Any(n => n.EndsWith("recovery.img")))
                        p.Problem = "This is a recovery (TWRP / OrangeFox): use the Recovery tab.";
                    else
                        p.Problem = "Not a LineageOS package for this phone (no boot.img + super.img, no installer).";
                }
            }
            catch (InvalidDataException) { p.Problem = "The zip is damaged or not a zip."; }
            catch (IOException e) { p.Problem = "Could not read the zip: " + e.Message; }
            return p;
        }

        // ---------------------------------------------------------------- MIUI

        public static PackageInfo InspectMiui(string path)
        {
            var p = new PackageInfo { Path = path, Name = System.IO.Path.GetFileName(path) };
            if (Directory.Exists(path))
            {
                string d = FindDirWith(path, 3, "flash_all.bat", "images");
                if (d == null && !Runner.IsWindows) d = FindDirWith(path, 3, "flash_all.sh", "images");
                if (d == null)
                {
                    p.Problem = InspectLineage(path).Kind == PackageKind.LineageFastboot
                        ? "This is a LineageOS package: use the LineageOS tab."
                        : "No flash_all.bat with an images folder here: not an unpacked MIUI fastboot ROM.";
                    return p;
                }
                return CheckMiuiDir(p, d);
            }
            if (!File.Exists(path)) { p.Problem = "File not found."; return p; }
            if (HasExt(path, TarExt))
            {
                p.Kind = PackageKind.MiuiFastboot;
                p.IsArchive = true;
                p.Name = Stem(path);
                if (p.Name.IndexOf("cezanne", StringComparison.OrdinalIgnoreCase) < 0)
                    p.Name += " (the name doesn't say cezanne: checked after unpacking)";
                return p;
            }
            if (HasExt(path, ".zip"))
            {
                try
                {
                    using (var z = ZipFile.OpenRead(path))
                    {
                        var names = z.Entries.Select(e => e.FullName.Replace('\\', '/')).ToList();
                        if (names.Any(n => n.EndsWith("/flash_all.bat") || n == "flash_all.bat"))
                        {
                            p.Kind = PackageKind.MiuiFastboot;
                            p.IsArchive = true;
                            p.Name = Stem(path);
                            return p;
                        }
                        if (names.Contains("payload.bin") || names.Contains("META-INF/com/android/metadata"))
                            p.Problem = "This is a MIUI recovery (OTA) ROM. Download the fastboot ROM for cezanne (a .tgz file) instead.";
                        else if (InspectLineage(path).Kind != PackageKind.Unknown)
                            p.Problem = "This is a LineageOS package: use the LineageOS tab.";
                        else
                            p.Problem = "Not a MIUI fastboot ROM (no flash_all.bat inside).";
                    }
                }
                catch (InvalidDataException) { p.Problem = "The zip is damaged or not a zip."; }
                catch (IOException e) { p.Problem = "Could not read the zip: " + e.Message; }
                return p;
            }
            p.Problem = "Pick the MIUI fastboot ROM (.tgz) or its unpacked folder.";
            return p;
        }

        /// <summary>Checks an unpacked MIUI ROM folder: made for cezanne, a path
        /// Xiaomi's scripts can handle (they don't quote it).</summary>
        public static PackageInfo CheckMiuiDir(PackageInfo p, string dir)
        {
            p.Dir = dir;
            p.Name = System.IO.Path.GetFileName(dir.TrimEnd('\\', '/'));
            string bat = System.IO.Path.Combine(dir, Runner.IsWindows ? "flash_all.bat" : "flash_all.sh");
            if (!File.Exists(bat)) bat = System.IO.Path.Combine(dir, "flash_all.bat");
            string text = File.Exists(bat) ? File.ReadAllText(bat) : "";
            var m = Regex.Match(text, @"product: \*?([A-Za-z0-9_]+)");
            if (m.Success && !m.Groups[1].Value.Equals(Flasher.Product, StringComparison.OrdinalIgnoreCase))
                p.Problem = "This ROM is for \"" + m.Groups[1].Value + "\", not for the Redmi K30 Ultra (cezanne).";
            else if (!m.Success && text.IndexOf(Flasher.Product, StringComparison.OrdinalIgnoreCase) < 0)
                p.Problem = "The ROM's flash script doesn't check for cezanne: not a ROM for this phone.";
            else if (Runner.IsWindows && (dir.IndexOf(' ') >= 0 || dir.Any(c => c > 127)))
                p.Problem = "Xiaomi's flash scripts fail on folder paths with spaces or non-English letters. Move the ROM to a short path such as C:\\miui and pick it there.";
            else
                p.Kind = PackageKind.MiuiFastboot;
            return p;
        }

        // ---------------------------------------------------------------- recovery

        const string Scrambled =
            "is scrambled for its packager's own Windows flashing tool (often the .exe beside it): its first 8 KB, " +
            "the Android boot header, are encrypted in a text block put in front of it. fastboot (and this app) " +
            "can't write it as it is, and the phone couldn't start it. Get a plain recovery image instead " +
            "(an .img that starts with an Android boot header).";

        /// <summary>Null for an Android boot image; else why it isn't one.
        /// Knows the scrambled images of some Chinese recovery packs: an
        /// 8-byte little-endian length, that many bytes of base64, then the
        /// image without its first 8 KB.</summary>
        static string WhyNotBootImage(Stream s)
        {
            var head = new byte[64];
            int n = 0, r;
            while (n < head.Length && (r = s.Read(head, n, head.Length - n)) > 0) n += r;
            if (n >= 8 && Encoding.ASCII.GetString(head, 0, 8) == "ANDROID!") return null;
            if (n == head.Length)
            {
                ulong len = BitConverter.ToUInt64(head, 0);
                bool base64 = true;
                for (int i = 8; i < n && base64; i++)
                {
                    char c = (char)head[i];
                    base64 = char.IsLetterOrDigit(c) || c == '+' || c == '/' || c == '=' || c == '\n' || c == '\r';
                }
                if (len > 0 && len < (1 << 20) && base64) return Scrambled;
            }
            return "has no Android boot image header: it is not a recovery image.";
        }

        /// <summary>A zip entry's name for messages: names in Chinese and other
        /// non-UTF-8 code pages come out garbled.</summary>
        static string Shown(ZipArchiveEntry e)
        {
            return e.FullName.All(c => c >= ' ' && c < 127) ? e.FullName : "The .img in this zip";
        }

        public static bool FileHasMagic(string file, string magic)
        {
            using (var f = File.OpenRead(file))
            {
                var b = new byte[magic.Length];
                return f.Read(b, 0, b.Length) == b.Length && Encoding.ASCII.GetString(b) == magic;
            }
        }

        public static PackageInfo InspectRecovery(string path)
        {
            var p = new PackageInfo { Path = path, Name = System.IO.Path.GetFileName(path) };
            if (!File.Exists(path)) { p.Problem = "File not found."; return p; }
            try
            {
                if (HasExt(path, ".img"))
                {
                    string why;
                    using (var f = File.OpenRead(path)) why = WhyNotBootImage(f);
                    if (why == null) p.Kind = PackageKind.RecoveryImage;
                    else p.Problem = "This image " + why;
                    return p;
                }
                if (HasExt(path, ".zip"))
                {
                    using (var z = ZipFile.OpenRead(path))
                    {
                        var imgs = z.Entries.Where(e => e.FullName.EndsWith(".img", StringComparison.OrdinalIgnoreCase)).ToList();
                        var pick = imgs.FirstOrDefault(e => e.Name.Equals("recovery.img", StringComparison.OrdinalIgnoreCase));
                        if (pick == null && imgs.Count == 1) pick = imgs[0];
                        if (pick == null)
                        {
                            p.Problem = imgs.Count == 0 ? "No .img in this zip: pick the recovery image itself."
                                : "Several images in this zip and none is called recovery.img: unpack it and pick the right one.";
                            return p;
                        }
                        string why;
                        using (var s = pick.Open()) why = WhyNotBootImage(s);
                        if (why != null)
                        {
                            p.Problem = Shown(pick) + (Shown(pick) == pick.FullName ? " in the zip " : " ") + why;
                            return p;
                        }
                        p.Kind = PackageKind.RecoveryImage;
                        p.ZipEntry = pick.FullName;
                        p.IsArchive = true;
                        return p;
                    }
                }
            }
            catch (InvalidDataException) { p.Problem = "The zip is damaged or not a zip."; return p; }
            catch (IOException e) { p.Problem = "Could not read the file: " + e.Message; return p; }
            p.Problem = "Pick the recovery image (.img) or the zip it came in.";
            return p;
        }

        // ---------------------------------------------------------------- unpacking

        public static void NeedSpace(string dir, long bytes)
        {
            try
            {
                var drive = new DriveInfo(System.IO.Path.GetPathRoot(System.IO.Path.GetFullPath(dir)));
                if (drive.AvailableFreeSpace < bytes)
                    throw new FlashException("Not enough free space on " + drive.Name + ": " + (bytes >> 20) + " MB needed, " + (drive.AvailableFreeSpace >> 20) + " MB free.");
            }
            catch (ArgumentException) { }
        }

        /// <summary>Unpacks a zip into dest with progress (entries already there
        /// with the same size are kept). want: null for all entries.</summary>
        public static void ExtractZip(string zip, string dest, ILog log, CancellationToken ct, Func<string, bool> want = null)
        {
            string root = System.IO.Path.GetFullPath(dest);
            Directory.CreateDirectory(root);
            using (var z = ZipFile.OpenRead(zip))
            {
                var entries = z.Entries.Where(e => !e.FullName.EndsWith("/") && (want == null || want(e.FullName))).ToList();
                long total = 0, done = 0;
                foreach (var e in entries) total += e.Length;
                long missing = 0;
                foreach (var e in entries)
                {
                    string f = System.IO.Path.Combine(root, e.FullName);
                    if (!(File.Exists(f) && new FileInfo(f).Length == e.Length)) missing += e.Length;
                }
                NeedSpace(root, missing + (64 << 20));
                var buf = new byte[1 << 20];
                foreach (var e in entries)
                {
                    string target = System.IO.Path.GetFullPath(System.IO.Path.Combine(root, e.FullName));
                    if (!target.StartsWith(root.TrimEnd(System.IO.Path.DirectorySeparatorChar) + System.IO.Path.DirectorySeparatorChar))
                        throw new FlashException("The zip has an entry outside its folder: " + e.FullName);
                    if (File.Exists(target) && new FileInfo(target).Length == e.Length)
                    {
                        log.Line("  " + e.FullName + " (already unpacked)");
                        done += e.Length;
                        continue;
                    }
                    log.Line("  " + e.FullName + " (" + (e.Length >> 20) + " MB)");
                    Directory.CreateDirectory(System.IO.Path.GetDirectoryName(target));
                    string part = target + ".part";
                    using (var input = e.Open())
                    using (var output = File.Create(part))
                    {
                        int n;
                        while ((n = input.Read(buf, 0, buf.Length)) > 0)
                        {
                            ct.ThrowIfCancellationRequested();
                            output.Write(buf, 0, n);
                            done += n;
                            if (total > 0) log.Progress("Unpacking: " + (done * 100 / total) + " %");
                        }
                    }
                    if (File.Exists(target)) File.Delete(target);
                    File.Move(part, target);
                }
            }
        }

        /// <summary>Unpacks a .tgz / .tar with tar (Windows 10 1803 and later
        /// have tar.exe).</summary>
        public static void ExtractTar(string archive, string dest, ILog log, CancellationToken ct)
        {
            string tar = "tar";
            if (Runner.IsWindows)
            {
                tar = System.IO.Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.System), "tar.exe");
                if (!File.Exists(tar))
                    throw new FlashException("This Windows has no tar.exe (Windows 10 version 1803 or later has it). Unpack the ROM with 7-Zip and pick the folder.");
            }
            NeedSpace(dest, new FileInfo(archive).Length * 5 / 2);
            Directory.CreateDirectory(dest);
            var r = Runner.Run(tar, new[] { "-xvf", archive, "-C", dest }, log, ct);
            if (r.Cancelled) throw new OperationCanceledException();
            if (!r.Ok) throw new FlashException("Unpacking failed (tar exit code " + r.ExitCode + "). Is the download complete?");
        }

        // ---------------------------------------------------------------- checksums

        public static string Sha256(string file, ILog log, CancellationToken ct)
        {
            using (var sha = SHA256.Create())
            using (var f = File.OpenRead(file))
            {
                var buf = new byte[1 << 20];
                long total = f.Length, done = 0;
                int n;
                while ((n = f.Read(buf, 0, buf.Length)) > 0)
                {
                    ct.ThrowIfCancellationRequested();
                    sha.TransformBlock(buf, 0, n, null, 0);
                    done += n;
                    if (total > 0) log.Progress("Checking " + System.IO.Path.GetFileName(file) + ": " + (done * 100 / total) + " %");
                }
                sha.TransformFinalBlock(buf, 0, 0);
                return BitConverter.ToString(sha.Hash).Replace("-", "").ToLowerInvariant();
            }
        }

        /// <summary>Checks the files SHA256SUMS lists (sha256sum format).
        /// Returns how many were checked; throws on a mismatch.</summary>
        public static int VerifySums(string dir, ILog log, CancellationToken ct)
        {
            string sums = System.IO.Path.Combine(dir, "SHA256SUMS");
            if (!File.Exists(sums)) { log.Line("No SHA256SUMS in the package: images not checked."); return 0; }
            int count = 0;
            foreach (var raw in File.ReadAllLines(sums))
            {
                var m = Regex.Match(raw.Trim(), @"^([0-9a-fA-F]{64})\s+\*?(.+)$");
                if (!m.Success) continue;
                string name = m.Groups[2].Value.Trim();
                string f = System.IO.Path.Combine(dir, name);
                if (!File.Exists(f)) throw new FlashException(name + " is missing from the package.");
                string got = Sha256(f, log, ct);
                if (got != m.Groups[1].Value.ToLowerInvariant())
                    throw new FlashException(name + " is damaged (checksum mismatch). Download the package again.");
                log.Line("  " + name + ": checksum OK");
                count++;
            }
            return count;
        }
    }
}
