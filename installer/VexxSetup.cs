// VexxSetup.exe: the player picks their disc image, this builds the game from it.
//
// The file is this program with a zip (the payload, see build_installer.py)
// after it, then 16 bytes: the zip's length and a marker. Without the zip the
// same program is the uninstaller. Everything is per user; no administrator.
//
//   VexxSetup.exe                                     the window
//   VexxSetup.exe /silent /iso=FILE /dir=FOLDER [/noshortcuts]
//   Uninstall.exe [/silent]
//
// With /define:R36S and VexxR36S.cs it is VexxR36SBuilder.exe instead, which
// uses the unpacking and the running of recompile.py from here.
//
// Compiled by the C# 5 compiler that is part of Windows, so no newer syntax.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.Drawing;
using System.IO;
using System.IO.Compression;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Text;
using System.Threading;
using System.Windows.Forms;
using Microsoft.Win32;

#if R36S
[assembly: AssemblyTitle("Vexx Recompiled R36S Builder")]
#else
[assembly: AssemblyTitle("Vexx Recompiled Setup")]
#endif
[assembly: AssemblyProduct("Vexx Recompiled")]
[assembly: AssemblyVersion("1.0.0.0")]

class SetupError : Exception { public SetupError(string m) : base(m) { } }
class Cancelled : Exception { }

static class Program
{
    public const string Product = "Vexx Recompiled";
    public const string Manifest = "installed_files.txt";
    const string ManifestHead = "Vexx Recompiled: files to remove when uninstalling";
    const string RegKey = @"Software\Microsoft\Windows\CurrentVersion\Uninstall\VexxRecompiled";
    const string Marker = "VEXXPAY1";
    const long SpaceNeeded = 4L << 30;
    public static readonly string Self = Assembly.GetExecutingAssembly().Location;
#if R36S
    public static readonly string LogPath = Path.Combine(Path.GetTempPath(), "VexxR36SBuilder.log");
#else
    public static readonly string LogPath = Path.Combine(Path.GetTempPath(), "VexxSetup.log");
#endif

    [STAThread]
    static int Main(string[] args)
    {
        string iso = null, dir = null;
        bool silent = false, uninstall = false, shortcuts = true;
        foreach (string a in args)
        {
            string l = a.ToLowerInvariant();
            if (l == "/silent") silent = true;
            else if (l == "/uninstall") uninstall = true;
            else if (l == "/noshortcuts") shortcuts = false;
            else if (l.StartsWith("/iso=")) iso = a.Substring(5);
            else if (l.StartsWith("/dir=")) dir = a.Substring(5);
        }
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
#if R36S
        return R36S.Run(iso, dir, silent);
#else

        if (uninstall || PayloadLength() == 0) return Uninstall(dir, silent);
        if (!silent) { Application.Run(new SetupForm(iso, dir)); return 0; }
        try
        {
            if (iso == null || dir == null) throw new SetupError("/silent needs /iso= and /dir=");
            new Installer(iso, dir, shortcuts, shortcuts, delegate { }).Run();
            return 0;
        }
        catch (Exception e) { Log("FAILED: " + e); return 1; }
#endif
    }

    public static void Log(string line)
    {
        try { File.AppendAllText(LogPath, line + "\r\n", new UTF8Encoding(false)); } catch (IOException) { }
    }

    // ---- payload ----

    static long PayloadLength()
    {
        using (FileStream f = new FileStream(Self, FileMode.Open, FileAccess.Read, FileShare.Read))
        {
            if (f.Length < 16) return 0;
            f.Seek(-16, SeekOrigin.End);
            byte[] b = new BinaryReader(f).ReadBytes(16);
            if (Encoding.ASCII.GetString(b, 8, 8) != Marker) return 0;
            long n = BitConverter.ToInt64(b, 0);
            return n > 0 && n < f.Length - 16 ? n : 0;
        }
    }

    static void CopyRange(string from, long offset, long length, string to, Func<bool> cancelled)
    {
        using (FileStream i = new FileStream(from, FileMode.Open, FileAccess.Read, FileShare.Read))
        using (FileStream o = new FileStream(to, FileMode.Create, FileAccess.Write))
        {
            i.Seek(offset, SeekOrigin.Begin);
            byte[] buf = new byte[1 << 20];
            while (length > 0)
            {
                if (cancelled()) throw new Cancelled();
                int n = i.Read(buf, 0, (int)Math.Min(buf.Length, length));
                if (n <= 0) throw new SetupError("The setup file is damaged. Download it again.");
                o.Write(buf, 0, n);
                length -= n;
            }
        }
    }

