using System;
using System.Drawing;
using System.Windows.Forms;

namespace CezanneFlasher
{
    /// <summary>How to turn on USB debugging and allow this computer.
    /// DialogResult.Retry: restart adb so the phone asks again.</summary>
    public sealed class AdbHelpForm : Form
    {
        static int S(int px) { return Theme.S(px); }

        public AdbHelpForm()
        {
            SuspendLayout();
            AutoScaleMode = AutoScaleMode.None;
            Font = Theme.Body;
            BackColor = Theme.Back;
            Text = "How to turn on USB debugging";
            var wa = Screen.FromPoint(Cursor.Position).WorkingArea;
            Size = new Size(Math.Min(S(760), wa.Width - S(16)), Math.Min(S(700), wa.Height - S(16)));
            MinimumSize = new Size(Math.Min(S(480), wa.Width), Math.Min(S(400), wa.Height));
            MinimizeBox = false;
            ShowInTaskbar = false;
            StartPosition = FormStartPosition.CenterParent;

            string fp = Tools.AdbKeyFingerprint();
            string text =
                "USB debugging lets this app talk to the phone while Android runs: it reads the phone's state " +
                "(model, bootloader) and restarts it into fastboot mode by itself. Fastboot mode and TWRP / OrangeFox " +
                "don't need it.\r\n\r\n" +
                "1. Turn on Developer options\r\n" +
                "   LineageOS: Settings > About phone > tap \"Build number\" 7 times (enter your PIN if asked), " +
                "until it says \"You are now a developer\".\r\n" +
                "   MIUI: Settings > About phone > tap \"MIUI version\" 7 times, until it says \"You are now a developer\".\r\n\r\n" +
                "2. Turn on USB debugging\r\n" +
                "   LineageOS: Settings > System > Developer options > USB debugging: on.\r\n" +
                "   MIUI: Settings > Additional settings > Developer options > USB debugging: on (wait for the warnings and confirm them).\r\n\r\n" +
                "3. Allow this computer\r\n" +
                "   Connect the phone with the cable and unlock its screen. The phone asks \"Allow USB debugging?\" and shows " +
                "the computer's key fingerprint. Check that it is this computer's (below), tick \"Always allow from this computer\" " +
                "and tap Allow.\r\n\r\n" +
                "   This computer's fingerprint:\r\n" +
                "   " + (fp ?? "(not made yet: adb makes its key when it first starts; open this window again then)") + "\r\n\r\n" +
                "No prompt on the phone?\r\n" +
                "   - Unplug the cable and plug it in again, with the phone's screen unlocked.\r\n" +
                "   - Pull down the notifications, tap the USB notification and pick \"File transfer\".\r\n" +
                "   - Click \"Show the prompt again\" below (restarts adb on this computer).\r\n" +
                "   - The main window says Windows has no driver for the phone? Click \"Install driver\" there.\r\n" +
                "   - Still nothing: Developer options > \"Revoke USB debugging authorizations\", then plug in again.\r\n" +
                "   - Try another cable or USB port: some cables only charge.\r\n\r\n" +
                "Without USB debugging, fastboot mode works anyway: power the phone off, then hold Volume Down + Power " +
                "until FASTBOOT shows, and connect it.";

            var box = new TextBox
            {
                Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, WordWrap = true, Dock = DockStyle.Fill,
                BackColor = Theme.Card, ForeColor = Theme.Text, Text = text, Font = Theme.Body, BorderStyle = BorderStyle.None,
            };
            var boxHost = new Panel { Dock = DockStyle.Fill, Padding = new Padding(S(20), S(16), S(12), S(8)), BackColor = Theme.Card };
            boxHost.Controls.Add(box);

            var row = new Row { Dock = DockStyle.Bottom, AutoHeight = true, Padding = new Padding(S(16), S(12), S(16), S(12)), BackColor = Theme.Back };
            var spacer = new Label { AutoSize = false, BackColor = Color.Transparent };
            var again = Theme.Btn("Show the prompt again", null);
            again.DialogResult = DialogResult.Retry;
            var close = Theme.Btn("Close", null);
            close.DialogResult = DialogResult.Cancel;
            row.Controls.Add(spacer);
            row.Controls.Add(again);
            row.Controls.Add(close);
            row.Fill = spacer;

            Controls.Add(boxHost);
            Controls.Add(row);
            CancelButton = close;
            ResumeLayout(false);
            PerformLayout();
            Shown += (s, e) => { box.SelectionLength = 0; close.Focus(); };
        }
    }
}
