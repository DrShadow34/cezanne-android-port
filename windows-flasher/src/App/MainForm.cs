using System;
using System.Drawing;
using System.IO;
using System.Linq;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace CezanneFlasher
{
    public sealed class MainForm : Form, ILog
    {
        const string Title = "Cezanne Flasher";

        readonly Tools tools;
        readonly Flasher flasher;
        readonly SemaphoreSlim gate = new SemaphoreSlim(1, 1);   // one adb / fastboot user at a time
        readonly object fileLock = new object();
        CancellationTokenSource cts;
        bool busy, polling, closing;
        StreamWriter logFile;
        IntPtr handle;
        DeviceState phone;   // the last state found
        string lastUsb;      // the last Windows USB finding written to the log

        // the phone card
        Row header;
        Stack headerText;
        Label phoneIcon, phoneTitle, phoneSub;
        Pill pillBoot;
        Button btnRestart, btnRefresh;
        ContextMenuStrip restartMenu;
        // what to do next
        Stack noticeHost;
        InfoBar notice;
        // the three jobs
        TabControl tabs;
        Label lblRec, lblLos, lblMiui;
        OneLine lblMiuiFolder;
        ComboBox cmbMiui;
        string miuiFolder;
        bool stopNoAsk;   // the running job can stop at any moment (a download)
        Button btnRecFlash, btnLosFlash, btnMiuiFlash, btnVbmeta;
        TextBox txtRec, txtVbmeta, txtLos, txtMiui, txtLog;
        CheckBox chkStartRec, chkVbmeta, chkKeepLos;
        RadioButton radClean, radKeep;
        // bottom
        Panel logPanel;
        OneLine lblStatus, lblTools;
        ProgressBar bar;
        Button btnStop;
        ToolStripMenuItem miTools, miDrivers;

        PackageInfo recPkg, losPkg, miuiPkg;
        readonly System.Windows.Forms.Timer poll = new System.Windows.Forms.Timer { Interval = 3000 };
        readonly ToolTip tip = new ToolTip();

        static int S(int px) { return Theme.S(px); }

        public MainForm(string baseDir)
        {
            tools = new Tools(baseDir);
            flasher = new Flasher(tools, this)
            {
                Ask = q => (bool)Invoke(new Func<bool>(() =>
                    MessageBox.Show(this, q, Title, MessageBoxButtons.YesNo, MessageBoxIcon.Question, MessageBoxDefaultButton.Button1) == DialogResult.Yes)),
                Tell = m => Invoke(new Action(() =>
                    MessageBox.Show(this, m, Title, MessageBoxButtons.OK, MessageBoxIcon.Information))),
            };
            flasher.UsbScan = UsbScan.Find;
            flasher.FixDriver = usb =>
            {
                if (!flasher.Ask("Windows has no driver for the phone" + (usb.Fastboot ? " in fastboot mode" : "") + " (USB ID " + usb.UsbId +
                        "), so the app can't reach it.\n\nInstall Google's USB driver now? Windows asks for administrator rights."))
                    return false;
                return DriverInstall.Install(tools, handle, this, flasher.Token);
            };
            Build();
            poll.Tick += (s, e) => PollNow();
        }

        // ---------------------------------------------------------------- layout

        static Label Heading(string text)
        {
            var l = Theme.Para(text, Theme.Heading);
            l.Margin = new Padding(0, 0, 0, S(6));
            return l;
        }

        static Label Body(string text, Color? color = null)
        {
            var l = Theme.Para(text, Theme.Body, color);
            l.Margin = new Padding(0, 0, 0, S(8));
            return l;
        }

        static Label Note(string text, int indent = 0)
        {
            var l = Theme.Para(text, Theme.Small, Theme.Secondary);
            l.Margin = new Padding(indent, 0, 0, S(6));
            return l;
        }

        static Label Caption(string text)
        {
            var l = Theme.Para(text, Theme.Strong);
            l.Margin = new Padding(0, S(6), 0, S(4));
            return l;
        }

        static Label Detected()
        {
            var l = Theme.Para("", Theme.Body);
            l.Visible = false;
            l.Margin = new Padding(0, 0, 0, S(6));
            return l;
        }

        static Row FileRow(Control box, params Button[] buttons)
        {
            var r = new Row { Fill = box, Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right, Margin = new Padding(0, 0, 0, S(6)), BackColor = Color.Transparent };
            r.Controls.Add(box);
            foreach (var b in buttons) r.Controls.Add(b);
            return r;
        }

        static CheckBox Check(string text, bool on = false)
        {
            var c = new CheckBox { Text = text, Checked = on, AutoSize = false, Font = Theme.Body, UseMnemonic = false, Margin = new Padding(0, S(8), 0, S(2)), BackColor = Color.Transparent };
            return c;
        }

        /// <summary>A tab: its text and options scroll; the action button sits
        /// in a bar at the bottom, always in sight.</summary>
        static Stack Page(TabControl tabs, string title, Button action)
        {
            var page = new TabPage(title) { UseVisualStyleBackColor = true, Padding = new Padding(0) };
            var st = new Stack { Dock = DockStyle.Fill, AutoScroll = true, Padding = new Padding(S(24), S(14), S(24), S(10)), BackColor = Theme.Card };
            var foot = new Row { Dock = DockStyle.Bottom, AutoHeight = true, Padding = new Padding(S(24), S(10), S(24), S(12)), BackColor = Theme.Card };
            foot.Paint += (s, e) => { using (var p = new Pen(Theme.Line)) e.Graphics.DrawLine(p, 0, 0, foot.Width, 0); };
            var spacer = new Label { AutoSize = false, BackColor = Color.Transparent };
            action.Margin = new Padding(0);
            foot.Controls.Add(spacer);
            foot.Controls.Add(action);
            foot.Fill = spacer;
            page.Controls.Add(st);     // the fill first: docked last
            page.Controls.Add(foot);
            tabs.TabPages.Add(page);
            return st;
        }

        void Build()
        {
            SuspendLayout();
            AutoScaleMode = AutoScaleMode.None;
            Font = Theme.Body;
            BackColor = Theme.Back;
            Text = Title + " " + Application.ProductVersion + " - Redmi K30 Ultra (cezanne)";
            StartPosition = FormStartPosition.CenterScreen;
            var wa = Screen.FromPoint(Cursor.Position).WorkingArea;
            Size = new Size(Math.Min(S(1000), wa.Width - S(16)), Math.Min(S(860), wa.Height - S(16)));
            MinimumSize = new Size(Math.Min(S(720), wa.Width), Math.Min(S(560), wa.Height));

            // menu
            var menu = new MenuStrip { Font = Theme.Body, BackColor = Theme.Back, Padding = new Padding(S(8), S(2), 0, S(2)) };
            miTools = new ToolStripMenuItem("Tools");
            miTools.DropDownItems.Add("Download / update platform-tools (adb, fastboot)", null, (s, e) => DownloadTools());
            miDrivers = new ToolStripMenuItem("USB drivers...", null, (s, e) => ShowDrivers());
            miTools.DropDownItems.Add(miDrivers);
            miTools.DropDownItems.Add(new ToolStripSeparator());
            miTools.DropDownItems.Add("Open the log folder", null, (s, e) => OpenFolder(tools.LogDir));
            var miHelp = new ToolStripMenuItem("Help");
            miHelp.DropDownItems.Add("How to turn on USB debugging", null, (s, e) => AdbHelp());
            miHelp.DropDownItems.Add("Read me", null, (s, e) => OpenReadme());
            miHelp.DropDownItems.Add("About", null, (s, e) => MessageBox.Show(this,
                Title + " " + Application.ProductVersion + "\n\nFlashes a custom recovery, LineageOS 24 or stock MIUI onto the Redmi K30 Ultra (cezanne) with Google's adb and fastboot.",
                Title, MessageBoxButtons.OK, MessageBoxIcon.Information));
            menu.Items.Add(miTools);
            menu.Items.Add(miHelp);
            MainMenuStrip = menu;

            // the phone card
            header = new Row { AlignTop = true, AutoHeight = true, Dock = DockStyle.Top, BackColor = Theme.Card, Padding = new Padding(S(24), S(12), S(24), S(12)) };
            header.Paint += (s, e) => { using (var p = new Pen(Theme.Line)) e.Graphics.DrawLine(p, 0, header.Height - 1, header.Width, header.Height - 1); };
            phoneIcon = new Label { AutoSize = false, Font = Theme.BigIcon, ForeColor = Theme.Accent, Text = Theme.Glyph('', ""), UseMnemonic = false, Margin = new Padding(0, S(2), S(18), 0), BackColor = Color.Transparent };
            headerText = new Stack { BackColor = Color.Transparent };
            phoneTitle = Theme.Para("Looking for the phone...", Theme.Title);
            phoneTitle.Margin = new Padding(0, 0, 0, S(2));
            phoneSub = Theme.Para("", Theme.Body, Theme.Secondary);
            phoneSub.Margin = new Padding(0, 0, 0, S(8));
            phoneSub.Visible = false;
            pillBoot = new Pill { Anchor = AnchorStyles.Top | AnchorStyles.Left };
            pillBoot.Set("", Theme.Text, Theme.Back);
            headerText.Controls.Add(phoneTitle);
            headerText.Controls.Add(phoneSub);
            headerText.Controls.Add(pillBoot);
            btnRestart = Theme.Btn("Restart phone...", (s, e) => restartMenu.Show(btnRestart, new Point(0, btnRestart.Height)));
            btnRefresh = Theme.Btn("Refresh", (s, e) => PollNow());
            restartMenu = new ContextMenuStrip { Font = Theme.Body };
            restartMenu.Items.Add("Into the system", null, (s, e) => RunOp("Restart into the system", () => flasher.Reboot("system")));
            restartMenu.Items.Add("Into the recovery", null, (s, e) => RunOp("Restart into the recovery", () => flasher.Reboot("recovery")));
            restartMenu.Items.Add("Into fastboot mode", null, (s, e) => RunOp("Restart into fastboot mode", () => flasher.Reboot("bootloader")));
            var headerButtons = new FlowLayoutPanel { AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, WrapContents = false, Margin = new Padding(S(12), 0, 0, 0), BackColor = Color.Transparent };
            headerButtons.Controls.Add(btnRestart);
            headerButtons.Controls.Add(btnRefresh);
            header.Controls.Add(phoneIcon);
            header.Controls.Add(headerText);
            header.Controls.Add(headerButtons);
            header.Fill = headerText;

            // what to do next
            noticeHost = new Stack { AutoHeight = true, Dock = DockStyle.Top, Padding = new Padding(S(16), S(12), S(16), 0), BackColor = Theme.Back };
            notice = new InfoBar { Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right };
            noticeHost.Controls.Add(notice);

            // the three jobs
            var tabsHost = new Panel { Dock = DockStyle.Fill, Padding = new Padding(S(16), S(12), S(16), S(8)), BackColor = Theme.Back };
            tabs = new TabControl { Dock = DockStyle.Fill, Font = Theme.Body, Padding = new Point(S(14), S(6)) };
            RecoveryTab();
            LineageTab();
            MiuiTab();
            tabsHost.Controls.Add(tabs);

            // the log
            logPanel = new Panel { Dock = DockStyle.Bottom, Height = S(120), Padding = new Padding(S(16), 0, S(16), 0), BackColor = Theme.Back };
            txtLog = new TextBox
            {
                Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Vertical, WordWrap = true, Dock = DockStyle.Fill,
                Font = Theme.Mono, BackColor = Theme.Card, ForeColor = Theme.Text, BorderStyle = BorderStyle.FixedSingle,
            };
            var logTitle = new OneLine { Text = "Log", Font = Theme.Strong, Dock = DockStyle.Top, ForeColor = Theme.Text };
            logTitle.Height = logTitle.GetPreferredSize(Size.Empty).Height + S(4);
            logPanel.Controls.Add(txtLog);
            logPanel.Controls.Add(logTitle);

            // status line
            var status = new Row { Dock = DockStyle.Bottom, AutoHeight = true, Padding = new Padding(S(16), S(6), S(16), S(6)), BackColor = Theme.Back };
            lblStatus = new OneLine { Text = "Ready.", Font = Theme.Body, ForeColor = Theme.Text };
            lblTools = new OneLine { Font = Theme.Small, ForeColor = Theme.Secondary, Margin = new Padding(S(12), 0, S(12), 0) };
            bar = new ProgressBar { Style = ProgressBarStyle.Marquee, MarqueeAnimationSpeed = 30, Size = new Size(S(120), S(14)), Visible = false, Margin = new Padding(0, 0, S(4), 0) };
            btnStop = Theme.Btn("Stop", (s, e) => StopOp());
            status.Controls.Add(lblStatus);
            status.Controls.Add(lblTools);
            status.Controls.Add(bar);
            status.Controls.Add(btnStop);
            status.Fill = lblStatus;

            // docked from the last added (outermost) to the first (the fill)
            Controls.Add(tabsHost);
            Controls.Add(noticeHost);
            Controls.Add(header);
            Controls.Add(logPanel);
            Controls.Add(status);
            Controls.Add(menu);
            ResumeLayout(false);
            PerformLayout();
        }

        void RecoveryTab()
        {
            btnRecFlash = Theme.Btn("Flash recovery", (s, e) => FlashRecovery(), true);
            var t = Page(tabs, "Recovery (TWRP / OrangeFox)", btnRecFlash);
            t.Controls.Add(Heading("Install a custom recovery"));
            t.Controls.Add(Body("TWRP or OrangeFox made for the Redmi K30 Ultra (cezanne). Download it yourself, then pick its .img file or the .zip it came in. It replaces the phone's recovery; the system and your data stay as they are."));
            t.Controls.Add(Caption("Recovery file"));
            txtRec = Theme.Box();
            txtRec.TextChanged += (s, e) => InspectRec();
            t.Controls.Add(FileRow(txtRec, Theme.Btn("Browse...", (s, e) => PickFile(txtRec, "Recovery image (*.img; *.zip)|*.img;*.zip|All files|*.*"))));
            lblRec = Detected();
            t.Controls.Add(lblRec);
            chkStartRec = Check("Start the recovery right after flashing", true);
            t.Controls.Add(chkStartRec);
            t.Controls.Add(Note("Recommended: if MIUI starts first, it may put its own recovery back.", S(22)));
            chkVbmeta = Check("Also flash vbmeta with verification off");
            t.Controls.Add(chkVbmeta);
            t.Controls.Add(Note("Only if the recovery's own instructions ask for it.", S(22)));
            txtVbmeta = Theme.Box();
            txtVbmeta.Enabled = false;
            btnVbmeta = Theme.Btn("Browse...", (s, e) => PickFile(txtVbmeta, "vbmeta image (*.img)|*.img|All files|*.*"));
            btnVbmeta.Enabled = false;
            var vbRow = FileRow(txtVbmeta, btnVbmeta);
            vbRow.Padding = new Padding(S(22), 0, 0, 0);
            vbRow.Visible = false;
            t.Controls.Add(vbRow);
            chkVbmeta.CheckedChanged += (s, e) =>
            {
                txtVbmeta.Enabled = btnVbmeta.Enabled = vbRow.Visible = chkVbmeta.Checked;
                t.PerformLayout();
            };
        }

        void LineageTab()
        {
            btnLosFlash = Theme.Btn("Install LineageOS", (s, e) => InstallLineage(), true);
            var t = Page(tabs, "LineageOS 24", btnLosFlash);
            t.Controls.Add(Heading("Install LineageOS 24 (Android 17)"));
            t.Controls.Add(Body("Pick the fastboot package (lineage-...-fastboot.zip, or the folder it was unpacked to), or the recovery package (lineage-...-recovery.zip, installed through TWRP or OrangeFox)."));
            t.Controls.Add(Body("Everything on the phone is erased. The phone must have had MIUI 14 " + DeviceState.LineageFirmware + " before: LineageOS uses that version's firmware (modem, camera...).", Theme.Bad));
            t.Controls.Add(Caption("Package"));
            txtLos = Theme.Box();
            txtLos.TextChanged += (s, e) => InspectLos();
            t.Controls.Add(FileRow(txtLos,
                Theme.Btn("Zip...", (s, e) => PickFile(txtLos, "LineageOS package (*.zip)|*.zip|All files|*.*")),
                Theme.Btn("Folder...", (s, e) => PickFolder(txtLos, "The unpacked LineageOS fastboot package"))));
            lblLos = Detected();
            t.Controls.Add(lblLos);
            chkKeepLos = Check("Keep user data");
            chkKeepLos.Enabled = false;
            t.Controls.Add(chkKeepLos);
            t.Controls.Add(Note("Only for an update whose release notes say it can keep data (fastboot package only).", S(22)));
        }

        void MiuiTab()
        {
            btnMiuiFlash = Theme.Btn("Flash MIUI", (s, e) => FlashMiui(), true);
            var t = Page(tabs, "Stock MIUI", btnMiuiFlash);
            t.Controls.Add(Heading("Go back to stock MIUI"));
            t.Controls.Add(Body("An official MIUI fastboot ROM for cezanne (a .tgz; a \"recovery ROM\" .zip does not work here): download it from Xiaomi below, or pick one you have, as downloaded or unpacked. The ROM's own script flashes it; the bootloader stays unlocked."));

            // from Xiaomi's servers: the newest at once, the others under "Other versions"
            t.Controls.Add(Caption("Download from Xiaomi"));
            var latest = MiuiRoms.Latest;
            lblMiuiFolder = new OneLine { Font = Theme.Small, ForeColor = Theme.Secondary, Margin = new Padding(S(12), 0, S(8), 0) };
            var dlRow = new Row { Fill = lblMiuiFolder, Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right, Margin = new Padding(0, 0, 0, S(4)), BackColor = Color.Transparent };
            var dlLatest = Theme.Btn("Download " + latest.Miui + " " + latest.Version + " (" + latest.SizeText + ")", (s, e) => DownloadMiui(latest));
            dlLatest.Margin = new Padding(0);
            dlRow.Controls.Add(dlLatest);
            dlRow.Controls.Add(lblMiuiFolder);
            dlRow.Controls.Add(Theme.Btn("Save to...", (s, e) => PickMiuiFolder()));
            t.Controls.Add(dlRow);
            t.Controls.Add(Note("The newest MIUI for this phone, and the one LineageOS needs. An interrupted download continues where it stopped; the file is checked against Xiaomi's MD5."));
            var others = new LinkLabel
            {
                Text = "Other versions \u25b8", AutoSize = false, Font = Theme.Body, UseMnemonic = false, LinkColor = Theme.Accent, ActiveLinkColor = Theme.AccentDark,
                LinkBehavior = LinkBehavior.HoverUnderline, Margin = new Padding(0, S(2), 0, S(6)), BackColor = Color.Transparent,
            };
            cmbMiui = new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Font = Theme.Body, Margin = new Padding(0) };
            foreach (var r in MiuiRoms.All) cmbMiui.Items.Add(r.Label);
            cmbMiui.SelectedIndex = MiuiRoms.All.Length > 1 ? 1 : 0;
            var otherRow = FileRow(cmbMiui, Theme.Btn("Download", (s, e) => { if (cmbMiui.SelectedIndex >= 0) DownloadMiui(MiuiRoms.All[cmbMiui.SelectedIndex]); }));
            var otherNote = Note("All official stable MIUI fastboot ROMs for cezanne, newest first. Older ones are for going back to that version: LineageOS needs " + DeviceState.LineageFirmware + ".");
            otherRow.Visible = otherNote.Visible = false;
            others.LinkClicked += (s, e) =>
            {
                otherRow.Visible = otherNote.Visible = !otherRow.Visible;
                others.Text = "Other versions " + (otherRow.Visible ? "\u25be" : "\u25b8");
                t.PerformLayout();
            };
            t.Controls.Add(others);
            t.Controls.Add(otherRow);
            t.Controls.Add(otherNote);
            ShowMiuiFolder(MiuiRoms.DefaultFolder(tools.Base));

            t.Controls.Add(Caption("ROM"));
            txtMiui = Theme.Box();
            txtMiui.TextChanged += (s, e) => InspectMiui();
            t.Controls.Add(FileRow(txtMiui,
                Theme.Btn("Archive...", (s, e) => PickFile(txtMiui, "MIUI fastboot ROM (*.tgz; *.tar; *.gz; *.zip)|*.tgz;*.tar;*.gz;*.zip|All files|*.*")),
                Theme.Btn("Folder...", (s, e) => PickFolder(txtMiui, "The unpacked MIUI fastboot ROM"))));
            lblMiui = Detected();
            t.Controls.Add(lblMiui);
            radClean = new RadioButton { Text = "Clean all", Checked = true, AutoSize = false, Font = Theme.Body, UseMnemonic = false, Margin = new Padding(0, S(8), 0, S(2)), BackColor = Color.Transparent };
            t.Controls.Add(radClean);
            t.Controls.Add(Note("Erases everything on the phone. Needed when coming from LineageOS.", S(22)));
            radKeep = new RadioButton { Text = "Keep data", AutoSize = false, Font = Theme.Body, UseMnemonic = false, Margin = new Padding(0, S(8), 0, S(2)), BackColor = Color.Transparent };
            t.Controls.Add(radKeep);
            t.Controls.Add(Note("Only when updating MIUI over MIUI.", S(22)));
        }

        protected override void OnResize(EventArgs e)
        {
            base.OnResize(e);
            // the log takes about a fifth of the window
            if (logPanel != null) logPanel.Height = Math.Max(S(80), Math.Min(S(150), ClientSize.Height / 7));
        }

        // ---------------------------------------------------------------- start / stop

        protected override void OnLoad(EventArgs e)
        {
            base.OnLoad(e);
            handle = Handle;
            try
            {
                Directory.CreateDirectory(tools.LogDir);
                string logPath = Path.Combine(tools.LogDir, "CezanneFlasher-" + DateTime.Now.ToString("yyyyMMdd-HHmmss") + ".log");
                logFile = new StreamWriter(logPath, false) { AutoFlush = true };
            }
            catch (Exception ex) { Line("(no log file: " + ex.Message + ")"); }
            Line(Title + " " + Application.ProductVersion + " - working folder " + tools.Base);
            Line("Windows " + Environment.OSVersion.Version + (Environment.Is64BitOperatingSystem ? ", 64-bit" : ", 32-bit") + ", screen " + (int)Theme.Dpi + " dpi");
            string temp = Path.GetTempPath();
            if (tools.Base.StartsWith(temp, StringComparison.OrdinalIgnoreCase))
                MessageBox.Show(this, "It looks like the app was started from inside the zip. Unpack the whole zip into a folder first (right-click > Extract All) and start it there.", Title, MessageBoxButtons.OK, MessageBoxIcon.Warning);
            UpdateTools();
            SetUi();
            UpdateNotice();
            PollNow();
            poll.Start();
        }

        protected override void OnFormClosing(FormClosingEventArgs e)
        {
            if (busy && !stopNoAsk)
            {
                if (MessageBox.Show(this, "Something is still running. Stopping while the phone is being written leaves it unable to start until you flash again.\n\nStop and close anyway?",
                        Title, MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) != DialogResult.Yes)
                {
                    e.Cancel = true;
                    return;
                }
                if (cts != null) cts.Cancel();
            }
            if (busy && cts != null) cts.Cancel();
            closing = true;
            poll.Stop();
            base.OnFormClosing(e);
            // the adb server would keep platform-tools locked
            if (tools.Present)
                try { Runner.Run(tools.Adb, new[] { "kill-server" }, null, CancellationToken.None, 5, false); } catch (Exception) { }
            lock (fileLock) { if (logFile != null) { logFile.Dispose(); logFile = null; } }
        }

        void SetUi()
        {
            bool idle = !busy;
            foreach (var b in new[] { btnRecFlash, btnLosFlash, btnMiuiFlash, btnRefresh })
                b.Enabled = idle;
            btnRestart.Enabled = idle && phone != null && (phone.IsAdb || phone.Mode == PhoneMode.Fastboot);
            miTools.Enabled = idle;
            btnStop.Enabled = busy;
            bar.Visible = busy;
            foreach (TabPage p in tabs.TabPages) foreach (Control c in p.Controls) c.Enabled = idle;
            notice.EnableActions(idle);
            if (idle) InspectLos();
            header.PerformLayout();
        }

        void UpdateTools()
        {
            if (!tools.Present)
            {
                lblTools.Text = "platform-tools: missing";
                return;
            }
            lblTools.Text = "platform-tools: ready";
            tip.SetToolTip(lblTools, tools.Dir);
            Task.Run(() =>
            {
                string v = null;
                try { v = tools.Version(CancellationToken.None); } catch (Exception) { }
                if (v != null && !closing)
                    BeginInvoke(new Action(() =>
                    {
                        lblTools.Text = v.Replace("fastboot version", "platform-tools").Trim();
                        lblTools.Parent.PerformLayout();
                    }));
            });
            lblTools.Parent.PerformLayout();
        }

        async void RunOp(string title, Action body, bool canStopAnytime = false)
        {
            if (busy) return;
            busy = true;
            stopNoAsk = canStopAnytime;
            SetUi();
            await gate.WaitAsync();
            cts = new CancellationTokenSource();
            flasher.Token = cts.Token;
            Line("");
            Line("=== " + title + " (" + DateTime.Now.ToString("HH:mm:ss") + ")");
            Progress(title + "...");
            string error = null;
            try
            {
                await Task.Run(body);
                Line("=== Finished: " + title);
                Progress("Finished: " + title);
            }
            catch (OperationCanceledException)
            {
                Line(stopNoAsk ? "=== Stopped. What arrived is kept: downloading it again continues from there." : "=== Stopped.");
                Progress("Stopped.");
            }
            catch (FlashException ex) { error = ex.Message; Line("ERROR: " + ex.Message); }
            catch (Exception ex) { error = "Unexpected error: " + ex.Message; Line("ERROR: " + ex); }
            finally
            {
                flasher.Token = CancellationToken.None;
                cts.Dispose();
                cts = null;
                gate.Release();
                busy = false;
                if (!closing) SetUi();
            }
            if (closing) return;
            if (error != null)
            {
                Progress("Error: see the log.");
                MessageBox.Show(this, error, title, MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
            UpdateTools();
            UpdateNotice();
            PollNow();
        }

        void StopOp()
        {
            if (cts == null) return;
            if (stopNoAsk) { cts.Cancel(); return; }
            if (MessageBox.Show(this, "Stop now? If a partition is being written, it stays incomplete and the phone may not start until you flash again.",
                    Title, MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) == DialogResult.Yes && cts != null)
                cts.Cancel();
        }

        async void PollNow()
        {
            if (!tools.Present && !busy) { PhoneText("Phone not looked for yet", "adb and fastboot are needed first."); return; }
            if (busy || polling || closing) return;
            if (!gate.Wait(0)) return;
            polling = true;
            DeviceState st = null;
            string error = null;
            try { st = await Task.Run(() => flasher.Detect()); }
            catch (Exception ex) { error = ex.Message; }
            finally { gate.Release(); polling = false; }
            if (closing) return;
            if (st == null)
            {
                PhoneText("Can't look for the phone", error ?? "");
                return;
            }
            ShowPhone(st);
        }

        // ---------------------------------------------------------------- the phone

        void ShowPhone(DeviceState st)
        {
            phone = st;
            string title, sub;
            switch (st.Mode)
            {
                case PhoneMode.None:
                    title = st.Usb != null ? "Phone connected" : "No phone found";
                    sub = st.Usb == null ? "Connect the phone with a USB cable."
                        : st.Usb.NoDriver ? "Windows has no driver for it yet (USB ID " + st.Usb.UsbId + ")."
                        : "USB debugging is off, so the app can't talk to it.";
                    break;
                case PhoneMode.Several:
                    title = "More than one phone";
                    sub = "Connect only the phone to flash.";
                    break;
                case PhoneMode.Offline:
                    title = "Phone not answering";
                    sub = "Unplug it and plug it in again.";
                    break;
                case PhoneMode.Unauthorized:
                    title = "Phone found";
                    sub = "Android is running. Waiting for you to allow USB debugging on the phone.";
                    break;
                default:
                    title = st.Product == null ? "Phone found" : st.IsCezanne ? "Redmi K30 Ultra" : "Another phone (" + st.Product + ")";
                    sub = st.Mode == PhoneMode.Android ? "Android is running" + (st.Os != null ? "  ·  " + st.Os : "")
                        : st.Mode == PhoneMode.Recovery ? "Recovery mode"
                        : st.Mode == PhoneMode.Sideload ? "Recovery: ADB sideload is waiting"
                        : "Fastboot mode";
                    break;
            }
            PhoneText(title, sub);
            if (st.Unlocked == "yes") pillBoot.Set("Bootloader unlocked", Theme.Good, Color.FromArgb(223, 246, 221));
            else if (st.Unlocked == "no") pillBoot.Set("Bootloader LOCKED", Theme.Bad, Color.FromArgb(253, 231, 233));
            else if (st.Mode == PhoneMode.None || st.Mode == PhoneMode.Several || st.Mode == PhoneMode.Offline) pillBoot.Set("", Theme.Text, Theme.Back);
            else pillBoot.Set("Bootloader: " + (st.Mode == PhoneMode.Unauthorized ? "unknown until USB debugging is allowed" : st.Mode == PhoneMode.Sideload ? "unknown in sideload" : "unknown"),
                Theme.Secondary, Color.FromArgb(235, 235, 235));
            tip.SetToolTip(phoneSub, st.Describe());
            headerText.PerformLayout();
            header.PerformLayout();
            LogUsb(st.Usb);
            btnRestart.Enabled = !busy && (st.IsAdb || st.Mode == PhoneMode.Fastboot);
            UpdateNotice();
        }

        void PhoneText(string title, string sub)
        {
            phoneTitle.Text = title;
            phoneSub.Text = sub;
            phoneSub.Visible = sub.Length > 0;
            headerText.PerformLayout();
            header.PerformLayout();
        }

        void LogUsb(UsbSeen usb)
        {
            string s = usb == null ? null : usb.Name + " (" + UsbScan.Short(usb.Id) + ")" + (usb.NoDriver ? ": no driver, problem code " + usb.Problem : ": driver working") + (usb.Fastboot ? ", fastboot interface" : "");
            if (s == lastUsb) return;
            lastUsb = s;
            if (s != null) Line("Windows sees: " + s);
        }

        static Tuple<string, Action> Act(string text, Action a) { return Tuple.Create(text, a); }

        /// <summary>The colored line: what is missing and the button that does it.</summary>
        void UpdateNotice()
        {
            var st = phone;
            if (!tools.Present)
                notice.Show(InfoBar.Kind.Warning, "adb and fastboot (Google's platform-tools, about 8 MB) are needed to talk to the phone.",
                    Act("Download platform-tools", DownloadTools));
            else if (st == null)
                notice.Show(InfoBar.Kind.Info, "");
            else if (st.Mode == PhoneMode.None && st.Usb != null && st.Usb.NoDriver)
                notice.Show(InfoBar.Kind.Warning, "Windows sees the phone" + (st.Usb.Fastboot ? " in fastboot mode" : "") + " but has no driver for it (USB ID " + st.Usb.UsbId + "). Install Google's USB driver: one click, Windows asks for administrator rights.",
                    Act("Install driver", InstallDriver));
            else if (st.Mode == PhoneMode.None && st.Usb != null)
                notice.Show(InfoBar.Kind.Info, "The phone is connected, but USB debugging is off. Turn it on, or use fastboot mode: power the phone off, then hold Volume Down + Power.",
                    Act("How to turn it on", AdbHelp));
            else if (st.Mode == PhoneMode.None)
                notice.Show(InfoBar.Kind.Info, "Connect the phone with a USB cable. While Android runs, USB debugging must be on; or start fastboot mode: power the phone off, then hold Volume Down + Power.",
                    Act("How to turn on USB debugging", AdbHelp));
            else if (st.Mode == PhoneMode.Unauthorized)
                notice.Show(InfoBar.Kind.Warning, "On the phone: unlock the screen, tick \"Always allow from this computer\" and tap Allow.",
                    Act("Ask again", () => RunOp("Ask the phone again", flasher.RestartAdb)), Act("Help", AdbHelp));
            else if (st.Mode == PhoneMode.Offline)
                notice.Show(InfoBar.Kind.Warning, "The phone doesn't answer. Unplug it and plug it in again.");
            else if (st.Mode == PhoneMode.Several)
                notice.Show(InfoBar.Kind.Warning, "More than one phone is connected. Unplug all but the Redmi K30 Ultra.");
            else if (st.Product != null && !st.IsCezanne)
                notice.Show(InfoBar.Kind.Error, "This is not a Redmi K30 Ultra (cezanne). Nothing in this app is meant for it.");
            else if (st.Unlocked == "no")
                notice.Show(InfoBar.Kind.Error, "The bootloader is locked: nothing can be flashed. Unlock it first with Xiaomi's Mi Unlock tool (it needs a Xiaomi account, may make you wait several days, and erases the phone).");
            else if (st.OtherMiui)
                notice.Show(InfoBar.Kind.Warning, "MIUI " + st.Build + " is on the phone. LineageOS needs the firmware of MIUI " + DeviceState.LineageFirmware + ": flash that MIUI first (Stock MIUI tab).");
            else if (st.Mode == PhoneMode.Sideload)
                notice.Show(InfoBar.Kind.Info, "The recovery waits for a package (ADB sideload): install the LineageOS recovery package from the LineageOS tab.");
            else
                notice.Show(InfoBar.Kind.Success, st.Mode == PhoneMode.Fastboot ? "Ready: the phone is in fastboot mode." : "Ready: pick what to install below.");
            notice.EnableActions(!busy);
            noticeHost.Visible = notice.Visible;
        }

        void InstallDriver()
        {
            RunOp("Install the USB driver", () =>
            {
                if (!DriverInstall.Install(tools, handle, this, flasher.Token))
                    throw new FlashException("Windows still has no working driver for the phone: see the log. Tools > USB drivers... has more options (Zadig).");
            });
        }

        void AdbHelp()
        {
            DialogResult r;
            using (var f = new AdbHelpForm()) r = f.ShowDialog(this);
            if (r == DialogResult.Retry) RunOp("Ask the phone again", flasher.RestartAdb);
        }

        void ShowDrivers()
        {
            if (busy) return;
            using (var f = new DriverForm(tools)) f.ShowDialog(this);
            PollNow();
        }

        void DownloadTools()
        {
            RunOp("Download platform-tools", () => tools.InstallPlatformTools(this, flasher.Token));
        }

        void OpenReadme()
        {
            string f = Path.Combine(Path.GetDirectoryName(Application.ExecutablePath), "README.txt");
            try { if (File.Exists(f)) System.Diagnostics.Process.Start("notepad.exe", Runner.Quote(f)); }
            catch (Exception) { }
        }

        // ---------------------------------------------------------------- the three jobs

        static void ShowDetected(Label l, PackageInfo p)
        {
            l.Text = p == null ? "" : p.Describe();
            l.ForeColor = p != null && p.Kind == PackageKind.Unknown ? Theme.Bad : Theme.Good;
            l.Visible = l.Text.Length > 0;
            if (l.Parent != null) l.Parent.PerformLayout();
        }

        void InspectRec()
        {
            recPkg = txtRec.Text.Trim().Length == 0 ? null : Packages.InspectRecovery(txtRec.Text.Trim());
            ShowDetected(lblRec, recPkg);
        }

        void InspectLos()
        {
            if (txtLos == null) return;
            losPkg = txtLos.Text.Trim().Length == 0 ? null : Packages.InspectLineage(txtLos.Text.Trim());
            ShowDetected(lblLos, losPkg);
            chkKeepLos.Enabled = losPkg != null && losPkg.Kind == PackageKind.LineageFastboot && !busy;
            if (!chkKeepLos.Enabled) chkKeepLos.Checked = false;
        }

        void InspectMiui()
        {
            miuiPkg = txtMiui.Text.Trim().Length == 0 ? null : Packages.InspectMiui(txtMiui.Text.Trim());
            ShowDetected(lblMiui, miuiPkg);
        }

        void ShowMiuiFolder(string folder)
        {
            miuiFolder = folder;
            lblMiuiFolder.Text = "into " + folder;
            tip.SetToolTip(lblMiuiFolder, folder);
            if (lblMiuiFolder.Parent != null) lblMiuiFolder.Parent.PerformLayout();
        }

        void PickMiuiFolder()
        {
            using (var d = new FolderBrowserDialog { Description = "Where to save the MIUI ROM (a short path without spaces, such as C:\\miui)", ShowNewFolderButton = true })
            {
                if (Directory.Exists(miuiFolder)) d.SelectedPath = miuiFolder;
                if (d.ShowDialog(this) == DialogResult.OK) ShowMiuiFolder(d.SelectedPath);
            }
        }

        void DownloadMiui(MiuiRom rom)
        {
            if (busy) return;
            string folder = miuiFolder;
            if (folder.IndexOf(' ') >= 0 || folder.Any(ch => ch > 127))
            {
                MessageBox.Show(this, "Xiaomi's flash scripts fail on paths with spaces or non-English letters, and the ROM is unpacked beside the download. Pick a folder such as C:\\miui (\"Save to...\").", Title, MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }
            try { Directory.CreateDirectory(folder); }
            catch (Exception ex)
            {
                MessageBox.Show(this, "Can't create " + folder + ": " + ex.Message + "\n\nPick another folder (\"Save to...\").", Title, MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }
            bool tooLittle;
            string space = MiuiRoms.SpaceNote(folder, rom, out tooLittle);
            if (tooLittle)
            {
                MessageBox.Show(this, space + "\n\nFree some space or pick another drive (\"Save to...\").", Title, MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return;
            }
            string q = "Download " + rom.Miui + " " + rom.Version + " (Android " + rom.Android + ", " + rom.SizeText + ") from Xiaomi into " + folder + "?\n\n" +
                       "It takes a while. Stop keeps what has arrived: the next download of it continues from there.";
            if (rom.Version != DeviceState.LineageFirmware)
                q += "\n\nThis is an older MIUI. LineageOS needs " + DeviceState.LineageFirmware + "'s firmware.";
            if (space != null) q += "\n\n" + space;
            if (MessageBox.Show(this, q, Title, MessageBoxButtons.YesNo, space != null ? MessageBoxIcon.Warning : MessageBoxIcon.Question) != DialogResult.Yes) return;
            RunOp("Download MIUI " + rom.Version, () =>
            {
                string f = MiuiRoms.Download(rom, folder, MiuiRoms.Mirrors, this, flasher.Token, true);
                BeginInvoke(new Action(() => txtMiui.Text = f));
                Line("It is picked as the ROM below: \"Flash MIUI\" flashes it.");
            }, true);
        }

        bool Confirm(string text)
        {
            return MessageBox.Show(this, text, Title, MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) == DialogResult.Yes;
        }

        bool Usable(PackageInfo p, string what)
        {
            if (p == null) { MessageBox.Show(this, "Pick the " + what + " first.", Title); return false; }
            if (p.Kind == PackageKind.Unknown) { MessageBox.Show(this, p.Describe(), Title, MessageBoxButtons.OK, MessageBoxIcon.Warning); return false; }
            return true;
        }

        void FlashRecovery()
        {
            InspectRec();
            if (!Usable(recPkg, "recovery file")) return;
            string vb = null;
            if (chkVbmeta.Checked)
            {
                vb = txtVbmeta.Text.Trim();
                if (!File.Exists(vb)) { MessageBox.Show(this, "Pick the vbmeta file, or untick that option.", Title); return; }
            }
            if (!Confirm("Write " + recPkg.Name + " to the phone's recovery partition?" + (vb != null ? "\n\nvbmeta is written too, with verification off." : "") + "\n\nThe current recovery is replaced.")) return;
            var pkg = recPkg;
            bool start = chkStartRec.Checked;
            RunOp("Flash recovery", () => flasher.FlashRecovery(pkg, start, vb));
        }

        void InstallLineage()
        {
            InspectLos();
            if (!Usable(losPkg, "LineageOS package")) return;
            var pkg = losPkg;
            string v = pkg.Version != null ? " " + pkg.Version : "";
            string text;
            bool keep = chkKeepLos.Checked && pkg.Kind == PackageKind.LineageFastboot;
            if (pkg.Kind == PackageKind.LineageRecovery)
                text = "Install LineageOS" + v + " through the recovery (TWRP / OrangeFox, ADB sideload)?\n\nAfterwards you format the data on the phone: EVERYTHING ON THE PHONE IS ERASED (apps, photos, accounts, internal storage). Back up first.";
            else if (keep)
                text = "Install LineageOS" + v + " and KEEP the user data?\n\nOnly do this for an update the release notes say can keep data.";
            else
                text = "Install LineageOS" + v + "?\n\nEVERYTHING ON THE PHONE IS ERASED: apps, photos, accounts, internal storage. Back up first.\n\nThe phone must have been on MIUI 14 " + DeviceState.LineageFirmware + " (its firmware is used).";
            if (phone != null && phone.OtherMiui)
                text += "\n\nWARNING: the phone has MIUI " + phone.Build + ", not " + DeviceState.LineageFirmware + ". LineageOS may not work with that firmware (calls, camera...).";
            if (!Confirm(text)) return;
            RunOp("Install LineageOS", () => flasher.InstallLineage(pkg, keep));
        }

        void FlashMiui()
        {
            InspectMiui();
            if (!Usable(miuiPkg, "MIUI ROM")) return;
            var pkg = miuiPkg;
            bool keep = radKeep.Checked;
            string text = keep
                ? "Flash " + pkg.Name + " and keep the data (flash_all_except_storage)?\n\nThis only works over MIUI. Coming from LineageOS, MIUI will not start with the old data: use \"Clean all\" then."
                : "Flash " + pkg.Name + " with \"clean all\" (flash_all)?\n\nEVERYTHING ON THE PHONE IS ERASED: apps, photos, accounts, internal storage. Back up first.\n\nThe bootloader stays unlocked.";
            if (!Confirm(text)) return;
            RunOp("Flash MIUI", () => flasher.FlashMiui(pkg, keep));
        }

        // ---------------------------------------------------------------- pickers

        void PickFile(TextBox target, string filter)
        {
            using (var d = new OpenFileDialog { Filter = filter, CheckFileExists = true })
            {
                try { if (File.Exists(target.Text)) d.InitialDirectory = Path.GetDirectoryName(target.Text); } catch (Exception) { }
                if (d.ShowDialog(this) == DialogResult.OK) target.Text = d.FileName;
            }
        }

        void PickFolder(TextBox target, string description)
        {
            using (var d = new FolderBrowserDialog { Description = description, ShowNewFolderButton = false })
            {
                if (Directory.Exists(target.Text)) d.SelectedPath = target.Text;
                if (d.ShowDialog(this) == DialogResult.OK) target.Text = d.SelectedPath;
            }
        }

        static void OpenFolder(string dir)
        {
            try
            {
                Directory.CreateDirectory(dir);
                System.Diagnostics.Process.Start("explorer.exe", Runner.Quote(dir));
            }
            catch (Exception) { }
        }

        // ---------------------------------------------------------------- ILog

        public void Line(string text)
        {
            string stamped = DateTime.Now.ToString("HH:mm:ss") + "  " + text;
            lock (fileLock) { if (logFile != null) try { logFile.WriteLine(stamped); } catch (Exception) { } }
            if (closing || !IsHandleCreated) return;
            BeginInvoke(new Action(() =>
            {
                if (txtLog.TextLength > 2000000) txtLog.Text = txtLog.Text.Substring(txtLog.TextLength - 1000000);
                txtLog.AppendText(text + Environment.NewLine);
            }));
        }

        public void Progress(string text)
        {
            if (closing || !IsHandleCreated) return;
            BeginInvoke(new Action(() => lblStatus.Text = text.Length > 200 ? text.Substring(0, 200) : text));
        }
    }
}
