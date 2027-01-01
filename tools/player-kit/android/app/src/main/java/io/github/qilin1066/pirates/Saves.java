package io.github.qilin1066.pirates;

import android.app.ActivityManager;
import android.content.Context;
import java.io.BufferedInputStream;
import java.io.BufferedOutputStream;
import java.io.EOFException;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardCopyOption;
import java.util.List;
import java.util.Locale;
import java.util.stream.Collectors;
import java.util.stream.Stream;
import java.util.zip.ZipEntry;
import java.util.zip.ZipException;
import java.util.zip.ZipInputStream;
import java.util.zip.ZipOutputStream;

// The game's saves and settings as one .zip the player keeps where they like: uninstalling the
// app deletes its own copy, and a new phone starts without it.
final class Saves {
    // In the data folder: the player's documents folder with the saves, the game's registry and
    // the settings (host/win32_files.cpp, host/win32_registry.cpp).
    private static final String FOLDER = "documents", HEADER = "registry.txt";
    // A backup's first entry: how many files follow, so that one cut short isn't taken for whole.
    private static final String COUNT = "backup.txt";
    private static final long MOST = 1L << 30;
    // Where the player put the on-screen controls. Not among the files counted: a version of the
    // app from before it was kept takes the backup too.
    private static final String CONTROLS = "touch-layout.txt";

    // The game's own folder of saves, where a computer's are put.
    private static final String GAME = FOLDER + "/My Games/Pirates";

    private Saves() {}

    static File dataFolder(Context context) {
        return new File(context.getFilesDir(), "qilin/" + context.getString(R.string.qilin_game));
    }

    private static String settings(Context context) { return context.getString(R.string.qilin_game) + ".ini"; }

    static boolean any(Context context) { return new File(dataFolder(context), FOLDER).isDirectory(); }

    // The game's own process, which holds its saves open and writes its settings.
    static boolean gameRuns(Context context) {
        List<ActivityManager.RunningAppProcessInfo> all =
            context.getSystemService(ActivityManager.class).getRunningAppProcesses();
        if (all == null) return false;
        for (ActivityManager.RunningAppProcessInfo process : all)
            if (process.processName.endsWith(":game")) return true;
        return false;
    }

    private static String[] names(Context context) {
        return new String[] { FOLDER, HEADER, settings(context) };
    }

    // A restore the app was ended in the middle of: what it had already replaced (kept in "replacing"
    // until it is through) goes back. Before a restore, a backup, and each start of the game, which
    // would make new, empty saves where they are missing.
    static synchronized void recover(Context context) throws IOException {
        Path data = dataFolder(context).toPath(), kept = data.resolve("replacing"), staged = data.resolve("restoring");
        if (!Files.isDirectory(kept)) return;
        DeviceBuild.clearTree(staged);
        Files.createDirectory(staged);
        for (String name : names(context)) {
            if (!Files.exists(kept.resolve(name))) continue;
            if (Files.exists(data.resolve(name))) Files.move(data.resolve(name), staged.resolve(name), StandardCopyOption.ATOMIC_MOVE);
            Files.move(kept.resolve(name), data.resolve(name), StandardCopyOption.ATOMIC_MOVE);
        }
        DeviceBuild.clearTree(kept);
        DeviceBuild.clearTree(staged);
    }

    static synchronized void backUp(Context context, OutputStream to) throws IOException {
        recover(context);
        Path data = dataFolder(context).toPath();
        List<Path> files;
        try (Stream<Path> all = Files.walk(data.resolve(FOLDER))) {
            files = all.filter(Files::isRegularFile).sorted().collect(Collectors.toList());
        }
        for (String name : new String[] { HEADER, settings(context) })
            if (Files.isRegularFile(data.resolve(name))) files.add(data.resolve(name));
        try (ZipOutputStream zip = new ZipOutputStream(new BufferedOutputStream(to))) {
            zip.putNextEntry(new ZipEntry(COUNT));
            zip.write(("files " + files.size() + "\n").getBytes(StandardCharsets.UTF_8));
            zip.closeEntry();
            Path controls = TouchEditor.file(context).toPath();
            if (Files.isRegularFile(controls)) {
                zip.putNextEntry(new ZipEntry(CONTROLS));
                Files.copy(controls, zip);
                zip.closeEntry();
            }
            for (Path file : files) {
                ZipEntry entry = new ZipEntry(data.relativize(file).toString());
                entry.setTime(Files.getLastModifiedTime(file).toMillis());
                zip.putNextEntry(entry);
                Files.copy(file, zip);
                zip.closeEntry();
            }
        }
    }

