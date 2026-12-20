// SPDX-License-Identifier: GPL-3.0-or-later
// Copyright (c) 2026 tvjay
//
// WebKeyer API Tester: a small Windows GUI for trying the WebKeyer HTTP API.
// Build with build.bat (uses the C# compiler that ships with Windows, no SDK needed).
using System;
using System.Collections;
using System.Collections.Generic;
using System.Drawing;
using System.Drawing.Drawing2D;
using System.Drawing.Imaging;
using System.IO;
using System.Net;
using System.Text;
using System.Threading;
using System.Web.Script.Serialization;
using System.Windows.Forms;

class Result
{
    public int Status;
    public byte[] Data = new byte[0];
    public string Error;
    public WebHeaderCollection Headers;
    public string Text { get { return Encoding.UTF8.GetString(Data); } }
    public bool Ok { get { return Error == null && Status >= 200 && Status < 300; } }
}

class MainForm : Form
{
    // ---- connection ----
    TextBox tbUrl, tbKey;
    NumericUpDown nudChannel;
    ComboBox cbLayer;      // a layer number or a layer name; may be one that does not exist yet
    Label lblTarget;       // what Load will do with that layer
    Label lblResult;       // outcome of the last request
    TextBox tbAlias;
    Label lblStatus;
    // ---- layers ----
    ListView lvLayers;
    PictureBox pbPreview;
    CheckBox cbAuto, cbPreview;
    // ---- controls ----
    ComboBox cbGraphic;
    CheckBox cbSkip, cbAll, cbLoop;
    NumericUpDown nudStep, nudVolume;
    ComboBox cbCustom, cbSoundIn, cbSoundOut;
    TextBox tbPayload;
    Button btnCustom;
    Panel pnlFields;
    TableLayoutPanel tblFields;
    // ---- raw + log ----
    ComboBox cbMethod;
    TextBox tbPath, tbBody, tbLog;

    readonly JavaScriptSerializer js = new JavaScriptSerializer { MaxJsonLength = int.MaxValue };
    readonly System.Windows.Forms.Timer timer = new System.Windows.Forms.Timer { Interval = 1000 };
    readonly List<Dictionary<string, object>> graphics = new List<Dictionary<string, object>>();
    readonly Dictionary<string, Control> fieldCtl = new Dictionary<string, Control>();
    readonly Dictionary<string, string> fieldType = new Dictionary<string, string>();
    readonly Dictionary<string, Label> fieldLabel = new Dictionary<string, Label>();
    readonly HashSet<string> dirty = new HashSet<string>();
    readonly ToolTip tips = new ToolTip();   // of the fields; cleared when another graphic is shown
    readonly ToolTip help = new ToolTip();   // of the buttons; these stay
    Font boldFont;         // labels of changed fields
    bool filling, polling, pollAgain, previewing, loading;
    string lastPollError = "";
    string iniPath;

    [STAThread]
    static void Main()
    {
        ServicePointManager.Expect100Continue = false;      // the server does not answer it; every POST would wait
        ServicePointManager.DefaultConnectionLimit = 8;     // polling must not hold up a button press
        Application.EnableVisualStyles();
        Application.SetCompatibleTextRenderingDefault(false);
        Application.Run(new MainForm());
    }

