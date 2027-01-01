package io.github.qilin1066.pirates;

import java.io.Closeable;
import java.io.IOException;
import java.io.InputStream;
import java.nio.ByteBuffer;
import java.nio.ByteOrder;
import java.nio.channels.FileChannel;
import java.nio.charset.Charset;
import java.nio.charset.StandardCharsets;
import java.util.ArrayList;
import java.util.HashMap;
import java.util.HashSet;
import java.util.List;
import java.util.Locale;
import java.util.Map;
import java.util.Set;
import java.util.TreeSet;
import java.util.zip.CRC32;
import java.util.zip.Inflater;
import java.util.zip.InflaterInputStream;

// The installed game in a .zip, which goes to a phone in a fraction of the time its thousands of files take. Read where
// it is, by its list at the end: java.util.zip.ZipFile wants a path, and a file another app gives has none.
// Nothing of Android's is used, so tools/tests/android_check.py runs it on a computer.
final class ZipTree implements DiscSource, Closeable {
    // What the player is told, in their language.
    interface Words {
        String none();                // no game in it
        String several();             // more than one
        String unreadable();          // not a .zip, or one cut short
        String locked();              // a password, or a way of packing that isn't the usual one
        String damaged(String file);
    }

    enum Kind { GAME, BACKUP, SAVES, NONE }  // BACKUP: this app's own; SAVES: a computer's

    private static final int MOST_LISTED = 64 << 20;
    static final String SAVE = ".pirates_savegame";

    private static final class Packed {
        String name;
        int flags, method;
        long crc, packed, size, at, time;
    }

    private final FileChannel file;
    private final Words words;
    private List<Packed> listed;

    ZipTree(FileChannel file, Words words) {
        this.file = file;
        this.words = words;
    }

    @Override public void close() throws IOException { file.close(); }

    private ByteBuffer read(long from, int size) throws IOException {
        if (from < 0 || from + size > file.size()) throw new Trouble.Told(words.unreadable(), null);
        ByteBuffer bytes = ByteBuffer.allocate(size).order(ByteOrder.LITTLE_ENDIAN);
        while (bytes.hasRemaining()) {
            int got = file.read(bytes, from + bytes.position());
            if (got < 0) throw new Trouble.Told(words.unreadable(), null);
        }
        bytes.flip();
        return bytes;
    }

    private static long word(ByteBuffer in, int at) { return in.getInt(at) & 0xFFFFFFFFL; }
    private static int half(ByteBuffer in, int at) { return in.getShort(at) & 0xFFFF; }

    private List<Packed> list() throws IOException {
        if (listed != null) return listed;
        long whole = file.size();
        int tail = (int) Math.min(whole, 65536 + 22);
        if (tail < 22) throw new Trouble.Told(words.unreadable(), null);
        ByteBuffer end = read(whole - tail, tail);
        int at = tail - 22;
        while (at >= 0 && !(end.getInt(at) == 0x06054B50 && at + 22 + half(end, at + 20) <= tail)) --at;
        if (at < 0) throw new Trouble.Told(words.unreadable(), null);
        long count = half(end, at + 10), size = word(end, at + 12), from = word(end, at + 16);
        if ((count == 0xFFFF || size == 0xFFFFFFFFL || from == 0xFFFFFFFFL) && at >= 20 && end.getInt(at - 20) == 0x07064B50) {
            ByteBuffer large = read(end.getLong(at - 12), 56);
            if (large.getInt(0) == 0x06064B50) {
                count = large.getLong(32);
                size = large.getLong(40);
                from = large.getLong(48);
            }
        }
        if (size < 0 || size > MOST_LISTED || from < 0 || from + size > whole) throw new Trouble.Told(words.unreadable(), null);
        ByteBuffer list = read(from, (int) size);
        List<Packed> found = new ArrayList<>();
        for (int p = 0; found.size() < count; ) {
            if (p + 46 > list.limit() || list.getInt(p) != 0x02014B50) throw new Trouble.Told(words.unreadable(), null);
            Packed one = new Packed();
            int name = half(list, p + 28), extra = half(list, p + 30), next = p + 46 + name + extra + half(list, p + 32);
            if (next > list.limit()) throw new Trouble.Told(words.unreadable(), null);
            one.flags = half(list, p + 8);
            one.method = half(list, p + 10);
            one.time = word(list, p + 12);
            one.crc = word(list, p + 16);
            one.packed = word(list, p + 20);
            one.size = word(list, p + 24);
            one.at = word(list, p + 42);
            // (Windows' own packer writes \ in some versions; names that aren't UTF-8 are a PC's old letters.)
            byte[] letters = new byte[name];
            for (int k = 0; k < name; ++k) letters[k] = list.get(p + 46 + k);
            one.name = new String(letters, (one.flags & 0x800) != 0 ? StandardCharsets.UTF_8 : oldLetters()).replace('\\', '/');
            for (int e = p + 46 + name, last = e + extra; e + 4 <= last; e += 4 + half(list, e + 2)) {
                if (half(list, e) != 1) continue;  // the large numbers, those of the three that are needed
                int v = e + 4, stop = Math.min(last, v + half(list, e + 2));
                if (one.size == 0xFFFFFFFFL && v + 8 <= stop) { one.size = list.getLong(v); v += 8; }
                if (one.packed == 0xFFFFFFFFL && v + 8 <= stop) { one.packed = list.getLong(v); v += 8; }
                if (one.at == 0xFFFFFFFFL && v + 8 <= stop) one.at = list.getLong(v);
                break;
            }
            found.add(one);
            p = next;
        }
        return listed = found;
    }

    private static Charset oldLetters() {
        return Charset.isSupported("IBM437") ? Charset.forName("IBM437") : StandardCharsets.ISO_8859_1;
    }