    // A file's place among the game's saves, for one that comes from a computer: a save and the Hall of Champions without
    // the folders above them, the player's own flags and faces from Custom on. Null for anything else.
    static String ownName(String path) {
        String[] parts = path.replace('\\', '/').split("/", -1);
        String last = parts[parts.length - 1], lower = last.toLowerCase(Locale.ROOT);
        int first = lower.endsWith(ZipTree.SAVE) && lower.length() > ZipTree.SAVE.length() || lower.equals("champ.ion") ? parts.length - 1 : -1;
        for (int k = 0; first < 0 && k + 1 < parts.length; ++k) if (parts[k].equalsIgnoreCase("custom")) first = k;
        if (first < 0) return null;
        StringBuilder name = new StringBuilder();
        for (int k = first; k < parts.length; ++k) {
            if (parts[k].isEmpty() || parts[k].startsWith(".") || !parts[k].matches("[^<>:\"|?*\\x00-\\x1F]{1,120}")) return null;
            name.append(k > first ? "/" : "").append(parts[k]);
        }
        return name.toString();
    }

    // A computer's saves put beside the ones here, none of which is touched: one whose name is taken becomes
    // "name (2)", unless it is the same. How many came.
    private static int takeIn(Path loose, Path game) throws IOException {
        List<Path> files;
        try (Stream<Path> all = Files.walk(loose)) {
            files = all.filter(Files::isRegularFile).sorted().collect(Collectors.toList());
        }
        int came = 0;
        for (Path file : files) {
            Path to = game.resolve(loose.relativize(file).toString());
            String name = to.getFileName().toString();
            boolean save = name.toLowerCase(Locale.ROOT).endsWith(ZipTree.SAVE);
            if (Files.exists(to) && !save) continue;
            String stem = save ? name.substring(0, name.length() - ZipTree.SAVE.length()) : name;
            for (int n = 2; Files.exists(to) && !same(file, to); ++n) to = to.resolveSibling(stem + " (" + n + ")" + name.substring(stem.length()));
            if (Files.exists(to)) continue;  // it came before
            Files.createDirectories(to.getParent());
            Files.move(file, to, StandardCopyOption.ATOMIC_MOVE);
            if (save) ++came;
        }
        return came;
    }

    private static boolean same(Path one, Path other) throws IOException {
        return Files.size(one) == Files.size(other) && java.util.Arrays.equals(Files.readAllBytes(one), Files.readAllBytes(other));
    }

    // One save by itself, as a computer has it. How many came: one, or none where it is here already.
    static synchronized int takeInOne(Context context, String name, InputStream from) throws IOException {
        recover(context);
        Path data = Files.createDirectories(dataFolder(context).toPath()), loose = data.resolve("restoring");
        DeviceBuild.emptyFolder(loose);
        try {
            try (OutputStream output = Files.newOutputStream(loose.resolve(name))) {
                byte[] buffer = new byte[65536];
                long room = 64 << 20;
                for (int size; (size = from.read(buffer)) != -1;) {
                    if ((room -= size) < 0) throw new IOException(context.getString(R.string.not_a_backup));
                    output.write(buffer, 0, size);
                }
            }
            if (Files.size(loose.resolve(name)) < 512) throw new IOException(context.getString(R.string.not_a_backup));
            return takeIn(loose, data.resolve(GAME));
        } finally {
            DeviceBuild.clearTree(loose);
        }
    }

    static boolean anyBefore(Context context) { return new File(dataFolder(context), "before-restore/" + FOLDER).isDirectory(); }

    // The saves and settings that the last restore replaced, back again; the ones here now become those.
    static synchronized void undoRestore(Context context) throws IOException {
        recover(context);
        Path data = dataFolder(context).toPath(), before = data.resolve("before-restore"), staged = data.resolve("restoring");
        if (!Files.isDirectory(before.resolve(FOLDER))) return;
        DeviceBuild.clearTree(staged);
        Files.move(before, staged, StandardCopyOption.ATOMIC_MOVE);
        try {
            putInPlace(context, staged);
        } catch (IOException e) {
            if (!Files.exists(before)) Files.move(staged, before, StandardCopyOption.ATOMIC_MOVE);
            throw e;
        } finally {
            DeviceBuild.clearTree(staged);
        }
    }

