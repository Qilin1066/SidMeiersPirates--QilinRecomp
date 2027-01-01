#!/usr/bin/env python3
"""The Android app checked without Gradle: every text in every language, the resources and
manifest (aapt2), the Java (javac), and the on-screen controls' places,
the reading of Android's error messages, what the app and the runtime call each other by, the files of other apps and the app's own build
(android_build_test.py) run on made-up screens and failures.

Needs an Android SDK with a platform and build tools (ANDROID_HOME), a JDK (JAVA_HOME or
javac on the PATH) and SDL's sources (--sdl): what of these is missing is said, and with
nothing left to compile the result is 77, a skipped test."""
import argparse, os, re, shutil, subprocess, sys, tempfile, zipfile
import xml.etree.ElementTree as ET
from pathlib import Path

ROOT = Path(__file__).resolve().parents[2]
APP = ROOT / "tools/player-kit/android/app"
MAIN = APP / "src/main"
PACKAGE = "io.github.qilin1066.pirates"
FORMAT = re.compile(r"%(?:\d+\$)?[-+ 0,#]*\d*(?:\.\d+)?[a-zA-Z%]")

LAYOUT_TEST = """package io.github.qilin1066.pirates;
public final class TouchLayoutCheck {
    static void check(boolean good, String what) { if (!good) { System.out.println("WRONG: " + what); System.exit(1); } }
    public static void main(String[] args) {
        // Width, height, density: phones, a 4:3 tablet, an unfolded phone, halves of split screens, a tiny window.
        float[][] screens = { { 2400, 1080, 2.75f }, { 1280, 720, 2 }, { 2048, 1536, 2 }, { 2176, 1812, 2.6f },
            { 1080, 1100, 2.75f }, { 1180, 1080, 2.75f }, { 600, 300, 2 } };
        for (boolean left : new boolean[] { false, true }) for (int size : new int[] { 50, 100 }) for (float[] screen : screens) {
            TouchLayout layout = new TouchLayout();
            if (left) layout.mirror();
            layout.size = size;
            String at = (int) screen[0] + "x" + (int) screen[1] + " at " + size + (left ? ", mirrored" : "");
            float[][] places = layout.place(screen[0], screen[1], 80, 0, 0, 20, screen[2]);
            for (int i = 0; i < places.length; ++i) {
                float[] a = places[i];
                check(a[2] > 0 && a[0] - a[2] >= 79.9f && a[0] + a[2] <= screen[0] + 0.1f && a[1] - a[2] >= -0.1f &&
                    a[1] + a[2] <= screen[1] - 19.9f, at + ": " + i + " is outside");
                for (int j = 0; j < i; ++j)
                    check(Math.hypot(a[0] - places[j][0], a[1] - places[j][1]) >= a[2] + places[j][2] - 0.1f, at + ": " + i + " is over " + j);
            }
            check(places[TouchLayout.B][0] > places[TouchLayout.X][0], at + ": B is right of X");
            check(places[TouchLayout.LEFT_STICK][0] < places[TouchLayout.RIGHT_STICK][0] != left, at + ": the sticks' sides");
        }
        TouchLayout layout = new TouchLayout();
        layout.size = 130;
        layout.opacity = 20;
        layout.buzz = false;
        layout.floating = true;
        layout.spots[TouchLayout.A].x = 0.25f;
        layout.spots[TouchLayout.A].y = 1;
        layout.spots[TouchLayout.A].size = 150;
        layout.spots[TouchLayout.WHITE].off = true;
        TouchLayout again = TouchLayout.parse(layout.format());
        check(again.format().equals(layout.format()) && again.spots[TouchLayout.WHITE].off && again.floating && !again.buzz, "kept and read");
        float[] a = again.place(1000, 500, 0, 0, 0, 0, 1)[TouchLayout.A];
        check(Math.abs(a[0] - 250) < 0.1f && Math.abs(a[1] + a[2] - 500) < 0.1f, "a moved one's place");
        again.mirror();
        check(TouchLayout.parse(again.format()).mirrored && again.spots[TouchLayout.A].x == 0.75f, "the other way round");
        TouchLayout bad = TouchLayout.parse("all 9999 x 1 1\\na 7 NaN 5 0\\nnonsense\\nb 0.5 0.5 9999 0");
        check(bad.size == 200 && bad.spots[TouchLayout.A].x == -1 && bad.spots[TouchLayout.A].size == 50 &&
            bad.spots[TouchLayout.B].size == 200, "a damaged file");
        System.out.println("On-screen controls: inside the screen and clear of each other on " + screens.length + " screens");
    }
}
"""

