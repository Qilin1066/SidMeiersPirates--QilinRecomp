#!/usr/bin/env python3
"""The Android app's own build of the game (DeviceBuild, DeviceRecipe) on a desktop JVM, with stand-ins for Android and
for the recompiler and the compiler: a library cut short is no finished game, a program Android ended for memory is
started again and leaves nothing behind, and a build that failed goes on from what it has.

Needs a JDK and a C compiler (--cc); without them the result is 77, a skipped test."""
import argparse, os, re, shutil, stat, subprocess, sys, tempfile, zipfile
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
APP = next((ROOT / "tools/player-kit/android/app/src/main/java/io/github/qilin1066").iterdir())
PACKAGE = "io.github.qilin1066." + APP.name

# The recompiler and the compiler, by the name they are started as. QILIN_TEST_KILL "step:n": the first n starts of that
# step end as Android ends a program for memory (137), half their work written.
TOOL = r"""#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int count, char** all) {
    const char *step = count > 1 ? all[1] : "", *folder = 0, *out = 0, *kill = getenv("QILIN_TEST_KILL"), *calls = getenv("QILIN_TEST_CALLS");
    char path[4096];
    int before = 0, ended;
    for (int i = 1; i + 1 < count; ++i) {
        if (!strcmp(all[i], "-o")) out = all[i + 1];
        if (!strcmp(all[i], "--out")) folder = all[i + 1];
    }
    /* A file of its own for each start: several compilers run at once. */
    FILE* file;
    for (;; ++before) {
        snprintf(path, sizeof path, "%s/%s.%d", calls, step, before);
        file = fopen(path, "wx");
        if (file) break;
        if (before > 1000) return 2;
    }
    fclose(file);
    ended = kill && !strncmp(kill, step, strlen(step)) && kill[strlen(step)] == ':' && before < atoi(kill + strlen(step) + 1);
    if (!strcmp(step, "identify") && getenv("QILIN_TEST_LIBRARY")) {  /* as the recompiler: the library beside the program is looked at */
        snprintf(path, sizeof path, "%s/%s", all[2], getenv("QILIN_TEST_LIBRARY"));
        file = fopen(path, "r");
        if (!file) { printf("{\"ok\": false, \"message\": \"missing\"}\n"); return 2; }
        fclose(file);
    }
    if (!strcmp(step, "identify")) { printf("{\"ok\": true, \"message\": \"\"}\n"); return ended ? 137 : 0; }
    if (folder) {
        snprintf(path, sizeof path, "%s/half.cpp", folder);
        file = fopen(path, "r");
        if (file) { fclose(file); return 5; }  /* what an ended one left is still there */
        for (int i = 0; i < 3; ++i) {
            if (!ended) snprintf(path, sizeof path, "%s/part%d.cpp", folder, i);
            file = fopen(path, "w");
            if (!file) return 3;
            fprintf(file, "// %s %d%s\n", folder + strlen(folder) - 5, i, i || !getenv("QILIN_TEST_DISC") ? "" : getenv("QILIN_TEST_DISC"));
            fclose(file);
        }
        return ended ? 137 : 0;
    }
    if (!out) return ended ? 137 : 0;
    file = fopen(out, "r");
    if (file) { fclose(file); return 6; }
    file = fopen(out, "w");
    if (!file) return 4;
    for (int i = 0; i < (ended ? 10 : 1000); ++i) fputs("made ", file);
    fclose(file);
    return ended ? 137 : 0;
}
"""

