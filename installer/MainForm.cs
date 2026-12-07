using System;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.Threading.Tasks;
using System.Windows.Forms;

namespace RemoteNoobInstaller
{
    internal sealed class MainForm : Form
    {
        private static readonly Color BgWindow = Color.FromArgb(10, 13, 20);
        private static readonly Color BgTopBar = Color.FromArgb(13, 17, 26);
        private static readonly Color BgSidebar = Color.FromArgb(9, 11, 16);
        private static readonly Color BgCard = Color.FromArgb(17, 21, 32);
        private static readonly Color BorderCard = Color.FromArgb(39, 48, 68);

        private static readonly Color TextPrimary = Color.FromArgb(242, 246, 252);
        private static readonly Color TextSecondary = Color.FromArgb(156, 168, 190);
        private static readonly Color TextMuted = Color.FromArgb(100, 114, 138);

        private static readonly Color AccentBlue = Color.FromArgb(37, 99, 235);
        private static readonly Color AccentCyan = Color.FromArgb(56, 189, 248);
        private static readonly Color AccentGreen = Color.FromArgb(34, 197, 94);
        private static readonly Color AccentAmber = Color.FromArgb(245, 158, 11);
        private static readonly Color AccentRed = Color.FromArgb(220, 38, 38);

        private Panel pgInicio, pgConfig, pgLogs;
        private SidebarNavItem navInicio, navConfig, navLogs;
        private ModernButton cardHost, cardAdmin, cardFull;
        private ModernButton btnInstalar, btnAbrirApp, btnAbrirPasta, btnDesinstalar, btnCheckUpdate;
        private CheckBox chkDesktop, chkStartMenu, chkAutoStart, chkLaunchAfter;
        private Label lblStatusBadge, lblVersaoLocal, lblVersaoRemota, lblDestino, lblProgressInfo;
        private ModernProgressBar progBar;
        private TextBox txtServerIp, txtServerPort;
        private RichTextBox rtbLogs;

        private InstallProfile _selectedProfile = InstallProfile.HostOnly;
        private RemoteReleaseInfo _remoteRelease;
        private LocalInstallState _localState;
        private bool _busy;

        public MainForm()
        {
            BuildUi();
            SelectProfile(InstallProfile.HostOnly);
            SelectPage(0);
            Shown += async (s, e) => await RefreshAllAsync();
        }

        protected override CreateParams CreateParams
        {
            get
            {
                var cp = base.CreateParams;
                cp.Style |= 0x00020000; // WS_MINIMIZEBOX
                return cp;
            }
        }

        protected override void OnHandleCreated(EventArgs e)
        {
            base.OnHandleCreated(e);
            UiDraw.ApplyWin11RoundedCorners(Handle);
        }

        private void EnableDrag(Control c)
        {
            c.MouseDown += (s, e) =>
            {
                if (e.Button == MouseButtons.Left)
                {
                    UiDraw.ReleaseCapture();
                    UiDraw.SendMessage(Handle, 0x00A1, 0x0002, 0);
                }
            };
        }