TROUBLE_TEST = """package io.github.qilin1066.pirates;
import java.io.*;
public final class TroubleCheck {
    static void check(Throwable error, Trouble want) {
        if (Trouble.of(error) != want) { System.out.println("WRONG: " + error + " is " + Trouble.of(error) + ", not " + want); System.exit(1); }
    }
    public static void main(String[] args) {
        IOException full = new IOException("write failed: ENOSPC (No space left on device)"), gone = new IOException("read failed: EIO (I/O error)");
        check(full, Trouble.ROOM);
        check(new RuntimeException("wrapped", full), Trouble.ROOM);
        check(gone, Trouble.GONE);
        check(new IOException("Transport endpoint is not connected"), Trouble.GONE);
        // What names the file already isn't replaced by the general words.
        check(new Trouble.Told("Android can't read demand/a.bin.", gone), Trouble.NONE);
        check(new FileNotFoundException("open failed: ENOENT (No such file or directory)"), Trouble.NONE);
        check(new NullPointerException(), Trouble.NONE);
        System.out.println("Failures: a full storage and a lost one told apart");
    }
}
"""

OUTSIDE_TEST = """package io.github.qilin1066.pirates;
import java.io.*; import java.util.*; import java.util.concurrent.*;
public final class OutsideCheck {
    static void check(boolean good, String what) { if (!good) { System.out.println("WRONG: " + what); System.exit(1); } }
    static final class Source extends ByteArrayInputStream {
        final CountDownLatch asked = new CountDownLatch(1), answers = new CountDownLatch(1), closed = new CountDownLatch(1);
        final boolean hangs;
        Source(boolean hangs) { super(new byte[] { 1, 2, 3 }); this.hangs = hangs; }
        @Override public int read(byte[] into, int offset, int length) {
            asked.countDown();
            while (hangs && answers.getCount() != 0) try { answers.await(); } catch (InterruptedException deaf) {}
            return super.read(into, offset, length);
        }
        @Override public void close() { closed.countDown(); }
    }
    // What a document holds after "new" was written over it: `fails` says where that goes wrong ("make", "write"),
    // `stops` that it is stopped while the other app doesn't answer. A null `held` can't be read.
    static String over(String held, String fails, boolean stops) throws Exception {
        File before = File.createTempFile("before", ""), whole = File.createTempFile("whole", "");
        String[] document = { held == null ? "?" : held };
        CountDownLatch asked = new CountDownLatch(1), answers = new CountDownLatch(1);
        int[] opened = new int[1];
        Thread work = new Thread(() -> {
            try (Outside outside = new Outside()) {
                outside.replace(before, whole, () -> {
                    if (fails.equals("make")) throw new IOException("no saves");
                    java.nio.file.Files.write(whole.toPath(), "new".getBytes());
                }, () -> {
                    if (held == null) throw new FileNotFoundException("write only");
                    return new ByteArrayInputStream(held.getBytes());
                }, () -> {
                    boolean first = opened[0]++ == 0;
                    document[0] = "";
                    return new OutputStream() {
                        @Override public void write(int one) { document[0] += (char) one; }
                        @Override public void write(byte[] from, int offset, int length) throws IOException {
                            asked.countDown();
                            while (first && stops && answers.getCount() != 0) try { answers.await(); } catch (InterruptedException deaf) {}
                            boolean half = first && fails.equals("write");
                            document[0] += new String(from, offset, half ? 2 : length);
                            if (half) throw new IOException("write failed: EIO (I/O error)");
                        }
                    };
                }, () -> document[0] = "deleted");
                if (!fails.isEmpty() || stops) document[0] = "a failure isn't told";
            } catch (IOException told) {}
        });
        work.start();
        if (stops) {
            check(asked.await(5, TimeUnit.SECONDS), "not written");
            work.interrupt();
        }
        work.join(5000);
        check(!work.isAlive(), "a backup that is stopped waits for an app that doesn't answer");
        answers.countDown();
        for (int k = 0; k < 500 && before.exists(); ++k) Thread.sleep(10);  // (the last thing done)
        check(!before.exists() && !whole.exists(), "the copies stay");
        return document[0];
    }
    public static void main(String[] args) throws Exception {
        Source good = new Source(false);
        try (Outside outside = new Outside(); InputStream input = outside.input(() -> good)) {
            byte[] some = new byte[8];
            check(input.read(some) == 3 && some[2] == 3 && input.read(some) == -1, "what is read");
            try {
                outside.ask(() -> { throw new FileNotFoundException("gone"); });
                check(false, "a failure isn't told");
            } catch (FileNotFoundException told) {}
        }
        check(good.closed.await(5, TimeUnit.SECONDS), "a file stays open");

        Source deaf = new Source(true);
        Thread work = new Thread(() -> {
            try (Outside outside = new Outside(); InputStream input = outside.input(() -> deaf)) {
                input.read(new byte[8]);
            } catch (IOException stopped) {}
        });
        work.start();
        check(deaf.asked.await(5, TimeUnit.SECONDS), "not read");
        work.interrupt();
        work.join(5000);
        check(!work.isAlive(), "stopped work waits for an app that doesn't answer");
        check(deaf.closed.getCount() == 1, "closed under a read");
        deaf.answers.countDown();
        check(deaf.closed.await(5, TimeUnit.SECONDS), "stopped work leaves a file open");

        // A backup over one the player has, over a new document, and over one that can't be read.
        check(over("old", "", false).equals("new"), "a backup written over another");
        check(over("", "", false).equals("new"), "a new backup");
        check(over("old", "write", false).equals("old"), "a failed write loses the backup before");
        check(over("old", "make", false).equals("old"), "a backup that can't be made loses the one before");
        check(over("", "write", false).equals("deleted"), "a failed write leaves half a new file");
        check(over("", "make", false).equals("deleted"), "a backup that can't be made leaves an empty file");
        check(over(null, "write", false).equals("ne"), "a document that can't be read is touched again");
        check(over("old", "", true).equals("old"), "a stopped write loses the backup before");
        System.out.println("Files of other apps: work that is stopped doesn't wait for one that hangs");
    }
}
"""