    public static void UnpackPayload(string work, Func<bool> cancelled)
    {
        long n = PayloadLength();
        string zip = Path.Combine(work, "payload.zip");
        CopyRange(Self, new FileInfo(Self).Length - 16 - n, n, zip, cancelled);
        using (ZipArchive z = ZipFile.OpenRead(zip))
            foreach (ZipArchiveEntry e in z.Entries)
            {
                if (cancelled()) throw new Cancelled();
                string p = Path.Combine(work, e.FullName.Replace('/', '\\'));
                Directory.CreateDirectory(Path.GetDirectoryName(p));
                e.ExtractToFile(p, true);
            }
        File.Delete(zip);
    }

    /// The uninstaller is this program without its payload.
    public static void WriteUninstaller(string path)
    {
        CopyRange(Self, 0, new FileInfo(Self).Length - 16 - PayloadLength(), path, delegate { return false; });
    }

    // ---- folders ----

    public static string DefaultDir()
    {
        return RegisteredDir() ?? Path.Combine(Environment.GetFolderPath(
            Environment.SpecialFolder.LocalApplicationData), "Programs", Product);
    }

    static string RegisteredDir()
    {
        using (RegistryKey k = Registry.CurrentUser.OpenSubKey(RegKey))
        {
            string d = k == null ? null : k.GetValue("InstallLocation") as string;
            return d != null && IsOurs(d) ? d : null;
        }
    }

    public static bool IsOurs(string dir)
    {
        string m = Path.Combine(dir, Manifest);
        if (!File.Exists(m)) return false;
        using (StreamReader r = new StreamReader(m)) return r.ReadLine() == ManifestHead;
    }

    /// A folder that already holds something else gets a folder of our own inside it.
    public static string ResolveDir(string dir)
    {
        dir = Path.GetFullPath(dir.Trim().Trim('"'));
        if (Directory.Exists(dir) && !IsOurs(dir) && Directory.GetFileSystemEntries(dir).Length > 0)
        {
            dir = Path.Combine(dir, Product);
            if (Directory.Exists(dir) && !IsOurs(dir) && Directory.GetFileSystemEntries(dir).Length > 0)
                throw new SetupError("This folder already has other files in it:\n" + dir + "\n\nChoose another folder.");
        }
        return dir;
    }

    public static void CheckSpace(string dir)
    {
        try
        {
            long free = new DriveInfo(Path.GetPathRoot(dir)).AvailableFreeSpace;
            if (free < SpaceNeeded)
                throw new SetupError("There is not enough free space on " + Path.GetPathRoot(dir)
                    + " Setup needs 4 GB; the installed game takes about 1.7 to 2.5 GB.");
        }
        catch (ArgumentException) { }      // a network folder: no drive to ask
    }

    public static void WriteManifest(string dir, IEnumerable<string> files)
    {
        List<string> lines = new List<string>();
        lines.Add(ManifestHead);
        lines.AddRange(files);
        File.WriteAllLines(Path.Combine(dir, Manifest), lines.ToArray(), new UTF8Encoding(false));
    }

    /// Delete listed files, then the folders that leaves empty. Nothing else.
    public static void RemoveFiles(string dir, IEnumerable<string> files)
    {
        string root = Path.GetFullPath(dir).TrimEnd('\\') + "\\";
        List<string> dirs = new List<string>();
        foreach (string rel in files)
        {
            if (rel.Trim() == "") continue;
            string p = Path.GetFullPath(Path.Combine(root, rel));
            if (!p.StartsWith(root, StringComparison.OrdinalIgnoreCase)) continue;
            try { if (File.Exists(p)) { File.SetAttributes(p, FileAttributes.Normal); File.Delete(p); } }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
            for (string d = Path.GetDirectoryName(p); d.Length >= root.Length - 1; d = Path.GetDirectoryName(d))
                if (!dirs.Contains(d)) dirs.Add(d);
        }
        dirs.Sort(delegate(string a, string b) { return b.Length - a.Length; });
        foreach (string d in dirs)
            try { if (Directory.Exists(d) && Directory.GetFileSystemEntries(d).Length == 0) Directory.Delete(d); }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
    }

