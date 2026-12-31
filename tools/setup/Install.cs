using System;
using System.Collections.Generic;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Reflection;

namespace ShipSetup {
    internal static class Install {
        internal static string DefaultPath() {
            return Shell.RegisteredPath() ?? Path.Combine(
                Environment.GetFolderPath(Environment.SpecialFolder.LocalApplicationData), "Programs", Product.Id);
        }

        internal static string SelectedFolder(string folder) {
            var current = Shell.RegisteredPath();
            if (Package.Same(folder, current) || Package.Same(new DirectoryInfo(folder).Name, Product.Id))
                return folder;
            return Path.Combine(folder, Product.Id);
        }

        static Stream Resource(string name) {
            var data = Assembly.GetExecutingAssembly().GetManifestResourceStream(name);
            if (data == null) throw new InvalidDataException();
            return data;
        }

        static void Unpack(string dir, Action<int> report) {
            Package.CreateDirs(dir);
            using (var data = Resource("payload.zip")) {
                if (Package.Hash(data) != Product.ZipHash) throw new InvalidDataException();
                report(12);
                data.Position = 0;
                var expected = new HashSet<string>(Product.Files, StringComparer.Ordinal);
                long done = 0;
                using (var zip = new ZipArchive(data, ZipArchiveMode.Read)) {
                    foreach (var entry in zip.Entries) {
                        if (!expected.Remove(entry.FullName) || entry.Length <= 0 ||
                            entry.Length > Product.Size - done) throw new InvalidDataException();
                        using (var file = File.Open(Path.Combine(dir, entry.FullName), FileMode.CreateNew, FileAccess.Write))
                        using (var source = entry.Open()) {
                            source.CopyTo(file);
                            if (file.Length != entry.Length) throw new InvalidDataException();
                        }
                        done += entry.Length;
                        report(12 + (int)(done * 75 / Product.Size));
                    }
                }
                if (done != Product.Size || expected.Count != 0) throw new InvalidDataException();
            }
            using (var data = Resource("uninstall.exe"))
            using (var file = File.Open(Path.Combine(dir, Product.Uninstaller), FileMode.CreateNew, FileAccess.Write))
                data.CopyTo(file);
            Package.CheckFiles(dir, false, staged: true);
        }

        static bool CheckDestination(string root) {
            string current = Shell.RegisteredPath();
            if (current != null && !Package.Same(current, root))
                throw new IOException("已在其他目录安装，请先从 Windows 设置卸载原安装，或使用原目录重新安装。");
            if (!Package.Plain(root, true) || !Directory.EnumerateFileSystemEntries(root).Any()) return false;
            if (current == null || !Package.Plain(Path.Combine(root, Product.Uninstaller), false))
                throw new IOException("这个文件夹里已有其他文件，请选择空文件夹或新建一个目录。");
            Package.CheckFiles(root, false);
            return true;
        }

        // Staging, backup and target share a volume. No registered install points
        // into the staging folder, and the client executable is published last.
        internal static void Run(string input, bool desktop, Action<int> report) {
            var root = Package.Destination(input);
            bool existed = Package.Plain(root, true);
            bool repair = CheckDestination(root);
            if (new DriveInfo(root.Substring(0, 3)).AvailableFreeSpace < Product.Size + 1048576)
                throw new IOException("此磁盘可用空间不足，请选择其他目录。");
            var stage = Path.Combine(root, ".new-" + Guid.NewGuid().ToString("N"));
            var backup = Path.Combine(root, ".old-" + Guid.NewGuid().ToString("N"));
            var saved = new List<string>();
            var placed = new List<string>();
            var made = new List<string>();
            bool preserve = false;
            bool complete = false;
            try {
                report(2);
                Unpack(stage, report);
                if (!Package.Same(root, Package.Destination(root))) throw new IOException("安装路径已变化。");
                if (repair) {
                    Package.CheckFiles(root, false);
                    Package.CreateDirs(backup);
                    foreach (var file in Package.Files) {
                        var path = Path.Combine(root, file);
                        if (!Package.Plain(path, false)) continue;
                        File.Move(path, Path.Combine(backup, file));
                        saved.Add(file);
                    }
                }
                foreach (var name in Package.Dirs) {
                    var dir = Path.Combine(root, name);
                    if (!Package.Plain(dir, true)) {
                        Directory.CreateDirectory(dir);
                        made.Add(dir);
                    }
                }
                foreach (var file in Package.Files.OrderBy(n => n == Product.Exe)) {
                    File.Move(Path.Combine(stage, file), Path.Combine(root, file));
                    placed.Add(file);
                }
                report(93);
                Shell.Register(root, desktop);
                complete = true;
            } catch {
                try {
                    foreach (var file in placed.AsEnumerable().Reverse()) File.Delete(Path.Combine(root, file));
                    foreach (var file in saved.AsEnumerable().Reverse())
                        File.Move(Path.Combine(backup, file), Path.Combine(root, file));
                    foreach (var dir in made.AsEnumerable().Reverse()) Package.RemoveEmpty(dir);
                } catch {
                    preserve = true;
                    throw new IOException("安装中断，原文件未能完全恢复。请保留目录中的备份：" + backup);
                }
                throw;
            } finally {
                Package.Discard(stage);
                if (!preserve) Package.Discard(backup);
                if (!existed && !complete) Package.RemoveEmpty(root);
            }
            report(100);
        }
    }
}