def texts(folder: Path) -> dict:
    found = {}
    for file in sorted(folder.glob("*.xml")):
        for item in ET.parse(file).getroot():
            if item.tag in ("string", "string-array", "plurals"):
                values = [item.text or ""] if item.tag == "string" else [part.text or "" for part in item]
                found[item.tag + " " + item.get("name")] = values
    return found


def check_texts() -> list:
    """A text missing from a language is shown in English, and one whose %1$d differs crashes the app."""
    errors = []
    english = texts(MAIN / "res/values")
    for folder in sorted((MAIN / "res").glob("values-*")):
        if folder.name == "values-night":
            continue
        other = texts(folder)
        errors += [f"{folder.name}: no {name}" for name in english if name not in other]
        errors += [f"{folder.name}: {name} isn't in values" for name in other if name not in english]
        for name, values in english.items():
            want = sorted(FORMAT.findall(values[-1]))
            for value in other.get(name, []):
                if sorted(FORMAT.findall(value)) != want:
                    errors.append(f"{folder.name}: {name} has other values in it than the English: {value}")
            if name.startswith("string-array") and len(other.get(name, values)) != len(values):
                errors.append(f"{folder.name}: {name} has {len(other[name])} entries, not {len(values)}")
    return errors


# ---- What the app's Java and the runtime's C++ call each other by. Neither compiler sees the other side: a name that is
# gone there, or has another signature, is found by the player as a game that stops, or silently as nothing at all.
RUNTIME = ROOT / "recomp/runtime"
JNI_TYPES = {"void": "void", "boolean": "jboolean", "int": "jint", "long": "jlong", "float": "jfloat", "double": "jdouble", "String": "jstring",
             "byte[]": "jbyteArray", "int[]": "jintArray", "float[]": "jfloatArray"}
DESCRIPTORS = {"void": "V", "boolean": "Z", "int": "I", "long": "J", "float": "F", "double": "D", "byte": "B", "char": "C", "short": "S",
               "String": "Ljava/lang/String;", "byte[]": "[B", "int[]": "[I", "float[]": "[F", "Context": "Landroid/content/Context;"}


def bare(code: str) -> str:
    """Without its comments; what stands in quotes stays."""
    return re.sub(r'"(?:\\.|[^"\\\n])*"|//[^\n]*|/\*.*?\*/', lambda m: m.group(0) if m.group(0)[0] == '"' else " ", code, flags=re.S)


def listed(parameters: str) -> list:
    """The types of a parameter list, in Java or C++."""
    return [re.sub(r"\bfinal\b|\[\[\w+\]\]", "", part).split()[0] for part in parameters.split(",") if part.strip()]


def upper(name: str) -> str:
    return re.sub(r"(?<=[a-z])(?=[A-Z])", "_", name).upper()


def numbers(names: str) -> dict:
    return {name: int(value, 0) for name, value in re.findall(r"(\w+)\s*=\s*(0x[0-9a-fA-F]+|\d+)", names)}