        private void BuildUi()
        {
            AutoScaleMode = AutoScaleMode.None;
            Text = "Remote Noob Pro — Instalador Oficial";
            ClientSize = new Size(840, 610);
            StartPosition = FormStartPosition.CenterScreen;
            FormBorderStyle = FormBorderStyle.None;
            BackColor = BgWindow;
            Font = new Font("Segoe UI", 9.25F);
            Padding = new Padding(1);

            Paint += (s, e) =>
            {
                using (var pen = new Pen(BorderCard, 1))
                    e.Graphics.DrawRectangle(pen, 0, 0, Width - 1, Height - 1);
            };

            // =================== BARRA DE TITULO ESCURA ===================
            var pnlWinBar = new Panel { Dock = DockStyle.Top, Height = 34, BackColor = Color.FromArgb(8, 10, 15) };
            var accentStrip = new Panel { Dock = DockStyle.Top, Height = 2, BackColor = AccentCyan };
            var lblWinTitle = new Label
            {
                Text = "REMOTE NOOB PRO  //  INSTALADOR & ATUALIZADOR v" + AppInfo.VersaoInstaller,
                Location = new Point(14, 7),
                Size = new Size(650, 20),
                ForeColor = TextSecondary,
                Font = new Font("Consolas", 8.8F, FontStyle.Bold),
                TextAlign = ContentAlignment.MiddleLeft
            };
            var btnMin = new ModernButton
            {
                Text = "—", Location = new Point(756, 5), Size = new Size(36, 24),
                FillColor = Color.FromArgb(18, 22, 32), CornerRadius = 5
            };
            btnMin.Click += (s, e) => WindowState = FormWindowState.Minimized;

            var btnClose = new ModernButton
            {
                Text = "✕", Location = new Point(796, 5), Size = new Size(36, 24),
                FillColor = Color.FromArgb(44, 18, 24), CornerRadius = 5
            };
            btnClose.Click += (s, e) => { if (!_busy) Close(); };

            pnlWinBar.Controls.AddRange(new Control[] { accentStrip, lblWinTitle, btnMin, btnClose });
            EnableDrag(pnlWinBar);
            EnableDrag(lblWinTitle);

            // =================== HEADER SUPERIOR ===================
            var pnlTop = new Panel { Dock = DockStyle.Top, Height = 74, BackColor = BgTopBar };
            var sepTop = new Panel { Dock = DockStyle.Bottom, Height = 1, BackColor = BorderCard };

            var lblBrand = new Label
            {
                Text = "REMOTE NOOB PRO",
                Location = new Point(22, 12),
                Size = new Size(290, 28),
                ForeColor = TextPrimary,
                Font = new Font("Consolas", 16F, FontStyle.Bold)
            };
            var lblSub = new Label
            {
                Text = "Acesso Remoto 60 FPS • Arquivo Unico • Zero Dependencias",
                Location = new Point(24, 42),
                Size = new Size(440, 20),
                ForeColor = TextSecondary,
                Font = new Font("Segoe UI", 8.75F)
            };

            var pillVer = new RoundedPanel
            {
                Location = new Point(544, 18), Size = new Size(138, 36),
                FillColor = Color.FromArgb(14, 30, 52), BorderColor = AccentCyan,
                BorderThickness = 2, CornerRadius = 7, ShowCornerBrackets = true
            };
            lblStatusBadge = new Label
            {
                Text = "VERIFICANDO...", Dock = DockStyle.Fill, BackColor = Color.Transparent,
                ForeColor = AccentCyan, Font = new Font("Consolas", 9F, FontStyle.Bold),
                TextAlign = ContentAlignment.MiddleCenter
            };
            pillVer.Controls.Add(lblStatusBadge);

            btnCheckUpdate = new ModernButton
            {
                Text = "Verificar GitHub", Location = new Point(692, 18), Size = new Size(128, 36),
                FillColor = Color.FromArgb(24, 32, 48), BorderColor = BorderCard
            };
            btnCheckUpdate.Click += async (s, e) => await RefreshAllAsync();

            pnlTop.Controls.AddRange(new Control[] { sepTop, lblBrand, lblSub, pillVer, btnCheckUpdate });
            EnableDrag(pnlTop);
            EnableDrag(lblBrand);

            // =================== SIDEBAR ESQUERDA ===================
            var pnlSide = new Panel { Dock = DockStyle.Left, Width = 200, BackColor = BgSidebar };
            var sepSide = new Panel { Dock = DockStyle.Right, Width = 1, BackColor = BorderCard };

            var lblNavHdr = new Label
            {
                Text = "// MENU", Location = new Point(18, 16), AutoSize = true,
                ForeColor = TextMuted, Font = new Font("Consolas", 8F, FontStyle.Bold)
            };
            navInicio = new SidebarNavItem { Text = "Instalar / Atualizar", Location = new Point(12, 38), AccentColor = AccentCyan };
            navConfig = new SidebarNavItem { Text = "Configuracoes", Location = new Point(12, 82), AccentColor = AccentBlue };
            navLogs = new SidebarNavItem { Text = "Registros (Logs)", Location = new Point(12, 126), AccentColor = AccentGreen };

            navInicio.Click += (s, e) => SelectPage(0);
            navConfig.Click += (s, e) => SelectPage(1);
            navLogs.Click += (s, e) => SelectPage(2);

            // Card inferior da Sidebar com status de versao
            var cardSideStatus = new RoundedPanel
            {
                Location = new Point(12, 338), Size = new Size(174, 150),
                FillColor = Color.FromArgb(14, 18, 28), BorderColor = BorderCard, CornerRadius = 8
            };
            var lblS1 = new Label { Text = "STATUS LOCAL", Location = new Point(12, 12), AutoSize = true, ForeColor = TextMuted, Font = new Font("Consolas", 7.8F, FontStyle.Bold), BackColor = Color.Transparent };
            lblVersaoLocal = new Label { Text = "Local: —", Location = new Point(12, 32), Size = new Size(150, 20), ForeColor = TextPrimary, Font = new Font("Segoe UI", 8.5F, FontStyle.Bold), BackColor = Color.Transparent };
            lblVersaoRemota = new Label { Text = "GitHub: —", Location = new Point(12, 54), Size = new Size(150, 20), ForeColor = AccentCyan, Font = new Font("Segoe UI", 8.5F), BackColor = Color.Transparent };
            var lnkRepo = new LinkLabel
            {
                Text = "Abrir no GitHub", Location = new Point(12, 114), AutoSize = true,
                LinkColor = AccentCyan, ActiveLinkColor = TextPrimary, BackColor = Color.Transparent,
                Font = new Font("Segoe UI", 8.5F, FontStyle.Bold)
            };
            lnkRepo.Click += (s, e) => Process.Start(new ProcessStartInfo(AppInfo.RepoUrl) { UseShellExecute = true });
            cardSideStatus.Controls.AddRange(new Control[] { lblS1, lblVersaoLocal, lblVersaoRemota, lnkRepo });

            pnlSide.Controls.AddRange(new Control[] { sepSide, lblNavHdr, navInicio, navConfig, navLogs, cardSideStatus });

            // =================== AREA DE PAGINAS ===================
            var pnlPages = new Panel { Dock = DockStyle.Fill, BackColor = BgWindow };

            // --- PAGINA 0: INSTALAR / ATUALIZAR ---
            pgInicio = new Panel { Dock = DockStyle.Fill, BackColor = BgWindow, Padding = new Padding(22, 18, 22, 14) };

            var lblSec1 = new Label
            {
                Text = "1. ESCOLHA O MODO DE INSTALACAO", Location = new Point(22, 16), AutoSize = true,
                ForeColor = TextSecondary, Font = new Font("Consolas", 8.5F, FontStyle.Bold)
            };

            cardHost = new ModernButton
            {
                Text = "Cliente (Host)",
                Subtitle = "Para receber suporte remoto.\nInstala apenas remote_noob.exe.",
                Location = new Point(22, 40), Size = new Size(192, 92),
                FillColor = BgCard, BorderColor = BorderCard, CornerRadius = 9
            };
            cardAdmin = new ModernButton
            {
                Text = "Painel Admin",
                Subtitle = "Para controlar outros PCs.\nInclui servidor embutido.",
                Location = new Point(224, 40), Size = new Size(192, 92),
                FillColor = BgCard, BorderColor = BorderCard, CornerRadius = 9
            };
            cardFull = new ModernButton
            {
                Text = "Completo (Ambos)",
                Subtitle = "Instala Cliente + Painel Admin\nna mesma pasta.",
                Location = new Point(426, 40), Size = new Size(192, 92),
                FillColor = BgCard, BorderColor = BorderCard, CornerRadius = 9
            };

            cardHost.Click += (s, e) => SelectProfile(InstallProfile.HostOnly);
            cardAdmin.Click += (s, e) => SelectProfile(InstallProfile.AdminOnly);
            cardFull.Click += (s, e) => SelectProfile(InstallProfile.Full);

            // Card de opcoes
            var cardOpts = new RoundedPanel
            {
                Location = new Point(22, 146), Size = new Size(596, 134),
                FillColor = BgCard, BorderColor = BorderCard, CornerRadius = 9
            };
            var lblSec2 = new Label
            {
                Text = "2. OPCOES DA INSTALACAO", Location = new Point(16, 12), AutoSize = true,
                ForeColor = TextSecondary, Font = new Font("Consolas", 8.3F, FontStyle.Bold), BackColor = Color.Transparent
            };

            chkDesktop = MakeCheck("Criar atalho na Area de Trabalho", 16, 38, true);
            chkStartMenu = MakeCheck("Criar atalho no Menu Iniciar", 300, 38, true);
            chkAutoStart = MakeCheck("Iniciar Cliente automaticamente com o Windows", 16, 68, false);
            chkLaunchAfter = MakeCheck("Abrir aplicativo ao concluir", 300, 68, true);

            lblDestino = new Label
            {
                Text = "Destino: " + InstallerEngine.DefaultInstallDir,
                Location = new Point(16, 102), Size = new Size(564, 20),
                ForeColor = TextMuted, Font = new Font("Segoe UI", 8.2F), BackColor = Color.Transparent, AutoEllipsis = true
            };
            cardOpts.Controls.AddRange(new Control[] { lblSec2, chkDesktop, chkStartMenu, chkAutoStart, chkLaunchAfter, lblDestino });

            // Card de Progresso
            var cardProg = new RoundedPanel
            {
                Location = new Point(22, 294), Size = new Size(596, 74),
                FillColor = BgCard, BorderColor = BorderCard, CornerRadius = 9
            };
            lblProgressInfo = new Label
            {
                Text = "Pronto para instalar ou atualizar via GitHub Releases.",
                Location = new Point(16, 12), Size = new Size(564, 22),
                ForeColor = TextPrimary, Font = new Font("Segoe UI", 9F), BackColor = Color.Transparent
            };
            progBar = new ModernProgressBar { Location = new Point(16, 42), Size = new Size(564, 14) };
            cardProg.Controls.AddRange(new Control[] { lblProgressInfo, progBar });

            // Botoes principais de acao
            btnInstalar = new ModernButton
            {
                Text = "Instalar / Atualizar Agora",
                Location = new Point(22, 384), Size = new Size(596, 46),
                FillColor = AccentBlue, BorderColor = AccentCyan, CornerRadius = 9,
                Font = new Font("Segoe UI", 10.5F, FontStyle.Bold)
            };
            btnInstalar.Click += async (s, e) => await RunInstallAsync();

            btnAbrirApp = new ModernButton
            {
                Text = "Abrir Remote Noob", Location = new Point(22, 442), Size = new Size(220, 38),
                FillColor = Color.FromArgb(20, 120, 68), CornerRadius = 8
            };
            btnAbrirApp.Click += (s, e) =>
            {
                var st = InstallerEngine.LoadLocalState();
                if (st.AdminInstalled) InstallerEngine.LaunchApp(AppInfo.AssetAdmin);
                else if (st.HostInstalled) InstallerEngine.LaunchApp(AppInfo.AssetHost);
            };

            btnAbrirPasta = new ModernButton
            {
                Text = "Abrir Pasta", Location = new Point(252, 442), Size = new Size(176, 38),
                FillColor = Color.FromArgb(24, 30, 44), BorderColor = BorderCard, CornerRadius = 8
            };
            btnAbrirPasta.Click += (s, e) =>
            {
                Directory.CreateDirectory(InstallerEngine.DefaultInstallDir);
                Process.Start(new ProcessStartInfo("explorer.exe", InstallerEngine.DefaultInstallDir) { UseShellExecute = true });
            };

            btnDesinstalar = new ModernButton
            {
                Text = "Desinstalar", Location = new Point(438, 442), Size = new Size(180, 38),
                FillColor = Color.FromArgb(95, 22, 28), CornerRadius = 8
            };
            btnDesinstalar.Click += (s, e) => RunUninstallInteractive();

            pgInicio.Controls.AddRange(new Control[]
            {
                lblSec1, cardHost, cardAdmin, cardFull, cardOpts, cardProg,
                btnInstalar, btnAbrirApp, btnAbrirPasta, btnDesinstalar
            });

            // --- PAGINA 1: CONFIGURACOES ---
            pgConfig = new Panel { Dock = DockStyle.Fill, BackColor = BgWindow, Visible = false };
            var cardCfg = new RoundedPanel
            {
                Location = new Point(22, 22), Size = new Size(596, 230),
                FillColor = BgCard, BorderColor = BorderCard, CornerRadius = 10
            };
            var lblCfgT = new Label
            {
                Text = "SERVIDOR DE SINALIZACAO PADRAO", Location = new Point(18, 16), AutoSize = true,
                ForeColor = AccentCyan, Font = new Font("Consolas", 9.5F, FontStyle.Bold), BackColor = Color.Transparent
            };
            var lblCfgD = new Label
            {
                Text = "Configure o IP e a porta do PC que roda o servidor de sinalizacao (padrao: Painel Admin local).",
                Location = new Point(18, 40), Size = new Size(555, 34),
                ForeColor = TextSecondary, BackColor = Color.Transparent
            };
            var lblIp = new Label { Text = "IP ou Dominio:", Location = new Point(18, 86), AutoSize = true, ForeColor = TextPrimary, BackColor = Color.Transparent };
            txtServerIp = new TextBox
            {
                Text = AppInfo.DefaultServerIp, Location = new Point(18, 108), Size = new Size(340, 28),
                BackColor = Color.FromArgb(12, 15, 24), ForeColor = TextPrimary, BorderStyle = BorderStyle.FixedSingle,
                Font = new Font("Consolas", 10F)
            };
            var lblPort = new Label { Text = "Porta:", Location = new Point(372, 86), AutoSize = true, ForeColor = TextPrimary, BackColor = Color.Transparent };
            txtServerPort = new TextBox
            {
                Text = AppInfo.DefaultServerPort.ToString(), Location = new Point(372, 108), Size = new Size(100, 28),
                BackColor = Color.FromArgb(12, 15, 24), ForeColor = TextPrimary, BorderStyle = BorderStyle.FixedSingle,
                Font = new Font("Consolas", 10F)
            };

            var btnSaveCfg = new ModernButton
            {
                Text = "Salvar Configuracao", Location = new Point(18, 162), Size = new Size(190, 38),
                FillColor = AccentBlue, CornerRadius = 8
            };
            btnSaveCfg.Click += (s, e) =>
            {
                int port = int.TryParse(txtServerPort.Text.Trim(), out int p) && p > 0 ? p : AppInfo.DefaultServerPort;
                string ip = string.IsNullOrWhiteSpace(txtServerIp.Text) ? AppInfo.DefaultServerIp : txtServerIp.Text.Trim();
                InstallerEngine.WriteConfigJson(ip, port);
                var st = InstallerEngine.LoadLocalState();
                st.ServerIp = ip; st.ServerPort = port;
                InstallerEngine.SaveLocalState(st);
                Log("OK", $"Configuracao salva: ws://{ip}:{port}");
                MessageBox.Show(this, $"Configuracao salva em config.json:\nws://{ip}:{port}", "Remote Noob", MessageBoxButtons.OK, MessageBoxIcon.Information);
            };

            var btnResetCfg = new ModernButton
            {
                Text = "Restaurar Padrao", Location = new Point(220, 162), Size = new Size(160, 38),
                FillColor = Color.FromArgb(26, 32, 46), BorderColor = BorderCard, CornerRadius = 8
            };
            btnResetCfg.Click += (s, e) =>
            {
                txtServerIp.Text = AppInfo.DefaultServerIp;
                txtServerPort.Text = AppInfo.DefaultServerPort.ToString();
            };

            cardCfg.Controls.AddRange(new Control[] { lblCfgT, lblCfgD, lblIp, txtServerIp, lblPort, txtServerPort, btnSaveCfg, btnResetCfg });
            pgConfig.Controls.Add(cardCfg);

            // --- PAGINA 2: LOGS ---
            pgLogs = new Panel { Dock = DockStyle.Fill, BackColor = BgWindow, Visible = false };
            rtbLogs = new RichTextBox
            {
                Location = new Point(22, 20), Size = new Size(596, 416),
                BackColor = Color.FromArgb(12, 15, 22), ForeColor = TextPrimary,
                BorderStyle = BorderStyle.FixedSingle, ReadOnly = true,
                Font = new Font("Consolas", 8.8F)
            };
            var btnCopyLog = new ModernButton
            {
                Text = "Copiar Logs", Location = new Point(22, 446), Size = new Size(150, 34),
                FillColor = Color.FromArgb(24, 32, 48), BorderColor = BorderCard
            };
            btnCopyLog.Click += (s, e) => { if (!string.IsNullOrEmpty(rtbLogs.Text)) Clipboard.SetText(rtbLogs.Text); };
            pgLogs.Controls.AddRange(new Control[] { rtbLogs, btnCopyLog });

            pnlPages.Controls.AddRange(new Control[] { pgInicio, pgConfig, pgLogs });

            Controls.Add(pnlPages);
            Controls.Add(pnlSide);
            Controls.Add(pnlTop);
            Controls.Add(pnlWinBar);
        }

