using System;
using System.Drawing;
using System.Linq;
using System.Windows.Forms;

namespace CezanneFlasher
{
    /// <summary>Colors, fonts and sizes. The windows don't use WinForms'
    /// automatic scaling: every size is computed here from the screen's DPI
    /// (S) and from the fonts, so nothing grows past the window.</summary>
    public static class Theme
    {
        public static readonly float Dpi;

        static Theme()
        {
            try { using (var g = Graphics.FromHwnd(IntPtr.Zero)) Dpi = g.DpiX; }
            catch (Exception) { Dpi = 96; }
            if (Dpi < 96) Dpi = 96;
        }

        /// <summary>Pixels at 96 DPI to pixels on this screen.</summary>
        public static int S(int px) { return (int)Math.Round(px * Dpi / 96f); }

        public static readonly Color Back = Color.FromArgb(243, 243, 243);
        public static readonly Color Card = Color.White;
        public static readonly Color Line = Color.FromArgb(222, 222, 222);
        public static readonly Color Text = Color.FromArgb(26, 26, 26);
        public static readonly Color Secondary = Color.FromArgb(92, 92, 92);
        public static readonly Color Accent = Color.FromArgb(0, 95, 184);
        public static readonly Color AccentDark = Color.FromArgb(0, 74, 143);
        public static readonly Color Disabled = Color.FromArgb(204, 204, 204);
        public static readonly Color Good = Color.FromArgb(14, 112, 14);
        public static readonly Color Bad = Color.FromArgb(196, 43, 28);

        static readonly string UiFace = Has("Segoe UI") ? "Segoe UI" : SystemFonts.MessageBoxFont.Name;
        static readonly string SemiFace = Has("Segoe UI Semibold") ? "Segoe UI Semibold" : UiFace;
        public static readonly string IconFace = Has("Segoe Fluent Icons") ? "Segoe Fluent Icons" : Has("Segoe MDL2 Assets") ? "Segoe MDL2 Assets" : null;

        public static readonly Font Body = new Font(UiFace, 10f);
        public static readonly Font Small = new Font(UiFace, 9f);
        public static readonly Font Strong = new Font(SemiFace, 10f, SemiFace == UiFace ? FontStyle.Bold : FontStyle.Regular);
        public static readonly Font Heading = new Font(SemiFace, 12f, SemiFace == UiFace ? FontStyle.Bold : FontStyle.Regular);
        public static readonly Font Title = new Font(SemiFace, 15f, SemiFace == UiFace ? FontStyle.Bold : FontStyle.Regular);
        public static readonly Font Mono = new Font(Has("Consolas") ? "Consolas" : FontFamily.GenericMonospace.Name, 9.5f);
        public static readonly Font Icon = IconFace != null ? new Font(IconFace, 16f) : new Font(SemiFace, 14f, FontStyle.Bold);
        public static readonly Font BigIcon = IconFace != null ? new Font(IconFace, 28f) : new Font(SemiFace, 22f, FontStyle.Bold);

        static bool Has(string face)
        {
            try { using (var f = new FontFamily(face)) return true; }
            catch (ArgumentException) { return false; }
        }

        /// <summary>An icon glyph (Segoe MDL2 Assets / Fluent Icons) or a plain fallback.</summary>
        public static string Glyph(char icon, string fallback) { return IconFace != null ? icon.ToString() : fallback; }

        // ------------------------------------------------------------ controls

        public static Label Para(string text, Font font = null, Color? color = null)
        {
            return new Label
            {
                Text = text, AutoSize = false, Font = font ?? Body, ForeColor = color ?? Text, UseMnemonic = false,
                Anchor = AnchorStyles.Top | AnchorStyles.Left | AnchorStyles.Right, Margin = new Padding(0, 0, 0, S(6)),
                BackColor = Color.Transparent,
            };
        }