def check_links(java: dict, native: dict) -> list:
    """`java`, `native`: each file's text by its path."""
    errors = []
    java = {Path(path): bare(text) for path, text in java.items()}
    native = {Path(path): bare(text) for path, text in native.items()}
    all_java, all_native = "\n".join(java.values()), "\n".join(native.values())

    # Java's native methods, and the functions of those names.
    want = {}
    for path, text in java.items():
        package = re.search(r"\bpackage\s+([\w.]+)", text).group(1)
        for still, gives, name, takes in re.findall(r"\b(static\s+)?native\s+([\w\[\]]+)\s+(\w+)\s*\(([^)]*)\)", text):
            mangled = [part.replace("_", "_1") for part in (*package.split("."), path.stem, name)]
            want["Java_" + "_".join(mangled)] = [JNI_TYPES.get(gives, "jobject"), "JNIEnv*", "jclass" if still else "jobject",
                                                 *[JNI_TYPES.get(one, "jobject") for one in listed(takes)]]
    have = {}
    for c, gives, name, takes in re.findall(r'(extern\s+"C"\s+)?JNIEXPORT\s+(\w+)\s+JNICALL\s+(Java_\w+)\s*\(([^)]*)\)', all_native):
        have[name] = [gives, *listed(takes.replace(" *", "*"))]
        if not c:
            errors.append(f'{name} isn\'t extern "C": Java doesn\'t find it')
    errors += [f"Java's {name} isn't in the runtime: the app ends where it is called" for name in want if name not in have]
    errors += [f"{name} is in the runtime, and no Java method is it" for name in have if name not in want]
    errors += [f"{name} is {have[name]} in the runtime and {want[name]} in Java" for name in want if name in have and have[name] != want[name]]
    if "RegisterNatives" in all_native:
        errors.append("RegisterNatives: this check doesn't know what it gives Java")

    # What the runtime looks up in Java. (The object is always the game's activity, by SDL_GetAndroidActivity.)
    activity = next(text for path, text in java.items() if path.stem == "GameActivity")
    methods = {}
    for still, gives, name, takes in re.findall(r"\bpublic\s+(?:synchronized\s+)?(static\s+)?([\w\[\]]+)\s+(\w+)\s*\(([^)]*)\)", activity):
        types = [*listed(takes), gives]
        if all(one in DESCRIPTORS for one in types):
            methods[name] = ("(" + "".join(DESCRIPTORS[one] for one in types[:-1]) + ")" + DESCRIPTORS[gives], bool(still))
    asked = re.findall(r'\bGet(Static)?MethodID\s*\(\s*\w+\s*,\s*"(\w+)"\s*,\s*"([^"]+)"', all_native)
    if len(asked) != len(re.findall(r"\bGet(?:Static)?MethodID\b", all_native)) or re.search(r"\bGet(?:Static)?FieldID\b|\bFindClass\b", all_native):
        errors.append("the runtime looks something up in Java in a way this check doesn't read")
    for still, name, signature in asked:
        if methods.get(name) != (signature, bool(still)):
            errors.append(f"the runtime looks for GameActivity's {name}{signature}, and Java has {methods.get(name, ('none',))[0]}")
    own = re.findall(r"(@Override\s+)?\bpublic\s+(?:synchronized\s+)?(?:static\s+)?[\w\[\]]+\s+(\w+)\s*\(", activity)
    for override, name in own:
        if not override and name not in [one[1] for one in asked] and len(re.findall(rf"\b{name}\s*\(", all_java)) < 2:
            errors.append(f"GameActivity's {name} is called by nobody")

    # The numbers of phone.hpp.
    phone = next(text for path, text in native.items() if path.name == "phone.hpp")
    constants = numbers(" ".join(re.findall(r"static\s+final\s+int\s+([^;]+);", activity)))
    for kind in ("Say", "Told"):
        for name, value in numbers(re.search(rf"enum class {kind}\b[^{{]*{{([^}}]*)}}", phone).group(1)).items():
            if constants.get(upper(name)) != value:
                errors.append(f"{kind}::{name} is {value:#x}, GameActivity's {upper(name)} {constants.get(upper(name))}")
            users = [(path, text) for path, text in native.items() if re.search(rf"\b{kind}::{name}\b", text) and path.name != "phone.hpp"]
            # (One said by a function of a header's counts where that function is called.)
            for path, text in list(users):
                inside = re.search(rf"inline\s+\w+\s+(\w+)\s*\([^)]*\)\s*{{(?:(?!\ninline).)*\b{kind}::{name}\b", text, re.S)
                if inside and not any(re.search(rf"\b{inside.group(1)}\s*\(", other) for where, other in native.items() if where != path):
                    users.remove((path, text))
            if not users and not (kind == "Told" and re.search(rf"case\s+Told::{name}\b", phone)):
                errors.append(f"{kind}::{name}: the runtime never {'says' if kind == 'Say' else 'asks for'} it")
            if kind == "Say" and not re.search(rf"\bcase\s+{upper(name)}\s*:", activity):
                errors.append(f"{kind}::{name}: GameActivity doesn't hear it")
            if kind == "Told" and not re.search(rf"nativeTell\([^;]*\b{upper(name)}\b", activity):
                errors.append(f"{kind}::{name}: GameActivity never tells it")
    if numbers(" ".join(re.findall(r"constexpr int (kNoName[^;]*);", phone))).get("kNameKeyboard") != constants.get("NAME_KEYBOARD"):
        errors.append("kNameKeyboard and NAME_KEYBOARD differ")

    # Words both sides have: the on-screen controller's name, and the environment.
    pad = re.search(r'nativeAddJoystick\(\s*\w+\s*,\s*("[^"]+")', all_java)
    if not pad or pad.group(1) not in all_native:
        errors.append("the runtime doesn't know the on-screen controls by the name TouchPad gives them")
    for name in re.findall(r'nativeSetenv\(\s*"(\w+)"', all_java):
        if not re.search(rf'env\(\s*"{name}"\s*\)', all_native):
            errors.append(f"the app sets {name}, and the runtime doesn't read it")
    return errors


