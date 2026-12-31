using System;
using System.Diagnostics;
using System.IO;
using System.Linq;
using PathShape = System.Windows.Shapes.Path;
using System.Reflection;
using System.Runtime.InteropServices;
using System.Threading;
using System.Windows;
using System.Windows.Controls;
using System.Windows.Input;
using System.Windows.Interop;
using System.Windows.Markup;
using System.Windows.Media;
using System.Windows.Media.Animation;
using System.Windows.Media.Imaging;

namespace ShipSetup {
    internal sealed class Wizard {
        readonly Window window;
        readonly TextBox location;
        readonly TextBlock hint;
        readonly CheckBox desktop;
        readonly bool motion = SystemParameters.ClientAreaAnimation;
        bool busy, installed;
        string destination;

        T Find<T>(string name) where T : FrameworkElement { return (T)window.FindName(name); }

        [STAThread]
        static int Main() {
            try {
                using (var mutex = new Mutex(false, @"Local\ShipSetup-" + Product.Id)) {
                    try {
                        if (!mutex.WaitOne(0)) {
                            MessageBox.Show("已有安装窗口，请切回该窗口继续。", Product.Name);
                            return 1;
                        }
                    } catch (AbandonedMutexException) {}
                    try {
                        var wizard = new Wizard();
                        wizard.window.ShowDialog();
                        return wizard.installed ? 0 : 2;
                    } finally { mutex.ReleaseMutex(); }
                }
            } catch (Exception e) {
                MessageBox.Show(Package.Problem(e), Product.Name, MessageBoxButton.OK, MessageBoxImage.Warning);
                return 1;
            }
        }

        internal Wizard() {
            var assembly = Assembly.GetExecutingAssembly();
            using (var data = assembly.GetManifestResourceStream("Wizard.xaml"))
                window = (Window)XamlReader.Load(data);
            var logo = Find<Image>("Parcel");
            using (var icon = assembly.GetManifestResourceStream("parcel.ico")) {
                var reader = new IconBitmapDecoder(icon, BitmapCreateOptions.PreservePixelFormat, BitmapCacheOption.OnLoad);
                logo.Source = reader.Frames.OrderByDescending(f => f.PixelWidth).First();
                window.Icon = logo.Source;
            }
            window.Title = Product.Name + " · 安装";
            Find<TextBlock>("Edition").Text = "普通版   ·   Windows x64   ·   v" + Product.Version;
            Find<TextBlock>("Capacity").Text = "需要 " + Math.Ceiling(Product.Size / 1048576.0 + 1) + " MB";
            location = Find<TextBox>("Location");
            hint = Find<TextBlock>("Hint");
            desktop = Find<CheckBox>("Desktop");
            location.Text = Install.DefaultPath();
            location.CaretIndex = location.Text.Length;
            var originalHint = hint.Text;
            var ink = hint.Foreground;
            location.TextChanged += delegate { hint.Text = originalHint; hint.Foreground = ink; hint.ToolTip = null; };
            Find<Button>("Primary").Click += delegate {
                if (installed) Open(true);
                else if (!busy) Begin();
            };
            Find<Button>("Browse").Click += delegate {
                try {
                    string path = FolderPicker.Choose(new WindowInteropHelper(window).Handle);
                    if (path != null) {
                        location.Text = Install.SelectedFolder(path);
                        location.CaretIndex = location.Text.Length;
                        location.Focus();
                    }
                } catch (Exception e) { Error(e); }
            };
            Find<Button>("CloseButton").Click += delegate { window.Close(); };
            Find<Button>("Cancel").Click += delegate { window.Close(); };
            Find<Button>("OpenFolder").Click += delegate { Open(false); };
            window.Closing += delegate(object sender, System.ComponentModel.CancelEventArgs e) { e.Cancel = busy; };
            window.PreviewKeyDown += delegate(object sender, KeyEventArgs e) {
                if (e.Key == Key.Escape && !busy) window.Close();
            };
            Find<Grid>("Caption").MouseLeftButtonDown += delegate { window.DragMove(); };
            if (motion) {
                var lift = new DoubleAnimation(3, -4, TimeSpan.FromSeconds(2.2)) {
                    AutoReverse = true, RepeatBehavior = RepeatBehavior.Forever,
                    EasingFunction = new SineEase { EasingMode = EasingMode.EaseInOut }
                };
                logo.RenderTransform.BeginAnimation(TranslateTransform.YProperty, lift);
            }
        }

        void Error(Exception e) {
            hint.Foreground = Brushes.Firebrick;
            hint.Text = Package.Problem(e);
            hint.ToolTip = hint.Text;
        }

        void Busy(bool value) {
            busy = value;
            foreach (var name in new[] { "Primary", "CloseButton", "Cancel" })
                Find<Button>(name).IsEnabled = !value;
            Find<Grid>("ProgressArea").Visibility = busy ? Visibility.Visible : Visibility.Collapsed;
            Find<Grid>("Chooser").Visibility = busy || installed ? Visibility.Collapsed : Visibility.Visible;
            desktop.Visibility = busy || installed ? Visibility.Collapsed : Visibility.Visible;
            Find<PathShape>("Arrow").Visibility = busy ? Visibility.Collapsed : Visibility.Visible;
            Find<TextBlock>("ActionLabel").Text = busy ? "正在安装…" : installed ? "立即启动" : "立即安装";
            Find<TextBlock>("Section").Text = busy ? "正在安装" : installed ? "已安装到" : "安装位置";
        }