    public MainForm()
    {
        Text = "WebKeyer API Tester";
        Width = 1250;
        Height = Math.Min(930, Screen.PrimaryScreen.WorkingArea.Height);
        MinimumSize = new Size(1000, 680);
        Font = new Font("Segoe UI", 9f);
        boldFont = new Font(Font, FontStyle.Bold);
        iniPath = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "WebKeyerTester.ini");
        Theme.Form(this, Theme.Bg);
        BuildUi();
        Theme.Apply(this);
        LoadIni();
        FormClosing += delegate { SaveIni(); };
        timer.Tick += delegate { Poll(); };
        Shown += delegate { Connect(); };
    }

    // ================= UI =================

    static Button Btn(string text, int w, EventHandler click)
    {
        Button b = new DarkButton { Text = text, Width = w, Height = 28, Margin = new Padding(0, 0, 6, 6) };
        b.Click += click;
        return b;
    }

    // A button with an explanation that shows when the mouse rests on it.
    Button Btn(string text, int w, string tip, EventHandler click)
    {
        Button b = Btn(text, w, click);
        help.SetToolTip(b, tip);
        return b;
    }

    static Button Danger(Button b) { ((DarkButton)b).Fore = Theme.Bad; return b; }

    static Label Lbl(string text)
    {
        return new Label { Text = text, AutoSize = true, Padding = new Padding(0, 4, 0, 0) };   // in line with the text in a box
    }

    static ComboBox Drop(int w) { return new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList, Width = w }; }

    // Controls side by side, centered on one line.
    static FlowLayoutPanel Line(params Control[] controls)
    {
        FlowLayoutPanel p = new FlowLayoutPanel { AutoSize = true, WrapContents = false, Margin = new Padding(0, 0, 0, 6) };
        foreach (Control c in controls)
        {
            c.Anchor = AnchorStyles.Left;   // neither top nor bottom: centered
            c.Margin = new Padding(0, 0, 6, 0);
            p.Controls.Add(c);
        }
        return p;
    }

    // A table with a column of labels on the left; AddRow fills it from top to bottom.
    static TableLayoutPanel LabelTable(int labelWidth)
    {
        TableLayoutPanel t = new TableLayoutPanel { Dock = DockStyle.Top, AutoSize = true, ColumnCount = 2 };
        t.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, labelWidth));
        t.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        return t;
    }

    static void AddRow(TableLayoutPanel t, string label, Control c)
    {
        int r = t.RowStyles.Count;
        t.RowStyles.Add(new RowStyle(SizeType.AutoSize));
        t.RowCount = r + 1;
        Label l = Lbl(label);
        l.Anchor = AnchorStyles.Left;
        l.Margin = new Padding(0, 0, 0, 6);
        t.Controls.Add(l, 0, r);
        t.Controls.Add(c, 1, r);
    }

    // One line across the window: widths above 0 are pixels, below 0 shares of the space that is left.
    static TableLayoutPanel Bar(int[] widths, params Control[] controls)
    {
        TableLayoutPanel t = new TableLayoutPanel { Dock = DockStyle.Top, Height = 34, ColumnCount = widths.Length, RowCount = 1 };
        t.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
        for (int i = 0; i < widths.Length; i++)
        {
            t.ColumnStyles.Add(widths[i] < 0 ? new ColumnStyle(SizeType.Percent, -widths[i]) : new ColumnStyle(SizeType.Absolute, widths[i]));
            controls[i].Anchor = controls[i] is Label ? AnchorStyles.Left : AnchorStyles.Left | AnchorStyles.Right;
            controls[i].Margin = new Padding(0, 0, 6, 0);
            t.Controls.Add(controls[i], i, 0);
        }
        return t;
    }

    void BuildUi()
    {
        // Docking works from the last control added to the first, so the one that fills the rest goes in first.
        // Like the web page: panels on a darker page, 12 px apart.
        Panel body = new Panel { Dock = DockStyle.Fill, Padding = new Padding(12) };
        body.Controls.Add(BuildControls());
        body.Controls.Add(new Splitter { Dock = DockStyle.Left, Width = 12, MinSize = 300, MinExtra = 560, BackColor = Theme.Bg });
        body.Controls.Add(BuildLayerList());
        body.Controls.Add(new Splitter { Dock = DockStyle.Bottom, Height = 12, MinSize = 100, MinExtra = 330, BackColor = Theme.Bg });
        body.Controls.Add(BuildLog());
        Controls.Add(body);
        lblStatus = new Label { Text = "not connected", Dock = DockStyle.Bottom, Height = 26, AutoEllipsis = true, Padding = new Padding(14, 5, 8, 0), BackColor = Theme.Panel };
        Controls.Add(lblStatus);
        Controls.Add(BuildConnection());
    }

    Control BuildConnection()
    {
        tbUrl = new TextBox { Text = "http://localhost:8400" };
        tbKey = new TextBox { UseSystemPasswordChar = true };
        nudChannel = new NumericUpDown { Minimum = 1, Maximum = 16, Value = 1 };
        nudChannel.ValueChanged += delegate { Poll(); };
        TableLayoutPanel t = Bar(new int[] { 100, 46, -100, 86, 62, 200, 58, 56, 116, 84 },
            new Label { Text = "WebKeyer", AutoSize = true, Font = Theme.H1 },
            Lbl("Server"), tbUrl, Btn("Connect", 80, delegate { Connect(); }),
            Lbl("API key"), tbKey, Lbl("Channel"), nudChannel,
            Btn("Keyer settings...", 110, delegate { using (KeyerForm f = new KeyerForm(this)) f.ShowDialog(this); Poll(); }),
            Btn("Library...", 78, delegate { using (LibraryForm f = new LibraryForm(this)) f.ShowDialog(this); }));
        t.Dock = DockStyle.Fill;
        TopBar top = new TopBar { Dock = DockStyle.Top, Height = 54, Padding = new Padding(14, 10, 8, 6) };
        top.Controls.Add(t);
        return top;
    }

    Control BuildLayerList()
    {
        Panel left = new PanelBox { Dock = DockStyle.Left, Width = 420, Padding = new Padding(12) };

        lvLayers = new DarkList { Dock = DockStyle.Fill, View = View.Details, FullRowSelect = true, HideSelection = false, MultiSelect = false };
        lvLayers.Columns.Add("Layer", 45);
        lvLayers.Columns.Add("Name", 75);
        lvLayers.Columns.Add("Graphic", 130);
        lvLayers.Columns.Add("State", 60);
        lvLayers.Columns.Add("Fields", 90);
        lvLayers.SelectedIndexChanged += delegate { if (!filling) OnLayerSelected(); };
        lvLayers.Click += delegate { OnLayerSelected(); };   // clicking the selected row reads its fields again
        left.Controls.Add(lvLayers);

        cbAuto = new DarkCheck { Text = "Auto-refresh (1 s)", AutoSize = true, Checked = true };
        cbAuto.CheckedChanged += delegate { timer.Enabled = cbAuto.Checked; };
        cbPreview = new DarkCheck { Text = "Live preview", AutoSize = true, Checked = true };
        FlowLayoutPanel opts = Line(cbAuto, cbPreview);
        opts.Dock = DockStyle.Bottom;
        opts.Padding = new Padding(0, 5, 0, 3);
        left.Controls.Add(opts);

        pbPreview = new PictureBox { Dock = DockStyle.Bottom, Height = 230, SizeMode = PictureBoxSizeMode.Zoom, BackColor = Color.Black };
        left.Controls.Add(pbPreview);
        left.Controls.Add(new Label { Text = "Layers on this channel", Dock = DockStyle.Top, Font = Theme.H2, Height = 28 });

        // The preview is 16:9 as wide as the panel, but never takes more than half the height from the list.
        left.Resize += delegate
        {
            int w = left.ClientSize.Width - left.Padding.Horizontal;
            pbPreview.Height = Math.Max(60, Math.Min(w * 9 / 16, left.ClientSize.Height / 2));
        };
        // The last column takes the width the others leave.
        lvLayers.ClientSizeChanged += delegate
        {
            int rest = lvLayers.ClientSize.Width;
            for (int i = 0; i < 4; i++) rest -= lvLayers.Columns[i].Width;
            if (rest >= 60 && lvLayers.Columns[4].Width != rest) lvLayers.Columns[4].Width = rest;
        };
        return left;
    }

    Control BuildControls()
    {
        const int W = 88;   // the action buttons line up in columns
        Panel right = new PanelBox { Dock = DockStyle.Fill, Padding = new Padding(12) };
        right.Controls.Add(BuildTabs());

        TableLayoutPanel t = LabelTable(62);

        cbLayer = new ComboBox { DropDownStyle = ComboBoxStyle.DropDown, Width = 110, Text = "1" };
        cbLayer.DropDown += delegate { FillLayerBox(); };
        cbLayer.SelectionChangeCommitted += delegate { BeginInvoke((MethodInvoker)delegate { MarkTarget(); OnLayerSelected(); }); };
        cbLayer.TextChanged += delegate { MarkTarget(); };
        tbAlias = new TextBox { Width = 110 };
        AddRow(t, "Layer", Line(cbLayer, Btn("New layer", 80, "Picks a free layer in front of the others", delegate { DoNewLayer(); }),
            Lbl("   Name"), tbAlias, Btn("Set name", 75, "Names this layer; an empty name removes it", delegate { DoSetName(); })));

        cbGraphic = new ComboBox { DropDownStyle = ComboBoxStyle.DropDownList, DropDownWidth = 480 };
        cbGraphic.SelectedIndexChanged += delegate { if (!filling) { BuildFields(null); MarkTarget(); } };
        TableLayoutPanel gfx = Bar(new int[] { -100, 86 }, cbGraphic, Btn("Reload list", 80, delegate { LoadGraphics(); }));
        gfx.Height = 28;
        gfx.Margin = new Padding(0, 0, 0, 2);
        AddRow(t, "Graphic", gfx);

        lblTarget = new Label { Dock = DockStyle.Top, Height = 22, AutoEllipsis = true, ForeColor = Theme.Muted, Margin = new Padding(0, 0, 0, 2) };
        AddRow(t, "", lblTarget);

        Button take = Btn("Take", W, "Load and bring on air", delegate { DoLoad(true); });
        take.Font = boldFont;
        ((DarkButton)take).Fill = Theme.Red; ((DarkButton)take).Border = Theme.Red; ((DarkButton)take).Fore = Color.White;
        AddRow(t, "Air", Line(
            Btn("Load", W, "Cue the graphic; nothing goes on air yet", delegate { DoLoad(false); }),
            take,
            Btn("On air", W, "Bring the loaded graphic on air", delegate { DoOn(); }),
            Btn("Update", W, "Send the fields to the loaded graphic", delegate { DoUpdate(); }),
            Btn("Off air", W, "Animate out; the graphic stays loaded", delegate { DoSimple("off"); })));

        nudStep = new NumericUpDown { Minimum = 0, Maximum = 999, Width = 50 };
        AddRow(t, "Playback", Line(
            Btn("Next step", W, "Play again: go to the next step", delegate { DoSimple("play"); }),
            Btn("Stop", W, "Stop the graphic", delegate { DoSimple("stop"); }),
            Lbl("   Step"), nudStep, Btn("Go to", 60, "Go straight to this step", delegate { DoGoto(); })));

        AddRow(t, "Manage", Line(
            Btn("Forward", W, "Move the layer one place to the front", delegate { DoMove(1); }),
            Btn("Back", W, "Move the layer one place to the back", delegate { DoMove(-1); }),
            Lbl("  "),
            Danger(Btn("Clear layer", W, "Remove the graphic from this layer", delegate { DoSimple("clear"); })),
            Danger(Btn("Clear channel", W + 10, "Remove the graphics from ALL layers on this channel", delegate { DoClearChannel(); }))));

        cbSkip = new DarkCheck { Text = "Skip animation", AutoSize = true };
        cbAll = new DarkCheck { Text = "Send all fields, not only changed ones", AutoSize = true };
        AddRow(t, "Options", Line(cbSkip, cbAll));

        lblResult = new Label { Dock = DockStyle.Top, Height = 22, AutoEllipsis = true, Margin = new Padding(0) };
        AddRow(t, "Result", lblResult);
        right.Controls.Add(t);
        right.Controls.Add(new Label { Text = "Layer controls", Dock = DockStyle.Top, Font = Theme.H2, Height = 28 });
        return right;
    }

    TabControl BuildTabs()
    {
        TabControl tabs = new DarkTabs { Dock = DockStyle.Fill };
        TabPage fields = new TabPage("Fields") { UseVisualStyleBackColor = true };
        TabPage sound = new TabPage("Sound") { UseVisualStyleBackColor = true, Padding = new Padding(8), AutoScroll = true };
        TabPage custom = new TabPage("Custom action") { UseVisualStyleBackColor = true, Padding = new Padding(8), AutoScroll = true };
        tabs.TabPages.AddRange(new TabPage[] { fields, sound, custom });

        pnlFields = new Panel { Dock = DockStyle.Fill, AutoScroll = true };
        tblFields = new TableLayoutPanel { AutoSize = true, ColumnCount = 2, Dock = DockStyle.Top, Padding = new Padding(4) };
        tblFields.ColumnStyles.Add(new ColumnStyle(SizeType.AutoSize));
        tblFields.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
        pnlFields.Controls.Add(tblFields);
        fields.Controls.Add(pnlFields);

        cbSoundIn = Drop(160);
        cbSoundOut = Drop(160);
        foreach (ComboBox cb in new ComboBox[] { cbSoundIn, cbSoundOut })
        {
            cb.Items.Add(NoSound);
            cb.SelectedIndex = 0;
            // Load sends the sound, so the tab shows that one is set while another tab is in front.
            cb.SelectedIndexChanged += delegate { sound.Text = CollectSound().Count > 0 ? "Sound (set)" : "Sound"; };
        }
        nudVolume = new NumericUpDown { Minimum = 0, Maximum = 100, Value = 100, Width = 55 };
        cbLoop = new DarkCheck { Text = "Loop", AutoSize = true };
        TableLayoutPanel s = LabelTable(70);
        AddRow(s, "Sound in", Line(cbSoundIn, Lbl("   Sound out"), cbSoundOut));
        AddRow(s, "Volume %", Line(nudVolume, Lbl("  "), cbLoop));
        AddRow(s, "", new Label { Text = "Sent with Load and Take.", AutoSize = true, ForeColor = Theme.Muted, Margin = new Padding(0) });
        sound.Controls.Add(s);

        cbCustom = Drop(260);
        cbCustom.DropDownWidth = 300;
        cbCustom.SelectedIndexChanged += delegate { FillPayload(); };
        btnCustom = Btn("Run", 70, delegate { DoCustom(); });
        tbPayload = new TextBox { Dock = DockStyle.Top, Font = new Font("Consolas", 9f), Margin = new Padding(0, 0, 6, 6) };
        TableLayoutPanel c = LabelTable(70);
        AddRow(c, "Action", Line(cbCustom, btnCustom));
        AddRow(c, "Payload", tbPayload);
        custom.Controls.Add(c);
        return tabs;
    }

    Control BuildLog()
    {
        Panel bottom = new PanelBox { Dock = DockStyle.Bottom, Height = 210, Padding = new Padding(12) };
        tbLog = new TextBox { Dock = DockStyle.Fill, Multiline = true, ReadOnly = true, ScrollBars = ScrollBars.Both, WordWrap = false, Font = new Font("Consolas", 9f) };
        bottom.Controls.Add(tbLog);

        cbMethod = Drop(75);
        cbMethod.Items.AddRange(new object[] { "GET", "POST", "PUT", "DELETE" });
        cbMethod.SelectedIndex = 0;
        tbPath = new TextBox { Text = "api/health" };
        tbPath.KeyDown += delegate (object s, KeyEventArgs e) { if (e.KeyCode == Keys.Enter) { SendRaw(); e.SuppressKeyPress = true; } };
        tbBody = new TextBox { Font = new Font("Consolas", 9f) };
        bottom.Controls.Add(Bar(new int[] { 78, 82, -45, 40, -55, 76, 106, 80 },
            Lbl("Raw request"), cbMethod, tbPath, Lbl("Body"), tbBody,
            Btn("Send", 70, delegate { SendRaw(); }),
            Btn("Copy as curl", 100, "Copies the last request, for the Windows Command Prompt or a Linux/Mac shell (not PowerShell). The API key is left out.", delegate { CopyCurl(); }),
            Btn("Clear log", 80, delegate { tbLog.Clear(); })));
        return bottom;
    }

    // ================= settings =================

    void LoadIni()
    {
        try
        {
            if (!File.Exists(iniPath)) return;
            foreach (string line in File.ReadAllLines(iniPath))
            {
                int i = line.IndexOf('=');
                if (i < 0) continue;
                string k = line.Substring(0, i), v = line.Substring(i + 1);
                if (k == "url") tbUrl.Text = v;
                else if (k == "apikey") tbKey.Text = v;
                else if (k == "channel") { int n; if (int.TryParse(v, out n) && n >= 1 && n <= 16) nudChannel.Value = n; }
            }
        }
        catch { }
    }

    void SaveIni()
    {
        try { File.WriteAllLines(iniPath, new string[] { "url=" + tbUrl.Text, "apikey=" + tbKey.Text, "channel=" + nudChannel.Value }); }
        catch { }
    }

    // ================= HTTP =================

    string BaseUrl()
    {
        string u = tbUrl.Text.Trim().TrimEnd('/');
        if (u.Length > 0 && !u.Contains("://")) u = "http://" + u;
        return u;
    }

    Result Request(string method, string url, byte[] b, string type, string key)
    {
        Result r = new Result();
        try
        {
            HttpWebRequest rq = (HttpWebRequest)WebRequest.Create(url);
            rq.Method = method;
            rq.Timeout = 25000 + (b == null ? 0 : b.Length / 100);   // big uploads get longer: 10 s per MB
            rq.Proxy = null;
            if (!string.IsNullOrEmpty(key))
                rq.Headers["Authorization"] = "Bearer " + key;
            if (method != "GET" && method != "DELETE" || b != null && b.Length > 0)
            {
                if (b == null) b = new byte[0];
                rq.ContentType = type;
                rq.ContentLength = b.Length;
                using (Stream s = rq.GetRequestStream()) s.Write(b, 0, b.Length);
            }
            using (HttpWebResponse rs = (HttpWebResponse)rq.GetResponse()) Fill(r, rs);
        }
        catch (WebException ex)
        {
            if (ex.Response != null) using (HttpWebResponse rs = (HttpWebResponse)ex.Response) Fill(r, rs);
            else r.Error = ex.Message;
        }
        catch (Exception ex) { r.Error = ex.Message; }
        return r;
    }

    static void Fill(Result r, HttpWebResponse rs)
    {
        r.Status = (int)rs.StatusCode;
        r.Headers = rs.Headers;
        using (MemoryStream ms = new MemoryStream())
        {
            rs.GetResponseStream().CopyTo(ms);
            r.Data = ms.ToArray();
        }
    }

    // Runs a request on a worker thread and hands the result back on the UI thread.
    void Call(string method, string path, string body, bool quiet, Action<Result> done)
    {
        CallData(method, path, body == null ? null : Encoding.UTF8.GetBytes(body), "application/json", null, quiet, done);
    }

    // file: where the data of an upload came from; its content is not logged.
    void CallData(string method, string path, byte[] data, string type, string file, bool quiet, Action<Result> done)
    {
        string url = BaseUrl() + "/" + path.TrimStart('/');
        string key = tbKey.Text.Trim();
        if (!quiet)
        {
            string body = file != null || data == null ? "" : Encoding.UTF8.GetString(data);
            lastCurl = Curl(method, url, body, file, key);
            Log(method + " " + url + (file != null ? "\n<" + file + ", " + data.Length + " bytes>" : body == "" ? "" : "\n" + Pretty(body)));
        }
        ThreadPool.QueueUserWorkItem(delegate
        {
            Result r = Request(method, url, data, type, key);
            if (IsDisposed || !IsHandleCreated) return;
            try
            {
                BeginInvoke((MethodInvoker)delegate
                {
                    if (!quiet) LogResult(r, null);
                    else
                    {
                        // Polling repeats every second: the same failure is logged once.
                        string err = r.Ok ? "" : method + " " + path + " " + r.Status + r.Error;
                        if (err != "" && err != lastPollError) LogResult(r, method + " " + path);
                        if (err != "") lastPollError = err;
                        else if (path.EndsWith("/layers")) lastPollError = "";
                    }
                    SetStatus(r);
                    if (!quiet) ShowResult(method + " " + path, r);
                    if (done != null) done(r);
                });
            }
            catch (InvalidOperationException) { }
        });
    }

    void SetStatus(Result r)
    {
        if (r.Error != null) { lblStatus.Text = "no connection: " + r.Error; lblStatus.ForeColor = Theme.Bad; }
        else { lblStatus.Text = "connected"; lblStatus.ForeColor = Theme.Green; }
    }

    static string ErrorText(Result r)
    {
        if (r.Error != null) return r.Error;
        string msg = "";
        try { msg = Str(Get(Obj(new JavaScriptSerializer().DeserializeObject(r.Text)), "error")); } catch { }
        return r.Status + (msg == "" ? "" : "  " + msg);
    }

    void ShowResult(string what, Result r)
    {
        lblResult.Text = (r.Ok ? "OK   " : "FAILED   ") + what + (r.Ok ? "" : "   " + ErrorText(r));
        lblResult.ForeColor = r.Ok ? Theme.Green : Theme.Bad;
    }

    // ================= log =================

    const int MaxLog = 400000;   // characters; the oldest half goes when it gets longer

    void Log(string text)
    {
        if (tbLog.TextLength > MaxLog)
        {
            string old = tbLog.Text;
            int cut = old.IndexOf('\n', old.Length / 2);
            tbLog.Text = cut < 0 ? "" : old.Substring(cut + 1);
        }
        tbLog.AppendText(DateTime.Now.ToString("HH:mm:ss") + "  " + text.Replace("\r", "").Replace("\n", "\r\n") + "\r\n");
    }

    void LogResult(Result r, string title)
    {
        string head = r.Error != null ? "ERROR " + r.Error : "-> " + r.Status;
        string body = r.Error != null ? "" : "\n" + Pretty(r.Text);
        Log((title != null ? title + "  " : "") + head + body + "\n");
    }

    static string Pretty(string s)
    {
        if (string.IsNullOrEmpty(s)) return s;
        string t = s.TrimStart();
        if (!(t.StartsWith("{") || t.StartsWith("["))) return s;
        StringBuilder sb = new StringBuilder();
        int ind = 0;
        bool inStr = false;
        for (int i = 0; i < s.Length; i++)
        {
            char c = s[i];
            if (inStr)
            {
                sb.Append(c);
                if (c == '\\' && i + 1 < s.Length) sb.Append(s[++i]);
                else if (c == '"') inStr = false;
                continue;
            }
            switch (c)
            {
                case '"': inStr = true; sb.Append(c); break;
                case '{':
                case '[':
                    {
                        int j = i + 1;
                        while (j < s.Length && char.IsWhiteSpace(s[j])) j++;
                        if (j < s.Length && (s[j] == '}' || s[j] == ']')) { sb.Append(c).Append(s[j]); i = j; break; }
                        ind++;
                        sb.Append(c).Append('\n').Append(' ', ind * 2);
                        break;
                    }
                case '}':
                case ']':
                    ind = Math.Max(0, ind - 1);
                    sb.Append('\n').Append(' ', ind * 2).Append(c);
                    break;
                case ',': sb.Append(c).Append('\n').Append(' ', ind * 2); break;
                case ':': sb.Append(": "); break;
                default: if (!char.IsWhiteSpace(c)) sb.Append(c); break;
            }
        }
        return sb.ToString();
    }

    // ================= JSON helpers =================

    static Dictionary<string, object> Obj(object o) { return o as Dictionary<string, object>; }

    static List<object> Arr(object o)
    {
        List<object> l = new List<object>();
        IEnumerable e = o as IEnumerable;
        if (e == null || o is string) return l;
        foreach (object x in e) l.Add(x);
        return l;
    }

    static string Str(object o) { return o == null ? "" : Convert.ToString(o, System.Globalization.CultureInfo.InvariantCulture); }

    static object Get(Dictionary<string, object> d, string k)
    {
        object v;
        return d != null && d.TryGetValue(k, out v) ? v : null;
    }

    // ================= connect / poll =================

    string ChanPath(string rest) { return "api/channels/" + (int)nudChannel.Value + (rest.Length > 0 ? "/" + rest : ""); }

    void Connect()
    {
        SaveIni();
        Call("GET", "api/health", null, false, delegate (Result r)
        {
            if (r.Ok) { LoadGraphics(); LoadSounds(); Poll(); timer.Enabled = cbAuto.Checked; }
        });
    }

    void LoadGraphics()
    {
        Call("GET", "api/graphics", null, true, delegate (Result r)
        {
            if (!r.Ok) return;
            string keep = SelectedGraphicId();   // before the list changes
            graphics.Clear();
            foreach (object o in Arr(js.DeserializeObject(r.Text))) { Dictionary<string, object> g = Obj(o); if (g != null) graphics.Add(g); }
            filling = true;
            cbGraphic.Items.Clear();
            foreach (Dictionary<string, object> g in graphics) cbGraphic.Items.Add(Str(Get(g, "name")) + "   [" + Str(Get(g, "id")) + "]");
            int idx = graphics.FindIndex(delegate (Dictionary<string, object> g) { return Str(Get(g, "id")) == keep; });
            cbGraphic.SelectedIndex = idx >= 0 ? idx : (graphics.Count > 0 ? 0 : -1);
            filling = false;
            if (idx >= 0)
            {
                // same graphic as before: keep what was typed
                Dictionary<string, object> typed = CollectData(true);
                List<string> changed = new List<string>(dirty);
                BuildFields(typed);
                foreach (string n in changed) if (fieldCtl.ContainsKey(n)) MarkDirty(n);
            }
            else BuildFields(null);
            MarkTarget();
            Log("graphics: " + graphics.Count + " in the library");
        });
    }

    string SelectedGraphicId()
    {
        int i = cbGraphic.SelectedIndex;
        return i >= 0 && i < graphics.Count ? Str(Get(graphics[i], "id")) : "";
    }

    void Poll()
    {
        if (string.IsNullOrEmpty(BaseUrl())) return;
        if (polling) { pollAgain = true; return; }   // the answer on its way may be from before the last action
        polling = true;
        string path = ChanPath("layers"), server = BaseUrl();
        Call("GET", path, null, true, delegate (Result r)
        {
            polling = false;
            bool again = pollAgain || path != ChanPath("layers") || server != BaseUrl();
            pollAgain = false;
            if (again) { Poll(); return; }
            if (r.Ok) ShowLayers(Arr(js.DeserializeObject(r.Text)));
        });
        if (cbPreview.Checked) FetchPreview();
    }

    void ShowLayers(List<object> layers)
    {
        lvLayers.BeginUpdate();
        // only rebuild when something changed, so the selection and scroll position stay put
        List<string[]> rows = new List<string[]>();
        List<Dictionary<string, object>> src = new List<Dictionary<string, object>>();
        foreach (object o in layers)
        {
            Dictionary<string, object> l = Obj(o);
            if (l == null) continue;
            rows.Add(new string[] { Str(Get(l, "layer")), Str(Get(l, "layerName")), Str(Get(l, "name")), Str(Get(l, "state")), js.Serialize(Get(l, "data")) });
            src.Add(l);
        }
        bool same = rows.Count == lvLayers.Items.Count;
        for (int i = 0; same && i < rows.Count; i++)
            for (int c = 0; c < 5; c++)
                if (lvLayers.Items[i].SubItems[c].Text != rows[i][c]) same = false;
        if (!same)
        {
            lvLayers.Items.Clear();
            for (int i = 0; i < rows.Count; i++)
            {
                ListViewItem it = new ListViewItem(rows[i]);
                it.Tag = src[i];
                if (rows[i][3] == "playing") it.BackColor = Theme.Playing;
                lvLayers.Items.Add(it);
            }
        }
        lvLayers.EndUpdate();
        MarkTarget();
    }

    // ================= target layer =================

    static bool IsNumber(string s)
    {
        foreach (char c in s) if (c < '0' || c > '9') return false;
        return s.Length > 0 && s.Length < 9;
    }

    // The row of the layer named in the Layer box, or null when nothing is loaded there.
    ListViewItem TargetRow()
    {
        string t = cbLayer.Text.Trim();
        if (IsNumber(t)) t = int.Parse(t).ToString();
        foreach (ListViewItem it in lvLayers.Items)
            if (it.Text == t || (t != "" && string.Equals(it.SubItems[1].Text, t, StringComparison.OrdinalIgnoreCase))) return it;
        return null;
    }

    // The list follows the Layer box, never the other way round (only a click on a row changes the box),
    // and the fields stay as typed.
    void MarkTarget()
    {
        ListViewItem row = TargetRow();
        bool was = filling;
        filling = true;
        foreach (ListViewItem it in lvLayers.Items) if (it.Selected != (it == row)) it.Selected = it == row;
        filling = was;
        string t = cbLayer.Text.Trim();
        if (row != null)
        {
            string gid = Str(Get(row.Tag as Dictionary<string, object>, "graphicId"));
            lblTarget.Text = "Layer " + row.Text + " has \"" + row.SubItems[2].Text + "\". " +
                (gid == SelectedGraphicId() ? "Load starts it again." : "Load replaces it; the fields below are for another graphic.");
        }
        else if (t == "") lblTarget.Text = "Load puts the graphic on a new layer, in front of the others.";
        else if (IsNumber(t)) lblTarget.Text = "Layer " + t + " is empty. Load puts the graphic there.";
        else lblTarget.Text = "Nothing is loaded on \"" + t + "\". Load puts the graphic there; a new name gets a new layer.";
    }

    void FillLayerBox()
    {
        string t = cbLayer.Text;
        bool was = filling;
        filling = true;
        cbLayer.Items.Clear();
        foreach (ListViewItem it in lvLayers.Items) cbLayer.Items.Add(it.SubItems[1].Text != "" ? it.SubItems[1].Text : it.Text);
        cbLayer.Text = t;
        filling = was;
    }

    // Asks the server which layers and names are in use and hands back the names and the number for a new
    // layer: in front of everything. Numbers a name points to are kept free, also when that layer is empty.
    void FindFreeLayer(Action<Dictionary<string, object>, int> done)
    {
        string path = ChanPath("layers");
        Call("GET", path, null, true, delegate (Result r)
        {
            if (!r.Ok) { ShowResult("GET " + path, r); done(null, -1); return; }
            List<object> layers = Arr(js.DeserializeObject(r.Text));
            Call("GET", path + "/names", null, true, delegate (Result n)
            {
                // A server without layer names answers 404 here; new numbered layers still work.
                Dictionary<string, object> names = (n.Ok ? Obj(js.DeserializeObject(n.Text)) : null) ?? new Dictionary<string, object>();
                HashSet<int> used = new HashSet<int>();
                foreach (object o in layers) used.Add(Convert.ToInt32(Get(Obj(o), "layer")));
                foreach (object o in names.Values) used.Add(Convert.ToInt32(o));
                int num = 1;
                foreach (int u in used) num = Math.Max(num, u + 1);
                if (num > 99) { num = 1; while (used.Contains(num)) num++; }   // 99 is taken: the lowest free one
                done(names, num > 99 ? -1 : num);
            });
        });
    }

    void NoFreeLayer(Dictionary<string, object> names)
    {
        if (names != null) Tell("All layers (1-99) are in use. Clear one first.");
    }

    void DoNewLayer()
    {
        FindFreeLayer(delegate (Dictionary<string, object> names, int num)
        {
            if (num < 0) { NoFreeLayer(names); return; }
            tbAlias.Text = "";
            cbLayer.Text = num.ToString();
        });
    }

    void FetchPreview()
    {
        if (previewing) return;   // the last picture is still on its way
        previewing = true;
        string path = ChanPath("preview?w=480");
        Call("GET", path, null, true, delegate (Result r)
        {
            previewing = false;
            if (!r.Ok || r.Headers == null) return;
            int w, h;
            if (!int.TryParse(r.Headers["X-Width"], out w) || !int.TryParse(r.Headers["X-Height"], out h)) return;
            if (w <= 0 || h <= 0 || r.Data.Length < w * h * 4) return;
            Bitmap fg = new Bitmap(w, h, PixelFormat.Format32bppArgb);
            BitmapData bd = fg.LockBits(new Rectangle(0, 0, w, h), ImageLockMode.WriteOnly, PixelFormat.Format32bppArgb);
            byte[] px = new byte[w * h * 4];
            for (int i = 0; i < w * h * 4; i += 4)
            {
                px[i] = r.Data[i + 2]; px[i + 1] = r.Data[i + 1]; px[i + 2] = r.Data[i]; px[i + 3] = r.Data[i + 3];   // RGBA -> BGRA
            }
            System.Runtime.InteropServices.Marshal.Copy(px, 0, bd.Scan0, px.Length);
            fg.UnlockBits(bd);
            Bitmap comp = new Bitmap(w, h, PixelFormat.Format32bppRgb);
            using (Graphics g = Graphics.FromImage(comp))
            {
                using (SolidBrush a = new SolidBrush(Color.FromArgb(42, 47, 58)), b = new SolidBrush(Color.FromArgb(32, 36, 45)))
                    for (int y = 0; y < h; y += 12)
                        for (int x = 0; x < w; x += 12)
                            g.FillRectangle(((x / 12 + y / 12) % 2 == 0) ? a : b, x, y, 12, 12);
                g.DrawImage(fg, 0, 0, w, h);
            }
            fg.Dispose();
            Image old = pbPreview.Image;
            pbPreview.Image = comp;
            if (old != null) old.Dispose();
        });
    }

    // ================= layer list <-> fields =================

    void OnLayerSelected()
    {
        if (lvLayers.SelectedItems.Count == 0) return;
        Dictionary<string, object> l = lvLayers.SelectedItems[0].Tag as Dictionary<string, object>;
        if (l == null) return;
        string ln = Str(Get(l, "layerName"));
        cbLayer.Text = ln != "" ? ln : Str(Get(l, "layer"));
        tbAlias.Text = ln;
        string gid = Str(Get(l, "graphicId"));
        int idx = graphics.FindIndex(delegate (Dictionary<string, object> g) { return Str(Get(g, "id")) == gid; });
        if (idx >= 0)
        {
            filling = true;
            cbGraphic.SelectedIndex = idx;
            filling = false;
            BuildFields(Obj(Get(l, "data")));
            ShowSound(Obj(Get(l, "audio")));
        }
        MarkTarget();
    }

    // Builds one input per property of the selected graphic's schema.
    void BuildFields(Dictionary<string, object> values)
    {
        tblFields.SuspendLayout();
        // Clear() only takes the controls off the form; they keep their window handles until disposed.
        tips.RemoveAll();
        Control[] gone = new Control[tblFields.Controls.Count];
        tblFields.Controls.CopyTo(gone, 0);
        tblFields.Controls.Clear();
        foreach (Control g in gone) g.Dispose();
        tblFields.RowStyles.Clear();
        tblFields.RowCount = 0;
        fieldCtl.Clear(); fieldType.Clear(); fieldLabel.Clear(); dirty.Clear();
        int gi = cbGraphic.SelectedIndex;
        if (gi >= 0 && gi < graphics.Count)
        {
            Dictionary<string, object> schema = Obj(Get(graphics[gi], "schema"));
            Dictionary<string, object> props = Obj(Get(schema, "properties"));
            if (props != null)
            {
                int row = 0;
                foreach (KeyValuePair<string, object> kv in props)
                {
                    Dictionary<string, object> p = Obj(kv.Value) ?? new Dictionary<string, object>();
                    string name = kv.Key, type = Str(Get(p, "type")), title = Str(Get(p, "title"));
                    if (type == "") type = "string";
                    object v = values != null && values.ContainsKey(name) ? values[name] : Get(p, "default");
                    bool multi = Str(Get(p, "gddType")).Contains("multi") || (type == "string" && Str(v).Contains("\n"));
                    Label lb = new Label { Text = (title != "" ? title : name), AutoSize = true, Margin = new Padding(2, 8, 10, 2), MaximumSize = new Size(190, 0) };
                    tips.SetToolTip(lb, name + " (" + type + ")\n" + Str(Get(p, "description")));
                    Control c;
                    if (type == "boolean")
                    {
                        CheckBox cb = new DarkCheck { Checked = Str(v).ToLower() == "true", AutoSize = true, Margin = new Padding(2, 6, 2, 2) };
                        string n1 = name;
                        cb.CheckedChanged += delegate { if (!filling) MarkDirty(n1); };
                        c = cb;
                    }
                    else if (Arr(Get(p, "enum")).Count > 0)
                    {
                        // A list of allowed values, but anything can be typed: this is a tester.
                        ComboBox eb = new ComboBox { DropDownStyle = ComboBoxStyle.DropDown, Dock = DockStyle.Fill, Margin = new Padding(2, 4, 8, 2) };
                        foreach (object o in Arr(Get(p, "enum"))) eb.Items.Add(Str(o));
                        eb.Text = Str(v);
                        string n3 = name;
                        eb.TextChanged += delegate { if (!filling) MarkDirty(n3); };
                        c = eb;
                    }
                    else
                    {
                        string txt = (type == "object" || type == "array") ? (v == null ? "" : js.Serialize(v)) : Str(v);
                        TextBox tb = new TextBox { Text = txt.Replace("\r\n", "\n").Replace("\n", "\r\n"), Dock = DockStyle.Fill, Margin = new Padding(2, 4, 8, 2) };
                        if (multi) { tb.Multiline = true; tb.Height = 70; tb.ScrollBars = ScrollBars.Vertical; tb.AcceptsReturn = true; }
                        string n2 = name;
                        tb.TextChanged += delegate { if (!filling) MarkDirty(n2); };
                        c = tb;
                    }
                    tblFields.RowStyles.Add(new RowStyle(SizeType.AutoSize));
                    tblFields.Controls.Add(lb, 0, row);
                    tblFields.Controls.Add(c, 1, row);
                    fieldCtl[name] = c; fieldType[name] = type; fieldLabel[name] = lb;
                    row++;
                }
                tblFields.RowCount = row;
            }
        }
        FillCustom();
        Theme.Apply(tblFields);
        tblFields.ResumeLayout();
        dirty.Clear();
    }

    void MarkDirty(string name)
    {
        dirty.Add(name);
        Label lb;
        if (fieldLabel.TryGetValue(name, out lb)) lb.Font = boldFont;
    }

    // Fields the server has accepted are no longer "changed", unless they were edited again meanwhile.
    void MarkSent(Dictionary<string, object> sent)
    {
        Dictionary<string, object> now = CollectData(true);
        foreach (KeyValuePair<string, object> kv in sent)
        {
            if (!now.ContainsKey(kv.Key) || js.Serialize(now[kv.Key]) != js.Serialize(kv.Value)) continue;
            dirty.Remove(kv.Key);
            fieldLabel[kv.Key].Font = Font;
        }
    }

    // Field values for a request: the ones changed by the user, or all of them.
    Dictionary<string, object> CollectData(bool all)
    {
        Dictionary<string, object> d = new Dictionary<string, object>();
        foreach (KeyValuePair<string, Control> kv in fieldCtl)
        {
            if (!all && !dirty.Contains(kv.Key)) continue;
            string type = fieldType[kv.Key];
            CheckBox cb = kv.Value as CheckBox;
            if (cb != null) { d[kv.Key] = cb.Checked; continue; }
            string t = kv.Value.Text.Replace("\r\n", "\n");
            try
            {
                if (type == "number") d[kv.Key] = double.Parse(t, System.Globalization.CultureInfo.InvariantCulture);
                else if (type == "integer") d[kv.Key] = long.Parse(t, System.Globalization.CultureInfo.InvariantCulture);
                else if (type == "object" || type == "array") d[kv.Key] = t.Trim() == "" ? null : js.DeserializeObject(t);
                else d[kv.Key] = t;
            }
            catch { d[kv.Key] = t; }
        }
        return d;
    }

    // ================= actions =================

    string LayerPath(string op) { return ChanPath("layers/" + Uri.EscapeDataString(cbLayer.Text.Trim()) + "/" + op); }

    // Names the layer shown in the Layer box (by number, or by its current name). An empty name removes it.
    void DoSetName()
    {
        string cur = cbLayer.Text.Trim();
        int num = -1;
        if (!int.TryParse(cur, out num))
            foreach (ListViewItem it in lvLayers.Items)
                if (string.Equals(it.SubItems[1].Text, cur, StringComparison.OrdinalIgnoreCase)) num = Convert.ToInt32(it.Text);
        if (num < 0) { Tell("Type a layer number (or pick a layer in the list) to name it."); return; }
        Dictionary<string, object> body = new Dictionary<string, object>();
        body["name"] = tbAlias.Text.Trim();
        Call("POST", ChanPath("layers/" + num + "/name"), js.Serialize(body), false, delegate (Result r)
        {
            if (r.Ok && tbAlias.Text.Trim() != "") cbLayer.Text = tbAlias.Text.Trim();
            Poll();
        });
    }

    void After(Result r) { Poll(); }

    void DoLoad(bool play)
    {
        string gid = SelectedGraphicId();
        if (gid == "") { Tell("Pick a graphic first."); return; }
        Dictionary<string, object> body = new Dictionary<string, object>();
        Dictionary<string, object> data = CollectData(true);
        bool skip = play && cbSkip.Checked;
        body["graphicId"] = gid;
        body["data"] = data;
        Dictionary<string, object> sound = CollectSound();
        if (sound.Count > 0) body["audio"] = sound;
        body["play"] = play && !skip;   // load has no skipAnimation, so then it is load followed by "on"
        if (loading) return;            // a double click must not make two layers
        loading = true;
        string box = cbLayer.Text.Trim();
        Action<string> send = delegate (string layer)
        {
            string path = ChanPath("layers/" + Uri.EscapeDataString(layer) + "/");
            Call("POST", path + "load", js.Serialize(body), false, delegate (Result r)
            {
                loading = false;
                if (r.Ok)
                {
                    MarkSent(data);
                    if (box == "" && cbLayer.Text.Trim() == "") cbLayer.Text = layer;
                    if (skip) { Call("POST", path + "on", "{\"skipAnimation\":true}", false, After); return; }
                }
                Poll();
            });
        };
        if (IsNumber(box)) { send(box); return; }
        // No number: an existing name is used as it is, a new name (or none) gets a new layer.
        FindFreeLayer(delegate (Dictionary<string, object> names, int num)
        {
            if (names != null)
                foreach (string n in names.Keys)
                    if (string.Equals(n, box, StringComparison.OrdinalIgnoreCase)) { send(box); return; }
            if (num < 0) { loading = false; NoFreeLayer(names); return; }
            if (box != "") body["layerName"] = box;
            send(num.ToString());
        });
    }

    // Swaps the layer with its neighbour; the graphic then has the neighbour's number, and the box follows it.
    void DoMove(int delta)
    {
        Call("POST", LayerPath("move"), "{\"delta\":" + delta + "}", false, delegate (Result r)
        {
            object n = r.Ok ? Get(Obj(js.DeserializeObject(r.Text)), "layer") : null;
            if (n != null) { lvLayers.Items.Clear(); cbLayer.Text = Str(n); }
            Poll();
        });
    }

    void DoOn()
    {
        Dictionary<string, object> body = new Dictionary<string, object>();
        Dictionary<string, object> d = CollectData(cbAll.Checked);
        if (d.Count > 0) body["data"] = d;
        if (cbSkip.Checked) body["skipAnimation"] = true;
        Call("POST", LayerPath("on"), js.Serialize(body), false, delegate (Result r) { if (r.Ok) MarkSent(d); Poll(); });
    }

    void DoUpdate()
    {
        Dictionary<string, object> body = new Dictionary<string, object>();
        Dictionary<string, object> d = CollectData(cbAll.Checked);
        body["data"] = d;
        if (cbSkip.Checked) body["skipAnimation"] = true;
        Call("POST", LayerPath("update"), js.Serialize(body), false, delegate (Result r) { if (r.Ok) MarkSent(d); Poll(); });
    }

    void DoSimple(string op)
    {
        Dictionary<string, object> body = new Dictionary<string, object>();
        if (cbSkip.Checked && op != "clear") body["skipAnimation"] = true;
        Call("POST", LayerPath(op), js.Serialize(body), false, After);
    }

    void DoClearChannel()
    {
        Call("POST", ChanPath("clear"), "{}", false, After);
    }

    // ================= requests as curl =================

    string lastCurl = "";

    static string CurlArg(string s) { return "\"" + s.Replace("\"", "\\\"") + "\""; }

    // Makes JSON that can be quoted the same way in the Windows Command Prompt and in a Linux shell: characters
    // that one of them treats specially are written as \uXXXX, which means the same in JSON.
    static string CurlJson(string s)
    {
        StringBuilder sb = new StringBuilder();
        for (int i = 0; i < s.Length; i++)
        {
            char c = s[i];
            if (c == '\\' && i + 1 < s.Length)
            {
                char n = s[++i];
                if (n == '"' || n == '\\') sb.Append("\\u").Append(((int)n).ToString("x4"));
                else sb.Append(c).Append(n);
            }
            else if (c == '$' || c == '%' || c == '!' || c == '`' || c > 126) sb.Append("\\u").Append(((int)c).ToString("x4"));
            else if (c == '\r' || c == '\n') sb.Append(' ');
            else sb.Append(c);
        }
        return sb.ToString();
    }

    static string Curl(string method, string url, string body, string file, string key)
    {
        string c = "curl -X " + method + " " + CurlArg(url);
        if (!string.IsNullOrEmpty(key)) c += " -H \"Authorization: Bearer YOUR_API_KEY\"";   // the key itself is left out
        if (file != null) c += " --data-binary " + CurlArg("@" + file.Replace('\\', '/'));
        else if (!string.IsNullOrEmpty(body)) c += " -d " + CurlArg(CurlJson(body));
        return c;
    }

    void CopyCurl()
    {
        if (lastCurl == "") { Tell("Send a request first."); return; }
        try { Clipboard.SetText(lastCurl); Log("copied: " + lastCurl); }
        catch (Exception ex) { Log("could not copy (" + ex.Message + "): " + lastCurl); }
    }

    // ================= step, custom actions, sounds =================

    static Dictionary<string, object> Dict(params object[] kv)
    {
        Dictionary<string, object> d = new Dictionary<string, object>();
        for (int i = 0; i + 1 < kv.Length; i += 2) d[(string)kv[i]] = kv[i + 1];
        return d;
    }

    void DoGoto()
    {
        Call("POST", LayerPath("play"), js.Serialize(Dict("goto", (int)nudStep.Value, "skipAnimation", cbSkip.Checked)), false, After);
    }

    List<object> CustomActions()
    {
        int i = cbGraphic.SelectedIndex;
        return i >= 0 && i < graphics.Count ? Arr(Get(graphics[i], "customActions")) : new List<object>();
    }

    void FillCustom()
    {
        List<object> acts = CustomActions();
        cbCustom.Items.Clear();
        foreach (object o in acts)
        {
            string id = Str(Get(Obj(o), "id")), name = Str(Get(Obj(o), "name"));
            cbCustom.Items.Add(name == "" || name == id ? id : name + "   [" + id + "]");
        }
        cbCustom.Enabled = tbPayload.Enabled = btnCustom.Enabled = acts.Count > 0;
        tbPayload.Text = "";
        if (acts.Count > 0) cbCustom.SelectedIndex = 0;
        int steps;
        if (cbGraphic.SelectedIndex >= 0 && int.TryParse(Str(Get(graphics[cbGraphic.SelectedIndex], "stepCount")), out steps))
            tips.SetToolTip(nudStep, "0 is the first step. Steps in this graphic: " + (steps < 0 ? "any number" : steps.ToString()));
    }

    // Starts the payload off with the defaults of the action's own schema.
    void FillPayload()
    {
        List<object> acts = CustomActions();
        if (cbCustom.SelectedIndex < 0 || cbCustom.SelectedIndex >= acts.Count) return;
        Dictionary<string, object> a = Obj(acts[cbCustom.SelectedIndex]), p = new Dictionary<string, object>();
        Dictionary<string, object> props = Obj(Get(Obj(Get(a, "schema")), "properties"));
        if (props != null)
            foreach (KeyValuePair<string, object> kv in props) p[kv.Key] = Get(Obj(kv.Value), "default");
        tbPayload.Text = js.Serialize(p);
        tips.SetToolTip(cbCustom, Str(Get(a, "description")));
    }

    void DoCustom()
    {
        List<object> acts = CustomActions();
        if (cbCustom.SelectedIndex < 0 || cbCustom.SelectedIndex >= acts.Count) return;
        object payload;
        try { payload = tbPayload.Text.Trim() == "" ? new Dictionary<string, object>() : js.DeserializeObject(tbPayload.Text); }
        catch (Exception) { Tell("The payload is not valid JSON."); return; }
        Call("POST", LayerPath("custom"), js.Serialize(Dict("id", Get(Obj(acts[cbCustom.SelectedIndex]), "id"), "payload", payload)), false, After);
    }

    const string NoSound = "(none)";

    void LoadSounds()
    {
        Call("GET", "api/audio", null, true, delegate (Result r)
        {
            if (!r.Ok) return;
            foreach (ComboBox cb in new ComboBox[] { cbSoundIn, cbSoundOut })
            {
                string keep = cb.Text;
                cb.Items.Clear();
                cb.Items.Add(NoSound);
                foreach (object o in Arr(js.DeserializeObject(r.Text))) cb.Items.Add(Str(Get(Obj(o), "name")));
                SetSound(cb, keep);
            }
        });
    }

    static void SetSound(ComboBox cb, string name)
    {
        int i = cb.FindStringExact(name);
        cb.SelectedIndex = i >= 0 ? i : 0;
    }

    Dictionary<string, object> CollectSound()
    {
        Dictionary<string, object> a = new Dictionary<string, object>();
        if (cbSoundIn.Text != NoSound && cbSoundIn.Text != "") a["in"] = cbSoundIn.Text;
        if (cbSoundOut.Text != NoSound && cbSoundOut.Text != "") a["out"] = cbSoundOut.Text;
        if (a.Count == 0) return a;
        a["volume"] = (double)nudVolume.Value / 100;
        a["loop"] = cbLoop.Checked;
        return a;
    }

    void ShowSound(Dictionary<string, object> a)
    {
        SetSound(cbSoundIn, Str(Get(a, "in")));
        SetSound(cbSoundOut, Str(Get(a, "out")));
        object v = Get(a, "volume");
        nudVolume.Value = v == null ? 100 : Math.Max(0, Math.Min(100, Math.Round(Convert.ToDecimal(v) * 100)));
        cbLoop.Checked = True(Get(a, "loop"));
    }

    static bool True(object o) { return o is bool && (bool)o; }

    // Questions and messages; replaceable, so the program can be tested without someone clicking.
    static Func<string, bool> Ask = delegate (string q)
    {
        return MessageBox.Show(q, "WebKeyer API Tester", MessageBoxButtons.YesNo, MessageBoxIcon.Warning, MessageBoxDefaultButton.Button2) == DialogResult.Yes;
    };
    static Action<string> Tell = delegate (string m) { MessageBox.Show(m, "WebKeyer API Tester"); };

    // ================= library: graphics packages and sounds =================

    class LibraryForm : Form
    {
        readonly MainForm m;
        readonly ListView lvG, lvS;
        readonly Label res;
        bool busy;

        public LibraryForm(MainForm main)
        {
            m = main;
            Text = "Library";
            Font = m.Font;
            Theme.Form(this, Theme.Panel);
            Width = 760; Height = 480; MinimumSize = new Size(600, 320);
            StartPosition = FormStartPosition.CenterParent;
            ShowInTaskbar = false; MinimizeBox = false;
            TableLayoutPanel t = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 2, RowCount = 3, Padding = new Padding(8) };
            t.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 60));
            t.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 40));
            t.RowStyles.Add(new RowStyle(SizeType.Percent, 100));
            t.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            t.RowStyles.Add(new RowStyle(SizeType.Absolute, 24));
            lvG = List("Package", 150, "Graphic", 180, "Version", 60);
            lvS = List("Sound", 170, "Size", 80);
            t.Controls.Add(lvG, 0, 0);
            t.Controls.Add(lvS, 1, 0);
            t.Controls.Add(Buttons("Upload .zip...", "OGraf packages (*.zip)|*.zip", "api/graphics", "Delete package", lvG, "api/graphics/", "the graphics package"), 0, 1);
            t.Controls.Add(Buttons("Upload sound...", "Sounds|*.wav;*.mp3;*.ogg;*.opus;*.flac;*.m4a;*.aac", "api/audio", "Delete sound", lvS, "api/audio/", "the sound"), 1, 1);
            res = new Label { Dock = DockStyle.Fill, AutoEllipsis = true };
            t.Controls.Add(res, 0, 2);
            t.SetColumnSpan(res, 2);
            Controls.Add(t);
            Theme.Apply(this);
            Shown += delegate { Reload(); };
        }

        static ListView List(params object[] cols)
        {
            ListView l = new DarkList { Dock = DockStyle.Fill, View = View.Details, FullRowSelect = true, HideSelection = false, MultiSelect = false };
            for (int i = 0; i < cols.Length; i += 2) l.Columns.Add((string)cols[i], (int)cols[i + 1]);
            return l;
        }

        FlowLayoutPanel Buttons(string up, string filter, string upPath, string del, ListView list, string delPath, string what)
        {
            FlowLayoutPanel p = new FlowLayoutPanel { AutoSize = true, Margin = new Padding(0, 6, 0, 0) };
            p.Controls.Add(Btn(up, 115, delegate
            {
                using (OpenFileDialog d = new OpenFileDialog { Filter = filter, Multiselect = true })
                    if (d.ShowDialog(this) == DialogResult.OK) Upload(upPath, new Queue<string>(d.FileNames));
            }));
            p.Controls.Add(Danger(Btn(del, 110, delegate
            {
                if (busy) return;
                if (list.SelectedItems.Count == 0) { Tell("Select " + what + " in the list first."); return; }
                string n = list.SelectedItems[0].Text;
                if (!Ask("Delete " + what + " \"" + n + "\" from " + m.BaseUrl() + "?\n\nThis cannot be undone.")) return;
                busy = true;
                m.Call("DELETE", delPath + Uri.EscapeDataString(n), null, false, delegate (Result r) { busy = false; Done("Deleted " + n, r); Reload(); });
            })));
            return p;
        }

        // One after the other, so every answer is seen; stops at the first file that is refused.
        void Upload(string path, Queue<string> files)
        {
            if (busy || files.Count == 0) return;
            string f = files.Dequeue(), name = Path.GetFileName(f);
            byte[] data;
            try { data = File.ReadAllBytes(f); }
            catch (Exception ex) { Show("Cannot read " + name + ": " + ex.Message, false); Reload(); return; }
            busy = true;
            Show("Uploading " + name + " ...", true);
            m.CallData("POST", path + "?name=" + Uri.EscapeDataString(name), data, "application/octet-stream", f, false, delegate (Result r)
            {
                busy = false;
                Done("Uploaded " + name, r);
                if (r.Ok && files.Count > 0) Upload(path, files); else Reload();
            });
        }

        void Show(string text, bool ok)
        {
            if (IsDisposed) return;
            res.Text = text;
            res.ForeColor = ok ? Theme.Green : Theme.Bad;
        }

        void Done(string what, Result r) { Show(r.Ok ? what : ErrorText(r), r.Ok); }

        void Reload()
        {
            m.LoadGraphics();
            m.LoadSounds();
            m.Call("GET", "api/graphics", null, true, delegate (Result r)
            {
                if (IsDisposed) return;
                if (!r.Ok) { Show(ErrorText(r), false); return; }
                lvG.Items.Clear();
                foreach (object o in Arr(m.js.DeserializeObject(r.Text)))
                    lvG.Items.Add(new ListViewItem(new string[] { Str(Get(Obj(o), "package")), Str(Get(Obj(o), "name")), Str(Get(Obj(o), "version")) }));
            });
            m.Call("GET", "api/audio", null, true, delegate (Result r)
            {
                if (IsDisposed || !r.Ok) return;
                lvS.Items.Clear();
                foreach (object o in Arr(m.js.DeserializeObject(r.Text)))
                    lvS.Items.Add(new ListViewItem(new string[] { Str(Get(Obj(o), "name")), (Convert.ToInt64(Get(Obj(o), "size")) + 1023) / 1024 + " KB" }));
            });
        }
    }

    // ================= keyer settings =================

    class KeyerForm : Form
    {
        class Choice
        {
            public string Id, Label;
            public override string ToString() { return Label; }
        }

        readonly MainForm m;
        readonly TextBox tbLabel, tbNdi, tbOmt, tbBg;
        readonly CheckBox cbSdi, cbPre, cbNdi, cbOmt;
        readonly ComboBox cbMode, cbKey, cbFill, cbKeyDev;
        readonly NumericUpDown nudLevel;
        readonly Label res;
        readonly Button apply, add, remove, pickBg;
        Dictionary<string, object> settings;   // as the server sent them: a PUT replaces everything, so nothing may get lost
        bool live;                             // an SDI, NDI or OMT output is running now
        int channel;

        public KeyerForm(MainForm main)
        {
            m = main;
            Font = m.Font;
            Theme.Form(this, Theme.Panel);
            Width = 580; Height = 560;
            FormBorderStyle = FormBorderStyle.FixedDialog;
            StartPosition = FormStartPosition.CenterParent;
            ShowInTaskbar = false; MinimizeBox = false; MaximizeBox = false;
            TableLayoutPanel t = new TableLayoutPanel { Dock = DockStyle.Fill, ColumnCount = 2, Padding = new Padding(10) };
            t.ColumnStyles.Add(new ColumnStyle(SizeType.Absolute, 110));
            t.ColumnStyles.Add(new ColumnStyle(SizeType.Percent, 100));
            tbLabel = new TextBox(); tbNdi = new TextBox(); tbOmt = new TextBox();
            tbBg = new TextBox { Text = "#000000", Width = 90 };
            pickBg = Btn("Pick...", 70, delegate { PickBackground(); });
            cbMode = Drop(100); cbKey = Drop(100); cbFill = Drop(100); cbKeyDev = Drop(100);
            nudLevel = new NumericUpDown { Minimum = 0, Maximum = 255, Width = 70 };
            cbKey.Items.Add(new Choice { Id = "dual", Label = "Fill and key on two outputs" });
            cbKey.Items.Add(new Choice { Id = "keyer", Label = "Card keyer (external keying)" });
            cbKey.Items.Add(new Choice { Id = "fill", Label = "Fill only" });
            cbKey.SelectedIndexChanged += delegate { cbKeyDev.Enabled = Id(cbKey) == "dual"; nudLevel.Enabled = Id(cbKey) == "keyer"; tbBg.Enabled = pickBg.Enabled = Id(cbKey) == "fill"; };
            cbSdi = new DarkCheck { Text = "SDI output on", AutoSize = true };
            cbPre = new DarkCheck { Text = "Premultiplied fill", AutoSize = true };
            cbNdi = new DarkCheck { Text = "NDI output on", AutoSize = true };
            cbOmt = new DarkCheck { Text = "OMT output on", AutoSize = true };
            Row(t, "Name", tbLabel);
            Row(t, "", cbSdi);
            Row(t, "Format", cbMode);
            Row(t, "Key", cbKey);
            Row(t, "Fill output", cbFill);
            Row(t, "Key output", cbKeyDev);
            Row(t, "Keyer level", nudLevel);
            Row(t, "Background", Line(tbBg, pickBg));
            Row(t, "", cbPre);
            Row(t, "", cbNdi);
            Row(t, "NDI name", tbNdi);
            Row(t, "", cbOmt);
            Row(t, "OMT name", tbOmt);
            Row(t, "", new Label());   // takes the space that is left
            Controls.Add(t);
            res = new Label { Dock = DockStyle.Bottom, Height = 36, Padding = new Padding(10, 0, 10, 0) };
            Controls.Add(res);
            FlowLayoutPanel b = new FlowLayoutPanel { Dock = DockStyle.Bottom, Height = 42, Padding = new Padding(10, 4, 0, 0) };
            b.Controls.Add(apply = Btn("Apply", 90, delegate { Apply(); }));
            b.Controls.Add(Btn("Read again", 90, delegate { Reload(); }));
            b.Controls.Add(add = Btn("Add keyer", 90, delegate { AddKeyer(); }));
            b.Controls.Add(remove = Btn("Remove this keyer", 130, delegate { RemoveKeyer(); }));
            Controls.Add(b);
            Danger(remove);
            Theme.Apply(this);
            Shown += delegate { Reload(); };
        }

        static void Row(TableLayoutPanel t, string label, Control c)
        {
            int r = t.RowStyles.Count;
            t.RowStyles.Add(new RowStyle(SizeType.AutoSize));
            t.RowCount = r + 1;
            t.Controls.Add(new Label { Text = label, AutoSize = true, Margin = new Padding(0, 7, 4, 0) }, 0, r);
            if (c is TextBox || c is ComboBox) c.Dock = DockStyle.Fill;
            t.Controls.Add(c, 1, r);
        }

        static string Id(ComboBox c) { Choice x = c.SelectedItem as Choice; return x == null ? "" : x.Id; }

        // Selects an id; one the server does not list (card removed) is shown as such instead of being changed silently.
        static void Pick(ComboBox c, string id)
        {
            for (int i = 0; i < c.Items.Count; i++) if (((Choice)c.Items[i]).Id == id) { c.SelectedIndex = i; return; }
            c.SelectedIndex = c.Items.Add(new Choice { Id = id, Label = id + " (not found)" });
        }

        void Show(string text, bool ok)
        {
            if (IsDisposed) return;
            res.Text = text;
            res.ForeColor = ok ? Theme.Green : Theme.Bad;
        }

        void Enable(bool on) { apply.Enabled = remove.Enabled = on && settings != null; add.Enabled = on; }

        void Reload()
        {
            channel = (int)m.nudChannel.Value;
            Text = "Keyer " + channel + " settings";
            settings = null;
            Enable(false);
            Show("Reading ...", true);
            m.Call("GET", "api/devices", null, true, delegate (Result d)
            {
                if (IsDisposed) return;
                if (!d.Ok) { Show(ErrorText(d), false); Enable(true); return; }
                m.Call("GET", "api/channels/" + channel, null, true, delegate (Result c)
                {
                    if (IsDisposed) return;
                    if (!c.Ok) { Show(ErrorText(c), false); Enable(true); return; }
                    Dictionary<string, object> dev = Obj(m.js.DeserializeObject(d.Text));
                    cbMode.Items.Clear(); cbFill.Items.Clear(); cbKeyDev.Items.Clear();
                    foreach (object o in Arr(Get(dev, "modes"))) cbMode.Items.Add(new Choice { Id = Str(Get(Obj(o), "name")), Label = Str(Get(Obj(o), "label")) });
                    foreach (ComboBox cb in new ComboBox[] { cbFill, cbKeyDev })
                    {
                        cb.Items.Add(new Choice { Id = "", Label = "(choose)" });
                        foreach (object o in Arr(Get(dev, "devices"))) if (True(Get(Obj(o), "canOutput"))) cb.Items.Add(Device(Obj(o)));
                    }
                    Fill(Obj(m.js.DeserializeObject(c.Text)));
                    Show(live ? "An output of this keyer is running." : "", true);
                });
            });
        }

        static Choice Device(Dictionary<string, object> d)
        {
            string sdi = Str(Get(d, "sdi")), l = (sdi == "" ? "" : "SDI " + sdi + "   ") + Str(Get(d, "name"));
            Dictionary<string, object> mine = Obj(Get(d, "mine"));
            if (mine != null) l += "   (keyer " + Str(Get(mine, "channel")) + ", " + Str(Get(mine, "role")) + ")";
            else if (True(Get(d, "busyCapture")) || True(Get(d, "busyPlayback"))) l += "   (in use by another program)";
            return new Choice { Id = Str(Get(d, "id")), Label = l };
        }

        void Fill(Dictionary<string, object> st)
        {
            settings = Obj(Get(st, "settings")) ?? new Dictionary<string, object>();
            live = True(Get(Obj(Get(st, "output")), "running")) || True(Get(Obj(Get(st, "ndi")), "running")) || True(Get(Obj(Get(st, "omt")), "running"));
            Dictionary<string, object> o = Sub("output"), ndi = Sub("ndi"), omt = Sub("omt");
            tbLabel.Text = Str(Get(settings, "label"));
            Pick(cbMode, Str(Get(o, "mode")));
            Pick(cbKey, Str(Get(o, "keyMode")));
            Pick(cbFill, Str(Get(o, "fillDevice")));
            Pick(cbKeyDev, Str(Get(o, "keyDevice")));
            cbPre.Checked = True(Get(o, "premultiplied"));
            nudLevel.Value = Get(o, "keyerLevel") == null ? 255 : Math.Max(0, Math.Min(255, Convert.ToInt32(Get(o, "keyerLevel"))));
            tbBg.Text = Str(Get(o, "background")) == "" ? "#000000" : Str(Get(o, "background"));
            cbSdi.Checked = True(Get(settings, "outputEnabled"));
            cbNdi.Checked = True(Get(ndi, "enabled")); tbNdi.Text = Str(Get(ndi, "name"));
            cbOmt.Checked = True(Get(omt, "enabled")); tbOmt.Text = Str(Get(omt, "name"));
            Enable(true);
        }

        Dictionary<string, object> Sub(string k)
        {
            Dictionary<string, object> d = Obj(Get(settings, k));
            if (d == null) settings[k] = d = new Dictionary<string, object>();
            return d;
        }

        void Apply()
        {
            if (settings == null) return;
            if (!System.Text.RegularExpressions.Regex.IsMatch(tbBg.Text.Trim(), "^#[0-9a-fA-F]{6}$")) { Show("Background must be a color like #00b140.", false); return; }
            if (cbSdi.Checked || live)
            {
                string q = "Apply these settings to keyer " + channel + " on " + m.BaseUrl() + "?\n";
                if (live) q += "\nOutputs of this keyer are running; they stop and start again, which shows on air.";
                if (cbSdi.Checked) q += "\nSDI will be ON:  " + cbFill.Text + (Id(cbKey) == "dual" ? "  and  " + cbKeyDev.Text : "");
                if (!Ask(q)) return;
            }
            Dictionary<string, object> o = Sub("output"), ndi = Sub("ndi"), omt = Sub("omt");
            settings["label"] = tbLabel.Text.Trim();
            settings["outputEnabled"] = cbSdi.Checked;
            o["mode"] = Id(cbMode); o["keyMode"] = Id(cbKey); o["fillDevice"] = Id(cbFill); o["keyDevice"] = Id(cbKeyDev);
            o["premultiplied"] = cbPre.Checked; o["keyerLevel"] = (int)nudLevel.Value;
            o["background"] = tbBg.Text.Trim();
            ndi["enabled"] = cbNdi.Checked; ndi["name"] = tbNdi.Text.Trim();
            omt["enabled"] = cbOmt.Checked; omt["name"] = tbOmt.Text.Trim();
            string body = m.js.Serialize(settings);
            Enable(false);
            Show("Applying ...", true);
            m.Call("PUT", "api/channels/" + channel + "/settings", body, false, delegate (Result r)
            {
                if (IsDisposed) return;
                // The server keeps the settings even when an output could not start, and says which one.
                Dictionary<string, object> c = null;
                try { c = Obj(Get(Obj(m.js.DeserializeObject(r.Text)), "channel")); } catch { }
                if (c != null) Fill(c); else Enable(true);
                Show(r.Ok ? "Applied." : ErrorText(r), r.Ok);
            });
        }

        void PickBackground()
        {
            using (ColorDialog d = new ColorDialog { FullOpen = true })
            {
                try { d.Color = ColorTranslator.FromHtml(tbBg.Text.Trim()); } catch { }
                if (d.ShowDialog(this) == DialogResult.OK) tbBg.Text = "#" + d.Color.R.ToString("x2") + d.Color.G.ToString("x2") + d.Color.B.ToString("x2");
            }
        }

        void AddKeyer()
        {
            Enable(false);
            m.Call("POST", "api/channels", "{}", false, delegate (Result r)
            {
                if (IsDisposed) return;
                if (!r.Ok) { Show(ErrorText(r), false); Enable(true); return; }
                m.nudChannel.Value = Convert.ToInt32(Get(Obj(m.js.DeserializeObject(r.Text)), "id"));
                Reload();
            });
        }

        void RemoveKeyer()
        {
            if (settings == null) return;
            if (!Ask("Remove keyer " + channel + (tbLabel.Text == "" ? "" : " (" + tbLabel.Text + ")") + " from " + m.BaseUrl() + "?\n\n" +
                     (live ? "Outputs of this keyer are RUNNING and will stop. " : "") + "Its settings and layers are lost.")) return;
            Enable(false);
            m.Call("DELETE", "api/channels/" + channel, null, false, delegate (Result r)
            {
                if (IsDisposed) return;
                if (!r.Ok) { Show(ErrorText(r), false); Enable(true); return; }
                m.Call("GET", "api/channels", null, true, delegate (Result l)
                {
                    if (IsDisposed) return;
                    List<object> left = l.Ok ? Arr(m.js.DeserializeObject(l.Text)) : new List<object>();
                    if (left.Count > 0) m.nudChannel.Value = Convert.ToInt32(Get(Obj(left[0]), "id"));
                    Reload();
                });
            });
        }
    }

    // ================= raw request =================

    void SendRaw()
    {
        string path = tbPath.Text.Trim();
        if (path.StartsWith("http://") || path.StartsWith("https://"))
        {
            Uri u;
            if (!Uri.TryCreate(path, UriKind.Absolute, out u)) { Tell("That is not a valid address."); return; }
            path = u.PathAndQuery;
        }
        Call((string)cbMethod.SelectedItem, path, tbBody.Text.Trim(), false, After);
    }
}

