using System;
using System.Collections.Generic;
using System.IO;
using System.Runtime.InteropServices;
using System.Runtime.InteropServices.ComTypes;
using System.Text;
#if !SETUP_TEST
using Microsoft.Win32;
#endif

namespace ShipSetup
{
    internal static class Shell
    {
        static readonly string Owner = "ShipSetup-v1:" + Product.Id;
        // The previous installer used this exact name for the shortcut and description.
        const string PreviousName = "什么寄吧";

        static bool HasConflictingExe(string root)
        {
            foreach (string path in Directory.EnumerateFileSystemEntries(root, "FileStation*.exe"))
                if (!Same(Path.GetFileName(path), Product.Exe)) return true;
            return false;
        }

        static bool Same(string a, string b)
        {
            return String.Equals(a, b, StringComparison.OrdinalIgnoreCase);
        }

        static string DirectoryName(string path)
        {
            if (String.IsNullOrWhiteSpace(path) || Path.GetPathRoot(path).Length < 3)
                throw new ArgumentException("请填写完整的安装路径。");
            string full = Path.GetFullPath(path);
            if (Same(full, Path.GetPathRoot(full)))
                throw new ArgumentException("请在磁盘中选择一个文件夹。");
            return full.TrimEnd('\\', '/');
        }

        static string Command(string root)
        {
            return "\"" + Path.Combine(root, Product.Uninstaller) + "\"";
        }

        static string OwnedPath(string marker, string path, string command)
        {
            if (marker != Owner || String.IsNullOrEmpty(path)) return null;
            try
            {
                string root = DirectoryName(path);
                return Same(root, path) && Same(command, Command(root)) ? root : null;
            }
            catch (ArgumentException) { return null; }
            catch (NotSupportedException) { return null; }
            catch (PathTooLongException) { return null; }
        }

        // Missing is distinct from present but unsafe. Never follow a link
        // when deciding whether a shortcut is safe to replace or remove.
        static bool Exists(string path, bool directory, bool skipUnrelated = false)
        {
            FileAttributes attr;
            try { attr = File.GetAttributes(path); }
            catch (FileNotFoundException) { return false; }
            catch (DirectoryNotFoundException) { return false; }
            if ((attr & FileAttributes.ReparsePoint) != 0 ||
                ((attr & FileAttributes.Directory) != 0) != directory)
            {
                if (skipUnrelated) return false;
                throw new IOException("路径包含链接或文件类型不正确，请检查安装位置和快捷方式。");
            }
            return true;
        }

        static void RequireOwner(bool present, string location, string root)
        {
            if (present && !Same(location, root))
                throw new IOException("检测到不同的安装记录，请先从 Windows 设置中卸载原版本。");
        }

#if SETUP_TEST
        // Deliberately no reference to HKCU or to real Windows shell folders.
        static string TestFolder(string name)
        {
            string home = DirectoryName(Environment.GetEnvironmentVariable("SHIP_SETUP_TEST"));
            if (!Exists(home, true)) throw new DirectoryNotFoundException(home);
            string folder = Path.Combine(home, name);
            if (!Exists(folder, true)) Directory.CreateDirectory(folder);
            return folder;
        }

        static string RegistrationFile()
        {
            return Path.Combine(TestFolder("HKCU"), Product.Id + ".txt");
        }

        static string ReadRegistration(out bool present)
        {
            string path = RegistrationFile();
            present = Exists(path, false);
            if (!present) return null;
            string[] lines = File.ReadAllLines(path);
            return lines.Length < 3 ? null : OwnedPath(lines[0], lines[1], lines[2]);
        }

        static void WriteRegistration(string root)
        {
            bool present;
            string location = ReadRegistration(out present);
            RequireOwner(present, location, root);
            string file = RegistrationFile();
            string temp = file + "." + Guid.NewGuid().ToString("N");
            try
            {
                File.WriteAllLines(temp, new[] { Owner, root, Command(root), Product.Name, Product.Version, Command(root) + ",0" });
                if (present) File.Replace(temp, file, null);
                else File.Move(temp, file);
            }
            finally { if (File.Exists(temp)) File.Delete(temp); }
        }

        static void DeleteRegistration(string root)
        {
            if (Same(RegisteredPath(), root)) File.Delete(RegistrationFile());
        }
#else
        static readonly string KeyName = @"Software\Microsoft\Windows\CurrentVersion\Uninstall\" + Product.Id;

