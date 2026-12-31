// Built locally with the .NET Framework x64 compiler and embedded as RCDATA
// 401. Neither the update service nor the ZIP can supply scripts or arguments.
using System;
using System.Collections.Generic;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Security.Cryptography;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;

[assembly: System.Reflection.AssemblyTitle("ship-happens")]
[assembly: System.Reflection.AssemblyProduct(RelayInstaller.ProductName)]

static class RelayInstaller
{
    // Framework csc reads a BOM-less file using the machine's ANSI code page.
    internal const string ProductName = "\u5bc4\u5427";
    const string LegacyProductName = "\u4ec0\u4e48" + ProductName;
    const string Desktop = "FileStationDesktop.exe";
    // Only accept files from the Windows client distribution.
    static readonly string[] Folders = { "licenses", "licenses/ffmpeg", "licenses/pdfium" };
    static readonly List<string> Files = new List<string> {
        "msvcp140.dll", "msvcp140_atomic_wait.dll", "vcruntime140.dll", "vcruntime140_1.dll",
        "vulkan-1.dll", "pdfium.dll", "dusk-poster.png", "SVG-NOTICES.txt",
        "avcodec-63.dll", "avformat-63.dll", "avutil-61.dll", "swresample-7.dll", "swscale-10.dll",
        "licenses/ffmpeg/LICENSE.txt"
    };
    static readonly Dictionary<string,string> Hashes = new Dictionary<string,string>();
    static string program, token, version, root, stage, payload, backup, exe, original, result;
    static bool keepBackup;

    static void Require(bool valid) {
        if (!valid) throw new InvalidDataException();
    }

    static bool Plain(string path, bool directory) {
        FileAttributes attr;
        try { attr = File.GetAttributes(path); }
        catch (FileNotFoundException) { return false; }
        catch (DirectoryNotFoundException) { return false; }
        Require((attr & FileAttributes.ReparsePoint) == 0 && ((attr & FileAttributes.Directory) != 0) == directory);
        return true;
    }

    static void LocalFile(string path) {
        Require(Regex.IsMatch(path,@"\A[A-Za-z]:\\[^:]+\z") && Path.GetFullPath(path) == path.Replace('/','\\'));
        for (var part = Directory.GetParent(path); part != null; part = part.Parent)
            Require(Plain(part.FullName,true));
        Require(Plain(path,false));
    }

    static void CheckTargets() {
        LocalFile(exe);
        Require(!Plain(Path.Combine(root,"FileStationAdmin.exe"),false) && !Plain(result,false));
        foreach (string name in Folders) Plain(Path.Combine(root,name),true);
        foreach (string name in Files) Plain(Path.Combine(root,name),false);
    }

    static string Hash(Stream data) {
        using (var sha = SHA256.Create()) return BitConverter.ToString(sha.ComputeHash(data)).Replace("-","");
    }

    static string HashFile(string path) {
        using (var f = File.OpenRead(path)) return Hash(f);
    }

    static Version ProgramVersion(string path, bool installed = false) {
        var info = FileVersionInfo.GetVersionInfo(path);
        var file = new Version(info.FileMajorPart,info.FileMinorPart,info.FileBuildPart,info.FilePrivatePart);
        var product = new Version(info.ProductMajorPart,info.ProductMinorPart,info.ProductBuildPart,info.ProductPrivatePart);
        // Only an installed client can predate the rename.
        Require((info.ProductName == ProductName || (installed && info.ProductName == LegacyProductName)) &&
                info.OriginalFilename == program && file == product &&
                info.ProductVersion == info.FileVersion && file.ToString() == info.FileVersion + ".0");
        return new Version(info.FileVersion);
    }

    static void CheckImage(string path) {
        using (var r = new BinaryReader(File.OpenRead(path))) {
            Require(r.ReadUInt16() == 0x5A4D);
            r.BaseStream.Position = 0x3C;
            long offset = r.ReadUInt32();
            r.BaseStream.Position = offset;
            Require(r.ReadUInt32() == 0x4550 && r.ReadUInt16() == 0x8664);
            r.BaseStream.Position = offset + 22;
            Require(((r.ReadUInt16() & 0x2000) != 0) == path.EndsWith(".dll",StringComparison.Ordinal) &&
                    r.ReadUInt16() == 0x20B);
        }
    }