    public static void DeleteTree(string dir)
    {
        for (int i = 0; i < 20 && Directory.Exists(dir); i++)
            try { Directory.Delete(dir, true); }
            catch (IOException) { Thread.Sleep(250); }
            catch (UnauthorizedAccessException) { Thread.Sleep(250); }
    }

    // ---- shortcuts and the Apps list ----

    static string StartLink { get { return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.Programs), Product + ".lnk"); } }
    static string DesktopLink { get { return Path.Combine(Environment.GetFolderPath(Environment.SpecialFolder.DesktopDirectory), Product + ".lnk"); } }

    static object ComCall(object o, string name, BindingFlags f, params object[] a)
    {
        return o.GetType().InvokeMember(name, f, null, o, a);
    }

    static object OpenLink(string link)
    {
        object shell = Activator.CreateInstance(Type.GetTypeFromProgID("WScript.Shell"));
        return ComCall(shell, "CreateShortcut", BindingFlags.InvokeMethod, link);
    }

    static void MakeLink(string link, string dir)
    {
        object s = OpenLink(link);
        ComCall(s, "TargetPath", BindingFlags.SetProperty, Path.Combine(dir, "Vexx.exe"));
        ComCall(s, "WorkingDirectory", BindingFlags.SetProperty, dir);
        ComCall(s, "Save", BindingFlags.InvokeMethod);
    }

    static void DropLink(string link, string dir)
    {
        try
        {
            if (!File.Exists(link)) return;
            string t = ComCall(OpenLink(link), "TargetPath", BindingFlags.GetProperty) as string;
            if (string.Equals(t, Path.Combine(dir, "Vexx.exe"), StringComparison.OrdinalIgnoreCase)) File.Delete(link);
        }
        catch (Exception e) { Log("shortcut " + link + ": " + e.Message); }
    }

    public static void Register(string dir, bool startMenu, bool desktop)
    {
        // The game works without these, so a failure here does not undo it.
        try { if (startMenu) MakeLink(StartLink, dir); if (desktop) MakeLink(DesktopLink, dir); }
        catch (Exception e) { Log("shortcuts: " + e); }
        long size = 0;
        foreach (string f in Directory.GetFiles(dir, "*", SearchOption.AllDirectories)) size += new FileInfo(f).Length;
        using (RegistryKey k = Registry.CurrentUser.CreateSubKey(RegKey))
        {
            string un = "\"" + Path.Combine(dir, "Uninstall.exe") + "\"";
            k.SetValue("DisplayName", Product);
            k.SetValue("DisplayIcon", Path.Combine(dir, "Vexx.exe"));
            k.SetValue("InstallLocation", dir);
            k.SetValue("UninstallString", un);
            k.SetValue("QuietUninstallString", un + " /silent");
            k.SetValue("EstimatedSize", (int)(size >> 10), RegistryValueKind.DWord);
            k.SetValue("NoModify", 1, RegistryValueKind.DWord);
            k.SetValue("NoRepair", 1, RegistryValueKind.DWord);
        }
    }

    // ---- uninstall ----

    static int Uninstall(string dir, bool silent)
    {
        if (dir == null)
        {
            // Started from the game folder: a program cannot delete itself, so
            // a copy in the temp folder does the work.
            dir = Path.GetDirectoryName(Self);
            if (!IsOurs(dir)) return Fail("This is not a " + Product + " folder:\n" + dir, silent);
            if (!silent && MessageBox.Show("Remove " + Product + " from this PC?\n\nYour saved games are kept.",
                    Product, MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return 1;
            string tmp = Path.Combine(Path.GetTempPath(), "VexxUninstall-" + Guid.NewGuid().ToString("N") + ".exe");
            File.Copy(Self, tmp);
            ProcessStartInfo si = new ProcessStartInfo(tmp, "/uninstall " + (silent ? "/silent " : "") + "\"/dir=" + dir + "\"");
            si.UseShellExecute = false;
            si.WorkingDirectory = Path.GetTempPath();
            Process.Start(si);
            return 0;
        }
        dir = Path.GetFullPath(dir);
        if (!IsOurs(dir)) return Fail("This is not a " + Product + " folder:\n" + dir, silent);
        string exe = Path.Combine(dir, "Vexx.exe");
        while (Locked(exe))
        {
            if (silent) return 1;
            if (MessageBox.Show("Vexx is running. Close it, then choose Retry.", Product,
                    MessageBoxButtons.RetryCancel, MessageBoxIcon.Warning) != DialogResult.Retry) return 1;
        }
        for (int i = 0; i < 40 && Locked(Path.Combine(dir, "Uninstall.exe")); i++) Thread.Sleep(250);

        List<string> files = new List<string>(File.ReadAllLines(Path.Combine(dir, Manifest)));
        files.RemoveAt(0);
        // What the game writes beside itself. Saves are elsewhere and stay.
        files.AddRange(new string[] { "vexx_settings.ini", "vexx_shaders.bin", "vexx_log.txt", "vexx_log_previous.txt", "vexx_bug_report.txt", "xbox_kernel.log", Manifest });
        RemoveFiles(dir, files);
        DropLink(StartLink, dir);
        DropLink(DesktopLink, dir);
        string reg = null;
        using (RegistryKey k = Registry.CurrentUser.OpenSubKey(RegKey)) if (k != null) reg = k.GetValue("InstallLocation") as string;
        if (string.Equals(reg, dir, StringComparison.OrdinalIgnoreCase)) Registry.CurrentUser.DeleteSubKeyTree(RegKey, false);

        if (!silent)
            MessageBox.Show(Product + " was removed." + (Directory.Exists(dir) ? "\n\nFiles that setup did not install are still in\n" + dir : ""),
                Product, MessageBoxButtons.OK, MessageBoxIcon.Information);
        if (Path.GetFileName(Self).StartsWith("VexxUninstall-"))
        {
            ProcessStartInfo del = new ProcessStartInfo("cmd.exe", "/c ping -n 3 127.0.0.1 >nul & del \"" + Self + "\"");
            del.UseShellExecute = false; del.CreateNoWindow = true;
            Process.Start(del);
        }
        return 0;
    }

    static int Fail(string msg, bool silent)
    {
        if (!silent) MessageBox.Show(msg, Product, MessageBoxButtons.OK, MessageBoxIcon.Error);
        return 1;
    }

    public static bool Locked(string file)
    {
        if (!File.Exists(file)) return false;
        try { using (new FileStream(file, FileMode.Open, FileAccess.ReadWrite, FileShare.None)) return false; }
        catch (IOException) { return true; }
        catch (UnauthorizedAccessException) { return true; }
    }
}

/// Ends every process in it when closed, so a cancelled or killed setup leaves no compilers behind.
sealed class Job : IDisposable
{
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode)] static extern IntPtr CreateJobObject(IntPtr a, string n);
    [DllImport("kernel32.dll")] static extern bool SetInformationJobObject(IntPtr j, int c, IntPtr p, uint n);
    [DllImport("kernel32.dll")] static extern bool AssignProcessToJobObject(IntPtr j, IntPtr p);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr h);
    IntPtr h = CreateJobObject(IntPtr.Zero, null);
    public Job()
    {
        // JOBOBJECT_EXTENDED_LIMIT_INFORMATION, 144 bytes on x64; LimitFlags at 16.
        IntPtr p = Marshal.AllocHGlobal(144);
        for (int i = 0; i < 144; i++) Marshal.WriteByte(p, i, 0);
        Marshal.WriteInt32(p, 16, 0x2000);      // KILL_ON_JOB_CLOSE
        SetInformationJobObject(h, 9, p, 144);
        Marshal.FreeHGlobal(p);
    }
    public void Add(Process p) { AssignProcessToJobObject(h, p.Handle); }
    public void Dispose() { if (h != IntPtr.Zero) { CloseHandle(h); h = IntPtr.Zero; } }
}