def runtime_sources() -> dict:
    tests = re.compile(r"(_tests?|_preview)\.cpp$")
    return {str(path): path.read_text(encoding="utf-8", errors="replace") for folder in (RUNTIME, ROOT / "host") for path in folder.rglob("*")
            if path.suffix in (".cpp", ".hpp", ".inc") and not tests.search(path.name)}


def links() -> list:
    java = {str(path): path.read_text(encoding="utf-8") for path in (MAIN / "java").rglob("*.java")}
    native = runtime_sources()
    errors = check_links(java, native)
    # That it finds what it is for: the same sources with one end of a link gone or changed.
    def broken(side: dict, name: str, old: str, new: str) -> dict:
        path = next(path for path in side if Path(path).name == name)
        assert old in side[path], f"{name} has no {old} to break"
        return {**side, path: side[path].replace(old, new)}
    for what, one, other in (
            ("a native method without its function", java, broken(native, "presenter.cpp", "GameActivity_nativeTell(", "GameActivity_tell(")),
            ("another parameter", broken(java, "GameActivity.java", "native void nativeTell(int what)", "native void nativeTell(long what)"), native),
            ("a method looked up that isn't there", broken(java, "GameActivity.java", "boolean savesPower()", "boolean sparesPower()"), native),
            ("another number", broken(java, "GameActivity.java", "ARRANGE = 0x8003", "ARRANGE = 0x8009"), native),
            ("a message nobody hears", broken(java, "GameActivity.java", "case TYPING:", "case 0:"), native),
            ("a message never said", java, broken(native, "shell.cpp", "ask_picture_rate(", "keep_picture_rate(")),
            ("another name of the controls", java, broken(native, "input.cpp", '"On-screen controls"', '"Controls"'))):
        if not check_links(one, other):
            errors.append(f"the check of Java's and the runtime's links misses {what}")
    return errors


def newest(folder: Path, tool: str):
    found = [p for p in folder.glob("*/" + tool) if p.is_file()]
    return max(found, key=lambda p: [int(n) for n in re.findall(r"\d+", p.parent.name)], default=None)


def program(name: str):
    home = os.environ.get("JAVA_HOME")
    return (shutil.which(name, path=str(Path(home) / "bin")) if home else None) or shutil.which(name)


FOCUS_TEST = r'''package io.github.qilin1066.pirates;

public final class FocusCheck {
    private static void check(boolean is, String what) { if (!is) throw new AssertionError(what); }

    public static void main(String[] args) {
        Focus focus = new Focus();
        check(!focus.input(), "in front: nothing to tell");
        focus.system(false);
        check(focus.input(), "touched under another window's focus: the game is told");
        check(!focus.input(), "told once");
        focus.system(false);
        check(focus.input(), "and again when another window takes the focus again");
        focus.system(false);
        focus.system(true);
        check(!focus.input(), "the system gave it back itself");
        System.out.println("Focus: a touch or a press puts the game in front again");
    }
}
'''


# Fingers beside the controls, which the game must hear of whoever has the touch.
BESIDE_TEST = r'''package io.github.qilin1066.pirates;

public final class BesideCheck {
    private static String got = "";
    private static void now(String want) {
        if (!got.equals(want)) throw new AssertionError(got + ", not " + want);
        got = "";
    }

    public static void main(String[] args) {
        Beside beside = new Beside((finger, action, x, y) -> got += finger + "dumc".substring(action, action + 1) + (int) x + "," + (int) y + " ");
        beside.down(1, 10, 20); beside.move(1, 10, 20); beside.move(1, 30, 40); beside.move(0, 5, 5); beside.up(0, 5, 5); beside.up(1, 30, 40);
        now("1d10,20 1m30,40 1u30,40 ");       // (finger 0 is on a control: nothing of it)
        beside.up(1, 30, 40);
        now("");
        beside.down(2, 1, 1); beside.down(3, 2, 2); beside.cancel(); beside.move(2, 9, 9);
        now("2d1,1 3d2,2 2c1,1 3c2,2 ");        // the controls went
        beside.stickLifted(4, 90, false, 7, 8);
        now("4d7,8 4u7,8 ");                    // a tap where the stick came to the thumb
        beside.stickLifted(4, 90, true, 7, 8); beside.stickLifted(4, 900, false, 7, 8);
        now("");                                // steering
        System.out.println("Touches beside the controls: the game gets each, and none of a control's");
    }
}
'''


