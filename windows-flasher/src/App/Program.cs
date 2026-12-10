using System;
using System.IO;
using System.Threading;
using System.Windows.Forms;

namespace CezanneFlasher
{
    static class Program
    {
        [STAThread]
        static void Main(string[] args)
        {
            // the elevated half of "Install driver" (DriverInstall): no window
            if (args.Length >= 3 && args[0] == "--install-driver")
            {
                Environment.ExitCode = DriverInstall.Elevated(args);
                return;
            }
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);
            Application.SetUnhandledExceptionMode(UnhandledExceptionMode.CatchException);
            Application.ThreadException += (s, e) => Report(e.Exception);
            AppDomain.CurrentDomain.UnhandledException += (s, e) => Report(e.ExceptionObject as Exception);
            Tools.EnableTls();
            string dir = Path.GetDirectoryName(Application.ExecutablePath);
            using (var single = new Mutex(true, "CezanneFlasher-" + dir.GetHashCode().ToString("x"), out bool first))
            {
                if (!first)
                {
                    MessageBox.Show("Cezanne Flasher is already running.", "Cezanne Flasher");
                    return;
                }
                Application.Run(new MainForm(Tools.PickBase(dir)));
            }
        }

        static void Report(Exception e)
        {
            MessageBox.Show("Unexpected error:\n\n" + (e == null ? "(unknown)" : e.ToString()), "Cezanne Flasher",
                MessageBoxButtons.OK, MessageBoxIcon.Error);
        }
    }
}