        private CheckBox MakeCheck(string text, int x, int y, bool check)
        {
            return new CheckBox
            {
                Text = text, Location = new Point(x, y), AutoSize = true, Checked = check,
                ForeColor = TextPrimary, BackColor = Color.Transparent, Font = new Font("Segoe UI", 8.75F)
            };
        }

        private void SelectPage(int idx)
        {
            pgInicio.Visible = idx == 0;
            pgConfig.Visible = idx == 1;
            pgLogs.Visible = idx == 2;
            navInicio.IsActive = idx == 0;
            navConfig.IsActive = idx == 1;
            navLogs.IsActive = idx == 2;
        }

        private void SelectProfile(InstallProfile p)
        {
            _selectedProfile = p;
            cardHost.IsSelected = (p == InstallProfile.HostOnly);
            cardAdmin.IsSelected = (p == InstallProfile.AdminOnly);
            cardFull.IsSelected = (p == InstallProfile.Full);
            chkAutoStart.Enabled = (p == InstallProfile.HostOnly || p == InstallProfile.Full);
            cardHost.Invalidate();
            cardAdmin.Invalidate();
            cardFull.Invalidate();
        }

        private void Log(string tipo, string msg)
        {
            if (InvokeRequired) { BeginInvoke(new Action(() => Log(tipo, msg))); return; }
            Color col = tipo == "OK" ? AccentGreen : (tipo == "ERRO" ? AccentRed : AccentCyan);
            rtbLogs.SelectionStart = rtbLogs.TextLength;
            rtbLogs.SelectionColor = TextMuted;
            rtbLogs.AppendText($"[{DateTime.Now:HH:mm:ss}] ");
            rtbLogs.SelectionColor = col;
            rtbLogs.AppendText($"[{tipo}] ");
            rtbLogs.SelectionColor = TextPrimary;
            rtbLogs.AppendText(msg + Environment.NewLine);
            rtbLogs.ScrollToCaret();
        }

