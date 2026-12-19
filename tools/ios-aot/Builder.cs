// SPDX-License-Identifier: GPL-3.0-or-later
// .NET Framework, so the Windows pack needs no Python, Rust or Apple SDK.
using System;
using System.Diagnostics;
using System.IO;
using System.IO.Compression;
using System.Linq;
using System.Text;
using System.Text.RegularExpressions;
using System.Threading;
using System.Threading.Tasks;
using System.Windows.Forms;

static class Builder {
    const string App = "Payload/AzaharIOS.app/";
    const string Frameworks = App + "Frameworks/";
    static readonly string Bin = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "bin");

    static string Choose(string title, string filter) {
        using (OpenFileDialog dlg = new OpenFileDialog()) {
            dlg.Title = title;
            dlg.Filter = filter;
            dlg.RestoreDirectory = true;
            if (dlg.ShowDialog() != DialogResult.OK) throw new OperationCanceledException();
            return dlg.FileName;
        }
    }

    static bool LogFile(string path) {
        return path.EndsWith(".txt", StringComparison.OrdinalIgnoreCase);
    }

    static string[] ChooseGame() {
        using (OpenFileDialog dlg = new OpenFileDialog()) {
            dlg.Title = "Select your game, optionally with its AzaharJITDiagnostics.txt";
            dlg.Filter = "3DS game and optional log|*.cci;*.3ds;*.cxi;*.txt";
            dlg.Multiselect = true;
            dlg.RestoreDirectory = true;
            if (dlg.ShowDialog() != DialogResult.OK) throw new OperationCanceledException();
            return dlg.FileNames;
        }
    }

    static string BaseIPA(bool interactive) {
        var found = Directory.GetFiles(AppDomain.CurrentDomain.BaseDirectory, "AzaharFE-*-AOT-Base.ipa");
        if (found.Length == 1) return found[0];
        if (!interactive) throw new IOException("Expected one AzaharFE base IPA beside the builder.");
        return Choose("Choose the original AzaharFE base IPA", "AzaharFE base|*.ipa");
    }

    static string Quote(string value) {
        if (value.IndexOfAny(new char[] { '"', '\n', '\r' }) >= 0) throw new IOException("Invalid input path");
        return "\"" + value + "\"";
    }

    static void Run(string tool, string dir, params string[] args) {
        ProcessStartInfo info = new ProcessStartInfo(Path.Combine(Bin, tool), String.Join(" ", args.Select(Quote)));
        info.UseShellExecute = false;
        info.WorkingDirectory = dir;
        using (Process p = Process.Start(info)) {
            p.WaitForExit();
            if (p.ExitCode != 0) throw new IOException(tool + " could not complete. Check the message above.");
        }
    }

    static void CheckBase(string path) {
        using (var zip = ZipFile.OpenRead(path)) {
            var core = zip.GetEntry(Frameworks + "azahar_libretro.dylib");
            if (core == null || core.Length > 256 * 1024 * 1024 ||
                zip.GetEntry(App + "Info.plist") == null ||
                zip.GetEntry(Frameworks + "AZNative.dylib") != null ||
                zip.GetEntry(App + "AZNative.txt") != null)
                throw new IOException("Select the unmodified AzaharFE AOT base IPA.");
            // Streaming scan keeps the whole decompressed core out of the managed heap.
            const string marker = "AOT27 status=";
            using (var reader = new StreamReader(core.Open(), Encoding.ASCII, false)) {
                char[] buffer = new char[65536 + marker.Length];
                int keep = 0, count;
                while ((count = reader.Read(buffer, keep, 65536)) != 0) {
                    int end = keep + count;
                    if (new String(buffer, 0, end).IndexOf(marker, StringComparison.Ordinal) >= 0)
                        return;
                    keep = Math.Min(end, marker.Length - 1);
                    Array.Copy(buffer, end - keep, buffer, 0, keep);
                }
                throw new IOException("This version of AzaharFE does not support a bundled native library.");
            }
        }
    }

    static void Compile(string dir) {
        string[] files = Directory.GetFiles(dir, "*.c").Select(f => Path.GetFileName(f)).ToArray();
        if (!files.Any(f => f.StartsWith("code")) ||
            files.Any(f => !Regex.IsMatch(f, @"^(code[0-9]+|az_native|entries|natives)\.c$")))
            throw new IOException("Unexpected compiler output. Stopping.");
        int count = 0;
        int workers = Environment.ProcessorCount >= 4 ? 2 : 1;
        Console.WriteLine("Compiling {0} files for iPhone. Big games can take a while.", files.Length);
        Parallel.ForEach(files, new ParallelOptions { MaxDegreeOfParallelism = workers }, delegate(string file) {
            Run("clang.exe", dir, "-target", "arm64-apple-ios16.0", "-mcpu=apple-a12", "-std=gnu11",
                "-nostdinc", "-I", Path.Combine(Bin, "include"), "-O2", "-fPIC", "-fvisibility=hidden",
                "-ffp-contract=off", "-fno-math-errno", "-fno-strict-aliasing", "-fwrapv", "-w",
                "-c", file, "-o", file + ".o");
            int done = Interlocked.Increment(ref count);
            if (done == 1 || done == files.Length || (done % 5) == 0)
                Console.WriteLine("ARM64  {0} / {1}", done, files.Length);
        });
        File.WriteAllLines(Path.Combine(dir, "objects.rsp"), files.Select(f => f + ".o"), Encoding.ASCII);
        Run("lld.exe", dir, "-flavor", "darwin", "-dylib", "-arch", "arm64",
            "-platform_version", "ios", "16.0", "16.0", "-install_name", "@rpath/AZNative.dylib",
            "-x", "-o", "AZNative.dylib", "@objects.rsp", Path.Combine(Bin, "libSystem.tbd"));
        using (var file = new BinaryReader(File.OpenRead(Path.Combine(dir, "AZNative.dylib")))) {
            if (file.ReadUInt32() != 0xfeedfacf || file.ReadUInt32() != 0x0100000c ||
                file.ReadUInt32() != 0 || file.ReadUInt32() != 6)
                throw new IOException("The linker did not return an ARM64 dynamic library.");
        }
    }

    static void Pack(string input, string output, string dir) {
        string temp = output + "." + Guid.NewGuid().ToString("N") + ".tmp";
        try {
            File.Copy(input, temp, false);
            using (var zip = ZipFile.Open(temp, ZipArchiveMode.Update)) {
                zip.CreateEntryFromFile(Path.Combine(dir, "AZNative.txt"), App + "AZNative.txt");
                var code = zip.CreateEntryFromFile(Path.Combine(dir, "AZNative.dylib"),
                                                   Frameworks + "AZNative.dylib", CompressionLevel.Fastest);
                code.ExternalAttributes = unchecked((int)0x81ed0000);
            }
            using (var zip = ZipFile.OpenRead(temp)) {
                if (zip.GetEntry(App + "AZNative.txt").Length != 16 ||
                    zip.GetEntry(Frameworks + "AZNative.dylib").Length != new FileInfo(Path.Combine(dir, "AZNative.dylib")).Length)
                    throw new IOException("The output IPA is incomplete.");
            }
            File.Move(temp, output);
        } finally {
            if (File.Exists(temp)) File.Delete(temp);
        }
    }

    [STAThread]
    static int Main(string[] args) {
        bool gui = args.Length <= 2;
        string work = Path.Combine(Path.GetTempPath(), "AZ-" + Guid.NewGuid().ToString("N"));
        try {
            Console.WriteLine("AzaharFE    Native Builder    |    Local, single-game test build");
            if (!gui && args.Length != 3 && args.Length != 4)
                throw new IOException("Expected base.ipa, game.cci, new.ipa and optional diagnostics.txt.");
            string input = gui || args[0] == "--bundled" ? BaseIPA(gui) : Path.GetFullPath(args[0]);
            CheckBase(input);
            Console.WriteLine("Base IPA  " + Path.GetFileName(input));
            string game, log = null;
            if (gui) {
                string[] selected = args.Length > 0 ? args : ChooseGame();
                if (selected.Length == 1 && LogFile(selected[0])) {
                    selected = new[] { selected[0], Choose("Select the matching cartridge", "3DS cartridge|*.cci;*.3ds;*.cxi") };
                }
                if (selected.Length > 2 || selected.Count(LogFile) != selected.Length - 1)
                    throw new IOException("Select one cartridge and optionally one diagnostics text file.");
                game = Path.GetFullPath(selected.First(path => !LogFile(path)));
                string selectedLog = selected.FirstOrDefault(LogFile);
                if (selectedLog != null) log = Path.GetFullPath(selectedLog);
            } else {
                game = Path.GetFullPath(args[1]);
                if (args.Length == 4) log = Path.GetFullPath(args[3]);
            }
            // A personal kit can carry one data-only profile next to the
            // builder. Explicitly selected logs have priority. emit.exe still
            // requires a matching title, executable fingerprint and code range.
            if (log == null && (gui || args[0] == "--bundled")) {
                string hints = Path.Combine(AppDomain.CurrentDomain.BaseDirectory, "AzaharFE-Hints.txt");
                if (File.Exists(hints)) {
                    log = hints;
                    Console.WriteLine("Checking local AzaharFE-Hints.txt for this executable.");
                }
            }
            using (var file = new BinaryReader(File.OpenRead(game))) {
                file.BaseStream.Position = 256;
                var magic = Encoding.ASCII.GetString(file.ReadBytes(4));
                if (magic != "NCSD" && magic != "NCCH") throw new IOException("Use a readable .cci, .3ds or .cxi dump.");
            }
            string output;
            if (gui) {
                using (var save = new SaveFileDialog()) {
                    save.Title = "Save your personal IPA under a new name";
                    save.FileName = "AzaharFE-Native.ipa";
                    save.Filter = "iPhone app|*.ipa";
                    save.OverwritePrompt = false;
                    if (save.ShowDialog() != DialogResult.OK) throw new OperationCanceledException();
                    output = save.FileName;
                }
            } else output = Path.GetFullPath(args[2]);
            if (File.Exists(output)) throw new IOException("Choose a new output name. Your files were left alone.");
            Directory.CreateDirectory(work);
            string dir = Path.Combine(work, "code");
            if (log == null) Run("emit.exe", work, game, dir);
            else Run("emit.exe", work, game, dir, log);
            string coverage = File.ReadAllText(Path.Combine(dir, "coverage.txt"));
            Compile(dir);
            Pack(input, output, dir);
            Console.WriteLine("Created " + output);
            if (gui) MessageBox.Show("Saved your personal IPA here\n" + output +
                (coverage.Length == 0 ? "" : "\n\n" + coverage) +
                "\n\nInstall it with your normal signing method, then open the same cartridge in AzaharFE. Keep the IPA private.",
                "AzaharFE Native Builder");
            return 0;
        } catch (OperationCanceledException) {
            return 2;
        } catch (Exception e) {
            Console.Error.WriteLine(e.GetBaseException().Message);
            if (gui) {
                Console.WriteLine("Press Enter to close.");
                Console.ReadLine();
            }
            return 1;
        } finally {
            try { if (Directory.Exists(work)) Directory.Delete(work, true); }
            catch (Exception) { Console.Error.WriteLine("Remove leftover temporary files in " + work); }
        }
    }
}
