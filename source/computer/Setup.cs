using System;
using System.Diagnostics;
using System.IO;
using System.Net;
using System.Net.Security;
using System.Net.Sockets;
using System.Security.Authentication;
using System.Security.Cryptography;
using System.Security.Principal;
using System.ServiceProcess;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Windows.Forms;

static class Setup
{
    const string Gateway = "192.168.74.1";
    static readonly string SystemPath = Environment.GetFolderPath(Environment.SpecialFolder.System);
    static readonly string Data = Environment.GetFolderPath(Environment.SpecialFolder.CommonApplicationData);
    static readonly string Media = AppDomain.CurrentDomain.BaseDirectory;

    [STAThread]
    static void Main(string[] args)
    {
        Application.EnableVisualStyles();
        try
        {
            string mode = Path.Combine(Media, "MODE.TXT");
            bool screenOnly = File.Exists(mode) && File.ReadAllText(mode).Trim() == "windows7";
            int build = WindowsBuild();
            var identity = WindowsIdentity.GetCurrent();
            var admin = new WindowsPrincipal(identity).IsInRole(WindowsBuiltInRole.Administrator);
            string account = admin && args.Length == 2 && args[0] == "--account" ? args[1] :
                identity.Name.Substring(identity.Name.LastIndexOf('\\') + 1);
            if (screenOnly && build != 7601)
                throw new InvalidOperationException("此配置盘用于 Windows 7 SP1。请确认系统，或在管理页选择正确版本。");
            if (!screenOnly && (build == 7600 || build == 7601))
                throw new InvalidOperationException("请在管理页选择 Windows 7，再重新打开配置盘。");
            if (!Regex.IsMatch(account, @"\A[A-Za-z0-9_][A-Za-z0-9_.-]{0,63}\z"))
                throw new InvalidOperationException("无法使用当前账户名称配对。请使用只含字母、数字、下划线、点或连字符的本地账户。");
            if (MessageBox.Show("允许 codexlink 通过这条 USB 连接访问 " + account +
                (screenOnly ? " 的 Windows 远程桌面？" : " 的 SSH 会话？"),
                "codexlink · 电脑控制", MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes)
                return;
            if (!admin)
            {
                var elevated = new ProcessStartInfo(Application.ExecutablePath, "--account " + account) { Verb = "runas", UseShellExecute = true };
                Process.Start(elevated);
                return;
            }
            if (screenOnly)
            {
                string screen = ConfigureScreen(true);
                ShowPairingInfo(account, ReadScreenFingerprint(), screen);
                return;
            }

            var publicKey = File.ReadAllText(Path.Combine(Media, "PAIR.PUB")).Trim();
            if (!Regex.IsMatch(publicKey, @"\Assh-ed25519 [A-Za-z0-9+/=]+ codexlink-computer\z"))
                throw new InvalidOperationException("配对公钥无效。");
            var root = FindOpenSsh();
            bool newInstallation = root == null;
            if (newInstallation)
            {
                if (build < 17763)
                    throw new InvalidOperationException("此电脑缺少 OpenSSH Server。请安装适用于此 Windows 版本的 OpenSSH Server 后再打开本程序。");
                Run(Path.Combine(SystemPath, @"WindowsPowerShell\v1.0\powershell.exe"),
                    "-NoProfile -NonInteractive -Command \"$ErrorActionPreference='Stop'; Add-WindowsCapability -Online -Name OpenSSH.Server~~~~0.0.1.0 | Out-Null\"", false);
                root = FindOpenSsh();
                if (root == null) throw new InvalidOperationException("Windows 未能提供 OpenSSH Server。");
                Run(Path.Combine(SystemPath, "netsh.exe"),
                    "advfirewall firewall set rule name=OpenSSH-Server-In-TCP new enable=no", true);
            }
            var fingerprint = SetupSsh(root, account.ToLowerInvariant(), publicKey);
            ShowPairingInfo(account, fingerprint, ConfigureScreen(false));
        }
        catch (Exception error) { MessageBox.Show(error.Message, "codexlink · 配置失败", MessageBoxButtons.OK, MessageBoxIcon.Error); }
    }

    static int WindowsBuild()
    {
        int build;
        Int32.TryParse(Convert.ToString(Microsoft.Win32.Registry.GetValue(
            @"HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows NT\CurrentVersion", "CurrentBuildNumber", "")), out build);
        return build;
    }

    static void ShowPairingInfo(string account, string fingerprint, string instructions)
    {
        using (var form = new Form { Text = "codexlink · 配对确认", Width = 620, Height = 210, StartPosition = FormStartPosition.CenterScreen })
        {
            form.Controls.Add(new Label { Text = "请整行复制下面的配对信息，粘贴到 codexlink 管理页并确认。\r\n" + instructions,
                Left = 14, Top = 16, Width = 570, Height = 48 });
            form.Controls.Add(new TextBox { Text = account + " " + fingerprint, ReadOnly = true, Left = 14, Top = 70, Width = 570 });
            form.Controls.Add(new Button { Text = "关闭", DialogResult = DialogResult.OK, Left = 505, Top = 107, Width = 80 });
            form.ShowDialog();
        }
    }

    static byte[] ReadPacket(Stream stream, int length)
    {
        var result = new byte[length];
        for (int offset = 0; offset < result.Length;)
        {
            int received = stream.Read(result, offset, result.Length - offset);
            if (received == 0) throw new EndOfStreamException("远程桌面服务未完成连接。");
            offset += received;
        }
        return result;
    }

    static string ReadScreenFingerprint()
    {
        Exception failure = null;
        for (int attempt = 0; attempt < 4; attempt++)
        {
            try
            {
                using (var client = new TcpClient())
                {
                    client.ReceiveTimeout = 2500;
                    client.SendTimeout = 2500;
                    client.Connect(IPAddress.Loopback, 3389);
                    var stream = client.GetStream();
                    byte[] request = {3, 0, 0, 19, 14, 224, 0, 0, 0, 0, 0, 1, 0, 8, 0, 3, 0, 0, 0};
                    stream.Write(request, 0, request.Length);
                    var header = ReadPacket(stream, 4);
                    int length = (header[2] << 8) | header[3];
                    if (header[0] != 3 || length != 19) throw new IOException("远程桌面未提供加密连接。");
                    var answer = ReadPacket(stream, length - 4);
                    if (answer[1] != 0xD0 || answer[7] != 2 || BitConverter.ToUInt16(answer, 9) != 8 ||
                        (BitConverter.ToUInt32(answer, 11) != 1 && BitConverter.ToUInt32(answer, 11) != 2))
                        throw new IOException("远程桌面未提供加密连接。");
                    // The certificate is read from this computer's own loopback service for enrollment.
                    using (var tls = new SslStream(stream, false, (sender, certificate, chain, errors) => certificate != null))
                    using (var hash = SHA256.Create())
                    {
                        tls.AuthenticateAsClient("localhost", null, SslProtocols.Tls12, false);
                        return "SHA256:" + Convert.ToBase64String(hash.ComputeHash(tls.RemoteCertificate.GetRawCertData())).TrimEnd('=');
                    }
                }
            }
            catch (Exception error)
            {
                if (!(error is IOException || error is SocketException || error is AuthenticationException)) throw;
                failure = error;
                Thread.Sleep(700);
            }
        }
        throw new InvalidOperationException("未能取得远程桌面证书。请确认 Windows 7 SP1 已启用远程桌面和 TLS 1.2。", failure);
    }

    static string FindOpenSsh()
    {
        foreach (var directory in new[] {
            Path.Combine(SystemPath, "OpenSSH"),
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFiles), "OpenSSH"),
            Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.ProgramFilesX86), "OpenSSH")
        })
            if (File.Exists(Path.Combine(directory, "sshd.exe"))) return directory;
        return null;
    }

    static string SetupSsh(string root, string account, string publicKey)
    {
        if (!Regex.IsMatch(account, @"\A[a-z0-9_][a-z0-9_.-]{0,63}\z"))
            throw new InvalidOperationException("请输入受支持的本地账户名称。");
        var configDir = Path.Combine(Data, "ssh");
        Directory.CreateDirectory(configDir);
        using (var service = new ServiceController("sshd"))
            if (service.Status != ServiceControllerStatus.Running)
            {
                service.Start();
                service.WaitForStatus(ServiceControllerStatus.Running, TimeSpan.FromSeconds(15));
            }
        string sshd = Path.Combine(root, "sshd.exe"), keygen = Path.Combine(root, "ssh-keygen.exe");
        string config = Path.Combine(configDir, "sshd_config");
        string key = Path.Combine(configDir, "codexlink_" + account + "_keys");
        string file = key.Replace('\\', '/');
        string old = File.Exists(config) ? File.ReadAllText(config) : "";
        string marker = "# codexlink " + account;
        string header = marker + " begin", footer = marker + " end";
        string additions = header + "\r\nMatch User " + account + " Address " + Gateway +
            "\r\n    AuthorizedKeysFile \"" + file + "\"\r\n    AllowTcpForwarding no\r\n    AllowAgentForwarding no\r\n" + footer + "\r\n";
        string clean = Regex.Replace(old, "(?ms)^" + Regex.Escape(header) + "\\r?\\n.*?^" + Regex.Escape(footer) + "\\r?\\n?", "");
        var match = Regex.Match(clean, @"(?im)^\s*Match\s+");
        int index = match.Success ? match.Index : clean.Length;
        string priorKey = File.Exists(key) ? File.ReadAllText(key) : null;
        File.WriteAllText(key, "from=\"" + Gateway + "\",no-agent-forwarding,no-port-forwarding,no-X11-forwarding " + publicKey + "\r\n", Encoding.ASCII);
        try
        {
            Run(Path.Combine(SystemPath, "icacls.exe"), Quote(key) + " /inheritance:r /grant:r *S-1-5-18:F *S-1-5-32-544:F", false);
            File.WriteAllText(config, clean.Substring(0, index).TrimEnd() + "\r\n" + additions + clean.Substring(index), new UTF8Encoding(false));
            using (var service = new ServiceController("sshd"))
            {
                Run(sshd, "-t -f " + Quote(config), false);
                service.Stop();
                service.WaitForStatus(ServiceControllerStatus.Stopped, TimeSpan.FromSeconds(15));
                service.Start();
                service.WaitForStatus(ServiceControllerStatus.Running, TimeSpan.FromSeconds(15));
            }
            AddFirewall("codexlink SSH", 22);
        }
        catch
        {
            if (old.Length == 0) File.Delete(config); else File.WriteAllText(config, old, new UTF8Encoding(false));
            if (priorKey == null) File.Delete(key); else File.WriteAllText(key, priorKey, Encoding.ASCII);
            using (var service = new ServiceController("sshd"))
                if (service.Status == ServiceControllerStatus.Stopped) service.Start();
            throw;
        }
        string pub = Path.Combine(configDir, "ssh_host_ed25519_key.pub");
        var fingerprint = Regex.Match(Run(keygen, "-lf " + Quote(pub), false), @"SHA256:[A-Za-z0-9+/]{43}");
        if (!fingerprint.Success) throw new InvalidOperationException("未能读取 SSH 指纹。");
        return fingerprint.Value;
    }

    static string ConfigureScreen(bool required)
    {
        string edition = (string)Microsoft.Win32.Registry.GetValue(
            @"HKEY_LOCAL_MACHINE\SOFTWARE\Microsoft\Windows NT\CurrentVersion", "EditionID", "");
        if (!Regex.IsMatch(edition ?? "", @"^(Professional|Enterprise|Education|Ultimate)", RegexOptions.IgnoreCase))
        {
            if (required) throw new InvalidOperationException("此 Windows 版本不能作为远程桌面主机。Win7 需要专业版、企业版或旗舰版。");
            return "当前 Windows 版本不支持作为远程桌面主机。SSH 已配置。";
        }
        if (!required && MessageBox.Show("是否同时启用 Windows 远程桌面，并允许 codexlink 通过 USB 访问？",
            "codexlink · 屏幕访问", MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes)
            return "SSH 已配置。屏幕访问未开启。";
        var policy = Microsoft.Win32.Registry.GetValue(
            @"HKEY_LOCAL_MACHINE\SOFTWARE\Policies\Microsoft\Windows NT\Terminal Services", "fDenyTSConnections", null);
        if (policy is int && (int)policy != 0)
        {
            if (required) throw new InvalidOperationException("系统策略限制屏幕访问。");
            return "系统策略限制屏幕访问。SSH 已配置。";
        }
        try
        {
            AddFirewall("codexlink Remote Desktop", 3389);
            Microsoft.Win32.Registry.SetValue(@"HKEY_LOCAL_MACHINE\SYSTEM\CurrentControlSet\Control\Terminal Server",
                "fDenyTSConnections", 0, Microsoft.Win32.RegistryValueKind.DWord);
            if (required)
                using (var service = new ServiceController("TermService"))
                    if (service.Status != ServiceControllerStatus.Running)
                    {
                        service.Start();
                        service.WaitForStatus(ServiceControllerStatus.Running, TimeSpan.FromSeconds(15));
                    }
            return "远程桌面已开启，连接时仍需登录 Windows 账户。";
        }
        catch (Exception error)
        {
            if (required) throw;
            return "SSH 已配置。屏幕访问设置失败：" + error.Message;
        }
    }

    static void AddFirewall(string name, int port)
    {
        string netsh = Path.Combine(SystemPath, "netsh.exe");
        Run(netsh, "advfirewall firewall delete rule name=" + Quote(name), true);
        Run(netsh, "advfirewall firewall add rule name=" + Quote(name) + " dir=in action=allow protocol=TCP localport="
            + port + " remoteip=" + Gateway, false);
    }

    static string Quote(string value) { return "\"" + value + "\""; }

    static string Run(string path, string arguments, bool allowFailure)
    {
        var info = new ProcessStartInfo(path, arguments) { CreateNoWindow = true, UseShellExecute = false, RedirectStandardOutput = true };
        using (var process = Process.Start(info))
        {
            string output = process.StandardOutput.ReadToEnd();
            process.WaitForExit();
            if (!allowFailure && process.ExitCode != 0)
                throw new InvalidOperationException(Path.GetFileName(path) + " 返回错误 " + process.ExitCode + "。");
            return output;
        }
    }
}
