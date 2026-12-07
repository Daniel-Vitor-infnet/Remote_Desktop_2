using System;
using System.Collections.Generic;
using System.IO;
using System.Net;
using System.Net.Cache;
using System.Text;
using System.Threading.Tasks;
using System.Web.Script.Serialization;

namespace RemoteNoobInstaller
{
    internal static class AppInfo
    {
        public const string VersaoInstaller = "5.0.0";
        public const string GitHubUsuario = "Daniel-Vitor-infnet";
        public const string GitHubRepo = "Remote_Desktop_2";
        public const string RepoUrl = "https://github.com/Daniel-Vitor-infnet/Remote_Desktop_2";
        public const string DefaultServerIp = "192.168.20.110";
        public const int DefaultServerPort = 9314;

        public const string AssetHost = "remote_noob.exe";
        public const string AssetAdmin = "remote_noob_admin.exe";
        public const string AssetSetup = "RemoteNoob_Setup.exe";
    }

    internal sealed class ReleaseAssetInfo
    {
        public string Name { get; set; }
        public string DownloadUrl { get; set; }
        public long Size { get; set; }
    }

    internal sealed class RemoteReleaseInfo
    {
        public bool Sucesso { get; set; }
        public string TagName { get; set; } = "";
        public string Title { get; set; } = "";
        public string Notes { get; set; } = "";
        public string Erro { get; set; } = "";
        public bool ViaFallbackDireto { get; set; }
        public Dictionary<string, ReleaseAssetInfo> Assets { get; } =
            new Dictionary<string, ReleaseAssetInfo>(StringComparer.OrdinalIgnoreCase);

        public string GetAssetUrl(string fileName)
        {
            if (Assets.TryGetValue(fileName, out var a) && !string.IsNullOrEmpty(a.DownloadUrl))
                return a.DownloadUrl;
            return $"https://github.com/{AppInfo.GitHubUsuario}/{AppInfo.GitHubRepo}/releases/latest/download/{fileName}";
        }
    }

    internal static class GitHubReleaseService
    {
        static GitHubReleaseService()
        {
            try
            {
                ServicePointManager.SecurityProtocol =
                    SecurityProtocolType.Tls12 | SecurityProtocolType.Tls11 | SecurityProtocolType.Tls;
            }
            catch { }
        }

        private static WebClient CriarWebClient()
        {
            var wc = new WebClient
            {
                Encoding = Encoding.UTF8,
                CachePolicy = new RequestCachePolicy(RequestCacheLevel.NoCacheNoStore)
            };
            wc.Headers.Add("User-Agent", "RemoteNoobSetup/" + AppInfo.VersaoInstaller);
            wc.Headers.Add("Accept", "application/vnd.github+json");
            return wc;
        }

        public static async Task<RemoteReleaseInfo> ConsultarUltimaReleaseAsync()
        {
            return await Task.Run(() =>
            {
                var info = new RemoteReleaseInfo();
                string apiUrl = $"https://api.github.com/repos/{AppInfo.GitHubUsuario}/{AppInfo.GitHubRepo}/releases/latest";

                try
                {
                    using (var wc = CriarWebClient())
                    {
                        string jsonStr = wc.DownloadString(apiUrl);
                        var ser = new JavaScriptSerializer { MaxJsonLength = int.MaxValue };
                        var root = ser.DeserializeObject(jsonStr) as Dictionary<string, object>;
                        if (root != null)
                        {
                            info.TagName = root.TryGetValue("tag_name", out var t) ? Convert.ToString(t) : "";
                            info.Title = root.TryGetValue("name", out var n) ? Convert.ToString(n) : info.TagName;
                            info.Notes = root.TryGetValue("body", out var b) ? Convert.ToString(b) : "";

                            if (root.TryGetValue("assets", out var rawAssets) && rawAssets is object[] arr)
                            {
                                foreach (var item in arr)
                                {
                                    if (item is Dictionary<string, object> dict)
                                    {
                                        string name = dict.TryGetValue("name", out var an) ? Convert.ToString(an) : "";
                                        string url = dict.TryGetValue("browser_download_url", out var au) ? Convert.ToString(au) : "";
                                        long sz = dict.TryGetValue("size", out var asz) ? Convert.ToInt64(asz) : 0;
                                        if (!string.IsNullOrEmpty(name) && !string.IsNullOrEmpty(url))
                                        {
                                            info.Assets[name] = new ReleaseAssetInfo
                                            {
                                                Name = name,
                                                DownloadUrl = url,
                                                Size = sz
                                            };
                                        }
                                    }
                                }
                            }
                            info.Sucesso = true;
                            return info;
                        }
                    }
                }
                catch (Exception ex)
                {
                    // Fallback sem gastar cota da API REST: resolve redirect de /releases/latest diretamente!
                    try
                    {
                        var req = (HttpWebRequest)WebRequest.Create(
                            $"https://github.com/{AppInfo.GitHubUsuario}/{AppInfo.GitHubRepo}/releases/latest");
                        req.UserAgent = "RemoteNoobSetup/" + AppInfo.VersaoInstaller;
                        req.AllowAutoRedirect = true;
                        req.Timeout = 10000;
                        using (var resp = (HttpWebResponse)req.GetResponse())
                        {
                            string finalUrl = resp.ResponseUri?.AbsoluteUri ?? "";
                            int idx = finalUrl.LastIndexOf("/tag/", StringComparison.OrdinalIgnoreCase);
                            if (idx >= 0)
                            {
                                info.TagName = finalUrl.Substring(idx + 5).Trim('/');
                                info.Title = "Release " + info.TagName;
                                info.ViaFallbackDireto = true;
                                info.Sucesso = true;
                                return info;
                            }
                        }
                    }
                    catch { }

                    info.Sucesso = false;
                    info.Erro = ex.Message;
                }
                return info;
            });
        }