        static string ReadKey(RegistryKey key)
        {
            const RegistryValueOptions raw = RegistryValueOptions.DoNotExpandEnvironmentNames;
            return OwnedPath(key.GetValue("ShipSetupOwner", null, raw) as string,
                             key.GetValue("InstallLocation", null, raw) as string,
                             key.GetValue("UninstallString", null, raw) as string);
        }

        static string ReadRegistration(out bool present)
        {
            using (var key = Registry.CurrentUser.OpenSubKey(KeyName))
            {
                present = key != null;
                return present ? ReadKey(key) : null;
            }
        }

        static void WriteRegistration(string root)
        {
            using (var current = Registry.CurrentUser.OpenSubKey(KeyName, true))
            {
                if (current != null)
                {
                    RequireOwner(true, ReadKey(current), root);
                    var oldName = current.GetValue("DisplayName", null, RegistryValueOptions.DoNotExpandEnvironmentNames);
                    var oldKind = oldName == null ? RegistryValueKind.String : current.GetValueKind("DisplayName");
                    bool rename = (oldName as string) != Product.Name;
                    if (rename) current.SetValue("DisplayName", Product.Name, RegistryValueKind.String);
                    try { current.SetValue("DisplayVersion", Product.Version, RegistryValueKind.String); }
                    catch
                    {
                        if (oldName == null) current.DeleteValue("DisplayName", false);
                        else if (rename) current.SetValue("DisplayName", oldName, oldKind);
                        throw;
                    }
                    return;
                }
            }

            using (var key = Registry.CurrentUser.CreateSubKey(KeyName))
            {
                if (key == null || key.ValueCount != 0 || key.SubKeyCount != 0)
                    throw new IOException("无法创建卸载记录，请检查当前用户的权限。");
                try
                {
                    key.SetValue("DisplayName", Product.Name, RegistryValueKind.String);
                    key.SetValue("DisplayVersion", Product.Version, RegistryValueKind.String);
                    key.SetValue("InstallLocation", root, RegistryValueKind.String);
                    key.SetValue("DisplayIcon", Command(root) + ",0", RegistryValueKind.String);
                    key.SetValue("UninstallString", Command(root), RegistryValueKind.String);
                    key.SetValue("NoModify", 1, RegistryValueKind.DWord);
                    key.SetValue("NoRepair", 1, RegistryValueKind.DWord);
                    key.SetValue("ShipSetupOwner", Owner, RegistryValueKind.String);
                }
                catch
                {
                    Registry.CurrentUser.DeleteSubKey(KeyName, false);
                    throw;
                }
            }
        }

        static void DeleteRegistration(string root)
        {
            if (Same(RegisteredPath(), root)) Registry.CurrentUser.DeleteSubKey(KeyName, false);
        }
#endif

        static string Shortcut(bool desktop, string name)
        {
#if SETUP_TEST
            string folder = TestFolder(desktop ? "Desktop" : "Programs");
#else
            string folder = Environment.GetFolderPath(desktop ? Environment.SpecialFolder.DesktopDirectory
                                                             : Environment.SpecialFolder.Programs);
            if (String.IsNullOrEmpty(folder)) throw new DirectoryNotFoundException("无法访问当前用户的快捷方式目录。");
#endif
            return Path.Combine(folder, name + ".lnk");
        }

        [ComImport, Guid("00021401-0000-0000-C000-000000000046")]
        class ShellLink { }

