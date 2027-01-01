package io.github.qilin1066.pirates;

import android.content.Context;
import android.os.SystemClock;
import java.io.File;
import java.io.IOException;
import java.io.InputStream;
import java.io.OutputStream;
import java.math.BigInteger;
import java.nio.charset.StandardCharsets;
import java.nio.file.Files;
import java.nio.file.Path;
import java.nio.file.StandardOpenOption;
import java.security.MessageDigest;
import java.security.NoSuchAlgorithmException;
import java.util.ArrayList;
import java.util.List;
import java.util.Locale;

// Copies the player's game into the app: what it is is checked before its gigabytes are copied,
// and that there is room for them.
final class DiscImport {
    private static final long STEP = 8L << 20;       // how often the progress is said
    private static final long SPARE = 256L << 20;    // left free beside the copy

    private DiscImport() {}

    // What is copied, in a few letters: the same for the same files, so that a copy that was cut short goes on with them only.
    private static String mark(List<DiscSource.Entry> entries) {
        try {
            MessageDigest digest = MessageDigest.getInstance("SHA-256");
            for (DiscSource.Entry entry : entries)
                digest.update((entry.path + "\n" + entry.size + "\n" + entry.time + "\n").getBytes(StandardCharsets.UTF_8));
            return new BigInteger(1, digest.digest()).toString(16);
        } catch (NoSuchAlgorithmException e) {
            throw new IllegalStateException(e);  // every Android has it
        }
    }

    // How far it is, and how long it still takes at this copy's own speed.
    private static final class Count {
        final long total, started = SystemClock.elapsedRealtime();
        long copied, already;

        Count(long total) { this.total = total; }

        String timeLeft(Context context) {
            long spent = SystemClock.elapsedRealtime() - started, made = copied - already;
            return spent < 15_000 || made <= 0 || total <= copied ? "" : DeviceBuild.timeLeft(context, spent, made, total - copied);
        }
    }

    // `build`: the game is built from it next, which takes room of its own; such a copy goes on where it was cut short.
    static void copy(Context context, DiscSource source, File target, boolean build, Job.Progress progress)
            throws IOException, InterruptedException {
        progress.show(context.getString(R.string.reading_disc), -1);
        DiscSource.Entry boot = null;
        long total = 0;
        List<DiscSource.Entry> files = new ArrayList<>(), libraries = new ArrayList<>();
        Path top = target.toPath();
        List<DiscSource.Entry> entries = source.entries();
        for (DiscSource.Entry entry : entries) {
            if (entry.folder) continue;
            else if (entry.path.equalsIgnoreCase(DocumentTree.BOOT)) boot = entry;
            else if (entry.path.indexOf('/') < 0 && entry.path.toLowerCase(Locale.ROOT).endsWith(".dll")) libraries.add(entry);
            else files.add(entry);
            total += Math.max(entry.size, 0);
        }
        if (boot == null) throw new IOException(context.getString(R.string.no_disc_in_folder));
        boolean goesOn = build && DeviceBuild.goesOn(context, target, mark(entries));
        Files.createDirectories(top);
        for (DiscSource.Entry entry : entries) if (entry.folder) Files.createDirectories(top.resolve(entry.path));
        Count count = new Count(total);
        try {
            DeviceBuild.makeRoomFor(context, target, total + SPARE - (goesOn ? DeviceBuild.treeBytes(top) : 0), build);
        } catch (IOException e) {
            if (build && !goesOn) DeviceBuild.dropCopy(context);
            throw e;
        }
        byte[] buffer = new byte[1 << 20];
        copyFile(context, source, boot, top.resolve(DocumentTree.BOOT), buffer, goesOn, count, progress);
        // (The check looks at the libraries beside the program too.)
        for (DiscSource.Entry file : libraries) copyFile(context, source, file, top.resolve(file.path), buffer, goesOn, count, progress);
        progress.show(context.getString(R.string.checking_disc), -1);
        try {
            DeviceBuild.checkDisc(context, target);
        } catch (IOException e) {
            DeviceBuild.dropCopy(context);
            throw e;
        }
        for (DiscSource.Entry file : files) copyFile(context, source, file, top.resolve(file.path), buffer, goesOn, count, progress);
    }

    static long megabytes(long bytes) { return (bytes + (1 << 20) - 1) >> 20; }

    // A provider's own words (a path, a permission's name) say nothing to the player, and a card or
    // drive pulled out is the likeliest reason.
    private static Trouble.Told unreadable(Context context, DiscSource.Entry file, Exception why) {
        return new Trouble.Told(context.getString(R.string.file_unreadable, file.path), why);
    }

    private static InputStream open(Context context, DiscSource source, DiscSource.Entry file) throws IOException {
        try {
            return source.open(file);
        } catch (Trouble.Told e) {
            throw e;
        } catch (IOException | RuntimeException e) {
            throw unreadable(context, file, e);
        }
    }

    private static int read(Context context, InputStream input, DiscSource.Entry file, byte[] buffer) throws IOException {
        try {
            return input.read(buffer);
        } catch (Trouble.Told e) {
            throw e;
        } catch (IOException e) {
            throw unreadable(context, file, e);
        }
    }

    private static void copyFile(Context context, DiscSource source, DiscSource.Entry file, Path to, byte[] buffer, boolean goesOn,
            Count count, Job.Progress progress) throws IOException, InterruptedException {
        if (goesOn && file.size >= 0 && Files.isRegularFile(to) && Files.size(to) == file.size) {  // from before it was cut short
            count.copied += file.size;
            count.already += file.size;
            return;
        }
        long before = count.copied;
        try (InputStream input = open(context, source, file);
             OutputStream output = Files.newOutputStream(to, StandardOpenOption.CREATE, StandardOpenOption.TRUNCATE_EXISTING, StandardOpenOption.WRITE)) {
            for (int size; (size = read(context, input, file, buffer)) != -1;) {
                if (Thread.interrupted()) throw new InterruptedException();
                output.write(buffer, 0, size);
                long said = count.copied / STEP;
                count.copied += size;
                if (count.copied / STEP != said)
                    progress.show(context.getString(R.string.copying_disc, megabytes(count.copied), megabytes(Math.max(count.total, count.copied))) +
                        count.timeLeft(context), count.total <= 0 ? -1 : (int) Math.min(100, count.copied * 100 / count.total));
            }
        }
        if (file.size >= 0 && count.copied - before != file.size)
            throw new IOException(context.getString(R.string.file_cut_short, file.path));
    }
}