# As much of Android as DeviceBuild asks for.
ANDROID = {
    "android/util/Log": "public class Log { public static int w(String t, String m, Throwable e) { System.out.println(m + \": \" + e); return 0; } }",
    "android/os/storage/StorageVolume": "public class StorageVolume { public boolean isRemovable() { return false; }"
                                        " public String getDescription(android.content.Context c) { return \"\"; } }",
    "android/os/storage/StorageManager": "public class StorageManager { public java.util.UUID getUuidForPath(java.io.File f) throws java.io.IOException { return null; }"
                                         " public long getAllocatableBytes(java.util.UUID u) throws java.io.IOException { return 1L << 40; }"
                                         " public void allocateBytes(java.util.UUID u, long n) throws java.io.IOException {}"
                                         " public StorageVolume getStorageVolume(java.io.File f) { return null; }"
                                         " public StorageVolume getPrimaryStorageVolume() { return new StorageVolume(); } }",
    "android/app/ActivityManager": "public class ActivityManager { public static class MemoryInfo { public long totalMem, availMem = 8L << 30, threshold; public boolean lowMemory; }"
                                   " public static class RunningAppProcessInfo { public String processName; }"
                                   " public java.util.List<RunningAppProcessInfo> getRunningAppProcesses() { return null; }"
                                   " public void getMemoryInfo(MemoryInfo m) {} }",
    "android/content/pm/ApplicationInfo": "public class ApplicationInfo { public String nativeLibraryDir, sourceDir; }",
    "android/content/res/AssetManager": "public class AssetManager { public java.io.File in; public java.io.InputStream open(String n)"
                                        " throws java.io.IOException { return new java.io.FileInputStream(new java.io.File(in, n)); } }",
    "android/content/Context": """import java.io.File;
public class Context {
    public static final int MODE_PRIVATE = 0;
    private final File home;
    public Context(File home) { this.home = home; }
    public String getPackageName() { return "game.device"; }
    public File getFilesDir() { return new File(home, "files"); }
    public File[] getExternalFilesDirs(String type) { return new File[0]; }
    public File getDir(String name, int mode) { File d = new File(home, "app_" + name); d.mkdirs(); return d; }
    public String getString(int id, Object... with) { return "text " + id; }
    public android.content.res.Resources getResources() { return new android.content.res.Resources(); }
    public android.content.pm.ApplicationInfo getApplicationInfo() {
        android.content.pm.ApplicationInfo i = new android.content.pm.ApplicationInfo();
        i.nativeLibraryDir = new File(home, "lib").getPath();
        i.sourceDir = new File(home, "base.apk").getPath();
        return i;
    }
    public android.content.res.AssetManager getAssets() {
        android.content.res.AssetManager a = new android.content.res.AssetManager();
        a.in = home;
        return a;
    }
    public <T> T getSystemService(Class<T> c) {
        try { return c.getConstructor().newInstance(); } catch (ReflectiveOperationException e) { throw new IllegalStateException(e); }
    }
}""",
    "org/json/JSONException": "public class JSONException extends Exception { public JSONException(String s) { super(s); } }",
    "org/json/JSONObject": "public class JSONObject { public JSONObject(String s) throws JSONException {}"
                           " public String optString(String n) { return \"\"; } public String optString(String n, String other) { return other; } }",
    "android/content/res/Resources": "public class Resources { public String getQuantityString(int id, int n, Object... with) { return n + \" minutes\"; } }",
    "android/os/SystemClock": "public class SystemClock { public static long elapsedRealtime() { return System.nanoTime() / 1000000; } }",
    "android/os/PowerManager": "public class PowerManager { public static final int THERMAL_STATUS_SEVERE = 3, THERMAL_STATUS_CRITICAL = 4;"
                               " public int getCurrentThermalStatus() { return 0; } }",
}
OWN = {
    "BuildConfig": "class BuildConfig { static final boolean DEBUG = false; static final String VERSION_NAME = \"0\"; }",
    "LauncherActivity": "class LauncherActivity { static java.io.File original(android.content.Context c) { return new java.io.File(c.getFilesDir(), \"disc\"); }"
                        " static java.io.File gameFolder(android.content.Context c) { return DeviceBuild.importedImage(c, original(c)); }"
                        " static java.io.File discFolder(android.content.Context c) { return gameFolder(c); } }",
    "Job": "final class Job { interface Progress { void show(String text, int percent); void stage(String title, String doneText, String failedTitle); } }",
    "TouchEditor": "final class TouchEditor { static java.io.File file(android.content.Context c) { return new java.io.File(c.getFilesDir(), \"touch-layout.txt\"); } }",
    "DocumentTree": "final class DocumentTree { static final String BOOT = \"Pirates!.exe\"; }",
    "R": "final class R { static final class string { static int " + ", ".join(f"{name} = {n}" for n, name in enumerate(sorted(set(
        re.findall(r"R\.string\.(\w+)", "".join(file.read_text(encoding="utf-8") for file in APP.glob("*.java"))))))) + "; } static final class plurals { static final int minutes_left = 1; } }",
    "BuildTest": """import java.io.*; import java.nio.file.*;
public final class BuildTest {
    public static void main(String[] args) throws Exception {
        android.content.Context c = new android.content.Context(new File(args[0]));
        File original = LauncherActivity.original(c);
        for (int i = 1; i < args.length; ++i) {
            String said = "";
            try {
                switch (args[i]) {
                case "import": DeviceBuild.importImage(c, original, null, false, "disc.importing", staged -> {
                    for (String name : new String[] { "sys/main.dol", "Pirates!.exe" }) {
                        Path file = staged.toPath().resolve(name);
                        Files.createDirectories(file.getParent());
                        Files.write(file, new byte[] { 1, 2, 3 });
                    } }); break;
                // The player's folder, as DiscImport copies it.
                case "copy": DeviceBuild.importImage(c, original, null, false, "disc.importing", staged ->
                    DiscImport.copy(c, new FileTree(new File(args[0], "chosen")), staged, false,
                        new Job.Progress() { public void show(String t, int p) {} public void stage(String a, String b, String c) {} })); break;
                // The same by the app's own screen, whose drive is pulled out at the fourth file; and the next one.
                case "pulled": case "again": {
                    boolean pulled = args[i].equals("pulled");
                    FileTree tree = new FileTree(new File(args[0], "chosen"));
                    StringBuilder opened = new StringBuilder();
                    DiscSource source = new DiscSource() {
                        int count;
                        public java.util.List<Entry> entries() throws IOException { return tree.entries(); }
                        public InputStream open(Entry file) throws IOException {
                            if (pulled && ++count == 4) throw new FileNotFoundException("gone");
                            opened.append(' ').append(file.path);
                            return tree.open(file);
                        }
                    };
                    try {
                        DeviceBuild.importImage(c, original, null, false, "disc.importing", staged -> DiscImport.copy(c, source, staged, true,
                            new Job.Progress() { public void show(String t, int p) {} public void stage(String a, String b, String s) {} }));
                    } finally { System.out.println("opened" + opened + "; goes on " + DeviceBuild.copyUnfinished(c)); }
                    break;
                }
                case "build": DeviceBuild.build(c, new Job.Progress() { public void show(String t, int p) {} public void stage(String a, String b, String c) {} }); break;
                case "look": break;
                // The .zip or the save "given"; what the saves are then.
                case "restore": case "save": case "undo": {
                    try (InputStream in = new FileInputStream(new File(args[0], "given"))) {
                        int came = args[i].equals("restore") ? Saves.restore(c, in) : args[i].equals("save") ? Saves.takeInOne(c, "Anne.pirates_savegame", in) : -2;
                        if (came == -2) Saves.undoRestore(c);
                        System.out.println("came " + came);
                    } finally {
                        Path data = Saves.dataFolder(c).toPath(), saves = data.resolve("documents/My Games/Pirates");
                        try (java.util.stream.Stream<Path> all = Files.walk(saves)) {
                            for (Path file : (Iterable<Path>) all.filter(Files::isRegularFile).sorted(java.util.Comparator.comparing(Path::toString))::iterator)
                                System.out.print("[" + saves.relativize(file).toString().replace('\\\\', '/') + "=" + new String(Files.readAllBytes(file)).trim() + "]");
                        }
                        System.out.println(Files.exists(data.resolve("restoring")) ? " left behind" : "");
                    }
                    break;
                }
                default: throw new IllegalArgumentException(args[i]);
                }
            } catch (IOException e) { said = " failed: " + e.getMessage(); }
            System.out.println(args[i] + ": ready " + DeviceBuild.ready(c) + said);
        }
        System.out.println("library " + DeviceBuild.library(c).getPath());
    }
}""",
}


