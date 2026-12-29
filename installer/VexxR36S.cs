// VexxR36SBuilder.exe: the player picks their disc image and the "ports"
// folder of the handheld's card, this builds the port and puts it there.
//
//   VexxR36SBuilder.exe
//   VexxR36SBuilder.exe /silent /iso=FILE /dir=PORTSFOLDER
//
// Built with VexxSetup.cs (build_installer.py --r36s). It installs nothing on
// the PC; the work happens in a folder in %TEMP% that is removed afterwards.
using System;
using System.Drawing;
using System.IO;
using System.Threading;
using System.Windows.Forms;

static class R36S
{
    public const string Title = "Vexx for R36S";
    const long TempNeeded = 2L << 30;       // tools, translated code, objects
    const long CardNeeded = 3L << 30;       // the game's files and the program

    public static int Run(string iso, string dir, bool silent)
    {
        if (!silent) { Application.Run(new R36SForm(iso, dir)); return 0; }
        try
        {
            if (iso == null || dir == null) throw new SetupError("/silent needs /iso= and /dir=");
            Make(new Installer(iso, dir, false, false, delegate { }), iso, dir);
            return 0;
        }
        catch (Exception e) { Program.Log("FAILED: " + e); return 1; }
    }

    /// The "ports" folder of a card that is in this PC, or nothing.
    public static string FindPorts()
    {
        string found = "";
        foreach (DriveInfo d in DriveInfo.GetDrives())
        {
            try
            {
                if (!d.IsReady || d.DriveType != DriveType.Removable) continue;
                foreach (string sub in new string[] { "ports", "roms\\ports" })
                {
                    string p = Path.Combine(d.RootDirectory.FullName, sub);
                    if (!Directory.Exists(p)) continue;
                    if (Directory.Exists(Path.Combine(p, "PortMaster"))) return p;
                    if (found == "") found = p;
                }
            }
            catch (IOException) { }
            catch (UnauthorizedAccessException) { }
        }
        return found;
    }

    static void CheckSpace(string dir, long needed, string what)
    {
        try
        {
            if (new DriveInfo(Path.GetPathRoot(dir)).AvailableFreeSpace < needed)
                throw new SetupError("There is not enough free space on " + Path.GetPathRoot(dir)
                    + " " + what + " needs " + (needed >> 30) + " GB.");
        }
        catch (ArgumentException) { }       // a network folder: no drive to ask
    }

    public static void Make(Installer job, string iso, string dir)
    {
        File.WriteAllText(Program.LogPath, "");
        if (!File.Exists(iso)) throw new SetupError("The disc image was not found:\n" + iso);
        string isoFull = Path.GetFullPath(iso);
        string ports = Path.GetFullPath(dir.Trim().Trim('"'));
        string game = Path.Combine(ports, "vexx");
        string temp = Path.GetTempPath();
        CheckSpace(temp, TempNeeded, "Building");
        if (!File.Exists(Path.Combine(game, "Vexx\\default.xbe"))) CheckSpace(ports, CardNeeded, "The game");
        Program.Log("iso " + isoFull + "\r\nports " + ports);

        try { Directory.CreateDirectory(game); }
        catch (UnauthorizedAccessException)
        {
            throw new SetupError("Windows does not allow writing to this folder:\n" + ports + "\n\nChoose another folder.");
        }
        string work = Path.Combine(temp, "VexxR36S-" + Guid.NewGuid().ToString("N").Substring(0, 8));
        try
        {
            Directory.CreateDirectory(work);
            job.Dir = ports;
            job.Flags = "--r36s ";
            job.Build(isoFull, UnpackInto(job, work));
            Program.Log("done");
        }
        finally
        {
            Program.DeleteTree(work);
            foreach (string part in new string[] { "Vexx\\copy.part", "vexx.aarch64.part" })
                try { File.Delete(Path.Combine(game, part)); }
                catch (IOException) { }
                catch (UnauthorizedAccessException) { }
                catch (ArgumentException) { }
        }
    }

    static string UnpackInto(Installer job, string work)
    {
        job.Say(0, "Unpacking the tools");
        Program.UnpackPayload(work, delegate { return job.Cancel; });
        return work;
    }
}

class R36SForm : Form
{
    readonly TextBox iso = new TextBox(), dir = new TextBox();
    readonly Button isoBtn = new Button(), dirBtn = new Button(), go = new Button(), quit = new Button();
    readonly ProgressBar bar = new ProgressBar();
    readonly Label status = new Label();
    Installer running;
    bool done, closeAfter;
    readonly float dpi;