// ================= theme: the dark look of the WebKeyer control page =================

static class Theme
{
    static Color C(int r, int g, int b) { return Color.FromArgb(r, g, b); }
    public static readonly Color Bg = C(0x0f, 0x11, 0x15), Panel = C(0x17, 0x1a, 0x21), Panel2 = C(0x1e, 0x22, 0x2b),
        Line = C(0x2a, 0x2f, 0x3a), Text = C(0xe6, 0xe8, 0xec), Muted = C(0x8b, 0x93, 0xa3), Accent = C(0x3e, 0x63, 0xdd),
        Red = C(0xe5, 0x48, 0x4d), Green = C(0x30, 0xa4, 0x6c), Bad = C(0xff, 0x95, 0x92), Hover = C(0x46, 0x50, 0x6a),
        Sel = C(0x23, 0x2a, 0x42), Playing = C(0x3a, 0x1f, 0x24);
    public static readonly Font H1 = new Font("Segoe UI Semibold", 12.5f);
    public static readonly Font H2 = new Font("Segoe UI Semibold", 10.5f);

    [System.Runtime.InteropServices.DllImport("uxtheme.dll", CharSet = System.Runtime.InteropServices.CharSet.Unicode)]
    static extern int SetWindowTheme(IntPtr h, string app, string idlist);
    [System.Runtime.InteropServices.DllImport("dwmapi.dll")]
    static extern int DwmSetWindowAttribute(IntPtr h, int attr, ref int v, int size);