        private void SetBusy(bool busy)
        {
            _busy = busy;
            btnInstalar.Enabled = !busy;
            btnDesinstalar.Enabled = !busy && (_localState != null && (_localState.HostInstalled || _localState.AdminInstalled));
            btnAbrirApp.Enabled = !busy && (_localState != null && (_localState.HostInstalled || _localState.AdminInstalled));
            btnCheckUpdate.Enabled = !busy;
            cardHost.Enabled = !busy;
            cardAdmin.Enabled = !busy;
            cardFull.Enabled = !busy;
        }

        private async Task RefreshAllAsync()
        {
            _localState = InstallerEngine.LoadLocalState();
            txtServerIp.Text = _localState.ServerIp;
            txtServerPort.Text = _localState.ServerPort.ToString();
            chkAutoStart.Checked = _localState.AutoStartHost;

            bool installed = _localState.HostInstalled || _localState.AdminInstalled;
            lblVersaoLocal.Text = installed ? $"Local: v{_localState.InstalledVersion}" : "Local: Nao instalado";
            btnAbrirApp.Enabled = installed;
            btnDesinstalar.Enabled = installed;

            lblStatusBadge.Text = "CONSULTANDO...";
            lblStatusBadge.ForeColor = AccentCyan;
            Log("INFO", $"Consultando ultima Release em {AppInfo.RepoUrl}...");

            _remoteRelease = await GitHubReleaseService.ConsultarUltimaReleaseAsync();
            if (_remoteRelease.Sucesso)
            {
                string tag = _remoteRelease.TagName;
                lblVersaoRemota.Text = $"GitHub: {tag}";
                bool hasUpdate = !installed || GitHubReleaseService.VersaoRemotaEhMaisNova(tag, _localState.InstalledVersion);
                if (!installed)
                {
                    lblStatusBadge.Text = "PRONTO " + tag;
                    lblStatusBadge.ForeColor = AccentCyan;
                    btnInstalar.Text = $"Instalar Remote Noob {tag}";
                }
                else if (hasUpdate)
                {
                    lblStatusBadge.Text = "ATUALIZACAO!";
                    lblStatusBadge.ForeColor = AccentAmber;
                    btnInstalar.Text = $"Atualizar para {tag}";
                }
                else
                {
                    lblStatusBadge.Text = "ATUALIZADO";
                    lblStatusBadge.ForeColor = AccentGreen;
                    btnInstalar.Text = $"Reinstalar / Modificar ({tag})";
                }
                Log("OK", $"Release detectada no GitHub: {tag} ({_remoteRelease.Assets.Count} assets).");
            }
            else
            {
                lblVersaoRemota.Text = "GitHub: Offline";
                lblStatusBadge.Text = "MODO LOCAL";
                lblStatusBadge.ForeColor = AccentAmber;
                Log("ERRO", "Nao foi possivel consultar a GitHub API: " + _remoteRelease.Erro);
            }
        }

