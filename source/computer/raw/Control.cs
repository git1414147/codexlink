using System;
using System.IO;
using System.IO.Compression;
using System.Text;
using System.Drawing;
using System.Drawing.Imaging;
using System.Windows.Forms;
using System.Threading;
using System.Diagnostics;
using System.Globalization;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Security.Cryptography;

class ControlWindow : Form {
    readonly Label status = new Label();
    readonly Button allow = new Button();
    readonly string[] config;
    volatile bool stopping;
    FileStream usb;
    uint seq;
    string code;
    Process ssh;
    Stream stdout;
    readonly byte[] fromSsh = new byte[470];
    IAsyncResult reading;
    IntPtr job;
    [DllImport("kernel32.dll")] static extern IntPtr CreateJobObject(IntPtr attr,string name);
    [DllImport("kernel32.dll")] static extern bool SetInformationJobObject(IntPtr job,int cls, IntPtr data,uint size);
    [DllImport("kernel32.dll")] static extern bool AssignProcessToJobObject(IntPtr job,IntPtr process);
    [DllImport("kernel32.dll")] static extern bool CloseHandle(IntPtr handle);
    [DllImport("user32.dll")] static extern void mouse_event(uint f,uint dx,uint dy,uint data,UIntPtr extra);
    [DllImport("user32.dll")] static extern bool SetProcessDPIAware();