    static void Unpack(Stream data) {
        var expected = new HashSet<string>(Files,StringComparer.Ordinal);
        using (var zip = new ZipArchive(data,ZipArchiveMode.Read,true)) {
            Require(zip.Entries.Count == Files.Count);
            long remaining = 512L * 1024 * 1024;
            foreach (var item in zip.Entries) {
                int attr = item.ExternalAttributes;
                int kind = (attr >> 16) & 0xF000;
                Require(expected.Remove(item.FullName) && item.Length > 0 && item.Length <= remaining &&
                        (attr & 0x410) == 0 && (kind == 0 || kind == 0x8000));
                remaining -= item.Length;
            }
            var buffer = new byte[65536];
            foreach (var item in zip.Entries) {
                string name = item.FullName, path = Path.Combine(payload,name);
                using (var input = item.Open())
                using (var output = File.Open(path,FileMode.CreateNew,FileAccess.Write,FileShare.None)) {
                    int count;
                    while ((count = input.Read(buffer,0,buffer.Length)) != 0) {
                        Require(output.Position + count <= item.Length);
                        output.Write(buffer,0,count);
                    }
                    Require(output.Position == item.Length);
                }
                if (name == program || name.EndsWith(".dll",StringComparison.Ordinal)) CheckImage(path);
                Hashes.Add(name,HashFile(path));
            }
        }
    }

    static void Publish(string status) {
        byte[] bytes = Encoding.ASCII.GetBytes("RelayUpdate/1 " + status + "-" + token + " " + version);
        using (var output = File.Open(result,FileMode.CreateNew,FileAccess.Write,FileShare.None))
            output.Write(bytes,0,bytes.Length);
    }

    static void Restart() {
        using (Process.Start(new ProcessStartInfo(exe) { WorkingDirectory=root, UseShellExecute=false })) {}
    }

    static int Install() {
        var saved = new List<string>(Files.Count);
        var installed = new List<string>(Files.Count);
        var created = new List<string>(Folders.Length);
        bool published = false;
        CheckTargets();
        Require(HashFile(exe) == original && Plain(stage,true) && Plain(backup,true));
        foreach (string child in Folders) Require(Plain(Path.Combine(backup,child),true));
        try {
            foreach (string name in Files) {
                string path = Path.Combine(payload,name);
                LocalFile(path);
                Require(HashFile(path) == Hashes[name]);
            }
            foreach (string dir in Folders) {
                string path = Path.Combine(root,dir);
                if (!Plain(path,true)) { Directory.CreateDirectory(path); created.Add(path); }
            }
            // All moves stay on the install volume. Remove the old EXE first,
            // publish the new EXE last. Never sweep unknown user files.
            keepBackup = true;
            for (int i = Files.Count - 1; i >= 0; --i) {
                string name = Files[i], path = Path.Combine(root,name);
                if (Plain(path,false)) { File.Move(path,Path.Combine(backup,name)); saved.Add(name); }
            }
            foreach (string name in Files) {
                File.Move(Path.Combine(payload,name),Path.Combine(root,name));
                installed.Add(name);
            }
            Publish("ok");
            published = true;
            Restart();
            keepBackup = false;
            return 0;
        } catch {
            bool failed = false;
            if (published) try { File.Delete(result); } catch {}
            installed.Reverse();
            foreach (string name in installed)
                try { File.Move(Path.Combine(root,name),Path.Combine(payload,name)); } catch { failed=true; }
            saved.Reverse();
            foreach (string name in saved)
                try { File.Move(Path.Combine(backup,name),Path.Combine(root,name)); } catch { failed=true; }
            created.Reverse();
            foreach (string dir in created)
                try { Directory.Delete(dir); } catch {}
            keepBackup = failed;
            Publish(failed ? "recovery" : "rollback");
            if (!failed) Restart();
            return failed ? 16 : 15;
        }
    }