    public static GraphicsPath Round(Rectangle r, int rad)
    {
        GraphicsPath p = new GraphicsPath();
        int d = rad * 2;
        p.AddArc(r.X, r.Y, d, d, 180, 90);
        p.AddArc(r.Right - d, r.Y, d, d, 270, 90);
        p.AddArc(r.Right - d, r.Bottom - d, d, d, 0, 90);
        p.AddArc(r.X, r.Bottom - d, d, d, 90, 90);
        p.CloseFigure();
        return p;
    }

    public static Color Mix(Color a, Color b, double t)   // t = 0: a, 1: b
    {
        return Color.FromArgb((int)(a.R + (b.R - a.R) * t), (int)(a.G + (b.G - a.G) * t), (int)(a.B + (b.B - a.B) * t));
    }

    // Colors, and a dark title bar (Windows 10 1809 and later).
    public static void Form(Form f, Color back)
    {
        f.BackColor = back;
        f.ForeColor = Text;
        f.HandleCreated += delegate
        {
            int on = 1;
            try { DwmSetWindowAttribute(f.Handle, 20, ref on, 4); DwmSetWindowAttribute(f.Handle, 19, ref on, 4); } catch { }
        };
    }

    static void Hook(Control c, string theme)
    {
        EventHandler set = delegate { try { SetWindowTheme(c.Handle, theme, null); } catch { } };
        if (c.IsHandleCreated) set(c, EventArgs.Empty);
        c.HandleCreated += set;
    }