# The calls keyboards make (SDL's view on Android passes them to TypedText as the text they leave) and what the game gets:
# < for a Backspace, letters for letters.
TYPED_TEST = r'''package io.github.qilin1066.pirates;

public final class TypedTextCheck {
    private static String got;
    private static TypedText typed;
    private static void now(String text, String want) {
        got = "";
        typed.now(text, new TypedText.Keys() {
            @Override public void back() { got += "<"; }
            @Override public void text(String letters) { got += letters; }
        });
        if (!got.equals(want)) throw new AssertionError(text + ": " + got + ", not " + want);
    }

    public static void main(String[] args) {
        typed = new TypedText();
        typed.begin("Incognito");
        now("Incognit", "<");                // the name the game put there, taken back letter by letter
        now("", "<<<<<<<<");                 // and whole
        now("A", "A"); now("An", "n"); now("An", "");  // composed: the word again each time, and confirmed
        now("Ann ", "n ");
        now("Anne ", "<e ");                 // a suggestion in its place
        now("Anne Rene\u0301", "Ren\u00e9");  // an accent of its own
        now("Anne Rene", "<e");
        now("Anne Rene\uD83D\uDE00", "\uD83D\uDE00");  // one character to take back, not two
        now("Anne Rene", "<");
        now("Anne Rene\uD83D\uDC4D\uD83C\uDFFD", "\uD83D\uDC4D");  // with a colour, still one
        now("Anne Rene", "<");
        System.out.println("Typed names: what keyboards rewrite reaches the game as its keys");
    }
}
'''


# The game in a .zip: as Windows, 7-Zip, a Mac and a phone pack it.
ZIP_TEST = r'''package io.github.qilin1066.pirates;
import java.io.*; import java.nio.channels.FileChannel; import java.nio.file.*; import java.util.*;
public final class ZipTreeCheck {
    static final ZipTree.Words WORDS = new ZipTree.Words() {
        public String none() { return "none"; } public String several() { return "several"; } public String unreadable() { return "unreadable"; }
        public String locked() { return "locked"; } public String damaged(String file) { return "damaged " + file; }
    };
    static String read(Path file) {
        StringBuilder all = new StringBuilder();
        try (ZipTree zip = new ZipTree(FileChannel.open(file), WORDS)) {
            all.append(zip.kind()).append(':');
            Set<String> folders = new HashSet<>();
            for (DiscSource.Entry entry : zip.entries()) {
                int cut = entry.path.lastIndexOf('/');
                if (cut > 0 && !folders.contains(entry.path.substring(0, cut))) all.append(" (its folder comes later)");
                if (entry.folder) { folders.add(entry.path); continue; }
                long size = 0;
                try (InputStream in = zip.open(entry)) { byte[] b = new byte[70000]; for (int n; (n = in.read(b)) != -1;) size += n; }
                all.append(' ').append(entry.path).append('=').append(size).append(size == entry.size ? "" : "!");
            }
        } catch (IOException e) { all.append(' ').append(e.getMessage()); }
        return all.toString();
    }
    public static void main(String[] args) {
        for (int i = 0; i < args.length; i += 2) {
            String said = read(Paths.get(args[i]));
            if (!said.equals(args[i + 1])) { System.out.println("WRONG: " + args[i] + ": " + said + ", not " + args[i + 1]); System.exit(1); }
        }
        System.out.println("The game in a .zip: read, and what can't be is said");
    }
}
'''


def zips(folder: Path) -> list:
    """Files for ZIP_TEST, each with what it should say."""
    folder.mkdir()
    big = bytes(range(256)) * 1000
    made = []

    def pack(name, files, said, method=zipfile.ZIP_DEFLATED, change=lambda data: data, large=False):
        with zipfile.ZipFile(folder / name, "w", method) as out:
            for path, data in files:
                with out.open(zipfile.ZipInfo(path) if method == zipfile.ZIP_STORED else path, "w", force_zip64=large) as one:
                    one.write(data)
        (folder / name).write_bytes(change((folder / name).read_bytes()))
        made.extend([folder / name, said])

    game = [("Games/Pirates/Pirates!.exe", b"program"), ("Games/Pirates/Assets/one.fpk", big), ("readme.txt", b"no")]
    pack("deep.zip", game, "GAME: Pirates!.exe=7 Assets/one.fpk=256000")
    pack("large.zip", game, "GAME: Pirates!.exe=7 Assets/one.fpk=256000", large=True)
    pack("stored.zip", [("pirates!.EXE", b"x"), ("__MACOSX/._a", b"x"), ("A/b", b"12"), ("a/c", b"123"), ("../out", b"x")],
         "GAME: pirates!.EXE=1 A/b=2 A/c=3", zipfile.ZIP_STORED)
    pack("windows.zip", [("G|Pirates!.exe", b"x"), ("G|miles|m.asi", b"1234")], "GAME: Pirates!.exe=1 miles/m.asi=4",
         change=lambda data: data.replace(b"|", b"\\"))
    pack("two.zip", [("a/Pirates!.exe", b"x"), ("b/Pirates!.exe", b"x")], "GAME: several")
    pack("saves.zip", [("Pirates/Jack.pirates_savegame", b"x")], "SAVES: none")
    pack("backup.zip", [("documents/My Games/Pirates/Jack.pirates_savegame", b"x"), ("backup.txt", b"1")], "BACKUP: none")
    pack("short.zip", game, " unreadable", change=lambda data: data[:-3000] if len(data) > 6000 else data[:-30])
    pack("none.zip", [], "NONE: none")
    pack("locked.zip", [("Pirates!.exe", b"x")], "GAME: locked",
         change=lambda data: data[:data.index(b"PK\1\2") + 8] + b"\1" + data[data.index(b"PK\1\2") + 9:])
    pack("damaged.zip", [("Pirates!.exe", b"program")], "GAME: damaged Pirates!.exe", zipfile.ZIP_STORED,
         change=lambda data: data.replace(b"program", b"progrum"))
    return made


