using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Text;
using System.Threading.Tasks;
using System.Web.Script.Serialization;
using Microsoft.Win32;

namespace RemoteNoobInstaller
{
    internal enum InstallProfile
    {
        HostOnly = 0,
        AdminOnly = 1,
        Full = 2
    }

    internal sealed class LocalInstallState
    {
        public string InstalledVersion { get; set; } = "";
        public string Profile { get; set; } = "";
        public string ServerIp { get; set; } = AppInfo.DefaultServerIp;
        public int ServerPort { get; set; } = AppInfo.DefaultServerPort;
        public bool HostInstalled { get; set; }
        public bool AdminInstalled { get; set; }
        public bool AutoStartHost { get; set; }
        public string InstallDir { get; set; } = InstallerEngine.DefaultInstallDir;
    }

    internal sealed class InstallOptions
    {
        public InstallProfile Profile { get; set; } = InstallProfile.HostOnly;
        public string ServerIp { get; set; } = AppInfo.DefaultServerIp;
        public int ServerPort { get; set; } = AppInfo.DefaultServerPort;
        public bool CreateDesktopShortcut { get; set; } = true;
        public bool CreateStartMenuShortcut { get; set; } = true;
        public bool AutoStartHost { get; set; } = false;
        public bool LaunchAfterInstall { get; set; } = true;
    }

    internal static class InstallerEngine
    {
        public static string DefaultInstallDir =>
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "RemoteNoob");

        public static string StateFilePath => Path.Combine(DefaultInstallDir, "estado.json");

        private const string UninstallRegPath = @"Software\Microsoft\Windows\CurrentVersion\Uninstall\RemoteNoob";
        private const string RunRegPath = @"Software\Microsoft\Windows\CurrentVersion\Run";
        private const string RunValueName = "RemoteNoobHost";

        public static LocalInstallState LoadLocalState()
        {
            var st = new LocalInstallState();
            try
            {
                if (File.Exists(StateFilePath))
                {
                    var ser = new JavaScriptSerializer();
                    var loaded = ser.Deserialize<LocalInstallState>(File.ReadAllText(StateFilePath, Encoding.UTF8));
                    if (loaded != null) st = loaded;
                }
            }
            catch { }

            st.InstallDir = DefaultInstallDir;
            st.HostInstalled = File.Exists(Path.Combine(DefaultInstallDir, AppInfo.AssetHost));
            st.AdminInstalled = File.Exists(Path.Combine(DefaultInstallDir, AppInfo.AssetAdmin));
            if (!st.HostInstalled && !st.AdminInstalled) st.InstalledVersion = "";

            try
            {
                using (var rk = Registry.CurrentUser.OpenSubKey(RunRegPath, false))
                {
                    st.AutoStartHost = rk != null && rk.GetValue(RunValueName) != null;
                }
            }
            catch { }

            return st;
        }

        public static void SaveLocalState(LocalInstallState st)
        {
            Directory.CreateDirectory(DefaultInstallDir);
            var ser = new JavaScriptSerializer();
            File.WriteAllText(StateFilePath, ser.Serialize(st), Encoding.UTF8);
        }

        public static void KillInstalledProcesses(Action<string> log)
        {
            string installNorm = DefaultInstallDir.TrimEnd('\\').ToLowerInvariant();
            foreach (string procName in new[] { "remote_noob", "remote_noob_admin" })
            {
                try
                {
                    foreach (var p in Process.GetProcessesByName(procName))
                    {
                        try
                        {
                            string path = p.MainModule?.FileName?.ToLowerInvariant() ?? "";
                            if (string.IsNullOrEmpty(path) || path.StartsWith(installNorm))
                            {
                                log?.Invoke($"Encerrando processo ativo: {p.ProcessName} (PID {p.Id})...");
                                p.Kill();
                                p.WaitForExit(3000);
                            }
                        }
                        catch { }
                    }
                }
                catch { }
            }
        }