class Installer
{
    readonly string iso, wanted;
    readonly bool startMenu, desktop;
    readonly Action<double, string> report;
    public volatile bool Cancel;
    public string Dir;
    public string Flags = "";       // for recompile.py

    public Installer(string iso, string dir, bool startMenu, bool desktop, Action<double, string> report)
    {
        this.iso = iso; wanted = dir; this.startMenu = startMenu; this.desktop = desktop; this.report = report;
    }

    public void Say(double pct, string text) { report(pct, text); }

    public void Run()
    {
        File.WriteAllText(Program.LogPath, "");
        if (!File.Exists(iso)) throw new SetupError("The disc image was not found:\n" + iso);
        string isoFull = Path.GetFullPath(iso);
        Dir = Program.ResolveDir(wanted);
        Program.CheckSpace(Dir);
        Program.Log("iso " + isoFull + "\r\ndir " + Dir);
        bool update = Program.IsOurs(Dir), existed = Directory.Exists(Dir);
        if (Program.Locked(Path.Combine(Dir, "Vexx.exe")))
            throw new SetupError("Vexx is running. Close it, then try again.");

        string work = Path.Combine(Dir, "_setup");
        bool ok = false;
        try
        {
            try
            {
                Directory.CreateDirectory(Dir);
                Program.DeleteTree(work);       // left by a setup that was cut off
                Directory.CreateDirectory(work);
            }
            catch (UnauthorizedAccessException)
            {
                throw new SetupError("Windows does not allow writing to this folder:\n" + Dir + "\n\nChoose another folder.");
            }
            report(0, "Unpacking the tools");
            Program.UnpackPayload(work, delegate { return Cancel; });
            Build(isoFull, work);

            List<string> files = new List<string>();
            foreach (string f in File.ReadAllLines(Path.Combine(work, "game_files.txt"))) if (f != "") files.Add("Vexx\\" + f);
            files.AddRange(new string[] { "Vexx.exe", "Vexx.pdb", "Uninstall.exe" });
            string lic = Path.Combine(work, "licenses");
            Directory.CreateDirectory(Path.Combine(Dir, "licenses"));
            foreach (string f in Directory.GetFiles(lic))
            {
                File.Copy(f, Path.Combine(Dir, "licenses", Path.GetFileName(f)), true);
                files.Add("licenses\\" + Path.GetFileName(f));
            }
            Program.WriteUninstaller(Path.Combine(Dir, "Uninstall.exe"));
            Program.WriteManifest(Dir, files);
            ok = true;
        }
        finally
        {
            // A first install that did not finish leaves nothing. An update
            // that did not finish leaves the game that was there.
            if (!ok && !update)
            {
                List<string> undo = new List<string>(new string[] { "Vexx.exe", "Vexx.pdb", "Uninstall.exe" });
                string list = Path.Combine(work, "game_files.txt");
                if (File.Exists(list)) foreach (string f in File.ReadAllLines(list)) undo.Add("Vexx\\" + f);
                if (Directory.Exists(Path.Combine(Dir, "licenses")))
                    foreach (string f in Directory.GetFiles(Path.Combine(Dir, "licenses"))) undo.Add("licenses\\" + Path.GetFileName(f));
                Program.RemoveFiles(Dir, undo);
            }
            Program.DeleteTree(work);
            if (!ok && !existed && Directory.Exists(Dir) && Directory.GetFileSystemEntries(Dir).Length == 0) Directory.Delete(Dir);
        }
        Program.Register(Dir, startMenu, desktop);
        Program.Log("installed");
    }