    ControlWindow(string[] cfg) {
        config=cfg; Text="CodexLink · USB 电脑控制"; Width=490; Height=210;
        StartPosition=FormStartPosition.CenterScreen; FormBorderStyle=FormBorderStyle.FixedDialog; MaximizeBox=false;
        status.SetBounds(20,18,435,75); status.Text=cfg[1]=="windows7" ?
            "允许 CodexLink 通过 USB 查看并操作当前桌面？关闭此窗口即可结束控制。" :
            "允许 CodexLink 通过 USB 操作当前桌面和当前账户的终端？关闭此窗口即可结束控制。";
        allow.Text="允许控制";allow.SetBounds(235,105,98,32);
        Button cancel=new Button();cancel.Text="关闭";cancel.SetBounds(345,105,98,32);
        Controls.Add(status);Controls.Add(allow);Controls.Add(cancel);
        cancel.Click+=delegate{Close();};
        allow.Click+=delegate{allow.Enabled=false;status.Text="正在打开 USB 接口…";Thread t=new Thread(Work);t.IsBackground=true;t.SetApartmentState(ApartmentState.STA);t.Start();};
        FormClosing+=delegate{stopping=true;if(job!=IntPtr.Zero){CloseHandle(job);job=IntPtr.Zero;}};
    }
    void ShowStatus(string message) {
        if (!stopping && IsHandleCreated) BeginInvoke((MethodInvoker)delegate{status.Text=message;});
    }
    static string Hex(byte[] bytes){return BitConverter.ToString(bytes).Replace("-","").ToLowerInvariant();}
    static string NewCode(){
        { RandomNumberGenerator rand=RandomNumberGenerator.Create();
            var b=new byte[4];uint n;do{rand.GetBytes(b);n=BitConverter.ToUInt32(b,0);}while(n>=4294000000U);
            return (n%1000000).ToString("D6",CultureInfo.InvariantCulture);
        }
    }
    byte[] Round(byte op,byte[] data,out byte action){
        byte[] frame=new byte[513];frame[1]=67;frame[2]=76;frame[3]=1;frame[4]=op;
        Buffer.BlockCopy(BitConverter.GetBytes(++seq),0,frame,5,4);
        int prefix=op==10?0:32;
        if(prefix!=0)Buffer.BlockCopy(Encoding.ASCII.GetBytes(config[0]),0,frame,11,32);
        if(data.Length+prefix>502)throw new IOException("USB 消息过长");
        Buffer.BlockCopy(BitConverter.GetBytes((ushort)(data.Length+prefix)),0,frame,9,2);
        Buffer.BlockCopy(data,0,frame,11+prefix,data.Length);
        IAsyncResult w=usb.BeginWrite(frame,0,513,null,null);UsbHid.Wait(w,"write");usb.EndWrite(w);
        IAsyncResult r=usb.BeginRead(frame,0,513,null,null);UsbHid.Wait(r,"read");
        if(usb.EndRead(r)!=513 || frame[1]!=67 || frame[2]!=76 || frame[3]!=1 || BitConverter.ToUInt32(frame,5)!=seq)throw new IOException("USB 响应无效");
        action=frame[4];int len=BitConverter.ToUInt16(frame,9);if(len>502)throw new IOException("USB 消息无效");
        byte[] result=new byte[len];Buffer.BlockCopy(frame,11,result,0,len);return result;
    }
    void Work(){
        try{
            using(usb=new FileStream(UsbHid.OpenDataInterface(),FileAccess.ReadWrite,513,true)){
                code=NewCode();string digest;
                using(SHA256 hash=SHA256.Create())digest=Hex(hash.ComputeHash(Encoding.ASCII.GetBytes(config[0]+code)));
                byte[] hello=Encoding.ASCII.GetBytes(config[0]+" "+digest);byte op;
                ShowStatus("请在 CodexLink 管理页输入配对码    "+code+"\r\n\r\n等待确认中。");
                do{
                    var a=Round(10,hello,out op);
                    if(op==20 && Encoding.ASCII.GetString(a)==code)break;
                    if(op==0)throw new IOException("配对已过期，请重新开始。");
                    Thread.Sleep(180);
                }while(!stopping);
                if(stopping)return;
                var payload=Round(16,new byte[0],out op);
                if(op==0)throw new IOException("配对已结束");
                ShowStatus("已通过 USB 连接 · "+Environment.UserName+"\r\n\r\n关闭此窗口即可立即结束控制。");
                while(!stopping && op!=0){
                    byte next=11;byte[] outgoing=new byte[0];
                    if(op==27){StopSsh();StartSsh();}
                    if(op==26)StopSsh();
                    if(op==25 && ssh!=null){ssh.StandardInput.BaseStream.Write(payload,0,payload.Length);ssh.StandardInput.BaseStream.Flush();}
                    if(op==21){Desktop(Encoding.UTF8.GetString(payload));}
                    if(ssh!=null && reading!=null && reading.IsCompleted){
                        int n=stdout.EndRead(reading);
                        if(n==0){StopSsh();next=17;}
                        else {outgoing=new byte[n];Buffer.BlockCopy(fromSsh,0,outgoing,0,n);next=15;reading=stdout.BeginRead(fromSsh,0,470,null,null);}
                    }
                    if(next==11)Thread.Sleep(ssh==null?75:4);
                    payload=Round(next,outgoing,out op);
                }
                if(stopping){try{Round(19,new byte[0],out op);}catch(IOException){}}
                ShowStatus("USB 会话已结束，可以关闭此窗口。");
            }
        }catch(Exception e){ShowStatus("连接已结束。"+e.Message);}
        finally{StopSsh();}
    }
    void StartSsh(){
        if(config[1]=="windows7")throw new InvalidOperationException("此版本仅提供桌面控制");
        string path=Path.Combine(AppDomain.CurrentDomain.BaseDirectory,"terminal.exe");
        if(!File.Exists(path)){
            using(Stream resource=Assembly.GetExecutingAssembly().GetManifestResourceStream("terminal.gz"))
            using(var gz=new GZipStream(resource,CompressionMode.Decompress))
            using(Stream f=File.Create(path)){byte[] buf=new byte[32768];int n;while((n=gz.Read(buf,0,buf.Length))>0)f.Write(buf,0,n);}
        }
        ProcessStartInfo p=new ProcessStartInfo(path);p.UseShellExecute=false;p.CreateNoWindow=true;
        p.WorkingDirectory=AppDomain.CurrentDomain.BaseDirectory;p.RedirectStandardInput=true;p.RedirectStandardOutput=true;
        job=CreateJobObject(IntPtr.Zero,null);if(job==IntPtr.Zero)throw new IOException("无法启动会话");
        int size=IntPtr.Size==8?144:112;IntPtr info=Marshal.AllocHGlobal(size);
        try{Marshal.Copy(new byte[size],0,info,size);Marshal.WriteInt32(info,16,0x2000);
            if(!SetInformationJobObject(job,9,info,(uint)size))throw new IOException("无法设置会话退出清理");
        }finally{Marshal.FreeHGlobal(info);}
        ssh=Process.Start(p);
        if(!AssignProcessToJobObject(job,ssh.Handle)){ssh.Kill();throw new IOException("无法隔离终端进程");}
        stdout=ssh.StandardOutput.BaseStream;reading=stdout.BeginRead(fromSsh,0,470,null,null);
    }
    void StopSsh(){
        if(job!=IntPtr.Zero){CloseHandle(job);job=IntPtr.Zero;}
        if(ssh!=null){try{ssh.StandardInput.Close();}catch{}ssh.Dispose();ssh=null;}
        reading=null;
    }
    void Desktop(string request){
        byte op;byte[] data;
        try{
            string[] args=request.Split(new char[]{' '},3);
            Rectangle bounds=Screen.PrimaryScreen.Bounds;
            if(request=="screen"){
                using(Bitmap bmp=new Bitmap(bounds.Width,bounds.Height))
                using(Graphics g=Graphics.FromImage(bmp))
                using(MemoryStream m=new MemoryStream()){
                    g.CopyFromScreen(bounds.Location,Point.Empty,bounds.Size);
                    bmp.Save(m,ImageFormat.Jpeg);data=m.ToArray();
                }
            }else{
                if(args[0]=="click" && args.Length==3){var p=new Point(Convert.ToInt32(args[1]),Convert.ToInt32(args[2]));
                    if(!bounds.Contains(p))throw new ArgumentException("坐标超出桌面范围");
                    Cursor.Position=p;mouse_event(2,0,0,0,UIntPtr.Zero);mouse_event(4,0,0,0,UIntPtr.Zero);
                }else if(args[0]=="key" && args.Length==2){string k=args[1].ToUpperInvariant();
                    if(Array.IndexOf(new string[]{"ENTER","TAB","ESC","BACKSPACE","DELETE","LEFT","RIGHT","UP","DOWN","HOME","END","PGUP","PGDN","F5"},k)<0)throw new ArgumentException("不支持该按键");
                    SendKeys.SendWait("{"+k+"}");
                }else if(request.StartsWith("text ")){foreach(char c in request.Substring(5)){string s=c.ToString();SendKeys.SendWait("+^%~()[]{}".IndexOf(c)>=0?"{"+s+"}":s);}}
                else throw new ArgumentException("无效的桌面操作");
                data=new byte[0];
            }
        }catch(Exception e){Round(14,Encoding.UTF8.GetBytes(e.Message),out op);return;}
        for(int i=0;i<data.Length && !stopping;i+=470){int n=Math.Min(470,data.Length-i);byte[] part=new byte[n];Buffer.BlockCopy(data,i,part,0,n);
            Round(12,part,out op);if(op==0)throw new IOException("会话已结束");}
        Round(13,new byte[0],out op);
    }
    [STAThread] static int Main(string[] args){
        Application.EnableVisualStyles();SetProcessDPIAware();
        try{
            string dir=AppDomain.CurrentDomain.BaseDirectory;string cfgPath=Path.Combine(dir,"PAIR.CFG");
            if(args.Length==0){
                string temp=Path.Combine(Path.GetTempPath(),"CodexLink-"+Guid.NewGuid().ToString("N"));
                Directory.CreateDirectory(temp);
                try{
                    string exe=Path.Combine(temp,"CodexLink.exe");File.Copy(Application.ExecutablePath,exe);File.Copy(cfgPath,Path.Combine(temp,"PAIR.CFG"));
                    ProcessStartInfo start=new ProcessStartInfo(exe,"--session");start.WorkingDirectory=temp;start.UseShellExecute=false;
                    using(Process p=Process.Start(start))p.WaitForExit();
                }finally{foreach(string name in new string[]{"CodexLink.exe","PAIR.CFG","terminal.exe"})File.Delete(Path.Combine(temp,name));Directory.Delete(temp);}
                return 0;
            }
            if(args.Length!=1 || args[0]!="--session")return 2;
            var cfg=File.ReadAllLines(cfgPath);
            if(cfg.Length!=4 || cfg[0].Length!=32)throw new IOException("配置盘无效，请重新开始。");
            Application.Run(new ControlWindow(cfg));return 0;
        }catch(Exception e){MessageBox.Show(e.Message,"CodexLink",MessageBoxButtons.OK,MessageBoxIcon.Error);return 1;}
    }
}