        public static async Task InstallAsync(
            InstallOptions opt,
            RemoteReleaseInfo release,
            Action<string, string> onLog,
            Action<int, string> onProgress)
        {
            Directory.CreateDirectory(DefaultInstallDir);
            KillInstalledProcesses(msg => onLog?.Invoke("INFO", msg));

            bool needHost = opt.Profile == InstallProfile.HostOnly || opt.Profile == InstallProfile.Full;
            bool needAdmin = opt.Profile == InstallProfile.AdminOnly || opt.Profile == InstallProfile.Full;

            var filesToInstall = new List<string>();
            if (needHost) filesToInstall.Add(AppInfo.AssetHost);
            if (needAdmin) filesToInstall.Add(AppInfo.AssetAdmin);

            string selfPath = Process.GetCurrentProcess().MainModule?.FileName ?? "";
            string selfDir = string.IsNullOrEmpty(selfPath) ? "" : Path.GetDirectoryName(selfPath);

            for (int idx = 0; idx < filesToInstall.Count; idx++)
            {
                string fname = filesToInstall[idx];
                string dest = Path.Combine(DefaultInstallDir, fname);
                string localSibling = string.IsNullOrEmpty(selfDir) ? "" : Path.Combine(selfDir, fname);

                if (!string.IsNullOrEmpty(localSibling) && File.Exists(localSibling) &&
                    !string.Equals(Path.GetFullPath(localSibling), Path.GetFullPath(dest), StringComparison.OrdinalIgnoreCase))
                {
                    onLog?.Invoke("OK", $"Binario local encontrado junto ao instalador: {fname} (instalacao offline).");
                    onProgress?.Invoke(20 + idx * 35, $"Copiando {fname}...");
                    await Task.Run(() => File.Copy(localSibling, dest, true));
                }
                else
                {
                    string url = release != null
                        ? release.GetAssetUrl(fname)
                        : $"https://github.com/{AppInfo.GitHubUsuario}/{AppInfo.GitHubRepo}/releases/latest/download/{fname}";
                    onLog?.Invoke("INFO", $"Baixando {fname} de {url}...");
                    await GitHubReleaseService.BaixarArquivoAsync(url, dest, (pct, got, tot, mbps) =>
                    {
                        int basePct = (idx * 80) / filesToInstall.Count;
                        int slice = 80 / filesToInstall.Count;
                        int globalPct = pct >= 0 ? basePct + (pct * slice) / 100 : -1;
                        string szTxt = tot > 0
                            ? $"{FormatBytes(got)} / {FormatBytes(tot)} ({mbps:F1} MB/s)"
                            : $"{FormatBytes(got)} ({mbps:F1} MB/s)";
                        onProgress?.Invoke(globalPct, $"Baixando {fname}: {szTxt}");
                    });
                    onLog?.Invoke("OK", $"Download concluido: {fname} ({FormatBytes(new FileInfo(dest).Length)}).");
                }
            }

            onProgress?.Invoke(85, "Gravando configuracao e atalhos...");

            // Copia o proprio instalador para a pasta para funcionar como Desinstalador / Atualizador oficial
            string installedSetup = Path.Combine(DefaultInstallDir, AppInfo.AssetSetup);
            if (!string.IsNullOrEmpty(selfPath) && File.Exists(selfPath) &&
                !string.Equals(Path.GetFullPath(selfPath), Path.GetFullPath(installedSetup), StringComparison.OrdinalIgnoreCase))
            {
                try { File.Copy(selfPath, installedSetup, true); } catch { }
            }

            // Salva config.json se o servidor foi personalizado (ou sempre para o Admin saber a porta)
            WriteConfigJson(opt.ServerIp, opt.ServerPort);
            onLog?.Invoke("INFO", $"Servidor configurado: ws://{opt.ServerIp}:{opt.ServerPort}");

            // Atalhos Desktop e Menu Iniciar
            string desktopDir = Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
            string startMenuDir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Programs), "Remote Noob");
            if (opt.CreateStartMenuShortcut) Directory.CreateDirectory(startMenuDir);

            if (needHost)
            {
                string hostExe = Path.Combine(DefaultInstallDir, AppInfo.AssetHost);
                if (opt.CreateDesktopShortcut) CreateShortcut(Path.Combine(desktopDir, "Remote Noob (Cliente).lnk"), hostExe, "", DefaultInstallDir, "Remote Noob — Receber Suporte Remoto");
                if (opt.CreateStartMenuShortcut) CreateShortcut(Path.Combine(startMenuDir, "Remote Noob (Cliente).lnk"), hostExe, "", DefaultInstallDir, "Remote Noob — Receber Suporte Remoto");
            }
            if (needAdmin)
            {
                string adminExe = Path.Combine(DefaultInstallDir, AppInfo.AssetAdmin);
                if (opt.CreateDesktopShortcut) CreateShortcut(Path.Combine(desktopDir, "Remote Noob Admin.lnk"), adminExe, "", DefaultInstallDir, "Remote Noob Pro — Painel de Controle");
                if (opt.CreateStartMenuShortcut) CreateShortcut(Path.Combine(startMenuDir, "Remote Noob Admin.lnk"), adminExe, "", DefaultInstallDir, "Remote Noob Pro — Painel de Controle");
            }
            if (opt.CreateStartMenuShortcut && File.Exists(installedSetup))
            {
                CreateShortcut(Path.Combine(startMenuDir, "Atualizar ou Desinstalar Remote Noob.lnk"), installedSetup, "", DefaultInstallDir, "Gerenciar instalacao do Remote Noob");
            }

            // Inicio automatico com o Windows
            SetAutoStartHost(needHost && opt.AutoStartHost);

            // Registro oficial em Aplicativos Instalados (HKCU, sem precisar UAC!)
            string versionStr = (release != null && !string.IsNullOrEmpty(release.TagName))
                ? release.TagName.TrimStart('v', 'V')
                : AppInfo.VersaoInstaller;
            RegisterUninstallEntry(versionStr, installedSetup);

            var st = LoadLocalState();
            st.InstalledVersion = versionStr;
            st.Profile = opt.Profile.ToString();
            st.ServerIp = opt.ServerIp;
            st.ServerPort = opt.ServerPort;
            st.AutoStartHost = needHost && opt.AutoStartHost;
            SaveLocalState(st);

            onProgress?.Invoke(100, "Instalacao concluida com sucesso!");
            onLog?.Invoke("OK", $"Remote Noob v{versionStr} instalado em {DefaultInstallDir}.");

            if (opt.LaunchAfterInstall)
            {
                if (needAdmin) LaunchApp(AppInfo.AssetAdmin);
                else if (needHost) LaunchApp(AppInfo.AssetHost);
            }
        }

        public static void Uninstall(Action<string, string> onLog)
        {
            KillInstalledProcesses(msg => onLog?.Invoke("INFO", msg));
            SetAutoStartHost(false);

            try { Registry.CurrentUser.DeleteSubKeyTree(UninstallRegPath, false); } catch { }

            string desktopDir = Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory);
            foreach (string lnk in new[] { "Remote Noob (Cliente).lnk", "Remote Noob Admin.lnk" })
            {
                string p = Path.Combine(desktopDir, lnk);
                if (File.Exists(p)) try { File.Delete(p); } catch { }
            }

            string startMenuDir = Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Programs), "Remote Noob");
            if (Directory.Exists(startMenuDir)) try { Directory.Delete(startMenuDir, true); } catch { }

            string selfPath = Process.GetCurrentProcess().MainModule?.FileName ?? "";
            bool runningInsideInstallDir = !string.IsNullOrEmpty(selfPath) &&
                Path.GetFullPath(selfPath).StartsWith(Path.GetFullPath(DefaultInstallDir), StringComparison.OrdinalIgnoreCase);

            if (Directory.Exists(DefaultInstallDir))
            {
                foreach (string f in Directory.GetFiles(DefaultInstallDir))
                {
                    if (runningInsideInstallDir &&
                        string.Equals(Path.GetFullPath(f), Path.GetFullPath(selfPath), StringComparison.OrdinalIgnoreCase))
                        continue;
                    try { File.Delete(f); } catch { }
                }

                if (runningInsideInstallDir)
                {
                    // Auto-limpeza limpa apos encerrar o proprio executavel
                    string cmd = $"/c ping 127.0.0.1 -n 2 >nul & rmdir /s /q \"{DefaultInstallDir}\"";
                    Process.Start(new ProcessStartInfo("cmd.exe", cmd) { CreateNoWindow = true, WindowStyle = ProcessWindowStyle.Hidden });
                }
                else
                {
                    try { Directory.Delete(DefaultInstallDir, true); } catch { }
                }
            }

            onLog?.Invoke("OK", "Remote Noob desinstalado completamente do Windows.");
        }

        public static void LaunchApp(string exeName)
        {
            string path = Path.Combine(DefaultInstallDir, exeName);
            if (!File.Exists(path)) return;
            Process.Start(new ProcessStartInfo(path)
            {
                WorkingDirectory = DefaultInstallDir,
                UseShellExecute = true
            });
        }

        public static void WriteConfigJson(string ip, int port)
        {
            Directory.CreateDirectory(DefaultInstallDir);
            string cfg = "{\n" +
                         "  \"remote_noob_config\": {\n" +
                         "    \"network\": {\n" +
                         $"      \"signaling_server_ip\": \"{ip.Replace("\"", "")}\",\n" +
                         $"      \"signaling_server_port\": {port}\n" +
                         "    }\n" +
                         "  }\n" +
                         "}\n";
            File.WriteAllText(Path.Combine(DefaultInstallDir, "config.json"), cfg, Encoding.UTF8);
        }

        public static void SetAutoStartHost(bool enable)
        {
            try
            {
                using (var rk = Registry.CurrentUser.OpenSubKey(RunRegPath, true))
                {
                    if (rk == null) return;
                    if (enable)
                    {
                        string hostExe = Path.Combine(DefaultInstallDir, AppInfo.AssetHost);
                        rk.SetValue(RunValueName, $"\"{hostExe}\" --silent");
                    }
                    else
                    {
                        rk.DeleteValue(RunValueName, false);
                    }
                }
            }
            catch { }
        }

        private static void RegisterUninstallEntry(string version, string setupPath)
        {
            try
            {
                using (var rk = Registry.CurrentUser.CreateSubKey(UninstallRegPath))
                {
                    if (rk == null) return;
                    rk.SetValue("DisplayName", "Remote Noob Pro");
                    rk.SetValue("DisplayVersion", version);
                    rk.SetValue("Publisher", "NoobSupremo");
                    rk.SetValue("InstallLocation", DefaultInstallDir);
                    rk.SetValue("DisplayIcon", File.Exists(setupPath) ? setupPath : Path.Combine(DefaultInstallDir, AppInfo.AssetHost));
                    rk.SetValue("UninstallString", $"\"{setupPath}\" --uninstall");
                    rk.SetValue("NoModify", 1, RegistryValueKind.DWord);
                    rk.SetValue("NoRepair", 1, RegistryValueKind.DWord);
                }
            }
            catch { }
        }

        private static void CreateShortcut(string lnkPath, string targetPath, string args, string workDir, string desc)
        {
            try
            {
                Type shellType = Type.GetTypeFromProgID("WScript.Shell");
                if (shellType == null) return;
                dynamic shell = Activator.CreateInstance(shellType);
                dynamic sc = shell.CreateShortcut(lnkPath);
                sc.TargetPath = targetPath;
                sc.Arguments = args;
                sc.WorkingDirectory = workDir;
                sc.Description = desc;
                sc.Save();
            }
            catch { }
        }

        public static string FormatBytes(long bytes)
        {
            if (bytes >= 1024L * 1024L * 1024L) return $"{bytes / (1024.0 * 1024.0 * 1024.0):F2} GB";
            if (bytes >= 1024L * 1024L) return $"{bytes / (1024.0 * 1024.0):F2} MB";
            if (bytes >= 1024L) return $"{bytes / 1024.0:F1} KB";
            return $"{bytes} B";
        }
    }
}