def check(ok, what):
    if not ok:
        raise SystemExit(f"FAILED: {what}")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--javac", default="javac")
    parser.add_argument("--java", default="java")
    parser.add_argument("--cc", nargs=argparse.REMAINDER, help="a C compiler's command (the last option)")
    options = parser.parse_args()
    cc = options.cc or [found for name in ("cc", "gcc", "clang") if (found := shutil.which(name))][:1]
    if not cc or not shutil.which(options.javac):
        print("Skipped: no JDK or C compiler")
        return 77
    with tempfile.TemporaryDirectory(prefix="qilin build ") as temporary:
        top = Path(temporary)
        app, classes, tool = top / "app" / PACKAGE.replace(".", "/"), top / "classes", top / "tool.exe"
        app.mkdir(parents=True)
        classes.mkdir()
        (top / "tool.c").write_text(TOOL, encoding="utf-8")
        subprocess.run([*cc, "-o", str(tool), str(top / "tool.c")], check=True)
        for file in APP.glob("*.java"):
            if file.stem not in OWN:
                shutil.copy(file, app)
        for name, text in OWN.items():
            (app / (name + ".java")).write_text(f"package {PACKAGE};\n{text}\n", encoding="utf-8")
        sources = [str(app / "BuildTest.java")]
        for name, text in ANDROID.items():
            file = top / "android" / (name + ".java")
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text(f"package {name.rpartition('/')[0].replace('/', '.')};\n{text}\n", encoding="utf-8")
            sources.append(str(file))
        subprocess.run([options.javac, "-encoding", "UTF-8", "-nowarn", "-d", str(classes), "-sourcepath", str(top / "app"), *sources], check=True)

        class Phone:
            def __init__(self, name):
                self.home, self.calls = top / name, top / name / "calls"
                (self.home / "lib").mkdir(parents=True)
                (self.home / "files").mkdir()
                for library in ("lift", "clang"):
                    shutil.copy(tool, self.home / f"lib/libqilin_{library}.so")
                self.update("x")

            def update(self, header, compiler="x", version="app"):
                """Another version of the app: its compiler's files, one header's text and the compiler's id among them."""
                (self.home / "base.apk").write_text(version)
                with zipfile.ZipFile(self.home / "device-kit.zip", "w") as kit:
                    for name in ("runtime.a", "builtins.a", "toolchain-id", "compiler-id", "include/guest.hpp", "clang/include/a.h",
                                 "sysroot/usr/include/c++/v1/vector", "sysroot/usr/lib/aarch64-linux-android/33/crtbegin_so.o",
                                 "sysroot/usr/lib/x86_64-linux-android/33/crtbegin_so.o"):
                        kit.writestr(name, header if name.startswith("include/") else compiler if name.endswith("-id") else version if name.endswith(".a") else "x")

            def start(self, *what, kill="", disc="", **others):
                """One start of the app: what it said, and the programs it started."""
                shutil.rmtree(self.calls, ignore_errors=True)
                self.calls.mkdir()
                run = subprocess.run([options.java, "-Dqilin.pause=1", "-cp", str(classes), PACKAGE + ".BuildTest", str(self.home), *what],
                                     env=os.environ | {"QILIN_TEST_CALLS": str(self.calls), "QILIN_TEST_KILL": kill, "QILIN_TEST_DISC": disc} | others,
                                     capture_output=True, text=True, timeout=60)
                check(run.returncode == 0, f"{what}: {run.stdout}{run.stderr}")
                self.library = Path(re.search(r"library (.*)", run.stdout).group(1))
                return run.stdout, [file.stem for file in self.calls.iterdir()]

        phone = whole = Phone("whole")
        said, plain = phone.start("import", "build")
        check("build: ready true" in said and plain.count("ld.lld") == 1, f"a build in one go: {said} {plain}")
        said, calls = phone.start("build")
        check("build: ready true" in said and not calls, f"a finished game is not built again: {said} {calls}")

        # A copied game is checked before its gigabytes follow, with the library beside the program, which the check wants.
        phone = Phone("copied")
        for name in ("pirates!.exe", "BinkW32.DLL", "Assets/one.fpk", "miles/a.asi", "readme.txt"):
            file = phone.home / "chosen" / name
            file.parent.mkdir(parents=True, exist_ok=True)
            file.write_text(name)
        said, calls = phone.start("copy", "build", QILIN_TEST_LIBRARY="BinkW32.DLL")
        check("failed" not in said and "build: ready true" in said, f"a copied game is checked and built: {said} {calls}")
        (phone.home / "chosen/BinkW32.DLL").unlink()
        said, calls = phone.start("copy", QILIN_TEST_LIBRARY="BinkW32.DLL")
        check("copy: ready true failed" in said, f"a folder without its library is refused: {said} {calls}")

        # A copy whose drive was pulled out goes on with what is missing; with other files, it begins again.
        for name, changed, opens in (("pulled", False, 2), ("changed", True, 5)):
            phone = Phone(name)
            for file in ("Pirates!.exe", "binkw32.dll", "a", "b", "c"):
                (phone.home / "chosen").mkdir(exist_ok=True)
                (phone.home / "chosen" / file).write_text(file)
            said, calls = phone.start("pulled")
            check("goes on true" in said and "failed" in said, f"a drive pulled out: {said}")
            if changed:
                (phone.home / "chosen/b").write_text("another")
            said, calls = phone.start("again")
            first = re.search("opened(.*);", said).group(1).split()
            check("failed" not in said and "goes on false" in said and len(first) == opens, f"{name}: {opens} files are read: {said}")
            game = phone.home / "files/disc"
            check(sorted(file.read_text() for file in game.parent.rglob("*") if file.name in "abc") ==
                  sorted(["a", "another" if changed else "b", "c"]), f"{name}: the copy is whole")

        # A computer's saves are put beside those here; a backup replaces them, and that can be undone.
        phone = Phone("saves")
        names = re.search(r"qilin_game = (\d+)", OWN["R"]).group(1)
        saves = phone.home / f"files/qilin/text {names}/documents/My Games/Pirates"
        saves.mkdir(parents=True)
        (saves / "Jack.pirates_savegame").write_text("mine")
        (saves / "champ.ion").write_text("fame")
        def given(files):
            with zipfile.ZipFile(phone.home / "given", "w") as kit:
                for name, text in files.items():
                    kit.writestr(name, text)
        here = "[Jack (2).pirates_savegame=theirs][Jack.pirates_savegame=mine][champ.ion=fame]"
        given({"PC/Pirates/Jack.pirates_savegame": "theirs", "PC/Pirates/champ.ion": "other", "PC/readme.txt": "no"})
        said, _ = phone.start("restore")
        check("came 1" in said and here in said, f"a computer's saves: {said}")
        said, _ = phone.start("restore")
        check("came 0" in said and here in said, f"the same ones again: {said}")
        given({"backup.txt": "files 1", "documents/My Games/Pirates/Old.pirates_savegame": "old"})
        said, _ = phone.start("restore")
        check("came -1" in said and "[Old.pirates_savegame=old]\n" in said, f"a backup: {said}")
        said, _ = phone.start("undo")
        check(here in said and "left behind" not in said, f"a restore undone: {said}")
        said, _ = phone.start("undo")
        check("[Old.pirates_savegame=old]\n" in said, f"and undone again: {said}")
        given({"backup.txt": "files 2", "documents/My Games/Pirates/Old.pirates_savegame": "half"})
        said, _ = phone.start("restore")
        check("failed" in said and "[Old.pirates_savegame=old]\n" in said, f"a backup cut short changes nothing: {said}")
        (phone.home / "given").write_text("a" * 600)
        said, _ = phone.start("save")
        check("came 1" in said and "[Anne.pirates_savegame=aaa" in said, f"one save by itself: {said}")

        # The battery ended just after the build: the library is there, but not all of it.
        phone = whole
        phone.library.chmod(stat.S_IREAD | stat.S_IWRITE)
        phone.library.write_bytes(phone.library.read_bytes()[:100])
        said, calls = phone.start("look", "build")
        check("look: ready false" in said and "build: ready true" in said and "ld.lld" in calls, f"a library cut short is built again: {said} {calls}")

        # An update of the app builds the game again, and compiles what it changed: nothing where the compiler, its
        # headers and the recompiled code are the same; all of it for another header or compiler; one file a lift where
        # only that one's code is another (another disc).
        phone, all_of_it = Phone("updated"), plain.count("clang")
        phone.start("import", "build")
        def updated(count, what, disc=""):
            phone.library.chmod(stat.S_IREAD | stat.S_IWRITE)  # (Windows doesn't replace a read-only file)
            said, calls = phone.start("look", "build", disc=disc)
            check("look: ready false" in said and "build: ready true" in said and "ld.lld" in calls and calls.count("clang") == count,
                  f"{what}: {count} files compiled: {said} {calls}")
        phone.update("x", version="app, the next version")
        updated(0, "an update that changes none of it")
        phone.update("y", version="app, the version after that")
        updated(all_of_it, "another header")
        phone.update("y", version="app, the one after")
        updated(plain.count("lift"), "another disc", disc=", another disc")
        phone.update("y", "another", "app, the fifth version")
        updated(all_of_it, "another compiler", disc=", another disc")

        # Ended by Android twice, each step is started a third time, and has none of what the others began to write.
        for step in [step for step in dict.fromkeys(plain) if step not in ("clang", "identify")]:
            phone = Phone("ended " + step)
            said, calls = phone.start("import", "build", kill=step + ":2")
            check("build: ready true" in said and calls.count(step) == plain.count(step) + 2, f"{step} ended twice: {said} {calls}")
            phone = Phone("ended for good " + step)
            said, calls = phone.start("import", "build", kill=step + ":99")
            check("build: ready false failed: text " in said and calls.count(step) == 3, f"{step} ended each time: {said} {calls}")
            compiled = calls.count("clang")
            said, calls = phone.start("build")
            check("build: ready true" in said and calls.count("clang") == plain.count("clang") - compiled, f"{step}: the next build goes on: {said} {calls}")
    print("The app's own build: cut short, ended and gone on with, as it should be")
    return 0


if __name__ == "__main__":
    sys.exit(main())