        public static async Task BaixarArquivoAsync(string url, string destino, Action<int, long, long, double> onProgress)
        {
            await Task.Run(() =>
            {
                string dir = Path.GetDirectoryName(destino);
                if (!string.IsNullOrEmpty(dir)) Directory.CreateDirectory(dir);

                string temp = destino + ".part";
                if (File.Exists(temp)) try { File.Delete(temp); } catch { }

                var req = (HttpWebRequest)WebRequest.Create(url);
                req.UserAgent = "RemoteNoobSetup/" + AppInfo.VersaoInstaller;
                req.AllowAutoRedirect = true;
                req.Timeout = 30000;
                req.ReadWriteTimeout = 30000;

                using (var resp = (HttpWebResponse)req.GetResponse())
                using (var netStream = resp.GetResponseStream())
                using (var fileStream = new FileStream(temp, FileMode.Create, FileAccess.Write, FileShare.None, 65536))
                {
                    long total = resp.ContentLength;
                    byte[] buffer = new byte[65536];
                    long received = 0;
                    var sw = System.Diagnostics.Stopwatch.StartNew();
                    long lastReportMs = -100;

                    int read;
                    while ((read = netStream.Read(buffer, 0, buffer.Length)) > 0)
                    {
                        fileStream.Write(buffer, 0, read);
                        received += read;
                        long nowMs = sw.ElapsedMilliseconds;
                        if (nowMs - lastReportMs >= 60 || (total > 0 && received >= total))
                        {
                            lastReportMs = nowMs;
                            double mbps = nowMs > 20 ? (received / (1024.0 * 1024.0)) / (nowMs / 1000.0) : 0.0;
                            int pct = total > 0 ? (int)Math.Min(100, (received * 100L) / total) : -1;
                            onProgress?.Invoke(pct, received, total, mbps);
                        }
                    }
                }

                if (File.Exists(destino)) File.Delete(destino);
                File.Move(temp, destino);
            });
        }

        public static bool VersaoRemotaEhMaisNova(string tagRemota, string versaoLocal)
        {
            if (string.IsNullOrWhiteSpace(tagRemota)) return false;
            string r = tagRemota.Trim().TrimStart('v', 'V');
            string l = (versaoLocal ?? "").Trim().TrimStart('v', 'V');
            if (string.IsNullOrEmpty(l)) return true;
            if (Version.TryParse(NormalizarVersao(r), out var vr) &&
                Version.TryParse(NormalizarVersao(l), out var vl))
            {
                return vr > vl;
            }
            return !string.Equals(r, l, StringComparison.OrdinalIgnoreCase);
        }

        private static string NormalizarVersao(string v)
        {
            int dash = v.IndexOf('-');
            if (dash > 0) v = v.Substring(0, dash);
            string[] parts = v.Split('.');
            if (parts.Length == 1) return v + ".0.0";
            if (parts.Length == 2) return v + ".0";
            return v;
        }
    }
}
