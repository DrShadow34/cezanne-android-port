using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Text;
using System.Threading;

namespace CezanneFlasher
{
    /// <summary>Where the tools' output goes: whole lines to the log, progress
    /// lines (ended by a carriage return) to a status line.</summary>
    public interface ILog
    {
        void Line(string text);
        void Progress(string text);
    }

    public sealed class FlashException : Exception
    {
        public FlashException(string message) : base(message) { }
    }

    public sealed class ProcResult
    {
        public int ExitCode = -1;
        public string Output = "";
        public bool TimedOut;
        public bool Cancelled;
        public bool Ok { get { return ExitCode == 0 && !TimedOut && !Cancelled; } }
    }

    /// <summary>Runs a command line tool, streams its output (stdout and stderr:
    /// fastboot reports on stderr) and collects it.</summary>
    public static class Runner
    {
        public static bool IsWindows
        {
            get { return Environment.OSVersion.Platform == PlatformID.Win32NT; }
        }

        /// <summary>One argument quoted for CreateProcess (the rules .NET uses to
        /// split ProcessStartInfo.Arguments on every platform).</summary>
        public static string Quote(string a)
        {
            if (a.Length > 0 && a.IndexOfAny(new[] { ' ', '\t', '"' }) < 0)
                return a;
            var sb = new StringBuilder("\"");
            int bs = 0;
            foreach (char c in a)
            {
                if (c == '\\') { bs++; continue; }
                if (c == '"') { sb.Append('\\', bs * 2 + 1); sb.Append('"'); bs = 0; continue; }
                sb.Append('\\', bs); bs = 0;
                sb.Append(c);
            }
            sb.Append('\\', bs * 2);
            sb.Append('"');
            return sb.ToString();
        }

        public static string Join(IEnumerable<string> args)
        {
            var parts = new List<string>();
            foreach (var a in args) parts.Add(Quote(a));
            return string.Join(" ", parts.ToArray());
        }

        public static ProcResult Run(string exe, IList<string> args, ILog log, CancellationToken ct,
            int timeoutSec = 0, bool echo = true, string workDir = null, string pathPrefix = null)
        {
            return RunRaw(exe, Join(args), log, ct, timeoutSec, echo, workDir, pathPrefix);
        }

        /// <summary>As Run, with the argument string as given (cmd.exe has its
        /// own quoting).</summary>
        public static ProcResult RunRaw(string exe, string arguments, ILog log, CancellationToken ct,
            int timeoutSec = 0, bool echo = true, string workDir = null, string pathPrefix = null)
        {
            var psi = new ProcessStartInfo(exe, arguments)
            {
                UseShellExecute = false,
                RedirectStandardOutput = true,
                RedirectStandardError = true,
                RedirectStandardInput = true,
                CreateNoWindow = true,
            };
            if (workDir != null) psi.WorkingDirectory = workDir;
            if (pathPrefix != null)
            {
                string old;
                psi.Environment.TryGetValue("PATH", out old);
                psi.Environment["PATH"] = pathPrefix + Path.PathSeparator + (old ?? "");
            }

            var res = new ProcResult();
            var all = new StringBuilder();
            var gate = new object();
            Action<string, bool> emit = (text, progress) =>
            {
                lock (gate)
                {
                    if (!progress) all.Append(text).Append('\n');
                    if (!echo || log == null) return;
                    if (progress) log.Progress(text.Trim());
                    else log.Line(text);
                }
            };

            var p = new Process { StartInfo = psi };
            try
            {
                p.Start();
            }
            catch (Exception e)
            {
                throw new FlashException("Could not start " + Path.GetFileName(exe) + ": " + e.Message);
            }
            using (p)
            {
                // no input: a "pause" in a script reads end of file and goes on
                try { p.StandardInput.Close(); } catch (IOException) { }
                var outPump = new Pump(p.StandardOutput, emit);
                var errPump = new Pump(p.StandardError, emit);
                var sw = Stopwatch.StartNew();
                while (!p.WaitForExit(100))
                {
                    if (ct.IsCancellationRequested) { res.Cancelled = true; KillTree(p); break; }
                    if (timeoutSec > 0 && sw.Elapsed.TotalSeconds > timeoutSec) { res.TimedOut = true; KillTree(p); break; }
                }
                p.WaitForExit(5000);
                // a server the tool started (adb) may hold the pipes open: don't wait for it
                outPump.Join(3000);
                errPump.Join(3000);
                res.ExitCode = p.HasExited ? p.ExitCode : -1;
            }
            lock (gate) res.Output = all.ToString();
            return res;
        }

        static void KillTree(Process p)
        {
            try
            {
                if (IsWindows)
                {
                    var k = new ProcessStartInfo("taskkill", "/PID " + p.Id + " /T /F")
                    {
                        UseShellExecute = false,
                        CreateNoWindow = true,
                    };
                    using (var kp = Process.Start(k)) kp.WaitForExit(10000);
                }
                if (!p.HasExited) p.Kill();
            }
            catch (Exception) { }
        }

        sealed class Pump
        {
            readonly TextReader reader;
            readonly Action<string, bool> emit;
            readonly Thread thread;

            public Pump(TextReader reader, Action<string, bool> emit)
            {
                this.reader = reader;
                this.emit = emit;
                thread = new Thread(Loop) { IsBackground = true };
                thread.Start();
            }

            public void Join(int ms) { thread.Join(ms); }

            // "\n" ends a line; "\r" a progress line (adb sideload, tar), unless
            // a "\n" follows, then it is a Windows line end
            void Loop()
            {
                var sb = new StringBuilder();
                var buf = new char[4096];
                string pending = null;
                try
                {
                    int n;
                    while ((n = reader.Read(buf, 0, buf.Length)) > 0)
                    {
                        for (int i = 0; i < n; i++)
                        {
                            char c = buf[i];
                            if (pending != null)
                            {
                                string text = pending;
                                pending = null;
                                if (c == '\n') { emit(text, false); continue; }
                            }
                            if (c == '\r')
                            {
                                pending = sb.ToString();
                                sb.Length = 0;
                                emit(pending, true);
                            }
                            else if (c == '\n')
                            {
                                emit(sb.ToString(), false);
                                sb.Length = 0;
                            }
                            else sb.Append(c);
                        }
                    }
                }
                catch (IOException) { }
                catch (ObjectDisposedException) { }
                if (pending != null && pending.Trim().Length > 0) emit(pending, false);
                if (sb.Length > 0) emit(sb.ToString(), false);
            }
        }
    }
}