    public R36SForm(string isoArg, string dirArg)
    {
        SuspendLayout();
        AutoScaleMode = AutoScaleMode.None;
        using (Graphics g = Graphics.FromHwnd(IntPtr.Zero)) dpi = g.DpiX / 96f;
        Font = new Font("Segoe UI", 9f);
        Text = R36S.Title;
        ClientSize = new Size(Px(560), Px(388));
        FormBorderStyle = FormBorderStyle.FixedSingle;
        MaximizeBox = false;
        StartPosition = FormStartPosition.CenterScreen;
        BackColor = SystemColors.Window;
        AllowDrop = true;

        Label head = Add(new Label(), 24, 18, 512, 32);
        head.Text = "Put Vexx on your R36S";
        head.Font = new Font("Segoe UI Semibold", 15f);
        Label intro = Add(new Label(), 24, 54, 512, 54);
        intro.Text = "Put the handheld's SD card in this PC, choose your Vexx disc image (.iso), "
                   + "and press Build. The game is built on this PC and copied to the card. "
                   + "Nothing is installed on the PC.";

        Add(new Label(), 24, 118, 512, 18).Text = "&Disc image";
        Add(iso, 24, 138, 412, 25); Button(isoBtn, "Browse...", 444, 137, 92);
        Add(new Label(), 24, 174, 512, 18).Text = "The card's &ports folder";
        Add(dir, 24, 194, 412, 25); Button(dirBtn, "Change...", 444, 193, 92);

        Add(bar, 24, 236, 512, 16).Maximum = 1000;
        Add(status, 24, 258, 512, 70);
        bar.Visible = false;
        Button(go, "Build", 336, 342, 96);
        Button(quit, "Cancel", 440, 342, 96);
        AcceptButton = go;

        iso.Text = isoArg ?? "";
        dir.Text = dirArg ?? R36S.FindPorts();
        EventHandler changed = delegate { go.Enabled = iso.Text.Trim() != "" && dir.Text.Trim() != ""; };
        iso.TextChanged += changed;
        dir.TextChanged += changed;
        changed(null, null);
        if (dir.Text == "") status.Text = "No card with a \"ports\" folder was found. Choose the folder with Change...";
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
                d.Description = "Choose the \"ports\" folder on the handheld's SD card";
                if (dir.Text != "") d.SelectedPath = dir.Text;
                if (d.ShowDialog(this) == DialogResult.OK) dir.Text = d.SelectedPath;
            }
        };
        DragEnter += delegate(object s, DragEventArgs e)
        {
            if (running == null && !done && e.Data.GetDataPresent(DataFormats.FileDrop)) e.Effect = DragDropEffects.Copy;
        };
        DragDrop += delegate(object s, DragEventArgs e) { iso.Text = ((string[])e.Data.GetData(DataFormats.FileDrop))[0]; };
        go.Click += delegate { Start(); };
        quit.Click += delegate { Close(); };
        FormClosing += delegate(object s, FormClosingEventArgs e)
        {
            if (running == null) return;
            e.Cancel = true;
            if (running.Cancel) return;
            if (e.CloseReason == CloseReason.UserClosing && MessageBox.Show(this, "Stop building?", Text,
                    MessageBoxButtons.YesNo, MessageBoxIcon.Question) != DialogResult.Yes) return;
            if (running == null) { e.Cancel = false; return; }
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

    void Inputs(bool on)
    {
        foreach (Control c in new Control[] { iso, dir, isoBtn, dirBtn, go }) c.Enabled = on;
    }

    void Start()
    {
        Inputs(false);
        bar.Visible = true;
        bar.Value = 0;
        status.Text = "Starting";
        string from = iso.Text.Trim().Trim('"'), to = dir.Text;
        Installer job = null;
        job = new Installer(from, to, false, false, delegate(double pct, string text)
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
            try { R36S.Make(job, from, to); } catch (Exception e) { error = e; Program.Log(e.ToString()); }
            BeginInvoke((Action)delegate { Finish(error); });
        });
        t.Start();
    }

    void Finish(Exception error)
    {
        running = null;
        if (error == null)
        {
            done = true;
            bar.Value = 1000;
            status.Text = "Done. Eject the card safely, put it back in the handheld and start Vexx "
                        + "from the Ports menu. (If it is not listed, restart the handheld.) "
                        + "Hold Select+Start for a second to quit.";
            quit.Text = "Close";
            quit.Enabled = true;
            quit.Focus();
            if (closeAfter) Close();
            return;
        }
        if (closeAfter) { Close(); return; }
        bar.Visible = false;
        status.Text = "";
        Inputs(true);
        quit.Enabled = true;
        if (error is Cancelled) return;
        MessageBox.Show(this, error is SetupError ? error.Message : error.Message + "\n\nDetails are in\n" + Program.LogPath,
                        Text, MessageBoxButtons.OK, MessageBoxIcon.Warning);
    }
}