        // IShellLinkW in vtable order. GetPath with SLGP_RAWPATH does not
        // search for, repair or launch a target that may already be gone.
        [ComImport, Guid("000214F9-0000-0000-C000-000000000046"), InterfaceType(ComInterfaceType.InterfaceIsIUnknown)]
        interface ILink
        {
            void GetPath([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder text, int length, IntPtr data, uint flags);
            void GetIDList(out IntPtr id);
            void SetIDList(IntPtr id);
            void GetDescription([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder text, int length);
            void SetDescription([MarshalAs(UnmanagedType.LPWStr)] string text);
            void GetWorkingDirectory([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder text, int length);
            void SetWorkingDirectory([MarshalAs(UnmanagedType.LPWStr)] string path);
            void GetArguments([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder text, int length);
            void SetArguments([MarshalAs(UnmanagedType.LPWStr)] string args);
            void GetHotkey(out short key);
            void SetHotkey(short key);
            void GetShowCmd(out int cmd);
            void SetShowCmd(int cmd);
            void GetIconLocation([Out, MarshalAs(UnmanagedType.LPWStr)] StringBuilder text, int length, out int index);
            void SetIconLocation([MarshalAs(UnmanagedType.LPWStr)] string path, int index);
            void SetRelativePath([MarshalAs(UnmanagedType.LPWStr)] string path, uint reserved);
            void Resolve(IntPtr window, uint flags);
            void SetPath([MarshalAs(UnmanagedType.LPWStr)] string path);
        }

        static bool OurLink(string path, string root, string name)
        {
            var link = (ILink)new ShellLink();
            try
            {
                ((IPersistFile)link).Load(path, 0);
                var text = new StringBuilder(32768);
                link.GetPath(text, text.Capacity, IntPtr.Zero, 4);
                if (!Same(text.ToString(), Path.Combine(root, Product.Exe))) return false;
                link.GetArguments(text.Clear(), text.Capacity);
                if (text.Length != 0) return false;
                link.GetDescription(text.Clear(), text.Capacity);
                if (text.ToString() != name) return false;
                link.GetWorkingDirectory(text.Clear(), text.Capacity);
                if (!Same(text.ToString(), root)) return false;
                int index;
                link.GetIconLocation(text.Clear(), text.Capacity, out index);
                return index == 0 && Same(text.ToString(), Path.Combine(root, Product.Uninstaller));
            }
            catch (COMException) { return false; }
            catch (IOException) { return false; }
            catch (ArgumentException) { return false; }
            finally { Marshal.FinalReleaseComObject(link); }
        }

        static void CreateLink(string path, string root)
        {
            string temp = Path.Combine(Path.GetDirectoryName(path), Guid.NewGuid().ToString("N") + ".lnk");
            try
            {
                var link = (ILink)new ShellLink();
                try
                {
                    link.SetPath(Path.Combine(root, Product.Exe));
                    link.SetWorkingDirectory(root);
                    link.SetIconLocation(Path.Combine(root, Product.Uninstaller), 0);
                    link.SetDescription(Product.Name);
                    ((IPersistFile)link).Save(temp, true);
                }
                finally { Marshal.FinalReleaseComObject(link); }
                if (!OurLink(temp, root, Product.Name)) throw new IOException("无法确认新建的快捷方式，请检查文件夹权限。");
                File.Move(temp, path);
            }
            finally { if (File.Exists(temp)) File.Delete(temp); }
        }

        static void SetLink(bool desktop, string name, string root, bool wanted, Stack<Action> undo)
        {
            string path = Shortcut(desktop, name);
            if (!Exists(path, false, !wanted))
            {
                if (!wanted) return;
                CreateLink(path, root);
                undo.Push(delegate { if (Exists(path, false) && OurLink(path, root, name)) File.Delete(path); });
                return;
            }
            if (!OurLink(path, root, name))
            {
                if (wanted) throw new IOException("已存在同名快捷方式，请先将它移走或重命名。" + path);
                return;
            }
            if (wanted) return;
            byte[] previous = File.ReadAllBytes(path);
            File.Delete(path);
            undo.Push(delegate {
                using (var file = File.Open(path, FileMode.CreateNew, FileAccess.Write, FileShare.None))
                    file.Write(previous, 0, previous.Length);
            });
        }

        static void Apply(string root, bool installing, bool desktop)
        {
            bool present;
            string location = ReadRegistration(out present);
            if (installing) RequireOwner(present, location, root);
            var undo = new Stack<Action>(4);
            try
            {
                SetLink(false, Product.Name, root, installing, undo);
                SetLink(true, Product.Name, root, installing && desktop, undo);
                if (Same(location, root))
                {
                    SetLink(false, PreviousName, root, false, undo);
                    SetLink(true, PreviousName, root, false, undo);
                }
                // Commit the registration last so shortcut failures leave it intact.
                if (installing) WriteRegistration(root);
                else DeleteRegistration(root);
            }
            catch (Exception failure)
            {
                var errors = new List<Exception> { failure };
                while (undo.Count != 0)
                {
                    try { undo.Pop()(); }
                    catch (Exception rollback) { errors.Add(rollback); }
                }
                if (errors.Count > 1) throw new AggregateException(errors);
                throw;
            }
        }

        internal static string RegisteredPath()
        {
            bool present;
            return ReadRegistration(out present);
        }

        internal static void Register(string root, bool desktop)
        {
            root = DirectoryName(root);
            if (!Exists(root, true) || !Exists(Path.Combine(root, Product.Exe), false) ||
                !Exists(Path.Combine(root, Product.Uninstaller), false) || HasConflictingExe(root))
                throw new IOException("安装文件不完整或目录中包含其他版本。");
            Apply(root, true, desktop);
        }

        internal static void Unregister(string root)
        {
            Apply(DirectoryName(root), false, false);
        }
    }
}
