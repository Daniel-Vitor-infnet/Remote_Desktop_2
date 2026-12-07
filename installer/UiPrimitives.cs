using System;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Runtime.InteropServices;
using System.Windows.Forms;

namespace RemoteNoobInstaller
{
    internal static class UiDraw
    {
        public static GraphicsPath CreateRoundedPath(Rectangle rect, int radius)
        {
            var p = new GraphicsPath();
            int d = Math.Max(2, radius * 2);
            if (d > rect.Width) d = rect.Width;
            if (d > rect.Height) d = rect.Height;
            p.AddArc(rect.X, rect.Y, d, d, 180, 90);
            p.AddArc(rect.Right - d, rect.Y, d, d, 270, 90);
            p.AddArc(rect.Right - d, rect.Bottom - d, d, d, 0, 90);
            p.AddArc(rect.X, rect.Bottom - d, d, d, 90, 90);
            p.CloseFigure();
            return p;
        }

        public static Color AdjustBrightness(Color c, int delta)
        {
            int r = Math.Max(0, Math.Min(255, c.R + delta));
            int g = Math.Max(0, Math.Min(255, c.G + delta));
            int b = Math.Max(0, Math.Min(255, c.B + delta));
            return Color.FromArgb(c.A, r, g, b);
        }

        [DllImport("dwmapi.dll")]
        private static extern int DwmSetWindowAttribute(IntPtr hwnd, int attr, ref int val, int sz);

        [DllImport("user32.dll")]
        public static extern bool ReleaseCapture();

        [DllImport("user32.dll")]
        public static extern IntPtr SendMessage(IntPtr hWnd, int msg, int wParam, int lParam);

        public static void ApplyWin11RoundedCorners(IntPtr hwnd)
        {
            try
            {
                int pref = 2; // DWMWCP_ROUND
                DwmSetWindowAttribute(hwnd, 33, ref pref, sizeof(int));
            }
            catch { }
        }
    }

    internal sealed class RoundedPanel : Panel
    {
        public int CornerRadius { get; set; } = 10;
        public Color FillColor { get; set; } = Color.FromArgb(18, 22, 32);
        public Color BorderColor { get; set; } = Color.FromArgb(40, 49, 68);
        public int BorderThickness { get; set; } = 1;
        public bool ShowCornerBrackets { get; set; }
        public Color BracketColor { get; set; } = Color.FromArgb(56, 189, 248);

        public RoundedPanel()
        {
            DoubleBuffered = true;
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.ResizeRedraw, true);
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            g.SmoothingMode = SmoothingMode.AntiAlias;
            var rect = new Rectangle(0, 0, Width - 1, Height - 1);
            using (var path = UiDraw.CreateRoundedPath(rect, CornerRadius))
            using (var brush = new SolidBrush(FillColor))
            using (var pen = new Pen(BorderColor, BorderThickness))
            {
                g.FillPath(brush, path);
                if (BorderThickness > 0) g.DrawPath(pen, path);
            }