        public static Button Btn(string text, EventHandler click, bool accent = false)
        {
            var b = new Button
            {
                Text = text, AutoSize = false, UseMnemonic = false, Font = accent ? Strong : Body,
                MinimumSize = new Size(S(accent ? 140 : 96), S(34)), Padding = new Padding(S(10), 0, S(10), 0),
                Margin = new Padding(S(8), 0, 0, 0), UseVisualStyleBackColor = !accent,
            };
            if (accent)
            {
                b.FlatStyle = FlatStyle.Flat;
                b.FlatAppearance.BorderSize = 0;
                b.FlatAppearance.MouseOverBackColor = AccentDark;
                b.FlatAppearance.MouseDownBackColor = AccentDark;
                b.BackColor = Accent;
                b.ForeColor = Color.White;
                b.EnabledChanged += (s, e) => b.BackColor = b.Enabled ? Accent : Disabled;
            }
            if (click != null) b.Click += click;
            b.Size = b.GetPreferredSize(Size.Empty);
            b.TextChanged += (s, e) => b.Size = b.GetPreferredSize(Size.Empty);
            return b;
        }

        public static TextBox Box()
        {
            return new TextBox { Font = Body, Margin = new Padding(0) };
        }
    }

    /// <summary>Children one below the other, each as wide as the panel
    /// (Anchor Left+Right) or as wide as it wants (left, or right with only
    /// Anchor Right); heights from GetPreferredSize at that width, so labels
    /// wrap. AutoHeight: the panel takes the height of its content.</summary>
    public class Stack : Panel
    {
        public bool AutoHeight;

        public Stack()
        {
            DoubleBuffered = true;
            Margin = new Padding(0);
        }

        static bool Stretch(Control c)
        {
            return (c.Anchor & (AnchorStyles.Left | AnchorStyles.Right)) == (AnchorStyles.Left | AnchorStyles.Right);
        }

        int Arrange(int width, bool apply)
        {
            int y = Padding.Top + (apply ? AutoScrollPosition.Y : 0);
            int x0 = Padding.Left + (apply ? AutoScrollPosition.X : 0);
            int inner = Math.Max(1, width - Padding.Horizontal);
            foreach (Control c in Controls)
            {
                if (!c.Visible) continue;
                int avail = Math.Max(1, inner - c.Margin.Horizontal);
                Size ps = Stretch(c) ? c.GetPreferredSize(new Size(avail, 0)) : c.GetPreferredSize(Size.Empty);
                int w = Stretch(c) ? avail : Math.Min(ps.Width, avail);
                int x = x0 + c.Margin.Left;
                if (!Stretch(c) && (c.Anchor & AnchorStyles.Right) != 0 && (c.Anchor & AnchorStyles.Left) == 0)
                    x = x0 + inner - c.Margin.Right - w;
                y += c.Margin.Top;
                if (apply) c.SetBounds(x, y, w, ps.Height);
                y += ps.Height + c.Margin.Bottom;
            }
            return y + Padding.Bottom - (apply ? AutoScrollPosition.Y : 0);
        }

        public override Size GetPreferredSize(Size proposedSize)
        {
            int w = proposedSize.Width > 1 && proposedSize.Width < 100000 ? proposedSize.Width : Width;
            return new Size(w, Arrange(w, false));
        }

        protected override void OnLayout(LayoutEventArgs levent)
        {
            int h = Arrange(ClientSize.Width, true);
            if (AutoHeight)
            {
                if (Height != h + (Height - ClientSize.Height)) Height = h + (Height - ClientSize.Height);
            }
            else if (AutoScroll)
            {
                // ScrollableControl shows its scroll bars from its own OnLayout,
                // which this one replaces
                AutoScrollMinSize = new Size(0, h);
                AdjustFormScrollbars(true);
            }
        }

        protected override void OnSizeChanged(EventArgs e)
        {
            base.OnSizeChanged(e);
            PerformLayout();
        }
    }

    /// <summary>Children side by side, vertically centered (or at the top);
    /// Fill takes the width the others leave, and its height follows from
    /// that width (a wrapping label, a text box).</summary>
    public class Row : Panel
    {
        public Control Fill;
        public bool AlignTop;
        public bool AutoHeight;