    private static boolean isGame(String name) {
        return name.substring(name.lastIndexOf('/') + 1).equalsIgnoreCase(DocumentTree.BOOT);
    }

    // A Mac's and a file manager's own, and what would leave the folder it is unpacked in.
    private static boolean leftOut(String name) {
        if (name.isEmpty() || name.startsWith("/") || name.indexOf(':') >= 0) return true;
        for (String part : name.split("/")) if (part.startsWith(".") || part.equals("__MACOSX")) return true;
        return false;
    }

    Kind kind() throws IOException {
        boolean backup = false, saves = false;
        for (Packed one : list()) {
            if (leftOut(one.name)) continue;
            if (isGame(one.name)) return Kind.GAME;
            backup |= one.name.equals("backup.txt") || one.name.startsWith("documents/");
            saves |= one.name.toLowerCase(Locale.ROOT).endsWith(SAVE);
        }
        return backup ? Kind.BACKUP : saves ? Kind.SAVES : Kind.NONE;
    }

    // What is above the game's folder in the .zip: the highest Pirates!.exe's.
    private String top() throws IOException {
        String top = null;
        int highest = Integer.MAX_VALUE, there = 0;
        for (Packed one : list()) {
            if (leftOut(one.name) || !isGame(one.name)) continue;
            int deep = one.name.split("/").length;
            if (deep > highest) continue;
            there = deep < highest ? 1 : there + 1;
            highest = deep;
            top = one.name.substring(0, one.name.lastIndexOf('/') + 1);
        }
        if (top == null) throw new Trouble.Told(words.none(), null);
        if (there > 1) throw new Trouble.Told(words.several(), null);
        return top;
    }

    @Override public List<Entry> entries() throws IOException {
        String top = top();
        Map<String, String> folders = new HashMap<>();  // by their small letters: one folder may be written in two ways
        Set<String> names = new HashSet<>(), order = new TreeSet<>();
        List<Entry> files = new ArrayList<>();
        for (Packed one : list()) {
            if (leftOut(one.name) || !one.name.startsWith(top) || one.name.length() == top.length()) continue;
            String name = one.name.substring(top.length());
            boolean folder = name.endsWith("/");
            StringBuilder path = new StringBuilder();
            String[] parts = name.split("/");
            for (int k = 0; k < parts.length - (folder ? 0 : 1); ++k) {
                String whole = path + parts[k], known = folders.putIfAbsent(whole.toLowerCase(Locale.ROOT), whole);
                path.setLength(0);
                path.append(known != null ? known : whole);
                order.add(path.toString());
                path.append('/');
            }
            if (folder) continue;
            if ((one.flags & 1) != 0 || one.method != 0 && one.method != 8) throw new Trouble.Told(words.locked(), null);
            String file = path + parts[parts.length - 1];
            if (names.add(file.toLowerCase(Locale.ROOT))) files.add(new Entry(file, one.size, one.time, false, one));
        }
        List<Entry> all = new ArrayList<>();
        for (String folder : order) all.add(new Entry(folder, 0, 0, true, null));  // (sorted: one comes before those in it)
        all.addAll(files);
        return all;
    }

    @Override public InputStream open(Entry entry) throws IOException {
        Packed one = (Packed) entry.place;
        ByteBuffer head = read(one.at, 30);
        if (head.getInt(0) != 0x04034B50) throw new Trouble.Told(words.damaged(entry.path), null);
        InputStream raw = new Part(one.at + 30 + half(head, 26) + half(head, 28), one.packed, one.method == 8);
        return new Checked(one.method == 8 ? new Unpacked(raw) : raw, one, entry.path);
    }

    // A piece of the .zip. `more`: with a byte after it, which the unpacker asks for at the end.
    private final class Part extends InputStream {
        private long at, left;
        private boolean more;

        Part(long at, long left, boolean more) {
            this.at = at;
            this.left = left;
            this.more = more;
        }

        @Override public int read() throws IOException {
            byte[] one = new byte[1];
            return read(one, 0, 1) < 0 ? -1 : one[0] & 0xFF;
        }

        @Override public int read(byte[] into, int offset, int length) throws IOException {
            if (length == 0) return 0;
            if (left <= 0) {
                if (!more) return -1;
                more = false;
                into[offset] = 0;
                return 1;
            }
            int got = file.read(ByteBuffer.wrap(into, offset, (int) Math.min(length, left)), at);
            if (got > 0) {
                at += got;
                left -= got;
            }
            return got;
        }
    }

    private static final class Unpacked extends InflaterInputStream {
        Unpacked(InputStream from) { super(from, new Inflater(true), 1 << 16); }

        @Override public void close() throws IOException {
            super.close();
            inf.end();
        }
    }

    // What comes out is what went in, or the player is told which file isn't.
    private final class Checked extends InputStream {
        private final InputStream from;
        private final Packed one;
        private final String path;
        private final CRC32 sum = new CRC32();
        private long had;

        Checked(InputStream from, Packed one, String path) {
            this.from = from;
            this.one = one;
            this.path = path;
        }

        @Override public int read() throws IOException {
            byte[] single = new byte[1];
            return read(single, 0, 1) < 0 ? -1 : single[0] & 0xFF;
        }

        @Override public int read(byte[] into, int offset, int length) throws IOException {
            int got;
            try {
                got = from.read(into, offset, length);
            } catch (java.util.zip.ZipException | java.io.EOFException e) {
                throw new Trouble.Told(words.damaged(path), e);
            }
            if (got > 0) {
                sum.update(into, offset, got);
                had += got;
            } else if (got < 0 && (had != one.size || sum.getValue() != one.crc)) throw new Trouble.Told(words.damaged(path), null);
            return got;
        }

        @Override public void close() throws IOException { from.close(); }
    }
}