    static void Clean(string path) {
        try {
            if (!Plain(stage,true) || !Plain(path,true)) return;
            foreach (string child in Folders) Plain(Path.Combine(path,child),true);
            foreach (string name in Files) File.Delete(Path.Combine(path,name));
            for (int i=Folders.Length-1; i>=0; --i) {
                var child = Path.Combine(path,Folders[i]);
                if (Plain(child,true)) Directory.Delete(child);
            }
            Directory.Delete(path);
        } catch {}
    }

    static int Main(string[] args) {
        int code = 11;
        bool ownsStage = false;
        try {
            Require(args.Length == 6);
            program = args[1]; version = args[4]; token = args[5];
            Require(program == Desktop && Regex.IsMatch(token,@"\A[a-f0-9]{32}\z"));
            foreach (string name in new[] {
                "LICENSE", "abseil.txt", "agg23.txt", "dragonbox-Apache2-LLVM.txt", "dragonbox-Boost.txt",
                "fast_float.txt", "freetype.txt", "harfbuzz.txt", "highway.txt", "icu.txt", "lcms.txt",
                "libjpeg_turbo.ijg", "libjpeg_turbo.md", "libopenjpeg.txt", "libpng.txt", "llvm-libc.txt",
                "pdfium.txt", "simdutf.txt", "zlib.txt"
            }) Files.Add("licenses/pdfium/" + name);
            Files.Add(program);
            string prefix = @"Local\Relay-" + token;
            bool unique;
            using (var mutex = new Mutex(true,@"Local\Relay-Update-" + program,out unique))
            using (var owner = Process.GetProcessById(int.Parse(args[0])))
            using (var ready = EventWaitHandle.OpenExisting(prefix+"-ready"))
            using (var commit = EventWaitHandle.OpenExisting(prefix+"-commit"))
            using (var cancel = EventWaitHandle.OpenExisting(prefix+"-cancel")) {
                Require(unique && owner.Handle != IntPtr.Zero);
                exe = owner.MainModule.FileName;
                root = Path.GetDirectoryName(exe);
                stage = Path.Combine(root,".relay-" + token);
                payload = Path.Combine(stage,"new");
                backup = Path.Combine(stage,"old");
                result = Path.Combine(root,"." + program + ".relay-update");
                string self = Process.GetCurrentProcess().MainModule.FileName;
                Require(Path.GetFileName(exe) == program && Path.GetDirectoryName(self) == stage);
                LocalFile(self);
                CheckTargets();
                original = HashFile(exe);
                Require(new Version(version) > ProgramVersion(exe, installed: true));
                code = 12;
                LocalFile(args[2]);
                using (var data = File.OpenRead(args[2])) {
                    Require(String.Equals(Hash(data),args[3],StringComparison.OrdinalIgnoreCase));
                    data.Position = 0;
                    code = 13;
                    Require(!Plain(payload,true) && !Plain(backup,true));
                    ownsStage = true;
                    foreach (string child in Folders) {
                        Directory.CreateDirectory(Path.Combine(payload,child));
                        Directory.CreateDirectory(Path.Combine(backup,child));
                    }
                    Unpack(data);
                    code = 14;
                    Require(ProgramVersion(Path.Combine(payload,program)).ToString() == version);
                }
                ready.Set();
                var signals = new WaitHandle[] { cancel,commit };
                int signal;
                do {
                    signal = WaitHandle.WaitAny(signals,250);
                    if (owner.HasExited) { signal = WaitHandle.WaitAny(signals,0); break; }
                } while (signal == WaitHandle.WaitTimeout);
                if (signal != 1) return 0;
                while (!owner.WaitForExit(250)) if (cancel.WaitOne(0)) return 0;
                if (cancel.WaitOne(0)) return 0;
                code = 15;
                return Install();
            }
        } catch (Exception e) {
            Console.Error.WriteLine(e.Message);
            return code;
        } finally {
            if (ownsStage && !keepBackup) { Clean(payload); Clean(backup); }
        }
    }
}