        public Row()
        {
            DoubleBuffered = true;
            Margin = new Padding(0);
        }

        int Arrange(int width, bool apply)
        {
            int inner = Math.Max(1, width - Padding.Horizontal);
            int fixedW = 0;
            var sizes = new Size[Controls.Count];
            for (int i = 0; i < Controls.Count; i++)
            {
                var c = Controls[i];
                if (!c.Visible || c == Fill) continue;
                sizes[i] = c.GetPreferredSize(Size.Empty);
                fixedW += sizes[i].Width + c.Margin.Horizontal;
            }
            int fillIndex = Fill != null && Fill.Visible ? Controls.IndexOf(Fill) : -1;
            if (fillIndex >= 0)
            {
                int fw = Math.Max(S(40), inner - fixedW - Fill.Margin.Horizontal);
                sizes[fillIndex] = new Size(fw, Fill.GetPreferredSize(new Size(fw, 0)).Height);
            }
            int h = 0;
            for (int i = 0; i < Controls.Count; i++)
                if (Controls[i].Visible) h = Math.Max(h, sizes[i].Height + Controls[i].Margin.Vertical);
            if (apply)
            {
                int x = Padding.Left;
                for (int i = 0; i < Controls.Count; i++)
                {
                    var c = Controls[i];
                    if (!c.Visible) continue;
                    x += c.Margin.Left;
                    int y = Padding.Top + c.Margin.Top + (AlignTop ? 0 : (h - c.Margin.Vertical - sizes[i].Height) / 2);
                    c.SetBounds(x, y, sizes[i].Width, sizes[i].Height);
                    x += sizes[i].Width + c.Margin.Right;
                }
            }
            return h + Padding.Vertical;
        }

        static int S(int px) { return Theme.S(px); }

        public override Size GetPreferredSize(Size proposedSize)
        {
            int w = proposedSize.Width > 1 && proposedSize.Width < 100000 ? proposedSize.Width : Width;
            return new Size(w, Arrange(w, false));
        }

        protected override void OnLayout(LayoutEventArgs levent)
        {
            int h = Arrange(ClientSize.Width, true);
            if (AutoHeight && Height != h) Height = h;
        }

        protected override void OnSizeChanged(EventArgs e)
        {
            base.OnSizeChanged(e);
            PerformLayout();
        }
    }

    /// <summary>A colored line with an icon, a message and action buttons
    /// (like Windows' info bars).</summary>
    public sealed class InfoBar : Row
    {
        public enum Kind { Info, Warning, Error, Success }

        readonly Label icon, message;
        readonly FlowLayoutPanel actions;
        Kind kind;
        string shown;   // what is on it now: polls show the same again

        public InfoBar()
        {
            AutoHeight = true;
            Padding = new Padding(Theme.S(14), Theme.S(10), Theme.S(12), Theme.S(10));
            icon = new Label { AutoSize = false, Font = Theme.Icon, TextAlign = ContentAlignment.MiddleCenter, Margin = new Padding(0, 0, Theme.S(10), 0), BackColor = Color.Transparent, UseMnemonic = false };
            message = new Label { AutoSize = false, Font = Theme.Body, ForeColor = Theme.Text, UseMnemonic = false, BackColor = Color.Transparent, Margin = new Padding(0, Theme.S(2), Theme.S(8), Theme.S(2)) };
            actions = new FlowLayoutPanel { AutoSize = true, AutoSizeMode = AutoSizeMode.GrowAndShrink, WrapContents = false, Margin = new Padding(0), BackColor = Color.Transparent };
            Controls.Add(icon);
            Controls.Add(message);
            Controls.Add(actions);
            Fill = message;
        }