        void Update(int percent) {
            Find<TextBlock>("Capacity").Text = percent + "%";
            hint.Text = percent < 12 ? "正在校验安装包…" : percent < 93 ? "正在写入程序文件…" : "正在创建快捷方式…";
            var bar = Find<Border>("Bar").RenderTransform;
            bar.BeginAnimation(ScaleTransform.ScaleXProperty,
                new DoubleAnimation(percent / 100.0, TimeSpan.FromMilliseconds(motion ? 140 : 0)));
        }

        void Begin() {
            try { destination = Package.Destination(location.Text); }
            catch (Exception e) { Error(e); return; }
            bool shortcut = desktop.IsChecked == true;
            string size = Find<TextBlock>("Capacity").Text;
            hint.ToolTip = null;
            hint.Foreground = Find<TextBlock>("Edition").Foreground;
            Busy(true);
            Update(0);
            var worker = new Thread(new ThreadStart(delegate {
                try {
                    Install.Run(destination, shortcut, delegate(int p) {
                        window.Dispatcher.BeginInvoke(new Action(delegate { Update(p); }));
                    });
                    window.Dispatcher.BeginInvoke(new Action(Complete));
                } catch (Exception e) {
                    window.Dispatcher.BeginInvoke(new Action(delegate {
                        Busy(false);
                        Find<TextBlock>("Capacity").Text = size;
                        Error(e);
                    }));
                }
            }));
            worker.SetApartmentState(ApartmentState.STA);
            worker.Start();
        }

        void Complete() {
            installed = true;
            Busy(false);
            Find<TextBlock>("Heading").Text = "安装完成";
            Find<Button>("Cancel").Content = "完成";
            Find<Button>("OpenFolder").Visibility = Visibility.Visible;
            Find<TextBlock>("Capacity").Text = "";
            var path = Find<TextBlock>("InstalledPath");
            path.Text = destination;
            path.ToolTip = destination;
            path.Visibility = Visibility.Visible;
            hint.Text = "首次登录时，点击「服务器」填写你的服务地址。";
            if (motion) {
                var logo = Find<Image>("Parcel");
                logo.RenderTransform.BeginAnimation(TranslateTransform.YProperty,
                    new DoubleAnimation(-15, 0, TimeSpan.FromMilliseconds(500)) {
                        EasingFunction = new BackEase { EasingMode = EasingMode.EaseOut }
                    });
            }
        }

        void Open(bool run) {
            try {
                var info = run ? new ProcessStartInfo(Path.Combine(destination, Product.Exe)) :
                    new ProcessStartInfo(destination);
                info.WorkingDirectory = destination;
                info.UseShellExecute = !run;
                using (Process.Start(info)) {}
                if (run) window.Close();
            } catch (Exception e) { Error(e); }
        }
    }

    // Use the Explorer folder picker with a path bar, keyboard navigation and New Folder.
    internal static class FolderPicker {
        [ComImport, Guid("DC1C5A9C-E88A-4DDE-A5A1-60F82A20AEF7")]
        class OpenDialog {}

        [ComImport, Guid("D57C7288-D4AD-4768-BE02-9D969532D960"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        interface IOpenDialog {
            [PreserveSig] int Show(IntPtr owner);
            void SetFileTypes(uint count, IntPtr specs);
            void SetFileTypeIndex(uint index);
            void GetFileTypeIndex(out uint index);
            void Advise(IntPtr events, out uint cookie);
            void Unadvise(uint cookie);
            void SetOptions(uint flags);
            void GetOptions(out uint flags);
            void SetDefaultFolder(IntPtr item);
            void SetFolder(IntPtr item);
            void GetFolder(out IntPtr item);
            void GetCurrentSelection(out IntPtr item);
            void SetFileName([MarshalAs(UnmanagedType.LPWStr)] string name);
            void GetFileName(out IntPtr name);
            void SetTitle([MarshalAs(UnmanagedType.LPWStr)] string title);
            void SetOkButtonLabel([MarshalAs(UnmanagedType.LPWStr)] string label);
            void SetFileNameLabel([MarshalAs(UnmanagedType.LPWStr)] string label);
            void GetResult(out IShellItem item);
        }
        [ComImport, Guid("43826D1E-E718-42EE-BC55-A1E261C37BFE"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        interface IShellItem {
            void BindToHandler(IntPtr context, ref Guid handler, ref Guid iid, out IntPtr result);
            void GetParent(out IShellItem item);
            void GetDisplayName(uint type, [MarshalAs(UnmanagedType.LPWStr)] out string name);
        }
        internal static string Choose(IntPtr owner) {
            var dialog = (IOpenDialog)new OpenDialog();
            IShellItem folder = null;
            try {
                uint flags;
                dialog.GetOptions(out flags);
                dialog.SetOptions(flags | 0x20 | 0x40 | 0x800 | 0x02000000);
                dialog.SetTitle("选择安装位置，将在其中创建 " + Product.Id + " 文件夹");
                int result = dialog.Show(owner);
                if (result == unchecked((int)0x800704C7)) return null;
                Marshal.ThrowExceptionForHR(result);
                dialog.GetResult(out folder);
                string path;
                folder.GetDisplayName(0x80058000, out path);
                return path;
            } finally {
                if (folder != null) Marshal.FinalReleaseComObject(folder);
                Marshal.FinalReleaseComObject(dialog);
            }
        }
    }
}