            if (ShowCornerBrackets && Width > 28 && Height > 28)
            {
                int arm = 10;
                using (var bp = new Pen(BracketColor, 2f))
                {
                    g.DrawLines(bp, new[] { new Point(2, 2 + arm), new Point(2, 2), new Point(2 + arm, 2) });
                    g.DrawLines(bp, new[] { new Point(Width - 3 - arm, 2), new Point(Width - 3, 2), new Point(Width - 3, 2 + arm) });
                    g.DrawLines(bp, new[] { new Point(2, Height - 3 - arm), new Point(2, Height - 3), new Point(2 + arm, Height - 3) });
                    g.DrawLines(bp, new[] { new Point(Width - 3 - arm, Height - 3), new Point(Width - 3, Height - 3), new Point(Width - 3, Height - 3 - arm) });
                }
            }
        }
    }

    internal sealed class ModernButton : Button
    {
        private bool _hover;
        private bool _pressed;

        public int CornerRadius { get; set; } = 8;
        public Color FillColor { get; set; } = Color.FromArgb(37, 99, 235);
        public Color BorderColor { get; set; } = Color.Transparent;
        public string Subtitle { get; set; } = "";
        public bool IsSelected { get; set; }
        public Color SelectedAccent { get; set; } = Color.FromArgb(56, 189, 248);

        protected override bool ShowFocusCues => false;

        public ModernButton()
        {
            DoubleBuffered = true;
            FlatStyle = FlatStyle.Flat;
            FlatAppearance.BorderSize = 0;
            TabStop = false;
            Cursor = Cursors.Hand;
            ForeColor = Color.FromArgb(242, 245, 250);
            Font = new Font("Segoe UI", 9.5F, FontStyle.Bold);
            SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.ResizeRedraw, true);
        }

        protected override void OnMouseEnter(EventArgs e) { if (Enabled) { _hover = true; Invalidate(); } base.OnMouseEnter(e); }
        protected override void OnMouseLeave(EventArgs e) { _hover = false; _pressed = false; Invalidate(); base.OnMouseLeave(e); }
        protected override void OnMouseDown(MouseEventArgs e) { if (Enabled && e.Button == MouseButtons.Left) { _pressed = true; Invalidate(); } base.OnMouseDown(e); }
        protected override void OnMouseUp(MouseEventArgs e) { _pressed = false; Invalidate(); base.OnMouseUp(e); }
        protected override void OnEnabledChanged(EventArgs e) { if (!Enabled) { _hover = false; _pressed = false; } Invalidate(); base.OnEnabledChanged(e); }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            g.SmoothingMode = SmoothingMode.AntiAlias;
            g.TextRenderingHint = System.Drawing.Text.TextRenderingHint.ClearTypeGridFit;

            Color parentBg = Parent != null ? Parent.BackColor : Color.FromArgb(10, 13, 20);
            using (var bg = new SolidBrush(parentBg)) g.FillRectangle(bg, ClientRectangle);

            Color fill = FillColor;
            Color border = IsSelected ? SelectedAccent : BorderColor;
            float borderW = IsSelected ? 2.2f : 1f;
            Color txtCol = ForeColor;

            if (!Enabled) { fill = UiDraw.AdjustBrightness(fill, -20); txtCol = Color.FromArgb(115, 128, 148); }
            else if (_pressed) fill = UiDraw.AdjustBrightness(fill, -14);
            else if (_hover) fill = UiDraw.AdjustBrightness(fill, 14);

            var rect = new Rectangle(1, 1, Width - 3, Height - 3);
            using (var path = UiDraw.CreateRoundedPath(rect, CornerRadius))
            using (var br = new SolidBrush(fill))
            {
                g.FillPath(br, path);
                if (IsSelected)
                {
                    var oldClip = g.Clip;
                    g.SetClip(path);
                    using (var strip = new SolidBrush(SelectedAccent))
                        g.FillRectangle(strip, 0, 0, Width, 4);
                    g.Clip = oldClip;
                }
                if (border != Color.Transparent)
                {
                    using (var pen = new Pen(border, borderW))
                        g.DrawPath(pen, path);
                }
            }

            if (string.IsNullOrEmpty(Subtitle))
            {
                TextRenderer.DrawText(g, Text, Font, rect, txtCol,
                    TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis);
            }
            else
            {
                var rTitle = new Rectangle(rect.X + 12, rect.Y + 10, rect.Width - 24, 24);
                var rSub = new Rectangle(rect.X + 12, rect.Y + 34, rect.Width - 24, rect.Height - 40);
                TextRenderer.DrawText(g, Text, Font, rTitle, txtCol, TextFormatFlags.Left | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis);
                using (var subFont = new Font("Segoe UI", 8.2F, FontStyle.Regular))
                {
                    TextRenderer.DrawText(g, Subtitle, subFont, rSub, Color.FromArgb(164, 176, 198),
                        TextFormatFlags.Left | TextFormatFlags.WordBreak);
                }
            }
        }
    }

    internal sealed class ModernProgressBar : Control
    {
        private int _value;
        private bool _marquee;
        private int _marqueePos;
        private readonly Timer _timer;

        public Color TrackColor { get; set; } = Color.FromArgb(22, 28, 40);
        public Color BarColorStart { get; set; } = Color.FromArgb(37, 99, 235);
        public Color BarColorEnd { get; set; } = Color.FromArgb(56, 189, 248);

        public int Value
        {
            get => _value;
            set { _value = Math.Max(0, Math.Min(100, value)); _marquee = false; Invalidate(); }
        }

        public bool Marquee
        {
            get => _marquee;
            set
            {
                _marquee = value;
                if (_marquee) _timer.Start();
                else _timer.Stop();
                Invalidate();
            }
        }

        public ModernProgressBar()
        {
            DoubleBuffered = true;
            Height = 14;
            _timer = new Timer { Interval = 28 };
            _timer.Tick += (s, e) => { _marqueePos = (_marqueePos + 7) % (Math.Max(1, Width + 120)); Invalidate(); };
        }

        protected override void Dispose(bool disposing)
        {
            if (disposing) _timer.Dispose();
            base.Dispose(disposing);
        }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            g.SmoothingMode = SmoothingMode.AntiAlias;
            var rect = new Rectangle(0, 0, Width - 1, Height - 1);
            using (var trackPath = UiDraw.CreateRoundedPath(rect, Height / 2))
            using (var trBr = new SolidBrush(TrackColor))
            {
                g.FillPath(trBr, trackPath);
                g.SetClip(trackPath);

                Rectangle fillRect;
                if (_marquee)
                {
                    fillRect = new Rectangle(_marqueePos - 120, 0, 120, Height);
                }
                else
                {
                    int w = (int)Math.Round((Width * _value) / 100.0);
                    fillRect = new Rectangle(0, 0, Math.Max(0, w), Height);
                }

                if (fillRect.Width > 0)
                {
                    using (var lg = new LinearGradientBrush(new Rectangle(0, 0, Math.Max(1, Width), Math.Max(1, Height)),
                                                            BarColorStart, BarColorEnd, LinearGradientMode.Horizontal))
                    {
                        g.FillRectangle(lg, fillRect);
                    }
                }
                g.ResetClip();
            }
        }
    }

    internal sealed class SidebarNavItem : Control
    {
        private bool _hover;
        private bool _active;

        public Color AccentColor { get; set; } = Color.FromArgb(56, 189, 248);
        public bool IsActive { get => _active; set { _active = value; Invalidate(); } }

        public SidebarNavItem()
        {
            DoubleBuffered = true;
            Cursor = Cursors.Hand;
            Font = new Font("Segoe UI", 9.5F, FontStyle.Bold);
            Size = new Size(176, 38);
        }

        protected override void OnMouseEnter(EventArgs e) { _hover = true; Invalidate(); base.OnMouseEnter(e); }
        protected override void OnMouseLeave(EventArgs e) { _hover = false; Invalidate(); base.OnMouseLeave(e); }

        protected override void OnPaint(PaintEventArgs e)
        {
            var g = e.Graphics;
            g.SmoothingMode = SmoothingMode.AntiAlias;
            Color bg = _active ? Color.FromArgb(24, 34, 52) : (_hover ? Color.FromArgb(18, 24, 36) : Color.FromArgb(9, 11, 16));
            using (var path = UiDraw.CreateRoundedPath(new Rectangle(0, 0, Width - 1, Height - 1), 7))
            using (var br = new SolidBrush(bg))
            {
                g.FillPath(br, path);
                if (_active)
                {
                    using (var pill = new SolidBrush(AccentColor))
                        g.FillRectangle(pill, 4, 8, 3, Height - 16);
                }
            }
            Color tc = _active ? Color.FromArgb(242, 246, 252) : Color.FromArgb(154, 166, 186);
            TextRenderer.DrawText(g, Text, Font, new Rectangle(18, 0, Width - 22, Height), tc,
                TextFormatFlags.Left | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis);
        }
    }
}