    // Styles the controls that do not follow BackColor/ForeColor on their own.
    public static void Apply(Control root)
    {
        foreach (Control c in root.Controls)
        {
            if (c is TextBox)
            {
                TextBox t = (TextBox)c;
                t.BackColor = Panel2; t.ForeColor = Text; t.BorderStyle = BorderStyle.FixedSingle;
                if (t.Multiline) Hook(t, "DarkMode_Explorer");
            }
            else if (c is ComboBox)
            {
                c.BackColor = Panel2; c.ForeColor = Text;
                Hook(c, "DarkMode_CFD");
            }
            else if (c is NumericUpDown)
            {
                NumericUpDown n = (NumericUpDown)c;
                n.BackColor = Panel2; n.ForeColor = Text; n.BorderStyle = BorderStyle.FixedSingle;
                foreach (Control k in n.Controls) if (k.GetType().Name == "UpDownButtons") Hook(k, "DarkMode_Explorer");
                continue;   // its parts are not ours to restyle
            }
            else if (c is TabPage)
            {
                TabPage p = (TabPage)c;
                p.UseVisualStyleBackColor = false; p.BackColor = Panel;
                if (p.AutoScroll) Hook(p, "DarkMode_Explorer");
            }
            else if (c is ListView) Hook(c, "DarkMode_Explorer");
            else if (c is Panel && ((Panel)c).AutoScroll) Hook(c, "DarkMode_Explorer");
            Apply(c);
        }
    }
}