        public void Show(Kind k, string text, params Tuple<string, Action>[] buttons)
        {
            string what = k + "\n" + text + "\n" + string.Join("\n", buttons.Select(b => b.Item1).ToArray());
            if (what == shown)
            {
                for (int i = 0; i < buttons.Length && i < actions.Controls.Count; i++) actions.Controls[i].Tag = buttons[i].Item2;
                return;
            }
            shown = what;
            SuspendLayout();
            kind = k;
            switch (k)
            {
                case Kind.Warning: BackColor = Color.FromArgb(255, 244, 206); icon.ForeColor = Color.FromArgb(157, 93, 0); icon.Text = Theme.Glyph('', "!"); break;
                case Kind.Error: BackColor = Color.FromArgb(253, 231, 233); icon.ForeColor = Theme.Bad; icon.Text = Theme.Glyph('', "X"); break;
                case Kind.Success: BackColor = Color.FromArgb(223, 246, 221); icon.ForeColor = Theme.Good; icon.Text = Theme.Glyph('', "OK"); break;
                default: BackColor = Color.FromArgb(229, 241, 251); icon.ForeColor = Theme.Accent; icon.Text = Theme.Glyph('', "i"); break;
            }
            icon.Size = icon.GetPreferredSize(Size.Empty);
            message.Text = text;
            var old = actions.Controls.Cast<Control>().ToList();
            actions.Controls.Clear();
            foreach (var c in old) c.Dispose();
            foreach (var b in buttons)
            {
                Button btn = null;
                btn = Theme.Btn(b.Item1, (s, e) => { var a = btn.Tag as Action; if (a != null) a(); });
                btn.Tag = b.Item2;
                btn.BackColor = Color.White;
                btn.UseVisualStyleBackColor = false;
                btn.Size = btn.GetPreferredSize(Size.Empty);
                actions.Controls.Add(btn);
            }
            Visible = text.Length > 0;
            ResumeLayout(true);
            PerformLayout();
        }

        public string Message { get { return message.Text; } }

        /// <summary>The action buttons on or off (while something runs).</summary>
        public void EnableActions(bool on)
        {
            foreach (Control c in actions.Controls) c.Enabled = on;
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            base.OnPaint(e);
            Color edge = kind == Kind.Warning ? Color.FromArgb(240, 214, 140) : kind == Kind.Error ? Color.FromArgb(240, 180, 184)
                : kind == Kind.Success ? Color.FromArgb(170, 220, 166) : Color.FromArgb(180, 210, 238);
            using (var p = new Pen(edge)) e.Graphics.DrawRectangle(p, 0, 0, Width - 1, Height - 1);
        }
    }

    /// <summary>A small colored label ("Bootloader unlocked").</summary>
    public sealed class Pill : Label
    {
        public Pill()
        {
            AutoSize = false;
            Font = Theme.Strong;
            UseMnemonic = false;
            TextAlign = ContentAlignment.MiddleCenter;
            Padding = new Padding(Theme.S(10), Theme.S(3), Theme.S(10), Theme.S(3));
            Margin = new Padding(0, 0, Theme.S(8), 0);
        }

        public void Set(string text, Color fore, Color back)
        {
            Text = text;
            ForeColor = fore;
            BackColor = back;
            Visible = text.Length > 0;
        }
    }

    /// <summary>One line of text, cut with "..." when too long; as wide as
    /// offered (or as its text when nothing is offered).</summary>
    public sealed class OneLine : Label
    {
        public OneLine()
        {
            AutoSize = false;
            AutoEllipsis = true;
            UseMnemonic = false;
            TextAlign = ContentAlignment.MiddleLeft;
            BackColor = Color.Transparent;
        }

        public override Size GetPreferredSize(Size proposedSize)
        {
            Size t = TextRenderer.MeasureText(Text.Length > 0 ? Text : " ", Font);
            int w = proposedSize.Width > 1 && proposedSize.Width < 100000 ? proposedSize.Width : t.Width + Padding.Horizontal;
            return new Size(w, t.Height + Padding.Vertical);
        }
    }

    /// <summary>A white panel with a line at the bottom.</summary>
    public sealed class Card : Stack
    {
        public Card()
        {
            BackColor = Theme.Card;
            AutoHeight = true;
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            base.OnPaint(e);
            using (var p = new Pen(Theme.Line)) e.Graphics.DrawLine(p, 0, Height - 1, Width, Height - 1);
        }
    }
}
