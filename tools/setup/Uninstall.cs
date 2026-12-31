using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Reflection;
using System.Windows.Forms;

namespace ShipSetup {
    internal static class Uninstaller {
        // Never accept a removal directory from the command line.
        internal static void Remove(string root) {
            root = Package.Destination(root);
            if (!Package.Same(root, Shell.RegisteredPath()) ||
                !Package.Plain(Path.Combine(root, Product.Uninstaller), false))
                throw new IOException("找不到匹配的安装记录。");
            Package.CheckFiles(root, true);
            var backup = Path.Combine(root, ".remove-" + Guid.NewGuid().ToString("N"));
            var saved = new List<string>();
            Package.CreateDirs(backup);
            try {
                foreach (string name in Package.Files) {
                    var file = Path.Combine(root, name);
                    if (!Package.Plain(file, false)) continue;
                    File.Move(file, Path.Combine(backup, name));
                    saved.Add(name);
                }
                Shell.Unregister(root);
            } catch {
                try {
                    foreach (string name in saved.AsEnumerable().Reverse())
                        File.Move(Path.Combine(backup, name), Path.Combine(root, name));
                } catch {
                    throw new IOException("文件被占用，无法完全恢复。请保留备份：" + backup);
                }
                Package.TrimEmptyDirs(backup);
                throw;
            }
            Package.Discard(backup);
            Package.TrimEmptyDirs(root);
        }

        [STAThread]
        static int Main(string[] args) {
            var title = "卸载" + Product.Name;
            try {
                string root = Package.Destination(Shell.RegisteredPath());
                string installed = Path.Combine(root, Product.Uninstaller);
                string self = Assembly.GetExecutingAssembly().Location;
                if (!Package.Plain(installed, false)) throw new IOException("没有找到已安装的程序。");
                // Release the original EXE before deleting the installed files.
                if (args.Length == 0 && Package.Same(installed, self)) {
                    var copy = Path.Combine(Path.GetTempPath(), "ShipUninstall-" + Guid.NewGuid().ToString("N") + ".exe");
                    File.Copy(self, copy, false);
                    var info = new ProcessStartInfo(copy, "--remove") {
                        WorkingDirectory = Path.GetTempPath(), UseShellExecute = false
                    };
                    using (Process.Start(info)) {}
                    return 0;
                }
                if (args.Length != 1 || args[0] != "--remove" ||
                    !Package.Same(Path.GetDirectoryName(self), Path.GetTempPath().TrimEnd('\\'))) return 1;
                using (var a = File.OpenRead(self))
                using (var b = File.OpenRead(installed))
                    if (Package.Hash(a) != Package.Hash(b)) return 1;
                var question = "确定卸载「" + Product.Name + "」？\n\n" + root +
                    "\n\n将保留服务器设置、账号数据、下载的文件和其他个人文件。";
                if (MessageBox.Show(question, title, MessageBoxButtons.YesNo, MessageBoxIcon.Question,
                        MessageBoxDefaultButton.Button2) != DialogResult.Yes) return 0;
                Remove(root);
                MessageBox.Show("卸载完成，个人数据已保留。", title, MessageBoxButtons.OK, MessageBoxIcon.Information);
                return 0;
            } catch (Exception e) {
                MessageBox.Show(Package.Problem(e), title, MessageBoxButtons.OK, MessageBoxIcon.Warning);
                return 1;
            }
        }
    }
}