// A panel like the page's: a little lighter than the page, thin border, rounded corners.
class PanelBox : Panel
{
    public PanelBox()
    {
        BackColor = Theme.Panel;
        SetStyle(ControlStyles.ResizeRedraw | ControlStyles.OptimizedDoubleBuffer, true);
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        base.OnPaint(e);
        e.Graphics.SmoothingMode = SmoothingMode.AntiAlias;
        Rectangle r = new Rectangle(0, 0, Width - 1, Height - 1);
        using (GraphicsPath p = Theme.Round(r, 8))
        using (Pen pen = new Pen(Theme.Line))
            e.Graphics.DrawPath(pen, p);
    }
}

// The bar across the top of the window.
class TopBar : Panel
{
    public TopBar()
    {
        BackColor = Theme.Panel;
        SetStyle(ControlStyles.ResizeRedraw | ControlStyles.OptimizedDoubleBuffer, true);
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        base.OnPaint(e);
        using (Pen pen = new Pen(Theme.Line))
            e.Graphics.DrawLine(pen, 0, Height - 1, Width, Height - 1);
    }
}

class DarkButton : Button
{
    public Color Fill = Theme.Panel2, Border = Theme.Line, Fore = Theme.Text;
    bool hot, down;

    public DarkButton()
    {
        SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.ResizeRedraw, true);
        FlatStyle = FlatStyle.Flat;
        UseVisualStyleBackColor = false;
    }

    protected override void OnMouseEnter(EventArgs e) { hot = true; Invalidate(); base.OnMouseEnter(e); }
    protected override void OnMouseLeave(EventArgs e) { hot = false; down = false; Invalidate(); base.OnMouseLeave(e); }
    protected override void OnMouseDown(MouseEventArgs e) { down = true; Invalidate(); base.OnMouseDown(e); }
    protected override void OnMouseUp(MouseEventArgs e) { down = false; Invalidate(); base.OnMouseUp(e); }
    protected override void OnEnabledChanged(EventArgs e) { Invalidate(); base.OnEnabledChanged(e); }
    protected override void OnGotFocus(EventArgs e) { Invalidate(); base.OnGotFocus(e); }
    protected override void OnLostFocus(EventArgs e) { Invalidate(); base.OnLostFocus(e); }

    protected override void OnPaint(PaintEventArgs e)
    {
        Graphics g = e.Graphics;
        Color back = Parent != null ? Parent.BackColor : Theme.Panel;
        g.Clear(back);
        g.SmoothingMode = SmoothingMode.AntiAlias;
        Color fill = Fill, border = hot ? (Border == Theme.Line ? Theme.Hover : Theme.Mix(Border, Color.White, .15)) : Border, fore = Fore;
        if (Focused && Border == Theme.Line) border = Theme.Accent;
        if (down) fill = Theme.Mix(fill, Color.Black, .2);
        if (!Enabled) { fill = Theme.Mix(back, fill, .45); border = Theme.Mix(back, border, .45); fore = Theme.Mix(back, fore, .45); }
        Rectangle r = new Rectangle(0, 0, Width - 1, Height - 1);
        using (GraphicsPath p = Theme.Round(r, 6))
        using (SolidBrush b = new SolidBrush(fill))
        using (Pen pen = new Pen(border))
        {
            g.FillPath(b, p);
            g.DrawPath(pen, p);
        }
        TextRenderer.DrawText(g, Text, Font, ClientRectangle, fore,
            TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix);
    }
}