    // All of it or none: recover() undoes one that fails or is cut off here. What it replaces is before-restore then.
    private static void putInPlace(Context context, Path staged) throws IOException {
        Path data = dataFolder(context).toPath(), before = data.resolve("before-restore"), kept = data.resolve("replacing");
        Files.createDirectory(kept);
        try {
            for (String name : names(context)) {
                Path now = data.resolve(name), then = staged.resolve(name);
                if (!Files.exists(then)) continue;
                if (Files.exists(now)) Files.move(now, kept.resolve(name), StandardCopyOption.ATOMIC_MOVE);
                Files.move(then, now, StandardCopyOption.ATOMIC_MOVE);
            }
            DeviceBuild.clearTree(before);
            Files.move(kept, before, StandardCopyOption.ATOMIC_MOVE);
        } catch (IOException e) {
            recover(context);
            throw e;
        }
    }

    // Unpacked whole beside the saves first: a file that isn't a backup, or is damaged, changes
    // nothing. The saves it replaces stay in the data folder as before-restore.
    // A .zip of a computer's saves is no such backup: they are added to the ones here. How many; -1 for a backup.
    static synchronized int restore(Context context, InputStream from) throws IOException {
        Path data = Files.createDirectories(dataFolder(context).toPath());
        Path staged = data.resolve("restoring"), loose = staged.resolve("loose");
        recover(context);
        DeviceBuild.clearTree(staged);
        Files.createDirectory(staged);
        try {
            boolean found = false;
            long room = MOST;
            int wanted = -1, had = 0;  // (-1: a backup from before they were counted)
            try (ZipInputStream zip = new ZipInputStream(new BufferedInputStream(from))) {
                byte[] buffer = new byte[65536];
                for (ZipEntry entry = zip.getNextEntry(); entry != null; entry = zip.getNextEntry()) {
                    String name = entry.getName();
                    if (name.equals(COUNT)) {
                        byte[] said = new byte[32];
                        int size = 0;
                        for (int n; size < said.length && (n = zip.read(said, size, said.length - size)) > 0;) size += n;
                        wanted = Integer.parseInt(new String(said, 0, size, StandardCharsets.UTF_8).replace("files", "").trim());
                        continue;
                    }
                    boolean save = name.startsWith(FOLDER + "/");
                    Path file = staged.resolve(name).normalize();
                    boolean uncounted = name.equals(CONTROLS);
                    if (entry.isDirectory()) continue;
                    String own = save ? null : ownName(name);
                    if (own != null) file = loose.resolve(own).normalize();
                    else if (!save && !uncounted && !name.equals(HEADER) && !name.equals(settings(context))) continue;
                    if (!file.startsWith(save ? staged.resolve(FOLDER) : staged))
                        throw new IOException(context.getString(R.string.not_a_backup));
                    Files.createDirectories(file.getParent());
                    try (OutputStream output = Files.newOutputStream(file)) {
                        for (int size; (size = zip.read(buffer)) != -1;) {
                            if ((room -= size) < 0) throw new IOException(context.getString(R.string.not_a_backup));
                            output.write(buffer, 0, size);
                        }
                    }
                    if (entry.getTime() > 0) file.toFile().setLastModified(entry.getTime());  // (the game's list has the last played first)
                    found |= save;
                    if (!uncounted && own == null) ++had;
                }
            } catch (ZipException | EOFException | IllegalArgumentException e) {
                throw new IOException(context.getString(R.string.not_a_backup), e);
            }
            if (!found && wanted < 0 && Files.isDirectory(loose)) return takeIn(loose, data.resolve(GAME));
            if (!found || wanted >= 0 && had != wanted) throw new IOException(context.getString(R.string.not_a_backup));
            putInPlace(context, staged);
            // (The saves are what counts: controls that can't be put in place don't undo them.)
            if (Files.exists(staged.resolve(CONTROLS))) try {
                Files.move(staged.resolve(CONTROLS), TouchEditor.file(context).toPath(), StandardCopyOption.REPLACE_EXISTING);
            } catch (IOException e) {
                android.util.Log.w("QilinSaves", "Cannot restore the on-screen controls' places", e);
            }
            return -1;
        } finally {
            DeviceBuild.clearTree(staged);
        }
    }
}
