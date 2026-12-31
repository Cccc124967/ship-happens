using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.Linq;
using System.Security.Cryptography;
using System.Text.RegularExpressions;

namespace ShipSetup {
    // Both programs use only the names frozen from the verified single-edition ZIP.
    internal static class Package {
        internal static readonly string[] Dirs = { "licenses", "licenses/ffmpeg", "licenses/pdfium" };
        internal static readonly string[] Files = Product.Files.Concat(new[] { Product.Uninstaller }).ToArray();

        internal static string Hash(Stream stream) {
            using (var sha = SHA256.Create())
                return BitConverter.ToString(sha.ComputeHash(stream)).Replace("-", "");
        }

        internal static bool Same(string a, string b) {
            return string.Equals(a, b, StringComparison.OrdinalIgnoreCase);
        }

        internal static bool Plain(string path, bool directory) {
            FileAttributes attrs;
            try { attrs = File.GetAttributes(path); }
            catch (DirectoryNotFoundException) { return false; }
            catch (FileNotFoundException) { return false; }
            if ((attrs & FileAttributes.ReparsePoint) != 0 || directory != ((attrs & FileAttributes.Directory) != 0))
                throw new IOException("路径包含链接或文件类型不匹配，请换一个本地目录。");
            return true;
        }

        internal static string Destination(string input) {
            var path = (input ?? "").Trim().Replace('/', '\\').TrimEnd('\\');
            if (!Regex.IsMatch(path, @"\A[A-Za-z]:\\[^:]+\z") || path.Length > 156)
                throw new IOException("请选择本地磁盘中的文件夹，路径最多 156 个字符。");
            foreach (string part in path.Substring(3).Split('\\')) {
                if (part.Length == 0 || part.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0 ||
                    part.EndsWith(".") || part.EndsWith(" ") ||
                    Regex.IsMatch(part, @"^(CON|AUX|PRN|NUL|COM[0-9]|LPT[0-9])(\.|$)", RegexOptions.IgnoreCase))
                    throw new IOException("安装路径包含无效的文件夹名称。");
            }
            if (!Same(Path.GetFullPath(path), path))
                throw new IOException("请填写完整的安装路径。");
            var drive = new DriveInfo(path.Substring(0, 3));
            if (!drive.IsReady || (drive.DriveType != DriveType.Fixed && drive.DriveType != DriveType.Removable))
                throw new IOException("请选择已连接的本地磁盘。");
            for (var d = new DirectoryInfo(path); d != null; d = d.Parent)
                Plain(d.FullName, true);
            return path;
        }

        internal static void CheckFiles(string root, bool removing, bool staged = false) {
            foreach (var dir in Dirs) Plain(Path.Combine(root, dir), true);
            foreach (var file in Files) {
                var path = Path.Combine(root, file);
                if (!Plain(path, false)) continue;
                if (file == Product.Exe) {
                    var info = FileVersionInfo.GetVersionInfo(path);
                    // Only an existing installation can predate the Chinese rename.
                    if (info.OriginalFilename != Product.Exe ||
                        (info.ProductName != "寄吧" && (staged || info.ProductName != "什么寄吧")))
                        throw new IOException("安装目录里的程序不属于这个版本。");
                    if (!removing && new Version(info.FileVersion) > new Version(Product.Version))
                        throw new IOException("此电脑已安装更新版本，请使用新版安装器。");
                }
                try {
                    using (File.Open(path, FileMode.Open, FileAccess.Read, FileShare.None)) {}
                } catch (IOException) {
                    throw new IOException("文件正在使用中，请从托盘退出程序并关闭占用文件的窗口后重试。");
                }
            }
        }

        internal static void RemoveEmpty(string path) {
            try { if (Plain(path, true)) Directory.Delete(path, false); }
            catch (IOException) {}
            catch (UnauthorizedAccessException) {}
        }

        internal static void TrimEmptyDirs(string root) {
            foreach (var dir in Dirs.Reverse()) RemoveEmpty(Path.Combine(root, dir));
            RemoveEmpty(root);
        }

        // A private temporary directory may contain only our own files. Never sweep
        // user folders recursively, even on rollback.
        internal static void Discard(string dir) {
            try {
                if (!Plain(dir, true)) return;
                foreach (var sub in Dirs) Plain(Path.Combine(dir, sub), true);
                foreach (var name in Files) {
                    var path = Path.Combine(dir, name);
                    if (Plain(path, false)) File.Delete(path);
                }
                TrimEmptyDirs(dir);
            } catch (IOException) {}
            catch (UnauthorizedAccessException) {}
        }

        internal static void CreateDirs(string dir) {
            Directory.CreateDirectory(dir);
            foreach (var sub in Dirs) {
                var path = Path.Combine(dir, sub);
                if (!Plain(path, true)) Directory.CreateDirectory(path);
            }
        }

        internal static string Problem(Exception e) {
            if (e is UnauthorizedAccessException)
                return "当前用户没有写入权限，请选择自己可写的目录。";
            if (e is InvalidDataException)
                return "安装包不完整或校验失败，请重新获取安装器。";
            return e.Message;
        }
    }
}