def runs(tool) -> bool:
    """The SDK's tools are x86-64 programs: a Linux on ARM64 has them and can't start them."""
    try:
        return run(tool, "version").returncode == 0
    except OSError:
        return False


def java_version(javac: str) -> int:
    said = run(javac, "-version")
    number = re.search(r"javac (?:1\.)?(\d+)", said.stdout + said.stderr)
    return int(number.group(1)) if number else 0


def run(*command) -> subprocess.CompletedProcess:
    return subprocess.run([str(part) for part in command], capture_output=True, text=True, encoding="utf-8", errors="replace")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sdl", type=Path, help="SDL's source folder (its android-project holds SDLActivity)")
    parser.add_argument("--require", action="store_true", help="fail where something is missing (CI)")
    options = parser.parse_args()
    errors = check_texts()
    print("\n".join(errors) or "Texts: every language has them all")
    found = links()
    errors += found
    print("\n".join(found) or "Java and the runtime: every method, message and name has its other end")
    skipped = []
    sdk = Path(os.environ.get("ANDROID_HOME") or os.environ.get("ANDROID_SDK_ROOT") or "no-sdk")
    platform = re.search(r"compileSdk (\d+)", (APP / "build.gradle").read_text(encoding="utf-8")).group(1)
    android = sdk / f"platforms/android-{platform}/android.jar"
    aapt2 = newest(sdk / "build-tools", "aapt2.exe" if os.name == "nt" else "aapt2")
    if aapt2 and not runs(aapt2):
        aapt2 = None
    javac, java = program("javac"), program("java")
    if javac and java_version(javac) < 17:  # what the app is built with
        javac = None
    with tempfile.TemporaryDirectory(prefix="qilin-android-") as temporary:
        work = Path(temporary)
        generated = work / "generated"
        generated.mkdir()
        java_files = MAIN / "java"
        if not javac or not java:
            skipped.append("no JDK 17 or later: the Java isn't compiled")
        else:
            package = java_files / PACKAGE.replace(".", "/")
            (generated / "TouchLayoutCheck.java").write_text(LAYOUT_TEST, encoding="utf-8")
            built = run(javac, "-encoding", "UTF-8", "-d", work / "layout", package / "TouchLayout.java", generated / "TouchLayoutCheck.java")
            said = run(java, "-cp", work / "layout", PACKAGE + ".TouchLayoutCheck") if built.returncode == 0 else built
            print((said.stdout + said.stderr).strip())
            if said.returncode != 0:
                errors.append("TouchLayout: " + said.stdout + said.stderr)
            (generated / "TroubleCheck.java").write_text(TROUBLE_TEST, encoding="utf-8")
            built = run(javac, "-encoding", "UTF-8", "-d", work / "trouble", package / "Trouble.java", generated / "TroubleCheck.java")
            said = run(java, "-cp", work / "trouble", PACKAGE + ".TroubleCheck") if built.returncode == 0 else built
            print((said.stdout + said.stderr).strip())
            if said.returncode != 0:
                errors.append("Trouble: " + said.stdout + said.stderr)
            (generated / "FocusCheck.java").write_text(FOCUS_TEST, encoding="utf-8")
            built = run(javac, "-encoding", "UTF-8", "-d", work / "focus", package / "Focus.java", generated / "FocusCheck.java")
            said = run(java, "-cp", work / "focus", PACKAGE + ".FocusCheck") if built.returncode == 0 else built
            print((said.stdout + said.stderr).strip())
            if said.returncode != 0:
                errors.append("Focus: " + said.stdout + said.stderr)
            (generated / "BesideCheck.java").write_text(BESIDE_TEST, encoding="utf-8")
            built = run(javac, "-encoding", "UTF-8", "-d", work / "beside", package / "Beside.java", generated / "BesideCheck.java")
            said = run(java, "-cp", work / "beside", PACKAGE + ".BesideCheck") if built.returncode == 0 else built
            print((said.stdout + said.stderr).strip())
            if said.returncode != 0:
                errors.append("Beside: " + said.stdout + said.stderr)
            (generated / "TypedTextCheck.java").write_text(TYPED_TEST, encoding="utf-8")
            built = run(javac, "-encoding", "UTF-8", "-d", work / "typed", package / "TypedText.java", generated / "TypedTextCheck.java")
            said = run(java, "-cp", work / "typed", PACKAGE + ".TypedTextCheck") if built.returncode == 0 else built
            print((said.stdout + said.stderr).strip())
            if said.returncode != 0:
                errors.append("TypedText: " + said.stdout + said.stderr)
            (generated / "OutsideCheck.java").write_text(OUTSIDE_TEST, encoding="utf-8")
            built = run(javac, "-encoding", "UTF-8", "-d", work / "outside", package / "DiscSource.java", package / "Outside.java", package / "Trouble.java",
                        generated / "OutsideCheck.java")
            said = run(java, "-cp", work / "outside", PACKAGE + ".OutsideCheck") if built.returncode == 0 else built
            print((said.stdout + said.stderr).strip())
            if said.returncode != 0:
                errors.append("Outside: " + said.stdout + said.stderr)
            (generated / "ZipTreeCheck.java").write_text(ZIP_TEST, encoding="utf-8")
            (generated / "DocumentTree.java").write_text(f'package {PACKAGE}; final class DocumentTree {{ static final String BOOT = "Pirates!.exe"; }}', encoding="utf-8")
            built = run(javac, "-encoding", "UTF-8", "-d", work / "zip", package / "DiscSource.java", package / "ZipTree.java", package / "Trouble.java",
                        generated / "DocumentTree.java", generated / "ZipTreeCheck.java")
            (generated / "DocumentTree.java").unlink()
            said = run(java, "-cp", work / "zip", PACKAGE + ".ZipTreeCheck", *zips(work / "zips")) if built.returncode == 0 else built
            print((said.stdout + said.stderr).strip())
            if said.returncode != 0:
                errors.append("ZipTree: " + said.stdout + said.stderr)
            said = run(sys.executable, Path(__file__).with_name("android_build_test.py"), "--javac", javac, "--java", java)
            print((said.stdout + said.stderr).strip())
            if said.returncode not in (0, 77):  # (77: no C compiler here)
                errors.append("DeviceBuild: " + said.stdout + said.stderr)
        if not android.is_file() or not aapt2:
            skipped.append(f"no Android SDK with platform {platform} that runs here (ANDROID_HOME): resources and app not compiled")
        else:
            values = generated / "res/values"
            values.mkdir(parents=True)
            gradle = (APP / "build.gradle").read_text(encoding="utf-8")
            named = re.findall(r"resValue 'string', '(\w+)', '([^']*)'", gradle)
            (values / "gradle.xml").write_text("<resources>" + "".join(
                f'<string name="{name}">{value}</string>' for name, value in named) + "</resources>", encoding="utf-8")
            manifest = (MAIN / "AndroidManifest.xml").read_text(encoding="utf-8").replace("${applicationId}", PACKAGE)
            (work / "AndroidManifest.xml").write_text(
                manifest.replace("<manifest ", f'<manifest package="{PACKAGE}" ', 1), encoding="utf-8")
            steps = [run(aapt2, "compile", "--dir", folder, "-o", work / name)
                     for folder, name in ((MAIN / "res", "app.zip"), (generated / "res", "gradle.zip"))]
            steps.append(run(aapt2, "link", "-I", android, "--manifest", work / "AndroidManifest.xml", "--java", generated,
                             "--min-sdk-version", "33", "--target-sdk-version", platform, "-o", work / "app.apk",
                             work / "app.zip", work / "gradle.zip"))
            failed = [step.stdout + step.stderr for step in steps if step.returncode]
            errors += failed
            print("\n".join(failed) or "Resources and manifest: compiled")
            sdl = options.sdl / "android-project/app/src/main/java" if options.sdl else None
            if not sdl or not sdl.is_dir():
                skipped.append("no SDL sources (--sdl): the app's Java isn't compiled")
            elif not failed and javac:
                (generated / "BuildConfig.java").write_text(
                    f'package {PACKAGE}; final class BuildConfig {{ static final boolean DEBUG = Boolean.parseBoolean("true"); '
                    'static final String VERSION_NAME = "check"; }', encoding="utf-8")
                sources = [*java_files.rglob("*.java"), *sdl.rglob("*.java"), generated / "BuildConfig.java",
                           generated / (PACKAGE.replace(".", "/") + "/R.java")]
                listing = work / "sources"
                listing.write_text("\n".join('"' + path.as_posix() + '"' for path in sources), encoding="utf-8")
                built = run(javac, "-encoding", "UTF-8", "-source", "8", "-target", "8", "-Xlint:-options", "-nowarn",
                            "-bootclasspath", os.pathsep.join([str(android), str(aapt2.with_name("core-lambda-stubs.jar"))]), "-d", work / "classes", f"@{listing}")
                if built.returncode:
                    errors.append(built.stdout + built.stderr)
                print(errors[-1] if built.returncode else f"Java: {len(sources)} files compiled")
    for reason in skipped:
        print("Skipped: " + reason)
    return 1 if errors or (options.require and skipped) else 77 if len(skipped) > 1 else 0


if __name__ == "__main__":
    sys.exit(main())