    public void Build(string isoFull, string work)
    {
        string problem = null;
        using (Job job = new Job())
        using (Process p = new Process())
        {
            p.StartInfo.FileName = Path.Combine(work, "python", "python.exe");
            // A drive's root keeps its backslash, doubled for the closing quote.
            string to = Dir.TrimEnd('\\');
            if (to.EndsWith(":")) to += "\\\\";
            p.StartInfo.Arguments = "-X utf8 recompile.py " + Flags + "\"" + isoFull + "\" \"" + to + "\"";
            p.StartInfo.WorkingDirectory = work;
            p.StartInfo.UseShellExecute = false;
            p.StartInfo.CreateNoWindow = true;
            p.StartInfo.RedirectStandardOutput = p.StartInfo.RedirectStandardError = true;
            p.StartInfo.StandardOutputEncoding = p.StartInfo.StandardErrorEncoding = Encoding.UTF8;
            object gate = new object();
            DataReceivedEventHandler line = delegate(object s, DataReceivedEventArgs e)
            {
                if (e.Data == null) return;
                lock (gate)
                {
                    if (e.Data.StartsWith("@@P "))
                    {
                        string[] w = e.Data.Split(new char[] { ' ' }, 3);
                        double pct;
                        if (w.Length == 3 && double.TryParse(w[1], System.Globalization.NumberStyles.Float,
                                System.Globalization.CultureInfo.InvariantCulture, out pct)) report(pct, w[2]);
                        return;
                    }
                    if (e.Data.StartsWith("@@E ")) problem = e.Data.Substring(4).Replace("\\n", "\n");
                    Program.Log(e.Data);
                }
            };
            p.OutputDataReceived += line;
            p.ErrorDataReceived += line;
            p.Start();
            job.Add(p);
            // The PC stays usable while the compilers run; children inherit this.
            try { p.PriorityClass = ProcessPriorityClass.BelowNormal; } catch (InvalidOperationException) { }
            p.BeginOutputReadLine();
            p.BeginErrorReadLine();
            while (!p.WaitForExit(200)) if (Cancel) { job.Dispose(); p.WaitForExit(5000); throw new Cancelled(); }
            p.WaitForExit();                    // the rest of the output
            if (p.ExitCode != 0)
                throw new SetupError(problem ?? "Building the game failed. Details are in\n" + Program.LogPath);
        }
    }
}

