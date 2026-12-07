using System;
using System.Windows.Forms;

namespace RemoteNoobInstaller
{
    internal static class Program
    {
        [STAThread]
        private static void Main(string[] args)
        {
            Application.EnableVisualStyles();
            Application.SetCompatibleTextRenderingDefault(false);

            if (args != null && args.Length > 0 &&
                string.Equals(args[0], "--uninstall", StringComparison.OrdinalIgnoreCase))
            {
                var r = MessageBox.Show(
                    "Deseja desinstalar completamente o Remote Noob Pro deste computador?",
                    "Desinstalar Remote Noob Pro",
                    MessageBoxButtons.YesNo,
                    MessageBoxIcon.Question);
                if (r == DialogResult.Yes)
                {
                    InstallerEngine.Uninstall(null);
                    MessageBox.Show("Remote Noob Pro foi desinstalado.", "Desinstalacao concluida",
                        MessageBoxButtons.OK, MessageBoxIcon.Information);
                }
                return;
            }

            Application.Run(new MainForm());
        }
    }
}