        private async Task RunInstallAsync()
        {
            SetBusy(true);
            progBar.Marquee = true;
            lblProgressInfo.Text = "Preparando instalacao...";

            try
            {
                int port = int.TryParse(txtServerPort.Text.Trim(), out int p) && p > 0 ? p : AppInfo.DefaultServerPort;
                string ip = string.IsNullOrWhiteSpace(txtServerIp.Text) ? AppInfo.DefaultServerIp : txtServerIp.Text.Trim();

                var opt = new InstallOptions
                {
                    Profile = _selectedProfile,
                    ServerIp = ip,
                    ServerPort = port,
                    CreateDesktopShortcut = chkDesktop.Checked,
                    CreateStartMenuShortcut = chkStartMenu.Checked,
                    AutoStartHost = chkAutoStart.Checked,
                    LaunchAfterInstall = chkLaunchAfter.Checked
                };

                await InstallerEngine.InstallAsync(
                    opt,
                    _remoteRelease,
                    (t, m) => Log(t, m),
                    (pct, txt) =>
                    {
                        BeginInvoke(new Action(() =>
                        {
                            if (pct < 0) progBar.Marquee = true;
                            else progBar.Value = pct;
                            lblProgressInfo.Text = txt;
                        }));
                    });

                await RefreshAllAsync();
                MessageBox.Show(this, "Instalacao concluida com sucesso!", "Remote Noob Pro", MessageBoxButtons.OK, MessageBoxIcon.Information);
            }
            catch (Exception ex)
            {
                Log("ERRO", "Falha na instalacao: " + ex.Message);
                progBar.Value = 0;
                lblProgressInfo.Text = "Erro: " + ex.Message;
                MessageBox.Show(this, "Erro durante a instalacao:\n" + ex.Message, "Erro", MessageBoxButtons.OK, MessageBoxIcon.Error);
            }
            finally
            {
                SetBusy(false);
            }
        }

        private void RunUninstallInteractive()
        {
            var r = MessageBox.Show(this,
                "Deseja remover o Remote Noob, seus atalhos e configuracoes deste PC?",
                "Desinstalar Remote Noob",
                MessageBoxButtons.YesNo, MessageBoxIcon.Question);
            if (r != DialogResult.Yes) return;

            InstallerEngine.Uninstall((t, m) => Log(t, m));
            _localState = InstallerEngine.LoadLocalState();
            lblVersaoLocal.Text = "Local: Nao instalado";
            lblStatusBadge.Text = "REMOVIDO";
            lblStatusBadge.ForeColor = AccentAmber;
            btnAbrirApp.Enabled = false;
            btnDesinstalar.Enabled = false;
            MessageBox.Show(this, "Remote Noob desinstalado com sucesso.", "Remote Noob", MessageBoxButtons.OK, MessageBoxIcon.Information);
        }
    }
}
