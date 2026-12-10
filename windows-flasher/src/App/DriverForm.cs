using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace CezanneFlasher
{
    /// <summary>USB drivers: the phone-like USB devices Windows sees, Google's
    /// driver for them (DriverInstall), and Zadig as the fallback.</summary>
    public sealed class DriverForm : Form, ILog
    {
        readonly Tools tools;
        readonly TextBox txt;
        readonly OneLine status;
        readonly List<Button> buttons = new List<Button>();
        readonly List<string> log = new List<string>();
        IntPtr handle;
        bool busy;

        static int S(int px) { return Theme.S(px); }

        const string Help =
            "Windows needs a driver for the phone's adb (Android with USB debugging, recoveries) and for fastboot mode. " +
            "\"Install driver\" installs Google's USB driver for every phone interface listed below as NO DRIVER " +
            "(Windows asks for administrator rights).\r\n\r\n" +
            "If that fails: \"Open Zadig\", then in Zadig: Options > List All Devices, pick the phone (its USB ID is listed below), " +
            "driver WinUSB, Install Driver. Close Zadig and click Refresh.\r\n\r\n";

        public DriverForm(Tools tools)
        {
            this.tools = tools;
            SuspendLayout();
            AutoScaleMode = AutoScaleMode.None;
            Font = Theme.Body;
            BackColor = Theme.Back;
            Text = "USB drivers";
            var wa = Screen.FromPoint(Cursor.Position).WorkingArea;
            Size = new Size(Math.Min(S(820), wa.Width - S(16)), Math.Min(S(600), wa.Height - S(16)));
            MinimumSize = new Size(Math.Min(S(560), wa.Width), Math.Min(S(400), wa.Height));
            MinimizeBox = false;
            ShowInTaskbar = false;
            StartPosition = FormStartPosition.CenterParent;

            txt = new TextBox
            {
                Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, WordWrap = true, Dock = DockStyle.Fill,
                BackColor = Theme.Card, ForeColor = Theme.Text, Font = Theme.Body, BorderStyle = BorderStyle.None,
            };
            var host = new Panel { Dock = DockStyle.Fill, Padding = new Padding(S(20), S(16), S(12), S(8)), BackColor = Theme.Card };
            host.Controls.Add(txt);

            var row = new Row { Dock = DockStyle.Bottom, AutoHeight = true, Padding = new Padding(S(16), S(10), S(16), S(4)), BackColor = Theme.Back };
            row.Controls.Add(Btn(Theme.Btn("Install driver", (s, e) => Run(Install), true)));
            row.Controls.Add(Btn(Theme.Btn("Open Zadig", (s, e) => Run(OpenZadig))));
            row.Controls.Add(Btn(Theme.Btn("Device Manager", (s, e) => Start("devmgmt.msc"))));
            row.Controls.Add(Btn(Theme.Btn("Refresh", (s, e) => ListDevices())));
            var spacer = new Label { AutoSize = false, BackColor = Color.Transparent };
            row.Controls.Add(spacer);
            row.Fill = spacer;
            var close = Btn(Theme.Btn("Close", (s, e) => Close()));
            row.Controls.Add(close);
            foreach (Control c in row.Controls) c.Margin = new Padding(0, 0, S(8), 0);

            var statusRow = new Row { Dock = DockStyle.Bottom, AutoHeight = true, Padding = new Padding(S(16), S(4), S(16), S(10)), BackColor = Theme.Back };
            status = new OneLine { Font = Theme.Body, ForeColor = Theme.Secondary };
            statusRow.Controls.Add(status);
            statusRow.Fill = status;

            Controls.Add(host);
            Controls.Add(row);
            Controls.Add(statusRow);
            CancelButton = close;
            ResumeLayout(false);
            PerformLayout();
        }

        Button Btn(Button b)
        {
            buttons.Add(b);
            return b;
        }

        protected override void OnLoad(EventArgs e)
        {
            base.OnLoad(e);
            handle = Handle;
            ListDevices();
        }

        protected override void OnFormClosing(FormClosingEventArgs e)
        {
            if (busy) { e.Cancel = true; return; }
            base.OnFormClosing(e);
        }

        void ListDevices()
        {
            var lines = new List<string>();
            try
            {
                foreach (var d in UsbScan.Devices())
                {
                    string kind = d.AndroidInterface ? (d.Fastboot ? "  [fastboot]" : "  [adb]") : "";
                    if (d.NeedsAndroidDriver) lines.Add("NO DRIVER   " + d.Name + "   " + UsbScan.Short(d.Id) + kind + "   (problem code " + d.Problem + ")");
                    else if (d.NoDriver && d.PhoneLike) lines.Add("problem " + d.Problem + "   " + d.Name + "   " + UsbScan.Short(d.Id) + kind);
                    else if (d.PhoneLike) lines.Add("ok          " + d.Name + "   " + UsbScan.Short(d.Id) + kind);
                }
            }
            catch (Exception ex) { lines.Add("(could not list the devices: " + ex.Message + ")"); }
            if (lines.Count == 0) lines.Add("No phone-like USB device is connected.");
            string done = log.Count > 0 ? "\r\n\r\nLast run:\r\n" + string.Join("\r\n", log.ToArray()) : "";
            txt.Text = Help + "Phone-like USB devices now:\r\n" + string.Join("\r\n", lines.ToArray()) + done;
        }

        async void Run(Action<CancellationToken> work)
        {
            if (busy) return;
            busy = true;
            foreach (var b in buttons) b.Enabled = false;
            log.Clear();
            try { await Task.Run(() => work(CancellationToken.None)); }
            catch (FlashException ex) { MessageBox.Show(this, ex.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Error); }
            catch (Exception ex) { MessageBox.Show(this, "Unexpected error: " + ex.Message, Text, MessageBoxButtons.OK, MessageBoxIcon.Error); }
            finally
            {
                busy = false;
                foreach (var b in buttons) b.Enabled = true;
            }
            ListDevices();
        }

        void Install(CancellationToken ct)
        {
            if (DriverInstall.Install(tools, handle, this, ct)) Progress("The driver is installed.");
            else throw new FlashException("Windows still has no working driver for some of them: see the list. Try Zadig then.");
        }

        void OpenZadig(CancellationToken ct)
        {
            string exe = Path.Combine(tools.Base, Path.GetFileName(Tools.ZadigUrl));
            if (!File.Exists(exe)) Tools.Download(Tools.ZadigUrl, exe, this, ct);
            Progress("Zadig started: follow the steps above.");
            Start(exe);
        }

        void Start(string exe)
        {
            try { using (Process.Start(new ProcessStartInfo(exe) { UseShellExecute = true })) { } }
            catch (System.ComponentModel.Win32Exception ex)
            {
                if (ex.NativeErrorCode != 1223) BeginInvoke(new Action(() => MessageBox.Show(this, "Could not start " + exe + ": " + ex.Message, Text)));
            }
        }

        public void Line(string text)
        {
            lock (log) log.Add(text);
            Progress(text);
        }

        public void Progress(string text)
        {
            if (!IsHandleCreated) return;
            BeginInvoke(new Action(() => status.Text = text));
        }
    }
}