class DarkCheck : CheckBox
{
    public DarkCheck()
    {
        SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.ResizeRedraw, true);
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        Graphics g = e.Graphics;
        Color back = Parent != null ? Parent.BackColor : Theme.Panel;
        g.Clear(back);
        g.SmoothingMode = SmoothingMode.AntiAlias;
        Rectangle box = new Rectangle(1, (Height - 14) / 2, 14, 14);
        Color fill = Checked ? Theme.Accent : Theme.Panel2, border = Checked ? Theme.Accent : Theme.Hover, fore = Theme.Text;
        if (!Enabled) { fill = Theme.Mix(back, fill, .45); border = Theme.Mix(back, border, .45); fore = Theme.Mix(back, fore, .45); }
        using (GraphicsPath p = Theme.Round(box, 3))
        using (SolidBrush b = new SolidBrush(fill))
        using (Pen pen = new Pen(border))
        {
            g.FillPath(b, p);
            g.DrawPath(pen, p);
        }
        if (Checked)
            using (Pen w = new Pen(Color.White, 2f) { StartCap = LineCap.Round, EndCap = LineCap.Round, LineJoin = LineJoin.Round })
                g.DrawLines(w, new Point[] { new Point(box.X + 3, box.Y + 7), new Point(box.X + 6, box.Y + 10), new Point(box.X + 11, box.Y + 4) });
        if (Focused) using (Pen f = new Pen(Theme.Accent)) g.DrawRectangle(f, 0, 0, 16, Height - 1);
        TextRenderer.DrawText(g, Text, Font, new Rectangle(20, 0, Width - 20, Height), fore,
            TextFormatFlags.Left | TextFormatFlags.VerticalCenter | TextFormatFlags.NoPrefix | TextFormatFlags.EndEllipsis);
    }

    // The built-in measure does not know about the box drawn here, and cuts the text short.
    public override Size GetPreferredSize(Size proposed)
    {
        Size t = TextRenderer.MeasureText(Text, Font, new Size(int.MaxValue, int.MaxValue), TextFormatFlags.NoPrefix | TextFormatFlags.NoPadding);
        return new Size(22 + t.Width + 4, Math.Max(20, t.Height + 4));
    }

    protected override void OnGotFocus(EventArgs e) { Invalidate(); base.OnGotFocus(e); }
    protected override void OnLostFocus(EventArgs e) { Invalidate(); base.OnLostFocus(e); }
    protected override void OnEnabledChanged(EventArgs e) { Invalidate(); base.OnEnabledChanged(e); }
}

