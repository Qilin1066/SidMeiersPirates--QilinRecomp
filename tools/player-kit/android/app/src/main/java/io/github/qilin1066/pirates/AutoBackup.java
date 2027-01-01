package io.github.qilin1066.pirates;

import android.content.ContentResolver;
import android.content.Context;
import android.content.Intent;
import android.content.SharedPreferences;
import android.database.Cursor;
import android.net.Uri;
import android.provider.DocumentsContract;
import android.provider.DocumentsContract.Document;
import android.util.Log;
import java.io.File;
import java.io.FileOutputStream;
import java.io.IOException;
import java.io.OutputStream;
import java.nio.file.Files;
import java.nio.file.Path;
import java.util.List;
import java.util.stream.Collectors;
import java.util.stream.Stream;

// Backups by themselves, into a folder of the player's (a card, a cloud's): uninstalling the app, or losing the phone,
// takes the saves with it. Two files by turns, so that one is whole while the other is written. Made when the app's screen
// comes up and the saves have changed.
final class AutoBackup {
    private static final String FOLDER = "backup-folder", MADE_OF = "backup-made-of", SECOND = "backup-second", FAILED = "backup-failed";
    private static boolean running;

    private AutoBackup() {}

    private static SharedPreferences choices(Context context) { return context.getSharedPreferences("launcher", Context.MODE_PRIVATE); }

    static Uri folder(Context context) {
        String folder = choices(context).getString(FOLDER, null);
        return folder == null ? null : Uri.parse(folder);
    }

    static boolean failed(Context context) { return choices(context).getBoolean(FAILED, false); }

    // "Backups", of "primary:Documents/Backups".
    static String name(Uri tree) {
        String id = DocumentsContract.getTreeDocumentId(tree), name = id.substring(Math.max(id.lastIndexOf('/'), id.lastIndexOf(':')) + 1);
        return name.isEmpty() ? id : name;
    }

    // Null: none from now on. False where the folder's app doesn't let this one keep writing there.
    static boolean choose(Context context, Uri tree) {
        ContentResolver resolver = context.getContentResolver();
        int both = Intent.FLAG_GRANT_READ_URI_PERMISSION | Intent.FLAG_GRANT_WRITE_URI_PERMISSION;
        Uri before = folder(context);
        if (tree != null) try {
            resolver.takePersistableUriPermission(tree, both);
        } catch (SecurityException e) {
            return false;
        }
        if (before != null && !before.equals(tree)) try {
            resolver.releasePersistableUriPermission(before, both);
        } catch (SecurityException e) {
            // Gone already.
        }
        choices(context).edit().putString(FOLDER, tree == null ? null : tree.toString()).remove(MADE_OF).remove(FAILED).apply();
        return true;
    }

    // The saves as they are, in a few numbers.
    private static String state(Context context) throws IOException {
        long newest = 0, size = 0;
        List<Path> files;
        try (Stream<Path> all = Files.walk(new File(Saves.dataFolder(context), "documents").toPath())) {
            files = all.filter(Files::isRegularFile).collect(Collectors.toList());
        }
        for (Path file : files) {
            newest = Math.max(newest, Files.getLastModifiedTime(file).toMillis());
            size += Files.size(file);
        }
        return newest + ":" + files.size() + ":" + size;
    }

    private static void write(Context context, Uri tree, String name) throws IOException {
        File ready = File.createTempFile("backup", ".zip", context.getCacheDir());
        ContentResolver resolver = context.getContentResolver();
        try {
            try (OutputStream output = new FileOutputStream(ready)) {
                Saves.backUp(context, output);
            }
            String top = DocumentsContract.getTreeDocumentId(tree);
            String[] columns = { Document.COLUMN_DOCUMENT_ID, Document.COLUMN_DISPLAY_NAME };
            try (Cursor there = resolver.query(DocumentsContract.buildChildDocumentsUriUsingTree(tree, top), columns, null, null, null)) {
                while (there != null && there.moveToNext())
                    if (name.equals(there.getString(1)))
                        DocumentsContract.deleteDocument(resolver, DocumentsContract.buildDocumentUriUsingTree(tree, there.getString(0)));
            }
            Uri file = DocumentsContract.createDocument(resolver, DocumentsContract.buildDocumentUriUsingTree(tree, top), "application/zip", name);
            if (file == null) throw new IOException("no new file there");
            try (OutputStream output = resolver.openOutputStream(file, "wt")) {
                if (output == null) throw new IOException("nothing can be written there");
                Files.copy(ready.toPath(), output);
            } catch (IOException | RuntimeException e) {
                DocumentsContract.deleteDocument(resolver, file);  // (half a file would be taken for a whole one)
                throw e;
            }
        } finally {
            ready.delete();
        }
    }

    // On a thread of its own, which nobody waits for: a cloud's app may take its time. `told`: on the main thread, after it.
    static void look(Context context, Runnable told) {
        Context app = context.getApplicationContext();
        Uri tree = folder(app);
        if (tree == null || running || Job.current() != null || Saves.gameRuns(app) || !Saves.any(app)) return;
        running = true;
        Thread work = new Thread(() -> {
            SharedPreferences choices = choices(app);
            try {
                String now = state(app);
                if (!now.equals(choices.getString(MADE_OF, ""))) {
                    boolean second = choices.getBoolean(SECOND, false);
                    write(app, tree, app.getString(R.string.qilin_game) + "-auto-backup-" + (second ? 2 : 1) + ".zip");
                    choices.edit().putString(MADE_OF, now).putBoolean(SECOND, !second).remove(FAILED).apply();
                }
            } catch (IOException | RuntimeException e) {
                Log.w("QilinSaves", "The automatic backup failed", e);
                if (tree.equals(folder(app))) choices.edit().putBoolean(FAILED, true).apply();
            }
            app.getMainExecutor().execute(() -> {
                running = false;
                told.run();
            });
        }, "auto-backup");
        work.setDaemon(true);
        work.start();
    }
}