class SetupForm : Form
{
    readonly TextBox iso = new TextBox(), dir = new TextBox();
    readonly Button isoBtn = new Button(), dirBtn = new Button(), go = new Button(), quit = new Button();
    readonly CheckBox menu = new CheckBox(), desk = new CheckBox();
    readonly ProgressBar bar = new ProgressBar();
    readonly Label status = new Label();
    Installer running;
    string installed;
    bool closeAfter;
    readonly float dpi;

    public SetupForm(string isoArg, string dirArg)
    {
        SuspendLayout();
        // Scaled here, once: WinForms scaled the labels twice at 200 %.
        AutoScaleMode = AutoScaleMode.None;
        using (Graphics g = Graphics.FromHwnd(IntPtr.Zero)) dpi = g.DpiX / 96f;
        Font = new Font("Segoe UI", 9f);
        Text = Program.Product + " Setup";
        ClientSize = new Size(Px(560), Px(372));
        FormBorderStyle = FormBorderStyle.FixedSingle;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        BackColor = SystemColors.Window;
        AllowDrop = true;

        Label head = Add(new Label(), 24, 18, 512, 32);
        head.Text = "Install Vexx";
        head.Font = new Font("Segoe UI Semibold", 15f);
        Label intro = Add(new Label(), 24, 54, 512, 38);
        intro.Text = "Setup builds the PC version of the game from your own Xbox disc image (.iso). "
                   + "It takes a few minutes, and nothing else needs to be installed.";

        Add(new Label(), 24, 104, 512, 18).Text = "&Disc image";
        Add(iso, 24, 124, 412, 25); Button(isoBtn, "Browse...", 444, 123, 92);
        Add(new Label(), 24, 160, 512, 18).Text = "&Install to";
        Add(dir, 24, 180, 412, 25); Button(dirBtn, "Change...", 444, 179, 92);
        Add(menu, 24, 218, 240, 22).Text = "Add to the &Start menu";
        Add(desk, 270, 218, 260, 22).Text = "Add a shortcut to the des&ktop";
        menu.Checked = desk.Checked = true;

        Add(bar, 24, 256, 512, 16).Maximum = 1000;
        Add(status, 24, 278, 512, 36);
        bar.Visible = false;
        Button(go, "Install", 336, 326, 96);
        Button(quit, "Cancel", 440, 326, 96);
        AcceptButton = go;

        iso.Text = isoArg ?? "";
        dir.Text = dirArg ?? Program.DefaultDir();
        iso.TextChanged += delegate { go.Enabled = iso.Text.Trim() != ""; };
        go.Enabled = iso.Text != "";
        isoBtn.Click += delegate
        {
            using (OpenFileDialog d = new OpenFileDialog())
            {
                d.Title = "Choose your Vexx disc image";
                d.Filter = "Disc images (*.iso;*.xiso)|*.iso;*.xiso|All files|*.*";
                if (d.ShowDialog(this) == DialogResult.OK) iso.Text = d.FileName;
            }
        };
        dirBtn.Click += delegate
        {
            using (FolderBrowserDialog d = new FolderBrowserDialog())
            {
                d.Description = "Choose where to install the game";
                if (d.ShowDialog(this) == DialogResult.OK)
                    try { dir.Text = Program.ResolveDir(d.SelectedPath); }
                    catch (SetupError x) { Say(x.Message); }
            }
        };
        DragEnter += delegate(object s, DragEventArgs e)
        {
            if (running == null && installed == null && e.Data.GetDataPresent(DataFormats.FileDrop)) e.Effect = DragDropEffects.Copy;
        };
        DragDrop += delegate(object s, DragEventArgs e) { iso.Text = ((string[])e.Data.GetData(DataFormats.FileDrop))[0]; };
        go.Click += delegate { if (installed != null) Play(); else Start(); };
        quit.Click += delegate { Close(); };
        FormClosing += delegate(object s, FormClosingEventArgs e)
        {
            if (running == null) return;
            e.Cancel = true;
            if (running.Cancel) return;
            if (e.CloseReason == CloseReason.UserClosing && MessageBox.Show(this, "Stop installing?", Text,
                    MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;
            if (running == null) { e.Cancel = false; return; }      // finished while the question was open
            closeAfter = true;
            running.Cancel = true;
            quit.Enabled = false;
            status.Text = "Stopping and cleaning up";
        };
        ResumeLayout(false);
        PerformLayout();
    }

    int Px(int v) { return (int)Math.Round(v * dpi); }
    T Add<T>(T c, int x, int y, int w, int h) where T : Control { c.SetBounds(Px(x), Px(y), Px(w), Px(h)); Controls.Add(c); return c; }
    void Button(Button b, string t, int x, int y, int w) { Add(b, x, y, w, 27); b.Text = t; b.UseVisualStyleBackColor = true; }
    void Say(string m) { MessageBox.Show(this, m, Text, MessageBoxButtons.OK, MessageBoxIcon.Warning); }

    void Inputs(bool on)
    {
        foreach (Control c in new Control[] { iso, dir, isoBtn, dirBtn, menu, desk, go }) c.Enabled = on;
    }

    void Start()
    {
        Inputs(false);
        bar.Visible = true;
        bar.Value = 0;
        status.Text = "Starting";
        Installer job = null;
        job = new Installer(iso.Text.Trim().Trim('"'), dir.Text, menu.Checked, desk.Checked, delegate(double pct, string text)
        {
            BeginInvoke((Action)delegate
            {
                if (running != job || job.Cancel) return;
                bar.Value = Math.Max(0, Math.Min(1000, (int)(pct * 10)));
                status.Text = text;
            });
        });
        running = job;
        Thread t = new Thread(delegate()
        {
            Exception error = null;
            try { job.Run(); } catch (Exception e) { error = e; Program.Log(e.ToString()); }
            BeginInvoke((Action)delegate { Finish(job, error); });
        });
        t.Start();
    }

    void Finish(Installer job, Exception error)
    {
        running = null;
        if (error == null)
        {
            installed = job.Dir;
            bar.Value = 1000;
            status.Text = "Vexx is installed; the disc image is no longer needed. In the game, F10 "
                        + "(or both controller sticks clicked together) opens the settings.";
            go.Text = "Play";
            go.Enabled = true;
            quit.Text = "Close";
            quit.Enabled = true;
            go.Focus();
            if (closeAfter) Close();
            return;
        }
        if (closeAfter) { Close(); return; }
        bar.Visible = false;
        status.Text = "";
        Inputs(true);
        quit.Enabled = true;
        if (error is Cancelled) return;
        Say(error is SetupError ? error.Message : error.Message + "\n\nDetails are in\n" + Program.LogPath);
    }

    void Play()
    {
        try
        {
            ProcessStartInfo si = new ProcessStartInfo(Path.Combine(installed, "Vexx.exe"));
            si.WorkingDirectory = installed;
            Process.Start(si);
            Close();
        }
        catch (Exception e) { Say(e.Message); }
    }
}