// Tabs like the page's buttons: outlined, the one in front filled with a blue edge.
class DarkTabs : TabControl
{
    public DarkTabs()
    {
        SetStyle(ControlStyles.UserPaint | ControlStyles.AllPaintingInWmPaint | ControlStyles.OptimizedDoubleBuffer | ControlStyles.ResizeRedraw, true);
        SizeMode = TabSizeMode.Fixed;
        ItemSize = new Size(116, 28);
    }

    protected override void OnPaint(PaintEventArgs e)
    {
        Graphics g = e.Graphics;
        g.Clear(Theme.Panel);
        g.SmoothingMode = SmoothingMode.AntiAlias;
        for (int i = 0; i < TabCount; i++)
        {
            Rectangle r = GetTabRect(i);
            r = new Rectangle(r.X, r.Y + 1, r.Width - 6, r.Height - 4);
            bool on = i == SelectedIndex;
            using (GraphicsPath p = Theme.Round(r, 6))
            using (SolidBrush b = new SolidBrush(on ? Theme.Panel2 : Theme.Panel))
            using (Pen pen = new Pen(on ? Theme.Accent : Theme.Line))
            {
                g.FillPath(b, p);
                g.DrawPath(pen, p);
            }
            TextRenderer.DrawText(g, TabPages[i].Text, Font, r, Theme.Text,
                TextFormatFlags.HorizontalCenter | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix);
        }
    }
}

// A list drawn in the page's colors.
class DarkList : ListView
{
    public DarkList()
    {
        OwnerDraw = true;
        DoubleBuffered = true;
        BorderStyle = BorderStyle.None;
        BackColor = Theme.Panel;
        ForeColor = Theme.Text;
    }

    protected override void OnDrawColumnHeader(DrawListViewColumnHeaderEventArgs e)
    {
        using (SolidBrush b = new SolidBrush(Theme.Panel)) e.Graphics.FillRectangle(b, e.Bounds);
        using (Pen p = new Pen(Theme.Line)) e.Graphics.DrawLine(p, e.Bounds.Left, e.Bounds.Bottom - 1, e.Bounds.Right, e.Bounds.Bottom - 1);
        TextRenderer.DrawText(e.Graphics, e.Header.Text, Font, new Rectangle(e.Bounds.X + 6, e.Bounds.Y, e.Bounds.Width - 8, e.Bounds.Height), Theme.Muted,
            TextFormatFlags.Left | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix);
    }

    protected override void OnDrawItem(DrawListViewItemEventArgs e) { }   // the cells are drawn one by one

    protected override void OnDrawSubItem(DrawListViewSubItemEventArgs e)
    {
        Rectangle r = e.Bounds;
        if (e.ColumnIndex == 0) r = new Rectangle(r.X, r.Y, Columns[0].Width, r.Height);   // the first cell may report the whole row
        bool sel = e.Item.Selected;
        Color back = sel ? Theme.Sel : (e.Item.BackColor != BackColor ? e.Item.BackColor : BackColor);
        using (SolidBrush b = new SolidBrush(back)) e.Graphics.FillRectangle(b, r);
        using (Pen p = new Pen(Theme.Line)) e.Graphics.DrawLine(p, r.Left, r.Bottom - 1, r.Right, r.Bottom - 1);
        if (sel && e.ColumnIndex == 0)
            using (SolidBrush a = new SolidBrush(Theme.Accent)) e.Graphics.FillRectangle(a, r.X, r.Y, 3, r.Height);
        TextRenderer.DrawText(e.Graphics, e.SubItem.Text, Font, new Rectangle(r.X + 6, r.Y, r.Width - 8, r.Height), Theme.Text,
            TextFormatFlags.Left | TextFormatFlags.VerticalCenter | TextFormatFlags.EndEllipsis | TextFormatFlags.NoPrefix);
    }
}
